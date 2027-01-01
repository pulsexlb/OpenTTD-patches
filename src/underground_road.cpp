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
#include "object_map.h"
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
#include "network/network.h"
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
#include "road_cmd.h"
#include "depot_base.h"
#include "window_func.h"
#include "town.h"
#include "departures_gui.h"
#include "buried_rail_depot.h"
#include "order_base.h"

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

/** Half a road on the tile of a mouth would not reach the mouth. */
static RoadBits CompleteRoadBitsAtMouth(TileIndex tile, int level, RoadBits bits)
{
	if (!_unfinished_road_portals.contains(tile) || int(GetTileZ(tile)) != level) return bits;
	const RoadBits through = AxisToRoadBits(DiagDirToAxis(GetRoadPortalDirection(tile)));
	return bits.Any(through) ? bits | through : bits;
}

/** Rebuild the station back-references a loaded savegame cannot carry. */
void RebuildBuriedRoadFacilities()
{
	/* A grade or a mouth record with a single piece is half a road: nothing can
	 * drive on it (_road_trackbits maps it to no track at all). Older saves hold
	 * such halves, laid by the portal tool on an existing grade. Complete them.
	 * Not for a player who joins a network game: in the running game a half that
	 * was built or left over stays a half. */
	if (!_networking || _network_server) {
		for (auto &[key, road] : _buried_roads) {
			const RoadBits bits = static_cast<RoadBits>(road.bits);
			if (!bits.Any()) continue; // A slope without a road.
			road.bits = (road.uphill == DiagDirection::Invalid ? CompleteRoadBitsAtMouth(road.tile, road.level, bits) : bits | AxisToRoadBits(DiagDirToAxis(road.uphill))).base();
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

/** The physical level at the outward face of a ramp, regardless of its neighbour. */
int16_t GetBuriedRoadExitLevel(const BuriedRoad &road, DiagDirection travel)
{
	return road.level + (road.uphill != DiagDirection::Invalid && road.uphill == travel);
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
	if (!IsValidTile(tile) || !IsValidDiagDirection(travel)) return false;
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

/** Same trackdir encoding as a surface road, including its disallowed-direction bits. */
static TrackdirBits GetBuriedRoadTrackdirs(const BuriedRoad &piece, const RoadVehicle *v)
{
	if (!IsBuriedRoadUsableBy(piece, v)) return TRACKDIR_BIT_NONE;
	if (piece.IsDepot()) {
		/* A depot is entered from its door side, opposite the exit direction. */
		if (piece.depot_facing >= DiagDirection::End) return TRACKDIR_BIT_NONE;
		return TrackdirToTrackdirBits(DiagDirToDiagTrackdir(ReverseDiagDir(piece.depot_facing)));
	}
	if (piece.stop_kind == 2) {
		/* A bay admits its own vehicle type from its open side only, and no articulated vehicle. */
		const RoadVehicle *front = v->First(); // Only the first part knows what the whole vehicle is.
		if (piece.stop_type != (front->IsBus() ? 0 : 1) || front->HasArticulatedPart() || !IsValidDiagDirection(piece.bay_dir)) return TRACKDIR_BIT_NONE;
		return TrackdirToTrackdirBits(DiagDirToDiagTrackdir(ReverseDiagDir(piece.bay_dir)));
	}
	RoadBits bits = static_cast<RoadBits>(piece.bits & ROAD_ALL.base());
	if (piece.uphill != DiagDirection::Invalid) bits &= AxisToRoadBits(DiagDirToAxis(piece.uphill));
	const uint multiplier = (piece.one_way.Test(DisallowedRoadDirection::Southbound) ? 0 : 1) |
			(piece.one_way.Test(DisallowedRoadDirection::Northbound) ? 0 : 0x100);
	auto trackdirs = static_cast<TrackdirBits>(static_cast<uint>(_road_trackbits[bits.base()]) * multiplier);
	/* A stop is driven through straight on, also where it lies on a junction. Nobody can turn in it, so no way may lead round a corner there. */
	if (piece.stop_kind == 1) trackdirs &= TRACKDIR_BIT_X_NE | TRACKDIR_BIT_X_SW | TRACKDIR_BIT_Y_SE | TRACKDIR_BIT_Y_NW;
	return trackdirs;
}

TrackdirBits GetBuriedRoadTrackdirs(const RoadVehicle *v, TileIndex tile, int16_t level)
{
	const auto it = FindBuriedRoadTile(level, tile);
	return it == _buried_roads.end() ? TRACKDIR_BIT_NONE : GetBuriedRoadTrackdirs(it->second, v);
}

/** Move across a common face, checking both endpoints and their physical heights. */
BuriedRoadTransition FollowBuriedRoad(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel)
{
	if (v == nullptr || !IsValidTile(from) || !IsValidDiagDirection(travel)) return {};
	const auto next = AddTileIndexDiffCWrap(from, TileIndexDiffCByDiagDir(travel));
	if (!IsValidTile(next)) return {};
	const DiagDirection back = ReverseDiagDir(travel);
	int16_t out;
	if (level == INT16_MIN) {
		if (!IsRoadPortalEntrance(v, from, travel)) return {};
		out = GetTileZ(from);
	} else {
		const auto source = FindBuriedRoadTile(level, from);
		if (source == _buried_roads.end()) return {};
		const BuriedRoad &road = source->second;
		if (road.stop_kind == 2) {
			if (travel != road.bay_dir || GetBuriedRoadTrackdirs(road, v) == TRACKDIR_BIT_NONE) return {};
		} else if (road.IsDepot()) {
			if (travel != road.depot_facing || GetBuriedRoadTrackdirs(road, v) == TRACKDIR_BIT_NONE) return {};
		} else {
			bool can_exit = false;
			for (Trackdir td : SetTrackdirBitIterator(GetBuriedRoadTrackdirs(road, v))) {
				if (TrackdirToExitdir(td) != travel) continue;
				can_exit = true;
				break;
			}
			if (!can_exit) return {};
		}
		out = GetBuriedRoadExitLevel(road, travel);
	}

	/* A mouth's inner face is at its floor, not at the top of the surface slope.
	 * The adjacent tile can itself be the opposite mouth. */
	if (GetTileZ(next) == out && IsRoadPortalEntrance(v, next, back)) {
		return {next, INT16_MIN, TrackdirToTrackdirBits(DiagDirToDiagTrackdir(travel))};
	}
	const auto target = FindBuriedRoadTile(out, next);
	if (target == _buried_roads.end() || GetBuriedRoadExitLevel(target->second, back) != out) return {};
	const auto trackdirs = GetBuriedRoadTrackdirs(target->second, v) & DiagdirReachesTrackdirs(travel);
	return trackdirs == TRACKDIR_BIT_NONE ? BuriedRoadTransition{} : BuriedRoadTransition{next, out, trackdirs};
}

BuriedRoadConnections FindBuriedRoadConnections(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel,
		const Station *goal_station, TileIndex route_exit, DiagDirection goal_direction, DepotID goal_depot)
{
	BuriedRoadConnections result;
	const auto first = FollowBuriedRoad(v, from, level, travel);
	if (first.tile == INVALID_TILE) return result;

	/* Every edge advances one tile. Keep direction and level in the visited key:
	 * arriving from another face can expose different turns on the same road. */
	using Position = std::tuple<TileIndex, int16_t, DiagDirection>;
	struct Node {
		Position position;
		TrackdirBits trackdirs;
		uint distance;
	};
	std::queue<Node> frontier;
	std::map<Position, std::pair<Position, BuriedRoadStep>> previous;
	const Position origin{first.tile, first.level, travel};
	previous.try_emplace(origin);
	frontier.push({origin, first.trackdirs, 1});
	std::optional<Position> route_end;
	const uint max_distance = 4096;

	while (!frontier.empty()) {
		const Node node = frontier.front();
		frontier.pop();
		const auto &[tile, entry, incoming] = node.position;
		if (entry == INT16_MIN) {
			result.exits.try_emplace(tile, node.distance);
			if (tile == route_exit) {
				route_end = node.position;
				break;
			}
			continue;
		}

		const auto &road = FindBuriedRoadTile(entry, tile)->second;
		if (result.goal == INVALID_TILE) {
			const bool station_goal = goal_station != nullptr && road.facility == goal_station->index.base() &&
					road.stop_kind != 0 && road.stop_type == (v->IsBus() ? 0 : 1) &&
					(goal_direction == DiagDirection::Invalid || incoming == goal_direction);
			const bool depot_goal = goal_depot != DepotID::Invalid() && road.depot == goal_depot.base() &&
					road.depot_facing < DiagDirection::End && incoming == ReverseDiagDir(road.depot_facing);
			if (station_goal || depot_goal) {
				result.goal = tile;
				result.goal_direction = incoming;
				result.goal_distance = node.distance;
				result.goal_depot = depot_goal ? goal_depot : DepotID::Invalid();
				if (route_exit == INVALID_TILE) route_end = node.position;
			}
		}
		/* A bay, a depot lane and a grade only have their own way on. */
		if (road.stop_kind == 2 || road.IsDepot() || node.distance >= max_distance) continue;

		uint continuations = 0;
		for (Trackdir td : SetTrackdirBitIterator(node.trackdirs)) {
			const DiagDirection direction = TrackdirToExitdir(td);
			const auto next = FollowBuriedRoad(v, tile, entry, direction);
			if (next.tile == INVALID_TILE) continue;
			++continuations;
			const Position successor{next.tile, next.level, direction};
			const BuriedRoadStep step{tile, entry, GetBuriedRoadExitLevel(road, direction), direction};
			if (previous.try_emplace(successor, node.position, step).second) {
				frontier.push({successor, next.trackdirs, node.distance + 1});
			}
		}
		result.has_junction |= continuations > 1;
	}

	if (route_end.has_value()) {
		const auto &[tile, entry, direction] = *route_end;
		result.route.push_back({tile, entry, entry, direction});
		for (Position pos = *route_end; pos != origin;) {
			const auto &[predecessor, step] = previous.at(pos);
			result.route.push_back(step);
			pos = predecessor;
		}
		std::reverse(result.route.begin(), result.route.end());
	}
	return result;
}

BuriedRoadDepotReach FindNearestBuriedRoadDepot(const RoadVehicle *v, TileIndex from, int16_t level, DiagDirection travel)
{
	BuriedRoadDepotReach result;
	if (v == nullptr) return result;
	const auto first = FollowBuriedRoad(v, from, level, travel);
	if (first.tile == INVALID_TILE) return result;

	using Position = std::tuple<TileIndex, int16_t, DiagDirection>;
	struct Node {
		Position position;
		TrackdirBits trackdirs;
		uint distance;
	};
	std::queue<Node> frontier;
	std::set<Position> visited;
	const Position origin{first.tile, first.level, travel};
	visited.insert(origin);
	frontier.push({origin, first.trackdirs, 1});
	const uint max_distance = 4096;

	while (!frontier.empty()) {
		const Node node = frontier.front();
		frontier.pop();
		const auto &[tile, entry, incoming] = node.position;
		if (entry == INT16_MIN) continue;
		const auto it = FindBuriedRoadTile(entry, tile);
		if (it == _buried_roads.end()) continue;
		const BuriedRoad &road = it->second;
		if (road.IsDepot()) {
			if (road.depot != UINT16_MAX && road.depot_facing < DiagDirection::End && incoming == ReverseDiagDir(road.depot_facing)) {
				result = {DepotID{road.depot}, tile, node.distance, incoming};
				return result;
			}
			continue;
		}
		if (road.stop_kind == 2 || node.distance >= max_distance) continue;
		for (Trackdir td : SetTrackdirBitIterator(node.trackdirs)) {
			const DiagDirection direction = TrackdirToExitdir(td);
			const auto next = FollowBuriedRoad(v, tile, entry, direction);
			if (next.tile == INVALID_TILE) continue;
			const Position successor{next.tile, next.level, direction};
			if (visited.insert(successor).second) frontier.push({successor, next.trackdirs, node.distance + 1});
		}
	}
	return result;
}

/** Resolve a buried road workshop from an order destination DepotID. */
const Depot *GetOrderedBuriedRoadDepot(const Order &order)
{
	if (!order.IsType(OT_GOTO_DEPOT) || order.IsExternalTripOrder() || (order.GetDepotActionType() & ODATFB_NEAREST_DEPOT)) return nullptr;
	const auto *d = Depot::GetIfValid(order.GetDestination().ToDepotID());
	if (d == nullptr || !d->IsBuried()) return nullptr;
	return FindBuriedRoadDepot(d->xy, d->buried_level) == d ? d : nullptr;
}

/** Resolve an explicitly sheltered road vehicle using its physical tile and level. */
const Depot *GetShelteredBuriedRoadDepot(const RoadVehicle &part)
{
	if (!part.IsInDepot() || !IsValidTile(part.tile) || part.buried_level == INT16_MIN) return nullptr;
	const auto it = _buried_roads.find({part.buried_level, part.tile});
	if (it == _buried_roads.end() || !it->second.IsDepot()) return nullptr;
	const auto *d = FindBuriedRoadDepot(part.tile, part.buried_level);
	if (d == nullptr || d->index != DepotID{it->second.depot}) return nullptr;
	if (!IsInfraUsageAllowed(VehicleType::Road, part.owner, static_cast<Owner>(it->second.owner))) return nullptr;
	return d;
}

/** Exit direction of the depot a road vehicle is in, surface or buried. */
DiagDirection GetRoadDepotExitDirection(const RoadVehicle &v)
{
	if (v.IsInDepot() && v.buried_level != INT16_MIN) {
		const auto it = _buried_roads.find({v.buried_level, v.tile});
		return it != _buried_roads.end() && it->second.IsDepot() ? it->second.depot_facing : DiagDirection::Invalid;
	}
	return IsValidTile(v.tile) && IsRoadDepotTile(v.tile) ? GetRoadDepotDirection(v.tile) : DiagDirection::Invalid;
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
	if (road.IsDepot()) {
		DrawRoadDepotCanopy(ti, road_rt, road.depot_facing, static_cast<Owner>(road.owner));
		return;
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
	if (road.one_way.Any() && IsStraightRoad(bits)) {
		SpriteID oneway = rti == nullptr ? 0 : GetCustomRoadSprite(rti, ti->tile, RoadSpriteType::Oneway);
		if (oneway == 0) oneway = SPR_ONEWAY_BASE;
		if (ti->tileh == SLOPE_NE || ti->tileh == SLOPE_NW) oneway += ONEWAY_SLOPE_N_OFFSET;
		if (ti->tileh == SLOPE_SE || ti->tileh == SLOPE_SW) oneway += ONEWAY_SLOPE_S_OFFSET;
		DrawGroundSpriteAt(oneway + road.one_way.base() - 1 + (bits == ROAD_X ? 0 : 3), PAL_NONE, 8, 8, GetPartialPixelZ(8, 8, ti->tileh));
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

/** Test each vehicle part against the road record, not just the selected cut plane of a ramp. */
static CommandCost EnsureNoVehicleOnBuriedRoad(const BuriedRoad &road)
{
	for (const RoadVehicle *v : VehiclesOnTile<VehicleType::Road>(road.tile)) {
		if (v->buried_level == INT16_MIN) continue;
		const auto occupied = FindBuriedRoadTile(v->buried_level, road.tile);
		if (occupied != _buried_roads.end() && &occupied->second == &road) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
	}
	return CommandCost();
}

CommandCost CmdBuildBuriedRoadDepot(DoCommandFlags flags, TileIndex tile, int16_t level, RoadType type, DiagDirection dir)
{
	if (!IsValidTile(tile) || !ValParamRoadType(type) || RoadTypeIsTram(type) || !IsValidDiagDirection(dir) ||
			level < -16 || level > _settings_game.construction.map_height_limit) return CMD_ERROR;
	const RoadBits required = AxisToRoadBits(DiagDirToAxis(dir));
	auto it = _buried_roads.find({level, tile});
	CommandCost cost(ExpensesType::Construction);
	bool rotate_existing_depot = false;
	if (it != _buried_roads.end()) {
		auto &road = it->second;
		if (auto ret = CheckOwnership(static_cast<Owner>(road.owner)); ret.Failed()) return ret;
		if (road.portal_mouth || road.uphill != DiagDirection::Invalid || road.facility != UINT16_MAX ||
				road.stop != UINT16_MAX || road.stop_kind != 0 || road.one_way.Any() ||
				road.roadtype != static_cast<uint8_t>(type)) return CMD_ERROR;
		if (road.depot != UINT16_MAX) {
			/* Same rotation semantics as a surface road depot. */
			if (road.depot_facing == dir) return CommandCost();
			if (auto ret = EnsureNoVehicleOnBuriedRoad(road); ret.Failed()) return ret;
			rotate_existing_depot = true;
			cost.AddCost(_price[Price::ClearDepotRoad]);
		} else {
			if (static_cast<RoadBits>(road.bits) != required) return CMD_ERROR;
			if (auto ret = EnsureNoVehicleOnBuriedRoad(road); ret.Failed()) return ret;
		}
	} else {
		const auto [slope, height] = GetUndergroundGround(level, tile);
		if (slope != SLOPE_FLAT || height != level) return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
		auto check = CmdBuriedRoad({}, tile, tile, static_cast<uint8_t>(type), required.base(), level, false);
		if (check.Failed()) return check;
		cost.AddCost(check.GetCost());
	}
	if (!rotate_existing_depot && !Depot::CanAllocateItem()) return CMD_ERROR;
	cost.AddCost(_price[Price::BuildDepotRoad]);
	if (!flags.Test(DoCommandFlag::Execute)) return cost;

	if (rotate_existing_depot) {
		auto &road = it->second;
		road.depot_facing = dir;
		road.bits = static_cast<uint8_t>(required.base());
		Depot::Get(DepotID{road.depot})->build_date = CalTime::CurDate();
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, level);
		NotifyBuriedRoadLayoutChange();
		MarkAllViewportMapLandscapesDirty();
		return cost;
	}
	Depot *d = Depot::Create(tile);
	d->buried_level = level;
	if (it == _buried_roads.end()) {
		BuriedRoad road{tile, level, static_cast<uint8_t>(required.base()), static_cast<uint8_t>(_current_company.base()), static_cast<uint8_t>(type)};
		road.depot = d->index.base();
		road.depot_facing = dir;
		it = _buried_roads.emplace(std::make_pair(level, tile), road).first;
	} else {
		it->second.depot = d->index.base();
		it->second.depot_facing = dir;
	}
	MakeDefaultName(d);
	MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, level);
	NotifyBuriedRoadLayoutChange();
	MarkAllViewportMapLandscapesDirty();
	return cost;
}

CommandCost CmdRemoveBuriedRoadDepot(DoCommandFlags flags, TileIndex tile, int16_t level, bool keep_road)
{
	if (!IsValidTile(tile) || level < -16 || level > _settings_game.construction.map_height_limit) return CMD_ERROR;
	auto it = _buried_roads.find({level, tile});
	if (it == _buried_roads.end() || it->second.depot == UINT16_MAX) return CMD_ERROR;
	auto *d = GetBuriedRoadDepot(tile, level);
	if (d == nullptr || d->index.base() != it->second.depot) return CMD_ERROR;
	if (auto ret = CheckOwnership(static_cast<Owner>(it->second.owner)); ret.Failed()) return ret;
	for (const RoadVehicle *v : VehiclesOnTile<VehicleType::Road>(tile)) {
		if (v->buried_level == level && v->IsInDepot()) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
	}
	if (auto ret = EnsureNoVehicleOnBuriedRoad(it->second); ret.Failed()) return ret;

	CommandCost cost(ExpensesType::Construction, _price[Price::ClearDepotRoad]);
	if (!keep_road) {
		cost.AddCost(CountBits(it->second.bits) * _price[Price::ClearRoad]);
		cost.AddCost(_price[Price::ClearTunnel]);
	}
	if (!flags.Test(DoCommandFlag::Execute)) return cost;

	CloseWindowsOfBuriedDepot(*d);
	delete d;
	it->second.depot = UINT16_MAX;
	it->second.depot_facing = DiagDirection::Invalid;
	if (!keep_road) {
		_buried_roads.erase(it);
	} else {
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, level);
	}
	NotifyBuriedRoadLayoutChange();
	MarkAllViewportMapLandscapesDirty();
	return cost;
}

const Depot *FindBuriedRoadDepot(TileIndex tile, int16_t level)
{
	if (level == INT16_MIN || !IsValidTile(tile)) return nullptr;
	const auto road = _buried_roads.find({level, tile});
	if (road == _buried_roads.end() || road->second.depot == UINT16_MAX) return nullptr;
	const auto *d = Depot::GetIfValid(DepotID{road->second.depot});
	if (d == nullptr || !d->IsBuried() || d->xy != tile || d->buried_level != level) return nullptr;
	return d;
}

Depot *GetBuriedRoadDepot(TileIndex tile, int16_t level)
{
	if (level == INT16_MIN || !IsValidTile(tile)) return nullptr;
	const auto road = _buried_roads.find({level, tile});
	if (road == _buried_roads.end() || road->second.depot == UINT16_MAX) return nullptr;
	auto *d = Depot::GetIfValid(DepotID{road->second.depot});
	if (d == nullptr || !d->IsBuried() || d->xy != tile || d->buried_level != level) return nullptr;
	return d;
}

bool ValidateBuriedRoadDepots()
{
	for (const auto &[key, road] : _buried_roads) {
		if (road.depot == UINT16_MAX) continue;
		const auto *d = Depot::GetIfValid(DepotID{road.depot});
		if (d == nullptr || !d->IsBuried() || d->is_external_connection || d->xy != road.tile || d->buried_level != road.level) return false;
		if (road.depot_facing >= DiagDirection::End || road.facility != UINT16_MAX || road.stop != UINT16_MAX || road.stop_kind != 0 ||
				road.portal_mouth || road.uphill != DiagDirection::Invalid || road.one_way.Any() ||
				road.roadtype >= ROADTYPE_END || RoadTypeIsTram(static_cast<RoadType>(road.roadtype)) ||
				road.bits != AxisToRoadBits(DiagDirToAxis(road.depot_facing)).base()) return false;
		/* A rail depot marker on the same tile and level would alias the identity. */
		const auto rail = _buried_tracks.find({road.level, road.tile});
		if (rail != _buried_tracks.end() && rail->second.depot != UINT16_MAX) return false;
	}
	for (const Depot *d : Depot::Iterate()) {
		if (!d->IsBuried()) continue;
		const auto road = _buried_roads.find({d->buried_level, d->xy});
		if (road != _buried_roads.end() && road->second.depot == d->index.base()) continue;
		const auto rail = _buried_tracks.find({d->buried_level, d->xy});
		if (rail == _buried_tracks.end() || rail->second.depot != d->index.base()) return false;
	}
	return true;
}

/**
 * Lay or remove buried road along a straight line.
 * One-way bits toggle the restrictions on a complete straight road, as on the surface.
 */
CommandCost CmdBuriedRoad(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t piece, int16_t level, bool remove,
		DisallowedRoadDirections one_way)
{
	const RoadType rt = static_cast<RoadType>(type);
	const RoadBits bits = static_cast<RoadBits>(piece);
	if (!IsValidTile(start) || !IsValidTile(end) || !ValParamRoadType(rt) || RoadTypeIsTram(rt) ||
			bits.None() || !IsValidRoadBits(bits) || !IsValidDisallowedRoadDirections(one_way) || (remove && one_way.Any()) ||
			level < -16 || level > _settings_game.construction.map_height_limit || !Company::IsValidID(_current_company)) return CMD_ERROR;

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

	struct Change {
		TileIndex tile;
		int16_t z;
		DiagDirection uphill;
		RoadBits bits;
		DisallowedRoadDirections one_way;
	};
	std::vector<Change> changes;
	uint changed_pieces = 0;
	uint new_tiles = 0;
	uint removed_tiles = 0;
	for (TileIndex tile : tiles) {
		const auto [slope, ground] = GetUndergroundGround(level, tile);
		const auto it = FindBuriedRoadTile(ground, tile);
		const BuriedRoad *road = it == _buried_roads.end() ? nullptr : &it->second;
		const int z = road == nullptr ? ground : road->level;
		const DiagDirection uphill = road == nullptr ? GetInclinedSlopeDirection(slope) : road->uphill;
		const RoadBits old = road == nullptr ? ROAD_NONE : static_cast<RoadBits>(road->bits);
		const RoadBits updated = remove ? old & ~bits : old | bits;
		const auto old_one_way = road == nullptr ? DRD_NONE : road->one_way;
		auto updated_one_way = old_one_way;

		if (!remove) {
			if (slope != SLOPE_FLAT && uphill == DiagDirection::Invalid) return CommandCost(STR_UNDERGROUND_GRADE_ERROR);
			if (uphill != DiagDirection::Invalid && !AxisToRoadBits(DiagDirToAxis(uphill)).All(updated)) {
				return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
			}
			const bool straight = IsStraightRoad(updated);
			if (straight) {
				updated_one_way.Flip(one_way);
			} else if (CountBits(updated) > 1 && (old_one_way | one_way).Any()) {
				return CommandCost(STR_ERROR_ONEWAY_ROADS_CAN_T_HAVE_JUNCTION);
			}

			if (uphill == DiagDirection::Invalid) {
				const auto [above_slope, above] = GetUndergroundGround(level + 1, tile);
				if (above < level || (above == level && above_slope != SLOPE_FLAT)) return CommandCost(STR_ERROR_UNDERGROUND_NO_CLEARANCE);
			}
			const int high = z + (uphill != DiagDirection::Invalid);
			/* Existing mouths open the boundary between the surface and this level. */
			const bool is_portal = _unfinished_road_portals.contains(tile) || (road != nullptr && road->portal_mouth);
			if (!is_portal && int(GetTileZ(tile)) <= high) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
			for (int h = z; h <= high; ++h) {
				const auto other = FindBuriedRoadTile(h, tile);
				if (other != _buried_roads.end() && &other->second != road) return CommandCost(STR_ERROR_UNDERGROUND_NO_CLEARANCE);
				/* No level crossings underground: rail and road cannot share a level. */
				if (FindBuriedTile(h, tile) != _buried_tracks.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_CROSSING);
				if (IsTunnelInWay(tile, h, ITIWF_IGNORE_BURIED_ROAD)) return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
			}
		} else if (!IsStraightRoad(updated)) {
			updated_one_way = DRD_NONE;
		}

		if (road != nullptr) {
			if (auto owner = CheckOwnership(static_cast<Owner>(road->owner)); owner.Failed()) return owner;
			if (road->roadtype != type && !remove) return CMD_ERROR;
			if (road->IsDepot() && (remove || updated != old || updated_one_way != old_one_way)) {
				return CommandCost(STR_ERROR_BUILDING_MUST_BE_DEMOLISHED);
			}
			if (road->roadtype != type && road->IsDepot()) return CommandCost(STR_ERROR_BUILDING_MUST_BE_DEMOLISHED);
			/* A drive-through stop can have one-way traffic, but the underlying pieces cannot change. */
			if (road->facility != UINT16_MAX && road->stop_kind != 0 && (remove || road->stop_kind != 1 || old != updated)) {
				return CommandCost(STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
			}
			if ((remove && old != updated) || (updated_one_way & ~old_one_way).Any()) {
				if (auto free = EnsureNoVehicleOnBuriedRoad(*road); free.Failed()) return free;
			}
		}

		if (old == updated && old_one_way == updated_one_way) continue;
		changes.push_back({tile, static_cast<int16_t>(z), uphill, updated, updated_one_way});
		if (old != updated) ++changed_pieces;
		if (road == nullptr) ++new_tiles;
		if (updated.None()) ++removed_tiles;
	}
	if (changes.empty()) return CommandCost(remove ? STR_ERROR_THERE_IS_NO_ROAD : STR_ERROR_ALREADY_BUILT);

	if (flags.Test(DoCommandFlag::Execute)) {
		for (const auto &[tile, z, uphill, updated, restrictions] : changes) {
			auto it = _buried_roads.find({z, tile});
			if (updated.None()) {
				_buried_roads.erase(it);
			} else if (it == _buried_roads.end()) {
				BuriedRoad road{tile, z, updated.base(), static_cast<uint8_t>(_current_company.base()), type, uphill};
				road.one_way = restrictions;
				_buried_roads.emplace(std::make_pair(z, tile), road);
			} else {
				it->second.bits = updated.base();
				it->second.one_way = restrictions;
			}
		}
		NotifyBuriedRoadLayoutChange();
	}
	CommandCost cost(ExpensesType::Construction, (remove ? _price[Price::ClearRoad] : RoadBuildCost(rt)) * static_cast<int>(changed_pieces));
	if (remove) {
		cost.AddCost(_price[Price::ClearTunnel] * static_cast<int>(removed_tiles));
	} else {
		cost.AddCost(_price[Price::BuildTunnel] * static_cast<int>(new_tiles));
	}
	return cost;
}

/* Type conversion does not rebuild the road: keep the ramp, one-way state and any stop. */
std::optional<CommandCost> ConvertUndergroundRoadType(DoCommandFlags flags, TileIndex tile, int16_t level, RoadType to_type)
{
	const bool surface = level == INT16_MIN;
	const auto mouth = surface ? _unfinished_road_portals.find(tile) : _unfinished_road_portals.end();
	if (surface && mouth == _unfinished_road_portals.end()) return std::nullopt;
	const int floor = surface ? GetTileZ(tile) : GetUndergroundGround(level, tile).second;
	auto road = surface ? _buried_roads.find({floor, tile}) : FindBuriedRoadTile(floor, tile);
	BuriedRoad *piece = road == _buried_roads.end() ? nullptr : &road->second;
	if (!surface && (piece == nullptr || piece->bits == 0)) return std::nullopt;
	if (piece != nullptr && piece->IsDepot()) return CMD_ERROR;
	if (surface && piece != nullptr && piece->IsDepot()) return CMD_ERROR;
	const auto from_type = static_cast<RoadType>(surface ? mouth->second : piece->roadtype);
	if (from_type >= ROADTYPE_END || GetRoadTypeInfo(from_type)->label.Empty()) return CMD_ERROR;
	if (GetRoadTramType(from_type) != GetRoadTramType(to_type) || from_type == to_type) return std::nullopt;
	if (RoadNoTunnels(to_type)) return CommandCost(STR_ERROR_TUNNEL_DISALLOWED_ROAD);

	if (surface && (!IsTileType(tile, TileType::Object) || !IsObjectType(tile, OBJECT_OWNED_LAND))) return CMD_ERROR;
	const Owner owner = surface ? GetTileOwner(tile) : Owner{piece->owner};
	if (auto ret = CheckOwnership(owner, tile); ret.Failed()) return ret;
	const auto dir = surface ? GetRoadPortalDirection(tile) : DiagDirection::Invalid;
	if (surface) {
		if (dir == DiagDirection::Invalid) return CMD_ERROR;
		/* Only the exact, flat approach on the mouth's axis can share its type. */
		if (piece != nullptr && (piece->owner != owner.base() || piece->roadtype != mouth->second || piece->level != floor ||
				piece->uphill != DiagDirection::Invalid || piece->HasFacility() ||
				piece->bits != AxisToRoadBits(DiagDirToAxis(dir)).base())) piece = nullptr;
	}

	std::vector<RoadVehicle *> affected;
	for (RoadVehicle *v : VehiclesOnTile<VehicleType::Road>(tile)) {
		const bool on_mouth = surface && v->buried_level == INT16_MIN && v->z_pos == floor * int(TILE_HEIGHT);
		const auto occupied = v->buried_level == INT16_MIN ? _buried_roads.end() : FindBuriedRoadTile(v->buried_level, tile);
		if (!on_mouth && (piece == nullptr || occupied == _buried_roads.end() || &occupied->second != piece)) continue;
		RoadVehicle *front = v->First();
		if (!HasPowerOnRoad(front->roadtype, to_type)) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);
		if (flags.Test(DoCommandFlag::Execute) && std::ranges::find(affected, front) == affected.end()) affected.push_back(front);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (surface) mouth->second = static_cast<uint8_t>(to_type);
		if (piece != nullptr) piece->roadtype = static_cast<uint8_t>(to_type);
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, surface ? floor : piece->level);
		for (RoadVehicle *v : affected) {
			RoadVehUpdateCache(v);
			v->CargoChanged();
		}
	}
	/* A mouth and its metadata are one road, not two separately billable pieces. */
	return CommandCost(ExpensesType::Construction, (surface ? 2 : CountBits(piece->bits)) * RoadConvertCost(from_type, to_type));
}

/** Whether buried road on the far side can connect through this face. */
static bool CanConnectToBuriedRoad(TileIndex tile, DiagDirection dir, int level, uint8_t roadtype)
{
	const TileIndexDiffC offs = TileIndexDiffCByDiagDir(dir);
	const TileIndex other = TileAddWrap(tile, offs.x, offs.y);
	if (!IsValidTile(other)) return false;
	const auto [slope, ground] = GetUndergroundGround(level, tile);
	const auto source = FindBuriedRoadTile(ground, tile);
	const int out = source != _buried_roads.end() ? GetBuriedRoadExitLevel(source->second, dir) :
			ground + (GetInclinedSlopeDirection(slope) == dir);
	const DiagDirection back = ReverseDiagDir(dir);
	/* A ramp or flat tile can end at a matching portal without an extra buried tile. */
	const auto portal = _unfinished_road_portals.find(other);
	if (portal != _unfinished_road_portals.end() && GetTileZ(other) == out && GetRoadPortalDirection(other) == back &&
			GetTileOwner(other) == _current_company && portal->second == roadtype) return true;
	const auto road = FindBuriedRoadTile(out, other);
	if (road == _buried_roads.end()) return false;
	/* Same rule as a surface road: the owner must be ours, the type the same, and the piece must reach back. */
	return road->second.owner == _current_company.base() && road->second.roadtype == roadtype &&
			GetBuriedRoadExitLevel(road->second, back) == out && static_cast<RoadBits>(road->second.bits).Any(DiagDirToRoadBits(back));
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
	if (road->second.IsDepot()) return CmdRemoveBuriedRoadDepot(flags, tile, level, false);
	if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
	if (auto free = EnsureNoVehicleOnBuriedRoad(road->second); free.Failed()) return free;
	/* A stop has to go before the road underneath it. */
	if (road->second.facility != UINT16_MAX && road->second.stop_kind != 0) {
		const uint8_t kind = road->second.stop_kind;
		const uint8_t type = road->second.stop_type;
		const uint8_t dir = static_cast<uint8_t>(kind == 2 ? road->second.bay_dir : DiagDirection::NE);
		auto ret = CmdBuriedRoadStation(flags, tile, tile, level, kind, road->second.roadtype, type, dir, true, ROADSTOP_CLASS_DFLT, 0);
		if (ret.Failed()) return ret;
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
CommandCost CmdBuildLongBuriedRoad(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t axis_byte, bool start_half, bool end_half, bool remove, int16_t level,
		DisallowedRoadDirections one_way)
{
	const Axis axis = static_cast<Axis>(axis_byte);
	if (!IsValidTile(start) || !IsValidTile(end) || !IsValidAxis(axis) || !IsValidDisallowedRoadDirections(one_way) ||
			(remove && one_way.Any()) || level < -16 || level > _settings_game.construction.map_height_limit) return CMD_ERROR;
	if (axis == Axis::X && TileY(start) != TileY(end)) return CMD_ERROR;
	if (axis == Axis::Y && TileX(start) != TileX(end)) return CMD_ERROR;

	DiagDirection dir = AxisToDiagDir(axis);
	if (start > end || (start == end && start_half)) {
		dir = ReverseDiagDir(dir);
		start_half = !start_half;
		end_half = !end_half;
		if (one_way == DRD_NORTHBOUND || one_way == DRD_SOUTHBOUND) one_way.Flip(DRD_BOTH);
	}
	/* Match the surface toolbar's drag and single-tile direction conventions. */
	if ((one_way == DRD_NORTHBOUND || one_way == DRD_SOUTHBOUND) &&
			(axis == Axis::Y) == (start == end && start_half == end_half)) one_way.Flip(DRD_BOTH);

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
		CommandCost ret = CmdBuriedRoad(flags, tile, tile, type, bits.base(), level, remove, one_way);
		if (ret.Failed()) {
			last_error = std::move(ret);
			if (had_success && (remove || last_error.GetErrorMessage() != STR_ERROR_ALREADY_BUILT)) break;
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
					road->second.HasFacility()) return CMD_ERROR;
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

/** Take a level below the ground from a station that has no stop there any more, and none of its platforms either. The same as loading finds. */
static void ForgetBuriedRoadLevel(BaseStation *st, int16_t level)
{
	for (auto it = _buried_roads.lower_bound(std::make_pair(level, TileIndex{})); it != _buried_roads.end() && it->first.first == level; ++it) {
		if (it->second.facility == st->index.base()) return;
	}
	st->buried_road_levels.erase(level);
	for (auto it = _buried_tracks.lower_bound(std::make_pair(level, TileIndex{})); it != _buried_tracks.end() && it->first.first == level; ++it) {
		if (it->second.facility == st->index.base()) return;
	}
	st->buried_levels.erase(level);
}

/** The tiles of the stop being dragged, using the selected surface-style TileArea. */
static std::vector<TileIndex> BuriedRoadStopTiles(TileIndex start, TileIndex end, uint8_t kind, DiagDirection dir)
{
	std::vector<TileIndex> tiles;
	if (start == end) {
		tiles.push_back(start);
		return tiles;
	}
	/* Both stop kinds use the selected TileArea, matching surface road stops. */
	for (TileIndex tile : TileArea(start, end)) tiles.push_back(tile);
	return tiles;
}

/** Place or remove one underground road stop. */
static CommandCost BuriedRoadStationAt(DoCommandFlags flags, TileIndex tile, int16_t level, uint8_t kind, RoadType rt,
		RoadStopType stop_type, DiagDirection dir, bool remove, TileArea area, Station *&join, const RoadStopSpec *statspec)
{
	const auto [slope, z] = GetUndergroundGround(level, tile);
	auto road = FindBuriedRoadTile(z, tile);
	CommandCost cost(ExpensesType::Construction);
	const bool truck = stop_type == RoadStopType::Truck;

	if (remove) {
		if (road == _buried_roads.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_ROAD_STOP);
		if (road->second.IsDepot()) return CommandCost(STR_ERROR_UNDERGROUND_NO_ROAD_STOP);
		if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
		if (road->second.stop_kind == 0 || road->second.stop == UINT16_MAX) return CommandCost(STR_ERROR_UNDERGROUND_NO_ROAD_STOP);
		RoadStop *rs = RoadStop::GetIfValid(RoadStopID{road->second.stop});
		Station *st = rs == nullptr ? nullptr : Station::GetIfValid(StationID{road->second.facility});
		if (rs == nullptr || st == nullptr) {
			/* Nothing but the record is left: drop it. */
			if (flags.Test(DoCommandFlag::Execute)) ClearBuriedRoadStop(road->second);
			return cost;
		}
		if (auto free = EnsureNoVehicleOnBuriedRoad(road->second); free.Failed()) return free;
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
			ForgetBuriedRoadLevel(st, z);
			ZoningMarkDirtyStationCoverageArea(st);
			st->AfterStationTileSetChange(false, is_truck ? StationType::Truck : StationType::Bus);
			UpdateStationAcceptance(st, false);
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, z);
		}
		return cost;
	}

	/* Lay only the road the stop needs, as a surface stop does: a straight
	 * road along the stop axis for a drive-through stop, a single approach
	 * road for a bay stop. */
	const RoadBits stop_bits = kind == 2 ? DiagDirToRoadBits(dir) : AxisToRoadBits(DiagDirToAxis(dir));
	if (kind == 2 && road != _buried_roads.end() && road->second.one_way.Any()) return CommandCost(STR_ERROR_CROSSING_ON_ONEWAY_ROAD);
	if (road == _buried_roads.end() || !(static_cast<RoadBits>(road->second.bits) & stop_bits).All(stop_bits)) {
		if (road != _buried_roads.end()) {
			/* The owner and type checks come first, so the road command only reports terrain problems. */
			if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
			if (road->second.IsDepot()) return CommandCost(STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
			if (road->second.roadtype != static_cast<uint8_t>(rt) || road->second.uphill != DiagDirection::Invalid) return CMD_ERROR;
			if (road->second.stop_kind != 0) return CommandCost(STR_ERROR_ALREADY_BUILT);
			if (auto free = EnsureNoVehicleOnBuriedRoad(road->second); free.Failed()) return free;
		}
		auto ret = CmdBuriedRoad(flags, tile, tile, static_cast<uint8_t>(rt), stop_bits.base(), level, false);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());
	} else {
		if (auto owner = CheckOwnership(static_cast<Owner>(road->second.owner)); owner.Failed()) return owner;
		if (road->second.IsDepot()) return CommandCost(STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
		if (road->second.roadtype != static_cast<uint8_t>(rt) || road->second.uphill != DiagDirection::Invalid) return CMD_ERROR;
		if (road->second.stop_kind != 0) return CommandCost(STR_ERROR_ALREADY_BUILT);
		/* As on the surface. A stop takes the bends away, and the rear parts of a vehicle that is just driving round one would not find their way any more. */
		if (auto free = EnsureNoVehicleOnBuriedRoad(road->second); free.Failed()) return free;
	}

	/* Authority and station allocation in memory only: no map tile is changed. */
	extern CommandCost CheckIfAuthorityAllowsNewStation(TileIndex tile, DoCommandFlags flags);
	extern CommandCost BuildStationPart(Station **st, DoCommandFlags flags, bool reuse, TileArea area, StationNaming name_class);
	auto ret = CheckIfAuthorityAllowsNewStation(tile, flags);
	if (ret.Failed()) return ret;
	cost.AddCost(ret.GetCost());

	ret = BuildStationPart(&join, flags, false, area, StationNaming::Road);
	if (ret.Failed()) return ret;
	cost.AddCost(ret.GetCost());

	if (!RoadStop::CanAllocateItem(1)) return CommandCost(truck ? STR_ERROR_TOO_MANY_TRUCK_STOPS : STR_ERROR_TOO_MANY_BUS_STOPS);
	int specindex = AllocateRoadStopSpecToStation(statspec, join, flags.Test(DoCommandFlag::Execute));
	if (specindex < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);

	cost.AddCost(statspec != nullptr ? statspec->GetBuildCost(truck ? Price::BuildStationTruck : Price::BuildStationBus) :
			_price[truck ? Price::BuildStationTruck : Price::BuildStationBus]);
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

/** Explicit joins without distant joining must touch an actual tile of that station on this level. */
static bool IsAdjacentBuriedRoadStation(TileArea area, int level, const Station *st)
{
	area.Expand(1);
	for (TileIndex tile : area) {
		const auto road = _buried_roads.find({level, tile});
		if (road != _buried_roads.end() && road->second.facility == st->index.base()) return true;
		const auto rail = _buried_tracks.find({level, tile});
		if (rail != _buried_tracks.end() && rail->second.facility == st->index.base()) return true;
		if (IsTileType(tile, TileType::Station) && GetStationIndex(tile) == st->index && GetTileZ(tile) == level) return true;
		if (IsBridgeAbove(tile) && GetBridgeHeight(GetNorthernBridgeEnd(tile)) == level &&
				(GetBridgePlatform(tile) == st || GetBridgeRoadStop(tile).st == st)) return true;
	}
	return false;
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
		RoadStopClassID spec_class, uint16_t spec_index, StationID station_to_join, bool adjacent)
{
	const RoadType rt = static_cast<RoadType>(type);
	const RoadStopType stop_type = static_cast<RoadStopType>(stop_type_byte);
	const DiagDirection dir = static_cast<DiagDirection>(direction_byte);
	if (kind == 0 || kind > 2 || stop_type >= RoadStopType::End || !ValParamRoadType(rt) || RoadTypeIsTram(rt) ||
			!IsValidDiagDirection(dir) || level < -16 || level > _settings_game.construction.map_height_limit ||
			!IsValidTile(start) || !IsValidTile(end) || !Company::IsValidID(_current_company)) return CMD_ERROR;
	if (spec_class.base() >= RoadStopClass::GetClassCount()) return CMD_ERROR;
	const RoadStopClass *cls = RoadStopClass::Get(spec_class);
	if (IsWaypointClass(*cls)) return CMD_ERROR;
	if (spec_index >= cls->GetSpecCount()) return CMD_ERROR;
	const RoadStopSpec *statspec = cls->GetSpec(spec_index);
	if (statspec != nullptr) {
		if (stop_type == RoadStopType::Truck && statspec->stop_type != ROADSTOPTYPE_FREIGHT && statspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (stop_type == RoadStopType::Bus && statspec->stop_type != ROADSTOPTYPE_PASSENGER && statspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (kind != 1 && statspec->flags.Test(RoadStopSpecFlag::DriveThroughOnly)) return CMD_ERROR;
	}

	if (!remove && statspec != nullptr && statspec->callback_mask.Test(RoadStopCallbackMask::Avail)) {
		const uint16_t cb_res = GetRoadStopCallback(CBID_STATION_AVAILABILITY, 0, 0, statspec, nullptr, INVALID_TILE, rt,
				stop_type == RoadStopType::Truck ? StationType::Truck : StationType::Bus, 0);
		if (cb_res != CALLBACK_FAILED && !Convert8bitBooleanCallback(statspec->grf_prop.grffile, CBID_STATION_AVAILABILITY, cb_res)) return CMD_ERROR;
	}

	const std::vector<TileIndex> tiles = BuriedRoadStopTiles(start, end, kind, dir);
	const TileArea area(tiles.front(), tiles.back());
	Station *join = nullptr;
	if (!remove) {
		if (std::max(area.w, area.h) > _settings_game.station.station_spread) return CommandCost(STR_ERROR_STATION_TOO_SPREAD_OUT);
		if (!RoadStop::CanAllocateItem(tiles.size())) return CommandCost(stop_type == RoadStopType::Truck ? STR_ERROR_TOO_MANY_TRUCK_STOPS : STR_ERROR_TOO_MANY_BUS_STOPS);
		if (station_to_join == StationID::Invalid()) {
			if (!adjacent) {
				auto ret = FindAdjacentUndergroundStation(area, level, _current_company, join);
				if (ret.Failed()) return ret;
			}
		} else if (station_to_join != NEW_STATION) {
			join = Station::GetIfValid(station_to_join);
			if (join == nullptr || join->owner != _current_company ||
					(!_settings_game.station.distant_join_stations && !IsAdjacentBuriedRoadStation(area, level, join))) return CMD_ERROR;
		}
	}

	CommandCost cost(ExpensesType::Construction);
	CommandCost first_error = CMD_ERROR;
	bool any = false;
	for (TileIndex tile : tiles) {
		auto ret = BuriedRoadStationAt(flags, tile, level, kind, rt, stop_type, dir, remove, area, join, statspec);
		if (ret.Failed()) {
			if (!remove) return ret;
			if (!first_error.Failed() || first_error.GetErrorMessage() == INVALID_STRING_ID) first_error = ret;
			/* Removal continues past tiles that hold no stop. */
			continue;
		}
		any = true;
		cost.AddCost(ret.GetCost());
	}
	if (!any) return first_error;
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

void ChangeOwnerOfBuriedRoads(Owner old_owner, Owner new_owner)
{
	std::map<StationID, std::set<int16_t>> affected;
	bool changed = false;
	Company *old_c = Company::GetIfValid(old_owner);
	Company *new_c = new_owner != INVALID_OWNER ? Company::GetIfValid(new_owner) : nullptr;

	for (auto it = _buried_roads.begin(); it != _buried_roads.end();) {
		if (it->second.owner == old_owner.base()) {
			changed = true;
			if (new_owner == INVALID_OWNER) {
				if (it->second.depot != UINT16_MAX) {
					Depot *d = Depot::GetIfValid(DepotID{it->second.depot});
					if (d != nullptr && d->IsBuried()) {
						CloseWindowsOfBuriedDepot(*d);
						delete d;
					}
				}
				if (it->second.facility != UINT16_MAX) {
					Station *st = Station::GetIfValid(StationID{it->second.facility});
					RoadStop *rs = it->second.stop != UINT16_MAX ? RoadStop::GetIfValid(RoadStopID{it->second.stop}) : nullptr;
					if (st != nullptr && rs != nullptr) {
						const bool is_truck = it->second.stop_type == static_cast<uint8_t>(RoadStopType::Truck);
						RoadStop **primary = is_truck ? &st->truck_stops : &st->bus_stops;
						TileArea *area = is_truck ? &st->truck_station : &st->bus_station;
						RoadStop **slot = primary;
						while (*slot != nullptr && *slot != rs) slot = &(*slot)->next;
						if (*slot == rs) *slot = rs->next;
						area->Clear();
						for (const RoadStop *left = *primary; left != nullptr; left = left->next) area->Add(left->xy);
						st->facilities.Reset(is_truck ? StationFacility::TruckStop : StationFacility::BusStop);
						if (*primary != nullptr) st->facilities.Set(is_truck ? StationFacility::TruckStop : StationFacility::BusStop);
						st->rect.AfterRemoveTile(st, it->second.tile);
						if (old_c != nullptr) old_c->infrastructure.station--;
						if (rs->IsDriveThroughStop()) rs->ClearDriveThrough();
						delete rs;
						affected[st->index].insert(it->second.level);
					}
				}
				it = _buried_roads.erase(it);
				continue;
			}
			it->second.owner = new_owner.base();
			if (it->second.facility != UINT16_MAX) {
				if (old_c != nullptr) old_c->infrastructure.station--;
				if (new_c != nullptr) new_c->infrastructure.station++;
			}
		}
		++it;
	}

	for (const auto &[id, levels] : affected) {
		Station *st = Station::GetIfValid(id);
		if (st == nullptr) continue;
		for (int16_t z : levels) ForgetBuriedRoadLevel(st, z);
		ZoningMarkDirtyStationCoverageArea(st);
		st->AfterStationTileSetChange(false, StationType::Truck);
		UpdateStationAcceptance(st, false);
	}

	if (changed) NotifyBuriedRoadLayoutChange();
}
