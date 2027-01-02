/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file tunnel_map.cpp Map accessors for tunnels. */

#include "stdafx.h"
#include "tunnelbridge_map.h"

#include "core/pool_func.hpp"
#include "3rdparty/robin_hood/robin_hood.h"
#include "3rdparty/cpp-btree/btree_map.h"

#include "underground_reservation.h"
#include "underground_road.h"
#include "legacy_tunnel_migration.h"
#include "underground_detector.h"
#include "viewport_func.h"
#include "signal_func.h"
#include "settings_type.h"
#include "safeguards.h"

/** All tunnel portals tucked away in a pool. */
UndergroundReservations _underground_reservations;
void MarkUndergroundReservationDirty(const UndergroundRouteStep &piece)
{
	const bool show_reservation = _settings_client.gui.show_track_reservation;
	const int level = std::min(piece.entry_level, piece.exit_level);
	if (_extra_aspects > 0) {
		const auto *rail = GetExtraplanarRailPieceExact(level, piece.tile);
		if (rail != nullptr && HasBit(rail->signals, piece.direction)) MarkPreviousSignalDisplaysDirty(piece.tile, piece.direction, level);
	}
	if (!_underground_rail_view && !(show_reservation && _unfinished_portals.contains(piece.tile))) return;
	if (!show_reservation) {
		const auto rail = FindBuriedTile(level, piece.tile);
		if (rail == _buried_tracks.end() || rail->second.signals == 0) return;
	}
	MarkTileDirtyByTile(piece.tile, VMDF_NOT_MAP_MODE, 0, level);
}

void MarkUndergroundReservationChanged(const UndergroundRouteStep &piece)
{
	AddBuriedTrackToSignalBuffer(piece);
	MarkUndergroundReservationDirty(piece);
}

BuriedTrackMap _buried_tracks;
std::map<std::pair<int, TileIndex>, int16_t> _underground_corners;

int GetUndergroundCorner(int level, TileIndex tile)
{
	auto it = _underground_corners.find({level, tile});
	return it == _underground_corners.end() ? level : it->second;
}

std::pair<Slope, int> GetUndergroundGround(int level, TileIndex tile)
{
	if (_underground_corners.empty()) return {SLOPE_FLAT, level};
	return GetTileSlopeGivenHeight(GetUndergroundCorner(level, tile), GetUndergroundCorner(level, TileAddXY(tile, 1, 0)),
			GetUndergroundCorner(level, TileAddXY(tile, 0, 1)), GetUndergroundCorner(level, TileAddXY(tile, 1, 1)));
}
/**
 * A lowered inclined floor is a single ramp accessible from either of its ends.
 * Never reinterpret a compound slope, or a separately terraformed lower floor.
 */
std::pair<Slope, int> GetUndergroundWayGround(int level, TileIndex tile)
{
	const auto ground = GetUndergroundGround(level, tile);
	if (ground.first != SLOPE_FLAT || ground.second != level || _underground_corners.empty()) return ground;
	const auto above = GetUndergroundGround(level + 1, tile);
	if (above.second == level && GetInclinedSlopeDirection(above.first) != DiagDirection::Invalid) return above;
	return ground;
}

/** A stored ramp can exist without an excavated floor. Only the return face of
 * a lowered cut can hide its upper end when the way continues at the bottom. */
static Slope GetLowContinuationSlope(int level, TileIndex tile, DiagDirection uphill)
{
	const auto [cut, height] = GetUndergroundGround(level + 1, tile);
	const Slope slope = InclinedSlope(uphill);
	return height == level && cut == slope ? SLOPE_FLAT : slope;
}

/** Resolve the physical grade for drawing and selecting track on a cut. */
Slope GetBuriedRailDisplaySlope(const BuriedTrack &rail)
{
	if (rail.uphill == DiagDirection::Invalid) return SLOPE_FLAT;
	/* Old saves may have a decorative mouth on the return face of a depression.
	 * Use the same low-level continuation as the route step, without changing the saved track. */
	const auto step = GetExtraplanarRailStep(rail, rail.level, DiagDirToDiagTrackdir(rail.uphill));
	if (step && step->exit_level == rail.level) {
		const TileIndex next = AddTileIndexDiffCWrap(rail.tile, TileIndexDiffCByDiagDir(rail.uphill));
		if (rail.portal_mouth || (IsValidTile(next) && HasExtraplanarRailPiece(rail.level, next))) {
			return GetLowContinuationSlope(rail.level, rail.tile, rail.uphill);
		}
	}
	return InclinedSlope(rail.uphill);
}

Slope GetBuriedRoadDisplaySlope(const BuriedRoad &road)
{
	if (road.uphill == DiagDirection::Invalid) return SLOPE_FLAT;
	if (GetBuriedRoadExitLevel(road, road.uphill) == road.level) return GetLowContinuationSlope(road.level, road.tile, road.uphill);
	return InclinedSlope(road.uphill);
}

std::map<TileIndex, uint32_t> _unfinished_portals;
bool _has_laid_tunnels = false;
static std::map<std::pair<TileIndex, TileIndex>, uint> _laid_tunnel_lengths;

uint GetLaidTunnelLength(TileIndex begin, TileIndex end)
{
	auto it = _laid_tunnel_lengths.find(std::minmax(begin, end));
	return it == _laid_tunnel_lengths.end() ? 0 : it->second;
}
TunnelPool _tunnel_pool("Tunnel");
INSTANTIATE_POOL_METHODS(Tunnel)

static robin_hood::unordered_map<TileIndex, TunnelID> _tunnel_tile_index_map;
static robin_hood::unordered_map<uint64_t, Tunnel *> _bent_tunnels;
static btree::btree_multimap<uint64_t, Tunnel *> _tunnel_axis_height_index;

static uint64_t GetTunnelAxisHeightCacheKey(TileIndex tile, uint8_t height, bool y_axis) {
	if (y_axis) {
		// tunnel extends along Y axis (DiagDirection::SE from north end), has same X values
		return TileX(tile) | (((uint64_t) height) << 24) | (((uint64_t) 1) << 32);
	} else {
		// tunnel extends along X axis (DiagDirection::SW from north end), has same Y values
		return TileY(tile) | (((uint64_t) height) << 24);
	}
}

static inline uint64_t GetTunnelAxisHeightCacheKey(const Tunnel *t) {
	return GetTunnelAxisHeightCacheKey(t->tile_n, t->height, t->tile_s - t->tile_n > (TileIndexDiff)Map::MaxX());
}

/**
 * Clean up a tunnel tile
 */
Tunnel::~Tunnel()
{
	if (CleaningPool()) return;
	_legacy_tunnel_migration_retries.erase(this->index);

	if (this->index >= TUNNEL_ID_MAP_LOOKUP) {
		_tunnel_tile_index_map.erase(this->tile_n);
		_tunnel_tile_index_map.erase(this->tile_s);
	}

	if (!this->laid_route.empty()) {
		_laid_tunnel_lengths.erase({tile_n, tile_s});
		_has_laid_tunnels = !_laid_tunnel_lengths.empty();
		for (size_t i = 0; i < laid_route.size(); ++i) {
			for (int z : {route_levels.empty() ? int(height) : int(route_levels[i]), route_levels.empty() ? int(height) : int(route_levels[i + 1])}) _bent_tunnels.erase((uint64_t(z) << 32) | laid_route[i].base());
		}
		return;
	}
	if (HasTunnelBends(tile_n, tile_s)) {
		UndergroundAlignment(tile_n, tile_s).Walk([&](TileIndex tile) { _bent_tunnels.erase((uint64_t(height) << 32) | tile.base()); return true; });
		return;
	}
	[[maybe_unused]] bool have_erased = false;
	const auto key = GetTunnelAxisHeightCacheKey(this);
	for (auto it = _tunnel_axis_height_index.lower_bound(key); it != _tunnel_axis_height_index.end() && it->first == key; ++it) {
		if (it->second == this) {
			_tunnel_axis_height_index.erase(it);
			have_erased = true;
			break;
		}
	}
	assert(have_erased);
}

/**
 * Update tunnel indexes
 */
void Tunnel::UpdateIndexes()
{
	if (!this->laid_route.empty()) {
		_laid_tunnel_lengths[{tile_n, tile_s}] = static_cast<uint>(this->laid_route.size());
		_has_laid_tunnels = true;
		for (size_t i = 0; i < this->laid_route.size(); ++i) {
			const auto tile = this->laid_route[i];
			this->route_positions.emplace(tile, i);
			for (int z : {route_levels.empty() ? int(height) : int(route_levels[i]), route_levels.empty() ? int(height) : int(route_levels[i + 1])}) _bent_tunnels[(uint64_t(z) << 32) | tile.base()] = this;
		}
	}
	if (this->index >= TUNNEL_ID_MAP_LOOKUP) {
		_tunnel_tile_index_map[this->tile_n] = this->index;
		_tunnel_tile_index_map[this->tile_s] = this->index;
	}

	if (!this->laid_route.empty()) return;
	if (HasTunnelBends(tile_n, tile_s)) {
		UndergroundAlignment(tile_n, tile_s).Walk([&](TileIndex tile) { _bent_tunnels[(uint64_t(height) << 32) | tile.base()] = this; return true; });
		return;
	}
	_tunnel_axis_height_index.insert({ GetTunnelAxisHeightCacheKey(this), this });
}

/**
 * Tunnel pool is about to be cleaned
 */
void Tunnel::PreCleanPool()
{
	_legacy_tunnel_migration_retries.clear();
	_underground_reservations = {};
	_underground_detector_approaches.clear();
	_unfinished_portals.clear();
	_buried_tracks.clear();
	ResetBuriedSignalBlocks();
	_unfinished_road_portals.clear();
	_buried_roads.clear();
	_underground_corners.clear();
	_laid_tunnel_lengths.clear();
	_has_laid_tunnels = false;
	_tunnel_tile_index_map.clear();
	_tunnel_axis_height_index.clear();
	_bent_tunnels.clear();
}

TunnelID GetTunnelIndexByLookup(TileIndex t)
{
	auto iter = _tunnel_tile_index_map.find(t);
	assert_tile(iter != _tunnel_tile_index_map.end(), t);
	return iter->second;
}

/**
 * Gets the other end of the tunnel. Where a vehicle would reappear when it
 * enters at the given tile.
 * @param tile the tile to search from.
 * @return the tile of the other end of the tunnel.
 */
TileIndex GetOtherTunnelEnd(TileIndex tile)
{
	return Tunnel::GetByTile(tile)->GetOtherEnd(tile);
}

static inline bool IsTunnelInWaySingleAxis(TileIndex tile, int z, IsTunnelInWayFlags flags, bool y_axis, TileIndexDiff tile_diff, const Tunnel *except)
{
	const auto key = GetTunnelAxisHeightCacheKey(tile, z, y_axis);
	for (auto it = _tunnel_axis_height_index.lower_bound(key); it != _tunnel_axis_height_index.end() && it->first == key; ++it) {
		const Tunnel *t = it->second;
		if (t == except || t->tile_n > tile || tile > t->tile_s) continue;

		if (!t->is_chunnel && (flags & ITIWF_CHUNNEL_ONLY)) {
			continue;
		}
		if (t->is_chunnel && (flags & ITIWF_IGNORE_CHUNNEL)) {
			/* Only if tunnel was built over water is terraforming is allowed between portals. */
			const TileIndexDiff delta = tile_diff * 4;  // 4 tiles ramp.
			if (tile < t->tile_n + delta || t->tile_s - delta < tile) return true;
			continue;
		}
		return true;
	}
	return false;
}

/**
 * Is there a tunnel in the way in any direction?
 * @param tile the tile to search from.
 * @param z the 'z' to search on.
 * @param flags Tunnel and buried railway/road types to ignore.
 * @param except A legacy tunnel being replaced at this position, if any.
 * @return Whether that level is occupied by a tunnel or buried infrastructure.
 */
bool IsTunnelInWay(TileIndex tile, int z, IsTunnelInWayFlags flags, const Tunnel *except)
{
	if (!(flags & ITIWF_CHUNNEL_ONLY)) {
		if (!(flags & ITIWF_IGNORE_BURIED_TRACK) && !_buried_tracks.empty() && FindBuriedTile(z, tile) != _buried_tracks.end()) return true;
		if (!(flags & ITIWF_IGNORE_BURIED_ROAD) && !_buried_roads.empty() && FindBuriedRoadTile(z, tile) != _buried_roads.end()) return true;
	}
	auto it = _bent_tunnels.find((uint64_t(z) << 32) | tile.base());
	if (it != _bent_tunnels.end() && it->second != except && !(flags & ITIWF_CHUNNEL_ONLY)) return true;
	if (z < 0 || z > 255) return false;
	return IsTunnelInWaySingleAxis(tile, z, flags, false, 1, except) ||
			IsTunnelInWaySingleAxis(tile, z, flags, true, TileOffsByDiagDir(DiagDirection::SE), except);
}

void SetTunnelSignalStyle(TileIndex t, uint8_t style)
{
	if (style == 0) {
		/* Style already 0 */
		if (!HasBit(_m[t].m3, 7)) return;

		ClrBit(_m[t].m3, 7);
	} else {
		SetBit(_m[t].m3, 7);
	}
	Tunnel *tunnel = Tunnel::GetByTile(t);
	if (t == tunnel->tile_n) {
		tunnel->style_n = style;
	} else {
		tunnel->style_s = style;
	}
}

uint8_t GetTunnelSignalStyleExtended(TileIndex t)
{
	return Tunnel::GetByTile(t)->GetSignalStyle(t);
}
