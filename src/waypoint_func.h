/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file waypoint_func.h Functions related to waypoints. */

#ifndef WAYPOINT_FUNC_H
#define WAYPOINT_FUNC_H

#include "rail_type.h"
#include "direction_type.h"
#include "tile_type.h"
#include "command_type_fwd_declare.h"
#include "station_type.h"
#include "newgrf_station_id.h"

struct Train;

CommandCost RemoveBuoy(TileIndex tile, DoCommandFlags flags);

Axis GetAxisForNewWaypoint(TileIndex tile);
Waypoint *GetBridgeWaypoint(TileIndex tile);
Waypoint *GetBridgeWaypointByRamp(TileIndex ramp);
struct OrthogonalTileArea;
OrthogonalTileArea GetBridgeWaypointArea(TileIndex tile, const Waypoint *wp);
const Waypoint *GetTrainBridgeWaypoint(const Train *part);
Axis GetAxisForNewRoadWaypoint(TileIndex tile);
void ShowBuriedDepotStockWindow(StationID id);
void ShowWaypointWindow(const Waypoint *wp);
void DrawWaypointSprite(int x, int y, StationClassID station_class, uint16_t station_type, RailType railtype);

#endif /* WAYPOINT_FUNC_H */
