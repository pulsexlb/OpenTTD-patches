/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file newgrf_act0_airports.cpp NewGRF Action 0x00 handler for airports. */

#include "../stdafx.h"
#include "../debug.h"
#include "../newgrf_airporttiles.h"
#include "../newgrf_airport.h"
#include "newgrf_bytereader.h"
#include "newgrf_internal.h"
#include "newgrf_stringmapping.h"

#include <bitset>
#include <set>

#include "../safeguards.h"

/**
 * Define properties for airports
 * @param first Local ID of the first airport.
 * @param last Local ID of the last airport.
 * @param prop The property to change.
 * @param mapping_entry Variable mapping entry.
 * @param buf The property value.
 * @return ChangeInfoResult.
 */

/**
 * Make room for the tiles a NewGRF airport has around the original airport it substitutes.
 * The original layout keeps its place in the northern corner and remains the working part of
 * the airport, the tiles around it are infrastructure without catchment.
 * @param layout Layout of the substituted airport, extended when the NewGRF describes a larger one.
 * @param num_layouts Number of rotations the NewGRF describes.
 * @param buf Reader at the first rotation; a copy, so that the caller still reads the tiles itself.
 */
static void ExtendAirportLayout(AirportTileLayout &layout, uint8_t num_layouts, ByteReader buf)
{
	uint size_x = layout.size_x;
	uint size_y = layout.size_y;
	for (uint8_t j = 0; j != num_layouts; ++j) {
		const bool swapped = (buf.ReadByte() / 2) % 2 != 0;
		for (;;) {
			uint x = buf.ReadByte();
			uint y = buf.ReadByte();
			if (x == 0 && y == 0x80) break;
			const uint8_t gfx = buf.ReadByte();
			if (gfx == 0xFE) buf.ReadWord();
			if (gfx == 0xFF) continue; // Only a check for a clear tile, not a tile of the airport.
			if (swapped) std::swap(x, y);
			size_x = std::max(size_x, x + 1);
			size_y = std::max(size_y, y + 1);
		}
	}
	if (size_x == layout.size_x && size_y == layout.size_y) return;
	if (size_x > 64 || size_y > 64) return; // Larger than any station can be.

	std::vector<AirportTileTable> tiles(size_x * size_y, AirportTileTable(ATT_INFRASTRUCTURE_NO_CATCH, ATTG_NO_CATCH_EMPTY, DiagDirection::NE));
	for (uint y = 0; y < layout.size_y; y++) {
		for (uint x = 0; x < layout.size_x; x++) tiles[y * size_x + x] = layout.tiles[y * layout.size_x + x];
	}
	layout.tiles = std::move(tiles);
	layout.size_x = size_x;
	layout.size_y = size_y;
}

/**
 * Get the airtype a NewGRF airport belongs to.
 * @param airport Local airport id.
 * @return the airtype, or INVALID_AIRTYPE when the NewGRF is not one of the known ones.
 */
static AirType GetConversionAirtype(uint airport)
{
	struct AirportTypesConversion {
		AirportTypes airport_type;
		AirType air_type;
	};

	const GrfID grfid = _cur_gps.grffile->grfid;
	if (grfid == GrfID{"\001\001DA"}) { // 16860225
			return AIRTYPE_WATER;
	} else if (grfid == GrfID{"\001,NE"}) { // 19680837 North Korean Aviation Set: Small asphalt airports
			return AIRTYPE_ASPHALT;
	} else if (grfid == GrfID{"\000PAC"}) { // 5259587 OpenGFX+ Airports
			/* This table indicates how to convert the airports provided in OpenGFX+Airports,
			* as long as it is the first NewGRF to be applied that modifies airports. */
			/* The "S" shows which airports have a (close) equivalent in original airports. */
			AirportTypesConversion opengfx_plus_airports[] = {
				{ AT_SMALL,          AIRTYPE_GRAVEL  }, // S NEW_AIRPORT_OFFSET +  0 Small gravel
				{ AT_SMALL,          AIRTYPE_WATER   }, //   NEW_AIRPORT_OFFSET +  1 Small water
				{ AT_SMALL,          AIRTYPE_ASPHALT }, //   NEW_AIRPORT_OFFSET +  2 Small asphalt
				{ AT_COMMUTER,       AIRTYPE_GRAVEL  }, //   NEW_AIRPORT_OFFSET +  3 Commuter gravel
				{ AT_COMMUTER,       AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET +  4 Commuter asphalt
				{ AT_LARGE,          AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET +  5 Large asphalt
				{ AT_METROPOLITAN,   AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET +  6 City asphalt
				{ AT_INTERNATIONAL,  AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET +  7 International asphalt
				{ AT_INTERCON,       AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET +  8 Intercontinental asphalt -- Uses a different and non-rectangular layout.
				{ AT_HELIPORT,       AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET +  9 Heliport
				{ AT_HELIDEPOT,      AIRTYPE_GRAVEL  }, //   NEW_AIRPORT_OFFSET + 10 Helidepot gravel
				{ AT_HELIDEPOT,      AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET + 11 Helidepot asphalt
				{ AT_HELISTATION,    AIRTYPE_GRAVEL  }, //   NEW_AIRPORT_OFFSET + 12 Helistation gravel
				{ AT_HELISTATION,    AIRTYPE_ASPHALT }, // S NEW_AIRPORT_OFFSET + 13 Helistation asphalt
			};
			const uint num_opengfx_plus_airports = sizeof(opengfx_plus_airports)/sizeof(opengfx_plus_airports[0]);

			if (airport >= num_opengfx_plus_airports) NOT_REACHED();
			return opengfx_plus_airports[airport].air_type;
	}

	Debug(misc, 1, "Airports of unknown airtype from grffile with id {}: using the airtypes of the airports they substitute", grfid);
	return INVALID_AIRTYPE;
}

/**
 * Define properties for airports
 * @param first Local ID of the first airport.
 * @param last Local ID of the last airport.
 * @param prop The property to change.
 * @param mapping_entry Variable mapping entry.
 * @param buf The property value.
 * @return ChangeInfoResult.
 */
static ChangeInfoResult AirportChangeInfo(uint first, uint last, int prop, const GRFFilePropertyRemapEntry *mapping_entry, ByteReader &buf)
{
	ChangeInfoResult ret = ChangeInfoResult::Success;

	if (last > NUM_AIRPORTS_PER_GRF) {
		GrfMsg(1, "AirportChangeInfo: Too many airports, trying id ({}), max ({}). Ignoring.", last, NUM_AIRPORTS_PER_GRF);
		return ChangeInfoResult::InvalidId;
	}

	/* Allocate airport specs if they haven't been allocated already. */
	if (_cur_gps.grffile->airportspec.size() < last) _cur_gps.grffile->airportspec.resize(last);

	AirType conversion_airtype = GetConversionAirtype(first);

	for (uint id = first; id < last; ++id) {
		AirportSpec *as = _cur_gps.grffile->airportspec[id].get();

		if (as == nullptr && prop != 0x08 && prop != 0x09) {
			GrfMsg(2, "AirportChangeInfo: Attempt to modify undefined airport {}, ignoring", id);
			return ChangeInfoResult::InvalidId;
		}

		switch (prop) {
			case 0x08: { // Modify original airport
				uint8_t subs_id = buf.ReadByte();
				if (subs_id == 0xFF) {
					/* Instead of defining a new airport, an airport id
					 * of 0xFF disables the old airport with the current id. */
					if (id < NEW_AIRPORT_OFFSET) AirportSpec::GetWithoutOverride(id)->enabled = false;
					continue;
				} else if (subs_id >= NEW_AIRPORT_OFFSET) {
					/* The substitute id must be one of the original airports. */
					GrfMsg(2, "AirportChangeInfo: Attempt to use new airport {} as substitute airport for {}. Ignoring.", subs_id, id);
					continue;
				}

				/* Allocate space for this airport.
				 * Only need to do it once. If ever it is called again, it should not
				 * do anything */
				if (as == nullptr) {
					_cur_gps.grffile->airportspec[id] = std::make_unique<AirportSpec>(*AirportSpec::GetWithoutOverride(subs_id));
					as = _cur_gps.grffile->airportspec[id].get();

					as->enabled = true;
					as->grf_prop.local_id = id;
					as->grf_prop.subst_id = subs_id;
					as->grf_prop.SetGRFFile(_cur_gps.grffile);
					/* An airport of an unknown NewGRF keeps the surface of the original airport it is a copy of. */
					if (conversion_airtype != INVALID_AIRTYPE) as->airtype = conversion_airtype;
					/* override the default airport */
					_airport_mngr.Add(id, _cur_gps.grffile->grfid, subs_id);
				}
				break;
			}

			case 0x0A: { // Set airport layout
				if (_cur_gps.grffile->grf_version <= 8) {
					/* Deal with the only NewGRF that modified airport layouts. */
					const uint max_airport_tiles = 4096; // 64 * 64, max station spread.
					uint8_t num_layouts = buf.ReadByte();
					std::bitset<max_airport_tiles> defined_tiles;
					buf.ReadDWord();  // Total size of the definition, unneeded.

					/* Keep the substitute intact until all rotations of the replacement are valid. */
					AirportTileLayout layout = as->layouts.empty() ? AirportTileLayout{} : as->layouts.front();
					ExtendAirportLayout(layout, num_layouts, buf);
					[[maybe_unused]] uint num_tiles = layout.size_x * layout.size_y;
					assert(num_tiles <= max_airport_tiles);
					assert(layout.tiles.size() == num_tiles);
					for (auto &offsets : layout.clear_tile_offsets) offsets.clear();

					bool invalid_layout = false;

					for (uint8_t j = 0; j != num_layouts; ++j) {
						const uint8_t rotation_raw = buf.ReadByte();
						const bool valid_rotation = rotation_raw / 2 < static_cast<uint8_t>(DiagDirection::End);
						if (!valid_rotation) {
							GrfMsg(1, "AirportChangeInfo: Invalid rotation {} for airport {}", rotation_raw, id);
							invalid_layout = true;
						}
						const DiagDirection rotation = valid_rotation ? static_cast<DiagDirection>(rotation_raw / 2) : DiagDirection::NE;
						std::set<std::pair<int, int>> seen_coords;
						bool has_entries = false;

						for (;;) {
							int raw_x = buf.ReadByte(); // Offsets from northernmost tile.
							int raw_y = buf.ReadByte();

							if (raw_x == 0 && raw_y == 0x80) break;
							has_entries = true;

							AirportTiles gfx = static_cast<AirportTiles>(buf.ReadByte());

							if (gfx == 0xFF) {
								/* Clear tile check: the offset is relative to the top-left tile of the
								 * rotated airport area. It is stored separately and is not a tile of the
								 * airport layout, so it may lie outside the layout and does not affect
								 * the layout size, footprint, cost or noise. */
								int clear_x = static_cast<int8_t>(static_cast<uint8_t>(raw_x));
								int clear_y = static_cast<int8_t>(static_cast<uint8_t>(raw_y));

								/* When there were only 256x256 maps, TileIndex was a uint16_t and
								 * it.ti was just a TileIndexDiff that was added to it.
								 * As such negative "x" values were shifted into the "y" position.
								 *   x = -1, y = 1 -> x = 255, y = 0
								 * Since GRF version 8 the position is interpreted as pair of independent int8.
								 * For GRF version < 8 we need to emulate the old shifting behaviour. */
								if (_cur_gps.grffile->grf_version < 8 && clear_x < 0) clear_y += 1;

								if (!seen_coords.insert({clear_x, clear_y}).second) invalid_layout = true;
								layout.clear_tile_offsets[static_cast<size_t>(rotation)].emplace_back(
										TileIndexDiffC{static_cast<int16_t>(clear_x), static_cast<int16_t>(clear_y)});
								continue;
							}

							if (gfx == 0xFE) { // gfx
								int local_tile_id = buf.ReadWord(); // use a new tile for this GRFC
								/* Read the ID from the _airporttile_mngr. */
								uint16_t tempid = _airporttile_mngr.GetID(local_tile_id, _cur_gps.grffile->grfid);

								if (tempid == INVALID_AIRPORTTILE) {
									GrfMsg(2, "AirportChangeInfo: Attempt to use airport tile {} with airport id {}, not yet defined. Ignoring.", local_tile_id, id);
									invalid_layout = true;
								} else {
									/* Declared as been valid, can be used */
									gfx = static_cast<AirportTiles>(tempid);
								}
							} else if (gfx >= NEW_AIRPORTTILE_OFFSET) {
								GrfMsg(2, "AirportChangeInfo: Attempt to use invalid airport tile {} with airport id {}. Ignoring.", gfx, id);
								invalid_layout = true;
							}

							if (!seen_coords.insert({raw_x, raw_y}).second) invalid_layout = true;

							// Get the corresponding offset for the non-rotated version.
							int x = raw_x;
							int y = raw_y;
							switch (static_cast<uint>(rotation)) {
								case 0:
									break;
								case 1:
									std::swap(x, y);
									x = layout.size_x - 1 - x;
									break;
								case 2:
									x = layout.size_x - 1 - x;
									y = layout.size_y - 1 - y;
									break;
								case 3:
									std::swap(x, y);
									y = layout.size_y - 1 - y;
									break;
								default:
									NOT_REACHED();
							}

							/* A NewGRF may describe tiles outside the layout of the airport it
							 * substitutes, for example when it was written for a larger airport.
							 * Such tiles have nowhere to go, so drop them instead of taking down
							 * the game. Their sprite data still has to be consumed to keep the
							 * rest of the layout in sync. */
							const bool in_layout = x >= 0 && x < layout.size_x && y >= 0 && y < layout.size_y;
							const uint table_index = in_layout ? layout.size_x * y + x : 0;
							if (!in_layout) {
								GrfMsg(1, "AirportChangeInfo: Tile ({}, {}) is outside the {}x{} layout of airport {}, ignoring it", x, y,
										layout.size_x, layout.size_y, id);
							}

							// Only keep track of first layout.
							if (j == 0 && in_layout) defined_tiles[table_index] = true;

							if (in_layout) layout.tiles[table_index].gfx[static_cast<size_t>(rotation)] = gfx;
						}

						if (!has_entries) invalid_layout = true;
					}

					if (invalid_layout || defined_tiles.none()) {
						GrfMsg(1, "AirportChangeInfo: Invalid airport layout for airport id {}. Ignoring", id);
					} else {
						/* Set the empty tiles if any. */
						for (size_t i = 0; i < layout.tiles.size(); i++) {
							if (defined_tiles[i]) continue;
							layout.tiles[i].type = ATT_INVALID;
						}
						as->layouts.resize(1);
						as->layouts.front() = std::move(layout);
					}

				} else {
					ret = ChangeInfoResult::Unknown;
				}
				break;
			}

			case 0x0C:
				as->min_year = CalTime::Year{buf.ReadWord()};
				as->max_year = CalTime::Year{buf.ReadWord()};
				if (as->max_year == 0xFFFF) as->max_year = CalTime::MAX_YEAR;
				break;

			case 0x0D:
				as->ttd_airport_type = TTDPAirportType{buf.ReadByte()};
				break;

			case 0x0E:
				buf.ReadByte(); // Old airport catchment
				break;

			case 0x0F:
				buf.ReadByte(); // Old airport noise
				break;

			case 0x10:
				AddStringForMapping(GRFStringID{buf.ReadWord()}, &as->name);
				break;

			case 0x11: // Maintenance cost factor
				buf.ReadWord();
				break;

			case 0x12: // Badge list
				as->badges = ReadBadgeList(buf, GrfSpecFeature::Airports);
				break;

			default:
				ret = HandleAction0PropertyDefault(buf, prop);
				break;
		}
	}

	return ret;
}
static ChangeInfoResult AirportTilesChangeInfo(uint first, uint last, int prop, const GRFFilePropertyRemapEntry *mapping_entry, ByteReader &buf)
{
	ChangeInfoResult ret = ChangeInfoResult::Success;

	if (last > NUM_AIRPORTTILES_PER_GRF) {
		GrfMsg(1, "AirportTileChangeInfo: Too many airport tiles loaded ({}), max ({}). Ignoring.", last, NUM_AIRPORTTILES_PER_GRF);
		return ChangeInfoResult::InvalidId;
	}

	/* Allocate airport tile specs if they haven't been allocated already. */
	if (_cur_gps.grffile->airtspec.size() < last) _cur_gps.grffile->airtspec.resize(last);

	for (uint id = first; id < last; ++id) {
		AirportTileSpec *tsp = _cur_gps.grffile->airtspec[id].get();

		if (prop != 0x08 && tsp == nullptr) {
			GrfMsg(2, "AirportTileChangeInfo: Attempt to modify undefined airport tile {}. Ignoring.", id);
			return ChangeInfoResult::InvalidId;
		}

		switch (prop) {
			case 0x08: { // Substitute airport tile type
				uint8_t subs_id = buf.ReadByte();
				if (subs_id >= NEW_AIRPORTTILE_OFFSET) {
					/* The substitute id must be one of the original airport tiles. */
					GrfMsg(2, "AirportTileChangeInfo: Attempt to use new airport tile {} as substitute airport tile for {}. Ignoring.", subs_id, id);
					continue;
				}

				/* Allocate space for this airport tile. */
				if (tsp == nullptr) {
					_cur_gps.grffile->airtspec[id] = std::make_unique<AirportTileSpec>(*AirportTileSpec::Get(subs_id));
					tsp = _cur_gps.grffile->airtspec[id].get();

					tsp->enabled = true;

					tsp->animation = {};

					tsp->grf_prop.local_id = id;
					tsp->grf_prop.subst_id = subs_id;
					tsp->grf_prop.SetGRFFile(_cur_gps.grffile);
					_airporttile_mngr.AddEntityID(id, _cur_gps.grffile->grfid, subs_id); // pre-reserve the tile slot
				}
				break;
			}

			case 0x09: { // Airport tile override
				uint8_t override_id = buf.ReadByte();

				/* The airport tile being overridden must be an original airport tile. */
				if (override_id >= NEW_AIRPORTTILE_OFFSET) {
					GrfMsg(2, "AirportTileChangeInfo: Attempt to override new airport tile {} with airport tile id {}. Ignoring.", override_id, id);
					continue;
				}

				_airporttile_mngr.Add(id, _cur_gps.grffile->grfid, override_id);
				break;
			}

			case 0x0E: // Callback mask
				tsp->callback_mask = AirportTileCallbackMasks{buf.ReadByte()};
				break;

			case 0x0F: // Animation information
				tsp->animation.frames = buf.ReadByte();
				tsp->animation.status = AnimationStatus{buf.ReadByte()};
				break;

			case 0x10: // Animation speed
				tsp->animation.speed = buf.ReadByte();
				break;

			case 0x11: // Animation triggers
				tsp->animation.triggers = AirportAnimationTriggers{buf.ReadByte()};
				break;

			case 0x12: // Badge list
				tsp->badges = ReadBadgeList(buf, GrfSpecFeature::TramTypes);
				break;

			default:
				ret = HandleAction0PropertyDefault(buf, prop);
				break;
		}
	}

	return ret;
}

template <> ChangeInfoResult GrfChangeInfoHandler<GrfSpecFeature::Airports>::Reserve(uint, uint, int, const GRFFilePropertyRemapEntry *, ByteReader &) { return ChangeInfoResult::Unhandled; }
template <> ChangeInfoResult GrfChangeInfoHandler<GrfSpecFeature::Airports>::Activation(uint first, uint last, int prop, const GRFFilePropertyRemapEntry *mapping_entry, ByteReader &buf) { return AirportChangeInfo(first, last, prop, mapping_entry, buf); }

template <> ChangeInfoResult GrfChangeInfoHandler<GrfSpecFeature::AirportTiles>::Reserve(uint, uint, int, const GRFFilePropertyRemapEntry *, ByteReader &) { return ChangeInfoResult::Unhandled; }
template <> ChangeInfoResult GrfChangeInfoHandler<GrfSpecFeature::AirportTiles>::Activation(uint first, uint last, int prop, const GRFFilePropertyRemapEntry *mapping_entry, ByteReader &buf) { return AirportTilesChangeInfo(first, last, prop, mapping_entry, buf); }
