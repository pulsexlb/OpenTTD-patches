/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file yapf_node_road.hpp Node tailored for road pathfinding. */

#ifndef YAPF_NODE_ROAD_HPP
#define YAPF_NODE_ROAD_HPP

#include "../../tile_type.h"
#include "../../track_type.h"
#include "../../depot_type.h"
#include "nodelist.hpp"
#include "yapf_node.hpp"

/** Yapf Node for road YAPF */
struct CYapfRoadNode : CYapfNodeT<CYapfNodeKeyExitDir, CYapfRoadNode> {
	typedef CYapfNodeT<CYapfNodeKeyExitDir, CYapfRoadNode> base;

	TileIndex segment_last_tile;
	Trackdir segment_last_td;
	/** Buried section crossed to reach segment_last_tile, INVALID_TILE when none.
	 * The buried route is one edge in YAPF: its interior is never expanded. */
	TileIndex buried_entrance = INVALID_TILE;
	TileIndex buried_exit = INVALID_TILE;
	uint16_t buried_distance = 0;
	/** The buried section ends on its destination: the node stands on a buried stop tile. */
	bool buried_goal = false;
	DepotID buried_depot = DepotID::Invalid(); ///< Buried depot reached by this synthetic goal, if any.

	void Set(CYapfRoadNode *parent, TileIndex tile, Trackdir td, bool is_choice)
	{
		this->base::Set(parent, tile, td, is_choice);
		this->segment_last_tile = tile;
		this->segment_last_td = td;
		this->buried_entrance = INVALID_TILE;
		this->buried_exit = INVALID_TILE;
		this->buried_distance = 0;
		this->buried_goal = false;
		this->buried_depot = DepotID::Invalid();
	}
};

typedef NodeList<CYapfRoadNode> CRoadNodeList;

#endif /* YAPF_NODE_ROAD_HPP */
