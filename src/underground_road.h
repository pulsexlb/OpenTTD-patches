/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNDERGROUND_ROAD_H
#define UNDERGROUND_ROAD_H

#include <map>
#include <optional>
#include <vector>
#include "tile_map.h"
#include "direction_func.h"
#include "newgrf_station_id.h"
#include "road_type.h"
#include "station_type.h"
#include "depot_type.h"
#include "track_type.h"
#include "command_type_fwd_declare.h"
#include "slope_func.h"

struct RoadVehicle;
struct Station;
struct Depot;
struct Order;
struct TileInfo;
struct SpriteBounds;

/** One tile of road on one underground level.
 * Roads need no signals or reservations: traffic on a buried tile is ordered by
 * the ordinary road-vehicle controller, exactly as on the surface. */
struct BuriedRoad {
	TileIndex tile;
	int16_t level;
	uint8_t bits;                ///< RoadBits on this level.
	uint8_t owner;
	uint8_t roadtype;            ///< RoadType index, INVALID_ROADTYPE when unset.
	DiagDirection uphill = DiagDirection::Invalid; ///< Ramp tile between two levels.
	uint16_t facility = UINT16_MAX; ///< Station occupying this tile, if any.
	uint16_t stop = UINT16_MAX;     ///< RoadStop occupying this tile, if any.
	uint8_t stop_kind = 0;          ///< 0 none, 1 drive-through, 2 bay.
	uint8_t stop_type = 0;          ///< RoadStopType: 0 bus, 1 truck.
	uint8_t stop_specindex = 0;     ///< RoadStopSpec index in the owning station's roadstop_speclist.
	uint8_t stop_axis = 0;          ///< Drive-through axis: 0 X, 1 Y.
	DiagDirection bay_dir = DiagDirection::Invalid; ///< Entry face of a bay stop.
	bool portal_mouth = false;      ///< Surface opening at the end of a ramp.
	DisallowedRoadDirections one_way{}; ///< Disallowed directions, in the same encoding as a surface road.
	uint16_t depot = UINT16_MAX;    ///< Road depot occupying this tile, if any.
	DiagDirection depot_facing = DiagDirection::Invalid; ///< Depot exit direction, valid while #depot is set.

	bool IsDepot() const { return this->depot != UINT16_MAX; }
	bool HasFacility() const { return this->facility != UINT16_MAX || this->depot != UINT16_MAX; }
};

/** Resolve the buried road depot occupying this exact tile and level. */
const Depot *FindBuriedRoadDepot(TileIndex tile, int16_t level);
Depot *GetBuriedRoadDepot(TileIndex tile, int16_t level);
/** Validate that every buried road depot marker matches its Depot and owner. */
bool ValidateBuriedRoadDepots();
/** Resolve a buried road workshop from an order destination DepotID. */
const Depot *GetOrderedBuriedRoadDepot(const Order &order);
/** Resolve an explicitly sheltered road vehicle using its physical tile and level. */
const Depot *GetShelteredBuriedRoadDepot(const RoadVehicle &part);
/** Exit direction of the depot a road vehicle is in, surface or buried. */
DiagDirection GetRoadDepotExitDirection(const RoadVehicle &v);

using BuriedRoadMap = std::map<std::pair<int, TileIndex>, BuriedRoad>;
extern BuriedRoadMap _buried_roads;

/** Surface mouth tiles that have been opened but not yet connected. */
extern std::map<TileIndex, uint8_t> _unfinished_road_portals;

/** A ramp tile belongs to both the lower and the upper cut plane. */
inline auto FindBuriedRoadTile(int level, TileIndex tile)
{
	auto it = _buried_roads.find({level, tile});
	if (it != _buried_roads.end()) return it;
	it = _buried_roads.find({level - 1, tile});
	return it != _buried_roads.end() && it->second.uphill != DiagDirection::Invalid ? it : _buried_roads.end();
}

/** Uphill direction of a surface mouth, Invalid when the tile is no inclined slope. */
inline DiagDirection GetRoadPortalDirection(TileIndex tile)
{
	return GetInclinedSlopeDirection(GetTileSlope(tile));
}

/** One directed road piece on a buried level; a ramp occupies both endpoint levels. */
struct BuriedRoadStep {
	TileIndex tile;
	int16_t entry_level;
	int16_t exit_level;
	DiagDirection direction; ///< Direction of travel out of this tile.
};

struct BuriedRoadConnections {
	std::map<TileIndex, uint> exits; ///< Reachable surface mouths with their distance in tiles.
	std::vector<BuriedRoadStep> route; ///< Physical tiles of the route to #goal, or to the requested surface exit.
	TileIndex goal = INVALID_TILE; ///< Tile of the destination station's buried stop or depot that was reached, if any.
	DiagDirection goal_direction = DiagDirection::Invalid; ///< Direction of travel onto #goal.
	uint goal_distance = 0; ///< Distance in tiles to #goal.
	DepotID goal_depot = DepotID::Invalid(); ///< Destination depot reached, when this is a buried road depot goal.
	bool has_junction = false;
};

struct BuriedRoadDepotReach {
	DepotID depot = DepotID::Invalid();
	TileIndex tile = INVALID_TILE;
	uint distance = UINT_MAX;
	DiagDirection direction = DiagDirection::Invalid;
};

/** Find the nearest reachable buried road depot from a buried position or portal mouth. */
BuriedRoadDepotReach FindNearestBuriedRoadDepot(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel);

/**
 * Explore buried road a vehicle reaches by leaving `from` in direction `travel`.
 * `level` is the vehicle's entry level at `from`, or INT16_MIN at a surface entrance.
 * With a goal station, also find a buried stop matching its type and order direction.
 * The physical route is filled in for that stop, or for `route_exit` when given.
 */
BuriedRoadConnections FindBuriedRoadConnections(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel,
		const Station *goal_station = nullptr, TileIndex route_exit = INVALID_TILE, DiagDirection goal_direction = DiagDirection::Invalid,
		DepotID goal_depot = DepotID::Invalid());

/** Compare routes from the mouths to the current order's destination using road YAPF. */
TileIndex YapfRoadVehicleChooseBuriedExit(const RoadVehicle *v, const std::map<TileIndex, uint> &exits);

/** Build or remove buried road along a straight line, like CmdBuriedTrack. */
CommandCost CmdBuriedRoad(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t piece, int16_t level, bool remove,
		DisallowedRoadDirections one_way = {});
CommandCost CmdBuildBuriedRoadDepot(DoCommandFlags flags, TileIndex tile, int16_t level, RoadType type, DiagDirection dir);
CommandCost CmdRemoveBuriedRoadDepot(DoCommandFlags flags, TileIndex tile, int16_t level, bool keep_road);
/** Lay or remove a dragged buried road, mirroring CmdBuildLongRoad. */
CommandCost CmdBuildLongBuriedRoad(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t axis, bool start_half, bool end_half, bool remove, int16_t level,
		DisallowedRoadDirections one_way = {});

/** Convert a selected buried piece or, for INT16_MIN, a surface mouth. Empty means no matching change. */
std::optional<CommandCost> ConvertUndergroundRoadType(DoCommandFlags flags, TileIndex tile, int16_t level, RoadType to_type);

/** Open a surface mouth, or mark an existing buried tile as a mouth. */
CommandCost CmdRoadUndergroundPortal(DoCommandFlags flags, TileIndex tile, uint8_t type, int16_t level);
CommandCost CmdBuriedRoadStation(DoCommandFlags flags, TileIndex end, TileIndex start, int16_t level,
		uint8_t kind, uint8_t type, uint8_t stop_type, uint8_t direction, bool remove,
		RoadStopClassID spec_class, uint16_t spec_index, StationID join = StationID::Invalid(), bool adjacent = false);

/** Draw the mouth of a surface road portal instead of the owned-land marker. */
void DrawRoadPortalMouth(TileInfo *ti, DiagDirection dir, [[maybe_unused]] uint8_t roadtype);

/** Draw the buried road occupying this tile at the current cut plane. */
void DrawBuriedRoad(TileInfo *ti, const BuriedRoad &road);
/** The road pieces visible at this level, empty when nothing is buried here. */
std::pair<const BuriedRoad *, RoadBits> GetBuriedRoadForView(int level, TileIndex tile);

/** Bump the road layout generation so cached paths are discarded. */
void NotifyBuriedRoadLayoutChange();
uint64_t GetBuriedRoadLayoutGeneration();

/** Rebuild per-station buried stop bookkeeping after loading a savegame. */
void RebuildBuriedRoadFacilities();
/** Transfer or remove buried roads and buried road stops on company takeover or bankruptcy. */
void ChangeOwnerOfBuriedRoads(Owner old_owner, Owner new_owner);

/* ---- Vehicle side: a buried tile has no map tile, these replace the map lookups. ---- */

/** Whether the vehicle may drive on this buried piece: its owner's rules and its road type. */
bool IsBuriedRoadUsableBy(const BuriedRoad &road, const RoadVehicle *v);
/** Whether the vehicle may use the buried road it is on. */
bool IsBuriedRoadInfraAllowed(const RoadVehicle *v);
/** Whether driving from the vehicle's surface tile in `travel` leads into this road portal. */
bool IsRoadPortalEntrance(const RoadVehicle *v, TileIndex tile, DiagDirection travel);
/** The road portal a vehicle on `tile` leaving along `td` would enter, INVALID_TILE when none. */
TileIndex GetRoadPortalApproach(TileIndex tile, Trackdir td, const RoadVehicle *v);
/** Available directions on this buried road, including one-way and bay restrictions. */
TrackdirBits GetBuriedRoadTrackdirs(const RoadVehicle *v, TileIndex tile, int16_t level);

/** The next tile when following buried road, or INVALID_TILE if there is no usable connection. */
struct BuriedRoadTransition {
	TileIndex tile = INVALID_TILE;
	int16_t level = INT16_MIN; ///< Entry level on the next tile; INT16_MIN when emerging onto a surface mouth.
	TrackdirBits trackdirs = TRACKDIR_BIT_NONE;
};
BuriedRoadTransition FollowBuriedRoad(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel);

/** Whether this buried stop admits the vehicle: road type and bay length rules of the surface apply. */
bool IsBuriedRoadStopUsableBy(const RoadStop *rs, const RoadVehicle *v);
uint8_t GetBuriedRoadStopKind(TileIndex tile, int16_t level);
struct RoadStop;
RoadStop *GetBuriedRoadStop(TileIndex tile, int16_t level);

/** Vehicle-oriented queries: surface uses the map tile, buried uses BuriedRoad. */
RoadStop *GetRoadStopForVehicle(const RoadVehicle *v);
StationID GetRoadStationForVehicle(const RoadVehicle *v);
bool IsDriveThroughStopForVehicle(const RoadVehicle *v);
bool IsBayRoadStopForVehicle(const RoadVehicle *v);
bool IsRoadStopForVehicle(const RoadVehicle *v);
bool IsRoadStopForVehicle(const RoadVehicle *v, TileIndex tile);
RoadStopType GetRoadStopTypeForVehicle(const RoadVehicle *v);
DiagDirection GetBayRoadStopDirForVehicle(const RoadVehicle *v);
/** Bulldoze the buried road of one tile for the underground bulldozer; no-op cost when there is none. */
CommandCost ClearBuriedRoadAt(DoCommandFlags flags, TileIndex tile, int16_t level);
/** Level a vehicle leaves a buried ramp tile on; see underground_road.cpp. */
int16_t GetBuriedRoadExitLevel(const BuriedRoad &road, DiagDirection travel);

/** Use the actual ramp connection for both the viewport and NewGRF queries. */
inline Slope GetBuriedRoadDisplaySlope(const BuriedRoad &road)
{
	if (road.uphill == DiagDirection::Invalid || GetBuriedRoadExitLevel(road, road.uphill) == road.level) return SLOPE_FLAT;
	return InclinedSlope(road.uphill);
}

/** As for rail, only a road which actually reaches the upper floor spans both cuts. */
inline auto FindBuriedRoadOnCut(int floor, TileIndex tile)
{
	const auto it = FindBuriedRoadTile(floor, tile);
	if (it == _buried_roads.end() || it->second.level == floor) return it;
	return it->second.bits != 0 && GetBuriedRoadDisplaySlope(it->second) != SLOPE_FLAT ? it : _buried_roads.end();
}

/** Station serving a buried road stop at this tile/level, or invalid. */
StationID GetBuriedRoadStationAt(TileIndex tile, int level);

/** Level a road vehicle drives on, INT16_MIN when it is on the surface. */
int16_t GetBuriedRoadLevelAt(int pixel_height);
/** Whether this tile may carry buried road at the given level. */
bool IsBuriedRoadTile(int level, TileIndex tile);

#endif /* UNDERGROUND_ROAD_H */
