/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file underground_road_traffic.cpp Tests for road vehicles, stops and stations below the ground. */

#include "../stdafx.h"

#include "../3rdparty/catch2/catch.hpp"

#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../economy_func.h"
#include "../engine_base.h"
#include "../landscape.h"
#include "../map_func.h"
#include "../network/network.h"
#include "../newgrf_object.h"
#include "../window_type.h"
#include "../object.h"
#include "../object_base.h"
#include "../openttd.h"
#include "../rail.h"
#include "../rail_cmd.h"
#include "../rail_map.h"
#include "../road.h"
#include "../road_cmd.h"
#include "../road_map.h"
#include "../settings_type.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../depot_base.h"
#include "../derived_state_digest.h"
#include "../newgrf_roadstop.h"
#include "../newgrf_station.h"
#include "../roadstop_base.h"
#include "../roadveh.h"
#include "../scope.h"
#include "../terraform_cmd.h"
#include "../town.h"
#include "../waypoint_base.h"
#include "../tunnelbridge_cmd.h"
#include "../underground_rail.h"
#include "../underground_reservation.h"
#include "../underground_road.h"
#include "../underground_road_cmd.h"
#include "../vehicle_func.h"

#include "../table/strings.h"

#include <array>
#include <functional>

#include "../safeguards.h"

extern void AfterLoadStations();

/** A tunnel for road vehicles through a hill, with a mouth at both of its ends. */
class RoadTunnelFixture {
protected:
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<bool> view{_underground_rail_view, false};
	AutoRestoreBackup<CompanyID> current{_current_company, OWNER_NONE};
	AutoRestoreBackup<CompanyID> local{_local_company, OWNER_NONE};
	AutoRestoreBackup<Money> road_price{_price[Price::BuildRoad], Money{80}};
	AutoRestoreBackup<Money> tunnel_price{_price[Price::BuildTunnel], Money{500}};
	AutoRestoreBackup<Money> clear_price{_price[Price::ClearRoad], Money{30}};
	AutoRestoreBackup<uint8_t> height_limit{_settings_game.construction.map_height_limit, 30};
	CompanyID ours, theirs;

	RoadTunnelFixture()
	{
		AllocateMap(64, 64);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		if (GetRoadTypeInfo(ROADTYPE_ROAD)->label.Empty()) ResetRoadTypes();
		if (ObjectSpec::Count() == 0) ResetObjects();
		for (CompanyID *id : {&theirs, &ours}) {
			Company *company = Company::Create();
			company->money = 10000000;
			company->clear_limit = company->terraform_limit = UINT32_MAX;
			company->avail_railtypes.Set(RAILTYPE_RAIL);
			company->avail_roadtypes = {ROADTYPE_ROAD, ROADTYPE_TRAM};
			*id = company->index;
		}
		_current_company = _local_company = ours;
		Town::Create(TileXY(50, 50));
		RebuildStationKdtree();
		RebuildTownKdtree();
		if (StationClass::GetClassCount() == 0) StationClass::Reset();
		if (RoadStopClass::GetClassCount() == 0) RoadStopClass::Reset();
	}

	~RoadTunnelFixture()
	{
		_buried_tracks.clear();
		_buried_roads.clear();
		_unfinished_portals.clear();
		_unfinished_road_portals.clear();
		_underground_corners.clear();
		_station_pool.CleanPool();
		_roadstop_pool.CleanPool();
		_depot_pool.CleanPool();
		_object_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		DeallocateMap();
	}

	static constexpr uint LENGTH = 6; ///< Tiles from mouth to mouth, both counted.

	static TileIndex At(TileIndex first, Axis axis, int n)
	{
		return TileAddXY(first, axis == Axis::X ? n : 0, axis == Axis::Y ? n : 0);
	}

	/** Raise the land so that \a first and the tile #LENGTH - 1 further are slopes that face away from each other. */
	static void RaiseHill(TileIndex first, Axis axis)
	{
		for (int along = 1; along < int(LENGTH); ++along) {
			for (int across = -1; across <= 2; ++across) {
				SetTileHeight(TileAddXY(first, axis == Axis::X ? along : across, axis == Axis::X ? across : along), 1);
			}
		}
	}

	static CommandCost Mouth(TileIndex tile)
	{
		return Command<Commands::RoadUndergroundPortal>::Do({DoCommandFlag::Execute, DoCommandFlag::Auto}, tile, to_underlying(ROADTYPE_ROAD), INT16_MIN);
	}

	void BuildTunnel(TileIndex first, Axis axis)
	{
		RaiseHill(first, axis);
		const TileIndex last = At(first, axis, LENGTH - 1);
		REQUIRE(Mouth(first).Succeeded());
		REQUIRE(Mouth(last).Succeeded());
		REQUIRE(Command<Commands::BuildLongBuriedRoad>::Do(DoCommandFlag::Execute, last, first, to_underlying(ROADTYPE_ROAD),
				to_underlying(axis), false, true, false, 0, DisallowedRoadDirections{}).Succeeded());
		for (uint n = 0; n < LENGTH; ++n) REQUIRE(_buried_roads.contains({0, At(first, axis, n)}));
	}
};

extern bool IndividualRoadVehicleController(RoadVehicle *v, const RoadVehicle *prev);

/** A bus that is driven over roads and stops below the ground, step by step. */
class BuriedStopFixture : public RoadTunnelFixture {
protected:
	AutoRestoreBackup<uint8_t> spread{_settings_game.station.station_spread, 12};
	AutoRestoreBackup<RoadVehicleDrivingSide> side{_settings_game.vehicle.road_side, _settings_game.vehicle.road_side};
	static constexpr int16_t LEVEL = 0;
	static constexpr uint8_t BUS_LENGTH = 8;
	/* Movement can look up the model when updating the bus sprite. Keep it alive until the vehicles are cleared. */
	std::unique_ptr<Engine> bus_engine{Engine::Create(VehicleType::Road, 0)};
	RoadVehicle *bus = nullptr;

	BuriedStopFixture()
	{
		ResetVehicleHash();
		for (uint y = 12; y < 32; y++) for (uint x = 12; x < 32; x++) SetTileHeight(TileXY(x, y), 3);
	}

	~BuriedStopFixture()
	{
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
	}

	static void Road(TileIndex tile, RoadBits bits)
	{
		REQUIRE(CmdBuriedRoad(DoCommandFlag::Execute, tile, tile, to_underlying(ROADTYPE_ROAD), bits.base(), LEVEL, false).Succeeded());
	}

	static void Stop(TileIndex tile, DiagDirection dir)
	{
		REQUIRE(Command<Commands::BuriedRoadStation>::Do(DoCommandFlag::Execute, tile, tile, LEVEL, 1, to_underlying(ROADTYPE_ROAD),
				to_underlying(RoadStopType::Bus), to_underlying(dir), false, ROADSTOP_CLASS_DFLT, 0, NEW_STATION, false).Succeeded());
	}

	void PutBus(TileIndex tile, DiagDirection heading)
	{
		if (bus == nullptr) bus = RoadVehicle::Create();
		bus->engine_type = bus_engine->index;
		/* Exercise through traffic even if an earlier test initialised passenger cargo. */
		bus->current_order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
		bus->owner = ours;
		bus->SetFrontEngine();
		bus->roadtype = ROADTYPE_ROAD;
		bus->compatible_roadtypes.Set(ROADTYPE_ROAD);
		bus->tile = tile;
		bus->buried_level = LEVEL;
		bus->direction = DiagDirToDir(heading);
		bus->state = to_underlying(DiagDirToDiagTrackdir(heading));
		bus->frame = 0;
		bus->gcache.cached_veh_length = bus->gcache.cached_total_length = BUS_LENGTH;
		bus->x_pos = TileX(tile) * TILE_SIZE + TILE_SIZE / 2;
		bus->y_pos = TileY(tile) * TILE_SIZE + TILE_SIZE / 2;
		bus->z_pos = LEVEL * TILE_HEIGHT;
		bus->UpdatePosition();
	}

	/** How much of a stop is taken on the side on which one drives into this direction. */
	static int Taken(TileIndex tile, DiagDirection dir)
	{
		return GetBuriedRoadStop(tile, LEVEL)->GetEntry(dir).GetOccupied();
	}

	/** One tile further, with a look at the bus and at the stop after every step. */
	TileIndex NextTile(std::function<void()> look = {})
	{
		const TileIndex from = bus->tile;
		for (uint step = 0; step < 100 && bus->tile == from; step++) {
			IndividualRoadVehicleController(bus, nullptr);
			if (look && bus->tile == from) look();
		}
		return bus->tile;
	}
};

TEST_CASE_METHOD(BuriedStopFixture, "A bus drives a stop below the ground through to its far end, whatever bend it comes from", "[underground][road-stop]")
{
	_settings_game.vehicle.road_side = GENERATE(RoadVehicleDrivingSide::Left, RoadVehicleDrivingSide::Right);
	const DiagDirection in = GENERATE(DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW);
	const DiagDirection out = ChangeDiagDir(in, GENERATE(DiagDirDiff::Left90, DiagDirDiff::Right90, DiagDirDiff::Same));
	CAPTURE(in, out);
	const TileIndex bend = TileXY(20, 20), before = TileAddByDiagDir(bend, ReverseDiagDir(in)), stop = TileAddByDiagDir(bend, out), behind = TileAddByDiagDir(stop, out);
	Road(before, AxisToRoadBits(DiagDirToAxis(in)));
	Road(bend, DiagDirToRoadBits(ReverseDiagDir(in)) | DiagDirToRoadBits(out));
	Stop(stop, out);
	Road(behind, AxisToRoadBits(DiagDirToAxis(out)));

	PutBus(before, in);
	REQUIRE(NextTile() == bend);
	REQUIRE(NextTile() == stop);
	const auto look = [&]() {
		CHECK(bus->state == (RVSB_IN_DT_ROAD_STOP | to_underlying(DiagDirToDiagTrackdir(out))));
		CHECK(DirToDiagDir(bus->direction) == out);
		CHECK(Taken(stop, out) == BUS_LENGTH);
		CHECK(Taken(stop, ReverseDiagDir(out)) == 0);
	};
	look();
	REQUIRE(NextTile(look) == behind);
	CHECK(bus->state == to_underlying(DiagDirToDiagTrackdir(out)));
	CHECK(Taken(stop, out) == 0);
	CHECK(Taken(stop, ReverseDiagDir(out)) == 0);
}

TEST_CASE_METHOD(BuriedStopFixture, "A bus is counted once in every stop of a row below the ground", "[underground][road-stop]")
{
	const DiagDirection dir = GENERATE(DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW);
	const bool stopped = GENERATE(false, true); // Whether it has loaded in the first one.
	CAPTURE(dir, stopped);
	std::array<TileIndex, 5> row{TileXY(20, 20)};
	for (size_t i = 1; i < row.size(); i++) row[i] = TileAddByDiagDir(row[i - 1], dir);
	Road(row.front(), AxisToRoadBits(DiagDirToAxis(dir)));
	for (size_t i = 1; i < 4; i++) Stop(row[i], dir);
	Road(row.back(), AxisToRoadBits(DiagDirToAxis(dir)));

	PutBus(row.front(), dir);
	for (size_t i = 1; i < 4; i++) {
		REQUIRE(NextTile() == row[i]);
		if (stopped && i == 1) SetBit(bus->state, RVS_ENTERED_STOP);
		for (size_t j = 1; j < 4; j++) CHECK(Taken(row[j], dir) == (i == j ? BUS_LENGTH : 0));
	}
	REQUIRE(NextTile() == row.back());
	for (size_t j = 1; j < 4; j++) CHECK(Taken(row[j], dir) == 0);
}

TEST_CASE_METHOD(BuriedStopFixture, "A bus crosses a stop below the ground that lies on a crossing", "[underground][road-stop]")
{
	const DiagDirection dir = GENERATE(DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW);
	CAPTURE(dir);
	const DiagDirection across = ChangeDiagDir(dir, DiagDirDiff::Right90);
	const TileIndex stop = TileXY(20, 20), before = TileAddByDiagDir(stop, ReverseDiagDir(dir)), behind = TileAddByDiagDir(stop, dir);
	Road(before, AxisToRoadBits(DiagDirToAxis(dir)));
	Road(behind, AxisToRoadBits(DiagDirToAxis(dir)));
	Road(stop, ROAD_ALL);
	Stop(stop, across);
	/* Many times, because it picks one of the ways by chance. */
	for (uint n = 0; n < 20; n++) {
		PutBus(before, dir);
		REQUIRE(NextTile() == stop);
		CHECK(bus->state == (RVSB_IN_DT_ROAD_STOP | to_underlying(DiagDirToDiagTrackdir(dir))));
		CHECK(NextTile() == behind);
		for (DiagDirection d : {dir, across, ReverseDiagDir(dir), ReverseDiagDir(across)}) CHECK(Taken(stop, d) == 0);
	}
}

TEST_CASE_METHOD(BuriedStopFixture, "No stop is built below the ground under a road vehicle", "[underground][road-stop]")
{
	/* A road, a bend and a crossing; the stop can need a piece of road more than there is. */
	const RoadBits bits = GENERATE(as<RoadBits>{}, ROAD_X, ROAD_SW | ROAD_SE, ROAD_ALL, ROAD_NE);
	const uint8_t kind = GENERATE(1, 2);
	const TileIndex tile = TileXY(20, 20), next = TileXY(21, 20);
	CAPTURE(bits.base(), kind);
	Road(tile, bits);
	Road(next, ROAD_X);
	const auto build = [&]() {
		return Command<Commands::BuriedRoadStation>::Do(DoCommandFlag::Execute, tile, tile, LEVEL, kind, to_underlying(ROADTYPE_ROAD),
				to_underlying(RoadStopType::Bus), to_underlying(DiagDirection::SW), false, ROADSTOP_CLASS_DFLT, 0, NEW_STATION, false);
	};
	PutBus(tile, DiagDirection::SW);
	/* Its rear part counts as well. */
	RoadVehicle *rear = RoadVehicle::Create();
	rear->engine_type = bus->engine_type;
	rear->owner = ours;
	rear->SetArticulatedPart();
	rear->buried_level = LEVEL;
	bus->SetNext(rear);
	for (const auto &[front_tile, rear_tile] : std::initializer_list<std::pair<TileIndex, TileIndex>>{{tile, tile}, {next, tile}}) {
		bus->tile = front_tile;
		bus->x_pos = TileX(front_tile) * TILE_SIZE + TILE_SIZE / 2;
		bus->UpdatePosition();
		rear->tile = rear_tile;
		rear->x_pos = TileX(rear_tile) * TILE_SIZE + TILE_SIZE / 2;
		rear->y_pos = TileY(rear_tile) * TILE_SIZE + TILE_SIZE / 2;
		rear->UpdatePosition();
		CHECK(build().GetErrorMessage() == STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
		CHECK(GetBuriedRoadStop(tile, LEVEL) == nullptr);
		CHECK(_buried_roads.at({LEVEL, tile}).bits == bits.base());
	}
	rear->tile = next;
	rear->x_pos = TileX(next) * TILE_SIZE + TILE_SIZE / 2;
	rear->UpdatePosition();
	CHECK(build().Succeeded());
	CHECK(GetBuriedRoadStop(tile, LEVEL) != nullptr);
}

TEST_CASE_METHOD(RoadTunnelFixture, "Half a road at a mouth is completed when a saved game is opened, but not for a player who joins", "[underground][road-tunnel]")
{
	const TileIndex mouth = TileXY(10, 10);
	BuildTunnel(mouth, Axis::X);
	const RoadBits half = DiagDirToRoadBits(GetRoadPortalDirection(mouth));
	_buried_roads.at({0, mouth}).bits = half.base();
	/* Far below the mouth another road ends. The slope of the land above has nothing to do with it. */
	_buried_roads.emplace(std::pair<int, TileIndex>{-3, mouth}, BuriedRoad{mouth, -3, half.base(), static_cast<uint8_t>(ours.base()), to_underlying(ROADTYPE_ROAD), DiagDirection::Invalid});

	/* On a ramp half a road is completed too, but a slope that has no road at all gets none. */
	const TileIndex ramp = TileXY(20, 20), slope = TileXY(22, 20);
	for (const auto &[tile, bits] : {std::pair{ramp, DiagDirToRoadBits(DiagDirection::NE)}, std::pair{slope, RoadBits{}}}) {
		_buried_roads.emplace(std::pair<int, TileIndex>{-3, tile}, BuriedRoad{tile, -3, bits.base(), static_cast<uint8_t>(ours.base()), to_underlying(ROADTYPE_ROAD), DiagDirection::NE});
	}

	const bool joins = GENERATE(true, false);
	AutoRestoreBackup networking{_networking, joins};
	AutoRestoreBackup server{_network_server, false};
	RebuildBuriedRoadFacilities();
	CHECK(_buried_roads.at({0, mouth}).bits == (joins ? half : ROAD_X).base());
	CHECK(_buried_roads.at({-3, mouth}).bits == half.base());
	CHECK(_buried_roads.at({-3, ramp}).bits == (joins ? DiagDirToRoadBits(DiagDirection::NE) : ROAD_X).base());
	CHECK(_buried_roads.at({-3, slope}).bits == 0);
}

TEST_CASE_METHOD(RoadTunnelFixture, "A vehicle below the ground drives on the road there, not on what lies above", "[underground][road-tunnel]")
{
	const TileIndex first = TileXY(10, 10);
	BuildTunnel(first, Axis::X);
	const TileIndex inside = At(first, Axis::X, 2);
	/* A road of another kind on the surface. */
	MakeRoadNormal(inside, ROAD_X, ROADTYPE_TRAM, INVALID_ROADTYPE, TownID::Invalid(), ours, ours);
	RoadVehicle *v = RoadVehicle::Create();
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); });
	v->roadtype = ROADTYPE_ROAD;
	v->tile = inside;
	v->buried_level = 0;
	CHECK(v->GetRunningRoadType() == ROADTYPE_ROAD);
	v->buried_level = INT16_MIN;
	CHECK(v->GetRunningRoadType() == ROADTYPE_TRAM);

	/* The mouth has a kind of road of its own, though its tile is none of road. */
	REQUIRE(_unfinished_road_portals.at(first) == to_underlying(ROADTYPE_ROAD));
	_unfinished_road_portals.at(first) = to_underlying(ROADTYPE_TRAM);
	v->tile = first;
	CHECK(v->GetRunningRoadType() == ROADTYPE_TRAM);
	_unfinished_road_portals.at(first) = to_underlying(ROADTYPE_ROAD);
}

TEST_CASE_METHOD(RoadTunnelFixture, "A station that loses a stop below the ground is the same as after loading", "[underground][road-tunnel]")
{
	AutoRestoreBackup distant(_settings_game.station.distant_join_stations, true);
	AutoRestoreBackup spread(_settings_game.station.station_spread, uint8_t{12});
	const TileIndex first = TileXY(10, 10);
	BuildTunnel(first, Axis::X);
	const auto Along = [first](int n) { return At(first, Axis::X, n); };
	const auto stop = [](TileIndex tile, StationID station, bool remove) {
		return Command<Commands::BuriedRoadStation>::Do(DoCommandFlag::Execute, tile, tile, 0, 1, to_underlying(ROADTYPE_ROAD), to_underlying(RoadStopType::Bus),
				to_underlying(DiagDirection::SW), remove, ROADSTOP_CLASS_DFLT, 0, station, false).Succeeded();
	};
	REQUIRE(stop(Along(2), NEW_STATION, false));
	Station *st = Station::Get(StationID{_buried_roads.at({0, Along(2)}).facility});
	SECTION("Another stop is left") {
		REQUIRE(stop(Along(3), st->index, false));
		REQUIRE(stop(Along(2), StationID::Invalid(), true));
		CHECK(st->buried_level == INT16_MIN); // Only a platform sets it.
		CHECK(st->buried_road_levels.size() == 1);
	}
	SECTION("A platform on the same level is left") {
		const TileIndex platform = TileAddXY(Along(2), 0, 1);
		REQUIRE(Command<Commands::BuriedFacility>::Do(DoCommandFlag::Execute, platform, platform, 0, Axis::X, STAT_CLASS_DFLT, 0, RAILTYPE_RAIL,
				st->index, false, INVALID_TRACK).Succeeded());
		REQUIRE(stop(Along(2), StationID::Invalid(), true));
		CHECK(st->buried_level == 0);
		CHECK(st->buried_road_levels.empty());
	}
	CHECK(st->buried_levels.size() == 1);

	/* A player who joins a network game loads it, and is refused when anything here differs. */
	const DerivedStateDigest running = ComputeDerivedStateDigest();
	st->spread.Clear();
	st->bus_station.Clear();
	st->buried_road_levels.clear();
	AfterLoadStations();
	RebuildBuriedRoadFacilities();
	Station::RecomputeCatchmentForAll();
	CHECK(running.DifferenceSummary(ComputeDerivedStateDigest()) == "none");
}

TEST_CASE_METHOD(BuriedStopFixture, "A road that ends in the side of a stop below the ground does not lead into it", "[underground][road-stop]")
{
	const DiagDirection dir = GENERATE(DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW);
	CAPTURE(dir);
	const DiagDirection along = ChangeDiagDir(dir, DiagDirDiff::Right90);
	const TileIndex stop = TileXY(20, 20), side = TileAddByDiagDir(stop, ReverseDiagDir(dir)), before = TileAddByDiagDir(stop, ReverseDiagDir(along)), behind = TileAddByDiagDir(stop, along);
	Road(side, AxisToRoadBits(DiagDirToAxis(dir)));
	Road(stop, AxisToRoadBits(DiagDirToAxis(along)) | DiagDirToRoadBits(ReverseDiagDir(dir)));
	Stop(stop, along);
	Road(before, AxisToRoadBits(DiagDirToAxis(along)));
	Road(behind, AxisToRoadBits(DiagDirToAxis(along)));
	/* Nobody could turn into the way of the stop: it is driven through straight on. */
	PutBus(side, dir);
	for (uint step = 0; step < 200; step++) {
		IndividualRoadVehicleController(bus, nullptr);
		REQUIRE(bus->tile == side);
		REQUIRE(bus->buried_level == LEVEL);
	}
	/* And who drives through it does not turn out of it. */
	for (uint n = 0; n < 20; n++) {
		PutBus(before, along);
		REQUIRE(NextTile() == stop);
		REQUIRE(NextTile() == behind);
	}
}

TEST_CASE_METHOD(RoadTunnelFixture, "Equal cover gives equal rail excavation costs above and below sea level", "[underground-excavation]")
{
	const auto mode = GENERATE(UndergroundExcavationCostMode::Linear, UndergroundExcavationCostMode::Quadratic);
	AutoRestoreBackup setting(_settings_game.construction.underground_excavation_cost_mode, mode);
	AutoRestoreBackup rail_price(_price[Price::BuildRail], Money{80});
	const TileIndex sea = TileXY(10, 10), hill = TileXY(20, 10);
	for (TileIndex corner : TileArea(hill, 2, 2)) SetTileHeight(corner, 5);

	const auto low = CmdBuriedTrack({}, sea, sea, RAILTYPE_RAIL, TRACK_X, -3, false);
	const auto high = CmdBuriedTrack({}, hill, hill, RAILTYPE_RAIL, TRACK_X, 2, false);
	const auto shallow = CmdBuriedTrack({}, hill, hill, RAILTYPE_RAIL, TRACK_X, 4, false);
	REQUIRE(low.Succeeded());
	REQUIRE(high.Succeeded());
	REQUIRE(shallow.Succeeded());
	CHECK(low.GetCost() == high.GetCost());
	CHECK(low.GetCost() == RailBuildCost(RAILTYPE_RAIL) + TunnelExcavationCost(1) * (mode == UndergroundExcavationCostMode::Linear ? 3 : 9));
	CHECK(shallow.GetCost() == RailBuildCost(RAILTYPE_RAIL) + TunnelExcavationCost(1));
}

TEST_CASE_METHOD(RoadTunnelFixture, "Rail excavation averages the individual depth factors in either direction", "[underground-excavation]")
{
	const auto mode = GENERATE(UndergroundExcavationCostMode::Linear, UndergroundExcavationCostMode::Quadratic);
	AutoRestoreBackup setting(_settings_game.construction.underground_excavation_cost_mode, mode);
	AutoRestoreBackup rail_price(_price[Price::BuildRail], Money{80});
	const TileIndex first = TileXY(10, 10), last = TileXY(13, 10);
	RaiseHill(first, Axis::X);
	for (TileIndex corner : TileArea(TileXY(12, 10), 2, 2)) SetTileHeight(corner, 2);

	/* The four tiles at level -1 have depths 1, 2, 3, 2. */
	const int sum = mode == UndergroundExcavationCostMode::Linear ? 8 : 18;
	const Money expected = RailBuildCost(RAILTYPE_RAIL) * 4 + TunnelExcavationCost(4) * sum / 4;
	const auto forward = CmdBuriedTrack({}, last, first, RAILTYPE_RAIL, TRACK_X, -1, false);
	const auto reverse = CmdBuriedTrack({}, first, last, RAILTYPE_RAIL, TRACK_X, -1, false);
	REQUIRE(forward.Succeeded());
	REQUIRE(reverse.Succeeded());
	CHECK(forward.GetCost() == expected);
	CHECK(reverse.GetCost() == expected);
	const auto built = CmdBuriedTrack(DoCommandFlag::Execute, last, first, RAILTYPE_RAIL, TRACK_X, -1, false);
	REQUIRE(built.Succeeded());
	CHECK(built.GetCost() == forward.GetCost());
	const auto extra = CmdBuriedTrack(DoCommandFlag::Execute, last, last, RAILTYPE_RAIL, TRACK_Y, -1, false);
	REQUIRE(extra.Succeeded());
	CHECK(extra.GetCost() == RailBuildCost(RAILTYPE_RAIL));
}

TEST_CASE_METHOD(RoadTunnelFixture, "Buried road charges for new excavation but not for widening", "[underground-excavation]")
{
	const auto mode = GENERATE(UndergroundExcavationCostMode::Linear, UndergroundExcavationCostMode::Quadratic);
	AutoRestoreBackup setting(_settings_game.construction.underground_excavation_cost_mode, mode);
	AutoRestoreBackup max_length(_settings_game.construction.max_tunnel_length, uint16_t{64});
	const TileIndex first = TileXY(10, 10), last = TileXY(12, 10);
	RaiseHill(first, Axis::X);
	const int sum = mode == UndergroundExcavationCostMode::Linear ? 1 + 2 + 2 : 1 + 4 + 4;
	const auto estimate = CmdBuriedRoad({}, last, first, ROADTYPE_ROAD, ROAD_X.base(), -1, false);
	REQUIRE(estimate.Succeeded());
	CHECK(estimate.GetCost() == RoadBuildCost(ROADTYPE_ROAD) * 3 + _price[Price::BuildTunnel] * sum);
	const auto built = CmdBuriedRoad(DoCommandFlag::Execute, last, first, ROADTYPE_ROAD, ROAD_X.base(), -1, false);
	REQUIRE(built.Succeeded());
	CHECK(built.GetCost() == estimate.GetCost());
	const auto extra = CmdBuriedRoad(DoCommandFlag::Execute, last, last, ROADTYPE_ROAD, ROAD_Y.base(), -1, false);
	REQUIRE(extra.Succeeded());
	CHECK(extra.GetCost() == RoadBuildCost(ROADTYPE_ROAD));
}

TEST_CASE_METHOD(RoadTunnelFixture, "Underground grades use the high end for cover in both directions", "[underground-excavation]")
{
	AutoRestoreBackup setting(_settings_game.construction.underground_excavation_cost_mode, UndergroundExcavationCostMode::Quadratic);
	AutoRestoreBackup terraform(_price[Price::Terraform], Money{70});
	const TileIndex tile = TileXY(10, 10);
	const auto down = CmdUndergroundGrade({}, tile, TileXY(9, 10), -2, -1);
	const auto up = CmdUndergroundGrade(DoCommandFlag::Execute, tile, TileXY(11, 10), -3, 1);
	REQUIRE(down.Succeeded());
	REQUIRE(up.Succeeded());
	CHECK(up.GetCost() == _price[Price::Terraform] + _price[Price::BuildTunnel] * 4);
	CHECK(down.GetCost() == up.GetCost());
	const auto flat = CmdUndergroundGrade(DoCommandFlag::Execute, tile, tile, -3, 0);
	REQUIRE(flat.Succeeded());
	CHECK(flat.GetCost() == _price[Price::Terraform]);
}

TEST_CASE_METHOD(RoadTunnelFixture, "Direct rail excavation excludes the two surface portals", "[underground-excavation]")
{
	AutoRestoreBackup setting(_settings_game.construction.underground_excavation_cost_mode, UndergroundExcavationCostMode::Quadratic);
	AutoRestoreBackup max_length(_settings_game.construction.max_tunnel_length, uint16_t{64});
	const TileIndex first = TileXY(10, 10), last = At(first, Axis::X, LENGTH - 1);
	RaiseHill(first, Axis::X);
	const auto shallow = CmdBuildTunnel(DoCommandFlag::Auto, first, TransportType::Rail, RAILTYPE_RAIL);
	REQUIRE(shallow.Succeeded());
	for (TileIndex corner : TileArea(TileXY(12, 10), 2, 2)) SetTileHeight(corner, 2);
	const auto deep = CmdBuildTunnel(DoCommandFlag::Auto, first, TransportType::Rail, RAILTYPE_RAIL);
	const auto link = CmdUndergroundRail(DoCommandFlag::Auto, first, last, RAILTYPE_RAIL);
	REQUIRE(deep.Succeeded());
	REQUIRE(link.Succeeded());
	CHECK(deep.GetCost() - shallow.GetCost() == TunnelExcavationCost(4) * 3 / 4);
	CHECK(link.GetCost() == deep.GetCost());
}
