/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 */

/** @file train_decouple.cpp Regression tests for read-only coupling checks and decoupling cuts. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../train.h"
#include "../clear_map.h"
#include "../debug.h"
#include "../direction_func.h"
#include "../cargotype.h"
#include "../cargopacket_fare.h"
#include "../tracerestrict_overtaking.h"
#include "../tracerestrict_cmd.h"
#include "../date_func.h"
#include "../train_cmd.h"
#include "../train_speed_adaptation.h"
#include "../order_func.h"
#include "../order_cmd.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../group.h"
#include "../vehicle_func.h"
#include "../roadveh.h"
#include "../core/pool_func.hpp"
#include "../station_base.h"
#include "../waypoint_base.h"
#include "../pathfinder/yapf/yapf.h"
#include "../pbs.h"
#include "../pathfinder/follow_track.hpp"
#include "../aircraft.h"
#include "../engine_base.h"
#include "../newgrf.h"
#include "../newgrf_newsignals.h"
#include "../newgrf_spritegroup.h"
#include "../settings_type.h"
#include "../core/random_func.hpp"
#include "../core/backup_type.hpp"
#include "../map_func.h"
#include "../landscape.h"
#include "../station_map.h"
#include "../rail_map.h"
#include "../rail_cmd.h"
#include "../terraform_cmd.h"
#include "../signal_func.h"
#include "../bridge_map.h"
#include "../bridge.h"
#include "../tunnel_base.h"
#include "../tunnelbridge_cmd.h"
#include "../tunnelbridge.h"
#include "../town.h"
#include "../object_base.h"
#include "../object_map.h"
#include "../newgrf_object.h"
#include "../underground_rail.h"
#include "../underground_reservation.h"
#include "../legacy_tunnel_migration.h"
#include "../underground_detector.h"
#include "../depot_base.h"
#include "../external_city.h"
#include "../external_city_cmd.h"
#include "../industrytype.h"
#include "../economy_func.h"
#include "../economy_base.h"
#include "../economy_type.h"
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

extern std::string _savegame_format;
extern bool ValidateVehicleTileHash(const Vehicle *v);
extern void UpdateVehicleTileHash(Vehicle *v, bool remove);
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

extern bool CheckTrainCollision(Train *moving_front);

/* Defined in roadveh_transport.cpp; declared locally like the production code does. */
void RVTransportRebuildWeightIndex();
void RVTransportResetWeightIndex();
void RVTransportLinkCarried(Vehicle *v, VehicleID host, uint16_t weight);
void RVTransportUnlinkCarried(Vehicle *v);
bool RVTransportValidateWeightIndex();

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
		_engine_pool.CleanPool();
	}

	Train *MakeTrain()
	{
		REQUIRE(Train::CanAllocateItem());
		Train *v = Train::Create();
		v->SetEngine();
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

TEST_CASE_METHOD(TrainStatisticsFixture, "External markets - loading refreshes the whole train's weight and acceleration")
{
	REQUIRE(ExternalCity::GetNumItems() == 0);
	REQUIRE(Station::GetNumItems() == 0);
	const CargoType cargo{0};
	AutoRestoreBackup cargo_spec(*CargoSpec::Get(cargo), CargoSpec{});
	CargoSpec::Get(cargo)->bitnum = 0;
	CargoSpec::Get(cargo)->weight = 16;
	CargoSpec::Get(cargo)->town_production_effect = TownProductionEffect::Passengers;

	Train *head = MakeDepotTrain();
	Train *tail = MakeDepotTrain();
	tail->ClearFrontEngine();
	head->SetNext(tail);
	BindTrainPrimary(head, head);
	head->cargo_type = tail->cargo_type = cargo;
	tail->cargo_cap = 40;
	head->CargoChanged();
	head->UpdateAcceleration();
	head->BroadcastConsistCaches();
	const auto empty_weight = head->gcache.cached_weight;
	/* Use an impossible acceleration value so this also covers engines whose
	 * rounded acceleration happens not to change for the chosen load. */
	head->acceleration = tail->acceleration = 0;

	auto *city = ExternalCity::Create();
	city->owner = _current_company;
	city->exchange_market = true;
	Station *market = Station::Create(TileXY(20, 10));
	market->owner = city->owner;
	market->external_city = city->index.base();
	city->market_station = market->index;
	auto cleanup = scope_guard([&] {
		head->cargo.Truncate();
		tail->cargo.Truncate();
		if (market->goods[cargo].data != nullptr) market->goods[cargo].data->cargo.Truncate();
		_station_pool.CleanPool();
		_external_city_pool.CleanPool();
	});
	head->external_trip_city = city->index;
	head->external_entry_tile = depot;
	head->current_order.MakeWaiting();
	auto *packet = CargoPacket::Create(40, uint16_t{0}, market->index, depot, Money(0));
	market->goods[cargo].CreateData().cargo.Append(packet, StationID::Invalid());

	ServiceExternalCityVehicle(head, false);

	REQUIRE(tail->cargo.StoredCount() == 40);
	CHECK(head->gcache.cached_weight > empty_weight);
	CHECK(tail->gcache.cached_weight == head->gcache.cached_weight);
	CHECK(tail->gcache.cached_axle_resistance == head->gcache.cached_axle_resistance);
	CHECK(tail->tcache.cached_centre_mass == head->tcache.cached_centre_mass);
	CHECK(tail->tcache.cached_uncapped_decel == head->tcache.cached_uncapped_decel);
	CHECK(head->acceleration > 0);
	CHECK(tail->acceleration == head->acceleration);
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

TEST_CASE("Passenger fares - distance-times-speed pricing scales with speed and aging period")
{
	extern CargoType _cargo_id_passengers;
	const CargoType cargo{0};
	AutoRestoreBackup passenger_id(_cargo_id_passengers, cargo);
	AutoRestoreBackup spec(*CargoSpec::Get(cargo), CargoSpec{});
	CargoSpec::Get(cargo)->bitnum = 0;
	CargoSpec::Get(cargo)->transit_periods[0] = 0;
	CargoSpec::Get(cargo)->transit_periods[1] = 24;
	AutoRestoreBackup inflation(_economy.inflation_payment, uint64_t{65536});
	AutoRestoreBackup aging(_settings_game.economy.cargo_aging_rate, decltype(_settings_game.economy.cargo_aging_rate){100});
	AutoRestoreBackup late_factor(_settings_game.linkgraph.fare_late_factor, decltype(_settings_game.linkgraph.fare_late_factor){2});

	PassengerTariff company, train;
	/* Reference speed (16 ticks/tile): 25p/tile * 100 tiles = 2500 cents. */
	CHECK(train.Price(100, CARGO_AGING_TICKS, company) == 2500);
	/* Same speed over 2x distance produces exactly 2x fare (no long-distance decay). */
	CHECK(train.Price(200, 3200, CARGO_AGING_TICKS, company) == 5000);
	/* 2x speed over same distance produces exactly 2x fare (no speed cap). */
	CHECK(train.Price(100, 800, CARGO_AGING_TICKS, company) == 5000);
	/* No timetable lower bound: very short scheduled time scales freely. */
	CHECK(train.Price(100, 10, CARGO_AGING_TICKS, company) == 400000);
	/* Custom company rate (100p/tile) and aging period scaling. */
	company.values[PassengerTariff::PerTile] = 101;
	CHECK(train.Price(100, CARGO_AGING_TICKS, company) == 10000);
	CHECK(train.Price(100, 1600, CARGO_AGING_TICKS * 2, company) == 20000);
	CHECK(train.Price(100, 20, company) == 1081);
	CHECK(train.Price(0, CARGO_AGING_TICKS, company) == 0);
	train.values[PassengerTariff::PerTile] = 1;
	CHECK(train.Price(100, CARGO_AGING_TICKS, company) == 0);

	/* Late penalty checks: on-time/early keep locked fare; late deducts linearly and may go negative. */
	CHECK(ApplyPassengerFareLatePenalty(255, 0, CARGO_AGING_TICKS) == 255);
	CHECK(ApplyPassengerFareLatePenalty(255, -500, CARGO_AGING_TICKS) == 255);
	/* Factor 2: 10 aging periods late -> 20 scaled periods -> 20/255 deducted -> 235. */
	CHECK(ApplyPassengerFareLatePenalty(255, 10 * CARGO_AGING_TICKS, CARGO_AGING_TICKS) == 235);
	/* Factor 2: 30 aging periods late -> 60 scaled periods -> 60 + (60 - 24) = 96 deducted -> 159. */
	CHECK(ApplyPassengerFareLatePenalty(255, 30 * CARGO_AGING_TICKS, CARGO_AGING_TICKS) == 159);
	/* Factor 2: 70 aging periods late -> 140 scaled periods -> 140 + (140 - 24) = 256 deducted -> -1 (negative!). */
	CHECK(ApplyPassengerFareLatePenalty(255, 70 * CARGO_AGING_TICKS, CARGO_AGING_TICKS) == -1);
	/* Factor 0 disables late penalty completely. */
	_settings_game.linkgraph.fare_late_factor = 0;
	CHECK(ApplyPassengerFareLatePenalty(255, 70 * CARGO_AGING_TICKS, CARGO_AGING_TICKS) == 255);
}

TEST_CASE("Passenger fares - one rate inherits and explicit zero is a fare")
{
	using T = PassengerTariff;
	T company, plan, train;
	CHECK(train.Get(T::PerTile, company, &plan) == 25);
	company.values[T::PerTile] = 51;
	CHECK(train.Get(T::PerTile, company, &plan) == 50);
	plan.values[T::PerTile] = 61;
	CHECK(train.Get(T::PerTile, company, &plan) == 60);
	train.values[T::PerTile] = 71;
	CHECK(train.Get(T::PerTile, company, &plan) == 70);
	train.values[T::PerTile] = 1;
	CHECK(train.Get(T::PerTile, company, &plan) == 0);
	FareTemplate rates;
	rates.Capture(train, company);
	T other;
	rates.ApplyRates(other);
	CHECK(other.Get(T::PerTile, company, &plan) == 0);
}

TEST_CASE("Rail route fares - learned mileage belongs to one directed order section")
{
	Order stop;
	const TileIndex from{100}, to{200}, other{300};
	CHECK(stop.FareDistanceFrom(from, to) == 0);
	stop.RecordFareDistance(from, to, 180);
	CHECK(stop.FareDistanceFrom(from, to) == 180);
	CHECK(stop.FareDistanceFrom(to, from) == 0);
	CHECK(stop.FareDistanceFrom(other, to) == 0);
	stop.RecordFareDistance(other, to, 95);
	CHECK(stop.FareDistanceFrom(from, to) == 0);
	CHECK(stop.FareDistanceFrom(other, to) == 95);
}

TEST_CASE("Passenger through fares - a partial transfer preserves the quote and separates carrier mileage")
{
	auto *group = CargoPacket::Create(uint16_t{7}, uint16_t{0}, StationID{1}, TileIndex{10}, Money{0});
	auto cleanup_group = scope_guard([&]{ delete group; });
	group->through_fare = 148;
	group->through_distance = 180;
	group->fare_shares = {2, 48, 3, 100};
	group->fare_interchange = TileIndex{20};
	group->fare_mileage = {24, 0, 0, 0, 15};
	group->passenger_destination = StationID{3};

	auto *part = group->Split(2);
	REQUIRE(part != nullptr);
	auto cleanup_part = scope_guard([&]{ delete part; });
	CHECK(group->Count() == 5);
	CHECK(part->Count() == 2);
	CHECK(part->SameThroughFare(*group));
	CHECK(part->passenger_destination == group->passenger_destination);
	part->SetPassengerTicket({});
	CHECK(part->through_fare == 148);
	CHECK(part->through_distance == 180);
	CHECK(part->fare_shares == group->fare_shares);
	part->through_distance = 100;
	CHECK_FALSE(part->SameThroughFare(*group));
	part->through_distance = group->through_distance;
	part->fare_mileage[0] += 1;
	CHECK_FALSE(part->SameThroughFare(*group));
	CHECK(group->fare_mileage[0] == 24);
	part->fare_mileage = group->fare_mileage;
	part->through_fare = 147;
	CHECK_FALSE(part->SameThroughFare(*group));
}

TEST_CASE("Passenger through fares - wrapped leg shares preserve the locked total")
{
	std::vector<uint32_t> shares{113, 89, 1004, 373, 221, 679, 200, UINT32_MAX, 201, 1};
	REQUIRE(RepairWrappedPassengerFareShares(shares, 1141));
	CHECK(shares == std::vector<uint32_t>{113, 89, 1004, 373, 221, 678, 200, 0, 201, 1});
	CHECK_FALSE(RepairWrappedPassengerFareShares(shares, 1141));

	std::vector<uint32_t> inconsistent{1, 10, 2, UINT32_MAX};
	CHECK_FALSE(RepairWrappedPassengerFareShares(inconsistent, 10));
	CHECK(inconsistent == std::vector<uint32_t>{1, 10, 2, UINT32_MAX});
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Passenger through fares - accepted passengers credit each company's accounts")
{
	Company *second = Company::Create();
	Company *last = Company::Create();
	Train *first_train = MakeDepotTrain();
	Train *second_train = MakeDepotTrain();
	Train *last_train = MakeDepotTrain();
	second_train->owner = second->index;
	last_train->owner = last->index;

	auto *packet = CargoPacket::Create(uint16_t{7}, uint16_t{0}, StationID{1}, depot, Money{0});
	auto cleanup_packet = scope_guard([&]{ delete packet; });
	packet->through_fare = 1141;
	packet->fare_interchange = depot;
	packet->fare_shares = {113, 89, 1004, 373, 221, 679, 200, UINT32_MAX, 201, 1};
	REQUIRE(RepairWrappedPassengerFareShares(packet->fare_shares, packet->through_fare));
	packet->RecordFareTransfer(*first_train, depot, StationID{113});
	packet->RecordFareTransfer(*first_train, depot, StationID{1004});
	packet->RecordFareTransfer(*second_train, depot, StationID{200});

	auto *payment = CargoPayment::Create(last_train);
	payment->route_profit = packet->SettleThroughFare(3, *last_train, depot);
	payment->visual_profit = payment->route_profit;
	delete payment;

	CHECK(company->money == Money{1386});
	CHECK(second->money == Money{2034});
	CHECK(last->money == Money{3});
	CHECK(company->cur_economy.income == company->money);
	CHECK(second->cur_economy.income == second->money);
	CHECK(last->cur_economy.income == last->money);
	CHECK(company->money + second->money + last->money == Money{3423});
}

extern CargoType _cargo_id_passengers;

TEST_CASE_METHOD(TrainStatisticsFixture, "Passenger through fares - per-leg late penalty can go negative and pending leg uses actual travel ticks")
{
	const CargoType cargo{0};
	AutoRestoreBackup passenger_id(_cargo_id_passengers, cargo);
	AutoRestoreBackup spec(*CargoSpec::Get(cargo), CargoSpec{});
	CargoSpec::Get(cargo)->bitnum = 0;
	CargoSpec::Get(cargo)->transit_periods[0] = 0;
	CargoSpec::Get(cargo)->transit_periods[1] = 24;
	AutoRestoreBackup inflation(_economy.inflation_payment, uint64_t{65536});
	AutoRestoreBackup aging(_settings_game.economy.cargo_aging_rate, decltype(_settings_game.economy.cargo_aging_rate){100});
	AutoRestoreBackup late_factor(_settings_game.linkgraph.fare_late_factor, decltype(_settings_game.linkgraph.fare_late_factor){2});

	Company *second = Company::Create();
	second->passenger_tariff.values[PassengerTariff::PerTile] = 101; // 100p/tile = £1/tile
	Train *first_train = MakeDepotTrain();
	Train *second_train = MakeDepotTrain();
	second_train->owner = second->index;

	auto *packet = CargoPacket::Create(uint16_t{4}, uint16_t{0}, StationID{1}, depot, Money{0});
	auto cleanup_packet = scope_guard([&]{ delete packet; });
	packet->passenger_destination = StationID{3};
	packet->through_fare = 255;

	/* Leg 1: locked fare £255 on first_train; train starts on-time (lateness=0) and arrives 80 aging periods late.
	 * Scaled late periods = 160 -> deduction = 255 * (160 + 136) / 255 = 296 -> settled = -41 per passenger! */
	packet->fare_leg_active = true;
	packet->fare_leg_locked = true;
	packet->fare_leg_locked_price = 255;
	packet->fare_leg_start_lateness = 0;
	first_train->lateness_counter = 80 * CARGO_AGING_TICKS;
	packet->RecordFareTransfer(*first_train, depot, StationID{2});
	CHECK_FALSE(packet->fare_leg_active);
	REQUIRE(packet->fare_settled.size() == 2);
	CHECK(packet->fare_settled[1] == -41);

	/* Leg 2: pending leg on second_train (distance 100 tiles, actual travel_ticks = 800 = 2x reference speed).
	 * Rate 100p/tile * 100 tiles * 2x speed = £200 per passenger. */
	packet->fare_leg_active = true;
	packet->fare_leg_locked = false;
	packet->fare_leg_distance = 100;
	packet->fare_leg_start_travel_ticks = 500;
	second_train->travel_ticks = 1300; // delta = 800 ticks

	/* Verify Split preserves all leg/settled state and SameThroughFare compares them. */
	auto *split_part = packet->Split(1);
	REQUIRE(split_part != nullptr);
	auto cleanup_split = scope_guard([&]{ delete split_part; });
	CHECK(split_part->SameThroughFare(*packet));
	split_part->fare_leg_start_travel_ticks += 1;
	CHECK_FALSE(split_part->SameThroughFare(*packet));

	/* Settle 3 passengers delivered by second_train:
	 * Company 1 is debited -41 * 3 = -£123; Company 2 earns +200 * 3 = +£600. */
	auto *payment = CargoPayment::Create(second_train);
	payment->route_profit = packet->SettleThroughFare(3, *second_train, depot);
	payment->visual_profit = payment->route_profit;
	delete payment;

	CHECK(company->money == Money{-123});
	CHECK(second->money == Money{600});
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

TEST_CASE_METHOD(TrainDecoupleFixture, "Couple - a train beyond a signal on the parallel track leaves the approach free")
{
	AllocateMap(64, 64);
	auto map_cleanup = scope_guard([] { DeallocateMap(); });
	const TileIndex tile = TileXY(20, 20);
	Train *mover = MakeTrain(), *other = MakeTrain();
	mover->SetFrontEngine();
	mover->current_order.MakeGoToCouple();
	other->SetFrontEngine();
	other->tile = tile;
	UpdateVehicleTileHash(other, false);
	auto hash_cleanup = scope_guard([&] { UpdateVehicleTileHash(other, true); });
	for (Track requested = TRACK_BEGIN; requested < TRACK_END; requested++) {
		for (Track occupied = TRACK_BEGIN; occupied < TRACK_END; occupied++) {
			other->track = TrackToTrackBits(occupied);
			const TrackBits layout = other->track | TrackToTrackBits(requested);
			MakeRailNormal(tile, OWNER_NONE, layout, RAILTYPE_RAIL);
			CHECK(HasForeignConsistOnTile(mover, tile, requested) == (layout != TRACK_BIT_HORZ && layout != TRACK_BIT_VERT));
		}
	}
	MakeRailNormal(tile, OWNER_NONE, TRACK_BIT_VERT, RAILTYPE_RAIL);
	other->track = TRACK_BIT_LEFT;
	CHECK(HasForeignConsistOnTile(mover, tile));
	other->track = TRACK_BIT_WORMHOLE;
	CHECK(HasForeignConsistOnTile(mover, tile, TRACK_RIGHT));
	other->track = TRACK_BIT_NONE;
	CHECK(HasForeignConsistOnTile(mover, tile, TRACK_RIGHT));
}

TEST_CASE_METHOD(TrainDecoupleFixture, "PBS reservation - a track conflicts only with the occupied geometry")
{
	AllocateMap(64, 64);
	const TileIndex tile = TileXY(20, 20);
	Train *mover = MakeTrain();
	mover->SetFrontEngine();
	mover->tile = tile;
	mover->owner = OWNER_NONE;
	Train *foreign = MakeTrain();
	foreign->SetFrontEngine();
	foreign->tile = tile;
	UpdateVehicleTileHash(foreign, false);
	auto cleanup = scope_guard([&] {
		UpdateVehicleTileHash(foreign, true);
		DeallocateMap();
	});

	for (Track requested = TRACK_BEGIN; requested < TRACK_END; requested++) {
		mover->track = TrackToTrackBits(requested);
		const Trackdir forward = TrackToTrackdir(requested);
		for (Trackdir direction : {forward, ReverseTrackdir(forward)}) {
			mover->direction = TrackdirToDirection(direction);
			REQUIRE(mover->GetVehicleTrackdir() == direction);
			for (Track occupied = TRACK_BEGIN; occupied < TRACK_END; occupied++) {
				const TrackBits occupied_bits = TrackToTrackBits(occupied);
				const TrackBits layout = mover->track | occupied_bits;
				MakeRailNormal(tile, OWNER_NONE, layout, RAILTYPE_RAIL);
				REQUIRE(TryReserveRailTrack(tile, requested));
				foreign->track = occupied_bits;
				const bool conflict = layout != TRACK_BIT_HORZ && layout != TRACK_BIT_VERT;
				CAPTURE(requested, direction, occupied);
				CHECK(FindForeignTrainOnReservation(mover) == (conflict ? foreign : nullptr));
				CHECK(HasForeignConsistOnTile(mover, tile, requested) == conflict);
			}
		}
	}

	MakeRailNormal(tile, OWNER_NONE, TRACK_BIT_X, RAILTYPE_RAIL);
	mover->track = TRACK_BIT_X;
	mover->direction = TrackdirToDirection(TRACKDIR_X_SW);
	REQUIRE(TryReserveRailTrack(tile, TRACK_X));
	for (TrackBits unknown : {TRACK_BIT_NONE, TRACK_BIT_WORMHOLE, TRACK_BIT_DEPOT}) {
		foreign->track = unknown;
		CHECK(FindForeignTrainOnReservation(mover) == (unknown == TRACK_BIT_DEPOT ? nullptr : foreign));
	}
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

TEST_CASE_METHOD(TrainDecoupleFixture, "Reversed articulated locomotives retain their cab artwork at the coupling joint")
{
	Train *a = MakeTrain(), *ax = MakeTrain(), *b = MakeTrain(), *bx = MakeTrain(), *by = MakeTrain(), *single = MakeTrain();
	for (auto [part, base] : {std::pair{ax, a}, std::pair{bx, b}, std::pair{by, b}}) {
		part->ClearEngine();
		part->SetArticulatedPart();
		part->SetUnitMain(base);
	}
	/* Two reversed units of different lengths, followed by a same-type single engine. */
	const std::array<Train *, 6> physical{by, bx, b, ax, a, single};
	const std::array<uint, 6> property_positions{2, 1, 0, 4, 3, 5};
	const std::array<uint, 6> sprite_positions{4, 3, 2, 1, 0, 5};
	for (size_t i = 1; i < physical.size(); ++i) physical[i - 1]->SetNext(physical[i]);
	for (size_t i = 0; i < physical.size(); ++i) {
		VehicleResolverObject resolver(engine->index, physical[i], VehicleResolverObject::WagonOverride::None);
		GetVariableExtra extra{};
		for (bool sprite : {true, false, true}) {
			resolver.self_scope.resolving_sprite = sprite;
			const uint32_t position = resolver.self_scope.GetVariable(0x41, 0, extra);
			const uint expected = sprite ? sprite_positions[i] : property_positions[i];
			CHECK(GB(position, 0, 8) == expected);
			CHECK(GB(position, 8, 8) == physical.size() - 1 - expected);
			CHECK(GB(position, 16, 8) == physical.size());
		}
	}
}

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
	SECTION("carried weight follows live load, transfer and unload within the same vehicle tick") {
		RVTransportSetVehicleTick(true);
		CHECK(RVTransportGetCarriedWeightTonnes(head) == tonnes + 4u);
		a->transported_weight++;
		CHECK(RVTransportGetCarriedWeightTonnes(tail) == tonnes + 5u);
		b->transported_host_part = other->index;
		CHECK(RVTransportGetCarriedWeightTonnes(head) == tonnes + 4u);
		c->rv_transport_flags = 0;
		CHECK(RVTransportGetCarriedWeightTonnes(head) == tonnes + 1u);
		RVTransportSetVehicleTick(false);
		a->transported_weight--;
		b->transported_host_part = head->index;
		c->rv_transport_flags = RVTF_TRANSPORTED;
		CHECK(RVTransportGetCarriedWeightTonnes(head) == tonnes + 4u);
	}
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

	/* The reverse index must answer exactly like the fallback pool scan. */
	RVTransportRebuildWeightIndex();
	CHECK(RVTransportValidateWeightIndex());
	CHECK(RVTransportGetConsistCargoAmount(head) == expected_head + 4);
	CHECK(RVTransportGetPartCarriedTonnes(head) == std::min<uint32_t>(tonnes + 1, UINT16_MAX));
	CHECK(RVTransportGetPartCarriedTonnes(tail) == 3);
	CHECK(RVTransportPartHoldsRoadVehicles(head));
	RVTransportResetWeightIndex();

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

TEST_CASE_METHOD(TrainDecoupleFixture, "Transport - carried weight index tracks link, relink and unlink")
{
	/* The index is a projection of the per-vehicle fields, maintained by
	 * RVTransportLinkCarried()/RVTransportUnlinkCarried(). It must answer the
	 * same as the fallback pool scan in every state. */

	struct IndexScope {
		IndexScope() { RVTransportRebuildWeightIndex(); }
		~IndexScope() { RVTransportResetWeightIndex(); }
	} index_scope;

	Train *part_a = MakeTrain(), *part_b = MakeTrain();
	Train *carried = MakeTrain(), *second = MakeTrain();

	/* Not carried yet: nothing is on either part. */
	CHECK(RVTransportGetPartCarriedTonnes(part_a) == 0);
	CHECK(!RVTransportPartHoldsRoadVehicles(part_a));

	carried->rv_transport_flags |= RVTF_TRANSPORTED;
	RVTransportLinkCarried(carried, part_a->index, 7);
	second->rv_transport_flags |= RVTF_TRANSPORTED;
	RVTransportLinkCarried(second, part_a->index, 5);

	CHECK(RVTransportGetPartCarriedTonnes(part_a) == 12);
	CHECK(RVTransportGetPartCarriedTonnes(part_b) == 0);
	CHECK(RVTransportPartHoldsRoadVehicles(part_a));
	CHECK(RVTransportValidateWeightIndex());

	/* Relink moves the contribution instead of duplicating it. */
	RVTransportLinkCarried(second, part_b->index, 5);
	CHECK(RVTransportGetPartCarriedTonnes(part_a) == 7);
	CHECK(RVTransportGetPartCarriedTonnes(part_b) == 5);
	CHECK(RVTransportValidateWeightIndex());

	/* Re-linking with a new weight replaces the old one. */
	RVTransportLinkCarried(carried, part_a->index, 3);
	CHECK(RVTransportGetPartCarriedTonnes(part_a) == 3);
	CHECK(RVTransportValidateWeightIndex());

	RVTransportUnlinkCarried(carried);
	RVTransportUnlinkCarried(second);
	CHECK(RVTransportGetPartCarriedTonnes(part_a) == 0);
	CHECK(RVTransportGetPartCarriedTonnes(part_b) == 0);
	CHECK(!RVTransportPartHoldsRoadVehicles(part_a));
	CHECK(RVTransportValidateWeightIndex());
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
	a->couple_claim_cost = 123;
	a->execute_schedule_stack = {0x00120034, 0x00560078};
	b->couple_claimant = a->index;
	b->couple_body_hold = true;
	b->wait_couple_acquired_slot = TraceRestrictSlotID{0x1234};
	a->split_partner = b->index;
	b->split_partner = a->index;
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
	CHECK(read32(4) == 50); // 4-byte count and two 23-byte records with the acquired slot and split partner.
	CHECK(read32(8) == 2);
	CHECK(read32(12) == 0x10001);
	CHECK(read32(16) == 0x20002);
	CHECK(read32(20) == VehicleID::Invalid().base());
	CHECK(read32(24) == 123);
	CHECK(chunk[28] == 0);
	CHECK(chunk[29] == 0xFF); CHECK(chunk[30] == 0xFF);
	CHECK(read32(31) == b->index.base());
	CHECK(read32(35) == 0x20002);
	CHECK(read32(39) == VehicleID::Invalid().base());
	CHECK(read32(43) == 0x10001);
	CHECK(chunk[51] == 1);
	CHECK(chunk[52] == 0x12); CHECK(chunk[53] == 0x34);
	CHECK(read32(54) == a->index.base());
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
	CHECK(GetFirstVehicleOnTile(carried->tile, VehicleType::Train) == carried);
	CHECK(ValidateVehicleTileHash(carried));
	CHECK(ValidateVehicleTileHash(carrier));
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
	low->couple_target = waiting->index;
	ClaimCoupleTarget(low, waiting, 0);
	CHECK(GetCoupleClaimant(waiting) == (strong->reverse_distance == 0 ? strong : low));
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
		/* A different test map must never inherit tile IDs queued for signal updates. */
		extern void ResetSignalUpdateSets();
		ResetSignalUpdateSets();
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
		GetExistingTraceRestrictProgram(input.tile, TRACK_X)->Execute(v, input, out);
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

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - the physical contact determines the joined ends")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_ORIGINAL});
	auto add_wagon = [&]() {
		Train *wagon = MakeTrain();
		wagon->ClearEngine();
		wagon->SetWagon();
		wagon->owner = _current_company;
		wagon->track = TRACK_BIT_X;
		return wagon;
	};
	const bool waiting_tail_first = GENERATE(false, true);
	Train *moving_end = add_wagon();
	moving->SetNext(moving_end);
	Train *waiting_end = add_wagon();
	Train *waiting_far = add_wagon();
	Train *waiting_head = waiting_tail_first ? waiting_far : waiting_end;
	Train *waiting_tail = waiting_tail_first ? waiting_end : waiting_far;
	waiting_head->SetNext(waiting);
	waiting->SetNext(waiting_tail);
	for (Train *part = waiting_head; part != nullptr; part = part->Next()) part->SetPrimary(waiting);
	for (Train *part = moving; part != nullptr; part = part->Next()) part->vehicle_flags.Set(VehicleFlag::DrivingBackwards);

	auto place = [&](Train *part, int x, Direction direction) {
		Place(part, x / TILE_SIZE);
		part->x_pos = x;
		part->direction = direction;
	};
	place(moving, 168, Direction::SW);
	place(moving_end, 176, Direction::NE);
	place(waiting_end, 184, waiting_tail_first ? Direction::SW : Direction::NE);
	place(waiting, 192, Direction::NE);
	place(waiting_far, 200, waiting_end->direction);
	REQUIRE(moving_end->Primary() == moving);
	REQUIRE(moving->GetMovingFront() == moving_end);
	REQUIRE(waiting_end->Primary() == waiting);

	SECTION("the nearby end is coupled even when the primaries face differently") {
		station->train_station = TileArea(waiting_end->tile, 2, 1);
		station->rect.BeforeAddTile(waiting_end->tile, StationRect::ADD_FORCE);
		MakeRailStation(waiting_end->tile, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		moving->couple_target = waiting_end->index;
		ClaimCoupleTarget(moving, waiting, 0);
		REQUIRE(GetCoupleClaimant(waiting) == moving);
		GroupStatistics::CountVehicle(moving, 1);
		GroupStatistics::CountVehicle(waiting, 1);
		REQUIRE(CheckTrainCollision(moving_end));
		CHECK(moving_end->Next() == waiting_end);
		CHECK(waiting_end->Previous() == moving_end);
		CHECK(waiting_end->direction == Direction::NE);
		CHECK(waiting_end->x_pos == 184);
		CHECK(waiting_end->x_pos - moving_end->x_pos == VEHICLE_LENGTH);
		CHECK(waiting_far->Primary() == moving);
		CHECK(moving->Last() == waiting_far);
	}
	SECTION("far or middle contact does not move the trains or complete the order") {
		CHECK_FALSE(HandleTrainCouplingContact(moving_end, waiting_far));
		place(waiting, 184, Direction::NE);
		CHECK_FALSE(HandleTrainCouplingContact(moving_end, waiting));
		CHECK(moving_end->Next() == nullptr);
		CHECK(waiting_head->Next() == waiting);
		CHECK(waiting->Next() == waiting_tail);
		CHECK(moving_end->x_pos == 176);
		CHECK(waiting_end->x_pos == 184);
		CHECK(waiting_far->x_pos == 200);
		CHECK(moving->current_order.IsType(OT_GOTO_COUPLE));
	}
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple - coupling holds keep the platform but do not reserve an exit")
{
	/* A real split allocates another train identity; the test does not load game settings. */
	AutoRestoreBackup max_trains(_settings_game.vehicle.max_trains, UnitID{8});
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_ORIGINAL});
	AutoRestoreBackup reserve_paths(_settings_game.pf.reserve_paths, true);
	AutoRestoreBackup service_at_station(_settings_game.vehicle.train_service_at_station, false);
	SavedRandomSeeds seeds;
	SaveRandomSeeds(&seeds);
	auto restore_random = scope_guard([&]() { RestoreRandomSeeds(seeds); });

	/* Two occupied platform tiles, with a free PBS exit in each direction. */
	const TileIndex rear_exit = TileXY(10, 10);
	const TileIndex front_exit = TileXY(13, 10);
	UnreserveRailTrack(rear_exit, TRACK_X);
	for (uint x = 13; x <= 16; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (const auto &[tile, td] : {std::pair{TileXY(9, 10), TRACKDIR_X_NE}, std::pair{TileXY(15, 10), TRACKDIR_X_SW}}) {
		SB(_m[tile].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile, SignalAlongTrackdir(td));
		SetSignalType(tile, TRACK_X, SignalType::Path);
	}
	const TileIndex rear_platform = TileXY(11, 10);
	station->train_station = TileArea(rear_platform, 2, 1);
	station->rect.BeforeAddTile(rear_platform, StationRect::ADD_FORCE);
	station->had_vehicle_of_type.Set(StationVehicleType::Train);
	MakeRailStation(rear_platform, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(rear_platform, TRACK_X));

	Station *away = Station::Create(TileXY(16, 10));
	away->owner = _current_company;
	away->facilities = {StationFacility::Train};
	away->train_station = TileArea(away->xy, 1, 1);
	away->rect.BeforeAddTile(away->xy, StationRect::ADD_FORCE);
	MakeRailStation(away->xy, _current_company, away->index, Axis::X, 0, RAILTYPE_RAIL);

	Train *front = moving;
	Train *rear = waiting;
	Place(front, 12);
	Place(rear, 11);
	front->x_pos -= 4;
	rear->x_pos += 4;
	rear->last_station_visited = StationID::Invalid();
	rear->current_order.Free();
	front->SetNext(rear);
	BindTrainPrimary(front, front);
	front->ConsistChanged(CCF_COUPLE);
	GroupStatistics::UpdateAfterLoad();

	Order arrival;
	arrival.MakeGoToStation(station->index);
	arrival.SetDecouple(ODF_DECOUPLE);
	arrival.SetWaitTimetabled(true);
	arrival.SetStopLocation(OrderStopLocation::FarEnd);
	Order split;
	split.MakeDecouple();
	split.SetNumDecouple(1);
	split.SetDecoupleFirstOrdersType(ODOF_KEEP_ORDERS_NO_LOAD);
	split.SetDecoupleSecondOrdersType(ODOF_LOAD_AND_WAIT);
	Order next;
	bool front_holds = false;
	SECTION("authored bare wait releases the old path and cannot reserve it again") {
		next.MakeWaitCouple();
		front_holds = true;
		for (uint x = 13; x <= 16; ++x) REQUIRE(TryReserveRailTrack(TileXY(x, 10), TRACK_X));
		SetSignalStateByTrackdir(TileXY(15, 10), TRACKDIR_X_SW, SignalState::Green);
	}
	SECTION("authored wait for another station can reserve the outbound path") {
		next.MakeWaitCouple();
		next.SetWaitCoupleStation(away->index);
	}
	SECTION("ordinary station order can reserve the outbound path") {
		next.MakeGoToStation(away->index);
	}

	OrderList *original = OrderList::Create(std::vector<Order>{arrival, split, next}, front);
	front->orders = original;
	front->primary_order = original->index;
	front->current_order = arrival;
	front->dest_tile = station->xy;
	REQUIRE(TrainFitStation(front));
	REQUIRE(GetDecoupleVehicleForCount(front, split.GetNumDecouple()) == rear);
	REQUIRE(GetFreeUnitNumber(VehicleType::Train, front->owner) != UINT16_MAX);
	REQUIRE(front->Tick()); // Synthetic arrival drives the actual split and starts loading.
	REQUIRE(front->Next() == nullptr);
	REQUIRE(front->Primary() == front);
	REQUIRE(rear->Primary() == rear);
	CHECK(front->decouple_part == 1);
	CHECK(rear->decouple_part == 2);
	CHECK(front->orders == original);
	REQUIRE(rear->orders != original);
	REQUIRE(front->current_order.GetType() == next.GetType());
	CHECK(front->current_order.GetDestination() == next.GetDestination());
	REQUIRE(rear->current_order.IsType(OT_LOADING));
	REQUIRE(station->loading_vehicles.size() == 1);
	CHECK(station->loading_vehicles.front() == rear);
	CHECK_FALSE(HasReservedTracks(rear_exit, TRACK_BIT_X));

	if (front_holds) {
		for (uint x = 13; x <= 16; ++x) CHECK_FALSE(HasReservedTracks(TileXY(x, 10), TRACK_BIT_X));
		CHECK(GetSignalStateByTrackdir(TileXY(15, 10), TRACKDIR_X_SW) == SignalState::Red);
		CHECK(TryPathReserveWithResultFlags(front, true, false) == TPRRF_NONE);
		CHECK_FALSE(front->flags.Test(VehicleRailFlag::Stuck));
	} else {
		CHECK((TryPathReserveWithResultFlags(front, true, false) & TPRRF_RESERVATION_OK) != 0);
	}
	CHECK(HasReservedTracks(front_exit, TRACK_BIT_X) == !front_holds);

	REQUIRE(rear->Tick());
	REQUIRE(rear->current_order.IsType(OT_LOADING));
	CHECK_FALSE(HasReservedTracks(rear_exit, TRACK_BIT_X));
	LoadUnloadStation(station, false);
	REQUIRE(rear->vehicle_flags.Test(VehicleFlag::LoadingFinished));
	REQUIRE(rear->Tick());
	REQUIRE(rear->current_order.IsType(OT_WAIT_COUPLE));
	CHECK_FALSE(rear->current_order.HasWaitCoupleStation());
	CHECK(rear->cur_implicit_order_index == 2); // The private inserted wait, not part 1's next order.
	CHECK(station->loading_vehicles.empty());
	CHECK(TryPathReserveWithResultFlags(rear, true, false) == TPRRF_NONE);
	CHECK_FALSE(rear->flags.Test(VehicleRailFlag::Stuck));
	CHECK_FALSE(HasReservedTracks(rear_exit, TRACK_BIT_X));
	CHECK(HasReservedTracks(front_exit, TRACK_BIT_X) == !front_holds);
	CHECK(HasStationReservation(station->xy));
	CHECK(HasStationReservation(rear_platform));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple PBS hold - proves a long platform and retries without changing an ambiguous prefix")
{
	const TileIndex signal = TileXY(11, 10);
	SB(_m[signal].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(signal, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(signal, TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(signal, TRACKDIR_X_SW, SignalState::Green);
	REQUIRE(TryReserveRailTrack(signal, TRACK_X));
	station->train_station = TileArea(station->xy, 9, 1);
	station->rect.BeforeAddTile(TileXY(20, 10), StationRect::ADD_FORCE);
	for (uint x = 13; x <= 20; ++x) {
		MakeRailStation(TileXY(x, 10), _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(TileXY(x, 10), TRACK_X));
	}
	Order wait;
	wait.MakeWaitCouple();
	moving->orders = OrderList::Create(std::vector<Order>{wait}, moving);
	moving->current_order = wait;
	SECTION("foreign train on a skipped tile") { Place(waiting, 17); }
	SECTION("foreign anchor behind the train") {
		REQUIRE(TryReserveRailTrack(TileXY(9, 10), TRACK_X));
		Place(waiting, 9);
	}

	REQUIRE(moving->Tick());
	CHECK_FALSE(moving->couple_body_hold);
	CHECK(GetSignalStateByTrackdir(signal, TRACKDIR_X_SW) == SignalState::Green);
	for (uint x = 10; x <= 20; ++x) CHECK(HasReservedTracks(TileXY(x, 10), TRACK_BIT_X));

	Place(waiting, 25);
	REQUIRE(moving->Tick());
	CHECK(moving->couple_body_hold);
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
	CHECK(GetSignalStateByTrackdir(signal, TRACKDIR_X_SW) == SignalState::Red);
	for (uint x = 11; x <= 20; ++x) CHECK_FALSE(HasReservedTracks(TileXY(x, 10), TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple PBS hold - unrelated parallel rail on the same tile is not occupancy")
{
	const TileIndex curves = TileXY(11, 10);
	const Trackdir routed = TrackEnterdirToTrackdir(TRACK_UPPER, DiagDirection::SW);
	REQUIRE(IsValidTrackdir(routed));
	const TileIndex end = TileAddByDiagDir(curves, TrackdirToExitdir(routed));
	MakeRailNormal(curves, _current_company, TRACK_BIT_HORZ, RAILTYPE_RAIL);
	MakeRailNormal(end, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(curves, TRACK_LOWER));
	REQUIRE(TryReserveRailTrack(curves, TRACK_UPPER));
	REQUIRE(TryReserveRailTrack(end, TRACK_Y));
	Place(waiting, 11);
	waiting->track = TRACK_BIT_LOWER;
	CHECK(TryReleaseTrainReservationForHold(moving));
	CHECK(GetReservedTrackbits(curves) == TRACK_BIT_LOWER);
	CHECK_FALSE(HasReservedTracks(end, TRACK_BIT_Y));
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple PBS hold - proves both bridge ramps and preserves occupied spans")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const TileIndex entrance = TileXY(12, 10), exit = TileXY(17, 10), beyond = TileXY(18, 10);
	Place(waiting, 25);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 13; x < 17; ++x) SetBridgeMiddle(TileXY(x, 10), Axis::X);
	MakeRailNormal(beyond, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	const bool simulated = GENERATE(false, true);
	if (simulated) {
		SetTunnelBridgeSignalSimulationEntrance(entrance);
		SetTunnelBridgeSignalSimulationExit(exit);
		SetTunnelBridgePBS(exit, true);
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
		SetTunnelBridgeExitSignalState(exit, SignalState::Green);
	}
	for (TileIndex tile : {TileXY(11, 10), entrance, exit, beyond}) REQUIRE(TryReserveRailTrack(tile, TRACK_X));

	SECTION("the reservation is free of foreign trains") {
		CHECK(TryReleaseTrainReservationForHold(moving));
		for (TileIndex tile : {TileXY(11, 10), entrance, exit, beyond}) CHECK_FALSE(HasReservedTracks(tile, TRACK_BIT_X));
		if (simulated) {
			CHECK(GetTunnelBridgeEntranceSignalState(entrance) == SignalState::Green);
			CHECK(GetTunnelBridgeExitSignalState(exit) == SignalState::Red);
		}
	}
	SECTION("a train indexed at the entrance occupies the middle of the span") {
		Place(waiting, 12);
		waiting->track = TRACK_BIT_WORMHOLE;
		waiting->x_pos = 15 * TILE_SIZE + 8;
		CHECK_FALSE(TryReleaseTrainReservationForHold(moving));
		for (TileIndex tile : {TileXY(11, 10), entrance, exit, beyond}) CHECK(HasReservedTracks(tile, TRACK_BIT_X));
		if (simulated) CHECK(GetTunnelBridgeExitSignalState(exit) == SignalState::Green);
	}
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Station departure must fit beyond the points at a queued simulated entrance")
{
	const TileIndex entrance = TileXY(18, 10), exit = TileXY(24, 10), points = TileXY(14, 10);
	Place(moving, 12);
	for (uint x = 13; x < 18; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(points, _current_company, TRACK_BIT_X | TRACK_BIT_Y, RAILTYPE_RAIL);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 19; x < 24; ++x) SetBridgeMiddle(TileXY(x, 10), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 3);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Red);
	Place(waiting, 18);
	waiting->track = TRACK_BIT_WORMHOLE;
	waiting->x_pos += TILE_SIZE;

	moving->gcache.cached_total_length = 3 * TILE_SIZE;
	CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	moving->gcache.cached_total_length++;
	CHECK_FALSE(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	CHECK(GetReservedTrackbits(points) == TRACK_BIT_NONE);
	SECTION("without crossing points the train may queue") {
		MakeRailNormal(points, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	}
	SECTION("the longer train can depart when the leading train clears") {
		Place(waiting, 25);
		waiting->track = TRACK_BIT_X;
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
		CHECK(IsWaitingPositionFree(moving, entrance, TRACKDIR_X_SW, true));
	}
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple PBS hold - a waypoint successor holds before moving or reserving")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_ORIGINAL});
	AutoRestoreBackup reserve_paths(_settings_game.pf.reserve_paths, true);
	Place(waiting, 25);
	SetRailStationReservation(station->xy, false);
	Waypoint *waypoint = Waypoint::Create(moving->tile);
	waypoint->owner = _current_company;
	waypoint->facilities = {StationFacility::Train};
	waypoint->train_station = TileArea(waypoint->xy, 1, 1);
	waypoint->rect.BeforeAddTile(waypoint->xy, StationRect::ADD_FORCE);
	MakeRailWaypoint(waypoint->xy, _current_company, waypoint->index, Axis::X, 0, RAILTYPE_RAIL);
	const TileIndex exit = TileXY(11, 10);
	REQUIRE(TryReserveRailTrack(moving->tile, TRACK_X));
	REQUIRE(TryReserveRailTrack(exit, TRACK_X));
	Order arrival;
	arrival.MakeGoToWaypoint(waypoint->index);
	const bool stopping = GENERATE(false, true);
	if (stopping) arrival.SetWaypointFlags({OrderWaypointFlag::Stop});
	Order wait;
	wait.MakeWaitCouple();
	moving->orders = OrderList::Create(std::vector<Order>{arrival, wait}, moving);
	moving->current_order = arrival;
	if (stopping) moving->current_order.MakeWaiting();
	moving->dest_tile = waypoint->xy;
	const int original_x = moving->x_pos;
	REQUIRE(moving->Tick());
	CHECK(moving->current_order.IsType(OT_WAIT_COUPLE));
	CHECK(moving->x_pos == original_x);
	CHECK(moving->cur_speed == 0);
	CHECK_FALSE(moving->flags.Test(VehicleRailFlag::LeavingStation));
	CHECK_FALSE(HasReservedTracks(exit, TRACK_BIT_X));
	CHECK(HasReservedTracks(waypoint->xy, TRACK_BIT_X));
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

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a restricted blocker miss does not delay a live match")
{
	ClearCoupleSearchLastFail();
	auto clear_failures = scope_guard([]() { ClearCoupleSearchLastFail(); });
	moving->current_order.SetCoupleRejectSlower(true);
	waiting->vcache.cached_max_speed = 160;
	CHECK_FALSE(TryPathReserve(moving));
	CHECK(moving->couple_target == VehicleID::Invalid());

	/* Still the same tick, but the blocked-tile search now has a valid partner. */
	waiting->vcache.cached_max_speed = 120;
	REQUIRE(TryPathReserve(moving));
	CHECK(GetCoupleClaimant(waiting) == moving);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - a failing first blocker does not hide another waiting consist")
{
	ClearCoupleSearchLastFail();
	Train *second = MakeTrain();
	second->SetFrontEngine();
	second->owner = waiting->owner;
	second->track = waiting->track;
	second->direction = waiting->direction;
	second->railtypes = waiting->railtypes;
	second->compatible_railtypes = waiting->compatible_railtypes;
	second->gcache.cached_total_length = VEHICLE_LENGTH;
	second->current_order.AssignOrder(waiting->current_order);
	second->last_station_visited = station->index;
	Place(second, 12);

	/* Make whichever blocker appears first in the tile hash unsuitable. */
	Train *first_on_tile = nullptr;
	for (Train *part : VehiclesOnTile<VehicleType::Train>(waiting->tile)) {
		first_on_tile = part;
		break;
	}
	REQUIRE((first_on_tile == waiting || first_on_tile == second));
	Train *target = first_on_tile == waiting ? second : waiting;
	waiting->vcache.cached_max_speed = 120;
	second->vcache.cached_max_speed = 120;
	SECTION("ineligible first blocker") {
		moving->current_order.SetCoupleRejectSlower(true);
		first_on_tile->vcache.cached_max_speed = 160;
	}
	SECTION("equal candidates are ranked by stable vehicle ID") {
		target = waiting->index < second->index ? waiting : second;
	}
	Train *other = target == waiting ? second : waiting;
	const TileIndex approach = TileXY(11, 10);
	REQUIRE_FALSE(HasReservedTracks(approach, TRACK_BIT_X));
	/* Equal positions make neither train strictly ahead of the selected
	 * contact end. A reservation up to the tile before the platform is valid. */
	REQUIRE(TryPathReserve(moving));
	CHECK(moving->couple_target == target->index);
	CHECK(GetCoupleClaimant(target) == moving);
	CHECK(GetCoupleClaimant(other) == nullptr);
	CHECK(GetRailReservationTrackBits(approach) == TRACK_BIT_X);
	CHECK(HasStationReservation(station->xy));

	/* Put the other body between the mover and its partner, without changing
	 * the tile hash or the reservation bits. The occupied platform is no
	 * longer a free waiting position even though the partner is still claimed. */
	REQUIRE(IsWaitingPositionFree(moving, station->xy, TRACKDIR_X_SW));
	other->x_pos -= 4;
	CHECK_FALSE(IsWaitingPositionFree(moving, station->xy, TRACKDIR_X_SW));
	CHECK(GetCoupleClaimant(target) == moving);
	CHECK(HasStationReservation(station->xy));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail YAPF - stale destinations fail without reserving a fallback")
{
	const TileIndex next = TileXY(11, 10);
	const StationID missing{123};
	REQUIRE_FALSE(BaseStation::IsValidID(missing));
	moving->dest_tile = station->xy;
	SECTION("removed station") { moving->current_order.MakeGoToStation(missing); }
	SECTION("station with no rail facilities") {
		moving->current_order.MakeGoToStation(station->index);
		station->train_station = {};
	}
	SECTION("removed waypoint") { moving->current_order.MakeGoToWaypoint(missing); }
	SECTION("a cached depot tile now contains a station") { moving->current_order.MakeGoToDepot(DepotID{123}, {}); }
	SECTION("fixed depot has no tile") {
		moving->current_order.MakeGoToDepot(DepotID{123}, {});
		moving->dest_tile = INVALID_TILE;
	}

	bool found = true;
	PBSTileInfo target(next, TRACKDIR_X_SW, true);
	TileIndex dest = next;
	/* The caller may get a first-track fallback, but no found path or target. */
	YapfTrainChooseTrack(moving, next, DiagDirection::SW, TRACK_BIT_X, found, true, &target, &dest);
	CHECK_FALSE(found);
	CHECK(target.tile == INVALID_TILE);
	CHECK_FALSE(target.okay);
	CHECK(dest == INVALID_TILE);
	CHECK_FALSE(HasReservedTracks(next, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail YAPF - station probes reject missing rail destinations before searching")
{
	const StationID missing{123};
	REQUIRE_FALSE(Station::IsValidID(missing));
	CHECK_FALSE(YapfTrainCanReachStation(moving, moving->tile, TRACKDIR_X_SW, missing));
	station->train_station = {};
	uint nodes = 17;
	CHECK_FALSE(YapfTrainCanReachStationBounded(moving, moving->tile, TRACKDIR_X_SW, station->index, 64, nodes));
	CHECK(nodes == 0);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple - a pending trailer cannot adopt or release a shared reservation")
{
	moving->flags.Set(VehicleRailFlag::SameDirDecouplePending);
	REQUIRE(TryReserveRailTrack(TileXY(11, 10), TRACK_X));
	CHECK_FALSE(TryPathReserve(moving));
	FreeTrainTrackReservation(moving);
	CHECK(HasReservedTracks(TileXY(11, 10), TRACK_BIT_X));
	CHECK(HasStationReservation(station->xy));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Decouple - older reserved exits need a unique occupied anchor")
{
	for (uint x = 13; x <= 16; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	Place(moving, 12);
	UnreserveRailTrack(TileXY(10, 10), TRACK_X);
	const TileIndex exit = TileXY(13, 10);
	const TileIndex end = TileXY(15, 10);
	Place(waiting, 16);
	moving->flags.Set(VehicleRailFlag::SameDirDecouplePending);
	for (uint x = 13; x <= 15; ++x) REQUIRE(TryReserveRailTrack(TileXY(x, 10), TRACK_X));

	bool exclusively_ours = true;
	SECTION("the path is continuous and the other train is beyond it") {}
	SECTION("the first-direction lookup misses a foreign train on the other end") {
		Place(waiting, 15);
		waiting->direction = Direction::NE;
		REQUIRE(GetTrainForReservation(exit, TRACK_X) == moving);
		exclusively_ours = false;
	}
	SECTION("a reservation disconnected from our platform is not ours") {
		SetRailStationReservation(station->xy, false);
		exclusively_ours = false;
	}

	CHECK(HasExclusiveSplitDepartureReservation(moving, exit) == exclusively_ours);
	CHECK(HasReservedTracks(exit, TRACK_BIT_X));
	CHECK(HasReservedTracks(end, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail bridge release uses real occupancy and keeps both ends together")
{
	const TileIndex entrance = TileXY(11, 10), exit = TileXY(14, 10);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	SetBridgeMiddle(TileXY(12, 10), Axis::X);
	SetBridgeMiddle(TileXY(13, 10), Axis::X);
	REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	REQUIRE(TryReserveRailTrack(exit, TRACK_X));
	/* The waiting train below the bridge is not in the way. A wormhole
	 * vehicle at the same map coordinates, indexed at the ramp, is. */
	Train *crossing = MakeTrain();
	crossing->track = TRACK_BIT_WORMHOLE;
	Place(crossing, 11);
	crossing->x_pos += TILE_SIZE;
	CHECK_FALSE(TryClearUnsignalledRailTunnelBridgeReservation(entrance));
	CHECK(HasReservedTracks(entrance, TRACK_BIT_X));
	CHECK(HasReservedTracks(exit, TRACK_BIT_X));
	SECTION("release when the last vehicle leaves") {
		CHECK(TryClearUnsignalledRailTunnelBridgeReservation(exit, crossing));
	}
	SECTION("forward release ignores surface traffic under the bridge") {
		UpdateVehicleTileHash(crossing, true);
		FreeTrainTrackReservation(moving);
	}
	CHECK_FALSE(HasReservedTracks(entrance, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(exit, TRACK_BIT_X));
	CHECK(HasStationReservation(station->xy));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail reservation ownership checks the actual track at a curved bridge exit")
{
	const TileIndex entrance = TileXY(11, 10), exit = TileXY(14, 10);
	const auto curve = FindFirstTrack(DiagdirReachesTracks(DiagDirection::SW) & ~TRACK_BIT_X);
	const auto curve_td = TrackEnterdirToTrackdir(curve, DiagDirection::SW);
	const auto out = TrackdirToExitdir(curve_td);
	const auto road = TileAddByDiagDir(exit, out);
	const auto further = TileAddByDiagDir(road, out);
	const auto road_track = DiagDirToDiagTrack(out);
	const auto curve_bits = TrackToTrackBits(curve);
	const auto other_bits = (curve_bits & TRACK_BIT_HORZ) ? TRACK_BIT_HORZ : TRACK_BIT_VERT;
	const auto bypass_bits = other_bits & ~curve_bits;
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup track_edit(_settings_game.vehicle.track_edit_ignores_realistic_braking, false);
	UnreserveRailTrack(moving->tile, TRACK_X);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	SetCustomBridgeHeadTrackBits(exit, curve_bits | bypass_bits);
	SetBridgeMiddle(TileXY(12, 10), Axis::X);
	SetBridgeMiddle(TileXY(13, 10), Axis::X);
	MakeRailNormal(road, _current_company, TrackToTrackBits(road_track), RAILTYPE_RAIL);
	MakeRailNormal(further, _current_company, TrackToTrackBits(road_track), RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	REQUIRE(TryReserveRailTrack(exit, curve));
	REQUIRE(TryReserveRailTrack(road, road_track));
	REQUIRE(TryReserveRailTrack(further, road_track));

	Place(waiting, 14);
	waiting->track = bypass_bits;
	CHECK(GetTrainForReservation(road, road_track) == nullptr);

	Place(moving, 14);
	moving->track = curve_bits;
	moving->direction = TrackdirToDirection(curve_td);
	moving->cur_speed = 30;
	moving->tcache.cached_tflags |= TCF_RL_BRAKING;
	CHECK(GetTrainForReservation(road, road_track) == moving);
	CHECK(GetTrainForReservation(further, road_track) == moving);
	CHECK(CmdRemoveSingleRail({}, road, road_track).Failed());
	CHECK(HasReservedTracks(road, TrackToTrackBits(road_track)));
	CHECK(HasReservedTracks(further, TrackToTrackBits(road_track)));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail wrecks do not release a path from an invalid moving track")
{
	UnreserveRailTrack(moving->tile, TRACK_X);
	moving->track = TRACK_BIT_Y;
	moving->direction = Direction::SE;
	const TileIndex other = TileXY(10, 11);
	MakeRailNormal(other, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(other, TRACK_Y));
	CHECK(moving->Crash() >= 2);
	CHECK(HasReservedTracks(other, TRACK_BIT_Y));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail wrecks ignore a vehicle track missing from the map")
{
	const TileIndex junction = TileXY(11, 10);
	MakeRailNormal(junction, _current_company, TRACK_BIT_X | TRACK_BIT_LOWER | TRACK_BIT_RIGHT, RAILTYPE_RAIL);
	Train *stale = MakeTrain();
	stale->owner = moving->owner;
	stale->track = TRACK_BIT_Y;
	stale->direction = Direction::SE;
	moving->SetNext(stale);
	Place(stale, 11);

	TrackBits retained = TRACK_BIT_LOWER;
	bool valid_tail = false;
	SECTION("an unrelated reservation is left alone") {
		REQUIRE(TryReserveRailTrack(junction, TRACK_LOWER));
	}
	SECTION("removing a valid wagon does not re-reserve a stale neighbour's track") {
		Train *tail = MakeTrain();
		tail->owner = moving->owner;
		tail->track = TRACK_BIT_X;
		tail->direction = Direction::SW;
		stale->SetNext(tail);
		Place(tail, 11);
		REQUIRE(TryReserveRailTrack(junction, TRACK_X));
		retained = TRACK_BIT_NONE;
		valid_tail = true;
	}

	CHECK(moving->Crash() >= 2);
	REQUIRE(stale->vehstatus.Test(VehState::Crashed));
	CHECK(GetReservedTrackbits(junction) == retained);
	CHECK_FALSE(HasReservedTracks(moving->tile, TRACK_BIT_X));

	moving->ReserveTrackUnderConsist();
	CHECK(GetReservedTrackbits(junction) == (valid_tail ? TRACK_BIT_X : retained));
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));

	moving->crash_anim_pos = 4439;
	moving->tick_counter = 0;
	if (valid_tail) {
		REQUIRE(moving->Tick());
		CHECK(stale->Next() == nullptr);
		CHECK(GetReservedTrackbits(junction) == retained);
	}
	REQUIRE(moving->Tick());
	CHECK(moving->Next() == nullptr);
	CHECK(GetReservedTrackbits(junction) == retained);

	const TileIndex front_tile = moving->tile;
	CHECK_FALSE(moving->Tick());
	CHECK_FALSE(HasReservedTracks(front_tile, TRACK_BIT_X));
	CHECK(GetReservedTrackbits(junction) == retained);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Rail wrecks release unsignalled tunnel and bridge ends together")
{
	const bool tunnel = GENERATE(false, true);
	const TileIndex entrance = TileXY(11, 10), exit = TileXY(14, 10);
	auto clear_tunnels = scope_guard([&]() { if (tunnel) _tunnel_pool.CleanPool(); });
	if (tunnel) {
		const Tunnel *span = Tunnel::Create(entrance, exit, 0, false);
		MakeRailTunnel(entrance, _current_company, span->index, DiagDirection::SW, RAILTYPE_RAIL);
		MakeRailTunnel(exit, _current_company, span->index, DiagDirection::NE, RAILTYPE_RAIL);
	} else {
		MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
		MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
		SetBridgeMiddle(TileXY(12, 10), Axis::X);
		SetBridgeMiddle(TileXY(13, 10), Axis::X);
	}
	/* The initial fixture train stands immediately outside the entrance;
	 * remove its reservation so this crossing has no attached approach. */
	UnreserveRailTrack(moving->tile, TRACK_X);
	Train *wreck = MakeTrain();
	wreck->owner = _current_company;
	wreck->track = TRACK_BIT_WORMHOLE;
	wreck->vehstatus.Set(VehState::Crashed);
	wreck->crash_anim_pos = 4439;
	wreck->tick_counter = 0;
	Place(wreck, 11);
	wreck->x_pos += TILE_SIZE;

	bool keep = false;
	bool near_reserved = true;
	SECTION("both ends are clear even with a train on the projected surface tile") {}
	SECTION("a legacy reservation remains only at the opposite end") { near_reserved = false; }
	SECTION("another train still occupies the opposite end of the crossing") {
		Place(waiting, 14);
		waiting->track = TRACK_BIT_WORMHOLE;
		waiting->x_pos -= TILE_SIZE;
		keep = true;
	}
	SECTION("an attached foreign approach still reserves the crossing") {
		MakeRailNormal(TileXY(15, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		Place(waiting, 15);
		waiting->direction = Direction::NE;
		REQUIRE(TryReserveRailTrack(waiting->tile, TRACK_X));
		keep = true;
	}
	if (near_reserved) REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	REQUIRE(TryReserveRailTrack(exit, TRACK_X));

	CHECK_FALSE(wreck->Tick());
	CHECK(HasReservedTracks(entrance, TRACK_BIT_X) == (keep && near_reserved));
	CHECK(HasReservedTracks(exit, TRACK_BIT_X) == keep);
	CHECK(HasStationReservation(station->xy));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Detached bridge reservation repair preserves live paths")
{
	const TileIndex entrance = TileXY(12, 10), exit = TileXY(15, 10);
	const TileIndex approach = TileXY(11, 10), below = TileXY(13, 10);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	MakeRailNormal(below, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	SetBridgeMiddle(below, Axis::X);
	SetBridgeMiddle(TileXY(14, 10), Axis::X);
	Place(waiting, 25);

	bool keep = false;
	const bool from_exit = GENERATE(false, true);
	const TileIndex reserved = from_exit ? exit : entrance;
	const TileIndex other = from_exit ? entrance : exit;
	REQUIRE(TryReserveRailTrack(reserved, TRACK_X));
	SECTION("empty bridge with no attached path") {}
	SECTION("a train on the crossing at ground level does not occupy the bridge") {
		Place(waiting, 13);
		waiting->track = TRACK_BIT_Y;
		REQUIRE(TryReserveRailTrack(below, TRACK_Y));
	}
	SECTION("bridge occupied by a wagon indexed at either end") {
		Place(waiting, TileX(other));
		waiting->track = TRACK_BIT_WORMHOLE;
		keep = true;
	}
	SECTION("entry ramp occupied with the span empty") {
		Place(waiting, TileX(reserved));
		waiting->track = TRACK_BIT_X;
		keep = true;
	}
	SECTION("exit ramp occupied with the span empty") {
		Place(waiting, TileX(other));
		waiting->track = TRACK_BIT_X;
		keep = true;
	}
	SECTION("connected PBS approach") {
		const TileIndex attached = from_exit ? TileXY(16, 10) : approach;
		MakeRailNormal(attached, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(attached, TRACK_X));
		keep = true;
	}
	SECTION("complete reservation") {
		REQUIRE(TryReserveRailTrack(other, TRACK_X));
		keep = true;
	}
	SECTION("bridge with simulated signals") {
		SetTunnelBridgeSignalSimulationEntrance(entrance);
		SetTunnelBridgeSignalSimulationExit(exit);
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Red);
		keep = true;
	}
	SECTION("clear one-way bridge with a disconnected entrance reservation") {
		SetTunnelBridgeSignalSimulationEntrance(entrance);
		SetTunnelBridgeSignalSimulationExit(exit);
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
		keep = from_exit;
	}
	SECTION("green one-way entrance with an attached reservation") {
		SetTunnelBridgeSignalSimulationEntrance(entrance);
		SetTunnelBridgeSignalSimulationExit(exit);
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
		MakeRailNormal(approach, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(approach, TRACK_X));
		keep = true;
	}
	SECTION("green one-way entrance with an occupied span") {
		SetTunnelBridgeSignalSimulationEntrance(entrance);
		SetTunnelBridgeSignalSimulationExit(exit);
		SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
		Place(waiting, TileX(entrance));
		waiting->track = TRACK_BIT_WORMHOLE;
		keep = true;
	}

	const bool other_reserved = HasAcrossBridgeReservation(other);
	const auto ground_reserved = GetReservedTrackbits(below);
	CHECK(TryClearDetachedRailBridgeReservation(reserved) == !keep);
	CHECK(HasAcrossBridgeReservation(reserved) == keep);
	CHECK(HasAcrossBridgeReservation(other) == other_reserved);
	CHECK_FALSE(TryClearDetachedRailBridgeReservation(other));
	CHECK(GetReservedTrackbits(below) == ground_reserved);
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Releasing a train path clears its detached bridge ramp")
{
	const TileIndex signal = TileXY(11, 10), entrance = TileXY(12, 10), exit = TileXY(15, 10);
	Place(waiting, 25);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	SetBridgeMiddle(TileXY(13, 10), Axis::X);
	SetBridgeMiddle(TileXY(14, 10), Axis::X);
	SB(_m[signal].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(signal, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(signal, TRACK_X, SignalType::PathOneWay);
	REQUIRE(TryReserveRailTrackdir(moving, signal, TRACKDIR_X_SW));
	REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	REQUIRE_FALSE(HasAcrossBridgeReservation(exit));

	FreeTrainTrackReservation(moving);

	CHECK(GetSignalStateByTrackdir(signal, TRACKDIR_X_SW) == SignalState::Red);
	CHECK_FALSE(HasReservedTracks(signal, TRACK_BIT_X));
	CHECK_FALSE(HasAcrossBridgeReservation(entrance));
	CHECK_FALSE(HasAcrossBridgeReservation(exit));
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
}

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "PBS retries a one-way bridge after rolling back its disconnected approach")
{
	const TileIndex signal = TileXY(11, 10), approach = TileXY(12, 10);
	const TileIndex entrance = TileXY(13, 10), exit = TileXY(17, 10);
	UnreserveRailTrack(waiting->tile, TRACK_X);
	Place(waiting, 25);
	moving->current_order.MakeDummy();
	MakeRailNormal(approach, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailBridgeRamp(entrance, _current_company, 0, DiagDirection::SW, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(exit, _current_company, 0, DiagDirection::NE, RAILTYPE_RAIL, false);
	for (uint x = 14; x < 17; ++x) SetBridgeMiddle(TileXY(x, 10), Axis::X);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
	SB(_m[signal].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(signal, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(signal, TRACK_X, SignalType::PathOneWay);
	SetSignalStateByTrackdir(signal, TRACKDIR_X_SW, SignalState::Red);
	REQUIRE(TryReserveRailTrack(entrance, TRACK_X));
	REQUIRE_FALSE(HasAcrossBridgeReservation(exit));
	REQUIRE_FALSE(HasReservedTracks(approach, TRACK_BIT_X));

	bool succeeds = true;
	SECTION("disconnected entrance over a clear bridge") {}
	SECTION("another train still occupies the bridge") {
		Place(waiting, 13);
		waiting->track = TRACK_BIT_WORMHOLE;
		succeeds = false;
	}
	SECTION("the far ramp is still reserved") {
		REQUIRE(TryReserveRailTrack(exit, TRACK_X));
		succeeds = false;
	}

	CHECK(TryPathReserve(moving, true, false) == succeeds);
	CHECK(GetSignalStateByTrackdir(signal, TRACKDIR_X_SW) == (succeeds ? SignalState::Green : SignalState::Red));
	CHECK(HasReservedTracks(approach, TRACK_BIT_X) == succeeds);
	CHECK(HasAcrossBridgeReservation(entrance));
	CHECK(HasReservedTracks(moving->tile, TRACK_BIT_X));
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
	REQUIRE(FindForeignTrainOnReservation(moving) == rear);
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

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - direction preflight observes live target conditions without caching")
{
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

TEST_CASE_METHOD(CoupleBlockingPartnerFixture, "Couple - unchanged blocked orders use native reservation retry cadence")
{
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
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
	AutoRestoreBackup<uint8_t> backoff(_settings_game.pf.path_backoff_interval, 20);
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
	SECTION("zero retry setting is safe") { _settings_game.pf.path_backoff_interval = 0; expected = true; }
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

TEST_CASE_METHOD(CouplePowerFixture, "Couple - other half required, other criteria still apply")
{
	auto check = [&](Train *moving) { return GetCoupleCandidateResult(moving, moving->current_order, waiting, waiting->tile, false); };
	REQUIRE_FALSE(waiting->current_order.RequiresSplitPartner());
	waiting->current_order.SetRequiresSplitPartner(true);
	CHECK(check(low) == CoupleCandidateResult::WaitSplitPartner);
	waiting->split_partner = low->index;
	low->split_partner = waiting->index;
	CHECK(check(strong) == CoupleCandidateResult::WaitSplitPartner);
	CHECK(check(low) == CoupleCandidateResult::Valid);
	waiting->current_order.SetWaitCouplePowerMode(WaitCouplePowerMode::Greater);
	waiting->current_order.SetWaitCouplePowerValue(1500);
	CHECK(check(low) == CoupleCandidateResult::WaitPartnerPower);
	low->ClearSplitPartner();
	CHECK(waiting->split_partner == VehicleID::Invalid());
	CHECK(check(low) == CoupleCandidateResult::WaitSplitPartner);
	waiting->current_order.SetRequiresSplitPartner(false);
	CHECK(check(strong) == CoupleCandidateResult::Valid);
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

TEST_CASE_METHOD(AutomaticYieldFixture, "Underground signal programs - independent layers and native management commands")
{
	const auto tile = TileXY(33, 10);
	const auto surface = GetExistingTraceRestrictProgram(tile, TRACK_X);
	const auto owner = _current_company.base();
	const auto heads = static_cast<uint16_t>(TrackdirToTrackdirBits(TRACKDIR_X_SW));
	for (const int16_t level : {-1, -3}) {
		REQUIRE(_buried_tracks.try_emplace({level, tile}, BuriedTrack{tile, level, 0, TRACK_BIT_X, owner, DiagDirection::Invalid, heads}).second);
	}
	const auto cleanup = scope_guard([&] {
		for (const int16_t level : {-1, -3}) {
			auto &rail = _buried_tracks.at({level, tile});
			RemoveBuriedSignalProgram(rail, TRACK_X);
			_buried_tracks.erase({level, tile});
		}
	});
	const auto at = [&](int level) { return GetBuriedSignalProgram(_buried_tracks.at({level, tile}), TRACK_X); };
	const auto manage = [&](int16_t level, TraceRestrictMgmtDoCommandType mode, int16_t source = INT16_MIN) {
		return CmdManageLayeredSignal(DoCommandFlag::Execute, tile, level, TRACK_X, mode, tile, source, TRACK_X);
	};
	TraceRestrictInstructionItem deny{};
	deny.SetType(TRIT_PF_DENY);
	REQUIRE(CmdProgramBuriedSignal({}, tile, -1, TRACK_X, TRDCT_INSERT_ITEM, 0, deny.base(), "").Succeeded());
	CHECK(at(-1) == nullptr);
	REQUIRE(CmdProgramBuriedSignal(DoCommandFlag::Execute, tile, -1, TRACK_X, TRDCT_INSERT_ITEM, 0, deny.base(), "").Succeeded());
	REQUIRE(at(-1) != nullptr);
	CHECK(at(-3) == nullptr);
	CHECK(GetExistingTraceRestrictProgram(tile, TRACK_X) == surface);

	REQUIRE(manage(-3, TRMDCT_PROG_COPY, -1).Succeeded());
	REQUIRE(at(-3) != nullptr);
	CHECK(at(-3) != at(-1));
	CHECK(at(-3)->items == at(-1)->items);

	REQUIRE(manage(-3, TRMDCT_PROG_SHARE, -1).Succeeded());
	CHECK(at(-1) == at(-3));
	CHECK(at(-1)->GetReferenceCount() == 2);
	TraceRestrictInstructionItem penalty{};
	penalty.SetType(TRIT_PF_PENALTY);
	penalty.SetValue(6000);
	REQUIRE(CmdProgramBuriedSignal(DoCommandFlag::Execute, tile, -3, TRACK_X, TRDCT_MODIFY_ITEM, 0, penalty.base(), "").Succeeded());
	CHECK(at(-1)->items.front().base() == penalty.base());
	REQUIRE(manage(-3, TRMDCT_PROG_UNSHARE).Succeeded());
	CHECK(at(-3) != at(-1));
	REQUIRE(manage(-3, TRMDCT_PROG_COPY_APPEND, -1).Succeeded());
	CHECK(at(-3)->GetInstructionCount() == 2);
	REQUIRE(manage(-3, TRMDCT_PROG_RESET).Succeeded());
	CHECK(at(-3) == nullptr);
	CHECK(at(-1)->GetInstructionCount() == 1);

	REQUIRE(manage(INT16_MIN, TRMDCT_PROG_SHARE, -1).Succeeded());
	CHECK(GetExistingTraceRestrictProgram(tile, TRACK_X) == at(-1));
	REQUIRE(manage(-1, TRMDCT_PROG_RESET).Succeeded());
	CHECK(at(-1) == nullptr);
	const auto *retained = GetExistingTraceRestrictProgram(tile, TRACK_X);
	REQUIRE(retained != nullptr);
	CHECK(retained->items.front().base() == penalty.base());
	CHECK(retained->GetReferenceCount() == 1);
	CHECK(manage(-2, TRMDCT_PROG_RESET).Failed());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Underground signal programs - a buried clear instruction leaves the surface yield membership intact")
{
	const auto tile = TileXY(27, 10);
	const auto *clear = GetExistingTraceRestrictProgram(tile, TRACK_X);
	REQUIRE(clear != nullptr);
	REQUIRE(membership->Occupy(slow));
	TraceRestrictProgramInput input(tile, TRACKDIR_X_SW, nullptr, nullptr);
	input.buried_signal_owner = slow->owner;
	input.permitted_slot_operations = TRPISP_RELEASE_BACK;
	TraceRestrictProgramResult result;
	clear->Execute(slow, input, result);
	CHECK(membership->IsOccupant(slow->index));
	input.buried_signal_owner = INVALID_OWNER;
	clear->Execute(slow, input, result);
	CHECK_FALSE(membership->IsOccupant(slow->index));
}

TEST_CASE_METHOD(TrainStatisticsFixture, "Underground track - a lower track and a descending upper floor cannot overlap")
{
	const TileIndex tile = TileXY(30, 30);
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	for (uint x = 28; x <= 33; ++x) {
		for (uint y = 29; y <= 31; ++y) SetTileHeight(TileXY(x, y), 3);
	}
	AutoRestoreBackup terraform_limit(company->terraform_limit, uint32_t{10} << 16);
	auto cleanup = scope_guard([] {
		_buried_tracks.clear();
		_underground_corners.clear();
	});
	const auto build = [&](DoCommandFlags flags) {
		return CmdBuriedTrack(flags, tile, tile, RAILTYPE_RAIL, TRACK_X, -1, false);
	};

	REQUIRE(build({}).Succeeded());
	_underground_corners[{0, tile}] = -1;
	CHECK(build({}).GetErrorMessage() == STR_ERROR_UNDERGROUND_NO_CLEARANCE);
	CHECK(build(DoCommandFlag::Execute).GetErrorMessage() == STR_ERROR_UNDERGROUND_NO_CLEARANCE);
	CHECK(_buried_tracks.empty());
	const TileIndex start = TileXY(28, 30), end = TileXY(32, 30);
	const auto drag = [&](DoCommandFlags flags) {
		return CmdBuriedTrack(flags, end, start, RAILTYPE_RAIL, TRACK_X, -1, false);
	};
	CHECK(drag({}).GetErrorMessage() == STR_ERROR_UNDERGROUND_NO_CLEARANCE);
	CHECK(drag(DoCommandFlag::Execute).GetErrorMessage() == STR_ERROR_UNDERGROUND_NO_CLEARANCE);
	CHECK(_buried_tracks.empty());
	_underground_corners.clear();
	REQUIRE(drag({}).Succeeded());
	REQUIRE(drag(DoCommandFlag::Execute).Succeeded());
	CHECK(_buried_tracks.size() == 5);
	REQUIRE(FindBuriedTile(-1, tile) != _buried_tracks.end());
	const auto lower = CmdLevelUnderground(DoCommandFlag::Execute, tile, tile, false, LevelMode::Lower, 0);
	CHECK(lower.GetErrorMessage() == STR_ERROR_UNDERGROUND_NO_CLEARANCE);
	CHECK(_underground_corners.empty());
	CHECK(FindBuriedTile(-1, tile) != _buried_tracks.end());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Underground route geometry - a portal on a different level does not interrupt the railway below")
{
	const auto entrance = TileXY(10, 10);
	const auto exit = TileXY(20, 10);
	const auto overlay = TileXY(15, 10);
	for (uint x = 10; x <= 21; ++x) {
		for (uint y : {10u, 11u}) SetTileHeight(TileXY(x, y), x > 10 && x <= 20 ? 1 : 0);
	}
	REQUIRE(GetInclinedSlopeDirection(GetTileSlope(entrance)) == DiagDirection::SW);
	REQUIRE(GetInclinedSlopeDirection(GetTileSlope(exit)) == DiagDirection::NE);
	const uint32_t label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	for (const TileIndex portal : {entrance, overlay, exit}) _unfinished_portals.emplace(portal, label);
	const auto cleanup = scope_guard([&] {
		for (const TileIndex portal : {entrance, overlay, exit}) _unfinished_portals.erase(portal);
		for (uint x = 11; x < 20; ++x) {
			for (const int level : {-1, 0}) _buried_tracks.erase({level, TileXY(x, 10)});
		}
	});
	for (uint x = 11; x < 20; ++x) {
		const auto tile = TileXY(x, 10);
		const int16_t low = x >= 12 && x <= 18 ? -1 : 0;
		const auto uphill = x == 12 ? DiagDirection::NE : x == 18 ? DiagDirection::SW : DiagDirection::Invalid;
		_buried_tracks.emplace(std::pair{int(low), tile}, BuriedTrack{tile, low, label, TRACK_BIT_X, _current_company.base(), uphill});
	}

	std::vector<UndergroundRouteStep> route;
	REQUIRE(FindUndergroundConnections(entrance, exit, &route, slow).exits.contains(exit));
	REQUIRE(route.size() == 9);
	CHECK(std::ranges::equal(route | std::views::transform(&UndergroundRouteStep::tile),
			std::views::iota(11u, 20u) | std::views::transform([](uint x) { return TileXY(x, 10); })));
	const auto &below = route[4];
	CHECK(below.tile == overlay);
	CHECK(below.entry_level == -1);
	CHECK_FALSE(IsBuriedPortal(below));
	CHECK(below.MatchesPosition(overlay, -int(TILE_HEIGHT)));
	CHECK_FALSE(below.MatchesPosition(overlay, int(TILE_HEIGHT)));
	CHECK(route[1].MatchesPosition(TileXY(12, 10), -int(TILE_HEIGHT / 2)));
	CHECK(IsBuriedPortalExit({exit, TRACKDIR_X_SW, 0, 0}));
	CHECK_FALSE(IsBuriedPortalExit({exit, TRACKDIR_X_SW, -1, -1}));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Rail tunnel construction requires explicit permission for native structures")
{
	const auto entrance = TileXY(10, 18), exit = TileXY(20, 18);
	const auto native_in = TileXY(10, 24), native_out = TileXY(20, 24);
	for (uint x = 11; x <= 20; ++x) {
		for (uint y : {18u, 19u, 24u, 25u}) SetTileHeight(TileXY(x, y), 1);
	}
	Town::Create()->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	const auto cleanup = scope_guard([] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	Company::Get(_current_company)->clear_limit = 20u << 16;
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup allowed(_settings_game.construction.allow_legacy_rail_tunnels, false);
	AutoRestoreBackup tunnel_limit(_settings_game.construction.max_tunnel_length, uint16_t{20});
	const auto exec = DoCommandFlag::Execute;
	CHECK(CmdBuildLegacyRailTunnel({}, native_in, RAILTYPE_RAIL).Failed());
	CHECK(CmdBuildLegacyRailTunnel(exec, native_in, RAILTYPE_RAIL).Failed());
	CHECK(Tunnel::GetNumItems() == 0);
	CHECK(_unfinished_portals.empty());
	CHECK(_buried_tracks.empty());

	_settings_game.construction.allow_legacy_rail_tunnels = true;
	REQUIRE(CmdBuildLegacyRailTunnel({}, native_in, RAILTYPE_RAIL).Succeeded());
	CHECK(Tunnel::GetNumItems() == 0);
	REQUIRE(CmdBuildLegacyRailTunnel(exec, native_in, RAILTYPE_RAIL).Succeeded());
	REQUIRE(IsRailTunnelTile(native_in));
	CHECK(GetOtherTunnelEnd(native_in) == native_out);
	CHECK(_buried_tracks.empty());
	CHECK(_unfinished_portals.empty());

	const CommandCost preview = CmdBuildTunnel({}, entrance, TransportType::Rail, RAILTYPE_RAIL);
	REQUIRE(preview.Succeeded());
	CHECK(_buried_tracks.empty());
	CHECK(_unfinished_portals.empty());
	const CommandCost built = CmdBuildTunnel(exec, entrance, TransportType::Rail, RAILTYPE_RAIL);
	REQUIRE(built.Succeeded());
	CHECK(built.GetCost() == preview.GetCost());
	CHECK(Tunnel::GetNumItems() == 1);
	CHECK(IsRailTunnelTile(native_in));
	REQUIRE(FindUndergroundConnections(entrance).exits.contains(exit));
	REQUIRE(_buried_tracks.size() == 9);
	CHECK(_unfinished_portals.size() == 2);

	/* Disabling the tool preserves the native tunnel already built. */
	_settings_game.construction.allow_legacy_rail_tunnels = false;
	CHECK(CmdBuildLegacyRailTunnel({}, native_in, RAILTYPE_RAIL).Failed());
	CHECK(Tunnel::GetByTile(native_in)->keep_native);
	MigrateLegacyRailTunnels();
	REQUIRE(IsRailTunnelTile(native_in));
	CHECK(GetOtherTunnelEnd(native_in) == native_out);
	CHECK(FindUndergroundConnections(entrance).exits.contains(exit));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Surface rail cannot consume an underground portal")
{
	const TileIndex entrance = TileXY(10, 18), exit = TileXY(20, 18);
	for (uint x = 11; x <= 20; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	Town::Create()->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	const auto cleanup = scope_guard([] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	Company::Get(_current_company)->clear_limit = 20u << 16;
	AutoRestoreBackup label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup slopes(_settings_game.construction.build_on_slopes, true);
	AutoRestoreBackup tunnel_limit(_settings_game.construction.max_tunnel_length, uint16_t{20});
	const DoCommandFlags exec = DoCommandFlag::Execute;
	REQUIRE(CmdUndergroundPortal(exec, entrance, RAILTYPE_RAIL, INT16_MIN).Succeeded());
	REQUIRE(CmdUndergroundPortal(exec, exit, RAILTYPE_RAIL, INT16_MIN).Succeeded());
	REQUIRE(_unfinished_portals.contains(entrance));
	REQUIRE(IsObjectType(entrance, OBJECT_OWNED_LAND));
	const uint32_t portal_label = _unfinished_portals.at(entrance);
	const auto build = [&](DoCommandFlags flags) {
		return CmdBuildSingleRail(flags, entrance, RAILTYPE_RAIL, TRACK_X, BuildRailTrackFlags::None);
	};
	CHECK(build(exec | DoCommandFlag::Auto).GetErrorMessage() == STR_ERROR_OBJECT_IN_THE_WAY);
	CHECK_FALSE(build(exec | DoCommandFlag::Auto).Succeeded());
	CHECK(_unfinished_portals.contains(entrance));
	CHECK(_unfinished_portals.at(entrance) == portal_label);
	CHECK(IsObjectType(entrance, OBJECT_OWNED_LAND));
	CHECK_FALSE(IsPlainRailTile(entrance));
	/* Leaving the portal alone keeps it available for buried track construction. */
	REQUIRE(CmdBuriedTrack(exec, TileXY(19, 18), TileXY(11, 18), RAILTYPE_RAIL, TRACK_X, 0, false).Succeeded());
	REQUIRE(FindUndergroundConnections(entrance).exits.contains(exit));
	REQUIRE(CmdUndergroundRail(exec, entrance, exit, RAILTYPE_RAIL).Succeeded());
	CHECK(IsRailTunnelTile(entrance));
	CHECK(GetOtherTunnelEnd(entrance) == exit);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Underground portals respect overhead bridge clearance")
{
	const Axis tunnel_axis = GENERATE(Axis::X, Axis::Y);
	const auto along_tunnel = [tunnel_axis](uint along, uint across) {
		return tunnel_axis == Axis::X ? TileXY(along, across) : TileXY(across, along);
	};
	const TileIndex entrance = along_tunnel(10, 18), exit = along_tunnel(20, 18);
	for (uint along = 11; along <= 20; ++along) {
		for (uint across : {18u, 19u}) SetTileHeight(along_tunnel(along, across), 1);
	}
	const Axis bridge_axis = tunnel_axis == Axis::X ? Axis::Y : Axis::X;
	const TileIndex north = along_tunnel(10, 15), south = along_tunnel(10, 22);
	const auto bridge_dir = AxisToDiagDir(bridge_axis);
	MakeRailBridgeRamp(north, _current_company, 0, bridge_dir, RAILTYPE_RAIL, false);
	MakeRailBridgeRamp(south, _current_company, 0, ReverseDiagDir(bridge_dir), RAILTYPE_RAIL, false);
	for (uint across = 16; across < 22; ++across) SetBridgeMiddle(along_tunnel(10, across), bridge_axis);
	AutoRestoreBackup bridge_spec(_bridge[0], _bridge[0]);
	_bridge[0].ctrl_flags = 0;
	std::ranges::fill(_bridge[0].pillar_flags, 0);
	Town::Create()->xy = along_tunnel(8, 24);
	RebuildTownKdtree();
	ResetObjects();
	const auto cleanup = scope_guard([] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	Company::Get(_current_company)->clear_limit = 20u << 16;
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup tunnel_limit(_settings_game.construction.max_tunnel_length, uint16_t{20});
	const auto exec = DoCommandFlag::Execute;
	CHECK(CmdUndergroundPortal({}, entrance, RAILTYPE_RAIL, INT16_MIN).Failed());
	CHECK(CmdUndergroundPortal(exec, entrance, RAILTYPE_RAIL, INT16_MIN).Failed());
	CHECK(CmdUndergroundRail({}, entrance, exit, RAILTYPE_RAIL).Failed());
	CHECK(_unfinished_portals.empty());
	CHECK(_buried_tracks.empty());

	const auto raise_ramp = [&](uint across, uint height) {
		for (uint a : {10u, 11u}) for (uint b : {across, across + 1}) SetTileHeight(along_tunnel(a, b), height);
	};
	for (uint height : {1u, 3u}) {
		raise_ramp(15, height);
		raise_ramp(22, height);
		CHECK(CmdUndergroundPortal({}, entrance, RAILTYPE_RAIL, INT16_MIN).Succeeded());
		CHECK(CmdUndergroundRail({}, entrance, exit, RAILTYPE_RAIL).Succeeded());
		CHECK(_unfinished_portals.empty());
	}
	std::ranges::fill(_bridge[0].pillar_flags, tunnel_axis == Axis::X ? BPPF_EDGE_NE : BPPF_EDGE_NW);
	CHECK(CmdUndergroundPortal(exec, entrance, RAILTYPE_RAIL, INT16_MIN).Failed());
	CHECK(_unfinished_portals.empty());
	std::ranges::fill(_bridge[0].pillar_flags, BPPF_CORNER_N);
	REQUIRE(CmdUndergroundPortal(exec, entrance, RAILTYPE_RAIL, INT16_MIN).Succeeded());
	REQUIRE(CmdUndergroundPortal(exec, exit, RAILTYPE_RAIL, INT16_MIN).Succeeded());
	const Track track = tunnel_axis == Axis::X ? TRACK_X : TRACK_Y;
	REQUIRE(CmdBuriedTrack(exec, along_tunnel(19, 18), along_tunnel(11, 18), RAILTYPE_RAIL, track, 0, false).Succeeded());
	CHECK(FindUndergroundConnections(entrance).exits.contains(exit));
	CHECK(FindUndergroundConnections(exit).exits.contains(entrance));
	REQUIRE(CmdUndergroundRail(exec, entrance, exit, RAILTYPE_RAIL).Succeeded());
	CHECK(IsRailTunnelTile(entrance));
	CHECK(GetOtherTunnelEnd(entrance) == exit);
	CHECK(IsBridgeAbove(entrance));
	CHECK(GetOtherBridgeEnd(north) == south);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "A tunnel release retries migration between periodic passes")
{
	const auto entrance = TileXY(10, 18), exit = TileXY(14, 18);
	const auto approach = TileXY(9, 18);
	for (uint x = 11; x <= 14; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	auto *town = Town::Create();
	town->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	const auto cleanup = scope_guard([] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	AutoRestoreBackup label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup tick(_scaled_tick_counter, ScaledTickCounter{1});
	const auto id = Tunnel::Create(entrance, exit, 0, false)->index;
	MakeRailTunnel(entrance, _current_company, id, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(exit, _current_company, id, DiagDirection::NE, RAILTYPE_RAIL);
	MakeRailNormal(approach, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	AddRailTunnelBridgeInfrastructure(entrance, exit);
	MigrateLegacyRailTunnels(false);
	REQUIRE(Tunnel::IsValidID(id));

	Place(slow, TileX(exit), TileY(exit));
	QueueLegacyTunnelMigrationOnRailRelease(exit);
	MigrateLegacyRailTunnels(false);
	REQUIRE(Tunnel::IsValidID(id));
	Place(slow, 7, 10);

	REQUIRE(TryReserveRailTrack(exit, TRACK_X));
	QueueLegacyTunnelMigrationOnRailRelease(entrance);
	MigrateLegacyRailTunnels(false);
	REQUIRE(Tunnel::IsValidID(id));
	CHECK(HasTunnelReservation(exit));
	REQUIRE(TryReserveRailTrack(approach, TRACK_X));
	UnreserveRailTrack(exit, TRACK_X);
	CHECK(_legacy_tunnel_migration_retries.empty());
	QueueLegacyTunnelMigrationOnRailRelease(exit);
	MigrateLegacyRailTunnels(false);
	REQUIRE(Tunnel::IsValidID(id));
	CHECK(HasReservedTracks(approach, TRACK_BIT_X));

	UnreserveRailTrack(approach, TRACK_X);
	CHECK(_legacy_tunnel_migration_retries.empty());
	QueueLegacyTunnelMigrationOnRailRelease(exit);
	REQUIRE(_legacy_tunnel_migration_retries.size() == 1);
	{
		AutoRestoreBackup format(_savegame_format, std::string{"none"});
		AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});
		auto snapshot = std::make_shared<CoupleSnapshotCapture>();
		REQUIRE(SaveWithFilter(snapshot, false, SMF_NET_SERVER) == SaveLoadResult::Ok);
		const std::string chunk = "UTMR";
		CHECK(std::search(snapshot->bytes.begin(), snapshot->bytes.end(), chunk.begin(), chunk.end()) != snapshot->bytes.end());
	}
	MigrateLegacyRailTunnels(false);
	CHECK_FALSE(Tunnel::IsValidID(id));
	CHECK(_legacy_tunnel_migration_retries.empty());
	CHECK(_unfinished_portals.contains(entrance));
	CHECK(_unfinished_portals.contains(exit));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Adjacent legacy signal heads keep their underground connection and shared restriction")
{
	const auto entrance = TileXY(10, 18);
	const auto exit = TileXY(11, 18);
	for (uint y : {18u, 19u}) SetTileHeight(TileXY(11, y), 1);
	REQUIRE(GetInclinedSlopeDirection(GetTileSlope(entrance)) == DiagDirection::SW);
	REQUIRE(GetInclinedSlopeDirection(GetTileSlope(exit)) == DiagDirection::NE);
	auto *town = Town::Create();
	town->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	const auto cleanup = scope_guard([&] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	AutoRestoreBackup<RailTypeLabel> rail_label{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL};
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	_unfinished_portals.emplace(entrance, label);
	_unfinished_portals.emplace(exit, label);
	CHECK_FALSE(FindUndergroundConnections(entrance).exits.contains(exit));
	_unfinished_portals.erase(entrance);
	_unfinished_portals.erase(exit);

	const auto id = Tunnel::Create(entrance, exit, 0, false)->index;
	MakeRailTunnel(entrance, _current_company, id, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(exit, _current_company, id, DiagDirection::NE, RAILTYPE_RAIL);
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
	SetTunnelBridgePBS(exit, true);
	SetTunnelBridgeSignalSimulationSpacing(entrance, 10);
	const auto ref = MakeTraceRestrictRefId(entrance, TRACK_X);
	auto *program = GetTraceRestrictProgram(ref, true);
	REQUIRE(program != nullptr);
	auto *permit = TraceRestrictSlot::Create(_current_company);
	permit->max_occupancy = 1;
	REQUIRE(permit->Occupy(slow));
	TraceRestrictInstructionItem release{};
	release.SetType(TRIT_SLOT);
	release.SetCombinedAuxCondOpField(TRSCOF_RELEASE_BACK);
	release.SetValue(permit->index.base());
	TraceRestrictInstructionItem reserve{};
	reserve.SetType(TRIT_RESERVE_THROUGH);
	program->items = {reserve.AsProgramItem(), release.AsProgramItem()};
	REQUIRE(program->Validate().Succeeded());
	const auto shared = MakeTraceRestrictRefId(TileXY(33, 10), TRACK_X);
	TraceRestrictRemoveProgramMapping(shared);
	TraceRestrictCreateProgramMapping(shared, program);

	const auto permitted_items = program->items;
	TraceRestrictInstructionItem condition{}, endif{};
	condition.SetType(TRIT_COND_AUTO_YIELD_FASTER);
	condition.SetValue(permit->index.base());
	endif.SetType(TRIT_COND_ENDIF);
	program->items.insert(program->items.begin(), condition.AsProgramItem());
	program->items.push_back(endif.AsProgramItem());
	REQUIRE(program->Validate().Succeeded());
	MigrateLegacyRailTunnels();
	REQUIRE(Tunnel::GetIfValid(id) != nullptr);
	CHECK(_buried_tracks.empty());
	CHECK(program->GetReferenceCount() == 2);
	CHECK(permit->IsOccupant(slow->index));
	program->items = permitted_items;
	REQUIRE(program->Validate().Succeeded());

	MigrateLegacyRailTunnels();
	REQUIRE(Tunnel::GetIfValid(id) == nullptr);
	REQUIRE(_buried_tracks.size() == 2);
	CHECK_FALSE(_tracerestrictprogram_mapping.contains(ref));
	CHECK(GetBuriedSignalProgram(_buried_tracks.at({0, entrance}), TRACK_X) == program);
	CHECK(GetExistingTraceRestrictProgram(TileXY(33, 10), TRACK_X) == program);
	CHECK(program->GetReferenceCount() == 2);
	std::vector<UndergroundRouteStep> route;
	REQUIRE(FindUndergroundConnections(entrance, exit, &route, slow).exits.at(exit) == 1);
	CHECK(route.empty());
	CHECK_FALSE(FindUndergroundConnections(exit, entrance, nullptr, slow).exits.contains(entrance));
	AddUndergroundPortalSteps(route, entrance, exit);
	REQUIRE(route.size() == 2);
	CHECK(route.back().Continues(route.front()));
	SECTION("a booked entrance announces a non-blocking slot once, independently of rear release")
	{
		auto *arrivals = TraceRestrictSlot::Create(_current_company);
		TraceRestrictInstructionItem arrival{};
		arrival.SetType(TRIT_SLOT);
		arrival.SetCombinedAuxCondOpField(TRSCOF_ACQUIRE_TRY);
		arrival.SetValue(arrivals->index.base());
		program->items = {arrival.AsProgramItem()};
		REQUIRE(program->Validate().Succeeded());
		REQUIRE(_underground_reservations.TryReserve(slow->index, route));
		SECTION("a following express can hold a siding departure without occupying the detector slot")
		{
			RecordBlockedDetectorApproach(fast, route);
			auto cleanup = scope_guard([&] { _underground_detector_approaches.erase(fast->index); });
			REQUIRE(IsPredictedDetectorTarget(fast, arrivals->index));
			CHECK(arrivals->occupants.empty());
			auto *siding = TraceRestrictSlot::Create(_current_company);
			REQUIRE(siding->Occupy(medium));
			CHECK_FALSE(IsPredictedDetectorTarget(fast, siding->index));
			TraceRestrictInstructionItem hold{}, occupied{}, wait{};
			hold.SetType(TRIT_SLOT);
			hold.SetCombinedAuxCondOpField(TRSCOF_ACQUIRE_WAIT);
			hold.SetValue(siding->index.base());
			occupied.SetType(TRIT_COND_SLOT_OCCUPANCY);
			occupied.SetValue(arrivals->index.base());
			occupied.SetCondOp(TRCO_GT);
			wait.SetType(TRIT_WAIT_AT_PBS);
			auto *exit_rule = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(32, 10), TRACK_X), true);
			REQUIRE(exit_rule != nullptr);
			exit_rule->items = {hold.AsProgramItem(), occupied.AsProgramItem(), TraceRestrictProgramItem{0}, wait.AsProgramItem(), endif.AsProgramItem()};
			REQUIRE(exit_rule->Validate().Succeeded());
			RecordBlockedDetectorApproach(fast, route);
			REQUIRE(IsPredictedDetectorTarget(fast, arrivals->index));
			TraceRestrictProgramInput input(TileXY(32, 10), TRACKDIR_X_SW, nullptr, nullptr);
			TraceRestrictProgramResult result;
			exit_rule->Execute(medium, input, result);
			CHECK((result.flags & TRPRF_WAIT_AT_PBS) != 0);
			CHECK(arrivals->occupants.empty());
			auto old_target = fast->dest_tile;
			fast->dest_tile = TileXY(31, 10);
			TraceRestrictProgramResult rerouted;
			exit_rule->Execute(medium, input, rerouted);
			CHECK((rerouted.flags & TRPRF_WAIT_AT_PBS) == 0);
			fast->dest_tile = old_target;
		}
		AnnounceBuriedPortalReservation(slow, route.front());
		REQUIRE(arrivals->IsOccupant(slow->index));
		arrivals->VacateByID(slow->index);
		AnnounceBuriedPortalReservation(slow, route.front());
		CHECK_FALSE(arrivals->IsOccupant(slow->index));
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, route.size()));
		program->items = permitted_items;
		REQUIRE(program->Validate().Succeeded());
	}
	Place(slow, TileX(entrance), TileY(entrance));
	slow->direction = DiagDirToDir(DiagDirection::SW);
	slow->gcache.cached_weight = 80;
	slow->gcache.cached_power = 900;
	slow->vehstatus.Set(VehState::Hidden);
	for (uint x = 12; x <= 16; ++x) MakeRailNormal(TileXY(x, 18), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	const auto next_signal = TileXY(13, 18);
	SB(_m[next_signal].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(next_signal, SignalAlongTrackdir(TRACKDIR_X_SW));
	SetSignalType(next_signal, TRACK_X, SignalType::Path);
	REQUIRE(_underground_reservations.TryReserve(slow->index, route));
	CHECK(_underground_reservations.Claims().at(slow->index).end == 1);
	SECTION("an old signed portal prefix remains protected until its last independent reference is gone")
	{
		const TileIndex first = TileXY(12, 18);
		MakeRailNormal(next_signal, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		SB(_m[first].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(first, SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(first, TRACK_X, SignalType::Path);
		SetSignalStateByTrackdir(first, TRACKDIR_X_SW, SignalState::Green);
		REQUIRE(TryReserveRailTrack(first, TRACK_X));
		REQUIRE(TryReserveRailTrack(next_signal, TRACK_X));
		auto old_preview = std::move(medium->lookahead);
		medium->lookahead = std::make_unique<TrainReservationLookAhead>();
		medium->lookahead->reservation_end_tile = next_signal;
		RecoverDetachedPortalPrefix(slow);
		CHECK(HasReservedTracks(first, TRACK_BIT_X));
		CHECK(HasReservedTracks(next_signal, TRACK_BIT_X));
		CHECK(GetSignalStateByTrackdir(first, TRACKDIR_X_SW) == SignalState::Green);
		medium->lookahead = std::move(old_preview);
		RecoverDetachedPortalPrefix(slow);
		CHECK_FALSE(HasReservedTracks(first, TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(next_signal, TRACK_BIT_X));
		CHECK(GetSignalStateByTrackdir(first, TRACKDIR_X_SW) == SignalState::Red);
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, route.size()));
		return;
	}
	SECTION("a detached plain prefix requires two open boundaries and no vehicle or preview")
	{
		const auto first = TileXY(12, 18);
		MakeRailNormal(next_signal, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(first, TRACK_X));
		REQUIRE(_underground_reservations.Restore(medium->index, {route.back()}, 0));
		RecoverDetachedPortalPrefix(slow);
		CHECK(HasReservedTracks(first, TRACK_BIT_X));
		REQUIRE(_underground_reservations.ReleaseThrough(medium->index, 1));
		auto before = std::move(medium->lookahead);
		medium->lookahead = std::make_unique<TrainReservationLookAhead>();
		medium->lookahead->reservation_end_tile = first;
		RecoverDetachedPortalPrefix(slow);
		CHECK(HasReservedTracks(first, TRACK_BIT_X));
		medium->lookahead.reset();
		MakeRailNormal(next_signal, _current_company, TRACK_BIT_X | TRACK_BIT_UPPER, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(next_signal, TRACK_UPPER));
		RecoverDetachedPortalPrefix(slow);
		CHECK(HasReservedTracks(first, TRACK_BIT_X));
		CHECK(HasReservedTracks(next_signal, TRACK_BIT_UPPER));
		UnreserveRailTrack(next_signal, TRACK_UPPER);
		RecoverDetachedPortalPrefix(slow);
		CHECK_FALSE(HasReservedTracks(first, TRACK_BIT_X));
		/* An occupied side connection prevents recovery through a booked
		 * turnout, even if its straight exit and the portal are free. */
		auto side_dir = TrackdirToExitdir(TrackToTrackdir(TRACK_UPPER));
		if (DiagDirToAxis(side_dir) == Axis::X) side_dir = TrackdirToExitdir(ReverseTrackdir(TrackToTrackdir(TRACK_UPPER)));
		const TileIndex side = TileAddByDiagDir(next_signal, side_dir);
		MakeRailNormal(side, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(first, TRACK_X));
		REQUIRE(TryReserveRailTrack(next_signal, TRACK_X));
		REQUIRE(TryReserveRailTrack(side, TRACK_Y));
		RecoverDetachedPortalPrefix(slow);
		CHECK(HasReservedTracks(first, TRACK_BIT_X));
		CHECK(HasReservedTracks(next_signal, TRACK_BIT_X));
		CHECK(HasReservedTracks(side, TRACK_BIT_Y));
		UnreserveRailTrack(side, TRACK_Y);
		RecoverDetachedPortalPrefix(slow);
		CHECK_FALSE(HasReservedTracks(first, TRACK_BIT_X));
		CHECK_FALSE(HasReservedTracks(next_signal, TRACK_BIT_X));
		medium->lookahead = std::move(before);
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, route.size()));
		return;
	}
	REQUIRE(_underground_reservations.Restore(medium->index, {route.back()}, 0));
	CHECK_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
	REQUIRE(_underground_reservations.ReleaseThrough(medium->index, 1));
	REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
	const auto exit_x = TileX(exit) * TILE_SIZE;
	const auto exit_y = TileY(exit) * TILE_SIZE + TILE_SIZE / 2;
	_underground_reservations.ObserveTail(slow->index, exit_x + 1, exit_y, TILE_SIZE);
	CHECK(permit->IsOccupant(slow->index));
	_underground_reservations.ObserveTail(slow->index, exit_x + TILE_SIZE / 2, exit_y, TILE_SIZE);
	CHECK_FALSE(permit->IsOccupant(slow->index));
	REQUIRE(_underground_reservations.ReleaseThrough(slow->index, 2));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Legacy rail tunnel upgrades only after complete preflight")
{
	const auto entrance = TileXY(10, 18);
	const auto exit = TileXY(20, 18);
	const auto middle = TileXY(15, 18);
	for (uint x = 10; x <= 21; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), x > 10 && x <= 20 ? 1 : 0);
	}
	Town *town = Town::Create();
	town->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	Company::Get(_current_company)->clear_limit = 20u << 16;
	const auto cleanup = scope_guard([&] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	AutoRestoreBackup<RailTypeLabel> rail_label{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL};
	AutoRestoreBackup tunnel_limit{_settings_game.construction.max_tunnel_length, decltype(_settings_game.construction.max_tunnel_length){20}};
	const auto mode = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	if (mode == 0) {
		const auto preview = CmdUndergroundRail({}, entrance, exit, RAILTYPE_RAIL);
		CAPTURE(preview.Failed() ? preview.GetErrorMessage().base() : 0);
		REQUIRE(preview.Succeeded());
		CHECK(_buried_tracks.empty());
		CHECK(_unfinished_portals.empty());
		REQUIRE(CmdUndergroundRail(DoCommandFlag::Execute, entrance, exit, RAILTYPE_RAIL).Succeeded());
		/* Use the target branch's existing builder to provide the legacy
		 * structure that will be encountered by the migration loader. */
		REQUIRE(IsRailTunnelTile(entrance));
		REQUIRE(GetOtherTunnelEnd(entrance) == exit);
		MigrateLegacyRailTunnels();
	} else {
		std::vector<TileIndex> laid;
		if (mode == 4) {
			for (uint x = 11; x < 20; ++x) {
				const auto tile = TileXY(x, 18);
				laid.push_back(tile);
				_buried_tracks.emplace(std::pair{0, tile}, BuriedTrack{tile, 0, label, TRACK_BIT_X, _current_company.base()});
			}
			_buried_tracks.at({0, middle}).signals = 1u << TRACKDIR_X_SW;
		}
		const auto *legacy = Tunnel::Create(entrance, exit, 0, false, std::move(laid));
		MakeRailTunnel(entrance, _current_company, legacy->index, DiagDirection::SW, RAILTYPE_RAIL);
		MakeRailTunnel(exit, _current_company, legacy->index, DiagDirection::NE, RAILTYPE_RAIL);
		if (mode >= 7 && mode <= 9) {
			const auto entry = mode == 8 ? exit : entrance;
			const auto outlet = mode == 8 ? entrance : exit;
			const auto travel = GetTunnelBridgeEntranceTrackdir(entry);
			SetTunnelBridgeSignalSimulationEntrance(entry);
			SetTunnelBridgeSignalSimulationExit(outlet);
			SetTunnelBridgeEntranceSignalState(entry, SignalState::Green);
			SetTunnelBridgePBS(outlet, true);
			SetTunnelBridgeSignalSimulationSpacing(entry, 3);
			SetTunnelBridgeSemaphore(entry, true);
			if (mode == 9) {
				SetTunnelBridgeSignalSimulationExit(entry);
				SetTunnelBridgeSignalSimulationEntrance(outlet);
				SetTunnelBridgeEntranceSignalState(outlet, SignalState::Green);
				SetTunnelBridgePBS(entry, true);
				SetTunnelBridgeSignalSimulationSpacing(outlet, 3);
				SetTunnelBridgeSemaphore(outlet, true);
			}
			const SignalSpeedKey old_speed{entry, 0x100, travel};
			_signal_speeds[old_speed] = {87, _state_ticks};
			const auto signal_tile = TileXY(mode == 8 ? 17 : 13, 18);
			const SignalSpeedKey converted_speed{signal_tile, GetBuriedSignalSpeedKey(0, TRACK_X), travel};
			const auto speed_cleanup = scope_guard([&] {
				_signal_speeds.erase(old_speed);
				_signal_speeds.erase(converted_speed);
			});
			const TileIndex shared_tile = TileXY(4, 18);
			MakeRailNormal(shared_tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
			SB(_m[shared_tile].m5, 6, 2, to_underlying(RailTileType::Signals));
			SetPresentSignals(shared_tile, SignalAlongTrackdir(TRACKDIR_X_SW));
			SetSignalType(shared_tile, TRACK_X, SignalType::Path);
			const auto ref = MakeTraceRestrictRefId(entry, TRACK_X);
			const auto shared_ref = MakeTraceRestrictRefId(shared_tile, TRACK_X);
			auto *program = GetTraceRestrictProgram(ref, true);
			REQUIRE(program != nullptr);
			TraceRestrictInstructionItem penalty{};
			penalty.SetType(TRIT_PF_PENALTY);
			penalty.SetValue(523);
			program->items = {penalty.AsProgramItem()};
			REQUIRE(program->Validate().Succeeded());
			TraceRestrictCreateProgramMapping(shared_ref, program);
			auto *exit_program = GetTraceRestrictProgram(MakeTraceRestrictRefId(outlet, TRACK_X), true);
			REQUIRE(exit_program != nullptr);
			auto *permit = TraceRestrictSlot::Create(_current_company);
			permit->max_occupancy = 1;
			TraceRestrictInstructionItem acquire{};
			acquire.SetType(TRIT_SLOT);
			acquire.SetCombinedAuxCondOpField(TRSCOF_ACQUIRE_WAIT);
			acquire.SetValue(permit->index.base());
			exit_program->items = {acquire.AsProgramItem()};
			REQUIRE(exit_program->Validate().Succeeded());
			const auto id = legacy->index;
			AutoRestoreBackup tick{_scaled_tick_counter, static_cast<ScaledTickCounter>(id.base() % 8) * 128 + 1024};
			AutoRestoreBackup adaptation{_settings_game.vehicle.train_speed_adaptation, false};
			AddRailTunnelBridgeInfrastructure(entrance, exit);
			if (mode == 9) {
				REQUIRE(_buried_tracks.emplace(std::pair{0, outlet}, BuriedTrack{outlet, 0, label, TRACK_BIT_Y, _current_company.base()}).second);
				MigrateLegacyRailTunnels(false);
				REQUIRE(Tunnel::GetIfValid(id) == legacy);
				REQUIRE(_buried_tracks.size() == 1);
				CHECK(_buried_tracks.at({0, outlet}).bits == TRACK_BIT_Y);
				CHECK(GetExistingTraceRestrictProgram(entry, TRACK_X) == program);
				CHECK(program->GetReferenceCount() == 2);
				CHECK(_signal_speeds.contains(old_speed));
				CHECK(!_signal_speeds.contains(converted_speed));
				_buried_tracks.erase({0, outlet});
			}
			MigrateLegacyRailTunnels(false);
			REQUIRE(Tunnel::GetIfValid(id) == nullptr);
			CHECK(_buried_tracks.size() == 11);
			CHECK_FALSE(_tracerestrictprogram_mapping.contains(ref));
			CHECK(GetBuriedSignalProgram(_buried_tracks.at({0, entry}), TRACK_X) == program);
			CHECK(GetExistingTraceRestrictProgram(shared_tile, TRACK_X) == program);
			CHECK(program->GetReferenceCount() == 2);
			CHECK(_signal_speeds.find(old_speed) == _signal_speeds.end());
			REQUIRE(_signal_speeds.find(converted_speed) != _signal_speeds.end());
			CHECK(_signal_speeds.find(converted_speed)->second.train_speed == 87);
			std::vector<TileIndex> heads;
			for (const auto &[key, rail] : _buried_tracks) {
				if (HasBit(rail.signals, travel)) heads.push_back(rail.tile);
			}
			CHECK(heads == (mode != 8 ? std::vector{entrance, TileXY(13, 18), TileXY(16, 18), TileXY(19, 18), exit} :
					std::vector{entrance, TileXY(11, 18), TileXY(14, 18), TileXY(17, 18), exit}));
			CHECK(HasBit(_buried_tracks.at({0, entry}).semaphore, TRACK_X));
			std::vector<UndergroundRouteStep> route;
			const auto connection = FindUndergroundConnections(entry, outlet, &route, slow);
			REQUIRE(connection.exits.contains(outlet));
			CHECK(connection.exit_penalty.at(outlet) == 523);
			std::vector<UndergroundRouteStep> reverse;
			CHECK(FindUndergroundConnections(outlet, entry, &reverse, medium).exits.contains(entry) == (mode == 9));
			if (mode == 9) {
				const auto reverse_td = ReverseTrackdir(travel);
				reverse.insert(reverse.begin(), {outlet, reverse_td, 0, 0});
				reverse.push_back({entry, reverse_td, 0, 0});
			}
			const auto out_dir = TrackdirToExitdir(travel);
			const auto approach = TileAddByDiagDir(outlet, out_dir);
			for (auto tile = approach; DistanceManhattan(tile, outlet) <= 5; tile = TileAddByDiagDir(tile, out_dir)) {
				MakeRailNormal(tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
			}
			const auto ahead_signal = TileAddByDiagDir(approach, out_dir);
			SB(_m[ahead_signal].m5, 6, 2, to_underlying(RailTileType::Signals));
			SetPresentSignals(ahead_signal, SignalAlongTrackdir(travel));
			SetSignalType(ahead_signal, TRACK_X, SignalType::Path);
			route.insert(route.begin(), {entry, travel, 0, 0});
			route.push_back({outlet, travel, 0, 0});
			REQUIRE(_underground_reservations.TryReserve(slow->index, route));
			const auto &claim = _underground_reservations.Claims().at(slow->index);
			CHECK(claim.end == 3);
			if (mode == 9) CHECK_FALSE(_underground_reservations.TryReserve(medium->index, reverse));
			Place(slow, TileX(route[1].tile), 18);
			slow->direction = DiagDirToDir(out_dir);
			slow->vehstatus.Set(VehState::Hidden);
			slow->gcache.cached_weight = 80;
			slow->gcache.cached_power = 900;
			while (claim.end < route.size() - 1) REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
			REQUIRE(TryReserveRailTrack(approach, TRACK_X));
			CHECK_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
			CHECK(_underground_reservations.GetSignalAspect(outlet, 0, travel) == 0);
			CHECK(HasReservedTracks(approach, TRACK_BIT_X));
			CHECK_FALSE(permit->IsOccupant(slow->index));
			UnreserveRailTrack(approach, TRACK_X);
			REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
			CHECK(_underground_reservations.GetSignalAspect(outlet, 0, travel) > 0);
			CHECK(HasReservedTracks(approach, TRACK_BIT_X));
			CHECK(permit->IsOccupant(slow->index));
			REQUIRE(_underground_reservations.ReleaseThrough(slow->index, claim.end));
			if (mode == 9) {
				REQUIRE(_underground_reservations.TryReserve(medium->index, reverse));
				REQUIRE(_underground_reservations.ReleaseThrough(medium->index, reverse.size()));
			}
			TraceRestrictInstructionItem deny{};
			deny.SetType(TRIT_PF_DENY);
			program->items = {deny.AsProgramItem()};
			REQUIRE(program->Validate().Succeeded());
			CHECK_FALSE(FindUndergroundConnections(entry, outlet, nullptr, slow).exits.contains(outlet));
			CHECK(FindUndergroundConnections(entry, outlet, nullptr, nullptr).exits.contains(outlet));
			MigrateLegacyRailTunnels();
			CHECK(_buried_tracks.size() == 11);
			return;
		}
		if (mode == 2) SetTunnelReservation(entrance, true);
		if (mode == 6 || mode == 10 || mode == 11) {
			SetTunnelReservation(entrance, true);
			SetTunnelReservation(exit, true);
			Train *tail = nullptr;
			Train *at_entrance = nullptr;
			const auto approach = TileAddByDiagDir(entrance, DiagDirection::NE);
			if (mode == 10) {
				MakeRailNormal(approach, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
				REQUIRE(TryReserveRailTrack(approach, TRACK_X));
				at_entrance = MakeActor(TileX(entrance), TileY(entrance), 80);
				at_entrance->ClearFrontEngine();
				at_entrance->SetWagon();
				tail = MakeActor(TileX(approach), TileY(approach), 80);
				tail->ClearFrontEngine();
				tail->SetWagon();
				slow->SetNext(at_entrance);
				at_entrance->SetNext(tail);
			}
			slow->tile = entrance;
			slow->x_pos = TileX(middle) * TILE_SIZE + TILE_SIZE / 2;
			slow->y_pos = TileY(middle) * TILE_SIZE + TILE_SIZE / 2;
			slow->z_pos = 0;
			slow->direction = Direction::SW;
			slow->track = TRACK_BIT_WORMHOLE;
			slow->vehstatus.Set(VehState::Hidden);
			slow->cur_speed = 80;
			slow->UpdatePosition();
			const auto state = std::tuple{slow->index, slow->x_pos, slow->y_pos, slow->z_pos, slow->direction,
					slow->cur_speed, slow->current_order.GetType(), slow->dest_tile};
			const auto id = legacy->index;
			if (mode == 11) {
				/* Inject a conflicting underground reservation to fail the final
				 * PBS transfer after the replacement track has been staged. */
				REQUIRE(_underground_reservations.Restore(medium->index, {{middle, TRACKDIR_Y_SE, 0, 0}}, 0));
				MigrateLegacyRailTunnels();
				REQUIRE(Tunnel::GetIfValid(id) == legacy);
				CHECK(_buried_tracks.empty());
				CHECK(_unfinished_portals.empty());
				CHECK(HasTunnelReservation(entrance));
				CHECK(HasTunnelReservation(exit));
				CHECK(IsTrainInsideRailTunnel(slow));
				CHECK(state == std::tuple{slow->index, slow->x_pos, slow->y_pos, slow->z_pos, slow->direction,
						slow->cur_speed, slow->current_order.GetType(), slow->dest_tile});
				CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
				CHECK(_underground_reservations.IsDirectionReserved(middle, 0, TRACKDIR_Y_SE));
				REQUIRE(_underground_reservations.ReleaseThrough(medium->index, 1));
			}
			MigrateLegacyRailTunnels();
			REQUIRE(Tunnel::GetIfValid(id) == nullptr);
			REQUIRE(IsTrainOnBuriedRail(slow));
			CHECK(state == std::tuple{slow->index, slow->x_pos, slow->y_pos, slow->z_pos, slow->direction,
					slow->cur_speed, slow->current_order.GetType(), slow->dest_tile});
			const auto &claim = _underground_reservations.Claims().at(slow->index);
			REQUIRE(claim.route[claim.first].tile == (tail == nullptr ? middle : entrance));
			CHECK(claim.route.back().tile == exit);
			CHECK(claim.end == claim.route.size());
			CHECK(_underground_reservations.IsDirectionReserved(middle, 0, TRACKDIR_X_SW));
			CHECK(_underground_reservations.IsDirectionReserved(exit, 0, TRACKDIR_X_SW));
			if (tail != nullptr) {
				CHECK(at_entrance->tile == entrance);
				CHECK(IsTrainOnBuriedRail(at_entrance));
				CHECK(tail->tile == approach);
				CHECK_FALSE(tail->vehstatus.Test(VehState::Hidden));
				CHECK(tail->First() == slow);
				CHECK(HasReservedTracks(approach, TRACK_BIT_X));
				CHECK(_underground_reservations.IsDirectionReserved(entrance, 0, TRACKDIR_X_SW));
			}
			MigrateLegacyRailTunnels();
			CHECK(_underground_reservations.Claims().size() == 1);
			REQUIRE(_underground_reservations.ReleaseThrough(slow->index, claim.end));
			return;
		}
		if (mode == 3) _buried_tracks.emplace(std::pair{0, middle}, BuriedTrack{middle, 0, label, TRACK_BIT_Y, _current_company.base()});
		TraceRestrictProgram *program = nullptr;
		if (mode == 5) {
			program = GetTraceRestrictProgram(MakeTraceRestrictRefId(TileXY(3, 10), TRACK_X), false);
			REQUIRE(program != nullptr);
			TraceRestrictInstructionItem previous_signal{};
			previous_signal.SetType(TRIT_COND_PBS_ENTRY_SIGNAL);
			program->items = {TraceRestrictProgramItem{previous_signal.base()}, TraceRestrictProgramItem{entrance.base()}};
		}
		MigrateLegacyRailTunnels();
		if (mode == 2 || mode == 3 || mode == 5) {
			REQUIRE(IsRailTunnelTile(entrance));
			CHECK(Tunnel::GetByTile(entrance) == legacy);
			CHECK(GetOtherTunnelEnd(entrance) == exit);
			if (program != nullptr) CHECK(program->items.at(1).base() == entrance.base());
			CHECK(_unfinished_portals.empty());
			CHECK(_buried_tracks.size() == (mode == 3 ? 1u : 0u));
			if (mode == 2) {
				const auto id = legacy->index;
				const auto tick = static_cast<ScaledTickCounter>(id.base() % 8) * 128 + 1024;
				AutoRestoreBackup tick_backup{_scaled_tick_counter, tick};
				AddRailTunnelBridgeInfrastructure(entrance, exit);
				const auto infrastructure = Company::Get(_current_company)->infrastructure.rail[RAILTYPE_RAIL];
				REQUIRE(infrastructure != 0);
				MigrateLegacyRailTunnels(false);
				CHECK(Tunnel::GetIfValid(id) == legacy);
				CHECK(HasTunnelReservation(entrance));
				CHECK(Company::Get(_current_company)->infrastructure.rail[RAILTYPE_RAIL] == infrastructure);

				/* Model the native tail having released the last reservation. */
				SetTunnelReservation(entrance, false);
				++_scaled_tick_counter;
				MigrateLegacyRailTunnels(false);
				CHECK(Tunnel::GetIfValid(id) == legacy);
				_scaled_tick_counter = tick + 1024;
				MigrateLegacyRailTunnels(false);
				CHECK(Tunnel::GetIfValid(id) == nullptr);
				CHECK(_unfinished_portals.contains(entrance));
				CHECK(_unfinished_portals.contains(exit));
				CHECK(_buried_tracks.size() == 9);
				CHECK(Company::Get(_current_company)->infrastructure.rail[RAILTYPE_RAIL] == 0);
			}
			return;
		}
	}

	CHECK(Tunnel::GetNumItems() == 0);
	CHECK(_unfinished_portals.at(entrance) == label);
	CHECK(_unfinished_portals.at(exit) == label);
	CHECK(_buried_tracks.size() == 9);
	if (mode == 4) CHECK(HasBit(_buried_tracks.at({0, middle}).signals, TRACKDIR_X_SW));
	std::vector<UndergroundRouteStep> route;
	REQUIRE(FindUndergroundConnections(entrance, exit, &route, slow).exits.contains(exit));
	CHECK(route.size() == 9);
	REQUIRE(FindUndergroundConnections(exit, entrance, &route, slow).exits.contains(entrance));
	CHECK(route.size() == 9);
	if (mode == 0) {
		const auto outward = TRACKDIR_X_SW;
		const auto approach = TileAddByDiagDir(entrance, DiagDirection::NE);
		const auto beyond_exit = TileAddByDiagDir(exit, DiagDirection::SW);
		MakeRailNormal(approach, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		MakeRailNormal(beyond_exit, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		const TileIndex depot = TileAddByDiagDir(beyond_exit, DiagDirection::SW);
		MakeRailDepot(depot, _current_company, DepotID{0}, DiagDirection::NE, RAILTYPE_RAIL);
		slow->current_order.MakeGoToDepot(DepotID{0}, {});
		slow->SetDestTile(depot);
		const auto to_depot = YapfTrainPlanRoute(slow, approach, outward, 1000);
		REQUIRE(to_depot.complete);
		CHECK(to_depot.path.back().tile == depot);
		slow->current_order.MakeGoToStation(StationID{0});
		CHECK_FALSE(IsSafeWaitingPosition(slow, approach, outward, true, false));
		REQUIRE(FindUndergroundConnections(entrance, exit, &route, slow).exits.contains(exit));
		AddUndergroundPortalSteps(route, entrance, exit);
		REQUIRE(_underground_reservations.TryReserve(slow->index, route));
		auto release = scope_guard([&] { _underground_reservations.ReleaseThrough(slow->index, route.size()); });
		CHECK_FALSE(IsSafeWaitingPosition(slow, exit, outward, false, false));
		SB(_m[beyond_exit].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(beyond_exit, SignalAlongTrackdir(outward));
		SetSignalType(beyond_exit, TRACK_X, SignalType::Path);
		CHECK(IsSafeWaitingPosition(slow, exit, outward, false, false));
		CHECK(IsWaitingPositionFree(slow, exit, outward, false));
		CHECK_FALSE(TryReserveRailTrackdir(medium, beyond_exit, ReverseTrackdir(outward)));
		CHECK(TryReserveRailTrackdir(slow, beyond_exit, outward));
		CHECK_FALSE(IsWaitingPositionFree(medium, exit, outward, false));
		uint length = 0;
		CHECK(GetReservedUndergroundExit(approach, outward, slow, length) == INVALID_TILE);
		slow->lookahead = std::make_unique<TrainReservationLookAhead>();
		slow->lookahead->reservation_end_tile = beyond_exit;
		slow->lookahead->reservation_end_trackdir = outward;
		CHECK_FALSE(BuriedExitReservationPassesThroughTrackdir(slow, beyond_exit, outward));
		_underground_reservations.SetJoinedExit(slow->index, exit);
		CHECK(BuriedExitReservationPassesThroughTrackdir(slow, beyond_exit, outward));
		CHECK_FALSE(BuriedExitReservationPassesThroughTrackdir(slow, beyond_exit, ReverseTrackdir(outward)));
		CHECK(GetReservedUndergroundExit(approach, outward, slow, length) == exit);
		CHECK(length == route.size());
		CHECK(GetReservedUndergroundExit(approach, outward, medium, length) == INVALID_TILE);
		CHECK(GetReservedUndergroundExit(beyond_exit, ReverseTrackdir(outward), nullptr, length) == entrance);
		/* A second train waiting on the opposite approach owns its own track.
		 * It must not be reported as the owner of the first train's signed outlet. */
		Place(medium, TileX(approach), TileY(approach));
		medium->track = TRACK_BIT_X;
		REQUIRE(TryReserveRailTrack(approach, TRACK_X));
		CHECK(GetTrainForReservation(beyond_exit, TRACK_X) == slow);
		CHECK(GetTrainForReservation(approach, TRACK_X) == medium);
		medium->direction = TrackdirToDirection(outward);
		CHECK_FALSE(TrainReservationPassesThroughTrackdir(medium, beyond_exit, outward));

		/* A legacy joined-exit record can outlive ownership of the surface
		 * approach. The other train's physical reservation takes priority. */
		Place(medium, TileX(beyond_exit), TileY(beyond_exit));
		medium->direction = TrackdirToDirection(ReverseTrackdir(outward));
		Place(slow, TileX(approach), TileY(approach));
		slow->track = TRACK_BIT_X;
		slow->direction = TrackdirToDirection(outward);
		REQUIRE(GetTrainForReservation(beyond_exit, TRACK_X) == medium);
		CHECK_FALSE(TrainReservationPassesThroughTrackdir(slow, beyond_exit, outward));
		CHECK(HasReservedTracks(beyond_exit, TRACK_BIT_X));
		medium->lookahead = std::make_unique<TrainReservationLookAhead>();
		medium->lookahead->reservation_end_tile = beyond_exit;
		medium->lookahead->reservation_end_trackdir = ReverseTrackdir(outward);
		ReconcileLoadedPortalExitReservations();
		CHECK_FALSE(_underground_reservations.Claims().at(slow->index).HasJoinedExit(exit));
		CHECK(_underground_reservations.IsDirectionReserved(middle, 0, outward));
		CHECK(GetTrainForReservation(beyond_exit, TRACK_X) == medium);
		ReconcileLoadedPortalExitReservations();
		CHECK(HasReservedTracks(beyond_exit, TRACK_BIT_X));
	}
	MigrateLegacyRailTunnels();
	CHECK(_unfinished_portals.size() == 2);
	CHECK(_buried_tracks.size() == 9);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Cancelling a layered route selects the exit at the train's height")
{
	const TileIndex crossing = TileXY(12, 18);
	const TileIndex low_exit = TileXY(15, 18);
	const TileIndex high_exit = TileXY(12, 22);
	const TileIndex low_surface = TileXY(16, 18);
	const TileIndex high_surface = TileXY(12, 23);
	const uint32_t label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);

	SetTileHeight(low_exit, 1);
	SetTileHeight(TileXY(15, 19), 1);
	SetTileHeight(high_exit, 2);
	SetTileHeight(TileXY(13, 22), 2);
	SetTileHeight(high_surface, 1);
	SetTileHeight(TileXY(13, 23), 1);
	SetTileHeight(TileXY(12, 24), 1);
	SetTileHeight(TileXY(13, 24), 1);
	_unfinished_portals.emplace(low_exit, label);
	_unfinished_portals.emplace(high_exit, label);
	MakeRailNormal(low_surface, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(high_surface, _current_company, TRACK_BIT_Y, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(low_surface, TRACK_X));
	REQUIRE(TryReserveRailTrack(high_surface, TRACK_Y));

	const std::vector<UndergroundRouteStep> route{
		{crossing, TRACKDIR_X_SW, 0, 0},
		{low_exit, TRACKDIR_X_SW, 0, 0},
		{crossing, TRACKDIR_Y_SE, 1, 1},
		{high_exit, TRACKDIR_Y_SE, 1, 1},
	};
	REQUIRE(IsBuriedPortalExit(route[1]));
	REQUIRE(IsBuriedPortalExit(route[3]));
	REQUIRE(_underground_reservations.Restore(slow->index, route, 0));
	_underground_reservations.SetJoinedExit(slow->index, low_exit);
	_underground_reservations.SetJoinedExit(slow->index, high_exit);

	Place(slow, TileX(crossing), TileY(crossing));
	slow->direction = Direction::SE;
	slow->track = TRACK_BIT_Y;
	slow->z_pos = TILE_HEIGHT;
	slow->vehstatus.Set(VehState::Hidden);
	slow->lookahead = std::make_unique<TrainReservationLookAhead>();
	slow->lookahead->flags.Set(TrainReservationLookAheadFlag::BuriedExitApproach);
	FreeTrainTrackReservation(slow);

	const auto &claim = _underground_reservations.Claims().at(slow->index);
	CHECK(claim.HasJoinedExit(low_exit));
	CHECK_FALSE(claim.HasJoinedExit(high_exit));
	CHECK(HasReservedTracks(low_surface, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(high_surface, TRACK_BIT_Y));
	CHECK(_underground_reservations.IsDirectionReserved(crossing, 0, TRACKDIR_X_SW));
	CHECK(_underground_reservations.IsDirectionReserved(crossing, 1, TRACKDIR_Y_SE));
	REQUIRE(_underground_reservations.ReleaseThrough(slow->index, route.size()));
	_unfinished_portals.erase(low_exit);
	_unfinished_portals.erase(high_exit);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Failed portal exit rolls back only its own new native bookings")
{
	const TileIndex existing = TileXY(12, 18), next = TileXY(13, 18);
	for (TileIndex tile : {existing, next}) MakeRailNormal(tile, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrackdir(medium, existing, TRACKDIR_X_SW));
	{
		PortalExitReservationAttempt attempt(slow);
		CHECK_FALSE(TryReserveRailTrackdir(slow, existing, TRACKDIR_X_SW));
		REQUIRE(TryReserveRailTrackdir(slow, next, TRACKDIR_X_SW));
	}
	CHECK(HasReservedTracks(existing, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(next, TRACK_BIT_X));
	{
		PortalExitReservationAttempt outer(slow);
		REQUIRE(TryReserveRailTrackdir(slow, next, TRACKDIR_X_SW));
		UnreserveRailTrackdir(next, TRACKDIR_X_SW);
		PortalExitReservationAttempt inner(medium);
		REQUIRE(TryReserveRailTrackdir(medium, next, TRACKDIR_X_NE));
		inner.Commit();
	}
	CHECK(HasReservedTracks(next, TRACK_BIT_X));
	UnreserveRailTrackdir(next, TRACKDIR_X_NE);

	{
		PortalExitReservationAttempt attempt(slow);
		REQUIRE(TryReserveRailTrackdir(slow, next, TRACKDIR_X_SW));
		UnreserveRailTrackdir(next, TRACKDIR_X_SW);
		/* Rebooking via the native track API has no transaction owner. */
		REQUIRE(TryReserveRailTrack(next, TRACK_X));
	}
	CHECK(HasReservedTracks(next, TRACK_BIT_X));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Expert braking does not use signals behind a surface gap between tunnels")
{
	AutoRestoreBackup aspect_limit(_settings_game.vehicle.realistic_braking_aspect_limited, uint8_t{TRBALM_ON});
	AutoRestoreBackup aspects(_extra_aspects, uint8_t{2});
	AutoRestoreBackup style_aspects(_default_signal_style_lookahead_extra_aspects, uint8_t{0});
	AutoRestoreBackup style_masks(_signal_style_masks, decltype(_signal_style_masks){});
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->tcache.cached_max_curve_speed = 500;
	slow->gcache.cached_max_track_speed = 500;
	slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = 20;
	Place(slow, 20, 10);
	slow->vehstatus.Set(VehState::Hidden);
	const auto step = [](uint x) { return UndergroundRouteStep{TileXY(x, 10), TRACKDIR_X_SW, 0, 0}; };
	const auto add_signal = [&](uint x) {
		const auto tile = step(x).tile;
		auto [it, inserted] = _buried_tracks.emplace(std::pair{0, tile},
				BuriedTrack{tile, 0, FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL), TRACK_BIT_X, _current_company.base()});
		REQUIRE(inserted);
		SetBit(it->second.signals, TRACKDIR_X_SW);
	};
	const auto cleanup = scope_guard([&] {
		for (uint x : {10u, 19u, 23u, 25u}) _buried_tracks.erase({0, step(x).tile});
	});
	add_signal(10);
	add_signal(19);
	add_signal(23);
	add_signal(25);
	const auto speed_limit = [&](uint previous_x) {
		std::vector<UndergroundRouteStep> route;
		if (previous_x != 0) route.push_back(step(previous_x));
		for (uint x = 20; x <= 32; ++x) route.push_back(step(x));
		REQUIRE(_underground_reservations.Restore(slow->index, route, 0));
		const auto limit = slow->GetCurrentMaxSpeedInfo().advisory_max_speed;
		REQUIRE(_underground_reservations.ReleaseThrough(slow->index, route.size()));
		return limit;
	};
	const int current_tunnel_only = speed_limit(0);
	CHECK(speed_limit(10) == current_tunnel_only);
	CHECK(speed_limit(19) < current_tunnel_only);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Braking follows a booked surface link from one tunnel to the next")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	auto *rail_type = const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL));
	AutoRestoreBackup rail_label(rail_type->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup rail_speed(rail_type->max_speed, uint16_t{0});
	const bool intermediate = GENERATE(false, true);
	const auto tile = [](uint x) { return TileXY(x, 18); };
	constexpr Trackdir td = TRACKDIR_X_SW;
	const uint32_t label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	const uint final_entry = intermediate ? 31 : 24;
	for (uint x : {17u, 18u, 25u, intermediate ? 26u : 25u, final_entry + 1}) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	for (uint x : {16u, 18u, 24u}) _unfinished_portals.emplace(tile(x), label);
	if (intermediate) {
		_unfinished_portals.emplace(tile(26), label);
		_unfinished_portals.emplace(tile(final_entry), label);
		_buried_tracks.emplace(std::pair{0, tile(25)}, BuriedTrack{tile(25), 0, label, TRACK_BIT_X, _current_company.base()});
	}
	for (uint x = 15; x < final_entry; ++x) {
		if ((x >= 16 && x <= 18) || (x >= 24 && x <= 26)) continue;
		MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		REQUIRE(TryReserveRailTrack(tile(x), TRACK_X));
	}
	std::vector<UndergroundRouteStep> route;
	for (uint x : {16u, 17u, 18u, 24u, 25u, 26u}) route.push_back({tile(x), td, 0, 0});
	if (intermediate) {
		for (uint x = final_entry; x < final_entry + 4; ++x) route.push_back({tile(x), td, 0, 0});
	}
	const auto cleanup = scope_guard([&] {
		if (_underground_reservations.Claims().contains(slow->index)) _underground_reservations.ReleaseThrough(slow->index, route.size());
		for (uint x : {16u, 18u, 24u, 26u, final_entry}) _unfinished_portals.erase(tile(x));
		_buried_tracks.erase({0, tile(25)});
	});
	REQUIRE(GetUndergroundApproach(tile(15), td) == tile(16));
	REQUIRE(GetUndergroundApproach(tile(23), td) == tile(24));
	REQUIRE(IsBuriedPortalExit(route[2]));
	if (intermediate) {
		REQUIRE(IsBuriedPortalExit(route[5]));
		REQUIRE(GetUndergroundApproach(tile(final_entry - 1), td) == tile(final_entry));
	}
	REQUIRE(_underground_reservations.Restore(slow->index, route, 0));
	_underground_reservations.SetJoinedExit(slow->index, tile(18));
	if (intermediate) _underground_reservations.SetJoinedExit(slow->index, tile(26));

	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->tcache.cached_max_curve_speed = 500;
	slow->gcache.cached_max_track_speed = 500;
	slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = 20;
	slow->gcache.cached_weight = 80;
	slow->gcache.cached_power = 900;
	Place(slow, 15, 18);
	FillTrainReservationLookAhead(slow);
	REQUIRE(slow->lookahead != nullptr);
	REQUIRE(slow->lookahead->reservation_end_tile == tile(final_entry - 1));
	REQUIRE(BuriedExitReservationPassesThroughTrackdir(slow, tile(19), td, tile(18)));
	const int advance = slow->lookahead->current_position + 2 * TILE_SIZE;
	Place(slow, 17, 18);
	slow->tile = tile(16);
	slow->vehstatus.Set(VehState::Hidden);
	slow->lookahead->current_position = advance;
	REQUIRE(IsTrainOnBuriedRail(slow));

	CHECK(BuriedReservationReachesLookAhead(slow, tile(18)));
	if (intermediate) {
		/* The native endpoint sits beyond the second tunnel and the first
		 * outlet's local proof must stop at the intermediate mouth. */
		CHECK_FALSE(BuriedExitReservationPassesThroughTrackdir(slow, tile(final_entry - 1), td, tile(18)));
		const auto gap = tile(21);
		UnreserveRailTrack(gap, TRACK_X);
		CHECK_FALSE(BuriedReservationReachesLookAhead(slow, tile(18)));
		REQUIRE(TryReserveRailTrack(gap, TRACK_X));
		_underground_reservations.ForgetJoinedExit(slow->index, tile(26));
		CHECK_FALSE(BuriedReservationReachesLookAhead(slow, tile(18)));
		_underground_reservations.SetJoinedExit(slow->index, tile(26));
		slow->lookahead->reservation_end_trackdir = ReverseTrackdir(td);
		CHECK_FALSE(BuriedReservationReachesLookAhead(slow, tile(18)));
		slow->lookahead->reservation_end_trackdir = td;

		/* The native follower can skip a platform in one step. A reserved
		 * far tile alone does not prove a route over its missing middle. */
		auto *platform = Station::Create(tile(20));
		platform->owner = _current_company;
		platform->facilities = {StationFacility::Train};
		platform->train_station = TileArea(tile(20), 3, 1);
		for (uint x : {20u, 21u, 22u}) {
			MakeRailStation(tile(x), _current_company, platform->index, Axis::X, 0, RAILTYPE_RAIL);
			SetRailStationReservation(tile(x), true);
		}
		CHECK(BuriedReservationReachesLookAhead(slow, tile(18)));
		SetRailStationReservation(tile(21), false);
		CHECK_FALSE(BuriedReservationReachesLookAhead(slow, tile(18)));
		for (uint x : {20u, 21u, 22u}) {
			MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
			REQUIRE(TryReserveRailTrack(tile(x), TRACK_X));
		}
	}

	const int connected = slow->GetCurrentMaxSpeedInfo().strict_max_speed;
	if (intermediate) {
		_underground_reservations.ForgetJoinedExit(slow->index, tile(26));
		CHECK(slow->GetCurrentMaxSpeedInfo().strict_max_speed < connected);
		_underground_reservations.SetJoinedExit(slow->index, tile(26));
		auto *electric_rail = const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_ELECTRIC));
		AutoRestoreBackup electric_label(electric_rail->label, RAILTYPE_LABEL_ELECTRIC);
		AutoRestoreBackup electric_speed(electric_rail->max_speed, uint16_t{25});
		AutoRestoreBackup buried_label(_buried_tracks.at({0, tile(25)}).label, FlattenNewGRFLabel(RAILTYPE_LABEL_ELECTRIC));
		CHECK(slow->GetCurrentMaxSpeedInfo().strict_max_speed < connected);
	}
	/* A preview with the same endpoint but no committed outlet must still
	 * enforce the earlier stopping boundary. */
	_underground_reservations.ForgetJoinedExit(slow->index, tile(18));
	CHECK(slow->GetCurrentMaxSpeedInfo().strict_max_speed < connected);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "A surface approach cannot use a lower crossing as its portal reservation")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	const auto tile = [](uint x) { return TileXY(x, 18); };
	constexpr Trackdir td = TRACKDIR_X_SW;
	const auto mouth = tile(24);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	for (uint y : {18u, 19u}) {
		for (uint x : {23u, 24u}) SetTileHeight(TileXY(x, y), 1);
		for (uint x : {25u, 26u, 27u}) SetTileHeight(TileXY(x, y), 2);
	}
	_unfinished_portals.emplace(mouth, label);
	for (const auto &[level, rail] : {std::pair{0, mouth}, std::pair{0, tile(25)}, std::pair{1, tile(25)}}) {
		_buried_tracks.emplace(std::pair{level, rail}, BuriedTrack{rail, static_cast<int16_t>(level), label, TRACK_BIT_X, _current_company.base()});
	}
	const auto cleanup = scope_guard([&] {
		if (_underground_reservations.Claims().contains(slow->index)) _underground_reservations.ReleaseThrough(slow->index, 4);
		_unfinished_portals.erase(mouth);
		_buried_tracks.erase({0, mouth});
		_buried_tracks.erase({0, tile(25)});
		_buried_tracks.erase({1, tile(25)});
	});
	MakeRailNormal(tile(23), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(TryReserveRailTrack(tile(23), TRACK_X));
	REQUIRE(GetUndergroundApproach(tile(23), td) == mouth);
	Place(slow, 23, 18);
	slow->z_pos = TILE_HEIGHT;
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->tcache.cached_max_curve_speed = 500;
	slow->gcache.cached_max_track_speed = 500;
	slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = 20;
	slow->gcache.cached_weight = 80;
	slow->gcache.cached_power = 900;
	FillTrainReservationLookAhead(slow);
	REQUIRE(slow->lookahead != nullptr);
	REQUIRE(slow->lookahead->reservation_end_tile == tile(23));
	const int surface_limit = slow->GetCurrentMaxSpeedInfo().strict_max_speed;

	const std::vector<UndergroundRouteStep> lower{{mouth, td, 0, 0}, {tile(25), td, 0, 0}};
	REQUIRE_FALSE(IsBuriedPortal(lower.front()));
	REQUIRE(_underground_reservations.Restore(slow->index, lower, 0));
	CHECK(slow->GetCurrentMaxSpeedInfo().strict_max_speed == surface_limit);
	REQUIRE(_underground_reservations.ReleaseThrough(slow->index, lower.size()));

	const std::vector<UndergroundRouteStep> upper{{mouth, td, 1, 1}, {tile(25), td, 1, 1}};
	REQUIRE(IsBuriedPortal(upper.front()));
	REQUIRE(_underground_reservations.Restore(slow->index, upper, 0));
	CHECK(slow->GetCurrentMaxSpeedInfo().strict_max_speed > surface_limit);
	REQUIRE(_underground_reservations.ReleaseThrough(slow->index, upper.size()));

	SetBit(_buried_tracks.at({0, mouth}).signals, td);
	SetBit(_buried_tracks.at({1, tile(25)}).signals, td);
	std::vector<UndergroundRouteStep> combined = lower;
	combined.insert(combined.end(), upper.begin(), upper.end());
	REQUIRE(_underground_reservations.Restore(slow->index, combined, 0));
	TrainReservationLookAhead crossing;
	CHECK(AddBookedUndergroundLookAhead(crossing, slow, tile(23), td, 2) == 2 * TILE_SIZE);
	const auto signal = std::ranges::find_if(crossing.items, [](const auto &item) { return item.type == TRLIT_SIGNAL; });
	REQUIRE(signal != crossing.items.end());
	CHECK(signal->start == TILE_SIZE);
	CHECK(signal->z_pos == TILE_HEIGHT);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Migrated legacy mouth rules keep their reservation and tail execution contexts")
{
	AutoRestoreBackup rail_label{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL};
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup limited(_settings_game.vehicle.realistic_braking_aspect_limited, GENERATE(uint8_t{TRBALM_OFF}, uint8_t{TRBALM_ON}));
	const bool conditional_endpoint = GENERATE(false, true);
	const bool bidirectional = GENERATE(false, true);
	const bool reverse = bidirectional && GENERATE(false, true);
	const bool self_reference = bidirectional && !conditional_endpoint;
	CAPTURE(bidirectional, reverse);
	const auto tile = [reverse](uint x) { return TileXY(reverse ? 24 - x : x, 18); };
	const auto approach = tile(9), entry = tile(10), outlet = tile(14);
	const auto td = reverse ? TRACKDIR_X_NE : TRACKDIR_X_SW;
	const auto cleanup = scope_guard([&] {
		auto claim = _underground_reservations.Claims().find(slow->index);
		if (claim != _underground_reservations.Claims().end()) _underground_reservations.ReleaseThrough(slow->index, claim->second.route.size());
		for (uint x = 10; x <= 14; ++x) _buried_tracks.erase({0, tile(x)});
		_unfinished_portals.erase(entry);
		_unfinished_portals.erase(outlet);
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	for (uint x = 11; x <= 14; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	Town::Create()->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	const auto id = Tunnel::Create(reverse ? outlet : entry, reverse ? entry : outlet, 0, false)->index;
	MakeRailTunnel(entry, _current_company, id, TrackdirToExitdir(td), RAILTYPE_RAIL);
	MakeRailTunnel(outlet, _current_company, id, TrackdirToExitdir(ReverseTrackdir(td)), RAILTYPE_RAIL);
	SetTunnelBridgeSignalSimulationEntrance(entry);
	SetTunnelBridgeEntranceSignalState(entry, SignalState::Green);
	SetTunnelBridgeSignalSimulationSpacing(entry, 4);
	SetTunnelBridgeSignalSimulationExit(outlet);
	SetTunnelBridgePBS(outlet, true);
	if (bidirectional) {
		SetTunnelBridgeSignalSimulationExit(entry);
		SetTunnelBridgeSignalSimulationEntrance(outlet);
		SetTunnelBridgeEntranceSignalState(outlet, SignalState::Green);
		SetTunnelBridgeSignalSimulationSpacing(outlet, 4);
		SetTunnelBridgePBS(entry, true);
	}

	for (uint x : {5u, 8u, 9u, 15u, 16u, 17u, 18u, 19u}) MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x : {5u, 8u, 18u}) {
		SB(_m[tile(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile(x), SignalAlongTrackdir(td));
		SetSignalType(tile(x), TRACK_X, SignalType::Path);
	}
	auto *station = Station::Create(tile(20));
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(station->xy, 1, 1);
	station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
	MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	slow->current_order.MakeGoToStation(station->index);
	slow->SetDestTile(station->xy);
	Place(slow, TileX(tile(8)), 18);
	slow->direction = TrackdirToDirection(td);

	auto *end_slot = TraceRestrictSlot::Create(_current_company);
	auto *pass_slot = TraceRestrictSlot::Create(_current_company);
	auto *entry_slot = TraceRestrictSlot::Create(_current_company);
	auto *entry_program = GetTraceRestrictProgram(MakeTraceRestrictRefId(entry, TRACK_X), true);
	auto *exit_program = GetTraceRestrictProgram(MakeTraceRestrictRefId(outlet, TRACK_X), true);
	if (!self_reference) TraceRestrictCreateProgramMapping(MakeTraceRestrictRefId(tile(5), TRACK_X), exit_program);
	TraceRestrictInstructionItem take{}, condition{}, pass{}, release{}, endif{};
	take.SetType(TRIT_SLOT);
	take.SetCombinedAuxCondOpField(TRSCOF_PBS_RES_END_ACQ_WAIT);
	take.SetValue(end_slot->index.base());
	entry_program->items = {take.AsProgramItem()};
	condition.SetType(TRIT_COND_PBS_ENTRY_SIGNAL);
	condition.SetCondOp(TRCO_ISNOT);
	condition.SetValue(EncodeTraceRestrictPreviousSignal(td));
	pass.SetType(TRIT_SLOT);
	pass.SetCombinedAuxCondOpField(TRSCOF_ACQUIRE_WAIT);
	release.SetType(TRIT_SLOT);
	release.SetCombinedAuxCondOpField(TRSCOF_RELEASE_BACK);
	pass.SetValue(pass_slot->index.base());
	release.SetValue(pass_slot->index.base());
	endif.SetType(TRIT_COND_ENDIF);
	exit_program->items = {condition.AsProgramItem(), TraceRestrictProgramItem{(self_reference ? outlet : tile(8)).base()},
			pass.AsProgramItem(), release.AsProgramItem(), endif.AsProgramItem()};
	if (conditional_endpoint) {
		auto at_predecessor = condition;
		at_predecessor.SetCondOp(TRCO_IS);
		auto at_reservation = pass;
		at_reservation.SetValue(entry_slot->index.base());
		entry_program->items = {at_predecessor.AsProgramItem(), TraceRestrictProgramItem{tile(8).base()},
				take.AsProgramItem(), at_reservation.AsProgramItem(), endif.AsProgramItem()};
	}
	REQUIRE(entry_program->Validate().Succeeded());
	REQUIRE(exit_program->Validate().Succeeded());
	TraceRestrictInstructionItem deny{};
	deny.SetType(TRIT_PF_DENY);
	if (bidirectional) {
		/* The outlet sees itself during route selection. A live callback
		 * must not treat its missing predecessor as a pathfinding decision. */
		TraceRestrictInstructionItem outcome{};
		outcome.SetType(TRIT_PF_PENALTY);
		outcome.SetValue(70);
		exit_program->items.insert(exit_program->items.end() - 1, self_reference ? deny.AsProgramItem() : outcome.AsProgramItem());
		REQUIRE(exit_program->Validate().Succeeded());
	}
	auto configured_exit_items = exit_program->items;
	if (self_reference) {
		TraceRestrictInstructionItemRef(configured_exit_items.front().edit_base()).SetValue(EncodeTraceRestrictPreviousSignal(td, 0));
	}

	for (const auto endpoint : {entry, approach}) {
		CAPTURE(endpoint);
		const bool migrated = endpoint == approach;
		if (migrated) {
			MigrateLegacyRailTunnels();
			REQUIRE(Tunnel::GetIfValid(id) == nullptr);
			CHECK(GetBuriedSignalProgram(_buried_tracks.at({0, entry}), TRACK_X) == entry_program);
			CHECK(GetBuriedSignalProgram(_buried_tracks.at({0, outlet}), TRACK_X) == exit_program);
			CHECK(GetExistingTraceRestrictProgram(tile(5), TRACK_X) == (self_reference ? nullptr : exit_program));
			CHECK(exit_program->GetReferenceCount() == (self_reference ? 1 : 2));
			CHECK(exit_program->items == configured_exit_items);
			CHECK(GetBuriedLegacySignal({entry, td, 0, 0}) == BuriedLegacySignal::EntranceEnd);
			CHECK(GetBuriedLegacySignal({outlet, td, 0, 0}) == BuriedLegacySignal::PbsOutlet);
			if (bidirectional) {
				CHECK(GetBuriedLegacySignal({entry, ReverseTrackdir(td), 0, 0}) == BuriedLegacySignal::PbsOutlet);
				CHECK(GetBuriedLegacySignal({outlet, ReverseTrackdir(td), 0, 0}) == BuriedLegacySignal::EntranceEnd);
				CHECK(GetBuriedLegacySignal({outlet, td, 1, 1}) == BuriedLegacySignal::None);
			}
		}
		REQUIRE(end_slot->Occupy(medium));
		CHECK_FALSE(IsWaitingPositionFree(slow, endpoint, td));
		CHECK_FALSE(end_slot->IsOccupant(slow->index));
		end_slot->Vacate(medium);
		PBSWaitingPositionRestrictedSignalState waiting;
		REQUIRE(IsWaitingPositionFree(slow, endpoint, td, false, &waiting));
		CHECK(waiting.prog == entry_program);
		CHECK_FALSE(end_slot->IsOccupant(slow->index));
		{
			TraceRestrictSlotReservation aborted(slow->index);
			waiting.TraceRestrictExecuteResEndSlot(slow);
			CHECK(end_slot->IsOccupant(slow->index));
		}
		CHECK_FALSE(end_slot->IsOccupant(slow->index));
		CHECK_FALSE(entry_slot->IsOccupant(slow->index));
		waiting.TraceRestrictExecuteResEndSlot(slow);
		CHECK(end_slot->IsOccupant(slow->index));
		CHECK(entry_slot->IsOccupant(slow->index) == conditional_endpoint);
		end_slot->Vacate(slow);
		entry_slot->Vacate(slow);
	}

	REQUIRE(YapfTrainPlanRoute(slow, approach, td, 1000).complete);
	if (bidirectional) {
		if (self_reference) {
			TraceRestrictInstructionItemRef(exit_program->items.front().edit_base()).SetCondOp(TRCO_IS);
		} else {
			exit_program->items[4] = deny.AsProgramItem();
		}
		REQUIRE(exit_program->Validate().Succeeded());
		CHECK_FALSE(YapfTrainPlanRoute(slow, approach, td, 1000).complete);
		CHECK_FALSE(pass_slot->IsOccupant(slow->index));
		exit_program->items = configured_exit_items;
		REQUIRE(exit_program->Validate().Succeeded());
	}
	CHECK_FALSE(pass_slot->IsOccupant(slow->index));
	CHECK_FALSE(end_slot->IsOccupant(slow->index));
	const UndergroundRouteStep exit_step{outlet, td, 0, 0};
	std::vector<UndergroundRouteStep> route;
	for (uint x = 10; x <= 14; ++x) route.push_back({tile(x), td, 0, 0});
	REQUIRE(TryReserveRailTrack(tile(8), TRACK_X));
	REQUIRE(TryReserveRailTrack(approach, TRACK_X));
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->tcache.cached_deceleration = 20;
	slow->gcache.cached_weight = 80;
	slow->gcache.cached_power = 800;
	FillTrainReservationLookAhead(slow);
	REQUIRE(slow->lookahead != nullptr);
	REQUIRE(slow->lookahead->reservation_end_tile == approach);
	REQUIRE(_underground_reservations.TryReserve(slow->index, route));
	REQUIRE(ReserveBuriedSignalProgram(slow->index, route.front()));
	CHECK_FALSE(entry_slot->IsOccupant(slow->index));
	PBSWaitingPositionRestrictedSignalState after_entry;
	CHECK(IsWaitingPositionFree(slow, approach, td, false, &after_entry, true));
	CHECK(after_entry.prog == nullptr);
	REQUIRE(TryReserveRailTrackdir(medium, tile(15), td));
	CHECK_FALSE(_underground_reservations.ExtendAtSignal(slow->index));
	CHECK_FALSE(pass_slot->IsOccupant(slow->index));
	CHECK(HasReservedTracks(tile(15), TRACK_BIT_X));
	UnreserveRailTrack(tile(15), TRACK_X);
	REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
	CHECK(pass_slot->IsOccupant(slow->index));
	ReleaseBuriedSignalAtTail(slow->index, exit_step);
	CHECK_FALSE(pass_slot->IsOccupant(slow->index));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Legacy simulated PBS exit references follow the physical signal")
{
	const auto tile = [](uint x) { return TileXY(x, 18); };
	const auto entry = tile(10), outlet = tile(20);
	constexpr Trackdir td = TRACKDIR_X_SW;
	const bool move_program = GENERATE(false, true);
	const auto original_value = GENERATE(uint16_t{0}, EncodeTraceRestrictPreviousSignal(td));
	for (uint x = 11; x <= 20; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	const auto cleanup = scope_guard([&] {
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		RebuildTownKdtree();
		_tunnel_pool.CleanPool();
	});
	Town::Create()->xy = TileXY(10, 22);
	RebuildTownKdtree();
	ResetObjects();
	AutoRestoreBackup rail_label{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL};
	AutoRestoreBackup signal_lookahead{_settings_game.pf.yapf.rail_look_ahead_max_signals, uint32_t{10}};
	const auto tunnel = Tunnel::Create(entry, outlet, 0, false)->index;
	MakeRailTunnel(entry, _current_company, tunnel, DiagDirection::SW, RAILTYPE_RAIL);
	MakeRailTunnel(outlet, _current_company, tunnel, DiagDirection::NE, RAILTYPE_RAIL);
	SetTunnelBridgeSignalSimulationEntrance(entry);
	SetTunnelBridgeEntranceSignalState(entry, SignalState::Green);
	SetTunnelBridgeSignalSimulationSpacing(entry, 3);
	SetTunnelBridgeSignalSimulationExit(outlet);
	SetTunnelBridgePBS(outlet, true);
	SetTunnelBridgeExitSignalState(outlet, SignalState::Green);
	for (uint x : {4u, 7u, 8u, 9u, 21u, 22u, 23u}) MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x : {4u, 8u, 23u}) {
		SB(_m[tile(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile(x), SignalAlongTrackdir(td));
		SetSignalType(tile(x), TRACK_X, SignalType::Path);
		SetSignalStateByTrackdir(tile(x), td, SignalState::Green);
	}
	MakeRailDepot(tile(24), _current_company, DepotID{0}, DiagDirection::NE, RAILTYPE_RAIL);
	Place(slow, move_program ? 7 : 8, 18);
	slow->current_order.MakeGoToDepot(DepotID{0}, {});
	slow->SetDestTile(tile(24));
	const auto can_route = [&] { return YapfTrainPlanRoute(slow, tile(move_program ? 7 : 9), td, 1000).complete; };
	REQUIRE(can_route());

	const TileIndex program_tile = move_program ? entry : tile(23);
	const TileIndex referenced_head = move_program ? tile(8) : outlet;
	auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(program_tile, TRACK_X), true);
	REQUIRE(program != nullptr);
	TraceRestrictCreateProgramMapping(MakeTraceRestrictRefId(tile(4), TRACK_X), program);
	TraceRestrictInstructionItem condition{}, deny{}, endif{};
	condition.SetType(TRIT_COND_PBS_ENTRY_SIGNAL);
	condition.SetValue(original_value);
	deny.SetType(TRIT_PF_DENY);
	endif.SetType(TRIT_COND_ENDIF);
	program->items = {condition.AsProgramItem(), TraceRestrictProgramItem{referenced_head.base()}, deny.AsProgramItem(), endif.AsProgramItem()};
	REQUIRE(program->Validate().Succeeded());
	CHECK_FALSE(can_route());
	if (move_program) {
		SetSignalType(referenced_head, TRACK_X, SignalType::Block);
		YapfNotifyTrackLayoutChange(referenced_head, TRACK_X);
		CHECK(can_route());
		SetSignalType(referenced_head, TRACK_X, SignalType::Path);
		YapfNotifyTrackLayoutChange(referenced_head, TRACK_X);
	}

	/* A live reservation action has different visibility of the simulated interior. */
	TraceRestrictInstructionItem wait{};
	wait.SetType(TRIT_WAIT_AT_PBS);
	wait.SetValue(TRWAPVF_WAIT_AT_PBS);
	program->items[2] = wait.AsProgramItem();
	REQUIRE(program->Validate().Succeeded());
	MigrateLegacyRailTunnels();
	REQUIRE(Tunnel::GetIfValid(tunnel) != nullptr);
	CHECK(TraceRestrictInstructionItem{program->items[0].base()}.GetValue() == original_value);
	program->items[2] = deny.AsProgramItem();
	REQUIRE(program->Validate().Succeeded());

	/* Preserve the old reference if the staged footprint cannot be installed. */
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	_buried_tracks.emplace(std::pair{0, outlet}, BuriedTrack{outlet, 0, label, TRACK_BIT_Y, _current_company.base()});
	const auto old_items = program->items;
	MigrateLegacyRailTunnels();
	REQUIRE(Tunnel::GetIfValid(tunnel) != nullptr);
	CHECK(program->items == old_items);
	_buried_tracks.erase({0, outlet});

	MigrateLegacyRailTunnels();
	REQUIRE(Tunnel::GetIfValid(tunnel) == nullptr);
	CHECK(GetExistingTraceRestrictProgram(tile(4), TRACK_X) == program);
	if (move_program) {
		CHECK(GetBuriedSignalProgram(_buried_tracks.at({0, entry}), TRACK_X) == program);
	} else {
		CHECK(GetExistingTraceRestrictProgram(tile(23), TRACK_X) == program);
	}
	CHECK(program->GetReferenceCount() == 2);
	CHECK(program->items[1] == old_items[1]);
	CHECK(program->items[2] == old_items[2]);
	const auto expected = move_program ? original_value : EncodeTraceRestrictPreviousSignal(td, 0);
	CHECK(TraceRestrictInstructionItem{program->items[0].base()}.GetValue() == expected);
	CHECK_FALSE(can_route());
	if (move_program) {
		SetSignalType(referenced_head, TRACK_X, SignalType::Block);
		YapfNotifyTrackLayoutChange(referenced_head, TRACK_X);
		CHECK(can_route());
		SetSignalType(referenced_head, TRACK_X, SignalType::Path);
		YapfNotifyTrackLayoutChange(referenced_head, TRACK_X);
	}
	MigrateLegacyRailTunnels();
	CHECK(TraceRestrictInstructionItem{program->items[0].base()}.GetValue() == expected);
	for (auto value : {EncodeTraceRestrictPreviousSignal(td, -1), EncodeTraceRestrictPreviousSignal(ReverseTrackdir(td), 0)}) {
		TraceRestrictInstructionItemRef{program->items[0].edit_base()}.SetValue(value);
		CHECK(can_route());
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Exact previous signal validation reads the reference before the next instruction")
{
	TraceRestrictInstructionItem condition{}, penalty{}, endif{};
	condition.SetType(TRIT_COND_PBS_ENTRY_SIGNAL);
	condition.SetValue(EncodeTraceRestrictPreviousSignal(TRACKDIR_X_SW, 3));
	penalty.SetType(TRIT_PF_PENALTY);
	penalty.SetValue(5000);
	endif.SetType(TRIT_COND_ENDIF);
	auto *program = TraceRestrictProgram::Create();
	const auto cleanup = scope_guard([&] { delete program; });
	program->items = {condition.AsProgramItem(), TraceRestrictProgramItem{TileXY(21, 18).base()}, penalty.AsProgramItem(), endif.AsProgramItem()};
	CHECK(program->Validate().Succeeded());

	/* A valid instruction after the condition must not mask an invalid reference. */
	penalty.SetValue(10);
	program->items[1] = TraceRestrictProgramItem{INVALID_TILE.base()};
	program->items[2] = penalty.AsProgramItem();
	CHECK(program->Validate().Failed());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Previous signal restrictions retain track, direction and level across a portal")
{
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup<uint32_t> native_lookahead(_settings_game.pf.yapf.rail_look_ahead_max_signals, 10);
	const auto tile = [](uint x) { return TileXY(x, 18); };
	constexpr Trackdir td = TRACKDIR_X_SW;
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	const auto entrance = tile(20), exit = tile(24);
	for (uint x = 21; x <= 24; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	_unfinished_portals.emplace(entrance, label);
	_unfinished_portals.emplace(exit, label);
	const auto cleanup = scope_guard([&] {
		_unfinished_portals.erase(entrance);
		_unfinished_portals.erase(exit);
		for (uint x : {21u, 22u, 23u}) _buried_tracks.erase({0, tile(x)});
		_buried_tracks.erase({-1, tile(21)});
	});
	for (uint x : {21u, 22u, 23u}) {
		_buried_tracks.emplace(std::pair{0, tile(x)}, BuriedTrack{tile(x), 0, label, TRACK_BIT_X, _current_company.base()});
	}
	_buried_tracks.emplace(std::pair{-1, tile(21)}, BuriedTrack{tile(21), -1, label, TRACK_BIT_X, _current_company.base()});
	SetBit(_buried_tracks.at({-1, tile(21)}).signals, td);
	SetBit(_buried_tracks.at({0, tile(21)}).signals, td);
	SetBit(_buried_tracks.at({0, tile(22)}).signals, td);
	for (uint x : {18u, 19u, 25u}) MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	SB(_m[tile(18)].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(tile(18), SignalAlongTrackdir(td));
	SetSignalType(tile(18), TRACK_X, SignalType::Path);
	Place(slow, 18, 18);

	auto *program = TraceRestrictProgram::Create();
	const auto set_reference = [&](TileIndex target, Trackdir direction, int level, bool legacy = false) {
		TraceRestrictInstructionItem condition{}, deny{}, endif{};
		condition.SetType(TRIT_COND_PBS_ENTRY_SIGNAL);
		condition.SetValue(legacy ? 0 : EncodeTraceRestrictPreviousSignal(direction, level));
		deny.SetType(TRIT_PF_DENY);
		endif.SetType(TRIT_COND_ENDIF);
		program->items = {condition.AsProgramItem(), TraceRestrictProgramItem{target.base()}, deny.AsProgramItem(), endif.AsProgramItem()};
		REQUIRE(program->Validate().Succeeded());
	};
	_buried_tracks.at({0, tile(22)}).signal_programs[TRACK_X] = program->index.base() + 1;
	set_reference(tile(21), td, 0);
	CHECK_FALSE(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));
	set_reference(tile(21), td, -1);
	CHECK(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));
	set_reference(tile(21), ReverseTrackdir(td), 0);
	CHECK(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));
	set_reference(tile(21), td, 0, true);
	CHECK(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));

	/* The first underground signal can refer to the incoming native signal. */
	_buried_tracks.at({0, tile(22)}).signal_programs[TRACK_X] = 0;
	_buried_tracks.at({0, tile(21)}).signal_programs[TRACK_X] = program->index.base() + 1;
	set_reference(tile(18), td, INT16_MIN);
	for (SignalState state : {SignalState::Red, SignalState::Green}) {
		SetSignalStateByTrackdir(tile(18), td, state);
		CHECK_FALSE(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));
	}
	set_reference(tile(18), td, INT16_MIN, true);
	CHECK_FALSE(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));

	/* A ground program evaluating a train inside reads the head on its owned layer. */
	const std::vector<UndergroundRouteStep> claim{{entrance, td, 0, 0}, {tile(21), td, 0, 0}, {tile(22), td, 0, 0}};
	REQUIRE(_underground_reservations.Restore(slow->index, claim, 0));
	Place(slow, 21, 18);
	slow->tile = entrance;
	slow->vehstatus.Set(VehState::Hidden);
	const auto previous = VehiclePosTraceRestrictPreviousSignalCallback(slow, nullptr, TRPESAF_VEH_POS);
	CHECK(previous == TraceRestrictPreviousSignal{tile(21), td, 0});
	TraceRestrictProgramInput input(tile(25), td, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
	const auto denies = [&] {
		TraceRestrictProgramResult result;
		program->Execute(slow, input, result);
		return (result.flags & TRPRF_DENY) != 0;
	};
	set_reference(tile(21), td, -1);
	CHECK_FALSE(denies());
	set_reference(tile(21), td, 0);
	CHECK(denies());
	REQUIRE(_underground_reservations.ReleaseThrough(slow->index, claim.size()));

	/* A native route search can evaluate the surface signal beyond a tunnel
	 * before either the crossing or its outlet is reserved. */
	_buried_tracks.at({0, tile(21)}).signal_programs[TRACK_X] = 0;
	Place(slow, 18, 18);
	slow->vehstatus.Reset(VehState::Hidden);
	SB(_m[tile(25)].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(tile(25), SignalAlongTrackdir(td));
	SetSignalType(tile(25), TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(tile(25), td, SignalState::Green);
	const auto depot = tile(26);
	MakeRailDepot(depot, _current_company, DepotID{0}, DiagDirection::NE, RAILTYPE_RAIL);
	slow->current_order.MakeGoToDepot(DepotID{0}, {});
	slow->SetDestTile(depot);
	REQUIRE(FindUndergroundConnections(entrance, exit, nullptr, slow).exits.contains(exit));
	const auto unprogrammed = YapfTrainPlanRoute(slow, tile(19), td, 1000);
	CAPTURE(int(unprogrammed.reason), unprogrammed.path.size());
	REQUIRE(unprogrammed.complete);
	TraceRestrictCreateProgramMapping(MakeTraceRestrictRefId(tile(25), TRACK_X), program);
	set_reference(tile(22), td, -1);
	CHECK(YapfTrainPlanRoute(slow, tile(19), td, 1000).complete);
	set_reference(tile(22), td, 0);
	CHECK_FALSE(YapfTrainPlanRoute(slow, tile(19), td, 1000).complete);

	/* A matching underground program also contributes its penalty to the
	 * native route cost across the underground arc. */
	set_reference(tile(22), td, -1);
	auto *buried_penalty = TraceRestrictProgram::Create();
	TraceRestrictInstructionItem condition{}, penalty{}, endif{};
	condition.SetType(TRIT_COND_PBS_ENTRY_SIGNAL);
	condition.SetValue(EncodeTraceRestrictPreviousSignal(td, 0));
	penalty.SetType(TRIT_PF_PENALTY);
	penalty.SetValue(523);
	endif.SetType(TRIT_COND_ENDIF);
	buried_penalty->items = {condition.AsProgramItem(), TraceRestrictProgramItem{tile(21).base()}, penalty.AsProgramItem(), endif.AsProgramItem()};
	REQUIRE(buried_penalty->Validate().Succeeded());
	const auto plain = YapfTrainPlanRoute(slow, tile(19), td, 1000);
	REQUIRE(plain.complete);
	_buried_tracks.at({0, tile(22)}).signal_programs[TRACK_X] = buried_penalty->index.base() + 1;
	const auto restricted = YapfTrainPlanRoute(slow, tile(19), td, 1000);
	REQUIRE(restricted.complete);
	CHECK(restricted.destination_cost == plain.destination_cost + 523);
}

TEST_CASE_METHOD(AutomaticYieldFixture, "An out-of-sight tunnel outlet does not request an extra surface block")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup aspect_limit(_settings_game.vehicle.realistic_braking_aspect_limited, uint8_t{TRBALM_ON});
	AutoRestoreBackup aspects(_extra_aspects, uint8_t{2});
	AutoRestoreBackup style_aspects(_default_signal_style_lookahead_extra_aspects, uint8_t{1});
	AutoRestoreBackup style_masks(_signal_style_masks, decltype(_signal_style_masks){});
	const auto tile = [](uint x) { return TileXY(x, 18); };
	const auto entry = tile(20), outlet = tile(22);
	constexpr Trackdir direction = TRACKDIR_X_SW;
	for (uint x : {21u, 22u}) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	_unfinished_portals.emplace(entry, label);
	_unfinished_portals.emplace(outlet, label);
	const auto cleanup = scope_guard([&] {
		if (auto claim = _underground_reservations.Claims().find(slow->index); claim != _underground_reservations.Claims().end()) {
			_underground_reservations.ReleaseThrough(slow->index, claim->second.route.size());
		}
		_unfinished_portals.erase(entry);
		_unfinished_portals.erase(outlet);
		_buried_tracks.erase({0, tile(21)});
		_buried_tracks.erase({0, outlet});
	});
	_buried_tracks.emplace(std::pair{0, tile(21)}, BuriedTrack{tile(21), 0, label, TRACK_BIT_X, _current_company.base()});
	auto &outlet_rail = _buried_tracks.emplace(std::pair{0, outlet}, BuriedTrack{outlet, 0, label, TRACK_BIT_X, _current_company.base()}).first->second;
	SetBit(outlet_rail.signals, direction);
	for (uint x = 14; x <= 33; ++x) {
		if (x < 20 || x > 22) MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	}
	for (uint x : {25u, 29u}) {
		SB(_m[tile(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile(x), SignalAlongTrackdir(direction));
		SetSignalType(tile(x), TRACK_X, SignalType::Path);
	}
	auto *station = Station::Create(tile(33));
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(station->xy, 1, 1);
	station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
	MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	slow->current_order.MakeGoToStation(station->index);
	slow->dest_tile = station->xy;
	const std::vector<UndergroundRouteStep> route{{entry, direction, 0, 0}, {tile(21), direction, 0, 0}, {outlet, direction, 0, 0}};
	REQUIRE(IsBuriedPortalExit(route.back()));
	REQUIRE(GetUndergroundApproach(tile(19), direction) == entry);
	Place(slow, 14, 18);
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = 20;
	slow->gcache.cached_weight = 80;
	slow->gcache.cached_power = 900;
	slow->cur_speed = 30;
	for (uint x = 14; x <= 19; ++x) REQUIRE(TryReserveRailTrack(tile(x), TRACK_X));
	FillTrainReservationLookAhead(slow);
	REQUIRE(slow->lookahead->reservation_end_tile == tile(19));
	REQUIRE(slow->lookahead->reservation_end_position > 24);
	REQUIRE(_underground_reservations.TryReserve(slow->index, route));
	const auto &claim = _underground_reservations.Claims().at(slow->index);
	REQUIRE(claim.end == 2);
	REQUIRE(_underground_reservations.ExtendAtSignal(slow->index));
	CHECK(claim.HasJoinedExit(outlet));
	CHECK(HasReservedTracks(tile(19), TRACK_BIT_X));
	CHECK(HasReservedTracks(tile(24), TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(tile(25), TRACK_BIT_X));
	REQUIRE(slow->lookahead != nullptr);
	CHECK(slow->lookahead->reservation_end_tile == tile(19));
}


TEST_CASE_METHOD(AutomaticYieldFixture, "A no-stop outlet must acquire the native block in the same transaction")
{
	AutoRestoreBackup braking(_settings_game.vehicle.train_braking_model, uint8_t{TBM_REALISTIC});
	AutoRestoreBackup aspect_limit(_settings_game.vehicle.realistic_braking_aspect_limited, GENERATE(uint8_t{TRBALM_OFF}, uint8_t{TRBALM_ON}));
	AutoRestoreBackup aspects(_extra_aspects, uint8_t{2});
	AutoRestoreBackup style_aspects(_default_signal_style_lookahead_extra_aspects, uint8_t{1});
	AutoRestoreBackup style_masks(_signal_style_masks, decltype(_signal_style_masks){});
	const auto tile = [](uint x) { return TileXY(x, 18); };
	const auto entry = tile(20), outlet = tile(22);
	constexpr Trackdir direction = TRACKDIR_X_SW;
	for (uint x : {21u, 22u}) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	_unfinished_portals.emplace(entry, label);
	_unfinished_portals.emplace(outlet, label);
	const auto cleanup = scope_guard([&] {
		if (auto claim = _underground_reservations.Claims().find(slow->index); claim != _underground_reservations.Claims().end()) {
			_underground_reservations.ReleaseThrough(slow->index, claim->second.route.size());
		}
		_unfinished_portals.erase(entry);
		_unfinished_portals.erase(outlet);
		_buried_tracks.erase({0, tile(21)});
		_buried_tracks.erase({0, outlet});
	});
	_buried_tracks.emplace(std::pair{0, tile(21)}, BuriedTrack{tile(21), 0, label, TRACK_BIT_X, _current_company.base()});
	auto &outlet_rail = _buried_tracks.emplace(std::pair{0, outlet}, BuriedTrack{outlet, 0, label, TRACK_BIT_X, _current_company.base()}).first->second;
	SetBit(outlet_rail.signals, direction);
	for (uint x = 14; x <= 33; ++x) {
		if (x < 20 || x > 22) MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	}
	for (uint x : {25u, 29u}) {
		SB(_m[tile(x)].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(tile(x), SignalAlongTrackdir(direction));
		SetSignalType(tile(x), TRACK_X, SignalType::Path);
	}
	auto *station = Station::Create(tile(33));
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(station->xy, 1, 1);
	station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
	MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	slow->current_order.MakeGoToStation(station->index);
	slow->dest_tile = station->xy;
	const std::vector<UndergroundRouteStep> route{{entry, direction, 0, 0}, {tile(21), direction, 0, 0}, {outlet, direction, 0, 0}};
	REQUIRE(IsBuriedPortalExit(route.back()));
	REQUIRE(GetUndergroundApproach(tile(19), direction) == entry);
	Place(slow, 14, 18);
	slow->tcache.cached_tflags |= TCF_RL_BRAKING;
	slow->tcache.cached_deceleration = slow->tcache.cached_uncapped_decel = 20;
	slow->gcache.cached_weight = 80;
	slow->gcache.cached_power = 900;
	slow->cur_speed = 30;
	for (uint x = 14; x <= 19; ++x) REQUIRE(TryReserveRailTrack(tile(x), TRACK_X));
	FillTrainReservationLookAhead(slow);
	REQUIRE(slow->lookahead->reservation_end_tile == tile(19));
	REQUIRE(slow->lookahead->reservation_end_position > 24);
	auto *slot = TraceRestrictSlot::Create(_current_company);
	auto *program = TraceRestrictProgram::Create();
	TraceRestrictInstructionItem no_stop{}, obtain{};
	no_stop.SetType(TRIT_WAIT_AT_PBS);
	no_stop.SetValue(TRWAPVF_PBS_RES_END_WAIT);
	obtain.SetType(TRIT_SLOT);
	obtain.SetCombinedAuxCondOpField(TRSCOF_ACQUIRE_WAIT);
	obtain.SetValue(slot->index.base());
	program->items = {no_stop.AsProgramItem(), obtain.AsProgramItem()};
	REQUIRE(program->Validate().Succeeded());
	outlet_rail.signal_programs[TRACK_X] = program->index.base() + 1;
	/* An unchanged look-ahead endpoint is insufficient after losing
	 * an intermediate approach reservation. */
	UnreserveRailTrack(tile(18), TRACK_X);
	CHECK_FALSE(_underground_reservations.TryReserve(slow->index, route));
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	CHECK_FALSE(slot->IsOccupant(slow->index));
	REQUIRE(TryReserveRailTrack(tile(18), TRACK_X));
	const auto outside = tile(23);
	REQUIRE(TryReserveRailTrackdir(medium, outside, direction));
	const auto original_end = slow->lookahead->reservation_end_tile;
	CHECK_FALSE(_underground_reservations.TryReserve(slow->index, route));
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	CHECK_FALSE(slot->IsOccupant(slow->index));
	CHECK(HasReservedTracks(outside, TRACK_BIT_X));
	CHECK(slow->lookahead->reservation_end_tile == original_end);
	UnreserveRailTrack(outside, TRACK_X);

	/* A rule can refuse passage after the outlet's temporary slot exists. */
	SB(_m[outside].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(outside, SignalAlongTrackdir(direction));
	SetSignalType(outside, TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(outside, direction, SignalState::Red);
	auto *veto = GetTraceRestrictProgram(MakeTraceRestrictRefId(outside, TRACK_X), true);
	TraceRestrictInstructionItem condition{}, wait{}, endif{};
	condition.SetType(TRIT_COND_TRAIN_IN_SLOT);
	condition.SetValue(slot->index.base());
	wait.SetType(TRIT_WAIT_AT_PBS);
	wait.SetValue(TRWAPVF_WAIT_AT_PBS);
	endif.SetType(TRIT_COND_ENDIF);
	veto->items = {condition.AsProgramItem(), wait.AsProgramItem(), endif.AsProgramItem()};
	REQUIRE(veto->Validate().Succeeded());
	CHECK_FALSE(_underground_reservations.TryReserve(slow->index, route));
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	CHECK_FALSE(slot->IsOccupant(slow->index));
	CHECK_FALSE(HasReservedTracks(outside, TRACK_BIT_X));
	CHECK(HasReservedTracks(tile(19), TRACK_BIT_X));

	veto->items.clear();
	REQUIRE(veto->Validate().Succeeded());
	REQUIRE(_underground_reservations.TryReserve(slow->index, route));
	const auto &claim = _underground_reservations.Claims().at(slow->index);
	CHECK(claim.end == route.size());
	CHECK(claim.HasJoinedExit(outlet));
	CHECK(slot->IsOccupant(slow->index));
	CHECK(HasReservedTracks(tile(19), TRACK_BIT_X));
	CHECK(HasReservedTracks(tile(24), TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(tile(25), TRACK_BIT_X));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Buried PBS reservation end uses its directed wait program")
{
	AutoRestoreBackup brake(_settings_game.vehicle.realistic_braking_aspect_limited, GENERATE(uint8_t{TRBALM_OFF}, uint8_t{TRBALM_ON}));
	constexpr Trackdir td = TRACKDIR_X_SW;
	const auto tile = [](uint x) { return TileXY(x, 18); };
	const auto base = tile(19), entry = tile(20), limit = tile(22), next_limit = tile(24), exit = tile(26);
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	_unfinished_portals.emplace(entry, label);
	_unfinished_portals.emplace(exit, label);
	const auto cleanup = scope_guard([&] {
		for (const auto *train : {slow, medium}) {
			const auto claim = _underground_reservations.Claims().find(train->index);
			if (claim != _underground_reservations.Claims().end()) _underground_reservations.ReleaseThrough(train->index, claim->second.route.size());
		}
		for (uint x = 20; x <= 26; ++x) _buried_tracks.erase({0, tile(x)});
		_unfinished_portals.erase(entry);
		_unfinished_portals.erase(exit);
	});
	std::vector<UndergroundRouteStep> route;
	for (uint x = 20; x <= 26; ++x) {
		_buried_tracks.emplace(std::pair{0, tile(x)}, BuriedTrack{tile(x), 0, label, TRACK_BIT_X, _current_company.base()});
		route.push_back({tile(x), td, 0, 0});
	}
	auto *old_permit = TraceRestrictSlot::Create(_current_company);
	auto *pass_permit = TraceRestrictSlot::Create(_current_company);
	auto *end_permit = TraceRestrictSlot::Create(_current_company);
	for (auto *slot : {old_permit, pass_permit, end_permit}) slot->max_occupancy = 1;
	REQUIRE(old_permit->Occupy(slow));
	REQUIRE(end_permit->Occupy(medium));
	auto make_slot_action = [](TraceRestrictSlotSubtypeField subtype, const TraceRestrictSlot *slot) {
		TraceRestrictInstructionItem item{};
		item.SetType(TRIT_SLOT);
		item.SetCombinedAuxCondOpField(subtype);
		item.SetValue(slot->index.base());
		return item.AsProgramItem();
	};
	auto install = [&](TileIndex t, std::vector<TraceRestrictProgramItem> items) {
		auto *program = TraceRestrictProgram::Create();
		program->items = std::move(items);
		REQUIRE(program->Validate().Succeeded());
		auto &head = _buried_tracks.at({0, t});
		SetBit(head.signals, td);
		head.signal_programs[TRACK_X] = program->index.base() + 1;
		return program;
	};
	TraceRestrictInstructionItem wait{};
	wait.SetType(TRIT_WAIT_AT_PBS);
	wait.SetValue(TRWAPVF_PBS_RES_END_WAIT);
	auto *first = install(limit, {wait.AsProgramItem(), make_slot_action(TRSCOF_ACQUIRE_WAIT, pass_permit),
			make_slot_action(TRSCOF_RELEASE_ON_RESERVE, old_permit)});
	auto *second = install(next_limit, {make_slot_action(TRSCOF_PBS_RES_END_ACQ_WAIT, end_permit)});
	MakeRailNormal(base, _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	Place(slow, 19, 18);
	REQUIRE_FALSE(IsWaitingPositionFreeTraceRestrictExecute(first, slow, limit, td));
	REQUIRE_FALSE(IsWaitingPositionFreeTraceRestrictExecute(second, slow, next_limit, td));

	const auto reserved = [&](TileIndex t) { return _underground_reservations.IsDirectionReserved(t, 0, td); };
	/* Reaching the first prohibited signal is possible, but a conflicting
	 * reservation after the second candidate makes the whole attempt fail. */
	REQUIRE(_underground_reservations.Restore(medium->index, {route[5]}, 0));
	const bool acquired = _underground_reservations.TryReserve(slow->index, route);
	if (acquired) {
		const auto reserved_end = _underground_reservations.Claims().at(slow->index).end;
		CAPTURE(reserved_end);
		FAIL("A conflicting continuation was reserved");
	}
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	CHECK_FALSE(reserved(entry));
	CHECK(reserved(tile(25)));
	CHECK(old_permit->IsOccupant(slow->index));
	CHECK_FALSE(pass_permit->IsOccupant(slow->index));
	CHECK(end_permit->IsOccupant(medium->index));
	REQUIRE(_underground_reservations.ReleaseThrough(medium->index, 1));
	/* Still a legal move: the second signal may be passed without taking
	 * its full reservation-end slot. */
	REQUIRE(_underground_reservations.TryReserve(slow->index, route));
	CHECK(_underground_reservations.Claims().at(slow->index).end == route.size());
	CHECK(pass_permit->IsOccupant(slow->index));
	CHECK_FALSE(old_permit->IsOccupant(slow->index));
	CHECK_FALSE(end_permit->IsOccupant(slow->index));
	REQUIRE(_underground_reservations.ReleaseThrough(slow->index, route.size()));

	end_permit->Vacate(medium);
	pass_permit->Vacate(slow);
	REQUIRE(old_permit->Occupy(slow));
	const std::vector<UndergroundRouteStep> previous{{tile(15), td, 0, 0}, {tile(16), td, 0, 0}};
	REQUIRE(_underground_reservations.Restore(slow->index, previous, 0));
	_underground_reservations.SetJoinedExit(slow->index, previous.back().tile);
	_underground_reservations.MarkEntryAnnounced(slow->index, previous.front().tile);
	{
		TraceRestrictSlotReservation approach(slow->index);
		REQUIRE(_underground_reservations.TryReserveFollowingPortal(slow->index, route));
		CHECK(end_permit->IsOccupant(slow->index));
		CHECK_FALSE(old_permit->IsOccupant(slow->index));
		/* Model the native half of the same approach rejecting the booking. */
		_underground_reservations.RollbackFollowingPortal(slow->index, route.size());
	}
	const auto &claim = _underground_reservations.Claims().at(slow->index);
	CHECK(claim.end == previous.size());
	CHECK(claim.HasJoinedExit(previous.back().tile));
	CHECK(claim.announced_entries == std::vector{previous.front().tile});
	CHECK(reserved(previous.back().tile));
	CHECK_FALSE(reserved(entry));
	CHECK(old_permit->IsOccupant(slow->index));
	CHECK_FALSE(pass_permit->IsOccupant(slow->index));
	CHECK_FALSE(end_permit->IsOccupant(slow->index));
	REQUIRE(_underground_reservations.Restore(medium->index, {route[0]}, 0));
	CHECK_FALSE(_underground_reservations.TryReserveFollowingPortal(slow->index, route));
	CHECK(reserved(entry));
	REQUIRE(_underground_reservations.ReleaseThrough(medium->index, 1));
	REQUIRE(_underground_reservations.TryReserveFollowingPortal(slow->index, route));
	CHECK(claim.end == previous.size() + 4);
	CHECK(claim.route[claim.end].tile == next_limit);
	CHECK(end_permit->IsOccupant(slow->index));
	CHECK_FALSE(old_permit->IsOccupant(slow->index));
	CHECK(pass_permit->IsOccupant(slow->index));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Native PBS veto reverts staged underground end slot actions")
{
	AutoRestoreBackup rail_label(const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->label, RAILTYPE_LABEL_RAIL);
	AutoRestoreBackup<uint32_t> native_lookahead(_settings_game.pf.yapf.rail_look_ahead_max_signals, 10);
	const bool outlet_no_stop = GENERATE(false, true);
	const auto tile = [](uint x) { return TileXY(x, 18); };
	constexpr Trackdir td = TRACKDIR_X_SW;
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	for (uint x = 21; x <= 25; ++x) {
		for (uint y : {18u, 19u}) SetTileHeight(TileXY(x, y), 1);
	}
	_unfinished_portals.emplace(tile(20), label);
	_unfinished_portals.emplace(tile(25), label);
	const auto cleanup = scope_guard([&] {
		const auto claim = _underground_reservations.Claims().find(slow->index);
		if (claim != _underground_reservations.Claims().end()) _underground_reservations.ReleaseThrough(slow->index, claim->second.route.size());
		_unfinished_portals.erase(tile(20));
		_unfinished_portals.erase(tile(25));
		for (uint x = 21; x <= 25; ++x) _buried_tracks.erase({0, tile(x)});
	});
	for (uint x = 21; x <= 25; ++x) {
		_buried_tracks.emplace(std::pair{0, tile(x)}, BuriedTrack{tile(x), 0, label, TRACK_BIT_X, _current_company.base()});
	}
	for (uint x : {15u, 16u, 17u, 18u, 19u, 26u, 27u}) MakeRailNormal(tile(x), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	auto *station = Station::Create(tile(28));
	station->owner = _current_company;
	station->facilities = {StationFacility::Train};
	station->train_station = TileArea(station->xy, 1, 1);
	station->rect.BeforeAddTile(station->xy, StationRect::ADD_FORCE);
	MakeRailStation(station->xy, _current_company, station->index, Axis::X, 0, RAILTYPE_RAIL);
	SB(_m[tile(17)].m5, 6, 2, to_underlying(RailTileType::Signals));
	SetPresentSignals(tile(17), SignalAlongTrackdir(td));
	SetSignalType(tile(17), TRACK_X, SignalType::Path);
	SetSignalStateByTrackdir(tile(17), td, SignalState::Green);
	auto *native = GetTraceRestrictProgram(MakeTraceRestrictRefId(tile(17), TRACK_X), true);
	auto *permit = TraceRestrictSlot::Create(_current_company);
	TraceRestrictInstructionItem through{}, condition{}, hold{}, endif{};
	through.SetType(TRIT_RESERVE_THROUGH);
	hold.SetType(TRIT_WAIT_AT_PBS);
	hold.SetValue(TRWAPVF_WAIT_AT_PBS);
	condition.SetType(TRIT_COND_TRAIN_IN_SLOT);
	condition.SetValue(permit->index.base());
	endif.SetType(TRIT_COND_ENDIF);
	native->items = {through.AsProgramItem(), condition.AsProgramItem(), hold.AsProgramItem(), endif.AsProgramItem()};
	REQUIRE(native->Validate().Succeeded());
	SetSignalAlwaysReserveThrough(tile(17), TRACK_X, true);
	auto *buried = TraceRestrictProgram::Create();
	TraceRestrictInstructionItem acquire{};
	acquire.SetType(TRIT_SLOT);
	acquire.SetCombinedAuxCondOpField(outlet_no_stop ? TRSCOF_ACQUIRE_WAIT : TRSCOF_PBS_RES_END_ACQ_WAIT);
	acquire.SetValue(permit->index.base());
	buried->items = {acquire.AsProgramItem()};
	REQUIRE(buried->Validate().Succeeded());
	if (outlet_no_stop) {
		TraceRestrictInstructionItem through_only{};
		through_only.SetType(TRIT_WAIT_AT_PBS);
		through_only.SetValue(TRWAPVF_PBS_RES_END_WAIT);
		buried->items.push_back(through_only.AsProgramItem());
		REQUIRE(buried->Validate().Succeeded());
	}
	auto &head = _buried_tracks.at({0, tile(outlet_no_stop ? 25 : 23)});
	SetBit(head.signals, td);
	head.signal_programs[TRACK_X] = buried->index.base() + 1;
	Place(slow, 15, 18);
	slow->current_order.MakeGoToStation(station->index);
	slow->SetDestTile(tile(28));
	REQUIRE(YapfTrainPlanRoute(slow, tile(16), td, 1000).complete);

	const auto reserve = [&] {
		bool found = false;
		PBSTileInfo target{};
		TileIndex dest = INVALID_TILE;
		YapfTrainChooseTrack(slow, tile(16), DiagDirection::SW, TRACK_BIT_X, found, true, &target, &dest);
		return target.okay;
	};
	reserve();
	CHECK_FALSE(permit->IsOccupant(slow->index));
	CHECK_FALSE(_underground_reservations.Claims().contains(slow->index));
	CHECK_FALSE(HasReservedTracks(tile(17), TRACK_BIT_X));

	/* A short surface reservation before the veto is a legal fallback. */
	if (HasReservedTracks(tile(16), TRACK_BIT_X)) UnreserveRailTrack(tile(16), TRACK_X);
	native->items.resize(1);
	REQUIRE(native->Validate().Succeeded());
	REQUIRE(reserve());
	REQUIRE(_underground_reservations.Claims().contains(slow->index));
	const auto &claim = _underground_reservations.Claims().at(slow->index);
	if (outlet_no_stop) {
		CHECK(claim.end == claim.route.size());
		CHECK(claim.HasJoinedExit(tile(25)));
		CHECK(HasReservedTracks(tile(26), TRACK_BIT_X));
	} else {
		REQUIRE(claim.end < claim.route.size());
		CHECK(claim.route[claim.end].tile == tile(23));
	}
	CHECK(permit->IsOccupant(slow->index));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Following a portal - native veto preserves the previous underground block")
{
	const VehicleID owner{1};
	const VehicleID other{2};
	const auto step = [](uint x, int16_t level) {
		return UndergroundRouteStep{TileXY(x, 10), TRACKDIR_X_SW, level, level};
	};
	const std::vector<UndergroundRouteStep> previous{step(10, 0), step(11, 0), step(12, 0), step(13, 0)};
	const std::vector<UndergroundRouteStep> following{step(15, 0), step(16, 0)};
	const std::vector<UndergroundRouteStep> lower{step(15, -1)};
	for (uint x : {13u, 16u}) {
		SetTileHeight(TileXY(x, 10), 1);
		SetTileHeight(TileXY(x, 11), 1);
		_unfinished_portals.emplace(TileXY(x, 10), FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL));
	}
	const auto cleanup = scope_guard([&] {
		for (uint x : {13u, 16u}) _unfinished_portals.erase(TileXY(x, 10));
	});
	REQUIRE(IsBuriedPortalExit(previous.back()));
	REQUIRE(IsBuriedPortalExit(following.back()));
	UndergroundReservations reservations;
	REQUIRE(reservations.TryReserve(owner, previous));
	reservations.SetJoinedExit(owner, previous.back().tile);
	REQUIRE(reservations.ReleaseThrough(owner, 2));
	REQUIRE(reservations.TryReserve(other, lower));
	REQUIRE(reservations.TryReserveFollowingPortal(owner, following));
	reservations.RollbackFollowingPortal(owner, following.size());
	const auto &claim = reservations.Claims().at(owner);
	CHECK(claim.joined_exit == previous.back().tile);
	CHECK(claim.end - claim.first == 2);
	CHECK(reservations.GetReservedTracks(previous.back().tile, 0) == TRACK_BIT_X);
	CHECK(reservations.GetReservedTracks(following.front().tile, 0) == TRACK_BIT_NONE);
	CHECK(reservations.GetReservedTracks(lower.front().tile, -1) == TRACK_BIT_X);
	CHECK(reservations.TryReserveFollowingPortal(owner, following));
	reservations.SetJoinedExit(owner, following.back().tile);
	CHECK(claim.HasJoinedExit(previous.back().tile));
	CHECK(claim.HasJoinedExit(following.back().tile));
	REQUIRE(reservations.ReleaseThrough(owner, claim.end - following.size()));
	CHECK_FALSE(claim.HasJoinedExit(previous.back().tile));
	CHECK(claim.HasJoinedExit(following.back().tile));
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Releasing a lower rail preserves portal records on the same coordinates")
{
	const auto entrance = TileXY(20, 18);
	const auto exit = TileXY(22, 18);
	for (uint y : {18u, 19u}) {
		SetTileHeight(TileXY(21, y), 1);
		SetTileHeight(TileXY(22, y), 1);
	}
	for (TileIndex tile : {entrance, exit}) _unfinished_portals.emplace(tile, FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL));
	const auto cleanup = scope_guard([&] {
		_unfinished_portals.erase(entrance);
		_unfinished_portals.erase(exit);
	});
	constexpr Trackdir td = TRACKDIR_X_SW;
	const std::vector<UndergroundRouteStep> upper{{entrance, td, 0, 0}, {TileXY(21, 18), td, 0, 0}, {exit, td, 0, 0}};
	const std::vector<UndergroundRouteStep> lower{{entrance, td, -1, -1}, {TileXY(21, 18), td, -1, -1}, {exit, td, -1, -1}};
	REQUIRE(IsBuriedPortal(upper.front()));
	REQUIRE(IsBuriedPortalExit(upper.back()));
	REQUIRE_FALSE(IsBuriedPortal(lower.front()));
	REQUIRE_FALSE(IsBuriedPortalExit(lower.back()));
	const bool rollback = GENERATE(false, true);
	auto route = rollback ? upper : lower;
	const auto &other = rollback ? lower : upper;
	route.insert(route.end(), other.begin(), other.end());
	UndergroundReservations reservations;
	REQUIRE(reservations.Restore(slow->index, route, 0));
	reservations.SetJoinedExit(slow->index, exit);
	reservations.MarkEntryAnnounced(slow->index, entrance);
	if (rollback) {
		reservations.RollbackFollowingPortal(slow->index, lower.size());
	} else {
		REQUIRE(reservations.ReleaseThrough(slow->index, lower.size()));
	}
	const auto &claim = reservations.Claims().at(slow->index);
	CHECK(claim.HasJoinedExit(exit));
	CHECK(claim.announced_entries == std::vector{entrance});
	CHECK(reservations.GetReservedTracks(exit, -1) == TRACK_BIT_NONE);
	CHECK(reservations.GetReservedTracks(exit, 0) == TRACK_BIT_X);
	if (!rollback) {
		REQUIRE(reservations.ReleaseThrough(slow->index, lower.size() + 1));
		CHECK(claim.announced_entries.empty());
		CHECK(claim.HasJoinedExit(exit));
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Underground route geometry - PBS permits overlapping coordinates only on independent rails")
{
	const TileIndex same_position = TileXY(12, 10);
	const UndergroundRouteStep upper{same_position, TRACKDIR_X_SW, -1, -1};
	const UndergroundRouteStep lower{same_position, TRACKDIR_X_NE, -2, -2};
	const UndergroundRouteStep crossing{same_position, TRACKDIR_Y_SE, -1, -1};
	const UndergroundRouteStep ramp{same_position, TRACKDIR_X_NE, -2, -1};
	UndergroundReservations reservations;
	REQUIRE(reservations.Restore(slow->index, {upper}, 0));
	REQUIRE(reservations.Restore(medium->index, {lower}, 0));
	CHECK_FALSE(reservations.Restore(fast->index, {crossing}, 0));
	CHECK_FALSE(reservations.Restore(fast->index, {ramp}, 0));
	CHECK(reservations.IsDirectionReserved(same_position, -1, upper.direction));
	CHECK(reservations.IsDirectionReserved(same_position, -2, lower.direction));
	REQUIRE(reservations.ReleaseThrough(slow->index, 1));
	CHECK(reservations.IsDirectionReserved(same_position, -2, lower.direction));
	CHECK_FALSE(reservations.IsDirectionReserved(same_position, -1, upper.direction));
}


TEST_CASE_METHOD(AutomaticYieldFixture, "Underground yielding - stacked signal identities and detector transactions")
{
	const uint32_t label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	const std::array<int16_t, 2> levels{-1, -3};
	std::array<TraceRestrictSlot *, 2> groups{};
	auto cleanup = scope_guard([&] {
		for (auto it = _buried_tracks.begin(); it != _buried_tracks.end();) {
			RemoveBuriedSignalProgram(it->second, TRACK_X);
			it = _buried_tracks.erase(it);
		}
		FlushAutoYieldAreaUpdates();
	});
	for (size_t i = 0; i < levels.size(); ++i) {
		const int16_t level = levels[i];
		groups[i] = TraceRestrictSlot::Create(_current_company);
		groups[i]->max_occupancy = 16;
		for (uint y : {10u, 11u, 12u}) {
			for (uint x = 2; x <= 30; ++x) {
				const TileIndex tile = TileXY(x, y);
				if (!IsPlainRailTile(tile)) continue;
				_buried_tracks.emplace(std::pair{int(level), tile},
						BuriedTrack{tile, level, label, GetTrackBits(tile), _current_company.base()});
			}
		}
		const auto marker = [&](uint x, uint y, AutoYieldRole role) {
			const auto tile = TileXY(x, y);
			_buried_tracks.at({level, tile}).signals = TrackdirToTrackdirBits(TRACKDIR_X_SW);
			TraceRestrictInstructionItem item{};
			item.SetType(role == AutoYieldRole::Clear ? TRIT_AUTO_YIELD_CLEAR : TRIT_AUTO_YIELD_AREA);
			if (role != AutoYieldRole::Clear) item.SetAuxField(to_underlying(role));
			item.SetValue(groups[i]->index);
			REQUIRE(CmdProgramBuriedSignal(DoCommandFlag::Execute, tile, level, TRACK_X, TRDCT_INSERT_ITEM, 0, item.base(), "").Succeeded());
		};
		marker(3, 10, AutoYieldRole::Approach);
		marker(10, 10, AutoYieldRole::Main);
		marker(10, 12, AutoYieldRole::Siding);
		marker(18, 12, AutoYieldRole::Exit);
		marker(27, 10, AutoYieldRole::Clear);
	}
	const auto resource = [&](size_t layer, uint32_t ref, bool targets = false) -> TraceRestrictSlot * {
		for (auto *slot : TraceRestrictSlot::Iterate()) {
			if (slot->automatic_yield_area == groups[layer]->index.base() + 1 && slot->automatic_yield_signal == ref &&
					slot->flags.Test(TraceRestrictSlot::Flag::AutoYieldTargets) == targets) return slot;
		}
		return nullptr;
	};
	const auto detector = TileXY(3, 10);
	const auto clear = TileXY(27, 10);
	const auto lane = MakeTraceRestrictRefId(TileXY(10, 12), TRACK_X);
	for (size_t i = 0; i < levels.size(); ++i) {
		REQUIRE(resource(i, lane) != nullptr);
		CHECK(resource(i, lane)->automatic_yield_level == levels[i]);
		REQUIRE(resource(i, lane, true) != nullptr);
		CHECK(resource(i, lane, true)->automatic_yield_level == levels[i]);
		REQUIRE(resource(i, AUTO_YIELD_PENDING_REF) != nullptr);
	}

	SECTION("committed detectors and tail clearance stay on their own layer") {
		REQUIRE(ReserveBuriedSignalProgram(slow->index, {detector, TRACKDIR_X_SW, -1, -1}));
		CHECK(groups[0]->IsOccupant(slow->index));
		CHECK_FALSE(groups[1]->IsOccupant(slow->index));
		CHECK(resource(0, AUTO_YIELD_PENDING_REF)->IsOccupant(slow->index));
		REQUIRE(ReserveBuriedSignalProgram(slow->index, {detector, TRACKDIR_X_SW, -3, -3}));
		CHECK(groups[1]->IsOccupant(slow->index));
		CHECK(ReserveBuriedSignalProgram(fast->index, {detector, TRACKDIR_X_NE, -3, -3}));
		CHECK_FALSE(groups[1]->IsOccupant(fast->index));
		ReleaseBuriedSignalAtTail(slow->index, {clear, TRACKDIR_X_SW, -1, -1});
		CHECK_FALSE(groups[0]->IsOccupant(slow->index));
		CHECK_FALSE(resource(0, AUTO_YIELD_PENDING_REF)->IsOccupant(slow->index));
		CHECK(groups[1]->IsOccupant(slow->index));
	}
	SECTION("a denied block reverts detector membership and pending slot") {
		TraceRestrictInstructionItem deny{};
		deny.SetType(TRIT_PF_DENY);
		REQUIRE(CmdProgramBuriedSignal(DoCommandFlag::Execute, detector, -1, TRACK_X, TRDCT_INSERT_ITEM, 1, deny.base(), "").Succeeded());
		CHECK_FALSE(ReserveBuriedSignalProgram(slow->index, {detector, TRACKDIR_X_SW, -1, -1}));
		CHECK_FALSE(groups[0]->IsOccupant(slow->index));
		CHECK_FALSE(resource(0, AUTO_YIELD_PENDING_REF)->IsOccupant(slow->index));
	}
	SECTION("disconnecting the lower track leaves the upper layout and surface registry intact") {
		const auto cut = TileXY(24, 10);
		_buried_tracks.erase({-3, cut});
		InvalidateAutoYieldAreas();
		FlushAutoYieldAreaUpdates();
		CHECK(resource(1, lane) == nullptr);
		CHECK(resource(0, lane) != nullptr);
		CHECK(Resource(lane) != nullptr);
	}
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Redirecting beyond a held portal preserves its detector and joined exit")
{
	const auto t = [](uint x) { return TileXY(x, 18); };
	const auto label = FlattenNewGRFLabel(RAILTYPE_LABEL_RAIL);
	for (uint y : {18u, 19u}) {
		SetTileHeight(TileXY(21, y), 1);
		SetTileHeight(TileXY(22, y), 1);
	}
	_unfinished_portals.emplace(t(20), label);
	_unfinished_portals.emplace(t(22), label);
	const auto cleanup = scope_guard([&] {
		_unfinished_portals.erase(t(20));
		_unfinished_portals.erase(t(22));
	});
	const auto step = [&](uint x) { return UndergroundRouteStep{t(x), TRACKDIR_X_SW, 0, 0}; };
	const std::vector<UndergroundRouteStep> current{step(20), step(21), step(22)};
	const std::vector<UndergroundRouteStep> suffix{step(23)};
	UndergroundReservations reservations;
	REQUIRE(IsBuriedPortal(current.front()));
	REQUIRE(IsBuriedPortalExit(current.back()));
	REQUIRE(reservations.Restore(slow->index, current, 0));
	reservations.MarkEntryAnnounced(slow->index, t(20));
	reservations.SetJoinedExit(slow->index, t(22));
	REQUIRE(reservations.Restore(fast->index, suffix, 0));
	CHECK_FALSE(reservations.RedirectAhead(slow->index, 2, suffix));
	CHECK(reservations.Claims().at(slow->index).announced_entries == std::vector{t(20)});
	CHECK(reservations.Claims().at(slow->index).HasJoinedExit(t(22)));
	CHECK(reservations.Claims().at(slow->index).route.size() == current.size());
	CHECK(reservations.IsDirectionReserved(t(23), 0, TRACKDIR_X_SW));
	REQUIRE(reservations.ReleaseThrough(fast->index, 1));
	REQUIRE(reservations.RedirectAhead(slow->index, 2, suffix));
	CHECK(reservations.Claims().at(slow->index).announced_entries == std::vector{t(20)});
	CHECK(reservations.Claims().at(slow->index).HasJoinedExit(t(22)));
	CHECK(reservations.Claims().at(slow->index).route.size() == current.size() + suffix.size());
}

TEST_CASE_METHOD(AutomaticYieldFixture, "Underground yielding - failed siding block keeps the owned prefix and original plan")
{
	using Step = UndergroundRouteStep;
	constexpr int16_t z = -2;
	const std::vector<Step> normal{
		{TileXY(7, 10), TRACKDIR_X_SW, z, z},
		{TileXY(8, 10), TRACKDIR_X_SW, z, z},
		{TileXY(9, 10), TRACKDIR_X_SW, z, z},
	};
	const auto turn = TrackEnterdirToTrackdir(TRACK_RIGHT, DiagDirection::SW);
	const std::vector<Step> siding{
		{TileXY(8, 10), turn, z, z},
		{TileXY(8, 11), TrackEnterdirToTrackdir(TRACK_Y, DiagDirection::SE), z, z},
		{TileXY(8, 12), TrackEnterdirToTrackdir(TRACK_LEFT, DiagDirection::SE), z, z},
		{TileXY(9, 12), TRACKDIR_X_SW, z, z},
	};
	UndergroundReservations reservations;
	REQUIRE(siding.front().Continues(normal.front()));
	REQUIRE(reservations.Restore(slow->index, normal, 0, 1));
	REQUIRE(reservations.Restore(fast->index, {siding[1]}, 0));
	CHECK_FALSE(reservations.TryReplaceUnreservedSuffixAndExtend(slow->index, siding));
	const auto &claim = reservations.Claims().at(slow->index);
	CHECK(claim.end == 1);
	CHECK(std::ranges::equal(claim.route, normal, [](const Step &a, const Step &b) {
		return std::tie(a.tile, a.direction, a.entry_level, a.exit_level) == std::tie(b.tile, b.direction, b.entry_level, b.exit_level);
	}));
	CHECK(reservations.IsDirectionReserved(normal.front().tile, z, TRACKDIR_X_SW));
	REQUIRE(reservations.ReleaseThrough(fast->index, 1));
	CHECK(reservations.TryReplaceUnreservedSuffixAndExtend(slow->index, siding));
	CHECK(claim.end == siding.size() + 1);
	CHECK(claim.route.back().tile == siding.back().tile);
}
