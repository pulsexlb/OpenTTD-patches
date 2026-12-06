/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "stdafx.h"
#include "underground_road.h"

#include <algorithm>
#include <bit>
#include <queue>
#include <array>
#include <set>

#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "economy_func.h"
#include "economy_type.h"
#include "landscape.h"
#include "landscape_cmd.h"
#include "map_func.h"
#include "window_type.h"
#include "object.h"
#include "object_base.h"
#include "object_type.h"
#include "road.h"
#include "road_func.h"
#include "road_map.h"
#include "roadstop_base.h"
#include "roadveh.h"
#include "settings_type.h"
#include "slope_func.h"
#include "sprite.h"
#include "station_base.h"
#include "station_cmd.h"
#include "station_map.h"
#include "station_func.h"
#include "newgrf_roadstop.h"
#include "newgrf_roadtype.h"
#include "tile_map.h"
#include "tile_cmd.h"
#include "tunnel_map.h"
#include "bridge_map.h"
#include "table/strings.h"
#include "table/sprites.h"
#include "underground_rail.h"
#include "vehicle_base.h"
#include "viewport_func.h"
#include "vehicle_func.h"
#include "zoning.h"
#include "bridge_map.h"
#include "infrastructure_func.h"
#include "widgets/station_widget.h"
#include "company_gui.h"
#include "blueprint.h"
#include "station_cmd.h"

extern const TrackBits _road_trackbits[16];

BuriedRoadMap _buried_roads;
std::map<TileIndex, uint8_t> _unfinished_road_portals;

/** Bumped whenever buried road changes, so cached vehicle paths are discarded. */
static uint64_t _buried_road_generation = 0;

uint64_t GetBuriedRoadLayoutGeneration()
{
	return _buried_road_generation;
}

bool IsBuriedRoadTile(int level, TileIndex tile)
{
	return FindBuriedRoadTile(level, tile) != _buried_roads.end();
}

int16_t GetBuriedRoadLevelAt(int pixel_height)
{
	return static_cast<int16_t>(GetUndergroundDisplayLevel(pixel_height));
}

void NotifyBuriedRoadLayoutChange()
{
	++_buried_road_generation;
	/* Cached vehicle paths are keyed on this counter; a new buried tile changes
	 * which mouths are connected, so every cached path is stale. */
	++_road_layout_change_counter;
	for (RoadVehicle *v : RoadVehicle::Iterate()) {
		v->cached_path.reset();
	}
	MarkAllViewportMapLandscapesDirty();
	MarkWholeScreenDirty();
}

/** Rebuild the station back-references a loaded savegame cannot carry. */
void RebuildBuriedRoadFacilities()
{
	for (auto &[key, road] : _buried_roads) {
		/* A grade or a mouth record with a single piece is half a road: nothing can
		 * drive on it (_road_trackbits maps it to no track at all). Older saves hold
		 * such halves, laid by the portal tool on an existing grade. Complete them. */
		const DiagDirection along = road.uphill != DiagDirection::Invalid ? road.uphill : GetRoadPortalDirection(road.tile);
		if (std::has_single_bit(road.bits) && along != DiagDirection::Invalid) {
			road.bits |= DiagDirToRoadBits(ReverseDiagDir(along)).base();
		}
	}
	for (BaseStation *st : BaseStation::Iterate()) st->buried_road_levels.clear();
	for (auto &[key, road] : _buried_roads) {
		if (road.facility != UINT16_MAX) {
			if (auto *st = Station::GetIfValid(StationID{road.facility}); st != nullptr) {
				st->buried_road_levels.insert(road.level);
				st->buried_levels.insert(road.level);
			}
		}
		if (road.facility == UINT16_MAX) continue;
		if (!Station::IsValidID(StationID{road.facility})) road.facility = UINT16_MAX;
	}
	for (auto &[key, road] : _buried_roads) {
		if (road.stop == UINT16_MAX) continue;
		if (!RoadStop::IsValidID(RoadStopID{road.stop})) {
			road.stop = UINT16_MAX;
			road.stop_kind = 0;
			road.bay_dir = DiagDirection::Invalid;
		}
	}
}

/* ---- Vehicle side ---- */

/**
 * Level on which a vehicle leaves the ramp tile of `road` in direction `travel`.
 * The record's uphill direction is the first guess. The terrain may rise again
 * while the road carries on on the lower plane; the road on the next tile, or a
 * mouth there, then decides, and the lower end is used when nothing continues on
 * the upper one.
 */
int16_t GetBuriedRoadExitLevel(const BuriedRoad &road, DiagDirection travel)
{
	const int16_t upper = static_cast<int16_t>(road.level + (travel == road.uphill ? 1 : 0));
	const int16_t lower = static_cast<int16_t>(road.level + (travel == road.uphill ? 0 : 1));
	if (road.uphill == DiagDirection::Invalid) return road.level;
	const TileIndexDiffC offs = TileIndexDiffCByDiagDir(travel);
	const TileIndex next = TileAddWrap(road.tile, offs.x, offs.y);
	if (!IsValidTile(next)) return upper;
	if (FindBuriedRoadTile(upper, next) != _buried_roads.end() || IsRoadPortalExit(next, travel, upper)) return upper;
	if (lower >= -16 && (FindBuriedRoadTile(lower, next) != _buried_roads.end() || IsRoadPortalExit(next, travel, lower))) return lower;
	return upper;
}

bool IsBuriedRoadUsableBy(const BuriedRoad &road, const RoadVehicle *v)
{
	return IsInfraUsageAllowed(VehicleType::Road, v->owner, static_cast<Owner>(road.owner)) &&
			HasPowerOnRoad(v->roadtype, static_cast<RoadType>(road.roadtype));
}

bool IsBuriedRoadInfraAllowed(const RoadVehicle *v)
{
	const auto road = FindBuriedRoadTile(v->buried_level, v->tile);
	return road != _buried_roads.end() && IsBuriedRoadUsableBy(road->second, v);
}

bool IsRoadPortalEntrance(const RoadVehicle *v, TileIndex tile, DiagDirection travel)
{
	const auto portal = _unfinished_road_portals.find(tile);
	if (portal == _unfinished_road_portals.end() || GetRoadPortalDirection(tile) != travel) return false;
	return IsInfraTileUsageAllowed(VehicleType::Road, v->owner, tile) && HasPowerOnRoad(v->roadtype, static_cast<RoadType>(portal->second));
}

TileIndex GetRoadPortalApproach(TileIndex tile, Trackdir td, const RoadVehicle *v)
{
	if (!IsValidTile(tile)) return INVALID_TILE;
	const DiagDirection exitdir = TrackdirToExitdir(td);
	if (IsRoadPortalEntrance(v, tile, exitdir)) return tile;
	const TileIndexDiffC offs = TileIndexDiffCByDiagDir(exitdir);
	const TileIndex next = TileAddWrap(tile, offs.x, offs.y);
	return IsRoadPortalEntrance(v, next, exitdir) ? next : INVALID_TILE;
}

bool IsRoadPortalExit(TileIndex tile, DiagDirection travel, int16_t level)
{
	/* The mouth opens the layer between its lowest and highest corner. */
	return level != INT16_MIN && level == GetTileZ(tile) && _unfinished_road_portals.contains(tile) &&
			GetRoadPortalDirection(tile) == ReverseDiagDir(travel);
}

int16_t GetBuriedRoadLevelAhead(const RoadVehicle *v, DiagDirection travel)
{
	if (v->buried_level == INT16_MIN) {
		return IsRoadPortalEntrance(v, v->tile, travel) ? static_cast<int16_t>(GetTileZ(v->tile)) : INT16_MIN;
	}
	/* A ramp tile climbs one level when it is left uphill and drops back when it is
	 * left downhill. The record sits on the lower plane, so the far end is derived
	 * from the record's level rather than from the plane the vehicle came in on. */
	const auto road = FindBuriedRoadTile(v->buried_level, v->tile);
	if (road != _buried_roads.end() && road->second.uphill != DiagDirection::Invalid) {
		return GetBuriedRoadExitLevel(road->second, travel);
	}
	return v->buried_level;
}

TrackdirBits GetBuriedRoadTrackdirs(const RoadVehicle *v, TileIndex tile, int16_t level)
{
	const auto road = FindBuriedRoadTile(level, tile);
	if (road == _buried_roads.end()) {
		return TRACKDIR_BIT_NONE;
	}
	if (!IsBuriedRoadUsableBy(road->second, v)) {
		return TRACKDIR_BIT_NONE;
	}
	const BuriedRoad &piece = road->second;
	if (piece.stop_kind == 2) {
		/* A bay admits its own vehicle type from its open side only, and no articulated vehicle. */
		if (piece.stop_type != (v->IsBus() ? 0 : 1) || v->HasArticulatedPart()) return TRACKDIR_BIT_NONE;
		/* The bay opens towards bay_dir, so a vehicle drives in the opposite way, as on the surface. */
		return TrackdirToTrackdirBits(DiagDirToDiagTrackdir(ReverseDiagDir(piece.bay_dir)));
	}
	/* Same encoding as an ordinary road tile without one-way restrictions. */
	/* The table holds track bits; a road carries both directions, as in GetTileTrackStatus_Road(). */
	return static_cast<TrackdirBits>(static_cast<uint>(_road_trackbits[piece.bits & 0xF]) * 0x101);
}

/**
 * Explore the buried network a vehicle reaches by leaving `from` in direction `travel`.
 * The search is a shortest-path walk that keeps level and travel direction apart;
 * two crossing levels never merge.
 */
static BuriedRoadConnections SearchBuriedRoad(const RoadVehicle *v, TileIndex from, int level, DiagDirection travel,
		const Station *goal_station, TileIndex route_exit)
{
	BuriedRoadConnections result;
	if (v == nullptr || !IsValidTile(from) || !IsValidDiagDirection(travel) || level < -16) return result;
	const TileIndexDiffC offs = TileIndexDiffCByDiagDir(travel);
	const TileIndex first_tile = TileAddWrap(from, offs.x, offs.y);
	if (!IsValidTile(first_tile)) return result;

	using Position = std::tuple<TileIndex, int, DiagDirection>;
	struct Node {
		uint cost;
		size_t sequence;
		Position position;
		bool operator<(const Node &other) const { return std::tie(cost, sequence) > std::tie(other.cost, other.sequence); }
	};
	std::priority_queue<Node> frontier;
	std::map<Position, uint> best_cost;
	std::map<Position, std::pair<Position, BuriedRoadStep>> predecessors;
	std::map<TileIndex, Position> exit_ends;
	std::map<TileIndex, BuriedRoadStep> exit_steps;

	const Position first{first_tile, level, travel};
	frontier.push({0, 0, first});
	best_cost.emplace(first, 0);
	size_t sequence = 1;
	/* Far beyond any drivable network; only guards against runaway searches. */
	const uint max_cost = 4096;

	auto record_exit = [&](TileIndex exit, uint cost, const Position &end, BuriedRoadStep step) {
		if (!result.exits.try_emplace(exit, cost).second) return false;
		exit_ends.emplace(exit, end);
		exit_steps.emplace(exit, step);
		return true;
	};

	while (!frontier.empty()) {
		const Node node = frontier.top();
		frontier.pop();
		const auto &[tile, lvl, dir] = node.position;
		if (!IsValidTile(tile) || node.cost > max_cost) continue;
		const auto known = best_cost.find(node.position);
		if (known == best_cost.end() || known->second != node.cost) continue;

		/* Another mouth is an exit when the road runs into it from below. Adjacent
		 * openings of a hill one tile thick connect without any buried road. */
		if (IsRoadPortalExit(tile, dir, static_cast<int16_t>(lvl))) {
			record_exit(tile, node.cost + 1, node.position, BuriedRoadStep{tile, INT16_MIN, INT16_MIN, dir});
			continue;
		}

		const auto road = FindBuriedRoadTile(lvl, tile);
		if (road == _buried_roads.end()) continue;
		const BuriedRoad &piece = road->second;
		if (!IsBuriedRoadUsableBy(piece, v)) continue;

		const BuriedRoadStep here{tile, static_cast<int16_t>(lvl), static_cast<int16_t>(lvl), dir};
		if (goal_station != nullptr && piece.facility == goal_station->index.base() && piece.stop_kind != 0) {
			const bool bay_ok = piece.stop_kind != 2 || (ReverseDiagDir(piece.bay_dir) == dir && piece.stop_type == (v->IsBus() ? 0 : 1) && !v->HasArticulatedPart());
			if (bay_ok && record_exit(tile, node.cost + 1, node.position, here)) {
				result.goal = tile;
				result.goal_direction = dir;
			}
			/* First arrival is the shortest route to any stop of the station. */
			break;
		}
		/* A bay is a dead end for through traffic. */
		if (piece.stop_kind == 2) continue;

		int out = lvl;
		if (piece.uphill != DiagDirection::Invalid) {
			if (dir != piece.uphill && dir != ReverseDiagDir(piece.uphill)) continue;
			out = GetBuriedRoadExitLevel(piece, dir);
		}
		const uint cost = node.cost + 1;
		/* Straight on: leave towards the edge the vehicle is heading for. */
		if ((static_cast<RoadBits>(piece.bits) & DiagDirToRoadBits(dir)).Any()) {
			const TileIndexDiffC offs = TileIndexDiffCByDiagDir(dir);
			const TileIndex next = TileAddWrap(tile, offs.x, offs.y);
			const auto next_road = IsValidTile(next) ? FindBuriedRoadTile(out, next) : _buried_roads.end();
			if (IsValidTile(next) && (next_road == _buried_roads.end() || IsBuriedRoadUsableBy(next_road->second, v))) {
				const Position successor{next, out, dir};
				const auto [best, fresh] = best_cost.try_emplace(successor, cost);
				if (fresh || cost < best->second) {
					best->second = cost;
					predecessors.insert_or_assign(successor, std::make_pair(node.position, here));
					frontier.push({cost, sequence++, successor});
				}
			}
		}

		/* A junction may also be crossed with a turn: the vehicle stays on this tile
		 * and leaves it towards another edge, which only needs the piece it entered by
		 * and the piece it leaves through. The turn is stored as one step with the
		 * exit direction, so the route lists the tile once, like the straight case.
		 * A grade is straight and has no turns. */
		if (piece.uphill != DiagDirection::Invalid || !(static_cast<RoadBits>(piece.bits) & DiagDirToRoadBits(ReverseDiagDir(dir))).Any()) continue;
		const auto behind = predecessors.find(node.position);
		const Position before = behind == predecessors.end() ? node.position : behind->second.first;
		for (DiagDirection exit : {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
			if (exit == dir || exit == ReverseDiagDir(dir)) continue;
			if (!(static_cast<RoadBits>(piece.bits) & DiagDirToRoadBits(exit)).Any()) continue;
			const Position turn{tile, lvl, exit};
			const auto [turn_best, turn_fresh] = best_cost.try_emplace(turn, cost);
			if (!turn_fresh && cost >= turn_best->second) continue;
			turn_best->second = cost;
			predecessors.insert_or_assign(turn, std::make_pair(before, BuriedRoadStep{tile, static_cast<int16_t>(lvl), static_cast<int16_t>(lvl), exit}));
			frontier.push({cost, sequence++, turn});
		}
	}

	const TileIndex wanted = route_exit != INVALID_TILE ? route_exit : result.goal;
	if (wanted == INVALID_TILE) return result;
	const auto end = exit_ends.find(wanted);
	if (end == exit_ends.end()) return result;
	result.route.push_back(exit_steps.at(wanted));
	for (Position pos = end->second; pos != first;) {
		const auto previous = predecessors.find(pos);
		if (previous == predecessors.end()) {
			result.route.clear();
			return result;
		}
		result.route.push_back(previous->second.second);
		pos = previous->second.first;
	}
	std::reverse(result.route.begin(), result.route.end());
	return result;
}

BuriedRoadConnections FindBuriedRoadConnections(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel,
		const Station *goal_station, TileIndex route_exit)
{
	return SearchBuriedRoad(v, from, level, travel, goal_station, route_exit);
}

std::pair<const BuriedRoad *, RoadBits> GetBuriedRoadForView(int level, TileIndex tile)
{
	const auto it = FindBuriedRoadTile(level, tile);
	if (it == _buried_roads.end()) return {nullptr, ROAD_NONE};
	/* A ramp belongs to two planes but must only be drawn once per plane. */
	if (it->second.level != level && it->second.uphill == DiagDirection::Invalid) return {nullptr, ROAD_NONE};
	return {&it->second, static_cast<RoadBits>(it->second.bits)};
}

void DrawBuriedRoad(TileInfo *ti, const BuriedRoad &road)
{
	const RoadBits bits = static_cast<RoadBits>(road.bits);
	if (bits.None()) return;
	if (road.portal_mouth) {
		DrawRoadPortalMouth(ti, road.uphill, road.roadtype);
		return;
	}
	extern uint GetRoadSpriteOffset(Slope slope, RoadBits bits);
	/* Draw the ground sprite directly. DrawRoadBits() would inspect the real map
	 * tile (which may be a station or depot) and paint its overlays and trams. */
	/* Match the surface road's Barren roadside: the bare-land palette turns
	 * the grass sprite into exposed earth. */
	const uint offset = GetRoadSpriteOffset(ti->tileh, bits);
	const RoadType road_rt = static_cast<RoadType>(road.roadtype);
	const RoadTypeInfo *rti = road_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(road_rt);
	if (rti != nullptr && rti->UsesOverlay()) {
		/* NewGRF roads draw a bare cut face and supply their own ground/overlay. */
		DrawGroundSprite(SPR_FLAT_GRASS_TILE + SlopeToSpriteOffset(ti->tileh), PALETTE_TO_BARE_LAND);
		const SpriteID ground = GetCustomRoadSprite(rti, ti->tile, RoadSpriteType::Ground);
		if (ground != 0) DrawGroundSprite(ground + offset, PALETTE_TO_BARE_LAND);
		const SpriteID overlay = GetCustomRoadSprite(rti, ti->tile, RoadSpriteType::Overlay);
		if (overlay != 0) DrawGroundSprite(overlay + offset, PALETTE_TO_BARE_LAND);
	} else {
		DrawGroundSprite(SPR_ROAD_Y + offset, PALETTE_TO_BARE_LAND);
	}
	if (road.stop_kind != 0) {
		/* Draw exactly like a surface road stop: its base layout supplies the
		 * pavement/road ground sprite and the canopy as child sprites. No
		 * Station tile exists, so use the fields saved on the buried road. */
		const StationType type = road.stop_type == static_cast<uint8_t>(RoadStopType::Truck) ? StationType::Truck : StationType::Bus;
		const int view = road.stop_kind == 2 ? to_underlying(road.bay_dir) :
				GFX_TRUCK_BUS_DRIVETHROUGH_OFFSET + road.stop_axis;
		PaletteID palette = PAL_NONE;
		Station *st = Station::GetIfValid(StationID{road.facility});
		if (st != nullptr && Company::IsValidID(st->owner)) palette = GetCompanyPalette(st->owner);

		SpriteLayoutProcessor processor;
		DrawTileSpriteSpan span{PalSpriteID{}, GetStationTileLayout(type, view)->GetSequence()};
		const RoadStopSpec *spec = nullptr;
		if (st != nullptr && road.stop_specindex > 0 && road.stop_specindex < st->roadstop_speclist.size()) {
			spec = st->roadstop_speclist[road.stop_specindex].spec;
		}
		if (spec != nullptr) {
			const TileLayoutSpriteGroup *group = GetRoadStopLayout(ti, spec, st, type, view);
			if (group != nullptr) {
				processor = group->ProcessRegisters(nullptr);
				span = processor.GetLayout();
			}
		}
		/* Ground first (pavement / paved straight), then the canopy sequence. */
		SpriteID ground = span.ground.sprite;
		PaletteID gpal = span.ground.pal;
		if (GB(ground, 0, SPRITE_WIDTH) != 0) {
			gpal = SpriteLayoutPaletteTransform(ground, gpal, palette);
			DrawGroundSprite(ground, gpal);
		}
		/* Road NewGRF supplies its own surface, as on a surface stop. */
		RoadStopDrawModes draw_mode{};
		if (spec != nullptr) draw_mode = spec->draw_mode;
		else draw_mode = {RoadStopDrawMode::Road, RoadStopDrawMode::Overlay};
		const RoadType road_rt = static_cast<RoadType>(road.roadtype);
		const RoadTypeInfo *road_rti = road_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(road_rt);
		if (road_rti != nullptr && road_rti->UsesOverlay()) {
			if (road.stop_kind == 1) {
				if (draw_mode.Test(RoadStopDrawMode::Overlay)) {
					const uint offset = road.stop_axis == 0 ? 1 : 0;
					DrawRoadOverlays(ti, PAL_NONE, road_rti, nullptr, offset, offset);
				}
			} else if (draw_mode.Test(RoadStopDrawMode::Road)) {
				SpriteID road_ground = GetCustomRoadSprite(road_rti, ti->tile, RoadSpriteType::Roadstop);
				if (road_ground != 0) DrawGroundSprite(road_ground + view, PAL_NONE);
			}
		}
		DrawRailTileSeq(ti, &span, TransparencyOption::Buildings, 0, 0, palette);
	}
}

/** Draw the mouth of a surface road portal instead of the owned-land marker. */
void DrawRoadPortalMouth(TileInfo *ti, DiagDirection dir, [[maybe_unused]] uint8_t roadtype)
{
	if (dir == DiagDirection::Invalid) return;
	static constexpr std::array<SpriteBounds, 4> roof_bounds{{
			{{0, 1, BB_Z_SEPARATOR}, {TILE_SIZE, TILE_SIZE - 1, 1}, {TILE_SIZE - 1, TILE_SIZE - 2, -BB_Z_SEPARATOR}}, // NE
			{{1, 0, BB_Z_SEPARATOR}, {TILE_SIZE - 1, TILE_SIZE, 1}, {TILE_SIZE - 2, TILE_SIZE - 1, -BB_Z_SEPARATOR}}, // SE
			{{0, 1, BB_Z_SEPARATOR}, {TILE_SIZE, TILE_SIZE - 1, 1}, {TILE_SIZE - 1, TILE_SIZE - 2, -BB_Z_SEPARATOR}}, // SW
			{{1, 0, BB_Z_SEPARATOR}, {TILE_SIZE - 1, TILE_SIZE, 1}, {TILE_SIZE - 2, TILE_SIZE - 1, -BB_Z_SEPARATOR}}, // NW
	}};
	const SpriteID image = SPR_TUNNEL_ENTRY_REAR_ROAD + to_underlying(dir) * 2;
	DrawGroundSprite(image, PAL_NONE);
	AddSortableSpriteToDraw(image + 1, PAL_NONE, *ti, roof_bounds[to_underlying(dir)]);
}

/** A bridge too low over the mouth, or with supports across its opening, blocks the road. */
static bool HasRoadPortalBridgeClearance(TileIndex tile, DiagDirection uphill)
{
	if (!IsBridgeAbove(tile)) return true;
	const auto bridge = GetBridgeAboveInfo(tile);
	if (bridge.height <= GetTileMaxZ(tile)) return false;
	const auto road_ends = DiagDirToAxis(uphill) == Axis::X ? BPPF_EDGE_NE | BPPF_EDGE_SW : BPPF_EDGE_NW | BPPF_EDGE_SE;
	return (GetBridgeTilePillarFlags(tile, bridge) & road_ends) == 0;
}

/**
 * Lay or remove buried road along a straight line.
 * The command mirrors CmdBuriedTrack but carries no rail type, no signals and
 * no station facilities of its own.
 */
CommandCost CmdBuriedRoad(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t piece, int16_t level, bool remove)
{
	const RoadType rt = static_cast<RoadType>(type);
	const RoadBits bits = static_cast<RoadBits>(piece);
	if (!IsValidTile(start) || !IsValidTile(end) || !ValParamRoadType(rt) || RoadTypeIsTram(rt) ||
			bits.None() || !IsValidRoadBits(bits) || level < -16 || level > _settings_game.construction.map_height_limit ||
			!Company::IsValidID(_current_company)) return CMD_ERROR;

	/* Walk the request as a straight line; a single tile is its own direction. */
	std::vector<TileIndex> tiles;
	if (start == end) {
		tiles.push_back(start);
	} else {
		const DiagDirection dir = DiagdirBetweenTiles(start, end);
		if (dir == DiagDirection::Invalid) return CMD_ERROR;
		const TileIndexDiff step = TileOffsByDiagDir(dir);
		TileIndex tile = start;
		while (true) {
			tiles.push_back(tile);
			if (tile == end) break;
			tile = TileAdd(tile, step);
			if (!IsValidTile(tile) || tiles.size() > _settings_game.construction.max_tunnel_length) return CMD_ERROR;
		}
	}

	std::vector<std::tuple<TileIndex, uint8_t, int16_t>> changes;
	uint new_tiles = 0;
	uint removed_tiles = 0;
	for (TileIndex tile : tiles) {
		const auto [slope, z] = GetUndergroundGround(level, tile);
		if (!remove && slope != SLOPE_FLAT) {
			const DiagDirection inclined = GetInclinedSlopeDirection(slope);
			if (inclined == DiagDirection::Invalid || !(bits & DiagDirToRoadBits(inclined)).Any()) return CommandCost(STR_UNDERGROUND_GRADE_ERROR);
		}
		if (!remove && slope == SLOPE_FLAT) {
			const auto [above_slope, above] = GetUndergroundGround(level + 1, tile);
			if (above < level || (above == level && above_slope != SLOPE_FLAT)) return CommandCost(STR_ERROR_UNDERGROUND_NO_CLEARANCE);
		}
		/* A portal mouth is the boundary between the surface and this level, so
		 * the surface cover test must not reject road laid against it. */
		const auto it = FindBuriedRoadTile(z, tile);
		const bool is_portal = _unfinished_road_portals.contains(tile) ||
				(it != _buried_roads.end() && it->second.portal_mouth);
		if (!remove && !is_portal && int(GetTileZ(tile)) <= z + GetSlopeMaxZ(slope)) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
		if (IsTunnelInWay(tile, z)) return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
		/* No level crossings underground: rail and road never share a tile on one level. */
		if (FindBuriedTile(z, tile) != _buried_tracks.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_CROSSING);

		if (it != _buried_roads.end()) {
			auto owner = CheckOwnership(static_cast<Owner>(it->second.owner));
			if (owner.Failed()) return owner;
			/* A stop always sits on a plain road piece; it has to go before the tile changes. */
			if (it->second.facility != UINT16_MAX && it->second.stop_kind != 0) return CommandCost(STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
			if (it->second.roadtype != static_cast<uint8_t>(rt) && !remove) return CMD_ERROR;
			if (it->second.uphill != DiagDirection::Invalid &&
					!(bits & DiagDirToRoadBits(it->second.uphill)).Any()) return CMD_ERROR;
			if (remove) {
				for (const RoadVehicle *v : VehiclesOnTile<VehicleType::Road>(tile)) {
					if (v->buried_level == z) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
				}
			}
		}
		const uint8_t old = it == _buried_roads.end() ? 0 : it->second.bits;
		const uint8_t updated = remove ? old & ~bits.base() : old | bits.base();
		/* As on the surface, roads of another direction simply join into a junction.
		 * Only a grade stays straight: nothing may branch off a ramp. */
		if (!remove && it != _buried_roads.end() && it->second.uphill != DiagDirection::Invalid &&
				!IsStraightRoad(static_cast<RoadBits>(updated))) {
			return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
		}
		if (old != updated) {
			changes.emplace_back(tile, updated, static_cast<int16_t>(z));
			if (!remove && it == _buried_roads.end()) new_tiles++;
			if (remove && updated == 0 && it != _buried_roads.end() &&
					(it->second.uphill == DiagDirection::Invalid || it->second.level == z)) removed_tiles++;
		}
	}
	if (changes.empty()) return CommandCost(remove ? STR_ERROR_THERE_IS_NO_ROAD : STR_ERROR_ALREADY_BUILT);

	if (flags.Test(DoCommandFlag::Execute)) {
		for (const auto &[tile, updated, z] : changes) {
			const auto [slope, ground] = GetUndergroundGround(level, tile);
			const DiagDirection uphill = GetInclinedSlopeDirection(slope);
			auto it = FindBuriedRoadTile(z, tile);
			if (it == _buried_roads.end()) {
				_buried_roads[{z, tile}] = {tile, z, updated, static_cast<uint8_t>(_current_company.base()),
						static_cast<uint8_t>(rt), uphill};
			} else if (updated == 0 && (it->second.uphill == DiagDirection::Invalid || it->second.level == z)) {
				_buried_roads.erase(it);
			} else {
				it->second.bits = updated;
			}
		}
		NotifyBuriedRoadLayoutChange();
	}
	CommandCost cost(ExpensesType::Construction, (remove ? _price[Price::ClearRoad] : RoadBuildCost(rt)) * static_cast<int>(changes.size()));
	if (remove) {
		cost.AddCost(_price[Price::ClearTunnel] * static_cast<int>(removed_tiles));
	} else {
		cost.AddCost(_price[Price::BuildTunnel] * static_cast<int>(new_tiles));
	}
	return cost;
}

/** Whether buried road on the far side can connect through this face. */
static bool CanConnectToBuriedRoad(TileIndex tile, DiagDirection dir, int level, uint8_t roadtype)
{
	const TileIndexDiffC offs = TileIndexDiffCByDiagDir(dir);
	const TileIndex other = TileAddWrap(tile, offs.x, offs.y);
	if (!IsValidTile(other)) return false;
	const auto [slope, z] = GetUndergroundGround(level, other);
	const auto road = FindBuriedRoadTile(z, other);
	if (road == _buried_roads.end()) return false;
	/* Same rule as a surface road: the owner must be ours, the type the same, and the piece must reach back. */
	return road->second.owner == _current_company.base() && road->second.roadtype == roadtype &&
			(static_cast<RoadBits>(road->second.bits) & DiagDirToRoadBits(ReverseDiagDir(dir))).Any();
}

/**
 * Bulldoze the buried road of one tile on the cut plane, for CmdClearBuriedArea.
 * Validation and execution follow the flags exactly like the rail part of that
 * command: nothing changes unless the Execute flag is set.
 */
CommandCost ClearBuriedRoadAt(DoCommandFlags flags, TileIndex tile, int16_t level)
{
	const int z = GetUndergroundGround(level, tile).second;
	auto road = FindBuriedRoadTile(z, tile);
	if (road == _buried_roads.end() || road->second.bits == 0) return CommandCost(STR_ERROR_THERE_IS_NO_ROAD);
	if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
	/* A stop has to go before the road underneath it. */
	if (road->second.facility != UINT16_MAX && road->second.stop_kind != 0) {
		const uint8_t kind = road->second.stop_kind;
		const uint8_t type = road->second.stop_type;
		const uint8_t dir = static_cast<uint8_t>(kind == 2 ? road->second.bay_dir : DiagDirection::NE);
		auto ret = CmdBuriedRoadStation(flags, tile, tile, level, kind, road->second.roadtype, type, dir, true, ROADSTOP_CLASS_DFLT, 0);
		if (ret.Failed()) return ret;
	}
	for (const RoadVehicle *v : VehiclesOnTile<VehicleType::Road>(tile)) {
		if (v->buried_level == z) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		road = FindBuriedRoadTile(z, tile);
		if (road != _buried_roads.end()) {
			_buried_roads.erase(road);
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, z);
			NotifyBuriedRoadLayoutChange();
		}
	}
	return CommandCost(ExpensesType::Construction, _price[Price::ClearRoad] + _price[Price::ClearTunnel]);
}

/** Same stretch logic as CmdBuildLongRoad, on a buried level. */
CommandCost CmdBuildLongBuriedRoad(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t axis_byte, bool start_half, bool end_half, bool remove, int16_t level)
{
	const Axis axis = static_cast<Axis>(axis_byte);
	if (!IsValidTile(start) || !IsValidTile(end) || !IsValidAxis(axis) || level < -16 || level > _settings_game.construction.map_height_limit) return CMD_ERROR;
	if (axis == Axis::X && TileY(start) != TileY(end)) return CMD_ERROR;
	if (axis == Axis::Y && TileX(start) != TileX(end)) return CMD_ERROR;

	DiagDirection dir = AxisToDiagDir(axis);
	if (start > end || (start == end && start_half)) {
		dir = ReverseDiagDir(dir);
		start_half = !start_half;
		end_half = !end_half;
	}

	CommandCost cost(ExpensesType::Construction);
	CommandCost last_error = CMD_ERROR;
	TileIndex tile = start;
	bool had_success = false;
	for (;;) {
		RoadBits bits = AxisToRoadBits(axis);
		if (start != end) {
			if (tile == end && !CanConnectToBuriedRoad(tile, dir, level, type)) {
				bits = DiagDirToRoadBits(ReverseDiagDir(dir));
			} else if (tile == start && !CanConnectToBuriedRoad(tile, ReverseDiagDir(dir), level, type)) {
				bits = DiagDirToRoadBits(dir);
			}
		} else {
			if (tile == end && !end_half) bits &= DiagDirToRoadBits(ReverseDiagDir(dir));
			if (tile == start && start_half) bits &= DiagDirToRoadBits(dir);
		}
		CommandCost ret = CmdBuriedRoad(flags, tile, tile, type, bits.base(), level, remove);
		if (ret.Failed()) {
			last_error = std::move(ret);
			if (had_success) break;
		} else {
			had_success = true;
			cost.AddCost(ret.GetCost());
		}
		if (tile == end) break;
		tile += TileOffsByDiagDir(dir);
		if (!IsValidTile(tile)) break;
	}
	return had_success ? cost : last_error;
}

/** Open a mouth on the surface, or turn an existing buried tile into one. */
CommandCost CmdRoadUndergroundPortal(DoCommandFlags flags, TileIndex tile, uint8_t type, int16_t level)
{
	const RoadType rt = static_cast<RoadType>(type);
	if (!Company::IsValidID(_current_company) || !ValParamRoadType(rt) || RoadTypeIsTram(rt) || !IsValidTile(tile) ||
			!Object::CanAllocateItem()) return CMD_ERROR;
	if (level != INT16_MIN && (level < -16 || level > _settings_game.construction.map_height_limit)) return CMD_ERROR;

	if (level != INT16_MIN && int(GetTileZ(tile)) > level) {
		const auto [slope, z] = GetUndergroundGround(level, tile);
		auto road = FindBuriedRoadTile(z, tile);
		DiagDirection uphill = GetInclinedSlopeDirection(slope);
		if (road != _buried_roads.end() && road->second.uphill != DiagDirection::Invalid) uphill = road->second.uphill;
		if (uphill == DiagDirection::Invalid) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
		/* The record keeps the uphill half; what is laid is the whole straight piece,
		 * because a lone half is not drivable, exactly as on the surface. */
		const RoadBits piece = DiagDirToRoadBits(uphill);
		const RoadBits straight = piece | DiagDirToRoadBits(ReverseDiagDir(uphill));
		const uint8_t rt_byte = static_cast<uint8_t>(rt);
		CommandCost cost(ExpensesType::Construction);
		if (road == _buried_roads.end() || road->second.bits == 0) {
			const bool new_tile = road == _buried_roads.end();
			auto ret = CmdBuriedRoad(flags, tile, tile, rt_byte, straight.base(), level, false);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());
			if (!new_tile) cost.AddCost(_price[Price::BuildTunnel]);
			if (!flags.Test(DoCommandFlag::Execute)) return cost;
			road = FindBuriedRoadTile(z, tile);
		} else {
			if (road->second.owner != _current_company.base() || road->second.roadtype != rt_byte ||
					road->second.bits != straight.base() || road->second.uphill != uphill ||
					road->second.facility != UINT16_MAX) return CMD_ERROR;
			if (road->second.portal_mouth) return CommandCost(STR_ERROR_ALREADY_BUILT);
			cost.AddCost(_price[Price::BuildTunnel]);
		}
		if (flags.Test(DoCommandFlag::Execute)) {
			road->second.portal_mouth = true;
			MarkTileDirtyByTile(tile);
			NotifyBuriedRoadLayoutChange();
		}
		return cost;
	}

	/* The mouth must be an inclined, clear slope, clear of tunnels and bridges, and must not replace a rail portal. */
	const DiagDirection uphill = GetRoadPortalDirection(tile);
	if (uphill == DiagDirection::Invalid || HasTileWaterGround(tile) || _unfinished_road_portals.contains(tile) ||
			_unfinished_portals.contains(tile) || IsTileType(tile, TileType::TunnelBridge) ||
			IsTunnelInWay(tile, GetTileZ(tile)) || !HasRoadPortalBridgeClearance(tile, uphill)) return CommandCost(STR_ERROR_UNDERGROUND_PORTALS);
	auto clear = Command<Commands::LandscapeClear>::Do(flags, tile);
	if (clear.Failed()) return clear;
	if (flags.Test(DoCommandFlag::Execute)) {
		BuildObject(OBJECT_OWNED_LAND, tile, _current_company);
		_unfinished_road_portals.emplace(tile, static_cast<uint8_t>(rt));
		RecordBlueprintUndoPortal(tile, INT16_MIN);
		MarkTileDirtyByTile(tile);
		NotifyBuriedRoadLayoutChange();
	}
	clear.AddCost(_price[Price::BuildTunnel] + RoadBuildCost(rt));
	return clear;
}

/** Forget the stop record of a buried tile; the road underneath stays. */
static void ClearBuriedRoadStop(BuriedRoad &road)
{
	road.facility = UINT16_MAX;
	road.stop = UINT16_MAX;
	road.stop_kind = 0;
	road.bay_dir = DiagDirection::Invalid;
}

/** Whether anything of this station is still buried on the cut plane. */
static bool StationHasBuriedFacilityAt(const BaseStation *st, int level)
{
	for (auto it = _buried_tracks.lower_bound(std::make_pair(level, TileIndex{})); it != _buried_tracks.end() && it->first.first == level; ++it) {
		if (it->second.facility == st->index.base()) return true;
	}
	for (auto it = _buried_roads.lower_bound(std::make_pair(level, TileIndex{})); it != _buried_roads.end() && it->first.first == level; ++it) {
		if (it->second.facility == st->index.base()) return true;
	}
	return false;
}

/** The tiles of the stop being dragged: a drive-through stop follows its road axis, a bay stop is one tile. */
static std::vector<TileIndex> BuriedRoadStopTiles(TileIndex start, TileIndex end, uint8_t kind, DiagDirection dir)
{
	std::vector<TileIndex> tiles{start};
	if (kind != 1 || start == end) return tiles;
	const TileIndexDiffC step = TileIndexDiffCByDiagDir(dir);
	/* Walk both ways along the stop's axis; the drag may run against the travel direction. */
	const int dx = static_cast<int>(TileX(end)) - static_cast<int>(TileX(start));
	const int dy = static_cast<int>(TileY(end)) - static_cast<int>(TileY(start));
	const bool along = (step.x != 0) ? (dy == 0) : (dx == 0);
	if (!along) return tiles;
	const int sign = (step.x * dx + step.y * dy) >= 0 ? 1 : -1;
	TileIndex tile = start;
	while (tile != end) {
		tile = TileAddWrap(tile, sign * step.x, sign * step.y);
		if (!IsValidTile(tile)) break;
		tiles.push_back(tile);
	}
	return tiles;
}

/** Place or remove one underground road stop. */
static CommandCost BuriedRoadStationAt(DoCommandFlags flags, TileIndex tile, int16_t level, uint8_t kind, RoadType rt,
		RoadStopType stop_type, DiagDirection dir, bool remove, Station *&join, const RoadStopSpec *statspec)
{
	const auto [slope, z] = GetUndergroundGround(level, tile);
	auto road = FindBuriedRoadTile(z, tile);
	CommandCost cost(ExpensesType::Construction);
	const bool truck = stop_type == RoadStopType::Truck;

	if (remove) {
		if (road == _buried_roads.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_ROAD_STOP);
		if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
		if (road->second.stop_kind == 0 || road->second.stop == UINT16_MAX) return CommandCost(STR_ERROR_UNDERGROUND_NO_ROAD_STOP);
		RoadStop *rs = RoadStop::GetIfValid(RoadStopID{road->second.stop});
		Station *st = rs == nullptr ? nullptr : Station::GetIfValid(StationID{road->second.facility});
		if (rs == nullptr || st == nullptr) {
			/* Nothing but the record is left: drop it. */
			if (flags.Test(DoCommandFlag::Execute)) ClearBuriedRoadStop(road->second);
			return cost;
		}
		for (const RoadVehicle *v : VehiclesOnTile<VehicleType::Road>(tile)) {
			if (v->buried_level == z) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
		}
		if (flags.Test(DoCommandFlag::Execute)) {
			const bool is_truck = road->second.stop_type == static_cast<uint8_t>(RoadStopType::Truck);
			RoadStop **primary = is_truck ? &st->truck_stops : &st->bus_stops;
			TileArea *area = is_truck ? &st->truck_station : &st->bus_station;
			RoadStop **slot = primary;
			while (*slot != nullptr && *slot != rs) slot = &(*slot)->next;
			if (*slot == rs) *slot = rs->next;
			/* Rebuild the area from the stops that remain; the list is the truth. */
			area->Clear();
			for (const RoadStop *left = *primary; left != nullptr; left = left->next) area->Add(left->xy);
			st->facilities.Reset(is_truck ? StationFacility::TruckStop : StationFacility::BusStop);
			if (*primary != nullptr) st->facilities.Set(is_truck ? StationFacility::TruckStop : StationFacility::BusStop);
			st->rect.AfterRemoveTile(st, tile);
			Company::Get(st->owner)->infrastructure.station--;
			if (rs->IsDriveThroughStop()) rs->ClearDriveThrough();
			delete rs;
			ClearBuriedRoadStop(road->second);
			if (!StationHasBuriedFacilityAt(st, z)) {
				st->buried_road_levels.erase(z);
				st->buried_levels.erase(z);
			}
			st->buried_level = st->buried_levels.empty() ? INT16_MIN : *st->buried_levels.begin();
			if (!st->IsInUse()) st->delete_ctr = 0; // let StationHandleBigTick reap an empty station
			ZoningMarkDirtyStationCoverageArea(st);
			st->UpdateVirtCoord();
			InvalidateWindowData(WindowClass::StationList, st->owner, 0);
			SetWindowWidgetDirty(WindowClass::StationView, st->index, WID_SV_ROADVEHS);
			DirtyCompanyInfrastructureWindows(st->owner);
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, z);
		}
		return cost;
	}

	/* Lay only the road the stop needs, as a surface stop does: a straight
	 * road along the stop axis for a drive-through stop, a single approach
	 * road for a bay stop. */
	const RoadBits stop_bits = kind == 2 ? DiagDirToRoadBits(dir) : AxisToRoadBits(DiagDirToAxis(dir));
	if (road == _buried_roads.end() || !(static_cast<RoadBits>(road->second.bits) & stop_bits).All(stop_bits)) {
		if (road != _buried_roads.end()) {
			/* The owner and type checks come first, so the road command only reports terrain problems. */
			if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
			if (road->second.roadtype != static_cast<uint8_t>(rt) || road->second.uphill != DiagDirection::Invalid) return CMD_ERROR;
			if (road->second.stop_kind != 0) return CommandCost(STR_ERROR_ALREADY_BUILT);
		}
		auto ret = CmdBuriedRoad(flags, tile, tile, static_cast<uint8_t>(rt), stop_bits.base(), level, false);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());
	} else {
		if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
		if (road->second.roadtype != static_cast<uint8_t>(rt) || road->second.uphill != DiagDirection::Invalid) return CMD_ERROR;
		if (road->second.stop_kind != 0) return CommandCost(STR_ERROR_ALREADY_BUILT);
	}

	/* Authority and station allocation in memory only: no map tile is changed. */
	extern CommandCost CheckIfAuthorityAllowsNewStation(TileIndex tile, DoCommandFlags flags);
	extern CommandCost BuildStationPart(Station **st, DoCommandFlags flags, bool reuse, TileArea area, StationNaming name_class);
	auto ret = CheckIfAuthorityAllowsNewStation(tile, flags);
	if (ret.Failed()) return ret;
	cost.AddCost(ret.GetCost());

	/* Like a surface stop, a buried one joins the station next to it. */
	ret = FindAdjacentUndergroundStation(TileArea(tile, 1, 1), level, _current_company, join);
	if (ret.Failed()) return ret;
	ret = BuildStationPart(&join, flags, join != nullptr, TileArea(tile, 1, 1), StationNaming::Road);
	if (ret.Failed()) return ret;
	cost.AddCost(ret.GetCost());

	if (!RoadStop::CanAllocateItem(1)) return CommandCost(truck ? STR_ERROR_TOO_MANY_TRUCK_STOPS : STR_ERROR_TOO_MANY_BUS_STOPS);
	int specindex = AllocateRoadStopSpecToStation(statspec, join, flags.Test(DoCommandFlag::Execute));
	if (specindex < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);

	cost.AddCost(_price[truck ? Price::BuildStationTruck : Price::BuildStationBus]);
	if (flags.Test(DoCommandFlag::Execute)) {
		Station *st = join;
		RoadStop *rs = RoadStop::Create(tile);
		rs->level = z;
		rs->buried_drive_through = kind == 1;
		if (kind == 1) rs->MakeBuriedDriveThrough();
		RoadStop **slot = truck ? &st->truck_stops : &st->bus_stops;
		while (*slot != nullptr) slot = &(*slot)->next;
		*slot = rs;

		/* AddFacility sets owner/build_date/sign and refreshes order windows;
		 * assigning facilities directly leaves an unowned, invisible station. */
		st->AddFacility(truck ? StationFacility::TruckStop : StationFacility::BusStop, tile);
		st->buried_road_levels.insert(z);
		/* The viewport visibility test and catchment recompute both read
		 * buried_levels; a buried road stop must register there too. */
		st->buried_levels.insert(z);
		if (truck) st->truck_station.Add(tile);
		else st->bus_station.Add(tile);
		st->rect.BeforeAddTile(tile, StationRect::ADD_TRY);
		Company::Get(st->owner)->infrastructure.station++;

		road = FindBuriedRoadTile(z, tile);
		assert(road != _buried_roads.end());
		road->second.facility = st->index.base();
		road->second.stop = rs->index.base();
		road->second.stop_kind = kind;
		road->second.stop_type = static_cast<uint8_t>(stop_type);
		road->second.stop_specindex = static_cast<uint8_t>(specindex);
		road->second.stop_axis = static_cast<uint8_t>(DiagDirToAxis(dir));
		road->second.bay_dir = kind == 2 ? dir : DiagDirection::Invalid;
		/* MoveSign() short-circuits when xy is unchanged (Station::Create already
		 * set it to this tile), so force the sign/kdtree update explicitly, as
		 * the buried rail facility does. */
		st->UpdateVirtCoord();
		ZoningMarkDirtyStationCoverageArea(st);
		st->AfterStationTileSetChange(true, truck ? StationType::Truck : StationType::Bus);
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, z);
	}
	return cost;
}

/**
 * Place or remove an underground road stop.
 *
 * The stop is a memory-only Station plus a RoadStop hanging off it, exactly
 * as a buried rail platform is. No map tile is turned into a station; the
 * association lives in BuriedRoad.facility / BuriedRoad.stop.
 */
CommandCost CmdBuriedRoadStation(DoCommandFlags flags, TileIndex end, TileIndex start, int16_t level,
		uint8_t kind, uint8_t type, uint8_t stop_type_byte, uint8_t direction_byte, bool remove,
		RoadStopClassID spec_class, uint16_t spec_index)
{
	const RoadType rt = static_cast<RoadType>(type);
	const RoadStopType stop_type = static_cast<RoadStopType>(stop_type_byte);
	const DiagDirection dir = static_cast<DiagDirection>(direction_byte);
	if (kind == 0 || kind > 2 || stop_type >= RoadStopType::End || !ValParamRoadType(rt) || RoadTypeIsTram(rt) ||
			!IsValidDiagDirection(dir) || level < -16 || level > _settings_game.construction.map_height_limit ||
			!IsValidTile(start) || !IsValidTile(end) || !Company::IsValidID(_current_company)) return CMD_ERROR;
	if (spec_class.base() >= RoadStopClass::GetClassCount()) return CMD_ERROR;
	const RoadStopClass *cls = RoadStopClass::Get(spec_class);
	if (spec_index >= cls->GetSpecCount()) return CMD_ERROR;
	const RoadStopSpec *statspec = cls->GetSpec(spec_index);
	if (statspec != nullptr) {
		if (stop_type == RoadStopType::Truck && statspec->stop_type != ROADSTOPTYPE_FREIGHT && statspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (stop_type == RoadStopType::Bus && statspec->stop_type != ROADSTOPTYPE_PASSENGER && statspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (kind != 1 && statspec->flags.Test(RoadStopSpecFlag::DriveThroughOnly)) return CMD_ERROR;
	}

	/* Test and execute passes walk the same tiles, so they see identical state. */
	const std::vector<TileIndex> tiles = BuriedRoadStopTiles(start, end, kind, dir);
	CommandCost cost(ExpensesType::Construction);
	Station *join = nullptr;
	for (TileIndex tile : tiles) {
		auto ret = BuriedRoadStationAt(flags, tile, level, kind, rt, stop_type, dir, remove, join, statspec);
		if (ret.Failed()) {
			if (flags.Test(DoCommandFlag::Execute) || tile == tiles.front()) return ret;
			/* Removal continues past tiles that hold no stop. */
			if (!remove) return ret;
			continue;
		}
		cost.AddCost(ret.GetCost());
	}
	if (flags.Test(DoCommandFlag::Execute)) NotifyBuriedRoadLayoutChange();
	return cost;
}

/** The road stop object serving a buried tile, or nullptr. */
RoadStop *GetBuriedRoadStop(TileIndex tile, int16_t level)
{
	if (level == INT16_MIN) return nullptr;
	const auto road = FindBuriedRoadTile(level, tile);
	if (road == _buried_roads.end() || road->second.stop == UINT16_MAX) return nullptr;
	return RoadStop::GetIfValid(RoadStopID{road->second.stop});
}

bool IsBuriedRoadStopUsableBy(const RoadStop *rs, const RoadVehicle *v)
{
	if (rs->level == INT16_MIN) return false;
	const auto road = FindBuriedRoadTile(rs->level, rs->xy);
	return road != _buried_roads.end() && road->second.stop == rs->index.base() && IsBuriedRoadUsableBy(road->second, v);
}

/** Stop kind on the plane the vehicle drives on: 0 none, 1 drive-through, 2 bay. */
uint8_t GetBuriedRoadStopKind(TileIndex tile, int16_t level)
{
	if (level == INT16_MIN) return 0;
	const auto road = FindBuriedRoadTile(level, tile);
	return road == _buried_roads.end() ? 0 : road->second.stop_kind;
}

/** The deck stop a front vehicle is serving while crossing a road bridge, nullptr otherwise. */
static RoadStop *GetDeckRoadStopOfVehicle(const RoadVehicle *v)
{
	if (!v->IsFrontEngine() || v->state != RVSB_WORMHOLE || v->buried_level != INT16_MIN || !IsBridgeTile(v->tile)) return nullptr;
	const Order &order = v->current_order;
	if (!order.IsType(OT_LOADING) && !order.IsType(OT_LEAVESTATION) &&
			!(order.IsType(OT_GOTO_STATION) && order.GetDestination() == v->last_station_visited)) return nullptr;
	if (!BridgeHasRoadStop(v->tile)) return nullptr;
	RoadStop *rs = GetBridgeRoadStop(TileVirtXY(v->x_pos, v->y_pos)).rs;
	return rs != nullptr && rs->deck_ramp == std::min(v->tile, GetOtherBridgeEnd(v->tile)) ? rs : nullptr;
}

/** The road stop serving this vehicle on the plane it drives on. */
RoadStop *GetRoadStopForVehicle(const RoadVehicle *v)
{
	if (RoadStop *deck = GetDeckRoadStopOfVehicle(v); deck != nullptr) return deck;
	if (v->buried_level == INT16_MIN) {
		if (!IsStationRoadStop(v->tile)) return nullptr;
		return RoadStop::GetByTile(v->tile, GetRoadStopType(v->tile));
	}
	return GetBuriedRoadStop(v->tile, v->buried_level);
}

/** The station this vehicle is currently at, on either plane. */
StationID GetRoadStationForVehicle(const RoadVehicle *v)
{
	if (RoadStop *deck = GetDeckRoadStopOfVehicle(v); deck != nullptr) {
		const auto entry = GetBridgeRoadStop(deck->xy);
		return entry.st != nullptr ? entry.st->index : StationID::Invalid();
	}
	if (v->buried_level == INT16_MIN) return GetStationIndex(v->tile);
	const auto road = FindBuriedRoadTile(v->buried_level, v->tile);
	if (road == _buried_roads.end() || road->second.facility == UINT16_MAX ||
			!Station::IsValidID(StationID{road->second.facility})) return StationID::Invalid();
	return StationID{road->second.facility};
}

bool IsDriveThroughStopForVehicle(const RoadVehicle *v)
{
	if (GetDeckRoadStopOfVehicle(v) != nullptr) return true;
	if (v->buried_level == INT16_MIN) return IsDriveThroughStopTile(v->tile);
	return GetBuriedRoadStopKind(v->tile, v->buried_level) == 1;
}

bool IsBayRoadStopForVehicle(const RoadVehicle *v)
{
	if (v->buried_level == INT16_MIN) return IsBayRoadStopTile(v->tile);
	return GetBuriedRoadStopKind(v->tile, v->buried_level) == 2;
}

bool IsRoadStopForVehicle(const RoadVehicle *v)
{
	return IsDriveThroughStopForVehicle(v) || IsBayRoadStopForVehicle(v);
}

bool IsRoadStopForVehicle(const RoadVehicle *v, TileIndex tile)
{
	if (v->buried_level == INT16_MIN) return IsStationRoadStop(tile);
	return GetBuriedRoadStopKind(tile, v->buried_level) != 0;
}

RoadStopType GetRoadStopTypeForVehicle(const RoadVehicle *v)
{
	if (RoadStop *deck = GetDeckRoadStopOfVehicle(v); deck != nullptr) {
		return deck->deck_stop_type == to_underlying(RoadStopType::Truck) ? RoadStopType::Truck : RoadStopType::Bus;
	}
	if (v->buried_level == INT16_MIN) return GetRoadStopType(v->tile);
	/* Read the stop itself: a station may hold both kinds, on different tiles. */
	const auto road = FindBuriedRoadTile(v->buried_level, v->tile);
	return road != _buried_roads.end() && road->second.stop_type == static_cast<uint8_t>(RoadStopType::Truck) ? RoadStopType::Truck : RoadStopType::Bus;
}

DiagDirection GetBayRoadStopDirForVehicle(const RoadVehicle *v)
{
	if (v->buried_level == INT16_MIN) return GetBayRoadStopDir(v->tile);
	const auto road = FindBuriedRoadTile(v->buried_level, v->tile);
	return road == _buried_roads.end() ? DiagDirection::Invalid : road->second.bay_dir;
}

StationID GetBuriedRoadStationAt(TileIndex tile, int level)
{
	const auto road = FindBuriedRoadTile(level, tile);
	if (road == _buried_roads.end() || road->second.stop_kind == 0 || road->second.facility == UINT16_MAX) return StationID::Invalid();
	if (!Station::IsValidID(StationID{road->second.facility})) return StationID::Invalid();
	return StationID{road->second.facility};
}
