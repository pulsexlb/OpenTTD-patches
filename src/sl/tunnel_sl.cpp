/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file tunnel_sl.cpp Code handling saving and loading of tunnels */

#include "../stdafx.h"
#include "../newgrf_newsignals.h"
#include <set>
#include "../tunnel_base.h"
#include "../underground_reservation.h"
#include "../train.h"

#include "saveload.h"

#include "../safeguards.h"


static const NamedSaveLoad _tunnel_desc[] = {
	NSL("tile_n",     SLE_VAR(Tunnel, tile_n, SLE_UINT32)),
	NSL("tile_s",     SLE_VAR(Tunnel, tile_s, SLE_UINT32)),
	NSL("laid_route", SLE_CONDVARVEC_X(Tunnel, laid_route, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 2))),
	NSL("route_levels", SLE_CONDVARVEC_X(Tunnel, route_levels, SLE_INT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 3))),
	NSL("height",     SLE_VAR(Tunnel, height, SLE_UINT8)),
	NSL("is_chunnel", SLE_VAR(Tunnel, is_chunnel, SLE_BOOL)),
	NSL("style",      SLE_CONDVAR_X(Tunnel, style_n, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_NEW_SIGNAL_STYLES, 1, 4))),
	NSL("style_n",    SLE_CONDVAR_X(Tunnel, style_n, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_NEW_SIGNAL_STYLES, 5))),
	NSL("style_s",    SLE_CONDVAR_X(Tunnel, style_s, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_NEW_SIGNAL_STYLES, 5))),
};

static void Save_TUNN()
{
	SaveLoadTableData slt = SlTableHeader(_tunnel_desc);

	for (Tunnel *tunnel : Tunnel::Iterate()) {
		SlSetArrayIndex(tunnel->index);
		SlObjectSaveFiltered(tunnel, slt);
	}
}

static void Load_TUNN()
{
	SaveLoadTableData slt = SlTableHeaderOrRiff(_tunnel_desc);

	int index;
	while ((index = SlIterateArray()) != -1) {
		Tunnel *tunnel = Tunnel::CreateAtIndex(TunnelID(index));
		SlObjectLoadFiltered(tunnel, slt);
		if (tunnel->tile_n >= Map::Size() || tunnel->tile_s >= Map::Size() || tunnel->tile_n >= tunnel->tile_s) SlErrorCorrupt("Invalid tunnel endpoints");
		const auto &levels = tunnel->route_levels;
		if (!levels.empty()) {
			if (tunnel->laid_route.empty() || levels.size() != tunnel->laid_route.size() + 1 || levels.front() != tunnel->height || levels.back() != tunnel->height) SlErrorCorrupt("Invalid underground levels");
			for (size_t i = 1; i < levels.size(); ++i) if (levels[i] < -16 || levels[i] > 255 || std::abs(levels[i] - levels[i - 1]) > 1) SlErrorCorrupt("Invalid underground slope");
		}
		if (!tunnel->laid_route.empty()) {
			TileIndex prev = tunnel->tile_n;
			std::set<TileIndex> seen{tunnel->tile_n, tunnel->tile_s};
			for (TileIndex t : tunnel->laid_route) {
				if (t >= Map::Size() || DistanceManhattan(prev, t) != 1 || !seen.insert(t).second) SlErrorCorrupt("Invalid underground alignment");
				prev = t;
			}
			if (DistanceManhattan(prev, tunnel->tile_s) != 1) SlErrorCorrupt("Disconnected underground exit");
		}
		tunnel->UpdateIndexes();
	}
}


static const NamedSaveLoad _buried_desc[] = {
	NSL("tile", SLE_VAR(BuriedTrack, tile, SLE_UINT32)),
	NSL("level", SLE_VAR(BuriedTrack, level, SLE_INT16)),
	NSL("label", SLE_VAR(BuriedTrack, label, SLE_UINT32)),
	NSL("tracks", SLE_VAR(BuriedTrack, bits, SLE_UINT8)),
	NSL("uphill", SLE_CONDVAR_X(BuriedTrack, uphill, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 3))),
	NSL("portal_mouth", SLE_CONDVAR_X(BuriedTrack, portal_mouth, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 11))),
	NSL("signal_programs", SLE_CONDARR_X(BuriedTrack, signal_programs, SLE_UINT32, 6, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 12))),
	NSL("signal_styles", SLE_CONDARR_X(BuriedTrack, signal_styles, SLE_UINT8, 6, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 11))),
	NSL("signals", SLE_CONDVAR_X(BuriedTrack, signals, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 6))),
	NSL("one_way", SLE_CONDVAR_X(BuriedTrack, one_way, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 6))),
	NSL("semaphore", SLE_CONDVAR_X(BuriedTrack, semaphore, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 6))),
	NSL("facility", SLE_CONDVAR_X(BuriedTrack, facility, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 7))),
	NSL("style", SLE_CONDVAR_X(BuriedTrack, style, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 7))),
	NSL("owner", SLE_VAR(BuriedTrack, owner, SLE_UINT8)),
};

static void Save_BTRK()
{
	auto table = SlTableHeader(_buried_desc);
	int index = 0;
	for (auto &[key, track] : _buried_tracks) {
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&track, table);
	}
}

static void Load_BTRK()
{
	auto table = SlTableHeaderOrRiff(_buried_desc);
	while (SlIterateArray() != -1) {
		BuriedTrack track{};
		SlObjectLoadFiltered(&track, table);
		const uint16_t allowed = track.bits | (uint16_t(track.bits) << 8);
		const uint8_t signalled = track.signals | (track.signals >> 8);
		if (track.portal_mouth && (track.uphill == DiagDirection::Invalid || track.bits == 0)) SlErrorCorrupt("Invalid underground portal slope");
		for (auto style : track.signal_styles) if (style > MAX_NEW_SIGNAL_STYLES) SlErrorCorrupt("Invalid underground signal style");
		if ((track.signals & ~allowed) || ((track.one_way | track.semaphore) & ~signalled)) SlErrorCorrupt("Invalid buried signal");
		if (track.tile >= Map::Size() || track.level < -16 || track.level > 255 || (track.bits == 0 && track.uphill == DiagDirection::Invalid) || (track.uphill != DiagDirection::Invalid && track.uphill >= DiagDirection::End) || track.bits > 63 ||
				!_buried_tracks.emplace(std::make_pair(track.level, track.tile), track).second) SlErrorCorrupt("Invalid buried track");
	}
}

struct SavedPortal { TileIndex tile; uint32_t label; };
static const NamedSaveLoad _portal_desc[] = {
	NSL("tile", SLE_VAR(SavedPortal, tile, SLE_UINT32)),
	NSL("label", SLE_VAR(SavedPortal, label, SLE_UINT32)),
};
static void Save_UPRT()
{
	auto table = SlTableHeader(_portal_desc);
	int index = 0;
	for (auto [tile, label] : _unfinished_portals) {
		SavedPortal portal{tile, label};
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&portal, table);
	}
}
static void Load_UPRT()
{
	auto table = SlTableHeaderOrRiff(_portal_desc);
	while (SlIterateArray() != -1) {
		SavedPortal portal{};
		SlObjectLoadFiltered(&portal, table);
		if (portal.tile >= Map::Size() || !_unfinished_portals.emplace(portal.tile, portal.label).second) SlErrorCorrupt("Invalid underground portal");
	}
}

struct SavedGroundCorner { TileIndex tile; int16_t level, height; };
static const NamedSaveLoad _ground_corner_desc[] = {
	NSL("tile", SLE_VAR(SavedGroundCorner, tile, SLE_UINT32)),
	NSL("level", SLE_VAR(SavedGroundCorner, level, SLE_INT16)),
	NSL("height", SLE_VAR(SavedGroundCorner, height, SLE_INT16)),
};

static void Save_UGCR()
{
	auto table = SlTableHeader(_ground_corner_desc);
	int index = 0;
	for (const auto &[key, height] : _underground_corners) {
		SavedGroundCorner record{key.second, static_cast<int16_t>(key.first), height};
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&record, table);
	}
}

static void Load_UGCR()
{
	auto table = SlTableHeaderOrRiff(_ground_corner_desc);
	while (SlIterateArray() != -1) {
		SavedGroundCorner r{};
		SlObjectLoadFiltered(&r, table);
		if (r.tile >= Map::Size() || r.level < -16 || r.level > 255 || r.height < -16 || r.height > 255 ||
				std::abs(r.height - r.level) != 1 || !_underground_corners.emplace(std::make_pair(r.level, r.tile), r.height).second) SlErrorCorrupt("Invalid underground corner");
	}
}

/** Persist claims in train order. The tile occupancy index is derived on load. */
struct SavedUndergroundPath {
	uint32_t first;
	uint32_t end;
	std::vector<TileIndex> tiles;
	std::vector<uint8_t> directions;
	std::vector<int16_t> levels;
	std::vector<int16_t> entry_levels;
};
static const NamedSaveLoad _underground_path_desc[] = {
	NSL("end", SLE_CONDVAR_X(SavedUndergroundPath, end, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 6))),
	NSL("first", SLE_VAR(SavedUndergroundPath, first, SLE_UINT32)),
	NSL("tiles", SLE_VARVEC(SavedUndergroundPath, tiles, SLE_UINT32)),
	NSL("directions", SLE_VARVEC(SavedUndergroundPath, directions, SLE_UINT8)),
	NSL("levels", SLE_VARVEC(SavedUndergroundPath, levels, SLE_INT16)),
	NSL("entry_levels", SLE_CONDVARVEC_X(SavedUndergroundPath, entry_levels, SLE_INT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 13))),
};

static void Save_UGRS()
{
	auto table = SlTableHeader(_underground_path_desc);
	for (const auto &[owner, claim] : _underground_reservations.Claims()) {
		SavedUndergroundPath record{};
		record.end = static_cast<uint32_t>(claim.end);
		record.first = static_cast<uint32_t>(claim.first);
		record.levels.push_back(claim.route.front().entry_level);
		for (const auto &piece : claim.route) {
			record.tiles.push_back(piece.tile);
			record.directions.push_back(piece.direction);
			record.levels.push_back(piece.exit_level);
			if (SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 13)) record.entry_levels.push_back(piece.entry_level);
		}
		SlSetArrayIndex(owner);
		SlObjectSaveFiltered(&record, table);
	}
}

static void Load_UGRS()
{
	auto table = SlTableHeaderOrRiff(_underground_path_desc);
	int index;
	while ((index = SlIterateArray()) != -1) {
		SavedUndergroundPath record{};
		SlObjectLoadFiltered(&record, table);
		const bool separate_levels = SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 13);
		if (record.first >= record.tiles.size() || record.directions.size() != record.tiles.size() ||
				record.levels.size() != record.tiles.size() + 1 || (separate_levels && record.entry_levels.size() != record.tiles.size())) SlErrorCorrupt("Invalid underground reservation sizes");
		std::vector<UndergroundRouteStep> route;
		for (size_t i = 0; i < record.tiles.size(); ++i) {
			const auto tile = record.tiles[i];
			const auto td = static_cast<Trackdir>(record.directions[i]);
			const auto z = separate_levels ? record.entry_levels[i] : record.levels[i];
			const auto next_z = record.levels[i + 1];
			if (tile >= Map::Size() || !IsValidTrackdir(td) || std::min(z, next_z) < -16 ||
					std::max(z, next_z) > 255 || std::abs(next_z - z) > 1) SlErrorCorrupt("Invalid underground reservation step");
			const UndergroundRouteStep step{tile, td, z, next_z};
			if (!separate_levels && !route.empty() && !step.Continues(route.back())) SlErrorCorrupt("Disconnected underground reservation");
			route.push_back(step);
		}
		if (!_underground_reservations.Restore(VehicleID(index), route, record.first, SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 6) ? record.end : route.size())) SlErrorCorrupt("Conflicting underground reservations");
	}
}

static void ValidateUndergroundReservationOwners()
{

	for (const auto &[owner, claim] : _underground_reservations.Claims()) {
		if (!Train::IsValidID(owner)) SlErrorCorrupt("Missing train for underground reservation");
		/* The portal registry is loaded after the reservation chunk. Check
		 * live section boundaries here, after both have been restored. */
		for (size_t i = claim.first + 1; i < claim.route.size(); ++i) {
			const auto &previous = claim.route[i - 1];
			const auto &entry = claim.route[i];
			if (!entry.Continues(previous) && (!IsBuriedPortalExit(previous) ||
					!_unfinished_portals.contains(entry.tile) || IsBuriedPortalExit(entry) ||
					entry.entry_level != entry.exit_level || previous.entry_level != previous.exit_level)) {
				SlErrorCorrupt("Invalid gap between underground reservations");
			}
		}
	}
}

static ChunkSaveLoadSpecialOpResult Special_UGRS(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_PRE_PTRS) ValidateUndergroundReservationOwners();
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _underground_reservations.Claims().empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

extern const ChunkHandler tunnel_chunk_handlers[] = {
	{ 'UGRS', Save_UGRS, Load_UGRS, nullptr, nullptr, ChunkType::Table, Special_UGRS },
	{ 'UGCR', Save_UGCR, Load_UGCR, nullptr, nullptr, ChunkType::Table },
	{ 'UPRT', Save_UPRT, Load_UPRT, nullptr, nullptr, ChunkType::Table },
	{ 'BTRK', Save_BTRK, Load_BTRK, nullptr, nullptr, ChunkType::Table },
	{ 'TUNN', Save_TUNN, Load_TUNN, nullptr, nullptr, ChunkType::Table },
};

extern const ChunkHandlerTable _tunnel_chunk_handlers(tunnel_chunk_handlers);
