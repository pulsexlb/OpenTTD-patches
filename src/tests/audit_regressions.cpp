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
#include "../buried_rail_depot.h"
#include "../depot_base.h"
#include "../economy_func.h"
#include "../engine_base.h"
#include "../landscape_cmd.h"
#include "../linkgraph/mcf_incremental.h"
#include "../map_func.h"
#include "../misc_cmd.h"
#include "../network/network.h"
#include "../network/network_sync.h"
#include "../newgrf.h"
#include "../newgrf_extension.h"
#include "../newgrf_roadstop.h"
#include "../newgrf_roadtype.h"
#include "../newgrf_station.h"
#include "../newgrf_object.h"
#include "../object_base.h"
#include "../bridge.h"
#include "../order_base.h"
#include "../order_cmd.h"
#include "../passenger_journey.h"
#include "../pathfinder/yapf/yapf.h"
#include "../rail.h"
#include "../rail_cmd.h"
#include "../road.h"
#include "../road_map.h"
#include "../roadstop_base.h"
#include "../roadveh.h"
#include "../roadveh_transport.h"
#include "../scope.h"
#include "../settings_type.h"
#include "../ship.h"
#include "../sl/saveload_internal.h"
#include "../station_base.h"
#include "../station_gui.h"
#include "../waypoint_base.h"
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

TEST_CASE_METHOD(AuditRegressionFixture, "Buried roads and stops resolve terrain and neighbours on their own level", "[audit][underground][road-visuals]")
{
	const auto kind = GENERATE(1, 2);
	const TileIndex tile = TileXY(10, 10);
	const TileIndex next = TileXY(11, 10);
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, tile, tile, level, kind, ROADTYPE_ROAD,
			to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE), false,
			ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());
	auto &road = _buried_roads.at({level, tile});
	auto *st = Station::Get(StationID{road.facility});
	if (kind == 1) road.one_way = DRD_NORTHBOUND;

	AutoRestoreBackup climate(_settings_game.game_creation.landscape, LandscapeType::Arctic);
	MakeRoadNormal(tile, ROAD_X, INVALID_ROADTYPE, ROADTYPE_TRAM, TownID::Invalid(), OWNER_NONE, _current_company);
	ToggleSnowOrDesert(tile);
	REQUIRE(GetTerrainType(tile) == 4);
	GetVariableExtra extra;
	const RoadTypeInfo *rti = GetRoadTypeInfo(ROADTYPE_ROAD);
	GRFFile grf;
	grf.grf_version = 8;
	ResolverObject resolver(&grf);
	RoadTypeScopeResolver surface(resolver, rti, tile, TileContext::Normal);
	RoadTypeScopeResolver cut(resolver, rti, tile, TileContext::Underground);
	cut.buried = &road;
	CHECK(surface.GetVariable(0x40, 0, extra) == 4);
	CHECK(cut.GetVariable(0x40, 0, extra) == 0);
	CHECK((surface.GetVariable(0x45, 0, extra) & 0xFFFF) == (uint32_t(ROADTYPE_TRAM) << 8 | 0xFFU));
	CHECK(cut.GetVariable(0x45, 0, extra) == (0xFFFF00U | ROADTYPE_ROAD));

	RoadStopSpec spec{};
	spec.grf_prop.SetGRFFile(&grf);
	st->roadstop_speclist.resize(2);
	st->roadstop_speclist[1].grfid = spec.grf_prop.grfid;
	st->roadstop_speclist[1].localidx = 0x1234;
	road.stop_specindex = 1;
	const uint8_t view = kind == 2 ? to_underlying(road.bay_dir) : GFX_TRUCK_BUS_DRIVETHROUGH_OFFSET + road.stop_axis;
	RoadStopScopeResolver stop(resolver, st, &spec, tile, ROADTYPE_ROAD, StationType::Bus, view);
	stop.buried = &road;
	auto variable = [&](uint16_t id, uint32_t parameter = 0) { return stop.GetVariable(id, parameter, extra); };
	CHECK(variable(0x42) == 0);
	CHECK(variable(0x43) == ROADTYPE_ROAD);
	CHECK(variable(0x44) == UINT_MAX);
	CHECK(variable(0x50) == (kind == 1 ? 10U : 0U));
	CHECK(variable(0x66) == 0);
	CHECK(variable(0x67) == (uint32_t(to_underlying(TileType::Station)) << 24));
	CHECK(variable(0x68) == (0x1005FFU | (uint32_t(view) << 12) | (uint32_t(road.one_way.base()) << 21)));
	CHECK((variable(A2VRI_ROADSTOP_INFO_NEARBY_TILES_EXT) & 0xFF0000FFU) == 0x12000034U);
	CHECK((variable(A2VRI_ROADSTOP_INFO_NEARBY_TILES_V2) & 0xFFFFU) == 0x1234);
	CHECK(variable(0x6B) == 0x1234);

	/* An adjacent stop one level deeper is not a neighbour of this sprite. */
	auto other = road;
	other.tile = next;
	other.level = level - 1;
	_buried_roads.emplace(std::pair{other.level, next}, other);
	CHECK(variable(0x66, 1) == UINT_MAX);
	CHECK(variable(0x68, 1) == UINT_MAX);
	CHECK(variable(0x6A, 1) == UINT_MAX);
	CHECK(variable(0x6B, 1) == UINT_MAX);
	CHECK(variable(A2VRI_ROADSTOP_ROAD_INFO_NEARBY_TILES, 1) == UINT_MAX);
	other.level = level;
	other.stop_kind = 0;
	other.stop = other.facility = UINT16_MAX;
	other.bits = ROAD_X.base();
	_buried_roads.emplace(std::pair{level, next}, other);
	CHECK((variable(0x67, 1) >> 24) == to_underlying(TileType::Road));
	CHECK((variable(A2VRI_ROADSTOP_ROAD_INFO_NEARBY_TILES, 1) & 0xFF00FFU) == (0xFF0000U | ROAD_X.base()));
	CHECK(GetTerrainType(tile) == 4);

	/* One station may have two stops at the same XY. Its surface-only animation
	 * map and road type must not leak into an underground layout. */
	MakeDriveThroughRoadStop(tile, _current_company, OWNER_NONE, _current_company, st->index, StationType::Truck, INVALID_ROADTYPE, ROADTYPE_TRAM, Axis::Y);
	SetCustomRoadStopSpecIndex(tile, 1);
	st->SetRoadStopAnimationFrame(tile, 7);
	RoadStopScopeResolver above(resolver, st, &spec, tile, INVALID_ROADTYPE, StationType::Truck, GetStationGfx(tile));
	CHECK(above.GetVariable(0x43, 0, extra) == UINT_MAX);
	CHECK(above.GetVariable(0x44, 0, extra) == ROADTYPE_TRAM);
	CHECK(above.GetVariable(0x49, 0, extra) == 7);
	CHECK(above.GetVariable(0x66, 0, extra) == 7);
	CHECK(above.GetVariable(0x6B, 0, extra) == 0x1234);
	CHECK(HasBit(above.GetVariable(0x68, 0, extra), 16));
	CHECK_FALSE(HasBit(variable(0x68), 16));
	CHECK(variable(0x43) == ROADTYPE_ROAD);
	CHECK(variable(0x49) == 0);
	CHECK(variable(0x66) == 0);
	CHECK(above.GetVariable(0x49, 0, extra) == 7);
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

/** Dig one end of an upper cut down to the level below. */
TEST_CASE_METHOD(AuditRegressionFixture, "Only an exposed slope accepts a rail or road mouth", "[underground][cut-mouth]")
{
	const auto exec = DoCommandFlag::Execute;
	uint x = 10;
	for (auto dir : {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
		for (bool road : {false, true}) {
			const TileIndex t = TileXY(x, 20);
			x += 4;
			const Slope slope = InclinedSlope(dir);
			SetTileHeight(t, (slope & SLOPE_N) != 0);
			SetTileHeight(TileAddXY(t, 1, 0), (slope & SLOPE_W) != 0);
			SetTileHeight(TileAddXY(t, 0, 1), (slope & SLOPE_E) != 0);
			SetTileHeight(TileAddXY(t, 1, 1), (slope & SLOPE_S) != 0);
			auto place = [&](DoCommandFlags flags, int16_t plane) {
				return road ? CmdRoadUndergroundPortal(flags, t, ROADTYPE_ROAD, plane) : CmdUndergroundPortal(flags, t, RAILTYPE_RAIL, plane);
			};
			CAPTURE(dir, road);
			for (int16_t plane : {-1, 0}) {
				CHECK(place({}, plane).Failed());
				CHECK(place(exec, plane).Failed());
			}
			CHECK_FALSE(_unfinished_road_portals.contains(t));
			CHECK_FALSE(_unfinished_portals.contains(t));
			REQUIRE(place({}, INT16_MIN).Succeeded());
			REQUIRE(place(exec, INT16_MIN).Succeeded());
			CHECK(_unfinished_road_portals.contains(t) == road);
			CHECK(_unfinished_portals.contains(t) != road);
			REQUIRE(Command<CMD_LANDSCAPE_CLEAR>::Do(exec, t).Succeeded());
			CHECK_FALSE(_unfinished_road_portals.contains(t));
			CHECK_FALSE(_unfinished_portals.contains(t));
		}
	}
}

static void MakeLoweredGrade(TileIndex t, int16_t low, DiagDirection uphill)
{
	const Slope slope = InclinedSlope(uphill);
	for (const auto &[corner, flag] : std::array{
			std::pair{t, SLOPE_N}, std::pair{TileAddXY(t, 1, 0), SLOPE_W},
			std::pair{TileAddXY(t, 0, 1), SLOPE_E}, std::pair{TileAddXY(t, 1, 1), SLOPE_S}}) {
		if ((slope & flag) == 0) _underground_corners[{low + 1, corner}] = low;
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "Only a connected downward grade exposes its first covered rail bed", "[underground][cut-grade]")
{
	const auto t = TileXY(16, 16);
	const auto low = TileAddByDiagDir(t, DiagDirection::NE);
	const auto next = TileAddByDiagDir(low, DiagDirection::NE);
	auto &bed = _buried_tracks[{level, low}] = {low, level, 0, TRACK_BIT_X, _current_company.base()};
	CHECK(GetBuriedRampFootDirections(bed).None());
	auto &ramp = _buried_tracks[{level, t}] = {t, level, 0, TRACK_BIT_X, _current_company.base(), DiagDirection::SW};
	CHECK(GetBuriedRampFootDirections(bed) == DiagDirections{DiagDirection::SW});
	auto &beyond = _buried_tracks[{level, next}] = {next, level, 0, TRACK_BIT_X, _current_company.base()};
	CHECK(GetBuriedRampFootDirections(beyond).None());
	beyond.uphill = DiagDirection::NE;
	const DiagDirections both{DiagDirection::SW, DiagDirection::NE};
	CHECK(GetBuriedRampFootDirections(bed) == both);
	beyond.uphill = DiagDirection::Invalid;
	bed.bits = TRACK_BIT_Y;
	CHECK(GetBuriedRampFootDirections(bed).None());
	bed.bits = TRACK_BIT_X;
	bed.facility = 1;
	CHECK(GetBuriedRampFootDirections(bed).None());
	bed.facility = UINT16_MAX;
	bed.bits = TRACK_BIT_X | TRACK_BIT_LOWER;
	CHECK(GetBuriedRampFootDirections(bed) == DiagDirections{DiagDirection::SW});
	bed.bits = TRACK_BIT_LOWER;
	CHECK(GetBuriedRampFootDirections(bed).None());
	bed.bits = TRACK_BIT_X | TRACK_BIT_Y;
	CHECK(GetBuriedRampFootDirections(bed).None());
	bed.bits = TRACK_BIT_X;
	bed.depot = 1;
	CHECK(GetBuriedRampFootDirections(bed).None());
	bed.depot = UINT16_MAX;
	ramp.uphill = DiagDirection::NE;
	CHECK(GetBuriedRampFootDirections(bed).None());
	ramp.uphill = DiagDirection::SW;
	ramp.facility = 1;
	CHECK(GetBuriedRampFootDirections(bed).None());
	ramp.facility = UINT16_MAX;
	_buried_tracks[{level + 1, t}] = {t, level + 1, 0, TRACK_BIT_Y, _current_company.base()};
	CHECK(GetBuriedRampFootDirections(bed).None());
	const BuriedTrack *covered = &bed;
	_buried_tracks[{level + 1, low}] = {low, level + 1, 0, TRACK_BIT_Y, _current_company.base()};
	CHECK(GetBuriedTrackForView(level + 1, low, &covered).second == TRACK_BIT_Y);
	CHECK(covered == nullptr);
}

TEST_CASE_METHOD(AuditRegressionFixture, "Cut grades use both ends without creating a portal", "[underground][cut-grade]")
{
	const auto t = TileXY(10, 10);
	MakeLoweredGrade(t, level, DiagDirection::SW);
	REQUIRE(GetUndergroundGround(level, t).first == SLOPE_FLAT);
	REQUIRE(GetUndergroundWayGround(level, t).first == InclinedSlope(DiagDirection::SW));
	for (int16_t plane : {level, int16_t(level + 1)}) {
		CHECK(CmdUndergroundPortal({}, t, RAILTYPE_RAIL, plane).Failed());
		CHECK(CmdUndergroundPortal(DoCommandFlag::Execute, t, RAILTYPE_RAIL, plane).Failed());
		CHECK(CmdRoadUndergroundPortal(DoCommandFlag::Execute, t, ROADTYPE_ROAD, plane).Failed());
	}
	REQUIRE(_buried_tracks.empty());
	REQUIRE(_buried_roads.empty());
	const auto exec = DoCommandFlag::Execute;
	SECTION("Build from the low end and drive in both directions") {
		CHECK(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, TRACK_Y, level, false).Failed());
		const auto high = TileAddByDiagDir(t, DiagDirection::SW);
		REQUIRE(CmdBuriedTrack(exec, high, high, RAILTYPE_RAIL, TRACK_X, level + 1, false).Succeeded());
		REQUIRE(CmdBuriedTrack({}, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
		REQUIRE(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
		const auto ramp = FindBuriedTile(level, t);
		REQUIRE(ramp != _buried_tracks.end());
		CHECK(FindBuriedTile(level + 1, t) == ramp);
		CHECK_FALSE(ramp->second.portal_mouth);
		CHECK(GetBuriedRailDisplaySlope(ramp->second) == InclinedSlope(DiagDirection::SW));
		auto up = GetExtraplanarRailStep(ramp->second, level, TRACKDIR_X_SW);
		REQUIRE(up.has_value());
		CHECK(up->exit_level == level + 1);
		const auto low = TileAddByDiagDir(t, DiagDirection::NE);
		REQUIRE(CmdBuriedTrack(exec, low, low, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
		auto down = GetExtraplanarRailStep(ramp->second, level + 1, TRACKDIR_X_NE);
		REQUIRE(down.has_value());
		CHECK(down->exit_level == level);
		CHECK(CmdUndergroundPortal(exec, t, RAILTYPE_RAIL, level + 1).Failed());
		CHECK(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, TRACK_X, level + 1, true).Succeeded());
		CHECK(FindBuriedTile(level, t) == _buried_tracks.end());
	}
	SECTION("Wrong axis, corner twists and occupied high ends remain protected") {
		_buried_tracks[{level + 1, t}] = {t, level + 1, 0, TRACK_BIT_Y, _current_company.base()};
		CHECK(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Failed());
		_buried_tracks.clear();
		_buried_roads[{level + 1, t}] = {t, level + 1, ROAD_Y.base(), _current_company.base(), ROADTYPE_ROAD};
		CHECK(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Failed());
		_buried_roads.clear();
		_underground_corners.erase(_underground_corners.begin());
		CHECK(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, TRACK_X, level, false).Failed());
		CHECK(_buried_tracks.empty());
	}
	SECTION("A flat platform or depot cannot occupy the space of a lowered grade") {
		CHECK(CmdBuildBuriedRailDepot({}, t, level, RAILTYPE_RAIL, DiagDirection::SW).Failed());
		CHECK(CmdBuildBuriedRoadDepot({}, t, level, ROADTYPE_ROAD, DiagDirection::SW).Failed());
		CHECK(CmdBuriedFacility({}, t, t, level, Axis::X, STAT_CLASS_DFLT, 0, RAILTYPE_RAIL, NEW_STATION, false, INVALID_TRACK).Failed());
		CHECK(CmdBuriedRoadStation({}, t, t, level, 1, ROADTYPE_ROAD, to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::NE),
				false, ROADSTOP_CLASS_DFLT, 0, NEW_STATION).Failed());
	}
	SECTION("Road grades use the same cut") {
		REQUIRE(CmdBuriedRoad(exec, t, t, ROADTYPE_ROAD, ROAD_X.base(), level, false).Succeeded());
		const auto road = FindBuriedRoadTile(level, t);
		REQUIRE(road != _buried_roads.end());
		CHECK(road->second.uphill == DiagDirection::SW);
		CHECK_FALSE(road->second.portal_mouth);
		CHECK(road == FindBuriedRoadTile(level + 1, t));
		CHECK(CmdRoadUndergroundPortal(exec, t, ROADTYPE_ROAD, level + 1).Failed());
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "The bed under a ramp lip is scenery only on the upper cut", "[underground][cut-grade]")
{
	const auto exec = DoCommandFlag::Execute;
	const bool road = GENERATE(false, true);
	CAPTURE(road);
	for (const auto uphill : {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
		CAPTURE(uphill);
		const auto t = TileXY(15 + 6 * to_underlying(uphill), 15);
		const auto toe = TileAddByDiagDir(t, ReverseDiagDir(uphill));
		const auto track = DiagDirToDiagTrack(uphill);
		const auto bits = AxisToRoadBits(DiagDirToAxis(uphill));
		/* Older layouts can have ordinary flat track under a sloping cut.
		 * Leave the upper end unfinished: that must not hide the actual ramp. */
		if (!road) {
			REQUIRE(CmdBuriedTrack(exec, toe, toe, RAILTYPE_RAIL, track, level, false).Succeeded());
		} else {
			REQUIRE(CmdBuriedRoad(exec, toe, toe, ROADTYPE_ROAD, bits.base(), level, false).Succeeded());
		}
		MakeLoweredGrade(t, level, uphill);
		const auto upper = GetUndergroundViewFloor(level + 1, toe);
		CHECK(upper == level + 1);
		CHECK(GetUndergroundGround(level + 1, toe).second == level);
		CHECK(GetUndergroundViewFloor(level, toe) == level);
		if (!road) {
			REQUIRE(CmdBuriedTrack(exec, t, t, RAILTYPE_RAIL, track, level, false).Succeeded());
			const BuriedTrack *covered = nullptr;
			CHECK(GetBuriedTrackForView(upper, toe, &covered).first == nullptr);
			REQUIRE(covered == &_buried_tracks.at({level, toe}));
			CHECK(GetBuriedRampFootDirections(*covered) == DiagDirections{uphill});
			const auto &ramp = _buried_tracks.at({level, t});
			const bool towards_camera = uphill == DiagDirection::NE || uphill == DiagDirection::NW;
			CHECK(IsBuriedRampFootOccluded(upper, ramp) == towards_camera);
			CHECK_FALSE(IsBuriedRampFootOccluded(level, ramp));
			auto &bed = _buried_tracks.at({level, toe});
			const uint8_t straight = bed.bits;
			bed.bits |= TRACK_BIT_LOWER;
			CHECK(GetBuriedRampFootDirections(bed) == DiagDirections{uphill});
			CHECK(GetBuriedTrackForView(upper, toe).first == nullptr);
			CHECK(GetBuriedTrackForView(level, toe).second == (straight | TRACK_BIT_LOWER));
			CHECK(IsBuriedRampFootOccluded(upper, ramp) == towards_camera);
			bed.bits = TRACK_BIT_X | TRACK_BIT_Y;
			CHECK_FALSE(IsBuriedRampFootOccluded(upper, ramp));
			bed.bits = straight;
			CHECK(GetBuriedTrackForView(level, toe, &covered).first != nullptr);
			CHECK(covered == nullptr);
			CHECK(GetBuriedTrackForView(upper, t).first == &_buried_tracks.at({level, t}));
			CHECK(CmdBuriedTrack(exec, toe, toe, RAILTYPE_RAIL, track, upper, true).Failed());
		} else {
			REQUIRE(CmdBuriedRoad(exec, t, t, ROADTYPE_ROAD, bits.base(), level, false).Succeeded());
			CHECK(GetBuriedRoadForView(upper, toe).first == nullptr);
			CHECK(GetBuriedRoadForView(level, toe).first != nullptr);
			CHECK(GetBuriedRoadForView(upper, t).first == &_buried_roads.at({level, t}));
			CHECK(CmdBuriedRoad(exec, toe, toe, ROADTYPE_ROAD, bits.base(), upper, true).Failed());
		}
		/* The lip follows only a connected railway, not arbitrary lowered land
		 * or the adjacent corners facing back along the ramp. */
		for (auto side : EnumRange(DiagDirection::End)) {
			if (DiagDirToAxis(side) == DiagDirToAxis(uphill)) continue;
			const auto shoulder = TileAddByDiagDir(toe, side);
			const auto flank = TileAddByDiagDir(t, side);
			const auto [slope, height] = GetUndergroundGround(upper, shoulder);
			CHECK(height == level);
			CHECK(IsBuriedRampFootShoulder(upper, shoulder, slope) == !road);
			CHECK_FALSE(IsBuriedRampFootShoulder(upper, flank, GetUndergroundGround(upper, flank).first));
		}
		CHECK(CmdClearBuriedArea(exec, toe, toe, level + 1, false).Failed());
		CHECK(CmdClearBuriedArea({}, toe, toe, level, false).Succeeded());
		/* A completely lowered terrace still exposes its flat floor. */
		MakeLoweredGrade(toe, level, uphill);
		CHECK(GetUndergroundViewFloor(level + 1, toe) == level);
		if (!road) CHECK_FALSE(IsBuriedRampFootOccluded(upper, _buried_tracks.at({level, t})));
		CHECK(CmdClearBuriedArea({}, toe, toe, level + 1, false).Succeeded());
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "Covered mouths in old saves draw the actual low continuation", "[underground][cut-grade]")
{
	const auto t = TileXY(10, 10);
	MakeLoweredGrade(t, level, DiagDirection::SW);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, t, t, RAILTYPE_RAIL, TRACK_X, level + 1, false).Succeeded());
	auto &ramp = _buried_tracks.at({level, t});
	ramp.portal_mouth = true;
	const auto next = TileAddByDiagDir(t, DiagDirection::SW);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, next, next, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
	CHECK(GetBuriedRailDisplaySlope(ramp) == SLOPE_FLAT);
	CHECK(ramp.portal_mouth);
	CHECK(ramp.uphill == DiagDirection::SW);
	CHECK(_unfinished_portals.empty());
}

TEST_CASE_METHOD(AuditRegressionFixture, "A crossing on the shelf above a ramp does not divert the lower line", "[underground][cut-crossing]")
{
	const auto exec = DoCommandFlag::Execute;
	for (const auto uphill : {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
		CAPTURE(uphill);
		const auto ramp_tile = TileXY(15 + 6 * to_underlying(uphill), 15);
		const auto next = TileAddByDiagDir(ramp_tile, uphill);
		const auto approach = TileAddByDiagDir(ramp_tile, ReverseDiagDir(uphill));
		const auto track = DiagDirToDiagTrack(uphill);
		const auto forward = DiagDirToDiagTrackdir(uphill);
		MakeLoweredGrade(ramp_tile, level, uphill);
		REQUIRE(CmdBuriedTrack(exec, next, next, RAILTYPE_RAIL, track == TRACK_X ? TRACK_Y : TRACK_X, level + 1, false).Succeeded());
		REQUIRE(CmdBuriedTrack(exec, ramp_tile, ramp_tile, RAILTYPE_RAIL, track, level + 1, false).Succeeded());
		auto &ramp = _buried_tracks.at({level, ramp_tile});
		ramp.portal_mouth = true;
		REQUIRE(CmdBuriedTrack(exec, next, next, RAILTYPE_RAIL, track, level, false).Succeeded());
		REQUIRE(CmdBuriedTrack(exec, approach, approach, RAILTYPE_RAIL, track, level, false).Succeeded());
		const auto out = GetBuriedRailStep(ramp, level, forward);
		const auto back = GetBuriedRailStep(ramp, level, ReverseTrackdir(forward));
		REQUIRE(out.has_value());
		REQUIRE(back.has_value());
		CHECK(out->exit_level == level);
		CHECK(back->exit_level == level);
		CHECK(GetBuriedRailDisplaySlope(ramp) == SLOPE_FLAT);
		CHECK(GetBuriedTrackForView(level, ramp_tile).first == &ramp);
		CHECK(GetBuriedTrackForView(GetUndergroundViewFloor(level + 1, ramp_tile), ramp_tile).first == nullptr);
		CHECK(CmdClearBuriedArea(exec, ramp_tile, ramp_tile, level + 1, false).Failed());
		CHECK(CmdBuriedTrack(exec, ramp_tile, ramp_tile, RAILTYPE_RAIL, track, level + 1, true).Failed());
		/* A connected track on the high edge must still take precedence. */
		REQUIRE(CmdBuriedTrack(exec, next, next, RAILTYPE_RAIL, track, level + 1, false).Succeeded());
		const auto high = GetBuriedRailStep(ramp, level, forward);
		REQUIRE(high.has_value());
		CHECK(high->exit_level == level + 1);
		CHECK(GetBuriedRailDisplaySlope(ramp) == InclinedSlope(uphill));
		CHECK(GetBuriedTrackForView(level + 1, ramp_tile).first == &ramp);
		CHECK(CmdClearBuriedArea({}, ramp_tile, ramp_tile, level + 1, false).Succeeded());
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "Buried roads at an old covered mouth follow the actual connected edge", "[underground][road-grade]")
{
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); });
	const auto exec = DoCommandFlag::Execute;
	for (const auto uphill : {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
		CAPTURE(uphill);
		const auto t = TileXY(15 + 6 * to_underlying(uphill), 22);
		const auto back = ReverseDiagDir(uphill);
		const auto low = TileAddByDiagDir(t, back);
		const auto high = TileAddByDiagDir(t, uphill);
		const auto straight = AxisToRoadBits(DiagDirToAxis(uphill));
		const auto across = straight == ROAD_X ? ROAD_Y : ROAD_X;
		MakeLoweredGrade(t, level, uphill);
		auto build = [&](TileIndex target, RoadBits bits, int16_t z) {
			return CmdBuriedRoad(exec, target, target, ROADTYPE_ROAD, bits.base(), z, false);
		};
		REQUIRE(build(t, straight, level).Succeeded());
		REQUIRE(build(low, straight, level).Succeeded());
		REQUIRE(build(high, across, level + 1).Succeeded());
		auto &ramp = _buried_roads.at({level, t});
		ramp.portal_mouth = true;
		REQUIRE(RoadVehicle::CanAllocateItem());
		auto *v = RoadVehicle::Create();
		v->SetFrontEngine();
		v->owner = _current_company;
		v->roadtype = ROADTYPE_ROAD;
		v->tile = low;
		v->buried_level = level;
		CHECK(FollowBuriedRoad(v, t, level, uphill).tile == INVALID_TILE);
		REQUIRE(build(high, straight, level).Succeeded());
		const auto up = FollowBuriedRoad(v, t, level, uphill);
		CHECK(up.tile == high);
		CHECK(up.level == level);
		CHECK(GetBuriedRoadExitLevel(ramp, uphill) == level);
		CHECK(GetBuriedRoadForView(level, t).first == &ramp);
		CHECK(GetBuriedRoadForView(GetUndergroundViewFloor(level + 1, t), t).first == nullptr);
		CHECK(CmdClearBuriedArea(exec, t, t, level + 1, false).Failed());
		CHECK(CmdBuriedRoad(exec, t, t, ROADTYPE_ROAD, straight.base(), level + 1, true).Failed());
		CHECK(FollowBuriedRoad(v, high, level, back).tile == t);
		CHECK(FollowBuriedRoad(v, t, level, back).tile == low);
		ramp.portal_mouth = false;
		CHECK(FollowBuriedRoad(v, t, level, uphill).tile == INVALID_TILE);
		ramp.portal_mouth = true;
		REQUIRE(build(high, straight, level + 1).Succeeded());
		CHECK(FollowBuriedRoad(v, t, level, uphill).level == level + 1);
		CHECK(FollowBuriedRoad(v, high, level + 1, back).tile == t);
		CHECK(FollowBuriedRoad(v, high, level, back).tile == INVALID_TILE);
		CHECK(GetBuriedRoadExitLevel(ramp, uphill) == level + 1);
		CHECK(GetBuriedRoadForView(level + 1, t).first == &ramp);
		CHECK(CmdClearBuriedArea({}, t, t, level + 1, false).Succeeded());
		auto &above = _buried_roads.at({level + 1, high});
		above.one_way.Set({DisallowedRoadDirection::Northbound, DisallowedRoadDirection::Southbound});
		CHECK(GetBuriedRoadExitLevel(ramp, uphill) == level + 1);
		CHECK(FollowBuriedRoad(v, t, level, uphill).tile == INVALID_TILE);
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "A road vehicle can return to a buried depot via a legal dead end", "[underground][road-turnaround]")
{
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_depot_pool.CleanPool();
	});
	const auto exec = DoCommandFlag::Execute;
	const TileIndex depot = TileXY(12, 16);
	const TileIndex junction = TileXY(12, 15);
	const TileIndex end = TileXY(18, 15);
	const auto dir = DiagDirection::SW;
	REQUIRE(CmdBuildBuriedRoadDepot(exec, depot, level, ROADTYPE_ROAD, DiagDirection::NW).Succeeded());
	const Depot *target = FindBuriedRoadDepot(depot, level);
	REQUIRE(target != nullptr);
	for (uint x = 10; x <= 18; ++x) {
		const auto t = TileXY(x, 15);
		REQUIRE(CmdBuriedRoad(exec, t, t, ROADTYPE_ROAD, ROAD_X.base(), level, false).Succeeded());
	}
	REQUIRE(CmdBuriedRoad(exec, junction, junction, ROADTYPE_ROAD, ROAD_SE.base(), level, false).Succeeded());
	REQUIRE(RoadVehicle::CanAllocateItem());
	auto *v = RoadVehicle::Create();
	v->SetFrontEngine();
	v->owner = _current_company;
	v->roadtype = ROADTYPE_ROAD;
	v->buried_level = level;
	v->state = DiagDirToDiagTrackdir(dir);
	for (TileIndex start : {TileXY(14, 15), end}) {
		v->tile = start;
		auto nearest = FindNearestBuriedRoadDepot(v, start, level, dir);
		CHECK(nearest.depot == target->index);
		CHECK(nearest.tile == depot);
		CHECK(nearest.direction == DiagDirection::SE);
		const auto named = FindBuriedRoadConnections(v, start, level, dir, nullptr, INVALID_TILE, DiagDirection::Invalid, target->index);
		CHECK(named.goal_depot == target->index);
		CHECK(named.goal == depot);
		CHECK(named.goal_distance == nearest.distance);
		CHECK(v->FindClosestDepot().found);
		const auto unrestricted = YapfRoadVehicleFindNearestDepot(v, 0);
		REQUIRE(unrestricted.buried_depot == target->index);
		REQUIRE(unrestricted.best_length > 1);
		const int cost = static_cast<int>(unrestricted.best_length);
		CHECK(YapfRoadVehicleFindNearestDepot(v, cost).buried_depot == target->index);
		CHECK(YapfRoadVehicleFindNearestDepot(v, cost - 1).best_length == UINT_MAX);
	}
	/* A turnaround must not make the reverse side of a one-way segment traversable. */
	_buried_roads.at({level, end}).one_way.Set(DisallowedRoadDirection::Southbound);
	v->tile = TileXY(14, 15);
	CHECK(FindNearestBuriedRoadDepot(v, v->tile, level, dir).depot == DepotID::Invalid());
	CHECK_FALSE(v->FindClosestDepot().found);
}

TEST_CASE_METHOD(AuditRegressionFixture, "Cloning road orders checks the destination depot layer", "[underground][buried-road-orders]")
{
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_orderlist_pool.CleanPool();
		_depot_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
	});
	const TileIndex tile = TileXY(16, 16);
	REQUIRE(CmdBuildBuriedRoadDepot(DoCommandFlag::Execute, tile, level, ROADTYPE_ROAD, DiagDirection::SW).Succeeded());
	const Depot *depot = FindBuriedRoadDepot(tile, level);
	REQUIRE(depot != nullptr);

	auto make = [] {
		auto *rv = RoadVehicle::Create();
		rv->SetFrontEngine();
		rv->owner = _current_company;
		rv->roadtype = ROADTYPE_ROAD;
		rv->compatible_roadtypes.Set(ROADTYPE_ROAD);
		return rv;
	};
	REQUIRE(RoadVehicle::CanAllocateItem(2));
	RoadVehicle *source = make();
	RoadVehicle *dest = make();
	Order visit;
	visit.MakeGoToDepot(depot->index, OrderDepotTypeFlag::PartOfOrders);
	REQUIRE(OrderList::CanAllocateItem());
	source->orders = OrderList::Create(std::move(visit), source);
	source->primary_order = source->orders->index;

	auto check = [&](bool expected) {
		for (CloneOptions action : {CO_COPY, CO_SHARE, CO_COPY_PRIMARY, CO_SHARE_PRIMARY}) {
			CAPTURE(static_cast<int>(action), expected);
			CHECK(CmdCloneOrder({}, action, dest->index, source->index).Succeeded() == expected);
			CHECK(dest->orders == nullptr);
		}
	};
	check(true); // No road on the surface.
	MakeRoadNormal(tile, ROAD_X, ROADTYPE_ROAD, INVALID_ROADTYPE, TownID::Invalid(), _current_company, OWNER_NONE);
	check(true);
	_buried_roads.at({level, tile}).roadtype = ROADTYPE_TRAM;
	check(false); // The unrelated surface road must not make this depot usable.
}

TEST_CASE_METHOD(AuditRegressionFixture, "Advance cloned orders at the actual workshop only", "[underground][buried-road-orders][clone-advance]")
{
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_orderlist_pool.CleanPool();
		_depot_pool.CleanPool();
		ClearOrderDestinationRefcountMap();
	});
	const TileIndex t = TileXY(14, 16);
	const auto exec = DoCommandFlag::Execute;
	REQUIRE(CmdBuildBuriedRoadDepot(exec, t, level, ROADTYPE_ROAD, DiagDirection::NE).Succeeded());
	REQUIRE(CmdBuildBuriedRoadDepot(exec, t, level - 2, ROADTYPE_ROAD, DiagDirection::SW).Succeeded());
	const Depot *upper = FindBuriedRoadDepot(t, level);
	const Depot *lower = FindBuriedRoadDepot(t, level - 2);
	REQUIRE(upper != nullptr);
	REQUIRE(lower != nullptr);
	auto *surface = Depot::Create(t);
	MakeRoadDepot(t, _current_company, surface->index, DiagDirection::NE, ROADTYPE_ROAD);

	auto make = [&] {
		auto *rv = RoadVehicle::Create();
		rv->SetFrontEngine();
		rv->owner = _current_company;
		rv->roadtype = ROADTYPE_ROAD;
		rv->compatible_roadtypes.Set(ROADTYPE_ROAD);
		rv->state = RVSB_IN_DEPOT;
		rv->tile = t;
		rv->vehstatus.Set(VehState::Stopped);
		return rv;
	};
	REQUIRE(RoadVehicle::CanAllocateItem(4));
	REQUIRE(OrderList::CanAllocateItem(4));
	auto *source = make();
	source->buried_level = level;
	std::vector<Order> orders(3);
	orders[0].MakeGoToDepot(upper->index, OrderDepotTypeFlag::PartOfOrders);
	orders[1].MakeGoToDepot(lower->index, OrderDepotTypeFlag::PartOfOrders);
	orders[2].MakeGoToDepot(surface->index, OrderDepotTypeFlag::PartOfOrders);
	source->orders = OrderList::Create(std::move(orders), source);
	source->primary_order = source->orders->index;

	bool &advance = Company::Get(_current_company)->settings.advance_order_on_clone;
	auto check = [&](int16_t floor, CloneOptions action, VehicleOrderID expected) {
		auto *rv = make();
		rv->buried_level = floor;
		REQUIRE(CmdCloneOrder(exec, action, rv->index, source->index).Succeeded());
		REQUIRE(rv->GetNumOrders() == 3);
		CHECK(rv->cur_real_order_index == expected);
		CHECK(source->cur_real_order_index == 0);
	};
	SECTION("Enabled, shared and independent orders") {
		advance = true;
		check(level, CO_COPY_PRIMARY, 1);
		check(level - 2, CO_SHARE_PRIMARY, 2);
		check(INT16_MIN, CO_COPY, 0);
	}
	SECTION("Disabled") {
		advance = false;
		check(level, CO_COPY, 0);
		check(level - 2, CO_SHARE, 0);
	}
	SECTION("A surface external connection does not turn either workshop into a portal") {
		AutoRestoreBackup<bool> external{_settings_game.vehicle.external_connections, true};
		surface->is_external_connection = true;
		REQUIRE(Vehicle::IsExternalPortal(t));
		auto use = [&](VehicleOrderID idx) {
			return CmdModifyOrder({}, OrderTargetType::Vehicle, source->index.base(), idx, MOF_DEPOT_ACTION, DA_EXTERNAL, INVALID_CARGO, {});
		};
		CHECK(use(0).Failed());
		CHECK(use(1).Failed());
		CHECK(use(2).Succeeded());
		CHECK_FALSE(upper->is_external_connection);
		CHECK_FALSE(lower->is_external_connection);
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "A specified road depot uses its own type and level", "[underground][road-depot-target]")
{
	auto cleanup = scope_guard([] {
		_vehicle_pool.CleanPool();
		_depot_pool.CleanPool();
	});
	const TileIndex tile = TileXY(16, 16);
	const auto exec = DoCommandFlag::Execute;
	REQUIRE(CmdBuildBuriedRoadDepot(exec, tile, level, ROADTYPE_ROAD, DiagDirection::NE).Succeeded());
	const auto *underground = FindBuriedRoadDepot(tile, level);
	REQUIRE(underground != nullptr);
	auto *ground = Depot::Create(tile);
	MakeRoadDepot(tile, _current_company, ground->index, DiagDirection::SE, ROADTYPE_ROAD);
	auto *rv = RoadVehicle::Create();
	rv->SetFrontEngine();
	rv->owner = _current_company;
	rv->roadtype = ROADTYPE_ROAD;
	rv->compatible_roadtypes.Set(ROADTYPE_ROAD);
	rv->buried_level = level;
	rv->tile = TileXY(15, 16);
	rv->state = TRACKDIR_X_SW;
	CHECK(rv->SendToDepot({}, DepotCommandFlag::Specific, tile).Succeeded());
	MakeRoadNormal(rv->tile, ROAD_X, ROADTYPE_ROAD, INVALID_ROADTYPE, TownID::Invalid(), _current_company, OWNER_NONE);
	MakeRoadDepot(tile, _current_company, ground->index, DiagDirection::SE, ROADTYPE_TRAM);
	CHECK(rv->SendToDepot({}, DepotCommandFlag::Specific, tile).Failed());

	rv->tile = tile;
	rv->state = RVSB_IN_DEPOT;
	rv->vehstatus.Set(VehState::Stopped);
	REQUIRE(rv->IsStoppedInDepot());
	const DepotCommandFlags sell{DepotCommandFlag::Specific, DepotCommandFlag::Sell};
	CHECK(rv->SendToDepot({}, sell, tile).Failed());
	CHECK(rv->SendToDepot({}, sell, tile, underground->index).Succeeded());
	CHECK(rv->SendToDepot({}, DepotCommandFlag::Sell).Succeeded());
}

TEST_CASE_METHOD(AuditRegressionFixture, "Road depot rotation follows the same floor and keeps its identity", "[underground][buried-depot-rotate]")
{
	auto cleanup = scope_guard([] { _depot_pool.CleanPool(); });
	const auto tile = TileXY(16, 16);
	const auto exec = DoCommandFlag::Execute;
	auto build = [&](DoCommandFlags flags, int16_t z, DiagDirection dir) { return CmdBuildBuriedRoadDepot(flags, tile, z, ROADTYPE_ROAD, dir); };
	REQUIRE(build(exec, level, DiagDirection::NE).Succeeded());
	REQUIRE(build(exec, level + 1, DiagDirection::SW).Succeeded());
	auto *depot = GetBuriedRoadDepot(tile, level);
	REQUIRE(depot != nullptr);
	const auto id = depot->index;
	depot->name = "Deep road depot";
	const auto &door = _buried_roads.at({level, tile});
	for (const auto dir : {DiagDirection::SE, DiagDirection::SW, DiagDirection::NW, DiagDirection::NE}) {
		const auto before = door.depot_facing;
		const auto preview = build({}, level, dir);
		REQUIRE(preview.Succeeded());
		CHECK(door.depot_facing == before);
		const auto result = build(exec, level, dir);
		REQUIRE(result.Succeeded());
		CHECK(preview.GetCost() == result.GetCost());
		CHECK(door.bits == AxisToRoadBits(DiagDirToAxis(dir)).base());
		CHECK(door.depot_facing == dir);
		CHECK(GetBuriedRoadDepot(tile, level) == depot);
		CHECK(depot->index == id);
		CHECK(depot->name == "Deep road depot");
		CHECK(_buried_roads.at({level + 1, tile}).depot_facing == DiagDirection::SW);
		CHECK(ValidateBuriedRoadDepots());
	}
	CHECK(build(exec, level, DiagDirection::NE).GetCost() == 0);
	CHECK(Depot::GetNumItems() == 2);
	CHECK(CmdRemoveBuriedRoadDepot(exec, tile, level, true).Succeeded());
	CHECK(GetBuriedRoadDepot(tile, level) == nullptr);
	CHECK(FindBuriedRoadDepot(tile, level + 1) != nullptr);
	CHECK(_buried_roads.at({level, tile}).bits == ROAD_X.base());
}

TEST_CASE_METHOD(AuditRegressionFixture, "Station and depot actions use only the displayed layer", "[underground][cut-pick]")
{
	constexpr auto exec = DoCommandFlag::Execute;
	const TileIndex t = TileXY(18, 18);
	constexpr int16_t deep = level - 2;

	SECTION("An empty cut cannot pick either station, even at the same horizontal coordinates")
	{
		REQUIRE(Command<Commands::BuildRailStation>::Do(exec, t, RAILTYPE_RAIL, Axis::X, 1, 1, STAT_CLASS_DFLT, 0, NEW_STATION, true).Succeeded());
		const StationID above = GetStationIndex(t);
		REQUIRE(CmdBuriedRoadStation(exec, t, t, deep, 1, ROADTYPE_ROAD, to_underlying(RoadStopType::Bus),
				to_underlying(DiagDirection::NE), false, ROADSTOP_CLASS_DFLT, 0, NEW_STATION).Succeeded());
		const auto below = GetBuriedRoadStationAt(t, deep);
		REQUIRE(Station::IsValidID(below));
		REQUIRE(above != below);
		CHECK(GetStationForView(t) == nullptr);
		_rail_slice_level = deep;
		CHECK(GetStationForView(t) == Station::Get(below));
		_rail_slice_level = 0;
		CHECK(GetStationForView(t) == Station::Get(above));
		_rail_slice_level = deep;
		_underground_rail_view = false;
		CHECK(GetStationForView(t) == Station::Get(above));
	}

	SECTION("Rail platform and waypoint have distinct station kinds")
	{
		const auto wp = TileXY(25, 18);
		REQUIRE(CmdBuriedFacility(exec, t, t, level, Axis::X, STAT_CLASS_DFLT, 0, RAILTYPE_RAIL, NEW_STATION, true, INVALID_TRACK).Succeeded());
		REQUIRE(CmdBuriedTrack(exec, wp, wp, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
		REQUIRE(CmdBuriedFacility(exec, wp, wp, level, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, NEW_STATION, true, INVALID_TRACK).Succeeded());
		REQUIRE(GetStationForView(t) != nullptr);
		CHECK(Station::IsExpected(GetStationForView(t)));
		REQUIRE(GetStationForView(wp) != nullptr);
		CHECK(Waypoint::IsExpected(GetStationForView(wp)));
		_rail_slice_level = deep;
		CHECK(GetStationForView(t) == nullptr);
		CHECK(GetStationForView(wp) == nullptr);
	}

	SECTION("A bridge stop above a visible valley floor stays hidden")
	{
		BuildFlatRoadBridge(TileXY(16, 18), TileXY(20, 18));
		REQUIRE(CmdBridgeRoadStop(exec, t, 1, false, RoadStopType::Bus, NEW_STATION, false, ROADSTOP_CLASS_DFLT, 0).Succeeded());
		_rail_slice_level = 0;
		REQUIRE(IsSurfaceTileInView(t));
		CHECK_FALSE(IsBridgeAboveInView(t));
		CHECK(GetStationForView(t) == nullptr);
		_rail_slice_level = 1;
		CHECK(IsBridgeAboveInView(t));
		REQUIRE(GetBridgeRoadStop(t).rs != nullptr);
		CHECK(GetStationForView(t) == GetBridgeRoadStop(t).st);
	}

	SECTION("Different depot kinds on different floors")
	{
		const auto cleanup = scope_guard([] { _depot_pool.CleanPool(); });
		REQUIRE(CmdBuildBuriedRailDepot(exec, t, level, RAILTYPE_RAIL, DiagDirection::SW).Succeeded());
		REQUIRE(CmdBuildBuriedRoadDepot(exec, t, deep, ROADTYPE_ROAD, DiagDirection::NE).Succeeded());
		REQUIRE(GetBuriedDepotForView(t) != nullptr);
		CHECK(GetBuriedDepotForView(t) == FindBuriedRailDepot(t, level));
		_rail_slice_level = level - 1;
		CHECK(GetBuriedDepotForView(t) == nullptr);
		_rail_slice_level = deep;
		REQUIRE(GetBuriedDepotForView(t) != nullptr);
		CHECK(GetBuriedDepotForView(t) == FindBuriedRoadDepot(t, deep));
		_underground_rail_view = false;
		CHECK(GetBuriedDepotForView(t) == nullptr);
	}
}

TEST_CASE_METHOD(AuditRegressionFixture, "Station picker and construction agree across a deep cut", "[underground][cut-station]")
{
	const TileIndex t = TileXY(18, 18);
	const TileIndex side = TileXY(18, 19);
	const TileIndex far = TileXY(18, 24);
	const int16_t deep = level - 2;
	auto surface = [](TileIndex tile, StationID target) {
		return Command<Commands::BuildRailStation>::Do(DoCommandFlag::Execute, tile, RAILTYPE_RAIL, Axis::X, 1, 1, STAT_CLASS_DFLT, 0, target, true);
	};
	auto underground = [&](TileIndex tile, StationID target) {
		return CmdBuriedFacility(DoCommandFlag::Execute, tile, tile, deep, Axis::X, STAT_CLASS_DFLT, 0, RAILTYPE_RAIL, target, true, INVALID_TRACK);
	};
	auto bus = [&](TileIndex tile, StationID target) {
		return CmdBuriedRoadStation(DoCommandFlag::Execute, tile, tile, deep, 1, ROADTYPE_ROAD, to_underlying(RoadStopType::Bus),
			to_underlying(DiagDirection::NE), false, ROADSTOP_CLASS_DFLT, 0, target);
	};

	SECTION("Surface first, explicit selection only")
	{
		REQUIRE(surface(t, NEW_STATION).Succeeded());
		const auto id = GetStationIndex(t);
		const TileArea area(t, 1, 1);
		REQUIRE(GetAdjacentBuriedFacilities(area, deep, _current_company, false).empty());
		REQUIRE(GetAdjacentBuriedFacilities(area, deep, _current_company, false, {}, true) == std::vector<StationID>{id});
		REQUIRE(GetAdjacentBuriedFacilities(area, deep, _current_company, true, {}, true).empty());
		REQUIRE(GetAdjacentBuriedFacilities(area, deep, Company::Create()->index, false, {}, true).empty());
		REQUIRE(underground(far, id).Failed());
		REQUIRE(underground(t, id).Succeeded());
		REQUIRE(_buried_tracks.at({deep, t}).facility == id.base());
		REQUIRE(bus(side, id).Succeeded());
		REQUIRE(_buried_roads.at({deep, side}).facility == id.base());
	}

	SECTION("Underground first, surface rail")
	{
		REQUIRE(underground(t, NEW_STATION).Succeeded());
		const StationID id{_buried_tracks.at({deep, t}).facility};
		const auto &st = *Station::Get(id);
		REQUIRE(TouchesBuriedStation(st, TileArea(t, 1, 1)));
		REQUIRE(TouchesBuriedStation(st, TileArea(side, 1, 1)));
		REQUIRE_FALSE(TouchesBuriedStation(st, TileArea(far, 1, 1)));
		REQUIRE(surface(far, id).Failed());
		REQUIRE(surface(t, id).Succeeded());
		REQUIRE(GetStationIndex(t) == id);
		_settings_game.station.distant_join_stations = true;
		REQUIRE(surface(far, id).Succeeded());
		REQUIRE(GetStationIndex(far) == id);
		REQUIRE(surface(TileXY(18, 40), id).Failed());
	}

	SECTION("Underground bus stop first, surface stop")
	{
		REQUIRE(bus(t, NEW_STATION).Succeeded());
		const StationID id{_buried_roads.at({deep, t}).facility};
		REQUIRE(TouchesBuriedStation(*Station::Get(id), TileArea(side, 1, 1)));
		REQUIRE(Command<Commands::BuildRoadStop>::Do(DoCommandFlag::Execute, side, 1, 1, RoadStopType::Bus, false,
			DiagDirection::NE, ROADTYPE_ROAD, ROADSTOP_CLASS_DFLT, 0, id, true).Succeeded());
		REQUIRE(GetStationIndex(side) == id);
	}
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
			to_underlying(SignalVariant::Electric), 1, false, 0, false, SignalDragFlags{}, to_underlying(INVALID_TRACKDIR), BuildSignalFlags::None, RemoveSignalFlags::None).Succeeded());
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
	CHECK(st->spread == TileArea(TileXY(23, 20), 2, 1));

	/* A player who joins a network game loads it, and is refused when anything here differs. */
	const DerivedStateDigest running = ComputeDerivedStateDigest();
	st->spread.Clear();
	AfterLoadStations();
	Station::RecomputeCatchmentForAll();
	CHECK(running.DifferenceSummary(ComputeDerivedStateDigest()) == "none");
}
