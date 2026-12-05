/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file tunnel_base.h Base for all tunnels */

#ifndef TUNNEL_BASE_H
#define TUNNEL_BASE_H

#include "tunnel_map.h"
#include "core/pool_type.hpp"

#include <map>
struct Tunnel;

using TunnelPool = Pool<Tunnel, TunnelID, 64>;
extern TunnelPool _tunnel_pool;

struct Tunnel : TunnelPool::PoolItem<&_tunnel_pool> {
	TileIndex tile_n = INVALID_TILE; ///< North tile of tunnel.
	TileIndex tile_s = INVALID_TILE; ///< South tile of tunnel.
	uint8_t height = 0;              ///< Tunnel height
	std::vector<TileIndex> laid_route; ///< Ordered interior tiles from north portal to south.
	/** Elevations of successive tile boundaries, ordered from the north portal. Empty for level tunnels. */
	std::vector<int16_t> route_levels;
	std::map<TileIndex, size_t> route_positions;
	bool is_chunnel = false;         ///< Whether this tunnel is a chunnel
	bool keep_native = false;        ///< Built explicitly as a native rail tunnel.
	uint8_t style_n = 0;             ///< Style (new signals) of north tile of tunnel.
	uint8_t style_s = 0;             ///< Style (new signals) of south tile of tunnel.

	Tunnel(TunnelID index) : PoolItemBase(index) {}
	~Tunnel();

	Tunnel(TunnelID index, TileIndex tile_n, TileIndex tile_s, uint8_t height, bool is_chunnel, std::vector<TileIndex> route = {}, std::vector<int16_t> levels = {}) :
		PoolItemBase(index), tile_n(tile_n), tile_s(tile_s), height(height), laid_route(std::move(route)), route_levels(std::move(levels)), is_chunnel(is_chunnel)
	{
		this->UpdateIndexes();
	}

	inline TileIndex GetOtherEnd(TileIndex tile) const
	{
		return this->tile_n == tile ? this->tile_s : this->tile_n;
	}

	inline uint8_t GetSignalStyle(TileIndex tile) const
	{
		return this->tile_n == tile ? this->style_n : this->style_s;
	}

	void UpdateIndexes();

	static inline Tunnel *GetByTile(TileIndex tile)
	{
		return Tunnel::Get(GetTunnelIndex(tile));
	}

	static void PreCleanPool();
};

#endif /* TUNNEL_BASE_H */
