/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"

#include "../bridge.h"
#include "../bridge_junction.h"
#include "../bridge_map.h"
#include "../bridge_signal.h"
#include "../command_func.h"
#include "../command_type.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../engine_base.h"
#include "../landscape_cmd.h"
#include "../map_func.h"
#include "../network/network.h"
#include "../newgrf_station.h"
#include "../pathfinder/follow_track.hpp"
#include "../pbs.h"
#include "../rail.h"
#include "../rail_cmd.h"
#include "../rail_map.h"
#include "../road.h"
#include "../settings_type.h"
#include "../signal_func.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../station_func.h"
#include "../table/strings.h"
#include "../town.h"
#include "../train.h"
#include "../tunnelbridge_cmd.h"
#include "../tunnelbridge_map.h"
#include "../vehicle_base.h"
#include "../vehicle_func.h"
#include "../viewport_kdtree.h"
#include "../waypoint_cmd.h"
#include "../waypoint_func.h"

#include "../safeguards.h"

extern bool TrainController(Train *v, Vehicle *nomove, bool reverse);

class BridgeJunctionFixture {
protected:
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<bool> elrails{_settings_game.vehicle.disable_elrails, false};
	AutoRestoreBackup<CompanyID> current{_current_company, OWNER_NONE};
	AutoRestoreBackup<CompanyID> local{_local_company, OWNER_NONE};
	AutoRestoreBackup<Money> build_rail_price{_price[Price::BuildRail], Money{80}};
	AutoRestoreBackup<Money> clear_rail_price{_price[Price::ClearRail], Money{40}};
	AutoRestoreBackup<Money> build_bridge_price{_price[Price::BuildBridge], Money{200}};
	AutoRestoreBackup<Money> clear_bridge_price{_price[Price::ClearBridge], Money{100}};
	AutoRestoreBackup<Money> build_signal_price{_price[Price::BuildSignals], Money{50}};
	AutoRestoreBackup<Money> clear_signal_price{_price[Price::ClearSignals], Money{25}};
	AutoRestoreBackup<uint8_t> max_bridge_height{_settings_game.construction.max_bridge_height, 12};
	AutoRestoreBackup<uint16_t> max_bridge_len{_settings_game.construction.max_bridge_length, 64};
	AutoRestoreBackup<bool> build_on_slopes{_settings_game.construction.build_on_slopes, true};
	AutoRestoreBackup<uint8_t> station_spread{_settings_game.station.station_spread, 12};
	AutoRestoreBackup<uint16_t> bridge_max_len{_bridge[0].max_length, 64};
	AutoRestoreBackup<CalTime::Year> bridge_year{_bridge[0].avail_year, CalTime::Year{0}};
	Company *company = nullptr;
	Town *town = nullptr;

	BridgeJunctionFixture()
	{
		AllocateMap(64, 64);
		ResetVehicleHash();
		ClearBridgeJunctions();
		ClearBridgeSignals();
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		if (!GetRailTypeInfo(RAILTYPE_RAIL)->indirect_compatible_railtypes.Test(RAILTYPE_RAIL)) InitRailTypesIndirectCompatibility();
		if (GetRoadTypeInfo(ROADTYPE_ROAD)->label.Empty()) ResetRoadTypes();
		if (StationClass::GetClassCount() == 0) StationClass::Reset();
		ResetBridges();
		_bridge[0].avail_year = CalTime::MIN_YEAR;
		_bridge[0].max_length = 64;
		_settings_game.construction.max_bridge_height = 12;
		_settings_game.construction.max_bridge_length = 64;
		_settings_game.construction.build_on_slopes = true;
		std::ranges::fill(_bridge[0].pillar_flags, BPPF_ALL_CORNERS);
		company = Company::Create();
		_current_company = _local_company = company->index;
		company->money = Money{100000000};
		company->clear_limit = 100u << 16;
		company->terraform_limit = 100u << 16;
		company->avail_railtypes = {RAILTYPE_RAIL, RAILTYPE_ELECTRIC};
		company->avail_roadtypes = {ROADTYPE_ROAD};
		town = Town::Create(TileXY(32, 32));
		RebuildTownKdtree();
		RebuildStationKdtree();
	}

	~BridgeJunctionFixture()
	{
		UpdateSignalsInBuffer();
		ClearBridgeJunctions();
		ClearBridgeSignals();
		ResetVehicleHash();
		_vehicle_pool.CleanPool();
		ResetVehicleHash();
		_engine_pool.CleanPool();
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		DeallocateMap();
	}

	/** Build a straight flat-ground X-axis rail bridge from (x1, y) to (x2, y). */
	void BuildRailBridgeX(int x1, int x2, int y, RailType rt = RAILTYPE_RAIL)
	{
		const TileIndex start = TileXY(x1, y);
		const TileIndex end = TileXY(x2, y);
		for (TileIndex r : {start, end}) {
			for (TileIndex corner : TileArea(r, 2, 2)) SetTileHeight(corner, 1);
		}
		const CommandCost ret = Command<Commands::BuildBridge>::Do(DoCommandFlag::Execute, end, start, TransportType::Rail, BridgeType{0}, rt, BuildBridgeFlags::None);
		CAPTURE(ret.GetErrorMessage().base());
		REQUIRE(ret.Succeeded());
		REQUIRE(IsRailBridgeHeadTile(start));
		REQUIRE(IsRailBridgeHeadTile(end));
		REQUIRE(GetOtherBridgeEnd(start) == end);
	}

	/** Build a single crossover/junction track piece on a bridge middle tile. */
	CommandCost BuildJunctionTrack(TileIndex tile, Track track, RailType rt = RAILTYPE_RAIL, DoCommandFlags flags = DoCommandFlag::Execute)
	{
		return Command<Commands::BridgeJunctionTrack>::Do(flags, tile, rt, track, false);
	}

	CommandCost RemoveJunctionTrack(TileIndex tile, Track track, RailType rt = RAILTYPE_RAIL, DoCommandFlags flags = DoCommandFlag::Execute)
	{
		return Command<Commands::BridgeJunctionTrack>::Do(flags, tile, rt, track, true);
	}
};

TEST_CASE_METHOD(BridgeJunctionFixture, "Bridge junction splits 1D segments and keeps real ramps valid", "[bridge-junction]")
{
	this->BuildRailBridgeX(10, 20, 12);
	const TileIndex ramp_n = TileXY(10, 12);
	const TileIndex ramp_s = TileXY(20, 12);
	const TileIndex mid = TileXY(15, 12);

	CHECK(GetBridgeRailSegmentEnd(ramp_n, DiagDirection::SW) == ramp_s);
	CHECK(GetBridgeRailSegmentEnd(ramp_s, DiagDirection::NE) == ramp_n);
	CHECK_FALSE(HasBridgeJunction(mid));

	/* Axial track is already part of the bridge. */
	CHECK(this->BuildJunctionTrack(mid, TRACK_X).GetErrorMessage() == STR_ERROR_ALREADY_BUILT);

	/* Adding a diagonal turnout track creates a floating bridge junction. */
	REQUIRE(this->BuildJunctionTrack(mid, TRACK_RIGHT).Succeeded());
	REQUIRE(HasBridgeJunction(mid));
	CHECK(GetBridgeJunctionTrackBits(mid) == (TRACK_BIT_X | TRACK_BIT_RIGHT));
	CHECK(GetBridgeJunctionHeight(mid) == GetBridgeHeight(ramp_n));

	/* Physical bridge endpoints stay intact on real TunnelBridge tiles. */
	CHECK(GetNorthernBridgeEnd(mid) == ramp_n);
	CHECK(GetSouthernBridgeEnd(mid) == ramp_s);
	CHECK(IsRailBridgeHeadTile(GetNorthernBridgeEnd(TileXY(12, 12))));
	CHECK(IsRailBridgeHeadTile(GetSouthernBridgeEnd(TileXY(18, 12))));

	/* Logical 1D segment endpoints split cleanly at the junction. */
	CHECK(GetBridgeRailSegmentEnd(ramp_n, DiagDirection::SW) == mid);
	CHECK(GetBridgeRailSegmentEnd(mid, DiagDirection::NE) == ramp_n);
	CHECK(GetBridgeRailSegmentEnd(mid, DiagDirection::SW) == ramp_s);
	CHECK(GetBridgeRailSegmentEnd(ramp_s, DiagDirection::NE) == mid);

	/* Removing the axial track directly is disallowed. */
	CHECK(this->RemoveJunctionTrack(mid, TRACK_X).GetErrorMessage() == STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);

	/* Removing the last diagonal track auto-merges the bridge back into one segment. */
	REQUIRE(this->RemoveJunctionTrack(mid, TRACK_RIGHT).Succeeded());
	CHECK_FALSE(HasBridgeJunction(mid));
	CHECK(GetBridgeRailSegmentEnd(ramp_n, DiagDirection::SW) == ramp_s);
	CHECK(GetBridgeRailSegmentEnd(ramp_s, DiagDirection::NE) == ramp_n);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Parallel bridge scissors crossover connects in CFollowTrackRail without touching ground rail", "[bridge-junction]")
{
	/* Build two parallel X-axis rail bridges at y=10 and y=11. */
	this->BuildRailBridgeX(10, 20, 10);
	this->BuildRailBridgeX(10, 20, 11);

	const TileIndex rn1 = TileXY(10, 10);
	const TileIndex rs1 = TileXY(20, 10);
	const TileIndex rn2 = TileXY(10, 11);
	const TileIndex rs2 = TileXY(20, 11);

	/* Place a ground track directly underneath one junction to ensure layer separation. */
	REQUIRE(Command<Commands::BuildRail>::Do(DoCommandFlag::Execute, TileXY(14, 10), RAILTYPE_RAIL, TRACK_Y, BuildRailTrackFlags::None).Succeeded());

	/* Scissors crossover across columns 14 and 15. */
	const TileIndex j1n = TileXY(14, 10);
	const TileIndex j1s = TileXY(14, 11);
	const TileIndex j2n = TileXY(15, 10);
	const TileIndex j2s = TileXY(15, 11);
	REQUIRE(this->BuildJunctionTrack(j1n, TRACK_RIGHT).Succeeded());
	REQUIRE(this->BuildJunctionTrack(j1s, TRACK_LEFT).Succeeded());
	REQUIRE(this->BuildJunctionTrack(j2n, TRACK_LOWER).Succeeded());
	REQUIRE(this->BuildJunctionTrack(j2s, TRACK_UPPER).Succeeded());

	CHECK(CanConnectBridgeJunctions(j1n, DiagDirection::SE, j1s));
	CHECK(CanConnectBridgeJunctions(j1s, DiagDirection::NW, j1n));
	CHECK(IsBridgeJunctionConnectionSide(*GetBridgeJunctionConst(j1n), DiagDirection::SE));
	CHECK(IsBridgeJunctionConnectionSide(*GetBridgeJunctionConst(j1s), DiagDirection::NW));
	CHECK_FALSE(IsBridgeJunctionConnectionSide(*GetBridgeJunctionConst(j1n), DiagDirection::NW));

	/* Follow from bridge 1 north ramp SW into j1n. */
	CFollowTrackRail ft(company->index);
	REQUIRE(ft.Follow(rn1, TRACKDIR_X_SW));
	CHECK(ft.is_bridge);
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j1n);
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_X_SW));
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_RIGHT_S));
	/* Must NOT leak ground TRACK_Y under j1n. */
	CHECK_FALSE(HasTrackdir(ft.new_td_bits, TRACKDIR_Y_SE));
	CHECK_FALSE(HasTrackdir(ft.new_td_bits, TRACKDIR_Y_NW));

	/* Cross diagonally from j1n -> j1s -> bridge 2 south ramp! */
	REQUIRE(ft.Follow(j1n, TRACKDIR_RIGHT_S, true));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j1s);
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_LEFT_S));

	REQUIRE(ft.Follow(j1s, TRACKDIR_LEFT_S, true));
	CHECK(ft.is_bridge);
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j2s);

	REQUIRE(ft.Follow(j2s, TRACKDIR_X_SW, true));
	CHECK(ft.is_bridge);
	CHECK_FALSE(ft.is_bridge_junction);
	CHECK(ft.new_tile == rs2);

	/* Reverse crossover: bridge 1 south ramp NE -> j2n (TRACK_LOWER: SW->SE) -> j2s (TRACK_UPPER: NW->NE) -> j1s -> rn2. */
	REQUIRE(ft.Follow(rs1, TRACKDIR_X_NE));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j2n);
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_LOWER_E));

	REQUIRE(ft.Follow(j2n, TRACKDIR_LOWER_E, true));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j2s);
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_UPPER_E));

	REQUIRE(ft.Follow(j2s, TRACKDIR_UPPER_E, true));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j1s);

	/* Forward on second diagonal: j1s SW -> j2s (TRACK_UPPER: NE->NW) -> j2n (TRACK_LOWER: SE->SW) -> rs1. */
	REQUIRE(ft.Follow(j1s, TRACKDIR_X_SW, true));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j2s);
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_UPPER_W));

	REQUIRE(ft.Follow(j2s, TRACKDIR_UPPER_W, true));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j2n);
	CHECK(HasTrackdir(ft.new_td_bits, TRACKDIR_LOWER_W));

	REQUIRE(ft.Follow(j2n, TRACKDIR_LOWER_W, true));
	CHECK(ft.is_bridge);
	CHECK_FALSE(ft.is_bridge_junction);
	CHECK(ft.new_tile == rs1);

	/* Continuing straight on j1n reaches j2n then rs1. */
	REQUIRE(ft.Follow(j1n, TRACKDIR_X_SW, true));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j2n);
	REQUIRE(ft.Follow(j2n, TRACKDIR_X_SW, true));
	CHECK(ft.new_tile == rs1);
	CHECK_FALSE(ft.is_bridge_junction);

	/* Bridge 2 north ramp sees j1s. */
	REQUIRE(ft.Follow(rn2, TRACKDIR_X_SW));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == j1s);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Auto-merge is rejected while a junction or adjacent segment is reserved", "[bridge-junction]")
{
	this->BuildRailBridgeX(10, 20, 14);
	const TileIndex ramp_n = TileXY(10, 14);
	const TileIndex ramp_s = TileXY(20, 14);
	const TileIndex mid = TileXY(15, 14);

	REQUIRE(this->BuildJunctionTrack(mid, TRACK_RIGHT).Succeeded());

	/* Junction reservation blocks removing the last diagonal track. */
	REQUIRE(TryReserveBridgeJunctionTrack(mid, TRACK_X));
	CHECK(this->RemoveJunctionTrack(mid, TRACK_RIGHT).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
	CHECK(HasBridgeJunction(mid));
	UnreserveBridgeJunctionTrack(mid, TRACK_X);

	/* Adjacent ramp across-bridge reservation also blocks auto-merge. */
	REQUIRE(TryReserveRailBridgeHead(ramp_n, TRACK_X));
	CHECK(this->RemoveJunctionTrack(mid, TRACK_RIGHT).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
	CHECK(HasBridgeJunction(mid));
	UnreserveRailBridgeHeadTrack(ramp_n, TRACK_X);

	/* Once clear, removing the last diagonal track merges both segments cleanly. */
	REQUIRE(this->RemoveJunctionTrack(mid, TRACK_RIGHT).Succeeded());
	CHECK_FALSE(HasBridgeJunction(mid));
	CHECK(GetBridgeRailSegmentEnd(ramp_n, DiagDirection::SW) == ramp_s);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Junctions and bridge platforms coexist on the same bridge while staying mutually exclusive per tile", "[bridge-junction]")
{
	this->BuildRailBridgeX(10, 20, 16);
	const TileIndex ramp_n = TileXY(10, 16);
	const TileIndex ramp_s = TileXY(20, 16);
	const TileIndex plat_start = TileXY(14, 16);
	const TileIndex plat_end = TileXY(15, 16);
	const TileIndex throat = TileXY(17, 16);

	/* Build a 2-tile platform on the bridge at x=14..15. */
	const CommandCost plat = Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, plat_start, uint8_t{2}, false, NEW_STATION, true, STAT_CLASS_DFLT, uint16_t{0}, uint8_t{1});
	CAPTURE(plat.GetErrorMessage().base());
	REQUIRE(plat.Succeeded());

	/* Junction on platform tiles themselves is rejected. */
	CHECK(this->BuildJunctionTrack(plat_start, TRACK_RIGHT).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
	CHECK(this->BuildJunctionTrack(plat_end, TRACK_RIGHT).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);

	/* Junction on a non-platform tile of the SAME bridge succeeds (station throat crossover). */
	REQUIRE(this->BuildJunctionTrack(throat, TRACK_RIGHT).Succeeded());
	CHECK(HasBridgeJunction(throat));

	/* Building another platform overlapping the junction tile is rejected. */
	CHECK(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, TileXY(16, 16), uint8_t{2}, false, NEW_STATION, true, STAT_CLASS_DFLT, uint16_t{0}, uint8_t{1}).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);

	/* CFollowTrackRail traverses ramp -> throat junction -> far ramp cleanly on the shared bridge. */
	CFollowTrackRail ft(this->company->index, RailTypes{RAILTYPE_RAIL});
	REQUIRE(ft.Follow(ramp_n, TRACKDIR_X_SW));
	CHECK(ft.is_bridge_junction);
	CHECK(ft.new_tile == throat);
	REQUIRE(ft.Follow(throat, TRACKDIR_X_SW, true));
	CHECK_FALSE(ft.is_bridge_junction);
	CHECK(ft.new_tile == ramp_s);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Demolishing a bridge removes its junctions only when clear", "[bridge-junction]")
{
	this->BuildRailBridgeX(10, 18, 18);
	const TileIndex ramp_n = TileXY(10, 18);
	const TileIndex mid = TileXY(14, 18);
	REQUIRE(this->BuildJunctionTrack(mid, TRACK_RIGHT).Succeeded());

	/* Reserved junction prevents demolition. */
	REQUIRE(TryReserveBridgeJunctionTrack(mid, TRACK_RIGHT));
	CHECK(Command<Commands::LandscapeClear>::Do(DoCommandFlag::Execute, ramp_n).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
	CHECK(HasBridgeJunction(mid));

	/* Unreserving allows demolition and cleans up the junction entry. */
	UnreserveBridgeJunctionTrack(mid, TRACK_RIGHT);
	REQUIRE(Command<Commands::LandscapeClear>::Do(DoCommandFlag::Execute, ramp_n).Succeeded());
	CHECK_FALSE(HasBridgeJunction(mid));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "BRJN load validation accepts valid records and rejects corrupt entries", "[bridge-junction]")
{
	this->BuildRailBridgeX(10, 20, 20);
	const TileIndex ramp_n = TileXY(10, 20);
	const TileIndex mid = TileXY(15, 20);
	REQUIRE(this->BuildJunctionTrack(mid, TRACK_RIGHT).Succeeded());
	REQUIRE(TryReserveBridgeJunctionTrack(mid, TRACK_RIGHT));
	const BridgeJunction saved = *GetBridgeJunctionConst(mid);
	CHECK(HasAnyBridgeJunctions());

	/* Simulate reload: wipe in-memory side-table and restore from saved struct. */
	ClearBridgeJunctions();
	CHECK_FALSE(HasAnyBridgeJunctions());
	CHECK(InsertLoadedBridgeJunction(saved) == nullptr);
	CHECK(HasBridgeJunction(mid));
	CHECK(GetBridgeJunctionTrackBits(mid) == saved.tracks);
	CHECK(GetBridgeJunctionReservedTrackBits(mid) == saved.reserved);
	CHECK(GetBridgeJunctionHeight(mid) == saved.height);

	/* Duplicate tile is rejected. */
	CHECK(InsertLoadedBridgeJunction(saved) != nullptr);

	/* Corrupt cases are all rejected cleanly without mutating the map. */
	ClearBridgeJunctions();
	{
		BridgeJunction bad = saved;
		bad.tile = TileXY(5, 5); // not above any bridge
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	{
		BridgeJunction bad = saved;
		bad.axis = Axis::Y; // wrong axis
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	{
		BridgeJunction bad = saved;
		bad.height = static_cast<uint8_t>(GetBridgeHeight(ramp_n) + 1); // wrong height
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	{
		BridgeJunction bad = saved;
		bad.tracks = TRACK_BIT_RIGHT; // missing axial TRACK_X
		bad.reserved = TRACK_BIT_NONE;
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	{
		BridgeJunction bad = saved;
		bad.reserved = TRACK_BIT_LEFT; // reserved bit not present in tracks
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	{
		BridgeJunction bad = saved;
		bad.tracks = TRACK_BIT_X | TRACK_BIT_RIGHT;
		bad.reserved = TRACK_BIT_X | TRACK_BIT_RIGHT; // overlapping reservations
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	{
		/* Ground rail tile underneath is fine, but a non-rail bridge tile must be rejected. */
		const TileIndex r1 = TileXY(10, 24);
		const TileIndex r2 = TileXY(20, 24);
		for (TileIndex r : {r1, r2}) {
			for (TileIndex corner : TileArea(r, 2, 2)) SetTileHeight(corner, 1);
		}
		REQUIRE(Command<Commands::BuildBridge>::Do(DoCommandFlag::Execute, r2, r1, TransportType::Road, BridgeType{0}, ROADTYPE_ROAD, BuildBridgeFlags::None).Succeeded());
		BridgeJunction bad = saved;
		bad.tile = TileXY(15, 24);
		CHECK(InsertLoadedBridgeJunction(bad) != nullptr);
	}
	CHECK_FALSE(HasAnyBridgeJunctions());
}

TEST_CASE_METHOD(BridgeJunctionFixture, "PBS FollowTrainReservation and MaskReservedTracks through a parallel bridge crossover", "[bridge-junction]")
{
	/* Build two parallel X-axis rail bridges at y=10 and y=11, with ground approach and exit. */
	this->BuildRailBridgeX(10, 20, 10);
	this->BuildRailBridgeX(10, 20, 11);
	const TileIndex rn1 = TileXY(10, 10);
	const TileIndex rs1 = TileXY(20, 10);
	const TileIndex rn2 = TileXY(10, 11);
	const TileIndex rs2 = TileXY(20, 11);
	const TileIndex j1n = TileXY(14, 10);
	const TileIndex j1s = TileXY(14, 11);
	const TileIndex approach = TileXY(9, 10);
	const TileIndex exit_b2 = TileXY(21, 11);
	const TileIndex dest_b2 = TileXY(22, 11);
	for (TileIndex t : {approach, exit_b2, dest_b2}) {
		for (TileIndex corner : TileArea(t, 2, 2)) SetTileHeight(corner, 1);
		REQUIRE(Command<Commands::BuildRail>::Do(DoCommandFlag::Execute, t, RAILTYPE_RAIL, TRACK_X, BuildRailTrackFlags::None).Succeeded());
	}
	REQUIRE(this->BuildJunctionTrack(j1n, TRACK_RIGHT).Succeeded());
	REQUIRE(this->BuildJunctionTrack(j1s, TRACK_LEFT).Succeeded());

	/* Reserve the exact crossover route: approach -> rn1 -> j1n -> j1s -> rs2 -> exit_b2 -> dest_b2. */
	REQUIRE(TryReserveRailTrack(approach, TRACK_X));
	REQUIRE(TryReserveRailTrack(rn1, TRACK_X));
	REQUIRE(TryReserveBridgeJunctionTrack(j1n, TRACK_RIGHT));
	REQUIRE(TryReserveBridgeJunctionTrack(j1s, TRACK_LEFT));
	REQUIRE(TryReserveRailTrack(rs2, TRACK_X));
	REQUIRE(TryReserveRailTrack(exit_b2, TRACK_X));
	REQUIRE(TryReserveRailTrack(dest_b2, TRACK_X));

	/* Confirm FollowTrainReservation and TrainReservationPassesThroughTile walk through BOTH floating bridge junctions onto bridge 2 exit! */
	RailTypeInfo *rail_info = const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL));
	AutoRestoreBackup<RailTypes> rail_indirect{rail_info->indirect_compatible_railtypes, rail_info->compatible_railtypes};
	Train *v = Train::Create();
	v->SetFrontEngine();
	v->SetEngine();
	v->owner = company->index;
	v->tile = approach;
	v->track = TRACK_BIT_X;
	v->direction = DiagDirToDir(DiagDirection::SW);
	v->railtypes = company->avail_railtypes;
	v->compatible_railtypes = company->avail_railtypes;
	const PBSTileInfo end = FollowTrainReservation(v, nullptr, {FollowTrainReservationFlag::IgnoreLookahead, FollowTrainReservationFlag::OkayUnused});
	CAPTURE(TileX(end.tile), TileY(end.tile), to_underlying(end.trackdir));
	CHECK(end.tile == dest_b2);
	CHECK(end.trackdir == TRACKDIR_X_SW);
	CHECK(TrainReservationPassesThroughTile(v, dest_b2, TRACK_X));

	/* Confirm the unused bridge 1 south ramp & bridge 2 north ramp remain unreserved. */
	CHECK_FALSE(HasAcrossBridgeReservation(rs1));
	CHECK_FALSE(HasAcrossBridgeReservation(rn2));

	/* Partial-bridge reservation darkening: ONLY the reserved logical sub-segments report reserved! */
	CHECK(IsBridgeRailMiddleTileReserved(TileXY(12, 10), rn1, rs1));
	CHECK_FALSE(IsBridgeRailMiddleTileReserved(TileXY(17, 10), rn1, rs1));
	CHECK_FALSE(IsBridgeRailMiddleTileReserved(TileXY(12, 11), rn2, rs2));
	CHECK(IsBridgeRailMiddleTileReserved(TileXY(17, 11), rn2, rs2));

	/* MaskReservedTracks must block conflicting TRACK_X on j1n while j1n holds TRACK_RIGHT. */
	CFollowTrackFreeRail free_ft(company->index, company->avail_railtypes);
	REQUIRE(free_ft.Follow(rn1, TRACKDIR_X_SW));
	CHECK(free_ft.is_bridge_junction);
	CHECK_FALSE(free_ft.MaskReservedTracks());
}

TEST_CASE_METHOD(BridgeJunctionFixture, "TrainController steers a train across a parallel bridge crossover all the way to exit ramp", "[bridge-junction]")
{
	/* Two parallel X-axis rail bridges at y=10 and y=11, plus ground exit rail beyond rs2. */
	this->BuildRailBridgeX(10, 20, 10);
	this->BuildRailBridgeX(10, 20, 11);
	const TileIndex rn1 = TileXY(10, 10);
	const TileIndex rn2 = TileXY(10, 11);
	const TileIndex rs2 = TileXY(20, 11);
	const TileIndex exit_b2 = TileXY(21, 11);
	const TileIndex exit_b2_next = TileXY(22, 11);
	for (TileIndex t : {exit_b2, exit_b2_next}) {
		for (TileIndex corner : TileArea(t, 2, 2)) SetTileHeight(corner, 1);
		REQUIRE(Command<Commands::BuildRail>::Do(DoCommandFlag::Execute, t, RAILTYPE_RAIL, TRACK_X, BuildRailTrackFlags::None).Succeeded());
	}
	RailTypeInfo *rail_info = const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL));
	AutoRestoreBackup<RailTypes> rail_indirect{rail_info->indirect_compatible_railtypes, rail_info->compatible_railtypes};

	const TileIndex j1n = TileXY(14, 10);
	const TileIndex j1s = TileXY(14, 11);
	REQUIRE(this->BuildJunctionTrack(j1n, TRACK_RIGHT).Succeeded());
	/* Before bridge 2 has a matching junction, dead-end TRACK_RIGHT must NEVER be chosen. */
	CHECK(ChooseBridgeJunctionTrackdir(nullptr, j1n, DiagDirection::SW) == TRACKDIR_X_SW);

	REQUIRE(this->BuildJunctionTrack(j1s, TRACK_LEFT).Succeeded());

	/* Pre-reserve the full crossover route: rn1 -> j1n -> j1s -> rs2. */
	REQUIRE(TryReserveRailTrack(rn1, TRACK_X));
	REQUIRE(TryReserveBridgeJunctionTrack(j1n, TRACK_RIGHT));
	REQUIRE(TryReserveBridgeJunctionTrack(j1s, TRACK_LEFT));
	REQUIRE(TryReserveRailTrack(rs2, TRACK_X));

	/* Create a minimal single-engine train entering j1n from NE (at x=14*16, y=10*16+8). */
	Train *v = Train::Create();
	v->SetFrontEngine();
	v->SetEngine();
	v->owner = company->index;
	v->tile = rn1;
	v->track = TRACK_BIT_WORMHOLE;
	v->direction = DiagDirToDir(DiagDirection::SW);
	v->x_pos = static_cast<int32_t>(TileX(j1n) * TILE_SIZE);
	v->y_pos = static_cast<int32_t>(TileY(j1n) * TILE_SIZE + TILE_SIZE / 2);
	v->z_pos = GetBridgePixelHeight(rn1);
	v->railtypes = company->avail_railtypes;
	v->compatible_railtypes = company->avail_railtypes;
	v->gcache.cached_veh_length = VEHICLE_LENGTH;
	v->gcache.cached_total_length = VEHICLE_LENGTH;
	v->UpdatePosition();

	bool reached_bridge_2_mid = false;
	bool exited_bridge_2_ramp = false;
	for (int step = 0; step < 260; ++step) {
		TrainController(v, nullptr, false);
		const TileIndex cur = TileVirtXY(v->x_pos, v->y_pos);
		if (cur == TileXY(15, 11)) {
			reached_bridge_2_mid = true;
			/* Must have snapped back to axial SW direction on leaving j1s! */
			CHECK(v->direction == DiagDirToDir(DiagDirection::SW));
			CHECK(v->tile == rn2);
			CHECK(v->z_pos == GetBridgePixelHeight(rn2));
			CHECK(v->track == TRACK_BIT_WORMHOLE);
			/* Entry ramp rn1 on bridge 1 MUST already be released after tail left j1n! */
			CHECK_FALSE(HasAcrossBridgeReservation(rn1));
		}
		if (cur == TileXY(18, 11)) {
			/* Must stay strictly centered on bridge 2 (never drift off into the sky!). */
			CHECK(v->y_pos == static_cast<int32_t>(11 * TILE_SIZE + TILE_SIZE / 2));
		}
		if (v->tile == exit_b2 && v->track == TRACK_BIT_X) {
			exited_bridge_2_ramp = true;
			break;
		}
	}
	CAPTURE(v->x_pos, v->y_pos, v->z_pos, TileX(v->tile), TileY(v->tile), to_underlying(v->direction), to_underlying(v->track));
	CHECK(reached_bridge_2_mid);
	CHECK(exited_bridge_2_ramp);
	/* ALL bridge ramp & junction reservations along the crossover must be completely released! */
	CHECK_FALSE(HasAcrossBridgeReservation(rn1));
	CHECK_FALSE(HasAcrossBridgeReservation(rs2));
	CHECK(GetBridgeJunctionReservedTrackBits(j1n) == TRACK_BIT_NONE);
	CHECK(GetBridgeJunctionReservedTrackBits(j1s) == TRACK_BIT_NONE);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Bridge junction catenary layout draws diagonal wires and avoids inner crossover pylons", "[bridge-junction]")
{
	/* Build 3 parallel X-axis electrified rail bridges at y=10, y=11, y=12. */
	this->BuildRailBridgeX(10, 20, 10, RAILTYPE_ELECTRIC);
	this->BuildRailBridgeX(10, 20, 11, RAILTYPE_ELECTRIC);
	this->BuildRailBridgeX(10, 20, 12, RAILTYPE_ELECTRIC);
	const TileIndex jn = TileXY(14, 10);
	const TileIndex jm = TileXY(14, 11);
	const TileIndex js = TileXY(14, 12);
	REQUIRE(this->BuildJunctionTrack(jn, TRACK_RIGHT, RAILTYPE_ELECTRIC).Succeeded());
	REQUIRE(this->BuildJunctionTrack(jm, TRACK_LEFT, RAILTYPE_ELECTRIC).Succeeded());

	/* 2-bridge inner seam: jn connects SE to jm; jm connects NW to jn. */
	{
		const auto *j_north = GetBridgeJunctionConst(jn);
		REQUIRE(j_north != nullptr);
		const auto layout_even = ComputeBridgeJunctionCatenaryLayout(*j_north, 3, 9, false);
		CHECK(layout_even.diagonal_wires == TRACK_BIT_RIGHT);
		CHECK(layout_even.draw_north_pylon);
		CHECK(layout_even.north_pylon_dir == Direction::NW);
		CHECK_FALSE(layout_even.draw_south_pylon);

		/* With tlg_flip=true, preferred side would be SE (connected inner seam), so it must flip to NW. */
		const auto layout_flipped = ComputeBridgeJunctionCatenaryLayout(*j_north, 9, 9, true);
		CHECK(layout_flipped.diagonal_wires == TRACK_BIT_RIGHT);
		CHECK(layout_flipped.draw_north_pylon);
		CHECK(layout_flipped.north_pylon_dir == Direction::NW);
		CHECK(layout_flipped.draw_south_pylon);
		CHECK(layout_flipped.south_pylon_dir == Direction::NW);

		const auto *j_mid = GetBridgeJunctionConst(jm);
		REQUIRE(j_mid != nullptr);
		const auto layout_south = ComputeBridgeJunctionCatenaryLayout(*j_mid, 1, 9, false);
		CHECK(layout_south.diagonal_wires == TRACK_BIT_LEFT);
		CHECK(layout_south.draw_north_pylon);
		CHECK(layout_south.north_pylon_dir == Direction::SE);
		CHECK_FALSE(layout_south.draw_south_pylon);

		/* Even middle tile keeps the periodic pylon suppressed. */
		const auto layout_skip = ComputeBridgeJunctionCatenaryLayout(*j_mid, 2, 9, false);
		CHECK(layout_skip.diagonal_wires == TRACK_BIT_LEFT);
		CHECK_FALSE(layout_skip.draw_north_pylon);
		CHECK_FALSE(layout_skip.draw_south_pylon);
	}

	/* Connect the 3rd parallel bridge so jm is connected on BOTH NW and SE: suppress both pylons. */
	REQUIRE(this->BuildJunctionTrack(jm, TRACK_RIGHT, RAILTYPE_ELECTRIC).Succeeded());
	REQUIRE(this->BuildJunctionTrack(js, TRACK_LEFT, RAILTYPE_ELECTRIC).Succeeded());
	{
		const auto *j_center = GetBridgeJunctionConst(jm);
		REQUIRE(j_center != nullptr);
		const auto layout = ComputeBridgeJunctionCatenaryLayout(*j_center, 9, 9, false);
		CHECK(layout.diagonal_wires == (TRACK_BIT_LEFT | TRACK_BIT_RIGHT));
		CHECK_FALSE(layout.draw_north_pylon);
		CHECK_FALSE(layout.draw_south_pylon);
	}

	/* Build 2 parallel Y-axis electrified rail bridges at x=30, x=31 and verify NE/SW flipping. */
	for (int x : {30, 31}) {
		const TileIndex r1 = TileXY(x, 10);
		const TileIndex r2 = TileXY(x, 20);
		for (TileIndex r : {r1, r2}) {
			for (TileIndex corner : TileArea(r, 2, 2)) SetTileHeight(corner, 1);
		}
		REQUIRE(Command<Commands::BuildBridge>::Do(DoCommandFlag::Execute, r2, r1, TransportType::Rail, BridgeType{0}, RAILTYPE_ELECTRIC, BuildBridgeFlags::None).Succeeded());
	}
	const TileIndex yw = TileXY(30, 14);
	const TileIndex ye = TileXY(31, 14);
	REQUIRE(this->BuildJunctionTrack(yw, TRACK_LOWER, RAILTYPE_ELECTRIC).Succeeded());
	REQUIRE(this->BuildJunctionTrack(ye, TRACK_UPPER, RAILTYPE_ELECTRIC).Succeeded());
	{
		const auto *j_east = GetBridgeJunctionConst(ye);
		REQUIRE(j_east != nullptr);
		const auto layout = ComputeBridgeJunctionCatenaryLayout(*j_east, 1, 5, false);
		CHECK(layout.diagonal_wires == TRACK_BIT_UPPER);
		CHECK(layout.draw_north_pylon);
		CHECK(layout.north_pylon_dir == Direction::SW);
		CHECK_FALSE(layout.draw_south_pylon);
	}
}

TEST_CASE_METHOD(BridgeJunctionFixture, "TryClearDetachedRailBridgeReservation preserves valid split-bridge crossover reservations", "[bridge-junction]")
{
	/* Two parallel X-axis bridges at y=10 and y=11, connected via crossover at x=14. */
	const TileIndex rn1 = TileXY(10, 10);
	const TileIndex rs1 = TileXY(20, 10);
	const TileIndex rn2 = TileXY(10, 11);
	const TileIndex rs2 = TileXY(20, 11);
	this->BuildRailBridgeX(10, 20, 10);
	this->BuildRailBridgeX(10, 20, 11);
	const TileIndex j1n = TileXY(14, 10);
	const TileIndex j1s = TileXY(14, 11);
	REQUIRE(this->BuildJunctionTrack(j1n, TRACK_RIGHT).Succeeded());
	REQUIRE(this->BuildJunctionTrack(j1s, TRACK_LEFT).Succeeded());

	/* Reserve a crossover path: rn1 -> j1n -> j1s -> rs2.
	 * Notice rn1 is reserved while rs1 is NOT, and rs2 is reserved while rn2 is NOT! */
	REQUIRE(TryReserveRailTrack(rn1, TRACK_X));
	REQUIRE(TryReserveBridgeJunctionTrack(j1n, TRACK_RIGHT));
	REQUIRE(TryReserveBridgeJunctionTrack(j1s, TRACK_LEFT));
	REQUIRE(TryReserveRailTrack(rs2, TRACK_X));

	REQUIRE(HasAcrossBridgeReservation(rn1));
	REQUIRE_FALSE(HasAcrossBridgeReservation(rs1));
	REQUIRE_FALSE(HasAcrossBridgeReservation(rn2));
	REQUIRE(HasAcrossBridgeReservation(rs2));

	/* Must NOT treat lone reserved ramps on a split bridge as detached/corrupt reservations! */
	CHECK_FALSE(TryClearDetachedRailBridgeReservation(rn1));
	CHECK_FALSE(TryClearDetachedRailBridgeReservation(rs2));
	CHECK(HasAcrossBridgeReservation(rn1));
	CHECK(HasAcrossBridgeReservation(rs2));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Bridge deck signals accept only PBS, flip at zero cost, never touch ramps, and split 1D segments", "[bridge-signal][bridge-junction]")
{
	this->BuildRailBridgeX(10, 22, 10);
	const TileIndex ramp_n = TileXY(10, 10);
	const TileIndex ramp_s = TileXY(22, 10);
	const TileIndex sig_tile = TileXY(15, 10);
	const TileIndex junc_tile = TileXY(18, 10);
	const TileIndex plat_tile = TileXY(12, 10);

	/* Never touch bridge ramps. */
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, ramp_n, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Failed());
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, ramp_s, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Failed());

	/* Reject all non-PBS signal types. */
	for (SignalType bad : {SignalType::Block, SignalType::Entry, SignalType::Exit, SignalType::Combo}) {
		CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, bad, SignalVariant::Electric, uint8_t{0}, false, false).GetErrorMessage() == STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
	}
	CHECK_FALSE(HasBridgeSignal(sig_tile));

	/* Build two-way PBS signal and verify infrastructure count + 1D segment split. */
	const uint32_t sig_before = this->company->infrastructure.signal;
	const CommandCost build_ret = Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false);
	REQUIRE(build_ret.Succeeded());
	CHECK(build_ret.GetCost() == Money{50});
	CHECK(this->company->infrastructure.signal == sig_before + 1);
	REQUIRE(HasBridgeSignal(sig_tile));
	CHECK(GetBridgeRailSegmentEnd(ramp_n, DiagDirection::SW) == sig_tile);
	CHECK(GetBridgeRailSegmentEnd(sig_tile, DiagDirection::SW) == ramp_s);
	CHECK(HasBridgeSignalOnTrackdir(sig_tile, TRACKDIR_X_SW));
	CHECK(HasBridgeSignalOnTrackdir(sig_tile, TRACKDIR_X_NE));

	/* Clicking existing signal cycles direction at zero cost: both -> SW -> NE -> both. */
	const CommandCost flip1 = Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false);
	REQUIRE(flip1.Succeeded());
	CHECK(flip1.GetCost() == Money{0});
	CHECK(HasBridgeSignalOnTrackdir(sig_tile, TRACKDIR_X_SW));
	CHECK_FALSE(HasBridgeSignalOnTrackdir(sig_tile, TRACKDIR_X_NE));

	const CommandCost flip2 = Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false);
	REQUIRE(flip2.Succeeded());
	CHECK(flip2.GetCost() == Money{0});
	CHECK_FALSE(HasBridgeSignalOnTrackdir(sig_tile, TRACKDIR_X_SW));
	CHECK(HasBridgeSignalOnTrackdir(sig_tile, TRACKDIR_X_NE));

	/* Convert to one-way PBS and verify blocking opposite direction + 2-state flip. */
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, true).Succeeded());
	CHECK(HasBridgeOnewaySignalBlockingTrackdir(sig_tile, TRACKDIR_X_SW));
	CHECK_FALSE(HasBridgeOnewaySignalBlockingTrackdir(sig_tile, TRACKDIR_X_NE));
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	CHECK(HasBridgeOnewaySignalBlockingTrackdir(sig_tile, TRACKDIR_X_NE));
	CHECK_FALSE(HasBridgeOnewaySignalBlockingTrackdir(sig_tile, TRACKDIR_X_SW));

	/* Mutual exclusion per tile with junction & platform, coexistence on other tiles of same bridge. */
	CHECK(this->BuildJunctionTrack(sig_tile, TRACK_RIGHT).GetErrorMessage() == STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
	REQUIRE(this->BuildJunctionTrack(junc_tile, TRACK_RIGHT).Succeeded());
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, junc_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);
	CHECK(GetBridgeRailSegmentEnd(sig_tile, DiagDirection::SW) == junc_tile);

	REQUIRE(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, plat_tile, uint8_t{2}, false, NEW_STATION, true, STAT_CLASS_DFLT, uint16_t{0}, uint8_t{1}).Succeeded());
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, plat_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);

	/* Soft mutual exclusion with JGRPP simulated signals on bridge ramp. */
	CHECK(Command<Commands::BuildSignal>::Do(DoCommandFlag::Execute, ramp_n, TRACK_X, SignalType::Path, SignalVariant::Electric, uint8_t{0}, uint8_t{2}, BuildSignalFlags::None, SignalCycleGroups{}, uint8_t{0}, uint8_t{0}).Failed());

	/* Reserved bridge signal blocks removal and bridge demolition; once cleared, removal restores infra count. */
	SetBridgeSignalSegmentReserved(sig_tile, DiagDirection::SW, true);
	CHECK(IsBridgeRailMiddleTileReserved(TileXY(16, 10), ramp_n, ramp_s));
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, true, false).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
	CHECK(EnsureBridgeSignalsFreeForDemolish(ramp_n, ramp_s).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
	SetBridgeSignalSegmentReserved(sig_tile, DiagDirection::SW, false);

	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_tile, SignalType::Path, SignalVariant::Electric, uint8_t{0}, true, false).Succeeded());
	CHECK_FALSE(HasBridgeSignal(sig_tile));
	CHECK(this->company->infrastructure.signal == sig_before);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Multi-tile BridgeSignalDrag and BridgeJunctionTrackDrag verify and execute atomically", "[bridge-signal][bridge-junction]")
{
	/* Build 3 parallel X-axis bridges at y=10, 11, 12. */
	this->BuildRailBridgeX(10, 24, 10);
	this->BuildRailBridgeX(10, 24, 11);
	this->BuildRailBridgeX(10, 24, 12);

	/* Diagonal drag across all 3 parallel bridges in one command: (14,10) -> (16,12) with TRACK_RIGHT/LEFT alternation. */
	const CommandCost track_drag = Command<Commands::BridgeJunctionTrackDrag>::Do(DoCommandFlag::Execute, TileXY(14, 10), TileXY(16, 12), RAILTYPE_RAIL, TRACK_RIGHT, false);
	CAPTURE(track_drag.GetErrorMessage().base());
	REQUIRE(track_drag.Succeeded());
	CHECK(HasBridgeJunction(TileXY(14, 10)));
	CHECK(HasBridgeJunction(TileXY(15, 10)));
	CHECK(HasBridgeJunction(TileXY(15, 11)));
	CHECK(HasBridgeJunction(TileXY(16, 11)));
	CHECK(HasBridgeJunction(TileXY(16, 12)));

	/* Drag-fill one-way PBS signals along bridge 1 from x=12 to x=22 every 2 tiles; skips junction at x=14! */
	const CommandCost sig_drag = Command<Commands::BridgeSignalDrag>::Do(DoCommandFlag::Execute, TileXY(12, 10), TileXY(22, 10), SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, uint8_t{2}, false, false);
	CAPTURE(sig_drag.GetErrorMessage().base());
	REQUIRE(sig_drag.Succeeded());
	CHECK(HasBridgeSignal(TileXY(12, 10)));
	CHECK_FALSE(HasBridgeSignal(TileXY(14, 10))); // skipped junction tile
	CHECK(HasBridgeSignal(TileXY(16, 10)));
	CHECK(HasBridgeSignal(TileXY(18, 10)));
	CHECK(HasBridgeSignal(TileXY(20, 10)));
	CHECK(HasBridgeSignal(TileXY(22, 10)));
	CHECK(HasBridgeSignalOnTrackdir(TileXY(16, 10), TRACKDIR_X_SW));
	CHECK_FALSE(HasBridgeSignalOnTrackdir(TileXY(16, 10), TRACKDIR_X_NE));

	/* Drag-remove signals along bridge 1. */
	REQUIRE(Command<Commands::BridgeSignalDrag>::Do(DoCommandFlag::Execute, TileXY(12, 10), TileXY(22, 10), SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, true, uint8_t{1}, false, false).Succeeded());
	CHECK_FALSE(BridgeHasSignals(TileXY(10, 10), TileXY(24, 10)));

	/* Drag-remove diagonal crossover across all 3 bridges. */
	REQUIRE(Command<Commands::BridgeJunctionTrackDrag>::Do(DoCommandFlag::Execute, TileXY(14, 10), TileXY(16, 12), RAILTYPE_RAIL, TRACK_RIGHT, true).Succeeded());
	CHECK_FALSE(HasBridgeJunction(TileXY(14, 10)));
	CHECK_FALSE(HasBridgeJunction(TileXY(16, 12)));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "BRSG load validation accepts valid records and rejects corrupt entries", "[bridge-signal][bridge-junction]")
{
	this->BuildRailBridgeX(10, 20, 14);
	const TileIndex mid = TileXY(15, 14);
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, mid, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	const BridgeSignal saved = *GetBridgeSignalConst(mid);
	ClearBridgeSignals();

	/* Valid record loads cleanly. */
	CHECK(InsertLoadedBridgeSignal(saved) == nullptr);
	REQUIRE(HasBridgeSignal(mid));
	CHECK(GetBridgeSignalConst(mid)->present == saved.present);

	/* Duplicate tile rejected. */
	CHECK(InsertLoadedBridgeSignal(saved) != nullptr);
	ClearBridgeSignals();

	/* Corrupt records rejected. */
	BridgeSignal bad = saved;
	bad.type = SignalType::Block;
	CHECK(InsertLoadedBridgeSignal(bad) != nullptr);

	bad = saved;
	bad.height = saved.height + 1;
	CHECK(InsertLoadedBridgeSignal(bad) != nullptr);

	bad = saved;
	bad.type = SignalType::PathOneWay;
	bad.present = SignalOnTrack(TRACK_X); // one-way cannot be present in both directions
	CHECK(InsertLoadedBridgeSignal(bad) != nullptr);

	bad = saved;
	bad.tile = TileXY(10, 14); // ramp tile, not bridge middle
	CHECK(InsertLoadedBridgeSignal(bad) != nullptr);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Physical bridge deck PBS signal enforces multi-train spacing, red-light stop, and sub-segment release", "[bridge-signal][bridge-junction]")
{
	/* Build an X-axis rail bridge from x=10 to x=22 at y=10 with approach & exit rails. */
	this->BuildRailBridgeX(10, 22, 10);
	const TileIndex rn = TileXY(10, 10);
	const TileIndex rs = TileXY(22, 10);
	const TileIndex approach = TileXY(9, 10);
	const TileIndex exit_tile = TileXY(23, 10);
	const TileIndex sig = TileXY(16, 10);
	MakeRailNormal(approach, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(exit_tile, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);

	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(HasBridgeSignalOnTrackdir(sig, TRACKDIR_X_SW));

	/* Create two single-engine trains on the same bridge. */
	auto make_train = [&](int x_px, TileIndex tile_idx, TrackBits trk) -> Train * {
		Train *t = Train::Create();
		t->SetFrontEngine();
		t->SetEngine();
		t->owner = this->company->index;
		t->railtypes = {RAILTYPE_RAIL};
		t->compatible_railtypes = {RAILTYPE_RAIL};
		t->gcache.cached_veh_length = VEHICLE_LENGTH;
		t->gcache.cached_total_length = VEHICLE_LENGTH;
		t->cur_speed = 64;
		t->tile = tile_idx;
		t->x_pos = x_px;
		t->y_pos = 10 * TILE_SIZE + TILE_SIZE / 2;
		t->z_pos = GetBridgePixelHeight(rn);
		t->direction = Direction::SW;
		t->track = trk;
		return t;
	};

	/* Train 1 already passed sig and occupies the second sub-segment (sig -> rs) at x=19. */
	Train *t1 = make_train(19 * TILE_SIZE + TILE_SIZE / 2, rn, TRACK_BIT_WORMHOLE);
	REQUIRE(TryReserveBridgeSignalExit(sig, TRACKDIR_X_SW));
	SetBridgeSignalStateByTrackdir(sig, TRACKDIR_X_SW, SignalState::Red);
	REQUIRE(TryReserveRailTrack(rs, TRACK_X));

	/* Train 2 approaches sig on the first sub-segment (rn -> sig) at x=14. */
	Train *t2 = make_train(14 * TILE_SIZE + TILE_SIZE / 2, rn, TRACK_BIT_WORMHOLE);
	REQUIRE(TryReserveRailTrack(rn, TRACK_X));
	REQUIRE(TryReserveBridgeSignalApproach(sig, TRACKDIR_X_SW));

	/* Verify IsSafeWaitingPosition & FollowReservation stop at sig when exit is not ours. */
	CHECK(IsSafeWaitingPosition(t2, sig, TRACKDIR_X_SW, true));
	CHECK_FALSE(TryReserveBridgeSignalProceed(t2, sig, TRACKDIR_X_SW));

	/* Step Train 2 forward: it must stop right before sig (x=15) and never enter sig (x=16) while Train 1 holds sig->rs! */
	for (int step = 0; step < 60; ++step) {
		TrainController(t2, nullptr, false);
	}
	CHECK(TileX(TileVirtXY(t2->x_pos, t2->y_pos)) == 15);
	CHECK(t2->cur_speed == 0);
	CHECK(t2->wait_counter > 0);

	/* Now clear Train 1 off the bridge and release sig->rs. */
	t1->vehstatus.Set(VehState::Hidden);
	REQUIRE(TryClearUnsignalledRailTunnelBridgeReservation(rs, t1));
	CHECK_FALSE(HasAcrossBridgeReservation(rs));
	CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));

	/* Train 2 can now proceed past sig, release rn & sig approach behind its tail, and exit onto exit_tile! */
	t2->cur_speed = 64;
	bool passed_sig = false;
	bool exited_bridge = false;
	for (int step = 0; step < 220; ++step) {
		TrainController(t2, nullptr, false);
		const TileIndex cur = TileVirtXY(t2->x_pos, t2->y_pos);
		if (TileX(cur) >= 17) {
			passed_sig = true;
			/* Tail has left sig: incoming sub-segment rn->sig must already be released! */
			CHECK_FALSE(HasAcrossBridgeReservation(rn));
			CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::NE));
		}
		if (t2->tile == exit_tile && t2->track == TRACK_BIT_X) {
			exited_bridge = true;
			break;
		}
	}
	CHECK(passed_sig);
	CHECK(exited_bridge);
	/* All bridge & signal reservations cleared cleanly after Train 2 exits. */
	CHECK_FALSE(HasAcrossBridgeReservation(rn));
	CHECK_FALSE(HasAcrossBridgeReservation(rs));
	CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::NE));
	CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "GetLayeredRailPlatformArea ignores diagonal and cross-axis motion on bridge junctions", "[bridge-junction][bridge-signal]")
{
	/* Bridge along X at y=10 (x=10..22), with a mid-bridge junction at (12,10) and a bridge platform at (16,10). */
	this->BuildRailBridgeX(10, 22, 10);
	const TileIndex rn = TileXY(10, 10);

	const TileIndex junc = TileXY(12, 10);
	const TileIndex plat = TileXY(16, 10);
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, junc, RAILTYPE_RAIL, TRACK_UPPER, false).Succeeded());
	REQUIRE(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, plat, 1, false, NEW_STATION, true,
			STAT_CLASS_DFLT, 0, 1).Succeeded());

	Station *st = GetBridgePlatform(plat);
	REQUIRE(st != nullptr);

	Train *t = Train::Create();
	t->SetFrontEngine();
	t->SetEngine();
	t->owner = this->company->index;
	t->tile = rn;
	t->track = TRACK_BIT_WORMHOLE;
	t->x_pos = static_cast<int32_t>(TileX(junc) * TILE_SIZE + 1);
	t->y_pos = static_cast<int32_t>(TileY(junc) * TILE_SIZE + 7);
	t->z_pos = GetBridgePixelHeight(rn);

	/* Diagonal turn (Direction::W) on the junction must NOT resolve the X-axis platform area. */
	t->direction = Direction::W;
	CHECK(GetLayeredRailPlatformArea(t, st, true).IsEmpty());

	/* Perpendicular direction (Direction::NW) must NOT resolve the X-axis platform area. */
	t->direction = Direction::NW;
	CHECK(GetLayeredRailPlatformArea(t, st, true).IsEmpty());

	/* Axial direction along the bridge (Direction::SW) DOES resolve the approaching platform area. */
	t->direction = Direction::SW;
	CHECK_FALSE(GetLayeredRailPlatformArea(t, st, true).IsEmpty());
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Bridge deck signal before junction checks segment beyond junction via full PBS", "[bridge-signal][bridge-junction]")
{
	/* Bridge along X at y=10 (x=10..22): signal at x=15, junction at x=17, SW ramp at x=22, exit station at x=24. */
	this->BuildRailBridgeX(10, 22, 10);
	const TileIndex rn = TileXY(10, 10);
	const TileIndex rs = TileXY(22, 10);

	const TileIndex approach = TileXY(9, 10);
	const TileIndex exit1 = TileXY(23, 10);
	const TileIndex exit_st = TileXY(24, 10);
	MakeRailNormal(approach, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(exit1, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(Command<Commands::BuildRailStation>::Do(DoCommandFlag::Execute, exit_st, RAILTYPE_RAIL, Axis::X, 1, 1,
			STAT_CLASS_DFLT, 0, StationID::Invalid(), true).Succeeded());
	const StationID dest_st = GetStationIndex(exit_st);

	const TileIndex sig = TileXY(15, 10);
	const TileIndex junc = TileXY(17, 10);
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, junc, RAILTYPE_RAIL, TRACK_LOWER, false).Succeeded());

	auto make_train = [&](int x_px, TileIndex tile_idx) -> Train * {
		Train *t = Train::Create();
		t->SetFrontEngine();
		t->SetEngine();
		t->owner = this->company->index;
		t->railtypes = {RAILTYPE_RAIL};
		t->compatible_railtypes = {RAILTYPE_RAIL};
		t->gcache.cached_veh_length = VEHICLE_LENGTH;
		t->gcache.cached_total_length = VEHICLE_LENGTH;
		t->cur_speed = 64;
		t->tile = tile_idx;
		t->x_pos = x_px;
		t->y_pos = 10 * TILE_SIZE + TILE_SIZE / 2;
		t->z_pos = GetBridgePixelHeight(rn);
		t->direction = Direction::SW;
		t->track = TRACK_BIT_WORMHOLE;
		return t;
	};

	/* Train 1 physically occupies the segment AFTER the junction (x=19), even if ramp reservation were cleared. */
	Train *t1 = make_train(19 * TILE_SIZE + TILE_SIZE / 2, rs);

	/* Train 2 approaches sig headed to dest_st. */
	Train *t2 = make_train(14 * TILE_SIZE + TILE_SIZE / 2, rn);
	t2->current_order.MakeGoToStation(dest_st);
	t2->dest_tile = exit_st;
	REQUIRE(TryReserveRailTrack(rn, TRACK_X));
	REQUIRE(TryReserveBridgeSignalApproach(sig, TRACKDIR_X_SW));

	/* Because t1 occupies junc..rs, TryReserveBridgeSignalProceed MUST fail and keep sig/junc unreserved! */
	CHECK_FALSE(TryReserveBridgeSignalProceed(t2, sig, TRACKDIR_X_SW));
	CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));
	CHECK(GetBridgeJunctionReservedTrackBits(junc) == TRACK_BIT_NONE);
	CHECK_FALSE(HasAcrossBridgeReservation(rs));

	/* Once t1 is removed, TryReserveBridgeSignalProceed reserves the full path through junc, rs, exit1, and exit_st! */
	t1->vehstatus.Set(VehState::Hidden);
	REQUIRE(TryReserveBridgeSignalProceed(t2, sig, TRACKDIR_X_SW));
	CHECK(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));
	CHECK((GetBridgeJunctionReservedTrackBits(junc) & TRACK_BIT_X) != TRACK_BIT_NONE);
	CHECK(HasAcrossBridgeReservation(rs));
	CHECK(HasReservedTracks(exit1, TRACK_BIT_X));
	CHECK(HasReservedTracks(exit_st, TRACK_BIT_X));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "FreeTrainTrackReservation and FollowTrainReservation work mid-bridge after entry ramp is released", "[bridge-signal][bridge-junction]")
{
	/* Bridge along X at y=10 (x=10..22): passed junction at x=12, train at x=14, signal at x=15,
	 * junction at x=17, SW ramp at x=22, exit rail at x=23, exit station at x=24. */
	this->BuildRailBridgeX(10, 22, 10);
	const TileIndex rn = TileXY(10, 10);
	const TileIndex rs = TileXY(22, 10);
	const TileIndex exit1 = TileXY(23, 10);
	const TileIndex exit_st = TileXY(24, 10);
	MakeRailNormal(TileXY(9, 10), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(exit1, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(Command<Commands::BuildRailStation>::Do(DoCommandFlag::Execute, exit_st, RAILTYPE_RAIL, Axis::X, 1, 1,
			STAT_CLASS_DFLT, 0, StationID::Invalid(), true).Succeeded());
	const StationID dest_st = GetStationIndex(exit_st);

	const TileIndex junc1 = TileXY(12, 10);
	const TileIndex sig = TileXY(15, 10);
	const TileIndex junc2 = TileXY(17, 10);
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, junc1, RAILTYPE_RAIL, TRACK_LOWER, false).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, junc2, RAILTYPE_RAIL, TRACK_LOWER, false).Succeeded());

	/* Train already passed rn and junc1 (both unreserved), now sits at x=14 approaching sig with full forward reservation to exit_st. */
	Train *t = Train::Create();
	t->SetFrontEngine();
	t->SetEngine();
	t->owner = this->company->index;
	t->railtypes = {RAILTYPE_RAIL};
	t->compatible_railtypes = {RAILTYPE_RAIL};
	t->gcache.cached_veh_length = VEHICLE_LENGTH;
	t->gcache.cached_total_length = VEHICLE_LENGTH;
	t->cur_speed = 0;
	t->tile = rn;
	t->x_pos = 14 * TILE_SIZE + TILE_SIZE / 2;
	t->y_pos = 10 * TILE_SIZE + TILE_SIZE / 2;
	t->z_pos = GetBridgePixelHeight(rn);
	t->direction = Direction::SW;
	t->track = TRACK_BIT_WORMHOLE;
	t->current_order.MakeGoToStation(dest_st);
	t->dest_tile = exit_st;

	REQUIRE(TryReserveBridgeSignalApproach(sig, TRACKDIR_X_SW));
	REQUIRE(TryReserveBridgeSignalProceed(t, sig, TRACKDIR_X_SW));
	REQUIRE_FALSE(HasAcrossBridgeReservation(rn));
	REQUIRE(GetBridgeJunctionReservedTrackBits(junc1) == TRACK_BIT_NONE);
	REQUIRE(IsBridgeSignalSegmentReserved(sig, DiagDirection::NE));
	REQUIRE(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));
	REQUIRE((GetBridgeJunctionReservedTrackBits(junc2) & TRACK_BIT_X) != TRACK_BIT_NONE);
	REQUIRE(HasAcrossBridgeReservation(rs));
	REQUIRE(HasReservedTracks(exit1, TRACK_BIT_X));
	REQUIRE(HasReservedTracks(exit_st, TRACK_BIT_X));

	/* FollowTrainReservation must reach exit_st even though rn and junc1 are already unreserved. */
	const PBSTileInfo end = FollowTrainReservation(t);
	CHECK(end.tile == exit_st);
	CHECK(end.okay);

	/* FreeTrainTrackReservation must clear everything strictly ahead of the train (sig exit, junc2, rs, exit1, exit_st)
	 * while keeping sig's approach bit because the train still occupies junc1..sig. */
	FreeTrainTrackReservation(t);
	CHECK(IsBridgeSignalSegmentReserved(sig, DiagDirection::NE));
	CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));
	CHECK(GetBridgeSignalStateByTrackdir(sig, TRACKDIR_X_SW) == SignalState::Red);
	CHECK(GetBridgeJunctionReservedTrackBits(junc2) == TRACK_BIT_NONE);
	CHECK_FALSE(HasAcrossBridgeReservation(rs));
	CHECK_FALSE(HasReservedTracks(exit1, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(exit_st, TRACK_BIT_X));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "TryPathReserve from unreserved mid-bridge train does not orphan surface reservations past ramp", "[bridge-signal][bridge-junction]")
{
	/* Reproduces the debug1.sav deadlock: a train in wormhole approaching a bridge signal
	 * whose approach bit is 0 (unreserved) must NOT have FollowTrainReservation fall back
	 * to moving_front->tile (the northern ramp) and cause TryPathReserve to reserve surface
	 * tracks past the ramp while leaving the signal and ramp unreserved. */
	this->BuildRailBridgeX(12, 22, 10);
	const TileIndex rn = TileXY(12, 10);
	const TileIndex sig = TileXY(13, 10);
	const TileIndex s1 = TileXY(11, 10);
	const TileIndex s2 = TileXY(10, 10);
	const TileIndex dest = TileXY(9, 10);
	MakeRailNormal(s1, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(s2, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(dest, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);

	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	/* Flip so signal faces NE (towards rn). */
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(HasBridgeSignalOnTrackdir(sig, TRACKDIR_X_NE));

	Train *t = Train::Create();
	t->SetFrontEngine();
	t->SetEngine();
	t->owner = this->company->index;
	t->railtypes = {RAILTYPE_RAIL};
	t->compatible_railtypes = {RAILTYPE_RAIL};
	t->gcache.cached_veh_length = VEHICLE_LENGTH;
	t->gcache.cached_total_length = VEHICLE_LENGTH;
	t->tile = rn;
	t->track = TRACK_BIT_WORMHOLE;
	t->direction = Direction::NE;
	t->x_pos = static_cast<int>(TileX(TileXY(14, 10)) * TILE_SIZE);
	t->y_pos = static_cast<int>(TileY(TileXY(14, 10)) * TILE_SIZE + TILE_SIZE / 2);
	t->z_pos = GetBridgePixelHeight(rn);
	t->current_order.MakeGoToDepot(DepotID{0}, OrderDepotTypeFlag::Service);
	t->dest_tile = dest;

	/* Signal and ramp are both unreserved. */
	REQUIRE_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));
	REQUIRE_FALSE(HasAcrossBridgeReservation(rn));

	const PBSTileInfo origin = FollowTrainReservation(t, nullptr, FollowTrainReservationFlag::OkayUnused);
	CHECK(origin.on_bridge_deck);
	CHECK(origin.tile == TileXY(14, 10));

	/* TryPathReserve must NOT teleport a reservation onto s1/s2/dest! */
	CHECK_FALSE(TryPathReserve(t, false, false));
	CHECK_FALSE(HasReservedTracks(s1, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(s2, TRACK_BIT_X));
	CHECK_FALSE(HasReservedTracks(dest, TRACK_BIT_X));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Split bridge exit ramp clears reservation when following train waits behind deck signal", "[bridge-signal][bridge-junction]")
{
	this->BuildRailBridgeX(12, 22, 10);
	const TileIndex rn = TileXY(12, 10);
	const TileIndex sig = TileXY(13, 10);
	MakeRailNormal(TileXY(11, 10), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);

	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());

	/* Reserve exit segment sig -> rn for leading train t1. */
	REQUIRE(TryReserveRailBridgeHead(rn, TRACK_X));
	REQUIRE(TryReserveBridgeSignalExit(sig, TRACKDIR_X_NE));

	/* Leading train t1 is leaving rn; following train t2 is in wormhole at (15, 10)
	 * with t2->tile == rn (the northern bridge end!). */
	auto make_ne_train = [&](int x_px, TrackBits trk) -> Train * {
		Train *t = Train::Create();
		t->SetFrontEngine();
		t->SetEngine();
		t->owner = this->company->index;
		t->railtypes = {RAILTYPE_RAIL};
		t->compatible_railtypes = {RAILTYPE_RAIL};
		t->gcache.cached_veh_length = VEHICLE_LENGTH;
		t->gcache.cached_total_length = VEHICLE_LENGTH;
		t->tile = rn;
		t->track = trk;
		t->direction = Direction::NE;
		t->x_pos = x_px;
		t->y_pos = static_cast<int>(TileY(rn) * TILE_SIZE + TILE_SIZE / 2);
		t->z_pos = GetBridgePixelHeight(rn);
		t->UpdatePosition();
		return t;
	};
	Train *t1 = make_ne_train(static_cast<int>(TileX(rn) * TILE_SIZE + TILE_SIZE / 2), TRACK_BIT_X);
	Train *t2 = make_ne_train(static_cast<int>(TileX(TileXY(15, 10)) * TILE_SIZE + TILE_SIZE / 2), TRACK_BIT_WORMHOLE);
	(void)t2;

	/* Releasing rn for t1 MUST succeed despite t2 being indexed on rn in wormhole behind sig! */
	REQUIRE(TryClearUnsignalledRailTunnelBridgeReservation(rn, t1));
	CHECK_FALSE(HasAcrossBridgeReservation(rn));
	CHECK_FALSE(IsBridgeSignalSegmentReserved(sig, DiagDirection::NE));
}

TEST_CASE_METHOD(BridgeJunctionFixture, "BridgeSignalDrag supports autofill across span, inherited direction, and drag-convert", "[bridge-signal][bridge-junction]")
{
	/* Bridge along X at y=10 (x=10..22): middle tiles are x=11..21. Place a junction at x=15 to verify autofill skips it. */
	this->BuildRailBridgeX(10, 22, 10);
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, TileXY(15, 10), RAILTYPE_RAIL, TRACK_LOWER, false).Succeeded());

	/* Place a starting one-way PBS signal at x=11 and flip it to face NE (opposite of SW drag direction). */
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, TileXY(11, 10), SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, TileXY(11, 10), SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	const uint8_t expected_present = GetBridgeSignalConst(TileXY(11, 10))->present;
	REQUIRE(HasBridgeSignalOnTrackdir(TileXY(11, 10), TRACKDIR_X_NE));

	/* Autofill drag from x=11 -> x=12 with density=2 must fill x=13, 17, 19, 21 (skipping x=11 already built and x=15 junction),
	 * inheriting x=11's NE facing direction! */
	REQUIRE(Command<Commands::BridgeSignalDrag>::Do(DoCommandFlag::Execute, TileXY(11, 10), TileXY(12, 10),
			SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, uint8_t{2}, false, true).Succeeded());
	CHECK(HasBridgeSignal(TileXY(13, 10)));
	CHECK_FALSE(HasBridgeSignal(TileXY(15, 10)));
	CHECK(HasBridgeSignal(TileXY(17, 10)));
	CHECK(HasBridgeSignal(TileXY(19, 10)));
	CHECK(HasBridgeSignal(TileXY(21, 10)));
	CHECK(GetBridgeSignalConst(TileXY(13, 10))->present == expected_present);
	CHECK(GetBridgeSignalConst(TileXY(17, 10))->present == expected_present);
	CHECK(GetBridgeSignalConst(TileXY(21, 10))->present == expected_present);

	/* Drag-convert with autofill from x=11 -> x=12 to two-way Semaphore PBS must convert all signals on the span. */
	REQUIRE(Command<Commands::BridgeSignalDrag>::Do(DoCommandFlag::Execute, TileXY(11, 10), TileXY(12, 10),
			SignalType::Path, SignalVariant::Semaphore, uint8_t{0}, false, uint8_t{2}, true, true).Succeeded());
	for (int x : {11, 13, 17, 19, 21}) {
		const auto *s = GetBridgeSignalConst(TileXY(x, 10));
		REQUIRE(s != nullptr);
		CHECK(s->type == SignalType::Path);
		CHECK(s->variant == SignalVariant::Semaphore);
	}

	/* Drag-remove with autofill from x=11 -> x=12 must clear every signal on the span. */
	REQUIRE(Command<Commands::BridgeSignalDrag>::Do(DoCommandFlag::Execute, TileXY(11, 10), TileXY(12, 10),
			SignalType::Path, SignalVariant::Semaphore, uint8_t{0}, true, uint8_t{1}, false, true).Succeeded());
	for (int x = 11; x <= 21; ++x) {
		CHECK_FALSE(HasBridgeSignal(TileXY(x, 10)));
	}
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Non-PBS trains route across mid-bridge crossovers to both surface stations and bridge platforms", "[bridge-junction][bridge-signal]")
{
	/* Two parallel X-axis rail bridges at y=10 and y=11 (x=10..22), linked by a crossover at x=14. */
	this->BuildRailBridgeX(10, 22, 10);
	this->BuildRailBridgeX(10, 22, 11);

	const TileIndex j1 = TileXY(14, 10);
	const TileIndex j2 = TileXY(14, 11);
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, j1, RAILTYPE_RAIL, TRACK_RIGHT, false).Succeeded());
	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, j2, RAILTYPE_RAIL, TRACK_LEFT, false).Succeeded());

	/* Bridge platform on Bridge 2 at (18, 11). */
	const TileIndex bridge_plat = TileXY(18, 11);
	REQUIRE(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, bridge_plat, 1, false, NEW_STATION, true,
			STAT_CLASS_DFLT, 0, 1).Succeeded());
	const StationID st_bridge = GetBridgePlatform(bridge_plat)->index;

	/* Surface stations off the SW ramps of Bridge 1 (24, 10) and Bridge 2 (24, 11). */
	MakeRailNormal(TileXY(23, 10), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(TileXY(23, 11), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	REQUIRE(Command<Commands::BuildRailStation>::Do(DoCommandFlag::Execute, TileXY(24, 10), RAILTYPE_RAIL, Axis::X, 1, 1,
			STAT_CLASS_DFLT, 0, NEW_STATION, true).Succeeded());
	REQUIRE(Command<Commands::BuildRailStation>::Do(DoCommandFlag::Execute, TileXY(24, 11), RAILTYPE_RAIL, Axis::X, 1, 1,
			STAT_CLASS_DFLT, 0, NEW_STATION, true).Succeeded());
	const StationID st_b1 = GetStationIndex(TileXY(24, 10));
	const StationID st_b2 = GetStationIndex(TileXY(24, 11));

	/* Unreserved crossover (no upstream PBS guidance): train must still choose the right branch via native YAPF. */
	Train *t = Train::Create();
	t->SetFrontEngine();
	t->SetEngine();
	t->owner = this->company->index;
	t->railtypes = {RAILTYPE_RAIL};
	t->compatible_railtypes = {RAILTYPE_RAIL};
	t->tile = TileXY(10, 10);
	t->track = TRACK_BIT_WORMHOLE;
	t->direction = Direction::SW;

	/* Headed to surface station on Bridge 1 -> stay straight (TRACKDIR_X_SW). */
	t->current_order.MakeGoToStation(st_b1);
	t->dest_tile = TileXY(24, 10);
	CHECK(ChooseBridgeJunctionTrackdir(t, j1, DiagDirection::SW) == TRACKDIR_X_SW);

	/* Headed to surface station on Bridge 2 -> divert across crossover (TRACKDIR_RIGHT_S). */
	t->current_order.MakeGoToStation(st_b2);
	t->dest_tile = TileXY(24, 11);
	CHECK(ChooseBridgeJunctionTrackdir(t, j1, DiagDirection::SW) == TRACKDIR_RIGHT_S);

	/* Headed to bridge platform ON Bridge 2 -> divert across crossover (TRACKDIR_RIGHT_S). */
	t->current_order.MakeGoToStation(st_bridge);
	t->dest_tile = bridge_plat;
	CHECK(ChooseBridgeJunctionTrackdir(t, j1, DiagDirection::SW) == TRACKDIR_RIGHT_S);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "RealisticBraking lookahead records bridge platform after junction and stops at bridge deck signal", "[bridge-signal][bridge-junction]")
{
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, TBM_REALISTIC);

	/* Bridge along X at y=10 (x=10..24): junction at x=13, bridge platform at x=16, deck PBS signal at x=19. */
	this->BuildRailBridgeX(10, 24, 10);
	const TileIndex approach = TileXY(9, 10);
	const TileIndex rn = TileXY(10, 10);
	const TileIndex junc = TileXY(13, 10);
	const TileIndex plat = TileXY(16, 10);
	const TileIndex sig = TileXY(19, 10);
	MakeRailNormal(approach, this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(TileXY(25, 10), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);

	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, junc, RAILTYPE_RAIL, TRACK_LOWER, false).Succeeded());
	REQUIRE(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, plat, 1, false, NEW_STATION, true,
			STAT_CLASS_DFLT, 0, 1).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());

	/* Reserve from approach -> rn -> junc -> sig (stopping at red sig). */
	REQUIRE(TryReserveRailTrack(approach, TRACK_X));
	REQUIRE(TryReserveRailTrack(rn, TRACK_X));
	REQUIRE(TryReserveBridgeJunctionTrack(junc, TRACK_X));
	REQUIRE(TryReserveBridgeSignalApproach(sig, TRACKDIR_X_SW));

	Train *t = Train::Create();
	t->SetFrontEngine();
	t->SetEngine();
	t->owner = this->company->index;
	t->railtypes = {RAILTYPE_RAIL};
	t->compatible_railtypes = {RAILTYPE_RAIL};
	t->gcache.cached_veh_length = VEHICLE_LENGTH;
	t->gcache.cached_total_length = VEHICLE_LENGTH;
	t->tile = approach;
	t->x_pos = 9 * TILE_SIZE + TILE_SIZE / 2;
	t->y_pos = 10 * TILE_SIZE + TILE_SIZE / 2;
	t->z_pos = GetSlopePixelZ(t->x_pos, t->y_pos);
	t->direction = Direction::SW;
	t->track = TRACK_BIT_X;

	FillTrainReservationLookAhead(t);
	REQUIRE(t->lookahead != nullptr);
	CHECK(t->lookahead->reservation_end_tile == sig);
	CHECK(t->lookahead->flags.Test(TrainReservationLookAheadFlag::BridgeDeckEnd));

	bool saw_platform = false;
	bool saw_signal = false;
	for (const auto &item : t->lookahead->items) {
		if (item.type == TRLIT_STATION && item.data_aux == LOOKAHEAD_BRIDGE_PLATFORM) saw_platform = true;
		if (item.type == TRLIT_SIGNAL) saw_signal = true;
	}
	CHECK(saw_platform);
	CHECK(saw_signal);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Bridge deck coexistence: junction, signals, platform, waypoint, and infrastructure accounting", "[bridge-signal][bridge-junction]")
{
	/* Single long X-axis bridge (x=10..26, y=10) hosting junction, two signals, platform, and waypoint simultaneously. */
	this->BuildRailBridgeX(10, 26, 10);
	const TileIndex rn = TileXY(10, 10);
	const TileIndex junc = TileXY(13, 10);
	const TileIndex sig1 = TileXY(15, 10);
	const TileIndex plat = TileXY(18, 10);
	const TileIndex wp = TileXY(21, 10);
	const TileIndex sig2 = TileXY(23, 10);

	const uint32_t base_signals = this->company->infrastructure.signal;

	REQUIRE(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, junc, RAILTYPE_RAIL, TRACK_LOWER, false).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig1, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, plat, 1, false, NEW_STATION, true,
			STAT_CLASS_DFLT, 0, 1).Succeeded());
	REQUIRE(Command<Commands::BridgePlatform>::Do(DoCommandFlag::Execute, wp, 1, false, NEW_STATION, true,
			STAT_CLASS_WAYP, 0, 1).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig2, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());

	CHECK(this->company->infrastructure.signal == base_signals + 2);
	CHECK(HasBridgeJunction(junc));
	CHECK(HasBridgeSignal(sig1));
	CHECK(GetBridgePlatform(plat) != nullptr);
	CHECK(GetBridgeWaypoint(wp) != nullptr);
	CHECK(HasBridgeSignal(sig2));

	/* Per-tile mutual exclusion checks. */
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, junc, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Failed());
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, plat, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Failed());
	CHECK(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, wp, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Failed());
	CHECK(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, sig1, RAILTYPE_RAIL, TRACK_LOWER, false).Failed());
	CHECK(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, plat, RAILTYPE_RAIL, TRACK_LOWER, false).Failed());
	CHECK(Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, wp, RAILTYPE_RAIL, TRACK_LOWER, false).Failed());

	/* Flip and convert must not alter signal infrastructure count. */
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig1, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig1, SignalType::PathOneWay, SignalVariant::Semaphore, uint8_t{0}, false, true).Succeeded());
	CHECK(this->company->infrastructure.signal == base_signals + 2);

	/* Soft mutual exclusion: legacy JGRPP simulated ramp signal must be rejected while physical deck signals exist. */
	CHECK(Command<Commands::BuildSignal>::Do(DoCommandFlag::Execute, rn, TRACK_X, SignalType::Path, SignalVariant::Electric, false, false, BuildSignalFlags{}, SignalCycleGroups{}, 0, 0).Failed());

	/* Remove signals and verify infrastructure count returns to baseline. */
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig1, SignalType::Path, SignalVariant::Electric, uint8_t{0}, true, false).Succeeded());
	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig2, SignalType::Path, SignalVariant::Electric, uint8_t{0}, true, false).Succeeded());
	CHECK(this->company->infrastructure.signal == base_signals);
}

TEST_CASE_METHOD(BridgeJunctionFixture, "Two-way bridge deck PBS signal safely isolates opposing trains on opposite sides", "[bridge-signal][bridge-junction]")
{
	this->BuildRailBridgeX(10, 22, 10);
	const TileIndex rn = TileXY(10, 10);
	const TileIndex rs = TileXY(22, 10);
	const TileIndex sig = TileXY(16, 10);
	MakeRailNormal(TileXY(9, 10), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);
	MakeRailNormal(TileXY(23, 10), this->company->index, TRACK_BIT_X, RAILTYPE_RAIL);

	REQUIRE(Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false).Succeeded());
	CHECK(HasBridgeSignalOnTrackdir(sig, TRACKDIR_X_SW));
	CHECK(HasBridgeSignalOnTrackdir(sig, TRACKDIR_X_NE));

	/* Two opposing trains approach opposite sides of the two-way signal simultaneously. */
	REQUIRE(TryReserveRailTrack(rn, TRACK_X));
	REQUIRE(TryReserveBridgeSignalApproach(sig, TRACKDIR_X_SW));
	REQUIRE(TryReserveRailTrack(rs, TRACK_X));
	REQUIRE(TryReserveBridgeSignalApproach(sig, TRACKDIR_X_NE));

	CHECK(IsBridgeSignalSegmentReserved(sig, DiagDirection::NE));
	CHECK(IsBridgeSignalSegmentReserved(sig, DiagDirection::SW));

	/* Neither train can proceed through sig while the opposite side is reserved! */
	CHECK_FALSE(TryReserveBridgeSignalProceed(nullptr, sig, TRACKDIR_X_SW));
	CHECK_FALSE(TryReserveBridgeSignalProceed(nullptr, sig, TRACKDIR_X_NE));
	CHECK(GetBridgeSignalStateByTrackdir(sig, TRACKDIR_X_SW) == SignalState::Red);
	CHECK(GetBridgeSignalStateByTrackdir(sig, TRACKDIR_X_NE) == SignalState::Red);
}
