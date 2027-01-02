/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file newgrf_airport.h NewGRF handling of airports. */

#ifndef NEWGRF_AIRPORT_H
#define NEWGRF_AIRPORT_H

#include <array>

#include "airport.h"
#include "date_type.h"
#include "newgrf_badge_type.h"
#include "newgrf_class.h"
#include "newgrf_commons.h"
#include "newgrf_spritegroup.h"
#include "newgrf_town.h"
#include "tilearea_type.h"

#include "table/airporttile_ids.h"

/** Copy from station_map.h */
typedef uint8_t StationGfx;

/** Class IDs for airports. */
struct AirportClassIDTag : public PoolIDTraits<uint8_t, 16, UINT8_MAX> {};
using AirportClassID = PoolID<AirportClassIDTag>;

static constexpr AirportClassID APC_BEGIN{0}; ///< Lowest valid airport class id.
static constexpr AirportClassID APC_SMALL{0}; ///< id for small airports class.
static constexpr AirportClassID APC_LARGE{1}; ///< id for large airports class.
static constexpr AirportClassID APC_HUB{2}; ///< id for hub airports class.
static constexpr AirportClassID APC_HELIPORT{3}; ///< id for heliports.
static constexpr AirportClassID APC_CUSTOM{4}; ///< customized airport class.

/** TTDP airport types. Used to map our types to TTDPatch's */
enum TTDPAirportType : uint8_t {
	ATP_TTDP_SMALL,    ///< Same as AT_SMALL
	ATP_TTDP_LARGE,    ///< Same as AT_LARGE
	ATP_TTDP_HELIPORT, ///< Same as AT_HELIPORT
	ATP_TTDP_OILRIG,   ///< Same as AT_OILRIG
};

struct AirportTileTable {
	AirportTileType type;                       // Use this tile will have (apron, tracks,...).
	ApronType apron_type{APRON_INVALID};        // Subtype of apron.
	DiagDirection dir{DiagDirection::Invalid};         // Direction of runway or exit direction of hangars.
	TrackBits trackbits{TRACK_BIT_NONE};        // Tracks for this tile.
	Direction runway_directions{Direction::Invalid};   // Directions of the runways present on this tile.
												// Maps a direction into the diagonal directions of the runways.
	AirportTiles at_gfx{ATTG_DEFAULT_GFX};      // Sprite for this tile as provided by an airtype.
	AirportTiles gfx[static_cast<size_t>(DiagDirection::End)] {             // Sprites for this tile.
		INVALID_AIRPORTTILE,
		INVALID_AIRPORTTILE,
		INVALID_AIRPORTTILE,
		INVALID_AIRPORTTILE
	};

	void SetGfx(AirportTiles gfx) {
		this->gfx[static_cast<size_t>(DiagDirection::Begin)] = gfx;
	}

	/* Description for simple track tiles. */
	AirportTileTable(AirportTileType att, TrackBits trackbits, AirportTiles gfx = INVALID_AIRPORTTILE) :
		type(att),
		trackbits(trackbits)
	{
		assert(att == ATT_SIMPLE_TRACK);
		SetGfx(gfx);
	}

	/* Description for aprons, helipads and heliports. */
	AirportTileTable(AirportTileType att, TrackBits trackbits, ApronType type,
			AirportTiles gfx = INVALID_AIRPORTTILE) :
		type(att),
		apron_type(type),
		trackbits(trackbits)
	{
		assert(att >= ATT_APRON_NORMAL && att <= ATT_APRON_BUILTIN_HELIPORT);
		SetGfx(gfx);
	}

	/* Description for hangars and runway end and start. */
	AirportTileTable(AirportTileType att, TrackBits trackbits, DiagDirection dir, AirportTiles gfx = INVALID_AIRPORTTILE) :
		type(att),
		dir(dir),
		trackbits(trackbits)
	{
		assert(att == ATT_HANGAR_STANDARD ||
				att == ATT_HANGAR_EXTENDED ||
				att == ATT_RUNWAY_END ||
				att == ATT_RUNWAY_START_ALLOW_LANDING ||
				att == ATT_RUNWAY_START_NO_LANDING);
		SetGfx(gfx);
	}

	/* Description for middle parts of runways. */
	AirportTileTable(AirportTileType att, TrackBits trackbits, Direction runway_directions, AirportTiles gfx = INVALID_AIRPORTTILE) :
		type(att),
		trackbits(trackbits),
		runway_directions(runway_directions)
	{
		assert(att == ATT_RUNWAY_MIDDLE);
		assert(IsValidDirection(runway_directions));
		SetGfx(gfx);
	}

	/* Description for infrastructure. */
	AirportTileTable(AirportTileType att, AirportTiles at_gfx, DiagDirection rotation = DiagDirection::NE,
			AirportTiles gfx = INVALID_AIRPORTTILE) :
		type(att),
		dir(rotation),
		at_gfx(at_gfx)
	{
		assert(att == ATT_INFRASTRUCTURE_WITH_CATCH || att == ATT_INFRASTRUCTURE_NO_CATCH);
		SetGfx(gfx);
	}

	/* Description for a non-airport tile, for non-rectangular airports. */
	AirportTileTable() : type(ATT_INVALID) {}
};

struct AirportTileLayout {
	std::vector<AirportTileTable> tiles; ///< List of all tiles in this layout.
	uint8_t size_x;                        ///< size of airport in x direction
	uint8_t size_y;                        ///< size of airport in y direction
	/**
	 * Signed tile offsets (relative to the airport's top-left tile) which must be clear and flat,
	 * indexed by the rotation the airport is built with. These offsets are not part of the airport
	 * footprint: they may lie outside the layout and do not count towards size, cost or noise.
	 */
	std::array<std::vector<TileIndexDiffC>, 4> clear_tile_offsets{};
};

/**
 * Flags describing how an airport spec is defined.
 * NewGRF properties which set these flags are expected to be sent by new-format
 * GRFs only (and must be registered through the Action 0x14 property mapping so
 * that older engines can ignore them safely).
 */
enum AirportSpecFlags : uint8_t {
	ASF_NONE                  = 0,      ///< No special properties.
	ASF_NATIVE_CUSTOM_AIRPORT = 1 << 0, ///< The airport is defined for the multi-tile (custom) airport system,
	                                    ///< so it must not be flattened into a stock airport when loading or building.
};

/**
 * Defines the data structure for an airport.
 */
struct AirportSpec : NewGRFSpecBase<AirportClassID> {
	std::vector<AirportTileLayout> layouts;///< list of the different layouts
	AirType airtype;                       ///< the airtype for this set of layouts
	uint8_t num_runways;                   ///< number of runways
	uint8_t num_aprons;                    ///< number of aprons
	uint8_t num_helipads;                  ///< number of helipads
	uint8_t num_heliports;                 ///< number of heliports
	uint8_t min_runway_length;             ///< length of the shortest runway
	CalTime::Year min_year;                ///< first year the airport is available
	CalTime::Year max_year;                ///< last year the airport is available
	StringID name;                         ///< name of this airport
	TTDPAirportType ttd_airport_type;      ///< ttdpatch airport type (Small/Large/Helipad/Oilrig)
	SpriteID preview_sprite;               ///< preview sprite for this airport
	bool enabled;                          ///< Entity still available (by default true). Newgrf can disable it, though.
	bool has_hangar;
	bool has_heliport;
	SubstituteGRFFileProps grf_prop;       ///< Properties related to the grf file.
	std::vector<BadgeID> badges;
	AirportSpecFlags flags = ASF_NONE;     ///< Flags describing how this airport spec is defined.

	static const AirportSpec *Get(uint8_t type);
	static const AirportSpec *GetByGrf(GrfID grfid, uint16_t local_id);
	static AirportSpec *GetWithoutOverride(uint8_t type);

	bool IsAvailable(AirType air_type = INVALID_AIRTYPE) const;
	bool IsWithinMapBounds(uint8_t table, TileIndex index, uint8_t layout) const;

	/**
	 * Get the built-in air type an airport of this spec uses when it is converted
	 * into a custom airport. This is the air type the airport is built with, so the
	 * converted airport keeps its surface.
	 * @return A built-in air type.
	 */
	AirType GetCustomAirType() const;

	/**
	 * Whether airports of this spec may be flattened into a custom airport.
	 * Airports defined for the multi-tile (custom) airport system are kept as they are.
	 */
	bool IsConvertibleToCustom() const
	{
		return (this->flags & ASF_NATIVE_CUSTOM_AIRPORT) == 0 && !this->layouts.empty();
	}

	static void ResetAirports();

	/** Get the index of this spec. */
	uint8_t GetIndex() const
	{
		assert(this >= std::begin(specs) && this < std::end(specs));
		return static_cast<uint8_t>(std::distance(std::cbegin(specs), this));
	}

	uint8_t GetAirportNoise(AirType airtype) const;

	static const AirportSpec custom; ///< The customized airports specs.
	static const AirportSpec dummy;  ///< The dummy airport.

private:
	static AirportSpec specs[NUM_AIRPORTS]; ///< Specs of the airports.

	friend void AirportOverrideManager::SetEntitySpec(AirportSpec &&as);
};

/** Information related to airport classes. */
using AirportClass = NewGRFClass<AirportSpec, AirportClassID>;

void BindAirportSpecs();

/** Resolver for the airport scope. */
struct AirportScopeResolver : public ScopeResolver {
	struct Station *st; ///< Station of the airport for which the callback is run, or \c nullptr for build gui.
	const AirportSpec *spec; ///< AirportSpec for which the callback is run.
	uint8_t layout;        ///< Layout of the airport to build.
	TileIndex tile;     ///< Tile for the callback, only valid for airporttile callbacks.
	bool allow_psa;     ///< Whether the resolver can reference the destination airport's storage.

	/**
	 * Constructor of the scope resolver for an airport.
	 * @param ro Surrounding resolver.
	 * @param tile %Tile for the callback, only valid for airporttile callbacks.
	 * @param st %Station of the airport for which the callback is run, or \c nullptr for build gui.
	 * @param spec AirportSpec for which the callback is run.
	 * @param layout Layout of the airport to build.
	 * @param allow_psa Whether the resolver can reference the destination airport's storage.
	 */
	AirportScopeResolver(ResolverObject &ro, TileIndex tile, Station *st, const AirportSpec *spec, uint8_t layout, bool allow_psa = true)
		: ScopeResolver(ro), st(st), spec(spec), layout(layout), tile(tile), allow_psa(allow_psa)
	{
	}

	uint32_t GetRandomBits() const override;
	uint32_t GetVariable(uint16_t variable, uint32_t parameter, GetVariableExtra &extra) const override;
	void StorePSA(uint pos, int32_t value) override;
};


/** Resolver object for airports. */
struct AirportResolverObject : public ResolverObject {
	AirportScopeResolver airport_scope;
	std::optional<TownScopeResolver> town_scope = std::nullopt; ///< The town scope resolver (created on the first call).

	AirportResolverObject(TileIndex tile, Station *st, const AirportSpec *spec, uint8_t layout,
			CallbackID callback = CBID_NO_CALLBACK, uint32_t callback_param1 = 0, uint32_t callback_param2 = 0);

	TownScopeResolver *GetTown();

	ScopeResolver *GetScope(VarSpriteGroupScope scope = VarSpriteGroupScope::Self, VarSpriteGroupScopeOffset relative = 0) override
	{
		switch (scope) {
			case VarSpriteGroupScope::Self: return &this->airport_scope;
			case VarSpriteGroupScope::Parent:
			{
				TownScopeResolver *tsr = this->GetTown();
				if (tsr != nullptr) return tsr;
				[[fallthrough]];
			}
			default: return ResolverObject::GetScope(scope, relative);
		}
	}

	GrfSpecFeature GetFeature() const override;
	uint32_t GetDebugID() const override;
};

StringID GetAirportTextCallback(const AirportSpec *as, uint8_t layout, uint16_t callback);

#endif /* NEWGRF_AIRPORT_H */
