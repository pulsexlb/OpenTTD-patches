/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file underground_road_cmd.h Command definitions for underground road. */

#ifndef UNDERGROUND_ROAD_CMD_H
#define UNDERGROUND_ROAD_CMD_H

#include "command_type.h"
#include "road_type.h"

DEF_CMD_TUPLE(Commands::BuriedRoad, CmdBuriedRoad, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, uint8_t, uint8_t, int16_t, bool, DisallowedRoadDirections>)
DEF_CMD_TUPLE(Commands::BuildLongBuriedRoad, CmdBuildLongBuriedRoad, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, uint8_t, uint8_t, bool, bool, bool, int16_t, DisallowedRoadDirections>)
DEF_CMD_TUPLE(Commands::RoadUndergroundPortal, CmdRoadUndergroundPortal, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<uint8_t, int16_t>)
DEF_CMD_TUPLE(Commands::BuriedRoadStation, CmdBuriedRoadStation, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, int16_t, uint8_t, uint8_t, uint8_t, uint8_t, bool, RoadStopClassID, uint16_t, StationID, bool>)
DEF_CMD_TUPLE(Commands::BuildBuriedRoadDepot, CmdBuildBuriedRoadDepot, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<int16_t, RoadType, DiagDirection>)
DEF_CMD_TUPLE(Commands::RemoveBuriedRoadDepot, CmdRemoveBuriedRoadDepot, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<int16_t, bool>)

#endif /* UNDERGROUND_ROAD_CMD_H */
