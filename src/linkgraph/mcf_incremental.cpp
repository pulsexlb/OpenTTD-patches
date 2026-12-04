/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file mcf_incremental.cpp Implementation of M/D/1 marginal-cost incremental MCF solver (Issue #19). */

#include "../stdafx.h"
#include "mcf_incremental.h"
#include <algorithm>
#include <limits>
#include <tuple>
#include <vector>

#include "../safeguards.h"

namespace {

/**
 * Dijkstra annotation minimizing cumulative fixed-point M/D/1 marginal social cost
 * strictly over edges with remaining feasible capacity.
 */
struct MarginalQueueItem {
	uint64_t cost;
	NodeID node_id;

	bool operator>(const MarginalQueueItem &other) const
	{
		/* Min-heap order with strict deterministic NodeID tie-breaking. */
		return std::tie(this->cost, this->node_id) > std::tie(other.cost, other.node_id);
	}
};

struct MarginalNodeState {
	uint64_t cost = std::numeric_limits<uint64_t>::max();
	NodeID parent = INVALID_NODE;
	uint free_capacity = 0;
	bool settled = false;
};

/**
 * Push flow along a reconstructed shortest path using LinkGraphJob's Path arena,
 * preserving exact compatibility with FlowMapper::Run() and MCF2ndPass.
 */
uint PushIncrementalPath(LinkGraphJob &job, NodeID source, NodeID dest, const std::vector<MarginalNodeState> &states,
		uint amount, uint max_saturation)
{
	if (amount == 0 || source == dest || states[dest].parent == INVALID_NODE) return 0;

	/* Reconstruct path nodes from dest back to source. */
	std::vector<NodeID> chain;
	for (NodeID cur = dest; cur != source; cur = states[cur].parent) {
		if (cur == INVALID_NODE) return 0;
		chain.push_back(cur);
	}
	chain.push_back(source);
	std::reverse(chain.begin(), chain.end());

	/* Hard capacity truncation: never exceed effective capacity on any edge in this batch. */
	uint bottleneck = amount;
	for (size_t i = 0; i + 1 < chain.size(); ++i) {
		const LinkGraphJob::Edge &edge = job[chain[i]].GetEdgeTo(chain[i + 1]);
		const uint eff_cap = EffectiveCapacityModel::GetEffectiveCapacity(edge, max_saturation);
		if (eff_cap <= edge.Flow()) return 0;
		bottleneck = std::min(bottleneck, eff_cap - edge.Flow());
	}
	if (bottleneck == 0) return 0;

	/* Materialize Path chain in job.path_allocator and register flows for FlowMapper. */
	job.path_allocator.SetParameters(sizeof(Path), (8192 - 32) / sizeof(Path));
	Path *root = new (job.path_allocator.Allocate()) Path(source, true);
	Path *prev = root;
	for (size_t i = 1; i < chain.size(); ++i) {
		NodeID u = chain[i - 1];
		NodeID v = chain[i];
		LinkGraphJob::Edge &edge = job[u].GetEdgeTo(v);
		const uint eff_cap = EffectiveCapacityModel::GetEffectiveCapacity(edge, max_saturation);

		Path *node_path = new (job.path_allocator.Allocate()) Path(v, false);
		node_path->Fork(prev, eff_cap, static_cast<int>(eff_cap - edge.Flow()), edge.DistanceAnno());
		prev = node_path;
	}

	return prev->AddFlow(bottleneck, job, max_saturation);
}

/**
 * Fallback unconstrained shortest-path push for demands that received zero flow across all batches
 * (mirrors MCF1stPass exception so FlowMapper creates flow edges for MCF2ndPass overflow routing).
 */
uint PushUnconstrainedFallbackPath(LinkGraphJob &job, NodeID source, NodeID dest, uint amount)
{
	const uint16_t size = job.Size();
	if (amount == 0 || source == dest) return 0;

	std::vector<uint64_t> dist(size, std::numeric_limits<uint64_t>::max());
	std::vector<NodeID> parent(size, INVALID_NODE);
	std::vector<bool> settled(size, false);
	std::vector<MarginalQueueItem> heap;
	heap.reserve(size * 2);
	auto heap_comp = [](const MarginalQueueItem &a, const MarginalQueueItem &b) { return a > b; };

	dist[source] = 0;
	heap.push_back({0, source});
	while (!heap.empty()) {
		std::pop_heap(heap.begin(), heap.end(), heap_comp);
		const MarginalQueueItem top = heap.back();
		heap.pop_back();
		const NodeID u = top.node_id;
		if (settled[u]) continue;
		settled[u] = true;
		if (u == dest) break;

		for (const LinkGraphJob::Edge &edge : job[u].GetEdges()) {
			const NodeID v = edge.To();
			if (v == u || settled[v] || edge.Capacity() == 0) continue;
			const uint64_t next_cost = dist[u] + edge.DistanceAnno();
			if (next_cost < dist[v]) {
				dist[v] = next_cost;
				parent[v] = u;
				heap.push_back({next_cost, v});
				std::push_heap(heap.begin(), heap.end(), heap_comp);
			}
		}
	}

	if (parent[dest] == INVALID_NODE) return 0;

	std::vector<NodeID> chain;
	for (NodeID cur = dest; cur != source; cur = parent[cur]) {
		if (cur == INVALID_NODE) return 0;
		chain.push_back(cur);
	}
	chain.push_back(source);
	std::reverse(chain.begin(), chain.end());

	job.path_allocator.SetParameters(sizeof(Path), (8192 - 32) / sizeof(Path));
	Path *root = new (job.path_allocator.Allocate()) Path(source, true);
	Path *prev = root;
	for (size_t i = 1; i < chain.size(); ++i) {
		NodeID u = chain[i - 1];
		NodeID v = chain[i];
		LinkGraphJob::Edge &edge = job[u].GetEdgeTo(v);
		Path *node_path = new (job.path_allocator.Allocate()) Path(v, false);
		node_path->Fork(prev, edge.Capacity(), static_cast<int>(edge.Capacity()) - static_cast<int>(edge.Flow()), edge.DistanceAnno());
		prev = node_path;
	}

	return prev->AddFlow(amount, job, UINT_MAX);
}

static bool _incremental_mcf_enabled = false;
static MCFIncrementalConfig _incremental_mcf_config{};

} /* namespace */

void SetIncrementalMCFEnabled(bool enabled, MCFIncrementalConfig config)
{
	_incremental_mcf_enabled = enabled;
	_incremental_mcf_config = config;
}

bool IsIncrementalMCFEnabled()
{
	return _incremental_mcf_enabled;
}

MCFIncrementalConfig GetIncrementalMCFConfig()
{
	return _incremental_mcf_config;
}

void MCFFirstPassSelector::Run(LinkGraphJob &job) const
{
	if (_incremental_mcf_enabled) {
		MCFIncrementalPass pass(job, _incremental_mcf_config);
	} else {
		MCF1stPass pass(job);
	}
}

MCFIncrementalPass::MCFIncrementalPass(LinkGraphJob &job, MCFIncrementalConfig cfg) :
	MultiCommodityFlow(job),
	config(cfg)
{
	const uint16_t size = job.Size();
	if (size < 2) return;

	const uint32_t num_batches = std::max<uint32_t>(1, this->config.num_batches);

	/* Count total edges deterministically for workload budget check. */
	uint32_t total_edges = 0;
	for (NodeID u = 0; u < size; ++u) {
		total_edges += static_cast<uint32_t>(job[u].GetEdges().size());
	}

	if (!mcf_incremental::WithinDeterministicBudget(size, total_edges, num_batches, this->config.max_relaxation_budget)) {
		/* Deterministic fallback to vanilla MCF1stPass when component exceeds budget. */
		this->fell_back_to_mcf1 = true;
		MCF1stPass fallback(job);
		return;
	}

	/* Precompute per-edge queue delay scale a_e and effective capacity cache. */
	std::vector<MarginalNodeState> states(size);
	std::vector<MarginalQueueItem> heap;
	heap.reserve(size * 2);

	auto heap_comp = [](const MarginalQueueItem &a, const MarginalQueueItem &b) {
		return a > b;
	};

	for (uint32_t batch = 0; batch < num_batches && !job.IsJobAborted(); ++batch) {
		bool any_unsatisfied = false;

		/* Strict ascending NodeID traversal for cross-platform determinism. */
		for (NodeID source = 0; source < size; ++source) {
			auto demands = job[source].GetDemandAnnotations();
			bool source_has_demand = false;
			for (const auto &anno : demands) {
				if (anno.unsatisfied_demand > 0) {
					source_has_demand = true;
					break;
				}
			}
			if (!source_has_demand) continue;
			any_unsatisfied = true;

			/* Single-source Dijkstra on current M/D/1 marginal cost graph (feasible edges only). */
			for (NodeID i = 0; i < size; ++i) {
				states[i] = MarginalNodeState{};
			}
			states[source].cost = 0;
			states[source].free_capacity = UINT_MAX;

			heap.clear();
			heap.push_back({0, source});

			while (!heap.empty()) {
				std::pop_heap(heap.begin(), heap.end(), heap_comp);
				const MarginalQueueItem top = heap.back();
				heap.pop_back();

				const NodeID u = top.node_id;
				if (states[u].settled) continue;
				states[u].settled = true;

				for (const LinkGraphJob::Edge &edge : job[u].GetEdges()) {
					const NodeID v = edge.To();
					if (v == u || states[v].settled) continue;

					const uint eff_cap = EffectiveCapacityModel::GetEffectiveCapacity(edge, this->max_saturation);
					if (eff_cap <= edge.Flow()) continue; /* Hard capacity feasibility filter. */

					const uint64_t a_e = EffectiveCapacityModel::GetQueueDelayScale(job, edge, this->config);
					const uint64_t edge_cost = mcf_incremental::ComputeMD1MarginalCost(
							edge.DistanceAnno(), edge.Flow(), eff_cap, a_e);
					const uint64_t next_cost = states[u].cost + edge_cost;

					if (next_cost < states[v].cost) {
						states[v].cost = next_cost;
						states[v].parent = u;
						states[v].free_capacity = std::min(states[u].free_capacity, eff_cap - edge.Flow());
						heap.push_back({next_cost, v});
						std::push_heap(heap.begin(), heap.end(), heap_comp);
					}
				}
			}

			/* Push this batch's quota along shortest marginal-cost paths. */
			for (LinkGraphJob::DemandAnnotation &anno : demands) {
				if (anno.unsatisfied_demand == 0) continue;
				if (states[anno.dest].parent == INVALID_NODE) continue;

				const uint32_t quota = mcf_incremental::ComputeBatchQuota(
						anno.demand, anno.unsatisfied_demand, batch, num_batches);
				if (quota == 0) continue;

				const uint pushed = PushIncrementalPath(job, source, anno.dest, states, quota, this->max_saturation);
				if (pushed > 0) {
					dbg_assert(pushed <= anno.unsatisfied_demand);
					anno.unsatisfied_demand -= pushed;
				}
			}
		}

		if (!any_unsatisfied) break;
	}

	/* Ensure demands that received zero flow across all batches still seed one path
	 * so FlowMapper creates flow edges for MCF2ndPass overflow distribution. */
	if (!job.IsJobAborted()) {
		for (NodeID source = 0; source < size; ++source) {
			for (LinkGraphJob::DemandAnnotation &anno : job[source].GetDemandAnnotations()) {
				if (anno.unsatisfied_demand == anno.demand && anno.demand > 0) {
					const uint seed_amount = std::max<uint>(1, anno.demand / num_batches);
					const uint pushed = PushUnconstrainedFallbackPath(job, source, anno.dest, seed_amount);
					if (pushed > 0) {
						dbg_assert(pushed <= anno.unsatisfied_demand);
						anno.unsatisfied_demand -= pushed;
					}
				}
			}
		}

		/* Summarize parallel paths from multiple batches and eliminate any same-origin flow cycles
		 * before FlowMapper and MCF2ndPass run. */
		while (this->EliminateCycles() && !job.IsJobAborted()) {}
	}
}
