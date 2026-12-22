/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNDERGROUND_RAIL_H
#define UNDERGROUND_RAIL_H

#include <functional>
#include <map>
#include <optional>
#include <tuple>
#include "tile_map.h"
#include "direction_func.h"
#include "rail_type.h"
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

enum class BuriedLegacySignal : uint8_t {
	None,
	EntranceEnd,
	PbsOutlet,
	Bidirectional, ///< Entrance and PBS outlet on opposite faces of the same track.
};

struct BuriedTrack {
	TileIndex tile;
	int16_t level;
	uint32_t label;
	uint8_t bits;
	uint8_t owner;
	DiagDirection uphill = DiagDirection::Invalid;
	uint16_t signals = 0; ///< Directed signal heads on this tile.
	uint8_t one_way = 0; ///< Tracks whose signal prohibits reverse travel.
	uint8_t semaphore = 0;
	uint16_t facility = UINT16_MAX; ///< Station or waypoint occupying this rail at this level.
	uint16_t style = 0; ///< Station spec and even layout.
	uint8_t platform_bits = 0; ///< Tracks used as platform on a diagonal underground station; 0 for ordinary facilities.
	bool portal_mouth = false; ///< Entrance at an underground change of level.
	uint32_t signal_programs[6]{}; ///< Pool index plus one, zero denotes no restriction.
	uint8_t signal_styles[6]{}; ///< NewGRF style per track.
	BuriedLegacySignal legacy_signal = BuriedLegacySignal::None; ///< Execution context of a transferred native signal.
	uint16_t auto_green = 0; ///< Derived aspects for unreserved one-way signals in a free block.
	uint16_t depot = UINT16_MAX; ///< Buried workshop DepotID occupying this rail at this level.
	DiagDirection depot_facing = DiagDirection::Invalid; ///< Workshop door direction when depot is valid.

	/** Whether this piece carries a buried workshop instead of an ordinary facility. */
	bool IsDepot() const { return this->depot != UINT16_MAX; }
	/** Whether a station, waypoint or workshop occupies this piece. */
	bool HasFacility() const { return this->facility != UINT16_MAX || this->depot != UINT16_MAX; }
};

using BuriedTrackMap = std::map<std::pair<int, TileIndex>, BuriedTrack>;
extern BuriedTrackMap _buried_tracks;

/** Speed adaptation keys must distinguish vertically stacked signals. */
inline uint16_t GetBuriedSignalSpeedKey(int level, Track track)
{
	assert(level >= -2048 && level <= 2047);
	return 0x8000 | ((level + 2048) << 3) | track;
}
extern std::map<std::pair<int, TileIndex>, int16_t> _underground_corners;
std::pair<Slope, int> GetTileSlopeGivenHeight(int north, int west, int east, int south);
int GetUndergroundCorner(int level, TileIndex tile);
std::pair<Slope, int> GetUndergroundGround(int level, TileIndex tile);
/** A ramp belongs to both the lower and upper cut planes. */
inline auto FindBuriedTile(int level, TileIndex tile)
{
	auto it = _buried_tracks.find({level, tile});
	if (it != _buried_tracks.end()) return it;
	it = _buried_tracks.find({level - 1, tile});
	return it != _buried_tracks.end() && it->second.uphill != DiagDirection::Invalid ? it : _buried_tracks.end();
}

extern std::map<TileIndex, uint32_t> _unfinished_portals;
struct UndergroundConnections {
	std::map<TileIndex, uint> exits; ///< Reachable portals and shortest distance along laid rail, in tiles.
	std::map<TileIndex, uint64_t> exit_penalty; ///< Additional cost of programmed path restrictions.
	bool has_junction = false;
};

/** A directed rail piece; a ramp occupies both endpoint levels. */
struct UndergroundRouteStep {
	TileIndex tile;
	Trackdir direction;
	int16_t entry_level;
	int16_t exit_level;

	bool MatchesPosition(TileIndex physical_tile, int pixel_z) const;
	bool ConflictsWith(const UndergroundRouteStep &other) const;
	bool Continues(const UndergroundRouteStep &previous) const;
};

/** The inward face of a surface mouth, independent of rail type or reservations. */
std::optional<UndergroundRouteStep> GetBuriedRailPortal(TileIndex tile);
/** The physical traversal of a buried piece from the given level and direction. */
std::optional<UndergroundRouteStep> GetBuriedRailStep(const BuriedTrack &rail, int level, Trackdir direction);
/** Rail type of the mouth rail associated with an unfinished portal, or INVALID_RAILTYPE. */
RailType GetBuriedPortalRailType(TileIndex portal);
/** Whether the 90 degree turn setting disallows continuing from the previous piece into this rail. */
bool BuriedRail90DegTurnDisallowed(Trackdir previous_direction, RailType previous_type, const BuriedTrack &next, bool forbid_90_deg);

struct Train;
struct FindDepotData;
/** Resolve the actual directed underground piece occupied by an individual train part. */
std::optional<UndergroundRouteStep> GetTrainBuriedPosition(const Train *part);
/** Find a reachable surface or underground depot from the consist's physical underground ends. */
FindDepotData FindClosestDepotFromBuried(const Train *train, int max_distance);
/** Eligible physical contact ends for the current couple order; honor existing claims. */
std::vector<const Train *> GetBuriedCoupleContactEnds(const Train *moving);
bool ClaimBuriedCoupleTarget(Train *moving, const Train *contact, uint32_t cost);
UndergroundConnections FindUndergroundConnections(TileIndex entrance, TileIndex destination = INVALID_TILE, std::vector<UndergroundRouteStep> *route = nullptr, const Train *train = nullptr);
using UndergroundPathSignal = std::tuple<TileIndex, Trackdir, int16_t>;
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
void DrawUnfinishedPortal(TileInfo *ti, uint32_t label);
std::pair<const BuriedTrack *, TrackBits> GetBuriedTrackForView(int level, TileIndex tile);
void DrawBuriedTrack(TileInfo *ti, const BuriedTrack &track, TrackBits pieces);

extern bool _underground_rail_view;
extern int _rail_slice_level; ///< Absolute elevation of the local cut plane, in terrain levels.
bool IsSurfaceTileVisibleAtLevel(TileIndex tile, int level);
void SetUndergroundRailView(bool enabled, int level);
/** A route step actually using a portal, at the elevation of its mouth. */
bool IsBuriedPortal(const UndergroundRouteStep &step);
/** A layered route step whose travel direction leads out onto the surface. */
bool IsBuriedPortalExit(const UndergroundRouteStep &step);
/** Resolve the native signal face for this physical portal and travel direction. */
BuriedLegacySignal GetBuriedLegacySignal(const UndergroundRouteStep &step);
bool CanPassBuriedLegacyOutlet(const Train *train, const UndergroundRouteStep &step);

#endif
