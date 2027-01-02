/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file station_cmd.cpp Handling of station tiles. */

#include "stdafx.h"
#include "tracerestrict.h"
#include <functional>
#include <set>
#include "external_city.h"
#include "blueprint.h"
#include "core/flatset_type.hpp"
#include "aircraft.h"
#include "core/checksum_func.hpp"
#include "bridge_map.h"
#include "viewport_func.h"
#include "viewport_kdtree.h"
#include "command_func.h"
#include "town.h"
#include "news_func.h"
#include "train.h"
#include "train_cmd.h"
#include "ship.h"
#include "roadveh.h"
#include "industry.h"
#include "newgrf_cargo.h"
#include "newgrf_debug.h"
#include "newgrf_station.h"
#include "newgrf_canal.h" /* For the buoy */
#include "pathfinder/yapf/yapf_cache.h"
#include "road_internal.h" /* For drawing catenary/checking road removal */
#include "autoslope.h"
#include "water.h"
#include "tilehighlight_func.h"
#include "strings_func.h"
#include "clear_func.h"
#include "date_func.h"
#include "vehicle_func.h"
#include "string_func.h"
#include "animated_tile_func.h"
#include "elrail_func.h"
#include "station_base.h"
#include "station_cmd.h"
#include "passenger_journey.h"
#include "rail_platform_geometry.h"
#include "airport_cmd.h"
#include "air_map.h"
#include "pbs_air.h"
extern CommandCost RemoveAirport(TileIndex tile, DoCommandFlags flags);
#include "depot_base.h"
#include "station_container.h"
#include "station_func.h"
#include "station_kdtree.h"
#include "roadstop_base.h"
#include "newgrf_railtype.h"
#include "newgrf_roadtype.h"
#include "waypoint_base.h"
#include "buried_rail_depot.h"
#include "waypoint_cmd.h"
#include "waypoint_func.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "underground_reservation.h"
#include "tunnelbridge.h"
#include "tunnelbridge_cmd.h"
#include "object_base.h"
#include "pbs.h"
#include "debug.h"
#include "core/random_func.hpp"
#include "core/container_func.hpp"
#include "company_base.h"
#include "table/airporttile_ids.h"
#include "newgrf_airporttiles.h"
#include "order_backup.h"
#include "newgrf_house.h"
#include "company_gui.h"
#include "linkgraph/linkgraph_base.h"
#include "linkgraph/refresh.h"
#include "zoning.h"
#include "tunnelbridge_map.h"
#include "cheat_type.h"
#include "newgrf_roadstop.h"
#include "core/math_func.hpp"
#include "landscape_cmd.h"
#include "rail_cmd.h"
#include "tile_cmd.h"
#include "road_layout_func.h"

#include "widgets/station_widget.h"
#include "widgets/misc_widget.h"

#include "table/strings.h"

#include "3rdparty/cpp-btree/btree_set.h"
#include "3rdparty/robin_hood/robin_hood.h"

#include <bitset>

#include "safeguards.h"


bool _town_noise_no_update = false;

/**
 * Look for a station owned by the given company around the given tile area.
 * @param ta the area to search over
 * @param closest_station the closest owned station found so far
 * @param company the company whose stations to look for
 * @param st to 'return' the found station
 * @return Succeeded command (if zero or one station found) or failed command (for two or more stations found).
 */
template <class T, class F>
CommandCost GetStationAround(TileArea ta, StationID closest_station, CompanyID company, T **st, F filter, TileIndex waypoint_bridge = INVALID_TILE)
{
	ta.Expand(1);

	/* check around to see if there are any stations there owned by the company */
	for (TileIndex tile_cur : ta) {
		if constexpr (std::is_same_v<T, Station>) {
			const int surface = GetTileZ(tile_cur);
			for (int level = surface - 1; level <= surface; ++level) {
				auto it = _buried_tracks.find({level, tile_cur});
				if (it != _buried_tracks.end() && it->second.facility != UINT16_MAX) {
					auto *below = Station::GetIfValid(StationID{it->second.facility});
					if (below != nullptr && below->owner == company && filter(below)) {
						if (closest_station != StationID::Invalid() && closest_station != below->index) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
						closest_station = below->index;
					}
				}
				auto road_it = _buried_roads.find({level, tile_cur});
				if (road_it == _buried_roads.end() || road_it->second.facility == UINT16_MAX) continue;
				auto *road_below = Station::GetIfValid(StationID{road_it->second.facility});
				if (road_below == nullptr || road_below->owner != company || !filter(road_below)) continue;
				if (closest_station != StationID::Invalid() && closest_station != road_below->index) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				closest_station = road_below->index;
			}
			Station *deck = GetBridgePlatform(tile_cur);
			if (deck != nullptr && deck->owner == company && filter(deck)) {
				if (closest_station != StationID::Invalid() && closest_station != deck->index) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				closest_station = deck->index;
			}
			Station *road_deck = GetBridgeRoadStop(tile_cur).st;
			if (road_deck != nullptr && road_deck->owner == company && filter(road_deck)) {
				if (closest_station != StationID::Invalid() && closest_station != road_deck->index) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				closest_station = road_deck->index;
			}
		}
		StationID t;
		if (waypoint_bridge != INVALID_TILE) {
			const auto *wp = GetBridgeWaypoint(tile_cur);
			if (wp == nullptr || wp->bridge_ramp != waypoint_bridge) continue;
			t = wp->index;
		} else {
			if (!IsTileType(tile_cur, TileType::Station)) continue;
			t = GetStationIndex(tile_cur);
		}
		if (!T::IsValidID(t) || T::Get(t)->owner != company || !filter(T::Get(t))) continue;
		if (closest_station != StationID::Invalid() && closest_station != t) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
		closest_station = t;
	}
	*st = (closest_station == StationID::Invalid()) ? nullptr : T::Get(closest_station);
	return CommandCost();
}

/**
 * Function to check whether the given tile matches some criterion.
 * @param tile the tile to check
 * @return true if it matches, false otherwise
 */
typedef bool (*CMSAMatcher)(TileIndex tile);

/**
 * Counts the numbers of tiles matching a specific type in the area around
 * @param tile the center tile of the 'count area'
 * @param cmp the comparator/matcher (@see CMSAMatcher)
 * @return the number of matching tiles around
 */
static int CountMapSquareAround(TileIndex tile, CMSAMatcher cmp)
{
	int num = 0;

	for (int dx = -3; dx <= 3; dx++) {
		for (int dy = -3; dy <= 3; dy++) {
			TileIndex t = TileAddWrap(tile, dx, dy);
			if (t != INVALID_TILE && cmp(t)) num++;
		}
	}

	return num;
}

/**
 * Check whether the tile is a mine.
 * @param tile the tile to investigate.
 * @return true if and only if the tile is a mine
 */
static bool CMSAMine(TileIndex tile)
{
	/* No industry */
	if (!IsTileType(tile, TileType::Industry)) return false;

	const Industry *ind = Industry::GetByTile(tile);

	/* No extractive industry */
	if (!GetIndustrySpec(ind->type)->life_type.Test(IndustryLifeType::Extractive)) return false;

	for (const auto &p : ind->Produced()) {
		/* The industry extracts something non-liquid, i.e. no oil or plastic, so it is a mine.
		 * Also the production of passengers and mail is ignored. */
		if (IsValidCargoType(p.cargo) &&
				!CargoSpec::Get(p.cargo)->classes.Any({CargoClass::Liquid, CargoClass::Passengers, CargoClass::Mail})) {
			return true;
		}
	}

	return false;
}

/**
 * Check whether the tile is water.
 * @param tile the tile to investigate.
 * @return true if and only if the tile is a water tile
 */
static bool CMSAWater(TileIndex tile)
{
	return IsTileType(tile, TileType::Water) && IsWater(tile);
}

/**
 * Check whether the tile is a tree.
 * @param tile the tile to investigate.
 * @return true if and only if the tile is a tree tile
 */
static bool CMSATree(TileIndex tile)
{
	return IsTileType(tile, TileType::Trees);
}

/** Station types a station could be named after. */
/** Information to handle station action 0 property 24 correctly */
struct StationNameInformation {
	std::bitset<(STR_SV_STNAME_FALLBACK - STR_SV_STNAME).base()> used_names; ///< Used default station suffixes.
	std::bitset<NUM_INDUSTRYTYPES> indtypes; ///< Bit set indicating when an industry type has been found.

	/**
	 * Is the given station name available, and not already used?
	 * @param str The station name to check.
	 * @return \c true iff the name has not been used and is available.
	 */
	bool IsAvailable(StringID str) const
	{
		assert(IsInsideMM(str, STR_SV_STNAME, STR_SV_STNAME_FALLBACK));
		return !this->used_names.test((str - STR_SV_STNAME).base());
	}

	/**
	 * Mark the given station name as used.
	 * @param str The station name to mark used.
	 */
	void SetUsed(StringID str)
	{
		assert(IsInsideMM(str, STR_SV_STNAME, STR_SV_STNAME_FALLBACK));
		this->used_names.set((str - STR_SV_STNAME).base());
	}
};

/**
 * Generate a station name for the given station at the given location.
 * This checks for local industries, the station type that is built and its surroundings to come up with an appropriate name.
 * @param st The station that is being built.
 * @param tile The tile the station is being built at.
 * @param name_class The type of station that is being built.
 * @param force_change Force name change.
 * @return The \c StringID with the name of the station.
 */
StringID GenerateStationName(Station *st, TileIndex tile, StationNaming name_class, bool force_change)
{
	const Town *t = st->town;

	StationNameInformation sni{};

	std::bitset<MAX_EXTRA_STATION_NAMES> extra_names;

	for (const Station *s : Station::Iterate()) {
		if ((force_change || s != st) && s->town == t) {
			if (s->indtype != IT_INVALID) {
				sni.indtypes[s->indtype] = true;
				StringID name = GetIndustrySpec(s->indtype)->station_name;
				if (name != STR_UNDEFINED) {
					/* Filter for other industrytypes with the same name */
					for (IndustryType it = 0; it < NUM_INDUSTRYTYPES; it++) {
						const IndustrySpec *indsp = GetIndustrySpec(it);
						if (indsp->enabled && indsp->station_name == name) sni.indtypes[it] = true;
					}
				}
				continue;
			}
			if (s->extra_name_index < MAX_EXTRA_STATION_NAMES) {
				extra_names.set(s->extra_name_index);
			}
			if (IsInsideMM(s->string_id, STR_SV_STNAME, STR_SV_STNAME_FALLBACK)) {
				auto str = s->string_id;
				if (str == STR_SV_STNAME_FOREST) str = STR_SV_STNAME_WOODS;
				sni.SetUsed(str);
			}
		}
	}

	st->extra_name_index = UINT16_MAX;

	for (TileIndex indtile : SpiralTileSequence(tile, 7)) {
		if (!IsTileType(indtile, TileType::Industry)) continue;

		/* If the station name is undefined it means that it doesn't name a station */
		IndustryType indtype = GetIndustryType(indtile);
		const IndustrySpec *indsp = GetIndustrySpec(indtype);
		if (indsp->station_name == STR_UNDEFINED) continue;

		/* In all cases if an industry that provides a name is found two of
		 * the standard names will be disabled. */
		sni.SetUsed(STR_SV_STNAME_OILFIELD);
		sni.SetUsed(STR_SV_STNAME_MINES);
		if (sni.indtypes[indtype]) continue;

		/* STR_NULL means it only disables oil rig/mines */
		if (indsp->station_name != STR_NULL) {
			st->indtype = indtype;
			return STR_SV_STNAME_FALLBACK;
		}
		break;
	}

	/* check default names
	 * Oil rigs/mines name could be marked not free by looking for a near by industry. */
	switch (name_class) {
		case StationNaming::Airport:
			if (sni.IsAvailable(STR_SV_STNAME_AIRPORT)) return STR_SV_STNAME_AIRPORT;
			break;
		case StationNaming::Oilrig:
			if (sni.IsAvailable(STR_SV_STNAME_OILFIELD)) return STR_SV_STNAME_OILFIELD;
			break;
		case StationNaming::Dock:
			if (sni.IsAvailable(STR_SV_STNAME_DOCKS)) return STR_SV_STNAME_DOCKS;
			break;
		case StationNaming::Heliport:
			if (sni.IsAvailable(STR_SV_STNAME_HELIPORT)) return STR_SV_STNAME_HELIPORT;
			break;
		default:
			break;
	};

	/* check mine? */
	if (sni.IsAvailable(STR_SV_STNAME_MINES)) {
		if (CountMapSquareAround(tile, CMSAMine) >= 2) {
			return STR_SV_STNAME_MINES;
		}
	}

	/* check close enough to town to get central as name? */
	const bool is_central = DistanceMax(tile, t->xy) < 8;
	if (sni.IsAvailable(STR_SV_STNAME) && (is_central ||
			DistanceSquare(tile, t->xy) <= std::max(t->cache.squared_town_zone_radius[to_underlying(HouseZone::TownInnerSuburb)], t->cache.squared_town_zone_radius[to_underlying(HouseZone::TownOuterSuburb)]))) {
		return STR_SV_STNAME;
	}

	bool use_extra_names = !_extra_station_names.empty();
	auto check_extra_names = [&]() -> bool {
		if (use_extra_names) {
			use_extra_names = false;
			const bool near_water = CountMapSquareAround(tile, CMSAWater) >= 5;
			std::vector<uint16_t> candidates;
			for (size_t i = 0; i < _extra_station_names.size(); i++) {
				const ExtraStationNameInfo &info = _extra_station_names[i];
				if (extra_names[i]) continue;
				if (!HasBit(info.flags, to_underlying(name_class))) continue;
				if (HasBit(info.flags, ESNIF_CENTRAL) && !is_central) continue;
				if (HasBit(info.flags, ESNIF_NOT_CENTRAL) && is_central) continue;
				if (HasBit(info.flags, ESNIF_NEAR_WATER) && !near_water) continue;
				if (HasBit(info.flags, ESNIF_NOT_NEAR_WATER) && near_water) continue;
				candidates.push_back(static_cast<uint16_t>(i));
			}

			if (!candidates.empty()) {
				SavedRandomSeeds saved_seeds;
				SaveRandomSeeds(&saved_seeds);
				st->extra_name_index = candidates[RandomRange((uint)candidates.size())];
				RestoreRandomSeeds(saved_seeds);
				return true;
			}
		}
		return false;
	};

	if (_extra_station_names_probability > 0) {
		SavedRandomSeeds saved_seeds;
		SaveRandomSeeds(&saved_seeds);
		bool extra_name = (RandomRange(0xFF) < _extra_station_names_probability) && check_extra_names();
		RestoreRandomSeeds(saved_seeds);
		if (extra_name) return STR_SV_STNAME_FALLBACK;
	}

	/* check close enough to town to get central as name? */
	if (is_central && sni.IsAvailable(STR_SV_STNAME_CENTRAL)) {
		return STR_SV_STNAME_CENTRAL;
	}

	/* Check lakeside */
	if (sni.IsAvailable(STR_SV_STNAME_LAKESIDE) &&
			DistanceFromEdge(tile) < 20 &&
			CountMapSquareAround(tile, CMSAWater) >= 5) {
		return STR_SV_STNAME_LAKESIDE;
	}

	/* Check woods */
	if (sni.IsAvailable(STR_SV_STNAME_WOODS) && (
				CountMapSquareAround(tile, CMSATree) >= 8 ||
				CountMapSquareAround(tile, IsTileForestIndustry) >= 2)
			) {
		return _settings_game.game_creation.landscape == LandscapeType::Tropic ? STR_SV_STNAME_FOREST : STR_SV_STNAME_WOODS;
	}

	/* check elevation compared to town */
	int z = GetTileZ(tile);
	int z2 = GetTileZ(t->xy);
	if (z < z2) {
		if (sni.IsAvailable(STR_SV_STNAME_VALLEY)) return STR_SV_STNAME_VALLEY;
	} else if (z > z2) {
		if (sni.IsAvailable(STR_SV_STNAME_HEIGHTS)) return STR_SV_STNAME_HEIGHTS;
	}

	/* check direction compared to town */
	if (TileX(tile) < TileX(t->xy)) {
		sni.SetUsed(STR_SV_STNAME_SOUTH);
		sni.SetUsed(STR_SV_STNAME_WEST);
	} else {
		sni.SetUsed(STR_SV_STNAME_NORTH);
		sni.SetUsed(STR_SV_STNAME_EAST);
	}
	if (TileY(tile) < TileY(t->xy)) {
		sni.SetUsed(STR_SV_STNAME_SOUTH);
		sni.SetUsed(STR_SV_STNAME_EAST);
	} else {
		sni.SetUsed(STR_SV_STNAME_NORTH);
		sni.SetUsed(STR_SV_STNAME_WEST);
	}

	/** Remaining station names that can be used when a more specific name has not been used. */
	static const StringID fallback_names[] = {
		STR_SV_STNAME_NORTH,
		STR_SV_STNAME_SOUTH,
		STR_SV_STNAME_EAST,
		STR_SV_STNAME_WEST,
		STR_SV_STNAME_TRANSFER,
		STR_SV_STNAME_HALT,
		STR_SV_STNAME_EXCHANGE,
		STR_SV_STNAME_ANNEXE,
		STR_SV_STNAME_SIDINGS,
		STR_SV_STNAME_BRANCH,
		STR_SV_STNAME_UPPER,
		STR_SV_STNAME_LOWER,
	};

	for (auto str : fallback_names) {
		if (sni.IsAvailable(str)) return str;
	}

	if (check_extra_names()) return STR_SV_STNAME_FALLBACK;

	return STR_SV_STNAME_FALLBACK;
}

/**
 * Find the closest deleted station of the current company
 * @param tile the tile to search from.
 * @return the closest station or nullptr if too far.
 */
static Station *GetClosestDeletedStation(TileIndex tile)
{
	uint threshold = 8;

	Station *best_station = nullptr;
	ForAllStationsRadius(tile, threshold, [&](Station *st) {
		if (!st->IsInUse() && st->owner == _current_company) {
			uint cur_dist = DistanceManhattan(tile, st->xy);

			if (cur_dist < threshold) {
				threshold = cur_dist;
				best_station = st;
			} else if (cur_dist == threshold && best_station != nullptr) {
				/* In case of a tie, lowest station ID wins */
				if (st->index < best_station->index) best_station = st;
			}
		}
	});

	return best_station;
}

TileArea Station::GetTileArea(StationType type) const
{
	switch (type) {
		case StationType::Rail: return this->train_station;
		case StationType::Airport: return this->airport;
		case StationType::Truck: return this->truck_station;
		case StationType::Bus: return this->bus_station;
		case StationType::Dock:
		case StationType::Oilrig: return this->docking_station;
		default: NOT_REACHED();
	}
}

/**
 * Update the cargo history.
 */
void Station::UpdateCargoHistory()
{
	uint storage_offset = 0;
	bool update_window = false;
	for (const CargoSpec *cs : CargoSpec::Iterate()) {
		uint amount = this->goods[cs->Index()].CargoTotalCount();
		if (!this->station_cargo_history_cargoes.Test(cs->Index())) {
			if (amount == 0) {
				/* No cargo present, and no history stored for this cargo, no work to do */
				continue;
			} else {
				if (this->station_cargo_history_cargoes.None()) update_window = true;
				this->station_cargo_history_cargoes.Set(cs->Index());
				this->station_cargo_history.emplace(this->station_cargo_history.begin() + storage_offset);
			}
		}
		this->station_cargo_history[storage_offset][this->station_cargo_history_offset] = RXCompressUint(amount);
		storage_offset++;
	}
	this->station_cargo_history_offset++;
	if (this->station_cargo_history_offset == MAX_STATION_CARGO_HISTORY_DAYS) this->station_cargo_history_offset = 0;
	if (update_window) InvalidateWindowData(WindowClass::StationView, this->index, -1);
}

static bool CheckStationCargoHistroyOverflow(const std::array<uint16_t, MAX_STATION_CARGO_HISTORY_DAYS> &history, const uint8_t history_offset)
{
	/* Sum of intra-day differences. This is a decent proxy
	 * for estimating how active the station is */
	uint32_t cumulative_diff = 0;

	uint8_t index_last = ((history_offset == 0) ? MAX_STATION_CARGO_HISTORY_DAYS : history_offset) - 1;
	uint32_t first = RXDecompressUint(history[history_offset]);
	uint32_t last = RXDecompressUint(history[index_last]);
	uint32_t prev = first;
	/* If amount of cargo decreased, don't warn. */
	if (last < first) return false;

	auto advance_index = [](uint8_t index) -> uint8_t {
		index++;
		return index == MAX_STATION_CARGO_HISTORY_DAYS ? 0 : index;
	};
	for (uint8_t i = advance_index(history_offset); i != history_offset; i = advance_index(i)) {
		uint32_t current = RXDecompressUint(history[i]);

		/* If amount of cargo was 0 at some point, don't warn. */
		if (current == 0) return false;
		cumulative_diff += Delta(current, prev);
		prev = current;
	}

	/* If there wasn't any change at all, don't warn.
	 * If sum of intra-day differences is more than 33% of total waiting amount,
	 * don't warn (regardless of change direction - the point of the warning is
	 * specifically to warn about stations with a lot of accumulated cargo
	 * relative to how active the station is). */
	return (cumulative_diff != 0 && cumulative_diff * 3 < last);
}

/**
 * Check whether cargo is overflowing
 */
void Station::CheckCargoOverflow() const
{
	/* Identify cargoes with relatively low activity and high waiting amount
	 * and warn the player about overflowing cargoes */
	uint storage_offset = 0;
	CargoTypes overflowing_cargoes{};
	for (CargoType c : this->station_cargo_history_cargoes) {
		if (CheckStationCargoHistroyOverflow(this->station_cargo_history[storage_offset], this->station_cargo_history_offset)) {
			overflowing_cargoes.Set(c);
		}
		storage_offset++;
	}

	if (overflowing_cargoes.Any()) {
		AddNewsItem(
				GetEncodedString(STR_STATION_CARGO_OVERFLOW, overflowing_cargoes, this->index),
				NewsType::CargoFlow,
				NewsStyle::Small,
				NewsFlag::InColour,
				this->index);
	}
}

/**
 * Update the virtual coords needed to draw the station sign.
 */
void Station::UpdateVirtCoord()
{
	if (this->IsExternalMarket()) return;
	if (IsHeadless()) return;
	Point pt = RemapCoords2(TileX(this->xy) * TILE_SIZE, TileY(this->xy) * TILE_SIZE);

	pt.y -= 32 * ZOOM_BASE;
	if (this->facilities.Test(StationFacility::Airport) && this->airport.type == AT_OILRIG) pt.y -= 16 * ZOOM_BASE;

	if (_viewport_sign_kdtree_valid && this->sign.kdtree_valid()) _viewport_sign_kdtree.Remove(ViewportSignKdtreeItem::MakeStation(this->index));

	auto params = MakeParameters(this->index, this->facilities);
	this->sign.UpdatePosition(ShouldShowBaseStationViewportLabel(this) ? ZoomLevel::SpriteMax : ZoomLevel::End, pt.x, pt.y, params, STR_VIEWPORT_STATION, STR_STATION_NAME);

	if (_viewport_sign_kdtree_valid) _viewport_sign_kdtree.Insert(ViewportSignKdtreeItem::MakeStation(this->index));

	SetWindowDirty(WindowClass::StationView, this->index);
}

/**
 * Move the station main coordinate somewhere else.
 * @param new_xy new tile location of the sign
 */
void Station::MoveSign(TileIndex new_xy)
{
	if (this->xy == new_xy) return;

	MarkAllViewportOverlayStationLinksDirty(this);

	_station_kdtree.Remove(this->index);

	this->BaseStation::MoveSign(new_xy);

	_station_kdtree.Insert(this->index);

	MarkAllViewportOverlayStationLinksDirty(this);
}

/** Update the virtual coords needed to draw the station sign for all stations. */
void UpdateAllStationVirtCoords()
{
	if (IsHeadless()) return;
	for (BaseStation *st : BaseStation::Iterate()) {
		st->UpdateVirtCoord();
	}
}

void BaseStation::FillCachedName() const
{
	auto tmp_params = MakeParameters(this->index);
	this->cached_name = GetStringWithArgs(Waypoint::IsExpected(this) ? STR_WAYPOINT_NAME : STR_STATION_NAME, tmp_params);
}

void ClearAllStationCachedNames()
{
	for (BaseStation *st : BaseStation::Iterate()) {
		st->cached_name.clear();
	}
}

/**
 * Get a mask of the cargo types that the station accepts.
 * @param st Station to query
 * @return the expected mask
 */
CargoTypes GetAcceptanceMask(const Station *st)
{
	CargoTypes mask{};

	for (CargoType i{}; i < NUM_CARGO; i++) {
		if (st->goods[i].status.Test(GoodsEntry::State::Acceptance)) mask.Set(i);
	}
	return mask;
}

/**
 * Get a mask of the cargo types that have cargo waiting at the station.
 * @param st Station to query
 * @return cargo types that have cargo waiting
 */
CargoTypes GetCargoWaitingMask(const Station *st)
{
	CargoTypes mask{};

	for (CargoType i{}; i < NUM_CARGO; i++) {
		if (st->goods[i].CargoTotalCount() == 0) mask.Set(i);
	}
	return mask;
}

/**
 * Add news item for when a station changes which cargoes it accepts.
 * @param st Station of cargo change.
 * @param cargoes Bit mask of cargo types to list.
 * @param reject True iff the station rejects the cargo types.
 */
static void ShowRejectOrAcceptNews(const Station *st, CargoTypes cargoes, bool reject)
{
	StringID msg = reject ? STR_NEWS_STATION_NO_LONGER_ACCEPTS_CARGO_LIST : STR_NEWS_STATION_NOW_ACCEPTS_CARGO_LIST;
	AddNewsItem(GetEncodedString(msg, st->index, cargoes), NewsType::Acceptance, NewsStyle::Small, NewsFlag::InColour, st->index);
}

/**
 * Get the cargo types being produced around the tile (in a rectangle).
 * @param north_tile Northern most tile of area
 * @param w X extent of the area
 * @param h Y extent of the area
 * @param rad Search radius in addition to the given area
 * @return Array of production per cargo type.
 */
CargoArray GetProductionAroundTiles(TileIndex north_tile, int w, int h, int rad, const BitmapTileArea *coverage)
{
	CargoArray produced{};

	btree::btree_set<IndustryID> industries;
	TileArea ta = TileArea(north_tile, w, h).Expand(rad);

	/* Loop over all tiles to get the produced cargo of
	 * everything except industries */
	for (TileIndex tile : ta) {
		if (coverage != nullptr && !coverage->HasTile(tile)) continue;
		if (IsTileType(tile, TileType::Industry)) industries.insert(GetIndustryIndex(tile));
		AddProducedCargo(tile, produced);
	}

	/* Loop over the seen industries. They produce cargo for
	 * anything that is within 'rad' of any one of their tiles.
	 */
	for (IndustryID industry : industries) {
		const Industry *i = Industry::Get(industry);
		/* Skip industry with neutral station */
		if (i->neutral_station != nullptr && !_settings_game.station.serve_neutral_industries) continue;

		for (const auto &p : i->Produced()) {
			if (p.cargo != INVALID_CARGO) produced[p.cargo]++;
		}
	}

	return produced;
}

/**
 * Get the acceptance of cargoes around the tile in 1/8.
 * @param center_tile Center of the search area
 * @param w X extent of area
 * @param h Y extent of area
 * @param rad Search radius in addition to given area
 * @return Cargo array of accepted cargo types and bitmask of cargo accepted by houses and headquarters.
 */
std::pair<CargoArray, CargoTypes> GetAcceptanceAroundTiles(TileIndex center_tile, int w, int h, int rad, const BitmapTileArea *coverage)
{
	CargoArray acceptance{};
	CargoTypes always_accepted{};

	TileArea ta = TileArea(center_tile, w, h).Expand(rad);

	for (TileIndex tile : ta) {
		if (coverage != nullptr && !coverage->HasTile(tile)) continue;
		/* Ignore industry if it has a neutral station. */
		if (!_settings_game.station.serve_neutral_industries && IsTileType(tile, TileType::Industry) && Industry::GetByTile(tile)->neutral_station != nullptr) continue;

		AddAcceptedCargo(tile, acceptance, always_accepted);
	}

	return {acceptance, always_accepted};
}

/**
 * Get the acceptance of cargoes around the station in.
 * @param st Station to get acceptance of.
 * @return Cargo array of accepted cargo types and bitmask of cargo accepted by houses and headquarters.
 */
static std::pair<CargoArray, CargoTypes> GetAcceptanceAroundStation(const Station *st)
{
	CargoArray acceptance{};
	CargoTypes always_accepted{};

	BitmapTileIterator it(st->catchment_tiles);
	for (TileIndex tile = it; tile != INVALID_TILE; tile = ++it) {
		AddAcceptedCargo(tile, acceptance, always_accepted);
	}

	return {acceptance, always_accepted};
}

/**
 * Update the acceptance for a station.
 * @param st Station to update
 * @param show_msg controls whether to display a message that acceptance was changed.
 */
void UpdateStationAcceptance(Station *st, bool show_msg)
{
	if (st->IsExternalMarket()) { UpdateExternalMarketAcceptance(st); return; }
	/* old accepted goods types */
	CargoTypes old_acc = GetAcceptanceMask(st);

	/* And retrieve the acceptance. */
	CargoArray acceptance{};
	if (!st->rect.IsEmpty()) {
		std::tie(acceptance, st->always_accepted) = GetAcceptanceAroundStation(st);
	}

	/* Adjust in case our station only accepts fewer kinds of goods */
	for (CargoType cargo : EnumRange(NUM_CARGO)) {
		uint amt = acceptance[cargo];

		/* Make sure the station can accept the goods type. */
		bool is_passengers = IsCargoInClass(cargo, CargoClass::Passengers);
		if ((!is_passengers && !st->facilities.Any({StationFacility::Train, StationFacility::TruckStop, StationFacility::Airport, StationFacility::Dock})) ||
				(is_passengers && !st->facilities.Any({StationFacility::Train, StationFacility::BusStop, StationFacility::Airport, StationFacility::Dock}))) {
			amt = 0;
		}

		GoodsEntry &ge = st->goods[cargo];
		ge.status.Set(GoodsEntry::State::Acceptance, amt >= 8);
		if (LinkGraph::IsValidID(ge.link_graph)) {
			(*LinkGraph::Get(ge.link_graph))[ge.node].SetDemand(amt / 8);
		}
	}

	/* Only show a message in case the acceptance was actually changed. */
	CargoTypes new_acc = GetAcceptanceMask(st);
	if (old_acc == new_acc) return;

	/* show a message to report that the acceptance was changed? */
	if (show_msg && st->owner == _local_company && st->IsInUse()) {
		/* Combine old and new masks to get changes */
		CargoTypes accepts = new_acc & CargoTypes{old_acc}.Flip();
		CargoTypes rejects = CargoTypes{new_acc}.Flip() & old_acc;

		/* Show news message if there are any changes */
		if (accepts.Any()) ShowRejectOrAcceptNews(st, accepts, false);
		if (rejects.Any()) ShowRejectOrAcceptNews(st, rejects, true);
	}

	/* redraw the station view since acceptance changed */
	SetWindowWidgetDirty(WindowClass::StationView, st->index, WID_SV_ACCEPT_RATING_LIST);
}

static void UpdateStationSignCoord(BaseStation *st)
{
	const StationRect *r = &st->rect;

	if (r->IsEmpty()) return; // no tiles belong to this station

	/* clamp sign coord to be inside the station rect */
	TileIndex new_xy = TileXY(ClampU(TileX(st->xy), r->left, r->right), ClampU(TileY(st->xy), r->top, r->bottom));
	st->MoveSign(new_xy);

	if (!Station::IsExpected(st)) return;
	Station *full_station = Station::From(st);
	for (const GoodsEntry &ge : full_station->goods) {
		LinkGraphID lg = ge.link_graph;
		if (!LinkGraph::IsValidID(lg)) continue;
		(*LinkGraph::Get(lg))[ge.node].UpdateLocation(st->xy);
	}
}

/**
 * Common part of building various station parts and possibly attaching them to an existing one.
 * @param[in,out] st Station to attach to
 * @param flags Command flags
 * @param reuse Whether to try to reuse a deleted station (gray sign) if possible
 * @param area Area occupied by the new part
 * @param name_class Station naming class to use to generate the new station's name
 * @return Command error that occurred, if any
 */
CommandCost BuildStationPart(Station **st, DoCommandFlags flags, bool reuse, TileArea area, StationNaming name_class)
{
	/* Find a deleted station close to us */
	if (*st == nullptr && reuse) *st = GetClosestDeletedStation(area.tile);

	if (*st != nullptr) {
		if ((*st)->owner != _current_company) {
			return CommandCost(CMD_ERROR);
		}

		CommandCost ret = (*st)->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_TEST);
		if (ret.Failed()) return ret;
	} else {
		/* allocate and initialize new station */
		if (!Station::CanAllocateItem()) return CommandCost(STR_ERROR_TOO_MANY_STATIONS_LOADING);

		if (flags.Test(DoCommandFlag::Execute)) {
			*st = Station::Create(area.tile);
			_station_kdtree.Insert((*st)->index);

			(*st)->town = ClosestTownFromTile(area.tile, UINT_MAX);
			(*st)->string_id = GenerateStationName(*st, area.tile, name_class);

			if (Company::IsValidID(_current_company)) {
				if (_local_company == _current_company && !(*st)->town->have_ratings.Test(_current_company)) {
					ZoningTownAuthorityRatingChange();
				}
				(*st)->town->have_ratings.Set(_current_company);
				if (_cheats.town_rating.value) {
					(*st)->town->ratings[_current_company] = RATING_MAXIMUM;
				}
			}
		}
	}
	return CommandCost();
}

/**
 * This is called right after a station was deleted.
 * It checks if the whole station is free of substations, and if so, the station will be
 * deleted after a little while.
 * @param st Station
 */
static void DeleteStationIfEmpty(BaseStation *st)
{
	if (!st->IsInUse()) {
		st->delete_ctr = 0;
		InvalidateWindowData(WindowClass::StationList, st->owner, 0);
	}
	/* station remains but it probably lost some parts - station sign should stay in the station boundaries */
	UpdateStationSignCoord(st);
}

/**
 * After adding/removing tiles to station, update some station-related stuff.
 * @param adding True if adding tiles, false if removing them.
 * @param type StationType being modified.
 */
void Station::AfterStationTileSetChange(bool adding, StationType type)
{
	this->UpdateVirtCoord();
	DirtyCompanyInfrastructureWindows(this->owner);
	if (adding) InvalidateWindowData(WindowClass::StationList, this->owner, 0);

	switch (type) {
		case StationType::Rail:
			SetWindowWidgetDirty(WindowClass::StationView, this->index, WID_SV_TRAINS);
			break;
		case StationType::Airport:
			break;
		case StationType::Truck:
		case StationType::Bus:
			SetWindowWidgetDirty(WindowClass::StationView, this->index, WID_SV_ROADVEHS);
			break;
		case StationType::Dock:
			SetWindowWidgetDirty(WindowClass::StationView, this->index, WID_SV_SHIPS);
			break;
		default: NOT_REACHED();
	}

	if (adding) {
		this->RecomputeCatchment();
		UpdateStationAcceptance(this, false);
		InvalidateWindowData(WindowClass::JoinStation, 0, 0);
	} else {
		DeleteStationIfEmpty(this);
		this->RecomputeCatchment();
	}

}

CommandCost ClearTile_Station(TileIndex tile, DoCommandFlags flags);

/**
 * Checks if the given tile is buildable, flat and has a certain height.
 * @param tile TileIndex to check.
 * @param invalid_dirs Prohibited directions for slopes (set of #DiagDirection).
 * @param allowed_z Height allowed for the tile. If allowed_z is negative, it will be set to the height of this tile.
 * @param allow_steep Whether steep slopes are allowed.
 * @param check_bridge Check for the existence of a bridge.
 * @return The cost in case of success, or an error code if it failed.
 */
CommandCost CheckBuildableTile(TileIndex tile, DiagDirections invalid_dirs, int &allowed_z, bool allow_steep, bool check_bridge)
{
	if (check_bridge && IsBridgeAbove(tile)) {
		return CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);
	}

	CommandCost ret = EnsureNoVehicleOnGround(tile);
	if (ret.Failed()) return ret;

	auto [tileh, z] = GetTileSlopeZ(tile);

	/* Prohibit building if
	 *   1) The tile is "steep" (i.e. stretches two height levels).
	 *   2) The tile is non-flat and the build_on_slopes switch is disabled.
	 */
	if ((!allow_steep && IsSteepSlope(tileh)) ||
			((!_settings_game.construction.build_on_slopes) && tileh != SLOPE_FLAT)) {
		return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
	}

	CommandCost cost(ExpensesType::Construction);
	int flat_z = z + GetSlopeMaxZ(tileh);
	if (tileh != SLOPE_FLAT) {
		/* Forbid building if the tile faces a slope in a invalid direction. */
		for (DiagDirection dir : EnumRange(DiagDirection::End)) {
			if (invalid_dirs.Test(dir) && !CanBuildDepotByTileh(dir, tileh)) {
				return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
			}
		}
		cost.AddCost(_price[Price::BuildFoundation]);
	}

	/* The level of this tile must be equal to allowed_z. */
	if (allowed_z < 0) {
		/* First tile. */
		allowed_z = flat_z;
	} else if (allowed_z != flat_z) {
		return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
	}

	return cost;
}

/**
 * Get station-type-specific string for a bridge that is too low.
 * @param type Station type.
 * @return bridge too low string.
 */
static StringID GetBridgeTooLowMessageForStationType(StationType type)
{
	static constexpr EnumIndexArray<StringID, StationType, StationType::End> too_low_msgs{
		STR_ERROR_BRIDGE_TOO_LOW_FOR_STATION, // Rail
		INVALID_STRING_ID, // Airport
		STR_ERROR_BRIDGE_TOO_LOW_FOR_ROADSTOP, // Truck
		STR_ERROR_BRIDGE_TOO_LOW_FOR_ROADSTOP, // Bus
		INVALID_STRING_ID, // Oilrig
		STR_ERROR_BRIDGE_TOO_LOW_FOR_DOCK, // Dock
		STR_ERROR_BRIDGE_TOO_LOW_FOR_BUOY, // Buoy
		STR_ERROR_BRIDGE_TOO_LOW_FOR_RAIL_WAYPOINT, // RailWaypoint
		STR_ERROR_BRIDGE_TOO_LOW_FOR_ROAD_WAYPOINT, // RoadWaypoint
	};
	return too_low_msgs[type];
};

int GetBridgeTooLowHeightDifference(TileIndex tile, int height_clearance, int bridge_height)
{
	const int tile_z = GetTileMaxZ(tile);
	if (tile_z + height_clearance > bridge_height) {
		return (tile_z + height_clearance - bridge_height) * TILE_HEIGHT_STEP;
	}
	return 0;
}

static CommandCost CheckDiagonalPlatformBridge(TileIndex tile, TrackBits tracks, TrackBits platforms, const BridgeAboveInfo &bridge)
{
	const auto [slope, base] = GetTileSlopeZ(tile);
	const auto pillars = GetBridgeTilePillarFlags(tile, bridge);
	for (Track track : SetTrackBitIterator(platforms)) {
		const int too_low = GetCornerRailHeight(slope, base, tracks, track) + 2 - bridge.height;
		if (too_low > 0) return CommandCostWithParam(STR_ERROR_BRIDGE_TOO_LOW_FOR_STATION, too_low * TILE_HEIGHT_STEP);
		const Trackdir td = TrackToTrackdir(track);
		const uint exits = (1U << to_underlying(TrackdirToExitdir(td))) |
				(1U << to_underlying(TrackdirToExitdir(ReverseTrackdir(td))));
		/* Like the ordinary low platforms, corner supports can share the tile.
		 * Supports in the middle of the running track's entrances obstruct it. */
		if ((pillars & (exits << 4)) != 0) return CommandCost(STR_ERROR_BRIDGE_PILLARS_OBSTRUCT_STATION);
	}
	return CommandCost();
}

/** Check the current bridge against the proposed corner rail and platform layout. */
CommandCost CheckDiagonalPlatformBridgeAbove(TileIndex tile, TrackBits tracks, TrackBits platforms)
{
	if (!IsBridgeAbove(tile)) return CommandCost();
	return CheckDiagonalPlatformBridge(tile, tracks, platforms, GetBridgeAboveInfo(tile));
}

CommandCost IsRailStationBridgeAboveOk(TileIndex tile, const StationSpec *statspec, StationType station_type, uint8_t layout, BridgeAboveInfo bridge_above)
{
	if (IsDiagonalRailStationTile(tile)) return CheckDiagonalPlatformBridge(tile, GetRailStationTrackBits(tile), GetRailStationPlatformBits(tile), bridge_above);
	if (statspec != nullptr && statspec->internal_flags.Test(StationSpecIntlFlag::BridgeHeightsSet)) {
		int height_above = statspec->GetBridgeAboveFlags(layout).height;
		if (height_above == 0) return CommandCost(INVALID_STRING_ID);
		const int too_low = GetBridgeTooLowHeightDifference(tile, height_above, bridge_above.height);
		if (too_low > 0) return CommandCostWithParam(GetBridgeTooLowMessageForStationType(station_type), too_low);
	} else if (!statspec) {
		/* Default stations/waypoints */
		/* An uncovered platform has no building above the running track. */
		const int clearance = station_type == StationType::Rail && layout < 2 ? 1 : (layout < 4 ? 2 : 5);
		const int too_low = GetBridgeTooLowHeightDifference(tile, clearance, bridge_above.height);
		if (too_low > 0) return CommandCostWithParam(GetBridgeTooLowMessageForStationType(station_type), too_low);
	} else {
		if (!_settings_game.construction.allow_stations_under_bridges) return CommandCost(INVALID_STRING_ID);
	}

	BridgePiecePillarFlags disallowed_pillar_flags;
	if (statspec != nullptr && statspec->internal_flags.Test(StationSpecIntlFlag::BridgeDisallowedPillarsSet)) {
		/* Pillar flags set by NewGRF */
		disallowed_pillar_flags = (BridgePiecePillarFlags) statspec->GetBridgeAboveFlags(layout).disallowed_pillars;
	} else if (!statspec) {
		/* Default stations/waypoints */
		if (layout < 8) {
			static const uint8_t st_flags[8] = { 0x50, 0xA0, 0x50, 0xA0, 0x50 | 0x26, 0xA0 | 0x1C, 0x50 | 0x89, 0xA0 | 0x43 };
			disallowed_pillar_flags = (BridgePiecePillarFlags) st_flags[layout];
		} else {
			disallowed_pillar_flags = (BridgePiecePillarFlags) 0;
		}
	} else if (GetStationTileFlags(layout, statspec).Test(StationSpec::TileFlag::Blocked)) {
		/* Non-track station tiles */
		disallowed_pillar_flags = (BridgePiecePillarFlags) 0;
	} else {
		/* Tracked station tiles */
		const Axis axis = HasBit(layout, 0) ? Axis::Y : Axis::X;
		disallowed_pillar_flags = (BridgePiecePillarFlags) (axis == Axis::X ? 0x50 : 0xA0);
	}

	if ((GetBridgeTilePillarFlags(tile, bridge_above) & disallowed_pillar_flags) == 0) {
		return CommandCost();
	} else {
		return CommandCost(STR_ERROR_BRIDGE_PILLARS_OBSTRUCT_STATION);
	}
}

CommandCost IsRailStationBridgeAboveOk(TileIndex tile, const StationSpec *statspec, StationType station_type, uint8_t layout)
{
	if (!IsBridgeAbove(tile)) return CommandCost();

	return IsRailStationBridgeAboveOk(tile, statspec, station_type, layout, GetBridgeAboveInfo(tile));
}

CommandCost IsRoadStopBridgeAboveOK(TileIndex tile, const RoadStopSpec *spec, StationType station_type, bool drive_through, DiagDirection entrance, BridgeAboveInfo bridge_above)
{
	if (spec != nullptr && spec->internal_flags.Test(RoadStopSpecIntlFlag::BridgeHeightsSet)) {
		int height = spec->bridge_height[drive_through ? (GFX_TRUCK_BUS_DRIVETHROUGH_OFFSET + to_underlying(DiagDirToAxis(entrance))) : to_underlying(entrance)];
		if (height == 0) return CommandCost(INVALID_STRING_ID);
		const int too_low = GetBridgeTooLowHeightDifference(tile, height, bridge_above.height);
		if (too_low > 0) return CommandCostWithParam(GetBridgeTooLowMessageForStationType(station_type), too_low);
	} else {
		const int too_low = GetBridgeTooLowHeightDifference(tile, drive_through ? 1 : 2, bridge_above.height);
		if (too_low > 0) return CommandCostWithParam(GetBridgeTooLowMessageForStationType(station_type), too_low);
	}

	BridgePiecePillarFlags disallowed_pillar_flags = (BridgePiecePillarFlags) 0;
	if (spec != nullptr && spec->internal_flags.Test(RoadStopSpecIntlFlag::BridgeDisallowedPillarsSet)) {
		disallowed_pillar_flags = (BridgePiecePillarFlags) spec->bridge_disallowed_pillars[drive_through ? (GFX_TRUCK_BUS_DRIVETHROUGH_OFFSET + to_underlying(DiagDirToAxis(entrance))) : to_underlying(entrance)];
	} else if (drive_through) {
		disallowed_pillar_flags = (BridgePiecePillarFlags) (DiagDirToAxis(entrance) == Axis::X ? 0x50 : 0xA0);
	} else {
		SetBit(disallowed_pillar_flags, 4 + to_underlying(entrance));
	}
	if ((GetBridgeTilePillarFlags(tile, bridge_above) & disallowed_pillar_flags) == 0) {
		return CommandCost();
	} else {
		return CommandCost(STR_ERROR_BRIDGE_PILLARS_OBSTRUCT_STATION);
	}
}

CommandCost IsDockBridgeAboveOK(TileIndex tile, BridgeAboveInfo bridge_above)
{
	const int tile_min_z = GetTileZ(tile); // Height of lower/water level
	const int height_clearance = 3;
	if (tile_min_z + height_clearance > bridge_above.height) {
		return CommandCostWithParam(GetBridgeTooLowMessageForStationType(StationType::Dock), (tile_min_z + height_clearance - bridge_above.height) * TILE_HEIGHT_STEP);
	}

	return CommandCost();
}

/**
 * Checks if a rail station can be built at the given area.
 * @param tile_area Area to check.
 * @param flags Operation to perform.
 * @param axis Rail station axis.
 * @param station StationID to be queried and returned if available.
 * @param rt The rail type to check for (overbuilding rail stations over rail).
 * @param affected_vehicles List of trains with PBS reservations on the tiles
 * @param spec_class Station class.
 * @param spec_index Index into the station class.
 * @param plat_len Platform length.
 * @param numtracks Number of platforms.
 * @return The cost in case of success, or an error code if it failed.
 */
static CommandCost CheckFlatLandRailStation(TileArea tile_area, DoCommandFlags flags, Axis axis, StationID *station, RailType rt, std::vector<Train *> &affected_vehicles, StationClassID spec_class, uint16_t spec_index, uint8_t plat_len, uint8_t numtracks)
{
	CommandCost cost(ExpensesType::Construction);
	int allowed_z = -1;
	DiagDirections invalid_dirs = AxisToDiagDirs(axis);

	const StationSpec *statspec = StationClass::Get(spec_class)->GetSpec(spec_index);
	bool slope_cb = statspec != nullptr && statspec->callback_mask.Test(StationCallbackMask::SlopeCheck);

	for (TileIndex tile_cur : tile_area) {
		CommandCost ret = CheckBuildableTile(tile_cur, invalid_dirs, allowed_z, false, false);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());

		if (slope_cb) {
			/* Do slope check if requested. */
			ret = PerformStationTileSlopeCheck(tile_area.tile, tile_cur, rt, statspec, axis, plat_len, numtracks);
			if (ret.Failed()) return ret;
		}

		/* if station is set, then we have special handling to allow building on top of already existing stations.
		 * so station points to StationID::Invalid() if we can build on any station.
		 * Or it points to a station if we're only allowed to build on exactly that station. */
		if (station != nullptr && IsTileType(tile_cur, TileType::Station)) {
			if (IsDiagonalRailStationTile(tile_cur)) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
			if (!IsRailStation(tile_cur)) {
				return ClearTile_Station(tile_cur, DoCommandFlag::Auto); // get error message
			} else {
				StationID st = GetStationIndex(tile_cur);
				if (*station == StationID::Invalid()) {
					*station = st;
				} else if (*station != st) {
					return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				}
				if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && HasStationReservation(tile_cur)) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(tile_cur, GetRailStationTrack(tile_cur));
					if (ret.Failed()) return ret;
				}
			}
		} else {
			/* If we are building a station with a valid railtype, we may be able to overbuild an existing rail tile. */
			if (rt != INVALID_RAILTYPE && IsPlainRailTile(tile_cur)) {
				/* Don't overbuild signals. */
				if (HasSignals(tile_cur)) return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);

				/* The current rail type must have power on the to-be-built type (e.g. convert normal rail to electrified rail). */
				if (HasPowerOnRail(GetRailType(tile_cur), rt)) {
					/* The existing track must align with the desired station axis. */
					Track track = AxisToTrack(axis);
					if (GetTrackBits(tile_cur) == TrackToTrackBits(track)) {
						/* Check for trains having a reservation for this tile. */
						if (HasBit(GetRailReservationTrackBits(tile_cur), track)) {
							Train *v = GetTrainForReservation(tile_cur, track);
							if (v != nullptr) {
								CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
								if (ret.Failed()) return ret;
								affected_vehicles.push_back(v);
							}
						}
						CommandCost ret = Command<Commands::RemoveRail>::Do(flags, tile_cur, track);
						if (ret.Failed()) return ret;
						cost.AddCost(ret.GetCost());
						/* With DoCommandFlags{flags}.Reset(DoCommandFlag::Execute) CmdLandscapeClear would fail since the rail still exists */
						continue;
					}
				}
			}
			ret = Command<Commands::LandscapeClear>::Do(flags, tile_cur);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());
		}
	}

	return cost;
}

/**
 * Checks if a road stop can be built at the given tile.
 * @param tile_area Area to check.
 * @param spec Road stop spec.
 * @param flags Operation to perform.
 * @param invalid_dirs Prohibited directions (set of DiagDirections).
 * @param is_drive_through True if trying to build a drive-through station.
 * @param station_type Station type (bus, truck or road waypoint).
 * @param axis Axis of a drive-through road stop.
 * @param station StationID to be queried and returned if available.
 * @param rt Road type to build.
 * @param require_road Is existing road required.
 * @return The cost in case of success, or an error code if it failed.
 */
CommandCost CheckFlatLandRoadStop(TileArea tile_area, const RoadStopSpec *spec, DoCommandFlags flags, DiagDirections invalid_dirs, bool is_drive_through, StationType station_type, Axis axis, StationID *station, RoadType rt, bool require_road)
{
	CommandCost cost(ExpensesType::Construction);
	int allowed_z = -1;

	for (TileIndex cur_tile : tile_area) {
		CommandCost ret = CheckBuildableTile(cur_tile, invalid_dirs, allowed_z, !is_drive_through, false);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());

		if (IsBridgeAbove(cur_tile)) {
			CommandCost bridge_ret = IsRoadStopBridgeAboveOK(cur_tile, spec, station_type, is_drive_through, invalid_dirs.FindFirstBit(), GetBridgeAboveInfo(cur_tile));
			if (bridge_ret.Failed()) return bridge_ret;
		}

		/* If station is set, then we have special handling to allow building on top of already existing stations.
		 * Station points to StationID::Invalid() if we can build on any station.
		 * Or it points to a station if we're only allowed to build on exactly that station. */
		if (station != nullptr && IsTileType(cur_tile, TileType::Station)) {
			if (!IsAnyRoadStop(cur_tile)) {
				return ClearTile_Station(cur_tile, DoCommandFlag::Auto); // Get error message.
			} else {
				if (station_type != GetStationType(cur_tile) ||
						is_drive_through != IsDriveThroughStopTile(cur_tile)) {
					return ClearTile_Station(cur_tile, DoCommandFlag::Auto); // Get error message.
				}
				/* Drive-through station in the wrong direction. */
				if (is_drive_through && IsDriveThroughStopTile(cur_tile) && GetDriveThroughStopAxis(cur_tile) != axis) {
					return CommandCost(STR_ERROR_DRIVE_THROUGH_DIRECTION);
				}
				StationID st = GetStationIndex(cur_tile);
				if (*station == StationID::Invalid()) {
					*station = st;
				} else if (*station != st) {
					return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				}
			}
		} else {
			bool build_over_road = is_drive_through && IsNormalRoadTile(cur_tile);
			/* Road bits in the wrong direction. */
			RoadBits rb = IsNormalRoadTile(cur_tile) ? GetAllRoadBits(cur_tile) : ROAD_NONE;
			if (build_over_road && (rb & (axis == Axis::X ? ROAD_Y : ROAD_X)).Any()) {
				/* Someone was pedantic and *NEEDED* three fracking different error messages. */
				switch (CountBits(rb)) {
					case 1:
						return CommandCost(STR_ERROR_DRIVE_THROUGH_DIRECTION);

					case 2:
						if (rb == ROAD_X || rb == ROAD_Y) return CommandCost(STR_ERROR_DRIVE_THROUGH_DIRECTION);
						return CommandCost(STR_ERROR_DRIVE_THROUGH_CORNER);

					default: // 3 or 4
						return CommandCost(STR_ERROR_DRIVE_THROUGH_JUNCTION);
				}
			}

			if (build_over_road) {
				/* There is a road, check if we can build road+tram stop over it. */
				RoadType road_rt = GetRoadType(cur_tile, RoadTramType::Road);
				if (road_rt != INVALID_ROADTYPE) {
					Owner road_owner = GetRoadOwner(cur_tile, RoadTramType::Road);
					if (road_owner == OWNER_TOWN) {
						if (!_settings_game.construction.road_stop_on_town_road) return CommandCost(STR_ERROR_DRIVE_THROUGH_ON_TOWN_ROAD);
					} else if (!_settings_game.construction.road_stop_on_competitor_road && road_owner != OWNER_NONE) {
						ret = CheckOwnership(road_owner);
						if (ret.Failed()) return ret;
					}
					uint num_pieces = CountBits(GetRoadBits(cur_tile, RoadTramType::Road));

					if (rt != INVALID_ROADTYPE && RoadTypeIsRoad(rt) && !HasPowerOnRoad(rt, road_rt)) return CommandCost(STR_ERROR_NO_SUITABLE_ROAD);

					cost.AddCost(RoadBuildCost(road_rt) * (2 - num_pieces));
				} else if (rt != INVALID_ROADTYPE && RoadTypeIsRoad(rt)) {
					cost.AddCost(RoadBuildCost(rt) * 2);
				}

				/* There is a tram, check if we can build road+tram stop over it. */
				RoadType tram_rt = GetRoadType(cur_tile, RoadTramType::Tram);
				if (tram_rt != INVALID_ROADTYPE) {
					Owner tram_owner = GetRoadOwner(cur_tile, RoadTramType::Tram);
					if (Company::IsValidID(tram_owner) &&
							(!_settings_game.construction.road_stop_on_competitor_road ||
							/* Disallow breaking end-of-line of someone else
							 * so trams can still reverse on this tile. */
							HasExactlyOneBit(GetRoadBits(cur_tile, RoadTramType::Tram)))) {
						ret = CheckOwnership(tram_owner);
						if (ret.Failed()) return ret;
					}
					uint num_pieces = CountBits(GetRoadBits(cur_tile, RoadTramType::Tram));

					if (rt != INVALID_ROADTYPE && RoadTypeIsTram(rt) && !HasPowerOnRoad(rt, tram_rt)) return CommandCost(STR_ERROR_NO_SUITABLE_ROAD);

					cost.AddCost(RoadBuildCost(tram_rt) * (2 - num_pieces));
				} else if (rt != INVALID_ROADTYPE && RoadTypeIsTram(rt)) {
					cost.AddCost(RoadBuildCost(rt) * 2);
				}
			} else if (require_road) {
				return CommandCost(STR_ERROR_THERE_IS_NO_ROAD);
			} else {
				ret = Command<Commands::LandscapeClear>::Do(flags, cur_tile);
				if (ret.Failed()) return ret;
				cost.AddCost(ret.GetCost());
				cost.AddCost(RoadBuildCost(rt) * 2);
			}
		}
	}

	return cost;
}

/**
 * Checks if an airport can be built at the given location and clear the area.
 * @param tile_iter Airport tile iterator.
 * @param flags Operation to perform.
 * @param station StationID of airport allowed in search area.
 * @return The cost in case of success, or an error code if it failed.
 */
static CommandCost CheckFlatLandAirport(const TileArea &tile_area, DoCommandFlags flags, StationID *station)
{
	CommandCost cost(ExpensesType::Construction);
	int allowed_z = -1;

	for (TileIndex tile_cur : tile_area) {
		CommandCost ret = CheckBuildableTile(tile_cur, {}, allowed_z, true, true);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());

		/* if station is set, then allow building on top of an already
		 * existing airport, either the one in *station if it is not
		 * StationID::Invalid(), or anyone otherwise and store which one
		 * in *station */
		if (station != nullptr && IsTileType(tile_cur, TileType::Station)) {
			if (!IsAirport(tile_cur)) {
				return ClearTile_Station(tile_cur, DoCommandFlag::Auto); // get error message
			} else {
				StationID st = GetStationIndex(tile_cur);
				if (*station == StationID::Invalid()) {
					*station = st;
				} else if (*station != st) {
					return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				}
			}
		} else {
			ret = Command<Commands::LandscapeClear>::Do(flags, tile_cur);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());
		}
	}

	return cost;
}

/**
 * Check whether we can expand the rail part of the given station.
 * @param st the station to expand
 * @param new_ta the current (and if all is fine new) tile area of the rail part of the station
 * @return Succeeded or failed command.
 */
CommandCost CanExpandRailStation(const BaseStation *st, TileArea &new_ta)
{
	TileArea cur_ta = st->train_station;

	/* determine new size of train station region.. */
	int x = std::min(TileX(cur_ta.tile), TileX(new_ta.tile));
	int y = std::min(TileY(cur_ta.tile), TileY(new_ta.tile));
	new_ta.w = (uint16_t)std::max(TileX(cur_ta.tile) + cur_ta.w, TileX(new_ta.tile) + new_ta.w) - x;
	new_ta.h = (uint16_t)std::max(TileY(cur_ta.tile) + cur_ta.h, TileY(new_ta.tile) + new_ta.h) - y;
	new_ta.tile = TileXY(x, y);

	/* make sure the final size is not too big. */
	if (new_ta.w > _settings_game.station.station_spread || new_ta.h > _settings_game.station.station_spread) {
		return CommandCost(STR_ERROR_STATION_TOO_SPREAD_OUT);
	}

	return CommandCost();
}

static inline uint8_t *CreateSingle(uint8_t *layout, int n)
{
	int i = n;
	do *layout++ = 0; while (--i);
	layout[((n - 1) >> 1) - n] = 2;
	return layout;
}

static inline uint8_t *CreateMulti(uint8_t *layout, int n, uint8_t b)
{
	int i = n;
	do *layout++ = b; while (--i);
	if (n > 4) {
		layout[0 - n] = 0;
		layout[n - 1 - n] = 0;
	}
	return layout;
}

/**
 * Create the station layout for the given number of tracks and platform length.
 * @param layout    The layout to write to.
 * @param numtracks The number of tracks to write.
 * @param plat_len  The length of the platforms.
 * @param statspec  The specification of the station to (possibly) get the layout from.
 */
void GetStationLayout(uint8_t *layout, uint numtracks, uint plat_len, const StationSpec *statspec)
{
	if (statspec != nullptr) {
		auto found = statspec->layouts.find(GetStationLayoutKey(numtracks, plat_len));
		if (found != std::end(statspec->layouts)) {
			/* Custom layout defined, copy to buffer. */
			std::copy(std::begin(found->second), std::end(found->second), layout);
			return;
		}
	}

	if (plat_len == 1) {
		CreateSingle(layout, numtracks);
	} else {
		if (numtracks & 1) layout = CreateSingle(layout, plat_len);
		int n = numtracks >> 1;

		while (--n >= 0) {
			layout = CreateMulti(layout, plat_len, 4);
			layout = CreateMulti(layout, plat_len, 6);
		}
	}
}

/**
 * Find a nearby station that joins this station.
 * @tparam T the class to find a station for
 * @tparam F the filter functor type
 * @param error_message the error message when building a station on top of others
 * @param existing_station an existing station we build over
 * @param station_to_join the station to join to
 * @param adjacent whether adjacent stations are allowed
 * @param ta the area of the newly build station
 * @param st 'return' pointer for the found station
 * @param error_message the error message when building a station on top of others
 * @param filter The filter to remove unwanted stations.
 * @return command cost with the error or 'okay'
 */
template <class T, class F>
CommandCost FindJoiningBaseStation(StationID existing_station, StationID station_to_join, bool adjacent, TileArea ta, T **st, StringID error_message, F filter, TileIndex waypoint_bridge = INVALID_TILE)
{
	assert(*st == nullptr);
	bool check_surrounding = true;

	if (existing_station != StationID::Invalid()) {
		if (adjacent && existing_station != station_to_join) {
			/* You can't build an adjacent station over the top of one that
			 * already exists. */
			return CommandCost(error_message);
		} else {
			/* Extend the current station, and don't check whether it will
			 * be near any other stations. */
			T *candidate = T::GetIfValid(existing_station);
			if (candidate != nullptr && filter(candidate)) *st = candidate;
			check_surrounding = (*st == nullptr);
		}
	} else {
		/* There's no station here. Don't check the tiles surrounding this
		 * one if the company wanted to build an adjacent station. */
		if (adjacent) check_surrounding = false;
	}

	if (check_surrounding) {
		/* Make sure there is no more than one other station around us that is owned by us. */
		CommandCost ret = GetStationAround(ta, existing_station, _current_company, st, filter, waypoint_bridge);
		if (ret.Failed()) return ret;
	}

	/* Distant join */
	if (*st == nullptr && station_to_join != StationID::Invalid()) *st = T::GetIfValid(station_to_join);

	return CommandCost();
}

/**
 * Find a nearby station that joins this station.
 * @param existing_station an existing station we build over
 * @param station_to_join the station to join to
 * @param adjacent whether adjacent stations are allowed
 * @param ta the area of the newly build station
 * @param st 'return' pointer for the found station
 * @param error_message the error message when building a station on top of others
 * @return command cost with the error or 'okay'
 */
CommandCost FindJoiningAirport(StationID existing_station, StationID station_to_join, bool adjacent, TileArea ta, Station **st)
{
	return FindJoiningBaseStation<Station>(existing_station, station_to_join, adjacent, ta, st, STR_ERROR_MUST_DEMOLISH_AIRPORT_FIRST, [](const Station *st) -> bool { return true; });
}

static bool IsDeckStationTileOf(TileIndex tile, StationID station)
{
	const Station *rail = GetBridgePlatform(tile);
	const Station *road = GetBridgeRoadStop(tile).st;
	return (rail != nullptr && rail->index == station) || (road != nullptr && road->index == station);
}

/** Explicit surface joins use a real platform/stop in the footprint or its one-tile rim.
 * Height does not imply distance. Check the station's indexed levels, not every level on the map. */
bool TouchesBuriedStation(const Station &station, TileArea area, std::span<const RailPlatformPosition> pieces)
{
	if (station.buried_levels.empty() && station.buried_road_levels.empty()) return false;
	auto touches = [&](TileArea near) {
		near.Expand(1);
		for (TileIndex tile : near) {
			for (int level : station.buried_levels) {
				const auto rail = _buried_tracks.find({level, tile});
				if (rail != _buried_tracks.end() && rail->second.facility == station.index.base()) return true;
			}
			for (int level : station.buried_road_levels) {
				const auto road = _buried_roads.find({level, tile});
				if (road != _buried_roads.end() && road->second.facility == station.index.base()) return true;
			}
		}
		return false;
	};
	if (pieces.empty()) return touches(area);
	return std::ranges::any_of(pieces, [&](const auto &piece) { return touches(TileArea(piece.tile, 1, 1)); });
}

/** Explicitly joining a touching rail platform or deck station does not require distant joining. */
static bool HasRailStationInArea(TileArea ta, StationID station)
{
	if (TouchesBuriedStation(*Station::Get(station), ta)) return true;
	ta.Expand(1);
	for (TileIndex tile : ta) {
		if ((IsRailStationTile(tile) && GetStationIndex(tile) == station) || IsDeckStationTileOf(tile, station)) return true;
	}
	return false;
}

static CommandCost FindJoiningStation(StationID existing_station, StationID station_to_join, bool adjacent, TileArea ta, Station **st, StringID error_message = STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST)
{
	return FindJoiningBaseStation<Station>(existing_station, station_to_join, adjacent, ta, st, error_message, [](const Station *st) -> bool { return true; });
}

/**
 * Find a nearby waypoint that joins this waypoint.
 * @param existing_waypoint an existing waypoint we build over
 * @param waypoint_to_join the waypoint to join to
 * @param adjacent whether adjacent waypoints are allowed
 * @param ta the area of the newly build waypoint
 * @param wp 'return' pointer for the found waypoint
 * @return command cost with the error or 'okay'
 */
CommandCost FindJoiningWaypoint(StationID existing_waypoint, StationID waypoint_to_join, bool adjacent, TileArea ta, Waypoint **wp, bool is_road)
{
	return FindJoiningBaseStation<Waypoint>(existing_waypoint, waypoint_to_join, adjacent, ta, wp,
			is_road ? STR_ERROR_MUST_REMOVE_ROADWAYPOINT_FIRST : STR_ERROR_MUST_REMOVE_RAILWAYPOINT_FIRST,
			[is_road](Waypoint *wp) -> bool { return HasBit(wp->waypoint_flags, WPF_ROAD) == is_road; });
}

/**
 * Clear any rail station platform reservation ahead of and behind train.
 * @param v vehicle which may hold reservations
 */
void FreeTrainStationPlatformReservation(const Train *v)
{
	Train *moving_front = v->GetMovingFront();
	Train *moving_back = v->GetMovingBack();
	auto on_surface_platform = [](const Train *part) {
		return IsRailStationTile(part->tile) && !part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && !IsTrainOnBuriedRail(part);
	};
	if (on_surface_platform(moving_front)) SetRailStationPlatformReservation(moving_front->tile, moving_front->GetVehicleTrackdir(), false);
	if (on_surface_platform(moving_back)) SetRailStationPlatformReservation(moving_back->tile, ReverseTrackdir(moving_back->GetVehicleTrackdir()), false);
}

/**
 * Clear platform reservation during station building/removing.
 * @param v vehicle which holds reservation
 */
static void FreeTrainReservation(Train *v)
{
	FreeTrainTrackReservation(v);
	FreeTrainStationPlatformReservation(v);
}

/**
 * Restore platform reservation during station building/removing.
 * @param v vehicle which held reservation
 */
static void RestoreTrainReservation(Train *v)
{
	Train *moving_front = v->GetMovingFront();
	Train *moving_back = v->GetMovingBack();
	if (IsRailStationTile(moving_front->tile)) SetRailStationPlatformReservation(moving_front->tile, moving_front->GetVehicleTrackdir(), true);
	TryPathReserve(v, true, true);
	if (IsRailStationTile(moving_back->tile)) SetRailStationPlatformReservation(moving_back->tile, ReverseTrackdir(moving_back->GetVehicleTrackdir()), true);
}

/**
 * Get station tile flags for the given StationGfx.
 * @param gfx StationGfx of station tile.
 * @param statspec Station spec of station tile.
 * @return Tile flags to apply.
 */
StationSpec::TileFlags GetStationTileFlags(StationGfx gfx, const StationSpec *statspec)
{
	/* Default stations do not draw pylons under roofs (gfx >= 4) */
	if (statspec == nullptr || gfx >= statspec->tileflags.size()) return gfx < 4 ? StationSpec::TileFlag::Pylons : StationSpec::TileFlags{};
	return statspec->tileflags[gfx];
}

/**
 * Set rail station tile flags for the given tile.
 * @param tile Tile to set flags on.
 * @param statspec Statspec of the tile.
 */
void SetRailStationTileFlags(TileIndex tile, const StationSpec *statspec)
{
	const auto flags = GetStationTileFlags(GetStationGfx(tile), statspec);
	SetStationTileBlocked(tile, IsRailStation(tile) && flags.Test(StationSpec::TileFlag::Blocked));
	SetStationTileHavePylons(tile, flags.Test(StationSpec::TileFlag::Pylons));
	SetStationTileHaveWires(tile, !flags.Test(StationSpec::TileFlag::NoWires));
}

static void MakeRailStationAreaSmaller(BaseStation *st);

/** Apply ground station layouts to rectangular runs of adjoining, matching platform tiles. */
static void RefreshPlatformLayoutOnLevel(Station *st, int16_t level)
{
	struct Part { uint16_t *style; Axis axis; int height; RailType rt; };
	std::map<TileIndex, Part> parts;
	if (level != INT16_MIN) {
		for (TileIndex tile : st->train_station) {
			auto it = _buried_tracks.find({level, tile});
			if (it == _buried_tracks.end() || it->second.facility != st->index.base() || it->second.platform_bits != 0) continue;
			auto &rail = it->second;
			parts.emplace(tile, Part{&rail.style, rail.bits == TRACK_BIT_X ? Axis::X : Axis::Y, rail.level, GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label))});
		}
	} else {
		for (size_t i = 0; i < st->bridge_platform_tiles.size(); ++i) {
			const auto tile = st->bridge_platform_tiles[i], ramp = GetNorthernBridgeEnd(tile);
			parts.emplace(tile, Part{&st->bridge_platform_styles[i], GetBridgeAxis(tile), GetBridgeHeight(ramp), GetRailType(ramp)});
		}
	}
	while (!parts.empty()) {
		const auto [first, initial] = *parts.begin();
		const auto along = TileOffsByAxis(initial.axis), across = TileOffsByAxis(OtherAxis(initial.axis));
		const uint index = *initial.style >> 8;
		auto same_spec = [&](uint other) {
			if (index == other) return true;
			if (index == 0 || other == 0 || index >= st->speclist.size() || other >= st->speclist.size()) return false;
			return st->speclist[index].grfid == st->speclist[other].grfid && st->speclist[index].localidx == st->speclist[other].localidx;
		};
		auto matches = [&](TileIndex tile) {
			auto it = parts.find(tile);
			return it != parts.end() && it->second.height == initial.height && it->second.axis == initial.axis &&
					it->second.rt == initial.rt && same_spec(*it->second.style >> 8);
		};
		uint length = 1, rows = 1;
		while (matches(first + along * length)) ++length;
		for (TileIndex start = first + across; matches(start) && !matches(start - along) && !matches(start + along * length); start += across) {
			uint n = 1;
			while (n < length && matches(start + along * n)) ++n;
			if (n != length) break;
			++rows;
		}
		const StationSpec *spec = index == 0 || index >= st->speclist.size() ? nullptr : st->speclist[index].spec;
		std::vector<uint8_t> layouts(length * rows);
		GetStationLayout(layouts.data(), rows, length, spec);
		for (uint row = 0; row < rows; ++row) {
			for (uint col = 0; col < length; ++col) {
				const auto tile = first + across * row + along * col;
				auto it = parts.find(tile);
				uint8_t layout = layouts[row * length + col] & ~1u;
				if (spec != nullptr) {
					const uint8_t gfx = layout + to_underlying(initial.axis);
					StationResolverObject resolver(spec, nullptr, tile, initial.rt, CBID_STATION_BUILD_TILE_LAYOUT, GetPlatformInfo(gfx, rows, length, row, col, false));
					resolver.station_scope.axis = initial.axis;
					resolver.station_scope.deck_layout = gfx;
					const auto result = resolver.ResolveCallback();
					if (result <= UINT8_MAX) layout = result & ~1u;
					if (GetStationTileFlags(layout + to_underlying(initial.axis), spec).Test(StationSpec::TileFlag::Blocked)) layout = *it->second.style & 0xFE;
				}
				const uint16_t style = (*it->second.style & 0xFF00) | layout;
				if (*it->second.style != style) {
					*it->second.style = style;
					MarkTileDirtyByTile(tile);
				}
				parts.erase(it);
			}
		}
	}
}

void RefreshLayeredPlatformLayouts(Station *st, bool buried)
{
	if (buried) {
		for (auto level : st->buried_levels) RefreshPlatformLayoutOnLevel(st, level);
	} else {
		RefreshPlatformLayoutOnLevel(st, INT16_MIN);
	}
}

void RemoveRailBridgePlatform(Station *st, const TileArea &area)
{
	assert(!area.IsEmpty());
	const TileIndex ramp = GetNorthernBridgeEnd(area.tile);
	const TileIndex end = GetOtherBridgeEnd(ramp);
	const uint previous_signal_count = GetTunnelBridgeSignalSimulationSignalCount(ramp, end);
	const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(ramp));
	st->IndexBridgePlatform(false);
	std::set<uint8_t> released;
	for (TileIndex part : area) {
		auto it = std::lower_bound(st->bridge_platform_tiles.begin(), st->bridge_platform_tiles.end(), part);
		auto style = st->bridge_platform_styles.begin() + (it - st->bridge_platform_tiles.begin());
		released.insert(*style >> 8);
		st->bridge_platform_styles.erase(style);
		st->bridge_platform_tiles.erase(it);
	}
	RefreshLayeredPlatformLayouts(st, false);
	for (uint8_t index : released) DeallocateSpecFromStation(st, index);
	st->platform_bridge = st->bridge_platform_tiles.empty() ? INVALID_TILE : GetNorthernBridgeEnd(st->bridge_platform_tiles.front());
	st->IndexBridgePlatform(true);
	MakeRailStationAreaSmaller(st);
	if (st->train_station.IsEmpty()) st->facilities.Reset(StationFacility::Train);
	if (Company *owner = Company::GetIfValid(GetTileOwner(ramp))) owner->infrastructure.station -= area.w * area.h;
	for (TileIndex t : area) {
		st->rect.AfterRemoveTile(st, t);
		MarkTileDirtyByTile(t);
	}
	st->AfterStationTileSetChange(false, StationType::Rail);
	YapfNotifyTrackLayoutChange(ramp, AxisToTrack(axis));
	UpdateBridgeSignalsAfterPlatformChange(ramp, end, previous_signal_count);
}
/** Remove one road stop from a bridge deck; the bridge keeps its road. */
void RemoveBridgeRoadStop(Station *st, TileIndex tile)
{
	const BridgeRoadStopEntry entry = GetBridgeRoadStop(tile);
	assert(entry.st == st && entry.rs != nullptr);
	const bool truck = entry.type == RoadStopType::Truck;
	RoadStop **primary = truck ? &st->truck_stops : &st->bus_stops;
	TileArea *area = truck ? &st->truck_station : &st->bus_station;
	const int height = GetBridgeHeight(entry.rs->deck_ramp) - TileHeight(tile);

	st->IndexBridgeRoadStop(false);
	RoadStop **slot = primary;
	while (*slot != nullptr && *slot != entry.rs) slot = &(*slot)->next;
	if (*slot == entry.rs) *slot = entry.rs->next;
	entry.rs->ClearDriveThrough();
	delete entry.rs;
	const size_t tile_pos = std::lower_bound(st->bridge_road_stop_tiles.begin(), st->bridge_road_stop_tiles.end(), tile) - st->bridge_road_stop_tiles.begin();
	st->bridge_road_stop_tiles.erase(st->bridge_road_stop_tiles.begin() + tile_pos);
	if (tile_pos < st->bridge_road_stop_styles.size()) st->bridge_road_stop_styles.erase(st->bridge_road_stop_styles.begin() + tile_pos);
	/* Rebuild the area from the stops that remain; the list is the truth. */
	area->Clear();
	for (const RoadStop *left = *primary; left != nullptr; left = left->next) area->Add(left->xy);
	st->facilities.Reset(truck ? StationFacility::TruckStop : StationFacility::BusStop);
	if (*primary != nullptr) st->facilities.Set(truck ? StationFacility::TruckStop : StationFacility::BusStop);
	st->rect.AfterRemoveTile(st, tile);
	if (Company *owner = Company::GetIfValid(st->owner)) owner->infrastructure.station--;
	st->IndexBridgeRoadStop(true);
	MarkTileDirtyByTile(tile, {}, height);
	st->AfterStationTileSetChange(false, truck ? StationType::Truck : StationType::Bus);
}

/** Check a requested deck join without allowing distant joining when it is disabled. */
static bool CanJoinBridgeStation(TileArea area, StationID station)
{
	if (station == StationID::Invalid() || station == NEW_STATION) return true;
	if (!Station::IsValidID(station)) return false;
	if (_settings_game.station.distant_join_stations) return true;
	Station *nearby = nullptr;
	GetStationAround(area, StationID::Invalid(), _current_company, &nearby, [&](const Station *st) { return st->index == station; });
	return nearby != nullptr;
}

/**
 * Build or remove drive-through bus/truck stops on the deck of an existing road bridge.
 * The bridge keeps its tiles; the station owns only stop records addressed by deck tile.
 * @param tile First deck tile, or a ramp to count from that end.
 * @param length Number of deck tiles along the bridge.
 * @param remove Whether to remove instead of build.
 * @param stop_type Bus or truck stop.
 * @param station_to_join Station ID to join (NEW_STATION to build a new one).
 * @param adjacent Allow building directly adjacent to other stations.
 */
CommandCost CmdBridgeRoadStop(DoCommandFlags flags, TileIndex tile, uint8_t length, bool remove, RoadStopType stop_type, StationID station_to_join, bool adjacent,
		RoadStopClassID spec_class, uint16_t spec_index)
{
	if (!IsValidTile(tile) || stop_type >= RoadStopType::End || length == 0) return CMD_ERROR;
	if (spec_class.base() >= RoadStopClass::GetClassCount()) return CMD_ERROR;
	const RoadStopClass *cls = RoadStopClass::Get(spec_class);
	if (spec_index >= cls->GetSpecCount()) return CMD_ERROR;
	const RoadStopSpec *statspec = cls->GetSpec(spec_index);
	if (statspec != nullptr) {
		if (stop_type == RoadStopType::Truck && statspec->stop_type != ROADSTOPTYPE_FREIGHT && statspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (stop_type == RoadStopType::Bus && statspec->stop_type != ROADSTOPTYPE_PASSENGER && statspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
	}
	if (!remove && length > _settings_game.station.station_spread) return CMD_ERROR;
	const bool from_ramp = IsBridgeTile(tile) && !IsBridgeAbove(tile);
	if (!from_ramp && !IsBridgeAbove(tile)) return CMD_ERROR;
	TileIndex ramp = from_ramp ? std::min(tile, GetOtherBridgeEnd(tile)) : GetNorthernBridgeEnd(tile);
	const TileIndex other = GetOtherBridgeEnd(ramp);
	if (GetTunnelBridgeTransportType(ramp) != TransportType::Road) return CMD_ERROR;
	auto owned = CheckTileOwnership(ramp);
	if (owned.Failed()) return owned;
	const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(ramp));
	const TileIndexDiff step = TileOffsByAxis(axis);
	/* The ramps themselves stay clear. */
	if (DistanceManhattan(ramp, other) < 2) return CommandCost(STR_ERROR_BRIDGE_ROAD_STOP_TOO_SHORT);
	length = std::min<uint>(length, DistanceManhattan(ramp, other) - 1);
	if (from_ramp) tile = tile == ramp ? ramp + step : other - step * length;
	const TileArea area(tile, axis == Axis::X ? length : 1, axis == Axis::Y ? length : 1);
	if (TileAddWrap(tile, area.w - 1, area.h - 1) == INVALID_TILE) return CMD_ERROR;

	const bool truck = stop_type == RoadStopType::Truck;
	StationID existing = StationID::Invalid();
	uint changed = 0;
	bool other_type = false;
	for (TileIndex part : area) {
		if (!IsBridgeAbove(part) || GetNorthernBridgeEnd(part) != ramp) return CMD_ERROR;
		const auto entry = GetBridgeRoadStop(part);
		if (entry.rs == nullptr) {
			if (!remove) ++changed;
			continue;
		}
		if (entry.type != stop_type) {
			/* A stop of the other kind keeps its tile; the drag may still build around it. */
			other_type = true;
			continue;
		}
		if (existing != StationID::Invalid() && existing != entry.st->index) {
			return CommandCost(remove ? STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING : STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
		}
		existing = entry.st->index;
		if (remove) ++changed;
	}
	if (remove) {
		if (changed == 0) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);
	} else {
		if (changed == 0) {
			return other_type ? CommandCost(STR_ERROR_BRIDGE_ROAD_STOP_WRONG_TYPE) : CommandCost();
		}
		auto authority = CheckIfAuthorityAllowsNewStation(tile, flags);
		if (authority.Failed()) return authority;
	}
	/* A stop may not appear or vanish under a vehicle crossing the bridge. */
	if (auto free = TunnelBridgeIsFree(ramp, other); free.Failed()) return CommandCost(STR_ERROR_ROAD_VEHICLE_IN_THE_WAY);

	const bool reuse = station_to_join != NEW_STATION;
	if (!reuse) station_to_join = StationID::Invalid();
	if (!CanJoinBridgeStation(area, station_to_join)) return CMD_ERROR;

	Station *st = nullptr;
	CommandCost ret = FindJoiningStation(existing, station_to_join, adjacent, area, &st, STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST);
	if (ret.Failed()) return ret;
	int specindex = 0;
	if (!remove) {
		if (!RoadStop::CanAllocateItem(changed)) return CommandCost(truck ? STR_ERROR_TOO_MANY_TRUCK_STOPS : STR_ERROR_TOO_MANY_BUS_STOPS);
		ret = BuildStationPart(&st, flags, reuse, area, StationNaming::Road);
		if (ret.Failed()) return ret;
		specindex = AllocateRoadStopSpecToStation(statspec, st, flags.Test(DoCommandFlag::Execute));
		if (specindex < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (remove) {
			/* Remove only matching stops of this station and type, matching validation. */
			for (TileIndex part : area) {
				if (const BridgeRoadStopEntry entry = GetBridgeRoadStop(part); entry.rs != nullptr && entry.type == stop_type && entry.st == st) {
					RemoveBridgeRoadStop(st, part);
				}
			}
			ZoningMarkDirtyStationCoverageArea(st);
			st->UpdateVirtCoord();
			InvalidateWindowData(WindowClass::StationList, st->owner, 0);
			SetWindowWidgetDirty(WindowClass::StationView, st->index, WID_SV_ROADVEHS);
			DirtyCompanyInfrastructureWindows(st->owner);
		} else {
			st->IndexBridgeRoadStop(false);
			RoadStop **slot = truck ? &st->truck_stops : &st->bus_stops;
			while (*slot != nullptr) slot = &(*slot)->next;
			for (TileIndex part : area) {
				if (GetBridgeRoadStop(part).rs != nullptr) continue;
				RoadStop *rs = RoadStop::Create(part);
				rs->deck_ramp = ramp;
				rs->deck_stop_type = to_underlying(stop_type);
				rs->MakeBuriedDriveThrough();
				*slot = rs;
				slot = &rs->next;
				const auto pos = std::lower_bound(st->bridge_road_stop_tiles.begin(), st->bridge_road_stop_tiles.end(), part);
				const size_t index = pos - st->bridge_road_stop_tiles.begin();
				st->bridge_road_stop_tiles.insert(pos, part);
				st->bridge_road_stop_styles.insert(st->bridge_road_stop_styles.begin() + index, static_cast<uint16_t>(specindex));
				(truck ? st->truck_station : st->bus_station).Add(part);
			}
			st->AddFacility(truck ? StationFacility::TruckStop : StationFacility::BusStop, tile);
			st->rect.BeforeAddRect(tile, area.w, area.h, StationRect::ADD_FORCE);
			Company::Get(st->owner)->infrastructure.station += changed;
			st->IndexBridgeRoadStop(true);
			st->UpdateVirtCoord();
			ZoningMarkDirtyStationCoverageArea(st);
			st->AfterStationTileSetChange(true, truck ? StationType::Truck : StationType::Bus);
		}
		for (TileIndex part : area) MarkTileDirtyByTile(part, {}, GetBridgeHeight(ramp) - TileHeight(part));
	}
	const Price price = truck ? (remove ? Price::ClearStationTruck : Price::BuildStationTruck) : (remove ? Price::ClearStationBus : Price::BuildStationBus);
	return CommandCost(ExpensesType::Construction, _price[price] * changed);
}


static void MakeRailStationAreaSmaller(BaseStation *st);

using BuriedPlatformSelection = std::map<TileIndex, TrackBits>;

static bool HasBuriedRailPlatformOnLevel(const BaseStation *st, int16_t level)
{
	for (TileIndex tile : st->train_station) {
		const auto it = _buried_tracks.find({level, tile});
		if (it != _buried_tracks.end() && it->second.facility == st->index.base()) return true;
	}
	return false;
}

static bool HasBuriedRoadStopOnLevel(const Station *st, int16_t level)
{
	for (const RoadStop *first : {st->bus_stops, st->truck_stops}) {
		for (const RoadStop *stop = first; stop != nullptr; stop = stop->next) {
			if (stop->level == level) return true;
		}
	}
	return false;
}

static void DirtyBuriedPlatformPiece(TileIndex tile, Track track)
{
	YapfNotifyTrackLayoutChange(tile, track);
	MarkTileDirtyByTile(tile);
	const RailPlatformPosition p{tile, TrackToTrackdir(track)};
	for (const auto end : {p.Next(), p.Reverse().Next()}) {
		if (IsValidTile(end.tile)) MarkTileDirtyByTile(end.tile);
	}
}

/** Release the DepotID and its order and window references. */
static void DestroyBuriedDepotIdentity(DepotID id)
{
	Depot *d = Depot::GetIfValid(id);
	if (d == nullptr || !d->IsBuried()) return;
	CloseBuriedDepotVehicleList(*d);
	CloseAllWindowsById(WindowClass::DepartureBoard, BuriedDepotBoardNumber(d->index));
	CloseWindowById(WindowClass::VehicleDepot, BuriedDepotWindowNumber(d->index));
	CloseWindowById(WindowClass::BuildVehicle, BuriedDepotWindowNumber(d->index));
	delete d;
}

static CommandCost RemoveBuriedFacility(DoCommandFlags flags, BaseStation *st, int16_t level, const BuriedPlatformSelection &removed, bool keep_rail)
{
	if (st == nullptr || !st->buried_levels.contains(level)) return CMD_ERROR;
	if (auto ret = CheckOwnership(st->owner); ret.Failed()) return ret;
	for (const auto &[id, claim] : _underground_reservations.Claims()) {
		if (std::any_of(claim.route.begin() + claim.first, claim.route.end(), [&](const UndergroundRouteStep &step) {
			const auto it = removed.find(step.tile);
			if (it == removed.end()) return false;
			for (Track track : SetTrackBitIterator(it->second)) {
				if (step.ConflictsWith({step.tile, TrackToTrackdir(track), level, level})) return true;
			}
			return false;
		})) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}

	CommandCost cost(ExpensesType::Construction);
	const bool execute = flags.Test(DoCommandFlag::Execute);
	Station *station = Station::IsExpected(st) ? Station::From(st) : nullptr;
	if (execute && station != nullptr) ZoningMarkDirtyStationCoverageArea(station);
	std::set<uint8_t> specs;
	std::vector<TileIndex> emptied;
	for (const auto &[tile, tracks] : removed) {
		auto it = _buried_tracks.find({level, tile});
		auto &rail = it->second;
		const TrackBits platforms_left = GetBuriedPlatformTrackBits(rail) & ~tracks;
		cost.AddCost(_price[Price::ClearStationRail] * CountBits(tracks));
		if (!keep_rail) {
			cost.AddCost(_price[Price::ClearRail] * CountBits(tracks));
			cost.AddCost(_price[Price::ClearSignals] * CountBits(static_cast<TrackdirBits>(rail.signals & TrackBitsToTrackdirBits(tracks))));
		}
		if (!execute) continue;

		if (platforms_left == TRACK_BIT_NONE) {
			specs.insert(rail.style >> 8);
			rail.facility = UINT16_MAX;
			rail.style = 0;
			emptied.push_back(tile);
		}
		rail.platform_bits = platforms_left;
		for (Track track : SetTrackBitIterator(tracks)) {
			if (!keep_rail) {
				RemoveBuriedSignalProgram(rail, track);
				rail.signals &= ~TrackToTrackdirBits(track);
				ClrBit(rail.one_way, track);
				ClrBit(rail.semaphore, track);
				rail.signal_styles[track] = 0;
				ClrBit(rail.bits, track);
			}
			DirtyBuriedPlatformPiece(tile, track);
		}
		if (rail.bits == 0) _buried_tracks.erase(it);
	}
	if (!execute) return cost;

	const bool keep_road_level = station != nullptr && HasBuriedRoadStopOnLevel(station, level);
	if (keep_road_level) st->buried_road_levels.insert(level);
	else st->buried_road_levels.erase(level);
	if (!keep_road_level && !HasBuriedRailPlatformOnLevel(st, level)) st->buried_levels.erase(level);
	/* The level set also serves road stops; the legacy single level is for rail routing. */
	st->buried_level = INT16_MIN;
	for (int16_t allocated_level : st->buried_levels) {
		if (!HasBuriedRailPlatformOnLevel(st, allocated_level)) continue;
		st->buried_level = allocated_level;
		break;
	}
	MakeRailStationAreaSmaller(st);
	if (st->train_station.IsEmpty()) st->facilities.Reset(StationFacility::Train);
	for (uint8_t spec : specs) DeallocateSpecFromStation(st, spec);
	for (TileIndex tile : emptied) st->rect.AfterRemoveTile(st, tile);
	Company::Get(st->owner)->infrastructure.station -= emptied.size();
	if (station != nullptr) {
		RefreshLayeredPlatformLayouts(station, true);
		station->AfterStationTileSetChange(false, StationType::Rail);
		ZoningMarkDirtyStationCoverageArea(station);
	} else {
		st->delete_ctr = 0;
		st->UpdateVirtCoord();
		InvalidateWindowData(WindowClass::WaypointView, st->index);
		DirtyCompanyInfrastructureWindows(st->owner);
	}
	return cost;
}

void ChangeOwnerOfBuriedRail(Owner old_owner, Owner new_owner)
{
	struct AffectedFacility {
		std::set<int16_t> levels;
		std::set<uint8_t> specs;
		std::vector<TileIndex> tiles;
	};
	std::map<StationID, AffectedFacility> affected;
	bool changed = false;
	Company *old_c = Company::GetIfValid(old_owner);
	Company *new_c = new_owner != INVALID_OWNER ? Company::GetIfValid(new_owner) : nullptr;

	for (auto it = _buried_tracks.begin(); it != _buried_tracks.end();) {
		if (it->second.owner == old_owner.base()) {
			changed = true;
			if (new_owner == INVALID_OWNER) {
				/* Destroy the depot while its rail still reports the old owner. */
				if (it->second.depot != UINT16_MAX) DestroyBuriedDepotIdentity(DepotID{it->second.depot});
				if (it->second.facility != UINT16_MAX) {
					auto &info = affected[StationID{it->second.facility}];
					info.levels.insert(it->second.level);
					info.specs.insert(it->second.style >> 8);
					info.tiles.push_back(it->second.tile);
				}
				for (Track tr = TRACK_BEGIN; tr < TRACK_END; ++tr) RemoveBuriedSignalProgram(it->second, tr);
				it = _buried_tracks.erase(it);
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

	for (const auto &[id, info] : affected) {
		BaseStation *st = BaseStation::GetIfValid(id);
		if (st == nullptr) continue;
		Station *station = Station::IsExpected(st) ? Station::From(st) : nullptr;
		if (station != nullptr) ZoningMarkDirtyStationCoverageArea(station);
		for (int16_t level : info.levels) {
			const bool keep_road_level = station != nullptr && HasBuriedRoadStopOnLevel(station, level);
			if (keep_road_level) st->buried_road_levels.insert(level);
			else st->buried_road_levels.erase(level);
			if (!keep_road_level && !HasBuriedRailPlatformOnLevel(st, level)) st->buried_levels.erase(level);
		}
		st->buried_level = INT16_MIN;
		for (int16_t allocated_level : st->buried_levels) {
			if (!HasBuriedRailPlatformOnLevel(st, allocated_level)) continue;
			st->buried_level = allocated_level;
			break;
		}
		MakeRailStationAreaSmaller(st);
		if (st->train_station.IsEmpty()) st->facilities.Reset(StationFacility::Train);
		for (uint8_t spec : info.specs) DeallocateSpecFromStation(st, spec);
		for (TileIndex tile : info.tiles) st->rect.AfterRemoveTile(st, tile);
		if (old_c != nullptr) old_c->infrastructure.station -= info.tiles.size();
		if (station != nullptr) {
			RefreshLayeredPlatformLayouts(station, true);
			station->AfterStationTileSetChange(false, StationType::Rail);
			ZoningMarkDirtyStationCoverageArea(station);
		} else {
			if (!st->IsInUse()) st->delete_ctr = 0;
			st->UpdateVirtCoord();
		}
	}

	if (changed) NotifyBuriedTrackLayoutChange();
}

CommandCost CmdRemoveBuriedFacility(DoCommandFlags flags, TileIndex tile, int16_t level, bool waypoint, TileIndex end, bool keep_rail, Track diagonal_track)
{
	if (!IsValidTile(tile) || !IsValidTile(end)) return CMD_ERROR;
	std::map<StationID, BuriedPlatformSelection> affected;
	auto select = [&](TileIndex part, TrackBits mask) {
		const auto it = _buried_tracks.find({level, part});
		if (it == _buried_tracks.end()) return;
		const StationID id{it->second.facility};
		if (waypoint ? !Waypoint::IsValidID(id) : !Station::IsValidID(id)) return;
		const TrackBits tracks = GetBuriedPlatformTrackBits(it->second) & mask;
		if (tracks != TRACK_BIT_NONE) affected[id][part] |= tracks;
	};
	if (diagonal_track == INVALID_TRACK) {
		for (TileIndex part : TileArea(tile, end)) select(part, TRACK_BIT_ALL);
	} else {
		if (waypoint) return CMD_ERROR;
		for (const auto &p : GetDiagonalStationDrag(tile, end, diagonal_track)) select(p.tile, TrackToTrackBits(p.GetTrack()));
	}
	if (affected.empty()) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);

	CommandCost cost(ExpensesType::Construction);
	for (const auto &[id, removed] : affected) {
		auto result = RemoveBuriedFacility({}, BaseStation::Get(id), level, removed, keep_rail);
		if (result.Failed()) return result;
		cost.AddCost(result.GetCost());
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		for (const auto &[id, removed] : affected) RemoveBuriedFacility(flags, BaseStation::Get(id), level, removed, keep_rail);
		NotifyBuriedTrackLayoutChange();
		MarkAllViewportMapLandscapesDirty();
		if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
	}
	return cost;
}

static CommandCost RemoveBuriedRailDepotImpl(DoCommandFlags flags, TileIndex tile, int16_t level, bool keep_rail)
{
	if (!IsValidTile(tile)) return CMD_ERROR;
	auto it = _buried_tracks.find({level, tile});
	if (it == _buried_tracks.end() || it->second.depot == UINT16_MAX) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);
	const DepotID id{it->second.depot};
	const Depot *d = Depot::GetIfValid(id);
	if (d == nullptr || !d->IsBuried() || d->xy != tile || d->buried_level != level) return CMD_ERROR;
	if (auto ret = CheckOwnership(static_cast<Owner>(it->second.owner)); ret.Failed()) return ret;
	for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && part->z_pos == level * int(TILE_HEIGHT)) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}
	const TrackBits tracks = static_cast<TrackBits>(it->second.bits);
	for (const auto &[claim_id, claim] : _underground_reservations.Claims()) {
		if (std::any_of(claim.route.begin() + claim.first, claim.route.end(), [&](const UndergroundRouteStep &step) {
			if (step.tile != tile) return false;
			for (Track track : SetTrackBitIterator(tracks)) {
				if (step.ConflictsWith({tile, TrackToTrackdir(track), level, level})) return true;
			}
			return false;
		})) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}
	CommandCost cost(ExpensesType::Construction);
	cost.AddCost(_price[Price::ClearDepotTrain]);
	if (!keep_rail) {
		cost.AddCost(_price[Price::ClearRail] * CountBits(tracks));
		cost.AddCost(_price[Price::ClearSignals] * CountBits(static_cast<TrackdirBits>(it->second.signals & TrackBitsToTrackdirBits(tracks))));
	}
	if (!flags.Test(DoCommandFlag::Execute)) return cost;

	auto &rail = it->second;
	DestroyBuriedDepotIdentity(id);
	rail.depot = UINT16_MAX;
	rail.depot_facing = DiagDirection::Invalid;
	rail.facility = UINT16_MAX;
	rail.style = 0;
	for (Track track : SetTrackBitIterator(tracks)) {
		if (!keep_rail) {
			RemoveBuriedSignalProgram(rail, track);
			rail.signals &= ~TrackToTrackdirBits(track);
			ClrBit(rail.one_way, track);
			ClrBit(rail.semaphore, track);
			rail.signal_styles[track] = 0;
			ClrBit(rail.bits, track);
		}
		DirtyBuriedPlatformPiece(tile, track);
	}
	if (rail.bits == 0) _buried_tracks.erase(it);
	NotifyBuriedTrackLayoutChange();
	MarkAllViewportMapLandscapesDirty();
	if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
	return cost;
}

CommandCost CmdRemoveBuriedRailDepot(DoCommandFlags flags, TileIndex tile, int16_t level, bool keep_rail)
{
	return RemoveBuriedRailDepotImpl(flags, tile, level, keep_rail);
}

/** Bulldoze features on the selected cut, including each touched rail station's whole level. */
CommandCost CmdClearBuriedArea(DoCommandFlags flags, TileIndex end, TileIndex start, int16_t level, bool diagonal)
{
	if (!IsValidTile(start) || !IsValidTile(end) || !Company::IsValidID(_current_company) || level < -16 || level > _settings_game.construction.map_height_limit) return CMD_ERROR;
	std::vector<std::pair<int, TileIndex>> tiles;
	std::vector<TileIndex> roads;
	std::set<TileIndex> mouths;
	std::map<std::pair<StationID, int16_t>, BuriedPlatformSelection> stations;
	CommandCost cost(ExpensesType::Construction);
	bool road_only = true;
	for (OrthogonalOrDiagonalTileIterator it(start, end, diagonal); *it != INVALID_TILE; ++it) {
		const TileIndex t = *it;
		if (int(GetTileMaxZ(t)) <= level) return CommandCost(STR_UNDERGROUND_CLEAR_MIXED);
		const int z = GetUndergroundGround(level, t).second;
		const auto rail = FindBuriedTile(z, t);
		if (rail == _buried_tracks.end() || rail->second.bits == 0) {
			/* Buried road shares the bulldozer with railway; a tile holds either of the two. */
			auto ret = ClearBuriedRoadAt({}, t, level);
			if (ret.Failed()) continue;
			cost.AddCost(ret.GetCost());
			roads.push_back(t);
			continue;
		}
		road_only = false;
		const auto &piece = rail->second;
		if (auto owner = CheckOwnership(static_cast<Owner>(piece.owner)); owner.Failed()) return owner;
		const StationID facility{piece.facility};
		if (Station::IsValidID(facility) && GetBuriedPlatformTrackBits(piece) != TRACK_BIT_NONE) {
			stations.try_emplace({facility, piece.level});
			continue;
		}
		/* Ordinary tracks and waypoints keep the tile-by-tile bulldozer behavior. */
		for (const auto &[id, claim] : _underground_reservations.Claims()) {
			if (std::any_of(claim.route.begin() + claim.first, claim.route.end(), [&](const auto &step) {
				return step.tile == t && std::min(step.entry_level, step.exit_level) == piece.level;
			})) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
		if (auto mouth = FindLaidTunnelAt(t, piece.level); mouth != INVALID_TILE) mouths.insert(mouth);
		if (piece.depot != UINT16_MAX) {
			const Depot *d = GetBuriedRailDepot(t, piece.level);
			if (d == nullptr || d->index != DepotID{piece.depot}) return CMD_ERROR;
			for (const Train *part : VehiclesOnTile<VehicleType::Train>(t)) {
				if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && part->z_pos == piece.level * int(TILE_HEIGHT)) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			}
			cost.AddCost(_price[Price::ClearDepotTrain]);
		} else if (piece.facility != UINT16_MAX) {
			auto ret = RemoveBuriedFacility({}, BaseStation::GetIfValid(facility), piece.level, {{t, GetBuriedPlatformTrackBits(piece)}}, true);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());
		}
		cost.AddCost(CountBits(piece.bits) * _price[Price::ClearRail] + CountBits(piece.signals) * _price[Price::ClearSignals]);
		tiles.push_back(rail->first);
	}
	if (tiles.empty() && roads.empty() && stations.empty()) return CommandCost(road_only ? STR_ERROR_THERE_IS_NO_ROAD : STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);

	/* Expand once per station and actual rail level. Only the platform tracks are
	 * removed; other track in the same slot need not be clear of trains. */
	for (auto &[key, removed] : stations) {
		const auto [id, station_level] = key;
		Station *st = Station::Get(id);
		for (TileIndex tile : st->train_station) {
			const auto rail = _buried_tracks.find({station_level, tile});
			if (rail == _buried_tracks.end() || rail->second.facility != id.base()) continue;
			const TrackBits tracks = GetBuriedPlatformTrackBits(rail->second);
			if (tracks == TRACK_BIT_NONE) continue;
			if (auto owner = CheckOwnership(static_cast<Owner>(rail->second.owner)); owner.Failed()) return owner;
			if (auto mouth = FindLaidTunnelAt(tile, station_level); mouth != INVALID_TILE) mouths.insert(mouth);
			removed.emplace(tile, tracks);
		}
		if (removed.empty()) return CMD_ERROR;
		auto ret = RemoveBuriedFacility({}, st, station_level, removed, false);
		if (ret.Failed()) return ret;
		cost.AddCost(ret.GetCost());
	}

	if (!roads.empty() && !Object::CanAllocateItem(2 * mouths.size())) return CMD_ERROR;
	for (TileIndex mouth : mouths) {
		if (auto ret = OpenLaidTunnelForSignals({}, mouth); ret.Failed()) return ret;
	}
	if (!mouths.empty() && !Object::CanAllocateItem(2 * mouths.size())) return CMD_ERROR;
	if (flags.Test(DoCommandFlag::Execute)) {
		for (TileIndex mouth : mouths) OpenLaidTunnelForSignals(flags, mouth);
		for (const auto &[key, removed] : stations) {
			const auto [id, station_level] = key;
			RemoveBuriedFacility(flags, Station::Get(id), station_level, removed, false);
		}
		for (const auto &key : tiles) {
			auto it = _buried_tracks.find(key);
			auto &piece = it->second;
			for (Track tr = TRACK_BEGIN; tr < TRACK_END; ++tr) RemoveBuriedSignalProgram(piece, tr);
			if (piece.depot != UINT16_MAX) DestroyBuriedDepotIdentity(DepotID{piece.depot});
			else if (piece.facility != UINT16_MAX) RemoveBuriedFacility(flags, BaseStation::Get(StationID{piece.facility}), piece.level, {{piece.tile, GetBuriedPlatformTrackBits(piece)}}, true);
			const auto [slope, height] = GetUndergroundGround(level, piece.tile);
			if (piece.uphill == DiagDirection::Invalid || (piece.level == height && piece.uphill == GetInclinedSlopeDirection(slope))) {
				_buried_tracks.erase(it);
			} else {
				/* Preserve legacy grades whose shape is stored separately from the cut. */
				piece.bits = 0;
				piece.signals = piece.one_way = piece.semaphore = 0;
				std::ranges::fill(piece.signal_styles, 0);
				piece.portal_mouth = false;
			}
			MarkTileDirtyByTile(key.second);
		}
		for (const TileIndex t : roads) ClearBuriedRoadAt(flags, t, level);
		NotifyBuriedTrackLayoutChange();
		MarkAllViewportMapLandscapesDirty();
	}
	return cost;
}

/** Find facilities next to the actual construction footprint, not the empty corners of a diagonal drag. */
std::vector<StationID> GetAdjacentBuriedFacilities(TileArea area, int level, CompanyID company, bool waypoint, std::span<const RailPlatformPosition> pieces, bool explicit_join)
{
	std::set<StationID> nearby;
	auto consider = [&](StationID id) {
		const auto *st = BaseStation::GetIfValid(id);
		if (st == nullptr || st->owner != company || Waypoint::IsExpected(st) != waypoint) return;
		if (waypoint && (HasBit(Waypoint::From(st)->waypoint_flags, WPF_ROAD) || Waypoint::From(st)->bridge_ramp != INVALID_TILE)) return;
		nearby.insert(id);
	};
	auto scan = [&](TileArea near) {
		near.Expand(1);
		for (TileIndex tile : near) {
			/* An explicit choice can join the surface at any depth. Do not merge
			 * deep platforms automatically, or relax waypoint matching. */
			if (IsTileType(tile, TileType::Station) && ((!waypoint && explicit_join) || std::abs(int(GetTileZ(tile)) - level) <= 1) &&
					(!waypoint || IsRailWaypointTile(tile))) {
				consider(GetStationIndex(tile));
			}
			if (!waypoint) {
				if (const auto *deck = GetBridgePlatform(tile); deck != nullptr && std::abs(GetBridgeHeight(GetNorthernBridgeEnd(tile)) - level) <= 1) consider(deck->index);
			}
			const int radius = waypoint ? 0 : 1;
			for (int z = level - radius; z <= level + radius; ++z) {
				const auto rail = _buried_tracks.find({z, tile});
				if (rail != _buried_tracks.end() && rail->second.facility != UINT16_MAX) consider(StationID{rail->second.facility});
				if (!waypoint) {
					const auto road = _buried_roads.find({z, tile});
					if (road != _buried_roads.end() && road->second.facility != UINT16_MAX) consider(StationID{road->second.facility});
				}
			}
		}
	};
	if (pieces.empty()) {
		scan(area);
	} else {
		for (const auto &piece : pieces) scan(TileArea(piece.tile, 1, 1));
	}
	return {nearby.begin(), nearby.end()};
}

CommandCost FindAdjacentUndergroundStation(TileArea area, int level, CompanyID company, Station *&st)
{
	for (const StationID id : GetAdjacentBuriedFacilities(area, level, company, false)) {
		if (st != nullptr && st->index != id) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
		st = Station::Get(id);
	}
	return CommandCost();
}

static CommandCost FindJoiningBuriedStation(StationID existing, StationID join, bool adjacent, TileArea area, int16_t level, Station *&st, std::span<const RailPlatformPosition> pieces = {})
{
	if (existing != StationID::Invalid()) {
		if (join != StationID::Invalid() && join != existing) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
		st = Station::Get(existing);
	} else if (join == NEW_STATION || (join == StationID::Invalid() && adjacent)) {
		return CommandCost();
	} else if (join != StationID::Invalid() && _settings_game.station.distant_join_stations) {
		st = Station::GetIfValid(join);
		if (st == nullptr) return CMD_ERROR;
	} else {
		const auto nearby = GetAdjacentBuriedFacilities(area, level, _current_company, false, pieces, join != StationID::Invalid());
		if (join != StationID::Invalid()) {
			if (std::ranges::find(nearby, join) == nearby.end()) return CMD_ERROR;
			st = Station::Get(join);
		} else if (nearby.size() > 1) {
			return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
		} else if (!nearby.empty()) {
			st = Station::Get(nearby.front());
		}
	}
	return CommandCost();
}

const Depot *FindBuriedRailDepot(TileIndex tile, int16_t level)
{
	if (level == INT16_MIN || !IsValidTile(tile)) return nullptr;
	const auto rail = _buried_tracks.find({level, tile});
	if (rail == _buried_tracks.end() || rail->second.depot == UINT16_MAX) return nullptr;
	const auto *d = Depot::GetIfValid(DepotID{rail->second.depot});
	if (d == nullptr || !d->IsBuried() || d->xy != tile || d->buried_level != level) return nullptr;
	return d;
}

Depot *GetBuriedRailDepot(TileIndex tile, int16_t level)
{
	if (level == INT16_MIN || !IsValidTile(tile)) return nullptr;
	const auto rail = _buried_tracks.find({level, tile});
	if (rail == _buried_tracks.end() || rail->second.depot == UINT16_MAX) return nullptr;
	auto *d = Depot::GetIfValid(DepotID{rail->second.depot});
	if (d == nullptr || !d->IsBuried() || d->xy != tile || d->buried_level != level) return nullptr;
	return d;
}

Owner GetDepotOwner(const Depot &depot)
{
	if (depot.IsBuried()) {
		if (FindBuriedRailDepot(depot.xy, depot.buried_level) == &depot) {
			const auto rail = _buried_tracks.find({depot.buried_level, depot.xy});
			return rail == _buried_tracks.end() ? INVALID_OWNER : static_cast<Owner>(rail->second.owner);
		}
		if (FindBuriedRoadDepot(depot.xy, depot.buried_level) == &depot) {
			const auto road = _buried_roads.find({depot.buried_level, depot.xy});
			return road == _buried_roads.end() ? INVALID_OWNER : static_cast<Owner>(road->second.owner);
		}
		return INVALID_OWNER;
	}
	return IsValidTile(depot.xy) ? GetTileOwner(depot.xy) : INVALID_OWNER;
}

VehicleType GetDepotVehicleType(const Depot &depot)
{
	if (!depot.IsBuried()) return GetDepotVehicleType(depot.xy);
	if (FindBuriedRailDepot(depot.xy, depot.buried_level) == &depot) return VehicleType::Train;
	if (FindBuriedRoadDepot(depot.xy, depot.buried_level) == &depot) return VehicleType::Road;
	return VehicleType::Invalid;
}

bool ValidateBuriedRailDepots()
{
	for (const auto &[key, rail] : _buried_tracks) {
		if (rail.depot == UINT16_MAX) continue;
		const auto *d = Depot::GetIfValid(DepotID{rail.depot});
		if (d == nullptr || !d->IsBuried() || d->is_external_connection || d->xy != rail.tile || d->buried_level != rail.level) return false;
		if (rail.depot_facing >= DiagDirection::End || rail.facility != UINT16_MAX || rail.portal_mouth || rail.uphill != DiagDirection::Invalid || rail.signals != 0 ||
				rail.bits != TrackToTrackBits(DiagDirToDiagTrack(rail.depot_facing))) return false;
		const auto road = _buried_roads.find({rail.level, rail.tile});
		if (road != _buried_roads.end() && road->second.depot != UINT16_MAX) return false;
	}
	for (const Depot *d : Depot::Iterate()) {
		if (!d->IsBuried()) continue;
		const auto rail = _buried_tracks.find({d->buried_level, d->xy});
		if (rail != _buried_tracks.end() && rail->second.depot == d->index.base()) continue;
		const auto road = _buried_roads.find({d->buried_level, d->xy});
		if (road != _buried_roads.end() && road->second.depot == d->index.base()) continue;
		return false;
	}
	return true;
}

/** Resolve the rail marker for routing only. Scheduled orders retain their DepotID. */
const Depot *GetOrderedBuriedRailDepot(const Order &order)
{
	if (!order.IsType(OT_GOTO_DEPOT) || order.IsExternalTripOrder() || (order.GetDepotActionType() & ODATFB_NEAREST_DEPOT)) return nullptr;
	const auto *d = Depot::GetIfValid(order.GetDestination().ToDepotID());
	if (d == nullptr || !d->IsBuried()) return nullptr;
	return FindBuriedRailDepot(d->xy, d->buried_level) == d ? d : nullptr;
}

std::optional<RailDepotIdentity> ResolveRailDepotIdentity(TileIndex tile, std::optional<int16_t> level)
{
	if (level.has_value()) {
		const auto *depot = FindBuriedRailDepot(tile, *level);
		if (depot == nullptr) return std::nullopt;
		return RailDepotIdentity{tile, level, depot->index};
	}
	if (!IsValidTile(tile) || !IsRailDepotTile(tile)) return std::nullopt;
	const auto *depot = Depot::GetIfValid(GetDepotIndex(tile));
	if (depot == nullptr || depot->xy != tile || depot->is_external_connection) return std::nullopt;
	return RailDepotIdentity{tile, std::nullopt, depot->index};
}

/** Build a layered facility. Ownership and rail geometry refer to the buried railway. */
static CommandCost BuildBuriedFacility(DoCommandFlags flags, TileIndex tile, TileIndex end, int16_t level, Axis axis, StationClassID cls_id, uint16_t spec_id, RailType requested_type, StationID join, bool adjacent)
{
	if (!ValParamRailType(requested_type)) return CMD_ERROR;
	if (!IsValidTile(tile) || !IsValidTile(end) || axis >= Axis::End || cls_id.base() >= StationClass::GetClassCount()) return CMD_ERROR;
	const TileArea area(tile, end);
	const auto *cls = StationClass::Get(cls_id);
	const bool waypoint = IsWaypointClass(*cls);
	if (waypoint && (axis == Axis::X ? area.w : area.h) != 1) return CMD_ERROR;
	if (spec_id >= cls->GetSpecCount() || std::max(area.w, area.h) > _settings_game.station.station_spread) return CMD_ERROR;
	const uint length = axis == Axis::X ? area.w : area.h;
	const uint tracks = axis == Axis::X ? area.h : area.w;
	const auto *spec = cls->GetSpec(spec_id);
	if (spec != nullptr && (HasBit(spec->disallowed_lengths, std::min(length - 1, 7u)) || HasBit(spec->disallowed_platforms, std::min(tracks - 1, 7u)))) return CMD_ERROR;
	std::vector<uint8_t> layouts(length * tracks);
	if (!waypoint || spec != nullptr) GetStationLayout(layouts.data(), tracks, length, spec);
	std::set<TileIndex> portals;
	StationID existing = StationID::Invalid();
	uint added = 0;
	std::set<uint8_t> replaced_specs;
	CommandCost cost(ExpensesType::Construction);
	const Track piece = AxisToTrack(axis);
	const uint32_t label = FlattenNewGRFLabel(GetRailTypeInfo(requested_type)->label);
	std::map<VehicleID, size_t> affected_reservations;
	for (TileIndex part : area) {
		auto it = _buried_tracks.find({level, part});
		const BuriedTrack new_track{part, level, label, static_cast<uint8_t>(TrackToTrackBits(piece)), _current_company.base(), DiagDirection::Invalid};
		if (it == _buried_tracks.end()) {
			if (waypoint) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
			const auto [slope, height] = GetUndergroundWayGround(level, part);
			if (slope != SLOPE_FLAT || height != level) return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
			auto check = CmdBuriedTrack({}, part, part, requested_type, piece, level, false);
			if (check.Failed()) return check;
			cost.AddCost(check.GetCost());
		}
		const auto &rail = it == _buried_tracks.end() ? new_track : it->second;
		if (rail.IsDepot()) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
		if (!waypoint && rail.label != label) {
			const auto from = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label));
			if (from == INVALID_RAILTYPE) return CMD_ERROR;
			cost.AddCost(RailConvertCost(from, requested_type));
		}
		const auto rt = waypoint ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label)) : requested_type;
		if (rt == INVALID_RAILTYPE) return CMD_ERROR;
		if (spec != nullptr) {
			if (spec->callback_mask.Test(StationCallbackMask::Avail)) {
				const auto avail = GetStationCallback(CBID_STATION_AVAILABILITY, 0, 0, spec, nullptr, INVALID_TILE, rt);
				if (avail != CALLBACK_FAILED && !Convert8bitBooleanCallback(spec->grf_prop.grffile, CBID_STATION_AVAILABILITY, avail)) return CMD_ERROR;
			}
			const uint dx = TileX(part) - TileX(area.tile), dy = TileY(part) - TileY(area.tile);
			const uint row = axis == Axis::X ? dy : dx, col = axis == Axis::X ? dx : dy;
			auto &layout = layouts[row * length + col];
			const uint8_t gfx = (layout & ~1u) + to_underlying(axis);
			StationResolverObject resolver(spec, nullptr, part, rt, CBID_STATION_BUILD_TILE_LAYOUT, GetPlatformInfo(gfx, tracks, length, row, col, false));
			resolver.station_scope.axis = axis;
			resolver.station_scope.deck_layout = gfx;
			const uint16_t result = resolver.ResolveCallback();
			if (result <= UINT8_MAX) layout = result & ~1u;
			if (GetStationTileFlags((layout & ~1u) + to_underlying(axis), spec).Test(StationSpec::TileFlag::Blocked)) return CMD_ERROR;
		}
		if (auto ret = CheckOwnership(static_cast<Owner>(rail.owner)); ret.Failed()) return ret;
		if (rail.uphill != DiagDirection::Invalid || rail.bits != TrackToTrackBits(AxisToTrack(axis)) || rail.signals != 0) return CMD_ERROR;
		if (rail.facility != UINT16_MAX) {
			const StationID id{rail.facility};
			/* Never replace the old depot marker with a normal waypoint layout. Its orders
			 * still reference this ID and would otherwise silently change meaning. */
			const auto *old_waypoint = Waypoint::GetIfValid(id);
			const bool same_kind = waypoint ? old_waypoint != nullptr : Station::IsValidID(id);
			if (!same_kind || (existing != StationID::Invalid() && existing != id)) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
			existing = id;
			replaced_specs.insert(rail.style >> 8);
		} else {
			++added;
		}
		for (const auto &[id, claim] : _underground_reservations.Claims()) {
			const auto matches = [part, level](const auto &step) {
				return step.tile == part && std::min(step.entry_level, step.exit_level) <= level && level <= std::max(step.entry_level, step.exit_level);
			};
			const auto reserved_end = claim.route.begin() + claim.end;
			if (std::any_of(claim.route.begin() + claim.first, reserved_end, matches)) return CommandCost(STR_ERROR_UNDERGROUND_TRACK_RESERVED);
			/* A new passable platform on unchanged rails preserves the planned track beyond the signal.
			 * Otherwise the planned tail is dropped and replanned once the command succeeds. */
			if ((waypoint || it == _buried_tracks.end() || rail.label != label || rail.facility != UINT16_MAX) &&
					std::any_of(reserved_end, claim.route.end(), matches)) {
				affected_reservations.emplace(id, claim.end);
			}
		}
		auto portal = FindLaidTunnelAt(part, level);
		if (portal != INVALID_TILE) portals.insert(portal);
	}
	for (TileIndex portal : portals) {
		auto ret = OpenLaidTunnelForSignals({}, portal);
		if (ret.Failed()) return ret;
	}
	if (!portals.empty() && !Object::CanAllocateItem(2 * portals.size())) return CMD_ERROR;
	Station *st = nullptr;
	Waypoint *wp = nullptr;
	if (waypoint) {
		if (existing != StationID::Invalid()) {
			if (join != StationID::Invalid() && join != existing) return CMD_ERROR;
			wp = Waypoint::Get(existing);
		} else if (join != NEW_STATION) {
			if (join != StationID::Invalid()) {
				wp = Waypoint::GetIfValid(join);
				if (wp == nullptr) return CMD_ERROR;
				if (!_settings_game.station.distant_join_stations) {
					const auto nearby = GetAdjacentBuriedFacilities(area, level, _current_company, true);
					if (std::ranges::find(nearby, join) == nearby.end()) return CMD_ERROR;
				}
			} else if (!adjacent) {
				const auto nearby = GetAdjacentBuriedFacilities(area, level, _current_company, true);
				if (nearby.size() > 1) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
				if (!nearby.empty()) wp = Waypoint::Get(nearby.front());
			}
		}
		if (wp == nullptr && join != NEW_STATION) wp = FindDeletedWaypointCloseTo(area.tile, STR_SV_STNAME_WAYPOINT, _current_company, false);
		if (wp != nullptr) {
			if (wp->bridge_ramp != INVALID_TILE || wp->owner != _current_company || HasBit(wp->waypoint_flags, WPF_ROAD) || (wp->IsInUse() && !wp->facilities.Test(StationFacility::Train))) return CMD_ERROR;
			auto ret = wp->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_TEST);
			if (ret.Failed()) return ret;
		} else if (!Waypoint::CanAllocateItem()) {
			return CommandCost(STR_ERROR_TOO_MANY_STATIONS_LOADING);
		}
		if (AllocateSpecToStation(spec, wp, false) < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);
	} else {
		auto ret = CheckIfAuthorityAllowsNewStation(area.tile, flags);
		if (ret.Failed()) return ret;
		ret = FindJoiningBuriedStation(existing, join, adjacent, area, level, st);
		if (ret.Failed()) return ret;
		if (AllocateSpecToStation(spec, st, false) < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);
		ret = BuildStationPart(&st, flags, false, area, StationNaming::Rail);
		if (ret.Failed()) return ret;
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		BaseStation *facility = st;
		if (waypoint) {
			if (wp == nullptr) {
				wp = Waypoint::Create(area.tile);
				wp->owner = _current_company;
				wp->string_id = STR_SV_STNAME_WAYPOINT;
				wp->build_date = CalTime::CurDate();
				MakeDefaultName(wp);
			} else if (!wp->IsInUse()) {
				wp->xy = area.tile;
			}
			wp->delete_ctr = 0;
			facility = wp;
		}
		facility->buried_levels.insert(level);
		facility->buried_level = *facility->buried_levels.begin();
		if (waypoint) facility->facilities.Set(StationFacility::Train);
		facility->train_station.Add(area.tile);
		facility->train_station.Add(TileAddXY(area.tile, area.w - 1, area.h - 1));
		facility->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_FORCE);
		for (TileIndex portal : portals) OpenLaidTunnelForSignals(flags, portal);
		const int index = AllocateSpecToStation(spec, facility, true);
		for (TileIndex part : area) {
			auto [it, inserted] = _buried_tracks.try_emplace({level, part}, BuriedTrack{part, level, label, static_cast<uint8_t>(TrackToTrackBits(piece)), _current_company.base(), DiagDirection::Invalid});
			auto &rail = it->second;
			const bool new_facility = rail.facility == UINT16_MAX;
			const uint dx = TileX(part) - TileX(area.tile), dy = TileY(part) - TileY(area.tile);
			const uint offset = axis == Axis::X ? dy * length + dx : dx * length + dy;
			rail.style = (index << 8) | (layouts[offset] & ~1u);
			rail.facility = facility->index.base();
			if (!waypoint) rail.label = label;
			if (new_facility) {
				const RailType rt = waypoint ? GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label)) : requested_type;
				RecordBlueprintUndoBuriedRailStation(part, level, waypoint, axis, rt, facility->index, INVALID_TRACK, inserted);
			}
			MarkTileDirtyByTile(part);
			YapfNotifyTrackLayoutChange(part, AxisToTrack(axis));
		}
		for (uint8_t old : replaced_specs) {
			if (old != index) DeallocateSpecFromStation(facility, old);
		}
		Company::Get(_current_company)->infrastructure.station += added;
		if (st != nullptr) {
			RefreshLayeredPlatformLayouts(st, true);
			st->AddFacility(StationFacility::Train, area.tile);
			st->AfterStationTileSetChange(true, StationType::Rail);
		}
		facility->UpdateVirtCoord();
		if (!affected_reservations.empty()) {
			for (const auto &[owner, reserved_end] : affected_reservations) {
				if (!_underground_reservations.DiscardUnreservedSuffix(owner, reserved_end)) continue;
				const auto &claim = _underground_reservations.Claims().at(owner);
				/* An outlet keeps its booked native surface continuation; its next
				 * underground segment is planned again when it approaches one. */
				if (IsBuriedPortalExit(claim.route.back())) {
					_underground_reservations.ClearSuffixDiscarded(owner);
					continue;
				}
				if (Train *train = Train::GetIfValid(owner); train != nullptr) ReplanBuriedSuffix(train, true);
			}
			NotifyBuriedTrackLayoutChange();
		}
		MarkAllViewportMapLandscapesDirty();
		if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
	}
	cost.AddCost((_price[Price::BuildStationRail] + _price[Price::BuildStationRailLength]) * area.w * area.h);
	return cost;
}

CommandCost CmdBuildBuriedRailDepot(DoCommandFlags flags, TileIndex tile, int16_t level, RailType type, DiagDirection dir)
{
	if (!IsValidTile(tile) || !IsValidDiagDirection(dir) || level < -16 || level > _settings_game.construction.map_height_limit ||
			level >= GetTileMaxZ(tile) || !ValParamRailType(type)) return CMD_ERROR;
	const Track piece = DiagDirToDiagTrack(dir);
	const uint32_t label = FlattenNewGRFLabel(GetRailTypeInfo(type)->label);
	auto it = _buried_tracks.find({level, tile});
	Depot *existing = GetBuriedRailDepot(tile, level);
	if (existing == nullptr && !Depot::CanAllocateItem()) return CMD_ERROR;
	if (it != _buried_tracks.end()) {
		const auto &rail = it->second;
		if (auto ret = CheckOwnership(static_cast<Owner>(rail.owner)); ret.Failed()) return ret;
		if (rail.portal_mouth || rail.uphill != DiagDirection::Invalid || rail.label != label ||
				rail.signals != 0 || rail.facility != UINT16_MAX) return CMD_ERROR;
		if (rail.IsDepot()) {
			if (existing == nullptr) return CMD_ERROR;
			if (rail.depot_facing == dir) return CommandCost();
		} else if (rail.bits != TrackToTrackBits(piece)) {
			return CMD_ERROR;
		}
	}
	CommandCost cost(ExpensesType::Construction);
	const BuriedTrack new_track{tile, level, label, static_cast<uint8_t>(TrackToTrackBits(piece)), _current_company.base(), DiagDirection::Invalid};
	const bool existing_tile = it != _buried_tracks.end();
	if (existing_tile) {
		for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
			/* Moving underground vehicles may retain the departure tile as their
			 * hash anchor. Their active and planned route is checked below. */
			if (part->z_pos != level * int(TILE_HEIGHT)) continue;
			if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) ||
					(IsTrainOnBuriedRail(part) && TileVirtXY(part->x_pos, part->y_pos) == tile)) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		}
	}
	if (it == _buried_tracks.end()) {
		const auto [slope, height] = GetUndergroundWayGround(level, tile);
		if (slope != SLOPE_FLAT || height != level) return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
		auto check = CmdBuriedTrack({}, tile, tile, type, piece, level, false);
		if (check.Failed()) return check;
		cost.AddCost(check.GetCost());
	}
	for (const auto &[id, claim] : _underground_reservations.Claims()) {
		const auto matches = [tile, level](const auto &step) {
			return step.tile == tile && std::min(step.entry_level, step.exit_level) <= level && level <= std::max(step.entry_level, step.exit_level);
		};
		const auto reserved_end = claim.route.begin() + claim.end;
		if (std::any_of(claim.route.begin() + claim.first, reserved_end, matches)) return CommandCost(STR_ERROR_UNDERGROUND_TRACK_RESERVED);
		if (std::any_of(reserved_end, claim.route.end(), matches)) return CommandCost(STR_ERROR_UNDERGROUND_PLANNED_ROUTE);
	}
	const TileIndex portal = FindLaidTunnelAt(tile, level);
	if (portal != INVALID_TILE) {
		auto ret = OpenLaidTunnelForSignals({}, portal);
		if (ret.Failed()) return ret;
		if (!Object::CanAllocateItem(2)) return CMD_ERROR;
	}
	if (existing != nullptr) cost.AddCost(_price[Price::ClearDepotTrain]);
	cost.AddCost(_price[Price::BuildDepotTrain]);
	if (!flags.Test(DoCommandFlag::Execute)) return cost;

	if (portal != INVALID_TILE) OpenLaidTunnelForSignals(flags, portal);
	auto &rail = _buried_tracks.try_emplace({level, tile}, new_track).first->second;
	if (existing != nullptr) {
		/* Keep identity, name and orders, just like a rotated surface depot. */
		YapfNotifyTrackLayoutChange(tile, DiagDirToDiagTrack(rail.depot_facing));
		existing->build_date = CalTime::CurDate();
		rail.bits = TrackToTrackBits(piece);
	} else {
		Depot *d = Depot::Create(tile);
		d->buried_level = level;
		rail.depot = d->index.base();
		rail.facility = UINT16_MAX;
		rail.style = 0;
		MakeDefaultName(d);
		SetBlueprintUndoGroupLevel(level);
		RecordBlueprintUndoRailDepot(tile, dir, type);
		if (!existing_tile) RecordBlueprintUndoRailTrack(tile, piece, type);
	}
	rail.depot_facing = dir;
	MarkTileDirtyByTile(tile);
	YapfNotifyTrackLayoutChange(tile, piece);
	NotifyBuriedTrackLayoutChange();
	MarkAllViewportMapLandscapesDirty();
	if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
	return cost;
}

/** Build a per-track platform on buried diagonal rail. */
static CommandCost BuildBuriedDiagonalFacility(DoCommandFlags flags, TileIndex start, TileIndex end, int16_t level, Track track, RailType requested_type, StationID join, bool adjacent);

CommandCost CmdBuriedFacility(DoCommandFlags flags, TileIndex tile, TileIndex end, int16_t level, Axis axis, StationClassID cls_id, uint16_t spec_id, RailType requested_type, StationID join, bool adjacent, Track diagonal_track)
{
	if (diagonal_track != INVALID_TRACK) return BuildBuriedDiagonalFacility(flags, tile, end, level, diagonal_track, requested_type, join, adjacent);
	return BuildBuriedFacility(flags, tile, end, level, axis, cls_id, spec_id, requested_type, join, adjacent);
}

/** Build a per-track platform on buried diagonal rail. */
static CommandCost BuildBuriedDiagonalFacility(DoCommandFlags flags, TileIndex start, TileIndex end, int16_t level, Track track, RailType requested_type, StationID join, bool adjacent)
{
	const auto pieces = GetDiagonalStationDrag(start, end, track);
	if (pieces.empty()) return CommandCost(STR_ERROR_DIAGONAL_STATION_NEEDS_TRACK);
	if (!ValParamRailType(requested_type)) return CMD_ERROR;
	TileArea area;
	for (const auto &piece : pieces) area.Add(piece.tile);
	if (area.w > _settings_game.station.station_spread || area.h > _settings_game.station.station_spread) return CommandCost(STR_ERROR_STATION_TOO_SPREAD_OUT);

	const TrackBits parallel = (TrackToTrackBits(track) & TRACK_BIT_HORZ) != TRACK_BIT_NONE ? TRACK_BIT_HORZ : TRACK_BIT_VERT;
	StationID existing = StationID::Invalid();
	std::vector<RailPlatformPosition> added;
	uint added_tiles = 0;
	for (const auto &p : pieces) {
		/* A ramp visible from the upper slice still cannot carry a flat platform. */
		const auto it = FindBuriedTile(level, p.tile);
		if (it == _buried_tracks.end()) return CommandCost(STR_ERROR_DIAGONAL_STATION_NEEDS_TRACK);
		const BuriedTrack &rail = it->second;
		if (!HasBit(rail.bits, p.GetTrack())) return CommandCost(STR_ERROR_DIAGONAL_STATION_NEEDS_TRACK);
		if (rail.uphill != DiagDirection::Invalid) return CommandCost(STR_UNDERGROUND_GRADE_ERROR);
		if (auto ret = CheckOwnership(static_cast<Owner>(rail.owner)); ret.Failed()) return ret;
		if (rail.IsDepot()) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
		if (rail.facility != UINT16_MAX) {
			const StationID id{rail.facility};
			if (!Station::IsValidID(id) || (existing != StationID::Invalid() && existing != id) ||
					rail.platform_bits == 0 || (rail.platform_bits & ~parallel) != 0) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
			existing = id;
			if (HasBit(rail.platform_bits, p.GetTrack())) continue;
		} else {
			++added_tiles;
		}
		if ((rail.signals & TrackToTrackdirBits(p.GetTrack())) != 0) return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
		for (const auto &[id, claim] : _underground_reservations.Claims()) {
			const UndergroundRouteStep selected{p.tile, p.td, level, level};
			if (std::any_of(claim.route.begin() + claim.first, claim.route.end(), [&](const auto &step) { return step.ConflictsWith(selected); })) {
				return CommandCost(STR_ERROR_UNDERGROUND_TRACK_RESERVED);
			}
		}
		added.push_back(p);
	}
	if (added.empty()) return CommandCost(STR_ERROR_ALREADY_BUILT);

	Station *st = nullptr;
	auto ret = FindJoiningBuriedStation(existing, join, adjacent, area, level, st, pieces);
	if (ret.Failed()) return ret;
	/* No surface tile is modified. */
	ret = BuildStationPart(&st, flags, false, area, StationNaming::Rail);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		for (const auto &p : added) {
			auto &rail = _buried_tracks.at({level, p.tile});
			rail.facility = st->index.base();
			rail.platform_bits |= TrackToTrackBits(p.GetTrack());
			const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail.label));
			RecordBlueprintUndoBuriedRailStation(p.tile, level, false, Axis::X, rt, st->index, p.GetTrack(), false);
			st->train_station.Add(p.tile);
			DirtyBuriedPlatformPiece(p.tile, p.GetTrack());
		}
		st->AddFacility(StationFacility::Train, start);
		Company::Get(st->owner)->infrastructure.station += added_tiles;
		st->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_TRY);
		st->buried_levels.insert(level);
		st->buried_level = *st->buried_levels.begin();
		st->MarkTilesDirty(false);
		st->AfterStationTileSetChange(true, StationType::Rail);
		ZoningMarkDirtyStationCoverageArea(st);
		MarkAllViewportMapLandscapesDirty();
	}
	return CommandCost(ExpensesType::Construction, (_price[Price::BuildStationRail] + _price[Price::BuildStationRailLength]) * static_cast<int>(added.size()));
}

/** Update the common waypoint bounds after changing the deck tiles. */
static void UpdateBridgeWaypointExtent(Waypoint &wp)
{
	wp.rect.MakeEmpty();
	if (wp.bridge_waypoint_tiles.empty()) {
		wp.train_station.Clear();
		wp.facilities.Reset(StationFacility::Train);
		DeleteStationIfEmpty(&wp);
	} else {
		wp.train_station = TileArea(wp.bridge_waypoint_tiles.front(), wp.bridge_waypoint_tiles.back());
		wp.rect.BeforeAddRect(wp.train_station.tile, wp.train_station.w, wp.train_station.h, StationRect::ADD_FORCE);
		wp.facilities.Set(StationFacility::Train);
		if (!wp.train_station.Contains(wp.xy)) wp.xy = wp.bridge_waypoint_tiles.front();
		wp.IndexBridgeWaypoint(true);
	}
	wp.delete_ctr = 0;
	wp.UpdateVirtCoord();
	SetWindowClassesDirty(WindowClass::VehicleOrders);
}

static CommandCost BuildOrRemoveBridgeWaypoint(DoCommandFlags flags, TileIndex ramp, TileIndex tile, uint8_t length, bool remove,
		StationID join, bool adjacent, StationClassID spec_class, uint16_t spec_type)
{
	const TileIndex other = GetOtherBridgeEnd(ramp);
	const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(ramp));
	const TileIndexDiff step = TileOffsByAxis(axis);
	if (length == 0 || (!remove && length > _settings_game.station.station_spread) || !IsBridgeAbove(tile) ||
			length > DistanceManhattan(tile, other)) return CMD_ERROR;
	const TileArea area(tile, axis == Axis::X ? length : 1, axis == Axis::Y ? length : 1);
	if (TileAddWrap(tile, area.w - 1, area.h - 1) == INVALID_TILE) return CMD_ERROR;

	StationID existing = StationID::Invalid();
	std::set<StationID> affected;
	uint changed = 0;
	for (TileIndex part : area) {
		if (!IsBridgeAbove(part) || GetNorthernBridgeEnd(part) != ramp) return CMD_ERROR;
		auto *wp = GetBridgeWaypoint(part);
		if (remove) {
			if (wp == nullptr) continue;
			affected.insert(wp->index);
			++changed;
		} else {
			if (GetBridgePlatform(part) != nullptr) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
			if (wp == nullptr) {
				++changed;
				continue;
			}
			if (existing != StationID::Invalid() && existing != wp->index) return CommandCost(STR_ERROR_WAYPOINT_ADJOINS_MORE_THAN_ONE_EXISTING);
			existing = wp->index;
		}
	}

	if (auto free = TunnelBridgeIsFree(ramp, other); free.Failed()) return free;
	if (HasAcrossBridgeReservation(ramp) || HasAcrossBridgeReservation(other)) return CMD_ERROR;

	if (remove) {
		if (affected.empty()) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);
		if (flags.Test(DoCommandFlag::Execute)) {
			for (StationID id : affected) {
				auto *wp = Waypoint::Get(id);
				wp->IndexBridgeWaypoint(false);
				const auto first = std::ranges::lower_bound(wp->bridge_waypoint_tiles, tile);
				const auto last = std::ranges::upper_bound(wp->bridge_waypoint_tiles, tile + (length - 1) * step);
				auto first_style = wp->bridge_waypoint_styles.begin() + (first - wp->bridge_waypoint_tiles.begin());
				auto last_style = first_style + (last - first);
				std::set<uint8_t> old_specs;
				for (auto it = first_style; it != last_style; ++it) old_specs.insert(*it >> 8);
				wp->bridge_waypoint_styles.erase(first_style, last_style);
				wp->bridge_waypoint_tiles.erase(first, last);
				UpdateBridgeWaypointExtent(*wp);
				for (uint8_t index : old_specs) DeallocateSpecFromStation(wp, index);
			}
			Company::Get(_current_company)->infrastructure.station -= changed;
		}
	} else {
		const auto *cls = StationClass::Get(spec_class);
		if (spec_type >= cls->GetSpecCount()) return CMD_ERROR;
		const auto *spec = cls->GetSpec(spec_type);
		const bool reuse = join != NEW_STATION;
		if (!reuse) join = StationID::Invalid();
		const auto eligible = [ramp](const Waypoint *wp) {
			return wp != nullptr && wp->bridge_ramp == ramp && wp->owner == _current_company;
		};
		if (join != StationID::Invalid() && (!_settings_game.station.distant_join_stations || !eligible(Waypoint::GetIfValid(join)))) return CMD_ERROR;

		Waypoint *wp = nullptr;
		auto result = FindJoiningBaseStation<Waypoint>(existing, join, adjacent, area, &wp,
				STR_ERROR_MUST_REMOVE_RAILWAYPOINT_FIRST, eligible, ramp);
		if (result.Failed()) return result;
		if (wp != nullptr && join != StationID::Invalid() && wp->index != join) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAYPOINT_FIRST);
		if (wp == nullptr && reuse) wp = FindDeletedWaypointCloseTo(tile + (length / 2) * step, STR_SV_STNAME_WAYPOINT, _current_company, false, ramp);
		if (wp == nullptr) {
			if (!Waypoint::CanAllocateItem()) return CommandCost(STR_ERROR_TOO_MANY_STATIONS_LOADING);
		} else {
			result = wp->rect.BeforeAddRect(tile, area.w, area.h, StationRect::ADD_TEST);
			if (result.Failed()) return result;
		}

		if (AllocateSpecToStation(spec, wp, false) < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);
		TempBufferST<uint8_t> layouts(length);
		if (spec == nullptr) {
			memset(layouts, 0, length);
		} else {
			const RailType railtype = GetRailType(ramp);
			GetStationLayout(layouts, 1, length, spec);
			for (uint i = 0; i < length; ++i) {
				const StationGfx gfx = (layouts[i] & ~1u) + to_underlying(axis);
				const uint32_t info = GetPlatformInfo(gfx, 1, length, 0, i, false);
				StationResolverObject object(spec, nullptr, tile + i * step, railtype, CBID_STATION_BUILD_TILE_LAYOUT, info);
				object.station_scope.axis = axis;
				object.station_scope.deck_layout = gfx;
				const uint16_t layout = object.ResolveCallback();
				if (layout <= UINT8_MAX) layouts[i] = layout & ~1u;
				if (GetStationTileFlags((layouts[i] & ~1u) + to_underlying(axis), spec).Test(StationSpec::TileFlag::Blocked)) return CMD_ERROR;
			}
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			if (wp == nullptr) {
				wp = Waypoint::Create(tile);
				wp->bridge_ramp = ramp;
				wp->owner = _current_company;
				wp->string_id = STR_SV_STNAME_WAYPOINT;
				MakeDefaultName(wp);
			} else {
				wp->IndexBridgeWaypoint(false);
			}

			const int index = AllocateSpecToStation(spec, wp, true);
			std::set<uint8_t> old_specs;
			for (uint i = 0; i < length; ++i) {
				const TileIndex part = tile + i * step;
				auto it = std::ranges::lower_bound(wp->bridge_waypoint_tiles, part);
				auto style = wp->bridge_waypoint_styles.begin() + (it - wp->bridge_waypoint_tiles.begin());
				const uint16_t value = (index << 8) | layouts[i];
				if (it != wp->bridge_waypoint_tiles.end() && *it == part) {
					old_specs.insert(*style >> 8);
					*style = value;
				} else {
					wp->bridge_waypoint_tiles.insert(it, part);
					wp->bridge_waypoint_styles.insert(style, value);
				}
			}
			wp->build_date = CalTime::CurDate();
			UpdateBridgeWaypointExtent(*wp);
			for (uint8_t old : old_specs) DeallocateSpecFromStation(wp, old);
			Company::Get(_current_company)->infrastructure.station += changed;
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		for (TileIndex part : area) MarkTileDirtyByTile(part, {}, GetBridgeHeight(ramp) - TileHeight(part));
		DirtyCompanyInfrastructureWindows(_current_company);
		YapfNotifyTrackLayoutChange(ramp, AxisToTrack(axis));
	}
	return CommandCost(ExpensesType::Construction, _price[remove ? Price::ClearWaypointRail : Price::BuildWaypointRail] * (remove ? changed : length));
}

/** The bridge keeps its track and reservations. The station owns only the deck platform. */
CommandCost CmdBridgePlatform(DoCommandFlags flags, TileIndex tile, uint8_t length, bool remove, StationID join, bool adjacent, StationClassID spec_class, uint16_t spec_type, uint8_t tracks)
{
	if (!IsValidTile(tile)) return CMD_ERROR;
	const bool from_ramp = IsRailBridgeHeadTile(tile) && !IsBridgeAbove(tile);
	if (!from_ramp && !IsBridgeAbove(tile)) return CMD_ERROR;
	TileIndex ramp = from_ramp ? std::min(tile, GetOtherBridgeEnd(tile)) : GetNorthernBridgeEnd(tile);
	TileIndex other = GetOtherBridgeEnd(ramp);
	if (GetTunnelBridgeTransportType(ramp) != TransportType::Rail) return CMD_ERROR;
	auto owner = CheckTileOwnership(ramp);
	if (owner.Failed()) return owner;
	const Axis axis = DiagDirToAxis(GetTunnelBridgeDirection(ramp));
	if (from_ramp && !remove) {
		if (length == 0 || DistanceManhattan(ramp, other) <= length) return CMD_ERROR;
		tile = tile == ramp ? ramp + TileOffsByAxis(axis) : other - TileOffsByAxis(axis) * length;
	}
	if (tracks == 0 || (remove && tracks != 1) || (!remove && tracks > _settings_game.station.station_spread)) return CMD_ERROR;
	const bool waypoint_class = spec_class.base() < StationClass::GetClassCount() &&
			IsWaypointClass(*StationClass::Get(spec_class));
	if (waypoint_class) {
		if (tracks != 1 || (remove && from_ramp)) return CMD_ERROR;
		return BuildOrRemoveBridgeWaypoint(flags, ramp, tile, length, remove, join, adjacent, spec_class, spec_type);
	}
	Station *st = GetBridgePlatform(tile);
	if (remove) {
		if (from_ramp || st == nullptr || length == 0) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);
		const auto platform = GetBridgePlatformArea(tile, st);
		if (DistanceManhattan(platform.tile, tile) + length > std::max(platform.w, platform.h)) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);
	} else {
		if (length == 0 || length > _settings_game.station.station_spread) return CMD_ERROR;
		if (DistanceManhattan(tile, other) < length) return CMD_ERROR;
		auto authority = CheckIfAuthorityAllowsNewStation(tile, flags);
		if (authority.Failed()) return authority;
	}
	TileArea area(tile, axis == Axis::X ? length : tracks, axis == Axis::Y ? length : tracks);
	if (TileAddWrap(tile, area.w - 1, area.h - 1) == INVALID_TILE) return CMD_ERROR;
	std::vector<TileIndex> ramps;
	StationID existing = StationID::Invalid();
	uint added = 0;
	if (!remove) {
		for (TileIndex part : area) {
			if (GetBridgeWaypoint(part) != nullptr) return CMD_ERROR;
			const Station *platform = GetBridgePlatform(part);
			if (platform == nullptr) {
				++added;
				continue;
			}
			if (existing != StationID::Invalid() && existing != platform->index) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
			existing = platform->index;
		}
	}
	for (uint row = 0; row < tracks; ++row) {
		TileIndex start = tile + TileOffsByAxis(OtherAxis(axis)) * row;
		if (!IsBridgeAbove(start) || GetBridgeAxis(start) != axis) return CMD_ERROR;
		const TileIndex north = GetNorthernBridgeEnd(start), south = GetOtherBridgeEnd(north);
		if (GetTunnelBridgeTransportType(north) != TransportType::Rail || DistanceManhattan(start, south) < length) return CMD_ERROR;
		if (GetBridgeHeight(north) != GetBridgeHeight(ramp)) return CommandCost(STR_ERROR_BRIDGEHEADS_NOT_SAME_HEIGHT);
		auto owned = CheckTileOwnership(north);
		if (owned.Failed()) return owned;
		auto free = TunnelBridgeIsFree(north, south);
		if (free.Failed()) return free;
		if ((remove || added != 0) && (HasAcrossBridgeReservation(north) || HasAcrossBridgeReservation(south))) return CMD_ERROR;
		ramps.push_back(north);
	}
	const StationSpec *spec = nullptr;
	std::vector<uint8_t> layouts;
	if (!remove) {
		if (spec_class.base() >= StationClass::GetClassCount()) return CMD_ERROR;
		const auto *cls = StationClass::Get(spec_class);
		if (IsWaypointClass(*cls) || spec_type >= cls->GetSpecCount()) return CMD_ERROR;
		spec = cls->GetSpec(spec_type);
		if (spec != nullptr) {
			if (HasBit(spec->disallowed_platforms, std::min<int>(tracks - 1, 7))) return CommandCost(STR_ERROR_STATION_DISALLOWED_NUMBER_TRACKS);
			if (HasBit(spec->disallowed_lengths, std::min<int>(length - 1, 7))) return CommandCost(STR_ERROR_STATION_DISALLOWED_LENGTH);
			if (spec->callback_mask.Test(StationCallbackMask::Avail)) {
				auto available = GetStationCallback(CBID_STATION_AVAILABILITY, 0, 0, spec, nullptr, INVALID_TILE, GetRailType(ramp));
				if (available != CALLBACK_FAILED && !Convert8bitBooleanCallback(spec->grf_prop.grffile, CBID_STATION_AVAILABILITY, available)) return CMD_ERROR;
			}
		}
		layouts.resize(tracks * length);
		GetStationLayout(layouts.data(), tracks, length, spec);
		if (spec != nullptr) {
			for (uint row = 0; row < tracks; ++row) {
				const TileIndex first = tile + TileOffsByAxis(OtherAxis(axis)) * row;
				const RailType rt = GetRailType(ramps[row]);
				for (uint col = 0; col < length; ++col) {
					auto &layout = layouts[row * length + col];
					layout &= ~1u;
					uint8_t gfx = layout + to_underlying(axis);
					const uint32_t info = GetPlatformInfo(gfx, tracks, length, row, col, false);
					StationResolverObject object(spec, nullptr, first + TileOffsByAxis(axis) * col, rt, CBID_STATION_BUILD_TILE_LAYOUT, info);
					object.station_scope.axis = axis;
					object.station_scope.deck_layout = gfx;
					const uint16_t result = object.ResolveCallback();
					if (result <= UINT8_MAX) layout = result & ~1u;
					if (GetStationTileFlags(layout + to_underlying(axis), spec).Test(StationSpec::TileFlag::Blocked)) return CMD_ERROR;
				}
			}
		}
		if (!CanJoinBridgeStation(area, join)) return CMD_ERROR;
		st = nullptr;
		CommandCost ret = FindJoiningStation(existing, join, adjacent, area, &st);
		if (ret.Failed()) return ret;
		if (AllocateSpecToStation(spec, st, false) < 0) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);
		ret = BuildStationPart(&st, flags, false, area, StationNaming::Rail);
		if (ret.Failed()) return ret;
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		if (remove) {
			RemoveRailBridgePlatform(st, area);
		} else {
			std::vector<uint> previous_signal_counts;
			if (added != 0) {
				for (TileIndex north : ramps) previous_signal_counts.push_back(GetTunnelBridgeSignalSimulationSignalCount(north, GetOtherBridgeEnd(north)));
				if (st->platform_bridge != INVALID_TILE) st->IndexBridgePlatform(false);
			}
			const int index = AllocateSpecToStation(spec, st, true);
			std::set<uint8_t> replaced_specs;
			for (TileIndex part : area) {
				const uint dx = TileX(part) - TileX(tile), dy = TileY(part) - TileY(tile);
				const size_t offset = axis == Axis::X ? dy * length + dx : dx * length + dy;
				auto it = std::lower_bound(st->bridge_platform_tiles.begin(), st->bridge_platform_tiles.end(), part);
				auto style = st->bridge_platform_styles.begin() + (it - st->bridge_platform_tiles.begin());
				const uint16_t new_style = (index << 8) | layouts[offset];
				if (it != st->bridge_platform_tiles.end() && *it == part) {
					replaced_specs.insert(*style >> 8);
					*style = new_style;
					continue;
				}
				st->bridge_platform_styles.insert(style, new_style);
				st->bridge_platform_tiles.insert(it, part);
				st->train_station.Add(part);
			}
			RefreshLayeredPlatformLayouts(st, false);
			for (uint8_t old : replaced_specs) DeallocateSpecFromStation(st, old);
			if (added != 0) {
				st->platform_bridge = GetNorthernBridgeEnd(st->bridge_platform_tiles.front());
				st->AddFacility(StationFacility::Train, tile);
				st->rect.BeforeAddRect(tile, area.w, area.h, StationRect::ADD_FORCE);
				st->IndexBridgePlatform(true);
				Company::Get(st->owner)->infrastructure.station += added;
				st->AfterStationTileSetChange(true, StationType::Rail);
				for (TileIndex part : area) ClearBridgeMiddleSignalsAtPlatform(GetNorthernBridgeEnd(part), part);
				for (size_t i = 0; i < ramps.size(); ++i) {
					const TileIndex north = ramps[i];
					UpdateBridgeSignalsAfterPlatformChange(north, GetOtherBridgeEnd(north), previous_signal_counts[i]);
					YapfNotifyTrackLayoutChange(north, AxisToTrack(axis));
				}
			}
			for (TileIndex t : area) MarkTileDirtyByTile(t);
		}
	}
	return CommandCost(ExpensesType::Construction, (remove ? _price[Price::ClearStationRail] :
			_price[Price::BuildStationRail] + _price[Price::BuildStationRailLength]) * area.w * area.h);
}

/**
 * Build rail station
 * @param flags operation to perform
 * @param tile_org northern most position of station dragging/placement
 * @param rt railtype
 * @param axis orientation (Axis)
 * @param numtracks number of tracks
 * @param plat_len platform length
 * @param spec_class custom station class
 * @param spec_index custom station id
 * @param station_to_join station ID to join (NEW_STATION if build new one)
 * @param adjacent allow stations directly adjacent to other stations.
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildRailStation(DoCommandFlags flags, TileIndex tile_org, RailType rt, Axis axis, uint8_t numtracks, uint8_t plat_len, StationClassID spec_class, uint16_t spec_index, StationID station_to_join, bool adjacent)
{
	/* Does the authority allow this? */
	CommandCost ret = CheckIfAuthorityAllowsNewStation(tile_org, flags);
	if (ret.Failed()) return ret;

	if (!ValParamRailType(rt) || !IsValidAxis(axis)) return CMD_ERROR;

	/* Check if the given station class is valid */
	if (spec_class.base() >= StationClass::GetClassCount()) return CMD_ERROR;
	const StationClass *cls = StationClass::Get(spec_class);
	if (IsWaypointClass(*cls)) return CMD_ERROR;
	if (spec_index >= cls->GetSpecCount()) return CMD_ERROR;
	if (plat_len == 0 || numtracks == 0) return CMD_ERROR;

	int w_org, h_org;
	if (axis == Axis::X) {
		w_org = plat_len;
		h_org = numtracks;
	} else {
		h_org = plat_len;
		w_org = numtracks;
	}

	/* Check if the first tile and the last tile are valid */
	if (!IsValidTile(tile_org) || TileAddWrap(tile_org, w_org - 1, h_org - 1) == INVALID_TILE) return CMD_ERROR;

	bool reuse = (station_to_join != NEW_STATION);
	if (!reuse) station_to_join = StationID::Invalid();
	bool distant_join = (station_to_join != StationID::Invalid());

	if (h_org > _settings_game.station.station_spread || w_org > _settings_game.station.station_spread) return CMD_ERROR;

	/* these values are those that will be stored in train_tile and station_platforms */
	TileArea new_location(tile_org, w_org, h_org);
	if (distant_join && (!Station::IsValidID(station_to_join) ||
			(!_settings_game.station.distant_join_stations && !HasRailStationInArea(new_location, station_to_join)))) return CMD_ERROR;

	/* Make sure the area below consists of clear tiles. (OR tiles belonging to a certain rail station) */
	StationID est = StationID::Invalid();
	std::vector<Train *> affected_vehicles;

	const StationSpec *statspec = StationClass::Get(spec_class)->GetSpec(spec_index);

	TileIndexDiff tile_delta = TileOffsByAxis(axis); // offset to go to the next platform tile
	TileIndexDiff track_delta = TileOffsByAxis(OtherAxis(axis)); // offset to go to the next track
	TempBufferST<uint8_t> layout_buffer(numtracks * plat_len);
	GetStationLayout(layout_buffer, numtracks, plat_len, statspec);

	{
		TileIndex tile_track = tile_org;
		uint8_t *check_layout_ptr = layout_buffer;
		for (uint i = 0; i < numtracks; i++) {
			TileIndex tile = tile_track;
			for (uint j = 0; j < plat_len; j++) {
				uint8_t &layout = *check_layout_ptr++;
				if (statspec == nullptr && IsBridgeAbove(tile) && GetBridgePlatform(tile) != nullptr) {
					/* Use the uncovered base-game platform where a station occupies the deck. */
					layout = 0;
				}
				CommandCost ret = IsRailStationBridgeAboveOk(tile, statspec, StationType::Rail, (layout & ~1) | to_underlying(axis));
				if (ret.Failed()) {
					return ret.GetErrorMessage() == INVALID_STRING_ID ? CommandCost(STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST) : ret;
				}
				tile += tile_delta;
			}
			tile_track += track_delta;
		}
	}

	/* Clear the land below the station. */
	CommandCost cost = CheckFlatLandRailStation(new_location, flags, axis, &est, rt, affected_vehicles, spec_class, spec_index, plat_len, numtracks);
	if (cost.Failed()) return cost;
	/* Add construction expenses. */
	cost.AddCost((numtracks * _price[Price::BuildStationRail] + _price[Price::BuildStationRailLength]) * plat_len);
	cost.AddCost(numtracks * plat_len * RailBuildCost(rt));

	Station *st = nullptr;
	ret = FindJoiningStation(est, station_to_join, adjacent, new_location, &st);
	if (ret.Failed()) return ret;

	ret = BuildStationPart(&st, flags, reuse, new_location, StationNaming::Rail);
	if (ret.Failed()) return ret;

	if (st != nullptr && !st->train_station.IsEmpty()) {
		ret = CanExpandRailStation(st, new_location);
		if (ret.Failed()) return ret;
	}

	/* Check if we can allocate a custom stationspec to this station */
	int specindex = AllocateSpecToStation(statspec, st, flags.Test(DoCommandFlag::Execute));
	if (specindex == -1) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);

	if (statspec != nullptr) {
		/* Perform NewStation checks */

		/* Check if the station size is permitted */
		if (HasBit(statspec->disallowed_platforms, std::min(numtracks - 1, 7))) return CommandCost(STR_ERROR_STATION_DISALLOWED_NUMBER_TRACKS);
		if (HasBit(statspec->disallowed_lengths, std::min(plat_len - 1, 7))) return CommandCost(STR_ERROR_STATION_DISALLOWED_LENGTH);

		/* Check if the station is buildable */
		if (statspec->callback_mask.Test(StationCallbackMask::Avail)) {
			uint16_t cb_res = GetStationCallback(CBID_STATION_AVAILABILITY, 0, 0, statspec, nullptr, INVALID_TILE, rt);
			if (cb_res != CALLBACK_FAILED && !Convert8bitBooleanCallback(statspec->grf_prop.grffile, CBID_STATION_AVAILABILITY, cb_res)) return CMD_ERROR;
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		st->train_station = new_location;
		st->AddFacility(StationFacility::Train, new_location.tile);

		st->rect.BeforeAddRect(tile_org, w_org, h_org, StationRect::ADD_TRY);

		if (statspec != nullptr) {
			/* Include this station spec's animation trigger bitmask
			 * in the station's cached copy. */
			st->cached_anim_triggers.Set(statspec->animation.triggers);
		}

		Track track = AxisToTrack(axis);

		uint8_t numtracks_orig = numtracks;

		Company *c = Company::Get(st->owner);
		TileIndex tile_track = tile_org;
		uint8_t *layout_ptr = layout_buffer;
		do {
			TileIndex tile = tile_track;
			int w = plat_len;
			do {
				uint8_t layout = *layout_ptr++;
				if (IsRailStationTile(tile) && HasStationReservation(tile)) {
					/* Check for trains having a reservation for this tile. */
					Train *v = GetTrainForReservation(tile, AxisToTrack(GetRailStationAxis(tile)));
					if (v != nullptr) {
						affected_vehicles.push_back(v);
						/* Not necessary to call CheckTrainReservationPreventsTrackModification as that is done by CheckFlatLandRailStation */
						FreeTrainReservation(v);
					}
				}

				/* Railtype can change when overbuilding. */
				if (IsRailStationTile(tile)) {
					if (!IsStationTileBlocked(tile)) c->infrastructure.rail[GetRailType(tile)]--;
					c->infrastructure.station--;
				}

				/* Remove animation if overbuilding */
				DeleteAnimatedTile(tile);
				uint8_t old_specindex = HasStationTileRail(tile) ? GetCustomStationSpecIndex(tile) : 0;

				/* An undo puts the platform's track back rather than clearing the
				 * tile outright, so note whether this tile had none of its own:
				 * only then may that track be removed along with the station. */
				bool undo_had_track = IsPlainRailTile(tile) && HasTrack(tile, track);

				MakeRailStation(tile, st->owner, st->index, axis, layout & ~1, rt);
				RecordBlueprintUndoStationTile(tile, false, axis, rt);
				if (!undo_had_track) RecordBlueprintUndoRailTrack(tile, track, rt);
				/* Free the spec if we overbuild something */
				if (old_specindex != specindex) DeallocateSpecFromStation(st, old_specindex);
				if (statspec == nullptr) DeleteNewGRFInspectWindow(GrfSpecFeature::Stations, tile.base());

				SetCustomStationSpecIndex(tile, specindex);
				SetStationTileRandomBits(tile, GB(Random(), 0, 4));
				SetAnimationFrame(tile, 0);

				if (statspec != nullptr) {
					uint32_t platinfo = GetPlatformInfo(GetStationGfx(tile), numtracks_orig, plat_len, numtracks_orig - numtracks, plat_len - w, false);

					/* As the station is not yet completely finished, the station does not yet exist. */
					uint16_t callback = GetStationCallback(CBID_STATION_BUILD_TILE_LAYOUT, platinfo, 0, statspec, nullptr, tile, rt);
					if (callback != CALLBACK_FAILED) {
						if (callback <= UINT8_MAX) {
							SetStationGfx(tile, (callback & ~1) + to_underlying(axis));
						} else {
							ErrorUnknownCallbackResult(statspec->grf_prop.grfid, CBID_STATION_BUILD_TILE_LAYOUT, callback);
						}
					}

					/* Trigger station animation -- after building? */
					TriggerStationAnimation(st, tile, StationAnimationTrigger::Built);
				}

				SetRailStationTileFlags(tile, statspec);

				if (!IsStationTileBlocked(tile)) c->infrastructure.rail[rt]++;
				c->infrastructure.station++;

				tile += tile_delta;
			} while (--w);
			AddTrackToSignalBuffer(tile_track, track, _current_company);
			YapfNotifyTrackLayoutChange(tile_track, track);
			tile_track += track_delta;
		} while (--numtracks);

		for (uint i = 0; i < affected_vehicles.size(); ++i) {
			/* Restore reservations of trains. */
			RestoreTrainReservation(affected_vehicles[i]);
		}

		/* Check whether we need to expand the reservation of trains already on the station. */
		TileArea update_reservation_area;
		if (axis == Axis::X) {
			update_reservation_area = TileArea(tile_org, 1, numtracks_orig);
		} else {
			update_reservation_area = TileArea(tile_org, numtracks_orig, 1);
		}

		for (TileIndex tile : update_reservation_area) {
			/* Don't even try to make eye candy parts reserved. */
			if (IsStationTileBlocked(tile)) continue;

			DiagDirection dir = AxisToDiagDir(axis);
			TileIndexDiff tile_offset = TileOffsByDiagDir(dir);
			TileIndex platform_begin = tile;
			TileIndex platform_end = tile;

			/* We can only account for tiles that are reachable from this tile, so ignore primarily blocked tiles while finding the platform begin and end. */
			for (TileIndex next_tile = platform_begin - tile_offset; IsCompatibleTrainStationTile(next_tile, platform_begin); next_tile -= tile_offset) {
				platform_begin = next_tile;
			}
			for (TileIndex next_tile = platform_end + tile_offset; IsCompatibleTrainStationTile(next_tile, platform_end); next_tile += tile_offset) {
				platform_end = next_tile;
			}

			/* If there is at least on reservation on the platform, we reserve the whole platform. */
			bool reservation = false;
			for (TileIndex t = platform_begin; !reservation && t <= platform_end; t += tile_offset) {
				reservation = HasStationReservation(t);
			}

			if (reservation) {
				SetRailStationPlatformReservation(platform_begin, DiagDirToDiagTrackdir(dir), true);
			}
		}

		st->MarkTilesDirty(false);
		st->AfterStationTileSetChange(true, StationType::Rail);
		ZoningMarkDirtyStationCoverageArea(st);
	}

	return cost;
}

/** Follow the selected straight rail drag, preserving the offset of the first rail piece. */
std::vector<RailPlatformPosition> GetDiagonalStationDrag(TileIndex start, TileIndex end, Track track)
{
	if (!IsValidTile(start) || !IsValidTile(end) || !IsValidTrack(track) || IsDiagonalTrack(track)) return {};
	Trackdir td = TrackToTrackdir(track);
	if (ValidateAutoDrag(&td, start, end).Failed()) return {};

	std::vector<RailPlatformPosition> pieces;
	for (RailPlatformPosition p{start, td}; IsValidTile(p.tile); p = p.Next()) {
		pieces.push_back(p);
		if (p.tile == end) return pieces;
	}
	return {};
}

/** Signal data that survives a change between railway and station tile layouts. */
struct PlatformSideSignal {
	Track track = INVALID_TRACK;
	uint present;
	uint states;
	SignalType type;
	SignalVariant variant;
	uint8_t style;
	uint8_t aspect;
	bool reserve_through;
	bool special;
	bool restricted;

	PlatformSideSignal(TileIndex tile, TrackBits tracks)
	{
		if (!HasSignals(tile)) return;
		for (Track candidate : SetTrackBitIterator(tracks)) {
			if (!HasSignalOnTrack(tile, candidate)) continue;
			this->track = candidate;
			this->present = GetPresentSignals(tile) & SignalOnTrack(candidate);
			this->states = GetSignalStates(tile) & this->present;
			this->type = GetSignalType(tile, candidate);
			this->variant = GetSignalVariant(tile, candidate);
			this->style = GetSignalStyle(tile, candidate);
			this->aspect = GetSignalAspect(tile, candidate);
			this->reserve_through = GetSignalAlwaysReserveThrough(tile, candidate);
			this->special = GetSignalSpecialPropagationFlag(tile, candidate);
			this->restricted = IsRestrictedSignal(tile);
			break;
		}
	}

	void Restore(TileIndex tile) const
	{
		if (this->track == INVALID_TRACK) return;
		SetHasSignals(tile, true);
		SetPresentSignals(tile, this->present);
		SetSignalStates(tile, this->states);
		SetSignalType(tile, this->track, this->type);
		SetSignalVariant(tile, this->track, this->variant);
		SetSignalStyle(tile, this->track, this->style);
		SetSignalAspect(tile, this->track, this->aspect);
		SetSignalAlwaysReserveThrough(tile, this->track, this->reserve_through);
		SetSignalSpecialPropagationFlag(tile, this->track, this->special);
		SetRestrictedSignal(tile, this->restricted);
		AddTrackToSignalBuffer(tile, this->track, GetTileOwner(tile));
		YapfNotifyTrackLayoutChange(tile, this->track);
	}
};

/** Refresh the changed rail and the end caps of both neighbours on this lane. */
static void RefreshDiagonalRailPlatform(RailPlatformPosition p, Owner owner)
{
	MarkTileDirtyByTile(p.tile);
	for (auto neighbour : {p.Next(), p.Reverse().Next()}) {
		if (neighbour.IsPlatform()) MarkTileDirtyByTile(neighbour.tile);
	}
	AddTrackToSignalBuffer(p.tile, p.GetTrack(), owner);
	YapfNotifyTrackLayoutChange(p.tile, p.GetTrack());
}

static CommandCost CollectPlatformReservation(RailPlatformPosition p, std::vector<Train *> &affected)
{
	if (!HasBit(GetReservedTrackbits(p.tile), p.GetTrack())) return CommandCost();
	Train *train = GetTrainForReservation(p.tile, p.GetTrack());
	if (train == nullptr || include(affected, train)) return CommandCost();
	return CheckTrainReservationPreventsTrackModification(train);
}

/** Build the standard double-sided platform on one already laid straight rail track. */
CommandCost CmdBuildDiagonalRailStation(DoCommandFlags flags, TileIndex start, TileIndex end, Track track, StationID station_to_join, bool adjacent)
{
	const auto pieces = GetDiagonalStationDrag(start, end, track);
	if (pieces.empty()) return CMD_ERROR;
	const TileArea area(start, end);
	if (area.w > _settings_game.station.station_spread || area.h > _settings_game.station.station_spread) return CommandCost(STR_ERROR_STATION_TOO_SPREAD_OUT);

	const bool reuse = station_to_join != NEW_STATION;
	if (!reuse) station_to_join = StationID::Invalid();
	if (station_to_join != StationID::Invalid()) {
		if (!Station::IsValidID(station_to_join)) return CMD_ERROR;
		if (!_settings_game.station.distant_join_stations && std::ranges::none_of(pieces, [station_to_join](RailPlatformPosition p) {
			return HasRailStationInArea(TileArea(p.tile, 1, 1), station_to_join);
		})) return CMD_ERROR;
	}
	CommandCost ret = CheckIfAuthorityAllowsNewStation(area.tile, flags);
	if (ret.Failed()) return ret;

	const TrackBits parallel = (TrackToTrackBits(track) & TRACK_BIT_HORZ) != TRACK_BIT_NONE ? TRACK_BIT_HORZ : TRACK_BIT_VERT;
	std::optional<int> height;
	StationID existing = StationID::Invalid();
	std::vector<Train *> affected;
	Money price = 0;
	for (auto p : pieces) {
		const bool station = IsDiagonalRailStationTile(p.tile);
		if (!station && !IsPlainRailTile(p.tile)) return CommandCost(STR_ERROR_DIAGONAL_STATION_NEEDS_TRACK);
		ret = CheckTileOwnership(p.tile);
		if (ret.Failed()) return ret;
		if (HasSignalOnTrack(p.tile, p.GetTrack())) return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
		const TrackBits tracks = station ? GetRailStationTrackBits(p.tile) : GetTrackBits(p.tile);
		if ((tracks & ~parallel) != TRACK_BIT_NONE || !HasBit(tracks, p.GetTrack())) return CommandCost(STR_ERROR_DIAGONAL_STATION_NEEDS_TRACK);
		if (!station && GetRailGroundType(p.tile) == RailGroundType::HalfTileWater) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);
		const auto [slope, base] = GetTileSlopeZ(p.tile);
		const int rail_height = GetCornerRailHeight(slope, base, tracks, p.GetTrack());
		if ((height.has_value() && rail_height != *height) || (!station && slope != SLOPE_FLAT && !_settings_game.construction.build_on_slopes)) {
			return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
		}
		height = rail_height;
		ret = CheckDiagonalPlatformBridgeAbove(p.tile, tracks, TrackToTrackBits(p.GetTrack()) | GetRailStationPlatformBits(p.tile));
		if (ret.Failed()) return ret;
		if (station) {
			StationID sid = GetStationIndex(p.tile);
			if (existing != StationID::Invalid() && sid != existing) return CommandCost(STR_ERROR_ADJOINS_MORE_THAN_ONE_EXISTING);
			existing = sid;
			if (p.IsPlatform()) continue;
		}

		ret = EnsureNoTrainOnTrackBits(p.tile, TrackToTrackBits(p.GetTrack()));
		if (ret.Failed()) return ret;
		ret = CollectPlatformReservation(p, affected);
		if (ret.Failed()) return ret;
		price += _price[Price::BuildStationRail] + _price[Price::BuildStationRailLength];
	}
	if (std::ranges::all_of(pieces, [](auto p) { return p.IsPlatform(); })) return CommandCost(STR_ERROR_ALREADY_BUILT);

	Station *st = nullptr;
	if (!adjacent && existing == StationID::Invalid()) {
		/* Only tiles next to the dragged rail can join it. The bounding rectangle also contains empty corners. */
		for (const auto &piece : pieces) {
			ret = GetStationAround(TileArea(piece.tile, 1, 1), st == nullptr ? StationID::Invalid() : st->index,
					_current_company, &st, [](const Station *) { return true; });
			if (ret.Failed()) return ret;
		}
		if (st == nullptr) st = Station::GetIfValid(station_to_join);
	} else {
		ret = FindJoiningStation(existing, station_to_join, adjacent, area, &st);
		if (ret.Failed()) return ret;
	}
	TileArea rail_area = area;
	if (st != nullptr && !st->train_station.IsEmpty()) {
		ret = CanExpandRailStation(st, rail_area);
		if (ret.Failed()) return ret;
		for (const auto &piece : pieces) {
			if (piece.IsPlatform()) continue;
			for (auto neighbour : {piece.Next(), piece.Reverse().Next()}) {
				if (!neighbour.IsPlatform() || GetStationIndex(neighbour.tile) != st->index) continue;
				ret = CollectPlatformReservation(neighbour, affected);
				if (ret.Failed()) return ret;
			}
		}
	}
	ret = BuildStationPart(&st, flags, reuse, area, StationNaming::Rail);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		for (Train *v : affected) FreeTrainReservation(v);
		st->train_station = rail_area;
		st->AddFacility(StationFacility::Train, start);
		st->rect.BeforeAddRect(area.tile, area.w, area.h, StationRect::ADD_TRY);
		Company *company = Company::Get(st->owner);
		for (auto p : pieces) {
			const TrackBits bit = TrackToTrackBits(p.GetTrack());
			if (p.IsPlatform()) continue;
			if (IsDiagonalRailStationTile(p.tile)) {
				SetDiagonalRailStationTracks(p.tile, GetRailStationTrackBits(p.tile), GetRailStationPlatformBits(p.tile) | bit);
			} else {
				const TrackBits tracks = GetTrackBits(p.tile);
				const TrackBits reserved = GetRailReservationTrackBits(p.tile);
				const RailType rt = GetRailType(p.tile);
				const RailType secondary = tracks == parallel ? GetSecondaryRailType(p.tile) : rt;
				const PlatformSideSignal signal(p.tile, tracks & ~bit);
				MakeRailStation(p.tile, st->owner, st->index, Axis::X, 0, rt);
				SetDiagonalRailStationTracks(p.tile, tracks, bit);
				SetRailType(p.tile, (tracks & TRACK_BIT_RT_1) != TRACK_BIT_NONE ? rt : secondary);
				SetSecondaryRailType(p.tile, secondary);
				SetRailStationTileFlags(p.tile, nullptr);
				for (Track t : SetTrackBitIterator(reserved)) SetRailStationReservation(p.tile, t, true);
				signal.Restore(p.tile);
				++company->infrastructure.station;
			}
			RecordBlueprintUndoStationTile(p.tile, false, Axis::X, GetRailTypeByTrack(p.tile, p.GetTrack()), p.GetTrack());
			RefreshDiagonalRailPlatform(p, st->owner);
		}
		for (Train *v : affected) RestoreTrainReservation(v);
		st->MarkTilesDirty(false);
		st->AfterStationTileSetChange(true, StationType::Rail);
		ZoningMarkDirtyStationCoverageArea(st);
	}
	return CommandCost(ExpensesType::Construction, price);
}

static TileArea MakeStationAreaSmaller(BaseStation *st, TileArea ta, bool (*func)(BaseStation *, TileIndex))
{
restart:

	/* too small? */
	if (ta.w != 0 && ta.h != 0) {
		/* check the left side, x = constant, y changes */
		for (uint i = 0; !func(st, ta.tile + TileDiffXY(0, i));) {
			/* the left side is unused? */
			if (++i == ta.h) {
				ta.tile += TileDiffXY(1, 0);
				ta.w--;
				goto restart;
			}
		}

		/* check the right side, x = constant, y changes */
		for (uint i = 0; !func(st, ta.tile + TileDiffXY(ta.w - 1, i));) {
			/* the right side is unused? */
			if (++i == ta.h) {
				ta.w--;
				goto restart;
			}
		}

		/* check the upper side, y = constant, x changes */
		for (uint i = 0; !func(st, ta.tile + TileDiffXY(i, 0));) {
			/* the left side is unused? */
			if (++i == ta.w) {
				ta.tile += TileDiffXY(0, 1);
				ta.h--;
				goto restart;
			}
		}

		/* check the lower side, y = constant, x changes */
		for (uint i = 0; !func(st, ta.tile + TileDiffXY(i, ta.h - 1));) {
			/* the left side is unused? */
			if (++i == ta.w) {
				ta.h--;
				goto restart;
			}
		}
	} else {
		ta.Clear();
	}

	return ta;
}

static bool TileBelongsToRailStation(BaseStation *st, TileIndex tile)
{
	for (auto level : st->buried_levels) {
		auto rail = _buried_tracks.find({level, tile});
		if (rail != _buried_tracks.end() && rail->second.facility == st->index.base()) return true;
	}
	return st->TileBelongsToRailStation(tile) || GetBridgePlatform(tile) == st;
}

static void MakeRailStationAreaSmaller(BaseStation *st)
{
	st->train_station = MakeStationAreaSmaller(st, st->train_station, TileBelongsToRailStation);
}

static bool TileBelongsToShipStation(BaseStation *st, TileIndex tile)
{
	return IsDockTile(tile) && GetStationIndex(tile) == st->index;
}

static void MakeShipStationAreaSmaller(Station *st)
{
	st->ship_station = MakeStationAreaSmaller(st, st->ship_station, TileBelongsToShipStation);
	UpdateStationDockingTiles(st);
}

static bool TileBelongsToRoadWaypointStation(BaseStation *st, TileIndex tile)
{
	return IsRoadWaypointTile(tile) && GetStationIndex(tile) == st->index;
}

void MakeRoadWaypointStationAreaSmaller(BaseStation *st, TileArea &road_waypoint_area)
{
	road_waypoint_area = MakeStationAreaSmaller(st, road_waypoint_area, TileBelongsToRoadWaypointStation);
}

static CommandCost CheckRemoveDiagonalRailPlatforms(TileIndex tile, TrackBits platforms, bool keep_rail, std::vector<Train *> &affected)
{
	if (_current_company != OWNER_WATER) {
		CommandCost ret = CheckTileOwnership(tile);
		if (ret.Failed()) return ret;
	}
	CommandCost ret = EnsureNoTrainOnTrackBits(tile, platforms);
	if (ret.Failed()) return ret;
	const TrackBits tracks = GetRailStationTrackBits(tile);
	if (!keep_rail && !CanChangeDiagonalStationTracks(GetTileSlope(tile), tracks, tracks & ~platforms)) {
		return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
	}
	for (Track track : SetTrackBitIterator(platforms)) {
		ret = CollectPlatformReservation({tile, TrackToTrackdir(track)}, affected);
		if (ret.Failed()) return ret;
	}
	return CommandCost();
}

static void RemoveDiagonalRailPlatforms(Station *st, TileIndex tile, TrackBits removed, bool keep_rail)
{
	const TrackBits platforms = GetRailStationPlatformBits(tile) & ~removed;
	const TrackBits tracks = GetRailStationTrackBits(tile) & ~(keep_rail ? TRACK_BIT_NONE : removed);
	const TrackBits reserved = GetStationReservationTrackBits(tile) & tracks;
	const Owner owner = st->owner;
	auto &infrastructure = Company::Get(owner)->infrastructure;
	if (!keep_rail) {
		for (Track track : SetTrackBitIterator(removed)) --infrastructure.rail[GetTileRailTypeByTrack(tile, track)];
	}

	if (platforms != TRACK_BIT_NONE) {
		/* Drawing and whole-tile queries use the primary type for a single track. */
		if ((tracks & TRACK_BIT_RT_1) == TRACK_BIT_NONE) SetRailType(tile, GetSecondaryRailType(tile));
		SetDiagonalRailStationTracks(tile, tracks, platforms);
		for (Track track : SetTrackBitIterator(removed & ~tracks)) SetRailStationReservation(tile, track, false);
	} else {
		const RailType primary = GetRailType(tile);
		const RailType secondary = GetSecondaryRailType(tile);
		if (tracks != TRACK_BIT_NONE) {
			const PlatformSideSignal signal(tile, tracks);
			MakeRailNormal(tile, owner, tracks, (tracks & TRACK_BIT_RT_1) != TRACK_BIT_NONE ? primary : secondary);
			SetSecondaryRailType(tile, secondary);
			SetTrackReservation(tile, reserved);
			signal.Restore(tile);
		} else {
			DoClearSquare(tile);
		}
		--infrastructure.station;
		st->rect.AfterRemoveTile(st, tile);
	}
	for (Track track : SetTrackBitIterator(removed)) {
		RefreshDiagonalRailPlatform({tile, TrackToTrackdir(track)}, owner);
	}
	DirtyCompanyInfrastructureWindows(owner);
}

CommandCost CmdRemoveDiagonalRailStation(DoCommandFlags flags, TileIndex start, TileIndex end, Track track, bool keep_rail)
{
	const auto pieces = GetDiagonalStationDrag(start, end, track);
	std::vector<Train *> affected;
	std::vector<RailPlatformPosition> remove;
	std::vector<Station *> stations;
	for (auto p : pieces) {
		if (!IsDiagonalRailStationTile(p.tile) || !p.IsPlatform()) continue;
		CommandCost ret = CheckRemoveDiagonalRailPlatforms(p.tile, TrackToTrackBits(p.GetTrack()), keep_rail, affected);
		if (ret.Failed()) return ret;
		remove.push_back(p);
		Station *st = Station::GetByTile(p.tile);
		include(stations, st);
	}
	if (remove.empty()) return CommandCost(STR_ERROR_THERE_IS_NO_STATION);
	if (flags.Test(DoCommandFlag::Execute)) {
		for (Train *v : affected) FreeTrainReservation(v);
		for (Station *st : stations) ZoningMarkDirtyStationCoverageArea(st);
		for (auto p : remove) RemoveDiagonalRailPlatforms(Station::GetByTile(p.tile), p.tile, TrackToTrackBits(p.GetTrack()), keep_rail);
		for (Station *st : stations) {
			MakeRailStationAreaSmaller(st);
			if (st->train_station.IsEmpty()) {
				st->facilities.Reset(StationFacility::Train);
				SetWindowClassesDirty(WindowClass::VehicleOrders);
			}
			st->MarkTilesDirty(false);
			st->AfterStationTileSetChange(false, StationType::Rail);
		}
		for (Train *v : affected) RestoreTrainReservation(v);
	}
	const int count = static_cast<int>(remove.size());
	const Money platform_cost = (_price[Price::ClearStationRail] - _price[Price::ClearRail]) * count / 2;
	return CommandCost(ExpensesType::Construction, platform_cost + (keep_rail ? Money{0} : count * _price[Price::ClearRail]));
}

/**
 * Remove a number of tiles from any rail station within the area.
 * @param ta the area to clear station tile from.
 * @param affected_stations the stations affected.
 * @param flags the command flags.
 * @param removal_cost the cost for removing the tile, including the rail.
 * @param keep_rail whether to keep the rail of the station.
 * @tparam T the type of station to remove.
 * @return the number of cleared tiles or an error.
 */
template <class T>
CommandCost RemoveFromRailBaseStation(TileArea ta, std::vector<T *> &affected_stations, DoCommandFlags flags, Money removal_cost, bool keep_rail)
{
	/* Count of the number of tiles removed */
	int quantity = 0;
	int half_platforms = 0;
	CommandCost total_cost(ExpensesType::Construction);
	/* Accumulator for the errors seen during clearing. If no errors happen,
	 * and the quantity is 0 there is no station. Otherwise it will be one
	 * of the other error that got accumulated. */
	CommandCost error;

	/* Do the action for every tile into the area */
	for (TileIndex tile : ta) {
		/* Make sure the specified tile is a rail station */
		if (!HasStationTileRail(tile)) continue;

		/* If there is a vehicle on ground, do not allow to remove (flood) the tile */
		CommandCost ret;
		if (!IsDiagonalRailStationTile(tile)) {
			ret = EnsureNoVehicleOnGround(tile);
			if (ret.Failed()) {
				error.AddCost(std::move(ret));
				continue;
			}
		}

		/* Check ownership of station */
		T *st = T::GetByTile(tile);
		if (st == nullptr) continue;

		if (_current_company != OWNER_WATER) {
			ret = CheckOwnership(st->owner);
			error.AddCost(std::move(ret));
			if (ret.Failed()) continue;
		}

		if constexpr (std::is_same_v<T, Station>) {
			if (IsDiagonalRailStationTile(tile)) {
				const TrackBits platforms = GetRailStationPlatformBits(tile);
				std::vector<Train *> affected;
				ret = CheckRemoveDiagonalRailPlatforms(tile, platforms, keep_rail, affected);
				if (ret.Failed()) {
					error.AddCost(std::move(ret));
					continue;
				}
				if (flags.Test(DoCommandFlag::Execute)) {
					if (!include(affected_stations, st)) {
						ZoningMarkDirtyStationCoverageArea(st);
					}
					for (Train *v : affected) FreeTrainReservation(v);
					RemoveDiagonalRailPlatforms(st, tile, platforms, keep_rail);
					for (Train *v : affected) RestoreTrainReservation(v);
				}
				const int count = CountBits(platforms);
				half_platforms += count;
				if (!keep_rail) total_cost.AddCost(count * _price[Price::ClearRail]);
				continue;
			}
		}

		Train *v = nullptr;
		Track track = GetRailStationTrack(tile);
		if (HasStationReservation(tile)) {
			v = GetTrainForReservation(tile, track);
			if (v != nullptr) {
				CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
				error.AddCost(std::move(ret));
				if (ret.Failed()) continue;
				if (flags.Test(DoCommandFlag::Execute)) FreeTrainReservation(v);
			}
		}

		/* If we reached here, the tile is valid so increase the quantity of tiles we will remove */
		quantity++;

		if (keep_rail || IsStationTileBlocked(tile)) {
			/* Don't refund the 'steel' of the track when we keep the
			 *  rail, or when the tile didn't have any rail at all. */
			total_cost.AddCost(-_price[Price::ClearRail]);
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			bool already_affected = include(affected_stations, st);
			if (!already_affected) ZoningMarkDirtyStationCoverageArea(st);

			/* read variables before the station tile is removed */
			uint specindex = GetCustomStationSpecIndex(tile);
			Owner owner = GetTileOwner(tile);
			RailType rt = GetRailType(tile);

			bool build_rail = keep_rail && !IsStationTileBlocked(tile);
			if (!build_rail && !IsStationTileBlocked(tile)) Company::Get(owner)->infrastructure.rail[rt]--;

			DoClearSquare(tile);
			DeleteNewGRFInspectWindow(GrfSpecFeature::Stations, tile.base());
			if (build_rail) MakeRailNormal(tile, owner, TrackToTrackBits(track), rt);
			Company::Get(owner)->infrastructure.station--;
			DirtyCompanyInfrastructureWindows(owner);

			st->tile_waiting_random_triggers.erase(tile);
			st->rect.AfterRemoveTile(st, tile);
			AddTrackToSignalBuffer(tile, track, owner);
			YapfNotifyTrackLayoutChange(tile, track);

			DeallocateSpecFromStation(st, specindex);

			if (v != nullptr) RestoreTrainReservation(v);
		}
	}

	if (quantity == 0 && half_platforms == 0) return error.Failed() ? error : CommandCost(STR_ERROR_THERE_IS_NO_STATION);

	for (T *st : affected_stations) {

		/* now we need to make the "spanned" area of the railway station smaller
		 * if we deleted something at the edges.
		 * we also need to adjust train_tile. */
		MakeRailStationAreaSmaller(st);
		UpdateStationSignCoord(st);

		/* if we deleted the whole station, delete the train facility. */
		if (st->train_station.IsEmpty()) {
			st->facilities.Reset(StationFacility::Train);
			SetWindowClassesDirty(WindowClass::VehicleOrders);
			SetWindowWidgetDirty(WindowClass::StationView, st->index, WID_SV_TRAINS);
			st->UpdateVirtCoord();
			DeleteStationIfEmpty(st);
		}
	}

	total_cost.AddCost(quantity * removal_cost + (removal_cost - _price[Price::ClearRail]) * half_platforms / 2);
	return total_cost;
}

/**
 * Remove a single tile from a rail station.
 * This allows for custom-built station with holes and weird layouts
 * @param flags operation to perform
 * @param start tile of station piece to remove
 * @param end other edge of the rect to remove
 * @param keep_rail if set keep the rail
 * @return the cost of this operation or an error
 */
CommandCost CmdRemoveFromRailStation(DoCommandFlags flags, TileIndex start, TileIndex end, bool keep_rail)
{
	if (end == 0) end = start;
	if (start >= Map::Size() || end >= Map::Size()) return CMD_ERROR;

	TileArea ta(start, end);
	std::vector<Station *> affected_stations;

	CommandCost ret = RemoveFromRailBaseStation(ta, affected_stations, flags, _price[Price::ClearStationRail], keep_rail);
	if (ret.Failed()) return ret;

	/* Do all station specific functions here. */
	for (Station *st : affected_stations) {

		if (st->train_station.IsEmpty()) SetWindowWidgetDirty(WindowClass::StationView, st->index, WID_SV_TRAINS);
		st->MarkTilesDirty(false);
		st->RecomputeCatchment();
	}

	/* Now apply the rail cost to the number that we deleted */
	return ret;
}

/**
 * Remove a single tile from a waypoint.
 * This allows for custom-built waypoint with holes and weird layouts
 * @param flags operation to perform
 * @param start tile of waypoint piece to remove
 * @param end other edge of the rect to remove
 * @param keep_rail if set keep the rail
 * @return the cost of this operation or an error
 */
CommandCost CmdRemoveFromRailWaypoint(DoCommandFlags flags, TileIndex start, TileIndex end, bool keep_rail)
{
	if (end == 0) end = start;
	if (start >= Map::Size() || end >= Map::Size()) return CMD_ERROR;

	TileArea ta(start, end);
	std::vector<Waypoint *> affected_stations;

	return RemoveFromRailBaseStation(ta, affected_stations, flags, _price[Price::ClearWaypointRail], keep_rail);
}

/**
 * Remove a rail station/waypoint
 * @param st The station/waypoint to remove the rail part from
 * @param flags operation to perform
 * @param removal_cost the cost for removing a tile
 * @tparam T the type of station to remove
 * @return cost or failure of operation
 */
template <class T>
CommandCost RemoveRailStation(T *st, DoCommandFlags flags, Money removal_cost)
{
	/* Current company owns the station? */
	if (_current_company != OWNER_WATER) {
		CommandCost ret = CheckOwnership(st->owner);
		if (ret.Failed()) return ret;
	}

	/* determine width and height of platforms */
	TileArea ta = st->train_station;

	assert(ta.w != 0 && ta.h != 0);

	CommandCost cost(ExpensesType::Construction);
	/* clear all areas of the station */
	for (TileIndex tile : ta) {
		/* only remove tiles that are actually train station tiles */
		if (st->TileBelongsToRailStation(tile)) {
			std::vector<T*> affected_stations; // dummy
			CommandCost ret = RemoveFromRailBaseStation(TileArea(tile, 1, 1), affected_stations, flags, removal_cost, false);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());
		}
	}

	return cost;
}

/**
 * Remove a rail station
 * @param tile Tile of the station.
 * @param flags operation to perform
 * @return cost or failure of operation
 */
static CommandCost RemoveRailStation(TileIndex tile, DoCommandFlags flags)
{
	/* if there is flooding, remove platforms tile by tile */
	if (_current_company == OWNER_WATER) {
		return Command<Commands::RemoveFromRailStation>::Do(DoCommandFlag::Execute, tile, TileIndex{}, false);
	}

	Station *st = Station::GetByTile(tile);

	if (flags.Test(DoCommandFlag::Execute)) ZoningMarkDirtyStationCoverageArea(st);

	CommandCost cost = RemoveRailStation(st, flags, _price[Price::ClearStationRail]);

	if (flags.Test(DoCommandFlag::Execute)) st->RecomputeCatchment();

	return cost;
}

/**
 * Remove a rail waypoint
 * @param tile Tile of the waypoint.
 * @param flags operation to perform
 * @return cost or failure of operation
 */
static CommandCost RemoveRailWaypoint(TileIndex tile, DoCommandFlags flags)
{
	/* if there is flooding, remove waypoints tile by tile */
	if (_current_company == OWNER_WATER) {
		return Command<Commands::RemoveFromRailWaypoint>::Do(DoCommandFlag::Execute, tile, TileIndex{}, false);
	}

	return RemoveRailStation(Waypoint::GetByTile(tile), flags, _price[Price::ClearWaypointRail]);
}

/**
 * @param truck_station Determines whether a stop is #RoadStopType::Bus or #RoadStopType::Truck
 * @param st The Station to do the whole procedure for
 * @return a pointer to where to link a new RoadStop*
 */
static RoadStop **FindRoadStopSpot(bool truck_station, Station *st)
{
	RoadStop **primary_stop = (truck_station) ? &st->truck_stops : &st->bus_stops;

	if (*primary_stop == nullptr) {
		/* we have no roadstop of the type yet, so write a "primary stop" */
		return primary_stop;
	} else {
		/* there are stops already, so append to the end of the list */
		RoadStop *stop = *primary_stop;
		while (stop->next != nullptr) stop = stop->next;
		return &stop->next;
	}
}

CommandCost RemoveRoadStop(TileIndex tile, DoCommandFlags flags, int replacement_spec_index = -1);

/**
 * Find a nearby station that joins this road stop.
 * @param existing_stop an existing road stop we build over
 * @param station_to_join the station to join to
 * @param adjacent whether adjacent stations are allowed
 * @param ta the area of the newly build station
 * @param st 'return' pointer for the found station
 * @return command cost with the error or 'okay'
 */
static CommandCost FindJoiningRoadStop(StationID existing_stop, StationID station_to_join, bool adjacent, TileArea ta, Station **st)
{
	return FindJoiningBaseStation<Station>(existing_stop, station_to_join, adjacent, ta, st, STR_ERROR_MUST_REMOVE_ROAD_STOP_FIRST, [](const Station *st) -> bool { return true; });
}

/**
 * Build a bus or truck stop.
 * @param flags Operation to perform.
 * @param tile Northernmost tile of the stop.
 * @param width Width of the road stop.
 * @param length Length of the road stop.
 * @param stop_type Type of road stop (bus/truck).
 * @param is_drive_through False for normal stops, true for drive-through.
 * @param ddir Entrance direction (#DiagDirection) for normal stops. Converted to the axis for drive-through stops.
 * @param rt The roadtype.
 * @param spec_class Road stop spec class.
 * @param spec_index Road stop spec index.
 * @param station_to_join Station ID to join (NEW_STATION if build new one).
 * @param adjacent Allow stations directly adjacent to other stations.
 * @return The cost of this operation or an error.
 */
CommandCost CmdBuildRoadStop(DoCommandFlags flags, TileIndex tile, uint8_t width, uint8_t length, RoadStopType stop_type, bool is_drive_through,
		DiagDirection ddir, RoadType rt, RoadStopClassID spec_class, uint16_t spec_index, StationID station_to_join, bool adjacent)
{
	if (!ValParamRoadType(rt) || !IsValidDiagDirection(ddir) || stop_type >= RoadStopType::End) return CMD_ERROR;
	bool reuse = (station_to_join != NEW_STATION);
	if (!reuse) station_to_join = StationID::Invalid();
	bool distant_join = (station_to_join != StationID::Invalid());

	/* Check if the given station class is valid */
	if (spec_class.base() >= RoadStopClass::GetClassCount()) return CMD_ERROR;
	const RoadStopClass *cls = RoadStopClass::Get(spec_class);
	if (IsWaypointClass(*cls)) return CMD_ERROR;
	if (spec_index >= cls->GetSpecCount()) return CMD_ERROR;

	const RoadStopSpec *roadstopspec = cls->GetSpec(spec_index);
	if (roadstopspec != nullptr) {
		if (stop_type == RoadStopType::Truck && roadstopspec->stop_type != ROADSTOPTYPE_FREIGHT && roadstopspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (stop_type == RoadStopType::Bus && roadstopspec->stop_type != ROADSTOPTYPE_PASSENGER && roadstopspec->stop_type != ROADSTOPTYPE_ALL) return CMD_ERROR;
		if (!is_drive_through && roadstopspec->flags.Test(RoadStopSpecFlag::DriveThroughOnly)) return CMD_ERROR;
	}

	/* Check if the requested road stop is too big */
	if (width > _settings_game.station.station_spread || length > _settings_game.station.station_spread) return CommandCost(STR_ERROR_STATION_TOO_SPREAD_OUT);
	/* Check for incorrect width / length. */
	if (width == 0 || length == 0) return CMD_ERROR;
	/* Check if the first tile and the last tile are valid */
	if (!IsValidTile(tile) || TileAddWrap(tile, width - 1, length - 1) == INVALID_TILE) return CMD_ERROR;

	TileArea roadstop_area(tile, width, length);

	if (distant_join) {
		if (!Station::IsValidID(station_to_join)) return CMD_ERROR;
		if (!_settings_game.station.distant_join_stations) {
			TileArea nearby = roadstop_area;
			nearby.Expand(1);
			bool touching_layer = TouchesBuriedStation(*Station::Get(station_to_join), roadstop_area);
			for (TileIndex part : nearby) {
				if (!IsDeckStationTileOf(part, station_to_join)) continue;
				touching_layer = true;
				break;
			}
			if (!touching_layer) return CMD_ERROR;
		}
	}

	/* Trams only have drive through stops */
	if (!is_drive_through && RoadTypeIsTram(rt)) return CMD_ERROR;

	Axis axis = DiagDirToAxis(ddir);

	CommandCost ret = CheckIfAuthorityAllowsNewStation(tile, flags);
	if (ret.Failed()) return ret;

	bool is_truck_stop = stop_type == RoadStopType::Truck;
	StationType station_type = is_truck_stop ? StationType::Truck : StationType::Bus;

	/* Total road stop cost. */
	Money unit_cost;
	if (roadstopspec != nullptr) {
		unit_cost = roadstopspec->GetBuildCost(is_truck_stop ? Price::BuildStationTruck : Price::BuildStationBus);
	} else {
		unit_cost = _price[is_truck_stop ? Price::BuildStationTruck : Price::BuildStationBus];
	}
	CommandCost cost(ExpensesType::Construction, roadstop_area.w * roadstop_area.h * unit_cost);
	StationID est = StationID::Invalid();
	ret = CheckFlatLandRoadStop(roadstop_area, roadstopspec, flags, is_drive_through ? AxisToDiagDirs(axis) : DiagDirections{ddir}, is_drive_through, station_type, axis, &est, rt, false);
	if (ret.Failed()) return ret;
	cost.AddCost(ret.GetCost());

	Station *st = nullptr;
	ret = FindJoiningRoadStop(est, station_to_join, adjacent, roadstop_area, &st);
	if (ret.Failed()) return ret;

	/* Check if this number of road stops can be allocated. */
	if (!RoadStop::CanAllocateItem(static_cast<size_t>(roadstop_area.w) * roadstop_area.h)) return CommandCost(is_truck_stop ? STR_ERROR_TOO_MANY_TRUCK_STOPS : STR_ERROR_TOO_MANY_BUS_STOPS);

	ret = BuildStationPart(&st, flags, reuse, roadstop_area, StationNaming::Road);
	if (ret.Failed()) return ret;

	/* Check if we can allocate a custom stationspec to this station */
	int specindex = AllocateRoadStopSpecToStation(roadstopspec, st, flags.Test(DoCommandFlag::Execute));
	if (specindex == -1) return CommandCost(STR_ERROR_TOO_MANY_STATION_SPECS);

	if (roadstopspec != nullptr) {
		/* Perform NewGRF checks */

		/* Check if the road stop is buildable */
		if (roadstopspec->callback_mask.Test(RoadStopCallbackMask::Avail)) {
			uint16_t cb_res = GetRoadStopCallback(CBID_STATION_AVAILABILITY, 0, 0, roadstopspec, nullptr, INVALID_TILE, rt, station_type, 0);
			if (cb_res != CALLBACK_FAILED && !Convert8bitBooleanCallback(roadstopspec->grf_prop.grffile, CBID_STATION_AVAILABILITY, cb_res)) return CMD_ERROR;
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Check every tile in the area. */
		for (TileIndex cur_tile : roadstop_area) {
			/* Get existing road types and owners before any tile clearing */
			RoadType road_rt = MayHaveRoad(cur_tile) ? GetRoadType(cur_tile, RoadTramType::Road) : INVALID_ROADTYPE;
			RoadType tram_rt = MayHaveRoad(cur_tile) ? GetRoadType(cur_tile, RoadTramType::Tram) : INVALID_ROADTYPE;
			Owner road_owner = road_rt != INVALID_ROADTYPE ? GetRoadOwner(cur_tile, RoadTramType::Road) : _current_company;
			Owner tram_owner = tram_rt != INVALID_ROADTYPE ? GetRoadOwner(cur_tile, RoadTramType::Tram) : _current_company;

			DisallowedRoadDirections drd = DRD_NONE;
			if (road_rt != INVALID_ROADTYPE) {
				if (IsNormalRoadTile(cur_tile)){
					drd = GetDisallowedRoadDirections(cur_tile);
				} else if (IsDriveThroughStopTile(cur_tile)) {
					drd = GetDriveThroughStopDisallowedRoadDirections(cur_tile);
				}
			}

			if (IsTileType(cur_tile, TileType::Station) && IsAnyRoadStop(cur_tile)) {
				RemoveRoadStop(cur_tile, flags, specindex);
			}

			if (roadstopspec != nullptr) {
				/* Include this road stop spec's animation trigger bitmask
				 * in the station's cached copy. */
				st->cached_roadstop_anim_triggers.Set(roadstopspec->animation.triggers);
			}

			RoadStop *road_stop = RoadStop::Create(cur_tile);
			/* Insert into linked list of RoadStops. */
			RoadStop **currstop = FindRoadStopSpot(is_truck_stop, st);
			*currstop = road_stop;

			if (is_truck_stop) {
				st->truck_station.Add(cur_tile);
			} else {
				st->bus_station.Add(cur_tile);
			}

			/* Initialize an empty station. */
			st->AddFacility(is_truck_stop ? StationFacility::TruckStop : StationFacility::BusStop, cur_tile);

			st->rect.BeforeAddTile(cur_tile, StationRect::ADD_TRY);

			/* What road was here before the stop went in; a stop lays its own on a
			 * tile that had none, and an undo removes the stop without touching the
			 * road, so only that has to come out with it. */
			RoadBits undo_road_before = GetAnyRoadBits(cur_tile, RoadTramType::Road);
			RoadBits undo_tram_before = GetAnyRoadBits(cur_tile, RoadTramType::Tram);
			if (is_drive_through) {
				/* Update company infrastructure counts. If the current tile is a normal road tile, remove the old
				 * bits first. */
				if (IsNormalRoadTile(cur_tile)) {
					UpdateCompanyRoadInfrastructure(road_rt, road_owner, -static_cast<int>(CountBits(GetRoadBits(cur_tile, RoadTramType::Road))));
					UpdateCompanyRoadInfrastructure(tram_rt, tram_owner, -static_cast<int>(CountBits(GetRoadBits(cur_tile, RoadTramType::Tram))));
				}

				if (road_rt == INVALID_ROADTYPE && RoadTypeIsRoad(rt)) road_rt = rt;
				if (tram_rt == INVALID_ROADTYPE && RoadTypeIsTram(rt)) tram_rt = rt;

				MakeDriveThroughRoadStop(cur_tile, st->owner, road_owner, tram_owner, st->index, station_type, road_rt, tram_rt, axis);
				SetDriveThroughStopDisallowedRoadDirections(cur_tile, drd);
				road_stop->MakeDriveThrough();
			} else {
				if (road_rt == INVALID_ROADTYPE && RoadTypeIsRoad(rt)) road_rt = rt;
				if (tram_rt == INVALID_ROADTYPE && RoadTypeIsTram(rt)) tram_rt = rt;
				MakeRoadStop(cur_tile, st->owner, st->index, stop_type, road_rt, tram_rt, ddir);
			}

			RecordBlueprintUndoRoadStop(cur_tile, is_truck_stop ? StationType::Truck : StationType::Bus, is_drive_through, ddir, axis);
			if (road_rt != INVALID_ROADTYPE) RecordBlueprintUndoRoad(cur_tile, GetAnyRoadBits(cur_tile, RoadTramType::Road) & ~undo_road_before, road_rt);
			if (tram_rt != INVALID_ROADTYPE) RecordBlueprintUndoRoad(cur_tile, GetAnyRoadBits(cur_tile, RoadTramType::Tram) & ~undo_tram_before, tram_rt);
			UpdateCompanyRoadInfrastructure(road_rt, road_owner, ROAD_STOP_TRACKBIT_FACTOR);
			UpdateCompanyRoadInfrastructure(tram_rt, tram_owner, ROAD_STOP_TRACKBIT_FACTOR);
			Company::Get(st->owner)->infrastructure.station++;

			SetCustomRoadStopSpecIndex(cur_tile, specindex);
			if (roadstopspec != nullptr) {
				st->SetRoadStopRandomBits(cur_tile, GB(Random(), 0, 8));
				TriggerRoadStopAnimation(st, cur_tile, StationAnimationTrigger::Built);
			}

			MarkTileDirtyByTile(cur_tile);
			UpdateRoadCachedOneWayStatesAroundTile(cur_tile);
		}
		ZoningMarkDirtyStationCoverageArea(st);
		NotifyRoadLayoutChanged(true);

		if (st != nullptr) {
			st->AfterStationTileSetChange(true, station_type);
		}
	}
	return cost;
}

CommandCost RemoveRoadWaypointStop(TileIndex tile, DoCommandFlags flags, int replacement_spec_index)
{
	Waypoint *wp = Waypoint::GetByTile(tile);

	if (_current_company != OWNER_WATER) {
		CommandCost ret = CheckOwnership(wp->owner);
		if (ret.Failed()) return ret;
	}

	/* don't do the check for drive-through road stops when company bankrupts */
	if (!flags.Test(DoCommandFlag::Bankrupt)) {
		CommandCost ret = EnsureNoVehicleOnGround(tile);
		if (ret.Failed()) return ret;
	}

	const RoadStopSpec *spec = GetRoadStopSpec(tile);

	if (flags.Test(DoCommandFlag::Execute)) {
		/* Update company infrastructure counts. */
		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			RoadType rt = GetRoadType(tile, rtt);
			UpdateCompanyRoadInfrastructure(rt, GetRoadOwner(tile, rtt), -static_cast<int>(ROAD_STOP_TRACKBIT_FACTOR));
		}

		Company::Get(wp->owner)->infrastructure.station--;
		DirtyCompanyInfrastructureWindows(wp->owner);

		DeleteAnimatedTile(tile);

		uint specindex = GetCustomRoadStopSpecIndex(tile);

		DeleteNewGRFInspectWindow(GrfSpecFeature::RoadStops, tile.base());

		DoClearSquare(tile);

		wp->rect.AfterRemoveTile(wp, tile);

		wp->tile_waiting_random_triggers.erase(tile);
		wp->RemoveRoadStopTileData(tile);
		if ((int)specindex != replacement_spec_index) DeallocateRoadStopSpecFromStation(wp, specindex);

		if (replacement_spec_index < 0) {
			MakeRoadWaypointStationAreaSmaller(wp, wp->road_waypoint_area);

			UpdateStationSignCoord(wp);

			/* if we deleted the whole waypoint, delete the road facility. */
			if (wp->road_waypoint_area.IsEmpty()) {
				wp->facilities.Reset(StationFacility::BusStop);
				wp->facilities.Reset(StationFacility::TruckStop);
				SetWindowWidgetDirty(WindowClass::StationView, wp->index, WID_SV_ROADVEHS);
				wp->UpdateVirtCoord();
				DeleteStationIfEmpty(wp);
			}
		}

		NotifyRoadLayoutChanged(false);
	}

	return CommandCost(ExpensesType::Construction, spec != nullptr ? spec->GetClearCost(Price::ClearStationTruck) : _price[Price::ClearStationTruck]);
}

/**
 * Remove a bus station/truck stop
 * @param tile TileIndex been queried
 * @param flags operation to perform
 * @param replacement_spec_index replacement spec index to avoid deallocating, if < 0, tile is not being replaced
 * @return cost or failure of operation
 */
CommandCost RemoveRoadStop(TileIndex tile, DoCommandFlags flags, int replacement_spec_index)
{
	if (IsRoadWaypoint(tile)) {
		return RemoveRoadWaypointStop(tile, flags, replacement_spec_index);
	}

	Station *st = Station::GetByTile(tile);

	if (_current_company != OWNER_WATER) {
		CommandCost ret = CheckOwnership(st->owner);
		if (ret.Failed()) return ret;
	}

	bool is_truck = IsTruckStop(tile);

	RoadStop **primary_stop;
	RoadStop *cur_stop;
	if (is_truck) { // truck stop
		primary_stop = &st->truck_stops;
		cur_stop = RoadStop::GetByTile(tile, RoadStopType::Truck);
	} else {
		primary_stop = &st->bus_stops;
		cur_stop = RoadStop::GetByTile(tile, RoadStopType::Bus);
	}

	assert(cur_stop != nullptr);

	/* don't do the check for drive-through road stops when company bankrupts */
	if (IsDriveThroughStopTile(tile) && flags.Test(DoCommandFlag::Bankrupt)) {
		/* remove the 'going through road stop' status from all vehicles on that tile */
		if (flags.Test(DoCommandFlag::Execute)) {
			for (RoadVehicle *rv : VehiclesOnTile<VehicleType::Road>(tile)) {
				/* Okay... we are a road vehicle on a drive through road stop.
				 * But that road stop has just been removed, so we need to make
				 * sure we are in a valid state... however, vehicles can also
				 * turn on road stop tiles, so only clear the 'road stop' state
				 * bits and only when the state was 'in road stop', otherwise
				 * we'll end up clearing the turn around bits. */
				if (rv->buried_level == INT16_MIN && HasBit(rv->state, RVS_IN_DT_ROAD_STOP)) rv->state &= RVSB_ROAD_STOP_TRACKDIR_MASK;
			}
		}
	} else {
		CommandCost ret = EnsureNoVehicleOnGround(tile);
		if (ret.Failed()) return ret;
	}

	const RoadStopSpec *spec = GetRoadStopSpec(tile);

	if (flags.Test(DoCommandFlag::Execute)) {
		ZoningMarkDirtyStationCoverageArea(st);
		if (*primary_stop == cur_stop) {
			/* removed the first stop in the list */
			*primary_stop = cur_stop->next;
			/* removed the only stop? */
			if (*primary_stop == nullptr) {
				st->facilities.Reset(is_truck ? StationFacility::TruckStop : StationFacility::BusStop);
				SetWindowClassesDirty(WindowClass::VehicleOrders);
			}
		} else {
			/* tell the predecessor in the list to skip this stop */
			RoadStop *pred = *primary_stop;
			while (pred->next != cur_stop) pred = pred->next;
			pred->next = cur_stop->next;
		}

		/* Update company infrastructure counts. */
		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			RoadType rt = GetRoadType(tile, rtt);
			UpdateCompanyRoadInfrastructure(rt, GetRoadOwner(tile, rtt), -static_cast<int>(ROAD_STOP_TRACKBIT_FACTOR));
		}

		Company::Get(st->owner)->infrastructure.station--;
		DirtyCompanyInfrastructureWindows(st->owner);

		DeleteAnimatedTile(tile);

		uint specindex = GetCustomRoadStopSpecIndex(tile);

		DeleteNewGRFInspectWindow(GrfSpecFeature::RoadStops, tile.base());

		if (IsDriveThroughStopTile(tile)) {
			/* Clears the tile for us */
			cur_stop->ClearDriveThrough();
		} else {
			DoClearSquare(tile);
		}

		delete cur_stop;

		/* Make sure no vehicle is going to the old roadstop */
		for (RoadVehicle *v : RoadVehicle::IterateFrontOnly()) {
			if (v->current_order.IsType(OT_GOTO_STATION) && v->dest_tile == tile) {
				v->SetDestTile(v->GetOrderStationLocation(st->index));
			}
		}

		st->rect.AfterRemoveTile(st, tile);

		if (replacement_spec_index < 0) st->AfterStationTileSetChange(false, is_truck ? StationType::Truck: StationType::Bus);

		st->tile_waiting_random_triggers.erase(tile);
		st->RemoveRoadStopTileData(tile);
		if ((int)specindex != replacement_spec_index) DeallocateRoadStopSpecFromStation(st, specindex);

		/* Update the tile area of the truck/bus stop */
		if (is_truck) {
			st->truck_station.Clear();
			for (const RoadStop *rs = st->truck_stops; rs != nullptr; rs = rs->next) st->truck_station.Add(rs->xy);
		} else {
			st->bus_station.Clear();
			for (const RoadStop *rs = st->bus_stops; rs != nullptr; rs = rs->next) st->bus_station.Add(rs->xy);
		}

		NotifyRoadLayoutChanged(false);
	}

	Price category = is_truck ? Price::ClearStationTruck : Price::ClearStationBus;
	return CommandCost(ExpensesType::Construction, spec != nullptr ? spec->GetClearCost(category) : _price[category]);
}

/**
 * Remove a tile area of road stop or road waypoints
 * @param flags operation to perform
 * @param roadstop_area tile area of road stop or road waypoint tiles to remove
 * @param road_waypoint Whether to remove road waypoints or road stops
 * @param remove_road Remove roads of drive-through stops?
 * @return the cost of this operation or an error
 */
static CommandCost RemoveGenericRoadStop(DoCommandFlags flags, const TileArea &roadstop_area, bool road_waypoint, bool remove_road)
{
	CommandCost cost(ExpensesType::Construction);
	CommandCost last_error(STR_ERROR_THERE_IS_NO_STATION);
	bool had_success = false;

	for (TileIndex cur_tile : roadstop_area) {
		/* Make sure the specified tile is a road stop of the correct type */
		if (!IsTileType(cur_tile, TileType::Station) || !IsAnyRoadStop(cur_tile) || IsRoadWaypoint(cur_tile) != road_waypoint) continue;

		/* Save information on to-be-restored roads before the stop is removed. */
		RoadBits road_bits{};
		EnumIndexArray<RoadType, RoadTramType, RoadTramType::End> road_type{INVALID_ROADTYPE, INVALID_ROADTYPE};
		EnumIndexArray<Owner, RoadTramType, RoadTramType::End> road_owner{OWNER_NONE, OWNER_NONE};
		DisallowedRoadDirections drd{};
		if (IsDriveThroughStopTile(cur_tile)) {
			for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
				road_type[rtt] = GetRoadType(cur_tile, rtt);
				if (road_type[rtt] == INVALID_ROADTYPE) continue;
				road_owner[rtt] = GetRoadOwner(cur_tile, rtt);
				/* If we don't want to preserve our roads then restore only roads of others. */
				if (remove_road && road_owner[rtt] == _current_company) road_type[rtt] = INVALID_ROADTYPE;
			}
			road_bits = AxisToRoadBits(GetDriveThroughStopAxis(cur_tile));
			drd = GetDriveThroughStopDisallowedRoadDirections(cur_tile);
		}

		CommandCost ret = RemoveRoadStop(cur_tile, flags);
		if (ret.Failed()) {
			last_error = std::move(ret);
			continue;
		}
		cost.AddCost(ret.GetCost());
		had_success = true;

		/* Restore roads. */
		if (flags.Test(DoCommandFlag::Execute) && (road_type[RoadTramType::Road] != INVALID_ROADTYPE || road_type[RoadTramType::Tram] != INVALID_ROADTYPE)) {
			MakeRoadNormal(cur_tile, road_bits, road_type[RoadTramType::Road], road_type[RoadTramType::Tram], ClosestTownFromTile(cur_tile, UINT_MAX)->index,
					road_owner[RoadTramType::Road], road_owner[RoadTramType::Tram]);
			if (drd != DRD_NONE) SetDisallowedRoadDirections(cur_tile, drd);

			/* Update company infrastructure counts. */
			int count = CountBits(road_bits);
			UpdateCompanyRoadInfrastructure(road_type[RoadTramType::Road], road_owner[RoadTramType::Road], count);
			UpdateCompanyRoadInfrastructure(road_type[RoadTramType::Tram], road_owner[RoadTramType::Tram], count);
		}
		if (flags.Test(DoCommandFlag::Execute)) UpdateRoadCachedOneWayStatesAroundTile(cur_tile);
	}

	return had_success ? cost : last_error;
}

/**
 * Remove bus or truck stops.
 * @param flags Operation to perform.
 * @param tile Northernmost tile of the removal area.
 * @param width Width of the removal area.
 * @param height Height of the removal area.
 * @param stop_type Type of stop (bus/truck).
 * @param remove_road Remove roads of drive-through stops?
 * @return The cost of this operation or an error.
 */
CommandCost CmdRemoveRoadStop(DoCommandFlags flags, TileIndex tile, uint8_t width, uint8_t height, RoadStopType stop_type, bool remove_road)
{
	if (stop_type >= RoadStopType::End) return CMD_ERROR;
	/* Check for incorrect width / height. */
	if (width == 0 || height == 0) return CMD_ERROR;
	/* Check if the first tile and the last tile are valid */
	if (!IsValidTile(tile) || TileAddWrap(tile, width - 1, height - 1) == INVALID_TILE) return CMD_ERROR;
	/* Bankrupting company is not supposed to remove roads, there may be road vehicles. */
	if (remove_road && flags.Test(DoCommandFlag::Bankrupt)) return CMD_ERROR;

	TileArea roadstop_area(tile, width, height);

	return RemoveGenericRoadStop(flags, roadstop_area, false, remove_road);
}

/**
 * Remove road waypoints.
 * @param flags operation to perform
 * @param start tile of road waypoint piece to remove
 * @param end other edge of the rect to remove
 * @return the cost of this operation or an error
 */
CommandCost CmdRemoveFromRoadWaypoint(DoCommandFlags flags, TileIndex start, TileIndex end)
{
	if (end == 0) end = start;
	if (start >= Map::Size() || end >= Map::Size()) return CMD_ERROR;

	TileArea roadstop_area(start, end);

	return RemoveGenericRoadStop(flags, roadstop_area, true, false);
}

/**
 * Get a possible noise reduction factor based on distance from town center.
 * The further you get, the less noise you generate.
 * So all those folks at city council can now happily slee...  work in their offices
 * @param as airport information
 * @param distance minimum distance between town and airport
 * @return the noise that will be generated, according to distance
 */
uint8_t GetAirportNoiseLevelForDistance(const AirportSpec *as, uint distance)
{
	/* 0 cannot be accounted, and 1 is the lowest that can be reduced from town.
	 * So no need to go any further*/
	if (as->GetAirportNoise(as->airtype) < 2) return as->GetAirportNoise(as->airtype);

	auto tolerance = _settings_game.difficulty.town_council_tolerance;
	if (tolerance == TOWN_COUNCIL_PERMISSIVE) tolerance = TOWN_COUNCIL_LENIENT;

	/* The steps for measuring noise reduction are based on the "magical" (and arbitrary) 8 base distance
	 * adding the town_council_tolerance 4 times, as a way to graduate, depending of the tolerance.
	 * Basically, it says that the less tolerant a town is, the bigger the distance before
	 * an actual decrease can be granted */
	uint8_t town_tolerance_distance = 8 + (tolerance * 4);

	/* now, we want to have the distance segmented using the distance judged bareable by town
	 * This will give us the coefficient of reduction the distance provides. */
	uint noise_reduction = distance / town_tolerance_distance;

	/* If the noise reduction equals the airport noise itself, don't give it for free.
	 * Otherwise, simply reduce the airport's level. */
	return noise_reduction >= as->GetAirportNoise(as->airtype) ? 1 : as->GetAirportNoise(as->airtype) - noise_reduction;
}

/**
 * Finds the town nearest to given airport. Based on minimal manhattan distance to any airport's tile.
 * If two towns have the same distance, town with lower index is returned.
 * @param as airport's description
 * @param rotation airport's rotation
 * @param tile origin tile (top corner of the airport)
 * @param it An iterator over all airport tiles (consumed)
 * @param[out] mindist Minimum distance to town
 * @return nearest town to airport
 */
Town *AirportGetNearestTown(const AirportSpec *as, Direction rotation, TileIndex tile, TileIterator &&it, uint &mindist)
{
	assert(Town::GetNumItems() > 0);

	Town *nearest = nullptr;

	auto width = as->layouts[0].size_x;
	auto height = as->layouts[0].size_y;
	if (rotation == Direction::E || rotation == Direction::W) std::swap(width, height);

	uint perimeter_min_x = TileX(tile);
	uint perimeter_min_y = TileY(tile);
	uint perimeter_max_x = perimeter_min_x + width - 1;
	uint perimeter_max_y = perimeter_min_y + height - 1;

	mindist = UINT_MAX - 1; // prevent overflow

	for (TileIndex cur_tile = *it; cur_tile != INVALID_TILE; cur_tile = ++it) {
		assert(IsInsideBS(TileX(cur_tile), perimeter_min_x, width));
		assert(IsInsideBS(TileY(cur_tile), perimeter_min_y, height));
		if (TileX(cur_tile) == perimeter_min_x || TileX(cur_tile) == perimeter_max_x || TileY(cur_tile) == perimeter_min_y || TileY(cur_tile) == perimeter_max_y) {
			Town *t = CalcClosestTownFromTile(cur_tile, mindist + 1);
			if (t == nullptr) continue;

			uint dist = DistanceManhattan(t->xy, cur_tile);
			if (dist == mindist && t->index < nearest->index) nearest = t;
			if (dist < mindist) {
				nearest = t;
				mindist = dist;
			}
		}
	}

	return nearest;
}

/**
 * Finds the town nearest to given existing airport. Based on minimal manhattan distance to any airport's tile.
 * If two towns have the same distance, town with lower index is returned.
 * @param st Existing station with airport.
 * @param[out] mindist Minimum distance to town
 * @return nearest town to airport
 */
static Town *AirportGetNearestTown(const Station *st, uint &mindist)
{
	return AirportGetNearestTown(st->airport.GetSpec(), st->airport.rotation, st->airport.tile, AirportTileIterator(st), mindist);
}

/** Recalculate the noise generated by the airports of each town */

/**
 * Checks if an airport can be removed (no aircraft on it or landing)
 * @param st Station whose airport is to be removed
 * @param flags Operation to perform
 * @return Cost or failure of operation
 */
static CommandCost CanRemoveAirport(Station *st, DoCommandFlags flags)
{
	for (const Aircraft *a : Aircraft::Iterate()) {
		if (!a->IsNormalAircraft()) continue;
		if (a->targetairport == st->index && !a->IsAircraftFlying())
			return CommandCost(STR_ERROR_AIRCRAFT_IN_THE_WAY);
	}

	CommandCost cost(ExpensesType::Construction);

	for (TileIndex tile_cur : st->airport) {
		if (!st->TileBelongsToAirport(tile_cur)) continue;

		CommandCost ret = EnsureNoVehicleOnGround(tile_cur);
		if (ret.Failed()) return ret;

		cost.AddCost(_price[Price::ClearStationAirport]);
	}

	return cost;
}

/**
 * Tests whether the company's vehicles have this station in orders
 * @param station station ID
 * @param include_company If true only check vehicles of \a company, if false only check vehicles of other companies
 * @param company company ID
 * @return \c true when at least one vehicle is ordered to go to this station.
 */
bool HasStationInUse(StationID station, bool include_company, CompanyID company)
{
	bool found = false;
	IterateOrderRefcountMapForDestinationID(station, [&](CompanyID cid, OrderType order_type, VehicleType veh_type, uint32_t refcount) {
		if ((cid == company) == include_company) {
			if (order_type == OT_GOTO_STATION || order_type == OT_GOTO_WAYPOINT) {
				found = true;
				return false;
			}
		}
		return true;
	});
	return found;
}

/** Offset of northern-most dock tile for each direction. */
static constexpr DiagDirectionIndexArray<TileIndexDiffC> _dock_tileoffs_chkaround{{{
	{-1,  0},
	{ 0,  0},
	{ 0,  0},
	{ 0, -1}
}}};
/** X dimension of dock for each direction.  */
static constexpr DiagDirectionIndexArray<uint8_t> _dock_w_chk{2, 1, 2, 1};
/** Y dimension of dock for each direction.  */
static constexpr DiagDirectionIndexArray<uint8_t> _dock_h_chk{1, 2, 1, 2};

/**
 * Build a dock/haven.
 * @param flags operation to perform
 * @param tile tile where dock will be built
 * @param station_to_join station ID to join (NEW_STATION if build new one)
 * @param adjacent allow docks directly adjacent to other docks.
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildDock(DoCommandFlags flags, TileIndex tile, StationID station_to_join, bool adjacent)
{
	bool reuse = (station_to_join != NEW_STATION);
	if (!reuse) station_to_join = StationID::Invalid();
	bool distant_join = (station_to_join != StationID::Invalid());

	if (distant_join && (!_settings_game.station.distant_join_stations || !Station::IsValidID(station_to_join))) return CMD_ERROR;

	DiagDirection direction = GetInclinedSlopeDirection(GetTileSlope(tile));
	if (direction == DiagDirection::Invalid) return CommandCost(STR_ERROR_SITE_UNSUITABLE);
	direction = ReverseDiagDir(direction);

	/* Docks cannot be placed on rapids */
	if (HasTileWaterGround(tile)) return CommandCost(STR_ERROR_SITE_UNSUITABLE);

	CommandCost ret = CheckIfAuthorityAllowsNewStation(tile, flags);
	if (ret.Failed()) return ret;

	if (IsBridgeAbove(tile)) {
		ret = IsDockBridgeAboveOK(tile, GetBridgeAboveInfo(tile));
		if (ret.Failed()) return ret;
	}

	CommandCost cost(ExpensesType::Construction, _price[Price::BuildStationDock]);
	ret = Command<Commands::LandscapeClear>::Do(flags, tile);
	if (ret.Failed()) return ret;
	cost.AddCost(ret.GetCost());

	TileIndex flat_tile = tile + TileOffsByDiagDir(direction);

	if (!HasTileWaterGround(flat_tile) || !IsTileFlat(flat_tile)) {
		return CommandCost(STR_ERROR_SITE_UNSUITABLE);
	}

	if (IsBridgeAbove(flat_tile)) {
		ret = IsDockBridgeAboveOK(flat_tile, GetBridgeAboveInfo(flat_tile));
		if (ret.Failed()) return ret;
	}

	/* Get the water class of the water tile before it is cleared.*/
	WaterClass wc = GetWaterClass(flat_tile);

	bool add_cost = !IsWaterTile(flat_tile);
	ret = Command<Commands::LandscapeClear>::Do(flags | DoCommandFlag::AllowRemoveWater, flat_tile);
	if (ret.Failed()) return ret;
	if (add_cost) cost.AddCost(ret.GetCost());

	TileIndex adjacent_tile = flat_tile + TileOffsByDiagDir(direction);
	if (!IsTileType(adjacent_tile, TileType::Water) || !IsTileFlat(adjacent_tile)) {
		return CommandCost(STR_ERROR_SITE_UNSUITABLE);
	}

	TileArea dock_area = TileArea(tile + ToTileIndexDiff(_dock_tileoffs_chkaround[direction]),
			_dock_w_chk[direction], _dock_h_chk[direction]);

	/* middle */
	Station *st = nullptr;
	ret = FindJoiningStation(StationID::Invalid(), station_to_join, adjacent, dock_area, &st);
	if (ret.Failed()) return ret;

	/* Distant join */
	if (st == nullptr && distant_join) st = Station::GetIfValid(station_to_join);

	ret = BuildStationPart(&st, flags, reuse, dock_area, StationNaming::Dock);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		st->ship_station.Add(tile);
		st->ship_station.Add(flat_tile);
		st->AddFacility(StationFacility::Dock, tile);

		st->rect.BeforeAddRect(dock_area.tile, dock_area.w, dock_area.h, StationRect::ADD_TRY);

		/* If the water part of the dock is on a canal, update infrastructure counts.
		 * This is needed as we've cleared that tile before.
		 * Clearing object tiles may result in water tiles which are already accounted for in the water infrastructure total.
		 * See: MakeWaterKeepingClass() */
		if (wc == WaterClass::Canal && !(HasTileWaterClass(flat_tile) && GetWaterClass(flat_tile) == WaterClass::Canal && IsTileOwner(flat_tile, _current_company))) {
			Company::Get(st->owner)->infrastructure.water++;
		}
		Company::Get(st->owner)->infrastructure.station += 2;

		MakeDock(tile, st->owner, st->index, direction, wc);
		RecordBlueprintUndoDock(tile, direction);
		UpdateStationDockingTiles(st);

		st->AfterStationTileSetChange(true, StationType::Dock);
		ZoningMarkDirtyStationCoverageArea(st);
	}

	return cost;
}

void RemoveDockingTile(TileIndex t)
{
	for (DiagDirection d : EnumRange(DiagDirection::End)) {
		TileIndex tile = t + TileOffsByDiagDir(d);
		if (!IsValidTile(tile)) continue;

		if (IsTileType(tile, TileType::Station)) {
			Station *st = Station::GetByTile(tile);
			if (st != nullptr) UpdateStationDockingTiles(st);
		} else if (IsTileType(tile, TileType::Industry)) {
			Station *neutral = Industry::GetByTile(tile)->neutral_station;
			if (neutral != nullptr) UpdateStationDockingTiles(neutral);
		}
	}
}

/**
 * Clear docking tile status from tiles around a removed dock, if the tile has
 * no neighbours which would keep it as a docking tile.
 * @param tile Ex-dock tile to check.
 */
void ClearDockingTilesCheckingNeighbours(TileIndex tile)
{
	assert(IsValidTile(tile));

	/* Clear and maybe re-set docking tile */
	for (DiagDirection d : EnumRange(DiagDirection::End)) {
		TileIndex docking_tile = tile + TileOffsByDiagDir(d);
		if (!IsValidTile(docking_tile)) continue;

		if (IsPossibleDockingTile(docking_tile)) {
			SetDockingTile(docking_tile, false);
			CheckForDockingTile(docking_tile);
		}
	}
}

/**
 * Find the part of a dock that is land-based
 * @param t Dock tile to find land part of
 * @return tile of land part of dock
 */
static TileIndex FindDockLandPart(TileIndex t)
{
	assert(IsDockTile(t));

	StationGfx gfx = GetStationGfx(t);
	if (gfx < GFX_DOCK_BASE_WATER_PART) return t;

	for (DiagDirection d : EnumRange(DiagDirection::End)) {
		TileIndex tile = t + TileOffsByDiagDir(d);
		if (!IsValidTile(tile)) continue;
		if (!IsDockTile(tile)) continue;
		if (GetStationGfx(tile) < GFX_DOCK_BASE_WATER_PART && tile + TileOffsByDiagDir(GetDockDirection(tile)) == t) return tile;
	}

	return INVALID_TILE;
}

/**
 * Remove a dock
 * @param tile TileIndex been queried
 * @param flags operation to perform
 * @return cost or failure of operation
 */
static CommandCost RemoveDock(TileIndex tile, DoCommandFlags flags)
{
	Station *st = Station::GetByTile(tile);
	CommandCost ret = CheckOwnership(st->owner);
	if (ret.Failed()) return ret;

	if (!IsDockTile(tile)) return CMD_ERROR;

	TileIndex tile1 = FindDockLandPart(tile);
	if (tile1 == INVALID_TILE) return CMD_ERROR;
	TileIndex tile2 = tile1 + TileOffsByDiagDir(GetDockDirection(tile1));

	ret = EnsureNoVehicleOnGround(tile1);
	if (ret.Succeeded()) ret = EnsureNoVehicleOnGround(tile2);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		ZoningMarkDirtyStationCoverageArea(st);

		DoClearSquare(tile1);
		MarkTileDirtyByTile(tile1);
		MakeWaterKeepingClass(tile2, st->owner);

		st->rect.AfterRemoveTile(st, tile1);
		st->rect.AfterRemoveTile(st, tile2);

		MakeShipStationAreaSmaller(st);
		if (st->ship_station.IsEmpty()) {
			st->docking_station.Clear();
			st->docking_tiles.clear();
			st->facilities.Reset(StationFacility::Dock);
			SetWindowClassesDirty(WindowClass::VehicleOrders);
		}

		Company::Get(st->owner)->infrastructure.station -= 2;

		st->AfterStationTileSetChange(false, StationType::Dock);

		ClearDockingTilesCheckingNeighbours(tile1);
		ClearDockingTilesCheckingNeighbours(tile2);

		for (Ship *s : Ship::IterateFrontOnly()) {
			/* Find all ships going to our dock. */
			if (s->current_order.GetDestination() != st->index) {
				continue;
			}

			/* Find ships that are marked as "loading" but are no longer on a
			 * docking tile. Force them to leave the station (as they were loading
			 * on the removed dock). */
			if (s->current_order.IsType(OT_LOADING) && !(IsDockingTile(s->tile) && IsShipDestinationTile(s->tile, st->index))) {
				s->LeaveStation();
			}

			/* If we no longer have a dock, mark the order as invalid and send
			 * the ship to the next order (or, if there is none, make it
			 * wander the world). */
			if (s->current_order.IsType(OT_GOTO_STATION) && !st->facilities.Test(StationFacility::Dock)) {
				s->SetDestTile(s->GetOrderStationLocation(st->index));
			}
		}
	}

	return CommandCost(ExpensesType::Construction, _price[Price::ClearStationDock]);
}

#include "table/station_land.h"
#include "table/clear_land.h"
#include "table/autorail.h"
#define _AutorailTilehSprite _autorail_slope_sprite_offsets

/**
 * Get station tile layout for a station type and its station gfx.
 * @param st Station type to draw.
 * @param gfx StationGfx of tile to draw.
 * @return Tile layout to draw.
 */
const DrawTileSprites *GetStationTileLayout(StationType st, uint8_t gfx)
{
	const auto &layouts = _station_display_datas[st];
	if (gfx >= layouts.size()) gfx &= 1;
	return layouts.data() + gfx;
}

/**
 * Check whether a sprite is a track sprite, which can be replaced by a non-track ground sprite and a rail overlay.
 * If the ground sprite is suitable, \a ground is replaced with the new non-track ground sprite, and \a overlay_offset
 * is set to the overlay to draw.
 * @param         ti             Positional info for the tile to decide snowyness etc. May be nullptr.
 * @param[in,out] ground         Groundsprite to draw.
 * @param[out]    overlay_offset Overlay to draw.
 * @return true if overlay can be drawn.
 */
bool SplitGroundSpriteForOverlay(const TileInfo *ti, SpriteID *ground, RailTrackOffset *overlay_offset)
{
	bool snow_desert;
	switch (*ground) {
		case SPR_RAIL_TRACK_X:
		case SPR_MONO_TRACK_X:
		case SPR_MGLV_TRACK_X:
			snow_desert = false;
			*overlay_offset = RTO_X;
			break;

		case SPR_RAIL_TRACK_Y:
		case SPR_MONO_TRACK_Y:
		case SPR_MGLV_TRACK_Y:
			snow_desert = false;
			*overlay_offset = RTO_Y;
			break;

		case SPR_RAIL_TRACK_X_SNOW:
		case SPR_MONO_TRACK_X_SNOW:
		case SPR_MGLV_TRACK_X_SNOW:
			snow_desert = true;
			*overlay_offset = RTO_X;
			break;

		case SPR_RAIL_TRACK_Y_SNOW:
		case SPR_MONO_TRACK_Y_SNOW:
		case SPR_MGLV_TRACK_Y_SNOW:
			snow_desert = true;
			*overlay_offset = RTO_Y;
			break;

		default:
			return false;
	}

	if (ti != nullptr) {
		/* Decide snow/desert from tile */
		switch (_settings_game.game_creation.landscape) {
			case LandscapeType::Arctic:
				snow_desert = (uint)ti->z > GetSnowLine() * TILE_HEIGHT;
				break;

			case LandscapeType::Tropic:
				snow_desert = GetTropicZone(ti->tile) == TropicZone::Desert;
				break;

			default:
				break;
		}
	}

	*ground = snow_desert ? SPR_FLAT_SNOW_DESERT_TILE : SPR_FLAT_GRASS_TILE;
	return true;
}

/**
 * Draw custom station foundations for a NewGRF station if provided.
 * @param statspec Custom NewGRF station.
 * @param st Station being drawn.
 * @param ti Tile being drawn.
 * @param gfx Graphics layout for tile.
 * @return true iff a custom foundation was drawn.
 */
static bool DrawCustomStationFoundations(const StationSpec *statspec, BaseStation *st, TileInfo *ti, StationGfx gfx)
{
	if (statspec == nullptr || !statspec->flags.Test(StationSpecFlag::CustomFoundations)) return false;

	/* Station has custom foundations.
	 * Check whether the foundation continues beyond the tile's upper sides. */
	uint edge_info = GetFoundationSpriteBlock(ti->tile);
	SpriteID image = GetCustomStationFoundationRelocation(statspec, st, ti->tile, gfx, edge_info);
	if (image == 0) return false;

	if (statspec->flags.Test(StationSpecFlag::ExtendedFoundations)) {
		/* Station provides extended foundations. */
		static constexpr uint8_t foundation_parts[] = {
			UINT8_MAX, UINT8_MAX, UINT8_MAX,         0, // Invalid,  Invalid,   Invalid,   SLOPE_SW
			UINT8_MAX,         1,         2,         3, // Invalid,  SLOPE_EW,  SLOPE_SE,  SLOPE_WSE
			UINT8_MAX,         4,         5,         6, // Invalid,  SLOPE_NW,  SLOPE_NS,  SLOPE_NWS
			        7,         8,         9,            // SLOPE_NE, SLOPE_ENW, SLOPE_SEN
		};
		assert(ti->tileh < std::size(foundation_parts));
		if (foundation_parts[ti->tileh] == UINT8_MAX) return false;

		AddSortableSpriteToDraw(image + foundation_parts[ti->tileh], PAL_NONE, *ti, {{}, {TILE_SIZE, TILE_SIZE, TILE_HEIGHT - 1}, {}});
	} else {
		/* Draw simple foundations, built up from 8 possible foundation sprites.
		 * Each set bit represents one of the eight composite sprites to be drawn.
		 * 'Invalid' entries will not drawn but are included for completeness. */
		static constexpr uint8_t composite_foundation_parts[] = {
			0b0000'0000, 0b1101'0001, 0b1110'0100, 0b1110'0000, // Invalid,  Invalid,   Invalid,   SLOPE_SW
			0b1100'1010, 0b1100'1001, 0b1100'0100, 0b1100'0000, // Invalid,  SLOPE_EW,  SLOPE_SE,  SLOPE_WSE
			0b1101'0010, 0b1001'0001, 0b1110'0100, 0b1010'0000, // Invalid,  SLOPE_NW,  SLOPE_NS,  SLOPE_NWS
			0b0100'1010, 0b0000'1001, 0b0100'0100,              // SLOPE_NE, SLOPE_ENW, SLOPE_SEN
		};
		assert(ti->tileh < std::size(composite_foundation_parts));

		uint8_t parts = composite_foundation_parts[ti->tileh];

		/* If foundations continue beyond the tile's upper sides then mask out the last two pieces. */
		if (HasBit(edge_info, 0)) ClrBit(parts, 6);
		if (HasBit(edge_info, 1)) ClrBit(parts, 7);

		/* We always have to draw at least one sprite, so if we have no parts to draw fall back to default foundation. */
		if (parts == 0) return false;

		StartSpriteCombine();
		for (uint i : SetBitIterator(parts)) {
			AddSortableSpriteToDraw(image + i, PAL_NONE, *ti, {{}, {TILE_SIZE, TILE_SIZE, TILE_HEIGHT - 1}, {}});
		}
		EndSpriteCombine();
	}

	OffsetGroundSprite(0, -static_cast<int>(TILE_HEIGHT));
	ti->z += ApplyPixelFoundationToSlope(Foundation::Leveled, ti->tileh);

	return true;
}

/**
 * Draw the reserved airport tracks of a tile if setting show reserved tracks is enabled.
 */
void DrawAirportTracks(const TileInfo *ti)
{
	assert(IsAirportTile(ti->tile));

	if (!MayHaveAirTracks(ti->tile)) return;

	if (IsRunwayStart(ti->tile))
	{
		PaletteID palette = IsLandingTypeTile(ti->tile) ? PALETTE_SEL_TILE_BLUE : PALETTE_SEL_TILE_RED;
		DrawSelectionSprite(SPR_SELECT_TILE + SlopeToSpriteOffset(ti->tileh), palette, ti,
				7, FoundationPart::Normal);
	}

	TrackBits trackbits = GetAirportTileTracks(ti->tile);
	TrackBits reserved = GetReservedAirportTracks(ti->tile);
	TrackBits runway_tracks = (IsRunway(ti->tile) && GetReservationAsRunway(ti->tile)) ?
			GetRunwayTracks(ti->tile) : TRACK_BIT_NONE;
	/* 虚占用: directions booked along planned routes, drawn blue wherever the
	 * real (yellow/red) occupancy does not already cover the track. */
	TrackBits booked = GetAircraftVirtualBookedTracks(ti->tile);
	Slope autorail_tileh = RemoveHalftileSlope(ti->tileh);

	/* No tracks: return */
	if ((trackbits | runway_tracks | booked) == TRACK_BIT_NONE) return;

	/* Draw unreserved normal tracks. */
	for (Track track : SetTrackBitIterator(trackbits)) {
		TrackBits tracks = TrackToTrackBits(track);
		if (((reserved | runway_tracks | booked) & tracks) != 0) continue;

		int offset = abs(_AutorailTilehSprite[autorail_tileh][track]);
		DrawGroundSpriteAt(SPR_AUTORAIL_BASE + offset, PALETTE_CRASH, 0, 0, TILE_HEIGHT);
	}

	/* Draw virtual bookings. */
	for (Track track : SetTrackBitIterator(booked & ~(reserved | runway_tracks))) {
		int offset = abs(_AutorailTilehSprite[autorail_tileh][track]);
		DrawGroundSpriteAt(SPR_AUTORAIL_BASE + offset, PALETTE_SEL_TILE_BLUE, 0, 0, TILE_HEIGHT);
	}

	/* Draw real taxi reservations (yellow) and runways (red). */
	for (Track track : SetTrackBitIterator(reserved | runway_tracks)) {
		TrackBits tracks = TrackToTrackBits(track);
		int offset = abs(_AutorailTilehSprite[autorail_tileh][track]);
		PaletteID palette = (runway_tracks & tracks) != 0 ? PALETTE_SEL_TILE_RED : PALETTE_SEL_TILE_YELLOW;
		DrawGroundSpriteAt(SPR_AUTORAIL_BASE + offset, palette, 0, 0, TILE_HEIGHT);
	}
}

static void DrawAirportFences(TileInfo *ti)
{
	assert(IsAirportTile(ti->tile));
	StationID st_id = GetStationIndex(ti->tile);

	static const SpriteBounds fence_bounds[4] = {
		{{0,  0, 0}, { 1, 16, 4}, {}}, // NE
		{{0, 16, 0}, {16,  1, 4}, {}}, // SE
		{{16, 0, 0}, { 1, 16, 4}, {}}, // SW
		{{0,  0, 0}, {16,  1, 4}, {}}, // NW
	};

	PaletteID palette = GetCompanyPalette(GetTileOwner(ti->tile));
	for (DiagDirection dir = DiagDirection::Begin; dir < DiagDirection::End; dir++) {
		TileIndex neighbour = TileAddByDiagDir(ti->tile, dir);
		if (IsValidTile(neighbour) && (IsAirportTileOfStation(neighbour, st_id) || IsTileType(neighbour, TileType::Object))) continue;
		AddSortableSpriteToDraw(SPR_TRACK_FENCE_FLAT_Y - (to_underlying(dir) % 2), palette,
			ti->x, ti->y, ti->z, fence_bounds[to_underlying(dir)]);
	}
}

uint8_t GetAirOffset(TileIndex tile)
{
	assert(IsAirportTile(tile));

	AirportTileType att = GetAirportTileType(tile);
	switch (att) {
		default:
			NOT_REACHED();
		case ATT_RUNWAY_MIDDLE: {
			return static_cast<uint8_t>(GetPlainRunwayDirections(tile));
		}
		case ATT_RUNWAY_END:
		case ATT_RUNWAY_START_NO_LANDING:
		case ATT_RUNWAY_START_ALLOW_LANDING: {
			uint8_t offset = AIRPORT_SPRITES_OFFSET_RUNWAYS_START;
			if (att == ATT_RUNWAY_END) offset = AIRPORT_SPRITES_OFFSET_RUNWAYS_END;
			if (att == ATT_RUNWAY_START_NO_LANDING) offset += AIRPORT_SPRITES_OFFSET_RUNWAYS_DONT_ALLOW_LANDING;
			return offset + static_cast<uint8_t>(GetRunwayExtremeDirection(tile));
		}
		case ATT_APRON_NORMAL:
		case ATT_APRON_HELIPAD:
		case ATT_APRON_HELIPORT:
		case ATT_APRON_BUILTIN_HELIPORT:
			return GetApronType(tile);
	}
}

static inline void DrawAirportGround(TileInfo *ti, const AirTypeInfo *ati, PaletteID palette)
{
	if (IsTileOnWater(ti->tile)) {
		DrawWaterClassGround(ti);
		return;
	}

	switch (GetAirportGround(ti->tile)) {
		case AG_GRASS:
			DrawClearLandTile(ti, GetAirportGroundDensity(ti->tile));
			break;
		case AG_DESERT:
		case AG_SNOW:
			DrawGroundSprite(_clear_land_sprites_snow_desert[GetAirportGroundDensity(ti->tile)] + SlopeToSpriteOffset(ti->tileh), PAL_NONE);
			break;
		case AG_AIRTYPE: {
			SpriteID image = ati->base_sprites.ground[0];
			DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, palette));
			break;
		}
	}
}

/**
 * Warn about an airport tile which claims to be infrastructure but does not refer to a
 * usable infrastructure sprite, and which is therefore drawn without its buildings.
 *
 * Such tiles should not exist, but they can be left behind by savegames of other patch packs
 * or by older versions of this patch pack. Drawing them anyway keeps the game playable,
 * instead of taking down the whole game over a single broken tile.
 *
 * @param tile The tile which cannot be drawn as an airport tile.
 * @param att The airport tile type of the tile.
 * @param at The infrastructure sprite of the tile.
 */
static void WarnInvalidAirportTile(TileIndex tile, AirportTileType att, uint at)
{
	Debug(misc, 1, "Station {}: airport tile {} has an invalid infrastructure sprite (type {}, sprite {}), drawing it without buildings",
			GetStationIndex(tile).base(), tile.base(), (unsigned)att, at);
}

/**
 * Draw an airport tile.
 * @param ti TileInfo of the tile to draw.
 */
static void DrawTile_Airport(TileInfo *ti)
{
	assert(IsAirportTile(ti->tile));

	const AirTypeInfo *ati = GetAirTypeInfo(GetAirType(ti->tile));
	const DrawTileSprites *t = nullptr;
	int32_t total_offset = 0;
	Owner owner = GetTileOwner(ti->tile);
	PaletteID palette = Company::IsValidID(owner) ? GetCompanyPalette(owner) : PALETTE_TO_GREY;

	if (ti->tileh != SLOPE_FLAT) DrawFoundation(ti, Foundation::Leveled);
	DrawAirportGround(ti, ati, palette);

	SpriteID image = 0;
	if (IsRunway(ti->tile)) image = ati->base_sprites.runways[GetAirOffset(ti->tile)];
	if (IsSimpleTrack(ti->tile)) {
		uint8_t index = GetTileAirportGfx(ti->tile);
		assert(index <= 21);
		if (index == 0) {
			if (GetAirportGround(ti->tile) != AG_AIRTYPE) {
				TrackBits tracks = GetAirportTileTracks(ti->tile);
				if ((tracks & TRACK_BIT_CROSS) != TRACK_BIT_NONE ||
						(tracks & TRACK_BIT_HORZ) == TRACK_BIT_HORZ ||
						(tracks & TRACK_BIT_VERT) == TRACK_BIT_VERT) {
					image = ati->base_sprites.ground[0];
				} else {
					if (tracks & TRACK_BIT_LEFT) {
						image = ati->base_sprites.ground[1];
						DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, palette));
					}
					if (tracks & TRACK_BIT_RIGHT) {
						image = ati->base_sprites.ground[2];
						DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, palette));
					}
					if (tracks & TRACK_BIT_UPPER) {
						image = ati->base_sprites.ground[3];
						DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, palette));
					}
					if (tracks & TRACK_BIT_LOWER) {
						image = ati->base_sprites.ground[4];
						DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, palette));
					}
					image = 0;
				}
			}
		} else {
			image = ati->base_sprites.ground[index - 1];
		}
	}

	/* Draw ground. */
	if (image != 0) DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, palette));

	/* Get the data of the sprites to draw, if any. */
	AirportTileType att = GetAirportTileType(ti->tile);
	switch (att) {
		case ATT_SIMPLE_TRACK:
		case ATT_RUNWAY_MIDDLE:
		case ATT_RUNWAY_START_ALLOW_LANDING:
		case ATT_RUNWAY_START_NO_LANDING:
		case ATT_RUNWAY_END:
			t = nullptr;
			break;

		case ATT_HANGAR_EXTENDED:
		case ATT_HANGAR_STANDARD: {
			total_offset = ati->base_sprites.ground[0];
			uint tile_sprites_offset = to_underlying(GetHangarDirection(ti->tile));
			t = &_airtype_display_datas_hangars[tile_sprites_offset + (HasAirportGroundSnow(ti->tile) ? 4 : 0)];
			break;
		}

		case ATT_APRON_NORMAL:
		case ATT_APRON_HELIPAD: {
			total_offset = ati->base_sprites.ground[0];
			t = &_airtype_display_datas_aprons[to_underlying(GetApronType(ti->tile))];
			break;
		}

		case ATT_APRON_HELIPORT: {
			total_offset = ati->base_sprites.ground[0] + to_underlying(GetAirportTileRotation(ti->tile)) + (HasAirportGroundSnow(ti->tile) ? 4 : 0);
			t = &_airtype_display_datas_aprons[to_underlying(GetApronType(ti->tile))];
			break;
		}

		case ATT_INFRASTRUCTURE_NO_CATCH: {
			total_offset = 0;
			AirportTiles at = GetTileAirportGfx(ti->tile);
			DiagDirection dir = GetAirportTileRotation(ti->tile);
			switch (at) {
				/* A missing NewGRF may leave a frame outside the built-in sequence. */
				case ATTG_NO_CATCH_FLAG:
					t = &_airtype_display_datas_flags[to_underlying(dir)][std::min<size_t>(GetAnimationFrame(ti->tile), std::size(_airtype_display_datas_flag_NE) - 1)];
					break;
				case ATTG_NO_CATCH_RADAR:
					t = &_airtype_display_datas_radar[std::min<size_t>(GetAnimationFrame(ti->tile), std::size(_airtype_display_datas_radar) - 1)];
					break;
				case ATTG_NO_CATCH_TOWER:
					total_offset = ati->base_sprites.ground[0] + (HasAirportGroundSnow(ti->tile) ? 4 : 0);
					t = &_airtype_display_datas_tower[to_underlying(dir)];
					break;
				case ATTG_NO_CATCH_TRANSMITTER:
					total_offset = ati->base_sprites.ground[0] + (HasAirportGroundSnow(ti->tile) ? 4 : 0);
					t = &_airtype_display_datas_transmitter[to_underlying(dir)];
					break;

				case ATTG_NO_CATCH_EMPTY:
				case ATTG_NO_CATCH_PIER:
					total_offset = ati->base_sprites.ground[0];
					t = &_airtype_display_datas[at * 4 + to_underlying(dir)];
					break;
				default:
					WarnInvalidAirportTile(ti->tile, att, at);
					t = nullptr;
					break;
			}
			break;
		}

		case ATT_INFRASTRUCTURE_WITH_CATCH: {
			total_offset = ati->base_sprites.ground[0];
			AirportTiles at = GetTileAirportGfx(ti->tile);
			DiagDirection dir = GetAirportTileRotation(ti->tile);
			switch (at) {
				default:
					WarnInvalidAirportTile(ti->tile, att, at);
					t = nullptr;
					break;
				case ATTG_WITH_CATCH_BUILDING_1:
				case ATTG_WITH_CATCH_BUILDING_2:
				case ATTG_WITH_CATCH_BUILDING_3:
				case ATTG_WITH_CATCH_BUILDING_FLAT:
				case ATTG_WITH_CATCH_BUILDING_TERMINAL:
					if (HasAirportGroundSnow(ti->tile)) total_offset += 20;
					t = &_airtype_display_datas[at * 4 + to_underlying(dir)];
					break;
			}
			break;
		}

		case ATT_WAITING_POINT:
			WarnInvalidAirportTile(ti->tile, att, GetTileAirportGfx(ti->tile));
			[[fallthrough]];
		case ATT_APRON_BUILTIN_HELIPORT:
			t = nullptr;
			break;

		default:
			WarnInvalidAirportTile(ti->tile, att, GetTileAirportGfx(ti->tile));
			t = nullptr;
			break;
	}

	if (t != nullptr) DrawRailTileSeq(ti, t, TransparencyOption::Buildings, total_offset, 0, palette);

	if (_show_airport_tracks) DrawAirportTracks(ti);

	if (IsApron(ti->tile) && IsBuiltInHeliportTile(ti->tile)) return;

	DrawAirportFences(ti);
}

void DrawTrackBits(TileInfo *ti, TrackBits track);

/** Classify a single platform mouth for drawing. Track continuity for trains is handled separately. */
enum class DiagonalPlatformEnd : uint8_t { Through, Capped, Bend };

static DiagonalPlatformEnd GetDiagonalPlatformEnd(TileIndex tile, Trackdir td)
{
	const DiagDirection exit = TrackdirToExitdir(td);
	const auto delta = TileIndexDiffCByDiagDir(exit);
	const TileIndex next = TileAddWrap(tile, delta.x, delta.y);
	if (next == INVALID_TILE || !IsRailStationTile(next) || GetStationIndex(next) != GetStationIndex(tile)) return DiagonalPlatformEnd::Capped;

	const bool diagonal = IsDiagonalRailStationTile(next);
	const Track track = diagonal ? TrackdirToTrack(NextTrackdir(td)) : DiagDirToDiagTrack(exit);
	if (!HasBit(GetRailStationPlatformBits(next), track)) return DiagonalPlatformEnd::Capped;
	if (!IsCompatibleRail(GetTileRailTypeByTrack(next, track), GetTileRailTypeByTrack(tile, TrackdirToTrack(td)))) return DiagonalPlatformEnd::Capped;
	if (GetRailPlatformHeight(next, track) != GetRailPlatformHeight(tile, TrackdirToTrack(td))) return DiagonalPlatformEnd::Capped;
	if (diagonal) return DiagonalPlatformEnd::Through;

	/* Only the built-in layout has the platform lips at world coordinates 5 and 11. */
	if (IsCustomStationSpecIndex(next)) return DiagonalPlatformEnd::Capped;
	return DiagonalPlatformEnd::Bend;
}

static void DrawDiagonalPlatform(TileInfo *ti, Track track, std::function<DiagonalPlatformEnd(Trackdir)> end_of = {})
{
	const bool vertical = track == TRACK_LEFT || track == TRACK_RIGHT;
	const bool lower_or_right = track == TRACK_LOWER || track == TRACK_RIGHT;
	const int cx = track == TRACK_LOWER || track == TRACK_LEFT ? 12 : 4;
	const int cy = lower_or_right ? 12 : 4;
	for (int end = 0; end < 2; ++end) {
		const Trackdir forward = TrackToTrackdir(track); // Screen east or south.
		const Trackdir td = end == 0 ? ReverseTrackdir(forward) : forward;
		const DiagDirection exit = TrackdirToExitdir(td);
		const auto mouth = end_of ? end_of(td) : GetDiagonalPlatformEnd(ti->tile, td);
		for (int side = 0; side < 2; ++side) {
			/* See media/baseset/diagonal_platforms.py. Inside and outside meet different
			 * points of the same diamond edge; the parallel lane uses the opposite bevel. */
			const bool outside = (side != 0) != lower_or_right;
			const int shape = mouth == DiagonalPlatformEnd::Through ? 0 : mouth == DiagonalPlatformEnd::Capped ? 1 : outside ? 3 : 2;
			const SpriteID sprite = SPR_DIAGONAL_PLATFORMS_BASE + (((vertical * 2 + end) * 2 + side) * 4 + shape);

			/* Sort each half at the centre of its own ledge, keeping the train between the two lips. */
			const int along = (end == 0 ? -1 : 1) * (mouth == DiagonalPlatformEnd::Bend ? (outside ? 3 : 1) : 2);
			const int across = side == 0 ? -3 : 3;
			const int8_t x = cx + (vertical ? along - across : across - along) - 2;
			const int8_t y = cy + along + across - 2;
			const SpriteBounds bounds{{x, y, 0}, {4, 4, 3}, {static_cast<int8_t>(cx - x), static_cast<int8_t>(cy - y), 0}};
			const bool transparent = IsTransparencySet(TransparencyOption::Buildings);
			if (mouth != DiagonalPlatformEnd::Bend || (exit != DiagDirection::SW && exit != DiagDirection::SE)) {
				AddSortableSpriteToDraw(sprite, PAL_NONE, *ti, bounds, transparent);
				continue;
			}

			/* The ordinary platform in front has an end face of its own. Sort the
			 * shared coping at that platform's surface, so the face cannot cut a
			 * notch in the white line. Keep the long ledge beside the train sorted
			 * on its own tile. Each pixel is submitted once, also in transparency. */
			const SubSprite *tip = nullptr;
			if (outside) {
				static const SubSprite west[] = {{-16, -64, 64, 64}, {-64, -64, -17, 64}};
				static const SubSprite east[] = {{-64, -64, 15, 64}, {16, -64, 64, 64}};
				static const SubSprite south[] = {{-64, -64, 64, 3}, {-64, 4, 64, 64}};
				const SubSprite *cut = vertical ? south : end == 0 ? west : east;
				AddSortableSpriteToDraw(sprite, PAL_NONE, *ti, bounds, transparent, &cut[0]);
				tip = &cut[1];
			}
			const bool x_axis = exit == DiagDirection::SW;
			const bool front = (side != 0) != (vertical && !x_axis);
			const int8_t lip = front ? 12 : 3;
			const int8_t tx = x_axis ? TILE_SIZE + 1 : lip;
			const int8_t ty = x_axis ? lip : TILE_SIZE + 1;
			const SpriteBounds joint{{tx, ty, 2}, {1, 1, 1}, {static_cast<int8_t>(cx - tx), static_cast<int8_t>(cy - ty), -2}};
			AddSortableSpriteToDraw(sprite, PAL_NONE, *ti, joint, transparent, tip);
		}
	}
}

/** Draw a buried diagonal platform, reusing the surface sprite layout. */
void DrawBuriedDiagonalPlatform(TileInfo &ti, Track track, int16_t level, const BaseStation &st)
{
	TileInfo platform = ti;
	platform.z = level * TILE_HEIGHT;
	platform.tileh = SLOPE_FLAT;
	DrawDiagonalPlatform(&platform, track, [&](Trackdir td) {
		const auto next = NextBuriedPlatformPosition(level, {ti.tile, td}, st.index.base());
		if (!next.has_value()) return DiagonalPlatformEnd::Capped;
		if (next->td == NextTrackdir(td)) return DiagonalPlatformEnd::Through;
		if (!IsDiagonalTrack(next->GetTrack())) return DiagonalPlatformEnd::Capped;

		/* Only the built-in straight platform has the platform lips at the bend. */
		if ((_buried_tracks.at({level, next->tile}).style >> 8) != 0) return DiagonalPlatformEnd::Capped;
		return DiagonalPlatformEnd::Bend;
	});
}

static void DrawDiagonalRailStation(TileInfo *ti, DrawTileProcParams params)
{
	const TileIndex tile = ti->tile;
	const TrackBits tracks = GetRailStationTrackBits(tile);
	TileInfo surface = *ti;
	surface.z += ApplyPixelFoundationToSlope(GetRailFoundation(surface.tileh, tracks), surface.tileh);
	if (!params.no_ground_tiles) DrawTrackBits(ti, tracks);
	if (params.min_visible_height <= 4 * ZOOM_BASE && !IsInvisibilitySet(TransparencyOption::Buildings)) {
		for (Track track : SetTrackBitIterator(GetRailStationPlatformBits(tile))) {
			TileInfo platform = surface;
			platform.z = GetRailPlatformHeight(tile, track) * TILE_HEIGHT;
			platform.tileh = SLOPE_FLAT;
			DrawDiagonalPlatform(&platform, track);
		}
	}
	if (HasRailCatenaryDrawn(GetRailType(tile), GetTileSecondaryRailTypeIfValid(tile))) DrawRailCatenary(&surface);
	if (HasSignals(tile)) {
		const TrackBits bare = GetSignallableTrackBits(tile);
		DrawSignals(tile, bare, GetRailTypeInfo(GetTileRailTypeByTrackBit(tile, bare)));
	}
	DrawBridgeMiddle(&surface);
}

/** @copydoc DrawTileProc */
static void DrawTile_Station(TileInfo *ti, DrawTileProcParams params)
{
	if (IsDiagonalRailStationTile(ti->tile)) {
		DrawDiagonalRailStation(ti, params);
		return;
	}
	if (IsAirportTile(ti->tile)) {
		if (const AirportTileGraphics *graphics = GetAirportTileGraphics(ti->tile); graphics != nullptr) {
			const StationGfx gfx = ResolveAirportTileGraphics(*graphics);
			if (gfx != INVALID_AIRPORTTILE && DrawNewAirportTile(ti, Station::GetByTile(ti->tile), AirportTileSpec::Get(gfx))) return;
		}
		if (HasAirtypeGfx(ti->tile)) {
			DrawTile_Airport(ti);
			return;
		}
	}

	const NewGRFSpriteLayout *layout = nullptr;
	SpriteLayoutProcessor processor; // owns heap, borrowed by tmp_layout and t
	DrawTileSpriteSpan tmp_layout;
	const DrawTileSprites *t = nullptr;
	int32_t total_offset;
	const RailTypeInfo *rti = nullptr;
	uint32_t relocation = 0;
	uint32_t ground_relocation = 0;
	BaseStation *st = nullptr;
	const StationSpec *statspec = nullptr;
	uint tile_layout = 0;

	if (HasStationRail(ti->tile)) {
		rti = GetRailTypeInfo(GetRailType(ti->tile));
		total_offset = rti->GetRailtypeSpriteOffset();

		if (IsCustomStationSpecIndex(ti->tile)) {
			/* look for customization */
			st = BaseStation::GetByTile(ti->tile);
			statspec = st->speclist[GetCustomStationSpecIndex(ti->tile)].spec;

			if (statspec != nullptr) {
				tile_layout = GetStationGfx(ti->tile);

				if (statspec->callback_mask.Test(StationCallbackMask::DrawTileLayout)) {
					uint16_t callback = GetStationCallback(CBID_STATION_DRAW_TILE_LAYOUT, 0, 0, statspec, st, ti->tile, INVALID_RAILTYPE);
					if (callback != CALLBACK_FAILED) tile_layout = (callback & ~1) + to_underlying(GetRailStationAxis(ti->tile));
				}

				/* Ensure the chosen tile layout is valid for this custom station */
				if (!statspec->renderdata.empty()) {
					layout = &statspec->renderdata[tile_layout < statspec->renderdata.size() ? tile_layout : (uint)GetRailStationAxis(ti->tile)];
					if (!layout->NeedsPreprocessing()) {
						t = layout;
						layout = nullptr;
					}
				}
			}
		}
	} else {
		total_offset = 0;
	}

	StationGfx gfx = GetStationGfx(ti->tile);
	if (IsAirport(ti->tile)) {
		gfx = GetAirportGfx(ti->tile);
		if (gfx >= NEW_AIRPORTTILE_OFFSET) {
			const AirportTileSpec *ats = AirportTileSpec::Get(gfx);
			if (ats->grf_prop.HasSpriteGroups() && DrawNewAirportTile(ti, Station::GetByTile(ti->tile), ats)) {
				return;
			}
			/* No sprite group (or no valid one) found, meaning no graphics associated.
			 * Use the substitute one instead */
			assert(ats->grf_prop.subst_id != INVALID_AIRPORTTILE);
			gfx = ats->grf_prop.subst_id;
		}
		const auto animation_frame = [ti](const auto &frames) {
			return &frames[std::min<size_t>(GetAnimationFrame(ti->tile), std::size(frames) - 1)];
		};
		switch (gfx) {
			case APT_RADAR_GRASS_FENCE_SW:
				t = animation_frame(_station_display_datas_airport_radar_grass_fence_sw);
				break;
			case APT_GRASS_FENCE_NE_FLAG:
				t = animation_frame(_station_display_datas_airport_flag_grass_fence_ne);
				break;
			case APT_RADAR_FENCE_SW:
				t = animation_frame(_station_display_datas_airport_radar_fence_sw);
				break;
			case APT_RADAR_FENCE_NE:
				t = animation_frame(_station_display_datas_airport_radar_fence_ne);
				break;
			case APT_GRASS_FENCE_NE_FLAG_2:
				t = animation_frame(_station_display_datas_airport_flag_grass_fence_ne_2);
				break;
		}
	}

	Owner owner = GetTileOwner(ti->tile);

	PaletteID palette;
	if (Company::IsValidID(owner)) {
		palette = GetCompanyPalette(owner);
	} else {
		/* Some stations are not owner by a company, namely oil rigs */
		palette = PALETTE_TO_GREY;
	}

	if (layout == nullptr && t == nullptr) t = GetStationTileLayout(GetStationType(ti->tile), gfx);

	/* don't show foundation for docks */
	if (ti->tileh != SLOPE_FLAT && !IsDock(ti->tile)) {
		if (!DrawCustomStationFoundations(statspec, st, ti, tile_layout)) {
			DrawFoundation(ti, Foundation::Leveled);
		}
	}

	bool draw_ground = false;

	if (IsBuoy(ti->tile)) {
		DrawWaterClassGround(ti);
		SpriteID sprite = GetCanalSprite(CanalFeature::Buoy, ti->tile);
		if (sprite != 0) total_offset = sprite - SPR_IMG_BUOY;
	} else if (IsDock(ti->tile) || ((IsOilRig(ti->tile) || IsBuiltInHeliportTile(ti->tile)) && IsTileOnWater(ti->tile))) {
		if (ti->tileh == SLOPE_FLAT) {
			DrawWaterClassGround(ti);
		} else {
			assert_tile(IsDock(ti->tile), ti->tile);
			TileIndex water_tile = ti->tile + TileOffsByDiagDir(GetDockDirection(ti->tile));
			WaterClass wc = HasTileWaterClass(water_tile) ? GetWaterClass(water_tile) : WaterClass::Invalid;
			if (wc == WaterClass::Sea) {
				DrawShoreTile(ti->tileh);
			} else {
				DrawClearLandTile(ti, 3);
			}
		}
	} else if (IsRoadWaypointTile(ti->tile)) {
		RoadBits bits = AxisToRoadBits(GetDriveThroughStopAxis(ti->tile));
		extern void DrawRoadBits(TileInfo *ti, RoadBits road, RoadBits tram, Roadside roadside, bool snow_or_desert, bool draw_catenary);
		DrawRoadBits(ti, GetRoadTypeRoad(ti->tile) != INVALID_ROADTYPE ? bits : RoadBits{},
				GetRoadTypeTram(ti->tile) != INVALID_ROADTYPE ? bits : RoadBits{},
				GetRoadWaypointRoadside(ti->tile), IsRoadWaypointOnSnowOrDesert(ti->tile), false);
	} else {
		if (layout != nullptr) {
			/* Sprite layout which needs preprocessing */
			bool separate_ground = statspec->flags.Test(StationSpecFlag::SeparateGround);
			processor = SpriteLayoutProcessor(*layout, total_offset, rti->fallback_railtype, 0, 0, separate_ground);
			for (uint8_t var10 : processor.Var10Values()) {
				uint32_t var10_relocation = GetCustomStationRelocation(statspec, st, ti->tile, INVALID_RAILTYPE, var10);
				processor.ProcessRegisters(var10, var10_relocation);
			}
			tmp_layout = processor.GetLayout();
			t = &tmp_layout;
			total_offset = 0;
		} else if (statspec != nullptr) {
			/* Simple sprite layout */
			ground_relocation = relocation = GetCustomStationRelocation(statspec, st, ti->tile, INVALID_RAILTYPE, 0);
			if (statspec->flags.Test(StationSpecFlag::SeparateGround)) {
				ground_relocation = GetCustomStationRelocation(statspec, st, ti->tile, INVALID_RAILTYPE, 1);
			}
			ground_relocation += rti->fallback_railtype;
		}

		draw_ground = true;
	}

	if (draw_ground && !IsAnyRoadStop(ti->tile)) {
		SpriteID image = t->ground.sprite;
		PaletteID pal  = t->ground.pal;
		RailTrackOffset overlay_offset;
		if (rti != nullptr && rti->UsesOverlay() && SplitGroundSpriteForOverlay(ti, &image, &overlay_offset)) {
			SpriteID ground = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Ground);
			DrawGroundSprite(image, PAL_NONE);
			DrawGroundSprite(ground + overlay_offset, PAL_NONE);

			if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && HasStationReservation(ti->tile)) {
				SpriteID overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay);
				DrawGroundSprite(overlay + overlay_offset, PALETTE_CRASH);
			}
		} else {
			image += HasBit(image, SPRITE_MODIFIER_CUSTOM_SPRITE) ? ground_relocation : total_offset;
			if (HasBit(pal, SPRITE_MODIFIER_CUSTOM_SPRITE)) pal += ground_relocation;
			DrawGroundSprite(image, GroundSpritePaletteTransform(image, pal, palette));

			/* PBS debugging, draw reserved tracks darker */
			if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && HasStationRail(ti->tile) && HasStationReservation(ti->tile)) {
				DrawGroundSprite(GetRailStationAxis(ti->tile) == Axis::X ? rti->base_sprites.single_x : rti->base_sprites.single_y, PALETTE_CRASH);
			}
		}
	}

	if (HasStationRail(ti->tile) && HasRailCatenaryDrawn(GetRailType(ti->tile))) DrawRailCatenary(ti);

	if (IsAnyRoadStop(ti->tile)) {
		RoadType road_rt = GetRoadTypeRoad(ti->tile);
		RoadType tram_rt = GetRoadTypeTram(ti->tile);
		const RoadTypeInfo *road_rti = road_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(road_rt);
		const RoadTypeInfo *tram_rti = tram_rt == INVALID_ROADTYPE ? nullptr : GetRoadTypeInfo(tram_rt);

		StationGfx view = GetStationGfx(ti->tile);
		StationType type = GetStationType(ti->tile);

		const RoadStopSpec *stopspec = GetRoadStopSpec(ti->tile);
		RoadStopDrawModes stop_draw_mode{};
		if (stopspec != nullptr) {
			stop_draw_mode = stopspec->draw_mode;
			st = BaseStation::GetByTile(ti->tile);
			const TileLayoutSpriteGroup *group = GetRoadStopLayout(ti, stopspec, st, type, view);
			if (group != nullptr) {
				if (stopspec->flags.Test(RoadStopSpecFlag::DrawModeRegister)) {
					stop_draw_mode = static_cast<RoadStopDrawModes>(GetRegister(0x100));
				}
				if (type == StationType::RoadWaypoint && stop_draw_mode.Test(RoadStopDrawMode::WaypGround)) {
					draw_ground = true;
				}
				processor = group->ProcessRegisters(nullptr);
				tmp_layout = processor.GetLayout();
				t = &tmp_layout;
			}
		}

		/* Draw ground sprite */
		if (draw_ground) {
			SpriteID image = t->ground.sprite;
			PaletteID pal  = t->ground.pal;
			image += HasBit(image, SPRITE_MODIFIER_CUSTOM_SPRITE) ? ground_relocation : total_offset;
			if (GB(image, 0, SPRITE_WIDTH) != 0) {
				if (HasBit(pal, SPRITE_MODIFIER_CUSTOM_SPRITE)) pal += ground_relocation;
				DrawGroundSprite(image, GroundSpritePaletteTransform(image, pal, palette));
			}
		}

		if (IsDriveThroughStopTile(ti->tile)) {
			if (type != StationType::RoadWaypoint && (stopspec == nullptr || stop_draw_mode.Test(RoadStopDrawMode::Overlay))) {
				uint sprite_offset = GetDriveThroughStopAxis(ti->tile) == Axis::X ? 1 : 0;
				DrawRoadOverlays(ti, PAL_NONE, road_rti, tram_rti, sprite_offset, sprite_offset);
			}

			DisallowedRoadDirections drd = GetDriveThroughStopDisallowedRoadDirections(ti->tile);
			if (drd != DRD_NONE && (stopspec == nullptr || !stopspec->flags.Test(RoadStopSpecFlag::NoOneWayOverlay)) && road_rt != INVALID_ROADTYPE) {
				SpriteID oneway = GetCustomRoadSprite(road_rti, ti->tile, RoadSpriteType::Oneway);
				if (oneway == 0) oneway = SPR_ONEWAY_BASE;
				DrawGroundSpriteAt(oneway + drd.base() - 1 + ((GetDriveThroughStopAxis(ti->tile) == Axis::X) ? 0 : 3), PAL_NONE, 8, 8, 0);
			}
		} else {
			/* Non-drivethrough road stops are only valid for roads. */
			assert_tile(road_rt != INVALID_ROADTYPE && tram_rt == INVALID_ROADTYPE, ti->tile);

			if ((stopspec == nullptr || stop_draw_mode.Test(RoadStopDrawMode::Road)) && road_rti->UsesOverlay()) {
				SpriteID ground = GetCustomRoadSprite(road_rti, ti->tile, RoadSpriteType::Roadstop);
				DrawGroundSprite(ground + view, PAL_NONE);
			}
		}

		if (stopspec == nullptr || !stopspec->flags.Test(RoadStopSpecFlag::NoCatenary)) {
			/* Draw road, tram catenary */
			DrawRoadCatenary(ti);
		}
	}

	if (IsRailWaypoint(ti->tile)) {
		/* Don't offset the waypoint graphics; they're always the same. */
		total_offset = 0;
	}

	DrawRailTileSeq(ti, t, TransparencyOption::Buildings, total_offset, relocation, palette);
	DrawBridgeMiddle(ti);
}

void StationPickerDrawSprite(int x, int y, StationType st, RailType railtype, RoadType roadtype, int image)
{
	int32_t total_offset = 0;
	PaletteID pal = GetCompanyPalette(_local_company);
	const DrawTileSprites *t = GetStationTileLayout(st, image);
	const RailTypeInfo *railtype_info = nullptr;

	if (railtype != INVALID_RAILTYPE) {
		railtype_info = GetRailTypeInfo(railtype);
		total_offset = railtype_info->GetRailtypeSpriteOffset();
	}

	SpriteID img = t->ground.sprite;
	RailTrackOffset overlay_offset;
	if (railtype_info != nullptr && railtype_info->UsesOverlay() && SplitGroundSpriteForOverlay(nullptr, &img, &overlay_offset)) {
		SpriteID ground = GetCustomRailSprite(railtype_info, INVALID_TILE, RailSpriteType::Ground);
		DrawSprite(img, PAL_NONE, x, y);
		DrawSprite(ground + overlay_offset, PAL_NONE, x, y);
	} else {
		DrawSprite(img + total_offset, HasBit(img, PALETTE_MODIFIER_COLOUR) ? pal : PAL_NONE, x, y);
	}

	if (roadtype != INVALID_ROADTYPE) {
		const RoadTypeInfo *roadtype_info = GetRoadTypeInfo(roadtype);
		if (image >= 4) {
			/* Drive-through stop */
			uint sprite_offset = 5 - image;

			/* Road underlay takes precedence over tram */
			if (roadtype_info->UsesOverlay()) {
				SpriteID ground = GetCustomRoadSprite(roadtype_info, INVALID_TILE, RoadSpriteType::Ground);
				DrawSprite(ground + sprite_offset, PAL_NONE, x, y);

				SpriteID overlay = GetCustomRoadSprite(roadtype_info, INVALID_TILE, RoadSpriteType::Overlay);
				if (overlay) DrawSprite(overlay + sprite_offset, PAL_NONE, x, y);
			} else if (RoadTypeIsTram(roadtype)) {
				DrawSprite(SPR_TRAMWAY_TRAM + sprite_offset, PAL_NONE, x, y);
			}
		} else {
			/* Bay stop */
			if (RoadTypeIsRoad(roadtype) && roadtype_info->UsesOverlay()) {
				SpriteID ground = GetCustomRoadSprite(roadtype_info, INVALID_TILE, RoadSpriteType::Roadstop);
				DrawSprite(ground + image, PAL_NONE, x, y);
			}
		}
	}

	/* Default waypoint has no railtype specific sprites */
	DrawRailTileSeqInGUI(x, y, t, (st == StationType::RailWaypoint || st == StationType::RoadWaypoint) ? 0 : total_offset, 0, pal);
}

/** @copydoc GetFoundationProc */
static Foundation GetFoundation_Station(TileIndex tile, Slope tileh)
{
	if (IsDiagonalRailStationTile(tile)) return GetRailFoundation(tileh, GetRailStationTrackBits(tile));
	return FlatteningFoundation(tileh);
}

/** @copydoc GetSlopePixelZProc */
static int GetSlopePixelZ_Station(TileIndex tile, uint x, uint y, bool ground_vehicle)
{
	if (!IsDiagonalRailStationTile(tile)) return GetSlopePixelZ_MaxZ(tile, x, y, ground_vehicle);
	const auto [slope, base] = GetFoundationSlope(tile);
	return base * TILE_HEIGHT + GetPartialPixelZ(x & (TILE_SIZE - 1), y & (TILE_SIZE - 1), slope);
}

static void FillTileDescRoadStop(TileIndex tile, TileDesc &td)
{
	RoadType road_rt = GetRoadTypeRoad(tile);
	RoadType tram_rt = GetRoadTypeTram(tile);
	Owner road_owner = INVALID_OWNER;
	Owner tram_owner = INVALID_OWNER;
	if (road_rt != INVALID_ROADTYPE) {
		const RoadTypeInfo *rti = GetRoadTypeInfo(road_rt);
		td.roadtype = rti->strings.name;
		td.road_speed = rti->max_speed / 2;
		road_owner = GetRoadOwner(tile, RoadTramType::Road);
	}

	if (tram_rt != INVALID_ROADTYPE) {
		const RoadTypeInfo *rti = GetRoadTypeInfo(tram_rt);
		td.tramtype = rti->strings.name;
		td.tram_speed = rti->max_speed / 2;
		tram_owner = GetRoadOwner(tile, RoadTramType::Tram);
	}

	if (IsDriveThroughStopTile(tile)) {
		/* Is there a mix of owners? */
		if ((tram_owner != INVALID_OWNER && tram_owner != td.owner[0]) ||
				(road_owner != INVALID_OWNER && road_owner != td.owner[0])) {
			uint i = 1;
			if (road_owner != INVALID_OWNER) {
				td.owner_type[i] = STR_LAND_AREA_INFORMATION_ROAD_OWNER;
				td.owner[i] = road_owner;
				i++;
			}
			if (tram_owner != INVALID_OWNER) {
				td.owner_type[i] = STR_LAND_AREA_INFORMATION_TRAM_OWNER;
				td.owner[i] = tram_owner;
			}
		}
	}
}

void FillTileDescRailStation(TileIndex tile, TileDesc &td)
{
	const StationSpec *spec = GetStationSpec(tile);

	if (spec != nullptr) {
		td.station_class = StationClass::Get(spec->class_index)->name;
		td.station_name  = spec->name;

		if (spec->grf_prop.HasGrfFile()) {
			const GRFConfig *gc = GetGRFConfig(spec->grf_prop.grfid);
			td.grf = gc->GetName();
		}
	}

	const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(tile));
	td.rail_speed = rti->max_speed;
	td.railtype = rti->strings.name;
}

void FillTileDescAirport(TileIndex tile, TileDesc &td)
{
	const AirportSpec *as = Station::GetByTile(tile)->airport.GetSpec();
	td.airport_class = AirportClass::Get(as->class_index)->name;
	td.airport_name = as->name;

	const AirportTileSpec *ats = AirportTileSpec::GetByTile(tile);
	td.airport_tile_name = ats->name;

	if (as->grf_prop.HasGrfFile()) {
		const GRFConfig *gc = GetGRFConfig(as->grf_prop.grfid);
		td.grf = gc->GetName();
	} else if (ats->grf_prop.HasGrfFile()) {
		const GRFConfig *gc = GetGRFConfig(ats->grf_prop.grfid);
		td.grf = gc->GetName();
	}
}

/** @copydoc GetTileDescProc */
static void GetTileDesc_Station(TileIndex tile, TileDesc &td)
{
	td.owner[0] = GetTileOwner(tile);
	td.build_date = BaseStation::GetByTile(tile)->build_date;

	if (IsAnyRoadStopTile(tile)) FillTileDescRoadStop(tile, td);
	if (HasStationRail(tile)) FillTileDescRailStation(tile, td);
	if (IsAirport(tile)) FillTileDescAirport(tile, td);

	StringID str;
	switch (GetStationType(tile)) {
		default: NOT_REACHED();
		case StationType::Rail:     str = STR_LAI_STATION_DESCRIPTION_RAILROAD_STATION; break;
		case StationType::Airport: {
			if (IsBuiltInHeliportTile(tile)) {
				/* Built-in heliport of an oil rig: report the owning industry. */
				const Industry *i = Station::GetByTile(tile)->industry;
				if (i != nullptr) {
					const IndustrySpec *is = GetIndustrySpec(i->type);
					td.owner[0] = i->owner;
					str = is->name;
					if (is->grf_prop.HasGrfFile()) td.grf = GetGRFConfig(is->grf_prop.grfid)->GetName();
					break;
				}
			}
			str = IsHangarTile(tile) ? STR_LAI_STATION_DESCRIPTION_AIRCRAFT_HANGAR : STR_LAI_STATION_DESCRIPTION_AIRPORT;
			break;
		}
		case StationType::Truck:    str = STR_LAI_STATION_DESCRIPTION_TRUCK_LOADING_AREA; break;
		case StationType::Bus:      str = STR_LAI_STATION_DESCRIPTION_BUS_STATION; break;
		case StationType::Oilrig: {
			const Industry *i = Station::GetByTile(tile)->industry;
			const IndustrySpec *is = GetIndustrySpec(i->type);
			td.owner[0] = i->owner;
			str = is->name;
			if (is->grf_prop.HasGrfFile()) td.grf = GetGRFConfig(is->grf_prop.grfid)->GetName();
			break;
		}
		case StationType::Dock:         str = STR_LAI_STATION_DESCRIPTION_SHIP_DOCK; break;
		case StationType::Buoy:         str = STR_LAI_STATION_DESCRIPTION_BUOY; break;
		case StationType::RailWaypoint: str = STR_LAI_STATION_DESCRIPTION_WAYPOINT; break;
		case StationType::RoadWaypoint: str = STR_LAI_STATION_DESCRIPTION_WAYPOINT; break;
	}
	td.str = str;
}

/** @copydoc GetTileTrackStatusProc */
static TrackStatus GetTileTrackStatus_Station(TileIndex tile, TransportType mode, uint sub_mode, DiagDirection side)
{
	TrackdirBits trackdirbits = TRACKDIR_BIT_NONE;

	switch (mode) {
		case TransportType::Rail:
			if (HasStationRail(tile) && !IsStationTileBlocked(tile)) {
				trackdirbits = TrackBitsToTrackdirBits(GetRailStationTrackBits(tile));
				if (!(sub_mode & TTSSM_NO_RED_SIGNALS) && HasSignals(tile)) {
					TrackdirBits red = TRACKDIR_BIT_NONE;
					for (Trackdir td : SetTrackdirBitIterator(TrackBitsToTrackdirBits(GetSignallableTrackBits(tile)))) {
						if (HasSignalOnTrackdir(tile, td) ? GetSignalStateByTrackdir(tile, td) == SignalState::Red : HasOnewaySignalBlockingTrackdir(tile, td)) {
							red |= TrackdirToTrackdirBits(td);
						}
					}
					return {trackdirbits, red};
				}
			}
			break;

		case TransportType::Water:
			/* buoy is coded as a station, it is always on open water */
			if (IsBuoy(tile)) {
				TrackBits trackbits = TRACK_BIT_ALL;
				/* remove tracks that connect NE map edge */
				if (TileX(tile) == 0) trackbits &= ~(TRACK_BIT_X | TRACK_BIT_UPPER | TRACK_BIT_RIGHT);
				/* remove tracks that connect NW map edge */
				if (TileY(tile) == 0) trackbits &= ~(TRACK_BIT_Y | TRACK_BIT_LEFT | TRACK_BIT_UPPER);
				trackdirbits = TrackBitsToTrackdirBits(trackbits);
			}
			break;

		case TransportType::Road:
			if (IsAnyRoadStop(tile)) {
				RoadTramType rtt = static_cast<RoadTramType>(GB(sub_mode, 0, 8));
				if (!HasTileRoadType(tile, rtt)) break;

				if (IsBayRoadStopTile(tile)) {
					DiagDirection dir = GetBayRoadStopDir(tile);
					if (side != DiagDirection::Invalid && dir != side) break;
					TrackBits trackbits = DiagDirToDiagTrackBits(dir);
					trackdirbits = TrackBitsToTrackdirBits(trackbits);
				} else {
					Axis axis = GetDriveThroughStopAxis(tile);
					if (side != DiagDirection::Invalid && axis != DiagDirToAxis(side)) break;
					TrackBits trackbits = AxisToTrackBits(axis);
					const uint drd_to_multiplier[DRD_END.base()] = { 0x101, 0x100, 0x1, 0x0 };
					DisallowedRoadDirections drd = (rtt == RoadTramType::Tram) ? DRD_NONE : GetDriveThroughStopDisallowedRoadDirections(tile);
					trackdirbits = (TrackdirBits)(trackbits * drd_to_multiplier[drd.base()]);
				}
			}
			break;

		default:
			break;
	}

	return {trackdirbits, TRACKDIR_BIT_NONE};
}

/** @copydoc TileLoopProc */
static void TileLoop_Station(TileIndex tile)
{
	auto *st = BaseStation::GetByTile(tile);
	switch (GetStationType(tile)) {
		case StationType::Airport:
			if (IsBuiltInHeliportTile(tile)) {
				/* Oil rig heliports behave like water tiles for the tile loop. */
				TileLoop_Water(tile);
				break;
			}
			TriggerAirportTileAnimation(Station::From(st), tile, AirportAnimationTrigger::TileLoop);
			break;

		case StationType::Rail:
		case StationType::RailWaypoint:
			TriggerStationAnimation(st, tile, StationAnimationTrigger::TileLoop);
			break;

		case StationType::Dock:
			if (!IsTileFlat(tile)) break; // only handle water part
			[[fallthrough]];

		case StationType::Oilrig: //(station part)
		case StationType::Buoy:
			TileLoop_Water(tile);
			break;

		case StationType::Truck:
		case StationType::Bus:
			TriggerRoadStopAnimation(st, tile, StationAnimationTrigger::TileLoop);
			break;

		case StationType::RoadWaypoint: {
			switch (_settings_game.game_creation.landscape) {
				case LandscapeType::Arctic:
					if (IsRoadWaypointOnSnowOrDesert(tile) != (GetTileZ(tile) > GetSnowLine())) {
						ToggleRoadWaypointOnSnowOrDesert(tile);
						MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
					}
					break;

				case LandscapeType::Tropic:
					if (GetTropicZone(tile) == TropicZone::Desert && !IsRoadWaypointOnSnowOrDesert(tile)) {
						ToggleRoadWaypointOnSnowOrDesert(tile);
						MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
					}
					break;

				default: break;
			}

			HouseZone new_zone = HouseZone::TownEdge;
			const Town *t = ClosestTownFromTile(tile, UINT_MAX);
			if (t != nullptr) {
				new_zone = GetTownRadiusGroup(t, tile);
			}

			/* Adjust road ground type depending on 'new_zone' */
			Roadside new_rs = new_zone != HouseZone::TownEdge ? Roadside::Paved : Roadside::Grass;
			Roadside cur_rs = GetRoadWaypointRoadside(tile);

			if (new_rs != cur_rs) {
				SetRoadWaypointRoadside(tile, cur_rs == Roadside::Barren ? new_rs : Roadside::Barren);
				MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
			}

			TriggerRoadStopAnimation(st, tile, StationAnimationTrigger::TileLoop);
			break;
		}

		default: break;
	}
}

/** @copydoc AnimateTileProc */
void AnimateTile_Station(TileIndex tile)
{
	if (HasStationRail(tile)) {
		AnimateStationTile(tile);
		return;
	}

	if (IsAirport(tile)) {
		AnimateAirportTile(tile);
		return;
	}

	if (IsAnyRoadStopTile(tile)) {
		AnimateRoadStopTile(tile);
		return;
	}
}

uint8_t GetAnimatedTileSpeed_Station(TileIndex tile)
{
	if (HasStationRail(tile)) {
		return GetStationTileAnimationSpeed(tile);
	}

	if (IsAirport(tile)) {
		return GetAirportTileAnimationSpeed(tile);
	}

	if (IsAnyRoadStopTile(tile)) {
		return GetRoadStopTileAnimationSpeed(tile);
	}
	return 0;
}

/** @copydoc ClickTileProc */
static bool ClickTile_Station(TileIndex tile)
{
	const BaseStation *bst = BaseStation::GetByTile(tile);

	if (bst->facilities.Test(StationFacility::Waypoint)) {
		ShowWaypointWindow(Waypoint::From(bst));
	} else if (IsHangarTile(tile)) {
		ShowDepotWindow(tile, VehicleType::Aircraft);
	} else {
		ShowStationViewWindow(bst->index);
	}
	return true;
}

/** Apply a service number and arm the native waypoint reversal as the front enters. */
bool HandleRailWaypointEntry(Train *consist, StationID station_id, uint clearance)
{
	if (!consist->current_order.IsType(OT_GOTO_WAYPOINT) || consist->current_order.GetDestination() != station_id) return false;
	consist->ApplyStationServiceNumber(consist->current_order);
	if (consist->reverse_distance == 0 && consist->current_order.GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) {
		const Train *front = consist->GetMovingFront();
		const bool buried = IsTrainOnBuriedRail(front);
		const uint length = consist->gcache.cached_total_length;
		consist->reverse_distance = length + clearance;
		if (buried) {
			/* The reserved runout holds the whole train. Its braking boundary
			 * is already measured to the leading buffer, not the vehicle centre. */
			const uint overhang = (front->gcache.cached_veh_length + !front->IsDrivingBackwards()) / 2;
			consist->reverse_distance -= std::min(length, overhang);
			/* Unlike a surface tile, entry below ground has no subsequent station
			 * callback. Arm the checkpoint before MakeWaiting replaces the order. */
			TrainShouldWaitForCoupleAtCheckpoint(consist, nullptr, station_id);
			const Train *primary = consist->Primary();
			Debug(buried, 1, "unit={} company={} veh={} buried-reverse: waypoint={} armed at ({},{},{}) order_index={} clearance={} distance={}",
					primary->unitnumber, primary->owner, primary->index, station_id, front->x_pos, front->y_pos, front->z_pos,
					consist->cur_real_order_index, clearance, consist->reverse_distance);
		}
		/* Keep the reversing waypoint current through the runout and turn.
		 * Untimed buried orders use the same arrival path with no dwell. */
		if (buried || consist->current_order.IsWaitTimetabled()) {
			consist->DeleteUnreachedImplicitOrders();
			UpdateVehicleTimetable(consist, true);
			consist->last_station_visited = station_id;
			SetWindowDirty(WindowClass::VehicleView, consist->index);
			consist->current_order.MakeWaiting();
			consist->current_order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
			return true;
		}
	}
	return false;
}

static VehicleEnterTileStates VehicleEnterTile_Station(Vehicle *v, TileIndex tile, int x, int y)
{
	if (v->type == VehicleType::Train) {
		Train *t = Train::From(v);
		Train *consist = t->Primary();
		StationID station_id = GetStationIndex(tile);
		if (t->IsMovingFront() && HandleRailWaypointEntry(consist, station_id)) return {};
		if (t->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) return {};
		if (!consist->IsPrimaryVehicle()) return {};
		{
			const Train *prev = t->GetMovingPrev();
			if (!(prev == nullptr || prev->flags.Test(VehicleRailFlag::BeyondPlatformEnd))) return {};
		}
		if (!HasStationTileRail(tile)) return {};
		if (!consist->current_order.ShouldStopAtStation(consist, station_id, IsRailWaypoint(tile))) return {};
		Trackdir td;
		if (tile == t->tile) {
			td = t->GetVehicleTrackdir();
		} else {
			/* On entry the vehicle still carries the track of the previous tile. */
			const DiagDirection entry = DiagdirBetweenTiles(t->tile, tile);
			if (!IsValidDiagDirection(entry)) return {};
			td = FindFirstTrackdir(TrackBitsToTrackdirBits(GetRailStationTrackBits(tile)) & DiagdirReachesTrackdirs(entry));
		}
		const RailPlatformPosition position{tile, td};
		if (!position.IsPlatform()) return {};

		int station_ahead;
		int station_length;
		const int target = GetTrainStopLocation(station_id, tile, t, true, &station_ahead, &station_length, td);
		/* A full piece can start eight steps into a tile-length interval after a bend. */
		const int stop = std::max(0, target) - (station_length - station_ahead);
		if (stop < 0 || stop >= position.PieceLength()) return {};
		if (!IsDiagonalTrackdir(td)) {
			x = GetTrainStraightTrackOffset(TrackdirToDirection(td), x, y);
		} else {
			DiagDirection dir = TrackdirToExitdir(td);
			x &= TILE_UNIT_MASK;
			y &= TILE_UNIT_MASK;
			if (DiagDirToAxis(dir) != Axis::X) std::swap(x, y);
			if (y != TILE_SIZE / 2) return {};
			if (dir != DiagDirection::SE && dir != DiagDirection::SW) x = TILE_SIZE - 1 - x;
		}
		{
			if (x == stop) {
				if (consist->UsingRealisticBraking() && consist->cur_speed > 15 && !(consist->lookahead != nullptr && consist->lookahead->flags.Test(TrainReservationLookAheadFlag::ApplyAdvisory))) {
					/* Travelling too fast, do not stop and report overshoot to player */
					if (consist->owner == _local_company) {
						EncodedString msg = GetEncodedString(STR_NEWS_TRAIN_OVERSHOT_STATION,
								consist->index,
								IsRailWaypointTile(tile) ? STR_WAYPOINT_NAME : STR_STATION_NAME,
								station_id);
						AddNewsItem(std::move(msg), NewsType::Advice, NewsStyle::Small, {NewsFlag::InColour, NewsFlag::VehicleParam0}, consist->index, station_id);
					}
					for (Train *u = consist; u != nullptr; u = u->Next()) {
						u->flags.Reset(VehicleRailFlag::BeyondPlatformEnd);
					}
					return {};
				}
				return VehicleEnterTileState::EnteredStation; // enter station
			} else if (x < stop) {
				if (consist->UsingRealisticBraking() && consist->cur_speed > 30) {
					/* Travelling too fast, take no action */
					return {};
				}
				consist->vehstatus.Set(VehState::TrainSlowing);
				uint16_t spd = std::max(0, (stop - x) * 20 - 15);
				if (spd < consist->cur_speed) consist->cur_speed = spd;
			}
		}
	} else if (v->type == VehicleType::Road) {
		RoadVehicle *rv = RoadVehicle::From(v);
		if (rv->state < RVSB_IN_ROAD_STOP && !IsReversingRoadTrackdir((Trackdir)rv->state) && rv->frame == 0) {
			if (IsStationRoadStop(tile) && rv->IsFrontEngine()) {
				/* Attempt to allocate a parking bay in a road stop */
				if (RoadStop::GetByTile(tile, GetRoadStopType(tile))->Enter(rv)) return {};
				return VehicleEnterTileState::CannotEnter;
			}
		}
	}

	return {};
}

/**
 * Run the watched cargo callback for all houses in the catchment area.
 * @param st Station.
 */
void TriggerWatchedCargoCallbacks(Station *st)
{
	/* Collect cargoes accepted since the last big tick. */
	CargoTypes cargoes{};
	for (CargoType cargo_type : EnumRange(NUM_CARGO)) {
		if (st->goods[cargo_type].status.Test(GoodsEntry::State::AcceptedBigtick)) cargoes.Set(cargo_type);
	}

	/* Anything to do? */
	if (cargoes.None()) return;

	/* Loop over all houses in the catchment. */
	BitmapTileIterator it(st->catchment_tiles);
	for (TileIndex tile = it; tile != INVALID_TILE; tile = ++it) {
		if (IsTileType(tile, TileType::House)) {
			TriggerHouseAnimation_WatchedCargoAccepted(tile, cargoes);
		}
	}
}

/**
 * This function is called for each station once every 250 ticks.
 * Not all stations will get the tick at the same time.
 * @param st the station receiving the tick.
 * @return true if the station is still valid (wasn't deleted)
 */
static bool StationHandleBigTick(BaseStation *st)
{
	if (st->IsExternalMarket()) return false;
	if (!st->IsInUse()) {
		if (++st->delete_ctr >= 8) delete st;
		return false;
	}

	if (Station::IsExpected(st)) {
		TriggerWatchedCargoCallbacks(Station::From(st));

		for (GoodsEntry &ge : Station::From(st)->goods) {
			ge.status.Reset(GoodsEntry::State::AcceptedBigtick);
		}
	}

	if (!st->facilities.Test(StationFacility::Waypoint)) UpdateStationAcceptance(Station::From(st), true);

	return true;
}

static inline void byte_inc_sat(uint8_t *p)
{
	uint8_t b = *p + 1;
	if (b != 0) *p = b;
}

/**
 * Truncate the cargo by a specific amount.
 * @param cs The type of cargo to perform the truncation for.
 * @param ge The goods entry, of the station, to truncate.
 * @param amount The amount to truncate the cargo by.
 */
static void TruncateCargo(const CargoSpec *cs, GoodsEntry *ge, uint amount = UINT_MAX)
{
	/* If truncating also punish the source stations' ratings to
	 * decrease the flow of incoming cargo. */

	if (ge->data == nullptr) return;

	StationCargoAmountMap waiting_per_source;
	ge->data->cargo.Truncate(amount, &waiting_per_source);
	for (StationCargoAmountMap::iterator i(waiting_per_source.begin()); i != waiting_per_source.end(); ++i) {
		Station *source_station = Station::GetIfValid(i->first);
		if (source_station == nullptr) continue;

		GoodsEntry &source_ge = source_station->goods[cs->Index()];
		if (i->second > source_ge.max_waiting_cargo) {
			source_ge.max_waiting_cargo += (i->second - source_ge.max_waiting_cargo) / 4;
		}
	}
}

bool GetNewGrfRating(const Station *st, const CargoSpec *cs, const GoodsEntry *ge, int *new_grf_rating)
{
	*new_grf_rating = 0;
	bool is_using_newgrf_rating = false;

	/* Perform custom station rating. If it succeeds the speed, days in transit and
	 * waiting cargo ratings must not be executed. */

	/* NewGRFs expect last speed to be 0xFF when no vehicle has arrived yet. */
	uint last_speed = ge->HasVehicleEverTriedLoading() && ge->IsSupplyAllowed() ? ge->last_speed : 0xFF;

	uint32_t var18 = std::min<uint>(ge->time_since_pickup, 0xFFu)
		| (std::min<uint>(ge->max_waiting_cargo, 0xFFFFu) << 8)
		| (std::min<uint>(last_speed, 0xFFu) << 24);
	/* Convert to the 'old' vehicle types */
	uint32_t var10 = (ge->last_vehicle_type == VehicleType::Invalid) ? 0x0 : (to_underlying(ge->last_vehicle_type) + 0x10);
	uint16_t callback = GetCargoCallback(CBID_CARGO_STATION_RATING_CALC, var10, var18, cs);
	if (callback != CALLBACK_FAILED) {
		is_using_newgrf_rating = true;
		*new_grf_rating = GB(callback, 0, 14);

		/* Simulate a 15 bit signed value */
		if (HasBit(callback, 14)) *new_grf_rating -= 0x4000;
	}

	return is_using_newgrf_rating;
}

int GetSpeedRating(const GoodsEntry *ge)
{
	const int b = ge->last_speed - 85;

	return (b >= 0) ? (b >> 2) : 0;
}

int GetWaitTimeRating(const CargoSpec *cs, const GoodsEntry *ge)
{
	int rating = 0;

	uint wait_time = ge->time_since_pickup;

	if (_settings_game.station.cargo_class_rating_wait_time) {
		if (cs->classes.Test(CargoClass::Passengers)) {
			wait_time *= 3;
		} else if (cs->classes.Test(CargoClass::Refrigerated)) {
			wait_time *= 2;
		} else if (cs->classes.Any({CargoClass::Mail, CargoClass::Armoured, CargoClass::Express})) {
			wait_time += (wait_time >> 1);
		} else if (cs->classes.Any({CargoClass::Bulk, CargoClass::Liquid})) {
			wait_time >>= 2;
		}
	}

	if (ge->last_vehicle_type == VehicleType::Ship) wait_time >>= 2;
	if (wait_time <= 21) rating += 25;
	if (wait_time <= 12) rating += 25;
	if (wait_time <= 6) rating += 45;
	if (wait_time <= 3) rating += 35;

	return rating;
}

int GetWaitingCargoRating(const Station *st, const GoodsEntry *ge)
{
	int rating = -90;

	uint normalised_max_waiting_cargo = ge->max_waiting_cargo;

	if (_settings_game.station.station_size_rating_cargo_amount) {
		normalised_max_waiting_cargo *= 8;
		if (st->station_tiles > 1) normalised_max_waiting_cargo /= st->station_tiles;
	}

	if (normalised_max_waiting_cargo <= 1500) rating += 55;
	if (normalised_max_waiting_cargo <= 1000) rating += 35;
	if (normalised_max_waiting_cargo <= 600) rating += 10;
	if (normalised_max_waiting_cargo <= 300) rating += 20;
	if (normalised_max_waiting_cargo <= 100) rating += 10;

	return rating;
}

int GetStatueRating(const Station *st)
{
	return Company::IsValidID(st->owner) && st->town->statues.Test(st->owner) ? 26 : 0;
}

int GetVehicleAgeRating(const GoodsEntry *ge)
{
	int rating = 0;

	const uint8_t age = ge->last_age;

	if (age < 30) rating += 10;
	if (age < 20) rating += 10;
	if (age < 10) rating += 13;

	return rating;
}

int GetTargetRating(const Station *st, const CargoSpec *cs, const GoodsEntry *ge)
{
	bool skip = false;
	int rating = 0;

	if (_cheats.station_rating.value) {
		rating = 255;
		skip = true;
	} else if (cs->callback_mask.Test(CargoCallbackMask::StationRatingCalc)) {
		int new_grf_rating;

		if (GetNewGrfRating(st, cs, ge, &new_grf_rating)) {
			skip = true;
			rating = new_grf_rating;
		}
	}

	if (!skip) {
		rating += GetSpeedRating(ge);
		rating += GetWaitTimeRating(cs, ge);
		rating += GetWaitingCargoRating(st, ge);
	}

	rating += GetStatueRating(st);
	rating += GetVehicleAgeRating(ge);

	return ClampTo<uint8_t>(rating);
}

static void UpdateStationRating(Station *st);

/** Crowded platforms lose their longest-waiting passengers, whichever company
 * would have carried them. Runs once per rating cycle, ahead of the rating. */
static void UpdateStationPassengerLeaving(Station *st)
{
	const auto &lg = _settings_game.linkgraph;
	if (lg.passenger_leave_factor == 0) return;
	for (const CargoSpec *cs : CargoSpec::Iterate()) {
		if (!IsCargoInClass(cs->Index(), CargoClass::Passengers)) continue;
		GoodsEntry &ge = st->goods[cs->Index()];
		if (ge.data == nullptr) continue;
		StationCargoList &cargo = ge.data->cargo;
		const uint64_t waiting = cargo.TotalCount();
		if (waiting <= lg.passenger_leave_capacity) continue;
		const uint64_t over = waiting - lg.passenger_leave_capacity;
		/* TotalCount() is a uint, so waiting * over fits in uint64_t exactly.
		 * Re-divide the factor scaling so MSVC (which has no __int128) keeps
		 * the same result as the other compilers, saturating at UINT_MAX. */
		const uint64_t capacity = lg.passenger_leave_capacity;
		const uint64_t limit = static_cast<uint64_t>(UINT_MAX) * 100;
		const uint64_t product = waiting * over;
		const uint64_t factor = lg.passenger_leave_factor;
		const uint64_t quotient = product / capacity;
		const uint64_t remainder = product % capacity;
		uint64_t scaled = factor != 0 && quotient > limit / factor ? limit : factor * quotient;
		if (scaled < limit) {
			const uint64_t rest = (factor * remainder) / capacity;
			scaled = rest >= limit - scaled ? limit : scaled + rest;
		}
		const uint64_t leaving = scaled / 100;
		cargo.Abandon(leaving > UINT_MAX ? UINT_MAX : static_cast<uint>(leaving), lg.passenger_ticketing);
	}
}

static void UpdateStationRating(Station *st)
{
	bool waiting_changed = false;

	byte_inc_sat(&st->time_since_load);
	byte_inc_sat(&st->time_since_unload);

	for (const CargoSpec *cs : CargoSpec::Iterate()) {
		GoodsEntry *ge = &st->goods[cs->Index()];

		/* Slowly increase the rating back to its original level in the case we
		 *  didn't deliver cargo yet to this station. This happens when a bribe
		 *  failed while you didn't moved that cargo yet to a station. */
		if (!ge->HasRating() && ge->rating < INITIAL_STATION_RATING) {
			ge->rating++;
		}

		/* Only change the rating if we are moving this cargo */
		if (ge->HasRating()) {
			byte_inc_sat(&ge->time_since_pickup);

			if (ge->time_since_pickup == 255 && _settings_game.order.selectgoods && _settings_game.station.truncate_cargo) {
				ge->status.Reset(GoodsEntry::State::Rating);
				ge->last_speed = 0;
				TruncateCargo(cs, ge);
				waiting_changed = true;
				continue;
			}

			{
				int rating = GetTargetRating(st, cs, ge);

				uint waiting = ge->CargoAvailableCount();

				/* num_dests is at least 1 if there is any cargo as
				 * StationID::Invalid() is also a destination.
				 */
				const uint num_dests = ge->data != nullptr ? (uint)ge->data->cargo.Packets()->MapSize() : 0;

				/* Average amount of cargo per next hop, but prefer solitary stations
				 * with only one or two next hops. They are allowed to have more
				 * cargo waiting per next hop.
				 * With manual cargo distribution waiting_avg = waiting / 2 as then
				 * StationID::Invalid() is the only destination.
				 */
				const uint waiting_avg = waiting / (num_dests + 1);

				const int old_rating = ge->rating; // old rating

				/* only modify rating in steps of -2, -1, 0, 1 or 2 */
				ge->rating = rating = ClampTo<uint8_t>(old_rating + Clamp(rating - old_rating, -2, 2));

				/* if rating is <= 64 and more than 100 items waiting on average per destination,
				 * remove some random amount of goods from the station */
				if (rating <= 64 && waiting_avg >= 100) {
					int dec = Random() & 0x1F;
					if (waiting_avg < 200) dec &= 7;
					waiting -= (dec + 1) * num_dests;
					waiting_changed = true;
				}

				/* if rating is <= 127 and there are any items waiting, maybe remove some goods. */
				if (rating <= 127 && waiting != 0) {
					uint32_t r = Random();
					if (rating <= (int)GB(r, 0, 7)) {
						/* Need to have int, otherwise it will just overflow etc. */
						waiting = std::max((int)waiting - (int)((GB(r, 8, 2) + 1) * num_dests), 0);
						waiting_changed = true;
					}
				}

				/* At some point we really must cap the cargo. Previously this
				 * was a strict 4095, but now we'll have a less strict, but
				 * increasingly aggressive truncation of the amount of cargo. */
				static const uint WAITING_CARGO_THRESHOLD  = 1 << 12;
				static const uint WAITING_CARGO_CUT_FACTOR = 1 <<  6;
				static const uint MAX_WAITING_CARGO        = 1 << 15;

				uint normalised_waiting_cargo_threshold = WAITING_CARGO_THRESHOLD;
				if (_settings_game.station.station_size_rating_cargo_amount) {
					if (st->station_tiles > 1) normalised_waiting_cargo_threshold *= st->station_tiles;
					normalised_waiting_cargo_threshold /= 8;
				}

				if (waiting > normalised_waiting_cargo_threshold) {
					const uint difference = waiting - normalised_waiting_cargo_threshold;
					waiting -= (difference / WAITING_CARGO_CUT_FACTOR);
					const uint normalised_max_waiting_cargo = normalised_waiting_cargo_threshold * (MAX_WAITING_CARGO / WAITING_CARGO_THRESHOLD);
					waiting = std::min(waiting, normalised_max_waiting_cargo);
					waiting_changed = true;
				}

				/* We can't truncate cargo that's already reserved for loading.
				 * Thus StoredCount() here. */
				if (waiting_changed && waiting < ge->CargoAvailableCount()) {
					/* Feed back the exact own waiting cargo at this station for the
					 * next rating calculation. */
					ge->max_waiting_cargo = 0;
					if (_settings_game.station.truncate_cargo) {
						TruncateCargo(cs, ge, ge->CargoAvailableCount() - waiting);
					}
				} else {
					/* If the average number per next hop is low, be more forgiving. */
					ge->max_waiting_cargo = waiting_avg;
				}
			}
		}
	}

	StationID index = st->index;

	if (waiting_changed) {
		SetWindowDirty(WindowClass::StationView, index); // update whole window
	} else {
		SetWindowWidgetDirty(WindowClass::StationView, index, WID_SV_ACCEPT_RATING_LIST); // update only ratings list
	}
}

/**
 * Reroute cargo of type c at station st or in any vehicles unloading there.
 * Make sure the cargo's new next hop is neither "avoid" nor "avoid2".
 * @param st Station to be rerouted at.
 * @param cargo Type of cargo.
 * @param avoid Original next hop of cargo, avoid this.
 * @param avoid2 Another station to be avoided when rerouting.
 */
void RerouteCargo(Station *st, CargoType cargo, StationID avoid, StationID avoid2)
{
	GoodsEntry &ge = st->goods[cargo];

	/* Reroute cargo in station. */
	if (ge.data != nullptr) ge.data->cargo.Reroute(UINT_MAX, &ge.data->cargo, avoid, avoid2, &ge);

	/* Reroute cargo staged to be transferred. */
	for (Vehicle *v : st->loading_vehicles) {
		for (Vehicle *u = v; u != nullptr; u = u->Next()) {
			if (u->cargo_type != cargo) continue;
			u->cargo.Reroute(UINT_MAX, &u->cargo, avoid, avoid2, &ge);
		}
	}
}

/**
 * Reroute cargo of type c from source at station st or in any vehicles unloading there.
 * Make sure the cargo's new next hop is neither "avoid" nor "avoid2".
 * @param st Station to be rerouted at.
 * @param c Type of cargo.
 * @param source Source station.
 * @param avoid Original next hop of cargo, avoid this.
 * @param avoid2 Another station to be avoided when rerouting.
 */
void RerouteCargoFromSource(Station *st, CargoType c, StationID source, StationID avoid, StationID avoid2)
{
	GoodsEntry &ge = st->goods[c];

	/* Reroute cargo in station. */
	if (ge.data != nullptr) ge.data->cargo.RerouteFromSource(UINT_MAX, &ge.data->cargo, source, avoid, avoid2, &ge);

	/* Reroute cargo staged to be transferred. */
	for (Vehicle *v : st->loading_vehicles) {
		for (; v != nullptr; v = v->Next()) {
			if (v->cargo_type != c) continue;
			v->cargo.RerouteFromSource(UINT_MAX, &v->cargo, source, avoid, avoid2, &ge);
		}
	}
}

robin_hood::unordered_flat_set<VehicleID> _delete_stale_links_vehicle_cache;

void ClearDeleteStaleLinksVehicleCache()
{
	_delete_stale_links_vehicle_cache.clear();
}

/**
 * Check all next hops of cargo packets in this station for existence of a
 * a valid link they may use to travel on. Reroute any cargo not having a valid
 * link and remove timed out links found like this from the linkgraph. We're
 * not all links here as that is expensive and useless. A link no one is using
 * doesn't hurt either.
 * @param from Station to check.
 */
void DeleteStaleLinks(Station *from)
{
	for (CargoType cargo : EnumRange(NUM_CARGO)) {
		const bool auto_distributed = (_settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual);
		GoodsEntry &ge = from->goods[cargo];
		LinkGraph *lg = LinkGraph::GetIfValid(ge.link_graph);
		if (lg == nullptr) continue;
		lg->MutableIterateEdgesFromNode(ge.node, [&](LinkGraph::EdgeIterationHelper edge_helper) -> LinkGraph::EdgeIterationResult {
			Edge edge = edge_helper.GetEdge();
			NodeID to_id = edge_helper.to_id;

			LinkGraph::EdgeIterationResult result = LinkGraph::EdgeIterationResult::None;

			Station *to = Station::Get((*lg)[to_id].Station());
			assert(to->goods[cargo].node == to_id);
			assert(EconTime::CurDate() >= edge.LastUpdate());
			const EconTime::DateDelta timeout{std::max<int>((LinkGraph::MIN_TIMEOUT_DISTANCE + (DistanceManhattan(from->xy, to->xy) >> 3)) / DayLengthFactor(), 1)};
			if (edge.LastAircraftUpdate() != EconTime::INVALID_DATE && (EconTime::CurDate() - edge.LastAircraftUpdate()) > timeout) {
				edge.ClearAircraft();
			}
			if ((EconTime::CurDate() - edge.LastUpdate()) > timeout) {
				bool updated = false;

				if (auto_distributed) {
					/* Have all vehicles refresh their next hops before deciding to
					 * remove the node. */
					std::vector<Vehicle *> vehicles;
					for (const OrderList *l : OrderList::Iterate()) {
						bool found_from = false;
						bool found_to = false;
						for (const Order *order : l->Orders()) {
							if (!order->IsType(OT_GOTO_STATION) && !order->IsType(OT_IMPLICIT) && !order->IsExternalTripOrder()) continue;
							const StationID endpoint = order->IsExternalTripOrder() ? GetExternalOrderStation(order) : order->GetDestination().ToStationID();
							if (endpoint == from->index) {
								found_from = true;
								if (found_to) break;
							} else if (endpoint == to->index) {
								found_to = true;
								if (found_from) break;
							}
						}
						if (!found_to || !found_from) continue;
						Vehicle *first_shared = l->GetFirstSharedVehicle();
						/* Player-created schedule lists may have no vehicles at all. */
						if (first_shared == nullptr) continue;
						vehicles.push_back(first_shared);
					}

					auto iter = vehicles.begin();
					while (iter != vehicles.end()) {
						Vehicle *v = *iter;

						auto res = _delete_stale_links_vehicle_cache.insert(v->index);
						// Only run LinkRefresher if vehicle was not already in the cache
						if (res.second) {
							/* Do not refresh links of vehicles that have been stopped in depot for a long time. */
							if (!v->IsStoppedInDepot() || (EconTime::CurDate() - v->date_of_last_service) <=
									LinkGraph::STALE_LINK_DEPOT_TIMEOUT) {
								edge_helper.RecordSize();
								LinkRefresher::Run(v, false); // Don't allow merging. Otherwise lg might get deleted.
								if (edge_helper.RefreshIterationIfSizeChanged()) {
									edge = edge_helper.GetEdge();
								}
							}
						}
						if (edge.LastUpdate() == EconTime::CurDate()) {
							updated = true;
							break;
						}

						Vehicle *next_shared = v->NextShared();
						if (next_shared) {
							*iter = next_shared;
							++iter;
						} else {
							iter = vehicles.erase(iter);
						}

						if (iter == vehicles.end()) iter = vehicles.begin();
					}
				}

				if (!updated) {
					/* If it's still considered dead remove it. */
					result = LinkGraph::EdgeIterationResult::EraseEdge;
					if (ge.data != nullptr) ge.data->flows.DeleteFlows(to->index);
					RerouteCargo(from, cargo, to->index, from->index);
				}
			} else if (edge.LastUnrestrictedUpdate() != EconTime::INVALID_DATE && (EconTime::CurDate() - edge.LastUnrestrictedUpdate()) > timeout) {
				edge.Restrict();
				if (ge.data != nullptr) ge.data->flows.RestrictFlows(to->index);
				RerouteCargo(from, cargo, to->index, from->index);
			} else if (edge.LastRestrictedUpdate() != EconTime::INVALID_DATE && (EconTime::CurDate() - edge.LastRestrictedUpdate()) > timeout) {
				edge.Release();
			}

			return result;
		});
		assert(_scaled_tick_counter >= lg->LastCompression());
		if ((_scaled_tick_counter - lg->LastCompression()) > LinkGraph::COMPRESSION_INTERVAL) {
			lg->Compress();
		}
	}
}

/**
 * Increase capacity for a link stat given by station cargo and next hop.
 * @param st Station to get the link stats from.
 * @param cargo Cargo to increase stat for.
 * @param next_station_id Station the consist will be travelling to next.
 * @param capacity Capacity to add to link stat.
 * @param usage Usage to add to link stat.
 * @param time The travel time for the link.
 * @param modes Update modes to be applied.
 */
void IncreaseStats(Station *st, CargoType cargo, StationID next_station_id, uint capacity, uint usage, uint32_t time, EdgeUpdateModes modes)
{
	GoodsEntry &ge1 = st->goods[cargo];
	Station *st2 = Station::Get(next_station_id);
	GoodsEntry &ge2 = st2->goods[cargo];
	LinkGraph *lg = nullptr;
	if (ge1.link_graph == LinkGraphID::Invalid()) {
		if (ge2.link_graph == LinkGraphID::Invalid()) {
			if (LinkGraph::CanAllocateItem()) {
				lg = LinkGraph::Create(cargo);
				LinkGraphSchedule::instance.Queue(lg);
				ge2.link_graph = lg->index;
				ge2.node = lg->AddNode(st2);
			} else {
				Debug(misc, 0, "Can't allocate link graph");
			}
		} else {
			lg = LinkGraph::Get(ge2.link_graph);
		}
		if (lg) {
			ge1.link_graph = lg->index;
			ge1.node = lg->AddNode(st);
		}
	} else if (ge2.link_graph == LinkGraphID::Invalid()) {
		lg = LinkGraph::Get(ge1.link_graph);
		ge2.link_graph = lg->index;
		ge2.node = lg->AddNode(st2);
	} else {
		lg = LinkGraph::Get(ge1.link_graph);
		if (ge1.link_graph != ge2.link_graph) {
			LinkGraph *lg2 = LinkGraph::Get(ge2.link_graph);
			if (lg->Size() < lg2->Size()) {
				LinkGraphSchedule::instance.Dequeue(lg);
				lg2->Merge(lg); // Updates GoodsEntries of lg
				lg = lg2;
			} else {
				LinkGraphSchedule::instance.Dequeue(lg2);
				lg->Merge(lg2); // Updates GoodsEntries of lg2
			}
		}
	}
	if (lg != nullptr) {
		lg->UpdateEdge(ge1.node, ge2.node, capacity, usage, time, modes);
	}
}

/* called for every station each tick */
static void StationHandleSmallTick(BaseStation *st)
{
	if (st->facilities.Test(StationFacility::Waypoint) || !st->IsInUse()) return;

	uint8_t b = st->delete_ctr + 1;
	if (b >= STATION_RATING_TICKS) b = 0;
	st->delete_ctr = b;

	if (b == 0) {
		UpdateStationPassengerLeaving(Station::From(st));
		UpdateStationRating(Station::From(st));
	}
}

void UpdateAllStationRatings()
{
	for (Station *st : Station::Iterate()) {
		if (!st->IsInUse()) continue;
		UpdateStationRating(st);
	}
}

void OnTick_Station()
{
#ifdef RANDOM_DEBUG
	uint64_t _probe_rb;
#endif
	if (_game_mode == GameMode::Editor) return;

	ClearDeleteStaleLinksVehicleCache();

	for (BaseStation *st : BaseStation::Iterate()) {
#ifdef RANDOM_DEBUG
		_probe_rb = _random.state[0];
#endif
		StationHandleSmallTick(st);
#ifdef RANDOM_DEBUG
		if (_random.state[0] != _probe_rb) DEBUG_UPDATESTATECHECKSUM("OnTick_Station probe: SmallTick st {} consumed random", st->index);
#endif

		/* Clean up the link graph about once a week. */
		if (Station::IsExpected(st) && (_tick_counter + st->index) % STATION_LINKGRAPH_TICKS == 0) {
#ifdef RANDOM_DEBUG
			_probe_rb = _random.state[0];
#endif
			DeleteStaleLinks(Station::From(st));
#ifdef RANDOM_DEBUG
			if (_random.state[0] != _probe_rb) DEBUG_UPDATESTATECHECKSUM("OnTick_Station probe: DeleteStaleLinks st {} consumed random", st->index);
#endif
		};

		/* Run STATION_ACCEPTANCE_TICKS = 250 tick interval trigger for station animation.
		 * Station index is included so that triggers are not all done
		 * at the same time. */
		if ((_tick_counter + st->index) % STATION_ACCEPTANCE_TICKS == 0) {
			/* Stop processing this station if it was deleted */
#ifdef RANDOM_DEBUG
			_probe_rb = _random.state[0];
#endif
			if (!StationHandleBigTick(st)) continue;
#ifdef RANDOM_DEBUG
			if (_random.state[0] != _probe_rb) DEBUG_UPDATESTATECHECKSUM("OnTick_Station probe: BigTick(Acceptance) st {} consumed random", st->index);
			_probe_rb = _random.state[0];
#endif
			TriggerStationAnimation(st, st->xy, StationAnimationTrigger::AcceptanceTick);
			TriggerRoadStopAnimation(st, st->xy, StationAnimationTrigger::AcceptanceTick);
			if (Station::IsExpected(st)) TriggerAirportAnimation(Station::From(st), AirportAnimationTrigger::AcceptanceTick);
#ifdef RANDOM_DEBUG
			if (_random.state[0] != _probe_rb) DEBUG_UPDATESTATECHECKSUM("OnTick_Station probe: Animations st {} consumed random", st->index);
#endif
		}
	}
}

/** Daily loop for stations. */
void StationDailyLoop()
{
	// Only record cargo history every second day.
	if (EconTime::CurDate().base() % 2 != 0) {
		for (Station *st : Station::Iterate()) {
			st->UpdateCargoHistory();
		}
		InvalidateWindowClassesData(WindowClass::StationCargoGraph);
	}
}

/** Monthly loop for stations. */
void StationMonthlyLoop()
{
	for (Station *st : Station::Iterate()) {
		for (GoodsEntry &ge : st->goods) {
			ge.status.Set(GoodsEntry::State::LastMonth, ge.status.Test(GoodsEntry::State::CurrentMonth));
			ge.status.Reset(GoodsEntry::State::CurrentMonth);
		}
		if (_settings_client.news_display.cargo_flow > 0 && st->owner == _local_company) st->CheckCargoOverflow();
	}
}

void ModifyStationRatingAround(TileIndex tile, Owner owner, int amount, uint radius)
{
	ForAllStationsRadius(tile, radius, [&](Station *st) {
		if (st->owner == owner && DistanceManhattan(tile, st->xy) <= radius) {
			for (GoodsEntry &ge : st->goods) {
				if (ge.status.Any()) {
					ge.rating = ClampTo<uint8_t>(ge.rating + amount);
				}
			}
		}
	});
}

static uint UpdateStationWaiting(Station *st, CargoType cargo, uint amount, Source source)
{
	/* We can't allocate a CargoPacket? Then don't do anything
	 * at all; i.e. just discard the incoming cargo. */
	if (!CargoPacket::CanAllocateItem()) return 0;

	GoodsEntry &ge = st->goods[cargo];
	amount += ge.amount_fract;
	ge.amount_fract = GB(amount, 0, 8);

	amount >>= 8;
	/* No new "real" cargo item yet. */
	if (amount == 0) return 0;

	/* A packet holds at most MAX_COUNT units. A larger amount would wrap silently
	 * when the packet is created, and a multiple of 65536 would create an empty
	 * packet that later splits into phantom cargo. */
	if (amount > CargoPacket::MAX_COUNT) {
		Debug(misc, 0, "station {} cargo {}: clamping {} units to the packet limit", st->index.base(), cargo, amount);
		amount = CargoPacket::MAX_COUNT;
	}

	StationID next = ge.GetVia(st->index);
	CargoPacket *packet = CargoPacket::Create(st->index, amount, source);
	if (_settings_game.linkgraph.AssignPassengerDestinations() && cargo == GetCargoTypeByLabel(CT_PASSENGERS) &&
			_settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual) {
		/* Follow the same origin-specific weighted shares used for transfers. A local consumption share identifies the destination. */
		StationID via = next;
		std::vector<StationID> visited{st->index};
		while (Station::IsValidID(via) && std::ranges::find(visited, via) == visited.end()) {
			visited.push_back(via);
			const GoodsEntry &onward = Station::Get(via)->goods[cargo];
			StationID following = onward.GetVia(st->index);
				if (following == via) {
					packet->passenger_destination = via;
					break;
				}
			via = following;
		}
	}
	const StationID passenger_destination = packet->passenger_destination;
	ge.CreateData().cargo.Append(packet, next);
	/* The new group asks for its first ticket now, so it is priced before the next
	 * service calls instead of when one arrives. Append() may merge and delete
	 * packet, so only the destination saved beforehand may be read here. */
	if (passenger_destination != StationID::Invalid()) RequestOnwardPassengerSale(*st);
	LinkGraph *lg = nullptr;
	if (ge.link_graph == LinkGraphID::Invalid()) {
		if (LinkGraph::CanAllocateItem()) {
			lg = LinkGraph::Create(cargo);
			LinkGraphSchedule::instance.Queue(lg);
			ge.link_graph = lg->index;
			ge.node = lg->AddNode(st);
		} else {
			Debug(misc, 0, "Can't allocate link graph");
		}
	} else {
		lg = LinkGraph::Get(ge.link_graph);
	}
	if (lg != nullptr) (*lg)[ge.node].UpdateSupply(amount);

	if (!ge.HasRating()) {
		InvalidateWindowData(WindowClass::StationList, st->owner);
		ge.status.Set(GoodsEntry::State::Rating);
	}

	TriggerStationRandomisation(st, st->xy, StationRandomTrigger::NewCargo, cargo);
	TriggerStationAnimation(st, st->xy, StationAnimationTrigger::NewCargo, cargo);
	TriggerAirportAnimation(st, AirportAnimationTrigger::NewCargo, cargo);
	TriggerRoadStopRandomisation(st, st->xy, StationRandomTrigger::NewCargo, cargo);
	TriggerRoadStopAnimation(st, st->xy, StationAnimationTrigger::NewCargo, cargo);

	SetWindowDirty(WindowClass::StationView, st->index);
	st->MarkTilesDirty(true);
	return amount;
}

static bool IsUniqueStationName(std::string_view name)
{
	for (const Station *st : Station::Iterate()) {
		if (!st->name.empty() && st->name == name) return false;
	}

	return true;
}

/**
 * Rename a station
 * @param flags operation to perform
 * @param station_id station ID that is to be renamed
 * @param generate whether to generate a new default name, if resetting name
 * @param text the new name or an empty string when resetting to the default
 * @return the cost of this operation or an error
 */
CommandCost CmdRenameStation(DoCommandFlags flags, StationID station_id, bool generate, const std::string &text)
{
	Station *st = Station::GetIfValid(station_id);
	if (st == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(st->owner);
	if (ret.Failed()) return ret;

	bool reset = text.empty();

	if (!reset) {
		if (Utf8StringLength(text) >= MAX_LENGTH_STATION_NAME_CHARS) return CMD_ERROR;
		if (!IsUniqueStationName(text)) return CommandCost(STR_ERROR_NAME_MUST_BE_UNIQUE);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		st->cached_name.clear();
		if (reset) {
			st->name.clear();
			if (generate && st->industry == nullptr) {
				StationNaming name_class;
				if (st->facilities.Test(StationFacility::Airport)) {
					name_class = StationNaming::Airport;
				} else if (st->facilities.Test(StationFacility::Dock)) {
					name_class = StationNaming::Dock;
				} else if (st->facilities.Test(StationFacility::Train)) {
					name_class = StationNaming::Rail;
				} else if (st->facilities.Any({StationFacility::BusStop, StationFacility::TruckStop})) {
					name_class = StationNaming::Road;
				} else {
					name_class = StationNaming::Rail;
				}
				Random(); // Advance random seed each time this is called
				st->string_id = GenerateStationName(st, st->xy, name_class, true);
			}
		} else {
			st->name = text;
		}

		st->UpdateVirtCoord();
		InvalidateWindowData(WindowClass::StationList, st->owner, 1);
	}

	return CommandCost();
}

/**
 * Move a station name.
 * @param flags type of operation
 * @param station_id id of the station
 * @param tile to move the station name to
 * @return the cost of this operation or an error and the station ID
 */
CommandCost CmdMoveStationName(DoCommandFlags flags, StationID station_id, TileIndex tile)
{
	Station *st = Station::GetIfValid(station_id);
	if (st == nullptr) return CMD_ERROR;

	if (st->owner != OWNER_NONE) {
		CommandCost ret = CheckOwnership(st->owner);
		if (ret.Failed()) return ret;
	}

	const StationRect *r = &st->rect;
	if (!r->PtInExtendedRect(TileX(tile), TileY(tile))) {
		return CommandCost(STR_ERROR_SITE_UNSUITABLE);
	}

	bool other_station = false;
	/* Check if the tile is the base tile of another station */
	ForAllStationsRadius(tile, 0, [&](BaseStation *s) {
		if (s != nullptr) {
			if (s != st && s->xy == tile) other_station = true;
		}
	});
	if (other_station) return CommandCost(STR_ERROR_SITE_UNSUITABLE);

	if (flags.Test(DoCommandFlag::Execute)) {
		st->MoveSign(tile);

		st->UpdateVirtCoord();
		st->RecomputeCatchment();
	}
	return CommandCost();
}

/**
* Callback function that is called after a name is moved
* @param result of the operation
* @param station_id ID of the changed station
*/
void CcMoveStationName(const CommandCost &result, StationID station_id, TileIndex tile)
{
	{
		if (result.Failed()) return;

		ResetObjectToPlace();
		Station *st = Station::Get(station_id);
		SetViewportStationRect(st, false);
	}
}

/**
 * Exchange station names
 * @param flags operation to perform
 * @param station_id1 station ID to exchange name with
 * @param station_id2 station ID to exchange name with
 * @return the cost of this operation or an error
 */
CommandCost CmdExchangeStationNames(DoCommandFlags flags, StationID station_id1, StationID station_id2)
{
	Station *st = Station::GetIfValid(station_id1);
	if (st == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(st->owner);
	if (ret.Failed()) return ret;

	if (st->industry != nullptr) return CommandCost(STR_ERROR_STATION_ATTACHED_TO_INDUSTRY);

	Station *st2 = Station::GetIfValid(station_id2);
	if (st2 == nullptr) return CMD_ERROR;

	ret = CheckOwnership(st2->owner);
	if (ret.Failed()) return ret;

	if (st2->industry != nullptr) return CommandCost(STR_ERROR_STATION_ATTACHED_TO_INDUSTRY);

	if (st->town != st2->town) return CommandCost(STR_ERROR_STATIONS_NOT_IN_SAME_TOWN);

	if (flags.Test(DoCommandFlag::Execute)) {
		st->cached_name.clear();
		st2->cached_name.clear();
		std::swap(st->name, st2->name);
		std::swap(st->string_id, st2->string_id);
		std::swap(st->indtype, st2->indtype);
		std::swap(st->extra_name_index, st2->extra_name_index);
		st->UpdateVirtCoord();
		st2->UpdateVirtCoord();
		InvalidateWindowData(WindowClass::StationList, st->owner, 1);
	}

	return CommandCost();
}

/**
 * Change whether a cargo may be supplied to a station
 * @param flags operation to perform
 * @param station_id station ID
 * @param cargo cargo ID
 * @param allow whether to allow supply
 * @return the cost of this operation or an error
 */
CommandCost CmdSetStationCargoAllowedSupply(DoCommandFlags flags, StationID station_id, CargoType cargo, bool allow)
{
	Station *st = Station::GetIfValid(station_id);
	if (st == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(st->owner);
	if (ret.Failed()) return ret;

	if (cargo >= NUM_CARGO) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		GoodsEntry &ge = st->goods[cargo];
		ge.status.Set(GoodsEntry::State::NoCargoSupply, !allow);
		InvalidateWindowData(WindowClass::StationView, st->index, -1);
	}

	return CommandCost();
}

static void AddNearbyStationsByCatchment(TileIndex tile, StationList &stations, StationList &nearby)
{
	for (Station *st : nearby) {
		if (st->TileIsInCatchment(tile)) stations.insert(st);
	}
}

/**
 * Run a tile loop to find stations around a tile, on demand. Cache the result for further requests
 * @return pointer to a StationList containing all stations found
 */
const StationList &StationFinder::GetStations()
{
	if (this->tile != INVALID_TILE) {
		if (IsTileType(this->tile, TileType::House)) {
			/* Town nearby stations need to be filtered per tile. */
			assert(this->w == 1 && this->h == 1);
			AddNearbyStationsByCatchment(this->tile, this->stations, Town::GetByTile(this->tile)->stations_near);
		} else {
			ForAllStationsAroundTiles(*this, [this](Station *st, TileIndex) {
				this->stations.insert(st);
				return true;
			});
		}
		this->tile = INVALID_TILE;
	}
	return this->stations;
}

static bool CanMoveGoodsToStation(const Station *st, CargoType cargo)
{
	/* Is the station reserved exclusively for somebody else? */
	if (st->owner != OWNER_NONE && st->town->exclusive_counter > 0 && st->town->exclusivity != st->owner) return false;

	/* Lowest possible rating, better not to give cargo anymore. */
	if (st->goods[cargo].rating == 0) return false;

	if (!st->goods[cargo].IsSupplyAllowed()) return false;

	/* Selectively servicing stations, and not this one. */
	if (_settings_game.order.selectgoods && !st->goods[cargo].HasVehicleEverTriedLoading()) return false;

	if (IsCargoInClass(cargo, CargoClass::Passengers)) {
		/* Passengers are never served by just a truck stop. */
		if (st->facilities == StationFacility::TruckStop) return false;
	} else {
		/* Non-passengers are never served by just a bus stop. */
		if (st->facilities == StationFacility::BusStop) return false;
	}
	return true;
}

uint MoveGoodsToStation(CargoType cargo, uint amount, Source source, const StationList &all_stations, Owner exclusivity)
{
	/* Return if nothing to do. Also the rounding below fails for 0. */
	if (all_stations.empty()) return 0;
	if (amount == 0) return 0;

	Station *first_station = nullptr;
	typedef std::pair<Station *, uint> StationInfo;
	std::vector<StationInfo> used_stations;

	for (Station *st : all_stations) {
		if (exclusivity != INVALID_OWNER && exclusivity != st->owner) continue;
		if (!CanMoveGoodsToStation(st, cargo)) continue;

		/* Avoid allocating a vector if there is only one station to significantly
		 * improve performance in this common case. */
		if (first_station == nullptr) {
			first_station = st;
			continue;
		}
		if (used_stations.empty()) {
			used_stations.reserve(2);
			used_stations.emplace_back(first_station, 0);
		}
		used_stations.emplace_back(st, 0);
	}

	/* no stations around at all? */
	if (first_station == nullptr) return 0;

	if (used_stations.empty()) {
		/* only one station around */
		amount *= first_station->goods[cargo].rating + 1;
		return UpdateStationWaiting(first_station, cargo, amount, source);
	}

	TypedIndexContainer<std::array<uint32_t, OWNER_END.base()>, Owner> company_best = {};  // best rating for each company, including OWNER_NONE
	TypedIndexContainer<std::array<uint32_t, OWNER_END.base()>, Owner> company_sum = {};   // sum of ratings for each company
	uint best_rating = 0;
	uint best_sum = 0;  // sum of best ratings for each company

	for (auto &p : used_stations) {
		auto owner = p.first->owner;
		auto rating = p.first->goods[cargo].rating;
		if (rating > company_best[owner]) {
			best_sum += rating - company_best[owner];  // it's usually faster than iterating companies later
			company_best[owner] = rating;
			if (rating > best_rating) best_rating = rating;
		}
		company_sum[owner] += rating;
	}

	/* From now we'll calculate with fractional cargo amounts.
	 * First determine how much cargo we really have. */
	amount *= best_rating + 1;

	uint moving = 0;
	for (auto &p : used_stations) {
		Owner owner = p.first->owner;
		/* Multiply the amount by (company best / sum of best for each company) to get cargo allocated to a company
		 * and by (station rating / sum of ratings in a company) to get the result for a single station. */
		p.second = ((uint64_t) amount) * ((uint64_t) company_best[owner]) * ((uint64_t) p.first->goods[cargo].rating) / (best_sum * company_sum[owner]);
		moving += p.second;
	}

	/* If there is some cargo left due to rounding issues distribute it among the best rated stations. */
	if (amount > moving) {
		std::stable_sort(used_stations.begin(), used_stations.end(), [cargo](const StationInfo &a, const StationInfo &b) {
			return b.first->goods[cargo].rating < a.first->goods[cargo].rating;
		});

		uint to_deliver = amount - moving;
		uint step_size = CeilDivT<uint>(to_deliver, (uint)used_stations.size());
		for (uint i = 0; i < used_stations.size() && to_deliver > 0; i++) {
			uint delivery = std::min<uint>(to_deliver, step_size);
			used_stations[i].second += delivery;
			to_deliver -= delivery;
		}
	}

	uint moved = 0;
	for (auto &p : used_stations) {
		moved += UpdateStationWaiting(p.first, cargo, p.second, source);
	}

	return moved;
}

void UpdateStationDockingTiles(Station *st)
{
	st->docking_station.Clear();
	st->docking_tiles.clear();

	/* For neutral stations, start with the industry area instead of dock area */
	const TileArea *area = st->industry != nullptr ? &st->industry->location : &st->ship_station;

	if (area->IsEmpty()) return;

	int x = TileX(area->tile);
	int y = TileY(area->tile);

	/* Expand the area by a tile on each side while
	 * making sure that we remain inside the map. */
	int x2 = std::min<int>(x + area->w + 1, Map::SizeX());
	int x1 = std::max<int>(x - 1, 0);

	int y2 = std::min<int>(y + area->h + 1, Map::SizeY());
	int y1 = std::max<int>(y - 1, 0);

	TileArea ta(TileXY(x1, y1), TileXY(x2 - 1, y2 - 1));
	for (TileIndex tile : ta) {
		if (IsValidTile(tile) && IsPossibleDockingTile(tile)) CheckForDockingTile(tile);
	}
}

void BuildOilRig(TileIndex tile)
{
	if (!Station::CanAllocateItem()) {
		Debug(misc, 0, "Can't allocate station for oilrig at 0x{:X}, reverting to oilrig only", tile);
		return;
	}

	Station *st = Station::Create(tile);
	_station_kdtree.Insert(st->index);
	st->town = ClosestTownFromTile(tile, UINT_MAX);

	st->string_id = GenerateStationName(st, tile, StationNaming::Oilrig);

	assert_tile(IsTileType(tile, TileType::Industry), tile);
	/* Mark industry as associated both ways */
	st->industry = Industry::GetByTile(tile);
	st->industry->neutral_station = st;
	DeleteAnimatedTile(tile);
	MakeOilrig(tile, st->index, GetWaterClass(tile));

	st->owner = OWNER_NONE;
	st->airport.type = AT_OILRIG;
	st->airport.rotation = Direction::N;
	st->airport.Add(tile);
	st->ship_station.Add(tile);
	st->facilities = {StationFacility::Airport, StationFacility::Dock};
	st->build_date = CalTime::CurDate();
	UpdateStationDockingTiles(st);

	st->rect.BeforeAddTile(tile, StationRect::ADD_FORCE);

	st->UpdateVirtCoord();

	/* An industry tile has now been replaced with a station tile, this may change the overlap between station catchments and industry tiles.
	 * Recalculate the station catchment for all stations currently in the industry's nearby list.
	 * Clear the industry's station nearby list first because Station::RecomputeCatchment cannot remove nearby industries in this case. */
	if (_settings_game.station.serve_neutral_industries) {
		StationList nearby = std::move(st->industry->stations_near);
		st->industry->stations_near.clear();
		for (Station *st_near : nearby) {
			st_near->RecomputeCatchment(true);
			UpdateStationAcceptance(st_near, true);
		}
	}

	st->RecomputeCatchment();
	UpdateStationAcceptance(st, false);
	ZoningMarkDirtyStationCoverageArea(st);
}

void DeleteOilRig(TileIndex tile)
{
	Station *st = Station::GetByTile(tile);
	ZoningMarkDirtyStationCoverageArea(st);

	MakeWaterKeepingClass(tile, OWNER_NONE);

	/* The oil rig station is not supposed to be shared with anything else */
	[[maybe_unused]] static constexpr StationFacilities expected_facility{StationFacility::Airport, StationFacility::Dock};
	assert(st->facilities == expected_facility && st->airport.type == AT_OILRIG);
	if (st->industry != nullptr && st->industry->neutral_station == st) {
		/* Don't leave dangling neutral station pointer */
		st->industry->neutral_station = nullptr;
	}
	delete st;
}

/** @copydoc ChangeTileOwnerProc */
static void ChangeTileOwner_Station(TileIndex tile, Owner old_owner, Owner new_owner)
{
	if (IsAnyRoadStopTile(tile)) {
		for (RoadTramType rtt : ROADTRAMTYPES_ALL) {
			/* Update all roadtypes, no matter if they are present */
			if (GetRoadOwner(tile, rtt) == old_owner) {
				RoadType rt = GetRoadType(tile, rtt);
				if (rt != INVALID_ROADTYPE) {
					/* A drive-through road-stop has always two road bits. No need to dirty windows here, we'll redraw the whole screen anyway. */
					Company::Get(old_owner)->infrastructure.road[rt] -= 2;
					if (new_owner != INVALID_OWNER) Company::Get(new_owner)->infrastructure.road[rt] += 2;
				}
				SetRoadOwner(tile, rtt, new_owner == INVALID_OWNER ? OWNER_NONE : new_owner);
			}
		}
	}

	if (!IsTileOwner(tile, old_owner)) return;

	if (new_owner != INVALID_OWNER) {
		/* Update company infrastructure counts. Only do it here
		 * if the new owner is valid as otherwise the clear
		 * command will do it for us. No need to dirty windows
		 * here, we'll redraw the whole screen anyway.*/
		Company *old_company = Company::Get(old_owner);
		Company *new_company = Company::Get(new_owner);

		/* Update counts for underlying infrastructure. */
		switch (GetStationType(tile)) {
			case StationType::Rail:
			case StationType::RailWaypoint:
				if (HasSignals(tile)) {
					const uint signals = CountBits(GetPresentSignals(tile));
					old_company->infrastructure.signal -= signals;
					new_company->infrastructure.signal += signals;
				}
				if (!IsStationTileBlocked(tile)) {
					for (Track track : SetTrackBitIterator(GetRailStationTrackBits(tile))) {
						RailType rt = GetTileRailTypeByTrack(tile, track);
						old_company->infrastructure.rail[rt]--;
						new_company->infrastructure.rail[rt]++;
					}
				}
				break;

			case StationType::Bus:
			case StationType::Truck:
			case StationType::RoadWaypoint:
				/* Road stops were already handled above. */
				break;

			case StationType::Buoy:
			case StationType::Dock:
				if (GetWaterClass(tile) == WaterClass::Canal) {
					old_company->infrastructure.water--;
					new_company->infrastructure.water++;
				}
				break;

			default:
				break;
		}

		/* Update station tile count. */
		if (!IsBuoy(tile) && !IsAirport(tile)) {
			old_company->infrastructure.station--;
			new_company->infrastructure.station++;
		}

		/* for buoys, owner of tile is owner of water, st->owner == OWNER_NONE */
		SetTileOwner(tile, new_owner);
		InvalidateWindowClassesData(WindowClass::StationList, 0);
	} else {
		if (IsDriveThroughStopTile(tile)) {
			/* Remove the drive-through road stop */
			if (IsRoadWaypoint(tile)) {
				Command<Commands::RemoveFromRoadWaypoint>::Do({DoCommandFlag::Execute, DoCommandFlag::Bankrupt}, tile, tile);
			} else {
				Command<Commands::RemoveRoadStop>::Do({DoCommandFlag::Execute, DoCommandFlag::Bankrupt}, tile, 1, 1, (GetStationType(tile) == StationType::Truck) ? RoadStopType::Truck : RoadStopType::Bus, false);
			}
			assert_tile(IsTileType(tile, TileType::Road), tile);
			/* Change owner of tile and all roadtypes */
			ChangeTileOwner(tile, old_owner, new_owner);
		} else {
			Command<Commands::LandscapeClear>::Do({DoCommandFlag::Execute, DoCommandFlag::Bankrupt}, tile);
			if (IsPlainRailTile(tile)) ChangeTileOwner(tile, old_owner, new_owner);
			/* Set tile owner of water under (now removed) buoy and dock to OWNER_NONE.
			 * Update owner of buoy if it was not removed (was in orders).
			 * Do not update when owned by OWNER_WATER (sea and rivers). */
			if ((IsTileType(tile, TileType::Water) || IsBuoyTile(tile)) && IsTileOwner(tile, old_owner)) SetTileOwner(tile, OWNER_NONE);
		}
	}
}

/**
 * Check if a drive-through road stop tile can be cleared.
 * Road stops built on town-owned roads check the conditions
 * that would allow clearing of the original road.
 * @param tile The road stop tile to check.
 * @param flags Command flags.
 * @return A succeeded command if the road can be removed, a failed command with the relevant error message otherwise.
 */
static CommandCost CanRemoveRoadWithStop(TileIndex tile, DoCommandFlags flags)
{
	/* Water flooding can always clear road stops. */
	if (_current_company == OWNER_WATER) return CommandCost();

	CommandCost ret;

	if (GetRoadTypeTram(tile) != INVALID_ROADTYPE) {
		Owner tram_owner = GetRoadOwner(tile, RoadTramType::Tram);
		if (tram_owner != OWNER_NONE) {
			ret = CheckOwnership(tram_owner);
			if (ret.Failed()) return ret;
		}
	}

	if (GetRoadTypeRoad(tile) != INVALID_ROADTYPE) {
		Owner road_owner = GetRoadOwner(tile, RoadTramType::Road);
		if (road_owner == OWNER_TOWN) {
			ret = CheckAllowRemoveRoad(tile, GetAnyRoadBits(tile, RoadTramType::Road), OWNER_TOWN, RoadTramType::Road, flags);
			if (ret.Failed()) return ret;
		} else if (road_owner != OWNER_NONE) {
			ret = CheckOwnership(road_owner);
			if (ret.Failed()) return ret;
		}
	}

	return CommandCost();
}

static CommandCost RemoveRoadStopAndUpdateRoadCachedOneWayState(TileIndex tile, DoCommandFlags flags)
{
	CommandCost cost = RemoveRoadStop(tile, flags);
	if ((flags.Test(DoCommandFlag::Execute)) && cost.Succeeded()) UpdateRoadCachedOneWayStatesAroundTile(tile);
	return cost;
}

/** @copydoc ClearTileProc */
CommandCost ClearTile_Station(TileIndex tile, DoCommandFlags flags)
{
	if (flags.Test(DoCommandFlag::Auto)) {
		switch (GetStationType(tile)) {
			default: break;
			case StationType::Rail:         return CommandCost(STR_ERROR_MUST_DEMOLISH_RAILROAD);
			case StationType::RailWaypoint: return CommandCost(STR_ERROR_BUILDING_MUST_BE_DEMOLISHED);
			case StationType::RoadWaypoint: return CommandCost(STR_ERROR_BUILDING_MUST_BE_DEMOLISHED);
			case StationType::Airport:
			if (IsBuiltInHeliportTile(tile)) {
				/* The built-in heliport of an oil rig can not be demolished. */
				return CommandCostWithParam(STR_ERROR_GENERIC_OBJECT_IN_THE_WAY, STR_INDUSTRY_NAME_OIL_RIG);
			}
			return CommandCost(STR_ERROR_MUST_DEMOLISH_AIRPORT_FIRST);
			case StationType::Truck:        return CommandCost(HasTileRoadType(tile, RoadTramType::Tram) ? STR_ERROR_MUST_DEMOLISH_CARGO_TRAM_STATION_FIRST : STR_ERROR_MUST_DEMOLISH_TRUCK_STATION_FIRST);
			case StationType::Bus:          return CommandCost(HasTileRoadType(tile, RoadTramType::Tram) ? STR_ERROR_MUST_DEMOLISH_PASSENGER_TRAM_STATION_FIRST : STR_ERROR_MUST_DEMOLISH_BUS_STATION_FIRST);
			case StationType::Buoy:         return CommandCost(STR_ERROR_BUOY_IN_THE_WAY);
			case StationType::Dock:         return CommandCost(STR_ERROR_MUST_DEMOLISH_DOCK_FIRST);

			case StationType::Oilrig:
				return CommandCostWithParam(STR_ERROR_GENERIC_OBJECT_IN_THE_WAY, STR_INDUSTRY_NAME_OIL_RIG);
		}
	}

	switch (GetStationType(tile)) {
		case StationType::Rail:         return RemoveRailStation(tile, flags);
		case StationType::RailWaypoint: return RemoveRailWaypoint(tile, flags);
		case StationType::Airport:
			if (IsBuiltInHeliportTile(tile)) {
				/* The built-in heliport of an oil rig can not be demolished. */
				return CMD_ERROR;
			}
			return RemoveAirport(tile, flags);

		case StationType::Truck:
		case StationType::Bus:
			if (IsDriveThroughStopTile(tile)) {
				CommandCost remove_road = CanRemoveRoadWithStop(tile, flags);
				if (remove_road.Failed()) return remove_road;
			}
			return RemoveRoadStopAndUpdateRoadCachedOneWayState(tile, flags);

		case StationType::Buoy:     return RemoveBuoy(tile, flags);
		case StationType::Dock:     return RemoveDock(tile, flags);

		case StationType::RoadWaypoint:
			if (IsDriveThroughStopTile(tile)) {
				CommandCost remove_road = CanRemoveRoadWithStop(tile, flags);
				if (remove_road.Failed()) return remove_road;
			}
			return RemoveRoadStopAndUpdateRoadCachedOneWayState(tile, flags);

		default:
			break;
	}

	return CMD_ERROR;
}

/** @copydoc TerraformTileProc */
static CommandCost TerraformTile_Station(TileIndex tile, DoCommandFlags flags, int z_new, Slope tileh_new)
{
	if (_settings_game.construction.build_on_slopes && AutoslopeEnabled()) {
		if (IsDiagonalRailStationTile(tile)) {
			const TrackBits tracks = GetRailStationTrackBits(tile);
			if (GetRailFoundation(tileh_new, tracks) != Foundation::Invalid) {
				const auto [old_slope, old_base] = GetTileSlopeZ(tile);
				bool same_height = true;
				for (Track track : SetTrackBitIterator(tracks)) {
					same_height &= GetCornerRailHeight(old_slope, old_base, tracks, track) == GetCornerRailHeight(tileh_new, z_new, tracks, track);
				}
				if (same_height) return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
			}
			return Command<Commands::LandscapeClear>::Do(flags, tile);
		}
		/* TODO: If you implement newgrf callback 149 'land slope check', you have to decide what to do with it here.
		 *       TTDP does not call it.
		 */
		if (GetTileMaxZ(tile) == z_new + GetSlopeMaxZ(tileh_new)) {
			switch (GetStationType(tile)) {
				case StationType::RailWaypoint:
				case StationType::Rail: {
					if (!AutoslopeCheckForAxis(tile, z_new, tileh_new, GetRailStationAxis(tile))) break;
					return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
				}

				case StationType::Airport:
					return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);

				case StationType::Truck:
				case StationType::Bus:
				case StationType::RoadWaypoint: {
					if (IsDriveThroughStopTile(tile)) {
						if (!AutoslopeCheckForAxis(tile, z_new, tileh_new, GetDriveThroughStopAxis(tile))) break;
					} else {
						if (!AutoslopeCheckForEntranceEdge(tile, z_new, tileh_new, GetBayRoadStopDir(tile))) break;
					}
					return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
				}

				default: break;
			}
		}
	}
	return Command<Commands::LandscapeClear>::Do(flags, tile);
}

FlowStat::iterator FlowStat::erase_item(FlowStat::iterator iter, uint flow_reduction)
{
	assert(!this->empty());
	const uint offset = iter - this->begin();
	const iterator last = this->end() - 1;
	for (; iter < last; ++iter) {
		*iter = { (iter + 1)->first - flow_reduction, (iter + 1)->second };
	}
	--this->count;
	if (this->count == 2) {
		// transition from external to internal storage
		ShareEntry *ptr = this->storage.ptr_shares.buffer;
		this->storage.inline_shares[0] = ptr[0];
		this->storage.inline_shares[1] = ptr[1];
		free(ptr);
	}
	return this->begin() + offset;
}

/**
 * Get flow for a station.
 * @param st Station to get flow for.
 * @return Flow for st.
 */
uint FlowStat::GetShare(StationID st) const
{
	uint32_t prev = 0;
	for (const_iterator it = this->begin(); it != this->end(); ++it) {
		if (it->second == st) {
			return it->first - prev;
		} else {
			prev = it->first;
		}
	}
	return 0;
}

/**
 * Get a station a package can be routed to, but exclude the given ones.
 * @param excluded StationID not to be selected.
 * @param excluded2 Another StationID not to be selected.
 * @return A station ID from the shares map.
 */
StationID FlowStat::GetVia(StationID excluded, StationID excluded2) const
{
	if (this->unrestricted == 0) return StationID::Invalid();
	assert(!this->empty());
	const_iterator it = std::upper_bound(this->data(), this->data() + this->count, RandomRange(this->unrestricted));
	assert(it != this->end() && it->first <= this->unrestricted);
	if (it->second != excluded && it->second != excluded2) return it->second;

	/* We've hit one of the excluded stations.
	 * Draw another share, from outside its range. */

	uint end = it->first;
	uint begin = (it == this->begin() ? 0 : (--it)->first);
	uint interval = end - begin;
	if (interval >= this->unrestricted) return StationID::Invalid(); // Only one station in the map.
	uint new_max = this->unrestricted - interval;
	uint rand = RandomRange(new_max);
	const_iterator it2 = (rand < begin) ? this->upper_bound(rand) :
			this->upper_bound(rand + interval);
	assert(it2 != this->end() && it2->first <= this->unrestricted);
	if (it2->second != excluded && it2->second != excluded2) return it2->second;

	/* We've hit the second excluded station.
	 * Same as before, only a bit more complicated. */

	uint end2 = it2->first;
	uint begin2 = (it2 == this->begin() ? 0 : (--it2)->first);
	uint interval2 = end2 - begin2;
	if (interval2 >= new_max) return StationID::Invalid(); // Only the two excluded stations in the map.
	new_max -= interval2;
	if (begin > begin2) {
		std::swap(begin, begin2);
		std::swap(end, end2);
		std::swap(interval, interval2);
	}
	rand = RandomRange(new_max);
	const_iterator it3 = this->upper_bound(this->unrestricted);
	if (rand < begin) {
		it3 = this->upper_bound(rand);
	} else if (rand < begin2 - interval) {
		it3 = this->upper_bound(rand + interval);
	} else {
		it3 = this->upper_bound(rand + interval + interval2);
	}
	assert(it3 != this->end() && it3->first <= this->unrestricted);
	return it3->second;
}

/**
 * Change share for specified station. By specifying INT_MIN as parameter you
 * can erase a share. Newly added flows will be unrestricted.
 * @param st Next Hop to be removed.
 * @param flow Share to be added or removed.
 */
void FlowStat::ChangeShare(StationID st, int flow)
{
	/* We assert only before changing as afterwards the shares can actually
	 * be empty. In that case the whole flow stat must be deleted then. */
	assert(!this->empty());

	uint last_share = 0;
	for (iterator it(this->begin()); it != this->end(); ++it) {
		if (it->second == st) {
			uint share = it->first - last_share;
			if (flow < 0 && (flow == INT_MIN || (uint)(-flow) >= share)) {
				if (it->first <= this->unrestricted) this->unrestricted -= share;
				this->erase_item(it, share);
				break; // remove the whole share
			}
			if (it->first <= this->unrestricted) this->unrestricted += flow;
			for (; it != this->end(); ++it) {
				it->first += flow;
			}
			flow = 0;
			break;
		}
		last_share = it->first;
	}
	if (flow > 0) {
		// must be non-empty here
		last_share = (this->end() - 1)->first;
		this->AppendShare(st, (uint)flow, true); // true to avoid changing this->unrestricted, which we fixup below
		if (this->unrestricted < last_share) {
			// Move to front to unrestrict
			this->ReleaseShare(st);
		} else {
			// First restricted item, so bump unrestricted count
			this->unrestricted += flow;
		}
	}
}

/**
 * Restrict a flow by moving it to the end of the map and decreasing the amount
 * of unrestricted flow.
 * @param st Station of flow to be restricted.
 */
void FlowStat::RestrictShare(StationID st)
{
	assert(!this->empty());
	iterator it = this->begin();
	const iterator end = this->end();
	uint last_share = 0;
	for (; it != end; ++it) {
		if (it->first > this->unrestricted) return; // Not present or already restricted.
		if (it->second == st) {
			uint flow = it->first - last_share;
			this->unrestricted -= flow;
			if (this->unrestricted == last_share) return; // No further action required
			const iterator last = end - 1;
			for (iterator jt = it; jt != last; ++jt) {
				*jt = { (jt + 1)->first - flow, (jt + 1)->second };
			}
			*last = { flow + (last - 1)->first, st };
			return;
		}
		last_share = it->first;
	}
}

/**
 * Release ("unrestrict") a flow by moving it to the begin of the map and
 * increasing the amount of unrestricted flow.
 * @param st Station of flow to be released.
 */
void FlowStat::ReleaseShare(StationID st)
{
	assert(!this->empty());
	iterator it = this->end() - 1;
	const iterator start = this->begin();
	for (; it >= start; --it) {
		if (it->first < this->unrestricted) return; // Already unrestricted
		if (it->second == st) {
			if (it - 1 >= start) {
				uint flow = it->first - (it - 1)->first;
				this->unrestricted += flow;
				if (it->first == this->unrestricted) return; // No further action required
				for (iterator jt = it; jt != start; --jt) {
					*jt = { (jt - 1)->first + flow, (jt - 1)->second };
				}
				*start = { flow, st };
			} else {
				// already at start
				this->unrestricted = it->first;
			}
			return;
		}
	}
}

/**
 * Scale all shares from link graph's runtime to monthly values.
 * @param runtime Time the link graph has been running without compression, in scaled ticks.
 * @param day_length_factor Day length factor to use.
 * @pre runtime must be greater than 0 as we don't want infinite flow values.
 */
void FlowStat::ScaleToMonthly(uint runtime, uint8_t day_length_factor)
{
	assert(runtime > 0);
	uint share = 0;
	for (iterator i = this->begin(); i != this->end(); ++i) {
		share = std::max(share + 1, ClampTo<uint>((static_cast<uint64_t>(i->first) * 30 * DAY_TICKS * day_length_factor) / runtime));
		if (this->unrestricted == i->first) this->unrestricted = share;
		i->first = share;
	}
}

/**
 * Add some flow from "origin", going via "via".
 * @param origin Origin of the flow.
 * @param via Next hop.
 * @param flow Amount of flow to be added.
 */
void FlowStatMap::AddFlow(StationID origin, StationID via, uint flow)
{
	FlowStatMap::iterator origin_it = this->find(origin);
	if (origin_it == this->end()) {
		this->insert(FlowStat(origin, via, flow));
	} else {
		origin_it->ChangeShare(via, flow);
		assert(!origin_it->empty());
	}
}

/**
 * Pass on some flow, remembering it as invalid, for later subtraction from
 * locally consumed flow. This is necessary because we can't have negative
 * flows and we don't want to sort the flows before adding them up.
 * @param origin Origin of the flow.
 * @param via Next hop.
 * @param flow Amount of flow to be passed.
 */
void FlowStatMap::PassOnFlow(StationID origin, StationID via, uint flow)
{
	FlowStatMap::iterator prev_it = this->find(origin);
	if (prev_it == this->end()) {
		FlowStat fs(origin, via, flow);
		fs.AppendShare(StationID::Invalid(), flow);
		this->insert(std::move(fs));
	} else {
		prev_it->ChangeShare(via, flow);
		prev_it->ChangeShare(StationID::Invalid(), flow);
		assert(!prev_it->empty());
	}
}

/**
 * Subtract invalid flows from locally consumed flow.
 * @param self ID of own station.
 */
void FlowStatMap::FinalizeLocalConsumption(StationID self)
{
	for (FlowStat &fs : *this) {
		uint local = fs.GetShare(StationID::Invalid());
		if (local > INT_MAX) { // make sure it fits in an int
			fs.ChangeShare(self, -INT_MAX);
			fs.ChangeShare(StationID::Invalid(), -INT_MAX);
			local -= INT_MAX;
		}
		fs.ChangeShare(self, -(int)local);
		fs.ChangeShare(StationID::Invalid(), -(int)local);

		/* If the local share is used up there must be a share for some
		 * remote station. */
		assert(!fs.empty());
	}
}

/**
 * Delete all flows at a station for specific cargo and destination.
 * @param via Remote station of flows to be deleted.
 * @return IDs of source stations for which the complete FlowStat, not only a
 *         share, has been erased.
 */
StationIDVector FlowStatMap::DeleteFlows(StationID via)
{
	StationIDVector ret;
	for (FlowStatMap::iterator f_it = this->begin(); f_it != this->end();) {
		FlowStat &s_flows = *f_it;
		s_flows.ChangeShare(via, INT_MIN);
		if (s_flows.empty()) {
			ret.push_back(f_it->GetOrigin());
			f_it = this->erase(f_it);
		} else {
			++f_it;
		}
	}
	return ret;
}

/**
 * Restrict all flows at a station for specific cargo and destination.
 * @param via Remote station of flows to be restricted.
 */
void FlowStatMap::RestrictFlows(StationID via)
{
	for (FlowStat &it : *this) {
		it.RestrictShare(via);
	}
}

/**
 * Get the sum of all flows from this FlowStatMap.
 * @return sum of all flows.
 */
uint FlowStatMap::GetFlow() const
{
	uint ret = 0;
	for (const FlowStat &it : this->IterateUnordered()) {
		if (it.IsInvalid()) continue;
		ret += (it.end() - 1)->first;
	}
	return ret;
}

/**
 * Get the sum of flows via a specific station from this FlowStatMap.
 * @param via Remote station to look for.
 * @return all flows for 'via' added up.
 */
uint FlowStatMap::GetFlowVia(StationID via) const
{
	uint ret = 0;
	for (const FlowStat &it : this->IterateUnordered()) {
		if (it.IsInvalid()) continue;
		ret += it.GetShare(via);
	}
	return ret;
}

/**
 * Get the sum of flows from a specific station from this FlowStatMap.
 * @param from Origin station to look for.
 * @return all flows from 'from' added up.
 */
uint FlowStatMap::GetFlowFrom(StationID from) const
{
	FlowStatMap::const_iterator i = this->find(from);
	if (i == this->end()) return 0;
	if (i->IsInvalid()) return 0;
	return (i->end() - 1)->first;
}

/**
 * Get the flow from a specific station via a specific other station.
 * @param from Origin station to look for.
 * @param via Remote station to look for.
 * @return flow share originating at 'from' and going to 'via'.
 */
uint FlowStatMap::GetFlowFromVia(StationID from, StationID via) const
{
	FlowStatMap::const_iterator i = this->find(from);
	if (i == this->end()) return 0;
	if (i->IsInvalid()) return 0;
	return i->GetShare(via);
}

void FlowStatMap::SortStorage()
{
	assert(this->flows_storage.size() == this->flows_index.size());
	std::sort(this->flows_storage.begin(), this->flows_storage.end(), [](const FlowStat &a, const FlowStat &b) -> bool {
		return a.origin < b.origin;
	});
	uint16_t index = 0;
	for (auto &it : this->flows_index) {
		it.second = index;
		index++;
	}
}

void DumpStationFlowStats(format_target &buffer)
{
	btree::btree_map<uint, uint> count_map;
	btree::btree_map<uint, uint> invalid_map;
	for (const Station *st : Station::Iterate()) {
		for (CargoType i{}; i < NUM_CARGO; i++) {
			const GoodsEntry &ge = st->goods[i];
			if (ge.data == nullptr) continue;
			for (FlowStatMap::const_iterator it(ge.data->flows.begin()); it != ge.data->flows.end(); ++it) {
				count_map[(uint32_t)it->size()]++;
				invalid_map[it->GetRawFlags() & 0x1F]++;
			}
		}
	}
	buffer.append("Flow state shares size distribution:\n");
	for (const auto &it : count_map) {
		buffer.format("{:<5} {:<5}\n", it.first, it.second);
	}
	buffer.append("Flow state shares invalid state distribution:\n");
	for (const auto &it : invalid_map) {
		buffer.format("{:<2} {:<5}\n", it.first, it.second);
	}
}

/** TileTypeProcs definitions for TileType::Station tiles. */
extern const TileTypeProcs _tile_type_station_procs = {
	.draw_tile_proc = DrawTile_Station,
	.get_slope_pixel_z_proc = GetSlopePixelZ_Station,
	.clear_tile_proc = ClearTile_Station,
	.get_tile_desc_proc = GetTileDesc_Station,
	.get_tile_track_status_proc = GetTileTrackStatus_Station,
	.click_tile_proc = ClickTile_Station,
	.animate_tile_proc = AnimateTile_Station,
	.tile_loop_proc = TileLoop_Station,
	.change_tile_owner_proc = ChangeTileOwner_Station,
	.vehicle_enter_tile_proc = VehicleEnterTile_Station,
	.get_foundation_proc = GetFoundation_Station,
	.terraform_tile_proc = TerraformTile_Station,
};
