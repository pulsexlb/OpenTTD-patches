/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file underground_vehicles.cpp Vehicles below the ground: what happens on the surface leaves them alone, and their depots work as those on the surface do. And: a purchase that is only tried out leaves no trace. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../map_func.h"
#include "../autoreplace_cmd.h"
#include "../buried_rail_depot.h"
#include "../cargotype.h"
#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../core/pool_func.hpp"
#include "../depot_base.h"
#include "../disaster_vehicle.h"
#include "../engine_base.h"
#include "../group.h"
#include "../infrastructure_func.h"
#include "../landscape_cmd.h"
#include "../network/network.h"
#include "../newgrf_object.h"
#include "../newgrf_storage.h"
#include "../order_backup.h"
#include "../order_cmd.h"
#include "../rail_cmd.h"
#include "../rail_map.h"
#include "../road_cmd.h"
#include "../road_map.h"
#include "../roadveh.h"
#include "../settings_type.h"
#include "../station_base.h"
#include "../station_cmd.h"
#include "../station_func.h"
#include "../station_kdtree.h"
#include "../town.h"
#include "../town_kdtree.h"
#include "../train.h"
#include "../train_cmd.h"
#include "../tunnelbridge_cmd.h"
#include "../underground_rail.h"
#include "../underground_road.h"
#include "../underground_road_cmd.h"
#include "../vehicle_cmd.h"
#include "../vehicle_func.h"
#include "../water.h"
#include "../water_map.h"
#include "../table/strings.h"
#include "mock_environment.h"

#include "../safeguards.h"

extern void ConsoleRemoveVehicle(VehicleID id);

class VehiclesBelowFixture {
protected:
	[[maybe_unused]] MockEnvironment &mock = MockEnvironment::Instance();
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<bool> elrails{_settings_game.vehicle.disable_elrails, false};
	AutoRestoreBackup<CompanyID> current{_current_company, OWNER_NONE};
	AutoRestoreBackup<CompanyID> local{_local_company, OWNER_NONE};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{64}};
	AutoRestoreBackup<UnitID> train_limit{_settings_game.vehicle.max_trains, UnitID{500}};
	AutoRestoreBackup<UnitID> road_limit{_settings_game.vehicle.max_roadveh, UnitID{500}};
	static constexpr int16_t LEVEL = -1;
	Company *company;
	Engine *locomotive, *wagon, *bus;

	VehiclesBelowFixture()
	{
		REQUIRE(_vehicle_pool.items == 0);
		REQUIRE(_engine_pool.items == 0);
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(_buried_tracks.empty());
		REQUIRE(_buried_roads.empty());
		ResetVehicleHash();
		AllocateMap(64, 64);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		ResetRoadTypes();
		if (ObjectSpec::Count() == 0) ResetObjects();
		SetupCargoForClimate(LandscapeType::Temperate);
		company = Company::Create();
		company->money = 100000000;
		company->clear_limit = company->terraform_limit = UINT32_MAX;
		company->avail_railtypes = {RAILTYPE_RAIL, RAILTYPE_ELECTRIC, RAILTYPE_MONO};
		company->avail_roadtypes = {ROADTYPE_ROAD, ROADTYPE_TRAM};
		_current_company = _local_company = company->index;
		Town::Create(TileXY(50, 50));
		RebuildStationKdtree();
		RebuildTownKdtree();
		for (Engine **e : {&locomotive, &wagon}) *e = Engine::Create(VehicleType::Train, 0);
		bus = Engine::Create(VehicleType::Road, 0);
		for (Engine *e : {locomotive, wagon, bus}) {
			e->flags = EngineFlag::Available;
			e->company_avail.Set(company->index);
			e->info.climates = LandscapeTypes{LandscapeType::Temperate};
			e->reliability = 10000;
		}
		wagon->VehInfo<RailVehicleInfo>().railveh_type = RailVehicleType::Wagon;
		for (Engine *e : {locomotive, wagon}) e->VehInfo<RailVehicleInfo>().railtypes = e->VehInfo<RailVehicleInfo>().intended_railtypes = RAILTYPE_RAIL;
		locomotive->VehInfo<RailVehicleInfo>().power = 1000;
		wagon->VehInfo<RailVehicleInfo>().power = 0;
		bus->VehInfo<RoadVehicleInfo>().roadtype = ROADTYPE_ROAD;
	}

	~VehiclesBelowFixture()
	{
		_order_backup_pool.CleanPool();
		_vehicle_pool.CleanPool();
		_orderlist_pool.CleanPool();
		ResetVehicleHash();
		_engine_pool.CleanPool();
		_group_pool.CleanPool();
		_buried_tracks.clear();
		_buried_roads.clear();
		_depot_pool.CleanPool();
		_station_pool.CleanPool();
		_town_pool.CleanPool();
		_company_pool.CleanPool();
		RebuildStationKdtree();
		RebuildTownKdtree();
		ResetRoadTypes();
		DeallocateMap();
	}

	/** Put a vehicle somewhere and let the map know it. */
	static void Place(Vehicle *v, TileIndex tile, int level)
	{
		v->tile = tile;
		v->x_pos = TileX(tile) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(tile) * TILE_SIZE + TILE_SIZE / 2;
		v->z_pos = level * static_cast<int>(TILE_HEIGHT);
		v->UpdatePosition();
	}

	/** A train in one piece, written as a text: E an engine, w a wagon. */
	std::vector<Train *> MakeTrain(std::string_view text, TileIndex tile, int level, bool sheltered)
	{
		std::vector<Train *> parts;
		for (char c : text) {
			Train *v = Train::Create();
			v->owner = company->index;
			v->engine_type = (c == 'E' ? locomotive : wagon)->index;
			if (c == 'E') v->SetEngine(); else v->SetWagon();
			v->direction = Direction::SW;
			v->gcache.cached_veh_length = VEHICLE_LENGTH;
			v->railtypes = (c == 'E' ? locomotive : wagon)->VehInfo<RailVehicleInfo>().railtypes;
			v->track = sheltered ? TRACK_BIT_DEPOT : TRACK_BIT_X;
			if (sheltered) {
				v->vehstatus = {VehState::Stopped, VehState::Hidden};
				if (level < 0) v->flags.Set(VehicleRailFlag::ShelteredInBuriedDepot);
			}
			Place(v, tile, level);
			if (!parts.empty()) parts.back()->SetNext(v);
			parts.push_back(v);
		}
		BindTrainPrimary(parts.front(), nullptr);
		return parts;
	}

	RoadVehicle *MakeBus(TileIndex tile, int16_t below, bool sheltered)
	{
		RoadVehicle *v = RoadVehicle::Create();
		v->owner = company->index;
		v->engine_type = bus->index;
		v->SetFrontEngine();
		v->roadtype = ROADTYPE_ROAD;
		v->compatible_roadtypes.Set(ROADTYPE_ROAD);
		v->gcache.cached_veh_length = v->gcache.cached_total_length = VEHICLE_LENGTH;
		v->buried_level = below;
		v->state = sheltered ? RVSB_IN_DEPOT : to_underlying(TRACKDIR_X_SW);
		if (sheltered) v->vehstatus = {VehState::Stopped, VehState::Hidden};
		Place(v, tile, below == INT16_MIN ? 0 : below);
		return v;
	}

	const Depot *TrainDepotBelow(TileIndex tile)
	{
		REQUIRE(CmdBuildBuriedRailDepot(DoCommandFlag::Execute, tile, LEVEL, RAILTYPE_RAIL, DiagDirection::SW).Succeeded());
		return FindBuriedRailDepot(tile, LEVEL);
	}

	const Depot *RoadDepotBelow(TileIndex tile)
	{
		REQUIRE(Command<Commands::BuildBuriedRoadDepot>::Do(DoCommandFlag::Execute, tile, LEVEL, ROADTYPE_ROAD, DiagDirection::SW).Succeeded());
		return FindBuriedRoadDepot(tile, LEVEL);
	}

	static void GiveOrders(Vehicle *v, std::vector<Order> orders)
	{
		v->orders = OrderList::Create(std::move(orders), v);
		v->primary_order = v->orders->index;
	}

	static Order ToDepot(const Depot *depot)
	{
		Order order;
		order.MakeGoToDepot(depot->index, {OrderDepotTypeFlag::PartOfOrders});
		return order;
	}
};

TEST_CASE_METHOD(VehiclesBelowFixture, "A train that is put together in the window for templates does not drive, whoever leads it", "[vehicles-below]")
{
	struct Case { std::string_view row; size_t leader; };
	const Case c = GENERATE(Case{"Ew", 0}, Case{"wE", 1}, Case{"wE", 0}, Case{"ww", 0}, Case{"ww", 1});
	CAPTURE(c.row, c.leader);
	const std::vector<Train *> v = MakeTrain(c.row, TileIndex{}, 0, true);
	for (Train *u : v) {
		u->SetVirtual();
		u->track = TRACK_BIT_DEPOT;
		u->vehstatus = u->IsEngine() ? VehStates{VehState::Hidden, VehState::Stopped} : VehStates{VehState::Hidden};
	}
	/* A wagon leads when the train was copied from one that has kept the number and the orders of an engine that was sold. */
	if (!v[c.leader]->IsEngine()) v[c.leader]->SetFrontWagon();
	BindTrainPrimary(v[0], v[c.leader]);
	Train *leader = v[0]->Primary();
	REQUIRE(leader == v[c.leader]);
	REQUIRE(leader->IsPrimaryVehicle());
	CHECK(leader->vehstatus.Test(VehState::Stopped));
	leader->vehstatus.Reset(VehState::Stopped);
	for (uint i = 0; i < 20; i++) for (Train *u : v) REQUIRE(u->Tick());
	for (const Train *u : v) CHECK(u->tile == TileIndex{});
}

TEST_CASE_METHOD(VehiclesBelowFixture, "A vehicle that is bought only to learn its price leaves the tickets of everybody alone", "[vehicles-below]")
{
	const bool below = GENERATE(true, false);
	CAPTURE(below);
	const TileIndex tile = TileXY(20, 20);
	const Depot *depot;
	if (below) {
		depot = RoadDepotBelow(tile);
	} else {
		depot = Depot::Create(tile);
		MakeRoadDepot(tile, company->index, depot->index, DiagDirection::SW, ROADTYPE_ROAD);
	}
	/* It carries passengers and can be made to carry mail. */
	const CargoType passengers = GetCargoTypeByLabel(CT_PASSENGERS), mail = GetCargoTypeByLabel(CT_MAIL);
	REQUIRE(IsValidCargoType(passengers));
	REQUIRE(IsValidCargoType(mail));
	bus->info.cargo_type = passengers;
	bus->info.refit_mask.Set(passengers);
	bus->info.refit_mask.Set(mail);
	bus->VehInfo<RoadVehicleInfo>().capacity = 30;

	Station *from = Station::Create(TileXY(30, 30)), *to = Station::Create(TileXY(40, 40));
	const auto note = [&]() { from->passenger_misses[{to->index, 0}] = PassengerSaleMiss{}; };
	const auto build = [&](DoCommandFlags flags) {
		return below ? Command<Commands::BuildBuriedRoadVehicle>::Do(flags, tile, LEVEL, depot->index, bus->index, true, mail, ClientID::Invalid) :
				Command<Commands::BuildVehicle>::Do(flags, tile, bus->index, true, mail, ClientID::Invalid);
	};
	note();
	const uint vehicles = Vehicle::GetNumItems();
	const CommandCost price = build(DoCommandFlag::QueryCost);
	REQUIRE(price.Succeeded());
	CHECK(Vehicle::GetNumItems() == vehicles);
	CHECK(from->passenger_misses.size() == 1);

	/* The trial that every order begins with. */
	BasePersistentStorageArray::SwitchMode(PSM_ENTER_TESTMODE);
	REQUIRE(build({}).Succeeded());
	BasePersistentStorageArray::SwitchMode(PSM_LEAVE_TESTMODE);
	CHECK(from->passenger_misses.size() == 1);

	/* A vehicle that is sold in earnest may have been meant by one of them. */
	RoadVehicle *v = MakeBus(tile, below ? LEVEL : INT16_MIN, true);
	BasePersistentStorageArray::SwitchMode(PSM_ENTER_COMMAND);
	delete v;
	BasePersistentStorageArray::SwitchMode(PSM_LEAVE_COMMAND);
	CHECK(from->passenger_misses.empty());
}

