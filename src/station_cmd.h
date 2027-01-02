/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file station_cmd.h Command definitions related to stations. */

#ifndef STATION_CMD_H
#define STATION_CMD_H

#include "command_type.h"
#include "cargo_type.h"
#include "direction_type.h"
#include "station_type.h"
#include "tilearea_type.h"
#include "newgrf_station_id.h"

#include <span>
#include <vector>

enum RailType : uint8_t;
enum Track : uint8_t;
enum TrackBits : uint8_t;
enum RoadType : uint8_t;

CommandCost CheckDiagonalPlatformBridgeAbove(TileIndex tile, TrackBits tracks, TrackBits platforms);
struct TileInfo;
void DrawBuriedDiagonalPlatform(TileInfo &ti, Track track, int16_t level, const BaseStation &st);

/** Station naming classes. */
enum class StationNaming : uint8_t {
	Rail, ///< Railway station.
	Road, ///< Truck or bus stop.
	Airport, ///< Airport for fixed wing aircraft.
	Oilrig, ///< Heliport of an oilrig.
	Dock, ///< Ship dock.
	Heliport, ///< Standalone heliport.
};

StringID GenerateStationName(Station *st, TileIndex tile, StationNaming name_class, bool force_change = false);

struct RailPlatformPosition;
bool TouchesBuriedStation(const Station &station, TileArea area, std::span<const RailPlatformPosition> pieces = {});
std::vector<StationID> GetAdjacentBuriedFacilities(TileArea area, int level, CompanyID company, bool waypoint, std::span<const RailPlatformPosition> pieces = {}, bool explicit_join = false);
CommandCost FindAdjacentUndergroundStation(TileArea area, int level, CompanyID company, Station *&st);

DEF_CMD_TUPLE(Commands::ClearBuriedArea, CmdClearBuriedArea, {}, CommandType::LandscapeConstruction, CmdDataT<TileIndex, int16_t, bool>)
DEF_CMD_TUPLE(Commands::RemoveBuriedFacility, CmdRemoveBuriedFacility, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<int16_t, bool, TileIndex, bool, Track>)
DEF_CMD_TUPLE(Commands::BuildBuriedRailDepot, CmdBuildBuriedRailDepot, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<int16_t, RailType, DiagDirection>)
DEF_CMD_TUPLE(Commands::RemoveBuriedRailDepot, CmdRemoveBuriedRailDepot, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<int16_t, bool>)
DEF_CMD_TUPLE(Commands::BuriedFacility, CmdBuriedFacility, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, int16_t, Axis, StationClassID, uint16_t, RailType, StationID, bool, Track>)
DEF_CMD_TUPLE   (Commands::BridgePlatform, CmdBridgePlatform, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<uint8_t, bool, StationID, bool, StationClassID, uint16_t, uint8_t>)
DEF_CMD_TUPLE   (Commands::BridgeRoadStop, CmdBridgeRoadStop, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<uint8_t, bool, RoadStopType, StationID, bool, RoadStopClassID, uint16_t>)
DEF_CMD_TUPLE   (Commands::BuildDock,                      CmdBuildDock,                       CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<StationID, bool>)
DEF_CMD_TUPLE   (Commands::BuildRailStation,               CmdBuildRailStation, CMD_NO_WATER | CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<RailType, Axis, uint8_t, uint8_t, StationClassID, uint16_t, StationID, bool>)
DEF_CMD_TUPLE   (Commands::BuildDiagonalRailStation,       CmdBuildDiagonalRailStation, CMD_NO_WATER | CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, Track, StationID, bool>)
DEF_CMD_TUPLE   (Commands::RemoveDiagonalRailStation,      CmdRemoveDiagonalRailStation,         {}, CommandType::LandscapeConstruction, CmdDataT<TileIndex, Track, bool>)
DEF_CMD_TUPLE   (Commands::RemoveFromRailStation,          CmdRemoveFromRailStation,                 {}, CommandType::LandscapeConstruction, CmdDataT<TileIndex, bool>)
DEF_CMD_TUPLE   (Commands::BuildRoadStop,                  CmdBuildRoadStop,    CMD_NO_WATER | CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<uint8_t, uint8_t, RoadStopType, bool, DiagDirection, RoadType, RoadStopClassID, uint16_t, StationID, bool>)
DEF_CMD_TUPLE   (Commands::RemoveRoadStop,                 CmdRemoveRoadStop,                        {}, CommandType::LandscapeConstruction, CmdDataT<uint8_t, uint8_t, RoadStopType, bool>)
DEF_CMD_TUPLE_NT(Commands::RenameStation,                  CmdRenameStation,                         {}, CommandType::OtherManagement,       CmdDataT<StationID, bool, std::string>)
DEF_CMD_TUPLE_NT(Commands::MoveStationName,                CmdMoveStationName,                       {}, CommandType::OtherManagement,       CmdDataT<StationID, TileIndex>)
DEF_CMD_TUPLE_NT(Commands::ExchangeStationNames,           CmdExchangeStationNames,                  {}, CommandType::OtherManagement,       CmdDataT<StationID, StationID>)
DEF_CMD_TUPLE_NT(Commands::SetStationCargoAllowedSupply,   CmdSetStationCargoAllowedSupply,          {}, CommandType::OtherManagement,       CmdDataT<StationID, CargoType, bool>)

#endif /* STATION_CMD_H */
