/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file tunnel_sl.cpp Code handling saving and loading of tunnels */

#include "../stdafx.h"
#include "../debug.h"
#include "../newgrf_newsignals.h"
#include <set>
#include "../tunnel_base.h"
#include "../bridge_deck_rail.h"
#include "../bridge_junction.h"
#include "../bridge_signal.h"
#include "../bridge_map.h"
#include "../legacy_tunnel_migration.h"
#include "../underground_reservation.h"
#include "../underground_detector.h"
#include "../underground_road.h"
#include "../road.h"
#include "../signal_func.h"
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
	NSLT("keep_native", SLE_VAR(Tunnel, keep_native, SLE_BOOL)),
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
	NSL("legacy_signal", SLE_CONDVAR_X(BuriedTrack, legacy_signal, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 19))),
	NSL("platform_bits", SLE_CONDVAR_X(BuriedTrack, platform_bits, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 21))),
	NSL("depot", SLE_CONDVAR_X(BuriedTrack, depot, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 23))),
	NSL("depot_facing", SLE_CONDVAR_X(BuriedTrack, depot_facing, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 23))),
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
		const auto max_legacy_signal = SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 20) ?
				BuriedLegacySignal::Bidirectional : BuriedLegacySignal::PbsOutlet;
		if (track.legacy_signal > max_legacy_signal) SlErrorCorrupt("Invalid legacy buried signal context");
		for (auto style : track.signal_styles) if (style > MAX_NEW_SIGNAL_STYLES) SlErrorCorrupt("Invalid underground signal style");
		if ((track.signals & ~allowed) || ((track.one_way | track.semaphore) & ~signalled)) SlErrorCorrupt("Invalid buried signal");
		if (track.depot != UINT16_MAX) {
			if (track.depot_facing >= DiagDirection::End || track.facility != UINT16_MAX || track.portal_mouth ||
					track.uphill != DiagDirection::Invalid || track.signals != 0 ||
					track.bits != TrackToTrackBits(DiagDirToDiagTrack(track.depot_facing))) SlErrorCorrupt("Invalid buried workshop");
		} else if (track.depot_facing != DiagDirection::Invalid) {
			SlErrorCorrupt("Invalid buried workshop facing");
		}
		if (track.tile >= Map::Size() || track.level < -16 || track.level > 255 || (track.bits == 0 && track.uphill == DiagDirection::Invalid) || (track.uphill != DiagDirection::Invalid && track.uphill >= DiagDirection::End) || track.bits > 63 ||
				!_buried_tracks.emplace(std::make_pair(track.level, track.tile), track).second) SlErrorCorrupt("Invalid buried track");
	}
	InvalidateBuriedSignalBlocks();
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
	InvalidateBuriedSignalBlocks();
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
	TileIndex joined_exit = INVALID_TILE;
	std::vector<TileIndex> earlier_exits;
	std::vector<TileIndex> announced_entries;
	std::vector<uint32_t> shared_steps;
	std::vector<uint32_t> shared_peers;
	std::vector<uint8_t> shared_contact_stops;
	uint8_t suffix_discarded = 0;
	uint8_t has_couple_contact = 0;
	uint32_t couple_waiting = 0;
	uint32_t couple_goal_tile = 0;
	uint8_t couple_goal_direction = 0;
	int16_t couple_goal_entry_level = 0;
	int16_t couple_goal_exit_level = 0;
};
static const NamedSaveLoad _underground_path_desc[] = {
	NSL("announced_entries", SLE_CONDVARVEC_X(SavedUndergroundPath, announced_entries, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 17))),
	NSL("end", SLE_CONDVAR_X(SavedUndergroundPath, end, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 6))),
	NSL("first", SLE_VAR(SavedUndergroundPath, first, SLE_UINT32)),
	NSL("tiles", SLE_VARVEC(SavedUndergroundPath, tiles, SLE_UINT32)),
	NSL("directions", SLE_VARVEC(SavedUndergroundPath, directions, SLE_UINT8)),
	NSL("levels", SLE_VARVEC(SavedUndergroundPath, levels, SLE_INT16)),
	NSL("entry_levels", SLE_CONDVARVEC_X(SavedUndergroundPath, entry_levels, SLE_INT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 13))),
	NSL("earlier_exits", SLE_CONDVARVEC_X(SavedUndergroundPath, earlier_exits, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 16))),
	NSL("joined_exit", SLE_CONDVAR_X(SavedUndergroundPath, joined_exit, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 15))),
	NSL("shared_steps", SLE_CONDVARVEC_X(SavedUndergroundPath, shared_steps, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 22))),
	NSL("shared_peers", SLE_CONDVARVEC_X(SavedUndergroundPath, shared_peers, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 22))),
	NSL("shared_contact_stops", SLE_CONDVARVEC_X(SavedUndergroundPath, shared_contact_stops, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 22))),
	NSL("suffix_discarded", SLE_CONDVAR_X(SavedUndergroundPath, suffix_discarded, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 24))),
	NSL("has_couple_contact", SLE_CONDVAR_X(SavedUndergroundPath, has_couple_contact, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 25))),
	NSL("couple_waiting", SLE_CONDVAR_X(SavedUndergroundPath, couple_waiting, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 25))),
	NSL("couple_goal_tile", SLE_CONDVAR_X(SavedUndergroundPath, couple_goal_tile, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 25))),
	NSL("couple_goal_direction", SLE_CONDVAR_X(SavedUndergroundPath, couple_goal_direction, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 25))),
	NSL("couple_goal_entry_level", SLE_CONDVAR_X(SavedUndergroundPath, couple_goal_entry_level, SLE_INT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 25))),
	NSL("couple_goal_exit_level", SLE_CONDVAR_X(SavedUndergroundPath, couple_goal_exit_level, SLE_INT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_RAIL, 25))),
};

/** The geometry and vehicles need not precede this chunk in the file. */
static std::optional<std::vector<UndergroundReservations::SavedClaim>> _loaded_underground_paths;

static void Save_UGRS()
{
	auto table = SlTableHeader(_underground_path_desc);
	for (const auto &[owner, claim] : _underground_reservations.Claims()) {
		SavedUndergroundPath record{};
		record.end = static_cast<uint32_t>(claim.end);
		record.first = static_cast<uint32_t>(claim.first);
		record.joined_exit = claim.joined_exit;
		record.earlier_exits = claim.earlier_exits;
		record.announced_entries = claim.announced_entries;
		record.suffix_discarded = claim.suffix_discarded ? 1 : 0;
		UndergroundReservations::SavedCoupleContact contact{};
		if (SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 25) && _underground_reservations.GetSavedCoupleContact(owner, contact)) {
			record.has_couple_contact = 1;
			record.couple_waiting = contact.waiting.base();
			record.couple_goal_tile = contact.goal.tile.base();
			record.couple_goal_direction = contact.goal.direction;
			record.couple_goal_entry_level = contact.goal.entry_level;
			record.couple_goal_exit_level = contact.goal.exit_level;
		}
		record.levels.push_back(claim.route.front().entry_level);
		for (const auto &piece : claim.route) {
			record.tiles.push_back(piece.tile);
			record.directions.push_back(piece.direction);
			record.levels.push_back(piece.exit_level);
			if (SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 13)) record.entry_levels.push_back(piece.entry_level);
		}
		if (SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 22)) {
			for (const auto &share : _underground_reservations.GetSavedShares(owner)) {
				record.shared_steps.push_back(static_cast<uint32_t>(share.step));
				record.shared_peers.push_back(share.peer.base());
				record.shared_contact_stops.push_back(share.contact_stop);
			}
		}
		SlSetArrayIndex(owner);
		SlObjectSaveFiltered(&record, table);
	}
}

static void Load_UGRS()
{
	if (_loaded_underground_paths.has_value()) SlErrorCorrupt("Duplicate underground reservation chunk");
	auto table = SlTableHeaderOrRiff(_underground_path_desc);
	const bool separate_levels = SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 13);
	std::vector<UndergroundReservations::SavedClaim> paths;
	int index;
	while ((index = SlIterateArray()) != -1) {
		SavedUndergroundPath record{};
		SlObjectLoadFiltered(&record, table);
		const size_t count = record.tiles.size();
		const size_t end = SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 6) ? record.end : count;
		if (record.first >= end || end > count || record.directions.size() != count || record.levels.size() != count + 1 ||
				(separate_levels && record.entry_levels.size() != count) || record.shared_steps.size() != record.shared_peers.size() ||
				record.shared_steps.size() != record.shared_contact_stops.size() || record.shared_steps.size() > end - record.first) {
			SlErrorCorrupt("Invalid underground reservation sizes");
		}
		UndergroundReservations::SavedClaim path{VehicleID(index), {}, record.first, end, record.joined_exit,
				std::move(record.earlier_exits), std::move(record.announced_entries)};
		path.route.reserve(count);
		for (size_t i = 0; i < count; ++i) {
			const auto tile = record.tiles[i];
			const auto td = static_cast<Trackdir>(record.directions[i]);
			const auto z = separate_levels ? record.entry_levels[i] : record.levels[i];
			const auto next_z = record.levels[i + 1];
			if (tile >= Map::Size() || !IsValidTrackdir(td) || std::min(z, next_z) < -16 ||
					std::max(z, next_z) > 255 || std::abs(next_z - z) > 1) SlErrorCorrupt("Invalid underground reservation step");
			const UndergroundRouteStep step{tile, td, z, next_z};
			if (!separate_levels && !path.route.empty() && !step.Continues(path.route.back())) SlErrorCorrupt("Disconnected underground reservation");
			path.route.push_back(step);
		}
		for (size_t i = 0; i < record.shared_steps.size(); ++i) {
			if (record.shared_contact_stops[i] > 1) SlErrorCorrupt("Invalid underground contact flag");
			path.shared.push_back({record.shared_steps[i], VehicleID(record.shared_peers[i]), record.shared_contact_stops[i] != 0});
		}
		if (record.suffix_discarded > 1) SlErrorCorrupt("Invalid underground suffix flag");
		path.suffix_discarded = record.suffix_discarded != 0;
		if (SlXvIsFeaturePresent(XSLFI_UNDERGROUND_RAIL, 25)) {
			if (record.has_couple_contact > 1) SlErrorCorrupt("Invalid underground coupling contact flag");
			if (record.has_couple_contact != 0) {
				const auto td = static_cast<Trackdir>(record.couple_goal_direction);
				if (!IsValidTrackdir(td) || record.couple_goal_tile >= Map::Size() ||
						std::min(record.couple_goal_entry_level, record.couple_goal_exit_level) < -16 ||
						std::max(record.couple_goal_entry_level, record.couple_goal_exit_level) > 255 ||
						std::abs(record.couple_goal_exit_level - record.couple_goal_entry_level) > 1) {
					SlErrorCorrupt("Invalid underground coupling contact goal");
				}
				path.couple_contact = UndergroundReservations::SavedCoupleContact{
						VehicleID(record.couple_waiting),
						UndergroundRouteStep{TileIndex{record.couple_goal_tile}, td, record.couple_goal_entry_level, record.couple_goal_exit_level}};
			}
		}
		paths.push_back(std::move(path));
	}
	_loaded_underground_paths = std::move(paths);
}

static void CommitUndergroundReservationLoad()
{
	if (!_loaded_underground_paths.has_value()) return;
	auto paths = std::move(*_loaded_underground_paths);
	_loaded_underground_paths.reset();
	std::vector<VehicleID> obsolete;
	for (const auto &claim : paths) {
		const auto owner = claim.owner;
		const auto reserved = std::span(claim.route).subspan(claim.first, claim.end - claim.first);
		if (!Train::IsValidID(owner)) {
			/* Older saves could retain a deleted train's claim. A train
			 * physically on this rail must still be kept protected. Only
			 * the saved positions are available before pointer fixups. */
			if (!claim.shared.empty()) SlErrorCorrupt("Missing owner for shared underground reservation");
			for (const auto *part : Train::Iterate()) {
				if (!part->vehstatus.Test(VehState::Hidden) || !(part->track & TRACK_BIT_MASK)) continue;
				const auto tile = TileVirtXY(part->x_pos, part->y_pos);
				if (std::ranges::any_of(reserved, [&](const auto &piece) {
					return piece.MatchesPosition(tile, part->z_pos) && (part->track & TrackToTrackBits(TrackdirToTrack(piece.direction)));
				})) SlErrorCorrupt("Missing owner for occupied underground reservation");
			}
			obsolete.push_back(owner);
			continue;
		}
		if (!claim.shared.empty() && !Train::Get(owner)->IsPrimaryVehicle()) SlErrorCorrupt("Non-primary owner for shared underground reservation");

		/* The portal registry is loaded after the reservation chunk. Check
		 * live boundaries only after both have been read. */
		const auto has_exit = [&](TileIndex tile) {
			return std::ranges::any_of(reserved, [=](const auto &piece) { return piece.tile == tile && IsBuriedPortalExit(piece); });
		};
		std::set<TileIndex> exits;
		for (TileIndex tile : claim.earlier_exits) {
			if (claim.joined_exit == INVALID_TILE || tile == claim.joined_exit || !has_exit(tile) || !exits.insert(tile).second) {
				SlErrorCorrupt("Invalid earlier underground portal");
			}
		}
		if (claim.joined_exit != INVALID_TILE && !has_exit(claim.joined_exit)) SlErrorCorrupt("Invalid joined underground portal");
		std::set<TileIndex> entrances;
		for (TileIndex tile : claim.announced_entries) {
			if (!entrances.insert(tile).second || !std::ranges::any_of(reserved, [=](const auto &piece) {
				return piece.tile == tile && IsBuriedPortal(piece) && !IsBuriedPortalExit(piece);
			})) SlErrorCorrupt("Invalid underground entrance detector");
		}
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
	UndergroundReservations validated;
	if (!validated.RestoreBatch(std::move(paths))) SlErrorCorrupt("Conflicting underground reservations");
	for (const auto owner : obsolete) {
		Debug(sl, 0, "Released unoccupied underground reservation without a train owner: {}", owner);
		validated.ReleaseThrough(owner, validated.Claims().at(owner).route.size());
	}
	_underground_reservations = std::move(validated);
}

static ChunkSaveLoadSpecialOpResult Special_UGRS(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_PRE_PTRS) CommitUndergroundReservationLoad();
	if (op == CSLSO_PRE_NULL_PTRS) _loaded_underground_paths.reset();
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _underground_reservations.Claims().empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

static const NamedSaveLoad _detector_approach_desc[] = {
	NSL("entry", SLE_VAR(UndergroundDetectorApproach, entry, SLE_UINT32)),
	NSL("destination", SLE_VAR(UndergroundDetectorApproach, destination, SLE_UINT32)),
	NSL("order_index", SLE_VAR(UndergroundDetectorApproach, order_index, SLE_UINT16)),
	NSL("order_destination", SLE_VAR(UndergroundDetectorApproach, order_destination, SLE_UINT16)),
	NSL("order_type", SLE_VAR(UndergroundDetectorApproach, order_type, SLE_UINT8)),
};

static void Save_UGDA()
{
	auto table = SlTableHeader(_detector_approach_desc);
	for (const auto &[id, approach] : _underground_detector_approaches) {
		SlSetArrayIndex(id);
		auto record = approach;
		SlObjectSaveFiltered(&record, table);
	}
}

static void Load_UGDA()
{
	auto table = SlTableHeaderOrRiff(_detector_approach_desc);
	for (int id; (id = SlIterateArray()) != -1;) {
		UndergroundDetectorApproach approach{};
		SlObjectLoadFiltered(&approach, table);
		if (approach.entry >= Map::Size() || !_underground_detector_approaches.emplace(VehicleID(id), approach).second) SlErrorCorrupt("Invalid underground detector approach");
	}
}

static ChunkSaveLoadSpecialOpResult Special_UGDA(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_PRE_PTRS) {
		for (const auto &[id, approach] : _underground_detector_approaches) {
			if (!Train::IsValidID(id)) SlErrorCorrupt("Invalid underground detector vehicle");
		}
	}
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _underground_detector_approaches.empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

struct SavedTunnelMigrationRetries {
	std::vector<uint32_t> tunnels;
};

static const NamedSaveLoad _tunnel_migration_retry_desc[] = {
	NSL("tunnels", SLE_VARVEC(SavedTunnelMigrationRetries, tunnels, SLE_UINT32)),
};

static void Save_UTMR()
{
	auto table = SlTableHeader(_tunnel_migration_retry_desc);
	SavedTunnelMigrationRetries record;
	for (auto id : _legacy_tunnel_migration_retries) record.tunnels.push_back(id.base());
	SlSetArrayIndex(0);
	SlObjectSaveFiltered(&record, table);
}

static void Load_UTMR()
{
	auto table = SlTableHeaderOrRiff(_tunnel_migration_retry_desc);
	if (SlIterateArray() != 0) SlErrorCorrupt("Invalid tunnel migration retry queue");
	SavedTunnelMigrationRetries record;
	SlObjectLoadFiltered(&record, table);
	if (SlIterateArray() != -1) SlErrorCorrupt("Multiple tunnel migration retry queues");
	for (const uint32_t id : record.tunnels) {
		if (!Tunnel::IsValidID(TunnelID{id}) || !_legacy_tunnel_migration_retries.emplace(id).second) {
			SlErrorCorrupt("Invalid or duplicate tunnel migration retry");
		}
	}
}

static ChunkSaveLoadSpecialOpResult Special_UTMR(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _legacy_tunnel_migration_retries.empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

static const NamedSaveLoad _buried_road_desc[] = {
	NSL("tile", SLE_VAR(BuriedRoad, tile, SLE_UINT32)),
	NSL("level", SLE_VAR(BuriedRoad, level, SLE_INT16)),
	NSL("bits", SLE_VAR(BuriedRoad, bits, SLE_UINT8)),
	NSL("owner", SLE_VAR(BuriedRoad, owner, SLE_UINT8)),
	NSL("roadtype", SLE_VAR(BuriedRoad, roadtype, SLE_UINT8)),
	NSL("one_way", SLE_CONDVAR_X(BuriedRoad, one_way, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_ROAD, 3))),
	NSL("uphill", SLE_VAR(BuriedRoad, uphill, SLE_UINT8)),
	NSL("facility", SLE_VAR(BuriedRoad, facility, SLE_UINT16)),
	NSL("stop", SLE_VAR(BuriedRoad, stop, SLE_UINT16)),
	NSL("stop_kind", SLE_VAR(BuriedRoad, stop_kind, SLE_UINT8)),
	NSL("stop_type", SLE_VAR(BuriedRoad, stop_type, SLE_UINT8)),
	NSL("stop_specindex", SLE_CONDVAR_X(BuriedRoad, stop_specindex, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_ROAD, 2))),
	NSL("stop_axis", SLE_VAR(BuriedRoad, stop_axis, SLE_UINT8)),
	NSL("bay_dir", SLE_VAR(BuriedRoad, bay_dir, SLE_UINT8)),
	NSL("portal_mouth", SLE_VAR(BuriedRoad, portal_mouth, SLE_BOOL)),
	NSL("depot", SLE_CONDVAR_X(BuriedRoad, depot, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_ROAD, 4))),
	NSL("depot_facing", SLE_CONDVAR_X(BuriedRoad, depot_facing, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_ROAD, 4))),
};

static void Save_BRSR()
{
	auto table = SlTableHeader(_buried_road_desc);
	int index = 0;
	for (auto &[key, road] : _buried_roads) {
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&road, table);
	}
}

static void Load_BRSR()
{
	auto table = SlTableHeaderOrRiff(_buried_road_desc);
	while (SlIterateArray() != -1) {
		BuriedRoad road{};
		SlObjectLoadFiltered(&road, table);
		if (road.tile >= Map::Size() || road.level < -16 || road.level > 255 || road.bits > 15 || road.one_way.base() > DRD_BOTH.base() ||
				(road.uphill != DiagDirection::Invalid && road.uphill >= DiagDirection::End) ||
				road.stop_kind > 2 ||
				(road.bay_dir != DiagDirection::Invalid && road.bay_dir >= DiagDirection::End)) SlErrorCorrupt("Invalid buried road");
		if (road.depot != UINT16_MAX) {
			if (road.depot_facing >= DiagDirection::End || road.facility != UINT16_MAX || road.stop != UINT16_MAX ||
					road.stop_kind != 0 || road.uphill != DiagDirection::Invalid || road.portal_mouth ||
					road.one_way.Any() || road.roadtype >= ROADTYPE_END ||
					RoadTypeIsTram(static_cast<RoadType>(road.roadtype)) ||
					road.bits != (DiagDirToAxis(road.depot_facing) == Axis::X ? ROAD_X.base() : ROAD_Y.base())) SlErrorCorrupt("Invalid buried road depot");
		} else if (road.depot_facing != DiagDirection::Invalid) {
			SlErrorCorrupt("Invalid buried road depot facing");
		}
		if (!_buried_roads.emplace(std::make_pair(road.level, road.tile), road).second) SlErrorCorrupt("Invalid buried road");
	}
}

struct SavedRoadPortal { TileIndex tile; uint8_t roadtype; };
static const NamedSaveLoad _road_portal_desc[] = {
	NSL("tile", SLE_VAR(SavedRoadPortal, tile, SLE_UINT32)),
	NSL("roadtype", SLE_VAR(SavedRoadPortal, roadtype, SLE_UINT8)),
};

static void Save_BRPT()
{
	auto table = SlTableHeader(_road_portal_desc);
	int index = 0;
	for (const auto &[tile, roadtype] : _unfinished_road_portals) {
		SavedRoadPortal portal{tile, roadtype};
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&portal, table);
	}
}

static void Load_BRPT()
{
	auto table = SlTableHeaderOrRiff(_road_portal_desc);
	while (SlIterateArray() != -1) {
		SavedRoadPortal portal{};
		SlObjectLoadFiltered(&portal, table);
		if (portal.tile >= Map::Size() || !_unfinished_road_portals.emplace(portal.tile, portal.roadtype).second) SlErrorCorrupt("Invalid road portal");
	}
}

static const NamedSaveLoad _bridge_junction_desc[] = {
	NSL("tile",         SLE_VAR(BridgeJunction, tile,         SLE_UINT32)),
	NSL("height",       SLE_VAR(BridgeJunction, height,       SLE_UINT8)),
	NSL("axis",         SLE_VAR(BridgeJunction, axis,         SLE_UINT8)),
	NSL("tracks",       SLE_VAR(BridgeJunction, tracks,       SLE_UINT8)),
	NSL("reserved",     SLE_VAR(BridgeJunction, reserved,     SLE_UINT8)),
	NSL("seg_reserved", SLE_VAR(BridgeJunction, seg_reserved, SLE_UINT8)),
};

static void Save_BRJN()
{
	auto table = SlTableHeader(_bridge_junction_desc);
	int index = 0;
	for (auto &[tile, junction] : _bridge_junctions) {
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&junction, table);
	}
}

static void Load_BRJN()
{
	auto table = SlTableHeaderOrRiff(_bridge_junction_desc);
	while (SlIterateArray() != -1) {
		BridgeJunction j{};
		SlObjectLoadFiltered(&j, table);
		/* Reservation mirrors are derived from the BDRL ledger chunk; ignore legacy persisted bits. */
		j.reserved = TRACK_BIT_NONE;
		j.seg_reserved = 0;
		if (const char *err = InsertLoadedBridgeJunction(j); err != nullptr) {
			SlErrorCorrupt(err);
		}
	}
}

static ChunkSaveLoadSpecialOpResult Special_BRJN(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _bridge_junctions.empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

static const NamedSaveLoad _bridge_signal_desc[] = {
	NSL("tile",         SLE_VAR(BridgeSignal, tile,         SLE_UINT32)),
	NSL("height",       SLE_VAR(BridgeSignal, height,       SLE_UINT8)),
	NSL("axis",         SLE_VAR(BridgeSignal, axis,         SLE_UINT8)),
	NSL("type",         SLE_VAR(BridgeSignal, type,         SLE_UINT8)),
	NSL("variant",      SLE_VAR(BridgeSignal, variant,      SLE_UINT8)),
	NSL("style",        SLE_VAR(BridgeSignal, style,        SLE_UINT8)),
	NSL("present",      SLE_VAR(BridgeSignal, present,      SLE_UINT8)),
	NSL("states",       SLE_VAR(BridgeSignal, states,       SLE_UINT8)),
	NSL("seg_reserved", SLE_VAR(BridgeSignal, seg_reserved, SLE_UINT8)),
};

static void Save_BRSG()
{
	auto table = SlTableHeader(_bridge_signal_desc);
	int index = 0;
	for (auto &[tile, signal] : _bridge_signals) {
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&signal, table);
	}
}

static void Load_BRSG()
{
	auto table = SlTableHeaderOrRiff(_bridge_signal_desc);
	while (SlIterateArray() != -1) {
		BridgeSignal s{};
		SlObjectLoadFiltered(&s, table);
		/* Signal lamps and reservation mirrors are derived from the BDRL ledger chunk. */
		s.states = 0;
		s.seg_reserved = 0;
		if (const char *err = InsertLoadedBridgeSignal(s); err != nullptr) {
			SlErrorCorrupt(err);
		}
	}
}

static ChunkSaveLoadSpecialOpResult Special_BRSG(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _bridge_signals.empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

struct SavedBridgeDeckRail {
	TileIndex tile = INVALID_TILE;
	TrackBits tracks = TRACK_BIT_NONE;
	TrackBits reserved = TRACK_BIT_NONE;
	uint8_t reserved_dirs = 0;
	VehicleID owner = VehicleID::Invalid();
};

static const NamedSaveLoad _bridge_deck_rail_desc[] = {
	NSL("tile",          SLE_VAR(SavedBridgeDeckRail, tile,          SLE_UINT32)),
	NSL("tracks",        SLE_VAR(SavedBridgeDeckRail, tracks,        SLE_UINT8)),
	NSL("reserved",      SLE_VAR(SavedBridgeDeckRail, reserved,      SLE_UINT8)),
	NSL("reserved_dirs", SLE_VAR(SavedBridgeDeckRail, reserved_dirs, SLE_UINT8)),
	NSL("owner",         SLE_VAR(SavedBridgeDeckRail, owner,         SLE_UINT32)),
};

static void Save_BDRL()
{
	auto table = SlTableHeader(_bridge_deck_rail_desc);
	int index = 0;
	for (const auto &[tile, rail] : _bridge_deck_rail) {
		SavedBridgeDeckRail rec{tile, rail.tracks, rail.reserved, rail.reserved_dirs, rail.owner};
		SlSetArrayIndex(index++);
		SlObjectSaveFiltered(&rec, table);
	}
}

static void Load_BDRL()
{
	auto table = SlTableHeaderOrRiff(_bridge_deck_rail_desc);
	_bridge_deck_rail.clear();
	while (SlIterateArray() != -1) {
		SavedBridgeDeckRail rec{};
		SlObjectLoadFiltered(&rec, table);
		if (!IsBridgeDeckRailTile(rec.tile) || (rec.reserved & ~rec.tracks) != 0 || TracksOverlap(rec.reserved)) {
			SlErrorCorrupt("Invalid bridge deck rail reservation record");
		}
		const TileIndex tile = rec.tile;
		_bridge_deck_rail.emplace(tile, BridgeDeckRail{rec.tracks, rec.reserved, rec.reserved_dirs, rec.owner});
		SyncBridgeDeckNodeMirrors(tile);
	}
	/* Old saves without BDRL carry no deck reservations; ensure all mirrors start clean. */
	for (const auto &[tile, j] : _bridge_junctions) {
		if (!_bridge_deck_rail.contains(tile)) SyncBridgeDeckNodeMirrors(tile);
	}
	for (const auto &[tile, s] : _bridge_signals) {
		if (!_bridge_deck_rail.contains(tile)) SyncBridgeDeckNodeMirrors(tile);
	}
}

static ChunkSaveLoadSpecialOpResult Special_BDRL(uint32_t, ChunkSaveLoadSpecialOp op)
{
	if (op == CSLSO_SHOULD_SAVE_CHUNK && _bridge_deck_rail.empty()) return CSLSOR_DONT_SAVE_CHUNK;
	return CSLSOR_NONE;
}

extern const ChunkHandler tunnel_chunk_handlers[] = {
	{ 'UGDA', Save_UGDA, Load_UGDA, nullptr, nullptr, ChunkType::Table, Special_UGDA },
	{ 'UGRS', Save_UGRS, Load_UGRS, nullptr, nullptr, ChunkType::Table, Special_UGRS },
	{ 'UGCR', Save_UGCR, Load_UGCR, nullptr, nullptr, ChunkType::Table },
	{ 'UPRT', Save_UPRT, Load_UPRT, nullptr, nullptr, ChunkType::Table },
	{ 'BTRK', Save_BTRK, Load_BTRK, nullptr, nullptr, ChunkType::Table },
	{ 'TUNN', Save_TUNN, Load_TUNN, nullptr, nullptr, ChunkType::Table },
	{ 'UTMR', Save_UTMR, Load_UTMR, nullptr, nullptr, ChunkType::Table, Special_UTMR },
	{ 'BRSR', Save_BRSR, Load_BRSR, nullptr, nullptr, ChunkType::Table },
	{ 'BRPT', Save_BRPT, Load_BRPT, nullptr, nullptr, ChunkType::Table },
	{ 'BRJN', Save_BRJN, Load_BRJN, nullptr, nullptr, ChunkType::Table, Special_BRJN },
	{ 'BRSG', Save_BRSG, Load_BRSG, nullptr, nullptr, ChunkType::Table, Special_BRSG },
	{ 'BDRL', Save_BDRL, Load_BDRL, nullptr, nullptr, ChunkType::Table, Special_BDRL },
};

extern const ChunkHandlerTable _tunnel_chunk_handlers(tunnel_chunk_handlers);
