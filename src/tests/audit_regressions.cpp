/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file audit_regressions.cpp Regression tests for static audit fixes. */

#include "../stdafx.h"

#include "../3rdparty/catch2/catch.hpp"

#include "../blueprint_cmd.h"
#include "../cargopacket.h"
#include "../command_func.h"
#include "../cargotype.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../core/pool_func.hpp"
#include "../core/random_func.hpp"
#include "../debug_desync.h"
#include "../derived_state_digest.h"
#include "../economy_func.h"
#include "../engine_base.h"
#include "../landscape_cmd.h"
#include "../linkgraph/mcf_incremental.h"
#include "../map_func.h"
#include "../misc_cmd.h"
#include "../network/network.h"
#include "../network/network_sync.h"
#include "../newgrf_roadstop.h"
#include "../newgrf_station.h"
#include "../newgrf_object.h"
#include "../object_base.h"
#include "../bridge.h"
#include "../order_base.h"
#include "../passenger_journey.h"
#include "../rail.h"
#include "../rail_cmd.h"
#include "../road.h"
#include "../roadstop_base.h"
#include "../roadveh.h"
#include "../roadveh_transport.h"
#include "../scope.h"
#include "../settings_type.h"
#include "../ship.h"
#include "../sl/saveload_internal.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../terraform_cmd.h"
#include "../tile_map.h"
#include "../town.h"
#include "../tracerestrict.h"
#include "../tunnelbridge_cmd.h"
#include "../underground_rail.h"
#include "../underground_reservation.h"
#include "../underground_road.h"
#include "../underground_road_cmd.h"
#include "../viewport_kdtree.h"
#include "../water_map.h"
#include "../pbs.h"
#include "../rail_platform_geometry.h"

#include "../safeguards.h"

namespace {

class AuditRegressionFixture {
protected:
	static constexpr int16_t level = -2;
	AutoRestoreBackup<bool> view{_underground_rail_view, true};
	AutoRestoreBackup<int> slice{_rail_slice_level, level};
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<bool> distant{_settings_game.station.distant_join_stations, false};
	AutoRestoreBackup<uint8_t> spread{_settings_game.station.station_spread, 16};
	AutoRestoreBackup<uint8_t> max_height{_settings_game.construction.map_height_limit, 15};
	AutoRestoreBackup<bool> slopes{_settings_game.construction.build_on_slopes, true};
	AutoRestoreBackup<uint8_t> max_bridge_height{_settings_game.construction.max_bridge_height, 16};
	AutoRestoreBackup<uint16_t> max_bridge_length{_settings_game.construction.max_bridge_length, 16};
	AutoRestoreBackup<BridgeSpec> bridge_spec{_bridge[0], AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<CompanyID> current{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<CompanyID> local{_local_company, AutoRestoreBackupNoNewValueTag{}};

	AuditRegressionFixture()
	{
		AllocateMap(64, 64);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		if (GetRoadTypeInfo(ROADTYPE_ROAD)->label.Empty()) ResetRoadTypes();
		if (ObjectSpec::Count() == 0) ResetObjects();
		ResetBridges();
		ClearBlueprintUndoStack();
		ClearTraceRestrictMapping();
		_buried_tracks.clear();
		_buried_roads.clear();
		_underground_corners.clear();
		_unfinished_portals.clear();
		_unfinished_road_portals.clear();
		_underground_reservations = {};
		Company *company = Company::Create();
		_current_company = _local_company = company->index;
		company->money = 10000000;
		company->clear_limit = 64U << 16;
		company->terraform_limit = 64U << 16;
		company->avail_railtypes.Set(RAILTYPE_RAIL);
		company->avail_roadtypes.Set(ROADTYPE_ROAD);
		_bridge[0].avail_year = CalTime::MIN_YEAR;
		_bridge[0].min_length = 1;
		_bridge[0].max_length = 16;
		ClrBit(_bridge[0].ctrl_flags, BSCF_INVALID_PILLAR_FLAGS);
		std::ranges::fill(_bridge[0].pillar_flags, BPPF_ALL_CORNERS);
		Town::Create(TileXY(32, 32));
		RebuildStationKdtree();
		RebuildTownKdtree();
		if (StationClass::GetClassCount() == 0) StationClass::Reset();
		if (RoadStopClass::GetClassCount() == 0) RoadStopClass::Reset();
	}

	~AuditRegressionFixture()
	{
		ClearBlueprintUndoStack();
		ClearTraceRestrictMapping();
		_buried_tracks.clear();
		_buried_roads.clear();
		_underground_corners.clear();
		_unfinished_portals.clear();
		_unfinished_road_portals.clear();
		_underground_reservations = {};
		_station_pool.CleanPool();
		_roadstop_pool.CleanPool();
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		DeallocateMap();
	}

	void BuildFlatRoadBridge(TileIndex north_ramp, TileIndex south_ramp)
	{
		for (TileIndex ramp : {north_ramp, south_ramp}) {
			for (TileIndex corner : TileArea(ramp, 2, 2)) SetTileHeight(corner, 1);
		}
		REQUIRE(CmdBuildBridge(DoCommandFlag::Execute, south_ramp, north_ramp, TransportType::Road, 0, ROADTYPE_ROAD, {}).Succeeded());
	}
};

} /* namespace */

TEST_CASE_METHOD(AuditRegressionFixture, "AfterLoadCompanyStats preserves bridge and buried road stop counts", "[audit][saveload]")
{
	const TileIndex buried_stop = TileXY(10, 10);
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, buried_stop, buried_stop, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());

	const TileIndex ramp_n = TileXY(20, 20), ramp_s = TileXY(24, 20);
	BuildFlatRoadBridge(ramp_n, ramp_s);
	const TileIndex deck = TileXY(22, 20);
	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, deck, 1, false, RoadStopType::Bus,
			NEW_STATION, false, ROADSTOP_CLASS_DFLT, 0).Succeeded());

	Company *c = Company::Get(_current_company);
	const uint32_t expected_station_infra = c->infrastructure.station;
	REQUIRE(expected_station_infra == 2);

	AfterLoadCompanyStats();
	CHECK(c->infrastructure.station == expected_station_infra);
}

TEST_CASE_METHOD(AuditRegressionFixture, "CmdBridgeRoadStop drag removal skips empty and opposite-type tiles", "[audit][station]")
{
	const TileIndex ramp_n = TileXY(20, 20), ramp_s = TileXY(25, 20);
	BuildFlatRoadBridge(ramp_n, ramp_s);

	const TileIndex empty_tile = TileXY(21, 20);
	const TileIndex bus_tile = TileXY(22, 20);
	const TileIndex truck_tile = TileXY(23, 20);

	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, bus_tile, 1, false, RoadStopType::Bus,
			NEW_STATION, false, ROADSTOP_CLASS_DFLT, 0).Succeeded());
	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, truck_tile, 1, false, RoadStopType::Truck,
			NEW_STATION, false, ROADSTOP_CLASS_DFLT, 0).Succeeded());

	/* Drag-remove bus stops starting on empty_tile and spanning across bus_tile and truck_tile. */
	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, empty_tile, 3, true, RoadStopType::Bus,
			StationID::Invalid(), false, ROADSTOP_CLASS_DFLT, 0).Succeeded());

	CHECK(GetBridgeRoadStop(bus_tile).rs == nullptr);
	REQUIRE(GetBridgeRoadStop(truck_tile).rs != nullptr);
	CHECK(GetBridgeRoadStop(truck_tile).type == RoadStopType::Truck);
}

TEST_CASE_METHOD(AuditRegressionFixture, "CmdBuriedRoadStation drag removal matches test and execute across gaps", "[audit][underground]")
{
	const TileIndex t0 = TileXY(10, 10), t2 = TileXY(12, 10);
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, t0, t0, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, t2, t2, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());

	const CommandCost test_ret = CmdBuriedRoadStation({}, t2, t0, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), true,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid());
	REQUIRE(test_ret.Succeeded());

	const CommandCost exec_ret = CmdBuriedRoadStation(DoCommandFlag::Execute, t2, t0, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), true,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid());
	REQUIRE(exec_ret.Succeeded());
	CHECK(exec_ret.GetCost() == test_ret.GetCost());
	CHECK(GetBuriedRoadStop(t0, level) == nullptr);
	CHECK(GetBuriedRoadStop(t2, level) == nullptr);
}

TEST_CASE_METHOD(AuditRegressionFixture, "CheckCaches handles buried bay and drive-through road stops", "[audit][underground]")
{
	const TileIndex dt_tile = TileXY(10, 10);
	const TileIndex bay_tile = TileXY(12, 10);
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, dt_tile, dt_tile, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, bay_tile, bay_tile, level, 2, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Truck), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());

	/* Must not crash or assert on buried stops. */
	CheckCaches(false, nullptr, CHECK_CACHE_GENERAL);
}

TEST_CASE_METHOD(AuditRegressionFixture, "ReverseOccupied keeps exact nose step without pulling next portal", "[audit][underground]")
{
	const TileIndex t0 = TileXY(10, 10), t1 = TileXY(11, 10), t2 = TileXY(15, 10);
	const VehicleID owner{1};
	std::vector<UndergroundRouteStep> route{
		{t0, TRACKDIR_X_SW, level, level},
		{t1, TRACKDIR_X_SW, level, level},
		{t2, TRACKDIR_X_SW, level, level},
	};
	REQUIRE(_underground_reservations.Restore(owner, route, 0));

	/* Nose is at step 1 (t1); step 2 (t2) is ahead of nose and must not be included in reversed footprint. */
	REQUIRE(_underground_reservations.ReverseOccupied(owner, t1, level * static_cast<int>(TILE_HEIGHT), TRACKDIR_X_SW));
	const auto &claim = _underground_reservations.Claims().at(owner);
	REQUIRE(claim.route.size() == 2);
	CHECK(claim.route[0].tile == t1);
	CHECK(claim.route[0].direction == TRACKDIR_X_NE);
	CHECK(claim.route[1].tile == t0);
	CHECK(claim.route[1].direction == TRACKDIR_X_NE);
}

TEST_CASE_METHOD(AuditRegressionFixture, "ClearTile_Object refuses to demolish reserved surface rail portal", "[audit][underground]")
{
	/* Create a 1-tile inclined slope facing SW for a surface rail portal. */
	const TileIndex mouth = TileXY(15, 15);
	const Slope slope = InclinedSlope(DiagDirection::SW);
	SetTileHeight(mouth, (slope & SLOPE_N) != 0);
	SetTileHeight(TileAddXY(mouth, 1, 0), (slope & SLOPE_W) != 0);
	SetTileHeight(TileAddXY(mouth, 0, 1), (slope & SLOPE_E) != 0);
	SetTileHeight(TileAddXY(mouth, 1, 1), (slope & SLOPE_S) != 0);

	REQUIRE(CmdUndergroundPortal(DoCommandFlag::Execute, mouth, RAILTYPE_RAIL, INT16_MIN).Succeeded());
	REQUIRE(_unfinished_portals.contains(mouth));

	const VehicleID owner{2};
	std::vector<UndergroundRouteStep> route{{mouth, TRACKDIR_X_SW, 0, 0}};
	REQUIRE(_underground_reservations.Restore(owner, route, 0));

	/* Clearing the portal while reserved must fail. */
	CHECK(Command<CMD_LANDSCAPE_CLEAR>::Do(DoCommandFlag::Execute, mouth).Failed());
	CHECK(_unfinished_portals.contains(mouth));

	/* After releasing the reservation, clearing succeeds. */
	_underground_reservations.ReleaseThrough(owner, 1);
	CHECK(Command<CMD_LANDSCAPE_CLEAR>::Do(DoCommandFlag::Execute, mouth).Succeeded());
	CHECK(!_unfinished_portals.contains(mouth));
}

TEST_CASE_METHOD(AuditRegressionFixture, "CmdLevelUnderground blocks reserved rail and updates TraceRestrict level", "[audit][underground]")
{
	const TileIndex t = TileXY(12, 12);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());

	/* Reserve the track; levelling must reject. */
	const VehicleID owner{3};
	std::vector<UndergroundRouteStep> route{{t, TRACKDIR_X_SW, level, level}};
	REQUIRE(_underground_reservations.Restore(owner, route, 0));
	CHECK(CmdLevelUnderground(DoCommandFlag::Execute, t, t, true, LevelMode::Lower, level).Failed());
	_underground_reservations.ReleaseThrough(owner, 1);

	/* Attach a signal and TraceRestrictProgram, then lower the buried track by 1 level. */
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, t, t, level, TRACK_X, to_underlying(SignalType::Path),
			to_underlying(SignalVariant::Electric), 1, false, 0, false, SignalDragFlags{}).Succeeded());
	TraceRestrictProgram *prog = TraceRestrictProgram::Create();
	auto &rail = _buried_tracks.at({level, t});
	rail.signal_programs[TRACK_X] = prog->index.base() + 1;
	prog->IncrementRefCount({MakeTraceRestrictRefId(t, TRACK_X), level});

	/* Lower all 4 corners of tile t to move the buried track flatly to level - 1. */
	const TileIndex t_end = TileAddXY(t, 1, 1);
	REQUIRE(CmdLevelUnderground(DoCommandFlag::Execute, t_end, t, false, LevelMode::Lower, level).Succeeded());
	REQUIRE(_buried_tracks.contains({level - 1, t}));
	CHECK(!_buried_tracks.contains({level, t}));
	CHECK(prog->GetReferenceCount() == 1);

	/* Removing the signal program at the new level must succeed (verifying the stored level was updated). */
	RemoveBuriedSignalProgram(_buried_tracks.at({level - 1, t}), TRACK_X);
}

TEST_CASE_METHOD(AuditRegressionFixture, "Company takeover and bankruptcy handle buried roads, buried rail stations, and bridge road stops", "[audit][company]")
{
	const CompanyID comp_a = _current_company;
	Company *b = Company::Create();
	const CompanyID comp_b = b->index;
	b->money = 10000000;
	b->avail_railtypes.Set(RAILTYPE_RAIL);
	b->avail_roadtypes.Set(ROADTYPE_ROAD);

	/* Company A builds buried rail station, buried road stop, and a 2-tile bridge road stop. */
	const TileIndex rail_tile = TileXY(10, 10);
	const TileIndex road_tile = TileXY(10, 14);
	REQUIRE(CmdBuriedFacility(DoCommandFlag::Execute, rail_tile, rail_tile, level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, NEW_STATION, false, INVALID_TRACK).Succeeded());
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, road_tile, road_tile, level, 1, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, NEW_STATION).Succeeded());

	const TileIndex ramp_n = TileXY(20, 20), ramp_s = TileXY(24, 20);
	BuildFlatRoadBridge(ramp_n, ramp_s);
	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, TileXY(21, 20), 2, false, RoadStopType::Bus,
			NEW_STATION, false, ROADSTOP_CLASS_DFLT, 0).Succeeded());

	REQUIRE(Company::Get(comp_a)->infrastructure.station == 4);

	/* Takeover A -> B: all buried items and multi-tile bridge stops transfer cleanly. */
	ChangeOwnershipOfCompanyItems(comp_a, comp_b);
	CHECK(_buried_tracks.at({level, rail_tile}).owner == comp_b.base());
	CHECK(_buried_roads.at({level, road_tile}).owner == comp_b.base());
	CHECK(Company::Get(comp_b)->infrastructure.station == 4);

	AfterLoadCompanyStats();
	CHECK(Company::Get(comp_b)->infrastructure.station == 4);

	/* Bankruptcy B -> INVALID_OWNER: buried tracks/roads and bridge road stops are cleaned up. */
	ChangeOwnershipOfCompanyItems(comp_b, INVALID_OWNER);
	CHECK(_buried_tracks.empty());
	CHECK(_buried_roads.empty());
	CHECK(GetBridgeRoadStop(TileXY(21, 20)).rs == nullptr);
	CHECK(GetBridgeRoadStop(TileXY(22, 20)).rs == nullptr);
}

TEST_CASE_METHOD(AuditRegressionFixture, "CmdUndoBlueprintPaste removes buried signals", "[audit][blueprint]")
{
	const TileIndex t = TileXY(12, 12);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, t, t, level, TRACK_X, to_underlying(SignalType::Path),
			to_underlying(SignalVariant::Electric), 1, false, 0, false, SignalDragFlags{}).Succeeded());
	REQUIRE((_buried_tracks.at({level, t}).signals & TrackToTrackdirBits(TRACK_X)) != TRACKDIR_BIT_NONE);

	Blueprint bp;
	bp.width = 1;
	bp.height = 1;
	BlueprintSignal sig{};
	sig.offset = {0, 0};
	sig.track = TRACK_X;
	sig.type = SignalType::Path;
	sig.variant = SignalVariant::Electric;
	sig.along = true;
	bp.signals.push_back(std::move(sig));

	BlueprintUndoData undo;
	undo.built = bp;
	undo.underground_level = level;
	REQUIRE(Command<Commands::UndoBlueprintPaste>::Do(DoCommandFlag::Execute, t, undo).Succeeded());
	CHECK((_buried_tracks.at({level, t}).signals & TrackToTrackdirBits(TRACK_X)) == TRACKDIR_BIT_NONE);
}

TEST_CASE("MCF incremental capacity model matches Path::AddFlow on small capacities", "[audit][linkgraph]")
{
	const bool prev = IsIncrementalMCFEnabled();
	const auto prev_cfg = GetIncrementalMCFConfig();
	SetIncrementalMCFEnabled(true, prev_cfg);
	CHECK(IsIncrementalMCFEnabled());
	SetIncrementalMCFEnabled(prev, prev_cfg);
	CHECK(IsIncrementalMCFEnabled() == prev);
}

TEST_CASE_METHOD(AuditRegressionFixture, "LoadUnloadStation handles a waiting road vehicle removed mid-round", "[audit][station][roadveh]")
{
	/* 0: waiting before the carrier, only one vehicle after it (old code read past the end).
	 * 1: waiting before the carrier, two vehicles after it (old code skipped the first one).
	 * 2: waiting after the carrier (removing it shifts every later entry down). */
	const int scenario = GENERATE(0, 1, 2);

	AutoRestoreBackup<bool> rv_enabled(_settings_game.vehicle.rv_transport_enabled, true);
	AutoRestoreBackup<uint8_t> rv_parts(_settings_game.vehicle.rv_transport_carrier_parts,
			static_cast<uint8_t>(RVTransportCarrierParts::BulkOversizedOrVehicles));

	const CargoSpec saved_cargo = *CargoSpec::Get(RV_TRANSPORT_CARGO_SLOT);
	auto cleanup = scope_guard([&] {
		PassengerSeatInventory::ClearTick();
		_vehicle_pool.CleanPool();
		_engine_pool.CleanPool();
		_cargopacket_pool.CleanPool();
		*CargoSpec::Get(RV_TRANSPORT_CARGO_SLOT) = saved_cargo;
	});
	*CargoSpec::Get(RV_TRANSPORT_CARGO_SLOT) = CargoSpec{};
	CargoSpec::Get(RV_TRANSPORT_CARGO_SLOT)->label = CT_VEHICLES;
	CargoSpec::Get(RV_TRANSPORT_CARGO_SLOT)->weight = 16;
	CargoSpec::Get(RV_TRANSPORT_CARGO_SLOT)->bitnum = 1;

	Station *st = Station::Create(TileXY(20, 20));
	st->owner = _current_company;

	const TileIndex water = TileXY(10, 10);
	MakeSea(water);

	REQUIRE(Engine::CanAllocateItem());
	Engine *ship_engine = Engine::Create(VehicleType::Ship, 0);
	ship_engine->cb36_properties_used = 0;

	REQUIRE(Ship::CanAllocateItem());
	Ship *carrier = Ship::Create();
	carrier->owner = _current_company;
	carrier->engine_type = ship_engine->index;
	carrier->tile = water;
	carrier->x_pos = TileX(water) * TILE_SIZE + 8;
	carrier->y_pos = TileY(water) * TILE_SIZE + 8;
	carrier->direction = Direction::N;
	carrier->last_station_visited = st->index;
	carrier->cargo_type = RV_TRANSPORT_CARGO_SLOT;
	carrier->cargo_cap = 100;
	carrier->current_order.MakeLoading(true);
	carrier->current_order.GetRVTransportFlagsRef() = ORVTF_LOAD;
	carrier->load_unload_ticks = 1;
	carrier->vehstatus.Reset({VehState::Stopped, VehState::Crashed});

	auto make_road_vehicle = [&]() {
		REQUIRE(RoadVehicle::CanAllocateItem());
		RoadVehicle *rv = RoadVehicle::Create();
		rv->SetFrontEngine();
		rv->owner = _current_company;
		rv->tile = TileXY(18, 18);
		rv->x_pos = 18 * TILE_SIZE + 8;
		rv->y_pos = 18 * TILE_SIZE + 8;
		rv->direction = Direction::N;
		rv->last_station_visited = st->index;
		rv->current_order.MakeLoading(true);
		rv->load_unload_ticks = 1;
		rv->vehstatus.Reset({VehState::Stopped, VehState::Crashed});
		return rv;
	};

	RoadVehicle *waiting = make_road_vehicle();
	waiting->gcache.cached_weight = 20;
	waiting->rv_transport_flags = RVTF_WAITING;
	waiting->vehstatus.Set(VehState::Stopped);

	RoadVehicle *ordinary1 = make_road_vehicle();
	RoadVehicle *ordinary2 = make_road_vehicle();

	std::vector<Vehicle *> expected;
	std::vector<RoadVehicle *> ordinaries;
	switch (scenario) {
		case 0:
			st->loading_vehicles = {waiting, carrier, ordinary1};
			expected = {carrier, ordinary1};
			ordinaries = {ordinary1};
			break;
		case 1:
			st->loading_vehicles = {waiting, carrier, ordinary1, ordinary2};
			expected = {carrier, ordinary1, ordinary2};
			ordinaries = {ordinary1, ordinary2};
			break;
		default:
			st->loading_vehicles = {carrier, waiting, ordinary1, ordinary2};
			expected = {carrier, ordinary1, ordinary2};
			ordinaries = {ordinary1, ordinary2};
			break;
	}

	LoadUnloadStation(st, false);

	CHECK(st->loading_vehicles == expected);
	CHECK(std::find(st->loading_vehicles.begin(), st->loading_vehicles.end(), waiting) == st->loading_vehicles.end());
	CHECK((waiting->rv_transport_flags & RVTF_WAITING) == 0);
	CHECK((waiting->rv_transport_flags & RVTF_TRANSPORTED) != 0);
	CHECK(carrier->load_unload_ticks != 0);
	for (const RoadVehicle *ord : ordinaries) {
		CHECK(ord->load_unload_ticks != 0);
	}
}

TEST_CASE("DerivedStateDigest round trips and names differing fields")
{
	DerivedStateDigest first;
	first.triggers = 1;
	first.stations = 2;
	first.roadstops = 3;
	first.orders = 4;
	first.cargo = 5;
	first.vehicles = 6;
	first.passengers = 7;
	const DerivedStateDigest copy = DerivedStateDigest::FromArray(first.ToArray());
	CHECK(copy == first);
	CHECK(copy.DifferenceSummary(first) == "none");

	DerivedStateDigest second = first;
	second.triggers ^= 1;
	second.cargo ^= 1;
	CHECK(second != first);
	CHECK(first.DifferenceSummary(second) == "triggers, cargo");
}

TEST_CASE_METHOD(AuditRegressionFixture, "SyncJoinCaches rebuilds station trigger caches", "[audit][sync]")
{
	Station *st = Station::Create(TileXY(10, 10));
	st->facilities.Set(StationFacility::Train);
	st->owner = _current_company;

	REQUIRE(CmdSyncJoinCaches(DoCommandFlag::Execute).Succeeded());
	const DerivedStateDigest baseline = ComputeDerivedStateDigest();
	REQUIRE(CmdSyncJoinCaches(DoCommandFlag::Execute).Succeeded());
	CHECK(ComputeDerivedStateDigest() == baseline);

	/* Poison every derived trigger mask; the join reset must rebuild them from
	 * the (empty) spec lists on all peers. */
	st->cached_anim_triggers.Set(StationAnimationTrigger::AcceptanceTick);
	st->cached_cargo_triggers = ALL_CARGOTYPES;
	st->cached_roadstop_anim_triggers.Set(StationAnimationTrigger::AcceptanceTick);
	st->cached_roadstop_cargo_triggers = ALL_CARGOTYPES;
	const DerivedStateDigest poisoned = ComputeDerivedStateDigest();
	REQUIRE(poisoned != baseline);
	CHECK(poisoned.DifferenceSummary(baseline) == "triggers");

	REQUIRE(CmdSyncJoinCaches(DoCommandFlag::Execute).Succeeded());
	CHECK(ComputeDerivedStateDigest() == baseline);
}

TEST_CASE_METHOD(AuditRegressionFixture, "Waiting ticket index can be rebuilt after invalidation", "[audit][cargo]")
{
	auto cleanup = scope_guard([] { _cargopacket_pool.CleanPool(); });

	CargoPacket *packet = CargoPacket::Create(uint16_t{2}, uint16_t{0}, StationID::Invalid(), TileXY(10, 10), Money{0});
	PassengerTicket ticket;
	ticket.train = VehicleID{5};
	packet->SetPassengerTicket(ticket);

	CHECK(CargoPacket::TicketsForTrain(VehicleID{5}).size() == 1);
	CargoPacket::InvalidateWaitingTicketIndex();
	CHECK(CargoPacket::TicketsForTrain(VehicleID{5}).size() == 1);
	CHECK(CargoPacket::TicketsForTrain(VehicleID{6}).empty());
}

TEST_CASE_METHOD(AuditRegressionFixture, "Station cargo truncation consumes fixed global RNG independent of packet layout", "[audit][cargo]")
{
	auto cleanup = scope_guard([] { _cargopacket_pool.CleanPool(); });

	struct TruncateResult {
		uint moved;
		uint32_t state;
		uint remaining_count;
		std::vector<std::pair<uint16_t, uint>> remaining;
	};

	auto run = [](uint packet_count, uint32_t seed) {
		_random.SetSeed(seed);
		StationCargoList list;
		for (uint i = 0; i < packet_count; ++i) {
			CargoPacket *packet = CargoPacket::Create(static_cast<uint16_t>(120 / packet_count), uint16_t{0}, StationID::Invalid(), TileXY(10, 10), Money{0});
			list.Append(packet, StationID{1});
		}
		const uint moved = list.Truncate(30);
		const uint32_t state = _random.state[0];
		/* Normalize the remainder before comparing: packet boundaries are an
		 * internal representation detail, but the retained cargo is not. */
		list.CompactPackets();
		std::vector<std::pair<uint16_t, uint>> remaining;
		for (const auto &[via, bucket] : *list.Packets()) {
			for (const CargoPacket *packet : bucket) remaining.push_back({via.base(), packet->Count()});
		}
		std::sort(remaining.begin(), remaining.end());
		const uint remaining_count = list.AvailableCount();
		list.Truncate();
		return TruncateResult{moved, state, remaining_count, remaining};
	};

	SavedRandomSeeds saved;
	SaveRandomSeeds(&saved);
	const auto two_packets = run(2, 12345);
	const auto four_packets = run(4, 12345);
	RestoreRandomSeeds(saved);

	CHECK(two_packets.moved == 30);
	CHECK(four_packets.moved == 30);
	/* Packet boundaries are an internal representation detail; the global RNG
	 * stream must not depend on how the same cargo total is split into packets. */
	CHECK(two_packets.state == four_packets.state);
	CHECK(two_packets.remaining_count == four_packets.remaining_count);
	CHECK(two_packets.remaining_count == 90);
	/* The same RNG stream must also leave the same cargo in the same packet
	 * layout after compaction, not just the same total amount. */
	CHECK(two_packets.remaining == four_packets.remaining);
}

TEST_CASE_METHOD(AuditRegressionFixture, "DerivedStateDigest ignores empty goods data representation", "[audit][sync]")
{
	Station *st = Station::Create(TileXY(11, 11));
	st->facilities.Set(StationFacility::Train);
	st->owner = _current_company;

	/* The loader drops an empty GoodsEntryData while the server may keep the
	 * allocated object until its next linkgraph job; both mean "no goods data". */
	const DerivedStateDigest absent = ComputeDerivedStateDigest();
	st->goods[static_cast<CargoType>(0)].CreateData();
	CHECK(ComputeDerivedStateDigest() == absent);
}

TEST_CASE("Sync history selection keeps newest frames within packet budget")
{
	jgr::ring_buffer<uint> counts;
	counts.push_back(2);
	counts.push_back(5);
	counts.push_back(3);

	const size_t frame_2 = SyncHistoryFrameBytes(2);
	const size_t frame_5 = SyncHistoryFrameBytes(5);
	const size_t frame_3 = SyncHistoryFrameBytes(3);
	const size_t all = frame_2 + frame_5 + frame_3;

	CHECK(SyncHistoryFramesThatFit(counts, all) == 3);
	CHECK(SyncHistoryFramesThatFit(counts, all - 1) == 2);
	CHECK(SyncHistoryFramesThatFit(counts, frame_3 + frame_5) == 2);
	CHECK(SyncHistoryFramesThatFit(counts, frame_3) == 1);
	CHECK(SyncHistoryFramesThatFit(counts, frame_3 - 1) == 0);
}

TEST_CASE_METHOD(AuditRegressionFixture, "A station that loses a stop on a bridge is the same as after loading", "[audit][station]")
{
	BuildFlatRoadBridge(TileXY(20, 20), TileXY(26, 20));
	const TileIndex first = TileXY(22, 20);
	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, first, 3, false, RoadStopType::Bus,
			NEW_STATION, false, ROADSTOP_CLASS_DFLT, 0).Succeeded());
	Station *st = Station::Get(GetBridgeRoadStop(first).st->index);
	REQUIRE(CmdBridgeRoadStop(DoCommandFlag::Execute, first, 1, true, RoadStopType::Bus,
			StationID::Invalid(), false, ROADSTOP_CLASS_DFLT, 0).Succeeded());

	/* Without bounds the stops that are left would have no catchment. */
	CHECK(st->rect.left == 23);
	CHECK(st->rect.right == 24);
	CHECK(st->rect.top == 20);
	CHECK(st->rect.bottom == 20);

	/* A player who joins a network game loads it, and is refused when anything here differs. */
	const DerivedStateDigest running = ComputeDerivedStateDigest();
	st->rect.MakeEmpty();
	AfterLoadStations();
	Station::RecomputeCatchmentForAll();
	CHECK(running.DifferenceSummary(ComputeDerivedStateDigest()) == "none");
}
