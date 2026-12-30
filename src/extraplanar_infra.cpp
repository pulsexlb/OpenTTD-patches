/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_infra.cpp Structural infrastructure (Infra) storage and unified 3D voxel queries. */

#include "stdafx.h"
#include "extraplanar_infra.h"

#include <algorithm>
#include <climits>
#include <vector>
#include "direction_func.h"
#include "map_func.h"
#include "tile_map.h"
#include "track_func.h"
#include "underground_rail.h"

#include "safeguards.h"

ExtraplanarInfraMap _extraplanar_infra;
ExtraplanarBridgeSpanMap _extraplanar_bridge_spans;
static std::map<TileIndex, int16_t> _extraplanar_bridge_head_levels;
static std::multimap<TileIndex, int16_t> _extraplanar_bridge_levels_by_tile;
static uint32_t _next_extraplanar_bridge_span_id = 1;

void ClearExtraplanarInfra()
{
	_extraplanar_infra.clear();
	_extraplanar_bridge_spans.clear();
	_extraplanar_bridge_head_levels.clear();
	_extraplanar_bridge_levels_by_tile.clear();
	_next_extraplanar_bridge_span_id = 1;
}

BridgePieces CalcExtraplanarBridgePiece(uint dist_from_north, uint dist_from_south)
{
	if (dist_from_north == 1) {
		return BRIDGE_PIECE_NORTH;
	} else if (dist_from_south == 1) {
		return BRIDGE_PIECE_SOUTH;
	} else if (dist_from_north < dist_from_south) {
		return dist_from_north & 1 ? BRIDGE_PIECE_INNER_SOUTH : BRIDGE_PIECE_INNER_NORTH;
	} else if (dist_from_north > dist_from_south) {
		return dist_from_south & 1 ? BRIDGE_PIECE_INNER_NORTH : BRIDGE_PIECE_INNER_SOUTH;
	} else {
		return dist_from_north & 1 ? BRIDGE_PIECE_MIDDLE_EVEN : BRIDGE_PIECE_MIDDLE_ODD;
	}
}

uint32_t AddExtraplanarBridgeSpan(ExtraplanarBridgeSpan span)
{
	if (!IsValidTile(span.north_end) || !IsValidTile(span.south_end) || span.north_end == span.south_end) return 0;
	if (span.bridge_type >= MAX_BRIDGES) return 0;

	const uint nx = TileX(span.north_end), ny = TileY(span.north_end);
	const uint sx = TileX(span.south_end), sy = TileY(span.south_end);
	if (span.axis == Axis::X) {
		if (ny != sy || nx >= sx) return 0;
	} else {
		if (nx != sx || ny >= sy) return 0;
	}

	const uint total_dist = span.axis == Axis::X ? (sx - nx) : (sy - ny);
	if (total_dist < 1) return 0;

	/* Reject duplicate bridgehead on the same surface tile or overlapping infra cell at the same (level, tile). */
	if (_extraplanar_bridge_head_levels.contains(span.north_end) || _extraplanar_bridge_head_levels.contains(span.south_end)) return 0;

	const DiagDirection from_north = span.axis == Axis::X ? DiagDirection::SW : DiagDirection::SE;
	const DiagDirection from_south = ReverseDiagDir(from_north);
	const TileIndexDiff step = TileOffsByDiagDir(from_north);

	std::vector<TileIndex> tiles;
	tiles.reserve(total_dist + 1);
	for (uint i = 0; i <= total_dist; ++i) {
		const TileIndex t = span.north_end + step * static_cast<int>(i);
		if (!IsValidTile(t)) return 0;
		if (_extraplanar_infra.contains({span.deck_level, t})) return 0;
		tiles.push_back(t);
	}

	if (span.id == 0) {
		while (_extraplanar_bridge_spans.contains(_next_extraplanar_bridge_span_id) || _next_extraplanar_bridge_span_id == 0) {
			++_next_extraplanar_bridge_span_id;
		}
		span.id = _next_extraplanar_bridge_span_id++;
	} else {
		if (_extraplanar_bridge_spans.contains(span.id)) return 0;
		_next_extraplanar_bridge_span_id = std::max(_next_extraplanar_bridge_span_id, span.id + 1);
	}

	_extraplanar_bridge_spans.emplace(span.id, span);
	_extraplanar_bridge_head_levels.emplace(span.north_end, span.deck_level);
	_extraplanar_bridge_head_levels.emplace(span.south_end, span.deck_level);

	for (uint i = 0; i <= total_dist; ++i) {
		const TileIndex t = tiles[i];
		ExtraplanarInfraCell cell{};
		cell.tile = t;
		cell.level = span.deck_level;
		cell.owner = span.owner;
		cell.span_id = span.id;
		cell.bridge_axis = span.axis;
		cell.bridge_type = span.bridge_type;
		if (i == 0) {
			cell.kind = span.north_flat ? ExtraplanarInfraKind::BridgeHeadFlat : ExtraplanarInfraKind::BridgeHeadRamp;
			cell.bridge_piece = BRIDGE_PIECE_HEAD;
			cell.portal_inward = from_north;
		} else if (i == total_dist) {
			cell.kind = span.south_flat ? ExtraplanarInfraKind::BridgeHeadFlat : ExtraplanarInfraKind::BridgeHeadRamp;
			cell.bridge_piece = BRIDGE_PIECE_HEAD;
			cell.portal_inward = from_south;
		} else {
			cell.kind = ExtraplanarInfraKind::BridgeDeck;
			cell.bridge_piece = CalcExtraplanarBridgePiece(i, total_dist - i);
			cell.portal_inward = DiagDirection::Invalid;
		}
		_extraplanar_infra.emplace(std::make_pair(int(span.deck_level), t), cell);
		_extraplanar_bridge_levels_by_tile.emplace(t, span.deck_level);
	}
	return span.id;
}

bool RemoveExtraplanarBridgeSpan(uint32_t span_id)
{
	const auto it = _extraplanar_bridge_spans.find(span_id);
	if (it == _extraplanar_bridge_spans.end()) return false;
	const ExtraplanarBridgeSpan span = it->second;
	const DiagDirection from_north = span.axis == Axis::X ? DiagDirection::SW : DiagDirection::SE;
	const TileIndexDiff step = TileOffsByDiagDir(from_north);
	const uint total_dist = span.axis == Axis::X ? (TileX(span.south_end) - TileX(span.north_end)) : (TileY(span.south_end) - TileY(span.north_end));

	for (uint i = 0; i <= total_dist; ++i) {
		const TileIndex t = span.north_end + step * static_cast<int>(i);
		const auto cell_it = _extraplanar_infra.find({span.deck_level, t});
		if (cell_it != _extraplanar_infra.end() && cell_it->second.span_id == span_id) {
			_extraplanar_infra.erase(cell_it);
			auto [first, last] = _extraplanar_bridge_levels_by_tile.equal_range(t);
			for (auto lit = first; lit != last; ++lit) {
				if (lit->second == span.deck_level) {
					_extraplanar_bridge_levels_by_tile.erase(lit);
					break;
				}
			}
		}
	}
	_extraplanar_bridge_head_levels.erase(span.north_end);
	_extraplanar_bridge_head_levels.erase(span.south_end);
	_extraplanar_bridge_spans.erase(it);
	return true;
}

const ExtraplanarInfraCell *FindExtraplanarInfraCell(int level, TileIndex tile)
{
	if (!IsValidTile(tile)) return nullptr;
	const auto it = _extraplanar_infra.find({level, tile});
	return it == _extraplanar_infra.end() ? nullptr : &it->second;
}

const ExtraplanarBridgeSpan *FindExtraplanarBridgeSpan(uint32_t span_id)
{
	const auto it = _extraplanar_bridge_spans.find(span_id);
	return it == _extraplanar_bridge_spans.end() ? nullptr : &it->second;
}

const ExtraplanarInfraCell *FindExtraplanarBridgeHead(TileIndex tile)
{
	if (!IsValidTile(tile)) return nullptr;
	const auto head = _extraplanar_bridge_head_levels.find(tile);
	if (head == _extraplanar_bridge_head_levels.end()) return nullptr;
	const auto cell = _extraplanar_infra.find({head->second, tile});
	return cell != _extraplanar_infra.end() && cell->second.IsBridgeHead() ? &cell->second : nullptr;
}

bool HasAnyExtraplanarBridgeHeads()
{
	return !_extraplanar_bridge_head_levels.empty();
}

std::vector<const ExtraplanarInfraCell *> GetExtraplanarBridgeDecksAt(TileIndex tile)
{
	std::vector<const ExtraplanarInfraCell *> decks;
	if (_extraplanar_bridge_levels_by_tile.empty() || !IsValidTile(tile)) return decks;

	auto [first, last] = _extraplanar_bridge_levels_by_tile.equal_range(tile);
	for (auto it = first; it != last; ++it) {
		const auto cell_it = _extraplanar_infra.find({int(it->second), tile});
		if (cell_it != _extraplanar_infra.end() && cell_it->second.kind == ExtraplanarInfraKind::BridgeDeck) {
			decks.push_back(&cell_it->second);
		}
	}
	std::sort(decks.begin(), decks.end(), [](const ExtraplanarInfraCell *a, const ExtraplanarInfraCell *b) {
		return a->level < b->level;
	});
	return decks;
}

std::vector<int> GetExtraplanarBridgeLevelsAt(TileIndex tile)
{
	std::vector<int> levels;
	if (_extraplanar_bridge_levels_by_tile.empty() || !IsValidTile(tile)) return levels;

	auto [first, last] = _extraplanar_bridge_levels_by_tile.equal_range(tile);
	for (auto it = first; it != last; ++it) {
		levels.push_back(it->second);
	}
	std::sort(levels.begin(), levels.end());
	return levels;
}

int GetMaxExtraplanarBridgeLevelAt(TileIndex tile)
{
	if (_extraplanar_bridge_levels_by_tile.empty() || !IsValidTile(tile)) return INT_MIN;
	auto [first, last] = _extraplanar_bridge_levels_by_tile.equal_range(tile);
	int best = INT_MIN;
	for (auto it = first; it != last; ++it) {
		if (it->second > best) best = it->second;
	}
	return best;
}

uint16_t GetExtraplanarBridgeSpeedLimit(int level, TileIndex tile)
{
	if (_extraplanar_infra.empty()) return 0;
	const auto *cell = FindExtraplanarInfraCell(level, tile);
	if (cell == nullptr || !cell->IsBridge() || cell->bridge_type >= MAX_BRIDGES) return 0;
	return GetBridgeSpec(cell->bridge_type)->speed;
}

uint16_t GetExtraplanarBridgeSpeedLimit(const ExtraplanarRouteStep &step)
{
	if (_extraplanar_infra.empty()) return 0;
	if (const uint16_t speed = GetExtraplanarBridgeSpeedLimit(std::min(step.entry_level, step.exit_level), step.tile); speed != 0) return speed;
	if (step.entry_level != step.exit_level) {
		return GetExtraplanarBridgeSpeedLimit(std::max(step.entry_level, step.exit_level), step.tile);
	}
	return 0;
}

uint16_t GetExtraplanarBridgeSpeedLimitAtPixelZ(TileIndex tile, int pixel_z)
{
	if (_extraplanar_infra.empty() || !IsValidTile(tile)) return 0;
	const int low = pixel_z >= 0 ? pixel_z / int(TILE_HEIGHT) : -((-pixel_z + int(TILE_HEIGHT) - 1) / int(TILE_HEIGHT));
	if (const uint16_t speed = GetExtraplanarBridgeSpeedLimit(low, tile); speed != 0) return speed;
	if (pixel_z % int(TILE_HEIGHT) != 0) {
		if (const uint16_t speed = GetExtraplanarBridgeSpeedLimit(low + 1, tile); speed != 0) return speed;
	}
	if (const auto *head = FindExtraplanarBridgeHead(tile); head != nullptr &&
			head->kind == ExtraplanarInfraKind::BridgeHeadRamp &&
			pixel_z >= (head->level - 1) * int(TILE_HEIGHT) && pixel_z <= head->level * int(TILE_HEIGHT)) {
		return head->bridge_type < MAX_BRIDGES ? GetBridgeSpec(head->bridge_type)->speed : 0;
	}
	return 0;
}

ExtraplanarVoxelQuery QueryExtraplanarVoxel(int level, TileIndex tile)
{
	ExtraplanarVoxelQuery result{};
	if (!IsValidTile(tile)) return result;

	result.rail = FindExtraplanarRailPieceConst(level, tile);
	result.infra = FindExtraplanarInfraCell(level, tile);

	/* Explicit bridge infra (deck or bridgehead) takes precedence at its elevation. */
	if (result.infra != nullptr && result.infra->IsBridge()) {
		result.domain = ExtraplanarVoxelDomain::AerialBridge;
		result.infra_kind = result.infra->kind;
		result.can_build_rail = true;
		result.max_speed = result.infra->bridge_type < MAX_BRIDGES ? GetBridgeSpec(result.infra->bridge_type)->speed : 0;
		if (result.infra->IsBridgeHead()) {
			result.portal = GetExtraplanarPortalInfo(tile);
			if (result.infra->kind == ExtraplanarInfraKind::BridgeHeadRamp) {
				result.restricted_track_dir = result.infra->portal_inward;
			}
		}
		return result;
	}

	/* Surface tunnel portal projected from underground portal table. */
	if (const auto portal = GetExtraplanarPortalInfo(tile);
			portal.has_value() && portal->kind == ExtraplanarPortalKind::UndergroundTunnel && portal->level == level) {
		result.domain = ExtraplanarVoxelDomain::Surface;
		result.infra_kind = ExtraplanarInfraKind::TunnelPortal;
		result.portal = portal;
		result.can_build_rail = true;
		result.restricted_track_dir = portal->inward_dir;
		return result;
	}

	const int min_z = static_cast<int>(GetTileZ(tile));
	const int max_z = static_cast<int>(GetTileMaxZ(tile));

	/* Strictly below the 2D surface manifold: underground auto-excavation domain. */
	if (level < min_z) {
		result.domain = result.rail != nullptr ? ExtraplanarVoxelDomain::UndergroundTunnel : ExtraplanarVoxelDomain::UndergroundSolid;
		result.infra_kind = ExtraplanarInfraKind::UndergroundCavity;
		result.can_build_rail = true;
		return result;
	}

	/* Strictly above the 2D surface manifold without bridge infra: unsupported air. */
	if (level > max_z) {
		result.domain = ExtraplanarVoxelDomain::AerialEmpty;
		result.infra_kind = ExtraplanarInfraKind::None;
		result.can_build_rail = false;
		return result;
	}

	/* Intersects the 2D surface manifold without an extraplanar portal/bridgehead. */
	result.domain = ExtraplanarVoxelDomain::Surface;
	result.infra_kind = ExtraplanarInfraKind::None;
	result.can_build_rail = false;
	return result;
}

bool CanExtraplanarVoxelAcceptTrack(const ExtraplanarVoxelQuery &query, Track track)
{
	if (!query.can_build_rail || !IsValidTrack(track)) return false;
	if (query.restricted_track_dir != DiagDirection::Invalid) {
		return track == DiagDirToDiagTrack(query.restricted_track_dir);
	}
	return true;
}
