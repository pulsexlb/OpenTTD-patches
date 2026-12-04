/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file mcf_incremental.h Declaration of M/D/1 marginal-cost incremental MCF solver (Issue #19). */

#ifndef MCF_INCREMENTAL_H
#define MCF_INCREMENTAL_H

#include "mcf.h"
#include "mcf_incremental_math.h"

/**
 * Configuration for the incremental M/D/1 marginal-cost solver.
 */
struct MCFIncrementalConfig {
	uint32_t num_batches = 4;                     ///< Number of incremental batches k (Pareto optimum from engine benchmarks).
	uint32_t default_queue_delay_scale = 0;       ///< Fallback half-headway scale a_e in ticks when timetable headway is unavailable.
	uint64_t max_relaxation_budget = 128'000'000; ///< Deterministic workload cap; falls back to MCF1stPass if exceeded.
	uint32_t max_threads = 0;                     ///< Intra-batch worker cap: 0 = auto (up to 4), 1 = force single-threaded.
	uint32_t parallel_min_sources = 128;          ///< Minimum active source count per batch before spawning worker threads.
	bool enable_for_freight = false;              ///< Apply queueing delay to non-express freight cargoes.
};

/**
 * Effective capacity provider abstraction.
 * Separates raw link-graph edge capacity from future shared-seat / through-service capacity adjustments.
 */
struct EffectiveCapacityModel {
	static uint GetEffectiveCapacity(const LinkGraphJob::Edge &edge, uint max_saturation)
	{
		uint cap = edge.Capacity();
		if (max_saturation != UINT_MAX) {
			cap = (cap * max_saturation) / 100;
			if (cap == 0 && edge.Capacity() > 0) cap = 1;
		}
		return cap;
	}

	/**
	 * Estimate half-headway queueing scale a_e (in ticks) for an edge.
	 * Uses a fraction of the edge's base travel time as a deterministic proxy until
	 * timetable headway statistics are wired into LinkGraphJob::Edge.
	 */
	static uint64_t GetQueueDelayScale(const LinkGraphJob &job, const LinkGraphJob::Edge &edge, const MCFIncrementalConfig &cfg)
	{
		const bool express = IsLinkGraphCargoExpress(job.Cargo());
		if (!express && !cfg.enable_for_freight) return 0;
		if (cfg.default_queue_delay_scale > 0) return cfg.default_queue_delay_scale;
		/* Conservative default proxy: 25% of base travel time (minimum 1 tick) so a_e scales with link length/headway. */
		return std::max<uint64_t>(1, edge.DistanceAnno() / 4);
	}
};

/**
 * First-pass MCF replacement using deterministic k-batch incremental assignment
 * with fixed-point M/D/1 queueing marginal social costs, double-buffered read-only
 * CSR cost snapshots, optional intra-batch parallel Dijkstra, and per-batch serial
 * NodeID-ordered hard capacity truncation.
 *
 * Unsatisfied overflow demand (when total demand exceeds feasible network capacity)
 * is left untouched for MCF2ndPass to distribute proportionally across active paths.
 */
class MCFIncrementalPass : public MultiCommodityFlow {
private:
	MCFIncrementalConfig config;
	bool fell_back_to_mcf1 = false;

public:
	MCFIncrementalPass(LinkGraphJob &job, MCFIncrementalConfig config = {});

	/** Whether deterministic workload budget triggered fallback to MCF1stPass. */
	bool FellBackToMCF1() const { return this->fell_back_to_mcf1; }
};

/**
 * Runtime (non-savegame) toggle for selecting MCFIncrementalPass in LinkGraphSchedule.
 * Default is disabled so vanilla MCF1stPass behavior is preserved unless explicitly enabled.
 */
void SetIncrementalMCFEnabled(bool enabled, MCFIncrementalConfig config = {});
bool IsIncrementalMCFEnabled();
MCFIncrementalConfig GetIncrementalMCFConfig();

/**
 * LinkGraphSchedule first-pass selector dispatching either MCFIncrementalPass or MCF1stPass.
 */
class MCFFirstPassSelector : public ComponentHandler {
public:
	void Run(LinkGraphJob &job) const override;
};

#endif /* MCF_INCREMENTAL_H */
