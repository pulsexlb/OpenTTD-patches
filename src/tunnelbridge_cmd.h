/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file tunnelbridge_cmd.h Command definitions related to tunnels and bridges. */

#ifndef TUNNELBRIDGE_CMD_H
#define TUNNELBRIDGE_CMD_H

#include "command_type.h"
#include "transport_type.h"
#include "bridge.h"
#include "track_type.h"
#include "rail_cmd.h"

enum class BuildBridgeFlags : uint8_t {
	None                  = 0,         ///< No flag set.
	ScriptCommand         = (1U << 0), ///< This is a script command, disable functionality inappropriate for scripts.
};
DECLARE_ENUM_AS_BIT_SET(BuildBridgeFlags)

DEF_CMD_TUPLE(Commands::BuildBridge, CmdBuildBridge, CMD_DEITY | CMD_NO_WATER | CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, TransportType, BridgeType, uint8_t, BuildBridgeFlags>)
DEF_CMD_TUPLE(Commands::BuildTunnel, CmdBuildTunnel,                CMD_DEITY | CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TransportType, uint8_t>)

DEF_CMD_TUPLE(Commands::BuildLegacyRailTunnel, CmdBuildLegacyRailTunnel, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<uint8_t>)

DEF_CMD_TUPLE(Commands::ConvertBuriedRail, CmdConvertBuriedRail, {}, CommandType::LandscapeConstruction, CmdDataT<TileIndex, uint8_t, int16_t, Track, bool>)
DEF_CMD_TUPLE(Commands::BuriedTrack, CmdBuriedTrack, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, uint8_t, uint8_t, int16_t, bool>)
DEF_CMD_TUPLE(Commands::UndergroundGrade, CmdUndergroundGrade, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, int16_t, int8_t>)
DEF_CMD_TUPLE(Commands::UndergroundPortal, CmdUndergroundPortal, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<uint8_t, int16_t>)
DEF_CMD_TUPLE(Commands::UndergroundRail, CmdUndergroundRail, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, uint8_t>)

DEF_CMD_TUPLE(Commands::BuriedSignal, CmdBuriedSignal, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, int16_t, uint8_t, uint8_t, uint8_t, uint8_t, bool, uint8_t, bool, SignalDragFlags>)

DEF_CMD_TUPLE(Commands::BridgeJunctionTrack, CmdBridgeJunctionTrack, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<RailType, Track, bool>)
DEF_CMD_TUPLE(Commands::BridgeJunctionTrackDrag, CmdBridgeJunctionTrackDrag, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, RailType, Track, bool>)
DEF_CMD_TUPLE(Commands::BridgeSignal, CmdBridgeSignal, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<SignalType, SignalVariant, uint8_t, bool, bool>)
DEF_CMD_TUPLE(Commands::BridgeSignalDrag, CmdBridgeSignalDrag, CMD_AUTO, CommandType::LandscapeConstruction, CmdDataT<TileIndex, SignalType, SignalVariant, uint8_t, bool, uint8_t, bool, bool>)

CommandCost OpenLaidTunnelForSignals(DoCommandFlags flags, TileIndex portal);
Money TunnelExcavationCost(uint tiles);

#endif /* TUNNELBRIDGE_CMD_H */
