/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNDERGROUND_RAIL_H
#define UNDERGROUND_RAIL_H

#include <functional>
#include <map>
#include <optional>
#include <tuple>
#include "tile_map.h"
#include "direction_func.h"
#include "extraplanar_rail.h"
#include "order_type.h"
#include "rail_type.h"
#include "sprite_id_type.h"
#include "track_type.h"
#include "tunnel_base.h"

/** Both portals face along the longer axis. Bends share the same midpoint in either direction. */
struct UndergroundAlignment {
	std::array<TileIndex, 4> points;
	Axis axis;

	UndergroundAlignment(TileIndex a, TileIndex b)
	{
		int x = TileX(a), y = TileY(a), xx = TileX(b), yy = TileY(b);
		axis = abs(xx - x) >= abs(yy - y) ? Axis::X : Axis::Y;
		int mid = axis == Axis::X ? (x + xx) / 2 : (y + yy) / 2;
		points = {a, axis == Axis::X ? TileXY(mid, y) : TileXY(x, mid),
				axis == Axis::X ? TileXY(mid, yy) : TileXY(xx, mid), b};
	}

	template <typename F> bool Walk(F visit) const
	{
		TileIndex tile = points.front();
		if (!visit(tile)) return false;
		for (size_t i = 1; i < points.size(); ++i) {
			const TileIndex end = points[i];
			if (end == tile) continue;
			const TileIndexDiff step = TileOffsByDiagDir(DiagdirBetweenTiles(tile, end));
			while (tile != end) {
				tile += step;
				if (!visit(tile)) return false;
			}
		}
		return true;
	}
	TileIndex FirstExposedTile(int height) const
	{
		TileIndex exposed = INVALID_TILE;
		this->Walk([&](TileIndex t) {
			if (t == points.front() || t == points.back() || GetTileZ(t) > height) return true;
			exposed = t;
			return false;
		});
		return exposed;
	}
};

inline bool HasTunnelBends(TileIndex a, TileIndex b)
{
	return TileX(a) != TileX(b) && TileY(a) != TileY(b);
}

using BuriedLegacySignal = ExtraplanarLegacySignal;
using BuriedTrack = ExtraplanarRailPiece;
using BuriedTrackMap = ExtraplanarRailMap;
extern BuriedTrackMap _buried_tracks;

/** Speed adaptation keys must distinguish vertically stacked signals. */
inline uint16_t GetBuriedSignalSpeedKey(int level, Track track)
{
	return GetExtraplanarSignalSpeedKey(level, track);
}
extern std::map<std::pair<int, TileIndex>, int16_t> _underground_corners;
std::pair<Slope, int> GetTileSlopeGivenHeight(int north, int west, int east, int south);
int GetUndergroundCorner(int level, TileIndex tile);
std::pair<Slope, int> GetUndergroundGround(int level, TileIndex tile);
std::pair<Slope, int> GetUndergroundWayGround(int level, TileIndex tile);
Slope GetBuriedRailDisplaySlope(const BuriedTrack &rail);

/** The low corner of a slope is not a window into the level below. Only a
 * fully lowered floor exposes flat infrastructure on the lower level. */
inline int GetUndergroundViewFloor(int level, Slope slope, int height)
{
	return slope != SLOPE_FLAT && height < level ? level : height;
}

inline int GetUndergroundViewFloor(int level, TileIndex tile)
{
	const auto [slope, height] = GetUndergroundGround(level, tile);
	return GetUndergroundViewFloor(level, slope, height);
}

/** Physical lookup for routing and clearance, including both ends of a stored grade. */
inline auto FindBuriedTile(int level, TileIndex tile)
{
	auto it = _buried_tracks.find({level, tile});
	if (it != _buried_tracks.end()) return it;
	it = _buried_tracks.find({level - 1, tile});
	return it != _buried_tracks.end() && it->second.uphill != DiagDirection::Invalid ? it : _buried_tracks.end();
}

/** A legacy grade with a level continuation has no upper end to display or select.
 * The renderer can retain the covered bed without a second lookup. It is never a hit target. */
inline auto FindBuriedRailOnCut(int floor, TileIndex tile, const BuriedTrack **covered = nullptr)
{
	if (covered != nullptr) *covered = nullptr;
	if (_buried_tracks.empty()) return _buried_tracks.end();
	auto it = _buried_tracks.find({floor, tile});
	if (it != _buried_tracks.end()) return it;
	it = _buried_tracks.find({floor - 1, tile});
	if (it == _buried_tracks.end() || it->second.bits == 0) return _buried_tracks.end();
	if (it->second.uphill != DiagDirection::Invalid && GetBuriedRailDisplaySlope(it->second) != SLOPE_FLAT) return it;
	if (covered != nullptr) *covered = &it->second;
	return _buried_tracks.end();
}

extern std::map<TileIndex, uint32_t> _unfinished_portals;
using UndergroundConnections = ExtraplanarConnections;
using UndergroundRouteStep = ExtraplanarRouteStep;

/** The inward face of a surface mouth, independent of rail type or reservations. */
std::optional<UndergroundRouteStep> GetBuriedRailPortal(TileIndex tile);
/** The physical traversal of a buried piece from the given level and direction. */
std::optional<UndergroundRouteStep> GetBuriedRailStep(const BuriedTrack &rail, int level, Trackdir direction);
/** Rail type of the mouth rail associated with an unfinished portal, or INVALID_RAILTYPE. */
RailType GetBuriedPortalRailType(TileIndex portal);
/** Whether the 90 degree turn setting disallows continuing from the previous piece into this rail. */
bool BuriedRail90DegTurnDisallowed(Trackdir previous_direction, RailType previous_type, const BuriedTrack &next, bool forbid_90_deg);

struct Train;
struct Order;
struct FindDepotData;
/** Resolve the actual directed underground piece occupied by an individual train part. */
std::optional<UndergroundRouteStep> GetTrainBuriedPosition(const Train *part);
/** Find a reachable surface or underground depot from the consist's physical underground ends. */
FindDepotData FindClosestDepotFromBuried(const Train *train, int max_distance);
/** Eligible physical contact ends for the current couple order; honor existing claims. */
std::vector<const Train *> GetBuriedCoupleContactEnds(const Train *moving);
bool ClaimBuriedCoupleTarget(Train *moving, const Train *contact, uint32_t cost);
UndergroundConnections FindUndergroundConnections(TileIndex entrance, TileIndex destination = INVALID_TILE, std::vector<UndergroundRouteStep> *route = nullptr, const Train *train = nullptr);
using UndergroundPathSignal = ExtraplanarPathSignal;
/** Continue an any-depot search from an outward mouth, including the first surface step. */
FindDepotData YapfTrainFindDepotFromBuriedExit(const Train *train, TileIndex exit, int max_cost, UndergroundPathSignal previous);
UndergroundConnections FindUndergroundConnectionsWithSignals(TileIndex entrance, TileIndex destination,
		std::vector<UndergroundRouteStep> *route, const Train *train, UndergroundPathSignal previous,
		std::map<TileIndex, UndergroundPathSignal> *exit_signals = nullptr, FindDepotData *workshop = nullptr);
/** Add the two mouth pieces to a successfully resolved through route. */
void AddUndergroundPortalSteps(std::vector<UndergroundRouteStep> &route, TileIndex entrance, TileIndex exit);
/** Visit directed rail pieces reachable from this piece. A false visitor result stops the search. */
UndergroundConnections VisitBuriedRailAhead(const UndergroundRouteStep &from, const std::function<bool(const UndergroundRouteStep &)> &visit);
/** Plan to an exact directed rail piece, honoring the train's restrictions. */
std::vector<UndergroundRouteStep> PlanBuriedRailToStep(const Train *train, const UndergroundRouteStep &from, const UndergroundRouteStep &goal, size_t &budget,
		const std::function<bool(const UndergroundRouteStep &)> &allow_step = {}, uint64_t *cost = nullptr);
bool IsFollowedTrainPartOnAdjacentLevel(const Train *part);
bool HasIncomingUndergroundConnection(TileIndex mouth);
bool IsTrainOnBuriedRail(const Train *part);
/** Whether this part is physically on an underground layer, either buried rail or a buried depot. */
bool IsTrainInUndergroundLayer(const Train *part);
bool IsTrainInsideRailTunnel(const Train *part);
int GetUndergroundDisplayLevel(int pixel_height);
TileIndex GetUndergroundApproach(TileIndex from, Trackdir direction);
TileIndex GetReservedUndergroundExit(TileIndex from, Trackdir direction, const Train *owner, uint &length);
bool CanUseUndergroundEntrance(const Train *train, TileIndex entrance);
std::vector<TileIndex> PreferredUndergroundExits(const Train *train, TileIndex entrance, const UndergroundConnections &network);
bool UndergroundRouteVisits(TileIndex entrance, TileIndex exit, uint16_t id, const Train *train = nullptr);
bool WaitForBuriedWaypointRoute(const Train *train);
std::vector<UndergroundRouteStep> UndergroundStationApproach(const Train *train, TileIndex from, Trackdir td);
bool ShouldReverseForBuriedStation(const Train *train);
bool ShouldReverseAtBuriedDeadEnd(const Train *train);
bool ExtendUndergroundStationJourney(Train *train);
bool ReplanBuriedSuffix(Train *train, bool immediate = false);
bool ReplanBlockedUndergroundSignal(const Train *train);
StationID ClaimedSurfaceCoupleStation(const Train *train, const Order &order);
const Order *NextBuriedViaOrder(const Train *train, const Order &via, VehicleOrderID &index, uint &remaining);
TileIndex PlanUndergroundExit(const Train *train, TileIndex entrance, std::vector<UndergroundRouteStep> &route);
/** Static reachability probe for a surface station/waypoint from a portal.
 * Ignores temporary red signals and returns true when the answer is unknown. */
bool BuriedEntranceHasSurfaceExitRoute(const Train *train, TileIndex entrance);
TileIndex FindLaidTunnelAt(TileIndex tile, int level);
void NotifyBuriedTrackLayoutChange();
void ChangeOwnerOfBuriedRail(Owner old_owner, Owner new_owner);
void MigrateLegacyRailTunnels(bool during_load = true);
void RemoveUnfinishedPortal(TileIndex tile);
struct TileInfo;
void DrawUnfinishedPortal(TileInfo *ti, uint32_t label, bool buried);
std::pair<const BuriedTrack *, TrackBits> GetBuriedTrackForView(int level, TileIndex tile, const BuriedTrack **covered = nullptr);
DiagDirections GetBuriedRampFootDirections(const BuriedTrack &bed);
bool IsBuriedRampFootOccluded(int level, const BuriedTrack &ramp);
bool IsBuriedRampFootShoulder(int level, TileIndex tile, Slope slope);
SpriteID GetBuriedRampFootSprite(const BuriedTrack &bed, DiagDirection uphill);
void DrawBuriedTrack(TileInfo *ti, const BuriedTrack &track, TrackBits pieces);

extern bool _underground_rail_view;
extern int _rail_slice_level; ///< Absolute elevation of the local cut plane, in terrain levels.
bool IsSurfaceTileVisibleAtLevel(TileIndex tile, int level);
bool IsBridgeDeckVisibleAtLevel(TileIndex ramp, TileIndex other, int level);
/** Local view only. Simulation commands take explicit layer and object identities. */
inline bool IsSurfaceTileInView(TileIndex tile) { return !_underground_rail_view || IsSurfaceTileVisibleAtLevel(tile, _rail_slice_level); }
bool IsBridgeAboveInView(TileIndex tile);
void SetUndergroundRailView(bool enabled, int level);
/** A route step actually using a portal, at the elevation of its mouth. */
bool IsBuriedPortal(const UndergroundRouteStep &step);
/** A layered route step whose travel direction leads out onto the surface. */
bool IsBuriedPortalExit(const UndergroundRouteStep &step);

/** Resolve the native signal face for this physical portal and travel direction. */
BuriedLegacySignal GetBuriedLegacySignal(const UndergroundRouteStep &step);
bool CanPassBuriedLegacyOutlet(const Train *train, const UndergroundRouteStep &step);

#endif
