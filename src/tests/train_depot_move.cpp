/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file train_depot_move.cpp A drag in a depot moves the clicked vehicle, all of it and nothing of its neighbours. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../train.h"
#include "../train_cmd.h"
#include "../vehicle_cmd.h"
#include "../vehicle_func.h"
#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../engine_base.h"
#include "../group.h"
#include "../order_backup.h"
#include "../core/random_func.hpp"
#include "../rail_map.h"
#include "../core/backup_type.hpp"
#include "../core/pool_func.hpp"
#include "mock_environment.h"

#include <set>

#include "../safeguards.h"

/**
 * A depot with rows of vehicles, each written as a text: E an engine, w a wagon, W a wagon with two parts behind it, M the same after the train was turned round, A and V an engine
 * with two parts, D..d the halves of a dual-headed engine in either order, n a part that names no base, as an earlier program could leave it in a saved game.
 */
class DepotRowFixture {
protected:
	[[maybe_unused]] MockEnvironment &mock = MockEnvironment::Instance();
	AutoRestoreBackup<CompanyID> company_backup{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{64}};
	AutoRestoreBackup<UnitID> number_limit{_settings_game.vehicle.max_trains, UnitID{500}};
	Engine *locomotive, *wagon, *dual;
	TileIndex depot;

	DepotRowFixture()
	{
		REQUIRE(_vehicle_pool.items == 0);
		REQUIRE(_engine_pool.items == 0);
		REQUIRE(Company::GetNumItems() == 0);
		ResetVehicleHash();
		AllocateMap(64, 64);
		_current_company = Company::Create()->index;
		depot = TileXY(10, 10);
		MakeRailDepot(depot, _current_company, DepotID{0}, DiagDirection::SW, RAILTYPE_RAIL);
		for (Engine **e : {&locomotive, &wagon, &dual}) *e = Engine::Create(VehicleType::Train, 0);
		wagon->VehInfo<RailVehicleInfo>().railveh_type = RailVehicleType::Wagon;
		dual->VehInfo<RailVehicleInfo>().railveh_type = RailVehicleType::Multihead;
	}

	~DepotRowFixture()
	{
		_order_backup_pool.CleanPool();
		_vehicle_pool.CleanPool();
		_orderlist_pool.CleanPool();
		ResetVehicleHash();
		_engine_pool.CleanPool();
		_group_pool.CleanPool();
		_company_pool.CleanPool();
		DeallocateMap();
	}

	Train *MakePart(const Engine *type)
	{
		REQUIRE(Train::CanAllocateItem());
		Train *v = Train::Create();
		v->owner = _current_company;
		v->tile = depot;
		v->track = TRACK_BIT_DEPOT;
		v->direction = Direction::SW;
		v->vehstatus = {VehState::Stopped, VehState::Hidden};
		v->engine_type = type->index;
		v->gcache.cached_veh_length = VEHICLE_LENGTH;
		if (type == wagon) v->SetWagon(); else v->SetEngine();
		v->x_pos = TileX(depot) * TILE_SIZE + TILE_SIZE / 2;
		v->y_pos = TileY(depot) * TILE_SIZE + TILE_SIZE / 2;
		v->UpdatePosition();
		return v;
	}

	/** Put a row together. */
	std::vector<Train *> MakeRow(std::string_view text)
	{
		std::vector<Train *> row;
		Train *missing_half = nullptr;
		for (char c : text) {
			if (c == 'E' || c == 'w') row.push_back(MakePart(c == 'E' ? locomotive : wagon));
			if (c == 'n') {
				row.push_back(MakePart(wagon));
				row.back()->SetArticulatedPart();
				row.back()->ClearWagon();
			}
			if (c == 'W' || c == 'M' || c == 'A' || c == 'V') {
				const bool turned = c == 'M' || c == 'V';
				Train *base = MakePart(c == 'W' || c == 'M' ? wagon : locomotive), *middle = MakePart(wagon), *end = MakePart(wagon);
				for (Train *part : {middle, end}) { part->SetArticulatedPart(); part->ClearWagon(); }
				for (Train *part : {base, middle, end}) part->SetUnitMain(base);
				if (!turned) row.insert(row.end(), {base, middle, end}); else row.insert(row.end(), {end, middle, base});
			}
			if (c == 'D' || c == 'd') {
				if (missing_half == nullptr) {
					Train *front = MakePart(dual), *rear = MakePart(dual);
					for (Train *half : {front, rear}) { half->SetMultiheaded(); half->SetUnitMain(front); }
					rear->ClearEngine();
					rear->other_multiheaded_part = front;
					front->other_multiheaded_part = rear;
					row.push_back(c == 'D' ? front : rear);
					missing_half = row.back()->other_multiheaded_part;
				} else {
					REQUIRE(missing_half->IsEngine() == (c == 'D'));
					row.push_back(missing_half);
					missing_half = nullptr;
				}
			}
		}
		REQUIRE(missing_half == nullptr);
		for (size_t i = 1; i < row.size(); i++) row[i - 1]->SetNext(row[i]);
		BindTrainPrimary(row.front(), nullptr);
		return row;
	}

	/** The row in which a vehicle stands, with everything in it that has to agree. */
	static std::vector<const Train *> RowOf(const Train *v)
	{
		std::vector<const Train *> row;
		const Train *front = v;
		while (front->Previous() != nullptr) front = front->Previous();
		for (const Train *u = front; u != nullptr; u = u->Next()) {
			if (u->Next() != nullptr) CHECK(u->Next()->Previous() == u);
			CHECK(u->First() == front);
			CHECK(u->Primary() == front->Primary());
			CHECK(u->Primary()->First() == front);
			if (u->HasUnitMain()) CHECK(u->GetUnitMain()->First() == front);
			row.push_back(u);
		}
		for (const Train *u : row) CHECK(u->Last() == row.back());
		return row;
	}

	using Row = std::vector<const Train *>;

	/** What is wrong with the trains in the depot. An empty text if they are all in one piece. */
	static std::string WhatIsTorn()
	{
		for (const Train *v : Train::Iterate()) {
			const Train *front = v, *back = v;
			while (front->Previous() != nullptr) front = front->Previous();
			while (back->Next() != nullptr) back = back->Next();
			if (v->Next() != nullptr && v->Next()->Previous() != v) return fmt::format("{}: the next one does not know it", v->index);
			if (v->First() != front || v->Last() != back) return fmt::format("{}: names another first or last one", v->index);
			if (v->Primary()->First() != front || v->Primary() != front->Primary()) return fmt::format("{}: names a train in which it does not stand", v->index);
			if (v->IsMultiheaded() && v->other_multiheaded_part->First() != front) return fmt::format("{}: its other half stands in another train", v->index);
			if (v->IsMultiheaded() || !v->HasUnitMain()) continue;
			/* All parts of one vehicle stand side by side, its base at one of the ends. */
			const Train *first = v->GetUnitChainFront(), *last = v->GetUnitChainLast();
			if (v->GetUnitMain() != first && v->GetUnitMain() != last) return fmt::format("{}: its base stands elsewhere", v->index);
			if (v->GetUnitMain()->IsArticulatedPart()) return fmt::format("{}: its base is a part", v->index);
			for (const Train *u : Train::Iterate()) {
				if (u->GetUnitMain() == v->GetUnitMain() && (u->GetUnitChainFront() != first || u->GetUnitChainLast() != last)) return fmt::format("{}: {} is a part of the same vehicle and does not stand beside it", v->index, u->index);
			}
		}
		return {};
	}

	/** The row in which a vehicle stands, by the letters of MakeRow(). Every vehicle in it counts, also one that was never in a row that was written down. */
	static std::string TextOf(const Train *v)
	{
		std::string text;
		for (const Train *u = v->First(); u != nullptr; u = u->Next()) {
			if (u->IsArticulatedPart()) { if (!u->HasUnitMain()) text += 'n'; continue; }
			const bool parts = u->GetUnitChainFront() != u->GetUnitChainLast(), turned = parts && u->GetUnitChainLast() == u;
			text += u->IsMultiheaded() ? (u->IsEngine() ? 'D' : 'd') : u->IsEngine() ? (!parts ? 'E' : turned ? 'V' : 'A') : (!parts ? 'w' : turned ? 'M' : 'W');
		}
		return text;
	}
};

TEST_CASE_METHOD(DepotRowFixture, "Depot - a wagon behind an articulated one moves alone")
{
	const bool turned = GENERATE(false, true);
	std::vector<Train *> v = MakeRow(turned ? "EMw" : "EWw");
	std::vector<Train *> other = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();
	Train *last = v[4];

	SECTION("to another train") {
		REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, last->index, other[0]->index, MoveRailVehicleFlags::None).Succeeded());
		CHECK(RowOf(v[0]) == Row{v[0], v[1], v[2], v[3]});
		CHECK(RowOf(other[0]) == Row{other[0], last});
	}
	SECTION("in front of the articulated one") {
		REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, last->index, v[0]->index, MoveRailVehicleFlags::None).Succeeded());
		CHECK(RowOf(v[0]) == Row{v[0], last, v[1], v[2], v[3]});
	}
	SECTION("sold") {
		REQUIRE(CmdSellVehicle(DoCommandFlag::Execute, depot, last->index, SellVehicleFlags::None, ClientID::Invalid).Succeeded());
		CHECK(RowOf(v[0]) == Row{v[0], v[1], v[2], v[3]});
	}
	SECTION("the articulated one goes, and the wagon stays") {
		REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, v[2]->index, other[0]->index, MoveRailVehicleFlags::None).Succeeded());
		CHECK(RowOf(v[0]) == Row{v[0], last});
		CHECK(RowOf(other[0]) == Row{other[0], v[1], v[2], v[3]});
	}
	/* Whatever was tried, the parts still belong together. */
	const Train *base = turned ? v[3] : v[1];
	for (size_t i = 1; i <= 3; i++) CHECK(v[i]->GetUnitMain() == base);
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - a wagon in front of an articulated one moves alone")
{
	const bool turned = GENERATE(false, true);
	std::vector<Train *> v = MakeRow(turned ? "EwM" : "EwW");
	std::vector<Train *> other = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();

	SECTION("to another train") {
		REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, v[1]->index, other[0]->index, MoveRailVehicleFlags::None).Succeeded());
		CHECK(RowOf(v[0]) == Row{v[0], v[2], v[3], v[4]});
		CHECK(RowOf(other[0]) == Row{other[0], v[1]});
	}
	SECTION("a wagon dropped behind it does not go into the articulated one") {
		std::vector<Train *> single = MakeRow("w");
		REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, single[0]->index, v[1]->index, MoveRailVehicleFlags::None).Succeeded());
		CHECK(RowOf(v[0]) == Row{v[0], v[1], single[0], v[2], v[3], v[4]});
	}
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - a loose row whose first wagon goes keeps the articulated one behind it")
{
	const bool turned = GENERATE(false, true);
	std::vector<Train *> v = MakeRow(turned ? "wMw" : "wWw");
	std::vector<Train *> other = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, v[0]->index, other[0]->index, MoveRailVehicleFlags::None).Succeeded());
	CHECK(RowOf(other[0]) == Row{other[0], v[0]});
	CHECK(RowOf(v[1]) == Row{v[1], v[2], v[3], v[4]});
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - half of a dual-headed engine behind an articulated wagon is not a part of it")
{
	const bool turned = GENERATE(false, true);
	std::vector<Train *> v = MakeRow(turned ? "MDd" : "WDd");
	std::vector<Train *> other = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();
	CHECK(v[3]->GetUnitChainFront() == v[3]);
	CHECK(v[4]->GetUnitChainFront() == v[4]);
	REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, v[3]->index, other[0]->index, MoveRailVehicleFlags::None).Succeeded());
	CHECK(RowOf(v[0]) == Row{v[0], v[1], v[2]});
	CHECK(RowOf(other[0]) == Row{other[0], v[3], v[4]});
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - the step from vehicle to vehicle ends where the neighbour begins")
{
	std::vector<Train *> v = MakeRow("wMwWw");
	CHECK_FALSE(v[0]->HasArticulatedPart());
	CHECK(v[0]->GetLastEnginePart() == v[0]);
	CHECK(v[0]->GetEnginePartsCount() == 1);
	/* The vehicles, by the first of each. */
	std::vector<const Train *> steps;
	for (const Train *u = v[0]; u != nullptr; u = u->GetNextVehicle()) steps.push_back(u);
	CHECK(steps == std::vector<const Train *>{v[0], v[1], v[4], v[5], v[8]});
	for (size_t i : {1, 2, 3, 5, 6, 7}) CHECK(v[i]->GetEnginePartsCount() == 3);
	/* A train is cut between two vehicles only. */
	for (uint count = 1; count < 5; count++) CHECK(GetDecoupleVehicleForCount(v[0], count) == steps[count]);
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - parts that belong to nothing leave the vehicle in front of them whole")
{
	/* The row as an earlier program could leave it, the part that is taken, and what becomes of the row. A sale does not pull the loose wagons in between the halves of an engine. */
	struct Case { std::string_view row; size_t part; std::string_view stays, goes, after_sale = stays; };
	const Case c = GENERATE(
			Case{"EMnnw", 4, "EMw", "Enn"}, Case{"EMnnw", 5, "EMw", "Enn"}, Case{"EMnnw", 3, "Ew", "EMnn"},
			Case{"EWnnw", 4, "EWw", "Enn"}, Case{"EWnnw", 1, "Ew", "EWnn"}, Case{"MnE", 3, "ME", "En"},
			Case{"EDdnnw", 3, "EDwd", "Enn", "EDdw"}, Case{"EdDnnw", 3, "EdDw", "Enn"}, Case{"EDdnnw", 2, "Ennw", "EDd"},
			Case{"Ewnnw", 2, "Ew", "Ewnn"}, Case{"Ewnnw", 4, "Ewnn", "Ew"});
	CAPTURE(c.row, c.part);
	std::vector<Train *> v = MakeRow(c.row);
	std::vector<Train *> other = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();
	const Train *stays = v[c.part == 0 ? 1 : 0];

	SECTION("moved") {
		REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, v[c.part]->index, other[0]->index, MoveRailVehicleFlags::None).Succeeded());
		CHECK(TextOf(other[0]) == c.goes);
		CHECK(TextOf(stays) == c.stays);
	}
	SECTION("sold") {
		if (v[c.part]->IsRearDualheaded()) return; // Only its front half can be sold.
		const size_t before = Train::GetNumItems();
		REQUIRE(CmdSellVehicle(DoCommandFlag::Execute, depot, v[c.part]->index, SellVehicleFlags::None, ClientID::Invalid).Succeeded());
		CHECK(Train::GetNumItems() < before);
		CHECK(TextOf(stays) == c.after_sale);
	}
	CHECK(WhatIsTorn() == "");
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - a drag with everything behind leaves a dual-headed engine whole and nobody alone")
{
	/* Where the row is cut, and what becomes of both ends. The half that is on the wrong side goes back to its front half, and the others go as they were dragged. */
	struct Case { std::string_view row; size_t from; std::string_view stays, goes; };
	const Case c = GENERATE(
			Case{"DwwdDwwd", 3, "Dwwd", "Dwwd"}, Case{"Ddww", 1, "Dd", "ww"}, Case{"dwwwD", 2, "w", "wwDd"}, Case{"dwwwD", 4, "www", "Dd"},
			Case{"DwwdE", 1, "Dd", "wwE"}, Case{"DwwdE", 3, "Dwwd", "E"}, Case{"EDwd", 1, "E", "Dwd"}, Case{"EDwdW", 3, "EDwd", "W"}, Case{"EdwDM", 2, "E", "wDMd"});
	CAPTURE(c.row, c.from);
	const bool new_row = GENERATE(true, false);
	std::vector<Train *> v = MakeRow(c.row);
	std::vector<Train *> other = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, v[c.from]->index, new_row ? VehicleID::Invalid() : other[0]->index, MoveRailVehicleFlags::MoveChain).Succeeded());
	CHECK(WhatIsTorn() == "");
	std::multiset<std::string> rows;
	for (const Train *u : Train::Iterate()) if (u->Previous() == nullptr) rows.insert(TextOf(u));
	if (new_row) CHECK(rows == std::multiset<std::string>{"E", std::string{c.stays}, std::string{c.goes}});
	else CHECK(rows == std::multiset<std::string>{std::string{c.stays}, "E" + std::string{c.goes}});
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - half of a dual-headed engine does not go in between the parts of another")
{
	std::vector<Train *> v = MakeRow("Dd");
	std::vector<Train *> other = MakeRow("V");
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, other[2]->index, v[1]->index, MoveRailVehicleFlags::None).Succeeded());
	CHECK(WhatIsTorn() == "");
	CHECK(TextOf(v[0]) == "DdV");
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - the orders kept from a sold train never go to a vehicle that leads no train")
{
	/* A sold train shares its orders with a partner, and perhaps with one more. Then the partner's engine leaves the lead, and an engine is bought. */
	const bool one_more = GENERATE(false, true);
	const bool merged = GENERATE(false, true); // Whether all of the partner goes into another train, or its other engine leads on.
	CAPTURE(one_more, merged);
	std::vector<Train *> sold = MakeRow("Ew"), partner = MakeRow(merged ? "Ew" : "EwE"), another = MakeRow("wE"), last = MakeRow("E");
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(another[1]->Primary() == another[1]);
	std::vector<Order> orders(2);
	for (Order &order : orders) order.MakeDummy();
	sold[0]->orders = OrderList::Create(std::move(orders), sold[0]);
	sold[0]->primary_order = sold[0]->orders->index;
	for (Train *v : {partner[0], last[0]}) {
		if (v == last[0] && !one_more) continue;
		v->orders = sold[0]->orders;
		v->primary_order = v->orders->index;
		v->AddToShared(sold[0]);
	}
	REQUIRE(CmdSellVehicle(DoCommandFlag::Execute, depot, sold[0]->index, SellVehicleFlags::SellChain | SellVehicleFlags::BackupOrder, ClientID::Server).Succeeded());
	REQUIRE(OrderBackup::GetNumItems() == 1);
	REQUIRE(CmdMoveRailVehicle(DoCommandFlag::Execute, partner[0]->index, another[1]->index, merged ? MoveRailVehicleFlags::MoveChain : MoveRailVehicleFlags::None).Succeeded());

	Train *bought = MakeRow("E")[0];
	OrderBackup::Restore(bought, ClientID::Server);
	for (const Train *v : {another[0], another[1], partner[0]}) CHECK(v->orders == nullptr);
	if (!merged) CHECK(partner[2]->orders != nullptr);
	if (merged && !one_more) CHECK(bought->orders == nullptr);
	if (!merged) CHECK(bought->orders == partner[2]->orders);
	if (one_more) CHECK(bought->orders == last[0]->orders);
	CHECK(OrderBackup::GetNumItems() == 0);
}

TEST_CASE_METHOD(DepotRowFixture, "Depot - whatever is dragged or sold, every train stays in one piece")
{
	const uint32_t seed = GENERATE(range(1u, 41u));
	CAPTURE(seed);
	Randomizer random;
	random.SetSeed(seed * 7919);
	static constexpr std::string_view pieces[] = {"E", "w", "ww", "W", "M", "A", "V", "Dd", "dD", "DwWd", "dMwD", "wn", "Mnn", "Wn", "Ddn"};
	auto add_row = [&]() {
		std::string text;
		for (uint n = 1 + random.Next(4); n > 0; n--) text += pieces[random.Next(static_cast<uint32_t>(std::size(pieces)))];
		if (text.starts_with('n')) text = "w" + text;
		MakeRow(text);
	};
	for (uint i = 0; i < 4; i++) add_row();
	GroupStatistics::UpdateAfterLoad();
	REQUIRE(WhatIsTorn() == "");

	uint moved = 0, sold = 0;
	for (uint step = 0; step < 150; step++) {
		std::vector<Train *> all;
		for (Train *t : Train::Iterate()) all.push_back(t);
		if (all.size() < 12) { add_row(); GroupStatistics::UpdateAfterLoad(); continue; }
		Train *src = all[random.Next(static_cast<uint32_t>(all.size()))], *dst = all[random.Next(static_cast<uint32_t>(all.size()))];
		const uint what = random.Next(10);
		std::string did;
		if (what < 9) {
			const VehicleID to = random.Next(4) == 0 ? VehicleID::Invalid() : dst->index;
			const MoveRailVehicleFlags chain = random.Next(3) == 0 ? MoveRailVehicleFlags::MoveChain : MoveRailVehicleFlags::None;
			did = fmt::format("{} of {} behind {} of {}{}", src->index, TextOf(src), to, to == VehicleID::Invalid() ? "nothing" : TextOf(dst), chain == MoveRailVehicleFlags::None ? "" : ", with everything behind it");
			/* The trial must not change anything. */
			std::vector<std::pair<const Train *, const Train *>> before, after;
			for (const Train *t : all) before.emplace_back(t->Next(), t->HasUnitMain() ? Train::From(t->GetUnitMain()) : nullptr);
			const bool may = CmdMoveRailVehicle({}, src->index, to, chain).Succeeded();
			for (const Train *t : all) after.emplace_back(t->Next(), t->HasUnitMain() ? Train::From(t->GetUnitMain()) : nullptr);
			if (before != after) FAIL("the trial of a move changed something: " << did);
			if (!may) continue;
			if (CmdMoveRailVehicle(DoCommandFlag::Execute, src->index, to, chain).Failed()) FAIL("refused after a good trial: " << did);
			moved++;
			if (Train::GetNumItems() != all.size()) FAIL("the number of vehicles changed: " << did);
		} else {
			const SellVehicleFlags chain = random.Next(3) == 0 ? SellVehicleFlags::SellChain : SellVehicleFlags::None;
			did = fmt::format("{} of {} sold{}", src->index, TextOf(src), chain == SellVehicleFlags::None ? "" : ", with everything behind it");
			if (CmdSellVehicle({}, depot, src->index, chain, ClientID::Invalid).Failed()) continue;
			if (CmdSellVehicle(DoCommandFlag::Execute, depot, src->index, chain, ClientID::Invalid).Failed()) FAIL("refused after a good trial: " << did);
			sold++;
		}
		if (const std::string torn = WhatIsTorn(); !torn.empty()) FAIL(torn << " after step " << step << ": " << did);
	}
	CHECK(moved > 60);
	CHECK(sold > 3);
}
