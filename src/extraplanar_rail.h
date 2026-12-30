/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_rail.h Shared domain-neutral model and query primitives for extraplanar (layered) rail networks. */

#ifndef EXTRAPLANAR_RAIL_H
#define EXTRAPLANAR_RAIL_H

#include <cassert>
#include <cstdint>
#include <map>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>
#include "company_type.h"
#include "direction_type.h"
#include "extraplanar_rail_type.h"
#include "rail_type.h"
#include "tile_type.h"
#include "track_type.h"

struct TileInfo;
struct Train;

enum class ExtraplanarLegacySignal : uint8_t {
	None,
	EntranceEnd,
	PbsOutlet,
	Bidirectional, ///< Entrance and PBS outlet on opposite faces of the same track.
};

/** Physical rail piece stored on an extraplanar layer (underground cut or aerial bridge deck). */
struct ExtraplanarRailPiece {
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
	uint8_t platform_bits = 0; ///< Tracks used as platform on a diagonal layered station; 0 for ordinary facilities.
	bool portal_mouth = false; ///< Entrance at a layered change of level.
	uint32_t signal_programs[6]{}; ///< Pool index plus one, zero denotes no restriction.
	uint8_t signal_styles[6]{}; ///< NewGRF style per track.
	ExtraplanarLegacySignal legacy_signal = ExtraplanarLegacySignal::None; ///< Execution context of a transferred native signal.
	uint16_t auto_green = 0; ///< Derived aspects for unreserved one-way signals in a free block.
	uint16_t depot = UINT16_MAX; ///< Layered workshop DepotID occupying this rail at this level.
	DiagDirection depot_facing = DiagDirection::Invalid; ///< Workshop door direction when depot is valid.

	/** Whether this piece carries a layered workshop instead of an ordinary facility. */
	bool IsDepot() const { return this->depot != UINT16_MAX; }
	/** Whether a station, waypoint or workshop occupies this piece. */
	bool HasFacility() const { return this->facility != UINT16_MAX || this->depot != UINT16_MAX; }
};

using ExtraplanarRailMap = std::map<std::pair<int, TileIndex>, ExtraplanarRailPiece>;

/** Speed adaptation keys must distinguish vertically stacked signals. */
inline uint16_t GetExtraplanarSignalSpeedKey(int level, Track track)
{
	assert(level >= -2048 && level <= 2047);
	return 0x8000 | ((level + 2048) << 3) | track;
}

/** Reachable portals from an extraplanar entry point. */
struct ExtraplanarConnections {
	std::map<TileIndex, uint> exits; ///< Reachable portals and shortest distance along laid rail, in tiles.
	std::map<TileIndex, uint64_t> exit_penalty; ///< Additional cost of programmed path restrictions.
	bool has_junction = false;
};

/** A directed extraplanar rail piece; a ramp occupies both endpoint levels. */
struct ExtraplanarRouteStep {
	TileIndex tile;
	Trackdir direction;
	int16_t entry_level;
	int16_t exit_level;

	bool MatchesPosition(TileIndex physical_tile, int pixel_z) const;
	bool ConflictsWith(const ExtraplanarRouteStep &other) const;
	bool Continues(const ExtraplanarRouteStep &previous) const;
};

using ExtraplanarPathSignal = std::tuple<TileIndex, Trackdir, int16_t>;

enum class ExtraplanarPortalKind : uint8_t {
	UndergroundTunnel, ///< Surface tunnel portal backed by underground portal records.
	BridgeHeadFlat,    ///< Elevated bridgehead flush with surface elevation (unrestricted tracks).
	BridgeHeadRamp,    ///< Elevated sloped bridgehead rising 1 level onto deck (normal track only).
};

/** Surface-to-extraplanar boundary descriptor (tunnel mouth or bridgehead). */
struct ExtraplanarPortalInfo {
	TileIndex tile = INVALID_TILE;
	int16_t level = 0;         ///< Extraplanar deck/tunnel elevation (inner side).
	int16_t surface_level = 0; ///< Surface approach elevation (level - 1 for ramp bridgeheads, else level).
	DiagDirection inward_dir = DiagDirection::Invalid; ///< Travel direction entering extraplanar space.
	DiagDirection outward_dir = DiagDirection::Invalid; ///< Travel direction exiting onto the surface.
	uint32_t rail_label = 0;
	Owner owner = INVALID_OWNER;
	ExtraplanarPortalKind kind = ExtraplanarPortalKind::UndergroundTunnel;
	bool hides_vehicle = true; ///< True for underground tunnel mouths; false for visible aerial bridges.
	bool is_ramp = false;      ///< True when portal spans [surface_level, level] vertically.
};

/* Unified piece lookup primitives (currently backed by the underground store). */
ExtraplanarRailPiece *FindExtraplanarRailPiece(int level, TileIndex tile);
const ExtraplanarRailPiece *FindExtraplanarRailPieceConst(int level, TileIndex tile);
const ExtraplanarRailPiece *FindExtraplanarRailPiece(const ExtraplanarRouteStep &step);
const ExtraplanarRailPiece *FindExtraplanarRailPieceExact(const ExtraplanarRouteStep &step);
const ExtraplanarRailPiece *GetExtraplanarRailPieceExact(int level, TileIndex tile);
bool HasExtraplanarRailPiece(int level, TileIndex tile);
/** Movement length of one directed extraplanar rail piece. */
int ExtraplanarTrackLength(const ExtraplanarRouteStep &step);

/** Render signals on an extraplanar rail piece at ti->z / ti->tileh. */
void DrawExtraplanarSignals(const TileInfo *ti, const ExtraplanarRailPiece &track, TrackBits pieces);

/** A physical surfaced rail span (native tunnel or bridge) between two portal tiles.
 * Its interior leaves the normal track-tile plane, like a layered rail. */
struct ExtraplanarRailSpan {
	TileIndex tile = INVALID_TILE;      ///< The portal or ramp tile.
	TileIndex other_end = INVALID_TILE; ///< The opposite portal or ramp tile.
	DiagDirection inward_dir = DiagDirection::Invalid;  ///< Travel direction entering the span at this tile.
	DiagDirection outward_dir = DiagDirection::Invalid; ///< Travel direction exiting onto the surface at this tile.
	bool tunnel = false;                ///< True for a tunnel, false for a bridge.
};

/** Describe a native rail tunnel or bridge portal; layered portals use GetExtraplanarPortalInfo. */
std::optional<ExtraplanarRailSpan> GetExtraplanarRailSpan(TileIndex tile);
/** Whether this part is physically inside a native tunnel or bridge span. */
bool IsTrainPartInsideRailSpan(const Train *part);

/* Unified portal boundary primitives. */
ExtraplanarRouteStep MakeExtraplanarPortalStep(const ExtraplanarPortalInfo &info, bool exit);
std::optional<ExtraplanarPortalInfo> GetExtraplanarPortalInfo(TileIndex tile);
bool HasExtraplanarPortal(TileIndex tile);
bool HasAnyExtraplanarPortals();
/** Whether a surface follower beyond this portal still has layered rail to follow. */
bool HasExtraplanarRailBeyondPortal(TileIndex entrance);
/** A terminal waiting approach for the nearest-safe search, never a route to an order. */
std::vector<ExtraplanarRouteStep> PlanExtraplanarWaitingApproach(const Train &train, TileIndex entrance,
		ExtraplanarPathSignal previous, uint64_t &penalty);
DiagDirection GetExtraplanarPortalInwardDir(TileIndex tile);
DiagDirection GetExtraplanarPortalOutwardDir(TileIndex tile);
TileIndex FindExtraplanarPortalApproach(TileIndex from, Trackdir direction);
std::optional<ExtraplanarRouteStep> GetExtraplanarPortalStep(TileIndex tile);
std::optional<ExtraplanarRouteStep> GetExtraplanarRailStep(const ExtraplanarRailPiece &rail, int level, Trackdir direction);
RailType GetExtraplanarPortalRailType(TileIndex portal);
bool IsExtraplanarPortal(const ExtraplanarRouteStep &step);
bool IsExtraplanarPortalExit(const ExtraplanarRouteStep &step);

/** Only a facing, physically contiguous entrance can follow an outlet
 * without an intervening surface reservation. */
inline bool ContinuesExtraplanarRoute(const ExtraplanarRouteStep &previous, const ExtraplanarRouteStep &next)
{
	return next.Continues(previous) && (!IsExtraplanarPortalExit(previous) || (IsExtraplanarPortal(next) && !IsExtraplanarPortalExit(next)));
}

/** An exit portal immediately followed by its facing entrance is an interior
 * link between two layered sections, not a surface outlet. */
inline bool IsChainedExtraplanarPortalExit(const std::vector<ExtraplanarRouteStep> &route, size_t index)
{
	return index + 1 < route.size() && IsExtraplanarPortalExit(route[index]) && ContinuesExtraplanarRoute(route[index], route[index + 1]);
}

/** Only a surface outlet hands the route back to the native rail follower.
 * Inspect the next planned step even if the current search window is shorter. */
template <typename Iterator>
Iterator FindExtraplanarSurfaceExit(const std::vector<ExtraplanarRouteStep> &route, Iterator first, Iterator end)
{
	for (; first != end; ++first) {
		if (IsExtraplanarPortalExit(*first) && !IsChainedExtraplanarPortalExit(route, first - route.begin())) break;
	}
	return first;
}

bool CanUseExtraplanarEntrance(const Train *train, TileIndex entrance);
bool IsExtraplanarPortalExitMatch(TileIndex tile, int level, DiagDirection travel, Owner owner, const Train *train, const RailTypes *compatible);
bool ShouldExtraplanarHideVehicle(TileIndex tile, int level);

/* Vehicle layer identity primitives (decoupled from VehState::Hidden). */
bool IsTrainOnExtraplanarRail(const Train *part);
bool IsTrainInExtraplanarLayer(const Train *part);
int GetExtraplanarDisplayLevel(int pixel_height);

#endif /* EXTRAPLANAR_RAIL_H */
