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
#include "../date_func.h"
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

#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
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

TEST_CASE_METHOD(LinkGraphTestFixture, "Incremental MCF - single-thread vs 4-thread bit-for-bit determinism on cyclic sparse graph", "[linkgraph]")
{
	/* Build a 64-station sparse cyclic network with deterministic pseudo-random topology and bottlenecks. */
	constexpr uint N = 64;
	std::vector<Station *> stations;
	stations.reserve(N);
	LinkGraph *lg = LinkGraph::Create(pax_cargo);
	REQUIRE(lg != nullptr);

	uint64_t seed = 20261204ULL;
	auto next_u32 = [&]() -> uint32_t {
		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		return static_cast<uint32_t>(seed >> 32);
	};

	std::vector<NodeID> nodes(N);
	for (uint i = 0; i < N; ++i) {
		uint x = 4 + (i % 8) * 7;
		uint y = 4 + (i / 8) * 7;
		Station *st = CreateStation(x, y, pax_cargo);
		stations.push_back(st);
		nodes[i] = AddStationToGraph(lg, st, 40 + (next_u32() % 120));
	}

	/* Connect ring + local chords + cross-network express bottlenecks. */
	for (uint i = 0; i < N; ++i) {
		AddBidirectionalLink(lg, nodes[i], nodes[(i + 1) % N], 40 + (next_u32() % 80), 40 + (next_u32() % 60));
		AddBidirectionalLink(lg, nodes[i], nodes[(i + 5) % N], 30 + (next_u32() % 60), 60 + (next_u32() % 80));
		if (i % 4 == 0) {
			AddBidirectionalLink(lg, nodes[i], nodes[(i + 17) % N], 25 + (next_u32() % 45), 35 + (next_u32() % 40));
		}
	}

	/* Run 1: Forced single-threaded (Opt 2 only). */
	MCFIncrementalConfig cfg_1t{};
	cfg_1t.num_batches = 8;
	cfg_1t.default_queue_delay_scale = 25;
	cfg_1t.max_threads = 1;
	cfg_1t.parallel_min_sources = 2;
	SetIncrementalMCFEnabled(true, cfg_1t);

	std::unique_ptr<LinkGraphJob> job_1t(LinkGraphJob::Create(*lg, 1));
	LinkGraphSchedule::Run(job_1t.get());
	job_1t->FinaliseJob();
	FlowSnapshot snap_1t = CaptureFlows(stations, pax_cargo);
	REQUIRE_FALSE(snap_1t.empty());

	/* Run 2: Forced 4-threaded intra-batch parallel Dijkstra (Opt 1 + Opt 2). */
	MCFIncrementalConfig cfg_4t = cfg_1t;
	cfg_4t.max_threads = 4;
	SetIncrementalMCFEnabled(true, cfg_4t);

	std::unique_ptr<LinkGraphJob> job_4t(LinkGraphJob::Create(*lg, 1));
	LinkGraphSchedule::Run(job_4t.get());
	job_4t->FinaliseJob();
	FlowSnapshot snap_4t = CaptureFlows(stations, pax_cargo);

	/* 1-thread and 4-thread runs must produce bit-for-bit identical FlowStatMaps. */
	CHECK(snap_1t == snap_4t);

	/* Every station must have a valid unrestricted next-hop for its own origin. */
	for (const Station *st : stations) {
		CHECK(Station::IsValidID(st->goods[pax_cargo].GetVia(st->index)));
	}
}

TEST_CASE_METHOD(LinkGraphTestFixture, "Incremental MCF - concurrent bottleneck contention respects hard capacity and freight isolation", "[linkgraph]")
{
	/* 6 origins (0..5) all compete for a single tight bridge edge (6 -> 7, cap 50) under 4 threads. */
	std::vector<Station *> stations;
	LinkGraph *lg = LinkGraph::Create(pax_cargo);
	REQUIRE(lg != nullptr);

	std::vector<NodeID> nodes;
	for (uint i = 0; i < 8; ++i) {
		Station *st = CreateStation(5 + i * 6, 20, pax_cargo);
		stations.push_back(st);
		uint supply = (i < 6) ? 60U : (i == 7 ? 360U : 0U);
		nodes.push_back(AddStationToGraph(lg, st, supply));
	}
	for (uint i = 0; i < 6; ++i) {
		AddBidirectionalLink(lg, nodes[i], nodes[6], 200, 40);
	}
	/* Tight shared bottleneck 6 <-> 7 (cap 50) + slower bypass 6 <-> 0 -> ... actually direct bypass 6 <-> 7 not possible, add node 8 bypass. */
	Station *st_bypass = CreateStation(40, 35, pax_cargo);
	stations.push_back(st_bypass);
	NodeID bypass = AddStationToGraph(lg, st_bypass, 0);
	AddBidirectionalLink(lg, nodes[6], nodes[7], 50, 30);
	AddBidirectionalLink(lg, nodes[6], bypass, 500, 90);
	AddBidirectionalLink(lg, bypass, nodes[7], 500, 90);

	std::unique_ptr<LinkGraphJob> job(LinkGraphJob::Create(*lg, 1));
	InitHandler{}.Run(*job);
	DemandHandler{}.Run(*job);

	MCFIncrementalConfig cfg{};
	cfg.num_batches = 8;
	cfg.default_queue_delay_scale = 20;
	cfg.max_threads = 4;
	cfg.parallel_min_sources = 2;
	MCFIncrementalPass pass(*job, cfg);
	REQUIRE_FALSE(pass.FellBackToMCF1());

	/* Hard capacity on the contested bottleneck must NEVER be exceeded despite 4 concurrent Dijkstra workers. */
	CHECK((*job)[nodes[6]].GetEdgeTo(nodes[7]).Flow() <= 50);
	CHECK((*job)[nodes[6]].GetEdgeTo(bypass).Flow() > 0);

	/* Verify freight cargo defaults to queue_delay_scale == 0 (per-cargo isolation). */
	CargoType coal_cargo = GetCargoTypeByLabel(CT_COAL);
	if (coal_cargo != INVALID_CARGO) {
		Station *f1 = CreateStation(10, 50, coal_cargo);
		Station *f2 = CreateStation(20, 50, coal_cargo);
		LinkGraph *lg_coal = LinkGraph::Create(coal_cargo);
		NodeID n1 = AddStationToGraph(lg_coal, f1, 100);
		NodeID n2 = AddStationToGraph(lg_coal, f2, 0);
		lg_coal->UpdateEdge(n1, n2, 100, 0, 80, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});

		std::unique_ptr<LinkGraphJob> job_coal(LinkGraphJob::Create(*lg_coal, 1));
		InitHandler{}.Run(*job_coal);
		CHECK(EffectiveCapacityModel::GetQueueDelayScale(*job_coal, (*job_coal)[n1].GetEdgeTo(n2), cfg) == 0);
	}
}

namespace {

struct EngineBenchMetrics {
	double pass1_ms = 0.0;
	double pass2_and_map_ms = 0.0;
	uint64_t total_demand = 0;
	uint64_t unsat_after_1st = 0;
	uint64_t unsat_after_2nd = 0;
	uint32_t active_edges = 0;
	uint32_t edges_ge_90 = 0;
	uint32_t edges_ge_100 = 0;
	double max_rho_1st = 0.0;
	double max_rho_final = 0.0;
	double avg_rho_active = 0.0;
	double pure_travel_cost = 0.0;   ///< sum_e x_e * t0_e
	double md1_system_cost = 0.0;    ///< sum_e x_e * (t0_e + w_e(rho))
	bool fell_back = false;
};

EngineBenchMetrics RunEngineBench(LinkGraph *lg, bool use_incremental, uint32_t threads, uint32_t num_batches)
{
	EngineBenchMetrics m{};
	std::unique_ptr<LinkGraphJob> job(LinkGraphJob::Create(*lg, 1));
	InitHandler{}.Run(*job);
	DemandHandler{}.Run(*job);

	const uint16_t size = job->Size();
	for (NodeID u = 0; u < size; ++u) {
		for (const auto &d : (*job)[u].GetDemandAnnotations()) m.total_demand += d.demand;
	}

	MCFIncrementalConfig cfg{};
	cfg.num_batches = num_batches;
	cfg.max_threads = threads;
	cfg.parallel_min_sources = 16;

	auto t0 = std::chrono::steady_clock::now();
	if (use_incremental) {
		MCFIncrementalPass pass(*job, cfg);
		m.fell_back = pass.FellBackToMCF1();
	} else {
		MCF1stPass{*job};
	}
	auto t1 = std::chrono::steady_clock::now();
	m.pass1_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

	for (NodeID u = 0; u < size; ++u) {
		for (const auto &d : (*job)[u].GetDemandAnnotations()) m.unsat_after_1st += d.unsatisfied_demand;
		for (const auto &e : (*job)[u].GetEdges()) {
			if (e.To() == u || e.Capacity() == 0) continue;
			const double rho = static_cast<double>(e.Flow()) / static_cast<double>(e.Capacity());
			m.max_rho_1st = std::max(m.max_rho_1st, rho);
		}
	}

	auto t2 = std::chrono::steady_clock::now();
	FlowMapper(false).Run(*job);
	MCF2ndPass{*job};
	FlowMapper(true).Run(*job);
	auto t3 = std::chrono::steady_clock::now();
	m.pass2_and_map_ms = std::chrono::duration<double, std::milli>(t3 - t2).count();

	double rho_sum = 0.0;
	for (NodeID u = 0; u < size; ++u) {
		for (const auto &d : (*job)[u].GetDemandAnnotations()) m.unsat_after_2nd += d.unsatisfied_demand;
		for (const auto &e : (*job)[u].GetEdges()) {
			if (e.To() == u || e.Capacity() == 0 || e.Flow() == 0) continue;
			m.active_edges++;
			const double rho = static_cast<double>(e.Flow()) / static_cast<double>(e.Capacity());
			rho_sum += rho;
			m.max_rho_final = std::max(m.max_rho_final, rho);
			if (rho >= 0.90) m.edges_ge_90++;
			if (rho >= 1.00) m.edges_ge_100++;

			const uint64_t a_e = EffectiveCapacityModel::GetQueueDelayScale(*job, e, cfg);
			const uint64_t delay = mcf_incremental::ComputeMD1QueueDelay(e.Flow(), e.Capacity(), a_e);
			m.pure_travel_cost += static_cast<double>(e.Flow()) * static_cast<double>(e.DistanceAnno());
			m.md1_system_cost += static_cast<double>(e.Flow()) * static_cast<double>(e.DistanceAnno() + delay);
		}
	}
	if (m.active_edges > 0) m.avg_rho_active = rho_sum / m.active_edges;
	return m;
}

} /* namespace */

TEST_CASE("LinkGraph benchmark - real engine MCF1stPass vs MCFIncrementalPass", "[.linkgraph-bench]")
{
	AutoRestoreBackup<LinkGraphSettings> lg_settings_backup{_settings_game.linkgraph, AutoRestoreBackupNoNewValueTag{}};
	SetupCargoForClimate(LandscapeType::Temperate);
	const CargoType pax_cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	REQUIRE(pax_cargo != INVALID_CARGO);

	AllocateMap(256, 256);
	auto cleanup = scope_guard([] {
		LinkGraphSchedule::Clear();
		_link_graph_job_pool.CleanPool();
		_link_graph_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	});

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

	struct BenchSpec {
		const char *name;
		uint num_nodes;
		uint cap_base;
		uint cap_span;
		uint supply_base;
		uint supply_span;
	};

	const std::vector<BenchSpec> specs = {
		{"V=100  Balanced",  100,  220, 260,  50, 100},
		{"V=200  Balanced",  200,  350, 400,  60, 120},
		{"V=200  Overload",  200,  120, 140, 100, 180},
		{"V=500  Balanced",  500,  700, 800,  60, 120},
		{"V=500  Overload",  500,  220, 260,  90, 160},
		{"V=1000 Balanced", 1000, 1200, 1400, 60, 120},
	};

	std::fprintf(stderr, "\n=== Real OpenTTD Engine Head-to-Head: Vanilla MCF1stPass vs MCFIncrementalPass (k=8) ===\n");
	std::fprintf(stderr, "%-16s | %-14s | %8s | %8s | %7s | %7s | %6s/%-6s | %11s | %11s | %7s\n",
			"Scenario", "Solver", "Pass1ms", "P2+Map", "MaxRho1", "MaxRhoF", ">=90%", ">=100%", "PureTravel", "MD1_SysCost", "Unsat1%");
	std::fprintf(stderr, "%s\n", std::string(126, '-').c_str());

	for (const auto &sp : specs) {
		LinkGraphSchedule::Clear();
		_link_graph_job_pool.CleanPool();
		_link_graph_pool.CleanPool();
		_station_pool.CleanPool();

		LinkGraph *lg = LinkGraph::Create(pax_cargo);
		REQUIRE(lg != nullptr);

		uint64_t seed = 20261204ULL + sp.num_nodes * 131ULL + sp.cap_base;
		auto rng = [&]() -> uint32_t {
			seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
			return static_cast<uint32_t>(seed >> 32);
		};

		const uint grid = static_cast<uint>(std::ceil(std::sqrt(static_cast<double>(sp.num_nodes))));
		const uint step = std::max<uint>(2, 240 / std::max<uint>(1, grid));
		std::vector<NodeID> nodes(sp.num_nodes);
		for (uint i = 0; i < sp.num_nodes; ++i) {
			uint x = 4 + (i % grid) * step;
			uint y = 4 + (i / grid) * step;
			Station *st = Station::Create(TileXY(x, y));
			REQUIRE(st != nullptr);
			st->goods[pax_cargo].status.Set(GoodsEntry::State::Acceptance);
			NodeID node = lg->AddNode(st);
			st->goods[pax_cargo].link_graph = lg->index;
			st->goods[pax_cargo].node = node;
			(*lg)[node].UpdateSupply(sp.supply_base + (rng() % sp.supply_span));
			nodes[i] = node;
		}

		/* Build small-world passenger network: local grid neighbors + parallel express links. */
		auto add_bi = [&](NodeID u, NodeID v, uint cap, uint32_t t0) {
			if (u == v) return;
			lg->UpdateEdge(u, v, cap, 0, t0, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
			lg->UpdateEdge(v, u, cap, 0, t0, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
		};
		for (uint i = 0; i < sp.num_nodes; ++i) {
			/* Local ring + skip-2 parallel + long-range express shortcut */
			add_bi(nodes[i], nodes[(i + 1) % sp.num_nodes], sp.cap_base + (rng() % sp.cap_span), 40 + (rng() % 80));
			add_bi(nodes[i], nodes[(i + 2) % sp.num_nodes], sp.cap_base + (rng() % sp.cap_span), 65 + (rng() % 90));
			if (i % 3 == 0) {
				uint jump = (i + 7 + (rng() % (sp.num_nodes / 2 + 1))) % sp.num_nodes;
				add_bi(nodes[i], nodes[jump], (sp.cap_base * 3) / 4 + (rng() % sp.cap_span), 50 + (rng() % 70));
			}
		}

		auto print_row = [&](const char *solver, const EngineBenchMetrics &m) {
			double unsat_pct = m.total_demand > 0 ? (100.0 * m.unsat_after_1st / m.total_demand) : 0.0;
			std::fprintf(stderr, "%-16s | %-14s | %6.1fms | %6.1fms | %7.3f | %7.3f | %6u/%-6u | %11.3e | %11.3e | %6.2f%%%s\n",
					sp.name, solver, m.pass1_ms, m.pass2_and_map_ms, m.max_rho_1st, m.max_rho_final,
					m.edges_ge_90, m.edges_ge_100, m.pure_travel_cost, m.md1_system_cost, unsat_pct,
					m.fell_back ? " [FB]" : "");
		};

		EngineBenchMetrics m_van = RunEngineBench(lg, false, 1, 8);
		EngineBenchMetrics m_k4  = RunEngineBench(lg, true,  4, 4);
		EngineBenchMetrics m_i1  = RunEngineBench(lg, true,  1, 8);
		EngineBenchMetrics m_i4  = RunEngineBench(lg, true,  4, 8);

		print_row("Vanilla MCF1", m_van);
		print_row("IncMD1 k=4 4T", m_k4);
		print_row("IncMD1 k=8 1T", m_i1);
		print_row("IncMD1 k=8 4T", m_i4);
		std::fprintf(stderr, "%s\n", std::string(126, '-').c_str());

		CHECK_FALSE(m_k4.fell_back);
		CHECK_FALSE(m_i1.fell_back);
		CHECK_FALSE(m_i4.fell_back);
		/* During balanced runs (no zero-flow unconstrained fallback needed), hard cap is strict <= 1.0. */
		if (m_i4.unsat_after_1st == 0) {
			CHECK(m_i1.max_rho_1st <= 1.0001);
			CHECK(m_i4.max_rho_1st <= 1.0001);
		} else {
			/* Even under severe overload with zero-flow seeding, stay far tighter than vanilla MCF1stPass. */
			CHECK(m_i4.max_rho_1st <= m_van.max_rho_1st);
		}
	}
}

namespace {

struct SimPassengerBatch {
	StationID origin;
	uint64_t born_tick;
	uint32_t count;
};

struct SimServiceLine {
	NodeID u;
	NodeID v;
	uint32_t capacity;       ///< Seats per departure.
	uint32_t headway_ticks;  ///< Departure interval in ticks.
	uint32_t travel_ticks;   ///< One-way ride duration in ticks.
};

struct InTransitVehicle {
	StationID dest_station;
	NodeID from_node;
	NodeID to_node;
	uint64_t arrival_tick;
	std::vector<SimPassengerBatch> aboard;
};

struct MultiDayOutcome {
	uint64_t total_generated = 0;
	uint64_t total_delivered = 0;
	double mean_delivery_days = 0.0;
	double p95_delivery_days = 0.0;
	double avg_waiting_backlog = 0.0;
	uint64_t peak_waiting_backlog = 0;
	uint64_t worst_single_station_peak = 0;
	uint64_t final_waiting_backlog = 0;
};

/**
 * Level-2 multi-day end-to-end simulation driven by real OpenTTD Station,
 * GoodsEntry::GetVia(), LinkGraph::UpdateEdge/Compress(), and LinkGraphSchedule::Run().
 */
MultiDayOutcome RunMultiDaySimulation(uint num_stations, const std::vector<uint32_t> &base_daily_supply,
		const std::vector<SimServiceLine> &lines, bool use_incremental, uint32_t k_batches,
		uint32_t queue_scale_override = 0, uint32_t real_cap_pct = 100)
{
	constexpr uint32_t TICKS_PER_DAY = 74;
	constexpr uint32_t TOTAL_DAYS = 360;
	constexpr uint32_t WARMUP_DAYS = 40;
	constexpr uint32_t RECALC_DAYS = 16;
	constexpr uint32_t COMPRESS_DAYS = 30;

	LinkGraphSchedule::Clear();
	_link_graph_job_pool.CleanPool();
	_link_graph_pool.CleanPool();
	_station_pool.CleanPool();

	AutoRestoreBackup<ScaledTickCounter> tick_backup{_scaled_tick_counter, 0};
	AutoRestoreBackup<uint8_t> dlf_backup{_settings_game.economy.day_length_factor, 1};
	UpdateEffectiveDayLengthFactor();
	auto restore_dlf = scope_guard([] { UpdateEffectiveDayLengthFactor(); });
	_scaled_tick_counter = 0;

	const CargoType pax_cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	LinkGraph *lg = LinkGraph::Create(pax_cargo);
	REQUIRE(lg != nullptr);

	std::vector<Station *> stations(num_stations);
	std::vector<NodeID> nodes(num_stations);
	for (uint i = 0; i < num_stations; ++i) {
		uint x = 10 + (i % 6) * 20;
		uint y = 10 + (i / 6) * 20;
		Station *st = Station::Create(TileXY(x, y));
		REQUIRE(st != nullptr);
		st->goods[pax_cargo].status.Set(GoodsEntry::State::Acceptance);
		NodeID n = lg->AddNode(st);
		st->goods[pax_cargo].link_graph = lg->index;
		st->goods[pax_cargo].node = n;
		stations[i] = st;
		nodes[i] = n;
	}

	/* Seed initial links so Day 0 LinkGraphJob has active topology (equivalent to vehicles completing first lap). */
	for (const auto &line : lines) {
		lg->UpdateEdge(line.u, line.v, line.capacity, 0, line.travel_ticks, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
		lg->UpdateEdge(line.v, line.u, line.capacity, 0, line.travel_ticks, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
	}
	for (uint i = 0; i < num_stations; ++i) {
		(*lg)[nodes[i]].UpdateSupply(base_daily_supply[i] * 10);
	}

	MCFIncrementalConfig cfg{};
	cfg.num_batches = k_batches;
	cfg.default_queue_delay_scale = queue_scale_override;
	cfg.max_threads = 4;
	cfg.parallel_min_sources = 16;
	SetIncrementalMCFEnabled(use_incremental, cfg);

	auto run_lg_job = [&]() {
		std::unique_ptr<LinkGraphJob> job(LinkGraphJob::Create(*lg, 1));
		LinkGraphSchedule::Run(job.get());
		job->FinaliseJob();
	};
	run_lg_job();

	/* Per-station waiting queues keyed by next_hop (mirrors StationCargoList FIFO per via). */
	std::vector<std::map<StationID, std::deque<SimPassengerBatch>>> waiting(num_stations);
	std::vector<InTransitVehicle> in_transit;

	/* Deterministic RNG for demand waves (identical across vanilla vs incremental runs). */
	uint64_t seed = 987654321ULL;
	auto rng = [&]() -> uint32_t {
		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		return static_cast<uint32_t>(seed >> 32);
	};

	/* Build bidirectional scheduled departures (each SimServiceLine runs both directions). */
	struct DirService {
		NodeID from_n, to_n;
		uint32_t cap, headway, travel;
		uint64_t next_dep;
	};
	std::vector<DirService> services;
	services.reserve(lines.size() * 2);
	for (size_t i = 0; i < lines.size(); ++i) {
		const auto &l = lines[i];
		uint32_t phase = static_cast<uint32_t>((i * 17) % l.headway_ticks);
		services.push_back({l.u, l.v, l.capacity, l.headway_ticks, l.travel_ticks, phase});
		services.push_back({l.v, l.u, l.capacity, l.headway_ticks, l.travel_ticks, (phase + l.headway_ticks / 2) % l.headway_ticks});
	}

	auto station_waiting_total = [&](uint idx) -> uint64_t {
		uint64_t s = 0;
		for (const auto &[via, q] : waiting[idx]) {
			for (const auto &b : q) s += b.count;
		}
		return s;
	};

	/* Measurement accumulators (recorded after warmup). */
	MultiDayOutcome out{};
	uint64_t delivery_tick_sum = 0;
	std::vector<uint32_t> delivery_samples;
	delivery_samples.reserve(65536);
	uint64_t backlog_sample_sum = 0;
	uint64_t backlog_sample_count = 0;

	const uint64_t total_ticks = static_cast<uint64_t>(TOTAL_DAYS) * TICKS_PER_DAY;
	const uint64_t warmup_ticks = static_cast<uint64_t>(WARMUP_DAYS) * TICKS_PER_DAY;

	for (uint64_t tick = 0; tick < total_ticks; ++tick) {
		_scaled_tick_counter = tick;
		/* 1. Process arriving vehicles: deliver or transfer via real GoodsEntry::GetVia(). */
		for (size_t i = 0; i < in_transit.size();) {
			if (in_transit[i].arrival_tick > tick) {
				++i;
				continue;
			}
			InTransitVehicle veh = std::move(in_transit[i]);
			in_transit[i] = std::move(in_transit.back());
			in_transit.pop_back();

			const uint st_idx = veh.to_node;
			Station *st = stations[st_idx];
			const GoodsEntry &ge = st->goods[pax_cargo];

			for (const auto &batch : veh.aboard) {
				StationID next = ge.GetVia(batch.origin);
				/* Exact OpenTTD delivery condition: local consumption (next == current) or unrouted/invalid at accepting station. */
				if (next == st->index || !Station::IsValidID(next)) {
					if (tick >= warmup_ticks) {
						const uint64_t dt = tick - batch.born_tick;
						out.total_delivered += batch.count;
						delivery_tick_sum += dt * batch.count;
						delivery_samples.push_back(static_cast<uint32_t>(dt));
					}
				} else {
					/* Transfer onto platform queue for next_hop. */
					waiting[st_idx][next].push_back(batch);
				}
			}
		}

		/* 2. Daily passenger generation (in small realistic packets) + periodic LinkGraph Compress & Recalc. */
		if (tick % TICKS_PER_DAY == 0) {
			const uint32_t day = static_cast<uint32_t>(tick / TICKS_PER_DAY);

			/* Seasonal + stochastic demand wave (+-25% fluctuation) so saturated edges form real queues. */
			const double wave = 1.0 + 0.20 * std::sin(2.0 * 3.1415926535 * day / 60.0);
			for (uint i = 0; i < num_stations; ++i) {
				const uint32_t jitter_pct = 90 + (rng() % 21); // 90%..110%
				const uint32_t total_amt = std::max<uint32_t>(1, static_cast<uint32_t>(base_daily_supply[i] * wave * jitter_pct / 100.0));
				Station *st = stations[i];
				/* Split into 10 realistic small packets per day so GoodsEntry::GetVia() accurately samples flow shares. */
				constexpr uint32_t PACKETS_PER_DAY = 10;
				uint32_t generated_today = 0;
				for (uint32_t p = 0; p < PACKETS_PER_DAY; ++p) {
					const uint32_t amt = total_amt / PACKETS_PER_DAY + (p < (total_amt % PACKETS_PER_DAY) ? 1U : 0U);
					if (amt == 0) continue;
					StationID next = st->goods[pax_cargo].GetVia(st->index);
					if (Station::IsValidID(next) && next != st->index) {
						waiting[i][next].push_back({st->index, tick, amt});
						generated_today += amt;
					}
				}
				if (generated_today > 0) {
					(*lg)[nodes[i]].UpdateSupply(generated_today);
					if (tick >= warmup_ticks) out.total_generated += generated_today;
				}
			}

			if (day > 0 && day % COMPRESS_DAYS == 0) lg->Compress();
			if (day > 0 && day % RECALC_DAYS == 0) run_lg_job();

			if (tick >= warmup_ticks) {
				uint64_t total_wait = 0;
				for (uint i = 0; i < num_stations; ++i) {
					uint64_t w = station_waiting_total(i);
					total_wait += w;
					out.worst_single_station_peak = std::max(out.worst_single_station_peak, w);
				}
				backlog_sample_sum += total_wait;
				backlog_sample_count++;
				out.peak_waiting_backlog = std::max(out.peak_waiting_backlog, total_wait);
			}
		}

		/* 3. Process scheduled departures: load FIFO from waiting[from][to], update LinkGraph capacity/usage/time. */
		for (auto &svc : services) {
			if (svc.next_dep != tick) continue;
			svc.next_dep += svc.headway;

			const StationID to_st = stations[svc.to_n]->index;
			auto &q = waiting[svc.from_n][to_st];
			/* Physical seats available may be lower than nominal LinkGraph capacity due to shared through-seats or train delays. */
			const uint32_t physical_cap = std::max<uint32_t>(1, (svc.cap * real_cap_pct) / 100);
			uint32_t room = physical_cap;
			uint32_t loaded = 0;
			InTransitVehicle veh{to_st, svc.from_n, svc.to_n, tick + svc.travel, {}};

			while (room > 0 && !q.empty()) {
				auto &front = q.front();
				if (front.count <= room) {
					loaded += front.count;
					room -= front.count;
					veh.aboard.push_back(front);
					q.pop_front();
				} else {
					veh.aboard.push_back({front.origin, front.born_tick, room});
					front.count -= room;
					loaded += room;
					room = 0;
				}
			}

			/* OpenTTD LinkGraph records nominal vehicle capacity on departure/arrival. */
			lg->UpdateEdge(svc.from_n, svc.to_n, svc.cap, loaded, svc.travel, {EdgeUpdateMode::Increase, EdgeUpdateMode::Unrestricted});
			if (!veh.aboard.empty()) in_transit.push_back(std::move(veh));
		}
	}

	for (uint i = 0; i < num_stations; ++i) out.final_waiting_backlog += station_waiting_total(i);
	if (out.total_delivered > 0) {
		out.mean_delivery_days = static_cast<double>(delivery_tick_sum) / (static_cast<double>(out.total_delivered) * TICKS_PER_DAY);
	}
	if (!delivery_samples.empty()) {
		std::sort(delivery_samples.begin(), delivery_samples.end());
		out.p95_delivery_days = static_cast<double>(delivery_samples[(delivery_samples.size() * 95) / 100]) / TICKS_PER_DAY;
	}
	if (backlog_sample_count > 0) {
		out.avg_waiting_backlog = static_cast<double>(backlog_sample_sum) / static_cast<double>(backlog_sample_count);
	}
	return out;
}

} /* namespace */

TEST_CASE("LinkGraph Level-2 Simulation - 360-day delivery time, station backlog, and throughput A/B", "[.linkgraph-sim]")
{
	AutoRestoreBackup<LinkGraphSettings> lg_settings_backup{_settings_game.linkgraph, AutoRestoreBackupNoNewValueTag{}};
	SetupCargoForClimate(LandscapeType::Temperate);
	REQUIRE(GetCargoTypeByLabel(CT_PASSENGERS) != INVALID_CARGO);

	AllocateMap(256, 256);
	auto cleanup = scope_guard([] {
		SetIncrementalMCFEnabled(false);
		LinkGraphSchedule::Clear();
		_link_graph_job_pool.CleanPool();
		_link_graph_pool.CleanPool();
		_station_pool.CleanPool();
		DeallocateMap();
	});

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

	auto report_row = [&](const char *label, const MultiDayOutcome &m) {
		auto pct = [](uint64_t del, uint64_t gen) { return gen > 0 ? 100.0 * del / gen : 0.0; };
		std::fprintf(stderr, "%-22s | %9llu | %8.2f%% | %8.2f | %8.2f | %9.0f | %9llu | %10llu\n",
				label, (unsigned long long)m.total_delivered, pct(m.total_delivered, m.total_generated),
				m.mean_delivery_days, m.p95_delivery_days, m.avg_waiting_backlog,
				(unsigned long long)m.peak_waiting_backlog, (unsigned long long)m.worst_single_station_peak);
	};
	auto report_header = [&](const char *title) {
		std::fprintf(stderr, "\n--- %s (360 days, 320 measured) ---\n", title);
		std::fprintf(stderr, "%-22s | %9s | %9s | %8s | %8s | %9s | %9s | %10s\n",
				"Solver", "Delivered", "DelivRate", "MeanDays", "P95Days", "AvgBacklg", "PeakBacklg", "WorstPlat");
	};

	/* Scenario 1A: Exact capacity (100%), sweeping queue_scale a_e. */
	{
		std::vector<uint32_t> supply = {90, 10, 10, 90};
		std::vector<SimServiceLine> lines = {
			{0, 3,  65, 74,  70},
			{0, 1,  70, 74,  50}, {1, 3,  70, 74,  50},
			{0, 2,  70, 74,  60}, {2, 3,  70, 74,  60},
		};
		report_header("Scenario 1A: 4-Station Direct+Parallel (100% nominal cap)");
		auto van  = RunMultiDaySimulation(4, supply, lines, false, 4, 0, 100);
		auto a_hi = RunMultiDaySimulation(4, supply, lines, true,  4, 0, 100); // proxy t0/4 (~36)
		auto a_md = RunMultiDaySimulation(4, supply, lines, true,  4, 8, 100);
		auto a_lo = RunMultiDaySimulation(4, supply, lines, true,  4, 2, 100);
		report_row("Vanilla MCF1", van);
		report_row("IncMD1 a=t0/4 (~36)", a_hi);
		report_row("IncMD1 a=8", a_md);
		report_row("IncMD1 a=2", a_lo);
	}

	/* Scenario 1C: TRUE Direct-Monopoly Jam (direct nominal cap 48, 85% real = 40.8/day, demand 0->3 ~50/day, parallel lines wide open). */
	{
		std::vector<uint32_t> supply = {100, 10, 10, 100};
		std::vector<SimServiceLine> lines = {
			{0, 3,  48, 74,  70}, // Tight direct express: Vanilla packs to 100% nominal = 118% real -> avalanche!
			{0, 1,  80, 74,  50}, {1, 3,  80, 74,  50},
			{0, 2,  80, 74,  60}, {2, 3,  80, 74,  60},
		};
		report_header("Scenario 1C: TRUE Direct-Monopoly Bottleneck (85% effective cap -> Vanilla jams)");
		auto van  = RunMultiDaySimulation(4, supply, lines, false, 4, 0, 85);
		auto a_hi = RunMultiDaySimulation(4, supply, lines, true,  4, 0, 85);
		auto a_md = RunMultiDaySimulation(4, supply, lines, true,  4, 8, 85);
		auto a_lo = RunMultiDaySimulation(4, supply, lines, true,  4, 2, 85);
		report_row("Vanilla MCF1", van);
		report_row("IncMD1 a=t0/4 (~36)", a_hi);
		report_row("IncMD1 a=8", a_md);
		report_row("IncMD1 a=2", a_lo);
		CHECK(a_md.mean_delivery_days < van.mean_delivery_days);
		CHECK(a_md.avg_waiting_backlog < van.avg_waiting_backlog);
		CHECK(a_md.total_delivered > van.total_delivered);
	}

	/* Scenario 2A & 2B: 12-station Regional Multi-Hub Network (100% cap vs 85% effective cap). */
	{
		std::vector<uint32_t> supply = {80, 50, 60, 85, 45, 55, 90, 50, 60, 75, 45, 70};
		std::vector<SimServiceLine> lines = {
			{0, 1, 90, 74, 55}, {1, 2, 90, 74, 55}, {2, 3, 90, 74, 55}, {3, 4, 90, 74, 55},
			{4, 5, 90, 74, 55}, {5, 6, 90, 74, 55}, {6, 7, 90, 74, 55}, {7, 8, 90, 74, 55},
			{8, 9, 90, 74, 55}, {9, 10, 90, 74, 55}, {10, 11, 90, 74, 55}, {11, 0, 90, 74, 55},
			{0, 6, 75, 74, 90}, {3, 9, 75, 74, 90},
			{0, 3, 80, 74, 70}, {3, 6, 80, 74, 70}, {6, 9, 80, 74, 70}, {9, 0, 80, 74, 70},
			{1, 5, 85, 74, 85}, {2, 8, 85, 74, 95}, {4, 10, 85, 74, 95}, {7, 11, 85, 74, 85},
		};
		report_header("Scenario 2A: 12-Station Multi-Hub (100% nominal cap)");
		report_row("Vanilla MCF1",        RunMultiDaySimulation(12, supply, lines, false, 4, 0, 100));
		report_row("IncMD1 a=t0/4",       RunMultiDaySimulation(12, supply, lines, true,  4, 0, 100));
		report_row("IncMD1 a=8",          RunMultiDaySimulation(12, supply, lines, true,  4, 8, 100));
		report_row("IncMD1 a=2",          RunMultiDaySimulation(12, supply, lines, true,  4, 2, 100));

		report_header("Scenario 2B: 12-Station Multi-Hub (85% effective cap / delay jitter)");
		auto van85 = RunMultiDaySimulation(12, supply, lines, false, 4, 0, 85);
		auto hi85  = RunMultiDaySimulation(12, supply, lines, true,  4, 0, 85);
		auto md85  = RunMultiDaySimulation(12, supply, lines, true,  4, 8, 85);
		auto lo85  = RunMultiDaySimulation(12, supply, lines, true,  4, 2, 85);
		report_row("Vanilla MCF1",        van85);
		report_row("IncMD1 a=t0/4",       hi85);
		report_row("IncMD1 a=8",          md85);
		report_row("IncMD1 a=2",          lo85);
	}
}
