/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file rail_cmd.cpp Handling of rail tiles. */

#include "stdafx.h"
#include "object_base.h"
#include "station_cmd.h"
#include "newgrf_station.h"
#include "base_station_base.h"
#include "blueprint.h"
#include "viewport_func.h"
#include "command_func.h"
#include "depot_base.h"
#include "depot_bridge.h"
#include "pathfinder/yapf/yapf_cache.h"
#include "newgrf_debug.h"
#include "newgrf_railtype.h"
#include "train.h"
#include "autoslope.h"
#include "water.h"
#include "tunnelbridge_map.h"
#include "bridge_signal_map.h"
#include "vehicle_func.h"
#include "sound_func.h"
#include "tunnelbridge.h"
#include "elrail_func.h"
#include "town.h"
#include "pbs.h"
#include "signal_func.h"
#include "company_base.h"
#include "core/backup_type.hpp"
#include "date_func.h"
#include "core/container_func.hpp"
#include "strings_func.h"
#include "company_gui.h"
#include "object_map.h"
#include "tracerestrict.h"
#include "tracerestrict_overtaking.h"
#include "programmable_signals.h"
#include "spritecache.h"
#include "core/container_func.hpp"
#include "news_func.h"
#include "scope.h"
#include "newgrf_newsignals.h"
#include "pathfinder/water_regions.h"
#include "landscape_cmd.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "rail_cmd.h"
#include "rail_platform_geometry.h"
#include "buried_rail_depot.h"
#include "rail_settings.h"
#include "object_base.h"
#include "tile_cmd.h"
#include "tile_track_func.h"

#include "table/strings.h"
#include "table/railtypes.h"
#include "table/track_land.h"

#include <vector>

#include "station_base.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "underground_reservation.h"
#include <set>
#include "object_base.h"
#include "tunnelbridge_cmd.h"
#include "safeguards.h"

/** Helper type for lists/vectors of trains */
typedef std::vector<Train *> TrainList;

RailTypeInfo _railtypes[RAILTYPE_END];
std::vector<RailType> _sorted_railtypes; ///< Sorted list of rail types.
TileIndex _rail_track_endtile; ///< The end of a rail track; as hidden return from the rail build/remove command for GUI purposes.
RailTypes _railtypes_hidden_mask;
std::array<RailTypes, 3> _railtypes_acceleration_type_masks;
RailTypes _railtypes_non_realistic_braking;

static CommandCost RemoveTrainDepot(TileIndex tile, DoCommandFlags flags);

/**
 * Cycle to the next signal side at the given track on a tile.
 * For path based signals there are two options, for other signals there is a third option with both sides.
 * @param t The tile to update.
 * @param track The track to update for.
 */
static void CycleSignalSide(TileIndex t, Track track)
{
	uint8_t sig;
	uint8_t pos = (track == TRACK_LOWER || track == TRACK_RIGHT) ? 4 : 6;

	sig = GB(_m[t].m3, pos, 2);
	if (--sig == 0) sig = (IsPbsSignal(GetSignalType(t, track)) || _settings_game.vehicle.train_braking_model == TBM_REALISTIC) ? 2 : 3;
	SB(_m[t].m3, pos, 2, sig);
}

/**
 * Reset all rail type information to its default values.
 */
void ResetRailTypes()
{
	static_assert(std::size(_original_railtypes) <= std::size(_railtypes));

	auto insert = std::copy(std::begin(_original_railtypes), std::end(_original_railtypes), std::begin(_railtypes));
	std::fill(insert, std::end(_railtypes), RailTypeInfo{});

	_railtypes_hidden_mask = {};
}

static void ResolveRailTypeGUISignalSprites(RailTypeInfo *rti, uint8_t style, RailTypeInfo::SignalSprites &signals)
{
	/* Array of default GUI signal sprite numbers. */
	const EnumIndexArray<EnumIndexArray<SpriteID, SignalType, SignalType::End>, SignalVariant, SignalVariant::End> _signal_lookup{{{
		{SPR_IMG_SIGNAL_ELECTRIC_NORM,  SPR_IMG_SIGNAL_ELECTRIC_ENTRY, SPR_IMG_SIGNAL_ELECTRIC_EXIT,
		 SPR_IMG_SIGNAL_ELECTRIC_COMBO, SPR_IMG_SIGNAL_ELECTRIC_PBS,   SPR_IMG_SIGNAL_ELECTRIC_PBS_OWAY,
		 SPR_IMG_SIGNAL_ELECTRIC_PROG,  SPR_IMG_SIGNAL_ELECTRIC_NO_ENTRY},

		{SPR_IMG_SIGNAL_SEMAPHORE_NORM,  SPR_IMG_SIGNAL_SEMAPHORE_ENTRY, SPR_IMG_SIGNAL_SEMAPHORE_EXIT,
		 SPR_IMG_SIGNAL_SEMAPHORE_COMBO, SPR_IMG_SIGNAL_SEMAPHORE_PBS,   SPR_IMG_SIGNAL_SEMAPHORE_PBS_OWAY,
		 SPR_IMG_SIGNAL_SEMAPHORE_PROG,  SPR_IMG_SIGNAL_SEMAPHORE_NO_ENTRY},
	}}};

	auto default_sprite = [&](SignalVariant var, SignalType type) -> SpriteID {
		SpriteID spr = _signal_lookup[var][type];
		if (_settings_client.gui.show_all_signal_default == SSDM_ON) {
			if (type == SignalType::Prog) {
				spr += SPR_DUP_PROGSIGNAL_BASE - SPR_PROGSIGNAL_BASE;
			} else if (type == SignalType::NoEntry) {
				spr += SPR_DUP_EXTRASIGNAL_BASE - SPR_EXTRASIGNAL_BASE;
			} else if (var == SignalVariant::Electric && type == SignalType::Block) {
				spr += SPR_DUP_ORIGINAL_SIGNALS_BASE - SPR_ORIGINAL_SIGNALS_BASE;
			} else {
				spr += SPR_DUP_SIGNALS_BASE - SPR_SIGNALS_BASE;
			}
		}
		return spr;
	};

	for (SignalType type : EnumRange(SignalType::End)) {
		for (SignalVariant var : {SignalVariant::Electric, SignalVariant::Semaphore}) {
			PalSpriteID red   = GetCustomSignalSprite(rti, INVALID_TILE, type, var, 0, { CSSC_GUI }, style).sprite;
			if (red.sprite != 0) {
				signals[type][var][SignalState::Red] = { red.sprite + SIGNAL_TO_SOUTH, red.pal };
			} else {
				signals[type][var][SignalState::Red] = { default_sprite(var, type), PAL_NONE };
			}
			if (type == SignalType::NoEntry) {
				signals[type][var][SignalState::Green] = signals[type][var][SignalState::Red];
				continue;
			}
			PalSpriteID green = GetCustomSignalSprite(rti, INVALID_TILE, type, var, 255, { CSSC_GUI }, style).sprite;
			if (green.sprite != 0) {
				signals[type][var][SignalState::Green] = { green.sprite + SIGNAL_TO_SOUTH, green.pal };
			} else {
				signals[type][var][SignalState::Green] = { default_sprite(var, type) + 1, PAL_NONE };
			}
		}
	}
}

void ResolveRailTypeGUISprites(RailTypeInfo *rti)
{
	SpriteID cursors_base = GetCustomRailSprite(rti, INVALID_TILE, RailSpriteType::UI);
	if (cursors_base != 0) {
		rti->gui_sprites.build_ns_rail = cursors_base +  0;
		rti->gui_sprites.build_x_rail  = cursors_base +  1;
		rti->gui_sprites.build_ew_rail = cursors_base +  2;
		rti->gui_sprites.build_y_rail  = cursors_base +  3;
		rti->gui_sprites.auto_rail     = cursors_base +  4;
		rti->gui_sprites.build_depot   = cursors_base +  5;
		rti->gui_sprites.build_tunnel  = cursors_base +  6;
		rti->gui_sprites.convert_rail  = cursors_base +  7;
		rti->cursor.rail_ns   = cursors_base +  8;
		rti->cursor.rail_swne = cursors_base +  9;
		rti->cursor.rail_ew   = cursors_base + 10;
		rti->cursor.rail_nwse = cursors_base + 11;
		rti->cursor.autorail  = cursors_base + 12;
		rti->cursor.depot     = cursors_base + 13;
		rti->cursor.tunnel    = cursors_base + 14;
		rti->cursor.convert   = cursors_base + 15;
	}

	ResolveRailTypeGUISignalSprites(rti, 0, rti->gui_sprites.signals);
}

/**
 * Compare railtypes based on their sorting order.
 * @param first  The railtype to compare to.
 * @param second The railtype to compare.
 * @return True iff the first should be sorted before the second.
 */
static bool CompareRailTypes(const RailType &first, const RailType &second)
{
	if (_settings_client.gui.sort_track_types_by_speed) {
		RailType rt[2] = { first, second };
		uint sort_value[2];

		for (int i = 0; i < 2; ++i) {
			// Last sort by speed
			sort_value[i] = (GetRailTypeInfo(rt[i])->max_speed != 0) ? GetRailTypeInfo(rt[i])->max_speed : UINT16_MAX;

			// Inside those categories filter by compatibility with each other.
			if (!HasPowerOnRail(rt[i], rt[(i + 1) % 2])) {
				sort_value[i] += (1 << 16);
			}

			// We sort by Rail, Electric and others
			if (!HasPowerOnRail(rt[i], RAILTYPE_RAIL)) {
				sort_value[i] += (1 << 17);

				if (!HasPowerOnRail(rt[i], RAILTYPE_ELECTRIC)) {
					sort_value[i] += (1 << 18);

					if (!HasPowerOnRail(rt[i], RAILTYPE_MONO) && HasPowerOnRail(rt[i], RAILTYPE_MAGLEV)) {
						sort_value[i] += (1 << 19);
					}
				}
			}

			// Then Mono
			if (HasPowerOnRail(rt[i], RAILTYPE_MONO)) {
				sort_value[i] += (1 << 20);
			}

			// Maglev is second last
			if (HasPowerOnRail(rt[i], RAILTYPE_MAGLEV)) {
				sort_value[i] += (1 << 21);
			}

			// All no-speed tracks (like planning and lifted) go to the end
			if (GetRailTypeInfo(rt[i])->max_speed == 0) {
				sort_value[i] += (1 << 22);
			}
		}

		return std::tie(sort_value[0], first) < std::tie(sort_value[1], second);
	} else {
		return std::tie(GetRailTypeInfo(first)->sorting_order, first) < std::tie(GetRailTypeInfo(second)->sorting_order, second);
	}
}

void SortRailTypes()
{
	std::sort(_sorted_railtypes.begin(), _sorted_railtypes.end(), CompareRailTypes);
}

void UpdateRailGuiSprites()
{
	for (RailType rt : EnumRange(RAILTYPE_END)) {
		ResolveRailTypeGUISprites(&_railtypes[rt]);
	}

	for (uint8_t style = 0; style < _num_new_signal_styles; style++) {
		ResolveRailTypeGUISignalSprites(nullptr, style + 1, _new_signal_styles[style].signals);
	}
}

/**
 * Resolve sprites of custom rail types
 */
void InitRailTypes()
{
	UpdateRailGuiSprites();

	_sorted_railtypes.clear();
	_railtypes_acceleration_type_masks.fill({});
	_railtypes_non_realistic_braking = {};
	for (RailType rt : EnumRange(RAILTYPE_END)) {
		bool hidden = _railtypes[rt].flags.Test(RailTypeFlag::Hidden);
		if (hidden) _railtypes_hidden_mask.Set(rt);
		if (!_railtypes[rt].label.Empty()) {
			_sorted_railtypes.push_back(rt);
		}
		size_t accel_type = static_cast<size_t>(_railtypes[rt].acceleration_type);
		if (accel_type < _railtypes_acceleration_type_masks.size()) _railtypes_acceleration_type_masks[accel_type].Set(rt);
		if (_railtypes[rt].ctrl_flags.Test(RailTypeCtrlFlag::NoRealisticBraking)) _railtypes_non_realistic_braking.Set(rt);
	}
	SortRailTypes();
}

void InitRailTypesIndirectCompatibility()
{
	std::array<RailTypes, RAILTYPE_END> overall_compatibility;
	for (RailType rt : EnumRange(RAILTYPE_END)) {
		overall_compatibility[rt] = _railtypes[rt].compatible_railtypes;
		_railtypes[rt].indirect_compatible_railtypes = _railtypes[rt].compatible_railtypes;
	}

	for (const Engine *e : Engine::IterateType(VehicleType::Train)) {
		RailTypes rts = e->VehInfo<RailVehicleInfo>().intended_railtypes;
		if (HasAtMostOneBit(rts)) continue;

		RailType first_rt = *rts.begin();
		overall_compatibility[first_rt].Set(rts);
	}

	for (RailType rt : EnumRange(RAILTYPE_END)) {
		RailTypes::BaseType compatible = overall_compatibility[rt].base();
		RailTypes::BaseType to_check = compatible;
		while (to_check != 0) {
			RailType i = (RailType)FindFirstBit(to_check);
			to_check = KillFirstBit(to_check);
			RailTypes::BaseType new_types = overall_compatibility[i].base() & (~compatible);
			to_check |= new_types;
			compatible |= new_types;
		}
		RailTypes::BaseType to_update = compatible;
		while (to_update != 0) {
			RailType i = (RailType)FindFirstBit(to_update);
			to_update = KillFirstBit(to_update);
			_railtypes[i].indirect_compatible_railtypes = RailTypes(compatible);
		}
	}
}

/**
 * Allocate a new rail type label
 * @param label The label of the rail type.
 * @return The allocated type, or \c INVALID_RAILTYPE upon failures.
 */
RailType AllocateRailType(RailTypeLabel label)
{
	auto it = std::ranges::find(_railtypes, RailTypeLabel{}, &RailTypeInfo::label);
	if (it == std::end(_railtypes)) return INVALID_RAILTYPE;

	RailTypeInfo &rti = *it;
	RailType rt = rti.Index();

	/* Set up new rail type based on default rail. */
	rti = _original_railtypes[RAILTYPE_RAIL];
	rti.label = label;
	rti.alternate_labels.clear();

	/* Make us compatible with ourself. */
	rti.powered_railtypes = rt;
	rti.compatible_railtypes = rt;

	/* We also introduce ourself. */
	rti.introduces_railtypes = rt;

	/* Default sort order; order of allocation, but with some
	 * offsets so it's easier for NewGRF to pick a spot without
	 * changing the order of other (original) rail types.
	 * The << is so you can place other railtypes in between the
	 * other railtypes, the 7 is to be able to place something
	 * before the first (default) rail type. */
	rti.sorting_order = rt << 4 | 7;

	if (label == RailTypeLabel{"TELE"} || label == RailTypeLabel{"PIPE"} || label == RailTypeLabel{"WIRE"}) rti.ctrl_flags.Set(RailTypeCtrlFlag::NoRealisticBraking);

	return rt;
}

/** Lookup table to convert tile's slope into corresponding track sprite offset. */
static constexpr NonSteepSlopeIndexArray<uint8_t> _track_sloped_sprites = {
	0xFF, // Dummy value to prevent `index - 1` while accesing.
	14, 15, 22, 13,
	 0, 21, 17, 12,
	23,  0, 18, 20,
	19, 16
};


/*         4
 *     ---------
 *    |\       /|
 *    | \    1/ |
 *    |  \   /  |
 *    |   \ /   |
 *  16|    \    |32
 *    |   / \2  |
 *    |  /   \  |
 *    | /     \ |
 *    |/       \|
 *     ---------
 *         8
 */



/* MAP2 byte:    abcd???? => Signal On? Same coding as map3lo
 * MAP3LO byte:  abcd???? => Signal Exists?
 *               a and b are for diagonals, upper and left,
 *               one for each direction. (ie a == NE->SW, b ==
 *               SW->NE, or v.v., I don't know. b and c are
 *               similar for lower and right.
 * MAP2 byte:    ????abcd => Type of ground.
 * MAP3LO byte:  ????abcd => Type of rail.
 * MAP5:         00abcdef => rail
 *               01abcdef => rail w/ signals
 *               10uuuuuu => unused
 *               11uuuudd => rail depot
 */

/**
 * Tests if a vehicle interacts with the specified track.
 * All track bits interact except parallel #TRACK_BIT_HORZ or #TRACK_BIT_VERT.
 *
 * @param tile The tile.
 * @param track The track.
 * @return Succeeded command (no train found), or a failed command (a train was found).
 */
static CommandCost EnsureNoTrainOnTrack(TileIndex tile, Track track)
{
	TrackBits rail_bits = TrackToTrackBits(track);
	return EnsureNoTrainOnTrackBits(tile, rail_bits);
}

struct CheckTrackCombinationRailTypeChanges {
	RailType convert_to = INVALID_RAILTYPE;
	RailType primary = INVALID_RAILTYPE;
	RailType secondary = INVALID_RAILTYPE;

	/** Apply the conversion already checked and costed by CheckTrackCombination. */
	void Apply(TileIndex tile, DoCommandFlags flags) const
	{
		if (this->convert_to != INVALID_RAILTYPE) {
			CommandCost ret = Command<Commands::ConvertRail>::Do(flags, tile, tile, this->convert_to, false);
			assert(ret.Succeeded());
		}
		if (this->primary != INVALID_RAILTYPE) SetRailType(tile, this->primary);
		if (this->secondary != INVALID_RAILTYPE) SetSecondaryRailType(tile, this->secondary);
	}
};

/**
 * Check that the new track bits may be built.
 * @param tile %Tile to build on.
 * @param current Existing track layout.
 * @param to_build New track bits.
 * @param railtype New rail type.
 * @param disable_dual_rail_type Whether dual rail types are disabled.
 * @param flags    Flags of the operation.
 * @return Succeeded or failed command.
 */
static CommandCost CheckTrackCombination(TileIndex tile, TrackBits current, TrackBits to_build, RailType railtype, bool disable_dual_rail_type,
		DoCommandFlags flags, bool auto_remove_signals, CheckTrackCombinationRailTypeChanges &changes)
{
	TrackBits future = current | to_build;  // The track layout we want to build.

	/* Are we really building something new? */
	if (current == future) {
		/* Nothing new is being built */
		if (IsCompatibleRail(GetTileRailTypeByTrackBit(tile, to_build), railtype)) {
			return CommandCost(STR_ERROR_ALREADY_BUILT);
		} else {
			return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
		}
	}

	/* These combinations are always allowed, unless disable_dual_rail_type is set */
	if ((future == TRACK_BIT_HORZ || future == TRACK_BIT_VERT) && !disable_dual_rail_type) {
		if (flags.Test(DoCommandFlag::Execute)) {
			if (to_build & TRACK_BIT_RT_1) {
				RailType current_rt = GetRailType(tile);
				changes.primary = railtype;
				changes.secondary = current_rt;
			} else {
				changes.secondary = railtype;
			}
		}
		return CommandCost();
	}

	/* Let's see if we may build this */
	if (IsPlainRailTile(tile) && HasSignals(tile) && !auto_remove_signals) {
		/* If we are not allowed to overlap (flag is on for ai companies or we have
		 * signals on the tile), check that */
		if (future != TRACK_BIT_HORZ && future != TRACK_BIT_VERT) {
			return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
		}
	}

	RailType rt = INVALID_RAILTYPE;
	if (current == TRACK_BIT_HORZ || current == TRACK_BIT_VERT) {
		RailType rt1 = GetRailType(tile);
		if (!IsCompatibleRail(rt1, railtype)) return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);

		RailType rt2 = GetSecondaryRailType(tile);
		if (!IsCompatibleRail(rt2, railtype)) return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);

		if (rt1 != rt2) {
			/* Two different railtypes present */
			if ((railtype == rt1 || HasPowerOnRail(rt1, railtype)) && (railtype == rt2 || HasPowerOnRail(rt2, railtype))) {
				rt = railtype;
			} else if ((railtype == rt1 || HasPowerOnRail(railtype, rt1)) && HasPowerOnRail(rt2, rt1)) {
				rt = railtype = rt1;
			} else if ((railtype == rt2 || HasPowerOnRail(railtype, rt2)) && HasPowerOnRail(rt1, rt2)) {
				rt = railtype = rt2;
			} else {
				return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
			}
		} else if (railtype == rt1) {
			/* Nothing to do */
			rt = INVALID_RAILTYPE;
		} else if (HasPowerOnRail(railtype, rt1)) {
			/* Try to keep existing railtype */
			railtype = rt1;
			rt = INVALID_RAILTYPE;
		} else if (HasPowerOnRail(rt1, railtype)) {
			rt = railtype;
		} else {
			return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
		}
	} else {
		rt = GetRailType(tile);

		if (railtype == rt) {
			/* Nothing to do */
			rt = INVALID_RAILTYPE;
		} else if (!IsCompatibleRail(rt, railtype)) {
			return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
		} else if (HasPowerOnRail(railtype, rt)) {
			/* Try to keep existing railtype */
			railtype = rt;
			rt = INVALID_RAILTYPE;
		} else if (HasPowerOnRail(rt, railtype)) {
			rt = railtype;
		} else {
			return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
		}
	}

	CommandCost ret;
	if (rt != INVALID_RAILTYPE) {
		ret = Command<Commands::ConvertRail>::Do(DoCommandFlags{flags}.Reset(DoCommandFlag::Execute), tile, tile, rt, false);
		if (ret.Failed()) return ret;
		changes.convert_to = rt;
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		changes.primary = railtype;
		changes.secondary = railtype;
	}

	return ret;
}


/** Valid TrackBits on a specific (non-steep)-slope without foundation */
static constexpr NonSteepSlopeIndexArray<TrackBits> _valid_tracks_without_foundation = {
	TRACK_BIT_ALL,
	TRACK_BIT_RIGHT,
	TRACK_BIT_UPPER,
	TRACK_BIT_X,

	TRACK_BIT_LEFT,
	TRACK_BIT_NONE,
	TRACK_BIT_Y,
	TRACK_BIT_LOWER,

	TRACK_BIT_LOWER,
	TRACK_BIT_Y,
	TRACK_BIT_NONE,
	TRACK_BIT_LEFT,

	TRACK_BIT_X,
	TRACK_BIT_UPPER,
	TRACK_BIT_RIGHT,
};

/** Valid TrackBits on a specific (non-steep)-slope with leveled foundation */
static constexpr NonSteepSlopeIndexArray<TrackBits> _valid_tracks_on_leveled_foundation = {{{
	TRACK_BIT_NONE,
	TRACK_BIT_LEFT,
	TRACK_BIT_LOWER,
	TRACK_BIT_Y | TRACK_BIT_LOWER | TRACK_BIT_LEFT,

	TRACK_BIT_RIGHT,
	TRACK_BIT_ALL,
	TRACK_BIT_X | TRACK_BIT_LOWER | TRACK_BIT_RIGHT,
	TRACK_BIT_ALL,

	TRACK_BIT_UPPER,
	TRACK_BIT_X | TRACK_BIT_UPPER | TRACK_BIT_LEFT,
	TRACK_BIT_ALL,
	TRACK_BIT_ALL,

	TRACK_BIT_Y | TRACK_BIT_UPPER | TRACK_BIT_RIGHT,
	TRACK_BIT_ALL,
	TRACK_BIT_ALL
}}};

/**
 * Checks if a track combination is valid on a specific slope and returns the needed foundation.
 *
 * @param tileh Tile slope.
 * @param bits  Trackbits.
 * @return Needed foundation or Foundation::Invalid if track/slope combination is not allowed.
 */
Foundation GetRailFoundation(Slope tileh, TrackBits bits)
{
	if (bits == TRACK_BIT_NONE) return Foundation::None;

	if (IsSteepSlope(tileh)) {
		/* Test for inclined foundations */
		if (bits == TRACK_BIT_X) return Foundation::InclinedX;
		if (bits == TRACK_BIT_Y) return Foundation::InclinedY;

		/* Get higher track */
		Corner highest_corner = GetHighestSlopeCorner(tileh);
		TrackBits higher_track = CornerToTrackBits(highest_corner);

		/* Only higher track? */
		if (bits == higher_track) return HalftileFoundation(highest_corner);

		/* Overlap with higher track? */
		if (TracksOverlap(bits | higher_track)) return Foundation::Invalid;

		/* either lower track or both higher and lower track */
		return ((bits & higher_track) != 0 ? Foundation::SteepBoth : Foundation::SteepLower);
	} else {
		if ((~_valid_tracks_without_foundation[tileh] & bits) == 0) return Foundation::None;

		bool valid_on_leveled = ((~_valid_tracks_on_leveled_foundation[tileh] & bits) == 0);

		Corner track_corner;
		switch (bits) {
			case TRACK_BIT_LEFT:  track_corner = Corner::W; break;
			case TRACK_BIT_LOWER: track_corner = Corner::S; break;
			case TRACK_BIT_RIGHT: track_corner = Corner::E; break;
			case TRACK_BIT_UPPER: track_corner = Corner::N; break;

			case TRACK_BIT_HORZ:
				if (tileh == SLOPE_N) return HalftileFoundation(Corner::N);
				if (tileh == SLOPE_S) return HalftileFoundation(Corner::S);
				return (valid_on_leveled ? Foundation::Leveled : Foundation::Invalid);

			case TRACK_BIT_VERT:
				if (tileh == SLOPE_W) return HalftileFoundation(Corner::W);
				if (tileh == SLOPE_E) return HalftileFoundation(Corner::E);
				return (valid_on_leveled ? Foundation::Leveled : Foundation::Invalid);

			case TRACK_BIT_X:
				if (IsSlopeWithOneCornerRaised(tileh)) return Foundation::InclinedX;
				return (valid_on_leveled ? Foundation::Leveled : Foundation::Invalid);

			case TRACK_BIT_Y:
				if (IsSlopeWithOneCornerRaised(tileh)) return Foundation::InclinedY;
				return (valid_on_leveled ? Foundation::Leveled : Foundation::Invalid);

			default:
				return (valid_on_leveled ? Foundation::Leveled : Foundation::Invalid);
		}
		/* Single diagonal track */

		/* Track must be at least valid on leveled foundation */
		if (!valid_on_leveled) return Foundation::Invalid;

		/* If slope has three raised corners, build leveled foundation */
		if (IsSlopeWithThreeCornersRaised(tileh)) return Foundation::Leveled;

		/* If neighboured corners of track_corner are lowered, build halftile foundation */
		if ((tileh & SlopeWithThreeCornersRaised(OppositeCorner(track_corner))) == SlopeWithOneCornerRaised(track_corner)) return HalftileFoundation(track_corner);

		/* else special anti-zig-zag foundation */
		return SpecialRailFoundation(track_corner);
	}
}


/**
 * Tests if a track can be build on a tile.
 *
 * @param tileh Tile slope.
 * @param rail_bits Tracks to build.
 * @param existing Tracks already built.
 * @param tile Tile (used for water test)
 * @return Error message or cost for foundation building.
 */
static CommandCost CheckRailSlope(Slope tileh, TrackBits rail_bits, TrackBits existing, TileIndex tile)
{
	/* don't allow building on the lower side of a coast */
	if (GetFloodingBehaviour(tile) != FloodingBehaviour::None) {
		if (!IsSteepSlope(tileh) && ((~_valid_tracks_on_leveled_foundation[tileh] & (rail_bits | existing)) != 0)) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);
	}

	Foundation f_new = GetRailFoundation(tileh, rail_bits | existing);

	/* check track/slope combination */
	if ((f_new == Foundation::Invalid) ||
			((f_new != Foundation::None) && (!_settings_game.construction.build_on_slopes))) {
		return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
	}

	Foundation f_old = GetRailFoundation(tileh, existing);
	return CommandCost(ExpensesType::Construction, f_new != f_old ? _price[Price::BuildFoundation] : Money{});
}

bool IsValidFlatRailBridgeHeadTrackBits(Slope normalised_slope, DiagDirection bridge_direction, TrackBits tracks)
{
	/* bridge_direction  c1  c2
	 *                0   0   1
	 *                1   0   3
	 *                2   2   3
	 *                3   2   1
	 */
	const Corner c1 = (Corner) (to_underlying(bridge_direction) & 2);
	const Corner c2 = (Corner) (((to_underlying(bridge_direction) + 1) & 2) + 1);
	auto test_corner = [&](Corner c) -> bool {
		if (normalised_slope & SlopeWithOneCornerRaised(c)) return true;
		Slope effective_slope = normalised_slope | SlopeWithOneCornerRaised(OppositeCorner(c));
		assert(effective_slope < _valid_tracks_on_leveled_foundation.size());
		return (_valid_tracks_on_leveled_foundation[effective_slope] & tracks) == tracks;
	};
	return test_corner(c1) && test_corner(c2);
}

/* Validate functions for rail building */
static inline bool ValParamTrackOrientation(Track track)
{
	return IsValidTrack(track);
}

static void ReReserveTrainPath(Train *v)
{
	const bool consider_stopped = (v->vehstatus.Test(VehState::Stopped) && v->cur_speed == 0) || v->current_order.IsAnyLoadingType();
	const Train *moving_front = v->GetMovingFront();
	const bool at_safe_waiting_position = IsSafeWaitingPosition(v, moving_front->tile, moving_front->GetVehicleTrackdir(), true, _settings_game.pf.forbid_90_deg);

	/* Don't extend the train's path if it's stopped or loading, and at a safe position. */
	if (consider_stopped && at_safe_waiting_position) return;

	if (!at_safe_waiting_position || (v->UsingRealisticBraking() && !v->StopFoundAtVehiclePosition())) {
		TryPathReserve(v, true);
	}
}

/**
 * Build a single piece of rail
 * @param flags operation to perform
 * @param tile tile  to build on
 * @param railtype railtype of being built piece (normal, mono, maglev)
 * @param track track-orientation
 * @param build_flags Build flags
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildSingleRail(DoCommandFlags flags, TileIndex tile, RailType railtype, Track track, BuildRailTrackFlags build_flags)
{
	/* A surface underground mouth is an owned-land object. Ordinary rail laying
	 * would clear it and leave a stale portal record behind, exactly as for
	 * road laying, so require the portal to be removed first. */
	if (_unfinished_portals.contains(tile) || _unfinished_road_portals.contains(tile)) return CommandCost(STR_ERROR_OBJECT_IN_THE_WAY);

	CommandCost cost(ExpensesType::Construction);

	_rail_track_endtile = INVALID_TILE;

	if (!ValParamRailType(railtype) || !ValParamTrackOrientation(track)) return CMD_ERROR;

	Slope tileh = GetTileSlope(tile);
	TrackBits trackbit = TrackToTrackBits(track);

	switch (GetTileType(tile)) {
		case TileType::Railway: {
			CommandCost ret = CheckTileOwnership(tile);
			if (ret.Failed()) return ret;

			if (!IsPlainRail(tile)) return Command<Commands::LandscapeClear>::Do(flags, tile); // just get appropriate error message

			CheckTrackCombinationRailTypeChanges changes;
			ret = CheckTrackCombination(tile, GetTrackBits(tile), trackbit, railtype, HasFlag(build_flags, BuildRailTrackFlags::NoDualRailType), flags, HasFlag(build_flags, BuildRailTrackFlags::AutoRemoveSignals), changes);
			if (ret.Succeeded()) {
				cost.AddCost(ret.GetCost());
				ret = EnsureNoTrainOnTrack(tile, track);
			}
			if (ret.Failed()) {
				if (ret.GetErrorMessage() == STR_ERROR_ALREADY_BUILT) _rail_track_endtile = tile;
				return ret;
			}

			ret = CheckRailSlope(tileh, trackbit, GetTrackBits(tile), tile);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());

			if (HasSignals(tile) && TracksOverlap(GetTrackBits(tile) | TrackToTrackBits(track))) {
				/* If adding the new track causes any overlap, all signals must be removed first */
				if (!HasFlag(build_flags, BuildRailTrackFlags::AutoRemoveSignals)) return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);

				for (Track track_it = TRACK_BEGIN; track_it < TRACK_END; track_it++) {
					if (HasTrack(tile, track_it) && HasSignalOnTrack(tile, track_it)) {
						CommandCost ret_remove_signals = Command<Commands::RemoveSignal>::Do(flags, tile, track_it, RemoveSignalFlags::None);
						if (ret_remove_signals.Failed()) return ret_remove_signals;
						cost.AddCost(ret_remove_signals.GetCost());
					}
				}
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				changes.Apply(tile, flags);

				SetRailGroundType(tile, RailGroundType::Barren);
				TrackBits bits = GetTrackBits(tile);
				TrackBits newbits = bits | trackbit;
				SetTrackBits(tile, newbits);
				if (newbits == TRACK_BIT_HORZ || newbits == TRACK_BIT_VERT) {
					Company::Get(GetTileOwner(tile))->infrastructure.rail[GetPlainRailParallelTrackRailTypeByTrackBit(tile, trackbit)]++;
				} else {
					/* Subtract old infrastructure count. */
					uint pieces = CountBits(bits);
					if (TracksOverlap(bits)) pieces *= pieces;
					Company::Get(GetTileOwner(tile))->infrastructure.rail[GetRailType(tile)] -= pieces;
					/* Add new infrastructure count. */
					pieces = CountBits(newbits);
					if (TracksOverlap(newbits)) pieces *= pieces;
					Company::Get(GetTileOwner(tile))->infrastructure.rail[GetRailType(tile)] += pieces;
				}
				DirtyCompanyInfrastructureWindows(GetTileOwner(tile));
			}
			break;
		}

		case TileType::TunnelBridge: {
			CommandCost ret = CheckTileOwnership(tile);
			if (ret.Failed()) return ret;

			if (HasFlag(build_flags, BuildRailTrackFlags::NoCustomBridgeHeads) || !IsFlatRailBridgeHeadTile(tile)) {
				return Command<Commands::LandscapeClear>::Do(flags, tile); // just get appropriate error message
			}

			const DiagDirection entrance_dir = GetTunnelBridgeDirection(tile);
			const TrackBits axial_track = DiagDirToDiagTrackBits(entrance_dir);
			const TrackBits existing = GetCustomBridgeHeadTrackBits(tile);
			const TrackBits future = existing | trackbit;

			const bool secondary_piece = ((future == TRACK_BIT_HORZ || future == TRACK_BIT_VERT) && (future != existing));

			if (!secondary_piece && !HasFlag(build_flags, BuildRailTrackFlags::NoDualRailType)) {
				if (!IsCompatibleRail(GetRailType(tile), railtype)) return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
				if (GetRailType(tile) != railtype && !HasPowerOnRail(railtype, GetRailType(tile))) return CommandCost(STR_ERROR_CAN_T_CONVERT_RAIL);
				if (GetSecondaryTunnelBridgeTrackBits(tile) != TRACK_BIT_NONE) {
					if (!IsCompatibleRail(GetSecondaryRailType(tile), railtype)) return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
					if (GetRailType(tile) != railtype && !HasPowerOnRail(railtype, GetSecondaryRailType(tile))) return CommandCost(STR_ERROR_CAN_T_CONVERT_RAIL);
				}
			}

			if (existing == future) return CommandCost(STR_ERROR_ALREADY_BUILT);

			if (IsTunnelBridgeWithSignalSimulation(tile)) {
				if (future != TRACK_BIT_HORZ && future != TRACK_BIT_VERT) {
					return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
				}
			}

			if ((trackbit & ~axial_track) && !_settings_game.construction.build_on_slopes) {
				return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
			}

			/* Steep slopes behave the same as slopes with one corner raised. */
			const Slope normalised_tileh = IsSteepSlope(tileh) ? SlopeWithOneCornerRaised(GetHighestSlopeCorner(tileh)) : tileh;

			if (!IsValidFlatRailBridgeHeadTrackBits(normalised_tileh, GetTunnelBridgeDirection(tile), future)) {
				return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
			}

			const TileIndex other_end = GetOtherTunnelBridgeEnd(tile);
			if (!secondary_piece) {
				ret = TunnelBridgeIsFree(tile, other_end);
				if (ret.Failed()) return ret;
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				SubtractRailTunnelBridgeInfrastructure(tile, other_end);
				SetCustomBridgeHeadTrackBits(tile, future);
				SetTunnelBridgeGroundBits(tile, IsRailCustomBridgeHead(tile) ? 2 : 0);
				if (secondary_piece) {
					SetSecondaryRailType(tile, railtype);
				}
				AddRailTunnelBridgeInfrastructure(tile, other_end);
				DirtyCompanyInfrastructureWindows(_current_company);
			}

			break;
		}

		case TileType::Road: {
			/* Level crossings may only be built on these slopes */
			if (!HasBit(VALID_LEVEL_CROSSING_SLOPES, tileh)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);

			if (!_settings_game.construction.crossing_with_competitor && _current_company != OWNER_DEITY) {
				CommandCost ret = CheckTileOwnership(tile);
				if (ret.Failed()) return ret;
			}

			CommandCost ret = EnsureNoVehicleOnGround(tile);
			if (ret.Failed()) return ret;

			if (IsNormalRoad(tile)) {
				if (HasRoadWorks(tile)) return CommandCost(STR_ERROR_ROAD_WORKS_IN_PROGRESS);

				if (GetDisallowedRoadDirections(tile).Any()) return CommandCost(STR_ERROR_CROSSING_ON_ONEWAY_ROAD);

				if (RailNoLevelCrossings(railtype)) return CommandCost(STR_ERROR_CROSSING_DISALLOWED_RAIL);

				RoadType roadtype_road = GetRoadTypeRoad(tile);
				RoadType roadtype_tram = GetRoadTypeTram(tile);

				if (roadtype_road != INVALID_ROADTYPE && RoadNoLevelCrossing(roadtype_road)) return CommandCost(STR_ERROR_CROSSING_DISALLOWED_ROAD);
				if (roadtype_tram != INVALID_ROADTYPE && RoadNoLevelCrossing(roadtype_tram)) return CommandCost(STR_ERROR_CROSSING_DISALLOWED_ROAD);

				RoadBits road = GetRoadBits(tile, RoadTramType::Road);
				RoadBits tram = GetRoadBits(tile, RoadTramType::Tram);
				if ((track == TRACK_X && !(road | tram).Any(ROAD_X)) ||
						(track == TRACK_Y && !(road | tram).Any(ROAD_Y))) {
					Owner road_owner = GetRoadOwner(tile, RoadTramType::Road);
					Owner tram_owner = GetRoadOwner(tile, RoadTramType::Tram);
					/* Disallow breaking end-of-line of someone else
					 * so trams can still reverse on this tile. */
					if (Company::IsValidID(tram_owner) && HasExactlyOneBit(tram)) {
						ret = CheckOwnership(tram_owner);
						if (ret.Failed()) return ret;
					}

					uint num_new_road_pieces = road.Any() ? 2 - CountBits(road) : 0;
					if (num_new_road_pieces > 0) {
						cost.AddCost(num_new_road_pieces * RoadBuildCost(roadtype_road));
					}

					uint num_new_tram_pieces = tram.Any() ? 2 - CountBits(tram) : 0;
					if (num_new_tram_pieces > 0) {
						cost.AddCost(num_new_tram_pieces * RoadBuildCost(roadtype_tram));
					}

					if (flags.Test(DoCommandFlag::Execute)) {
						MakeRoadCrossing(tile, road_owner, tram_owner, _current_company, (track == TRACK_X ? Axis::Y : Axis::X), railtype, roadtype_road, roadtype_tram, GetTownIndex(tile));
						UpdateLevelCrossing(tile, false);
						MarkDirtyAdjacentLevelCrossingTilesOnAdd(tile, GetCrossingRoadAxis(tile));
						Company::Get(_current_company)->infrastructure.rail[railtype] += LEVELCROSSING_TRACKBIT_FACTOR;
						DirtyCompanyInfrastructureWindows(_current_company);
						if (num_new_road_pieces > 0 && Company::IsValidID(road_owner)) {
							assert(roadtype_road != INVALID_ROADTYPE);
							Company::Get(road_owner)->infrastructure.road[roadtype_road] += num_new_road_pieces;
							DirtyCompanyInfrastructureWindows(road_owner);
						}
						if (num_new_tram_pieces > 0 && Company::IsValidID(tram_owner)) {
							assert(roadtype_tram != INVALID_ROADTYPE);
							Company::Get(tram_owner)->infrastructure.road[roadtype_tram] += num_new_tram_pieces;
							DirtyCompanyInfrastructureWindows(tram_owner);
						}
						UpdateRoadCachedOneWayStatesAroundTile(tile);
					}
					break;
				}
			}

			if (IsLevelCrossing(tile) && GetCrossingRailBits(tile) == trackbit) {
				_rail_track_endtile = tile;
				return CommandCost(STR_ERROR_ALREADY_BUILT);
			}
			[[fallthrough]];
		}

		case TileType::Station:
			if (IsDiagonalRailStationTile(tile)) {
				CommandCost ret = CheckTileOwnership(tile);
				if (ret.Failed()) return ret;
				const TrackBits current = GetRailStationTrackBits(tile);
				const TrackBits future = current | trackbit;
				if (future != current && future != TRACK_BIT_HORZ && future != TRACK_BIT_VERT) return CommandCost(STR_ERROR_IMPOSSIBLE_TRACK_COMBINATION);
				if (future != current) {
					if (!CanChangeDiagonalStationTracks(tileh, current, future)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
					ret = CheckRailSlope(tileh, trackbit, current, tile);
					if (ret.Failed()) return ret;
					cost.AddCost(ret.GetCost());
				}

				CheckTrackCombinationRailTypeChanges changes;
				ret = CheckTrackCombination(tile, current, trackbit, railtype, HasFlag(build_flags, BuildRailTrackFlags::NoDualRailType), flags, false, changes);
				if (ret.Failed()) {
					if (ret.GetErrorMessage() == STR_ERROR_ALREADY_BUILT) _rail_track_endtile = tile;
					return ret;
				}
				cost.AddCost(ret.GetCost());
				ret = EnsureNoTrainOnTrack(tile, track);
				if (ret.Failed()) return ret;
				if (flags.Test(DoCommandFlag::Execute)) {
					changes.Apply(tile, flags);
					SetDiagonalRailStationTracks(tile, future, GetRailStationPlatformBits(tile));
					++Company::Get(_current_company)->infrastructure.rail[GetTileRailTypeByTrack(tile, track)];
					DirtyCompanyInfrastructureWindows(_current_company);
				}
				break;
			}
			[[fallthrough]];
		default: {
			/* Will there be flat water on the lower halftile? */
			bool water_ground = (IsTileType(tile, TileType::Water) || (IsTileType(tile, TileType::Object) && WouldObjectLeaveWaterBehind(tile))) && IsSlopeWithOneCornerRaised(tileh);

			CommandCost ret = CheckRailSlope(tileh, trackbit, TRACK_BIT_NONE, tile);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());

			DoCommandFlags clear_flags{flags | DoCommandFlag::AllowRemoveWater};
			if (water_ground) clear_flags.Set(DoCommandFlag::ForceClearTile);
			ret = Command<Commands::LandscapeClear>::Do(clear_flags, tile);
			if (ret.Failed()) return ret;
			cost.AddCost(ret.GetCost());

			if (water_ground) {
				cost.AddCost(-_price[Price::ClearWater]);
				cost.AddCost(_price[Price::ClearRough]);
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				MakeRailNormal(tile, _current_company, trackbit, railtype);
				if (water_ground) {
					SetRailGroundType(tile, RailGroundType::HalfTileWater);
					if (IsPossibleDockingTile(tile)) CheckForDockingTile(tile);
				}
				Company::Get(_current_company)->infrastructure.rail[railtype]++;
				DirtyCompanyInfrastructureWindows(_current_company);
			}
			break;
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		MarkTileDirtyByTile(tile);
		AddTrackToSignalBuffer(tile, track, _current_company);
		YapfNotifyTrackLayoutChange(tile, track);
	}

	cost.AddCost(RailBuildCost(railtype));
	_rail_track_endtile = tile;
	return cost;
}

/**
 * Remove a single piece of track
 * @param flags operation to perform
 * @param tile tile to remove track from
 * @param track rail orientation
 * @return the cost of this operation or an error
 */
CommandCost CmdRemoveSingleRail(DoCommandFlags flags, TileIndex tile, Track track)
{
	CommandCost cost(ExpensesType::Construction);
	bool crossing = false;

	_rail_track_endtile = INVALID_TILE;

	if (!ValParamTrackOrientation(track)) return CMD_ERROR;
	TrackBits trackbit = TrackToTrackBits(track);

	/* Need to read tile owner now because it may change when the rail is removed
	 * Also, in case of floods, _current_company != owner
	 * There may be invalid tiletype even in exec run (when removing long track),
	 * so do not call GetTileOwner(tile) in any case here */
	Owner owner = INVALID_OWNER;

	Train *v = nullptr;

	switch (GetTileType(tile)) {
		case TileType::Station: {
			if (!IsDiagonalRailStationTile(tile) || !HasBit(GetRailStationTrackBits(tile), track)) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
			if (HasBit(GetRailStationPlatformBits(tile), track)) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
			const TrackBits remaining = GetRailStationTrackBits(tile) & ~trackbit;
			const Slope slope = GetTileSlope(tile);
			if (!CanChangeDiagonalStationTracks(slope, GetRailStationTrackBits(tile), remaining)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
			if (_current_company != OWNER_WATER) {
				CommandCost ret = CheckTileOwnership(tile);
				if (ret.Failed()) return ret;
			}
			CommandCost ret = EnsureNoTrainOnTrack(tile, track);
			if (ret.Failed()) return ret;
			if (HasReservedTracks(tile, trackbit)) {
				v = GetTrainForReservation(tile, track);
				ret = CheckTrainReservationPreventsTrackModification(v);
				if (ret.Failed()) return ret;
			}
			if (HasSignalOnTrack(tile, track)) {
				ret = Command<Commands::RemoveSignal>::Do(DoCommandFlags{flags}.Reset(DoCommandFlag::Execute), tile, track, RemoveSignalFlags::None);
				if (ret.Failed()) return ret;
				cost.AddCost(ret.GetCost());
			}
			const RailType type = GetTileRailTypeByTrack(tile, track);
			cost.AddCost(RailClearCost(type));
			if (flags.Test(DoCommandFlag::Execute)) {
				if (v != nullptr) FreeTrainTrackReservation(v);
				owner = GetTileOwner(tile);
				if (HasSignalOnTrack(tile, track)) {
					const auto result = Command<Commands::RemoveSignal>::Do(flags, tile, track, RemoveSignalFlags::None);
					assert(result.Succeeded());
				}
				const RailType kept_type = GetTileRailTypeByTrackBit(tile, remaining);
				SetRailStationReservation(tile, track, false);
				SetDiagonalRailStationTracks(tile, remaining, GetRailStationPlatformBits(tile));
				SetRailType(tile, kept_type);
				SetSecondaryRailType(tile, kept_type);
				--Company::Get(owner)->infrastructure.rail[type];
				DirtyCompanyInfrastructureWindows(owner);
			}
			break;
		}
		case TileType::Road: {
			if (!IsLevelCrossing(tile) || GetCrossingRailBits(tile) != trackbit) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);

			if (_current_company != OWNER_WATER) {
				CommandCost ret = CheckTileOwnership(tile);
				if (ret.Failed()) return ret;
			}

			if (!flags.Test(DoCommandFlag::Bankrupt)) {
				CommandCost ret = EnsureNoVehicleOnGround(tile);
				if (ret.Failed()) return ret;
			}

			cost.AddCost(RailClearCost(GetRailType(tile)));

			if (HasReservedTracks(tile, trackbit)) {
				v = GetTrainForReservation(tile, track);
				if (v != nullptr) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
					if (ret.Failed()) return ret;
				}
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				UpdateAdjacentLevelCrossingTilesOnRemove(tile, GetCrossingRoadAxis(tile));
				if (v != nullptr) FreeTrainTrackReservation(v);

				owner = GetTileOwner(tile);
				Company::Get(owner)->infrastructure.rail[GetRailType(tile)] -= LEVELCROSSING_TRACKBIT_FACTOR;
				DirtyCompanyInfrastructureWindows(owner);
				MakeRoadNormal(tile, GetCrossingRoadBits(tile), GetRoadTypeRoad(tile), GetRoadTypeTram(tile), GetTownIndex(tile), GetRoadOwner(tile, RoadTramType::Road), GetRoadOwner(tile, RoadTramType::Tram));
				DeleteNewGRFInspectWindow(GrfSpecFeature::RailTypes, tile.base());
				UpdateRoadCachedOneWayStatesAroundTile(tile);
			}
			break;
		}

		case TileType::Railway: {
			TrackBits present;
			/* There are no rails present at depots. */
			if (!IsPlainRail(tile)) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);

			if (_current_company != OWNER_WATER) {
				CommandCost ret = CheckTileOwnership(tile);
				if (ret.Failed()) return ret;
			}

			CommandCost ret = EnsureNoTrainOnTrack(tile, track);
			if (ret.Failed()) return ret;

			present = GetTrackBits(tile);
			if ((present & trackbit) == 0) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
			if (present == (TRACK_BIT_X | TRACK_BIT_Y)) crossing = true;

			cost.AddCost(RailClearCost(GetTileRailTypeByTrackBit(tile, trackbit)));

			if (HasReservedTracks(tile, trackbit)) {
				v = GetTrainForReservation(tile, track);
				if (v != nullptr) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
					if (ret.Failed()) return ret;
				}
			}

			/* Charge extra to remove signals on the track, if they are there */
			if (HasSignalOnTrack(tile, track)) {
				CommandCost ret_remove_signals = Command<Commands::RemoveSignal>::Do(flags, tile, track, RemoveSignalFlags::None);
				if (ret_remove_signals.Failed()) return ret_remove_signals;
				cost.AddCost(ret_remove_signals.GetCost());
			}

			if (flags.Test(DoCommandFlag::Execute)) {
				if (v != nullptr) FreeTrainTrackReservation(v);

				owner = GetTileOwner(tile);

				if (present == TRACK_BIT_HORZ || present == TRACK_BIT_VERT) {
					Company::Get(owner)->infrastructure.rail[GetTileRailTypeByTrackBit(tile, trackbit)]--;
					present ^= trackbit;
					SetRailType(tile, GetTileRailTypeByTrackBit(tile, present));
				} else {
					/* Subtract old infrastructure count. */
					uint pieces = CountBits(present);
					if (TracksOverlap(present)) pieces *= pieces;
					Company::Get(owner)->infrastructure.rail[GetRailType(tile)] -= pieces;
					/* Add new infrastructure count. */
					present ^= trackbit;
					pieces = CountBits(present);
					if (TracksOverlap(present)) pieces *= pieces;
					Company::Get(owner)->infrastructure.rail[GetRailType(tile)] += pieces;
				}
				DirtyCompanyInfrastructureWindows(owner);

				if (present == 0) {
					Slope tileh = GetTileSlope(tile);
					/* If there is flat water on the lower halftile, convert the tile to shore so the water remains */
					if (GetRailGroundType(tile) == RailGroundType::HalfTileWater && IsSlopeWithOneCornerRaised(tileh)) {
						bool docking = IsDockingTile(tile);
						MakeShore(tile);
						SetDockingTile(tile, docking);
					} else {
						DoClearSquare(tile);
					}
					DeleteNewGRFInspectWindow(GrfSpecFeature::RailTypes, tile.base());
				} else {
					SetTrackBits(tile, present);
					SetTrackReservation(tile, GetRailReservationTrackBits(tile) & present);

					if (present == TRACK_BIT_HORZ || present == TRACK_BIT_VERT) {
						SetSecondaryRailType(tile, GetRailType(tile));
					}
				}
			}
			break;
		}

		case TileType::TunnelBridge: {
			CommandCost ret = CheckTileOwnership(tile);
			if (ret.Failed()) return ret;

			if (!IsFlatRailBridgeHeadTile(tile) || GetCustomBridgeHeadTrackBits(tile) == DiagDirToDiagTrackBits(GetTunnelBridgeDirection(tile))) {
				return Command<Commands::LandscapeClear>::Do(flags, tile); // just get appropriate error message
			}

			const TrackBits present = GetCustomBridgeHeadTrackBits(tile);
			if ((present & trackbit) == 0) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
			if (present == (TRACK_BIT_X | TRACK_BIT_Y)) crossing = true;

			const TrackBits future = present ^ trackbit;

			if ((GetAcrossBridgePossibleTrackBits(tile) & future) == 0) return Command<Commands::LandscapeClear>::Do(flags, tile); // just get appropriate error message

			const TileIndex other_end = GetOtherTunnelBridgeEnd(tile);
			if (present == TRACK_BIT_HORZ || present == TRACK_BIT_VERT) {
				ret = EnsureNoTrainOnTrack(tile, track);
			} else {
				ret = TunnelBridgeIsFree(tile, other_end);
			}
			if (ret.Failed()) return ret;

			if (HasReservedTracks(tile, trackbit)) {
				v = GetTrainForReservation(tile, track);
				if (v != nullptr) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
					if (ret.Failed()) return ret;
				}
			}

			cost.AddCost(RailClearCost(GetTileRailTypeByTrackBit(tile, trackbit)));

			if (flags.Test(DoCommandFlag::Execute)) {
				SubtractRailTunnelBridgeInfrastructure(tile, other_end);
				owner = GetTileOwner(tile);

				if (v != nullptr) FreeTrainTrackReservation(v);

				if (future == TRACK_BIT_HORZ || future == TRACK_BIT_VERT) {
					// Changing to two separate tracks with separate rail types
					SetSecondaryRailType(tile, GetRailType(tile));
				}

				SetCustomBridgeHeadTrackBits(tile, future);
				SetTunnelBridgeGroundBits(tile, IsRailCustomBridgeHead(tile) ? 2 : 0);
				AddRailTunnelBridgeInfrastructure(tile, other_end);
				DirtyCompanyInfrastructureWindows(_current_company);
			}

			break;
		}

		default: return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* if we got that far, 'owner' variable is set correctly */
		assert(Company::IsValidID(owner));

		MarkTileDirtyByTile(tile);
		if (crossing) {
			/* crossing is set when only TRACK_BIT_X and TRACK_BIT_Y are set. As we
			 * are removing one of these pieces, we'll need to update signals for
			 * both directions explicitly, as after the track is removed it won't
			 * 'connect' with the other piece. */
			AddTrackToSignalBuffer(tile, TRACK_X, owner);
			AddTrackToSignalBuffer(tile, TRACK_Y, owner);
			YapfNotifyTrackLayoutChange(tile, TRACK_X);
			YapfNotifyTrackLayoutChange(tile, TRACK_Y);
		} else {
			AddTrackToSignalBuffer(tile, track, owner);
			YapfNotifyTrackLayoutChange(tile, track);
		}

		if (v != nullptr) ReReserveTrainPath(v);
	}

	_rail_track_endtile = tile;
	return cost;
}


/**
 * Called from water_cmd if a non-flat rail-tile gets flooded and should be converted to shore.
 * The function floods the lower halftile, if the tile has a halftile foundation.
 *
 * @param t The tile to flood.
 * @return true if something was flooded.
 */
bool FloodHalftile(TileIndex t)
{
	assert_tile(IsPlainRailTile(t), t);

	bool flooded = false;
	if (GetRailGroundType(t) == RailGroundType::HalfTileWater) return flooded;

	Slope tileh = GetTileSlope(t);
	TrackBits rail_bits = GetTrackBits(t);

	if (IsSlopeWithOneCornerRaised(tileh)) {
		TrackBits lower_track = CornerToTrackBits(OppositeCorner(GetHighestSlopeCorner(tileh)));

		TrackBits to_remove = lower_track & rail_bits;
		if (to_remove != 0) {
			AutoRestoreBackup cur_company(_current_company, OWNER_WATER);
			flooded = Command<Commands::RemoveRail>::Do(DoCommandFlag::Execute, t, FindFirstTrack(to_remove)).Succeeded();
			if (!flooded) return flooded; // not yet floodable

			rail_bits = rail_bits & ~to_remove;
			if (rail_bits == 0) {
				MakeShore(t);
				MarkTileDirtyByTile(t);
				return flooded;
			}
		}

		if (IsNonContinuousFoundation(GetRailFoundation(tileh, rail_bits))) {
			flooded = true;
			SetRailGroundType(t, RailGroundType::HalfTileWater);
			MarkTileDirtyByTile(t);
		}
	} else {
		/* Make shore on steep slopes and 'three-corners-raised'-slopes. */
		if (ApplyFoundationToSlope(GetRailFoundation(tileh, rail_bits), tileh) == 0) {
			if (IsSteepSlope(tileh) || IsSlopeWithThreeCornersRaised(tileh)) {
				flooded = true;
				SetRailGroundType(t, RailGroundType::HalfTileWater);
				MarkTileDirtyByTile(t, VMDF_NOT_MAP_MODE);
			}
		}
	}
	return flooded;
}

/** Tile deltas for each trackdir. */
static const TrackdirIndexArray<TileIndexDiffC> _trackdelta{{{
	{ -1,  0 }, {  0,  1 }, { -1,  0 }, {  0,  1 }, {  1,  0 }, {  0,  1 },
	{  0,  0 },
	{  0,  0 },
	{  1,  0 }, {  0, -1 }, {  0, -1 }, {  1,  0 }, {  0, -1 }, { -1,  0 },
	{  0,  0 },
	{  0,  0 }
}}};

/**
 * Get the other Trackdir for a non-diagonal Trackdir.
 * i.e. upper -> lower, left -> right, etc.
 * @param trackdir the trackdir.
 * @return The other trackdir.
 */
static Trackdir GetOtherTrackdir(Trackdir trackdir)
{
	return static_cast<Trackdir>(to_underlying(trackdir) ^ 1);
}

CommandCost ValidateAutoDrag(Trackdir *trackdir, TileIndex start, TileIndex end)
{
	int x = TileX(start);
	int y = TileY(start);
	int ex = TileX(end);
	int ey = TileY(end);

	if (!ValParamTrackOrientation(TrackdirToTrack(*trackdir))) return CMD_ERROR;

	/* calculate delta x,y from start to end tile */
	int dx = ex - x;
	int dy = ey - y;

	/* calculate delta x,y for the first direction */
	int trdx = _trackdelta[*trackdir].x;
	int trdy = _trackdelta[*trackdir].y;

	if (!IsDiagonalTrackdir(*trackdir)) {
		trdx += _trackdelta[GetOtherTrackdir(*trackdir)].x;
		trdy += _trackdelta[GetOtherTrackdir(*trackdir)].y;
	}

	/* validate the direction */
	while ((trdx <= 0 && dx > 0) ||
			(trdx >= 0 && dx < 0) ||
			(trdy <= 0 && dy > 0) ||
			(trdy >= 0 && dy < 0)) {
		if (!HasBit(*trackdir, 3)) { // first direction is invalid, try the other
			SetBit(*trackdir, 3); // reverse the direction
			trdx = -trdx;
			trdy = -trdy;
		} else { // other direction is invalid too, invalid drag
			return CMD_ERROR;
		}
	}

	/* (for diagonal tracks, this is already made sure of by above test), but:
	 * for non-diagonal tracks, check if the start and end tile are on 1 line */
	if (!IsDiagonalTrackdir(*trackdir)) {
		trdx = _trackdelta[*trackdir].x;
		trdy = _trackdelta[*trackdir].y;
		if (abs(dx) != abs(dy) && abs(dx) + abs(trdy) != abs(dy) + abs(trdx)) return CMD_ERROR;
	}

	return CommandCost();
}

/**
 * Build or remove a stretch of railroad tracks.
 * @param flags operation to perform
 * @param tile start tile of drag
 * @param end_tile end tile of drag
 * @param railtype railroad type normal/maglev (0 = normal, 1 = mono, 2 = maglev), only used for building
 * @param track track-orientation
 * @param remove remove tracks?
 * @param auto_remove_signals false = error on signal in the way, true = auto remove signals when in the way, only used for building
 * @param fail_on_obstacle false = build starting from and up to an obstacle, true = fail if an obstacle is found (used for AIs)
 * @return the cost of this operation or an error
 */
static CommandCost CmdRailTrackHelper(DoCommandFlags flags, TileIndex tile, TileIndex end_tile, RailType railtype, Track track, bool remove, BuildRailTrackFlags build_flags, bool fail_on_obstacle)
{
	CommandCost total_cost(ExpensesType::Construction);

	_rail_track_endtile = INVALID_TILE;

	if ((!remove && !ValParamRailType(railtype)) || !ValParamTrackOrientation(track)) return CMD_ERROR;
	if (end_tile >= Map::Size()) return CMD_ERROR;
	Trackdir trackdir = TrackToTrackdir(track);

	CommandCost ret = ValidateAutoDrag(&trackdir, tile, end_tile);
	if (ret.Failed()) return ret;

	bool had_success = false;
	CommandCost last_error = CMD_ERROR;
	for (;;) {
		TileIndex last_endtile = _rail_track_endtile;
		CommandCost ret;
		if (remove) {
			ret = Command<Commands::RemoveRail>::Do(flags, tile, TrackdirToTrack(trackdir));
		} else {
			ret = Command<Commands::BuildRail>::Do(flags, tile, railtype, TrackdirToTrack(trackdir), build_flags);
		}

		if (ret.Failed()) {
			last_error = std::move(ret);
			if (_rail_track_endtile == INVALID_TILE) _rail_track_endtile = last_endtile;
			if (last_error.GetErrorMessage() != STR_ERROR_ALREADY_BUILT && !remove) {
				if (fail_on_obstacle) return last_error;
				if (had_success) break; // Keep going if we haven't constructed any rail yet, skipping the start of the drag
			}

			/* Ownership errors are more important. */
			if (last_error.GetErrorMessage() == STR_ERROR_OWNED_BY && remove) break;
		} else {
			had_success = true;
			total_cost.AddCost(ret.GetCost());
		}

		if (tile == end_tile) break;

		tile += ToTileIndexDiff(_trackdelta[trackdir]);

		/* toggle railbit for the non-diagonal tracks */
		if (!IsDiagonalTrackdir(trackdir)) trackdir = GetOtherTrackdir(trackdir);
	}

	if (had_success) return total_cost;
	return last_error;
}

/**
 * Build rail on a stretch of track.
 * Stub for the unified rail builder/remover
 * @param flags operation to perform
 * @param end_tile end tile of drag
 * @param start_tile start tile of drag
 * @param railtype railroad type normal/maglev (0 = normal, 1 = mono, 2 = maglev), only used for building
 * @param track track-orientation
 * @param build_flags build flags.
 * @param fail_on_obstacle false = error on signal in the way, true = auto remove signals when in the way
 * @return The cost of this operation or an error.
 * @see CmdRailTrackHelper
 */
/** Classify exactly the pieces placed by the normal drag tools, including alternating diagonals. */
int ClassifyUndergroundRailDrag(TileIndex start, TileIndex end, Track track, int level)
{
	Trackdir td = TrackToTrackdir(track);
	if (start != end && ValidateAutoDrag(&td, start, end).Failed()) return -1;
	const bool exposed = GetTileMaxZ(start) <= level;
	for (TileIndex tile = start; ; ) {
		if (!IsValidTile(tile) || (GetTileMaxZ(tile) <= level) != exposed) return -1;
		if (tile == end) return exposed ? 1 : 0;
		tile += ToTileIndexDiff(_trackdelta[td]);
		if (!IsDiagonalTrackdir(td)) td = GetOtherTrackdir(td);
	}
}

/** Drag from the start tile towards the high (raise) or low (lower) end. */
CommandCost CmdUndergroundGrade(DoCommandFlags flags, TileIndex tile, TileIndex towards, int16_t level, int8_t step)
{
	if (!Company::IsValidID(_current_company) || !IsValidTile(tile) || !IsValidTile(towards) || step < -1 || step > 1) return CMD_ERROR;
	auto it = FindBuriedTile(level, tile);
	const bool flatten = step == 0;
	if (flatten && (it == _buried_tracks.end() || it->second.uphill == DiagDirection::Invalid)) return CMD_ERROR;
	const int low = flatten ? it->second.level : std::min<int>(level, level + step);
	if (low < -16 || low + 1 > _settings_game.construction.map_height_limit || GetTileZ(tile) <= low + 1 ||
			IsTunnelInWay(tile, low, ITIWF_IGNORE_BURIED_TRACK) || IsTunnelInWay(tile, low + 1, ITIWF_IGNORE_BURIED_TRACK)) return CommandCost(STR_UNDERGROUND_GRADE_ERROR);
	DiagDirection dir = DiagDirection::Invalid;
	if (!flatten) {
		if (DistanceManhattan(tile, towards) != 1) return CommandCost(STR_UNDERGROUND_GRADE_ERROR);
		dir = DiagdirBetweenTiles(tile, towards);
		if (step < 0) dir = ReverseDiagDir(dir);
	}
	for (int z : {low, low + 1}) {
		auto adjacent = FindBuriedTile(z, tile);
		if (adjacent != _buried_tracks.end() && adjacent != it) return CMD_ERROR;
	}
	BuriedTrack track{tile, static_cast<int16_t>(low), 0, 0, static_cast<uint8_t>(_current_company.base()), dir};
	if (it != _buried_tracks.end()) {
		if (it->second.HasFacility() || it->second.signals != 0) return CMD_ERROR;
		if (it->second.owner != _current_company.base() || (!flatten && it->second.uphill != DiagDirection::Invalid)) return CMD_ERROR;
		track.label = it->second.label;
		track.bits = it->second.bits;
		if (!flatten && track.bits != TrackToTrackBits(DiagDirToDiagTrack(dir))) return CMD_ERROR;
	}
	const int target_level = flatten ? level : low;
	const bool creates_new_tile = FindBuriedTile(target_level, tile) == _buried_tracks.end();
	if (flags.Test(DoCommandFlag::Execute)) {
		if (it != _buried_tracks.end()) _buried_tracks.erase(it);
		if (flatten) track.level = level;
		if (!flatten || track.bits != 0) _buried_tracks.emplace(std::make_pair(track.level, tile), track);
		NotifyBuriedTrackLayoutChange();
		MarkAllViewportMapLandscapesDirty();
		MarkWholeScreenDirty();
	}
	CommandCost cost(ExpensesType::Construction, _price[Price::Terraform]);
	if (creates_new_tile) cost.AddCost(UndergroundTileExcavationCost(tile, low + 1));
	return cost;
}

static CommandCost CmdBuriedSignalTrack(DoCommandFlags flags, TileIndex start, TileIndex end, int16_t level, Track track,
		SignalType type, SignalVariant variant, uint8_t spacing, bool remove, uint8_t style, bool convert, SignalDragFlags drag_flags, RemoveSignalFlags remove_flags);

static bool IsTrainPartOnBuriedSignalStep(const Train *train, const UndergroundRouteStep &step)
{
	for (const Train *part = train->First(); part != nullptr; part = part->Next()) {
		const auto pos = GetTrainBuriedPosition(part);
		if (pos.has_value() && pos->tile == step.tile && pos->ConflictsWith(step)) return true;
	}
	return false;
}

struct BuriedSignalReservations {
	std::vector<Train *> affected_trains;

	CommandCost Check(const UndergroundRouteStep &step)
	{
		if (_underground_reservations.IsFree(std::span(&step, 1))) return CommandCost();
		for (const auto &[owner, claim] : _underground_reservations.Claims()) {
			const auto end = claim.route.begin() + claim.end;
			for (auto it = claim.route.begin() + claim.first; it != end; ++it) {
				if (!it->ConflictsWith(step)) continue;
				Train *train = Train::GetIfValid(owner);
				if (train == nullptr || IsTrainPartOnBuriedSignalStep(train, step)) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
				CommandCost ret = CheckTrainReservationPreventsTrackModification(train);
				if (ret.Failed()) return ret;
				if (std::ranges::find(this->affected_trains, train) == this->affected_trains.end()) this->affected_trains.push_back(train);
			}
		}
		return CommandCost();
	}
};

struct BuriedSignalChange {
	BuriedTrack *rail;
	Trackdir direction;
	bool remove;
	bool one_way;
	bool semaphore;
	uint8_t style;
};

static CommandCost CmdBuriedSignalImpl(DoCommandFlags flags, TileIndex end, TileIndex start, int16_t level, uint8_t piece, uint8_t type, uint8_t variant, uint8_t spacing, bool remove, uint8_t style, bool convert, SignalDragFlags drag_flags, Trackdir direction = INVALID_TRACKDIR, BuildSignalFlags build_flags = BuildSignalFlags::None, RemoveSignalFlags remove_flags = RemoveSignalFlags::None)
{
	const Track track = static_cast<Track>(piece);
	if (!IsValidTile(start) || !IsValidTile(end) || !IsValidTrack(track) || level < -16 || level > _settings_game.construction.map_height_limit ||
			style > _num_new_signal_styles || (style && !HasBit(_enabled_new_signal_styles_mask, style)) || spacing == 0 || spacing > MAX_SIGNAL_DRAG_DISTANCE || variant > 1 || (type != to_underlying(SignalType::Path) && type != to_underlying(SignalType::PathOneWay))) return CMD_ERROR;
	if (!remove && style != 0) {
		const auto &signal = _new_signal_styles[style - 1];
		if (!(variant == to_underlying(SignalVariant::Semaphore) ? signal.semaphore_mask : signal.electric_mask).Test(static_cast<SignalType>(type))) return CMD_ERROR;
	}

	/* Dragging uses the same spacing, autofill, partial-success and cost rules as
	 * surface signals. Single-tile edits keep the click/cycle semantics below. */
	if (start != end) {
		return CmdBuriedSignalTrack(flags, start, end, level, track, static_cast<SignalType>(type), static_cast<SignalVariant>(variant), spacing,
				remove, style, convert, drag_flags, remove_flags);
	}

	const Trackdir default_td = TrackToTrackdir(track);
	const Trackdir td = direction == INVALID_TRACKDIR ? default_td : direction;
	if (!IsValidTrackdir(td)) return CMD_ERROR;
	const auto it = FindBuriedTile(level, start);
	if (it == _buried_tracks.end() || !HasBit(it->second.bits, TrackdirToTrack(td))) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
	auto &rail = it->second;
	if (auto cost = CheckOwnership(static_cast<Owner>(rail.owner)); cost.Failed()) return cost;

	const Trackdir reverse = ReverseTrackdir(td);
	const bool has_forward = HasBit(rail.signals, td);
	const bool has_reverse = HasBit(rail.signals, reverse);
	const bool has_signal = has_forward || has_reverse;
	const bool ctrl_pressed = HasFlag(build_flags, BuildSignalFlags::CtrlPressed);
	const bool interactive = direction == INVALID_TRACKDIR;

	if (remove && !has_signal) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
	if (!remove && convert && !has_signal) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
	if (remove && HasFlag(remove_flags, RemoveSignalFlags::NoRemoveRestricted) && GetBuriedSignalProgram(rail, track) != nullptr) return CommandCost(STR_ERROR_RESTRICTED_SIGNAL);

	Trackdir facing = td;
	bool one_way = type == to_underlying(SignalType::PathOneWay);
	bool semaphore = variant == to_underlying(SignalVariant::Semaphore);
	uint8_t new_style = style;
	if (!remove && interactive && has_signal) {
		if (convert) {
			if (ctrl_pressed) {
				/* Convert + Ctrl toggles the signal/semaphore variant only, like surface signals. */
				semaphore = !HasBit(rail.semaphore, track);
				one_way = HasBit(rail.one_way, track);
				new_style = rail.signal_styles[track];
			}
		} else if (ctrl_pressed) {
			/* Ctrl cycles the type without changing the direction or the variant/style. */
			one_way = !HasBit(rail.one_way, track);
			semaphore = HasBit(rail.semaphore, track);
			new_style = rail.signal_styles[track];
		} else {
			/* A plain click only flips the direction and keeps type/variant/style. */
			one_way = HasBit(rail.one_way, track);
			semaphore = HasBit(rail.semaphore, track);
			new_style = rail.signal_styles[track];
		}
		if (convert || ctrl_pressed) {
			facing = has_forward ? td : reverse;
		} else {
			facing = has_forward ? reverse : td;
		}
	} else if (interactive && !has_signal) {
		facing = default_td;
	}

	CommandCost total_cost(ExpensesType::Construction);
	if (remove) {
		total_cost.AddCost(_price[Price::ClearSignals]);
	} else if (!has_signal) {
		total_cost.AddCost(_price[Price::BuildSignals]);
	} else if (semaphore != HasBit(rail.semaphore, track) || new_style != rail.signal_styles[track]) {
		total_cost.AddCost(_price[Price::BuildSignals] + _price[Price::ClearSignals]);
	}

	std::set<TileIndex> converted;
	BuriedSignalReservations reservations;
	const auto upper = static_cast<int16_t>(rail.level + (rail.uphill != DiagDirection::Invalid));
	const UndergroundRouteStep step{start, facing, rail.level, upper};
	if (auto ret = reservations.Check(step); ret.Failed()) return ret;
	if (IsTunnelInWay(start, rail.level, ITIWF_IGNORE_BURIED_TRACK)) {
		const auto portal = FindLaidTunnelAt(start, rail.level);
		if (portal == INVALID_TILE) return CommandCost(STR_ERROR_UNDERGROUND_PORTAL_SIGNAL);
		converted.insert(portal);
	}

	for (TileIndex portal : converted) {
		auto cost = OpenLaidTunnelForSignals({}, portal);
		if (cost.Failed()) return cost;
	}
	if (!converted.empty() && !Object::CanAllocateItem(2 * converted.size())) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		for (Train *train : reservations.affected_trains) FreeTrainTrackReservation(train);
		for (TileIndex portal : converted) OpenLaidTunnelForSignals(flags, portal);

		const Trackdir dir = facing;
		const Trackdir rev = ReverseTrackdir(dir);
		if (remove) {
			RemoveBuriedSignalProgram(rail, track);
			rail.signal_styles[track] = 0;
			AssignBit(rail.one_way, track, false);
			AssignBit(rail.semaphore, track, false);
		} else {
			rail.signal_styles[track] = new_style;
			AssignBit(rail.one_way, track, one_way);
			AssignBit(rail.semaphore, track, semaphore);
		}
		ClrBit(rail.signals, dir);
		ClrBit(rail.signals, rev);
		if (!remove) SetBit(rail.signals, dir);

		if (remove) {
			NotifyBuriedTrackLayoutChange();
		} else {
			InvalidateBuriedSignalBlocks();
			YapfNotifyTrackLayoutChange(INVALID_TILE, INVALID_TRACK);
		}
		for (Train *train : reservations.affected_trains) ReReserveTrainPath(train);
		InvalidateAutoYieldAreas();
		MarkWholeScreenDirty();
	}
	return total_cost;
}

CommandCost CmdBuriedSignal(DoCommandFlags flags, TileIndex end, TileIndex start, int16_t level, uint8_t piece, uint8_t type, uint8_t variant, uint8_t spacing, bool remove, uint8_t style, bool convert, SignalDragFlags drag_flags, uint8_t direction, BuildSignalFlags build_flags, RemoveSignalFlags remove_flags)
{
	return CmdBuriedSignalImpl(flags, end, start, level, piece, type, variant, spacing, remove, style, convert, drag_flags,
			direction == INVALID_TRACKDIR ? INVALID_TRACKDIR : static_cast<Trackdir>(direction), build_flags, remove_flags);
}

CommandCost CmdBuriedTrack(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, uint8_t piece, int16_t level, bool remove)
{
	const RailType rt = static_cast<RailType>(type);
	const Track track = static_cast<Track>(piece);
	if (!IsValidTile(start) || !IsValidTile(end) || !IsValidTrack(track) || !ValParamRailType(rt) ||
			level < -16 || level > _settings_game.construction.map_height_limit || !Company::IsValidID(_current_company)) return CMD_ERROR;
	Trackdir td = TrackToTrackdir(track);
	if (start != end && ValidateAutoDrag(&td, start, end).Failed()) return CMD_ERROR;
	const uint32_t label = FlattenNewGRFLabel(GetRailTypeInfo(rt)->label);
	std::vector<std::tuple<TileIndex, uint8_t, Track>> changes;
	UndergroundRailExcavation excavation;
	uint removed_tiles = 0;
	CommandCost last_error(remove ? STR_ERROR_THERE_IS_NO_RAILROAD_TRACK : STR_ERROR_ALREADY_BUILT);

	for (TileIndex t = start;;) {
		const Track added_track = TrackdirToTrack(td);
		const uint8_t bit = TrackToTrackBits(added_track);
		if (!IsValidTile(t)) return CMD_ERROR;

		auto eval_tile = [&]() -> CommandCost {
			const auto [slope, z] = GetUndergroundWayGround(level, t);
			const auto dir = GetInclinedSlopeDirection(slope);
			if (!remove && slope != SLOPE_FLAT && (dir == DiagDirection::Invalid || added_track != DiagDirToDiagTrack(dir))) return CommandCost(STR_UNDERGROUND_GRADE_ERROR);
			/* An inclined transition uses both levels. A flat track still requires full clearance. */
			if (!remove && slope == SLOPE_FLAT) {
				const auto [above_slope, above] = GetUndergroundGround(level + 1, t);
				if (above < level || (above == level && above_slope != SLOPE_FLAT)) return CommandCost(STR_ERROR_UNDERGROUND_NO_CLEARANCE);
			}
			auto it = FindBuriedTile(z, t);
			/* A lowered corner must not make an invisible track below editable. */
			if (remove && it != _buried_tracks.end() && it != FindBuriedRailOnCut(GetUndergroundViewFloor(level, slope, z), t)) {
				return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
			}
			const int high = z + GetSlopeMaxZ(slope);
			if (!remove && GetTileZ(t) <= high) return CommandCost(STR_ERROR_UNDERGROUND_COVER);
			if (IsTunnelInWay(t, z, ITIWF_IGNORE_BURIED_TRACK) || (slope != SLOPE_FLAT && IsTunnelInWay(t, z + 1, ITIWF_IGNORE_BURIED_TRACK))) return CommandCost(STR_ERROR_ANOTHER_TUNNEL_IN_THE_WAY);
			/* No level crossings underground: rail and road never share a tile on one level. A grade counts on both of its levels. */
			if (!remove) {
				for (int height = z; height <= z + GetSlopeMaxZ(slope); ++height) {
					if (FindBuriedRoadTile(height, t) != _buried_roads.end()) return CommandCost(STR_ERROR_UNDERGROUND_NO_CROSSING);
					auto other = FindBuriedTile(height, t);
					if (other != _buried_tracks.end() && other != it) return CommandCost(STR_ERROR_UNDERGROUND_NO_CLEARANCE);
				}
				if (dir != DiagDirection::Invalid && it != _buried_tracks.end() && (it->second.level != z || it->second.uphill != dir)) {
					return CommandCost(STR_ERROR_UNDERGROUND_NO_CLEARANCE);
				}
			}
			if (it != _buried_tracks.end()) {
				auto owner = CheckOwnership(static_cast<Owner>(it->second.owner));
				if (owner.Failed()) return owner;
				if (it->second.IsDepot()) return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
				if (it->second.facility != UINT16_MAX) {
					/* A diagonal platform occupies individual half-tracks. An unused
					 * parallel rail can still be built or removed, as on the surface. */
					const auto platform = static_cast<TrackBits>(it->second.platform_bits);
					const auto existing = static_cast<TrackBits>(it->second.bits);
					if (!remove && HasBit(existing, added_track)) return CommandCost(STR_ERROR_ALREADY_BUILT);
					if (platform == TRACK_BIT_NONE || HasBit(platform, added_track) ||
							(!remove && !HasBit(existing, added_track) && TrackOverlapsTracks(existing, added_track))) {
						return CommandCost(STR_ERROR_MUST_REMOVE_RAILWAY_STATION_FIRST);
					}
				}
				if (remove && HasBit(_underground_reservations.GetReservedTracks(t, it->second.level), added_track)) {
					return CommandCost(STR_ERROR_UNDERGROUND_TRACK_RESERVED);
				}
				if (it->second.uphill != DiagDirection::Invalid && bit != TrackToTrackBits(DiagDirToDiagTrack(it->second.uphill))) return CMD_ERROR;
				if (!remove && it->second.bits != 0 && it->second.label != label) return CMD_ERROR;
			}
			const uint8_t old = it == _buried_tracks.end() ? 0 : it->second.bits;
			if (it != _buried_tracks.end() && remove && (it->second.signals & (bit | (uint16_t(bit) << 8)))) return CommandCost(STR_ERROR_MUST_REMOVE_SIGNALS_FIRST);
			const uint8_t updated = remove ? old & ~bit : old | bit;
			if (old == updated) return CommandCost(remove ? STR_ERROR_THERE_IS_NO_RAILROAD_TRACK : STR_ERROR_ALREADY_BUILT);
			changes.emplace_back(t, updated, added_track);
			if (!remove && it == _buried_tracks.end()) excavation.AddTile(t, high);
			if (remove && updated == 0 && it != _buried_tracks.end() &&
					(it->second.uphill == DiagDirection::Invalid || (it->second.level == z && it->second.uphill == dir))) removed_tiles++;
			return CommandCost();
		};

		CommandCost ret = eval_tile();
		if (ret.Failed()) {
			last_error = ret;
			/* Like the surface drag helper: ALREADY_BUILT is skipped, and an
			 * obstacle only ends the drag once at least one tile was changed. */
			if (ret.GetErrorMessage() != STR_ERROR_ALREADY_BUILT && !changes.empty()) break;
		}
		if (t == end) break;
		t += ToTileIndexDiff(_trackdelta[td]);
		if (!IsDiagonalTrackdir(td)) td = GetOtherTrackdir(td);
	}
	if (changes.empty()) return last_error;
	if (flags.Test(DoCommandFlag::Execute)) {
		for (auto [t, bits, _] : changes) {
			const auto [slope, z] = GetUndergroundWayGround(level, t);
			const auto uphill = GetInclinedSlopeDirection(slope);
			auto it = FindBuriedTile(z, t);
			if (it == _buried_tracks.end()) {
				_buried_tracks[{z, t}] = {t, static_cast<int16_t>(z), label, bits, static_cast<uint8_t>(_current_company.base()), uphill};
			} else if (bits == 0 && (it->second.uphill == DiagDirection::Invalid || (it->second.level == z && it->second.uphill == uphill))) {
				_buried_tracks.erase(it);
			} else {
				it->second.bits = bits;
				if (bits == 0) it->second.portal_mouth = false;
				else it->second.label = label;
			}
		}
		if (remove) _underground_reservations.DropPlansOverMissingRail();
		NotifyBuriedTrackLayoutChange();
		InvalidateAutoYieldAreas();
		MarkAllViewportMapLandscapesDirty();
		MarkWholeScreenDirty();
	}
	CommandCost cost(ExpensesType::Construction, (remove ? _price[Price::ClearRail] : RailBuildCost(rt)) * static_cast<int>(changes.size()));
	if (remove) {
		cost.AddCost(_price[Price::ClearTunnel] * static_cast<int>(removed_tiles));
	} else {
		cost.AddCost(excavation.GetCost());
	}
	return cost;
}

static CommandCost ConvertRailArea(DoCommandFlags flags, TileIndex end, TileIndex start, RailType to_type, bool diagonal, int16_t level);
static CommandCost ConvertRailStretch(DoCommandFlags flags, TileIndex end, TileIndex start, Track track, RailType to_type, int16_t level);

/** Resolve the selection independently for each tile, including exposed mouths. */
CommandCost CmdConvertBuriedRail(DoCommandFlags flags, TileIndex end, TileIndex start, uint8_t type, int16_t level, Track track, bool diagonal)
{
	if (!IsValidTile(start) || !IsValidTile(end) || !Company::IsValidID(_current_company) ||
			level < -16 || level > _settings_game.construction.map_height_limit) return CMD_ERROR;
	const auto rt = static_cast<RailType>(type);
	if (track == INVALID_TRACK) return ConvertRailArea(flags, end, start, rt, diagonal, level);
	if (!IsValidTrack(track)) return CMD_ERROR;
	return ConvertRailStretch(flags, end, start, track, rt, level);
}

CommandCost CmdBuildRailroadTrack(DoCommandFlags flags, TileIndex end_tile, TileIndex start_tile, RailType railtype, Track track, BuildRailTrackFlags build_flags, bool fail_on_obstacle)
{
	return CmdRailTrackHelper(flags, start_tile, end_tile, railtype, track, false, build_flags, fail_on_obstacle);
}

/**
 * Remove rail from a stretch of track.
 * Stub for the unified rail builder/remover
 * @param flags operation to perform
 * @param end_tile end tile of drag
 * @param start_tile start tile of drag
 * @param track track-orientation
 * @return the cost of this operation or an error
 * @see CmdRailTrackHelper
 */
CommandCost CmdRemoveRailroadTrack(DoCommandFlags flags, TileIndex end_tile, TileIndex start_tile, Track track)
{
	return CmdRailTrackHelper(flags, start_tile, end_tile, INVALID_RAILTYPE, track, true, BuildRailTrackFlags::None, false);
}

/**
 * Build a train depot
 * @param flags operation to perform
 * @param tile position of the train depot
 * @param railtype rail type
 * @param dir entrance direction
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildTrainDepot(DoCommandFlags flags, TileIndex tile, RailType railtype, DiagDirection dir)
{
	/* check railtype and valid direction for depot (0 through 3), 4 in total */
	if (!ValParamRailType(railtype) || !IsValidDiagDirection(dir)) return CMD_ERROR;

	Slope tileh = GetTileSlope(tile);

	CommandCost cost(ExpensesType::Construction);

	/* Prohibit construction if
	 * The tile is non-flat AND
	 * 1) build-on-slopes is disabled
	 * 2) the tile is steep i.e. spans two height levels
	 * 3) the exit points in the wrong direction
	 */

	if (tileh != SLOPE_FLAT) {
		if (!_settings_game.construction.build_on_slopes) return CommandCost(STR_ERROR_FLAT_LAND_REQUIRED);
		if (!CanBuildDepotByTileh(dir, tileh)) return CommandCost(STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
		cost.AddCost(_price[Price::BuildFoundation]);
	}

	/* Allow the user to rotate the depot instead of having to destroy it and build it again */
	bool rotate_existing_depot = false;
	Train *v = nullptr;
	if (IsRailDepotTile(tile) && railtype == GetRailType(tile)) {
		CommandCost ret = CheckTileOwnership(tile);
		if (ret.Failed()) return ret;

		DiagDirection old_dir = GetRailDepotDirection(tile);
		if (dir == old_dir) return CommandCost();

		ret = EnsureNoVehicleOnGround(tile);
		if (ret.Failed()) return ret;

		if (HasDepotReservation(tile)) {
			v = GetTrainForReservation(tile, DiagDirToDiagTrack(old_dir));
			if (v != nullptr) {
				CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
				if (ret.Failed()) return ret;
			}
		}

		rotate_existing_depot = true;
		cost.AddCost(_price[Price::ClearDepotTrain]);
	}

	if (!rotate_existing_depot) {
		cost.AddCost(Command<Commands::LandscapeClear>::Do(flags, tile));
		if (cost.Failed()) return cost;
	}

	if (IsBridgeAbove(tile)) {
		CommandCost ret = IsDepotBridgeAboveOK(tile, TransportType::Rail, dir, GetBridgeAboveInfo(tile));
		if (ret.Failed()) return ret;
	}

	if (!rotate_existing_depot && !Depot::CanAllocateItem()) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		if (v != nullptr) FreeTrainTrackReservation(v);

		/* LandscapeClear may have queued signal updates for the old track/depot
		 * on this tile. Those directions are meaningless once the tile becomes
		 * a depot, and would trip the depot direction assertion at flush. */
		RemoveTileFromSignalBuffer(tile);

		if (rotate_existing_depot) {
			SetDepotReservation(tile, false);
			SetRailDepotExitDirection(tile, dir);
			Depot::GetByTile(tile)->build_date = CalTime::CurDate();
		} else {
			Depot *d = Depot::Create(tile);
			d->build_date = CalTime::CurDate();

			MakeRailDepot(tile, _current_company, d->index, dir, railtype);
			MakeDefaultName(d);

			Company::Get(_current_company)->infrastructure.rail[railtype]++;
			DirtyCompanyInfrastructureWindows(_current_company);
		}

		MarkTileDirtyByTile(tile);
		AddSideToSignalBuffer(tile, DiagDirection::Invalid, _current_company);
		YapfNotifyTrackLayoutChange(tile, DiagDirToDiagTrack(dir));

		if (v != nullptr) ReReserveTrainPath(v);
	}

	cost.AddCost(_price[Price::BuildDepotTrain]);
	cost.AddCost(RailBuildCost(railtype));
	return cost;
}

/** Return the inward depot entrance for a straight rail ending at the actual map boundary. */
DiagDirection GetExternalRailConnectionDirection(TileIndex tile)
{
	if (!IsValidTile(tile) || !IsPlainRailTile(tile) || GetRailTileType(tile) != RailTileType::Normal) return DiagDirection::Invalid;
	const TrackBits tracks = GetTrackBits(tile);
	if (tracks != TRACK_BIT_X && tracks != TRACK_BIT_Y) return DiagDirection::Invalid;
	for (DiagDirection outward : {DiagDirection::NE, DiagDirection::SE, DiagDirection::SW, DiagDirection::NW}) {
		if (tracks != DiagDirToDiagTrackBits(outward)) continue;
		const TileIndexDiffC offset = TileIndexDiffCByDiagDir(outward);
		const TileIndex outside = TileAddWrap(tile, offset.x, offset.y);
		if (IsValidTile(outside)) continue;
		const TileIndex inside = TileAddWrap(tile, -offset.x, -offset.y);
		if (!IsValidTile(inside) || !IsPlainRailTile(inside) ||
				!(GetTrackBits(inside) & DiagdirReachesTracks(outward))) continue;
		return ReverseDiagDir(outward);
	}
	return DiagDirection::Invalid;
}

/** Build the prototype portal atomically, using ordinary depot construction and its safety checks. */
CommandCost CmdBuildExternalRailConnection(DoCommandFlags flags, TileIndex tile, RailType railtype, DiagDirection entrance)
{
	if (!_settings_game.vehicle.external_connections || !IsValidDiagDirection(entrance) ||
			GetExternalRailConnectionDirection(tile) != entrance || GetRailType(tile) != railtype) return CommandCost(STR_EXTERNAL_RAIL_EDGE_REQUIRED);
	CommandCost owner = CheckTileOwnership(tile);
	if (owner.Failed()) return owner;
	/* Refuse an already committed route rather than clearing or rerouting it. */
	if (GetRailReservationTrackBits(tile) != TRACK_BIT_NONE) return CommandCost(STR_EXTERNAL_RAIL_EDGE_BUSY);
	/* Only this explicitly confirmed conversion permits native clearing of the
	 * verified endpoint. Ordinary build/depot commands retain their Auto rules. */
	const auto native_flags = DoCommandFlags{flags}.Reset(DoCommandFlag::Auto);
	CommandCost preview = CmdBuildTrainDepot(DoCommandFlags{native_flags}.Reset(DoCommandFlag::Execute), tile, railtype, entrance);
	if (preview.Failed() || !flags.Test(DoCommandFlag::Execute)) return preview;
	CommandCost cleared = Command<Commands::LandscapeClear>::Do(native_flags, tile);
	if (cleared.Failed()) return cleared;
	/* Rail removal queued directional signal updates for the old track. Drain
	 * them while the tile is clear, before its type changes to a one-entry depot. */
	UpdateSignalsInBuffer();
	CommandCost built = CmdBuildTrainDepot(native_flags, tile, railtype, entrance);
	built.AddCost(cleared.GetCost());
	if (built.Succeeded()) Depot::GetByTile(tile)->is_external_connection = true;
	return built;
}

static void ClearBridgeTunnelSignalSimulation(TileIndex entrance, TileIndex exit)
{
	if (IsBridge(entrance)) ClearBridgeEntranceSimulatedSignals(entrance);
	ClrTunnelBridgeSignalSimulationEntrance(entrance);
	ClrTunnelBridgeSignalSimulationExit(exit);
	SetTunnelBridgeSignalSpecialPropagationFlag(entrance, false);
	SetTunnelBridgeSignalSpecialPropagationFlag(exit, false);
}

static void SetupBridgeTunnelSignalSimulation(TileIndex entrance, TileIndex exit)
{
	SetTunnelBridgeSignalSimulationEntrance(entrance);
	SetTunnelBridgeEntranceSignalState(entrance, SignalState::Green);
	SetTunnelBridgeSignalSimulationExit(exit);
	UpdateTunnelBridgeSignalSpecialPropagationFlag(entrance, false);
	UpdateTunnelBridgeSignalSpecialPropagationFlag(exit, false);
	if (_extra_aspects > 0) {
		SetTunnelBridgeEntranceSignalAspect(entrance, 0);
		UpdateAspectDeferred(entrance, GetTunnelBridgeEntranceTrackdir(entrance));
	}
}

/**
 * Build signals, alternate between double/single, signal/semaphore,
 * pre/exit/combo-signals, and what-else not. If the rail piece does not
 * have any signals, signal cycling is ignored
 * @param flags operation to perform
 * @param tile tile where to build the signals
 * @param track track-orientation
 * @param sigtype type of the signal
 * @param sigvar variant of signal type (normal/semaphore)
 * @param signal_style signal style
 * @param signal_spacing signal spacing (for tunnel/bridge)
 * @param build_flags build flags
 * @param which_signals cycle through which signal sets
 * @param num_dir_cycle cycle the signal direction this many times
 * @param signals_copy used for CmdBuildManySignals() to copy direction of first signal
 * @return the cost of this operation or an error
 */
CommandCost CmdBuildSingleSignal(DoCommandFlags flags, TileIndex tile, Track track, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style,
		uint8_t signal_spacing, BuildSignalFlags build_flags, SignalCycleGroups which_signals, uint8_t num_dir_cycle, uint8_t signals_copy)
{
	const bool ctrl_pressed = HasFlag(build_flags, BuildSignalFlags::CtrlPressed); // was the CTRL button pressed
	const bool convert_signal = HasFlag(build_flags, BuildSignalFlags::Convert); // convert button pressed

	if (sigtype >= SignalType::End || sigvar >= SignalVariant::End) return CMD_ERROR;
	if (signal_style > _num_new_signal_styles || !HasBit(_enabled_new_signal_styles_mask, signal_style)) return CMD_ERROR;

	if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsSignalTypeUnsuitableForRealisticBraking(sigtype)) return CMD_ERROR;

	if (IsTunnelTile(tile) && (!Tunnel::GetByTile(tile)->laid_route.empty() || HasTunnelBends(tile, GetOtherTunnelEnd(tile)))) return CommandCost(STR_ERROR_UNDERGROUND_PORTAL_SIGNAL);

	/* You can only build signals on plain rail tiles or tunnel/bridges, and the selected track must exist */
	if (IsTileType(tile, TileType::TunnelBridge)) {
		if (GetTunnelBridgeTransportType(tile) != TransportType::Rail) return CMD_ERROR;
		if (!ValParamTrackOrientation(track) || !IsTrackAcrossTunnelBridge(tile, track)) {
			return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
		}
		CommandCost ret = TunnelBridgeIsFree(tile, GetOtherTunnelBridgeEnd(tile), nullptr, TBIFM_ACROSS_ONLY);
		if (ret.Failed()) return ret;
	} else if (!ValParamTrackOrientation(track) || !HasTrack(GetSignallableTrackBits(tile), track)) {
		return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
	}
	/* Protect against invalid signal copying */
	if (signals_copy != 0 && (signals_copy & SignalOnTrack(track)) == 0) return CMD_ERROR;

	CommandCost ret = CheckTileOwnership(tile);
	if (ret.Failed()) return ret;

	auto is_style_usable = [](SignalVariant sigvar, uint8_t style_id, SignalTypeMask mask) {
		if (style_id == 0) return true;

		const NewSignalStyle &style = _new_signal_styles[style_id - 1];
		return ((sigvar == SignalVariant::Semaphore ? style.semaphore_mask : style.electric_mask) & mask) == mask;
	};

	CommandCost cost;
	/* handle signals simulation on tunnel/bridge. */
	if (IsTileType(tile, TileType::TunnelBridge)) {
		if (signal_spacing == 0) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
		signal_spacing = Clamp<uint8_t>(signal_spacing, 1, 16);

		const TileIndex tile_exit = GetOtherTunnelBridgeEnd(tile);

		const uint spacing = IsTunnelBridgeWithSignalSimulation(tile) ? GetTunnelBridgeSignalSimulationSpacing(tile) :
				GetBestTunnelBridgeSignalSimulationSpacing(tile, tile_exit, signal_spacing);
		auto get_entrance_signal_count = [&](TileIndex entrance) -> uint {
			return 1 + CountTunnelBridgeMiddleSignals(entrance, entrance == tile ? tile_exit : tile, spacing);
		};
		auto get_one_way_signal_count = [&](TileIndex entrance) -> uint {
			return get_entrance_signal_count(entrance) + 1;
		};

		if (TracksOverlap(GetTunnelBridgeTrackBits(tile)) || TracksOverlap(GetTunnelBridgeTrackBits(tile_exit))) return CommandCost(STR_ERROR_NO_SUITABLE_RAILROAD_TRACK);
		const bool bidirectional = HasFlag(build_flags, BuildSignalFlags::PermitBidiTunnelBridge) && (sigtype == SignalType::Path);
		cost = CommandCost();
		bool change_variant = false;              ///< Whether to change the semaphore/normal variant state
		bool change_variant_to_semaphore = false; ///< Semaphore/normal variant state to change to, true = semaphore
		bool change_style = false;
		const bool is_pbs = (sigtype == SignalType::Path) || (sigtype == SignalType::PathOneWay);
		const Trackdir entrance_td = TrackExitdirToTrackdir(track, GetTunnelBridgeDirection(tile));
		const bool p2_signal_in = signals_copy & SignalAlongTrackdir(entrance_td);
		const bool p2_signal_out = signals_copy & SignalAgainstTrackdir(entrance_td);
		const bool p2_active = p2_signal_in || p2_signal_out;
		if (bidirectional && p2_active) return CMD_ERROR;
		if (p2_signal_in && p2_signal_out) return CommandCost();
		uint8_t other_end_signal_style = signal_style;
		bool change_both_ends = false;

		if (!IsTunnelBridgeWithSignalSimulation(tile)) {
			/* Previously unsignalled tunnel/bridge */
			change_both_ends = true;
			if (convert_signal) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
			const uint count = bidirectional ? get_one_way_signal_count(tile) + get_one_way_signal_count(tile_exit) :
					get_one_way_signal_count(p2_signal_out ? tile_exit : tile);
			cost = CommandCost(ExpensesType::Construction, _price[Price::BuildSignals] * count);
			if (bidirectional) {
				if (HasBit(_signal_style_masks.no_tunnel_bridge_entrance | _signal_style_masks.no_tunnel_bridge_exit, signal_style)) {
					/* Bidirectional: both ends must be the same style */
					return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
				}
				if (!is_style_usable(sigvar, signal_style, SignalTypeMask{SignalType::Path})) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
			} else {
				if (HasBit(_signal_style_masks.no_tunnel_bridge_entrance & _signal_style_masks.no_tunnel_bridge_exit, signal_style)) {
					/* Style is unusable for both ends */
					return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
				}
				if (!is_style_usable(sigvar, signal_style, SignalTypeMask{is_pbs ? SignalType::PathOneWay : SignalType::Block})) {
					/* Signal type unusable for this style */
					return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
				}
				if (HasBit(_signal_style_masks.no_tunnel_bridge_entrance, signal_style)) {
					signal_style = 0;
				}
				if (HasBit(_signal_style_masks.no_tunnel_bridge_exit, other_end_signal_style)) {
					other_end_signal_style = 0;
				}
				if (p2_signal_out) {
					/* Setting up tunnel/bridge in reverse direction */
					std::swap(signal_style, other_end_signal_style);
				}
			}
		} else {
			/* Previously signalled tunnel/bridge */

			if (HasFlag(build_flags, BuildSignalFlags::SkipExisting)) return CommandCost(); // don't modify existing signal flag

			const bool is_bidi = IsTunnelBridgeSignalSimulationBidirectional(tile);
			bool will_be_bidi = is_bidi;

			/* Common checks for both ends and bidi state */
			if (p2_active) {
				change_both_ends = true;
				will_be_bidi = false;
				if (HasBit(_signal_style_masks.no_tunnel_bridge_entrance | _signal_style_masks.no_tunnel_bridge_exit, signal_style)) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
			} else {
				if (convert_signal) {
					will_be_bidi = bidirectional && !ctrl_pressed;
				} else if (ctrl_pressed) {
					will_be_bidi = false;
				} else {
					/* Swap direction */
					change_both_ends = true;
				}
			}
			if (is_bidi || will_be_bidi) change_both_ends = true;

			auto check_tile = [&](TileIndex t) -> CommandCost {
				const bool is_semaphore = IsTunnelBridgeSemaphore(t);
				bool will_be_semaphore = is_semaphore;
				bool will_be_pbs = IsTunnelBridgePBS(t);
				const uint8_t is_style = GetTunnelBridgeSignalStyle(t);
				uint8_t will_be_style = is_style;
				if (p2_active) {
					will_be_style = signal_style;
				} else if (convert_signal) {
					change_style = true;
					will_be_style = signal_style;
					will_be_pbs = is_pbs;
					will_be_semaphore = (sigvar == SignalVariant::Semaphore);
					if (HasBit(_signal_style_masks.no_tunnel_bridge_entrance, signal_style) && (will_be_bidi || IsTunnelBridgeSignalSimulationEntrance(t))) {
						return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
					}
					if (HasBit(_signal_style_masks.no_tunnel_bridge_exit, signal_style) && (will_be_bidi || IsTunnelBridgeSignalSimulationExit(t))) {
						return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
					}
				} else if (ctrl_pressed) {
					will_be_pbs = !will_be_pbs;
				} else if (!is_bidi) {
					/* Swap direction, check signal style compatibility */
					if (IsTunnelBridgeSignalSimulationEntrance(t)) {
						if (HasBit(_signal_style_masks.no_tunnel_bridge_exit, is_style)) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
					}
					if (IsTunnelBridgeSignalSimulationExit(t)) {
						if (HasBit(_signal_style_masks.no_tunnel_bridge_entrance, is_style)) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
					}
				}

				if (change_variant) {
					will_be_semaphore = change_variant_to_semaphore;
				} else if ((p2_active && (sigvar == SignalVariant::Semaphore) != is_semaphore) ||
						(convert_signal && (ctrl_pressed || (sigvar == SignalVariant::Semaphore) != is_semaphore))) {
					will_be_semaphore = !is_semaphore;
					change_variant = true;
					change_variant_to_semaphore = will_be_semaphore;
				}

				CommandCost subcost = CommandCost(ExpensesType::Construction, 0);
				if ((is_semaphore != will_be_semaphore) || (will_be_style != is_style)) {
					uint signal_count = 0;
					if (IsTunnelBridgeSignalSimulationEntrance(t)) signal_count += get_entrance_signal_count(t);
					if (IsTunnelBridgeSignalSimulationExit(t)) signal_count += 1;

					subcost.AddCost(_price[Price::ClearSignals] * signal_count);

					if (will_be_bidi) {
						signal_count = get_one_way_signal_count(t);
					}

					subcost.AddCost(_price[Price::BuildSignals] * signal_count);
				} else if (is_bidi != will_be_bidi) {
					if (will_be_bidi != IsTunnelBridgeSignalSimulationEntrance(t)) {
						subcost.AddCost(_price[will_be_bidi ? Price::BuildSignals : Price::ClearSignals] * get_one_way_signal_count(t));
					}
				}
				if (!is_style_usable(will_be_semaphore ? SignalVariant::Semaphore : SignalVariant::Electric, will_be_style, SignalTypeMask{will_be_bidi ? SignalType::Path : (will_be_pbs ? SignalType::PathOneWay : SignalType::Block)})) {
					return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
				}
				return subcost;
			};

			cost = CommandCost(ExpensesType::Construction, 0);

			CommandCost subcost = check_tile(tile);
			if (subcost.Failed()) return subcost;
			cost.AddCost(subcost.GetCost());

			if (change_both_ends) {
				subcost = check_tile(tile_exit);
				if (subcost.Failed()) return subcost;
				cost.AddCost(subcost.GetCost());
			}
		}

		if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
			for (TileIndex t : { tile, tile_exit }) {
				if (HasAcrossTunnelBridgeReservation(t)) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(t, FindFirstTrack(GetAcrossTunnelBridgeReservationTrackBits(t)));
					if (ret.Failed()) return ret;
				}
			}
		}

		if (flags.Test(DoCommandFlag::Execute)) {
			auto remove_pbs_bidi = [&]() {
				if (IsTunnelBridgeSignalSimulationBidirectional(tile)) {
					ClrTunnelBridgeSignalSimulationExit(tile);
					ClrTunnelBridgeSignalSimulationEntrance(tile_exit);
				}
			};
			auto set_bidi = [&](TileIndex t) {
				SetTunnelBridgeSignalSimulationEntrance(t);
				SetTunnelBridgeEntranceSignalState(t, SignalState::Green);
				SetTunnelBridgeSignalSimulationExit(t);
				if (_extra_aspects > 0) {
					SetTunnelBridgeEntranceSignalAspect(t, 0);
					UpdateAspectDeferred(t, GetTunnelBridgeEntranceTrackdir(t));
				}
			};

			Company * const c = Company::Get(GetTileOwner(tile));
			std::vector<Train *> re_reserve_trains;
			for (TileIndex t : { tile, tile_exit }) {
				if (HasAcrossTunnelBridgeReservation(t)) {
					Train *re_reserve_train = GetTrainForReservation(t, FindFirstTrack(GetAcrossTunnelBridgeReservationTrackBits(t)));
					if (re_reserve_train != nullptr) {
						FreeTrainTrackReservation(re_reserve_train);
						re_reserve_trains.push_back(re_reserve_train);
					}
				}
			}
			if (IsTunnelBridgeWithSignalSimulation(tile)) {
				c->infrastructure.signal -= GetTunnelBridgeSignalSimulationSignalCount(tile, tile_exit);
			} else {
				uint spacing = GetBestTunnelBridgeSignalSimulationSpacing(tile, tile_exit, signal_spacing);
				SetTunnelBridgeSignalSimulationSpacing(tile, spacing);
				SetTunnelBridgeSignalSimulationSpacing(tile_exit, spacing);
			}
			if (!p2_active && IsTunnelBridgeWithSignalSimulation(tile)) { // Toggle signal if already signals present.
				if (convert_signal) {
					if (change_variant) {
						SetTunnelBridgeSemaphore(tile, change_variant_to_semaphore);
						if (change_both_ends) SetTunnelBridgeSemaphore(tile_exit, change_variant_to_semaphore);
					}
					if (!ctrl_pressed) {
						SetTunnelBridgePBS(tile, is_pbs);
						if (change_both_ends) SetTunnelBridgePBS(tile_exit, is_pbs);
						if (bidirectional) {
							set_bidi(tile);
							set_bidi(tile_exit);
						} else {
							remove_pbs_bidi();
						}
					}
					if (change_style) {
						SetTunnelBridgeSignalStyle(tile, signal_style);
					}
					if (change_style && change_both_ends) {
						SetTunnelBridgeSignalStyle(tile_exit, other_end_signal_style);
					}
				} else if (ctrl_pressed) {
					SetTunnelBridgePBS(tile, !IsTunnelBridgePBS(tile));
					if (change_both_ends) SetTunnelBridgePBS(tile_exit, IsTunnelBridgePBS(tile));
					if (!IsTunnelBridgePBS(tile)) remove_pbs_bidi();
				} else if (!IsTunnelBridgeSignalSimulationBidirectional(tile)) {
					if (IsTunnelBridgeSignalSimulationEntrance(tile)) {
						ClearBridgeTunnelSignalSimulation(tile, tile_exit);
						SetupBridgeTunnelSignalSimulation(tile_exit, tile);
					} else {
						ClearBridgeTunnelSignalSimulation(tile_exit, tile);
						SetupBridgeTunnelSignalSimulation(tile, tile_exit);
					}
				}
			} else {
				/* Create one direction tunnel/bridge if required. */
				if (!p2_active) {
					if (bidirectional) {
						set_bidi(tile);
						set_bidi(tile_exit);
					} else {
						SetupBridgeTunnelSignalSimulation(tile, tile_exit);
					}
				} else if (p2_signal_in != p2_signal_out) {
					/* If signal only on one side build accordingly one-way tunnel/bridge. */
					if (p2_signal_in) {
						ClearBridgeTunnelSignalSimulation(tile_exit, tile);
						SetupBridgeTunnelSignalSimulation(tile, tile_exit);
					} else {
						ClearBridgeTunnelSignalSimulation(tile, tile_exit);
						SetupBridgeTunnelSignalSimulation(tile_exit, tile);
					}
				}

				SetTunnelBridgeSemaphore(tile, sigvar == SignalVariant::Semaphore);
				SetTunnelBridgePBS(tile, is_pbs);
				SetTunnelBridgeSignalStyle(tile, signal_style);
				if (change_both_ends) {
					SetTunnelBridgeSemaphore(tile_exit, sigvar == SignalVariant::Semaphore);
					SetTunnelBridgePBS(tile_exit, is_pbs);
					SetTunnelBridgeSignalStyle(tile_exit, other_end_signal_style);
				}
				if (!IsTunnelBridgePBS(tile)) remove_pbs_bidi();
			}

			if (IsTunnelBridgeSignalSimulationExit(tile) && IsTunnelBridgeEffectivelyPBS(tile) && !HasAcrossTunnelBridgeReservation(tile)) {
				SetTunnelBridgeExitSignalState(tile, SignalState::Red);
			}
			if (IsTunnelBridgeSignalSimulationExit(tile_exit) && IsTunnelBridgeEffectivelyPBS(tile_exit) && !HasAcrossTunnelBridgeReservation(tile_exit)) {
				SetTunnelBridgeExitSignalState(tile_exit, SignalState::Red);
			}
			MarkBridgeOrTunnelDirty(tile, tile_exit);
			auto update_signal_side = [](TileIndex t) {
				AddSideToSignalBuffer(t, DiagDirection::Invalid, GetTileOwner(t));
				if (IsTunnelBridgeSignalSimulationEntrance(t)) {
					SetTunnelBridgeEntranceSignalAspect(t, 0);
					UpdateAspectDeferred(t, GetTunnelBridgeEntranceTrackdir(t));
				}
				UpdateSignalsInBuffer();
			};
			update_signal_side(tile);
			update_signal_side(tile_exit);
			YapfNotifyTrackLayoutChange(tile, track);
			YapfNotifyTrackLayoutChange(tile_exit, track);
			AutoYieldSignalChanged(tile, track);
			AutoYieldSignalChanged(tile_exit, track);
			if (IsTunnelBridgeWithSignalSimulation(tile)) {
				c->infrastructure.signal += GetTunnelBridgeSignalSimulationSignalCount(tile, tile_exit);
				if (IsTunnelBridgeRestrictedSignal(tile) || IsTunnelBridgeRestrictedSignal(tile_exit)) {
					InvalidateWindowClassesData(WindowClass::TraceRestrict);
				}
			}
			DirtyCompanyInfrastructureWindows(GetTileOwner(tile));
			for (Train *re_reserve_train : re_reserve_trains) {
				ReReserveTrainPath(re_reserve_train);
			}
		}
		return cost;
	}

	/* See if this is a valid track combination for signals (no overlap) */
	if (TracksOverlap(GetSignallableTrackBits(tile))) return CommandCost(STR_ERROR_NO_SUITABLE_RAILROAD_TRACK);

	/* In case we don't want to change an existing signal, return without error. */
	if (HasFlag(build_flags, BuildSignalFlags::SkipExisting) && HasSignalOnTrack(tile, track)) return CommandCost();

	/* you can not convert a signal if no signal is on track */
	if (convert_signal && !HasSignalOnTrack(tile, track)) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);

	if (!HasSignalOnTrack(tile, track)) {
		/* build new signals */
		cost = CommandCost(ExpensesType::Construction, _price[Price::BuildSignals]);
		if (!is_style_usable(sigvar, signal_style, SignalTypeMask{sigtype})) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
	} else {
		if (signals_copy != 0 && (sigvar != GetSignalVariant(tile, track) || signal_style != GetSignalStyle(tile, track))) {
			/* convert signals <-> semaphores and/or change style */
			cost = CommandCost(ExpensesType::Construction, _price[Price::BuildSignals] + _price[Price::ClearSignals]);
			if (!is_style_usable(sigvar, signal_style, SignalTypeMask{sigtype})) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);

		} else if (convert_signal) {
			/* convert button pressed */
			if (ctrl_pressed || GetSignalVariant(tile, track) != sigvar || signal_style != GetSignalStyle(tile, track)) {
				/* it costs money to change signal variant (light or semaphore) */
				cost = CommandCost(ExpensesType::Construction, _price[Price::BuildSignals] + _price[Price::ClearSignals]);
			} else {
				/* it is free to change signal type (block, exit, entry, combo, path, etc) */
				cost = CommandCost();
			}

			if (ctrl_pressed) {
				if (!is_style_usable((GetSignalVariant(tile, track) == SignalVariant::Electric) ? SignalVariant::Semaphore : SignalVariant::Electric, GetSignalStyle(tile, track), SignalTypeMask{GetSignalType(tile, track)})) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
			} else {
				if (!is_style_usable(sigvar, signal_style, SignalTypeMask{sigtype})) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
			}

		} else {
			if (ctrl_pressed && GetSignalStyle(tile, track) != 0) {
				SignalType new_sigtype = NextSignalType(GetSignalType(tile, track), which_signals);
				if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsSignalTypeUnsuitableForRealisticBraking(new_sigtype)) return CMD_ERROR;
				if (!is_style_usable(GetSignalVariant(tile, track), GetSignalStyle(tile, track), SignalTypeMask{new_sigtype})) return CommandCost(STR_ERROR_UNSUITABLE_SIGNAL_TYPE);
			}

			/* it is free to change orientation or number of signals on the tile (for block/presignals which allow signals in both directions) */
			cost = CommandCost();
		}
	}

	Train *v = nullptr;
	/* The new/changed signal could block our path. As this can lead to
	 * stale reservations, we clear the path reservation here and try
	 * to redo it later on. */
	const bool reserved = HasReservedTracks(tile, TrackToTrackBits(track));
	if (reserved) v = GetTrainForReservation(tile, track);
	if (GetDebugLevel(DebugLevelID::buried) >= 3) {
		Debug(buried, 3, "surface-signal: tile={} track={} execute={} reserved={} train_on_track={} holder={} "
				"realistic={} ignore_braking={} holder_realistic={} speed={} stopped={} crashed={} rejected={}",
				tile, static_cast<int>(track), flags.Test(DoCommandFlag::Execute), reserved, EnsureNoTrainOnTrack(tile, track).Failed(),
				v != nullptr ? v->index : VehicleID::Invalid(), _settings_game.vehicle.train_braking_model == TBM_REALISTIC,
				_settings_game.vehicle.track_edit_ignores_realistic_braking, v != nullptr && v->UsingRealisticBraking(),
				v != nullptr ? v->cur_speed : 0, v != nullptr && v->vehstatus.Test(VehState::Stopped),
				v != nullptr && v->vehstatus.Test(VehState::Crashed), CheckTrainReservationPreventsTrackModification(v).Failed());
	}
	if (v != nullptr) {
		CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
		if (ret.Failed()) return ret;
		if (flags.Test(DoCommandFlag::Execute)) FreeTrainTrackReservation(v);
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (!HasSignals(tile)) {
			/* there are no signals at all on this tile yet */
			SetHasSignals(tile, true);
			SetSignalStates(tile, 0xF); // all signals are on
			SetPresentSignals(tile, 0); // no signals built by default
			SetSignalType(tile, track, sigtype);
			SetSignalVariant(tile, track, sigvar);
			SetSignalStyle(tile, track, signal_style);
			UpdateSignalReserveThroughBit(tile, track, false);
			SetSignalSpecialPropagationFlag(tile, track, false);
		}

		/* Subtract old signal infrastructure count. */
		Company::Get(GetTileOwner(tile))->infrastructure.signal -= CountBits(GetPresentSignals(tile));

		if (signals_copy == 0) {
			if (!HasSignalOnTrack(tile, track)) {
				/* build new signals */
				SetPresentSignals(tile, GetPresentSignals(tile) | ((IsPbsSignal(sigtype) || _settings_game.vehicle.train_braking_model == TBM_REALISTIC) ? KillFirstBit(SignalOnTrack(track)) : SignalOnTrack(track)));
				SetSignalType(tile, track, sigtype);
				SetSignalVariant(tile, track, sigvar);
				SetSignalStyle(tile, track, signal_style);
				UpdateSignalReserveThroughBit(tile, track, false);
				SetSignalSpecialPropagationFlag(tile, track, false);
				while (num_dir_cycle-- > 0) CycleSignalSide(tile, track);
			} else {
				if (convert_signal) {
					/* convert signal button pressed */
					if (ctrl_pressed) {
						/* toggle the present signal variant: SignalVariant::Electric <-> SignalVariant::Semaphore */
						SetSignalVariant(tile, track, (GetSignalVariant(tile, track) == SignalVariant::Electric) ? SignalVariant::Semaphore : SignalVariant::Electric);
						/* Query current signal type so the check for PBS signals below works. */
						sigtype = GetSignalType(tile, track);
					} else {
						if (GetSignalType(tile, track) == SignalType::NoEntry) CycleSignalSide(tile, track);

						/* convert the present signal to the chosen type and variant */
						if (IsPresignalProgrammable(tile, track)) {
							FreeSignalProgram(SignalReference(tile, track));
						}
						SetSignalType(tile, track, sigtype);
						SetSignalVariant(tile, track, sigvar);
						SetSignalStyle(tile, track, signal_style);
						if (IsPbsSignal(sigtype) && (GetPresentSignals(tile) & SignalOnTrack(track)) == SignalOnTrack(track)) {
							SetPresentSignals(tile, (GetPresentSignals(tile) & ~SignalOnTrack(track)) | KillFirstBit(SignalOnTrack(track)));
						}

						if (sigtype == SignalType::NoEntry) CycleSignalSide(tile, track);

						UpdateSignalReserveThroughBit(tile, track, false);
						UpdateRailSignalSpecialPropagationFlag(tile, track, GetExistingTraceRestrictProgram(tile, track), false);
					}

				} else if (ctrl_pressed) {
					/* cycle through signal types */
					sigtype = GetSignalType(tile, track);
					if (IsProgrammableSignal(sigtype)) {
						FreeSignalProgram(SignalReference(tile, track));
					}

					if (sigtype == SignalType::NoEntry) CycleSignalSide(tile, track);

					sigtype = NextSignalType(sigtype, which_signals);
					if (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && IsSignalTypeUnsuitableForRealisticBraking(sigtype)) return CMD_ERROR;

					SetSignalType(tile, track, sigtype);
					if (IsPbsSignal(sigtype) && (GetPresentSignals(tile) & SignalOnTrack(track)) == SignalOnTrack(track)) {
						SetPresentSignals(tile, (GetPresentSignals(tile) & ~SignalOnTrack(track)) | KillFirstBit(SignalOnTrack(track)));
					}

					if (sigtype == SignalType::NoEntry) CycleSignalSide(tile, track);
				} else {
					/* programmable pre-signal dependencies are invalidated when the signal direction is changed */
					CheckRemoveSignal(tile, track);
					/* cycle the signal side: both -> left -> right -> both -> ... */
					CycleSignalSide(tile, track);
					/* Query current signal type so the check for PBS signals below works. */
					sigtype = GetSignalType(tile, track);
				}
			}
		} else {
			/* If CmdBuildManySignals is called with copying signals, just copy the
			 * direction of the first signal given as parameter by CmdBuildManySignals */
			SetPresentSignals(tile, (GetPresentSignals(tile) & ~SignalOnTrack(track)) | (signals_copy & SignalOnTrack(track)));
			SetSignalVariant(tile, track, sigvar);
			if (IsPresignalProgrammable(tile, track)) {
				FreeSignalProgram(SignalReference(tile, track));
			}
			SetSignalType(tile, track, sigtype);
			SetSignalStyle(tile, track, signal_style);
			UpdateSignalReserveThroughBit(tile, track, false);
			UpdateRailSignalSpecialPropagationFlag(tile, track, GetExistingTraceRestrictProgram(tile, track), false);
		}

		/* Add new signal infrastructure count. */
		Company::Get(GetTileOwner(tile))->infrastructure.signal += CountBits(GetPresentSignals(tile));
		DirtyCompanyInfrastructureWindows(GetTileOwner(tile));

		if (sigtype == SignalType::NoEntry) {
			uint mask = GetPresentSignals(tile) & SignalOnTrack(track);
			SetSignalStates(tile, GetSignalStates(tile) & ~mask);
		} else if (IsPbsSignalNonExtended(sigtype) || (_settings_game.vehicle.train_braking_model == TBM_REALISTIC && HasReservedTracks(tile, TrackToTrackBits(track)))) {
			/* PBS signals should show red unless they are on reserved tiles without a train. */
			uint mask = GetPresentSignals(tile) & SignalOnTrack(track);
			SetSignalStates(tile, (GetSignalStates(tile) & ~mask) | ((HasReservedTracks(tile, TrackToTrackBits(track)) && (IsDiagonalRailStationTile(tile) ? EnsureNoTrainOnTrack(tile, track) : EnsureNoVehicleOnGround(tile)).Succeeded() ? UINT_MAX : 0) & mask));
		}
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		AddTrackToSignalBuffer(tile, track, _current_company);
		YapfNotifyTrackLayoutChange(tile, track);
		AutoYieldSignalChanged(tile, track);
		if (v != nullptr && v->track != TRACK_BIT_DEPOT) {
			ReReserveTrainPath(v);
		}
	}

	return cost;
}

static bool CheckSurfaceSignalAutoFill(TileIndex &tile, Trackdir &trackdir, int &signal_ctr, bool remove, bool allow_station)
{
	tile = AddTileIndexDiffCWrap(tile, _trackdelta[trackdir]);
	if (tile == INVALID_TILE) return false;

	/* Check for track bits on the new tile */
	TrackdirBits trackdirbits = GetTileTrackdirBits(tile, TransportType::Rail, 0);

	if (TracksOverlap(TrackdirBitsToTrackBits(trackdirbits))) return false;
	trackdirbits &= TrackdirReachesTrackdirs(trackdir);

	/* No track bits, must stop */
	if (trackdirbits == TRACKDIR_BIT_NONE) return false;

	/* Get the first track dir */
	trackdir = RemoveFirstTrackdir(&trackdirbits);

	/* Any left? It's a junction so we stop */
	if (trackdirbits != TRACKDIR_BIT_NONE) return false;

	switch (GetTileType(tile)) {
		case TileType::Railway:
			if (IsRailDepot(tile)) return false;
			if (!remove && HasSignalOnTrack(tile, TrackdirToTrack(trackdir))) return false;
			signal_ctr++;
			if (IsDiagonalTrackdir(trackdir)) {
				signal_ctr++;
				/* Ensure signal_ctr even so X and Y pieces get signals */
				ClrBit(signal_ctr, 0);
			}
			return true;

		case TileType::Road:
			if (!IsLevelCrossing(tile)) return false;
			signal_ctr += 2;
			return true;

		case TileType::TunnelBridge: {
			if (GetTunnelBridgeTransportType(tile) != TransportType::Rail) return false;
			if (!remove && IsTunnelBridgeWithSignalSimulation(tile) && HasTrack(GetAcrossTunnelBridgeTrackBits(tile), TrackdirToTrack(trackdir))) return false;
			TileIndex orig_tile = tile; // backup old value

			signal_ctr += IsDiagonalTrackdir(trackdir) ? 2 : 1;
			if (GetTunnelBridgeDirection(tile) == TrackdirToExitdir(trackdir)) {
				/* Skip to end of tunnel or bridge
				 * note that tile is a parameter by reference, so it must be updated */
				tile = GetOtherTunnelBridgeEnd(tile);
				signal_ctr += GetTunnelBridgeLength(orig_tile, tile) * 2;

				/* Check for track bits on the new tile */
				trackdirbits = GetTileTrackdirBits(tile, TransportType::Rail, 0);

				if (TracksOverlap(TrackdirBitsToTrackBits(trackdirbits))) return false;
				trackdirbits &= TrackdirReachesTrackdirs(trackdir);

				/* Get the first track dir */
				trackdir = RemoveFirstTrackdir(&trackdirbits);

				/* Any left? It's a junction so we stop */
				if (trackdirbits != TRACKDIR_BIT_NONE) return false;

				signal_ctr += IsDiagonalTrackdir(trackdir) ? 2 : 1;
			}
			return true;
		}

		case TileType::Station: {
			if (IsDiagonalRailStationTile(tile) && HasBit(GetSignallableTrackBits(tile), TrackdirToTrack(trackdir))) {
				if (!remove && HasSignalOnTrack(tile, TrackdirToTrack(trackdir))) return false;
				signal_ctr++;
				return true;
			}
			if (!allow_station) return false;
			signal_ctr += 2;
			return true;
		}

		default: return false;
	}
}

/** Follow the same physical mouth and grade as a train, without choosing a route at a junction. */
static bool CheckSignalAutoFill(TileIndex &tile, Trackdir &td, int16_t &level, int &signal_ctr, bool remove, bool allow_station, bool allow_buried)
{
	auto travel = TrackdirToExitdir(td);
	const TileIndex next = AddTileIndexDiffCWrap(tile, TileIndexDiffCByDiagDir(travel));
	if (!IsValidTile(next)) return false;
	auto set_position = [&](Trackdir next_td, int next_level) {
		tile = next;
		td = next_td;
		level = next_level;
		signal_ctr += IsDiagonalTrackdir(td) ? 2 : 1;
		if (IsDiagonalTrackdir(td)) ClrBit(signal_ctr, 0);
		return true;
	};

	const auto candidate = GetBuriedRailPortal(next);
	if (level == INT16_MIN) {
		if (candidate && travel == TrackdirToExitdir(candidate->direction)) {
			if (!allow_buried || GetTileOwner(next) != _current_company) return false;
			const auto rail = _buried_tracks.find({candidate->entry_level, next});
			if (!remove && rail != _buried_tracks.end() && rail->second.signals != 0) return false;
			return set_position(candidate->direction, candidate->entry_level);
		}
		return CheckSurfaceSignalAutoFill(tile, td, signal_ctr, remove, allow_station);
	}

	const auto mouth = GetBuriedRailPortal(tile);
	int exit_level = level;
	if (mouth && mouth->entry_level == level && TrackdirToTrack(td) == TrackdirToTrack(mouth->direction)) {
		if (td == ReverseTrackdir(mouth->direction)) {
			level = INT16_MIN;
			return CheckSignalAutoFill(tile, td, level, signal_ctr, remove, allow_station, allow_buried);
		}
	} else {
		const auto rail = FindBuriedTile(level, tile);
		if (rail == _buried_tracks.end()) return false;
		const auto piece = GetBuriedRailStep(rail->second, level, td);
		if (!piece) return false;
		exit_level = piece->exit_level;
	}

	if (candidate && candidate->entry_level == exit_level && travel == ReverseDiagDir(TrackdirToExitdir(candidate->direction))) {
		if (GetTileOwner(next) != _current_company) return false;
		const auto rail = _buried_tracks.find({exit_level, next});
		if (!remove && rail != _buried_tracks.end() && rail->second.signals != 0) return false;
		return set_position(ReverseTrackdir(candidate->direction), exit_level);
	}
	const auto rail = FindBuriedTile(exit_level, next);
	if (rail == _buried_tracks.end() || rail->second.owner != _current_company.base()) return false;
	const auto bits = static_cast<TrackBits>(rail->second.bits);
	const auto options = bits & DiagdirReachesTracks(travel);
	if (TracksOverlap(bits) || !HasExactlyOneBit(options)) return false;
	if (rail->second.HasFacility() && !allow_station) return false;
	const auto next_td = TrackEnterdirToTrackdir(FindFirstTrack(options), travel);
	if (!GetBuriedRailStep(rail->second, exit_level, next_td)) return false;
	const auto heads = TrackToTrackdirBits(TrackdirToTrack(next_td));
	if (!remove && (rail->second.signals & heads) != 0) return false;
	return set_position(next_td, exit_level);
}

struct SignalTrackHelperParamsBase {};

struct SignalTrackHelperBuildParams : public SignalTrackHelperParamsBase {
	SignalType sigtype;      ///< default signal type
	SignalVariant sigvar;    ///< signal variant to build
	uint8_t signal_style;    ///< default signal style
	bool mode;               ///< true = override signal/semaphore, or pre/exit/combo signal (CTRL-toggle)
};

struct SignalTrackHelperRemoveParams : public SignalTrackHelperParamsBase {
	RemoveSignalFlags remove_flags;
};

/**
 * Build many signals by dragging; AutoSignals
 * @param flags operation to perform
 * @param tile start tile of drag
 * @param end_tile end tile of drag
 * @param track track-orientation
 * @param remove remove signals?
 * @param drag_flags signal drag flags
 * @param signal_density user defined signals_density
 * @param subcommand_params SignalTrackHelperBuildParams for build, SignalTrackHelperRemoveParams for remove
 * @return the cost of this operation or an error
 */
static CommandCost CmdSignalTrackHelper(DoCommandFlags flags, TileIndex tile, TileIndex end_tile, Track track, bool remove, SignalDragFlags drag_flags, uint8_t signal_density, SignalTrackHelperParamsBase &subcommand_params, int16_t level = INT16_MIN, bool convert = false)
{
	CommandCost total_cost(ExpensesType::Construction);

	if (end_tile >= Map::Size() || !ValParamTrackOrientation(track)) return CMD_ERROR;
	if (signal_density == 0 || signal_density > MAX_SIGNAL_DRAG_DISTANCE) return CMD_ERROR;

	if (!remove) {
		auto &params = static_cast<SignalTrackHelperBuildParams &>(subcommand_params);
		if (params.sigtype >= SignalType::End || params.sigvar >= SignalVariant::End) return CMD_ERROR;
	}

	const bool buried_start = level != INT16_MIN;
	const auto first_buried = buried_start ? FindBuriedTile(level, tile) : _buried_tracks.end();
	if (buried_start ? first_buried == _buried_tracks.end() : !IsPlainRailTile(tile)) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);

	/* for vertical/horizontal tracks, double the given signals density
	 * since the original amount will be too dense (shorter tracks) */
	signal_density *= 2;

	Trackdir trackdir = TrackToTrackdir(track);
	CommandCost ret = ValidateAutoDrag(&trackdir, tile, end_tile);
	if (ret.Failed()) return ret;

	track = TrackdirToTrack(trackdir); // trackdir might have changed, keep track in sync
	/* Must start on a valid track to be able to avoid loops. */
	if (buried_start ? !GetBuriedRailStep(first_buried->second, level, trackdir) :
			!HasTrack(TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0)), track)) return CMD_ERROR;

	uint8_t signals = 0;
	/* copy the signal-style of the first rail-piece if existing */
	if (!remove) {
		auto &params = static_cast<SignalTrackHelperBuildParams &>(subcommand_params);

		if (buried_start) {
			const auto &rail = first_buried->second;
			const bool forward = HasBit(rail.signals, trackdir);
			const bool backward = HasBit(rail.signals, ReverseTrackdir(trackdir));
			signals = backward ? SignalAgainstTrackdir(trackdir) : SignalAlongTrackdir(trackdir);
			if (!convert && (forward || backward)) {
				params.sigtype = HasBit(rail.one_way, track) ? SignalType::PathOneWay : SignalType::Path;
				params.sigvar = HasBit(rail.semaphore, track) ? SignalVariant::Semaphore : SignalVariant::Electric;
				params.signal_style = rail.signal_styles[track];
			}
		} else if (HasSignalOnTrack(tile, track)) {
			signals = GetPresentSignals(tile) & SignalOnTrack(track);
			assert(signals != 0);

			/* copy signal/semaphores style (independent of CTRL) */
			params.sigvar = GetSignalVariant(tile, track);

			params.sigtype = GetSignalType(tile, track);
			/* Don't but copy entry or exit-signal type */
			if (params.sigtype == SignalType::Entry || params.sigtype == SignalType::Exit) params.sigtype = SignalType::Block;

			params.signal_style = GetSignalStyle(tile, track);
		} else { // no signals exist, drag a two-way signal stretch
			signals = IsPbsSignal(params.sigtype) ? SignalAlongTrackdir(trackdir) : SignalOnTrack(track);
		}
	}

	uint8_t signal_dir = 0;
	if (signals & SignalAlongTrackdir(trackdir))   SetBit(signal_dir, 0);
	if (signals & SignalAgainstTrackdir(trackdir)) SetBit(signal_dir, 1);

	/* signal_ctr         - amount of tiles already processed
	 * last_used_ctr      - amount of tiles before previously placed signal
	 * signals_density    - setting to put signal on every Nth tile (double space on |, -- tracks)
	 * last_suitable_ctr  - amount of tiles before last possible signal place
	 * last_suitable_tile - last tile where it is possible to place a signal
	 * last_suitable_trackdir - trackdir of the last tile
	 **********
	 * trackdir   - trackdir to build with autorail
	 * semaphores - semaphores or signals
	 * signals    - is there a signal/semaphore on the first tile, copy its style (two-way/single-way)
	 *              and convert all others to semaphore/signal
	 * remove     - 1 remove signals, 0 build signals */
	int signal_ctr = 0;
	int last_used_ctr = INT_MIN; // initially INT_MIN to force building/removing at the first tile
	int last_suitable_ctr = 0;
	TileIndex last_suitable_tile = INVALID_TILE;
	Trackdir last_suitable_trackdir = INVALID_TRACKDIR;
	int16_t last_suitable_level = INT16_MIN;
	CommandCost last_error = CMD_ERROR;
	bool had_success = false;
	std::vector<TileIndex> tunnel_bridge_blacklist;
	const bool allow_buried = remove || [&] {
		const auto type = static_cast<const SignalTrackHelperBuildParams &>(subcommand_params).sigtype;
		return type == SignalType::Path || type == SignalType::PathOneWay;
	}();

	/* Installing a buried signal can open a laid tunnel. Discover the walk
	 * before editing so the same positions are used in test and execution. */
	const bool autofill = HasFlag(drag_flags, SignalDragFlags::Autofill);
	std::vector<std::tuple<TileIndex, Trackdir, int16_t, int>> autofill_path;
	if (autofill) {
		std::set<std::tuple<TileIndex, Trackdir, int16_t>> visited;
		auto next_tile = tile;
		auto next_td = trackdir;
		auto next_level = level;
		int distance = 0;
		do {
			if (!visited.emplace(next_tile, next_td, next_level).second) break;
			autofill_path.emplace_back(next_tile, next_td, next_level, distance);
		} while (CheckSignalAutoFill(next_tile, next_td, next_level, distance, remove, HasFlag(drag_flags, SignalDragFlags::SkipOverStations), allow_buried));
	}

	auto build_signal = [&](TileIndex tile, Trackdir trackdir, int16_t at_level, bool test_only, bool skip_existing_signals) -> CommandCost {
		DoCommandFlags do_flags = test_only ? DoCommandFlags{flags}.Reset(DoCommandFlag::Execute) : flags;
		const auto track = TrackdirToTrack(trackdir);
		if (at_level != INT16_MIN) {
			const auto rail = FindBuriedTile(at_level, tile);
			if (rail == _buried_tracks.end() || rail->second.portal_mouth || rail->second.HasFacility()) return CMD_ERROR;
			if (remove) {
				const auto &params = static_cast<const SignalTrackHelperRemoveParams &>(subcommand_params);
				if (HasFlag(params.remove_flags, RemoveSignalFlags::NoRemoveRestricted) && GetBuriedSignalProgram(rail->second, track) != nullptr) return CommandCost(STR_ERROR_RESTRICTED_SIGNAL);
				return CmdBuriedSignalImpl(do_flags, tile, tile, at_level, track, to_underlying(SignalType::Path), 0, signal_density / 2, true, 0, false, {}, trackdir, BuildSignalFlags::None, params.remove_flags);
			}
			if (skip_existing_signals && !convert && (rail->second.signals & TrackToTrackdirBits(track)) != 0) return CommandCost();
			const auto &params = static_cast<const SignalTrackHelperBuildParams &>(subcommand_params);
			const auto facing = HasBit(signal_dir, 1) ? ReverseTrackdir(trackdir) : trackdir;
			return CmdBuriedSignalImpl(do_flags, tile, tile, at_level, track, to_underlying(params.sigtype), to_underlying(params.sigvar), signal_density / 2, false, params.signal_style, convert, {}, facing, params.mode ? BuildSignalFlags::CtrlPressed : BuildSignalFlags::None, RemoveSignalFlags::None);
		}

		/* Pick the correct orientation for the track direction */
		uint8_t signals = 0;
		if (HasBit(signal_dir, 0)) signals |= SignalAlongTrackdir(trackdir);
		if (HasBit(signal_dir, 1)) signals |= SignalAgainstTrackdir(trackdir);

		CommandCost ret;
		if (remove) {
			auto &params = static_cast<SignalTrackHelperRemoveParams &>(subcommand_params);
			ret = Command<Commands::RemoveSignal>::Do(do_flags, tile, TrackdirToTrack(trackdir), params.remove_flags);
		} else {
			auto &params = static_cast<SignalTrackHelperBuildParams &>(subcommand_params);
			if (convert && (!IsPlainRailTile(tile) || !HasSignalOnTrack(tile, track))) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
			BuildSignalFlags build_flags{};
			if (skip_existing_signals) build_flags |= BuildSignalFlags::SkipExisting;
			if (params.mode) build_flags |= BuildSignalFlags::CtrlPressed;
			ret = Command<Commands::BuildSignal>::Do(do_flags, tile, TrackdirToTrack(trackdir), params.sigtype, params.sigvar, params.signal_style,
					Clamp<uint8_t>(signal_density / 2, 1, 16), build_flags, SCG_CURRENT_GROUP, 0, signals);
		}
		if (!test_only && ret.Succeeded() && IsTileType(tile, TileType::TunnelBridge) && GetTunnelBridgeDirection(tile) == TrackdirToExitdir(trackdir)) {
			/* Blacklist far end of tunnel if we just actioned the near end */
			tunnel_bridge_blacklist.push_back(GetOtherTunnelBridgeEnd(tile));
		}
		return ret;
	};

	for (size_t i = 0;;) {
		bool tile_ok = true;
		if (level == INT16_MIN && IsTileType(tile, TileType::TunnelBridge)) {
			if (container_unordered_remove(tunnel_bridge_blacklist, tile) > 0) {
				/* This tile is blacklisted, skip tile and remove from blacklist.
				 * Mark last used counter as current tile.
				 */
				tile_ok = false;
				last_used_ctr = signal_ctr;
				last_suitable_tile = INVALID_TILE;
			}
		}

		/* only build/remove signals with the specified density */
		bool skipped_tunnel_bridge = false;
		auto check_skip_tunnel_bridge = [&]() -> bool {
			skipped_tunnel_bridge = level == INT16_MIN && IsTileType(tile, TileType::TunnelBridge);
			return skipped_tunnel_bridge;
		};
		if (tile_ok && (remove || HasFlag(drag_flags, SignalDragFlags::MinimiseGaps) || signal_ctr % signal_density == 0 || check_skip_tunnel_bridge())) {
			/* Test tiles in between for suitability as well if minimising gaps. */
			bool test_only = !remove && (HasFlag(drag_flags, SignalDragFlags::MinimiseGaps) || skipped_tunnel_bridge) && signal_ctr < (last_used_ctr + signal_density);
			CommandCost ret = build_signal(tile, trackdir, level, test_only, signal_ctr == 0);

			if (ret.Succeeded()) {
				/* Remember last track piece where we can place a signal. */
				last_suitable_ctr = signal_ctr;
				last_suitable_tile = tile;
				last_suitable_trackdir = trackdir;
				last_suitable_level = level;
			} else if (ret.GetErrorMessage() == STR_ERROR_RESTRICTED_SIGNAL) {
				last_error = ret;
				break;
			} else if (!test_only && last_suitable_tile != INVALID_TILE && ret.GetErrorMessage() != STR_ERROR_CANNOT_MODIFY_TRACK_TRAIN_APPROACHING) {
				/* If a signal can't be placed, place it at the last possible position. */
				ret = build_signal(last_suitable_tile, last_suitable_trackdir, last_suitable_level, false, false);
			}

			/* Collect cost. */
			if (!test_only) {
				/* Be user-friendly and try placing signals as much as possible */
				if (ret.Succeeded()) {
					had_success = true;
					total_cost.AddCost(ret.GetCost());
					last_used_ctr = last_suitable_ctr;
					last_suitable_tile = INVALID_TILE;
				} else {
					/* The "No railway" error is the least important one. */
					if (ret.GetErrorMessage() != STR_ERROR_THERE_IS_NO_RAILROAD_TRACK ||
							last_error.GetErrorMessage() == INVALID_STRING_ID) {
						last_error = ret;
					}
				}
			}
		}

		if (autofill) {
			if (++i == autofill_path.size()) break;
			std::tie(tile, trackdir, level, signal_ctr) = autofill_path[i];
		} else {
			if (tile == end_tile) break;

			tile += ToTileIndexDiff(_trackdelta[trackdir]);
			signal_ctr++;

			/* toggle railbit for the non-diagonal tracks (|, -- tracks) */
			if (IsDiagonalTrackdir(trackdir)) {
				signal_ctr++;
			} else {
				trackdir = GetOtherTrackdir(trackdir);
			}
		}
	}

	return had_success ? total_cost : last_error;
}

static CommandCost CmdBuriedSignalTrack(DoCommandFlags flags, TileIndex start, TileIndex end, int16_t level, Track track,
		SignalType type, SignalVariant variant, uint8_t spacing, bool remove, uint8_t style, bool convert, SignalDragFlags drag_flags, RemoveSignalFlags remove_flags)
{
	if (remove) {
		SignalTrackHelperRemoveParams params{{}, remove_flags};
		return CmdSignalTrackHelper(flags, start, end, track, true, drag_flags, 1, params, level);
	}
	SignalTrackHelperBuildParams params{{}, type, variant, style, false};
	return CmdSignalTrackHelper(flags, start, end, track, false, drag_flags, spacing, params, level, convert);
}

/**
 * Build signals on a stretch of track.
 * Stub for the unified signal builder/remover
 * @param flags operation to perform
 * @param tile start tile of drag
 * @param end_tile end tile of drag
 * @param track track-orientation
 * @param sigtype default signal type
 * @param sigvar signal variant to build
 * @param signal_style default signal style
 * @param mode true = override signal/semaphore, or pre/exit/combo signal (CTRL-toggle)
 * @param drag_flags signal drag flags
 * @param signal_density user defined signals_density
 * @return the cost of this operation or an error
 * @see CmdSignalTrackHelper
 */
CommandCost CmdBuildSignalTrack(DoCommandFlags flags, TileIndex tile, TileIndex end_tile, Track track, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style, bool mode, SignalDragFlags drag_flags, uint8_t signal_density)
{
	SignalTrackHelperBuildParams params{ {}, sigtype, sigvar, signal_style, mode };
	return CmdSignalTrackHelper(flags, tile, end_tile, track, false, drag_flags, signal_density, params);
}

/**
 * Remove signals
 * @param flags operation to perform
 * @param tile coordinates where signal is being deleted from
 * @param track track-orientation
 * @param remove_flags Remove flags
 * @return the cost of this operation or an error
 */
CommandCost CmdRemoveSingleSignal(DoCommandFlags flags, TileIndex tile, Track track, RemoveSignalFlags remove_flags)
{
	Money cost = _price[Price::ClearSignals];

	if (IsTileType(tile, TileType::TunnelBridge)) {
		if (GetTunnelBridgeTransportType(tile) != TransportType::Rail) return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
		if (!ValParamTrackOrientation(track) || !IsTrackAcrossTunnelBridge(tile, track)) {
			return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
		}
		if (!IsTunnelBridgeWithSignalSimulation(tile)) return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
		TileIndex end = GetOtherTunnelBridgeEnd(tile);
		if (HasFlag(remove_flags, RemoveSignalFlags::NoRemoveRestricted) && (IsTunnelBridgeRestrictedSignal(tile) || IsTunnelBridgeRestrictedSignal(end))) return CommandCost(STR_ERROR_RESTRICTED_SIGNAL);
		CommandCost ret = TunnelBridgeIsFree(tile, end, nullptr, TBIFM_ACROSS_ONLY);
		if (ret.Failed()) return ret;

		cost *= GetTunnelBridgeSignalSimulationSignalCount(tile, end);
	} else {
		if (!ValParamTrackOrientation(track) || !HasTrack(GetSignallableTrackBits(tile), track)) {
			return CommandCost(STR_ERROR_THERE_IS_NO_RAILROAD_TRACK);
		}
		if (!HasSignalOnTrack(tile, track)) {
			return CommandCost(STR_ERROR_THERE_ARE_NO_SIGNALS);
		}
		if (HasFlag(remove_flags, RemoveSignalFlags::NoRemoveRestricted) && GetExistingTraceRestrictProgram(tile, track) != nullptr) return CommandCost(STR_ERROR_RESTRICTED_SIGNAL);
	}

	/* Only water can remove signals from anyone */
	if (_current_company != OWNER_WATER) {
		CommandCost ret = CheckTileOwnership(tile);
		if (ret.Failed()) return ret;
	}

	if (IsTunnelBridgeWithSignalSimulation(tile)) { // handle tunnel/bridge signals.
		TileIndex end = GetOtherTunnelBridgeEnd(tile);
		std::vector<Train *> re_reserve_trains;
		for (TileIndex t : { tile, end }) {
			if (HasAcrossTunnelBridgeReservation(t)) {
				Train *v = GetTrainForReservation(t, FindFirstTrack(GetAcrossTunnelBridgeReservationTrackBits(t)));
				if (v != nullptr) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
					if (ret.Failed()) return ret;
					if (flags.Test(DoCommandFlag::Execute)) {
						FreeTrainTrackReservation(v);
						re_reserve_trains.push_back(v);
					}
				}
			}
		}
		if (flags.Test(DoCommandFlag::Execute)) {
			Track end_track = FindFirstTrack(GetAcrossTunnelBridgeTrackBits(end));
			Company *c = Company::Get(GetTileOwner(tile));
			c->infrastructure.signal -= GetTunnelBridgeSignalSimulationSignalCount(tile, end);
			TraceRestrictNotifySignalRemoval(tile, track);
			TraceRestrictNotifySignalRemoval(end, end_track);
			ClearBridgeTunnelSignalSimulation(end, tile);
			ClearBridgeTunnelSignalSimulation(tile, end);
			SetTunnelBridgeSignalStyle(tile, 0);
			SetTunnelBridgeSignalStyle(end, 0);
			MarkBridgeOrTunnelDirty(tile, end);
			AddSideToSignalBuffer(tile, DiagDirection::Invalid, GetTileOwner(tile));
			AddSideToSignalBuffer(end, DiagDirection::Invalid, GetTileOwner(tile));
			YapfNotifyTrackLayoutChange(tile, track);
			YapfNotifyTrackLayoutChange(end, end_track);
			AutoYieldSignalChanged(tile, track);
			AutoYieldSignalChanged(end, end_track);
			DirtyCompanyInfrastructureWindows(GetTileOwner(tile));
			for (Train *v : re_reserve_trains) {
				ReReserveTrainPath(v);
			}
		}
		return CommandCost(ExpensesType::Construction, cost);
	}

	Train *v = nullptr;
	if (HasReservedTracks(tile, TrackToTrackBits(track))) {
		v = GetTrainForReservation(tile, track);
	}
	if (v != nullptr) {
		CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
		if (ret.Failed()) return ret;
	}

	/* Do it? */
	if (flags.Test(DoCommandFlag::Execute)) {
		Company::Get(GetTileOwner(tile))->infrastructure.signal -= CountBits(GetPresentSignals(tile));
		CheckRemoveSignal(tile, track);
		SetPresentSignals(tile, GetPresentSignals(tile) & ~SignalOnTrack(track));
		Company::Get(GetTileOwner(tile))->infrastructure.signal += CountBits(GetPresentSignals(tile));
		DirtyCompanyInfrastructureWindows(GetTileOwner(tile));
		TraceRestrictNotifySignalRemoval(tile, track);

		/* removed last signal from tile? */
		if (GetPresentSignals(tile) == 0) {
			SetSignalStates(tile, 0);
			SetHasSignals(tile, false);
			SetSignalVariant(tile, INVALID_TRACK, SignalVariant::Electric); // remove any possible semaphores
		}

		AddTrackToSignalBuffer(tile, track, GetTileOwner(tile));
		YapfNotifyTrackLayoutChange(tile, track);
		AutoYieldSignalChanged(tile, track);
		if (v != nullptr && !(v->track & TRACK_BIT_WORMHOLE && IsTunnelBridgeWithSignalSimulation(v->tile))) {
			TryPathReserve(v, false);
		}

		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}

	return CommandCost(ExpensesType::Construction, cost);
}

/**
 * Remove signals on a stretch of track.
 * Stub for the unified signal builder/remover
 * @param flags operation to perform
 * @param tile start tile of drag
 * @param end_tile end tile of drag
 * @param track track-orientation
 * @param drag_flags signal drag flags
 * @param remove_flags remove signal flags
 * @return the cost of this operation or an error
 * @see CmdSignalTrackHelper
 */
CommandCost CmdRemoveSignalTrack(DoCommandFlags flags, TileIndex tile, TileIndex end_tile, Track track, SignalDragFlags drag_flags, RemoveSignalFlags remove_flags)
{
	SignalTrackHelperRemoveParams params{ {}, remove_flags };
	return CmdSignalTrackHelper(flags, tile, end_tile, track, true, drag_flags, 1, params);
}

/** Update power of train under which is the railtype being converted */
static void UpdateTrainPowerProcAcrossTunnelBridge(const Train *t, TrainList &affected_trains, TrackBits test_track_bits)
{
	if (IsTrainInUndergroundLayer(t)) return;
	TrackBits vehicle_track = t->track;
	if (!(vehicle_track & TRACK_BIT_WORMHOLE) && !(test_track_bits & vehicle_track)) return;

	include(affected_trains, t->First());
}

/** Update power of train under which is the railtype being converted */
static void UpdateTrainPowerProcOnTrackBits(const Train *t, TrainList &affected_trains, TrackBits test_track_bits)
{
	if (IsTrainInUndergroundLayer(t)) return;
	if (!(test_track_bits & t->track)) return;

	include(affected_trains, t->First());
}

CommandCost EnsureNoIncompatibleRailtypeTrainOnGround(const TileIndex tile, const RailType type)
{
	const int max_z = GetTileMaxPixelZ(tile);
	for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(t)) continue;
		if (t->z_pos > max_z) continue;
		if (t->First()->compatible_railtypes.Test(type)) continue;

		return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}
	return CommandCost();
}

CommandCost EnsureNoIncompatibleRailtypeTrainOnTrackBits(const TileIndex tile, const TrackBits track_bits, const RailType type)
{
	for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (IsTrainInUndergroundLayer(t)) continue;
		TrackBits rail_bits = track_bits;
		if (t->First()->compatible_railtypes.Test(type)) continue;
		if (rail_bits & TRACK_BIT_WORMHOLE) {
			if (t->track & TRACK_BIT_WORMHOLE) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			rail_bits &= ~TRACK_BIT_WORMHOLE;
		} else if (t->track & TRACK_BIT_WORMHOLE) {
			continue;
		}
		if ((t->track != rail_bits) && !TracksOverlap(t->track | rail_bits)) continue;

		return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}
	return CommandCost();
}

static bool ShouldConvertRailType(RailType from, RailType to)
{
	return from != to && !(_settings_game.vehicle.disable_elrails && to == RAILTYPE_RAIL && from == RAILTYPE_ELECTRIC);
}

/** Can a train go on when the track that it is on, or that it has planned to use, becomes another kind? */
static bool CanTrainUseConvertedRail(const Train *v, RailType from_type, RailType to_type)
{
	if (!v->compatible_railtypes.Test(to_type) || !HasPowerOnRail(v->railtypes, to_type)) return false;
	/* It has planned its braking for the speed limit of the old track. */
	return _settings_game.vehicle.train_braking_model != TBM_REALISTIC || (uint)(GetRailTypeInfo(from_type)->max_speed - 1) <= (uint)(GetRailTypeInfo(to_type)->max_speed - 1);
}

/** A layered train must keep both its booked path and the compatible continuation it will reserve next. Rails that it can use as well do not take them away. */
static CommandCost CheckBuriedRailConversionOccupancy(TileIndex tile, int floor, TrackBits bits, RailType from_type, RailType to_type)
{
	for (const auto &[id, claim] : GetExtraplanarReservations().Claims()) {
		if (std::none_of(claim.route.begin() + claim.first, claim.route.end(), [&](const auto &step) {
			return step.tile == tile && std::min(step.entry_level, step.exit_level) == floor && HasBit(bits, TrackdirToTrack(step.direction));
		})) continue;
		const Train *v = Train::GetIfValid(id);
		if (v == nullptr || !CanTrainUseConvertedRail(v, from_type, to_type)) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
	}
	return CommandCost();
}

/** The trains in a depot below the ground. They have booked nothing, so no claim names them. */
static TrainList TrainsInBuriedDepot(TileIndex tile, int floor)
{
	TrainList trains;
	for (Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
		if (part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && part->z_pos == floor * static_cast<int>(TILE_HEIGHT)) include(trains, part->First());
	}
	return trains;
}

/**
 * Handle a layered piece, or remap a native span's selected interior to its mouth.
 * @param[in,out] affected_trains Gets the trains that stand in a depot whose track becomes another kind.
 */
static std::optional<CommandCost> ConvertSelectedLayeredRail(DoCommandFlags flags, TileIndex &tile, Track &track, RailType to_type, int16_t level, TrainList &affected_trains)
{
	const bool surface = IsSurfaceTileVisibleAtLevel(tile, level);
	const auto mouth = surface ? _unfinished_portals.find(tile) : _unfinished_portals.end();
	if (surface && mouth == _unfinished_portals.end()) return std::nullopt;
	const int floor = surface ? GetTileZ(tile) : GetUndergroundViewFloor(level, tile);
	auto buried = surface ? _buried_tracks.find({floor, tile}) : FindBuriedRailOnCut(floor, tile);
	BuriedTrack *rail = buried == _buried_tracks.end() ? nullptr : &buried->second;
	const CommandCost no_track(STR_ERROR_NO_SUITABLE_RAILROAD_TRACK);
	TrackBits bits;
	if (surface) {
		if (!IsTileType(tile, TileType::Object) || !IsObjectType(tile, OBJECT_OWNED_LAND)) return CMD_ERROR;
		const auto dir = GetInclinedSlopeDirection(GetTileSlope(tile));
		if (dir == DiagDirection::Invalid) return CMD_ERROR;
		bits = TrackToTrackBits(DiagDirToDiagTrack(dir));
		if (track != INVALID_TRACK && !HasBit(bits, track)) return no_track;
		/* A signal record may accompany this mouth. Don't touch a crossing,
		 * station, lower ramp, or a piece owned by a different company. */
		if (rail != nullptr && (rail->level != floor || rail->owner != GetTileOwner(tile).base() || rail->label != mouth->second ||
				rail->bits != bits || rail->uphill != DiagDirection::Invalid || rail->HasFacility())) rail = nullptr;
	} else {
		if (rail == nullptr || rail->bits == 0 || (track != INVALID_TRACK && !HasBit(rail->bits, track))) return no_track;
		bits = static_cast<TrackBits>(rail->bits);
		if (const TileIndex portal = FindLaidTunnelAt(tile, rail->level); portal != INVALID_TILE) {
			tile = portal;
			if (track != INVALID_TRACK) track = DiagDirToDiagTrack(GetTunnelBridgeDirection(portal));
			return std::nullopt;
		}
		/* A buried record has a single type. A track drag cannot retag its
		 * unselected tracks; the area tool can select the complete record. */
		if (track != INVALID_TRACK && bits != TrackToTrackBits(track)) return no_track;
	}

	const auto from_type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(surface ? mouth->second : rail->label));
	if (from_type == INVALID_RAILTYPE) return CMD_ERROR;
	if (!ShouldConvertRailType(from_type, to_type)) return no_track;
	const Owner owner = surface ? GetTileOwner(tile) : Owner{rail->owner};
	if (auto ret = CheckOwnership(owner, tile); ret.Failed()) return ret;
	const int physical_floor = surface ? floor : rail->level;
	if (auto ret = CheckBuriedRailConversionOccupancy(tile, physical_floor, bits, from_type, to_type); ret.Failed()) return ret;
	const DepotID depot = rail != nullptr && rail->IsDepot() ? DepotID{rail->depot} : DepotID::Invalid();
	if (depot != DepotID::Invalid()) {
		/* As on the surface: from rails to wires and back everything may stay inside. For any other kind of track nothing may stand there that could not use it. */
		const TrainList inside = TrainsInBuriedDepot(tile, physical_floor);
		if (!IsCompatibleRail(from_type, to_type) && std::ranges::any_of(inside, [to_type](const Train *v) { return !v->compatible_railtypes.Test(to_type); })) return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
		if (flags.Test(DoCommandFlag::Execute)) for (Train *v : inside) include(affected_trains, v);
	}
	if (surface) {
		for (const Train *part : VehiclesOnTile<VehicleType::Train>(tile)) {
			if (TileVirtXY(part->x_pos, part->y_pos) == tile && part->z_pos == floor * int(TILE_HEIGHT) && !CanTrainUseConvertedRail(part->Primary(), from_type, to_type)) {
				return CommandCost(STR_ERROR_TRAIN_IN_THE_WAY);
			}
		}
	}
	if (flags.Test(DoCommandFlag::Execute)) {
		const auto label = FlattenNewGRFLabel(GetRailTypeInfo(to_type)->label);
		if (surface) mouth->second = label;
		if (rail != nullptr) rail->label = label;
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE, 0, physical_floor);
		if (depot != DepotID::Invalid()) {
			InvalidateWindowData(WindowClass::VehicleDepot, BuriedDepotWindowNumber(depot));
			InvalidateWindowData(WindowClass::BuildVehicle, BuriedDepotWindowNumber(depot));
		}
	}
	return CommandCost(ExpensesType::Construction, CountBits(bits) * RailConvertCost(from_type, to_type));
}

/** A line of track below ground from one mouth to another. */
struct PassageBelowGround {
	TileIndex other; ///< The mouth at its other end.
	std::vector<BuriedTrack *> pieces; ///< What lies between them.
};

/**
 * Follow the track below ground from a mouth to the one where it comes out again. The kind of the track makes no difference, for it may have changed on a part of the way only.
 * @param mouth The mouth to begin at.
 * @return The line, if there is one and it has no junction and no depot in it.
 */
static std::optional<PassageBelowGround> FollowPassageBelowGround(TileIndex mouth)
{
	DiagDirection travel = GetInclinedSlopeDirection(GetTileSlope(mouth));
	if (travel == DiagDirection::Invalid) return std::nullopt;
	int level = GetTileZ(mouth);
	PassageBelowGround line{};
	std::set<const BuriedTrack *> seen;
	TileIndex tile = mouth;
	for (uint steps = 0; steps < UINT16_MAX; steps++) {
		tile = TileAddByDiagDir(tile, travel);
		if (!IsValidTile(tile)) return std::nullopt;
		if (_unfinished_portals.contains(tile) && GetTileZ(tile) == level && GetInclinedSlopeDirection(GetTileSlope(tile)) == ReverseDiagDir(travel)) {
			if (tile == mouth || line.pieces.empty()) return std::nullopt;
			line.other = tile;
			return line;
		}
		const auto it = FindBuriedTile(level, tile);
		if (it == _buried_tracks.end()) return std::nullopt;
		BuriedTrack &rail = it->second;
		int leaves_at = rail.level;
		if (rail.uphill != DiagDirection::Invalid) {
			const bool up = travel == rail.uphill;
			if ((!up && travel != ReverseDiagDir(rail.uphill)) || level != rail.level + (up ? 0 : 1)) return std::nullopt;
			if (up) leaves_at++;
		} else if (level != rail.level) {
			return std::nullopt;
		}
		const auto bits = static_cast<TrackBits>(rail.bits);
		const TrackBits on = bits & DiagdirReachesTracks(travel);
		if (rail.IsDepot() || !HasExactlyOneBit(on)) return std::nullopt;
		travel = TrackdirToExitdir(TrackEnterdirToTrackdir(FindFirstTrack(on), travel));
		if (!HasExactlyOneBit(bits & DiagdirReachesTracks(ReverseDiagDir(travel)))) return std::nullopt;
		level = leaves_at;
		if (seen.insert(&rail).second) line.pieces.push_back(&rail);
	}
	return std::nullopt;
}

/**
 * Convert a whole passage below ground from one of its mouths, as a tunnel of the original game is converted as a whole. If only its mouths changed,
 * a train that needs the new kind of track would drive in and be stuck there. A passage with a junction is a railway of its own: that is converted
 * piece by piece in the view below ground.
 * @param flags What to do.
 * @param mouth The mouth that was chosen.
 * @param to_type The new kind of track.
 * @param[in,out] done The mouths that need no other look: both ends of this passage are added.
 * @param[in,out] crossed The pieces that need no other look: another passage may cross this one, and its price counts once.
 * @return Nothing if this is no such passage, else the cost or an error. Either all of it is converted, or nothing.
 */
static std::optional<CommandCost> ConvertPassageBelowGround(DoCommandFlags flags, TileIndex mouth, RailType to_type, std::set<TileIndex> &done, std::set<const BuriedTrack *> &crossed)
{
	auto line = FollowPassageBelowGround(mouth);
	if (!line.has_value()) return std::nullopt;
	/* Where another line crosses this one, its track would change as well. */
	for (const BuriedTrack *rail : line->pieces) {
		const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail->label));
		if (type == INVALID_RAILTYPE || (!HasExactlyOneBit(static_cast<TrackBits>(rail->bits)) && !IsCompatibleRail(type, to_type))) return std::nullopt;
	}

	const auto convert = [&](DoCommandFlags what) -> CommandCost {
		CommandCost cost(ExpensesType::Construction);
		bool changes = false;
		TrainList in_depots; // Stays empty, for there is no depot in a passage.
		for (TileIndex tile : {mouth, line->other}) {
			Track track = INVALID_TRACK;
			const auto ret = ConvertSelectedLayeredRail(what, tile, track, to_type, INT16_MIN, in_depots);
			if (!ret.has_value()) return CMD_ERROR;
			if (ret->Failed()) {
				if (ret->GetErrorMessage() == STR_ERROR_NO_SUITABLE_RAILROAD_TRACK) continue; // It is of that kind already.
				return *ret;
			}
			cost.AddCost(ret->GetCost());
			changes = true;
		}
		for (BuriedTrack *rail : line->pieces) {
			const RailType from_type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail->label));
			if (!ShouldConvertRailType(from_type, to_type)) continue;
			const auto bits = static_cast<TrackBits>(rail->bits);
			if (auto ret = CheckOwnership(Owner{rail->owner}, rail->tile); ret.Failed()) return ret;
			if (auto ret = CheckBuriedRailConversionOccupancy(rail->tile, rail->level, bits, from_type, to_type); ret.Failed()) return ret;
			cost.AddCost(CountBits(bits) * RailConvertCost(from_type, to_type));
			changes = true;
			if (what.Test(DoCommandFlag::Execute)) {
				rail->label = FlattenNewGRFLabel(GetRailTypeInfo(to_type)->label);
				MarkTileDirtyByTile(rail->tile, VMDF_NOT_MAP_MODE, 0, rail->level);
			}
		}
		return changes ? cost : CommandCost(STR_ERROR_NO_SUITABLE_RAILROAD_TRACK);
	};

	done.insert(mouth);
	done.insert(line->other);
	std::erase_if(line->pieces, [&](const BuriedTrack *rail) { return crossed.contains(rail); });
	/* All or nothing: look at the whole of it before anything changes. */
	DoCommandFlags look = flags;
	look.Reset(DoCommandFlag::Execute);
	CommandCost cost = convert(look);
	if (cost.Failed()) return cost;
	crossed.insert(line->pieces.begin(), line->pieces.end());
	return flags.Test(DoCommandFlag::Execute) ? convert(flags) : cost;
}

/** The track below ground has changed: an engine there can have power now that had none, or the other way round. */
static void IncludeTrainsBelowGround(TrainList &trains)
{
	for (const auto &[id, claim] : GetExtraplanarReservations().Claims()) {
		if (Train *v = Train::GetIfValid(id); v != nullptr) include(trains, v->First());
	}
}

/** Collect only the exact physical records mirrored by a native span. */
static CommandCost CollectLaidRailMirrors(TileIndex tile, std::vector<BuriedTrack *> &mirrors, RailType to_type)
{
	if (!IsTunnel(tile)) return CommandCost();
	const Tunnel &span = *Tunnel::GetByTile(tile);
	const auto &path = span.laid_route;
	if (!span.route_levels.empty() && span.route_levels.size() != path.size() + 1) return CMD_ERROR;
	for (size_t i = 0; i < path.size(); ++i) {
		const TileIndex here = path[i];
		const auto enter = DiagdirBetweenTiles(i == 0 ? span.tile_n : path[i - 1], here);
		const auto leave = DiagdirBetweenTiles(here, i + 1 == path.size() ? span.tile_s : path[i + 1]);
		if (enter == DiagDirection::Invalid || leave == DiagDirection::Invalid) return CMD_ERROR;
		const auto bits = static_cast<TrackBits>(DiagdirReachesTracks(enter) & DiagdirReachesTracks(ReverseDiagDir(leave)));
		const int entry_level = span.route_levels.empty() ? span.height : span.route_levels[i];
		const int exit_level = span.route_levels.empty() ? span.height : span.route_levels[i + 1];
		const int floor = std::min(entry_level, exit_level);
		const auto uphill = entry_level == exit_level ? DiagDirection::Invalid : entry_level < exit_level ? leave : ReverseDiagDir(enter);
		const auto rail = _buried_tracks.find({floor, here});
		if (!HasExactlyOneBit(bits) || abs(entry_level - exit_level) > 1 || rail == _buried_tracks.end() ||
				rail->second.level != floor || rail->second.tile != here || rail->second.owner != GetTileOwner(tile).base() ||
				rail->second.bits != bits || rail->second.uphill != uphill) return CMD_ERROR;
		if (auto ret = CheckBuriedRailConversionOccupancy(here, floor, bits, GetRailType(tile), to_type); ret.Failed()) return ret;
		mirrors.push_back(&rail->second);
	}
	return CommandCost();
}

static void ConvertLaidRailMirrors(const std::vector<BuriedTrack *> &mirrors, RailType type)
{
	const auto label = FlattenNewGRFLabel(GetRailTypeInfo(type)->label);
	for (BuriedTrack *rail : mirrors) {
		rail->label = label;
		MarkTileDirtyByTile(rail->tile, VMDF_NOT_MAP_MODE, 0, rail->level);
	}
}

/**
 * Convert one rail type to the other. You can convert normal rail to
 * monorail/maglev easily or vice-versa.
 * @param flags operation to perform
 * @param tile end tile of rail conversion drag
 * @param area_start start tile of drag
 * @param totype new railtype to convert to.
 * @param diagonal build diagonally or not.
 * @param level The selected cut plane, or INT16_MIN in the ground view.
 * @return the cost of this operation or an error
 */
static CommandCost ConvertRailArea(DoCommandFlags flags, TileIndex tile, TileIndex area_start, RailType totype, bool diagonal, int16_t level)
{
	TileIndex area_end = tile;

	if (!ValParamRailType(totype)) return CMD_ERROR;
	if (area_start >= Map::Size()) return CMD_ERROR;

	TrainList affected_trains;

	CommandCost cost(ExpensesType::Construction);
	CommandCost error = CommandCost(STR_ERROR_NO_SUITABLE_RAILROAD_TRACK); // by default, there is no track to convert.
	bool found_convertible_track = false; // whether we actually did convert some track (see bug #7633)
	bool changed_layered_rail = false;
	std::set<TileIndex> spans;

	std::set<TileIndex> passages;
	std::set<const BuriedTrack *> crossed;
	OrthogonalOrDiagonalTileIterator iter(area_start, area_end, diagonal);
	for (; (tile = *iter) != INVALID_TILE; ++iter) {
		if (passages.contains(tile)) continue;
		Track any_track = INVALID_TRACK;
		std::optional<CommandCost> layered;
		if (level == INT16_MIN && _unfinished_portals.contains(tile)) layered = ConvertPassageBelowGround(flags, tile, totype, passages, crossed);
		if (!layered.has_value()) layered = ConvertSelectedLayeredRail(flags, tile, any_track, totype, level, affected_trains);
		if (layered.has_value()) {
			if (layered->Succeeded()) {
				found_convertible_track = changed_layered_rail = true;
				cost.AddCost(layered->GetCost());
			} else if (layered->GetErrorMessage() != STR_ERROR_NO_SUITABLE_RAILROAD_TRACK) {
				error = *layered;
			}
			continue;
		}
		TileType tt = GetTileType(tile);

		/* Check if there is any track on tile */
		switch (tt) {
			case TileType::Railway:
				break;
			case TileType::Station:
				if (!HasStationRail(tile)) continue;
				break;
			case TileType::Road:
				if (!IsLevelCrossing(tile)) continue;
				if (RailNoLevelCrossings(totype)) {
					error.MakeError(STR_ERROR_CROSSING_DISALLOWED_RAIL);
					continue;
				}
				break;
			case TileType::TunnelBridge:
				if (GetTunnelBridgeTransportType(tile) != TransportType::Rail) continue;
				break;
			default: continue;
		}

		if (IsDiagonalRailStationTile(tile)) {
			for (Track track : SetTrackBitIterator(GetRailStationTrackBits(tile))) {
				CommandCost result = CmdConvertRailTrack(flags, tile, tile, track, totype);
				if (result.Failed()) {
					error = std::move(result);
				} else {
					found_convertible_track = true;
					cost.AddCost(result.GetCost());
				}
			}
			continue;
		}
		/* Original railtype we are converting from */
		const RailType type = GetRailType(tile);
		const RailType raw_secondary_type = GetTileSecondaryRailTypeIfValid(tile);
		const RailType secondary_type = (raw_secondary_type == INVALID_RAILTYPE) ? type : raw_secondary_type;

		/* Converting to the same type or converting 'hidden' elrail -> rail */
		if ((type == totype || (_settings_game.vehicle.disable_elrails && totype == RAILTYPE_RAIL && type == RAILTYPE_ELECTRIC))
				&& (secondary_type == totype || (_settings_game.vehicle.disable_elrails && totype == RAILTYPE_RAIL && secondary_type == RAILTYPE_ELECTRIC))) continue;

		/* Trying to convert other's rail */
		CommandCost ret = CheckTileOwnership(tile);
		if (ret.Failed()) {
			error = std::move(ret);
			continue;
		}

		std::vector<Train *> vehicles_affected;

		auto find_train_reservations = [&vehicles_affected, &totype, &flags](TileIndex tile, TrackBits reserved) -> CommandCost {
			if (!flags.Test(DoCommandFlag::Execute) && _settings_game.vehicle.train_braking_model != TBM_REALISTIC) {
				/* Nothing to do */
				return CommandCost();
			}
			Track track;
			while ((track = RemoveFirstTrack(&reserved)) != INVALID_TRACK) {
				Train *v = GetTrainForReservation(tile, track);
				bool check_train = false;
				if (v != nullptr && !HasPowerOnRail(v->railtypes, totype)) {
					check_train = true;
				} else if (v != nullptr && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
					RailType original = GetRailTypeByTrack(tile, track);
					if ((uint)(GetRailTypeInfo(original)->max_speed - 1) > (uint)(GetRailTypeInfo(totype)->max_speed - 1)) {
						check_train = true;
					}
				}
				if (check_train) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
					if (ret.Failed()) return ret;

					/* No power on new rail type, reroute. */
					if (flags.Test(DoCommandFlag::Execute)) {
						FreeTrainTrackReservation(v);
						vehicles_affected.push_back(v);
					}
				}
			}
			return CommandCost();
		};

		auto yapf_notify_track_change = [](TileIndex tile, TrackBits tracks) {
			YapfNotifyTrackLayoutChange(tile, tracks);
		};

		/* Vehicle on the tile when not converting Rail <-> ElRail
		 * Tunnels and bridges have special check later */
		if (tt != TileType::TunnelBridge) {
			if (!IsCompatibleRail(type, totype) || !IsCompatibleRail(secondary_type, totype)) {
				CommandCost ret = IsPlainRailTile(tile) ? EnsureNoIncompatibleRailtypeTrainOnTrackBits(tile, GetTrackBits(tile), totype) : EnsureNoIncompatibleRailtypeTrainOnGround(tile, totype);
				if (ret.Failed()) {
					error = std::move(ret);
					continue;
				}
			}
			CommandCost ret = find_train_reservations(tile, GetReservedTrackbits(tile));
			if (ret.Failed()) return ret;
			if (flags.Test(DoCommandFlag::Execute)) { // we can safely convert, too
				/* Update the company infrastructure counters. */
				if (!IsRailStationTile(tile) || !IsStationTileBlocked(tile)) {
					Company *c = Company::Get(GetTileOwner(tile));
					uint num_pieces = IsLevelCrossingTile(tile) ? LEVELCROSSING_TRACKBIT_FACTOR : 1;
					if (IsPlainRailTile(tile)) {
						TrackBits bits = GetTrackBits(tile);
						if (bits == TRACK_BIT_HORZ || bits == TRACK_BIT_VERT) {
							c->infrastructure.rail[secondary_type]--;
							c->infrastructure.rail[totype]++;
						} else {
							num_pieces = CountBits(bits);
							if (TracksOverlap(bits)) num_pieces *= num_pieces;
						}
					}
					c->infrastructure.rail[type] -= num_pieces;
					c->infrastructure.rail[totype] += num_pieces;
					DirtyCompanyInfrastructureWindows(c->index);
				}

				SetRailType(tile, totype);
				if (IsPlainRailTile(tile)) SetSecondaryRailType(tile, totype);

				MarkTileDirtyByTile(tile);
				/* update power of train on this tile */
				for (Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
					if (IsTrainInUndergroundLayer(t)) continue;
					include(affected_trains, t->First());
				}
			}
		}

		switch (tt) {
			default: NOT_REACHED();
			case TileType::Railway:
				switch (GetRailTileType(tile)) {
					case RailTileType::Depot:
						if (flags.Test(DoCommandFlag::Execute)) {
							/* notify YAPF about the track layout change */
							YapfNotifyTrackLayoutChange(tile, GetRailDepotTrack(tile));

							/* Update build vehicle window related to this depot */
							InvalidateWindowData(WindowClass::VehicleDepot, tile.base());
							InvalidateWindowData(WindowClass::BuildVehicle, tile.base());
						}
						found_convertible_track = true;
						cost.AddCost(RailConvertCost(type, totype));
						break;

					default: // RailTileType::Normal, RailTileType::Signals
						if (flags.Test(DoCommandFlag::Execute)) {
							/* notify YAPF about the track layout change */
							yapf_notify_track_change(tile, GetTrackBits(tile));
						}
						found_convertible_track = true;
						if (raw_secondary_type != INVALID_RAILTYPE) {
							cost.AddCost(RailConvertCost(type, totype));
							cost.AddCost(RailConvertCost(raw_secondary_type, totype));
						} else {
							cost.AddCost(RailConvertCost(type, totype) * CountBits(GetTrackBits(tile)));
						}
						break;
				}
				break;

			case TileType::TunnelBridge: {
				TileIndex endtile = GetOtherTunnelBridgeEnd(tile);
				if (!spans.insert(std::min(tile, endtile)).second) continue;
				if (CommandCost ret = CheckTileOwnership(endtile); ret.Failed()) {
					error = std::move(ret);
					continue;
				}
				std::vector<BuriedTrack *> mirrors;
				if (CommandCost ret = CollectLaidRailMirrors(tile, mirrors, totype); ret.Failed()) {
					error = std::move(ret);
					continue;
				}

				/* When not converting rail <-> el. rail, any vehicle cannot be in tunnel/bridge */
				if (!IsCompatibleRail(type, totype) || !IsCompatibleRail(secondary_type, totype)) {
					CommandCost ret = EnsureNoIncompatibleRailtypeTrainOnTrackBits(tile, TRACK_BIT_MASK | TRACK_BIT_WORMHOLE, totype);
					if (ret.Succeeded()) {
						ret = EnsureNoIncompatibleRailtypeTrainOnTrackBits(endtile, TRACK_BIT_MASK | TRACK_BIT_WORMHOLE, totype);
					}
					if (ret.Failed()) {
						error = std::move(ret);
						continue;
					}
				}

				uint num_primary_pieces = GetTunnelBridgeLength(tile, endtile) + CountBits(GetPrimaryTunnelBridgeTrackBits(tile)) + CountBits(GetPrimaryTunnelBridgeTrackBits(endtile));
				found_convertible_track = true;
				cost.AddCost(num_primary_pieces * RailConvertCost(type, totype));
				RailType end_secondary_type = GetTileSecondaryRailTypeIfValid(endtile);
				if (raw_secondary_type != INVALID_RAILTYPE) cost.AddCost(RailConvertCost(raw_secondary_type, totype));
				if (end_secondary_type != INVALID_RAILTYPE) cost.AddCost(RailConvertCost(end_secondary_type, totype));

				CommandCost ret = find_train_reservations(tile, GetTunnelBridgeReservationTrackBits(tile));
				if (ret.Failed()) return ret;
				ret = find_train_reservations(endtile, GetTunnelBridgeReservationTrackBits(endtile));
				if (ret.Failed()) return ret;
				if ((uint)(GetRailTypeInfo(type)->max_speed - 1) > (uint)(GetRailTypeInfo(totype)->max_speed - 1)) {
					ret = CheckTrainInTunnelBridgePreventsTrackModification(tile, endtile);
					if (ret.Failed()) return ret;
				}

				if (flags.Test(DoCommandFlag::Execute)) {
					SubtractRailTunnelBridgeInfrastructure(tile, endtile);

					SetRailType(tile, totype);
					SetRailType(endtile, totype);
					SetSecondaryRailType(tile, totype);
					SetSecondaryRailType(endtile, totype);
					if (!mirrors.empty()) {
						ConvertLaidRailMirrors(mirrors, totype);
						changed_layered_rail = true;
					}

					for (Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
						if (IsTrainInUndergroundLayer(t)) continue;
						include(affected_trains, t->First());
					}
					for (Train *t : VehiclesOnTile<VehicleType::Train>(endtile)) {
						if (IsTrainInUndergroundLayer(t)) continue;
						include(affected_trains, t->First());
					}

					/* notify YAPF about the track layout change */
					yapf_notify_track_change(tile, GetTunnelBridgeTrackBits(tile));
					yapf_notify_track_change(endtile, GetTunnelBridgeTrackBits(endtile));

					MarkBridgeOrTunnelDirty(tile, endtile);

					AddRailTunnelBridgeInfrastructure(tile, endtile);
					DirtyCompanyInfrastructureWindows(Company::Get(GetTileOwner(tile))->index);
				}
				break;
			}

			case TileType::Station:
			case TileType::Road:
				if (flags.Test(DoCommandFlag::Execute)) {
					Track track = ((tt == TileType::Station) ? GetRailStationTrack(tile) : GetCrossingRailTrack(tile));
					YapfNotifyTrackLayoutChange(tile, track);
				}

				found_convertible_track = true;
				cost.AddCost(RailConvertCost(type, totype));
				break;
		}

		for (uint i = 0; i < vehicles_affected.size(); ++i) {
			ReReserveTrainPath(vehicles_affected[i]);
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		if (changed_layered_rail) {
			IncludeTrainsBelowGround(affected_trains);
			NotifyBuriedTrackLayoutChange();
			MarkAllViewportMapLandscapesDirty();
			/* Changing electrification can move supports on adjacent tiles. */
			if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
		}
		/* Railtype changed, update trains as when entering different track */
		for (Train *v : affected_trains) {
			v->ConsistChanged(CCF_TRACK);
		}
	}

	return found_convertible_track ? cost : error;
}

CommandCost CmdConvertRail(DoCommandFlags flags, TileIndex tile, TileIndex area_start, RailType totype, bool diagonal)
{
	return ConvertRailArea(flags, tile, area_start, totype, diagonal, INT16_MIN);
}

/**
 * Convert rail on a stretch of track.
 * @param flags operation to perform
 * @param end_tile end tile of drag
 * @param tile start tile of drag
 * @param start_track track-orientation, valid values: 0-5 (Track enum)
 * @param totype railroad type normal/maglev (0 = normal, 1 = mono, 2 = maglev)
 * @param level The selected cut plane, or INT16_MIN in the ground view.
 * @return the cost of this operation or an error
 */
static CommandCost ConvertRailStretch(DoCommandFlags flags, TileIndex end_tile, TileIndex cursor, Track start_track, RailType totype, int16_t level)
{
	if (!ValParamRailType(totype) || !IsValidTrack(start_track)) return CMD_ERROR;
	if (cursor >= Map::Size()) return CMD_ERROR;

	Trackdir trackdir = TrackToTrackdir(start_track);

	CommandCost ret = ValidateAutoDrag(&trackdir, cursor, end_tile);
	if (ret.Failed()) return ret;

	TrainList affected_trains;

	CommandCost cost(ExpensesType::Construction);
	CommandCost error = CommandCost(STR_ERROR_NO_SUITABLE_RAILROAD_TRACK); // by default, there is no track to convert.
	bool found_convertible_track = false; // whether we actually did convert some track (see bug #7633)
	bool changed_layered_rail = false;

	std::set<TileIndex> exclude_tiles;

	auto advance_tile = [&]() -> bool {
		if (cursor == end_tile) return false;

		cursor += ToTileIndexDiff(_trackdelta[trackdir]);

		/* toggle railbit for the non-diagonal tracks */
		if (!IsDiagonalTrackdir(trackdir)) trackdir = GetOtherTrackdir(trackdir);
		return true;
	};
	std::set<TileIndex> passages;
	std::set<const BuriedTrack *> crossed;
	do {
		TileIndex tile = cursor;
		Track track = TrackdirToTrack(trackdir);
		if (passages.contains(tile)) continue;
		std::optional<CommandCost> converted;
		if (level == INT16_MIN && _unfinished_portals.contains(tile)) {
			const auto dir = GetInclinedSlopeDirection(GetTileSlope(tile));
			if (dir != DiagDirection::Invalid && DiagDirToDiagTrack(dir) == track) converted = ConvertPassageBelowGround(flags, tile, totype, passages, crossed);
		}
		if (!converted.has_value()) converted = ConvertSelectedLayeredRail(flags, tile, track, totype, level, affected_trains);
		if (converted.has_value()) {
			if (converted->Succeeded()) {
				found_convertible_track = changed_layered_rail = true;
				cost.AddCost(converted->GetCost());
			} else if (converted->GetErrorMessage() != STR_ERROR_NO_SUITABLE_RAILROAD_TRACK) {
				error = *converted;
			}
			continue;
		}
		if (exclude_tiles.contains(tile)) continue;
		const TileType tt = GetTileType(tile);

		TrackBits all_track_bits = TRACK_BIT_NONE;

		/* Check if our track piece matches any track on tile */
		switch (tt) {
			case TileType::Railway:
				if (IsPlainRail(tile)) {
					if (!HasTrack(tile, track)) continue;
					all_track_bits = GetTrackBits(tile);
				} else if (IsRailDepot(tile)) {
					if (GetRailDepotTrack(tile) != track) continue;
					all_track_bits = TrackToTrackBits(track);
				} else {
					continue;
				}
				break;
			case TileType::Station:
				if (!HasStationRail(tile) || !HasBit(GetRailStationTrackBits(tile), track)) continue;
				all_track_bits = GetRailStationTrackBits(tile);
				break;
			case TileType::Road:
				if (!IsLevelCrossing(tile) || GetCrossingRailTrack(tile) != track) continue;
				if (RailNoLevelCrossings(totype)) {
					error.MakeError(STR_ERROR_CROSSING_DISALLOWED_RAIL);
					continue;
				}
				all_track_bits = GetCrossingRailBits(tile);
				break;
			case TileType::TunnelBridge:
				if (GetTunnelBridgeTransportType(tile) != TransportType::Rail || !HasBit(GetTunnelBridgeTrackBits(tile), track)) continue;
				all_track_bits = GetTunnelBridgeTrackBits(tile);
				break;
			default: continue;
		}

		/* Original railtype we are converting from */
		const RailType type = GetRailTypeByTrack(tile, track);

		/* Converting to the same type or converting 'hidden' elrail -> rail */
		if (type == totype || (_settings_game.vehicle.disable_elrails && totype == RAILTYPE_RAIL && type == RAILTYPE_ELECTRIC)) continue;

		/* Trying to convert other's rail */
		CommandCost ret = CheckTileOwnership(tile);
		if (ret.Failed()) {
			error = ret;
			continue;
		}

		/* Track bits on the tile to convert */
		const TrackBits track_bits = (all_track_bits == TRACK_BIT_HORZ || all_track_bits == TRACK_BIT_VERT) ? TrackToTrackBits(track) : all_track_bits;

		std::vector<Train *> vehicles_affected;

		auto find_train_reservations = [&vehicles_affected, &totype, &flags](TileIndex tile, TrackBits reserved) -> CommandCost {
			if (!flags.Test(DoCommandFlag::Execute) && _settings_game.vehicle.train_braking_model != TBM_REALISTIC) {
				/* Nothing to do */
				return CommandCost();
			}
			Track track;
			while ((track = RemoveFirstTrack(&reserved)) != INVALID_TRACK) {
				Train *v = GetTrainForReservation(tile, track);
				bool check_train = false;
				if (v != nullptr && !HasPowerOnRail(v->railtypes, totype)) {
					check_train = true;
				} else if (v != nullptr && _settings_game.vehicle.train_braking_model == TBM_REALISTIC) {
					RailType original = GetRailTypeByTrack(tile, track);
					if ((uint)(GetRailTypeInfo(original)->max_speed - 1) > (uint)(GetRailTypeInfo(totype)->max_speed - 1)) {
						check_train = true;
					}
				}
				if (check_train) {
					CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
					if (ret.Failed()) return ret;

					/* No power on new rail type, reroute. */
					if (flags.Test(DoCommandFlag::Execute)) {
						FreeTrainTrackReservation(v);
						vehicles_affected.push_back(v);
					}
				}
			}
			return CommandCost();
		};

		auto yapf_notify_track_change = [](TileIndex tile, TrackBits tracks) {
			YapfNotifyTrackLayoutChange(tile, tracks);
		};

		/* Vehicle on the tile when not converting Rail <-> ElRail
		 * Tunnels and bridges have special check later */
		if (tt != TileType::TunnelBridge) {
			if (!IsCompatibleRail(type, totype)) {
				CommandCost ret = (IsPlainRailTile(tile) || IsDiagonalRailStationTile(tile)) ? EnsureNoIncompatibleRailtypeTrainOnTrackBits(tile, track_bits, totype) : EnsureNoIncompatibleRailtypeTrainOnGround(tile, totype);
				if (ret.Failed()) {
					error = ret;
					continue;
				}
			}
			CommandCost ret = find_train_reservations(tile, GetReservedTrackbits(tile) & track_bits);
			if (ret.Failed()) return ret;
			if (flags.Test(DoCommandFlag::Execute)) { // we can safely convert, too
				/* Update the company infrastructure counters. */
				if (!IsRailStationTile(tile) || !IsStationTileBlocked(tile)) {
					Company *c = Company::Get(GetTileOwner(tile));
					uint num_pieces = IsLevelCrossingTile(tile) ? LEVELCROSSING_TRACKBIT_FACTOR : 1;
					if (IsPlainRailTile(tile)) {
						num_pieces = CountBits(track_bits);
						if (TracksOverlap(track_bits)) num_pieces *= num_pieces;
					}
					c->infrastructure.rail[type] -= num_pieces;
					c->infrastructure.rail[totype] += num_pieces;
					DirtyCompanyInfrastructureWindows(c->index);
				}

				if (track_bits != all_track_bits) {
					/* only partially converting the tile */
					if (track_bits & TRACK_BIT_RT_1) {
						SetRailType(tile, totype);
					} else {
						SetSecondaryRailType(tile, totype);
					}
				} else {
					SetRailType(tile, totype);
					if (IsPlainRailTile(tile) || IsDiagonalRailStationTile(tile)) SetSecondaryRailType(tile, totype);
				}

				MarkTileDirtyByTile(tile);
				/* update power of train on this tile */
				for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
					UpdateTrainPowerProcOnTrackBits(t, affected_trains, track_bits);
				}
			}
		}

		switch (tt) {
			case TileType::Railway:
				switch (GetRailTileType(tile)) {
					case RailTileType::Depot:
						if (flags.Test(DoCommandFlag::Execute)) {
							/* notify YAPF about the track layout change */
							YapfNotifyTrackLayoutChange(tile, GetRailDepotTrack(tile));

							/* Update build vehicle window related to this depot */
							InvalidateWindowData(WindowClass::VehicleDepot, tile.base());
							InvalidateWindowData(WindowClass::BuildVehicle, tile.base());
						}
						found_convertible_track = true;
						cost.AddCost(RailConvertCost(type, totype));
						break;

					default: // RailTileType::Normal, RailTileType::Signals
						if (flags.Test(DoCommandFlag::Execute)) {
							/* notify YAPF about the track layout change */
							yapf_notify_track_change(tile, track_bits);
						}
						found_convertible_track = true;
						cost.AddCost(RailConvertCost(type, totype) * CountBits(track_bits));
						break;
				}
				break;

			case TileType::TunnelBridge: {
				TileIndex endtile = GetOtherTunnelBridgeEnd(tile);

				const bool across = (GetAcrossTunnelBridgeTrackBits(tile) & track_bits) != TRACK_BIT_NONE;
				std::vector<BuriedTrack *> mirrors;
				if (across) {
					exclude_tiles.insert(tile);
					exclude_tiles.insert(endtile);
					CommandCost ret = CheckTileOwnership(endtile);
					if (ret.Succeeded()) ret = CollectLaidRailMirrors(tile, mirrors, totype);
					if (ret.Failed()) {
						error = std::move(ret);
						continue;
					}
				}

				/* When not converting rail <-> el. rail, any vehicle cannot be in tunnel/bridge */
				if (!IsCompatibleRail(type, totype)) {
					CommandCost ret;
					if (across) {
						ret = EnsureNoIncompatibleRailtypeTrainOnTrackBits(tile, track_bits | TRACK_BIT_WORMHOLE, totype);
						if (ret.Succeeded()) {
							ret = EnsureNoIncompatibleRailtypeTrainOnTrackBits(endtile, GetPrimaryTunnelBridgeTrackBits(endtile) | TRACK_BIT_WORMHOLE, totype);
						}
					} else {
						ret = EnsureNoIncompatibleRailtypeTrainOnTrackBits(tile, track_bits, totype);
					}
					if (ret.Failed()) {
						error = ret;
						continue;
					}
				}

				found_convertible_track = true;

				if (across) {
					uint num_primary_pieces = GetTunnelBridgeLength(tile, endtile) + CountBits(GetPrimaryTunnelBridgeTrackBits(tile)) + CountBits(GetPrimaryTunnelBridgeTrackBits(endtile));
					cost.AddCost(num_primary_pieces * RailConvertCost(type, totype));
				} else {
					cost.AddCost(RailConvertCost(type, totype));
				}

				CommandCost ret = find_train_reservations(tile, GetTunnelBridgeReservationTrackBits(tile) & track_bits);
				if (ret.Failed()) return ret;
				if (across) {
					ret = find_train_reservations(endtile, GetTunnelBridgeReservationTrackBits(endtile) & GetPrimaryTunnelBridgeTrackBits(endtile));
					if (ret.Failed()) return ret;
				}
				if (across && (uint)(GetRailTypeInfo(type)->max_speed - 1) > (uint)(GetRailTypeInfo(totype)->max_speed - 1)) {
					ret = CheckTrainInTunnelBridgePreventsTrackModification(tile, endtile);
					if (ret.Failed()) return ret;
				}

				if (flags.Test(DoCommandFlag::Execute)) {
					SubtractRailTunnelBridgeInfrastructure(tile, endtile);

					if (across) {
						SetRailType(tile, totype);
						SetRailType(endtile, totype);
						if (!mirrors.empty()) {
							ConvertLaidRailMirrors(mirrors, totype);
							changed_layered_rail = true;
						}
					} else {
						SetSecondaryRailType(tile, totype);
					}

					if (across) {
						for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
							UpdateTrainPowerProcAcrossTunnelBridge(t, affected_trains, track_bits);
						}
						const TrackBits end_track_bits = GetPrimaryTunnelBridgeTrackBits(endtile);
						for (const Train *t : VehiclesOnTile<VehicleType::Train>(endtile)) {
							UpdateTrainPowerProcAcrossTunnelBridge(t, affected_trains, end_track_bits);
						}
					} else {
						for (const Train *t : VehiclesOnTile<VehicleType::Train>(tile)) {
							UpdateTrainPowerProcOnTrackBits(t, affected_trains, track_bits);
						}
					}

					/* notify YAPF about the track layout change */
					yapf_notify_track_change(tile, track_bits);
					if (across) yapf_notify_track_change(endtile, GetPrimaryTunnelBridgeTrackBits(endtile));

					MarkBridgeOrTunnelDirty(tile, endtile);

					AddRailTunnelBridgeInfrastructure(tile, endtile);
					DirtyCompanyInfrastructureWindows(Company::Get(GetTileOwner(tile))->index);
				}
				break;
			}

			default: // TileType::Station, TileType::Road
				if (flags.Test(DoCommandFlag::Execute)) {
					YapfNotifyTrackLayoutChange(tile, track);
				}

				found_convertible_track = true;
				cost.AddCost(RailConvertCost(type, totype));
				break;
		}

		for (uint i = 0; i < vehicles_affected.size(); ++i) {
			ReReserveTrainPath(vehicles_affected[i]);
		}
	} while (advance_tile());

	if (flags.Test(DoCommandFlag::Execute)) {
		if (changed_layered_rail) {
			IncludeTrainsBelowGround(affected_trains);
			NotifyBuriedTrackLayoutChange();
			MarkAllViewportMapLandscapesDirty();
			/* Changing electrification can move supports on adjacent tiles. */
			if (_underground_rail_view) MarkWholeNonMapViewportsDirty();
		}
		/* Railtype changed, update trains as when entering different track */
		for (Train *v : affected_trains) {
			v->ConsistChanged(CCF_TRACK);
		}
	}

	return found_convertible_track ? cost : error;
}

CommandCost CmdConvertRailTrack(DoCommandFlags flags, TileIndex end_tile, TileIndex tile, Track track, RailType totype)
{
	return ConvertRailStretch(flags, end_tile, tile, track, totype, INT16_MIN);
}

static CommandCost RemoveTrainDepot(TileIndex tile, DoCommandFlags flags)
{
	if (_current_company != OWNER_WATER) {
		CommandCost ret = CheckTileOwnership(tile);
		if (ret.Failed()) return ret;
	}

	CommandCost ret = EnsureNoVehicleOnGround(tile);
	if (ret.Failed()) return ret;

	/* read variables before the depot is removed */
	DiagDirection dir = GetRailDepotDirection(tile);

	Train *v = nullptr;
	if (HasDepotReservation(tile)) {
		v = GetTrainForReservation(tile, DiagDirToDiagTrack(dir));
		if (v != nullptr) {
			CommandCost ret = CheckTrainReservationPreventsTrackModification(v);
			if (ret.Failed()) return ret;
		}
	}

	if (flags.Test(DoCommandFlag::Execute)) {
		/* read variables before the depot is removed */
		Owner owner = GetTileOwner(tile);

		if (v != nullptr) FreeTrainTrackReservation(v);

		Company::Get(owner)->infrastructure.rail[GetRailType(tile)]--;
		DirtyCompanyInfrastructureWindows(owner);

		delete Depot::GetByTile(tile);
		DoClearSquare(tile);
		AddSideToSignalBuffer(tile, dir, owner);
		YapfNotifyTrackLayoutChange(tile, DiagDirToDiagTrack(dir));
		if (v != nullptr) ReReserveTrainPath(v);
		DeleteNewGRFInspectWindow(GrfSpecFeature::RailTypes, tile.base());
	}

	return CommandCost(ExpensesType::Construction, _price[Price::ClearDepotTrain]);
}

/** @copydoc ClearTileProc */
static CommandCost ClearTile_Rail(TileIndex tile, DoCommandFlags flags)
{
	CommandCost cost(ExpensesType::Construction);

	if (flags.Test(DoCommandFlag::Auto)) {
		if (!IsTileOwner(tile, _current_company)) {
			return CommandCost(STR_ERROR_AREA_IS_OWNED_BY_ANOTHER);
		}

		if (IsPlainRail(tile)) {
			return CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);
		} else {
			return CommandCost(STR_ERROR_BUILDING_MUST_BE_DEMOLISHED);
		}
	}

	switch (GetRailTileType(tile)) {
		case RailTileType::Signals:
			if (flags.Test(DoCommandFlag::Execute)) CheckRemoveSignalsFromTile(tile);
			[[fallthrough]];

		case RailTileType::Normal: {
			Slope tileh = GetTileSlope(tile);
			/* Is there flat water on the lower halftile that gets cleared expensively? */
			bool water_ground = (GetRailGroundType(tile) == RailGroundType::HalfTileWater && IsSlopeWithOneCornerRaised(tileh));

			for (Track track : SetTrackBitIterator(GetTrackBits(tile))) {
				CommandCost ret = Command<Commands::RemoveRail>::Do(flags, tile, track);
				if (ret.Failed()) return ret;
				cost.AddCost(ret.GetCost());
			}

			/* When bankrupting, don't make water dirty, there could be a ship on lower halftile.
			 * Same holds for non-companies clearing the tile, e.g. disasters. */
			if (water_ground && !flags.Test(DoCommandFlag::Bankrupt) && Company::IsValidID(_current_company)) {
				CommandCost ret = EnsureNoVehicleOnGround(tile);
				if (ret.Failed()) return ret;

				if (_game_mode != GameMode::Editor && !_settings_game.construction.enable_remove_water && !flags.Test(DoCommandFlag::AllowRemoveWater)) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);

				/* The track was removed, and left a coast tile. Now also clear the water. */
				if (flags.Test(DoCommandFlag::Execute)) {
					bool remove = IsDockingTile(tile);
					DoClearSquare(tile);
					if (remove) RemoveDockingTile(tile);
					InvalidateWaterRegion(tile);
				}
				cost.AddCost(_price[Price::ClearWater]);
			}

			return cost;
		}

		case RailTileType::Depot:
			return RemoveTrainDepot(tile, flags);

		default:
			return CMD_ERROR;
	}
}

/**
 * Get surface height in point (x,y)
 * On tiles with halftile foundations move (x,y) to a safe point wrt. track
 * @param x The world X-coordinate.
 * @param y The world Y-coordinate.
 * @param track The track to get the height for.
 * @return The world Z-coordinate.
 */
static uint GetSafeSlopeZ(uint x, uint y, Track track)
{
	switch (track) {
		case TRACK_UPPER: x &= ~0xF; y &= ~0xF; break;
		case TRACK_LOWER: x |=  0xF; y |=  0xF; break;
		case TRACK_LEFT:  x |=  0xF; y &= ~0xF; break;
		case TRACK_RIGHT: x &= ~0xF; y |=  0xF; break;
		default: break;
	}
	return GetSlopePixelZ(x, y);
}

static void GetSignalXY(TileIndex tile, uint pos, bool opposite, uint &x, uint &y)
{
	bool signal_on_right = IsTrainSignalSideRight() ^ opposite;
	static const Point SignalPositions[2][12] = {
		{ // Signals on the left side
		/*  LEFT      LEFT      RIGHT     RIGHT     UPPER     UPPER */
			{ 8,  5}, {14,  1}, { 1, 14}, { 9, 11}, { 1,  0}, { 3, 10},
		/*  LOWER     LOWER     X         X         Y         Y     */
			{11,  4}, {14, 14}, {11,  3}, { 4, 13}, { 3,  4}, {11, 13}
		}, { // Signals on the right side
		/*  LEFT      LEFT      RIGHT     RIGHT     UPPER     UPPER */
			{14,  1}, {12, 10}, { 4,  6}, { 1, 14}, {10,  4}, { 0,  1},
		/*  LOWER     LOWER     X         X         Y         Y     */
			{14, 14}, { 5, 12}, {11, 13}, { 4,  3}, {13,  4}, { 3, 11}
		}
	};

	x = TileX(tile) * TILE_SIZE + SignalPositions[signal_on_right][pos].x;
	y = TileY(tile) * TILE_SIZE + SignalPositions[signal_on_right][pos].y;
}

void DrawRestrictedSignal(SignalType type, SpriteID sprite, int x, int y, int z, uint8_t dz, int8_t bb_offset_z)
{
	const SpriteBounds bounds{{0, 0, bb_offset_z}, {1, 1, dz}, {0, 0, static_cast<int8_t>(-bb_offset_z)}};

	SpriteFile *file = GetOriginFile(sprite);
	if (file != nullptr && (file->flags & (SFF_OPENTTDGRF | SFF_OPENGFX2))) {
		static const SubSprite lower_part = { -50,  -8, 50,  50 };
		static const SubSprite upper_part = { -50, -50, 50, -9 };
		static const SubSprite lower_part_plain = { -50,  -5, 50,  50 };
		static const SubSprite upper_part_plain = { -50, -50, 50, -6 };

		AddSortableSpriteToDraw(sprite, SPR_TRACERESTRICT_BASE + 2, x, y, z, bounds, false, (type == SignalType::Block) ? &lower_part_plain : &lower_part);
		AddSortableSpriteToDraw(sprite,                   PAL_NONE, x, y, z, bounds, false, (type == SignalType::Block) ? &upper_part_plain : &upper_part);
	} else if (type == SignalType::Path || type == SignalType::PathOneWay) {
		static const SubSprite lower_part = { -50, -10, 50,  50 };
		static const SubSprite upper_part = { -50, -50, 50, -11 };

		AddSortableSpriteToDraw(sprite, SPR_TRACERESTRICT_BASE, x, y, z, bounds, false, &lower_part);
		AddSortableSpriteToDraw(sprite,               PAL_NONE, x, y, z, bounds, false, &upper_part);
	} else {
		AddSortableSpriteToDraw(sprite, SPR_TRACERESTRICT_BASE + (type == SignalType::NoEntry ? 0 : 1), x, y, z, bounds);
	}
}

void DrawSingleSignal(TileIndex tile, const RailTypeInfo *rti, Track track, SignalState condition, SignalOffsets image, uint pos, SignalType type,
		SignalVariant variant, const TraceRestrictProgram *prog, CustomSignalSpriteContext context)
{
	uint8_t style = 0;
	if (_num_new_signal_styles > 0) {
		switch (context.ctx_mode) {
			case CSSC_TRACK:
				style = GetSignalStyle(tile, track);
				break;

			case CSSC_TUNNEL_BRIDGE_ENTRANCE:
			case CSSC_TUNNEL_BRIDGE_EXIT:
				style = GetTunnelBridgeSignalStyle(tile);
				break;

			default:
				break;
		}
	}

	if (HasBit(_signal_style_masks.signal_both_sides, style) && ((context.ctx_flags & CSSCF_SECOND_SIGNAL) == 0)) {
		/* Draw second signal on opposite side */
		DrawSingleSignal(tile, rti, track, condition, image, pos, type, variant, prog, { context.ctx_mode, context.ctx_flags | CSSCF_SECOND_SIGNAL });
	}

	bool show_restricted = (prog != nullptr);

	if (type == SignalType::NoEntry) {
		pos ^= 1;
		condition = SignalState::Red;
	}

	uint x, y;
	GetSignalXY(tile, pos, HasBit(_signal_style_masks.signal_opposite_side, style) != ((context.ctx_flags & CSSCF_SECOND_SIGNAL) != 0), x, y);

	uint8_t aspect;
	if (condition == SignalState::Green) {
		aspect = 1;
		if (_extra_aspects > 0) {
			switch (context.ctx_mode) {
				case CSSC_TRACK: {
					const Trackdir td = TrackToTrackdir(track);
					aspect = GetSignalDisplayAspect(tile, (pos & 1) ? ReverseTrackdir(td) : td);
					break;
				}

				case CSSC_TUNNEL_BRIDGE_ENTRANCE:
					aspect = GetTunnelBridgeEntranceSignalAspect(tile);
					break;

				case CSSC_TUNNEL_BRIDGE_EXIT:
					aspect = GetTunnelBridgeExitSignalAspect(tile);
					break;

				default:
					break;
			}
		}
	} else {
		aspect = 0;
	}

	const uint z = GetSafeSlopeZ(x, y, track);

	const CustomSignalSpriteResult result = GetCustomSignalSprite(rti, tile, type, variant, aspect, context, style, prog, z);
	SpriteID sprite = result.sprite.sprite;
	PaletteID pal = PAL_NONE;
	bool is_custom_sprite = (sprite != 0);
	if (sprite != 0) {
		sprite += image;
		pal = result.sprite.pal;
	} else if (type == SignalType::Prog) {
		if (variant == SignalVariant::Semaphore) {
			sprite = SPR_PROGSIGNAL_BASE + image * 2 + to_underlying(condition);
		} else {
			sprite = SPR_PROGSIGNAL_BASE + 16 + image * 2 + to_underlying(condition);
		}

		SpriteFile *file = GetOriginFile(sprite);
		is_custom_sprite = !(file != nullptr && file->flags & SFF_PROGSIG);
	} else if (type == SignalType::NoEntry) {
		if (variant == SignalVariant::Semaphore) {
			sprite = SPR_EXTRASIGNAL_BASE + image;
		} else {
			sprite = SPR_EXTRASIGNAL_BASE + 8 + image;
		}

		SpriteFile *file = GetOriginFile(sprite);
		is_custom_sprite = !(file != nullptr && file->flags & SFF_PROGSIG);
	} else {
		/* Normal electric signals are stored in a different sprite block than all other signals. */
		sprite = (type == SignalType::Block && variant == SignalVariant::Electric) ? SPR_ORIGINAL_SIGNALS_BASE : SPR_SIGNALS_BASE - 16;
		sprite += to_underlying(type) * 16 + to_underlying(variant) * 64 + image * 2 + to_underlying(condition) + (IsSignalSpritePBS(type) ? 64 : 0);

		SpriteFile *file = GetOriginFile(sprite);
		is_custom_sprite = (file != nullptr) && (file->flags & SFF_USERGRF);
	}

	if (style == 0 && (_settings_client.gui.show_all_signal_default == SSDM_ON ||
			(is_custom_sprite && show_restricted && _settings_client.gui.show_restricted_signal_recolour &&
			_settings_client.gui.show_all_signal_default == SSDM_RESTRICTED_RECOLOUR && !result.restricted_valid && variant == SignalVariant::Electric))) {
		/* Use duplicate sprite block, instead of GRF-specified signals */
		if (type == SignalType::Prog) {
			if (variant == SignalVariant::Semaphore) {
				sprite = SPR_DUP_PROGSIGNAL_BASE + image * 2 + to_underlying(condition);
			} else {
				sprite = SPR_DUP_PROGSIGNAL_BASE + 16 + image * 2 + to_underlying(condition);
			}
		} else if (type == SignalType::NoEntry) {
			if (variant == SignalVariant::Semaphore) {
				sprite = SPR_DUP_EXTRASIGNAL_BASE + image;
			} else {
				sprite = SPR_DUP_EXTRASIGNAL_BASE + 8 + image;
			}
		} else {
			sprite = (type == SignalType::Block && variant == SignalVariant::Electric) ? SPR_DUP_ORIGINAL_SIGNALS_BASE : SPR_DUP_SIGNALS_BASE - 16;
			sprite += to_underlying(type) * 16 + to_underlying(variant) * 64 + image * 2 + to_underlying(condition) + (IsSignalSpritePBS(type) ? 64 : 0);
		}
		pal = PAL_NONE;
		is_custom_sprite = false;
	}

	if (!is_custom_sprite && show_restricted && variant == SignalVariant::Electric && _settings_client.gui.show_restricted_signal_recolour) {
		DrawRestrictedSignal(type, sprite, x, y, z, BB_HEIGHT_UNDER_BRIDGE, 0);
	} else {
		AddSortableSpriteToDraw(sprite, pal, x, y, z, {{}, {1, 1, BB_HEIGHT_UNDER_BRIDGE}, {}});
	}
	const Sprite *sp = GetSprite(sprite, SpriteType::Normal, {});
	if (sp->x_offs < -SIGNAL_DIRTY_LEFT || sp->x_offs + sp->width > SIGNAL_DIRTY_RIGHT || sp->y_offs < -SIGNAL_DIRTY_TOP || sp->y_offs + sp->height > SIGNAL_DIRTY_BOTTOM) {
		_signal_sprite_oversized = true;
	}
}

static void DrawSingleSignal(TileIndex tile, const RailTypeInfo *rti, Track track, SignalState condition, SignalOffsets image, uint pos)
{
	SignalType type       = GetSignalType(tile, track);
	SignalVariant variant = GetSignalVariant(tile, track);

	const TraceRestrictProgram *prog = IsRestrictedSignal(tile) ? GetExistingTraceRestrictProgram(tile, track) : nullptr;
	DrawSingleSignal(tile, rti, track, condition, image, pos, type, variant, prog, { CSSC_TRACK });
}

static void GetSignalXYByTrackdir(TileIndex tile, Trackdir td, bool opposite, uint &x, uint &y)
{
	static const uint8_t trackdir_to_pos[TRACKDIR_END] = {
		8,  // TRACKDIR_X_NE
		10, // TRACKDIR_Y_SE
		4,  // TRACKDIR_UPPER_E
		6,  // TRACKDIR_LOWER_E
		0,  // TRACKDIR_LEFT_S
		2,  // TRACKDIR_RIGHT_S
		0,  // TRACKDIR_RVREV_NE
		0,  // TRACKDIR_RVREV_SE
		9,  // TRACKDIR_X_SW
		11, // TRACKDIR_Y_NW
		5,  // TRACKDIR_UPPER_W
		7,  // TRACKDIR_LOWER_W
		1,  // TRACKDIR_LEFT_N
		3,  // TRACKDIR_RIGHT_N
		0,  // TRACKDIR_RVREV_SW
		0,  // TRACKDIR_RVREV_NW
	};

	GetSignalXY(tile, trackdir_to_pos[td], opposite, x, y);
}

void GetSignalXYZByTrackdir(TileIndex tile, Trackdir td, bool opposite_side, uint &x, uint &y, uint &z)
{
	GetSignalXYByTrackdir(tile, td, opposite_side, x, y);
	z = GetSafeSlopeZ(x, y, TrackdirToTrack(td));
}

template <typename F>
void MarkSingleSignalDirtyIntl(TileIndex tile, Trackdir td, bool opposite, F get_z)
{
	uint x, y;
	GetSignalXYByTrackdir(tile, td, opposite, x, y);
	Point pt = RemapCoords(x, y, get_z(x, y));
	MarkAllViewportsDirty(
			pt.x - SIGNAL_DIRTY_LEFT,
			pt.y - SIGNAL_DIRTY_TOP,
			pt.x + SIGNAL_DIRTY_RIGHT,
			pt.y + SIGNAL_DIRTY_BOTTOM,
			VMDF_NOT_MAP_MODE
	);
}

void MarkSingleSignalDirty(TileIndex tile, Trackdir td)
{
	MarkPreviousSignalDisplaysDirty(tile, td);
	if (_signal_sprite_oversized || td >= TRACKDIR_END) {
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		return;
	}
	bool opposite = false;
	if (_signal_style_masks.signal_opposite_side != 0) {
		opposite = HasBit(_signal_style_masks.signal_opposite_side, GetSignalStyleGeneric(tile, TrackdirToTrack(td)));
	}
	MarkSingleSignalDirtyIntl(tile, td, opposite, [td](uint x, uint y) -> uint {
		return GetSafeSlopeZ(x, y, TrackdirToTrack(td));
	});

	if (_signal_style_masks.signal_both_sides == 0 || !HasBit(_signal_style_masks.signal_both_sides, GetSignalStyleGeneric(tile, TrackdirToTrack(td)))) return;
	MarkSingleSignalDirtyIntl(tile, td, !opposite, [td](uint x, uint y) -> uint {
		return GetSafeSlopeZ(x, y, TrackdirToTrack(td));
	});
}

void MarkSingleSignalDirtyAtZ(TileIndex tile, Trackdir td, bool opposite_side, uint z)
{
	MarkSingleSignalDirtyIntl(tile, td, opposite_side, [z](uint x, uint y) -> uint {
		return z;
	});
}

/** Offsets for drawing fences */
struct FenceOffset : SpriteBounds {
	Corner height_ref; ///< Corner to use height offset from.

	constexpr FenceOffset(Corner height_ref, int8_t origin_x, int8_t origin_y, uint8_t extent_x, uint8_t extent_y) :
		SpriteBounds({origin_x, origin_y, 0}, {extent_x, extent_y, 4}, {}), height_ref(height_ref) {}
};

/** Offsets for drawing fences */
static constexpr EnumIndexArray<FenceOffset, RailFenceOffset, RailFenceOffset::End> fence_offsets = {
	FenceOffset(Corner::Invalid, 0, 1, 16, 1), // RailFenceOffset::FlatXNW
	FenceOffset(Corner::Invalid, 1, 0, 1, 16), // RailFenceOffset::FlatYNE
	FenceOffset(Corner::W, 8, 8, 1, 1), // RailFenceOffset::FlatLeft
	FenceOffset(Corner::N, 8, 8, 1, 1), // RailFenceOffset::FlatUpper
	FenceOffset(Corner::Invalid, 0, 1, 16, 1), // RailFenceOffset::SlopeSWNW
	FenceOffset(Corner::Invalid, 1, 0, 1, 16), // RailFenceOffset::SlopeSENE
	FenceOffset(Corner::Invalid, 0, 1, 16, 1), // RailFenceOffset::SlopeNENW
	FenceOffset(Corner::Invalid, 1, 0, 1, 16), // RailFenceOffset::SlopeNWNE
	FenceOffset(Corner::Invalid, 0, 15, 16, 1), // RailFenceOffset::FlatXSE
	FenceOffset(Corner::Invalid, 15, 0, 1, 16), // RailFenceOffset::FlatYSW
	FenceOffset(Corner::E, 8, 8, 1, 1), // RailFenceOffset::FlatRight
	FenceOffset(Corner::S, 8, 8, 1, 1), // RailFenceOffset::FlatLower
	FenceOffset(Corner::Invalid, 0, 15, 16, 1), // RailFenceOffset::SlopeSWSE
	FenceOffset(Corner::Invalid, 15, 0, 1, 16), // RailFenceOffset::SlopeSESW
	FenceOffset(Corner::Invalid, 0, 15, 16, 1), // RailFenceOffset::SlopNESE
	FenceOffset(Corner::Invalid, 15, 0, 1, 16), // RailFenceOffset::SlopeNWSW
};

/**
 * Draw a track fence.
 * @param ti Tile drawing information.
 * @param psid First fence sprite and palette.
 * @param num_sprites Number of fence sprites.
 * @param rfo Fence to draw.
 */
static void DrawTrackFence(const TileInfo *ti, const PalSpriteID &psid, uint num_sprites, RailFenceOffset rfo)
{
	int z = ti->z;
	if (IsValidCorner(fence_offsets[rfo].height_ref)) {
		z += GetSlopePixelZInCorner(RemoveHalftileSlope(ti->tileh), fence_offsets[rfo].height_ref);
	}
	AddSortableSpriteToDraw(psid.sprite + (to_underlying(rfo) % num_sprites), psid.pal, ti->x, ti->y, z, fence_offsets[rfo]);
}

/**
 * Draw fence at NW border matching the tile slope.
 * @param ti Tile drawing information.
 * @param psid First fence sprite and palette.
 * @param num_sprites Number of fence sprites.
 */
static void DrawTrackFence_NW(const TileInfo *ti, const PalSpriteID &psid, uint num_sprites)
{
	RailFenceOffset rfo = RailFenceOffset::FlatXNW;
	if (ti->tileh & SLOPE_NW) rfo = (ti->tileh & SLOPE_W) ? RailFenceOffset::SlopeSWNW : RailFenceOffset::SlopeNENW;
	DrawTrackFence(ti, psid, num_sprites, rfo);
}

/**
 * Draw fence at SE border matching the tile slope.
 * @param ti Tile drawing information.
 * @param psid First fence sprite and palette.
 * @param num_sprites Number of fence sprites.
 */
static void DrawTrackFence_SE(const TileInfo *ti, const PalSpriteID &psid, uint num_sprites)
{
	RailFenceOffset rfo = RailFenceOffset::FlatXSE;
	if (ti->tileh & SLOPE_SE) rfo = (ti->tileh & SLOPE_S) ? RailFenceOffset::SlopeSWSE : RailFenceOffset::SlopeNESE;
	DrawTrackFence(ti, psid, num_sprites, rfo);
}

/**
 * Draw fence at NE border matching the tile slope.
 * @param ti Tile drawing information.
 * @param psid First fence sprite and palette.
 * @param num_sprites Number of fence sprites.
 */
static void DrawTrackFence_NE(const TileInfo *ti, const PalSpriteID &psid, uint num_sprites)
{
	RailFenceOffset rfo = RailFenceOffset::FlatYNE;
	if (ti->tileh & SLOPE_NE) rfo = (ti->tileh & SLOPE_E) ? RailFenceOffset::SlopeSENE : RailFenceOffset::SlopeNWNE;
	DrawTrackFence(ti, psid, num_sprites, rfo);
}

/**
 * Draw fence at SW border matching the tile slope.
 * @param ti Tile drawing information.
 * @param psid First fence sprite and palette.
 * @param num_sprites Number of fence sprites.
 */
static void DrawTrackFence_SW(const TileInfo *ti, const PalSpriteID &psid, uint num_sprites)
{
	RailFenceOffset rfo = RailFenceOffset::FlatYSW;
	if (ti->tileh & SLOPE_SW) rfo = (ti->tileh & SLOPE_S) ? RailFenceOffset::SlopeSESW : RailFenceOffset::SlopeNWSW;
	DrawTrackFence(ti, psid, num_sprites, rfo);
}

/**
 * Draw track fences.
 * @param ti Tile drawing information.
 * @param rti Rail type information.
 * @param pal The palette to apply while drawing.
 */
void DrawTrackDetails(const TileInfo *ti, const RailTypeInfo *rti, const RailGroundType rgt, PaletteID pal)
{
	/* Base sprite for track fences.
	 * Note: Halftile slopes only have fences on the upper part. */
	uint num_sprites = 0;
	PalSpriteID psid{
		.sprite = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Fences, IsHalftileSlope(ti->tileh) ? TileContext::UpperHalftile : TileContext::Normal, &num_sprites),
		.pal = pal,
	};
	if (psid.sprite == 0) {
		psid.sprite = SPR_TRACK_FENCE_FLAT_X;
		num_sprites = 8;
	}

	assert(num_sprites > 0);

	switch (rgt) {
		case RailGroundType::FenceNW:     DrawTrackFence_NW(ti, psid, num_sprites); break;
		case RailGroundType::FenceSE:     DrawTrackFence_SE(ti, psid, num_sprites); break;
		case RailGroundType::FenceSENW:   DrawTrackFence_NW(ti, psid, num_sprites);
		                                  DrawTrackFence_SE(ti, psid, num_sprites); break;
		case RailGroundType::FenceNE:     DrawTrackFence_NE(ti, psid, num_sprites); break;
		case RailGroundType::FenceSW:     DrawTrackFence_SW(ti, psid, num_sprites); break;
		case RailGroundType::FenceNESW:   DrawTrackFence_NE(ti, psid, num_sprites);
		                                  DrawTrackFence_SW(ti, psid, num_sprites); break;
		case RailGroundType::FenceVert1:  DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatLeft);  break;
		case RailGroundType::FenceVert2:  DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatRight); break;
		case RailGroundType::FenceHoriz1: DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatUpper); break;
		case RailGroundType::FenceHoriz2: DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatLower); break;
		case RailGroundType::HalfTileWater: {
			Corner track_corner;
			if (IsHalftileSlope(ti->tileh)) {
				/* Steep slope or one-corner-raised slope with halftile foundation */
				track_corner = GetHalftileSlopeCorner(ti->tileh);
			} else {
				/* Three-corner-raised slope */
				track_corner = OppositeCorner(GetHighestSlopeCorner(ComplementSlope(ti->tileh)));
			}
			switch (track_corner) {
				case Corner::W: DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatLeft); break;
				case Corner::S: DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatLower); break;
				case Corner::E: DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatRight); break;
				case Corner::N: DrawTrackFence(ti, psid, num_sprites, RailFenceOffset::FlatUpper); break;
				default: NOT_REACHED();
			}
			break;
		}
		default: break;
	}
}

static const int INF = 1000; ///< Big number compared to tilesprite size.
/** SubSprite for drawing the track halftile of 'three-corners-raised'-sloped rail sprites. */
static constexpr CornerIndexArray<SubSprite> _halftile_sub_sprite = {{{
	{ -INF    , -INF  , 32 - 33, INF     }, // Corner::W, clip 33 pixels from right
	{ -INF    ,  0 + 7, INF    , INF     }, // Corner::S, clip 7 pixels from top
	{ -31 + 33, -INF  , INF    , INF     }, // Corner::E, clip 33 pixels from left
	{ -INF    , -INF  , INF    , 30 - 23 }  // Corner::N, clip 23 pixels from bottom
}}};
static constexpr CornerIndexArray<SubSprite> _dual_track_halftile_sub_sprite = {{{
	{ -INF    , -INF  , 32 - 32, INF     }, // Corner::W, clip 32 pixels from right
	{ -INF    , 0 + 15, INF    , INF     }, // Corner::S, clip 15 pixels from top
	{ -31 + 32, -INF  , INF    , INF     }, // Corner::E, clip 32 pixels from left
	{ -INF    , -INF  , INF    , 30 - 15 }  // Corner::N, clip 15 pixels from bottom
}}};

static inline void DrawTrackSprite(SpriteID sprite, PaletteID pal, const TileInfo *ti, Slope s, const SubSprite *sub = nullptr)
{
	DrawGroundSprite(sprite, pal, sub, 0, (ti->tileh & s) ? -8 : 0);
}

static RailGroundType GetRailOrBridgeGroundType(TileInfo *ti) {
	if (IsDiagonalRailStationTile(ti->tile)) {
		if ((_settings_game.game_creation.landscape == LandscapeType::Arctic && GetTileMaxZ(ti->tile) > GetSnowLine()) ||
				(_settings_game.game_creation.landscape == LandscapeType::Tropic && GetTropicZone(ti->tile) == TropicZone::Desert)) {
			return RailGroundType::SnowOrDesert;
		}
		return RailGroundType::Grass;
	} else if (IsTileType(ti->tile, TileType::TunnelBridge)) {
		return GetTunnelBridgeGroundType(ti->tile);
	} else {
		return GetRailGroundType(ti->tile);
	}
}

static void DrawTrackBitsOverlay(TileInfo *ti, TrackBits track, const RailTypeInfo *rti, RailGroundType rgt,  bool is_bridge, Corner halftile_corner, Corner draw_half_tile, bool buried = false)
{
	if (halftile_corner != Corner::Invalid) track &= ~CornerToTrackBits(halftile_corner);

	if (!buried && (halftile_corner != Corner::Invalid || draw_half_tile == Corner::Invalid)) {
		/* The underground viewport has already placed its ground at the physical track elevation. */
		if (rgt == RailGroundType::HalfTileWater) {
			if (track != TRACK_BIT_NONE || IsSteepSlope(ti->tileh)) {
				/* three-corner-raised slope or steep slope with track on upper part */
				DrawShoreTile(ti->tileh);
			} else {
				/* single-corner-raised slope with track on upper part */
				DrawGroundSprite(SPR_FLAT_WATER_TILE, PAL_NONE);
			}
		} else {
			SpriteID image;

			switch (rgt) {
				case RailGroundType::Barren:       image = SPR_FLAT_BARE_LAND;  break;
				case RailGroundType::SnowOrDesert: image = SPR_FLAT_SNOW_DESERT_TILE; break;
				default:                           image = SPR_FLAT_GRASS_TILE; break;
			}

			image += SlopeToSpriteOffset(ti->tileh);

			const SubSprite *sub = nullptr;
			if (draw_half_tile != Corner::Invalid) sub = &(_halftile_sub_sprite[draw_half_tile]);
			DrawGroundSprite(image, PAL_NONE, sub);
		}
	}

	bool no_combine = ti->tileh == SLOPE_FLAT && rti->flags.Test(RailTypeFlag::NoSpriteCombine);
	const auto terrain = buried ? TileContext::Underground : TileContext::Normal;
	SpriteID overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay, terrain);
	SpriteID ground = GetCustomRailSprite(rti, ti->tile, no_combine ? RailSpriteType::GroundComplete : RailSpriteType::Ground, terrain);
	TrackBits pbs = TRACK_BIT_NONE;
	if (_settings_client.gui.show_track_reservation) {
		pbs = (buried ? _underground_reservations.GetReservedTracks(ti->tile, ti->z / int(TILE_HEIGHT)) : GetReservedTrackbits(ti->tile)) & track;
	}

	const SubSprite *sub = nullptr;
	if (draw_half_tile != Corner::Invalid) {
		sub = &(_dual_track_halftile_sub_sprite[draw_half_tile]);
	}

	if (track == TRACK_BIT_NONE) {
		/* Half-tile foundation, no track here? */
	} else if (no_combine) {
		/* Use trackbits as direct index from ground sprite, subtract 1
		 * because there is no sprite for no bits. */
		DrawGroundSprite(ground + track - 1, PAL_NONE, sub);

		/* Draw reserved track bits */
		if (pbs & TRACK_BIT_X)     DrawGroundSprite(overlay + RailTrackOffset::X, PALETTE_CRASH);
		if (pbs & TRACK_BIT_Y)     DrawGroundSprite(overlay + RailTrackOffset::Y, PALETTE_CRASH);
		if (pbs & TRACK_BIT_UPPER) DrawTrackSprite(overlay + RailTrackOffset::N, PALETTE_CRASH, ti, SLOPE_N, sub);
		if (pbs & TRACK_BIT_LOWER) DrawTrackSprite(overlay + RailTrackOffset::S, PALETTE_CRASH, ti, SLOPE_S, sub);
		if (pbs & TRACK_BIT_RIGHT) DrawTrackSprite(overlay + RailTrackOffset::E, PALETTE_CRASH, ti, SLOPE_E, sub);
		if (pbs & TRACK_BIT_LEFT)  DrawTrackSprite(overlay + RailTrackOffset::W, PALETTE_CRASH, ti, SLOPE_W, sub);
	} else if (ti->tileh == SLOPE_NW && track == TRACK_BIT_Y) {
		DrawGroundSprite(ground + RailTrackOffset::SlopeNW, PAL_NONE);
		if (pbs != TRACK_BIT_NONE) DrawGroundSprite(overlay + RailTrackOffset::SlopeNW, PALETTE_CRASH);
	} else if (ti->tileh == SLOPE_NE && track == TRACK_BIT_X) {
		DrawGroundSprite(ground + RailTrackOffset::SlopeNE, PAL_NONE);
		if (pbs != TRACK_BIT_NONE) DrawGroundSprite(overlay + RailTrackOffset::SlopeNE, PALETTE_CRASH);
	} else if (ti->tileh == SLOPE_SE && track == TRACK_BIT_Y) {
		DrawGroundSprite(ground + RailTrackOffset::SlopeSE, PAL_NONE);
		if (pbs != TRACK_BIT_NONE) DrawGroundSprite(overlay + RailTrackOffset::SlopeSE, PALETTE_CRASH);
	} else if (ti->tileh == SLOPE_SW && track == TRACK_BIT_X) {
		DrawGroundSprite(ground + RailTrackOffset::SlopeSW, PAL_NONE);
		if (pbs != TRACK_BIT_NONE) DrawGroundSprite(overlay + RailTrackOffset::SlopeSW, PALETTE_CRASH);
	} else {
		switch (track) {
			/* Draw single ground sprite when not overlapping. No track overlay
			 * is necessary for these sprites. */
			case TRACK_BIT_X:     DrawGroundSprite(ground + RailTrackOffset::X, PAL_NONE); break;
			case TRACK_BIT_Y:     DrawGroundSprite(ground + RailTrackOffset::Y, PAL_NONE); break;
			case TRACK_BIT_UPPER: DrawTrackSprite(ground + RailTrackOffset::N, PAL_NONE, ti, SLOPE_N, sub); break;
			case TRACK_BIT_LOWER: DrawTrackSprite(ground + RailTrackOffset::S, PAL_NONE, ti, SLOPE_S, sub); break;
			case TRACK_BIT_RIGHT: DrawTrackSprite(ground + RailTrackOffset::E, PAL_NONE, ti, SLOPE_E, sub); break;
			case TRACK_BIT_LEFT:  DrawTrackSprite(ground + RailTrackOffset::W, PAL_NONE, ti, SLOPE_W, sub); break;
			case TRACK_BIT_CROSS: DrawGroundSprite(ground + RailTrackOffset::CrossingXY, PAL_NONE); break;
			case TRACK_BIT_HORZ:  DrawTrackSprite(ground + RailTrackOffset::N, PAL_NONE, ti, SLOPE_N);
			                      DrawTrackSprite(ground + RailTrackOffset::S, PAL_NONE, ti, SLOPE_S); break;
			case TRACK_BIT_VERT:  DrawTrackSprite(ground + RailTrackOffset::E, PAL_NONE, ti, SLOPE_E);
			                      DrawTrackSprite(ground + RailTrackOffset::W, PAL_NONE, ti, SLOPE_W); break;

			default:
				/* We're drawing a junction tile */
				if ((track & TRACK_BIT_3WAY_NE) == 0) {
					DrawGroundSprite(ground + RailTrackOffset::JunctionSW, PAL_NONE);
				} else if ((track & TRACK_BIT_3WAY_SW) == 0) {
					DrawGroundSprite(ground + RailTrackOffset::JunctionNE, PAL_NONE);
				} else if ((track & TRACK_BIT_3WAY_NW) == 0) {
					DrawGroundSprite(ground + RailTrackOffset::JunctionSE, PAL_NONE);
				} else if ((track & TRACK_BIT_3WAY_SE) == 0) {
					DrawGroundSprite(ground + RailTrackOffset::JunctionNW, PAL_NONE);
				} else {
					DrawGroundSprite(ground + RailTrackOffset::JunctionNSEW, PAL_NONE);
				}

				/* Mask out PBS bits as we shall draw them afterwards anyway. */
				track &= ~pbs;

				/* Draw regular track bits */
				if (track & TRACK_BIT_X)     DrawGroundSprite(overlay + RailTrackOffset::X, PAL_NONE);
				if (track & TRACK_BIT_Y)     DrawGroundSprite(overlay + RailTrackOffset::Y, PAL_NONE);
				if (track & TRACK_BIT_UPPER) DrawGroundSprite(overlay + RailTrackOffset::N, PAL_NONE, sub);
				if (track & TRACK_BIT_LOWER) DrawGroundSprite(overlay + RailTrackOffset::S, PAL_NONE, sub);
				if (track & TRACK_BIT_RIGHT) DrawGroundSprite(overlay + RailTrackOffset::E, PAL_NONE, sub);
				if (track & TRACK_BIT_LEFT)  DrawGroundSprite(overlay + RailTrackOffset::W, PAL_NONE, sub);
		}

		/* Draw reserved track bits */
		if (pbs & TRACK_BIT_X)     DrawGroundSprite(overlay + RailTrackOffset::X, PALETTE_CRASH, sub);
		if (pbs & TRACK_BIT_Y)     DrawGroundSprite(overlay + RailTrackOffset::Y, PALETTE_CRASH, sub);
		if (pbs & TRACK_BIT_UPPER) DrawTrackSprite(overlay + RailTrackOffset::N, PALETTE_CRASH, ti, SLOPE_N, sub);
		if (pbs & TRACK_BIT_LOWER) DrawTrackSprite(overlay + RailTrackOffset::S, PALETTE_CRASH, ti, SLOPE_S, sub);
		if (pbs & TRACK_BIT_RIGHT) DrawTrackSprite(overlay + RailTrackOffset::E, PALETTE_CRASH, ti, SLOPE_E, sub);
		if (pbs & TRACK_BIT_LEFT)  DrawTrackSprite(overlay + RailTrackOffset::W, PALETTE_CRASH, ti, SLOPE_W, sub);
	}

	if (IsValidCorner(halftile_corner) && (draw_half_tile == halftile_corner || draw_half_tile == Corner::Invalid)) {
		DrawFoundation(ti, HalftileFoundation(halftile_corner));
		overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay, TileContext::UpperHalftile);
		ground = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Ground, TileContext::UpperHalftile);

		/* Draw higher halftile-overlay: Use the sloped sprites with three corners raised. They probably best fit the lightning. */
		Slope fake_slope = SlopeWithThreeCornersRaised(OppositeCorner(halftile_corner));

		SpriteID image;
		switch (rgt) {
			case RailGroundType::Barren: image = SPR_FLAT_BARE_LAND; break;
			case RailGroundType::SnowOrDesert:
			case RailGroundType::HalfTileSnow: image = SPR_FLAT_SNOW_DESERT_TILE; break;
			default: image = SPR_FLAT_GRASS_TILE; break;
		}

		image += SlopeToSpriteOffset(fake_slope);

		DrawGroundSprite(image, PAL_NONE, &(_halftile_sub_sprite[halftile_corner]));

		track = CornerToTrackBits(halftile_corner);

		int offset;
		switch (track) {
			default: NOT_REACHED();
			case TRACK_BIT_UPPER: offset = to_underlying(RailTrackOffset::N); break;
			case TRACK_BIT_LOWER: offset = to_underlying(RailTrackOffset::S); break;
			case TRACK_BIT_RIGHT: offset = to_underlying(RailTrackOffset::E); break;
			case TRACK_BIT_LEFT:  offset = to_underlying(RailTrackOffset::W); break;
		}

		DrawTrackSprite(ground + offset, PAL_NONE, ti, fake_slope);
		if (_settings_client.gui.show_track_reservation && HasReservedTracks(ti->tile, track)) {
			DrawTrackSprite(overlay + offset, PALETTE_CRASH, ti, fake_slope);
		}
	}
}

/**
 * Returns which of the 5 junction-'Rail underlays' to use for the given track bits.
 * See https://newgrf-specs.tt-wiki.net/wiki/Action3/Railtypes for the cases.
 * @pre The track bits describe a junction, so at least two bits are set.
 * @param track The track bits to consider.
 * @return The offset in the five junction ground sprites.
 */
static int GetJunctionGroundSpriteOffset(TrackBits track)
{
	/* If none of the tracks end up in the NE corner, return the ground sprite
	 * where the NE of the tile is not covered. Repeat for the other directions.
	 * What remains are junctions where all directions are covered. */
	if ((track & TRACK_BIT_3WAY_NE) == 0) return 0;
	if ((track & TRACK_BIT_3WAY_SW) == 0) return 1;
	if ((track & TRACK_BIT_3WAY_NW) == 0) return 2;
	if ((track & TRACK_BIT_3WAY_SE) == 0) return 3;
	return 4;
}

/**
 * Draw ground sprite and track bits
 * @param ti TileInfo
 * @param track TrackBits to draw
 * @param rt Rail type
 * @param half_tile Half tile corner
 */
void DrawTrackBits(TileInfo *ti, TrackBits track, RailType rt, RailGroundType rgt, bool is_bridge, Corner halftile_corner, Corner draw_half_tile)
{
	const RailTypeInfo *rti = GetRailTypeInfo(rt);

	if (rti->UsesOverlay()) {
		DrawTrackBitsOverlay(ti, track, rti, rgt, is_bridge, halftile_corner, draw_half_tile);
		return;
	}

	SpriteID image;
	PaletteID pal = PAL_NONE;
	const SubSprite *sub = nullptr;
	bool junction = false;

	if (halftile_corner != Corner::Invalid) {
		track &= ~CornerToTrackBits(halftile_corner);
	}
	if (draw_half_tile != Corner::Invalid) {
		sub = &(_dual_track_halftile_sub_sprite[draw_half_tile]);
	}

	/* Select the sprite to use. */
	if (track == 0 && draw_half_tile != Corner::Invalid) {
		image = 0;
	} else if (track == 0) {
		/* Clear ground (only track on halftile foundation) */
		if (rgt == RailGroundType::HalfTileWater) {
			if (IsSteepSlope(ti->tileh)) {
				DrawShoreTile(ti->tileh);
				image = 0;
			} else {
				image = SPR_FLAT_WATER_TILE;
			}
		} else {
			switch (rgt) {
				case RailGroundType::Barren: image = SPR_FLAT_BARE_LAND; break;
				case RailGroundType::SnowOrDesert: image = SPR_FLAT_SNOW_DESERT_TILE; break;
				default: image = SPR_FLAT_GRASS_TILE; break;
			}
			image += SlopeToSpriteOffset(ti->tileh);
		}
	} else {
		if (ti->tileh != SLOPE_FLAT) {
			/* track on non-flat ground */
			image = _track_sloped_sprites[ti->tileh] + rti->base_sprites.track_y;
		} else {
			/* track on flat ground */
			switch (track) {
				/* single track, select combined track + ground sprite*/
				case TRACK_BIT_Y:     image = rti->base_sprites.track_y;     break;
				case TRACK_BIT_X:     image = rti->base_sprites.track_y + 1; break;
				case TRACK_BIT_UPPER: image = rti->base_sprites.track_y + 2; break;
				case TRACK_BIT_LOWER: image = rti->base_sprites.track_y + 3; break;
				case TRACK_BIT_RIGHT: image = rti->base_sprites.track_y + 4; break;
				case TRACK_BIT_LEFT:  image = rti->base_sprites.track_y + 5; break;
				case TRACK_BIT_CROSS: image = rti->base_sprites.track_y + 6; break;

				/* double diagonal track, select combined track + ground sprite*/
				case TRACK_BIT_HORZ:  image = rti->base_sprites.track_ns;     break;
				case TRACK_BIT_VERT:  image = rti->base_sprites.track_ns + 1; break;

				/* junction, select only ground sprite, handle track sprite later */
				default:
					junction = true;
					image = rti->base_sprites.ground + GetJunctionGroundSpriteOffset(track);
					break;
			}
		}

		switch (rgt) {
			case RailGroundType::Barren: pal = PALETTE_TO_BARE_LAND; break;
			case RailGroundType::SnowOrDesert: image += rti->snow_offset; break;
			case RailGroundType::HalfTileWater: {
				/* three-corner-raised slope */
				DrawShoreTile(ti->tileh);
				Corner track_corner = OppositeCorner(GetHighestSlopeCorner(ComplementSlope(ti->tileh)));
				sub = &(_halftile_sub_sprite[track_corner]);
				break;
			}
			default: break;
		}
	}

	if (image != 0) DrawGroundSprite(image, pal, sub);

	/* Draw track pieces individually for junction tiles */
	if (junction) {
		if (track & TRACK_BIT_X)     DrawGroundSprite(rti->base_sprites.single_x, PAL_NONE);
		if (track & TRACK_BIT_Y)     DrawGroundSprite(rti->base_sprites.single_y, PAL_NONE);
		if (track & TRACK_BIT_UPPER) DrawGroundSprite(rti->base_sprites.single_n, PAL_NONE);
		if (track & TRACK_BIT_LOWER) DrawGroundSprite(rti->base_sprites.single_s, PAL_NONE);
		if (track & TRACK_BIT_LEFT)  DrawGroundSprite(rti->base_sprites.single_w, PAL_NONE);
		if (track & TRACK_BIT_RIGHT) DrawGroundSprite(rti->base_sprites.single_e, PAL_NONE);
	}

	/* PBS debugging, draw reserved tracks darker */
	if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation) {
		/* Get reservation, but mask track on halftile slope */
		TrackBits pbs = GetReservedTrackbits(ti->tile) & track;
		if (pbs & TRACK_BIT_X) {
			if (ti->tileh == SLOPE_FLAT || ti->tileh == SLOPE_ELEVATED) {
				DrawGroundSprite(rti->base_sprites.single_x, PALETTE_CRASH);
			} else {
				DrawGroundSprite(_track_sloped_sprites[ti->tileh] + rti->base_sprites.single_sloped - 20, PALETTE_CRASH);
			}
		}
		if (pbs & TRACK_BIT_Y) {
			if (ti->tileh == SLOPE_FLAT || ti->tileh == SLOPE_ELEVATED) {
				DrawGroundSprite(rti->base_sprites.single_y, PALETTE_CRASH);
			} else {
				DrawGroundSprite(_track_sloped_sprites[ti->tileh] + rti->base_sprites.single_sloped - 20, PALETTE_CRASH);
			}
		}
		if (pbs & TRACK_BIT_UPPER) DrawGroundSprite(rti->base_sprites.single_n, PALETTE_CRASH, nullptr, 0, ti->tileh & SLOPE_N ? -(int)TILE_HEIGHT : 0);
		if (pbs & TRACK_BIT_LOWER) DrawGroundSprite(rti->base_sprites.single_s, PALETTE_CRASH, nullptr, 0, ti->tileh & SLOPE_S ? -(int)TILE_HEIGHT : 0);
		if (pbs & TRACK_BIT_LEFT)  DrawGroundSprite(rti->base_sprites.single_w, PALETTE_CRASH, nullptr, 0, ti->tileh & SLOPE_W ? -(int)TILE_HEIGHT : 0);
		if (pbs & TRACK_BIT_RIGHT) DrawGroundSprite(rti->base_sprites.single_e, PALETTE_CRASH, nullptr, 0, ti->tileh & SLOPE_E ? -(int)TILE_HEIGHT : 0);
	}

	if (IsValidCorner(halftile_corner) && (draw_half_tile == halftile_corner || draw_half_tile == Corner::Invalid)) {
		DrawFoundation(ti, HalftileFoundation(halftile_corner));

		/* Draw higher halftile-overlay: Use the sloped sprites with three corners raised. They probably best fit the lightning. */
		Slope fake_slope = SlopeWithThreeCornersRaised(OppositeCorner(halftile_corner));
		image = _track_sloped_sprites[fake_slope] + rti->base_sprites.track_y;
		pal = PAL_NONE;
		switch (rgt) {
			case RailGroundType::Barren: pal = PALETTE_TO_BARE_LAND; break;
			case RailGroundType::SnowOrDesert:
			case RailGroundType::HalfTileSnow: image += rti->snow_offset; break; // higher part has snow in this case too
			default: break;
		}
		DrawGroundSprite(image, pal, &(_halftile_sub_sprite[halftile_corner]));

		if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && HasReservedTracks(ti->tile, CornerToTrackBits(halftile_corner))) {
			static constexpr CornerIndexArray<uint8_t> corner_to_track_sprite = {3, 1, 2, 0};
			DrawGroundSprite(corner_to_track_sprite[halftile_corner] + rti->base_sprites.single_n, PALETTE_CRASH, nullptr, 0, -static_cast<int>(TILE_HEIGHT));
		}
	}
}

void DrawTrackBits(TileInfo *ti, TrackBits track)
{
	const bool is_bridge = IsTileType(ti->tile, TileType::TunnelBridge);
	RailGroundType rgt = GetRailOrBridgeGroundType(ti);
	Foundation f = is_bridge ? Foundation::Leveled : GetRailFoundation(ti->tileh, track);
	Corner halftile_corner = Corner::Invalid;

	if (IsNonContinuousFoundation(f)) {
		/* Save halftile corner */
		halftile_corner = (f == Foundation::SteepBoth ? GetHighestSlopeCorner(ti->tileh) : GetHalftileFoundationCorner(f));
		/* Draw lower part first */
		f = (f == Foundation::SteepBoth ? Foundation::SteepLower : Foundation::None);
	}

	DrawFoundation(ti, f);
	/* DrawFoundation modifies ti */

	RailType rt1 = GetRailType(ti->tile);
	RailType rt2 = GetTileSecondaryRailTypeIfValid(ti->tile);
	if (rt2 == INVALID_RAILTYPE || rt1 == rt2) {
		DrawTrackBits(ti, track, rt1, rgt, is_bridge, halftile_corner, Corner::Invalid);
	} else {
		const bool is_bridge = IsTileType(ti->tile, TileType::TunnelBridge);
		TrackBits primary_track = track & (is_bridge ? GetAcrossBridgePossibleTrackBits(ti->tile) : TRACK_BIT_RT_1);
		TrackBits secondary_track = track ^ primary_track;
		assert((primary_track & (TRACK_BIT_HORZ | TRACK_BIT_VERT)) == primary_track);
		assert((primary_track & (primary_track - 1)) == 0);
		Track primary = FindFirstTrack(primary_track);

		// TRACK_UPPER 2 -> Corner::N 3
		// TRACK_LOWER 3 -> Corner::S 1
		// TRACK_LEFT  4 -> Corner::W 0
		// TRACK_RIGHT 5 -> Corner::E 2
		Corner primary_corner = (Corner) ((0x870 >> (primary * 2)) & 3);
		if (halftile_corner == primary_corner) {
			std::swap(primary_track, secondary_track);
			std::swap(rt1, rt2);
			primary_corner = OppositeCorner(primary_corner);
		}
		if (halftile_corner == Corner::Invalid) {
			// draw ground sprite
			SpriteID image;

			switch (rgt) {
				case RailGroundType::Barren:       image = SPR_FLAT_BARE_LAND;  break;
				case RailGroundType::SnowOrDesert: image = SPR_FLAT_SNOW_DESERT_TILE; break;
				default:                           image = SPR_FLAT_GRASS_TILE; break;
			}
			image += SlopeToSpriteOffset(ti->tileh);
			DrawGroundSprite(image, PAL_NONE);
		}
		DrawTrackBits(ti, primary_track, rt1, rgt, is_bridge, halftile_corner, primary_corner);
		DrawTrackBits(ti, secondary_track, rt2, rgt, is_bridge, halftile_corner, OppositeCorner(primary_corner));
	}
}

void DrawSignals(TileIndex tile, TrackBits rails, const RailTypeInfo *rti)
{
	auto MAYBE_DRAW_SIGNAL = [&](uint8_t signalbit, SignalOffsets image, uint pos, Track track) {
		if (IsSignalPresent(tile, signalbit)) DrawSingleSignal(tile, rti, track, GetSingleSignalState(tile, signalbit), image, pos);
	};

	if (!(rails & TRACK_BIT_Y)) {
		if (!(rails & TRACK_BIT_X)) {
			if (rails & TRACK_BIT_LEFT) {
				MAYBE_DRAW_SIGNAL(2, SIGNAL_TO_NORTH, 0, TRACK_LEFT);
				MAYBE_DRAW_SIGNAL(3, SIGNAL_TO_SOUTH, 1, TRACK_LEFT);
			}
			if (rails & TRACK_BIT_RIGHT) {
				MAYBE_DRAW_SIGNAL(0, SIGNAL_TO_NORTH, 2, TRACK_RIGHT);
				MAYBE_DRAW_SIGNAL(1, SIGNAL_TO_SOUTH, 3, TRACK_RIGHT);
			}
			if (rails & TRACK_BIT_UPPER) {
				MAYBE_DRAW_SIGNAL(3, SIGNAL_TO_WEST, 4, TRACK_UPPER);
				MAYBE_DRAW_SIGNAL(2, SIGNAL_TO_EAST, 5, TRACK_UPPER);
			}
			if (rails & TRACK_BIT_LOWER) {
				MAYBE_DRAW_SIGNAL(1, SIGNAL_TO_WEST, 6, TRACK_LOWER);
				MAYBE_DRAW_SIGNAL(0, SIGNAL_TO_EAST, 7, TRACK_LOWER);
			}
		} else {
			MAYBE_DRAW_SIGNAL(3, SIGNAL_TO_SOUTHWEST, 8, TRACK_X);
			MAYBE_DRAW_SIGNAL(2, SIGNAL_TO_NORTHEAST, 9, TRACK_X);
		}
	} else {
		MAYBE_DRAW_SIGNAL(3, SIGNAL_TO_SOUTHEAST, 10, TRACK_Y);
		MAYBE_DRAW_SIGNAL(2, SIGNAL_TO_NORTHWEST, 11, TRACK_Y);
	}
}

/** @copydoc DrawTileProc */
static void DrawTile_Rail(TileInfo *ti, DrawTileProcParams params)
{
	const RailTypeInfo *rti = GetRailTypeInfo(GetRailType(ti->tile));
	PaletteID pal = GetCompanyPalette(GetTileOwner(ti->tile));

	if (IsPlainRail(ti->tile)) {
		if (!IsBridgeAbove(ti->tile) && params.min_visible_height > std::max<int>(SIGNAL_DIRTY_TOP, (TILE_HEIGHT + BB_HEIGHT_UNDER_BRIDGE) * ZOOM_BASE) && !_signal_sprite_oversized) return;

		TrackBits rails = GetTrackBits(ti->tile);

		DrawTrackBits(ti, rails);

		if (_display_opt.Test(DisplayOption::FullDetail)) DrawTrackDetails(ti, rti, GetRailGroundType(ti->tile), pal);

		const RailType secondary_railtype = GetTileSecondaryRailTypeIfValid(ti->tile);

		if (HasRailCatenaryDrawn(GetRailType(ti->tile), secondary_railtype)) DrawRailCatenary(ti);

		if (HasSignals(ti->tile)) {
			if (rails == TRACK_BIT_VERT) {
				const RailTypeInfo *rti2 = GetRailTypeInfo(secondary_railtype);
				if (IsSignalPresent(ti->tile, 2)) DrawSingleSignal(ti->tile, rti,   TRACK_LEFT, GetSingleSignalState(ti->tile, 2), SIGNAL_TO_NORTH, 0);
				if (IsSignalPresent(ti->tile, 3)) DrawSingleSignal(ti->tile, rti,   TRACK_LEFT, GetSingleSignalState(ti->tile, 3), SIGNAL_TO_SOUTH, 1);
				if (IsSignalPresent(ti->tile, 0)) DrawSingleSignal(ti->tile, rti2, TRACK_RIGHT, GetSingleSignalState(ti->tile, 0), SIGNAL_TO_NORTH, 2);
				if (IsSignalPresent(ti->tile, 1)) DrawSingleSignal(ti->tile, rti2, TRACK_RIGHT, GetSingleSignalState(ti->tile, 1), SIGNAL_TO_SOUTH, 3);
			} else if (rails == TRACK_BIT_HORZ) {
				const RailTypeInfo *rti2 = GetRailTypeInfo(secondary_railtype);
				if (IsSignalPresent(ti->tile, 3)) DrawSingleSignal(ti->tile, rti,  TRACK_UPPER, GetSingleSignalState(ti->tile, 3), SIGNAL_TO_WEST, 4);
				if (IsSignalPresent(ti->tile, 2)) DrawSingleSignal(ti->tile, rti,  TRACK_UPPER, GetSingleSignalState(ti->tile, 2), SIGNAL_TO_EAST, 5);
				if (IsSignalPresent(ti->tile, 1)) DrawSingleSignal(ti->tile, rti2, TRACK_LOWER, GetSingleSignalState(ti->tile, 1), SIGNAL_TO_WEST, 6);
				if (IsSignalPresent(ti->tile, 0)) DrawSingleSignal(ti->tile, rti2, TRACK_LOWER, GetSingleSignalState(ti->tile, 0), SIGNAL_TO_EAST, 7);
			} else {
				DrawSignals(ti->tile, rails, rti);
			}
		}
	} else {
		/* draw depot */
		const DrawTileSprites *dts;
		const bool external = Depot::GetByTile(ti->tile)->is_external_connection;
		const bool invisible = external || IsInvisibilitySet(TransparencyOption::Buildings);

		if (ti->tileh != SLOPE_FLAT) DrawFoundation(ti, Foundation::Leveled);

		if (invisible) {
			/* Draw rail instead of depot */
			dts = &_depot_invisible_gfx_table[GetRailDepotDirection(ti->tile)];
		} else {
			dts = &_depot_gfx_table[GetRailDepotDirection(ti->tile)];
		}

		SpriteID image;
		if (rti->UsesOverlay()) {
			image = SPR_FLAT_GRASS_TILE;
		} else {
			image = dts->ground.sprite;
			if (image != SPR_FLAT_GRASS_TILE) image += rti->GetRailtypeSpriteOffset();
		}

		/* Adjust ground tile for desert and snow. */
		if (IsSnowOrDesertRailGround(ti->tile)) {
			if (image != SPR_FLAT_GRASS_TILE) {
				image += rti->snow_offset; // tile with tracks
			} else {
				image = SPR_FLAT_SNOW_DESERT_TILE; // flat ground
			}
		}

		DrawGroundSprite(image, GroundSpritePaletteTransform(image, PAL_NONE, pal));

		if (rti->UsesOverlay()) {
			SpriteID ground = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Ground);

			switch (GetRailDepotDirection(ti->tile)) {
				case DiagDirection::NE:
					if (!invisible) break;
					[[fallthrough]];
				case DiagDirection::SW:
					DrawGroundSprite(ground + RailTrackOffset::X, PAL_NONE);
					break;
				case DiagDirection::NW:
					if (!invisible) break;
					[[fallthrough]];
				case DiagDirection::SE:
					DrawGroundSprite(ground + RailTrackOffset::Y, PAL_NONE);
					break;
				default:
					break;
			}

			if (_settings_client.gui.show_track_reservation && HasDepotReservation(ti->tile)) {
				SpriteID overlay = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Overlay);

				switch (GetRailDepotDirection(ti->tile)) {
					case DiagDirection::NE:
						if (!invisible) break;
						[[fallthrough]];
					case DiagDirection::SW:
						DrawGroundSprite(overlay + RailTrackOffset::X, PALETTE_CRASH);
						break;
					case DiagDirection::NW:
						if (!invisible) break;
						[[fallthrough]];
					case DiagDirection::SE:
						DrawGroundSprite(overlay + RailTrackOffset::Y, PALETTE_CRASH);
						break;
					default:
						break;
				}
			}
		} else {
			/* PBS debugging, draw reserved tracks darker */
			if (_game_mode != GameMode::Menu && _settings_client.gui.show_track_reservation && HasDepotReservation(ti->tile)) {
				switch (GetRailDepotDirection(ti->tile)) {
					case DiagDirection::NE:
						if (!invisible) break;
						[[fallthrough]];
					case DiagDirection::SW:
						DrawGroundSprite(rti->base_sprites.single_x, PALETTE_CRASH);
						break;
					case DiagDirection::NW:
						if (!invisible) break;
						[[fallthrough]];
					case DiagDirection::SE:
						DrawGroundSprite(rti->base_sprites.single_y, PALETTE_CRASH);
						break;
					default:
						break;
				}
			}
		}
		if (HasRailCatenaryDrawn(GetRailType(ti->tile))) DrawRailCatenary(ti);

		if (!external) {
			int depot_sprite = GetCustomRailSprite(rti, ti->tile, RailSpriteType::Depot);
			int relocation = depot_sprite != 0 ? depot_sprite - SPR_RAIL_DEPOT_SE_1 : rti->GetRailtypeSpriteOffset();
			DrawRailTileSeq(ti, dts, TransparencyOption::Buildings, relocation, 0, pal);
		}
	}
	DrawBridgeMiddle(ti);
}

/**
 * Draw train depot sprite in the UI.
 * @param x X position.
 * @param y Y position.
 * @param dir Direction of depot.
 * @param railtype Railtype of depot.
 */
void DrawTrainDepotSprite(int x, int y, DiagDirection dir, RailType railtype)
{
	const DrawTileSprites *dts = &_depot_gfx_table[dir];
	const RailTypeInfo *rti = GetRailTypeInfo(railtype);
	SpriteID image = rti->UsesOverlay() ? SPR_FLAT_GRASS_TILE : dts->ground.sprite;
	uint32_t offset = rti->GetRailtypeSpriteOffset();

	if (image != SPR_FLAT_GRASS_TILE) image += offset;
	PaletteID palette = GetCompanyPalette(_local_company);

	DrawSprite(image, PAL_NONE, x, y);

	if (rti->UsesOverlay()) {
		SpriteID ground = GetCustomRailSprite(rti, INVALID_TILE, RailSpriteType::Ground);

		switch (dir) {
			case DiagDirection::SW: DrawSprite(ground + RailTrackOffset::X, PAL_NONE, x, y); break;
			case DiagDirection::SE: DrawSprite(ground + RailTrackOffset::Y, PAL_NONE, x, y); break;
			default: break;
		}
	}
	int depot_sprite = GetCustomRailSprite(rti, INVALID_TILE, RailSpriteType::Depot);
	if (depot_sprite != 0) offset = depot_sprite - SPR_RAIL_DEPOT_SE_1;

	DrawRailTileSeqInGUI(x, y, dts, offset, 0, palette);
}

/** @copydoc GetSlopePixelZProc */
static int GetSlopePixelZ_Rail(TileIndex tile, uint x, uint y, [[maybe_unused]] bool ground_vehicle)
{
	if (IsPlainRail(tile)) {
		auto [tileh, z] = GetTilePixelSlope(tile);
		if (tileh == SLOPE_FLAT) return z;

		z += ApplyPixelFoundationToSlope(GetRailFoundation(tileh, GetTrackBits(tile)), tileh);
		return z + GetPartialPixelZ(x & 0xF, y & 0xF, tileh);
	} else {
		return GetTileMaxPixelZ(tile);
	}
}

/** @copydoc GetFoundationProc */
static Foundation GetFoundation_Rail(TileIndex tile, Slope tileh)
{
	return IsPlainRail(tile) ? GetRailFoundation(tileh, GetTrackBits(tile)) : FlatteningFoundation(tileh);
}

RailGroundType RailTrackToFence(TileIndex tile, TrackBits rail)
{
	Owner owner = GetTileOwner(tile);
	DiagDirections fences{};

	for (DiagDirection d : EnumRange(DiagDirection::End)) {
		static constexpr DiagDirectionIndexArray<TrackBits> dir_to_trackbits{TRACK_BIT_3WAY_NE, TRACK_BIT_3WAY_SE, TRACK_BIT_3WAY_SW, TRACK_BIT_3WAY_NW};

		/* Track bit on this edge => no fence. */
		if ((rail & dir_to_trackbits[d]) != TRACK_BIT_NONE) continue;

		TileIndex tile2 = tile + TileOffsByDiagDir(d);

		/* Show fences if it's a house, industry, object, road, tunnelbridge or not owned by us. */
		if (!IsValidTile(tile2) || IsTileType(tile2, TileType::House) || IsTileType(tile2, TileType::Industry) ||
				IsTileType(tile2, TileType::Road) || (IsTileType(tile2, TileType::Object) && !IsObjectType(tile2, OBJECT_OWNED_LAND)) || IsTileType(tile2, TileType::TunnelBridge) || !IsTileOwner(tile2, owner)) {
			fences.Set(d);
		}
	}

	RailGroundType new_ground;
	switch (fences.base()) {
		case DiagDirections{}.base(): new_ground = RailGroundType::Grass; break;
		case DiagDirections{DiagDirection::NE}.base(): new_ground = RailGroundType::FenceNE; break;
		case DiagDirections{DiagDirection::SE}.base(): new_ground = RailGroundType::FenceSE; break;
		case DiagDirections{DiagDirection::SW}.base(): new_ground = RailGroundType::FenceSW; break;
		case DiagDirections{DiagDirection::NW}.base(): new_ground = RailGroundType::FenceNW; break;
		case DiagDirections{DiagDirection::NE, DiagDirection::SW}.base(): new_ground = RailGroundType::FenceNESW; break;
		case DiagDirections{DiagDirection::SE, DiagDirection::NW}.base(): new_ground = RailGroundType::FenceSENW; break;
		case DiagDirections{DiagDirection::NE, DiagDirection::SE}.base(): new_ground = RailGroundType::FenceVert1; break;
		case DiagDirections{DiagDirection::NE, DiagDirection::NW}.base(): new_ground = RailGroundType::FenceHoriz2; break;
		case DiagDirections{DiagDirection::SE, DiagDirection::SW}.base(): new_ground = RailGroundType::FenceHoriz1; break;
		case DiagDirections{DiagDirection::SW, DiagDirection::NW}.base(): new_ground = RailGroundType::FenceVert2; break;
		default: NOT_REACHED();
	}
	return new_ground;
}

/** @copydoc TileLoopProc */
static void TileLoop_Rail(TileIndex tile)
{
	RailGroundType old_ground = GetRailGroundType(tile);
	RailGroundType new_ground;

	if (old_ground == RailGroundType::HalfTileWater) {
		TileLoop_Water(tile);
		return;
	}

	switch (_settings_game.game_creation.landscape) {
		case LandscapeType::Arctic: {
			auto [slope, z] = GetTileSlopeZ(tile);
			bool half = false;

			/* for non-flat track, use lower part of track
			 * in other cases, use the highest part with track */
			if (IsPlainRail(tile)) {
				TrackBits track = GetTrackBits(tile);
				Foundation f = GetRailFoundation(slope, track);

				switch (f) {
					case Foundation::None:
						/* no foundation - is the track on the upper side of three corners raised tile? */
						if (IsSlopeWithThreeCornersRaised(slope)) z++;
						break;

					case Foundation::InclinedX:
					case Foundation::InclinedY:
						/* sloped track - is it on a steep slope? */
						if (IsSteepSlope(slope)) z++;
						break;

					case Foundation::SteepLower:
						/* only lower part of steep slope */
						z++;
						break;

					default:
						/* if it is a steep slope, then there is a track on higher part */
						if (IsSteepSlope(slope)) z++;
						z++;
						break;
				}

				half = IsNonContinuousFoundation(f);
			} else {
				/* is the depot on a non-flat tile? */
				if (slope != SLOPE_FLAT) z++;
			}

			/* 'z' is now the lowest part of the highest track bit -
			 * for sloped track, it is 'z' of lower part
			 * for two track bits, it is 'z' of higher track bit
			 * For non-continuous foundations (and STEEP_BOTH), 'half' is set */
			if (z > GetSnowLine()) {
				if (half && z - GetSnowLine() == 1) {
					/* track on non-continuous foundation, lower part is not under snow */
					new_ground = RailGroundType::HalfTileSnow;
				} else {
					new_ground = RailGroundType::SnowOrDesert;
				}
				goto set_ground;
			}
			break;
			}

		case LandscapeType::Tropic:
			if (GetTropicZone(tile) == TropicZone::Desert) {
				new_ground = RailGroundType::SnowOrDesert;
				goto set_ground;
			}
			break;

		default:
			break;
	}

	new_ground = RailGroundType::Grass;

	if (IsPlainRail(tile) && old_ground != RailGroundType::Barren) { // wait until bottom is green
		/* determine direction of fence */
		TrackBits rail = GetTrackBits(tile);
		new_ground = RailTrackToFence(tile, rail);
	}

set_ground:
	if (old_ground != new_ground) {
		SetRailGroundType(tile, new_ground);
		MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
	}
}


/** @copydoc GetTileTrackStatusProc */
static TrackStatus GetTileTrackStatus_Rail(TileIndex tile, TransportType mode, uint sub_mode, DiagDirection side)
{
	/* Case of half tile slope with water. */
	if (mode == TransportType::Water && IsPlainRail(tile) && GetRailGroundType(tile) == RailGroundType::HalfTileWater && IsSlopeWithOneCornerRaised(GetTileSlope(tile))) {
		TrackBits tb = GetTrackBits(tile);
		switch (tb) {
			default: NOT_REACHED();
			case TRACK_BIT_UPPER: tb = TRACK_BIT_LOWER; break;
			case TRACK_BIT_LOWER: tb = TRACK_BIT_UPPER; break;
			case TRACK_BIT_LEFT:  tb = TRACK_BIT_RIGHT; break;
			case TRACK_BIT_RIGHT: tb = TRACK_BIT_LEFT;  break;
		}
		return {TrackBitsToTrackdirBits(tb), TRACKDIR_BIT_NONE};
	}

	if (mode != TransportType::Rail) return {};

	TrackBits trackbits = TRACK_BIT_NONE;
	TrackdirBits red_signals = TRACKDIR_BIT_NONE;

	switch (GetRailTileType(tile)) {
		default: NOT_REACHED();
		case RailTileType::Normal:
			trackbits = GetTrackBits(tile);
			break;

		case RailTileType::Signals: {
			trackbits = GetTrackBits(tile);
			if (sub_mode & TTSSM_NO_RED_SIGNALS) break;
			uint8_t a = GetPresentSignals(tile);
			uint b = GetSignalStates(tile);

			b &= a;

			/* When signals are not present (in neither direction),
			 * we pretend them to be green. Otherwise, it depends on
			 * the signal type. For signals that are only active from
			 * one side, we set the missing signals explicitly to
			 * `green'. Otherwise, they implicitly become `red'. */
			if (!IsOnewaySignal(tile, TRACK_UPPER) || (a & SignalOnTrack(TRACK_UPPER)) == 0) b |= ~a & SignalOnTrack(TRACK_UPPER);
			if (!IsOnewaySignal(tile, TRACK_LOWER) || (a & SignalOnTrack(TRACK_LOWER)) == 0) b |= ~a & SignalOnTrack(TRACK_LOWER);

			if ((b & 0x8) == 0) red_signals |= (TRACKDIR_BIT_LEFT_N | TRACKDIR_BIT_X_NE | TRACKDIR_BIT_Y_SE | TRACKDIR_BIT_UPPER_E);
			if ((b & 0x4) == 0) red_signals |= (TRACKDIR_BIT_LEFT_S | TRACKDIR_BIT_X_SW | TRACKDIR_BIT_Y_NW | TRACKDIR_BIT_UPPER_W);
			if ((b & 0x2) == 0) red_signals |= (TRACKDIR_BIT_RIGHT_N | TRACKDIR_BIT_LOWER_E);
			if ((b & 0x1) == 0) red_signals |= (TRACKDIR_BIT_RIGHT_S | TRACKDIR_BIT_LOWER_W);

			break;
		}

		case RailTileType::Depot: {
			DiagDirection dir = GetRailDepotDirection(tile);

			if (side != DiagDirection::Invalid && side != dir) break;

			trackbits = DiagDirToDiagTrackBits(dir);
			break;
		}
	}

	return {TrackBitsToTrackdirBits(trackbits), red_signals};
}

/** @copydoc ClickTileProc */
static bool ClickTile_Rail(TileIndex tile)
{
	if (_ctrl_pressed && IsPlainRailTile(tile)) {
		TrackBits trackbits = TrackdirBitsToTrackBits(GetTileTrackdirBits(tile, TransportType::Rail, 0));

		if (trackbits & TRACK_BIT_VERT) { // N-S direction
			trackbits = (_tile_fract_coords.x <= _tile_fract_coords.y) ? TRACK_BIT_RIGHT : TRACK_BIT_LEFT;
		}

		if (trackbits & TRACK_BIT_HORZ) { // E-W direction
			trackbits = (_tile_fract_coords.x + _tile_fract_coords.y <= 15) ? TRACK_BIT_UPPER : TRACK_BIT_LOWER;
		}

		Track track = FindFirstTrack(trackbits);
		if (HasTrack(tile, track) && HasSignalOnTrack(tile, track)) {
			const bool programmable = IsPresignalProgrammable(tile, track);
			if (GetExistingTraceRestrictProgram(tile, track) != nullptr || !programmable) {
				ShowTraceRestrictProgramWindow(tile, track);
			}
			if (programmable) {
				ShowSignalProgramWindow(SignalReference(tile, track));
			}
			return true;
		}
	}

	if (!IsRailDepot(tile)) return false;

	ShowDepotWindow(tile, VehicleType::Train);
	return true;
}

/** @copydoc GetTileDescProc */
static void GetTileDesc_Rail(TileIndex tile, TileDesc &td)
{
	RailType rt = GetRailType(tile);
	const RailTypeInfo *rti = GetRailTypeInfo(rt);
	td.rail_speed = rti->max_speed;
	td.railtype = rti->strings.name;
	RailType secondary_rt = GetTileSecondaryRailTypeIfValid(tile);
	if (secondary_rt != rt && secondary_rt != INVALID_RAILTYPE) {
		const RailTypeInfo *secondary_rti = GetRailTypeInfo(secondary_rt);
		td.rail_speed2 = secondary_rti->max_speed;
		td.railtype2 = secondary_rti->strings.name;
	}
	td.owner[0] = GetTileOwner(tile);
	switch (GetRailTileType(tile)) {
		case RailTileType::Normal:
			td.str = STR_LAI_RAIL_DESCRIPTION_TRACK;
			break;

		case RailTileType::Signals: {
			static constexpr EnumIndexArray<EnumIndexArray<StringID, SignalType, SignalType::End>, SignalType, SignalType::End> signal_type{{{
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_PRESIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_EXITSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_PRESIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRESIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_EXITSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_EXITSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_EXITSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXITSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBOSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBSSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBS_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBS_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBS_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBS_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NOENTRYSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NOENTRY_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NOENTRY_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBS_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NOENTRY_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PROGSIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PROG_NOENTRY2SIGNALS
				},
				{
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NORMAL_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PRE_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_EXIT_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_COMBO_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PBS_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NOENTRY_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_PROG_NOENTRY2SIGNALS,
					STR_LAI_RAIL_DESCRIPTION_TRACK_WITH_NOENTRY2SIGNALS
				}
			}}};

			SignalType primary_signal;
			SignalType secondary_signal;
			int primary_style = -1;
			int secondary_style = -1;
			if (HasSignalOnTrack(tile, TRACK_UPPER)) {
				primary_signal = GetSignalType(tile, TRACK_UPPER);
				primary_style = GetSignalStyle(tile, TRACK_UPPER);
				if (HasSignalOnTrack(tile, TRACK_LOWER)) {
					secondary_signal = GetSignalType(tile, TRACK_LOWER);
					secondary_style = GetSignalStyle(tile, TRACK_LOWER);
				} else {
					secondary_signal = primary_signal;
				}
			} else {
				secondary_signal = primary_signal = GetSignalType(tile, TRACK_LOWER);
				primary_style = GetSignalStyle(tile, TRACK_LOWER);
			}

			td.str = signal_type[secondary_signal][primary_signal];

			if (primary_style > 0 || secondary_style > 0) {
				/* Add suffix about signal style */
				td.dparam[0] = td.str;
				td.dparam[1] = primary_style == 0 ? STR_BUILD_SIGNAL_DEFAULT_STYLE : _new_signal_styles[primary_style - 1].name;
				if (secondary_style >= 0) {
					td.dparam[2] = secondary_style == 0 ? STR_BUILD_SIGNAL_DEFAULT_STYLE : _new_signal_styles[secondary_style - 1].name;
					td.str = STR_LAI_RAIL_DESCRIPTION_TRACK_SIGNAL_STYLE2;
				} else {
					td.str = STR_LAI_RAIL_DESCRIPTION_TRACK_SIGNAL_STYLE;
				}
			}

			if (IsRestrictedSignal(tile)) {
				td.dparam[3] = td.dparam[2];
				td.dparam[2] = td.dparam[1];
				td.dparam[1] = td.dparam[0];
				td.dparam[0] = td.str;
				td.str = STR_LAI_RAIL_DESCRIPTION_RESTRICTED_SIGNAL;
			}
			break;
		}

		case RailTileType::Depot:
			td.str = Depot::IsExternalConnection(tile) ? STR_EXTERNAL_ENTRANCE : STR_LAI_RAIL_DESCRIPTION_TRAIN_DEPOT;
			if (!Depot::IsExternalConnection(tile) && _settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) {
				if (td.rail_speed > 0) {
					td.rail_speed = std::min<uint16_t>(td.rail_speed, _settings_game.vehicle.rail_depot_speed_limit);
				} else {
					td.rail_speed = _settings_game.vehicle.rail_depot_speed_limit;
				}
			}
			td.build_date = Depot::GetByTile(tile)->build_date;
			break;

		default:
			NOT_REACHED();
	}
}

/** @copydoc ChangeTileOwnerProc */
static void ChangeTileOwner_Rail(TileIndex tile, Owner old_owner, Owner new_owner)
{
	if (!IsTileOwner(tile, old_owner)) return;

	if (new_owner != INVALID_OWNER) {
		/* Update company infrastructure counts. No need to dirty windows here, we'll redraw the whole screen anyway. */
		uint num_pieces = 1;
		if (IsPlainRail(tile)) {
			TrackBits bits = GetTrackBits(tile);
			if (bits == TRACK_BIT_HORZ || bits == TRACK_BIT_VERT) {
				RailType secondary_rt = GetSecondaryRailType(tile);
				Company::Get(old_owner)->infrastructure.rail[secondary_rt]--;
				Company::Get(new_owner)->infrastructure.rail[secondary_rt]++;
			} else {
				num_pieces = CountBits(bits);
				if (TracksOverlap(bits)) num_pieces *= num_pieces;
			}
		}
		RailType rt = GetRailType(tile);
		Company::Get(old_owner)->infrastructure.rail[rt] -= num_pieces;
		Company::Get(new_owner)->infrastructure.rail[rt] += num_pieces;

		if (HasSignals(tile)) {
			uint num_sigs = CountBits(GetPresentSignals(tile));
			Company::Get(old_owner)->infrastructure.signal -= num_sigs;
			Company::Get(new_owner)->infrastructure.signal += num_sigs;
		}

		SetTileOwner(tile, new_owner);
	} else {
		Command<Commands::LandscapeClear>::Do({DoCommandFlag::Execute, DoCommandFlag::Bankrupt}, tile);
	}
}

/** Coordinates to detect when a train is approaching a depot from behind for each depot direction. */
static constexpr DiagDirectionIndexArray<Coord2D<uint8_t>> _fractcoords_behind{{{
	{15, 8}, // NE
	{8, 0}, // SE
	{0, 8}, // SW
	{8, 15}, // NW
}}};

/** Coordinates where a train should enter a depot for each depot direction. */
static constexpr DiagDirectionIndexArray<Coord2D<uint8_t>> _fractcoords_enter{{{
	{10, 8}, // NE
	{8, 4}, // SE
	{4, 8}, // SW
	{8, 10}, // NW
}}};

/**
 * Offsets (to be multiplied by length) from the depot enter coordinates where
 * a train should appear when exiting a depot for each depot direction.
 */
static constexpr DiagDirectionIndexArray<Coord2D<int8_t>> _deltacoord_leaveoffset{{{
	{-1, 0}, // NE
	{0, 1}, // SE
	{1, 0}, // SW
	{0, -1}, // NW
}}};

/**
 * Compute number of ticks when next wagon will leave a depot.
 * Negative means next wagon should have left depot n ticks before.
 * @param v vehicle outside (leaving) the depot
 * @return number of ticks when the next wagon will leave
 */
int TicksToLeaveDepot(const Train *v)
{
	DiagDirection dir = GetRailDepotDirection(v->tile);
	int length = v->CalcNextVehicleOffset() + 1;

	switch (dir) {
		case DiagDirection::NE: return  (static_cast<int>(v->x_pos & TILE_UNIT_MASK) - (_fractcoords_enter[dir].x - length));
		case DiagDirection::SE: return -(static_cast<int>(v->y_pos & TILE_UNIT_MASK) - (_fractcoords_enter[dir].y + length));
		case DiagDirection::SW: return -(static_cast<int>(v->x_pos & TILE_UNIT_MASK) - (_fractcoords_enter[dir].x + length));
		case DiagDirection::NW: return  (static_cast<int>(v->y_pos & TILE_UNIT_MASK) - (_fractcoords_enter[dir].y - length));
		default: NOT_REACHED();
	}
}

/** @copydoc VehicleEnterTileProc */
static VehicleEnterTileStates VehicleEnterTile_Rail(Vehicle *u, TileIndex tile, int x, int y)
{
	/* This routine applies only to trains in depot tiles. */
	if (u->type != VehicleType::Train || !IsRailDepotTile(tile)) return {};

	Train *v = Train::From(u);

	auto abort_load_through = [](Train *consist, bool leave_station) {
		if (_local_company == consist->owner) {
			EncodedString msg = GetEncodedString(STR_VEHICLE_LOAD_THROUGH_ABORTED_DEPOT, consist->index, consist->current_order.GetDestination().ToStationID());
			AddNewsItem(std::move(msg), NewsType::Advice, NewsStyle::Small, {NewsFlag::InColour, NewsFlag::VehicleParam0},
					consist->index, consist->current_order.GetDestination().ToStationID());
		}
		if (leave_station) {
			consist->LeaveStation();
			/* Only advance to next order if we are loading at the current one */
			const Order *order = consist->GetOrder(consist->cur_implicit_order_index);
			if (order != nullptr && order->IsType(OT_GOTO_STATION) && order->GetDestination() == consist->last_station_visited) {
				consist->IncrementImplicitOrderIndex();
			}
		} else {
			for (Train *u = consist; u != nullptr; u = u->Next()) {
				u->flags.Reset(VehicleRailFlag::BeyondPlatformEnd);
			}
		}
	};

	if (v->GetMovingPrev() == nullptr && v->current_order.IsType(OT_LOADING_ADVANCE)) abort_load_through(v->Primary(), true);

	/* Depot direction. */
	const DiagDirection dir = GetRailDepotDirection(tile);

	const Coord2D<uint8_t> fract_coord{
		static_cast<uint8_t>(x & TILE_UNIT_MASK),
		static_cast<uint8_t>(y & TILE_UNIT_MASK)};

	/* Make sure a train is not entering the tile from behind. */
	if (_fractcoords_behind[dir] == fract_coord) {
		return VehicleEnterTileState::CannotEnter;
	}

	/* Leaving depot? */
	if (v->GetMovingDirection() == DiagDirToDir(dir)) {
		/* Calculate the point where the following wagon should be activated. */
		int length = v->CalcNextVehicleOffset() + 1;

		Coord2D<uint8_t> fract_coord_leave{
			static_cast<uint8_t>(_fractcoords_enter[dir].x + length * _deltacoord_leaveoffset[dir].x),
			static_cast<uint8_t>(_fractcoords_enter[dir].y + length * _deltacoord_leaveoffset[dir].y)};

		if (fract_coord_leave == fract_coord) {
			/* Leave the depot. */
			if ((v = v->GetMovingNext()) != nullptr) {
				v->vehstatus.Reset(VehState::Hidden);
				v->track = AxisToTrackBits(DiagDirToAxis(dir));
				v->UpdateIsDrawn();
			}
		}
	} else if (_fractcoords_enter[dir] == fract_coord) {
		/* Entering depot. */
		if (v->GetMovingPrev() == nullptr) {
			Train *consist = v->Primary();
			if (consist->current_order.IsType(OT_LOADING_ADVANCE)) {
				abort_load_through(consist, true);
			} else if (v->GetMovingFront()->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) {
				abort_load_through(consist, false);
			}
			consist->flags.Set(VehicleRailFlag::ConsistSpeedReduction);
		}

		v->track = TRACK_BIT_DEPOT,
		v->vehstatus.Set(VehState::Hidden); // hide it
		v->UpdateIsDrawn();
		v->tile = tile;
		if (v->GetMovingNext() == nullptr) {
			Train *consist = v->Primary();
			/* Whether the train should always leave in the forward direction. */
			const bool reset_reverse = !_settings_game.vehicle.drive_through_train_depot ||
					(_settings_game.difficulty.train_flip_reverse_allowed != TrainFlipReversingAllowed::None && !consist->Last()->CanLeadTrain());
			if (reset_reverse) {
				/* Clear reversed flag, drive out of depot in forward direction. */
				consist->flags.Reset(VehicleRailFlag::Reversed);
				consist->vehicle_flags.Reset(VehicleFlag::DrivingBackwards);
			} else {
				/* Flip reversed flag, drive out of depot in opposite direction. */
				consist->flags.Flip(VehicleRailFlag::Reversed);
				consist->vehicle_flags.Flip(VehicleFlag::DrivingBackwards);
			}

			/* Vehicle::direction, VehicleFlag::DrivingBackwards of all vehicle parts is normalised in Train::ConsistChanged via VehicleEnterDepot. */
			VehicleEnterDepot(consist);
		}

		InvalidateWindowData(WindowClass::VehicleDepot, v->tile.base());
		return VehicleEnterTileState::EnteredWormhole;
	}

	return {};
}

/**
 * Tests if autoslope is allowed.
 *
 * @param tile The tile.
 * @param flags Terraform command flags.
 * @param z_old Old TileZ.
 * @param tileh_old Old TileSlope.
 * @param z_new New TileZ.
 * @param tileh_new New TileSlope.
 * @param rail_bits Trackbits.
 * @return The cost of this operation or an error.
 */
static CommandCost TestAutoslopeOnRailTile(TileIndex tile, DoCommandFlags flags, int z_old, Slope tileh_old, int z_new, Slope tileh_new, TrackBits rail_bits)
{
	if (!_settings_game.construction.build_on_slopes || !AutoslopeEnabled()) return CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);

	/* Is the slope-rail_bits combination valid in general? I.e. is it safe to call GetRailFoundation() ? */
	if (CheckRailSlope(tileh_new, rail_bits, TRACK_BIT_NONE, tile).Failed()) return CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);

	/* Get the slopes on top of the foundations */
	z_old += ApplyFoundationToSlope(GetRailFoundation(tileh_old, rail_bits), tileh_old);
	z_new += ApplyFoundationToSlope(GetRailFoundation(tileh_new, rail_bits), tileh_new);

	Corner track_corner;
	switch (rail_bits) {
		case TRACK_BIT_LEFT:  track_corner = Corner::W; break;
		case TRACK_BIT_LOWER: track_corner = Corner::S; break;
		case TRACK_BIT_RIGHT: track_corner = Corner::E; break;
		case TRACK_BIT_UPPER: track_corner = Corner::N; break;

		/* Surface slope must not be changed */
		default:
			if (z_old != z_new || tileh_old != tileh_new) return CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);
			return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
	}

	/* The height of the track_corner must not be changed. The rest ensures GetRailFoundation() already. */
	z_old += GetSlopeZInCorner(RemoveHalftileSlope(tileh_old), track_corner);
	z_new += GetSlopeZInCorner(RemoveHalftileSlope(tileh_new), track_corner);
	if (z_old != z_new) return CommandCost(STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);

	CommandCost cost = CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
	/* Make the ground dirty, if surface slope has changed */
	if (tileh_old != tileh_new) {
		/* If there is flat water on the lower halftile add the cost for clearing it */
		if (GetRailGroundType(tile) == RailGroundType::HalfTileWater && IsSlopeWithOneCornerRaised(tileh_old)) {
			if (_game_mode != GameMode::Editor && !_settings_game.construction.enable_remove_water && !flags.Test(DoCommandFlag::AllowRemoveWater)) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);
			cost.AddCost(_price[Price::ClearWater]);
		}
		if (flags.Test(DoCommandFlag::Execute)) SetRailGroundType(tile, RailGroundType::Barren);
	}
	return  cost;
}

/** @copydoc TerraformTileProc */
static CommandCost TerraformTile_Rail(TileIndex tile, DoCommandFlags flags, int z_new, Slope tileh_new)
{
	auto [tileh_old, z_old] = GetTileSlopeZ(tile);
	if (IsPlainRail(tile)) {
		TrackBits rail_bits = GetTrackBits(tile);
		/* Is there flat water on the lower halftile that must be cleared expensively? */
		bool was_water = (GetRailGroundType(tile) == RailGroundType::HalfTileWater && IsSlopeWithOneCornerRaised(tileh_old));

		/* Allow clearing the water only if there is no ship */
		if (was_water && GetFirstVehicleOnTile(tile, VehicleType::Ship) != nullptr) {
			return CommandCost(STR_ERROR_SHIP_IN_THE_WAY);
		}

		if (was_water && _game_mode != GameMode::Editor && !_settings_game.construction.enable_remove_water && !flags.Test(DoCommandFlag::AllowRemoveWater)) return CommandCost(STR_ERROR_CAN_T_BUILD_ON_WATER);

		/* First test autoslope. However if it succeeds we still have to test the rest, because non-autoslope terraforming is cheaper. */
		CommandCost autoslope_result = TestAutoslopeOnRailTile(tile, flags, z_old, tileh_old, z_new, tileh_new, rail_bits);

		/* When there is only a single horizontal/vertical track, one corner can be terraformed. */
		Corner allowed_corner;
		switch (rail_bits) {
			case TRACK_BIT_RIGHT: allowed_corner = Corner::W; break;
			case TRACK_BIT_UPPER: allowed_corner = Corner::S; break;
			case TRACK_BIT_LEFT:  allowed_corner = Corner::E; break;
			case TRACK_BIT_LOWER: allowed_corner = Corner::N; break;
			default: return autoslope_result;
		}

		Foundation f_old = GetRailFoundation(tileh_old, rail_bits);

		/* Do not allow terraforming if allowed_corner is part of anti-zig-zag foundations */
		if (tileh_old != SLOPE_NS && tileh_old != SLOPE_EW && IsSpecialRailFoundation(f_old)) return autoslope_result;

		/* Everything is valid, which only changes allowed_corner */
		for (Corner corner : EnumRange(Corner::End)) {
			if (allowed_corner == corner) continue;
			if (z_old + GetSlopeZInCorner(tileh_old, corner) != z_new + GetSlopeZInCorner(tileh_new, corner)) return autoslope_result;
		}

		/* Make the ground dirty */
		if (flags.Test(DoCommandFlag::Execute)) SetRailGroundType(tile, RailGroundType::Barren);

		/* allow terraforming */
		return CommandCost(ExpensesType::Construction, was_water ? _price[Price::ClearWater] : Money{});
	} else if (_settings_game.construction.build_on_slopes && AutoslopeEnabled() &&
			AutoslopeCheckForEntranceEdge(tile, z_new, tileh_new, GetRailDepotDirection(tile))) {
		return CommandCost(ExpensesType::Construction, _price[Price::BuildFoundation]);
	}
	return Command<Commands::LandscapeClear>::Do(flags, tile);
}

/** TileTypeProcs definitions for TileType::Rail tiles. */
extern const TileTypeProcs _tile_type_rail_procs = {
	.draw_tile_proc = DrawTile_Rail,
	.get_slope_pixel_z_proc = GetSlopePixelZ_Rail,
	.clear_tile_proc = ClearTile_Rail,
	.get_tile_desc_proc = GetTileDesc_Rail,
	.get_tile_track_status_proc = GetTileTrackStatus_Rail,
	.click_tile_proc = ClickTile_Rail,
	.tile_loop_proc = TileLoop_Rail,
	.change_tile_owner_proc = ChangeTileOwner_Rail,
	.vehicle_enter_tile_proc = VehicleEnterTile_Rail,
	.get_foundation_proc = GetFoundation_Rail,
	.terraform_tile_proc = TerraformTile_Rail,
};

/** Draw just the first connected bed under the return face of a cut. Signals,
 * wires, reservations and vehicles still belong to the lower slice. */
void DrawBuriedRampFoot(const TileInfo &ti, const BuriedTrack &bed, DiagDirection uphill)
{
	const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(bed.label));
	if (rt == INVALID_RAILTYPE) return;
	const RailTypeInfo *rti = GetRailTypeInfo(rt);
	const bool axis_x = DiagDirToDiagTrack(uphill) == TRACK_X;
	SpriteID image = axis_x ? rti->base_sprites.single_x : rti->base_sprites.single_y;
	if (rti->UsesOverlay()) {
		const bool complete = rti->flags.Test(RailTypeFlag::NoSpriteCombine);
		image = GetCustomRailSprite(rti, bed.tile, complete ? RailSpriteType::GroundComplete : RailSpriteType::Ground, TileContext::Underground);
		if (image == 0) return;
		/* Both sets start with the single X and Y sprites. Never draw the whole switch. */
		image += to_underlying(axis_x ? RailTrackOffset::X : RailTrackOffset::Y);
	}
	const int dz = bed.level * int(TILE_HEIGHT) - ti.z;

	/* Intersect the lower bed with the upper cut along an isometric tile
	 * edge. One level of cover shifts that edge by TILE_HEIGHT screen
	 * pixels. Beyond it the original soil must be completely opaque.
	 * The viewport keeps the clip pointers until the ground pass. */
	static constexpr auto clips = [] {
		DiagDirectionIndexArray<std::array<std::array<SubSprite, 4>, 24>> rects{};
		for (int x = -32; x < 16; x += 2) {
			const int column = (x + 32) / 2;
			const int edge = 32 + x / 2 - int(TILE_HEIGHT);
			/* Tuck the two outer shoulders into the bank just before the rails. */
			const int side = 2 * edge + x - 30;
			const int first = edge + std::max(0, (std::max(side, -side) - 12) / 5);
			size_t layer = 0;
			for (int width : {32, 5, 3, 1}) {
				const int end = std::min(32, first + width);
				rects[DiagDirection::SW][column][layer] = {x, first, x + 1, end - 1};
				rects[DiagDirection::SE][column][layer] = {-x - 2, first, -x - 1, end - 1};
				rects[DiagDirection::NW][column][layer] = {x, 32 - end, x + 1, 31 - first};
				rects[DiagDirection::NE][column][layer] = {-x - 2, 32 - end, -x - 1, 31 - first};
				++layer;
			}
		}
		return rects;
	}();
	const SpriteID shadow = image | (1U << PALETTE_MODIFIER_TRANSPARENT);
	for (const auto &column : clips[uphill]) {
		if (column.front().top > column.front().bottom) continue;
		DrawGroundSpriteAt(image, PAL_NONE, 0, 0, dz, &column.front());
		for (size_t i = 1; i < column.size(); ++i) DrawGroundSpriteAt(shadow, PALETTE_TO_TRANSPARENT, 0, 0, dz, &column[i]);
	}
}

void DrawBuriedTrack(TileInfo *ti, const BuriedTrack &track, TrackBits pieces)
{
	const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(track.label));
	if (rt == INVALID_RAILTYPE) return;
	const RailTypeInfo *rti = GetRailTypeInfo(rt);
	const auto &base = rti->base_sprites;
	bool depot = false;
	if (track.depot != UINT16_MAX) {
		const auto *workshop = Depot::GetIfValid(DepotID{track.depot});
		if (workshop == nullptr) return;
		/* Use the physical door and owner, never the tile type or company of
		 * the surface above the workshop. */
		if (track.depot_facing >= DiagDirection::End) return;
		const auto dir = track.depot_facing;
		const bool invisible = IsInvisibilitySet(TransparencyOption::Buildings);
		const auto &layout = invisible ? _depot_invisible_gfx_table[dir] : _depot_gfx_table[dir];
		const int sprite = GetCustomRailSprite(rti, INVALID_TILE, RailSpriteType::Depot);
		const int relocation = sprite != 0 ? sprite - SPR_RAIL_DEPOT_SE_1 : rti->GetRailtypeSpriteOffset();
		DrawRailTileSeq(ti, &layout, TransparencyOption::Buildings, relocation, 0, GetCompanyPalette(static_cast<Owner>(track.owner)));
		/* On the open side use the regular underground track and PBS overlay. */
		if (layout.ground.sprite == SPR_FLAT_GRASS_TILE) return;
		depot = true;
	} else if (track.facility != UINT16_MAX) {
		if (auto *st = BaseStation::GetIfValid(StationID{track.facility})) {
			if (track.platform_bits != 0) {
				for (Track t : SetTrackBitIterator(static_cast<TrackBits>(track.platform_bits))) DrawBuriedDiagonalPlatform(*ti, t, track.level, *st);
			} else {
				DrawBuriedPlatform(*ti, rt, track.GetPlatformAxis(), *st, track.style);
			}
		}
	}
	if (pieces == TRACK_BIT_NONE) return;
	if (!depot && track.signals != 0) {
		static constexpr SignalOffsets images[] = {SIGNAL_TO_SOUTHWEST,SIGNAL_TO_SOUTHEAST,SIGNAL_TO_WEST,SIGNAL_TO_WEST,SIGNAL_TO_NORTH,SIGNAL_TO_NORTH,
				SIGNAL_TO_NORTH,SIGNAL_TO_NORTH,SIGNAL_TO_NORTHEAST,SIGNAL_TO_NORTHWEST,SIGNAL_TO_EAST,SIGNAL_TO_EAST,SIGNAL_TO_SOUTH,SIGNAL_TO_SOUTH};
		for (Trackdir td : SetTrackdirBitIterator(static_cast<TrackdirBits>(track.signals))) {
			const Track tr = TrackdirToTrack(td);
			if (!HasTrack(pieces, tr)) continue;
			const uint8_t aspect = GetSignalDisplayAspect(track.tile, td, track.level);
			const bool green = aspect != 0;
			const auto type = HasBit(track.one_way,tr) ? SignalType::PathOneWay : SignalType::Path;
			const SignalVariant variant = HasBit(track.semaphore, tr) ? SignalVariant::Semaphore : SignalVariant::Electric;
			const auto custom = GetCustomSignalSprite(rti, ti->tile, type, variant, aspect, { CSSC_TRACK }, track.signal_styles[tr], GetBuriedSignalProgram(track, tr), ti->z, TileContext::Underground).sprite;
			const SpriteID sprite = custom.sprite != 0 ? custom.sprite + images[td] : SPR_SIGNALS_BASE - 16 + to_underlying(type) * 16 + HasBit(track.semaphore,tr) * 64 + images[td] * 2 + green + 64;
			uint x,y;
			GetSignalXYByTrackdir(track.tile, td, false, x, y);
			AddSortableSpriteToDraw(sprite, custom.sprite != 0 ? custom.pal : PAL_NONE, x, y, ti->z + GetPartialPixelZ(x & 15,y & 15,ti->tileh), {{},{1,1,10},{}});
		}
	}
	if (!depot) DrawBuriedRailCatenary(ti, track, pieces, rt);
	if (rti->UsesOverlay()) {
		DrawTrackBitsOverlay(ti, pieces, rti, RailGroundType::Barren, false, Corner::Invalid, Corner::Invalid, true);
		return;
	}
	const TrackBits reserved = _settings_client.gui.show_track_reservation ? _underground_reservations.GetReservedTracks(track.tile, track.level) & pieces : TRACK_BIT_NONE;
	if (ti->tileh != SLOPE_FLAT) {
		DrawGroundSprite(base.single_sloped + _track_sloped_sprites[ti->tileh] - 20, reserved != TRACK_BIT_NONE ? PALETTE_CRASH : PAL_NONE);
		return;
	}
	const SpriteID sprites[] = {base.single_x, base.single_y, base.single_n, base.single_s, base.single_w, base.single_e};
	for (uint i = 0; i < 6; ++i) {
		if (HasBit(pieces, i)) DrawGroundSprite(sprites[i], HasBit(reserved, i) ? PALETTE_CRASH : PAL_NONE);
	}
}
