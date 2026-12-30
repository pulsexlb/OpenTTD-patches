/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file cachecheck.cpp Check caches. */

#include "stdafx.h"
#include "aircraft.h"
#include "bitmap_type.h"
#include "cargopacket.h"
#include "command_func.h"
#include "company_base.h"
#include "crashlog.h"
#include "date_func.h"
#include "debug.h"
#include "debug_desync.h"
#include "debug_settings.h"
#include "derived_state_digest.h"
#include "depot_base.h"
#include "extraplanar_infra.h"
#include "industry.h"
#include "object_base.h"
#include "order_base.h"
#include "roadstop_base.h"
#include "roadveh.h"
#include "scope_info.h"
#include "settings_cmd.h"
#include "ship.h"
#include "station_base.h"
#include "station_container.h"
#include "station_map.h"
#include "string_func_extra.h"
#include "subsidy_func.h"
#include "tbtr_template_vehicle.h"
#include "tbtr_template_vehicle_func.h"
#include "town.h"
#include "tracerestrict.h"
#include "train.h"
#include "tunnelbridge.h"
#include "vehicle_base.h"

#include "safeguards.h"

extern void AfterLoadCompanyStats();
extern void RebuildTownCaches(bool cargo_update_required);
extern void WriteVehicleInfo(format_target &buffer, const Vehicle *u, const Vehicle *v, uint length);
extern uint64_t ComputeVehicleTileHashOrderDigest();
extern void FillNewGRFVehicleCache(const Vehicle *v);

/** Check each part against the controller, which need not be the physical chain head. */
VehicleRailFlags GetMissingTrainConsistFlags(const Train *part)
{
	const auto &flags = part->Primary()->flags;
	VehicleRailFlags missing{};
	if (part->breakdown_ctr != 0 && (part->IsEngine() || part->IsMultiheaded()) && !flags.Test(VehicleRailFlag::ConsistBreakdown)) {
		missing.Set(VehicleRailFlag::ConsistBreakdown);
	}

	/* Match Train::GetCurrentMaxSpeedInfoInternal. External connections use depot
	 * track bits without imposing a depot speed limit. */
	const bool on_bridge = ((part->track & TRACK_BIT_WORMHOLE) && !part->vehstatus.Test(VehState::Hidden)) ||
			(IsTrainOnExtraplanarRail(part) && GetExtraplanarBridgeSpeedLimitAtPixelZ(TileVirtXY(part->x_pos, part->y_pos), part->z_pos) != 0);
	const bool in_depot = part->track == TRACK_BIT_DEPOT &&
			(part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || !Depot::IsExternalConnection(part->tile));
	if ((on_bridge || in_depot) && !flags.Test(VehicleRailFlag::ConsistSpeedReduction)) {
		missing.Set(VehicleRailFlag::ConsistSpeedReduction);
	}
	return missing;
}

static bool SignalInfraTotalMatches()
{
	TypedIndexContainer<std::array<uint, MAX_COMPANIES>, CompanyID> old_signal_totals = {};
	for (const Company *c : Company::Iterate()) {
		old_signal_totals[c->index] = c->infrastructure.signal;
	}

	TypedIndexContainer<std::array<uint, MAX_COMPANIES>, CompanyID> new_signal_totals = {};
	for (TileIndex tile(0); tile < Map::Size(); ++tile) {
		switch (GetTileType(tile)) {
			case TileType::Railway:
				if (HasSignals(tile)) {
					const Company *c = Company::GetIfValid(GetTileOwner(tile));
					if (c != nullptr) new_signal_totals[c->index] += CountBits(GetPresentSignals(tile));
				}
				break;

			case TileType::TunnelBridge: {
				/* Only count the tunnel/bridge if we're on the northern end tile. */
				DiagDirection dir = GetTunnelBridgeDirection(tile);
				if (dir == DiagDirection::NE || dir == DiagDirection::NW) break;

				if (IsTunnelBridgeWithSignalSimulation(tile)) {
					const Company *c = Company::GetIfValid(GetTileOwner(tile));
					if (c != nullptr) new_signal_totals[c->index] += GetTunnelBridgeSignalSimulationSignalCount(tile, GetOtherTunnelBridgeEnd(tile));
				}
				break;
			}

			default:
				break;
		}
	}

	return old_signal_totals == new_signal_totals;
}

static void SortIndustryCacheEntries(std::vector<IndustryLocationCacheEntry> &entries)
{
	std::sort(entries.begin(), entries.end(), [&](const IndustryLocationCacheEntry &a, const IndustryLocationCacheEntry &b) -> bool {
		return a.id < b.id;
	});
}

/**
 * Check the validity of some of the caches.
 * Especially in the sense of desyncs between
 * the cached value and what the value would
 * be when calculated from the 'base' data.
 */
void CheckCaches(bool force_check, std::function<void(std::string_view)> log, CheckCachesFlags flags)
{
	if (!force_check) {
		int desync_level = GetDebugLevel(DebugLevelID::desync);

		if (unlikely(HasChickenBit(DCBF_DESYNC_CHECK_PERIODIC)) && desync_level < 1) {
			desync_level = 1;
			if (HasChickenBit(DCBF_DESYNC_CHECK_NO_GENERAL)) flags &= ~CHECK_CACHE_GENERAL;
		}
		if (unlikely(HasChickenBit(DCBF_DESYNC_CHECK_PERIODIC_SIGNALS)) && desync_level < 2 && _state_ticks.base() % 256 == 0) {
			if (!SignalInfraTotalMatches()) desync_level = 2;
		}

		/* Return here so it is easy to add checks that are run
		 * always to aid testing of caches. */
		if (desync_level < 1) return;

		if (desync_level == 1 && _state_ticks.base() % 500 != 0) return;
	}

	SCOPE_INFO_FMT([flags], "CheckCaches: {:X}", flags);

	std::vector<std::string> saved_messages;
	std::function<void(std::string_view)> log_orig;
	if (flags & CHECK_CACHE_EMIT_LOG) {
		log_orig = std::move(log);
		log = [&saved_messages, &log_orig](std::string_view str) {
			if (log_orig) log_orig(str);
			saved_messages.emplace_back(str);
		};
	}

	format_buffer cc_buffer;

	auto cclog_output = [&](std::string_view str) {
		debug_print(DebugLevelID::desync, 0, str);
		if (log) {
			log(str);
		} else {
			LogDesyncMsg(std::string{str});
		}
	};

	auto cclog_start = [&]<typename... T>(fmt::format_string<T...> fmtstr, T&&... args) {
		cc_buffer.clear();
		cc_buffer.format(fmtstr, std::forward<T>(args)...);
	};

	auto cclog = [&]<typename... T>(fmt::format_string<T...> fmtstr, T&&... args) {
		cclog_start(fmtstr, std::forward<T>(args)...);
		cclog_output(cc_buffer);
	};

	auto output_veh_info = [&](const Vehicle *u, const Vehicle *v, uint length) {
		WriteVehicleInfo(cc_buffer, u, v, length);
	};
	auto output_veh_info_single = [&](const Vehicle *v) {
		uint length = 0;
		for (const Vehicle *u = v->First(); u != v; u = u->Next()) {
			length++;
		}
		WriteVehicleInfo(cc_buffer, v, v->First(), length);
	};

#define CCLOGV(...) { \
	cclog_start(__VA_ARGS__); \
	output_veh_info(u, v, length); \
	cclog_output(cc_buffer); \
}

#define CCLOGV1(...) { \
	cclog_start(__VA_ARGS__); \
	output_veh_info_single(v); \
	cclog_output(cc_buffer); \
}

	if (flags & CHECK_CACHE_GENERAL) {
		/* Check the town caches. */
		std::vector<TownCache> old_town_caches;
		std::vector<StationList> old_town_stations_nears;
		std::vector<std::vector<IndustryLocationCacheEntry>> old_town_industry_caches;
		for (Town *t : Town::Iterate()) {
			old_town_caches.push_back(t->cache);
			old_town_stations_nears.push_back(t->stations_near);

			SortIndustryCacheEntries(t->industry_cache);
			old_town_industry_caches.emplace_back(std::move(t->industry_cache));
			t->industry_cache.clear();
		}

		std::vector<IndustryList> old_station_industries_nears;
		std::vector<BitmapTileArea> old_station_catchment_tiles;
		std::vector<uint> old_station_tiles;
		for (Station *st : Station::Iterate()) {
			old_station_industries_nears.push_back(st->industries_near);
			old_station_catchment_tiles.push_back(st->catchment_tiles);
			old_station_tiles.push_back(st->station_tiles);
		}

		std::vector<StationList> old_industry_stations_nears;
		struct IndustryInfo {
			PartsOfSubsidy part_of_subsidy{};
		};
		std::vector<IndustryInfo> old_industry_infos;
		for (Industry *ind : Industry::Iterate()) {
			old_industry_stations_nears.push_back(ind->stations_near);
			old_industry_infos.push_back({ ind->part_of_subsidy });
		}

		std::array<std::vector<IndustryLocationCacheEntry>, NUM_INDUSTRYTYPES> old_industries;
		static_assert(std::tuple_size<decltype(Industry::industries)>::value == NUM_INDUSTRYTYPES);
		for (size_t i = 0; i < NUM_INDUSTRYTYPES; i++) {
			old_industries[i] = std::move(Industry::industries[i]);
			SortIndustryCacheEntries(old_industries[i]);
			Industry::industries[i].clear();
		}

		AddIndustriesToLocationCaches();
		RebuildTownCaches(false);
		RebuildSubsidisedSourceAndDestinationCache();

		Station::RecomputeCatchmentForAll();

		std::vector<IndustryLocationCacheEntry> temp_industry_cache_entries;
		auto check_industry_cache = [&](const std::vector<IndustryLocationCacheEntry> &expected, const std::vector<IndustryLocationCacheEntry> &current_unsorted) -> bool {
			temp_industry_cache_entries = current_unsorted;
			SortIndustryCacheEntries(temp_industry_cache_entries);
			return temp_industry_cache_entries == expected;
		};

		uint i = 0;
		for (Town *t : Town::Iterate()) {
			if (old_town_caches[i].num_houses != t->cache.num_houses) {
				cclog("town cache num_houses mismatch: town {}, (old size: {}, new size: {})", t->index, old_town_caches[i].num_houses, t->cache.num_houses);
			}
			if (old_town_caches[i].population != t->cache.population) {
				cclog("town cache population mismatch: town {}i, (old size: {}, new size: {})", t->index, old_town_caches[i].population, t->cache.population);
			}
			if (old_town_caches[i].part_of_subsidy != t->cache.part_of_subsidy) {
				cclog("town cache subsidy mismatch: town {}, (old: {}, new: {})", t->index, old_town_caches[i].part_of_subsidy, t->cache.part_of_subsidy);
			}
			if (old_town_caches[i].squared_town_zone_radius != t->cache.squared_town_zone_radius) {
				cclog("town cache squared_town_zone_radius mismatch: town {}", t->index);
			}
			if (old_town_caches[i].building_counts != t->cache.building_counts) {
				cclog("town cache building_counts mismatch: town {}", t->index);
			}
			if (old_town_stations_nears[i] != t->stations_near) {
				cclog("town stations_near mismatch: town {}, (old size: {}, new size: {})", t->index, old_town_stations_nears[i].size(), t->stations_near.size());
			}
			if (!check_industry_cache(old_town_industry_caches[i], t->industry_cache)) {
				cclog("town industry_cache mismatch: town {}, (old size: {}, new size: {})", t->index, old_town_industry_caches[i].size(), t->industry_cache.size());
			}
			i++;
		}
		i = 0;
		for (Station *st : Station::Iterate()) {
			if (old_station_industries_nears[i] != st->industries_near) {
				cclog("station industries_near mismatch: st {}, (old size: {}, new size: {})", st->index, (uint)old_station_industries_nears[i].size(), (uint)st->industries_near.size());
			}
			if (!(old_station_catchment_tiles[i] == st->catchment_tiles)) {
				cclog("station catchment_tiles mismatch: st {}", st->index);
			}
			if (!(old_station_tiles[i] == st->station_tiles)) {
				cclog("station station_tiles mismatch: st {}, (old: {}, new: {})", st->index, old_station_tiles[i], st->station_tiles);
			}
			i++;
		}
		i = 0;
		for (Industry *ind : Industry::Iterate()) {
			if (old_industry_stations_nears[i] != ind->stations_near) {
				cclog("industry stations_near mismatch: ind {}, (old size: {}, new size: {})", ind->index, (uint)old_industry_stations_nears[i].size(), (uint)ind->stations_near.size());
			}
			if (old_industry_infos[i].part_of_subsidy != ind->part_of_subsidy) {
				cclog("industry subsidy mismatch: ind {}, (old: {}, new: {})", ind->index, old_industry_infos[i].part_of_subsidy, ind->part_of_subsidy);
			}
			StationList stlist;
			if (ind->neutral_station != nullptr && !_settings_game.station.serve_neutral_industries) {
				stlist.insert(ind->neutral_station);
				if (ind->stations_near != stlist) {
					cclog("industry neutral station stations_near mismatch: ind {}, (recalc size: {}, neutral size: {})", ind->index, (uint)ind->stations_near.size(), (uint)stlist.size());
				}
			} else {
				ForAllStationsAroundTiles(ind->location, [ind, &stlist](Station *st, TileIndex tile) {
					if (!IsTileType(tile, TileType::Industry) || GetIndustryIndex(tile) != ind->index) return false;
					stlist.insert(st);
					return true;
				});
				if (ind->stations_near != stlist) {
					cclog("industry FindStationsAroundTiles mismatch: ind {}, (recalc size: {}, find size: {})", ind->index, (uint)ind->stations_near.size(), (uint)stlist.size());
				}
			}
			size_t j = 0;
			for (const auto &p : ind->Produced()) {
				if (!IsValidCargoType(p.cargo)) {
					/* Check unused cargo slots. */
					if (std::find_if(p.history.begin(), p.history.end(), [&](const auto &it) { return it.production != 0 || it.transported != 0; }) != p.history.end()) {
						cclog("industry unused production slot history incorrect: ind {}, slot {}", ind->index, j);
					}
				}
				j++;
			}
			i++;
		}
		for (i = 0; i < NUM_INDUSTRYTYPES; i++) {
			if (!check_industry_cache(old_industries[i], Industry::industries[i])) {
				cclog("industry type cache mismatch: type {}, (old size: {}, new size: {})", i, old_industries[i].size(), Industry::industries[i].size());
			}
		}
	}

	if (flags & CHECK_CACHE_INFRA_TOTALS) {
		/* Check company infrastructure cache. */
		std::vector<CompanyInfrastructure> old_infrastructure;
		for (const Company *c : Company::Iterate()) old_infrastructure.push_back(c->infrastructure);

		AfterLoadCompanyStats();

		uint i = 0;
		for (const Company *c : Company::Iterate()) {
			if (old_infrastructure[i] != c->infrastructure) {
				cclog("infrastructure cache mismatch: company {}", c->index);
				format_buffer infra_buffer;
				old_infrastructure[i].Dump(infra_buffer);
				cclog("Previous:");
				ProcessLineByLine(infra_buffer, [&](std::string_view line) {
					cclog("  {}", line);
				});
				infra_buffer.clear();
				c->infrastructure.Dump(infra_buffer);
				cclog("Recalculated:");
				ProcessLineByLine(infra_buffer, [&](std::string_view line) {
					cclog("  {}", line);
				});
				if (old_infrastructure[i].signal != c->infrastructure.signal && _network_server && !HasChickenBit(DCBF_DESYNC_CHECK_PERIODIC_SIGNALS)) {
					Command<Commands::ChangeSetting>::Post("debug.chicken_bits", _settings_game.debug.chicken_bits | (1 << DCBF_DESYNC_CHECK_PERIODIC_SIGNALS));
				}
			}
			i++;
		}

		std::vector<uint16_t> object_counts;
		for (const Object *o : Object::Iterate()) {
			size_t type = static_cast<size_t>(o->type);
			if (type >= NUM_OBJECTS) {
				cclog("Object: {} at {} has invalid type {}", o->index, o->location.tile, o->type);
				continue;
			}
			if (type >= object_counts.size()) object_counts.resize(type + 1);
			object_counts[type]++;
		}
		for (size_t type = 0; type < NUM_OBJECTS; type++) {
			uint16_t value = Object::GetTypeCount(static_cast<ObjectType>(type));
			uint16_t expected = (type < object_counts.size()) ? object_counts[type] : 0;
			if (value != expected) {
				cclog("Object count mismatch for {}: was: {}, expected: {}", type, value, expected);
			}
		}
	}

	if (flags & CHECK_CACHE_GENERAL) {
		/* Strict checking of the road stop cache entries */
			for (const RoadStop *rs : RoadStop::Iterate()) {
				if (rs->IsBuried() || rs->IsDeckStop() || IsBayRoadStopTile(rs->xy)) continue;

			rs->GetEntry(DiagDirection::NE).CheckIntegrity(rs);
			rs->GetEntry(DiagDirection::NW).CheckIntegrity(rs);
		}

		struct SavedVehicleInfo {
			NewGRFCache grf_cache;
			VehicleCache vcache;
			uint8_t acceleration;
			uint8_t breakdown_ctr;
			uint8_t breakdown_delay;
			uint8_t breakdowns_since_last_service;
			uint8_t breakdown_chance;
			uint8_t breakdown_severity;
			uint8_t breakdown_type;
			VehicleFlags vehicle_flags;

			SavedVehicleInfo(const Vehicle *v) :
					grf_cache(v->grf_cache), vcache(v->vcache), acceleration(v->acceleration), breakdown_ctr(v->breakdown_ctr),
					breakdown_delay(v->breakdown_delay), breakdowns_since_last_service(v->breakdowns_since_last_service),
					breakdown_chance(v->breakdown_chance), breakdown_severity(v->breakdown_severity), breakdown_type(v->breakdown_type),
					vehicle_flags(v->vehicle_flags) {}
		};
		std::vector<SavedVehicleInfo> veh_old;

		struct SavedTrainInfo {
			TrainCache tcache;
			RailTypes railtypes;
			RailTypes compatible_railtypes;
			VehicleRailFlags flags;
			SavedTrainInfo(const Train *t) : tcache(t->tcache), railtypes(t->railtypes), compatible_railtypes(t->compatible_railtypes), flags(t->flags) {}
		};
		std::vector<SavedTrainInfo> train_old;

		std::vector<GroundVehicleCache> gro_cache;
		std::vector<AircraftCache> air_cache;

		for (Vehicle *v : Vehicle::Iterate()) {
			extern bool ValidateVehicleTileHash(const Vehicle *v);
			if (!ValidateVehicleTileHash(v)) {
				cclog("vehicle tile hash mismatch: type {}, vehicle {}, company {}, unit number {}, tile {}, hash tile {}, transport flags {}", v->type, v->index, v->owner, v->unitnumber, v->tile, v->hash_tile_current, v->rv_transport_flags);
			}

			extern void FillNewGRFVehicleCache(const Vehicle *v);
			/* Visit each consist once, from its physical chain head. The caches below are
			 * recomputed by Train::ConsistChanged(), which requires this == First(); Primary()
			 * may sit mid-chain, so it cannot be used as the gate here. */
			if (v != v->First() || v->vehstatus.Test(VehState::Crashed) || !v->IsPrimaryVehicle()) continue;

			uint length = 0;
			for (const Vehicle *u = v; u != nullptr; u = u->Next(), length++) {
				if (u->IsGroundVehicle() && (u->GetGroundVehicleFlags().Test(GroundVehicleFlag::GoingUp) || u->GetGroundVehicleFlags().Test(GroundVehicleFlag::GoingDown)) && u->GetGroundVehicleCache()->cached_slope_resistance && HasBit(v->vcache.cached_veh_flags, VCF_GV_ZERO_SLOPE_RESIST)) {
					CCLOGV("VCF_GV_ZERO_SLOPE_RESIST set incorrectly (1)");
				}
				if (u->type == VehicleType::Train) {
					const auto missing = GetMissingTrainConsistFlags(Train::From(u));
					if (missing.Test(VehicleRailFlag::ConsistBreakdown)) {
						CCLOGV("VehicleRailFlag::ConsistBreakdown incorrectly not set");
					}
					if (missing.Test(VehicleRailFlag::ConsistSpeedReduction)) {
						const Vehicle *prim = u->Primary();
						CCLOGV("VehicleRailFlag::ConsistSpeedReduction incorrectly not set (primary {})", prim != nullptr ? prim->index.base() : UINT32_MAX);
					}
				}
			}

			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				FillNewGRFVehicleCache(u);
				veh_old.emplace_back(u);
				switch (u->type) {
					case VehicleType::Train:
						gro_cache.push_back(Train::From(u)->gcache);
						train_old.emplace_back(Train::From(u));
						break;
					case VehicleType::Road:
						gro_cache.push_back(RoadVehicle::From(u)->gcache);
						break;
					case VehicleType::Aircraft:
						air_cache.push_back(Aircraft::From(u)->acache);
						break;
					default:
						break;
				}
			}

			switch (v->type) {
				case VehicleType::Train:    Train::From(v)->ConsistChanged(CCF_TRACK); break;
				case VehicleType::Road:     RoadVehUpdateCache(RoadVehicle::From(v)); break;
				case VehicleType::Aircraft: UpdateAircraftCache(Aircraft::From(v));   break;
				case VehicleType::Ship:     Ship::From(v)->UpdateCache();             break;
				default: break;
			}

			length = 0;
			for (const Vehicle *u = v; u != nullptr; u = u->Next(), length++) {
				FillNewGRFVehicleCache(u);
				const SavedVehicleInfo &oldv = veh_old[length];
				if (oldv.grf_cache != u->grf_cache) {
					CCLOGV("newgrf cache mismatch");
				}
				if (oldv.vcache.cached_max_speed != u->vcache.cached_max_speed || oldv.vcache.cached_cargo_age_period != u->vcache.cached_cargo_age_period ||
						oldv.vcache.cached_vis_effect != u->vcache.cached_vis_effect || HasBit(oldv.vcache.cached_veh_flags ^ u->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT)) {
					CCLOGV("vehicle cache mismatch: {}{}{}{}",
							oldv.vcache.cached_max_speed != u->vcache.cached_max_speed ? 'm' : '-',
							oldv.vcache.cached_cargo_age_period != u->vcache.cached_cargo_age_period ? 'c' : '-',
							oldv.vcache.cached_vis_effect != u->vcache.cached_vis_effect ? 'v' : '-',
							HasBit(oldv.vcache.cached_veh_flags ^ u->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT) ? 'l' : '-');
				}
				if (u->IsGroundVehicle() && (u->GetGroundVehicleFlags().Test(GroundVehicleFlag::GoingUp) || u->GetGroundVehicleFlags().Test(GroundVehicleFlag::GoingDown)) && u->GetGroundVehicleCache()->cached_slope_resistance && HasBit(v->vcache.cached_veh_flags, VCF_GV_ZERO_SLOPE_RESIST)) {
					CCLOGV("VCF_GV_ZERO_SLOPE_RESIST set incorrectly (2)");
				}
				if (oldv.acceleration != u->acceleration) {
					CCLOGV("acceleration mismatch");
				}
				if (oldv.breakdown_chance != u->breakdown_chance) {
					CCLOGV("breakdown_chance mismatch");
				}
				if (oldv.breakdown_ctr != u->breakdown_ctr) {
					CCLOGV("breakdown_ctr mismatch");
				}
				if (oldv.breakdown_delay != u->breakdown_delay) {
					CCLOGV("breakdown_delay mismatch");
				}
				if (oldv.breakdowns_since_last_service != u->breakdowns_since_last_service) {
					CCLOGV("breakdowns_since_last_service mismatch");
				}
				if (oldv.breakdown_severity != u->breakdown_severity) {
					CCLOGV("breakdown_severity mismatch");
				}
				if (oldv.breakdown_type != u->breakdown_type) {
					CCLOGV("breakdown_type mismatch");
				}
				if (oldv.vehicle_flags != u->vehicle_flags) {
					CCLOGV("vehicle_flags mismatch");
				}
				auto print_gv_cache_diff = [&](const char *vtype, const GroundVehicleCache &a, const GroundVehicleCache &b) {
					CCLOGV("{} ground vehicle cache mismatch: {}{}{}{}{}{}{}{}{}{}",
							vtype,
							a.cached_weight != b.cached_weight ? 'w' : '-',
							a.cached_slope_resistance != b.cached_slope_resistance ? 'r' : '-',
							a.cached_max_te != b.cached_max_te ? 't' : '-',
							a.cached_axle_resistance != b.cached_axle_resistance ? 'a' : '-',
							a.cached_max_track_speed != b.cached_max_track_speed ? 's' : '-',
							a.cached_power != b.cached_power ? 'p' : '-',
							a.cached_air_drag != b.cached_air_drag ? 'd' : '-',
							a.cached_total_length != b.cached_total_length ? 'l' : '-',
							a.first_engine != b.first_engine ? 'e' : '-',
							a.cached_veh_length != b.cached_veh_length ? 'L' : '-');
				};
				switch (u->type) {
					case VehicleType::Train: {
						if (gro_cache[length] != Train::From(u)->gcache) {
							print_gv_cache_diff("train", gro_cache[length], Train::From(u)->gcache);
						}
						const SavedTrainInfo &oldt = train_old[length];
						if (oldt.tcache != Train::From(u)->tcache) {
							CCLOGV("train cache mismatch: {}{}{}{}{}{}{}{}{}{}{}",
									oldt.tcache.cached_override != Train::From(u)->tcache.cached_override ? 'o' : '-',
									oldt.tcache.cached_curve_speed_mod != Train::From(u)->tcache.cached_curve_speed_mod ? 'C' : '-',
									oldt.tcache.cached_tflags != Train::From(u)->tcache.cached_tflags ? 'f' : '-',
									oldt.tcache.cached_num_engines != Train::From(u)->tcache.cached_num_engines ? 'e' : '-',
									oldt.tcache.cached_centre_mass != Train::From(u)->tcache.cached_centre_mass ? 'm' : '-',
									oldt.tcache.cached_braking_length != Train::From(u)->tcache.cached_braking_length ? 'b' : '-',
									oldt.tcache.cached_veh_weight != Train::From(u)->tcache.cached_veh_weight ? 'w' : '-',
									oldt.tcache.cached_uncapped_decel != Train::From(u)->tcache.cached_uncapped_decel ? 'D' : '-',
									oldt.tcache.cached_deceleration != Train::From(u)->tcache.cached_deceleration ? 'd' : '-',
									oldt.tcache.user_def_data != Train::From(u)->tcache.user_def_data ? 'u' : '-',
									oldt.tcache.cached_max_curve_speed != Train::From(u)->tcache.cached_max_curve_speed ? 'c' : '-');
						}
						if (oldt.railtypes != Train::From(u)->railtypes) {
							CCLOGV("railtype mismatch");
						}
						if (oldt.compatible_railtypes != Train::From(u)->compatible_railtypes) {
							CCLOGV("compatible_railtypes mismatch");
						}
						if (oldt.flags != Train::From(u)->flags) {
							CCLOGV("train flags mismatch");
						}
						break;
					}

					case VehicleType::Road: {
						if (gro_cache[length] != RoadVehicle::From(u)->gcache) {
							print_gv_cache_diff("road vehicle", gro_cache[length], Train::From(u)->gcache);
						}
						break;
					}

					case VehicleType::Aircraft: {
						if (air_cache[length] != Aircraft::From(u)->acache) {
							CCLOGV("Aircraft vehicle cache mismatch: {}{}",
									air_cache[length].cached_max_range != Aircraft::From(u)->acache.cached_max_range ? 'r' : '-',
									air_cache[length].cached_max_range_sqr != Aircraft::From(u)->acache.cached_max_range_sqr ? 's' : '-');
						}
						break;
					}

					default:
						break;
				}
			}

			veh_old.clear();
			train_old.clear();
			gro_cache.clear();
			air_cache.clear();
		}

		/* Check whether the caches are still valid */
		for (Vehicle *v : Vehicle::Iterate()) {
			Money old_feeder_share = v->cargo.GetFeederShare();
			uint old_count = v->cargo.TotalCount();
			uint64_t old_cargo_periods_in_transit = v->cargo.CargoPeriodsInTransit();

			v->cargo.InvalidateCache();

			uint changed = 0;
			if (v->cargo.GetFeederShare() != old_feeder_share) SetBit(changed, 0);
			if (v->cargo.TotalCount() != old_count) SetBit(changed, 1);
			if (v->cargo.CargoPeriodsInTransit() != old_cargo_periods_in_transit) SetBit(changed, 2);
			if (changed != 0) {
				CCLOGV1("vehicle cargo cache mismatch: {}{}{}",
						HasBit(changed, 0) ? 'f' : '-',
						HasBit(changed, 1) ? 't' : '-',
						HasBit(changed, 2) ? 'p' : '-');
			}
		}

		for (Station *st : Station::Iterate()) {
			for (CargoType c{}; c < NUM_CARGO; c++) {
				if (st->goods[c].data == nullptr) continue;

				uint old_count = st->goods[c].data->cargo.TotalCount();
				uint64_t old_cargo_periods_in_transit = st->goods[c].data->cargo.CargoPeriodsInTransit();

				st->goods[c].data->cargo.InvalidateCache();

				uint changed = 0;
				if (st->goods[c].data->cargo.TotalCount() != old_count) SetBit(changed, 0);
				if (st->goods[c].data->cargo.CargoPeriodsInTransit() != old_cargo_periods_in_transit) SetBit(changed, 1);
				if (changed != 0) {
					cclog("station cargo cache mismatch: station {}, company {}, cargo {}: {}{}",
							st->index, st->owner, c,
							HasBit(changed, 0) ? 't' : '-',
							HasBit(changed, 1) ? 'd' : '-');
				}
			}

			/* Check docking tiles */
			TileArea ta;
			btree::btree_set<TileIndex> docking_tiles;
			for (TileIndex tile : st->docking_station) {
				ta.Add(tile);
				if (IsDockingTile(tile)) docking_tiles.insert(tile);
			}
			UpdateStationDockingTiles(st);
			if (ta.tile != st->docking_station.tile || ta.w != st->docking_station.w || ta.h != st->docking_station.h) {
				cclog("station docking mismatch: station {}, company {}, prev: ({:X}, {}, {}), recalc: ({:X}, {}, {})",
						st->index, st->owner, ta.tile, ta.w, ta.h, st->docking_station.tile, st->docking_station.w, st->docking_station.h);
			}
			for (TileIndex tile : ta) {
				if ((docking_tiles.find(tile) != docking_tiles.end()) != IsDockingTile(tile)) {
					cclog("docking tile mismatch: tile {}", tile);
				}
			}
		}

		/* Report inconsistencies instead of asserting: this code also runs
		 * while a desync report is generated, and must not abort the server. */
		for (OrderList *order_list : OrderList::Iterate()) {
			order_list->CheckSanity(cclog_output);
		}

		extern void ValidateVehicleTickCaches(std::function<void(std::string_view)> log);
		ValidateVehicleTickCaches(cclog_output);

		for (Vehicle *v : Vehicle::Iterate()) {
			if (v->Previous() != nullptr) assert_msg(v->Previous()->Next() == v, "{}", v->index);
			if (v->Next() != nullptr) assert_msg(v->Next()->Previous() == v, "{}", v->index);
		}

		/* Check the last vehicle cache. */
		for (Vehicle *v : Vehicle::Iterate()) {
			/* Chain-head gate: the walk below and v->Last() cover the whole chain. */
			if (v != v->First() || v->vehstatus.Test(VehState::Crashed) || !v->IsPrimaryVehicle()) continue;

			/* Check that the last vehicle is actually last. */
			if (v->Last()->Next() != nullptr) {
				cclog("Vehicle cache mismatch, last vehicle must not have a next vehicle: type {}, vehicle {}, company {}, unit number {}, invalid 'Last()'", v->type, v->index, v->owner, v->unitnumber);
			}

			/* Ensure that all vehicles in the chain have the same last vehicle. */
			for (Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (u->Last() != v->Last()) {
					cclog("Vehicle cache mismatch, all vehicles in chain must have same last vehicle: type {}, vehicle {}, company {}, unit number {}, invalid 'Last()'", v->type, v->index, v->owner, v->unitnumber);
				}
			}
		}

		for (const TemplateVehicle *tv : TemplateVehicle::Iterate()) {
			if (tv->Prev()) assert_msg(tv->Prev()->Next() == tv, "{}", tv->index);
			if (tv->Next()) assert_msg(tv->Next()->Prev() == tv, "{}", tv->index);
		}

		{
			extern std::string ValidateTemplateReplacementCaches();
			std::string template_validation_result = ValidateTemplateReplacementCaches();
			if (!template_validation_result.empty()) {
				cclog("Template replacement cache validation failed: {}", template_validation_result);
			}
		}

		if (!TraceRestrictSlot::ValidateVehicleIndex()) cclog("Trace restrict slot vehicle index validation failed");
		TraceRestrictSlot::ValidateSlotOccupants(log);
		TraceRestrictSlot::ValidateSlotGroupDescendants(log);

		if (!CargoPacket::ValidateDeferredCargoPayments()) cclog("Cargo packets deferred payments validation failed");

		if (_order_destination_refcount_map_valid) {
			btree::btree_map<uint32_t, uint32_t> saved_order_destination_refcount_map = std::move(_order_destination_refcount_map);
			for (auto iter = saved_order_destination_refcount_map.begin(); iter != saved_order_destination_refcount_map.end();) {
				if (iter->second == 0) {
					iter = saved_order_destination_refcount_map.erase(iter);
				} else {
					++iter;
				}
			}
			IntialiseOrderDestinationRefcountMap();
			if (saved_order_destination_refcount_map != _order_destination_refcount_map) cclog("Order destination refcount map mismatch");
		} else {
			/* An explicitly invalidated cache is rebuilt lazily and is not an inconsistency. */
			IntialiseOrderDestinationRefcountMap();
		}
	}

	if (flags & CHECK_CACHE_WATER_REGIONS) {
		extern void WaterRegionCheckCaches(std::function<void(std::string_view)> log);
		WaterRegionCheckCaches(cclog_output);
	}

	if ((flags & CHECK_CACHE_EMIT_LOG) && !saved_messages.empty()) {
		InconsistencyExtraInfo info;
		info.check_caches_result = std::move(saved_messages);
		CrashLog::InconsistencyLog(info);
		for (std::string &str : info.check_caches_result) {
			LogDesyncMsg(std::move(str));
		}
	}

#undef CCLOGV
#undef CCLOGV1
}

/**
 * Network-safe forced desync check.
 * @param tile unused
 * @param flags operation to perform
 * @return the cost of this operation or an error
 */
CommandCost CmdDesyncCheck(DoCommandFlags flags)
{
	if (flags.Test(DoCommandFlag::Execute)) {
		CheckCaches(true, nullptr, CHECK_CACHE_ALL | CHECK_CACHE_EMIT_LOG);
	}

	return CommandCost();
}

namespace {

struct DigestAccumulator {
	uint64_t state;

	explicit DigestAccumulator(uint64_t seed) : state(seed) {}

	void Add(uint64_t value)
	{
		this->state ^= value + 0x9e3779b97f4a7c15ULL + (this->state << 6) + (this->state >> 2);
	}

	void Add(TileIndex tile) { this->Add(static_cast<uint64_t>(tile.base())); }

	void AddSigned(int64_t value) { this->Add(static_cast<uint64_t>(value)); }

	void AddCargoTypes(const CargoTypes &value)
	{
		const auto base = value.base();
		this->Add(base.lo);
		this->Add(base.hi);
	}

	uint64_t Finish() const
	{
		uint64_t value = this->state;
		value ^= value >> 30;
		value *= 0xbf58476d1ce4e5b9ULL;
		value ^= value >> 27;
		value *= 0x94d049bb133111ebULL;
		value ^= value >> 31;
		return value;
	}
};

void AddTileArea(DigestAccumulator &digest, const TileArea &area)
{
	digest.Add(area.tile);
	digest.Add(area.w);
	digest.Add(area.h);
}

void AddBitmap(DigestAccumulator &digest, const BitmapTileArea &bitmap)
{
	digest.Add(bitmap.tile);
	digest.Add(bitmap.w);
	digest.Add(bitmap.h);
	if (bitmap.w == 0 || bitmap.h == 0) return;
	uint32_t count = 0;
	BitmapTileIterator it(bitmap);
	for (TileIndex tile = it; tile != INVALID_TILE; tile = ++it) {
		digest.Add(tile);
		++count;
	}
	digest.Add(count);
}

void AddCargoPacketList(DigestAccumulator &digest, const CargoPacketList &packets)
{
	digest.Add(packets.size());
	for (const CargoPacket *packet : packets) {
		digest.Add(packet->index.base());
		digest.Add(packet->Count());
		digest.Add(packet->GetPeriodsInTransit());
	}
}

void AddStationCargo(DigestAccumulator &digest, const StationCargoList &cargo)
{
	digest.Add(cargo.TotalCount());
	digest.Add(cargo.CargoPeriodsInTransit());
	digest.Add(cargo.ReservedCount());
	const StationCargoPacketMap *packets = cargo.Packets();
	digest.Add(packets->MapSize());
	for (const auto &[via, bucket] : *packets) {
		digest.Add(via.base());
		AddCargoPacketList(digest, bucket);
	}
}

void AddGoodsEntry(DigestAccumulator &digest, const GoodsEntry &ge)
{
	digest.Add(ge.status.base());
	digest.Add(ge.time_since_pickup);
	digest.Add(ge.rating);
	digest.Add(ge.last_speed);
	digest.Add(ge.last_age);
	digest.Add(ge.amount_fract);
	digest.Add(ge.max_waiting_cargo);
	digest.Add(static_cast<uint64_t>(to_underlying(ge.last_vehicle_type)));
	digest.Add(ge.CargoAvailableCount());
	digest.Add(ge.CargoReservedCount());
	digest.Add(ge.CargoTotalCount());
	/* An empty GoodsEntryData is dropped while loading (MayBeRemoved()) but may
	 * still linger on a running server until the next linkgraph job. Treat both
	 * representations as absent so this representation detail is not reported
	 * as a cargo divergence. */
	if (ge.data == nullptr || ge.data->MayBeRemoved()) {
		digest.Add(0);
	} else {
		digest.Add(1);
		AddStationCargo(digest, ge.data->cargo);
	}
}

} // namespace

std::array<uint64_t, DerivedStateDigest::FIELD_COUNT> DerivedStateDigest::ToArray() const
{
	return { this->triggers, this->stations, this->roadstops, this->orders, this->cargo, this->vehicles, this->passengers, this->tile_order, this->vehicle_runtime, this->vehicle_caches };
}

DerivedStateDigest DerivedStateDigest::FromArray(const std::array<uint64_t, FIELD_COUNT> &values)
{
	DerivedStateDigest digest;
	digest.triggers = values[0];
	digest.stations = values[1];
	digest.roadstops = values[2];
	digest.orders = values[3];
	digest.cargo = values[4];
	digest.vehicles = values[5];
	digest.passengers = values[6];
	digest.tile_order = values[7];
	digest.vehicle_runtime = values[8];
	digest.vehicle_caches = values[9];
	return digest;
}

std::string DerivedStateDigest::DifferenceSummary(const DerivedStateDigest &other) const
{
	std::string result;
	auto add = [&result](const char *name, bool differs) {
		if (!differs) return;
		if (!result.empty()) result += ", ";
		result += name;
	};
	add("triggers", this->triggers != other.triggers);
	add("stations", this->stations != other.stations);
	add("roadstops", this->roadstops != other.roadstops);
	add("orders", this->orders != other.orders);
	add("cargo", this->cargo != other.cargo);
	add("vehicles", this->vehicles != other.vehicles);
	add("passengers", this->passengers != other.passengers);
	add("tile order", this->tile_order != other.tile_order);
	add("vehicle runtime", this->vehicle_runtime != other.vehicle_runtime);
	add("vehicle caches", this->vehicle_caches != other.vehicle_caches);
	return result.empty() ? "none" : result;
}

DerivedStateDigest ComputeDerivedStateDigest()
{
	DigestAccumulator triggers(0x9e3779b97f4a7c15ULL);
	DigestAccumulator stations(0x243f6a8885a308d3ULL);
	DigestAccumulator roadstops(0x13198a2e03707344ULL);
	DigestAccumulator orders(0xa4093822299f31d0ULL);
	DigestAccumulator cargo(0x082efa98ec4e6c89ULL);
	DigestAccumulator vehicles(0x452821e638d01377ULL);
	DigestAccumulator vehicle_runtime(0x3c6ef372fe94f82bULL);
	DigestAccumulator vehicle_caches(0xa54ff53a5f1d36f1ULL);
	DigestAccumulator passengers(0xbe5466cf34e90c6cULL);

	for (BaseStation *bst : BaseStation::Iterate()) {
		const bool is_station = Station::IsExpected(bst);
		const Station *st = is_station ? Station::From(bst) : nullptr;

		/* Trigger-related state. */
		triggers.Add(bst->index.base());
		triggers.Add(bst->random_bits);
		triggers.Add(bst->waiting_random_triggers.base());
		triggers.Add(bst->cached_anim_triggers.base());
		triggers.Add(bst->cached_roadstop_anim_triggers.base());
		triggers.AddCargoTypes(bst->cached_cargo_triggers);
		triggers.AddCargoTypes(bst->cached_roadstop_cargo_triggers);
		triggers.Add(bst->tile_waiting_random_triggers.size());
		for (const auto &[tile, trigger] : bst->tile_waiting_random_triggers) {
			triggers.Add(tile);
			triggers.Add(trigger.base());
		}
		triggers.Add(bst->speclist.size());
		for (const auto &spec : bst->speclist) {
			triggers.Add(spec.localidx);
			triggers.Add(spec.spec != nullptr);
		}
		triggers.Add(bst->roadstop_speclist.size());
		for (const auto &spec : bst->roadstop_speclist) {
			triggers.Add(spec.localidx);
			triggers.Add(spec.spec != nullptr);
		}

		/* Station layout and derived spatial caches. */
		stations.Add(bst->index.base());
		stations.Add(bst->xy);
		stations.Add(bst->owner.base());
		stations.Add(bst->facilities.base());
		stations.Add(bst->buried_level);
		stations.Add(bst->buried_levels.size());
		for (int16_t level : bst->buried_levels) stations.AddSigned(level);
		stations.Add(bst->buried_road_levels.size());
		for (int16_t level : bst->buried_road_levels) stations.AddSigned(level);
		AddTileArea(stations, bst->train_station);
		for (const RoadStopTileData &data : bst->custom_roadstop_tile_data) {
			stations.Add(data.tile);
			stations.Add(data.random_bits);
			stations.Add(data.animation_frame);
		}
		if (st == nullptr) continue;

		stations.Add(st->rect.left);
		stations.Add(st->rect.top);
		stations.Add(st->rect.right);
		stations.Add(st->rect.bottom);
		stations.Add(st->platform_bridge);
		stations.Add(st->station_tiles);
		AddBitmap(stations, st->catchment_tiles);
		stations.Add(st->bridge_platform_tiles.size());
		for (TileIndex tile : st->bridge_platform_tiles) stations.Add(tile);
		stations.Add(st->bridge_platform_styles.size());
		for (uint16_t style : st->bridge_platform_styles) stations.Add(style);
		stations.Add(st->bridge_road_stop_tiles.size());
		for (TileIndex tile : st->bridge_road_stop_tiles) stations.Add(tile);
		stations.Add(st->bridge_road_stop_styles.size());
		for (uint16_t style : st->bridge_road_stop_styles) stations.Add(style);
		AddTileArea(stations, st->bus_station);
		AddTileArea(stations, st->truck_station);
		AddTileArea(stations, st->airport);
		stations.Add(st->airport.flags);
		stations.Add(st->airport.type);
		stations.Add(st->airport.layout);
		stations.Add(static_cast<uint64_t>(to_underlying(st->airport.rotation)));

		for (CargoType cargo_type : EnumRange(NUM_CARGO)) {
			cargo.Add(st->index.base());
			cargo.Add(static_cast<uint64_t>(to_underlying(cargo_type)));
			AddGoodsEntry(cargo, st->goods[cargo_type]);
		}

		passengers.Add(st->index.base());
		passengers.Add(st->passenger_routes.size());
		for (const auto &[destination, hint] : st->passenger_routes) {
			passengers.Add(destination.base());
			passengers.Add(hint.tick);
			passengers.Add(hint.legs);
			for (size_t i = 0; i < std::size(hint.vehicle); ++i) {
				passengers.Add(hint.vehicle[i].base());
				passengers.Add(hint.schedule[i].base());
				passengers.Add(hint.cursor[i]);
				passengers.Add(hint.board[i]);
				passengers.Add(hint.leave[i]);
			}
		}
		passengers.Add(st->passenger_misses.size());
		for (const auto &[key, miss] : st->passenger_misses) {
			passengers.Add(key.first.base());
			passengers.Add(key.second);
			passengers.Add(miss.tick);
			passengers.Add(miss.ticket.train.base());
			passengers.Add(miss.ticket.schedule.base());
			passengers.Add(miss.ticket.call);
			passengers.Add(miss.ticket.visit);
			passengers.Add(miss.ticket.alight.base());
		}
		passengers.Add(st->next_passenger_sale);
		passengers.Add(st->passenger_sale_requested);

		vehicle_runtime.Add(st->index.base());
		vehicle_runtime.Add(st->loading_vehicles.size());
		for (const Vehicle *lv : st->loading_vehicles) {
			vehicle_runtime.Add(lv != nullptr ? lv->index.base() : UINT32_MAX);
		}
	}

	for (RoadStop *rs : RoadStop::Iterate()) {
		roadstops.Add(rs->index.base());
		roadstops.Add(rs->xy);
		roadstops.AddSigned(rs->level);
		roadstops.Add(rs->deck_ramp);
		roadstops.Add(rs->deck_stop_type);
		roadstops.Add(rs->buried_drive_through);
		roadstops.Add(rs->IsDriveThroughStop());
		roadstops.Add(rs->IsBuried());
		roadstops.Add(rs->IsDeckStop());
		roadstops.Add(rs->HasFreeBay());
		roadstops.Add(rs->IsFreeBay(0));
		roadstops.Add(rs->IsFreeBay(1));
		roadstops.Add(rs->IsEntranceBusy());
		roadstops.Add(rs->HasEntries());
		if (rs->HasEntries()) {
			const RoadStop::Entry &east = rs->GetEntry(DiagDirection::NE);
			const RoadStop::Entry &west = rs->GetEntry(DiagDirection::NW);
			roadstops.Add(east.GetLength());
			roadstops.Add(east.GetOccupied());
			roadstops.Add(west.GetLength());
			roadstops.Add(west.GetOccupied());
		}
	}

	/* The destination refcount map is derived from orders; ensure it is built
	 * before hashing so both peers compare the same representation. */
	IntialiseOrderDestinationRefcountMap();
	for (const OrderList *ol : OrderList::Iterate()) {
		orders.Add(ol->index.base());
		orders.Add(ol->GetNumOrders());
		orders.Add(ol->GetNumManualOrders());
		orders.Add(ol->GetNumVehicles());
		orders.AddSigned(ol->GetTimetableDurationIncomplete());
		orders.AddSigned(ol->GetTotalDuration());
		const Vehicle *first = ol->GetFirstSharedVehicle();
		orders.Add(first != nullptr ? first->index.base() : UINT32_MAX);
		for (const Order &order : ol->GetOrderVector()) {
			orders.Add(static_cast<uint64_t>(to_underlying(order.GetType())));
		}
	}
	orders.Add(_order_destination_refcount_map.size());
	for (const auto &[key, count] : _order_destination_refcount_map) {
		orders.Add(key);
		orders.Add(count);
	}

	for (Vehicle *v : Vehicle::Iterate()) {
		vehicles.Add(v->index.base());
		vehicles.Add(static_cast<uint64_t>(to_underlying(v->type)));
		vehicles.Add(v->tile);
		vehicles.AddSigned(v->x_pos);
		vehicles.AddSigned(v->y_pos);
		vehicles.Add(static_cast<uint64_t>(to_underlying(v->direction)));
		vehicles.Add(v->cur_speed);
		vehicles.Add(v->subspeed);
		vehicles.Add(v->vehstatus.base());
		vehicles.Add(v->cargo_type);
		vehicles.Add(v->cargo_cap);
		vehicles.Add(v->Primary() != nullptr ? v->Primary()->index.base() : UINT32_MAX);
		vehicles.Add(v->First() != nullptr ? v->First()->index.base() : UINT32_MAX);
		vehicles.Add(v->Last() != nullptr ? v->Last()->index.base() : UINT32_MAX);
		cargo.Add(v->index.base());
		cargo.Add(v->cargo.TotalCount());
		cargo.Add(v->cargo.CargoPeriodsInTransit());
		cargo.Add(v->cargo.StoredCount());
		cargo.Add(v->cargo.ReservedCount());
		cargo.Add(v->cargo.UnloadCount());
		cargo.Add(v->cargo.RemainingCount());
		cargo.AddSigned(static_cast<int64_t>(v->cargo.GetFeederShare()));
		AddCargoPacketList(cargo, *v->cargo.Packets());

		/* Runtime state that is saved but did not participate in the old
		 * digest. These are common sources of load/unload, running-cost and
		 * speed differences between a long-running server and a fresh client. */
		vehicle_runtime.Add(v->index.base());
		vehicle_runtime.Add(v->load_unload_ticks);
		vehicle_runtime.Add(v->current_order_time);
		vehicle_runtime.AddSigned(v->lateness_counter);
		vehicle_runtime.Add(v->travel_ticks);
		vehicle_runtime.Add(v->current_loading_time);
		vehicle_runtime.Add(v->last_loading_tick.base());
		vehicle_runtime.Add(v->last_loading_station.base());
		vehicle_runtime.Add(v->last_station_visited.base());
		vehicle_runtime.Add(v->day_counter);
		vehicle_runtime.Add(v->tick_counter);
		vehicle_runtime.Add(v->wait_counter);
		vehicle_runtime.Add(v->progress);
		vehicle_runtime.Add(v->running_ticks);
		vehicle_runtime.Add(v->acceleration);
		vehicle_runtime.Add(v->vehicle_flags.base());
		vehicle_runtime.Add(v->random_bits);
		vehicle_runtime.Add(v->waiting_random_triggers.base());
		vehicle_runtime.Add(v->cur_real_order_index);
		vehicle_runtime.Add(v->cur_implicit_order_index);
		vehicle_runtime.Add(v->cur_timetable_order_index);
		vehicle_runtime.Add(static_cast<uint64_t>(to_underlying(v->current_order.GetType())));
		vehicle_runtime.Add(v->current_order.GetDestination().base());
		vehicle_runtime.Add(v->breakdown_ctr);
		vehicle_runtime.Add(v->breakdown_delay);
		vehicle_runtime.Add(v->breakdowns_since_last_service);
		vehicle_runtime.Add(v->breakdown_chance);
		vehicle_runtime.Add(v->breakdown_chance_factor);
		vehicle_runtime.Add(v->breakdown_type);
		vehicle_runtime.Add(v->breakdown_severity);
		if (v->type == VehicleType::Train) {
			const Train *t = Train::From(v);
			/* Do not digest t->flags wholesale: ConsistSpeedReduction is allowed to be
			 * conservatively set on a running server while the joining client recomputes
			 * the exact value in AfterLoadVehiclesPhase2. */
			vehicle_runtime.Add(static_cast<uint64_t>(to_underlying(t->force_proceed)));
			vehicle_runtime.Add(t->wait_counter);
		}

		if (v->type == VehicleType::Train || v->type == VehicleType::Road ||
				v->type == VehicleType::Aircraft || v->type == VehicleType::Ship) {
			/* Normalize grf_cache so valid-bits differ only if the callback
			 * results differ, not because one peer has evaluated them lazily. */
			FillNewGRFVehicleCache(v);
			vehicle_caches.Add(v->index.base());
			vehicle_caches.Add(v->grf_cache.cache_valid);
			vehicle_caches.Add(v->grf_cache.position_consist_length);
			vehicle_caches.Add(v->grf_cache.position_same_id_length);
			vehicle_caches.Add(v->grf_cache.consist_cargo_information);
			vehicle_caches.Add(v->grf_cache.company_information);
			vehicle_caches.Add(v->grf_cache.position_in_vehicle);
			vehicle_caches.Add(v->grf_cache.sprite_position_delta);
			vehicle_caches.Add(v->vcache.cached_max_speed);
			vehicle_caches.Add(v->vcache.cached_cargo_age_period);
			vehicle_caches.Add(v->vcache.cached_vis_effect);
			if (v->IsGroundVehicle()) {
				const GroundVehicleCache *gc = v->GetGroundVehicleCache();
				vehicle_caches.Add(gc->cached_weight);
				vehicle_caches.Add(gc->cached_slope_resistance);
				vehicle_caches.Add(gc->cached_max_te);
				vehicle_caches.Add(gc->cached_axle_resistance);
				vehicle_caches.Add(gc->cached_max_track_speed);
				vehicle_caches.Add(gc->cached_power);
				vehicle_caches.Add(gc->cached_air_drag);
				vehicle_caches.Add(gc->cached_total_length);
				vehicle_caches.Add(gc->first_engine.base());
				vehicle_caches.Add(gc->cached_veh_length);
			}
			if (v->type == VehicleType::Train) {
				const Train *t = Train::From(v);
				vehicle_caches.Add(static_cast<uint64_t>(t->tcache.cached_tflags));
				vehicle_caches.Add(t->tcache.cached_num_engines);
				vehicle_caches.Add(t->tcache.cached_centre_mass);
				vehicle_caches.Add(t->tcache.cached_braking_length);
				vehicle_caches.Add(t->tcache.cached_veh_weight);
				vehicle_caches.Add(t->tcache.cached_uncapped_decel);
				vehicle_caches.Add(t->tcache.cached_deceleration);
				vehicle_caches.Add(t->tcache.user_def_data);
				vehicle_caches.AddSigned(t->tcache.cached_curve_speed_mod);
				vehicle_caches.Add(t->tcache.cached_max_curve_speed);
			}
			if (v->type == VehicleType::Aircraft) {
				const Aircraft *a = Aircraft::From(v);
				vehicle_caches.Add(a->acache.cached_max_range);
				vehicle_caches.Add(a->acache.cached_max_range_sqr);
			}
		}
	}

	cargo.Add(CargoPacket::GetNumItems());
	cargo.Add(CargoPacket::GetWaitingTicketDigest());
	cargo.Add(CargoPacket::GetDeferredPaymentDigest());

	DerivedStateDigest digest;
	digest.triggers = triggers.Finish();
	digest.stations = stations.Finish();
	digest.roadstops = roadstops.Finish();
	digest.orders = orders.Finish();
	digest.cargo = cargo.Finish();
	digest.vehicles = vehicles.Finish();
	digest.vehicle_runtime = vehicle_runtime.Finish();
	digest.vehicle_caches = vehicle_caches.Finish();
	digest.passengers = passengers.Finish();
	digest.tile_order = ComputeVehicleTileHashOrderDigest();
	return digest;
}
