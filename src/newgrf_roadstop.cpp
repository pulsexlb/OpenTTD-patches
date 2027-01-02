/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file newgrf_roadstop.cpp Handling of NewGRF road stops. */

#include "stdafx.h"
#include "debug.h"
#include "station_base.h"
#include "roadstop_base.h"
#include "newgrf_badge.h"
#include "newgrf_roadstop.h"
#include "newgrf_cargo.h"
#include "newgrf_roadtype.h"
#include "gfx_type.h"
#include "company_func.h"
#include "road.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "window_type.h"
#include "date_func.h"
#include "town.h"
#include "tile_cmd.h"
#include "viewport_func.h"
#include "newgrf_animation_base.h"
#include "newgrf_sound.h"
#include "newgrf_extension.h"
#include "newgrf_dump.h"

#include "table/strings.h"

#include "newgrf_class_func.h"

#include "safeguards.h"

template <>
void RoadStopClass::InsertDefaults()
{
	/* Set up initial data */
	RoadStopClass::Get(RoadStopClass::Allocate(ROADSTOP_CLASS_LABEL_DEFAULT))->name = STR_STATION_CLASS_DFLT;
	RoadStopClass::Get(RoadStopClass::Allocate(ROADSTOP_CLASS_LABEL_DEFAULT))->Insert(nullptr);
	RoadStopClass::Get(RoadStopClass::Allocate(ROADSTOP_CLASS_LABEL_WAYPOINT))->name = STR_STATION_CLASS_WAYP;
	RoadStopClass::Get(RoadStopClass::Allocate(ROADSTOP_CLASS_LABEL_WAYPOINT))->Insert(nullptr);
}

template <>
bool RoadStopClass::IsUIAvailable(uint) const
{
	return true;
}

/* Instantiate RoadStopClass. */
template class NewGRFClass<RoadStopSpec, RoadStopClassID>;

static const uint NUM_ROADSTOPSPECS_PER_STATION = 63; ///< Maximum number of parts per station.

uint32_t RoadStopScopeResolver::GetRandomBits() const
{
	if (this->st == nullptr) return 0;

	uint32_t bits = this->st->random_bits;
	if (this->buried == nullptr && this->tile != INVALID_TILE && Station::IsExpected(this->st)) {
		bits |= Station::From(this->st)->GetRoadStopRandomBits(this->tile) << 16;
	}
	return bits;
}

uint32_t RoadStopScopeResolver::GetRandomTriggers() const
{
	if (this->st == nullptr) return 0;

	StationRandomTriggers triggers = st->waiting_random_triggers;
	if (this->buried != nullptr) return triggers.base();

	auto it = this->st->tile_waiting_random_triggers.find(this->tile);
	if (it != std::end(this->st->tile_waiting_random_triggers)) triggers.Set(it->second);

	return triggers.base();
}

/** Look up only the requested plane. Road stop offsets are never relative to a rail station above. */
uint32_t RoadStopScopeResolver::GetNearbyRoadStopsInfo(uint32_t parameter, uint16_t variable) const
{
	if (this->tile == INVALID_TILE) return UINT_MAX;
	const TileIndex tile = GetNearbyTile(parameter, this->tile, true, Axis::X);

	const BaseStation *station;
	StationType type;
	uint view;
	bool same_orientation;
	uint spec_index;
	DisallowedRoadDirections one_way{};
	if (this->buried != nullptr) {
		const auto it = _buried_roads.find({this->buried->level, tile});
		if (it == _buried_roads.end() || it->second.stop_kind == 0) return UINT_MAX;
		const BuriedRoad &stop = it->second;
		station = Station::GetIfValid(StationID{stop.facility});
		if (station == nullptr) return UINT_MAX;
		type = stop.stop_type == static_cast<uint8_t>(RoadStopType::Truck) ? StationType::Truck : StationType::Bus;
		view = stop.stop_kind == 2 ? to_underlying(stop.bay_dir) : GFX_TRUCK_BUS_DRIVETHROUGH_OFFSET + stop.stop_axis;
		same_orientation = this->view == view;
		spec_index = stop.stop_specindex;
		if (stop.stop_kind == 1) one_way = stop.one_way;
	} else {
		if (!IsAnyRoadStopTile(tile)) return UINT_MAX;
		station = BaseStation::GetByTile(tile);
		type = GetStationType(tile);
		view = GetStationGfx(tile);
		same_orientation = GetStationGfx(this->tile) == view;
		spec_index = GetCustomRoadStopSpecIndex(tile);
		if (IsDriveThroughStopTile(tile)) one_way = GetDriveThroughStopDisallowedRoadDirections(tile);
	}

	/* Per-tile animation state is keyed by surface tile, not by layer. */
	if (variable == 0x66) {
		if (station != this->st) return UINT_MAX;
		return this->buried != nullptr ? 0 : station->GetRoadStopAnimationFrame(tile);
	}
	const RoadStopSpecList *spec = spec_index != 0 && spec_index < station->roadstop_speclist.size() ? &station->roadstop_speclist[spec_index] : nullptr;
	const bool same_grf = spec != nullptr && spec->grfid == this->roadstopspec->grf_prop.grfid;
	if (variable == 0x6A) return spec == nullptr ? 0 : FlattenNewGRFLabel(spec->grfid);
	if (variable == 0x6B) return same_grf ? spec->localidx : 0xFFFE;

	uint32_t res = view << 12 | !same_orientation << 11 | (station == this->st) << 10;
	if (type == StationType::Truck) SetBit(res, 16);
	if (type == StationType::RoadWaypoint) SetBit(res, 17);
	if (type == this->type) SetBit(res, 20);
	if (spec != nullptr) SetBit(res, same_grf ? 8 : 9);
	res |= one_way.base() << 21;
	const uint16_t localidx = spec == nullptr ? 0 : spec->localidx;
	switch (variable) {
		case A2VRI_ROADSTOP_INFO_NEARBY_TILES_EXT: return res | (localidx & 0xFF) | ((localidx & 0xFF00) << 16);
		case A2VRI_ROADSTOP_INFO_NEARBY_TILES_V2: return (res << 8) | localidx;
		default: return res | ClampTo<uint8_t>(localidx);
	}
}

/** NewGRF variable 67 for a buried stop. Never inherit surface snow, water or a building above. */
static uint32_t GetBuriedRoadStopTileInfo(TileIndex tile, int level, bool grf_version8)
{
	Slope slope;
	int height;
	TileType type = TileType::Clear;
	if (const BuriedRoad *road = GetBuriedRoadForView(level, tile).first; road != nullptr) {
		type = road->stop_kind != 0 ? TileType::Station : TileType::Road;
		height = road->level;
		slope = GetBuriedRoadDisplaySlope(*road);
	} else if (const BuriedTrack *track = GetBuriedTrackForView(level, tile).first; track != nullptr) {
		type = track->facility == UINT16_MAX ? TileType::Railway : TileType::Station;
		height = track->level;
		slope = GetBuriedRailDisplaySlope(*track);
	} else {
		std::tie(slope, height) = GetUndergroundGround(level, tile);
	}
	return (uint32_t(to_underlying(type)) << 24) | (uint32_t(ClampTo<uint8_t>(height * (grf_version8 ? 1 : int(TILE_HEIGHT)))) << 16) |
			(GetTerrainType(tile, TileContext::Underground) << 10) | slope;
}

uint32_t RoadStopScopeResolver::GetVariable(uint16_t variable, uint32_t parameter, GetVariableExtra &extra) const
{
	auto get_road_type_variable = [&](RoadTramType rtt) -> uint32_t {
		RoadType rt;
		if (this->tile == INVALID_TILE || this->buried != nullptr) {
			rt = (GetRoadTramType(this->roadtype) == rtt) ? this->roadtype : INVALID_ROADTYPE;
		} else {
			rt = GetRoadType(this->tile, rtt);
		}
		if (rt == INVALID_ROADTYPE) {
			return 0xFFFFFFFF;
		} else {
			return GetReverseRoadTypeTranslation(rt, this->roadstopspec->grf_prop.grffile);
		}
	};

	switch (variable) {
		/* View/rotation */
		case 0x40: return this->view;

		/* Stop type: 0: bus, 1: truck, 2: waypoint */
		case 0x41:
			if (this->type == StationType::Bus) return 0;
			if (this->type == StationType::Truck) return 1;
			return 2;

		/* Terrain type */
		case 0x42:
			if (this->buried != nullptr) return GetTerrainType(this->tile, TileContext::Underground); // Stops require a flat tile.
			return this->tile == INVALID_TILE ? 0 : (GetTileSlope(this->tile) << 8 | GetTerrainType(this->tile, TileContext::Normal));

		/* Road type */
		case 0x43: return get_road_type_variable(RoadTramType::Road);

		/* Tram type */
		case 0x44: return get_road_type_variable(RoadTramType::Tram);

		/* Town zone and Manhattan distance of closest town */
		case 0x45: {
			if (this->tile == INVALID_TILE) return to_underlying(HouseZone::TownEdge) << 16;
			const Town *t = (this->st == nullptr) ? ClosestTownFromTile(this->tile, UINT_MAX) : this->st->town;
			return t != nullptr ? (to_underlying(GetTownRadiusGroup(t, this->tile)) << 16 | ClampTo<uint16_t>(DistanceManhattan(this->tile, t->xy))) : to_underlying(HouseZone::TownEdge) << 16;
		}

		/* Get square of Euclidean distance of closest town */
		case 0x46: {
			if (this->tile == INVALID_TILE) return 0;
			const Town *t = (this->st == nullptr) ? ClosestTownFromTile(this->tile, UINT_MAX) : this->st->town;
			return t != nullptr ? DistanceSquare(this->tile, t->xy) : 0;
		}

		/* Company information */
		case 0x47: return GetCompanyInfo(this->st == nullptr ? _current_company : this->st->owner);

		/* Animation frame */
		case 0x49: return this->tile == INVALID_TILE || this->buried != nullptr ? 0 : this->st->GetRoadStopAnimationFrame(this->tile);

		/* Misc info */
		case 0x50: {
			if (this->buried != nullptr) {
				/* A drive-through stop is a straight road. Its one-way bits match the non-junction cached state. */
				const uint32_t directions = this->buried->stop_kind == 1 ? this->buried->one_way.base() : 0;
				return directions | (directions << 2);
			}
			uint32_t result = 0;
			if (this->tile != INVALID_TILE) {
				if (IsDriveThroughStopTile(this->tile)) {
					result |= GetDriveThroughStopDisallowedRoadDirections(this->tile).base();
					RoadCachedOneWayState rcows = GetRoadCachedOneWayState(this->tile);
					if (rcows <= RCOWS_NO_ACCESS) result |= (rcows << 2);
				}
			} else {
				SetBit(result, 4);
			}
			return result;
		}

		/* Variables which use the parameter */
		/* Variables 0x60 to 0x65 and 0x69 are handled separately below */

		case 0x66: // Animation frame
		case 0x68: // Stop information
		case 0x6A: // GRFID
		case 0x6B: // Local ID
		case A2VRI_ROADSTOP_INFO_NEARBY_TILES_EXT:
		case A2VRI_ROADSTOP_INFO_NEARBY_TILES_V2:
			return this->GetNearbyRoadStopsInfo(parameter, variable);

		/* Land info of nearby tile */
		case 0x67: {
			if (this->tile == INVALID_TILE) return 0;
			if (this->buried != nullptr) {
				return GetBuriedRoadStopTileInfo(GetNearbyTile(parameter, this->tile, true, Axis::X), this->buried->level, this->ro.grffile->grf_version >= 8);
			}
			TileIndex tile = parameter == 0 ? this->tile : GetNearbyTile(parameter, this->tile);
			return GetNearbyTileInformation(tile, this->ro.grffile->grf_version >= 8, extra.mask);
		}

		case A2VRI_ROADSTOP_ROAD_INFO_NEARBY_TILES: {
			if (this->tile == INVALID_TILE) return 0xFFFFFFFF;
			extern uint GetRoadSpriteOffset(Slope slope, RoadBits bits);
			if (this->buried != nullptr) {
				const TileIndex tile = GetNearbyTile(parameter, this->tile, true, Axis::X);
				const auto [road, bits] = GetBuriedRoadForView(this->buried->level, tile);
				if (road == nullptr || road->HasFacility() || bits.None()) return UINT_MAX;
				return (0xFFU << 16) | (GetRoadSpriteOffset(GetBuriedRoadDisplaySlope(*road), bits) << 8) | bits.base();
			}
			TileIndex nearby_tile = GetNearbyTile(parameter, this->tile);

			if (!IsNormalRoadTile(nearby_tile)) return 0xFFFFFFFF;

			RoadBits road = GetRoadBits(nearby_tile, RoadTramType::Road);
			RoadBits tram = GetRoadBits(nearby_tile, RoadTramType::Tram);
			Slope tileh = GetTileSlope(nearby_tile);
			uint road_offset = (road.None()) ? 0xFF : GetRoadSpriteOffset(tileh, road);
			uint tram_offset = (tram.None()) ? 0xFF : GetRoadSpriteOffset(tileh, tram);

			return (tram_offset << 16) | (road_offset << 8) | (tram.base() << 4) | (road.base());
		}

		case 0x7A: return GetBadgeVariableResult(*this->ro.grffile, this->roadstopspec->badges, parameter);

		case 0xF0: return this->st == nullptr ? 0 : this->st->facilities.base(); // facilities

		case 0xFA: return ClampTo<uint16_t>((this->st == nullptr ? CalTime::CurDate() : this->st->build_date) - CalTime::DAYS_TILL_ORIGINAL_BASE_YEAR); // build date
	}

	if (this->st != nullptr) return this->st->GetNewGRFVariable(this->ro, variable, parameter, extra.available);

	extra.available = false;
	return UINT_MAX;
}

RoadStopResolverObject::RoadStopResolverObject(const RoadStopSpec *roadstopspec, BaseStation *st, TileIndex tile, RoadType roadtype, StationType type, uint8_t view,
		CallbackID callback, uint32_t param1, uint32_t param2)
	: SpecializedResolverObject<StationRandomTriggers>(roadstopspec->grf_prop.grffile, callback, param1, param2), roadstop_scope(*this, st, roadstopspec, tile, roadtype, type, view)
{
	CargoType ctype = CargoGRFFileProps::SG_DEFAULT_NA;

	if (st == nullptr) {
		/* No station, so we are in a purchase list */
		ctype = CargoGRFFileProps::SG_PURCHASE;
		this->root_spritegroup = roadstopspec->grf_prop.GetSpriteGroup(ctype);
	} else if (Station::IsExpected(st)) {
		const Station *station = Station::From(st);
		/* Pick the first cargo that we have waiting */
		for (const auto &[cargo, spritegroup] : roadstopspec->grf_prop) {
			if (cargo < NUM_CARGO && station->goods[cargo].CargoTotalCount() > 0 && spritegroup != nullptr) {
				ctype = cargo;
				this->root_spritegroup = spritegroup;
				break;
			}
		}
	}

	if (ctype == CargoGRFFileProps::SG_DEFAULT_NA) {
		this->root_spritegroup = roadstopspec->grf_prop.GetSpriteGroup(ctype);
	}

	if (this->root_spritegroup == nullptr) {
		ctype = CargoGRFFileProps::SG_DEFAULT;
		this->root_spritegroup = roadstopspec->grf_prop.GetSpriteGroup(ctype);
	}

	/* Remember the cargo type we've picked */
	this->roadstop_scope.cargo_type = ctype;
}

TownScopeResolver *RoadStopResolverObject::GetTown()
{
	if (!this->town_scope.has_value()) {
		Town *t;
		if (this->roadstop_scope.st != nullptr) {
			t = this->roadstop_scope.st->town;
		} else {
			t = ClosestTownFromTile(this->roadstop_scope.tile, UINT_MAX);
		}
		if (t == nullptr) return nullptr;
		this->town_scope.emplace(*this, t, this->roadstop_scope.st == nullptr);
	}
	return &*this->town_scope;
}

uint16_t GetRoadStopCallback(CallbackID callback, uint32_t param1, uint32_t param2, const RoadStopSpec *roadstopspec, BaseStation *st, TileIndex tile, RoadType roadtype, StationType type, uint8_t view)
{
	RoadStopResolverObject object(roadstopspec, st, tile, roadtype, type, view, callback, param1, param2);
	return object.ResolveCallback();
}

/**
 * Draw representation of a road stop tile for GUI purposes.
 * @param x position x of image.
 * @param y position y of image.
 * @param roadtype the RoadType of the underlying road.
 * @param spec the RoadStop's spec.
 * @param type The type of station.
 * @param view The road stop's view.
 */
void DrawRoadStopTile(int x, int y, RoadType roadtype, const RoadStopSpec *spec, StationType type, int view)
{
	assert(roadtype != INVALID_ROADTYPE);
	assert(spec != nullptr);

	const RoadTypeInfo *rti = GetRoadTypeInfo(roadtype);
	RoadStopResolverObject object(spec, nullptr, INVALID_TILE, roadtype, type, view);
	const TileLayoutSpriteGroup *group = object.Resolve<TileLayoutSpriteGroup>();
	if (group == nullptr) return;
	auto processor = group->ProcessRegisters(nullptr);
	auto dts = processor.GetLayout();

	PaletteID palette = GetCompanyPalette(_local_company);

	SpriteID image = dts.ground.sprite;
	PaletteID pal = dts.ground.pal;

	RoadStopDrawModes draw_mode;
	if (spec->flags.Test(RoadStopSpecFlag::DrawModeRegister)) {
		draw_mode = static_cast<RoadStopDrawModes>(GetRegister(0x100));
	} else {
		draw_mode = spec->draw_mode;
	}

	if (type == StationType::RoadWaypoint) {
		DrawSprite(SPR_ROAD_PAVED_STRAIGHT_X, PAL_NONE, x, y);
		if (draw_mode.Test(RoadStopDrawMode::WaypGround) && GB(image, 0, SPRITE_WIDTH) != 0) {
			DrawSprite(image, GroundSpritePaletteTransform(image, pal, palette), x, y);
		}
	} else if (GB(image, 0, SPRITE_WIDTH) != 0) {
		DrawSprite(image, GroundSpritePaletteTransform(image, pal, palette), x, y);
	}

	if (view >= 4) {
		/* Drive-through stop */
		uint sprite_offset = 5 - view;

		/* Road underlay takes precedence over tram */
		if (type == StationType::RoadWaypoint || draw_mode.Test(RoadStopDrawMode::Overlay)) {
			if (rti->UsesOverlay()) {
				SpriteID ground = GetCustomRoadSprite(rti, INVALID_TILE, RoadSpriteType::Ground);
				DrawSprite(ground + sprite_offset, PAL_NONE, x, y);

				SpriteID overlay = GetCustomRoadSprite(rti, INVALID_TILE, RoadSpriteType::Overlay);
				if (overlay) DrawSprite(overlay + sprite_offset, PAL_NONE, x, y);
			} else if (RoadTypeIsTram(roadtype)) {
				DrawSprite(SPR_TRAMWAY_TRAM + sprite_offset, PAL_NONE, x, y);
			}
		}
	} else {
		/* Bay stop */
		if (draw_mode.Test(RoadStopDrawMode::Road) && rti->UsesOverlay()) {
			SpriteID ground = GetCustomRoadSprite(rti, INVALID_TILE, RoadSpriteType::Roadstop);
			DrawSprite(ground + view, PAL_NONE, x, y);
		}
	}

	DrawCommonTileSeqInGUI(x, y, &dts, 0, 0, palette, true);
}

const TileLayoutSpriteGroup *GetRoadStopLayout(TileInfo *ti, const RoadStopSpec *spec, BaseStation *st, StationType type, int view, const BuriedRoad *buried)
{
	RoadStopResolverObject object(spec, st, ti->tile, buried == nullptr ? INVALID_ROADTYPE : static_cast<RoadType>(buried->roadtype), type, view);
	object.roadstop_scope.buried = buried;
	return object.Resolve<TileLayoutSpriteGroup>();
}

/**
 * Perform the road stop callback in the context of the AnimationBase callback.
 * @param callback The identifier of the callback.
 * @param param1 The first parameter of the NewGRF callback.
 * @param param2 The second parameter of the NewGRF callback.
 * @param roadstopspec The specification to run the callback on.
 * @param st The station the road stop is part of.
 * @param tile The tile the road stop is at.
 * @return The NewGRF result of the callback.
 */
uint16_t GetAnimRoadStopCallback(CallbackID callback, uint32_t param1, uint32_t param2, const RoadStopSpec *roadstopspec, BaseStation *st, TileIndex tile, int extra_data)
{
	return GetRoadStopCallback(callback, param1, param2, roadstopspec, st, tile, INVALID_ROADTYPE, GetStationType(tile), GetStationGfx(tile));
}

struct RoadStopAnimationFrameAnimationHelper {
	static uint8_t Get(BaseStation *st, TileIndex tile) { return st->GetRoadStopAnimationFrame(tile); }
	static bool Set(BaseStation *st, TileIndex tile, uint8_t frame) { return st->SetRoadStopAnimationFrame(tile, frame); }
};

/** Helper class for animation control. */
struct RoadStopAnimationBase : public AnimationBase<RoadStopAnimationBase, RoadStopSpec, BaseStation, int, GetAnimRoadStopCallback, RoadStopAnimationFrameAnimationHelper> {
	static constexpr CallbackID cb_animation_speed      = CBID_STATION_ANIMATION_SPEED;
	static constexpr CallbackID cb_animation_next_frame = CBID_STATION_ANIMATION_NEXT_FRAME;

	static constexpr RoadStopCallbackMask cbm_animation_speed      = RoadStopCallbackMask::AnimationSpeed;
	static constexpr RoadStopCallbackMask cbm_animation_next_frame = RoadStopCallbackMask::AnimationNextFrame;
};

void AnimateRoadStopTile(TileIndex tile)
{
	const RoadStopSpec *ss = GetRoadStopSpec(tile);
	if (ss == nullptr) return;

	RoadStopAnimationBase::AnimateTile(ss, BaseStation::GetByTile(tile), tile, ss->flags.Test(RoadStopSpecFlag::Cb141RandomBits));
}

uint8_t GetRoadStopTileAnimationSpeed(TileIndex tile)
{
	const RoadStopSpec *ss = GetRoadStopSpec(tile);
	if (ss == nullptr) return 0;

	return RoadStopAnimationBase::GetAnimationSpeed(ss);
}

void TriggerRoadStopAnimation(BaseStation *st, TileIndex trigger_tile, StationAnimationTrigger trigger, CargoType cargo_type)
{
	assert(st != nullptr);

	/* Check the cached animation trigger bitmask to see if we need
	 * to bother with any further processing. */
	if (!st->cached_roadstop_anim_triggers.Test(trigger)) return;

	uint16_t random_bits = Random();
	auto process_tile = [&](TileIndex cur_tile) {
		const RoadStopSpec *ss = GetRoadStopSpec(cur_tile);
		if (ss != nullptr && ss->animation.triggers.Test(trigger)) {
			uint8_t var18_extra = 0;
			if (IsValidCargoType(cargo_type)) {
				var18_extra |= ss->grf_prop.grffile->cargo_map[cargo_type] << 8;
			}
			RoadStopAnimationBase::ChangeAnimationFrame(CBID_STATION_ANIMATION_TRIGGER, ss, st, cur_tile, (random_bits << 16) | GB(Random(), 0, 16), to_underlying(trigger) | var18_extra);
		}
	};

	if (trigger == StationAnimationTrigger::NewCargo || trigger == StationAnimationTrigger::CargoTaken || trigger == StationAnimationTrigger::AcceptanceTick) {
		for (const RoadStopTileData &tile_data : st->custom_roadstop_tile_data) {
			process_tile(tile_data.tile);
		}
	} else {
		process_tile(trigger_tile);
	}
}

/**
 * Trigger road stop randomisation
 *
 * @param st the station being triggered
 * @param tile the exact tile of the station that should be triggered
 * @param trigger trigger type
 * @param cargo_type cargo type causing the trigger
 */
void TriggerRoadStopRandomisation(BaseStation *st, TileIndex tile, StationRandomTrigger trigger, CargoType cargo_type)
{
	/* List of coverage areas for each animation trigger */
	static constexpr EnumIndexArray<TriggerArea, StationRandomTrigger, StationRandomTrigger::End> tas{
		TriggerArea::Whole, TriggerArea::Whole, TriggerArea::Platform, TriggerArea::Platform, TriggerArea::Platform, TriggerArea::Platform
	};

	assert(st != nullptr);

	/* Check the cached cargo trigger bitmask to see if we need
	 * to bother with any further processing.
	 * Note: cached_roadstop_cargo_triggers must be non-zero even for cargo-independent triggers. */
	if (st->cached_roadstop_cargo_triggers.None()) return;
	if (IsValidCargoType(cargo_type) && !st->cached_roadstop_cargo_triggers.Test(cargo_type)) return;

	TriggerArea ta = tas[trigger];
	if (ta == TriggerArea::Whole) st->waiting_random_triggers.Set(trigger);
	StationRandomTriggers used_random_triggers;

	uint32_t whole_reseed = 0;

	CargoTypes cargo_waiting{};
	if (trigger == StationRandomTrigger::CargoTaken) {
		cargo_waiting = GetCargoWaitingMask(Station::From(st));
	}

	auto process_tile = [&](TileIndex cur_tile) {
		const RoadStopSpec *ss = GetRoadStopSpec(cur_tile);
		if (ss == nullptr) return;

		StationRandomTriggers &tile_triggers = st->tile_waiting_random_triggers[tile];
		tile_triggers.Set(trigger);

		/* Cargo taken "will only be triggered if all of those
		 * cargo types have no more cargo waiting." */
		if (trigger == StationRandomTrigger::CargoTaken) {
			if (ss->cargo_triggers.Any(cargo_waiting)) return;
		}

		if (!IsValidCargoType(cargo_type) || ss->cargo_triggers.Test(cargo_type)) {
			RoadStopResolverObject object(ss, st, cur_tile, INVALID_ROADTYPE, GetStationType(cur_tile), GetStationGfx(cur_tile));
			object.SetWaitingRandomTriggers(st->waiting_random_triggers | tile_triggers);

			object.ResolveRerandomisation();

			tile_triggers.Reset(object.GetUsedRandomTriggers());
			used_random_triggers.Set(object.GetUsedRandomTriggers());

			uint32_t reseed = object.GetReseedSum();
			if (reseed != 0) {
				whole_reseed |= reseed;
				reseed >>= 16;

				/* Set individual tile random bits */
				uint8_t random_bits = st->GetRoadStopRandomBits(cur_tile);
				random_bits &= ~reseed;
				random_bits |= Random() & reseed;
				st->SetRoadStopRandomBits(cur_tile, random_bits);

				MarkTileDirtyByTile(cur_tile, VMDF_NOT_MAP_MODE);
			}
		}
	};
	if (ta == TriggerArea::Whole) {
		for (const RoadStopTileData &tile_data : st->custom_roadstop_tile_data) {
			process_tile(tile_data.tile);
		}
	} else {
		process_tile(tile);
	}

	/* Update whole station random bits */
	st->waiting_random_triggers.Reset(used_random_triggers);
	if ((whole_reseed & 0xFFFF) != 0) {
		st->random_bits &= ~whole_reseed;
		st->random_bits |= Random() & whole_reseed;
	}
}

/**
 * Checks if there's any new stations by a specific RoadStopType
 * @param rs the RoadStopType to check.
 * @param roadtype the RoadType to check.
 * @return true if there was any new RoadStopSpec's found for the given RoadStopType and RoadType, else false.
 */
bool GetIfNewStopsByType(RoadStopType rs, RoadType roadtype)
{
	for (const auto &cls : RoadStopClass::Classes()) {
		/* Ignore the waypoint class. */
		if (IsWaypointClass(cls)) continue;
		/* Ignore the default class with only the default station. */
		if (cls.Index() == ROADSTOP_CLASS_DFLT && cls.GetSpecCount() == 1) continue;
		if (GetIfClassHasNewStopsByType(&cls, rs, roadtype)) return true;
	}
	return false;
}

/**
 * Checks if the given RoadStopClass has any specs assigned to it, compatible with the given RoadStopType.
 * @param roadstopclass the RoadStopClass to check.
 * @param rs the RoadStopType to check.
 * @param roadtype the RoadType to check.
 * @return true if the RoadStopSpec has any specs compatible with the given RoadStopType and RoadType.
 */
bool GetIfClassHasNewStopsByType(const RoadStopClass *roadstopclass, RoadStopType rs, RoadType roadtype)
{
	for (const auto spec : roadstopclass->Specs()) {
		if (GetIfStopIsForType(spec, rs, roadtype)) return true;
	}
	return false;
}

/**
 * Checks if the given RoadStopSpec is compatible with the given RoadStopType.
 * @param roadstopspec the RoadStopSpec to check.
 * @param rs the RoadStopType to check.
 * @param roadtype the RoadType to check.
 * @return true if the RoadStopSpec is compatible with the given RoadStopType and RoadType.
 */
bool GetIfStopIsForType(const RoadStopSpec *roadstopspec, RoadStopType rs, RoadType roadtype)
{
	/* The roadstopspec is nullptr, must be the default station, always return true. */
	if (roadstopspec == nullptr) return true;

	if (roadstopspec->flags.Test(RoadStopSpecFlag::RoadOnly) && !RoadTypeIsRoad(roadtype)) return false;
	if (roadstopspec->flags.Test(RoadStopSpecFlag::TramOnly) && !RoadTypeIsTram(roadtype)) return false;

	if (roadstopspec->stop_type == ROADSTOPTYPE_ALL) return true;

	switch (rs) {
		case RoadStopType::Bus:
			if (roadstopspec->stop_type == ROADSTOPTYPE_PASSENGER) return true;
			break;

		case RoadStopType::Truck:
			if (roadstopspec->stop_type == ROADSTOPTYPE_FREIGHT) return true;
			break;

		default:
			NOT_REACHED();
	}
	return false;
}

const RoadStopSpec *GetRoadStopSpec(TileIndex t)
{
	if (!IsCustomRoadStopSpecIndex(t)) return nullptr;

	const BaseStation *st = BaseStation::GetByTile(t);
	uint specindex = GetCustomRoadStopSpecIndex(t);
	return specindex < st->roadstop_speclist.size() ? st->roadstop_speclist[specindex].spec : nullptr;
}

int AllocateRoadStopSpecToStation(const RoadStopSpec *statspec, BaseStation *st, bool exec)
{
	uint i;

	if (statspec == nullptr || st == nullptr) return 0;

	/* Try to find the same spec and return that one */
	for (i = 1; i < st->roadstop_speclist.size() && i < NUM_ROADSTOPSPECS_PER_STATION; i++) {
		if (st->roadstop_speclist[i].spec == statspec) return i;
	}

	/* Try to find an unused spec slot */
	for (i = 1; i < st->roadstop_speclist.size() && i < NUM_ROADSTOPSPECS_PER_STATION; i++) {
		if (st->roadstop_speclist[i].spec == nullptr && st->roadstop_speclist[i].grfid.Empty()) break;
	}

	if (i == NUM_ROADSTOPSPECS_PER_STATION) {
		/* Full, give up */
		return -1;
	}

	if (exec) {
		if (i >= st->roadstop_speclist.size()) st->roadstop_speclist.resize(i + 1);
		st->roadstop_speclist[i].spec     = statspec;
		st->roadstop_speclist[i].grfid    = statspec->grf_prop.grfid;
		st->roadstop_speclist[i].localidx = statspec->grf_prop.local_id;

		StationUpdateRoadStopCachedTriggers(st);
	}

	return i;
}

void DeallocateRoadStopSpecFromStation(BaseStation *st, uint8_t specindex)
{
	/* specindex of 0 (default) is never freeable */
	if (specindex == 0) return;

	/* Check custom road stop tiles if the specindex is still in use */
	for (const RoadStopTileData &tile_data : st->custom_roadstop_tile_data) {
		if (GetCustomRoadStopSpecIndex(tile_data.tile) == specindex) {
			return;
		}
	}

	/* This specindex is no longer in use, so deallocate it */
	st->roadstop_speclist[specindex].spec     = nullptr;
	st->roadstop_speclist[specindex].grfid = {};
	st->roadstop_speclist[specindex].localidx = 0;

	/* If this was the highest spec index, reallocate */
	if (specindex == st->roadstop_speclist.size() - 1) {
		size_t num_specs;
		for (num_specs = st->roadstop_speclist.size() - 1; num_specs > 0; num_specs--) {
			if (!st->roadstop_speclist[num_specs].grfid.Empty()) break;
		}

		if (num_specs > 0) {
			st->roadstop_speclist.resize(num_specs + 1);
		} else {
			st->roadstop_speclist.clear();
			st->cached_roadstop_anim_triggers = {};
			st->cached_roadstop_cargo_triggers.Reset();
			return;
		}
	}

	StationUpdateRoadStopCachedTriggers(st);
}

/**
 * Update the cached animation trigger bitmask for a station.
 * @param st Station to update.
 */
void StationUpdateRoadStopCachedTriggers(BaseStation *st)
{
	st->cached_roadstop_anim_triggers = {};
	st->cached_roadstop_cargo_triggers.Reset();

	/* Combine animation trigger bitmask for all road stop specs
	 * of this station. */
	for (const auto &sm : GetStationSpecList<RoadStopSpec>(st)) {
		if (sm.spec == nullptr) continue;
		st->cached_roadstop_anim_triggers.Set(sm.spec->animation.triggers);
		st->cached_roadstop_cargo_triggers.Set(sm.spec->cargo_triggers);
	}
}

void DumpRoadStopSpriteGroup(const BaseStation *st, const RoadStopSpec *spec, SpriteGroupDumper &dumper)
{
	bool written_group = false;

	for (const auto &[cargo, spritegroup] : spec->grf_prop) {
		if (written_group) {
			dumper.Print("");
		} else {
			written_group = true;
		}
		switch (cargo) {
			case CargoGRFFileProps::SG_DEFAULT:
				dumper.Print("SG_DEFAULT");
				break;
			case CargoGRFFileProps::SG_PURCHASE:
				dumper.Print("SG_PURCHASE");
				break;
			case CargoGRFFileProps::SG_DEFAULT_NA:
				dumper.Print("SG_DEFAULT_NA");
				break;
			default:
				dumper.Print(fmt::format("Cargo: {}", cargo));
				break;
		}
		dumper.DumpSpriteGroup(spritegroup, 0);
	}
}
