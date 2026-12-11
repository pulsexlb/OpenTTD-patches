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
#include <mutex>
#include <system_error>
#include <thread>
#include <tuple>
#include <vector>

#include "../safeguards.h"

namespace {

static constexpr uint64_t INF_COST = std::numeric_limits<uint64_t>::max();

/**
 * Priority queue entry for Dijkstra with strict deterministic NodeID tie-breaking.
 */
struct MarginalQueueItem {
	uint64_t cost;
	NodeID node_id;

	bool operator>(const MarginalQueueItem &other) const
	{
		return std::tie(this->cost, this->node_id) > std::tie(other.cost, other.node_id);
	}
};

/**
 * Compact, cache-friendly CSR representation of the LinkGraphJob edges.
 * Static topology and capacity/delay parameters are built once per job;
 * only edge_cost[] is flushed once per incremental batch (double-buffering).
 * An infeasible (saturated) edge is encoded as edge_cost[ei] == INF_COST.
 */
struct ReadOnlyCostGraph {
	uint16_t num_nodes = 0;
	std::vector<uint32_t> row_offset;
	std::vector<NodeID> edge_to;
	std::vector<uint32_t> edge_base_time;
	std::vector<uint32_t> edge_eff_cap;
	std::vector<uint64_t> edge_queue_scale;
	std::vector<LinkGraphJob::Edge *> edge_ptr;
	std::vector<uint64_t> edge_cost; ///< Flushed once per batch; INF_COST if flow >= eff_cap.

	void Build(LinkGraphJob &job, uint max_saturation, const MCFIncrementalConfig &cfg)
	{
		this->num_nodes = job.Size();
		this->row_offset.resize(static_cast<size_t>(this->num_nodes) + 1);

		uint32_t total_edges = 0;
		for (NodeID u = 0; u < this->num_nodes; ++u) {
			this->row_offset[u] = total_edges;
			for (const LinkGraphJob::Edge &edge : job[u].GetEdges()) {
				if (edge.To() != u) total_edges++;
			}
		}
		this->row_offset[this->num_nodes] = total_edges;

		this->edge_to.resize(total_edges);
		this->edge_base_time.resize(total_edges);
		this->edge_eff_cap.resize(total_edges);
		this->edge_queue_scale.resize(total_edges);
		this->edge_ptr.resize(total_edges);
		this->edge_cost.resize(total_edges);

		uint32_t idx = 0;
		for (NodeID u = 0; u < this->num_nodes; ++u) {
			for (LinkGraphJob::Edge &edge : job[u].GetEdges()) {
				if (edge.To() == u) continue;
				this->edge_to[idx] = edge.To();
				this->edge_base_time[idx] = edge.DistanceAnno();
				this->edge_eff_cap[idx] = EffectiveCapacityModel::GetEffectiveCapacity(edge, max_saturation);
				this->edge_queue_scale[idx] = EffectiveCapacityModel::GetQueueDelayScale(job, edge, cfg);
				this->edge_ptr[idx] = &edge;
				idx++;
			}
		}
	}

	uint32_t EdgeCount() const { return static_cast<uint32_t>(this->edge_to.size()); }

	/**
	 * Flush all edge marginal costs once at the start of a batch.
	 * Eliminates O(|V|) redundant 64-bit divisions inside Dijkstra's inner loop
	 * and guarantees every source in the batch sees the exact same cost snapshot.
	 */
	void FlushBatchCosts()
	{
		const size_t n = this->edge_to.size();
		for (size_t i = 0; i < n; ++i) {
			const uint32_t eff_cap = this->edge_eff_cap[i];
			const uint32_t flow = this->edge_ptr[i]->Flow();
			if (flow >= eff_cap) {
				this->edge_cost[i] = INF_COST;
			} else {
				this->edge_cost[i] = mcf_incremental::ComputeMD1MarginalCost(
						this->edge_base_time[i], flow, eff_cap, this->edge_queue_scale[i]);
			}
		}
	}
};

/**
 * Run single-source Dijkstra on the read-only CSR marginal cost snapshot.
 * Writes parent pointers solely into out_parent[0..num_nodes-1] (completely thread-safe).
 */
void RunReadOnlyDijkstra(const ReadOnlyCostGraph &graph, NodeID source, NodeID *out_parent,
		std::vector<uint64_t> &dist, std::vector<MarginalQueueItem> &heap)
{
	const uint16_t size = graph.num_nodes;
	std::fill(dist.begin(), dist.end(), INF_COST);
	std::fill(out_parent, out_parent + size, INVALID_NODE);

	auto heap_comp = [](const MarginalQueueItem &a, const MarginalQueueItem &b) {
		return a > b;
	};

	dist[source] = 0;
	heap.clear();
	heap.push_back({0, source});

	const uint32_t *row_offset = graph.row_offset.data();
	const NodeID *edge_to = graph.edge_to.data();
	const uint64_t *edge_cost = graph.edge_cost.data();

	while (!heap.empty()) {
		std::pop_heap(heap.begin(), heap.end(), heap_comp);
		const MarginalQueueItem top = heap.back();
		heap.pop_back();

		const NodeID u = top.node_id;
		const uint64_t u_cost = top.cost;
		if (u_cost > dist[u]) continue;

		const uint32_t begin_e = row_offset[u];
		const uint32_t end_e = row_offset[u + 1];
		for (uint32_t ei = begin_e; ei < end_e; ++ei) {
			const uint64_t mc = edge_cost[ei];
			if (mc == INF_COST) continue; /* Hard capacity feasibility filter. */

			const NodeID v = edge_to[ei];
			const uint64_t next_cost = u_cost + mc;
			if (next_cost < dist[v]) {
				dist[v] = next_cost;
				out_parent[v] = u;
				heap.push_back({next_cost, v});
				std::push_heap(heap.begin(), heap.end(), heap_comp);
			}
		}
	}
}

/**
 * Push flow along a reconstructed shortest path from the parent buffer using
 * LinkGraphJob's Path arena, enforcing strict hard capacity truncation.
 * Must run serially in ascending NodeID order to guarantee determinism.
 */
uint PushIncrementalPathFromParent(LinkGraphJob &job, NodeID source, NodeID dest, const NodeID *parent_row,
		uint amount, uint max_saturation, std::vector<NodeID> &chain_scratch)
{
	if (amount == 0 || source == dest || parent_row[dest] == INVALID_NODE) return 0;

	chain_scratch.clear();
	for (NodeID cur = dest; cur != source; cur = parent_row[cur]) {
		if (cur == INVALID_NODE) return 0;
		chain_scratch.push_back(cur);
	}
	chain_scratch.push_back(source);
	std::reverse(chain_scratch.begin(), chain_scratch.end());

	/* Hard capacity truncation against live merged flows: never exceed eff_cap. */
	uint bottleneck = amount;
	for (size_t i = 0; i + 1 < chain_scratch.size(); ++i) {
		const LinkGraphJob::Edge &edge = job[chain_scratch[i]].GetEdgeTo(chain_scratch[i + 1]);
		const uint eff_cap = EffectiveCapacityModel::GetEffectiveCapacity(edge, max_saturation);
		if (eff_cap <= edge.Flow()) return 0;
		bottleneck = std::min(bottleneck, eff_cap - edge.Flow());
	}
	if (bottleneck == 0) return 0;

	job.path_allocator.SetParameters(sizeof(Path), (8192 - 32) / sizeof(Path));
	Path *root = new (job.path_allocator.Allocate()) Path(source, true);
	Path *prev = root;
	for (size_t i = 1; i < chain_scratch.size(); ++i) {
		NodeID u = chain_scratch[i - 1];
		NodeID v = chain_scratch[i];
		LinkGraphJob::Edge &edge = job[u].GetEdgeTo(v);
		const uint eff_cap = EffectiveCapacityModel::GetEffectiveCapacity(edge, max_saturation);

		Path *node_path = new (job.path_allocator.Allocate()) Path(v, false);
		node_path->Fork(prev, eff_cap, static_cast<int>(eff_cap - edge.Flow()), edge.DistanceAnno());
		prev = node_path;
	}

	return prev->AddFlow(bottleneck, job, max_saturation);
}

/**
 * Compute unconstrained shortest-path tree once per source for seeding demands that received
 * zero flow across all batches (mirrors MCF1stPass exception so FlowMapper creates flow edges
 * for MCF2ndPass overflow routing).
 */
void RunUnconstrainedDijkstra(const ReadOnlyCostGraph &graph, NodeID source, std::vector<NodeID> &out_parent,
		std::vector<uint64_t> &dist, std::vector<MarginalQueueItem> &heap)
{
	std::fill(dist.begin(), dist.end(), INF_COST);
	std::fill(out_parent.begin(), out_parent.end(), INVALID_NODE);
	auto heap_comp = [](const MarginalQueueItem &a, const MarginalQueueItem &b) { return a > b; };

	dist[source] = 0;
	heap.clear();
	heap.push_back({0, source});

	const uint32_t *row_offset = graph.row_offset.data();
	const NodeID *edge_to = graph.edge_to.data();
	const uint32_t *edge_base = graph.edge_base_time.data();
	const uint32_t *edge_cap = graph.edge_eff_cap.data();

	while (!heap.empty()) {
		std::pop_heap(heap.begin(), heap.end(), heap_comp);
		const MarginalQueueItem top = heap.back();
		heap.pop_back();
		const NodeID u = top.node_id;
		if (top.cost > dist[u]) continue;

		for (uint32_t ei = row_offset[u], ee = row_offset[u + 1]; ei < ee; ++ei) {
			if (edge_cap[ei] == 0) continue;
			const NodeID v = edge_to[ei];
			const uint64_t next_cost = top.cost + edge_base[ei];
			if (next_cost < dist[v]) {
				dist[v] = next_cost;
				out_parent[v] = u;
				heap.push_back({next_cost, v});
				std::push_heap(heap.begin(), heap.end(), heap_comp);
			}
		}
	}
}

uint PushUnconstrainedFromParent(LinkGraphJob &job, NodeID source, NodeID dest, const std::vector<NodeID> &parent,
		uint amount, std::vector<NodeID> &chain_scratch)
{
	if (amount == 0 || source == dest || parent[dest] == INVALID_NODE) return 0;

	chain_scratch.clear();
	for (NodeID cur = dest; cur != source; cur = parent[cur]) {
		if (cur == INVALID_NODE) return 0;
		chain_scratch.push_back(cur);
	}
	chain_scratch.push_back(source);
	std::reverse(chain_scratch.begin(), chain_scratch.end());

	job.path_allocator.SetParameters(sizeof(Path), (8192 - 32) / sizeof(Path));
	Path *root = new (job.path_allocator.Allocate()) Path(source, true);
	Path *prev = root;
	for (size_t i = 1; i < chain_scratch.size(); ++i) {
		NodeID u = chain_scratch[i - 1];
		NodeID v = chain_scratch[i];
		LinkGraphJob::Edge &edge = job[u].GetEdgeTo(v);
		Path *node_path = new (job.path_allocator.Allocate()) Path(v, false);
		node_path->Fork(prev, edge.Capacity(), static_cast<int>(edge.Capacity()) - static_cast<int>(edge.Flow()), edge.DistanceAnno());
		prev = node_path;
	}

	return prev->AddFlow(amount, job, UINT_MAX);
}

uint32_t ResolveWorkerCount(size_t active_sources, const MCFIncrementalConfig &cfg)
{
#if defined(__EMSCRIPTEN__)
	(void)active_sources;
	(void)cfg;
	return 1;
#else
	if (cfg.max_threads == 1 || active_sources < cfg.parallel_min_sources || active_sources < 2) {
		return 1;
	}
	uint32_t workers = cfg.max_threads;
	if (workers == 0) {
		const uint32_t hw = std::thread::hardware_concurrency();
		workers = std::clamp<uint32_t>(hw / 2, 1U, 4U);
	}
	return static_cast<uint32_t>(std::min<size_t>(workers, active_sources));
#endif
}

static std::mutex _incremental_mcf_mutex;
static bool _incremental_mcf_enabled = false;
static MCFIncrementalConfig _incremental_mcf_config{};

} /* namespace */

void SetIncrementalMCFEnabled(bool enabled, MCFIncrementalConfig config)
{
	std::lock_guard<std::mutex> lock(_incremental_mcf_mutex);
	_incremental_mcf_enabled = enabled;
	_incremental_mcf_config = config;
}

bool IsIncrementalMCFEnabled()
{
	std::lock_guard<std::mutex> lock(_incremental_mcf_mutex);
	return _incremental_mcf_enabled;
}

MCFIncrementalConfig GetIncrementalMCFConfig()
{
	std::lock_guard<std::mutex> lock(_incremental_mcf_mutex);
	return _incremental_mcf_config;
}

void MCFFirstPassSelector::Run(LinkGraphJob &job) const
{
	bool enabled = false;
	MCFIncrementalConfig cfg{};
	{
		std::lock_guard<std::mutex> lock(_incremental_mcf_mutex);
		enabled = _incremental_mcf_enabled;
		cfg = _incremental_mcf_config;
	}
	if (enabled) {
		MCFIncrementalPass pass(job, cfg);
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

	/* Build compact static CSR topology once. */
	ReadOnlyCostGraph graph;
	graph.Build(job, this->max_saturation, this->config);

	if (!mcf_incremental::WithinDeterministicBudget(size, graph.EdgeCount(), num_batches, this->config.max_relaxation_budget)) {
		/* Deterministic fallback to vanilla MCF1stPass when component exceeds budget. */
		this->fell_back_to_mcf1 = true;
		MCF1stPass fallback(job);
		return;
	}

	std::vector<NodeID> active_sources;
	active_sources.reserve(size);

	/* Double-buffer parent matrix: parents[slot * size + node] stores shortest-path tree for active_sources[slot]. */
	std::vector<NodeID> parents;
	std::vector<NodeID> chain_scratch;
	chain_scratch.reserve(size);

	/* Reusable scratch buffers for single-thread / main worker thread. */
	std::vector<uint64_t> main_dist(size);
	std::vector<MarginalQueueItem> main_heap;
	main_heap.reserve(static_cast<size_t>(size) * 2);

	for (uint32_t batch = 0; batch < num_batches && !job.IsJobAborted(); ++batch) {
		/* Collect active sources in strict ascending NodeID order. */
		active_sources.clear();
		for (NodeID source = 0; source < size; ++source) {
			for (const auto &anno : job[source].GetDemandAnnotations()) {
				if (anno.unsatisfied_demand > 0) {
					active_sources.push_back(source);
					break;
				}
			}
		}
		if (active_sources.empty()) break;

		/* Step 1 (Optimization 2): Flush batch-static read-only marginal cost snapshot once. */
		graph.FlushBatchCosts();

		/* Step 2 (Optimization 1): Compute shortest-path parent trees (lock-free parallel or single-thread). */
		const size_t num_active = active_sources.size();
		parents.resize(num_active * size);
		const uint32_t num_workers = ResolveWorkerCount(num_active, this->config);

		if (num_workers == 1) {
			for (size_t slot = 0; slot < num_active && !job.IsJobAborted(); ++slot) {
				RunReadOnlyDijkstra(graph, active_sources[slot], parents.data() + slot * size, main_dist, main_heap);
			}
		} else {
			std::vector<std::thread> workers;
			workers.reserve(num_workers - 1);
			struct ThreadJoinGuard {
				std::vector<std::thread> &threads;
				~ThreadJoinGuard()
				{
					for (std::thread &t : this->threads) {
						if (t.joinable()) t.join();
					}
				}
			} join_guard{workers};

			auto run_slice = [&](size_t begin_slot, size_t end_slot, std::vector<uint64_t> &dist_buf, std::vector<MarginalQueueItem> &heap_buf) {
				for (size_t slot = begin_slot; slot < end_slot && !job.IsJobAborted(); ++slot) {
					RunReadOnlyDijkstra(graph, active_sources[slot], parents.data() + slot * size, dist_buf, heap_buf);
				}
			};

			const size_t chunk = (num_active + num_workers - 1) / num_workers;
			size_t inline_tail_begin = num_active;
			for (uint32_t w = 1; w < num_workers; ++w) {
				const size_t begin_slot = w * chunk;
				if (begin_slot >= num_active) break;
				const size_t end_slot = std::min(num_active, begin_slot + chunk);
				try {
					workers.emplace_back([&, begin_slot, end_slot, size]() {
						std::vector<uint64_t> local_dist(size);
						std::vector<MarginalQueueItem> local_heap;
						local_heap.reserve(static_cast<size_t>(size) * 2);
						run_slice(begin_slot, end_slot, local_dist, local_heap);
					});
				} catch (const std::system_error &) {
					inline_tail_begin = begin_slot;
					break;
				}
			}

			/* Main thread processes slice 0, plus any tail slices if worker creation failed. */
			run_slice(0, std::min(num_active, chunk), main_dist, main_heap);
			if (inline_tail_begin < num_active) {
				run_slice(inline_tail_begin, num_active, main_dist, main_heap);
			}
		}

		if (job.IsJobAborted()) break;

		/* Step 3 (Serial deterministic merge): Push batch quotas in strict ascending NodeID order
		 * with hard capacity truncation against live edge flows. */
		for (size_t slot = 0; slot < num_active; ++slot) {
			const NodeID source = active_sources[slot];
			const NodeID *parent_row = parents.data() + slot * size;

			for (LinkGraphJob::DemandAnnotation &anno : job[source].GetDemandAnnotations()) {
				if (anno.unsatisfied_demand == 0) continue;
				if (parent_row[anno.dest] == INVALID_NODE) continue;

				const uint32_t quota = mcf_incremental::ComputeBatchQuota(
						anno.demand, anno.unsatisfied_demand, batch, num_batches);
				if (quota == 0) continue;

				const uint pushed = PushIncrementalPathFromParent(
						job, source, anno.dest, parent_row, quota, this->max_saturation, chain_scratch);
				if (pushed > 0) {
					dbg_assert(pushed <= anno.unsatisfied_demand);
					anno.unsatisfied_demand -= pushed;
				}
			}
		}
	}

	/* Ensure demands that received zero flow across all batches still seed one path
	 * so FlowMapper creates flow edges for MCF2ndPass overflow distribution.
	 * Runs at most one unconstrained SSSP per source that actually has zero-flow demands. */
	if (!job.IsJobAborted()) {
		std::vector<NodeID> fb_parent(size);
		for (NodeID source = 0; source < size; ++source) {
			bool need_seed = false;
			for (const LinkGraphJob::DemandAnnotation &anno : job[source].GetDemandAnnotations()) {
				if (anno.unsatisfied_demand == anno.demand && anno.demand > 0) {
					need_seed = true;
					break;
				}
			}
			if (!need_seed) continue;

			RunUnconstrainedDijkstra(graph, source, fb_parent, main_dist, main_heap);
			for (LinkGraphJob::DemandAnnotation &anno : job[source].GetDemandAnnotations()) {
				if (anno.unsatisfied_demand == anno.demand && anno.demand > 0) {
					const uint seed_amount = std::max<uint>(1, anno.demand / num_batches);
					const uint pushed = PushUnconstrainedFromParent(job, source, anno.dest, fb_parent, seed_amount, chain_scratch);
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
