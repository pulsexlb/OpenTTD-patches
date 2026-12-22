/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file station.cpp Implementation of the station base class. */

#include "stdafx.h"
#include "waypoint_func.h"
#include "waypoint_base.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "company_func.h"
#include "company_base.h"
#include "roadveh.h"
#include "train.h"
#include "station_func.h"
#include "passenger_journey.h"
#include "viewport_func.h"
#include "viewport_kdtree.h"
#include "date_func.h"
#include "economy_func.h"
#include "maintenance_func.h"
#include "command_func.h"
#include "news_func.h"
#include "aircraft.h"
#include "air.h"
#include "vehiclelist.h"
#include "core/pool_func.hpp"
#include "station_base.h"
#include "rail_platform_geometry.h"
#include "landscape.h"
#include "station_kdtree.h"
#include "roadstop_base.h"
#include "industry.h"
#include "town.h"
#include "core/random_func.hpp"
#include "linkgraph/linkgraph.h"
#include "linkgraph/linkgraphschedule.h"
#include "tracerestrict.h"
#include "newgrf.h"
#include "newgrf_debug.h"
#include "3rdparty/cpp-btree/btree_set.h"
#include "3rdparty/robin_hood/robin_hood.h"

#include "table/strings.h"

#include "bridge_map.h"
#include "safeguards.h"

/** The pool of stations. */
StationPool _station_pool("Station");
INSTANTIATE_POOL_METHODS(Station)

std::vector<ExtraStationNameInfo> _extra_station_names;
uint8_t _extra_station_names_probability;

const StationCargoList _empty_cargo_list{};
const FlowStatMap _empty_flows{};

StationKdtree _station_kdtree{};

void RebuildStationKdtree()
{
	std::vector<StationID> stids;
	for (const Station *st : Station::Iterate()) {
		if (!st->IsExternalMarket()) stids.push_back(st->index);
	}
	_station_kdtree.Build(stids.begin(), stids.end());
}


BaseStation::~BaseStation()
{
	if (CleaningPool()) return;

	CloseWindowById(WindowClass::TrainList,       VehicleListIdentifier(VehicleListType::Station, VehicleType::Train,    this->owner, this->index).ToWindowNumber());
	CloseWindowById(WindowClass::RoadVehicleList, VehicleListIdentifier(VehicleListType::Station, VehicleType::Road,     this->owner, this->index).ToWindowNumber());
	CloseWindowById(WindowClass::ShipList,        VehicleListIdentifier(VehicleListType::Station, VehicleType::Ship,     this->owner, this->index).ToWindowNumber());
	CloseWindowById(WindowClass::AircraftList,    VehicleListIdentifier(VehicleListType::Station, VehicleType::Aircraft, this->owner, this->index).ToWindowNumber());
	CloseWindowById(WindowClass::StationCargoGraph, this->index);

	extern void CloseStationDeparturesWindow(StationID station);
	CloseStationDeparturesWindow(this->index);
}

Station::Station(StationID index, TileIndex tile) :
	SpecializedStation<Station, false>(index, tile),
	bus_station(INVALID_TILE, 0, 0),
	truck_station(INVALID_TILE, 0, 0),
	ship_station(INVALID_TILE, 0, 0),
	indtype(IT_INVALID),
	extra_name_index(UINT16_MAX),
	time_since_load(255),
	time_since_unload(255)
{
	/* this->random_bits is set in Station::AddFacility() */
}

/** The track on a bridge is addressed by its ramps, its platform graphics by deck tile. */
static std::map<TileIndex, std::map<TileIndex, Station *>> _bridge_platform_ramps;
static std::map<TileIndex, Station *> _bridge_platform_tiles;

static std::map<TileIndex, BridgeRoadStopEntry> _bridge_road_stop_tiles;
static std::set<TileIndex> _bridge_road_stop_ramps;

BridgeRoadStopEntry GetBridgeRoadStop(TileIndex tile)
{
	static const BridgeRoadStopEntry none{nullptr, nullptr, RoadStopType::Bus};
	const auto it = _bridge_road_stop_tiles.find(tile);
	return it == _bridge_road_stop_tiles.end() ? none : it->second;
}

/**
 * Find a road stop of a station on the bridge entered through a ramp.
 * The track follower skips deck tiles, so ramps are the nodes a pathfinder sees.
 */
BridgeRoadStopEntry GetBridgeRoadStopFromRamp(TileIndex ramp, const Station *st)
{
	static const BridgeRoadStopEntry none{nullptr, nullptr, RoadStopType::Bus};
	if (st == nullptr || !IsBridgeTile(ramp) ||
			GetTunnelBridgeTransportType(ramp) != TransportType::Road) return none;
	const TileIndex other = GetOtherBridgeEnd(ramp);
	const DiagDirection dir = GetTunnelBridgeDirection(ramp);
	TileIndex tile = TileAddByDiagDir(ramp, dir);
	while (tile != INVALID_TILE && tile != other) {
		const auto it = _bridge_road_stop_tiles.find(tile);
		if (it != _bridge_road_stop_tiles.end() && it->second.st == st) return it->second;
		tile = TileAddByDiagDir(tile, dir);
	}
	return none;
}

/** Whether either end of this ramp leads onto a bridge that carries road stops. */
bool BridgeHasRoadStop(TileIndex ramp)
{
	return _bridge_road_stop_ramps.contains(ramp);
}

void Station::IndexBridgeRoadStop(bool add)
{
	if (this->bridge_road_stop_tiles.empty()) return;
	if (CleaningPool()) {
		if (add) return;
		for (TileIndex tile : this->bridge_road_stop_tiles) {
			_bridge_road_stop_tiles.erase(tile);
			_bridge_road_stop_ramps.erase(GetNorthernBridgeEnd(tile));
			_bridge_road_stop_ramps.erase(GetOtherBridgeEnd(GetNorthernBridgeEnd(tile)));
		}
		return;
	}
	/* The stop type is only kept by the station's stop lists. */
	std::map<TileIndex, std::pair<RoadStop *, RoadStopType>> stops;
	for (auto [list, type] : {std::pair{this->bus_stops, RoadStopType::Bus}, std::pair{this->truck_stops, RoadStopType::Truck}}) {
		for (const RoadStop *rs = list; rs != nullptr; rs = rs->next) stops.emplace(rs->xy, std::pair{const_cast<RoadStop *>(rs), type});
	}
	for (TileIndex tile : this->bridge_road_stop_tiles) {
		if (add) {
			const auto it = stops.find(tile);
			assert(it != stops.end());
			_bridge_road_stop_tiles[tile] = {it->second.first, this, it->second.second};
			_bridge_road_stop_ramps.insert(GetNorthernBridgeEnd(tile));
			_bridge_road_stop_ramps.insert(GetOtherBridgeEnd(GetNorthernBridgeEnd(tile)));
		} else {
			_bridge_road_stop_tiles.erase(tile);
		}
	}
	if (!add) {
		/* Ramps of bridges that still carry a stop of any station stay behind. */
		_bridge_road_stop_ramps.clear();
		for (const auto &[tile, entry] : _bridge_road_stop_tiles) {
			_bridge_road_stop_ramps.insert(GetNorthernBridgeEnd(tile));
			_bridge_road_stop_ramps.insert(GetOtherBridgeEnd(GetNorthernBridgeEnd(tile)));
		}
	}
}

/** Stations with rail platforms that cannot be discovered from surface station tiles. */
static btree::btree_set<StationID> _layered_catchment_stations;

Station *GetBridgePlatform(TileIndex tile)
{
	auto it = _bridge_platform_tiles.find(tile);
	return it == _bridge_platform_tiles.end() ? nullptr : it->second;
}

Station *GetBridgePlatformByRamp(TileIndex ramp)
{
	auto it = _bridge_platform_ramps.find(ramp);
	if (it == _bridge_platform_ramps.end()) return nullptr;
	const auto &platforms = it->second;
	return ramp < platforms.begin()->first ? platforms.begin()->second : platforms.rbegin()->second;
}

/** All distinct rail stations with a deck platform behind this ramp, in deck-tile order. */
std::vector<Station *> GetBridgePlatformsByRamp(TileIndex ramp)
{
	std::vector<Station *> stations;
	auto it = _bridge_platform_ramps.find(ramp);
	if (it == _bridge_platform_ramps.end()) return stations;
	for (const auto &[tile, station] : it->second) {
		if (std::find(stations.begin(), stations.end(), station) == stations.end()) stations.push_back(station);
	}
	return stations;
}

static std::map<TileIndex, TileArea> _bridge_platform_areas;

TileArea GetBridgePlatformArea(TileIndex tile, const Station *st)
{
	auto ramps = _bridge_platform_ramps.find(tile);
	if (ramps != _bridge_platform_ramps.end()) {
		const auto &spans = ramps->second;
		if (tile < spans.begin()->first) {
			for (const auto &[first, station] : spans) if (station == st) return _bridge_platform_areas.at(first);
		} else {
			for (auto it = spans.rbegin(); it != spans.rend(); ++it) if (it->second == st) return _bridge_platform_areas.at(it->first);
		}
	} else if (GetBridgePlatform(tile) == st) {
		auto it = _bridge_platform_areas.find(tile);
		if (it != _bridge_platform_areas.end()) return it->second;
	}
	return TileArea(INVALID_TILE, 0, 0);
}

static std::map<TileIndex, Waypoint *> _bridge_waypoint_tiles;
static std::map<TileIndex, std::map<TileIndex, Waypoint *>> _bridge_waypoint_ramps;

Waypoint *GetBridgeWaypoint(TileIndex tile)
{
	const auto it = _bridge_waypoint_tiles.find(tile);
	return it == _bridge_waypoint_tiles.end() ? nullptr : it->second;
}

Waypoint *GetBridgeWaypointByRamp(TileIndex ramp)
{
	const auto it = _bridge_waypoint_ramps.find(ramp);
	if (it == _bridge_waypoint_ramps.end()) return nullptr;
	const auto &waypoints = it->second;
	return ramp < waypoints.begin()->first ? waypoints.begin()->second : waypoints.rbegin()->second;
}

const Waypoint *GetTrainBridgeWaypoint(const Train *part)
{
	if (part->track != TRACK_BIT_WORMHOLE || !IsRailBridgeHeadTile(part->tile)) return nullptr;
	const auto *wp = GetBridgeWaypoint(TileVirtXY(part->x_pos, part->y_pos));
	if (wp == nullptr || wp->bridge_ramp != std::min(part->tile, GetOtherBridgeEnd(part->tile))) return nullptr;
	return wp;
}

/** Return the continuous strip containing a waypoint tile. */
TileArea GetBridgeWaypointArea(TileIndex tile, const Waypoint *wp)
{
	const auto &tiles = wp->bridge_waypoint_tiles;
	auto part = std::ranges::lower_bound(tiles, tile);
	if (part == tiles.end() || *part != tile) return {};
	const auto step = TileOffsByAxis(DiagDirToAxis(GetTunnelBridgeDirection(wp->bridge_ramp)));
	auto first = part, last = part;
	while (first != tiles.begin() && *std::prev(first) + step == *first) --first;
	while (std::next(last) != tiles.end() && *last + step == *std::next(last)) ++last;
	return TileArea(*first, *last);
}

void Waypoint::IndexBridgeWaypoint(bool add)
{
	if (this->bridge_waypoint_tiles.empty()) return;
	for (TileIndex tile : this->bridge_waypoint_tiles) {
		if (add) _bridge_waypoint_tiles.emplace(tile, this);
		else _bridge_waypoint_tiles.erase(tile);
	}
	if (CleaningPool()) {
		_bridge_waypoint_ramps.clear();
		return;
	}
	for (TileIndex ramp : {this->bridge_ramp, GetOtherBridgeEnd(this->bridge_ramp)}) {
		if (add) {
			_bridge_waypoint_ramps[ramp].emplace(this->train_station.tile, this);
		} else {
			auto it = _bridge_waypoint_ramps.find(ramp);
			it->second.erase(this->train_station.tile);
			if (it->second.empty()) _bridge_waypoint_ramps.erase(it);
		}
	}
}

/** Resolve the platform at the vehicle position, or the upcoming platform on its current bridge. */
TileArea GetLayeredRailPlatformArea(const Train *part, const BaseStation *station, bool approaching)
{
	const TileIndex tile = TileVirtXY(part->x_pos, part->y_pos);
	if (part->track == TRACK_BIT_WORMHOLE && IsRailBridgeHeadTile(part->tile)) {
		const Direction moving_dir = part->GetMovingDirection();
		if (!IsDiagonalDirection(moving_dir) || DiagDirToAxis(DirToDiagDir(moving_dir)) != DiagDirToAxis(GetTunnelBridgeDirection(part->tile))) {
			return {};
		}
	}
	if (Waypoint::IsExpected(station) && part->track == TRACK_BIT_WORMHOLE && IsRailBridgeHeadTile(part->tile)) {
		const auto *wp = Waypoint::From(station);
		const TileIndex north = std::min(part->tile, GetOtherBridgeEnd(part->tile));
		if (wp->bridge_ramp == north) {
			auto area = GetBridgeWaypointArea(tile, wp);
			if (!area.IsEmpty() || !approaching) return area;

			const auto &tiles = wp->bridge_waypoint_tiles;
			auto next = std::ranges::lower_bound(tiles, tile);
			if (DirToDiagDir(part->GetMovingDirection()) != GetTunnelBridgeDirection(north)) {
				return next == tiles.begin() ? TileArea{} : GetBridgeWaypointArea(*std::prev(next), wp);
			}
			if (next != tiles.end()) return GetBridgeWaypointArea(*next, wp);
		}
	}
	if (Station::IsExpected(station) && part->track == TRACK_BIT_WORMHOLE && IsRailBridgeHeadTile(part->tile)) {
		const auto *st = Station::From(station);
		if (st->platform_bridge != INVALID_TILE) {
			auto area = GetBridgePlatformArea(tile, st);
			if (area.IsEmpty() && approaching) area = GetBridgePlatformArea(part->tile, st);
			return area;
		}
	}
	return {};
}

void Station::IndexBridgePlatform(bool add)
{
	for (TileIndex tile : this->bridge_platform_tiles) {
		const TileIndex north = GetNorthernBridgeEnd(tile);
		const TileIndexDiff step = TileOffsByAxis(DiagDirToAxis(GetTunnelBridgeDirection(north)));
		if (std::binary_search(this->bridge_platform_tiles.begin(), this->bridge_platform_tiles.end(), tile - step) &&
				GetNorthernBridgeEnd(tile - step) == north) continue;
		TileIndex last = tile;
		while (std::binary_search(this->bridge_platform_tiles.begin(), this->bridge_platform_tiles.end(), last + step) &&
				GetNorthernBridgeEnd(last + step) == north) last += step;
		const TileArea area(tile, last);
		for (TileIndex ramp : {north, GetOtherBridgeEnd(north)}) {
			if (add) _bridge_platform_ramps[ramp].emplace(tile, this);
			else {
				auto it = _bridge_platform_ramps.find(ramp);
				assert(it != _bridge_platform_ramps.end());
				it->second.erase(tile);
				if (it->second.empty()) _bridge_platform_ramps.erase(it);
			}
		}
		for (TileIndex part : area) {
			if (add) {
				_bridge_platform_tiles.emplace(part, this);
				_bridge_platform_areas.emplace(part, area);
			} else {
				_bridge_platform_tiles.erase(part);
				_bridge_platform_areas.erase(part);
			}
		}
	}
}

/**
 * Clean up a station by clearing vehicle orders, invalidating windows and
 * removing link stats.
 * Aircraft-Hangar orders need special treatment here, as the hangars are
 * actually part of a station (tiletype is STATION), but the order type
 * is OT_GOTO_DEPOT.
 */
Station::~Station()
{
	_layered_catchment_stations.erase(this->index);
	if (!this->bridge_road_stop_tiles.empty()) {
		if (CleaningPool()) {
			_bridge_road_stop_tiles.clear();
			_bridge_road_stop_ramps.clear();
		} else this->IndexBridgeRoadStop(false);
	}
	if (this->platform_bridge != INVALID_TILE) {
		if (CleaningPool()) {
			_bridge_platform_tiles.clear();
			_bridge_platform_areas.clear();
			_bridge_platform_ramps.clear();
		} else this->IndexBridgePlatform(false);
	}
	if (CleaningPool()) {
		for (GoodsEntry &ge : this->goods) {
			if (ge.data != nullptr) ge.data->cargo.OnCleanPool();
		}
		return;
	}

	/* A stop on a bridge deck has no map tile, so clearing tiles never reaches its
	 * record; the station has to take it with it. */
	for (RoadStop **list : {&this->bus_stops, &this->truck_stops}) {
		RoadStop **slot = list;
		while (*slot != nullptr) {
			RoadStop *rs = *slot;
			if (!rs->IsDeckStop()) {
				slot = &rs->next;
				continue;
			}
			*slot = rs->next;
			rs->ClearDriveThrough();
			delete rs;
		}
	}
	this->bridge_road_stop_tiles.clear();
	PassengerServices::ClearTickTimetable();

	/* End the station stops of the vehicles still listed here. The list is
	 * detached first: LeaveStation() removes the vehicle from the station named
	 * by last_station_visited, which need not be this one (it is cleared when
	 * the next order is for the same station), so it would neither remove the
	 * entry being processed nor terminate the loop. */
	{
		std::vector<Vehicle *> loading = std::move(this->loading_vehicles);
		this->loading_vehicles.clear();
		for (Vehicle *v : loading) {
			if (v->last_station_visited != this->index) continue;
			/* An entry can outlive the loading order it was created for; there is
			 * no station stop left to end for it, its cargo payment is already
			 * settled by the LeaveStation() call which changed the order. */
			if (!v->current_order.IsAnyLoadingType()) continue;
			v->LeaveStation();
		}
	}

	for (Aircraft *a : Aircraft::Iterate()) {
		if (!a->IsNormalAircraft()) continue;
		if (a->targetairport == this->index) a->targetairport = StationID::Invalid();
	}

	for (CargoType cargo : EnumRange(NUM_CARGO)) {
		LinkGraph *lg = LinkGraph::GetIfValid(this->goods[cargo].link_graph);
		if (lg == nullptr) continue;

		for (NodeID node = 0; node < lg->Size(); ++node) {
			Station *st = Station::Get((*lg)[node].Station());
			GoodsEntryData *ged = st->goods[cargo].data.get();
			if (ged != nullptr) ged->flows.erase(this->index);
			if (lg->GetConstEdge(node, this->goods[cargo].node).LastUpdate() != EconTime::INVALID_DATE) {
				if (ged != nullptr) ged->flows.DeleteFlows(this->index);
				RerouteCargo(st, cargo, this->index, st->index);
			}
		}
		lg->RemoveNode(this->goods[cargo].node);
		if (lg->Size() == 0) {
			LinkGraphSchedule::instance.Dequeue(lg);
			delete lg;
		}
	}

	for (Vehicle *v : Vehicle::Iterate()) {
		/* Forget about this station if this station is removed */
		if (v->last_station_visited == this->index) {
			v->last_station_visited = StationID::Invalid();
		}
		if (v->last_loading_station == this->index) {
			v->last_loading_station = StationID::Invalid();
		}
	}

	/* Remove station from industries and towns that reference it. */
	this->RemoveFromAllNearbyLists();

	/* Clear the persistent storage. */
	delete this->airport.psa;

	if (this->owner == OWNER_NONE) {
		/* Invalidate all in case of oil rigs. */
		InvalidateWindowClassesData(WindowClass::StationList, 0);
	} else {
		InvalidateWindowData(WindowClass::StationList, this->owner, 0);
	}

	CloseWindowById(WindowClass::StationView, index);
	DeleteNewGRFInspectWindow(GrfSpecFeature::FakeStationStruct, this->index.base());

	/* Now delete all orders that go to the station */
	RemoveOrderFromAllVehicles(OT_GOTO_STATION, this->index);

	TraceRestrictRemoveDestinationID(TROCAF_STATION, this->index);

	/* Remove all news items */
	DeleteStationNews(this->index);

	for (GoodsEntry &ge : this->goods) {
		if (ge.data != nullptr) ge.data->cargo.Truncate();
	}

	CargoPacket::InvalidateAllFrom(this->index);

	if (!this->IsExternalMarket()) _station_kdtree.Remove(this->index);
	if (_viewport_sign_kdtree_valid && this->sign.kdtree_valid()) _viewport_sign_kdtree.Remove(ViewportSignKdtreeItem::MakeStation(this->index));

	if (ShouldShowBaseStationViewportLabel(this)) this->sign.MarkDirty(ZoomLevel::SpriteMax);
}


/**
 * Invalidating of the JoinStation window has to be done
 * after removing item from the pool.
 * @copydoc Pool::PoolItem::PostDestructor
 */
void BaseStation::PostDestructor([[maybe_unused]] size_t index)
{
	InvalidateWindowData(WindowClass::JoinStation, 0, 0);
}

bool BaseStation::SetRoadStopTileData(TileIndex tile, uint8_t data, bool animation)
{
	for (RoadStopTileData &tile_data : this->custom_roadstop_tile_data) {
		if (tile_data.tile == tile) {
			uint8_t &value = animation ? tile_data.animation_frame : tile_data.random_bits;
			if (value == data) return false;
			value = data;
			return true;
		}
	}
	RoadStopTileData tile_data;
	tile_data.tile = tile;
	tile_data.animation_frame = animation ? data : 0;
	tile_data.random_bits = animation ? 0 : data;
	this->custom_roadstop_tile_data.push_back(tile_data);
	return data != 0;
}

void BaseStation::RemoveRoadStopTileData(TileIndex tile)
{
	for (RoadStopTileData &tile_data : this->custom_roadstop_tile_data) {
		if (tile_data.tile == tile) {
			tile_data = this->custom_roadstop_tile_data.back();
			this->custom_roadstop_tile_data.pop_back();
			return;
		}
	}
}

/**
 * Get the primary road stop (the first road stop) that the given vehicle can load/unload.
 * @param v the vehicle to get the first road stop for
 * @return the first roadstop that this vehicle can load at
 */
RoadStop *Station::GetPrimaryRoadStop(const RoadVehicle *v) const
{
	RoadStop *rs = this->GetPrimaryRoadStop(v->IsBus() ? RoadStopType::Bus : RoadStopType::Truck);

	for (; rs != nullptr; rs = rs->next) {
		/* The vehicle cannot go to this roadstop (different roadtype) */
		if (rs->IsBuried() ? !IsBuriedRoadStopUsableBy(rs, v) : !HasTileAnyRoadType(rs->IsDeckStop() ? rs->deck_ramp : rs->xy, v->compatible_roadtypes)) continue;
		/* The vehicle is articulated and can therefore not go to a standard road stop. */
		if (!rs->IsDriveThroughStop() && v->HasArticulatedPart()) continue;

		/* The vehicle can actually go to this road stop. So, return it! */
		break;
	}

	return rs;
}

/**
 * Called when new facility is built on the station. If it is the first facility
 * it initializes also 'xy' and 'random_bits' members
 * @param new_facility_bit The new facility.
 * @param facil_xy The location where this facility is built.
 */
void Station::AddFacility(StationFacility new_facility_bit, TileIndex facil_xy)
{
	if (this->facilities.None()) {
		this->MoveSign(facil_xy);
		this->random_bits = Random();
	}
	this->facilities.Set(new_facility_bit);
	this->owner = _current_company;
	this->build_date = CalTime::CurDate();
	SetWindowClassesDirty(WindowClass::VehicleOrders);
	SetWindowClassesDirty(WindowClass::OrderListEditor);
}

/**
 * Remove a vehicle from this station's list of vehicles loading here.
 *
 * The list is the authority on where the entry lives, which is why callers must
 * not infer the station from the vehicle's last_station_visited: that field can
 * change while the entry exists (see Vehicle::RemoveFromLoadingQueues()).
 * @param v The vehicle to remove.
 * @return True if the vehicle was listed here, false otherwise.
 */
bool Station::RemoveLoadingVehicle(const Vehicle *v)
{
	auto &vehicles = this->loading_vehicles;
	const size_t before = vehicles.size();
	/* PrepareUnload() never registers a vehicle twice, but removing every match
	 * keeps a duplicate from surviving one removal. */
	vehicles.erase(std::remove(vehicles.begin(), vehicles.end(), v), vehicles.end());
	return vehicles.size() != before;
}

/**
 * Marks the tiles of the station as dirty.
 * @param cargo_change Whether only cargo amounts changed.
 * @ingroup dirty
 */
void Station::MarkTilesDirty(bool cargo_change) const
{
	if (this->train_station.IsEmpty()) return;

	/* cargo_change is set if we're refreshing the tiles due to cargo moving
	 * around. */
	if (cargo_change) {
		/* Don't waste time updating if there are no custom station graphics
		 * that might change. Even if there are custom graphics, they might
		 * not change. Unfortunately we have no way of telling. */
		if (this->speclist.empty()) return;
	}

	for (TileIndex tile : this->train_station) {
		if (this->TileBelongsToRailStation(tile)) {
			MarkTileDirtyByTile(tile, VMDF_NOT_MAP_MODE);
		}
	}
}

int GetCornerRailHeight(Slope slope, int base, TrackBits tracks, Track track)
{
	static constexpr Corner corners[] = {Corner::N, Corner::S, Corner::W, Corner::E};
	assert(track >= TRACK_UPPER && track <= TRACK_RIGHT);
	base += ApplyFoundationToSlope(GetRailFoundation(slope, tracks), slope);
	return base + GetSlopeZInCorner(RemoveHalftileSlope(slope), corners[track - TRACK_UPPER]);
}

int GetRailPlatformHeight(TileIndex tile, Track track)
{
	if (!IsDiagonalRailStationTile(tile)) return GetTileMaxZ(tile);
	const auto [slope, base] = GetTileSlopeZ(tile);
	return GetCornerRailHeight(slope, base, GetRailStationTrackBits(tile), track);
}

bool CanChangeDiagonalStationTracks(Slope slope, TrackBits current, TrackBits future)
{
	if (GetRailFoundation(slope, future) == Foundation::Invalid) return false;
	for (Track track : SetTrackBitIterator(current & future)) {
		if (GetCornerRailHeight(slope, 0, current, track) != GetCornerRailHeight(slope, 0, future, track)) return false;
	}
	return true;
}

/** Advance to the unique connecting platform track across the exit edge. */
bool AdvanceRailPlatform(RailPlatformPosition &p)
{
	const DiagDirection exit = TrackdirToExitdir(p.td);
	const TileIndex next = p.Next().tile;
	if (next == INVALID_TILE || !IsRailStationTile(next) || GetStationIndex(next) != GetStationIndex(p.tile)) return false;

	/* Station tracks are either a single rail or a parallel pair. Only one
	 * of them can meet this edge, including where a platform bends. */
	const TrackdirBits reachable = TrackBitsToTrackdirBits(GetRailStationPlatformBits(next)) & DiagdirReachesTrackdirs(exit);
	if (reachable == TRACKDIR_BIT_NONE) return false;
	const Trackdir td = FindFirstTrackdir(reachable);
	const RailType rt = GetRailTypeByTrack(p.tile, p.GetTrack());
	const RailType next_rt = GetRailTypeByTrack(next, TrackdirToTrack(td));
	if (!IsCompatibleRail(next_rt, rt)) return false;
	if ((IsDiagonalRailStationTile(p.tile) || IsDiagonalRailStationTile(next) || td != NextTrackdir(p.td)) &&
			GetRailPlatformHeight(next, TrackdirToTrack(td)) != GetRailPlatformHeight(p.tile, p.GetTrack())) return false;
	if ((reachable & TrackdirCrossesTrackdirs(p.td)) != TRACKDIR_BIT_NONE && Rail90DegTurnDisallowed(rt, next_rt, _settings_game.pf.forbid_90_deg)) return false;

	p = {next, td};
	return true;
}

int GetRailPlatformLengthAhead(RailPlatformPosition origin)
{
	if (!origin.IsPlatform()) return 0;
	if (IsRailWaypointTile(origin.tile)) return origin.PieceLength();

	RailPlatformPosition p = origin;
	int length = 0;
	for (;;) {
		length += p.PieceLength();
		if (!AdvanceRailPlatform(p)) break;
		/* A platform covering a closed circuit has no physical end. Retain its
		 * straight stopping sections rather than measuring around it twice. */
		if (p.tile == origin.tile && p.td == origin.td) return origin.CountAhead() * origin.PieceLength();
	}
	return length;
}

/** The flat rail on this level belonging to the requested facility. */
static const BuriedTrack *GetBuriedPlatformRail(int level, TileIndex tile, uint16_t facility)
{
	if (facility == UINT16_MAX) return nullptr;
	const auto it = _buried_tracks.find({level, tile});
	if (it == _buried_tracks.end() || it->second.facility != facility || it->second.uphill != DiagDirection::Invalid) return nullptr;
	return &it->second;
}

/** A diagonal platform only occupies the recorded half-tracks, not the whole tile. */
TrackBits GetBuriedPlatformTrackBits(const BuriedTrack &rail)
{
	if (rail.facility == UINT16_MAX) return TRACK_BIT_NONE;
	return static_cast<TrackBits>(rail.bits & (rail.platform_bits != 0 ? rail.platform_bits : rail.bits));
}

bool IsBuriedPlatformPosition(int level, RailPlatformPosition p, uint16_t facility)
{
	if (!IsValidTrackdir(p.td)) return false;
	const auto *rail = GetBuriedPlatformRail(level, p.tile, facility);
	return rail != nullptr && HasBit(GetBuriedPlatformTrackBits(*rail), p.GetTrack());
}

std::optional<RailPlatformPosition> GetBuriedPlatformPosition(const UndergroundRouteStep &step, uint16_t facility)
{
	const RailPlatformPosition p{step.tile, step.direction};
	if (step.entry_level != step.exit_level || !IsBuriedPlatformPosition(step.entry_level, p, facility)) return std::nullopt;
	return p;
}

std::optional<RailPlatformPosition> GetBuriedPlatformPosition(const Train *part, uint16_t facility)
{
	const auto step = GetTrainBuriedPosition(part);
	return step.has_value() ? GetBuriedPlatformPosition(*step, facility) : std::nullopt;
}

std::optional<RailPlatformPosition> NextBuriedPlatformPosition(int level, RailPlatformPosition p, uint16_t facility)
{
	if (!IsValidTrackdir(p.td)) return std::nullopt;
	const auto *rail = GetBuriedPlatformRail(level, p.tile, facility);
	if (rail == nullptr || !HasBit(GetBuriedPlatformTrackBits(*rail), p.GetTrack())) return std::nullopt;

	const Trackdir next_nominal = NextTrackdir(p.td);
	const TileIndex next = p.Next().tile;
	if (!IsValidTile(next)) return std::nullopt;
	const auto *next_rail = GetBuriedPlatformRail(level, next, facility);
	if (next_rail == nullptr || rail->owner != next_rail->owner) return std::nullopt;

	/* A platform is either a single rail or a parallel pair. Only one of
	 * them can meet this edge, including where the platform bends. */
	const TrackdirBits reachable = TrackBitsToTrackdirBits(GetBuriedPlatformTrackBits(*next_rail)) & DiagdirReachesTrackdirs(TrackdirToExitdir(p.td));
	if (!HasExactlyOneBit(reachable)) return std::nullopt;
	const Trackdir td = FindFirstTrackdir(reachable);
	const bool turn_90 = td != next_nominal && (reachable & TrackdirCrossesTrackdirs(p.td)) != TRACKDIR_BIT_NONE;
	if (rail->label != next_rail->label || turn_90) {
		const RailType rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(rail->label));
		const RailType next_rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(next_rail->label));
		if (rt == INVALID_RAILTYPE || next_rt == INVALID_RAILTYPE || !IsCompatibleRail(next_rt, rt)) return std::nullopt;
		if (turn_90 && Rail90DegTurnDisallowed(rt, next_rt, _settings_game.pf.forbid_90_deg)) return std::nullopt;
	}
	return RailPlatformPosition{next, td};
}

int GetBuriedPlatformLengthAhead(int level, RailPlatformPosition origin, uint16_t facility)
{
	if (!IsBuriedPlatformPosition(level, origin, facility)) return 0;

	int length = origin.PieceLength();
	int straight_length = length;
	bool straight = true;
	for (RailPlatformPosition p = origin;;) {
		const auto next = NextBuriedPlatformPosition(level, p, facility);
		if (!next.has_value()) return length;
		/* As on the surface, a loop has no exit; use only its straight section. */
		if (next->tile == origin.tile && next->td == origin.td) return straight_length;
		length += next->PieceLength();
		straight = straight && next->td == NextTrackdir(p.td);
		if (straight) straight_length = length;
		p = *next;
	}
}

std::optional<RailPlatformPosition> GetBuriedPlatformPosition(int level, TileIndex tile, uint16_t facility, Direction dir)
{
	const auto *rail = GetBuriedPlatformRail(level, tile, facility);
	if (rail == nullptr) return std::nullopt;
	/* Facing direction alone cannot distinguish a pair of parallel half-tracks. */
	std::optional<RailPlatformPosition> best;
	int best_length = -1;
	for (Track track : SetTrackBitIterator(GetBuriedPlatformTrackBits(*rail))) {
		const Trackdir td = TrackDirectionToTrackdir(track, dir);
		if (!IsValidTrackdir(td)) continue;
		const RailPlatformPosition pos{tile, td};
		const int length = GetBuriedPlatformLengthAhead(level, pos, facility);
		if (length > best_length) {
			best = pos;
			best_length = length;
		}
	}
	return best;
}

int GetBuriedPlatformLength(int level, RailPlatformPosition origin, uint16_t facility)
{
	const int ahead = GetBuriedPlatformLengthAhead(level, origin, facility);
	if (ahead == 0) return 0;
	return ahead + GetBuriedPlatformLengthAhead(level, origin.Reverse(), facility) - origin.PieceLength();
}

/* virtual */ uint Station::GetPlatformLength(TileIndex tile) const
{
	assert_tile(this->TileBelongsToRailStation(tile), tile);

	TileIndexDiff delta = TileOffsByAxis(GetRailStationAxis(tile));

	TileIndex t = tile;
	uint len = 0;
	do {
		t -= delta;
		len++;
	} while (IsCompatibleTrainStationTile(t, tile));

	t = tile;
	do {
		t += delta;
		len++;
	} while (IsCompatibleTrainStationTile(t, tile));

	return len - 1;
}

/* virtual */ uint Station::GetPlatformLength(TileIndex tile, DiagDirection dir) const
{
	TileIndex start_tile = tile;
	uint length = 0;
	dbg_assert_tile(IsRailStationTile(tile), tile);
	dbg_assert(dir < DiagDirection::End);

	do {
		length++;
		tile += TileOffsByDiagDir(dir);
	} while (IsCompatibleTrainStationTile(tile, start_tile));

	return length;
}

static uint GetRailCatchmentRadius()
{
	return (_settings_game.station.modified_catchment ? CA_TRAIN : CA_UNMODIFIED) + _settings_game.station.catchment_increase;
}

/**
 * Get the catchment size of an individual station tile.
 * @param tile Station tile to get catchment size of.
 * @param st Associated station of station tile.
 * @pre IsTileType(tile, TileType::Station)
 * @return The catchment size of the station tile.
 */
static uint GetTileCatchmentRadius(TileIndex tile, const Station *st)
{
	dbg_assert(IsTileType(tile, TileType::Station));

	const int32_t inc = _settings_game.station.catchment_increase;

	if (_settings_game.station.modified_catchment) {
		switch (GetStationType(tile)) {
			case StationType::Rail:    return GetRailCatchmentRadius();
			case StationType::Oilrig:  return CA_UNMODIFIED + inc;
			case StationType::Airport: return st->airport.AirportCatchmentRadius() + inc;
			case StationType::Truck:   return CA_TRUCK + inc;
			case StationType::Bus:     return CA_BUS + inc;
			case StationType::Dock:    return CA_DOCK + inc;

			default:
				NOT_REACHED();

			case StationType::Buoy:
			case StationType::RailWaypoint:
			case StationType::RoadWaypoint:
				return CA_NONE;
		}
	} else {
		switch (GetStationType(tile)) {
			default:
				return CA_UNMODIFIED + inc;

			case StationType::Buoy:
			case StationType::RailWaypoint:
			case StationType::RoadWaypoint:
				return CA_NONE;
		}
	}
}

/**
 * Determines the catchment radius of the station
 * @return The radius
 */
uint Station::GetCatchmentRadius() const
{
	uint ret = CA_NONE;

	if (_settings_game.station.modified_catchment) {
		if (this->bus_stops          != nullptr)      ret = std::max<uint>(ret, CA_BUS);
		if (this->truck_stops        != nullptr)      ret = std::max<uint>(ret, CA_TRUCK);
		if (this->train_station.tile != INVALID_TILE) ret = std::max<uint>(ret, CA_TRAIN);
		if (this->ship_station.tile  != INVALID_TILE) ret = std::max<uint>(ret, CA_DOCK);
		if (this->airport.tile       != INVALID_TILE) ret = std::max<uint>(ret, this->airport.AirportCatchmentRadius());
	} else {
		if (this->bus_stops != nullptr || this->truck_stops != nullptr || !this->train_station.IsEmpty() || !this->ship_station.IsEmpty() || !this->airport.IsEmpty()) {
			ret = CA_UNMODIFIED;
		}
	}

	if (ret != CA_NONE) ret += _settings_game.station.catchment_increase;

	return ret;
}

/**
 * Determines catchment rectangle of this station
 * @return clamped catchment rectangle
 */
Rect Station::GetCatchmentRectUsingRadius(uint catchment_radius) const
{
	dbg_assert(!this->rect.IsEmpty());

	/* Compute acceptance rectangle */
	Rect ret = {
		std::max<int>(this->rect.left   - catchment_radius, 0),
		std::max<int>(this->rect.top    - catchment_radius, 0),
		std::min<int>(this->rect.right  + catchment_radius, Map::MaxX()),
		std::min<int>(this->rect.bottom + catchment_radius, Map::MaxY())
	};

	return ret;
}

bool Station::IsWithinRangeOfDockingTile(TileIndex tile, uint max_distance) const
{
	if (DistanceManhattan(this->xy, tile) > _settings_game.station.station_spread + max_distance) return false;
	for (TileIndex dock_tile : this->docking_tiles) {
		if (DistanceManhattan(dock_tile, tile) <= max_distance) return true;
	}
	return false;
}

/**
 * Add nearby industry to station's industries_near list if it accepts cargo.
 * For industries that are already on the list update distance if it's closer.
 * @param ind  Industry
 * @param tile Tile of the industry to measure distance to.
 */
void Station::AddIndustryToDeliver(Industry *ind, TileIndex tile)
{
	/* Using DistanceMax to get about the same order as with previously used SpiralTileSequence. */
	uint distance = DistanceMax(this->xy, tile);

	/* Don't check further if this industry is already in the list but update the distance if it's closer */
	auto pos = std::ranges::find(this->industries_near, ind, &IndustryListEntry::industry);
	if (pos != this->industries_near.end()) {
		if (pos->distance > distance) {
			this->industries_near.erase(pos);
			this->industries_near.insert(IndustryListEntry{distance, ind});
		}
		return;
	}

	/* Include only industries that can accept cargo */
	if (!ind->IsCargoAccepted()) return;

	this->industries_near.insert(IndustryListEntry{distance, ind});
}

/**
 * Remove nearby industry from station's industries_near list.
 * @param ind  Industry
 */
void Station::RemoveIndustryToDeliver(Industry *ind)
{
	auto pos = std::ranges::find(this->industries_near, ind, &IndustryListEntry::industry);
	if (pos != this->industries_near.end()) {
		this->industries_near.erase(pos);
	}
}


/**
 * Remove this station from the nearby stations lists of nearby towns and industries.
 */
void Station::RemoveFromAllNearbyLists()
{
	robin_hood::unordered_flat_set<TownID> towns;
	robin_hood::unordered_flat_set<IndustryID> industries;

	for (TileIndex tile : this->catchment_tiles) {
		TileType type = GetTileType(tile);
		if (type == TileType::House) {
			towns.insert(GetTownIndex(tile));
		} else if (type == TileType::Industry) {
			industries.insert(GetIndustryIndex(tile));
		}
	}

	for (const TownID &townid : towns) { Town::Get(townid)->stations_near.erase(this); }
	for (const IndustryID &industryid : industries) { Industry::Get(industryid)->stations_near.erase(this); }
}

/**
 * Test if the given town ID is covered by our catchment area.
 * This is used when removing a house tile to determine if it was the last house tile
 * within our catchment.
 * @param t TownID to test.
 * @return true if at least one house tile of TownID is covered.
 */
bool Station::CatchmentCoversTown(TownID t) const
{
	BitmapTileIterator it(this->catchment_tiles);
	for (TileIndex tile = it; tile != INVALID_TILE; tile = ++it) {
		if (IsTileType(tile, TileType::House) && GetTownIndex(tile) == t) return true;
	}
	return false;
}

/**
 * Recompute tiles covered in our catchment area.
 * This will additionally recompute nearby towns and industries.
 * @param no_clear_nearby_lists If Station::RemoveFromAllNearbyLists does not need to be called.
 */
void Station::RecomputeCatchment(bool no_clear_nearby_lists)
{
	this->industries_near.clear();
	if (!no_clear_nearby_lists) this->RemoveFromAllNearbyLists();

	if (!this->rect.IsEmpty() && (this->platform_bridge != INVALID_TILE || !this->buried_levels.empty() || !this->bridge_road_stop_tiles.empty())) {
		_layered_catchment_stations.insert(this->index);
	} else {
		_layered_catchment_stations.erase(this->index);
	}

	if (this->rect.IsEmpty()) {
		this->station_tiles = 0;
		this->catchment_tiles.Reset();
		return;
	}

	if (!_settings_game.station.serve_neutral_industries && this->industry != nullptr) {
		/* Station is associated with an industry, so we only need to deliver to that industry. */
		this->catchment_tiles.Initialize(this->industry->location);
		for (TileIndex tile : this->industry->location) {
			if (IsTileType(tile, TileType::Industry) && GetIndustryIndex(tile) == this->industry->index) {
				this->catchment_tiles.SetTile(tile);
			}
		}
		/* The industry's stations_near may have been computed before its neutral station was built so clear and re-add here. */
		for (Station *st : this->industry->stations_near) {
			st->RemoveIndustryToDeliver(this->industry);
		}
		this->industry->stations_near.clear();
		this->industry->stations_near.insert(this);
		this->industries_near.insert(IndustryListEntry{0, this->industry});

		/* Loop finding all station tiles */
		TileArea ta(TileXY(this->rect.left, this->rect.top), TileXY(this->rect.right, this->rect.bottom));
		this->station_tiles = 0;
		for (TileIndex tile : ta) {
			if (!IsTileType(tile, TileType::Station) || GetStationIndex(tile) != this->index) continue;
			this->station_tiles++;
		}
		return;
	}

	Rect catchment_rect = GetCatchmentRect();
	/* Bridge deck facilities are addressed by a separate tile list rather than
	 * by the station's own rect. A drag can leave the rect covering fewer tiles
	 * than that list, so widen the bitmap to cover every deck tile's catchment
	 * before any SetTiles() call below. */
	auto widen_for_deck = [&](const std::vector<TileIndex> &tiles, uint radius) {
		for (TileIndex tile : tiles) {
			catchment_rect.left   = std::min<int>(catchment_rect.left,   int(TileX(tile)) - int(radius));
			catchment_rect.top    = std::min<int>(catchment_rect.top,    int(TileY(tile)) - int(radius));
			catchment_rect.right  = std::max<int>(catchment_rect.right,  int(TileX(tile)) + int(radius));
			catchment_rect.bottom = std::max<int>(catchment_rect.bottom, int(TileY(tile)) + int(radius));
		}
	};
	widen_for_deck(this->bridge_platform_tiles, GetRailCatchmentRadius());
	if (!this->bridge_road_stop_tiles.empty()) widen_for_deck(this->bridge_road_stop_tiles, this->GetCatchmentRadius());
	catchment_rect.left   = std::max(catchment_rect.left, 0);
	catchment_rect.top    = std::max(catchment_rect.top, 0);
	catchment_rect.right  = std::min(catchment_rect.right, int(Map::MaxX()));
	catchment_rect.bottom = std::min(catchment_rect.bottom, int(Map::MaxY()));
	this->catchment_tiles.Initialize(catchment_rect);

	/* Loop finding all station tiles */
	TileArea ta(TileXY(this->rect.left, this->rect.top), TileXY(this->rect.right, this->rect.bottom));
	this->station_tiles = 0;
	for (TileIndex tile : ta) {
		if (!IsTileType(tile, TileType::Station) || GetStationIndex(tile) != this->index) continue;

		this->station_tiles++;

		uint r = GetTileCatchmentRadius(tile, this);
		if (r == CA_NONE) continue;

		/* This tile sub-loop doesn't need to test any tiles, they are simply added to the catchment set. */
		TileArea ta2 = TileArea(tile, 1, 1).Expand(r);
		this->catchment_tiles.SetTiles(ta2);
	}

	/* Each layered platform contributes the rail radius, just like a surface platform. */
	const uint rail_radius = GetRailCatchmentRadius();
	if (this->platform_bridge != INVALID_TILE) {
		this->station_tiles += this->bridge_platform_tiles.size();
		for (TileIndex tile : this->bridge_platform_tiles) this->catchment_tiles.SetTiles(TileArea(tile, 1, 1).Expand(rail_radius));
	}

	/* Stops on a road bridge deck contribute the normal road catchment radius. */
	if (!this->bridge_road_stop_tiles.empty()) {
		const uint road_radius = this->GetCatchmentRadius();
		this->station_tiles += this->bridge_road_stop_tiles.size();
		for (TileIndex tile : this->bridge_road_stop_tiles) this->catchment_tiles.SetTiles(TileArea(tile, 1, 1).Expand(road_radius));
	}

	for (auto level : this->buried_levels) {
		for (TileIndex tile : this->train_station) {
			auto rail = _buried_tracks.find({level, tile});
			if (rail == _buried_tracks.end() || rail->second.facility != this->index.base()) continue;
			++this->station_tiles;
			this->catchment_tiles.SetTiles(TileArea(tile, 1, 1).Expand(rail_radius));
		}
	}

	/* Use the actual stop lists: bus and truck bounding areas can overlap. */
	const uint road_radius = this->GetCatchmentRadius();
	for (const RoadStop *first : {this->bus_stops, this->truck_stops}) {
		for (const RoadStop *stop = first; stop != nullptr; stop = stop->next) {
			if (stop->level == INT16_MIN) continue;
			++this->station_tiles;
			this->catchment_tiles.SetTiles(TileArea(stop->xy, 1, 1).Expand(road_radius));
		}
	}

	/* Search catchment tiles for towns and industries */
	BitmapTileIterator it(this->catchment_tiles);
	for (TileIndex tile = it; tile != INVALID_TILE; tile = ++it) {
		if (IsTileType(tile, TileType::House)) {
			Town *t = Town::GetByTile(tile);
			t->stations_near.insert(this);
		}
		if (IsTileType(tile, TileType::Industry)) {
			Industry *i = Industry::GetByTile(tile);

			/* Ignore industry if it has a neutral station. It already can't be this station. */
			if (!_settings_game.station.serve_neutral_industries && i->neutral_station != nullptr) continue;

			i->stations_near.insert(this);

			/* Add if we can deliver to this industry as well */
			this->AddIndustryToDeliver(i, tile);
		}
	}
}

/**
 * Recomputes catchment of all stations.
 * This will additionally recompute nearby stations for all towns and industries.
 */
/* static */ void Station::RecomputeCatchmentForAll()
{
	for (Town *t : Town::Iterate()) { t->stations_near.clear(); }
	for (Industry *i : Industry::Iterate()) { i->stations_near.clear(); }
	for (Station *st : Station::Iterate()) { st->RecomputeCatchment(true); }
}

void ForAllStationsAroundTilesIntl(const TileArea &ta, ForAllStationsAroundTilesIntlFunc *func, uintptr_t data)
{
	/* Not using, or don't have a nearby stations list, so we need to scan. */
	btree::btree_set<StationID> seen_stations;

	/* Scan an area around the building covering the maximum possible station
	 * to find the possible nearby stations. */
	uint max_c = _settings_game.station.modified_catchment ? MAX_CATCHMENT : CA_UNMODIFIED;
	max_c += _settings_game.station.catchment_increase;
	TileArea ta_ext = TileArea(ta).Expand(max_c);
	for (TileIndex tile : ta_ext) {
		if (IsTileType(tile, TileType::Station)) seen_stations.insert(GetStationIndex(tile));
	}

	/* Layered rail platforms have no surface station tile. The bitmap's
	 * bounds narrow the candidates; the callback still tests individual bits. */
	for (StationID id : _layered_catchment_stations) {
		const Station *st = Station::Get(id);
		if (st->catchment_tiles.Intersects(ta)) seen_stations.insert(id);
	}

	for (StationID stationid : seen_stations) {
		Station *st = Station::GetIfValid(stationid);
		if (st == nullptr) continue; /* Waypoint */

		/* Check if station is attached to an industry */
		if (!_settings_game.station.serve_neutral_industries && st->industry != nullptr) continue;

		func(st, ta, data);
	}
}

/************************************************************************/
/*                     StationRect implementation                       */
/************************************************************************/

StationRect::StationRect()
{
	this->MakeEmpty();
}

void StationRect::MakeEmpty()
{
	this->left = this->top = this->right = this->bottom = 0;
}

/**
 * Determines whether a given point (x, y) is within a certain distance of
 * the station rectangle.
 * @note x and y are in Tile coordinates
 * @param x X coordinate
 * @param y Y coordinate
 * @param distance The maximum distance a point may have (L1 norm)
 * @return true if the point is within distance tiles of the station rectangle
 */
bool StationRect::PtInExtendedRect(int x, int y, int distance) const
{
	return this->left - distance <= x && x <= this->right + distance &&
			this->top - distance <= y && y <= this->bottom + distance;
}

bool StationRect::IsEmpty() const
{
	return this->left == 0 || this->left > this->right || this->top > this->bottom;
}

CommandCost StationRect::BeforeAddTile(TileIndex tile, StationRectMode mode)
{
	int x = TileX(tile);
	int y = TileY(tile);
	if (this->IsEmpty()) {
		/* we are adding the first station tile */
		if (mode != ADD_TEST) {
			this->left = this->right = x;
			this->top = this->bottom = y;
		}
	} else if (!this->PtInExtendedRect(x, y)) {
		/* current rect is not empty and new point is outside this rect
		 * make new spread-out rectangle */
		Rect new_rect = {std::min(x, this->left), std::min(y, this->top), std::max(x, this->right), std::max(y, this->bottom)};

		/* check new rect dimensions against preset max */
		int w = new_rect.Width();
		int h = new_rect.Height();
		if (mode != ADD_FORCE && (w > _settings_game.station.station_spread || h > _settings_game.station.station_spread)) {
			dbg_assert(mode != ADD_TRY);
			return CommandCost(STR_ERROR_STATION_TOO_SPREAD_OUT);
		}

		/* spread-out ok, return true */
		if (mode != ADD_TEST) {
			/* we should update the station rect */
			*this = new_rect;
		}
	} else {
		; // new point is inside the rect, we don't need to do anything
	}
	return CommandCost();
}

CommandCost StationRect::BeforeAddRect(TileIndex tile, int w, int h, StationRectMode mode)
{
	if (mode == ADD_FORCE || (w <= _settings_game.station.station_spread && h <= _settings_game.station.station_spread)) {
		/* Important when the old rect is completely inside the new rect, resp. the old one was empty. */
		CommandCost ret = this->BeforeAddTile(tile, mode);
		if (ret.Succeeded()) ret = this->BeforeAddTile(TileAddXY(tile, w - 1, h - 1), mode);
		return ret;
	}
	return CommandCost();
}

/**
 * Check whether station tiles of the given station id exist in the given rectangle
 * @param st_id    Station ID to look for in the rectangle
 * @param left_a   Minimal tile X edge of the rectangle
 * @param top_a    Minimal tile Y edge of the rectangle
 * @param right_a  Maximal tile X edge of the rectangle (inclusive)
 * @param bottom_a Maximal tile Y edge of the rectangle (inclusive)
 * @return \c true if a station tile with the given \a st_id exists in the rectangle, \c false otherwise
 */
/* static */ bool StationRect::ScanForStationTiles(StationID st_id, int left_a, int top_a, int right_a, int bottom_a)
{
	TileArea ta(TileXY(left_a, top_a), TileXY(right_a, bottom_a));
	const auto *st = BaseStation::Get(st_id);
	if (Station::IsExpected(st)) {
		const auto *station = Station::From(st);
		/* The linked lists already exclude the removed stop even before its
		 * buried map record is cleared. */
		for (const RoadStop *first : {station->bus_stops, station->truck_stops}) {
			for (const RoadStop *stop = first; stop != nullptr; stop = stop->next) {
				if (stop->level != INT16_MIN && ta.Contains(stop->xy)) return true;
			}
		}
	}
	for (TileIndex tile : ta) {
		for (auto level : st->buried_levels) {
			auto it = _buried_tracks.find({level, tile});
			if (it != _buried_tracks.end() && it->second.facility == st_id.base()) return true;
		}
		if (const Station *deck = GetBridgePlatform(tile); deck != nullptr && deck->index == st_id) return true;
		if (const BridgeRoadStopEntry stop = GetBridgeRoadStop(tile); stop.st != nullptr && stop.st->index == st_id) return true;
		if (IsTileType(tile, TileType::Station) && GetStationIndex(tile) == st_id) return true;
	}

	return false;
}

bool StationRect::AfterRemoveTile(BaseStation *st, TileIndex tile)
{
	int x = TileX(tile);
	int y = TileY(tile);

	/* look if removed tile was on the bounding rect edge
	 * and try to reduce the rect by this edge
	 * do it until we have empty rect or nothing to do */
	for (;;) {
		/* check if removed tile is on rect edge */
		bool left_edge = (x == this->left);
		bool right_edge = (x == this->right);
		bool top_edge = (y == this->top);
		bool bottom_edge = (y == this->bottom);

		/* can we reduce the rect in either direction? */
		bool reduce_x = ((left_edge || right_edge) && !ScanForStationTiles(st->index, x, this->top, x, this->bottom));
		bool reduce_y = ((top_edge || bottom_edge) && !ScanForStationTiles(st->index, this->left, y, this->right, y));
		if (!(reduce_x || reduce_y)) break; // nothing to do (can't reduce)

		if (reduce_x) {
			/* reduce horizontally */
			if (left_edge) {
				/* move left edge right */
				this->left = x = x + 1;
			} else {
				/* move right edge left */
				this->right = x = x - 1;
			}
		}
		if (reduce_y) {
			/* reduce vertically */
			if (top_edge) {
				/* move top edge down */
				this->top = y = y + 1;
			} else {
				/* move bottom edge up */
				this->bottom = y = y - 1;
			}
		}

		if (left > right || top > bottom) {
			/* can't continue, if the remaining rectangle is empty */
			this->MakeEmpty();
			return true; // empty remaining rect
		}
	}
	return false; // non-empty remaining rect
}

bool StationRect::AfterRemoveRect(BaseStation *st, TileArea ta)
{
	dbg_assert(this->PtInExtendedRect(TileX(ta.tile), TileY(ta.tile)));
	dbg_assert(this->PtInExtendedRect(TileX(ta.tile) + ta.w - 1, TileY(ta.tile) + ta.h - 1));

	bool empty = this->AfterRemoveTile(st, ta.tile);
	if (ta.w != 1 || ta.h != 1) empty = empty || this->AfterRemoveTile(st, TileAddXY(ta.tile, ta.w - 1, ta.h - 1));
	return empty;
}

StationRect& StationRect::operator = (const Rect &src)
{
	this->left = src.left;
	this->top = src.top;
	this->right = src.right;
	this->bottom = src.bottom;
	return *this;
}

/**
 * Calculates the maintenance cost of a number of station tiles.
 * @param num Number of station tiles.
 * @return Total cost.
 */
Money StationMaintenanceCost(uint32_t num)
{
	/* 7 bits scaling. 23 is roughly equivalent to the polynomial maint cost at 500 pieces. */
	return (_price[Price::InfrastructureStation] * num * GetMaintenanceCostScale(num, 23)) >> 7;
}

/**
 * Calculates the maintenance cost of all airports of a company.
 * @param owner Company.
 * @return Total cost.
 */
Money AirportMaintenanceCost(Owner owner)
{
	Money total_cost = 0;

	for (const Station *st : Station::Iterate()) {
		if (st->owner == owner && st->facilities.Test(StationFacility::Airport)) {
			total_cost += _price[Price::InfrastructureAirport] * st->airport.AirportCatchmentRadius();
		}
	}
	/* 3 bits fraction for the maintenance cost factor. */
	return total_cost >> 3;
}

bool StationCompare::operator() (const Station *lhs, const Station *rhs) const
{
	return lhs->index < rhs->index;
}

void ClearExtraStationNames()
{
	_extra_station_names.clear();
	_extra_station_names.shrink_to_fit();

	_extra_station_names_probability = 0;
}

uint Airport::AirportCatchmentRadius() const
{
	/* The surface type is derived from the tiles and may not be known yet
	 * (e.g. right after loading or when the airport has no tiles left). */
	if (this->air_type == INVALID_AIRTYPE) return 0;
	const AirTypeInfo *ati = GetAirTypeInfo(this->air_type);
	assert(ati->catchment_radius <= MAX_CATCHMENT);
	return ati->catchment_radius;
}
