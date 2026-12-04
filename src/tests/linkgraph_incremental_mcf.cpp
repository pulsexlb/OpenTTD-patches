/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file linkgraph_incremental_mcf.cpp In-engine Catch2 tests for Issue #19 M/D/1 marginal-cost incremental MCF solver. */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../cargotype.h"
#include "../core/backup_type.hpp"
#include "../core/pool_func.hpp"
#include "../linkgraph/demands.h"
#include "../linkgraph/flowmapper.h"
#include "../linkgraph/init.h"
#include "../linkgraph/linkgraph.h"
#include "../linkgraph/linkgraphjob.h"
#include "../linkgraph/linkgraphschedule.h"
#include "../linkgraph/mcf.h"
#include "../linkgraph/mcf_incremental.h"
#include "../map_func.h"
#include "../scope.h"
#include "../settings_type.h"
#include "../station_base.h"

#include <map>
#include <tuple>
#include <vector>

namespace {

class LinkGraphTestFixture {
protected:
	AutoRestoreBackup<LinkGraphSettings> lg_settings_backup{_settings_game.linkgraph, AutoRestoreBackupNoNewValueTag{}};
	bool prev_inc_enabled;
	MCFIncrementalConfig prev_inc_cfg;
	CargoType pax_cargo;

	LinkGraphTestFixture() :
		prev_inc_enabled(IsIncrementalMCFEnabled()),
		prev_inc_cfg(GetIncrementalMCFConfig())
	{
		SetupCargoForClimate(LandscapeType::Temperate);
		this->pax_cargo = GetCargoTypeByLabel(CT_PASSENGERS);
		REQUIRE(this->pax_cargo != INVALID_CARGO);

		AllocateMap(64, 64);

		_settings_game.linkgraph.distribution_pax = DistributionType::Symmetric;
		_settings_game.linkgraph.distribution_default = DistributionType::Asymmetric;
		for (auto &d : _settings_game.linkgraph.distribution_per_cargo) d = DistributionType::PerCargoDefault;
		_settings_game.linkgraph.accuracy = 16;
		_settings_game.linkgraph.demand_size = 100;
		_settings_game.linkgraph.demand_distance = 100;
		_settings_game.linkgraph.short_path_saturation = 100;
		_settings_game.linkgraph.aircraft_link_scale = 100;
		_settings_game.linkgraph.recalc_time = 16;
		_settings_game.linkgraph.recalc_interval = 4;
	}

	~LinkGraphTestFixture()
	{
		SetIncrementalMCFEnabled(this->prev_inc_enabled, this->prev_inc_cfg);
		LinkGraphSchedule::Clear();
		_link_graph_job_pool.CleanPool();
		_link_graph_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	}

	Station *CreateStation(uint x, uint y, CargoType cargo, bool accepts = true)
	{
		Station *st = Station::Create(TileXY(x, y));
		REQUIRE(st != nullptr);
		if (accepts) st->goods[cargo].status.Set(GoodsEntry::State::Acceptance);
		return st;
	}

	NodeID AddStationToGraph(LinkGraph *lg, Station *st, uint supply)
	{
		NodeID node = lg->AddNode(st);
		st->goods[lg->Cargo()].link_graph = lg->index;
		st->goods[lg->Cargo()].node = node;
		if (supply > 0) (*lg)[node].UpdateSupply(supply);
		return node;
	}

	void AddBidirectionalLink(LinkGraph *lg, NodeID a, NodeID b, uint cap, uint32_t travel_time)
	{
		lg->UpdateEdge(a, b, cap, 0, travel_time, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
		lg->UpdateEdge(b, a, cap, 0, travel_time, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
	}

	using FlowSnapshot = std::map<std::tuple<StationID, StationID, StationID>, uint>;

	FlowSnapshot CaptureFlows(const std::vector<Station *> &stations, CargoType cargo)
	{
		FlowSnapshot snap;
		for (const Station *st : stations) {
			const auto &flows = st->goods[cargo].ConstFlows();
			for (const auto &stat : flows) {
				StationID origin = stat.GetOrigin();
				uint prev = 0;
				for (const auto &[cum, via] : stat) {
					snap[{st->index, origin, via}] = cum - prev;
					prev = cum;
				}
			}
		}
		return snap;
	}
};

} /* namespace */

TEST_CASE("Incremental MCF - fixed-point M/D/1 math properties", "[linkgraph]")
{
	using namespace mcf_incremental;

	CHECK(ComputeMD1QueueDelay(0, 100, 50) == 0);
	CHECK(ComputeMD1MarginalCost(100, 0, 100, 50) == 100);
	CHECK(ComputeMD1MarginalCost(100, 99, 100, 0) == 100);

	/* At rho = 0.5: rho*(2-rho)/(1-rho)^2 = 3.0 exactly. */
	CHECK(ComputeMD1MarginalCost(100, 50, 100, 40) == 100 + 3 * 40);

	uint64_t prev = 100;
	for (uint64_t f = 1; f <= 100; ++f) {
		uint64_t cur = ComputeMD1MarginalCost(100, f, 100, 40);
		CHECK(cur >= prev);
		prev = cur;
	}

	CHECK(ComputeMD1MarginalCost(1000000, 999999999ULL, 1000000000ULL, 1ULL << 35) == MAX_EDGE_MARGINAL_COST);
}

TEST_CASE_METHOD(LinkGraphTestFixture, "Incremental MCF - parallel corridor load balancing vs vanilla MCF1stPass", "[linkgraph]")
{
	/* Build 4-station diamond:
	 *   A (0) -> D (3) direct express (fast, cap 100)
	 *   A (0) -> B (1) -> D (3) parallel 1 (slightly slower, cap 100)
	 *   A (0) -> C (2) -> D (3) parallel 2 (slightly slower, cap 100)
	 */
	Station *st_a = CreateStation(10, 20, pax_cargo);
	Station *st_b = CreateStation(20, 10, pax_cargo);
	Station *st_c = CreateStation(20, 30, pax_cargo);
	Station *st_d = CreateStation(30, 20, pax_cargo);

	LinkGraph *lg = LinkGraph::Create(pax_cargo);
	REQUIRE(lg != nullptr);
	NodeID a = AddStationToGraph(lg, st_a, 150);
	NodeID b = AddStationToGraph(lg, st_b, 10);
	NodeID c = AddStationToGraph(lg, st_c, 10);
	NodeID d = AddStationToGraph(lg, st_d, 150);

	AddBidirectionalLink(lg, a, d, 100, 100);
	AddBidirectionalLink(lg, a, b, 100, 55);
	AddBidirectionalLink(lg, b, d, 100, 55);
	AddBidirectionalLink(lg, a, c, 100, 65);
	AddBidirectionalLink(lg, c, d, 100, 65);

	/* Run vanilla MCF1stPass */
	std::unique_ptr<LinkGraphJob> job_vanilla(LinkGraphJob::Create(*lg, 1));
	InitHandler{}.Run(*job_vanilla);
	DemandHandler{}.Run(*job_vanilla);
	MCF1stPass{*job_vanilla};
	const uint vanilla_direct = (*job_vanilla)[a].GetEdgeTo(d).Flow();
	const uint vanilla_p1 = (*job_vanilla)[a].GetEdgeTo(b).Flow();
	const uint vanilla_p2 = (*job_vanilla)[a].GetEdgeTo(c).Flow();

	/* Run MCFIncrementalPass (k=8) */
	std::unique_ptr<LinkGraphJob> job_inc(LinkGraphJob::Create(*lg, 1));
	InitHandler{}.Run(*job_inc);
	DemandHandler{}.Run(*job_inc);
	MCFIncrementalConfig cfg{};
	cfg.num_batches = 8;
	cfg.default_queue_delay_scale = 30;
	MCFIncrementalPass pass_inc(*job_inc, cfg);
	REQUIRE_FALSE(pass_inc.FellBackToMCF1());
	const uint inc_direct = (*job_inc)[a].GetEdgeTo(d).Flow();
	const uint inc_p1 = (*job_inc)[a].GetEdgeTo(b).Flow();
	const uint inc_p2 = (*job_inc)[a].GetEdgeTo(c).Flow();

	/* Incremental M/D/1 must divert traffic off the saturated direct corridor onto parallel corridors. */
	CHECK(vanilla_direct >= inc_direct);
	CHECK(inc_direct < 100);
	CHECK((inc_p1 + inc_p2) > (vanilla_p1 + vanilla_p2));

	/* Complete full pipeline through FlowMapper + MCF2ndPass + FinaliseJob and verify FlowStatMap invariants. */
	FlowMapper(false).Run(*job_inc);
	MCF2ndPass{*job_inc};
	FlowMapper(true).Run(*job_inc);
	job_inc->FinaliseJob();

	CHECK_FALSE(st_a->goods[pax_cargo].ConstFlows().empty());
	StationID next_hop = st_a->goods[pax_cargo].GetVia(st_a->index);
	CHECK(Station::IsValidID(next_hop));
}

TEST_CASE_METHOD(LinkGraphTestFixture, "Incremental MCF - overload hard-cap feasibility and MCF2ndPass handoff", "[linkgraph]")
{
	Station *st_a = CreateStation(10, 20, pax_cargo);
	Station *st_b = CreateStation(20, 10, pax_cargo);
	Station *st_c = CreateStation(30, 20, pax_cargo);

	LinkGraph *lg = LinkGraph::Create(pax_cargo);
	NodeID a = AddStationToGraph(lg, st_a, 300);
	NodeID b = AddStationToGraph(lg, st_b, 10);
	NodeID c = AddStationToGraph(lg, st_c, 300);

	/* Total capacity A->C is 80 + 40 = 120, much smaller than supply 300. */
	AddBidirectionalLink(lg, a, c, 80, 100);
	AddBidirectionalLink(lg, a, b, 40, 80);
	AddBidirectionalLink(lg, b, c, 40, 80);

	std::unique_ptr<LinkGraphJob> job(LinkGraphJob::Create(*lg, 1));
	InitHandler{}.Run(*job);
	DemandHandler{}.Run(*job);
	MCFIncrementalConfig cfg{};
	cfg.num_batches = 8;
	cfg.default_queue_delay_scale = 25;
	MCFIncrementalPass pass(*job, cfg);
	REQUIRE_FALSE(pass.FellBackToMCF1());

	/* Hard capacity feasibility strictly enforced during incremental pass. */
	CHECK((*job)[a].GetEdgeTo(c).Flow() <= 80);
	CHECK((*job)[a].GetEdgeTo(b).Flow() <= 40);
	CHECK((*job)[b].GetEdgeTo(c).Flow() <= 40);

	/* MCF2ndPass must cleanly absorb remaining overflow without crashing or losing routes. */
	FlowMapper(false).Run(*job);
	MCF2ndPass{*job};
	FlowMapper(true).Run(*job);
	job->FinaliseJob();

	CHECK(Station::IsValidID(st_a->goods[pax_cargo].GetVia(st_a->index)));
}

TEST_CASE_METHOD(LinkGraphTestFixture, "Incremental MCF - bit-for-bit determinism and deterministic budget fallback", "[linkgraph]")
{
	Station *st_a = CreateStation(10, 20, pax_cargo);
	Station *st_b = CreateStation(20, 10, pax_cargo);
	Station *st_c = CreateStation(20, 30, pax_cargo);
	Station *st_d = CreateStation(30, 20, pax_cargo);
	std::vector<Station *> stations{st_a, st_b, st_c, st_d};

	LinkGraph *lg = LinkGraph::Create(pax_cargo);
	NodeID a = AddStationToGraph(lg, st_a, 140);
	NodeID b = AddStationToGraph(lg, st_b, 40);
	NodeID c = AddStationToGraph(lg, st_c, 40);
	NodeID d = AddStationToGraph(lg, st_d, 140);

	AddBidirectionalLink(lg, a, d, 100, 100);
	AddBidirectionalLink(lg, a, b, 100, 60);
	AddBidirectionalLink(lg, b, d, 100, 60);
	AddBidirectionalLink(lg, a, c, 100, 70);
	AddBidirectionalLink(lg, c, d, 100, 70);

	MCFIncrementalConfig cfg{};
	cfg.num_batches = 8;
	cfg.default_queue_delay_scale = 30;
	SetIncrementalMCFEnabled(true, cfg);

	/* Run twice through LinkGraphSchedule::Run and compare FlowStatMap snapshots bit-for-bit. */
	std::unique_ptr<LinkGraphJob> job1(LinkGraphJob::Create(*lg, 1));
	LinkGraphSchedule::Run(job1.get());
	job1->FinaliseJob();
	FlowSnapshot snap1 = CaptureFlows(stations, pax_cargo);
	REQUIRE_FALSE(snap1.empty());

	std::unique_ptr<LinkGraphJob> job2(LinkGraphJob::Create(*lg, 1));
	LinkGraphSchedule::Run(job2.get());
	job2->FinaliseJob();
	FlowSnapshot snap2 = CaptureFlows(stations, pax_cargo);
	CHECK(snap1 == snap2);

	/* Verify deterministic workload budget triggers clean fallback to MCF1stPass. */
	MCFIncrementalConfig tiny_budget = cfg;
	tiny_budget.max_relaxation_budget = 1;
	std::unique_ptr<LinkGraphJob> job_fb(LinkGraphJob::Create(*lg, 1));
	InitHandler{}.Run(*job_fb);
	DemandHandler{}.Run(*job_fb);
	MCFIncrementalPass fb_pass(*job_fb, tiny_budget);
	CHECK(fb_pass.FellBackToMCF1());
}
