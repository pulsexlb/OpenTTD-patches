/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file underground_undo.cpp Tests for undoing direct underground construction. */

#include "../stdafx.h"

#include "../3rdparty/catch2/catch.hpp"

#include <array>

#include "../blueprint_cmd.h"
#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../map_func.h"
#include "../network/network.h"
#include "../newgrf_roadstop.h"
#include "../newgrf_station.h"
#include "../rail.h"
#include "../rail_platform_geometry.h"
#include "../road.h"
#include "../roadstop_base.h"
#include "../settings_type.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../town.h"
#include "../tunnelbridge_cmd.h"
#include "../underground_rail.h"
#include "../underground_road.h"
#include "../underground_road_cmd.h"

#include "../safeguards.h"

class UndergroundUndoFixture {
protected:
	static constexpr int16_t level = -2;
	static constexpr int16_t other_level = -5;
	AutoRestoreBackup<bool> view{_underground_rail_view, true};
	AutoRestoreBackup<int> slice{_rail_slice_level, level};
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<bool> distant{_settings_game.station.distant_join_stations, false};
	AutoRestoreBackup<uint8_t> spread{_settings_game.station.station_spread, 16};
	AutoRestoreBackup<CompanyID> current{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<CompanyID> local{_local_company, AutoRestoreBackupNoNewValueTag{}};

	UndergroundUndoFixture()
	{
		AllocateMap(64, 64);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		if (GetRoadTypeInfo(ROADTYPE_ROAD)->label.Empty()) ResetRoadTypes();
		ClearBlueprintUndoStack();
		Company *company = Company::Create();
		_current_company = _local_company = company->index;
		company->money = 1000000;
		company->avail_railtypes.Set(RAILTYPE_RAIL);
		company->avail_roadtypes.Set(ROADTYPE_ROAD);
		Town::Create(TileXY(32, 32));
		RebuildStationKdtree();
		RebuildTownKdtree();
		if (StationClass::GetClassCount() == 0) StationClass::Reset();
		if (RoadStopClass::GetClassCount() == 0) RoadStopClass::Reset();
	}

	~UndergroundUndoFixture()
	{
		ClearBlueprintUndoStack();
		_buried_tracks.clear();
		_buried_roads.clear();
		_station_pool.CleanPool();
		_roadstop_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		DeallocateMap();
	}

	const BlueprintUndoRecord &GetAction()
	{
		const auto &stack = GetBlueprintUndoStack();
		REQUIRE(stack.size() == 1);
		CHECK(stack.back().underground_level == level);
		return stack.back();
	}

	void UndoFromOtherLevel(const BlueprintUndoRecord &action)
	{
		_rail_slice_level = other_level;
		BlueprintUndoData data;
		data.built = action.built;
		data.underground_level = action.underground_level;
		REQUIRE(Command<Commands::UndoBlueprintPaste>::Do(DoCommandFlag::Execute, action.origin, data).Succeeded());
		CHECK(GetBlueprintUndoStack().size() == 1);
	}
};

TEST_CASE_METHOD(UndergroundUndoFixture, "Buried rail station undo removes only new facilities and new track", "[blueprint][underground]")
{
	const TileIndex first = TileXY(10, 10), middle = TileXY(11, 10), last = TileXY(12, 10);
	REQUIRE(CmdBuriedFacility(DoCommandFlag::Execute, first, first, level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, NEW_STATION, true, INVALID_TRACK).Succeeded());
	const StationID original{_buried_tracks.at({level, first}).facility};
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, middle, middle, RAILTYPE_RAIL, TRACK_X, level, false).Succeeded());
	REQUIRE(CmdBuriedFacility(DoCommandFlag::Execute, first, last, other_level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, NEW_STATION, true, INVALID_TRACK).Succeeded());
	const StationID lower{_buried_tracks.at({other_level, first}).facility};

	REQUIRE(Command<Commands::BuriedFacility>::Do(DoCommandFlag::Execute, first, last, level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, StationID::Invalid(), true, INVALID_TRACK).Succeeded());
	for (TileIndex tile : {first, middle, last}) CHECK(_buried_tracks.at({level, tile}).facility == original.base());

	const auto &action = GetAction();
	CHECK(action.origin == middle);
	REQUIRE(action.built.station_tiles.size() == 2);
	for (const auto &part : action.built.station_tiles) CHECK(part.station == original);
	REQUIRE(action.built.rail_tracks.size() == 1);
	CHECK(action.built.rail_tracks.front().offset == TileIndexDiffC{1, 0});

	UndoFromOtherLevel(action);
	CHECK(_buried_tracks.at({level, first}).facility == original.base());
	CHECK(_buried_tracks.at({level, middle}).facility == UINT16_MAX);
	CHECK(_buried_tracks.at({level, middle}).bits == TRACK_BIT_X);
	CHECK_FALSE(_buried_tracks.contains({level, last}));
	for (TileIndex tile : {first, middle, last}) CHECK(_buried_tracks.at({other_level, tile}).facility == lower.base());
}

TEST_CASE_METHOD(UndergroundUndoFixture, "Buried diagonal platform undo keeps the parallel platform and both rails", "[blueprint][underground]")
{
	const RailPlatformPosition first{TileXY(15, 15), TRACKDIR_UPPER_E};
	const std::array path = {first, first.Next(), first.Next().Next()};
	for (const auto &part : path) {
		REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, part.tile, part.tile, RAILTYPE_RAIL, part.GetTrack(), level, false).Succeeded());
	}
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, first.tile, first.tile, RAILTYPE_RAIL, TRACK_LOWER, level, false).Succeeded());
	REQUIRE(CmdBuriedFacility(DoCommandFlag::Execute, first.tile, first.tile, level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, NEW_STATION, true, TRACK_LOWER).Succeeded());
	const StationID original{_buried_tracks.at({level, first.tile}).facility};
	const auto &old_part = path[1];
	REQUIRE(CmdBuriedFacility(DoCommandFlag::Execute, old_part.tile, old_part.tile, level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, original, true, old_part.GetTrack()).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, first.tile, first.tile, RAILTYPE_RAIL, first.GetTrack(), other_level, false).Succeeded());
	REQUIRE(CmdBuriedFacility(DoCommandFlag::Execute, first.tile, first.tile, other_level, Axis::X, STAT_CLASS_DFLT, 0,
			RAILTYPE_RAIL, NEW_STATION, true, first.GetTrack()).Succeeded());
	const StationID lower{_buried_tracks.at({other_level, first.tile}).facility};

	REQUIRE(Command<Commands::BuriedFacility>::Do(DoCommandFlag::Execute, first.tile, path.back().tile, level, Axis::X,
			STAT_CLASS_DFLT, 0, RAILTYPE_RAIL, StationID::Invalid(), true, first.GetTrack()).Succeeded());
	for (const auto &part : path) {
		const auto &rail = _buried_tracks.at({level, part.tile});
		CHECK(rail.facility == original.base());
		CHECK(HasBit(rail.platform_bits, part.GetTrack()));
	}

	const auto &action = GetAction();
	REQUIRE(action.built.station_tiles.size() == path.size() - 1);
	CHECK(action.built.rail_tracks.empty());
	for (const auto &part : action.built.station_tiles) CHECK(part.station == original);

	UndoFromOtherLevel(action);
	for (const auto &part : path) {
		const auto &rail = _buried_tracks.at({level, part.tile});
		const TrackBits track = TrackToTrackBits(part.GetTrack());
		const TrackBits parallel = part.tile == first.tile ? TRACK_BIT_LOWER : TRACK_BIT_NONE;
		const TrackBits old_platform = part.tile == old_part.tile ? track : parallel;
		CHECK(rail.bits == (track | parallel));
		CHECK(rail.platform_bits == old_platform);
		CHECK(rail.facility == (old_platform == TRACK_BIT_NONE ? UINT16_MAX : original.base()));
	}
	CHECK(_buried_tracks.at({other_level, first.tile}).facility == lower.base());
	CHECK(_buried_tracks.at({other_level, first.tile}).platform_bits == TrackToTrackBits(first.GetTrack()));
}

TEST_CASE_METHOD(UndergroundUndoFixture, "Buried road stop undo keeps existing road and a stop at another level", "[blueprint][underground]")
{
	const TileIndex first = TileXY(10, 10), last = TileXY(11, 10);
	const uint8_t bus = to_underlying(RoadStopType::Bus), direction = to_underlying(DiagDirection::SW);
	REQUIRE(CmdBuriedRoad(DoCommandFlag::Execute, first, first, ROADTYPE_ROAD, ROAD_NE.base(), level, false).Succeeded());
	REQUIRE(CmdBuriedRoadStation(DoCommandFlag::Execute, last, first, other_level,
			1, ROADTYPE_ROAD, bus, direction, false, ROADSTOP_CLASS_DFLT, 0, NEW_STATION).Succeeded());
	const StationID lower{_buried_roads.at({other_level, first}).facility};

	REQUIRE(Command<Commands::BuriedRoadStation>::Do(DoCommandFlag::Execute, last, first, level,
			1, ROADTYPE_ROAD, bus, direction, false, ROADSTOP_CLASS_DFLT, 0, NEW_STATION).Succeeded());
	const StationID station{_buried_roads.at({level, first}).facility};
	REQUIRE(Station::IsValidID(station));
	for (TileIndex tile : {first, last}) {
		CHECK(GetBuriedRoadStop(tile, level) != nullptr);
		CHECK(_buried_roads.at({level, tile}).facility == station.base());
		CHECK(_buried_roads.at({level, tile}).bits == ROAD_X.base());
	}

	const auto &action = GetAction();
	REQUIRE(action.built.road_stops.size() == 2);
	for (const auto &stop : action.built.road_stops) {
		CHECK(stop.station == station);
		CHECK(stop.type == StationType::Bus);
		CHECK(stop.drive_through);
		CHECK(stop.axis == Axis::X);
	}
	CHECK(action.built.roads.size() == 2);

	UndoFromOtherLevel(action);
	CHECK(GetBuriedRoadStop(first, level) == nullptr);
	CHECK(_buried_roads.at({level, first}).bits == ROAD_NE.base());
	CHECK(_buried_roads.at({level, first}).facility == UINT16_MAX);
	CHECK_FALSE(_buried_roads.contains({level, last}));
	for (TileIndex tile : {first, last}) {
		CHECK(GetBuriedRoadStop(tile, other_level) != nullptr);
		CHECK(_buried_roads.at({other_level, tile}).facility == lower.base());
	}

	REQUIRE(Command<Commands::BuriedRoadStation>::Do(DoCommandFlag::Execute, first, first, other_level,
			1, ROADTYPE_ROAD, bus, direction, true, ROADSTOP_CLASS_DFLT, 0, StationID::Invalid()).Succeeded());
	CHECK(GetBlueprintUndoStack().size() == 1);
}

TEST_CASE_METHOD(UndergroundUndoFixture, "Buried road drag undo restores road bits and one-way on its selected cut", "[blueprint][underground]")
{
	const TileIndex first = TileXY(10, 10), middle = TileXY(11, 10), last = TileXY(12, 10);
	constexpr int16_t ramp_level = level - 1;
	const uint8_t axis = to_underlying(Axis::X);
	AutoRestoreBackup corners(_underground_corners, decltype(_underground_corners){});
	/* The last tile is an existing ramp reached from the upper cut of the drag. */
	_underground_corners[{ramp_level, TileAddXY(last, 1, 0)}] = level;
	_underground_corners[{ramp_level, TileAddXY(last, 1, 1)}] = level;
	REQUIRE(CmdBuriedRoad(DoCommandFlag::Execute, last, last, ROADTYPE_ROAD, ROAD_X.base(), ramp_level, false, DRD_SOUTHBOUND).Succeeded());
	REQUIRE(CmdBuriedRoad(DoCommandFlag::Execute, first, first, ROADTYPE_ROAD, ROAD_NE.base(), level, false).Succeeded());
	for (TileIndex tile : {first, middle, last}) {
		REQUIRE(CmdBuriedRoad(DoCommandFlag::Execute, tile, tile, ROADTYPE_ROAD, ROAD_X.base(), other_level, false, DRD_NORTHBOUND).Succeeded());
	}

	REQUIRE(Command<Commands::BuildLongBuriedRoad>::Do(DoCommandFlag::Execute, last, first, ROADTYPE_ROAD,
			axis, false, true, false, level, DRD_NORTHBOUND).Succeeded());
	CHECK(_buried_roads.at({level, first}).bits == ROAD_X.base());
	CHECK(_buried_roads.at({level, first}).one_way == DRD_SOUTHBOUND);
	CHECK(_buried_roads.at({level, middle}).one_way == DRD_SOUTHBOUND);
	CHECK(_buried_roads.at({ramp_level, last}).one_way == DRD_NONE);

	const auto &action = GetAction();
	REQUIRE(action.built.roads.size() == 3);
	const auto &ramp = action.built.roads.back();
	CHECK(ramp.offset == TileIndexDiffC{2, 0});
	CHECK(ramp.bits == ROAD_NONE);
	CHECK(ramp.previous_one_way == DRD_SOUTHBOUND);

	UndoFromOtherLevel(action);
	CHECK(_buried_roads.at({level, first}).bits == ROAD_NE.base());
	CHECK(_buried_roads.at({level, first}).one_way == DRD_NONE);
	CHECK_FALSE(_buried_roads.contains({level, middle}));
	CHECK(_buried_roads.at({ramp_level, last}).bits == ROAD_X.base());
	CHECK(_buried_roads.at({ramp_level, last}).uphill == DiagDirection::SW);
	CHECK(_buried_roads.at({ramp_level, last}).one_way == DRD_SOUTHBOUND);
	for (TileIndex tile : {first, middle, last}) {
		CHECK(_buried_roads.at({other_level, tile}).bits == ROAD_X.base());
		CHECK(_buried_roads.at({other_level, tile}).one_way == DRD_NORTHBOUND);
	}

	REQUIRE(Command<Commands::BuildLongBuriedRoad>::Do(DoCommandFlag::Execute, last, last, ROADTYPE_ROAD,
			axis, false, true, true, level, DRD_NONE).Succeeded());
	CHECK_FALSE(_buried_roads.contains({ramp_level, last}));
	CHECK(GetBlueprintUndoStack().size() == 1);
}
