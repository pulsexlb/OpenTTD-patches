/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_infra.h Structural infrastructure (Infra) layer and unified 3D voxel queries for extraplanar rail. */

#ifndef EXTRAPLANAR_INFRA_H
#define EXTRAPLANAR_INFRA_H

#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "bridge.h"
#include "company_type.h"
#include "direction_type.h"
#include "extraplanar_rail.h"
#include "tile_type.h"
#include "track_type.h"

struct TileInfo;

/** Structural carrier kind for an extraplanar (level, tile) voxel. */
enum class ExtraplanarInfraKind : uint8_t {
	None = 0,
	UndergroundCavity, ///< Underground interior space (logically projected from terrain & buried rail).
	TunnelPortal,      ///< Surface tunnel mouth portal (restricted to normal inward track).
	BridgeDeck,        ///< Elevated bridge middle span deck (unrestricted track/junctions/signals).
	BridgeHeadFlat,    ///< Elevated bridgehead flush with terrain (unrestricted portal, allows junctions).
	BridgeHeadRamp,    ///< Elevated sloped bridgehead rising 1 level onto deck (restricted to normal inward track).
};

/** Metadata for a straight elevated extraplanar bridge shell (decoupled from track/rail). */
struct ExtraplanarBridgeSpan {
	uint32_t id = 0;
	TileIndex north_end = INVALID_TILE;
	TileIndex south_end = INVALID_TILE;
	int16_t deck_level = 0;       ///< Absolute deck elevation in terrain levels.
	Axis axis = Axis::X;          ///< Span axis (X: NE-SW, Y: NW-SE).
	BridgeType bridge_type = 0;   ///< NewGRF bridge spec index (determines speed limit and sprites).
	Owner owner = INVALID_OWNER;
	bool north_flat = false;      ///< True when north_end is a flat bridgehead; false for a sloped ramp.
	bool south_flat = false;      ///< True when south_end is a flat bridgehead; false for a sloped ramp.
};

/** Sparse per-(level, tile) structural infra cell, supporting stacked multi-level bridges. */
struct ExtraplanarInfraCell {
	TileIndex tile = INVALID_TILE;
	int16_t level = 0;
	ExtraplanarInfraKind kind = ExtraplanarInfraKind::None;
	Owner owner = INVALID_OWNER;
	uint32_t span_id = 0;
	Axis bridge_axis = Axis::X;
	BridgeType bridge_type = 0;
	BridgePieces bridge_piece = BRIDGE_PIECE_MIDDLE_ODD;
	DiagDirection portal_inward = DiagDirection::Invalid; ///< Direction entering the bridge from surface (heads only).

	bool IsBridge() const
	{
		return this->kind == ExtraplanarInfraKind::BridgeDeck ||
				this->kind == ExtraplanarInfraKind::BridgeHeadFlat ||
				this->kind == ExtraplanarInfraKind::BridgeHeadRamp;
	}

	bool IsBridgeHead() const
	{
		return this->kind == ExtraplanarInfraKind::BridgeHeadFlat ||
				this->kind == ExtraplanarInfraKind::BridgeHeadRamp;
	}
};

/** Classification of a 3D (level, tile) voxel relative to the 2D surface manifold and extraplanar infra. */
enum class ExtraplanarVoxelDomain : uint8_t {
	UndergroundSolid,  ///< Strictly below surface with no laid buried rail yet (auto-excavatable).
	UndergroundTunnel, ///< Strictly below surface with existing buried rail/structure.
	Surface,           ///< Intersects the 2D terrain surface manifold (ordinary ground or portal tile).
	AerialEmpty,       ///< Above surface with no bridge infra support (cannot build rail).
	AerialBridge,      ///< Above surface (or on a bridgehead) supported by extraplanar bridge infra.
};

/** Result of the unified 3D query(x, y, z) across terrain, tunnels, and extraplanar bridges. */
struct ExtraplanarVoxelQuery {
	ExtraplanarVoxelDomain domain = ExtraplanarVoxelDomain::Surface;
	ExtraplanarInfraKind infra_kind = ExtraplanarInfraKind::None;
	const ExtraplanarInfraCell *infra = nullptr;
	const ExtraplanarRailPiece *rail = nullptr;
	std::optional<ExtraplanarPortalInfo> portal{};
	bool can_build_rail = false;
	DiagDirection restricted_track_dir = DiagDirection::Invalid; ///< When valid, only normal track along this dir is allowed.
	uint16_t max_speed = 0; ///< Structural speed cap from bridge spec, or 0 if uncapped.
};

using ExtraplanarInfraMap = std::map<std::pair<int, TileIndex>, ExtraplanarInfraCell>;
using ExtraplanarBridgeSpanMap = std::map<uint32_t, ExtraplanarBridgeSpan>;

extern ExtraplanarInfraMap _extraplanar_infra;
extern ExtraplanarBridgeSpanMap _extraplanar_bridge_spans;

void ClearExtraplanarInfra();
/** Remove the surface OBJECT_OWNED_LAND placeholder occupying an extraplanar bridgehead tile. */
void RemoveExtraplanarBridgeHeadObject(TileIndex tile);

/** Compute the vanilla-compatible NewGRF bridge piece index for a middle tile. */
BridgePieces CalcExtraplanarBridgePiece(uint dist_from_north, uint dist_from_south);

/** Register a straight bridge span shell and its per-voxel infra cells.
 * Assigns a fresh span ID when span.id == 0. Returns the assigned span ID, or 0 on conflict/invalid geometry. */
uint32_t AddExtraplanarBridgeSpan(ExtraplanarBridgeSpan span);

/** Remove a registered bridge span and all of its infra cells and head indexes. */
bool RemoveExtraplanarBridgeSpan(uint32_t span_id);

const ExtraplanarInfraCell *FindExtraplanarInfraCell(int level, TileIndex tile);
const ExtraplanarBridgeSpan *FindExtraplanarBridgeSpan(uint32_t span_id);
const ExtraplanarInfraCell *FindExtraplanarBridgeHead(TileIndex tile);
bool HasAnyExtraplanarBridgeHeads();

/** Return all elevated BridgeDeck cells above a tile, sorted ascending by level. */
std::vector<const ExtraplanarInfraCell *> GetExtraplanarBridgeDecksAt(TileIndex tile);
/** Return all bridge infra levels (deck or head) at a tile, sorted ascending. */
std::vector<int> GetExtraplanarBridgeLevelsAt(TileIndex tile);
/** Return the highest bridge level (deck or head) at a tile, or INT_MIN if none. */
int GetMaxExtraplanarBridgeLevelAt(TileIndex tile);

/** Render all elevated extraplanar bridge middle spans above a tile (called from DrawBridgeMiddle). */
void DrawExtraplanarBridgesOnTile(const TileInfo *ti);
/** Render an extraplanar bridgehead occupying an OBJECT_OWNED_LAND surface tile. */
void DrawExtraplanarBridgeHead(TileInfo *ti, const ExtraplanarInfraCell &head);

uint16_t GetExtraplanarBridgeSpeedLimit(int level, TileIndex tile);
uint16_t GetExtraplanarBridgeSpeedLimit(const ExtraplanarRouteStep &step);
uint16_t GetExtraplanarBridgeSpeedLimitAtPixelZ(TileIndex tile, int pixel_z);

/** Unified 3D spatial query(x, y, z) unifying surface manifold, underground, and aerial bridge infra. */
ExtraplanarVoxelQuery QueryExtraplanarVoxel(int level, TileIndex tile);

/** Check whether a track orientation is permitted on the queried voxel (enforces portal lightweight restrictions). */
bool CanExtraplanarVoxelAcceptTrack(const ExtraplanarVoxelQuery &query, Track track);

#endif /* EXTRAPLANAR_INFRA_H */
