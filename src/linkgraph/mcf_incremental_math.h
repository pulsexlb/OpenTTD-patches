/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file mcf_incremental_math.h Deterministic integer M/D/1 queueing marginal-cost math for incremental MCF. */

#ifndef MCF_INCREMENTAL_MATH_H
#define MCF_INCREMENTAL_MATH_H

#include <algorithm>
#include <cstdint>
#include <limits>

namespace mcf_incremental {

/** Fixed-point denominator S = 2^12 = 4096 for saturation ratio r = floor(flow * S / cap). */
static constexpr uint64_t RHO_SCALE = 4096;
static constexpr uint64_t RHO_MAX = RHO_SCALE - 1;

/** Cap for individual edge marginal cost to prevent uint64_t sum overflow across multi-hop paths. */
static constexpr uint64_t MAX_EDGE_MARGINAL_COST = (1ULL << 44);

/** Cap for a_e (half-headway scale) so a_e * r * (2S - r) never overflows uint64_t. */
static constexpr uint64_t MAX_QUEUE_DELAY_SCALE = (1ULL << 30);

/**
 * Compute deterministic fixed-point M/D/1 queueing delay w(rho) = a * rho / (1 - rho).
 * Used for offline objective evaluation Z(x) = sum_e x_e * (t0_e + w_e(rho)).
 */
constexpr uint64_t ComputeMD1QueueDelay(uint64_t flow, uint64_t effective_capacity, uint64_t queue_delay_scale)
{
	if (queue_delay_scale == 0 || flow == 0) return 0;
	if (effective_capacity == 0) return MAX_EDGE_MARGINAL_COST;

	const uint64_t a = std::min(queue_delay_scale, MAX_QUEUE_DELAY_SCALE);
	const uint64_t r = (flow >= effective_capacity) ? RHO_MAX : std::min<uint64_t>(RHO_MAX, (flow * RHO_SCALE) / effective_capacity);
	const uint64_t denom = RHO_SCALE - r;
	const uint64_t penalty = (a * r) / denom;
	return std::min(penalty, MAX_EDGE_MARGINAL_COST);
}

/**
 * Compute deterministic fixed-point M/D/1 System-Optimum marginal cost:
 *   c_tilde(rho) = t0 + a * rho * (2 - rho) / (1 - rho)^2
 *
 * All operations are 64-bit unsigned integer arithmetic with floor division,
 * guaranteeing bit-identical results across x86_64, ARM64, Windows, macOS, and Linux.
 *
 * Overflow proof:
 *   r <= 4095 < 2^12
 *   2*S - r <= 8192 = 2^13
 *   r * (2*S - r) <= 4095 * 4097 = 16,777,215 < 2^24
 *   a <= 2^30  =>  a * r * (2*S - r) < 2^54 < 2^64 - 1.
 */
constexpr uint64_t ComputeMD1MarginalCost(uint64_t base_time, uint64_t flow, uint64_t effective_capacity, uint64_t queue_delay_scale)
{
	if (queue_delay_scale == 0 || flow == 0) return std::min(base_time, MAX_EDGE_MARGINAL_COST);
	if (effective_capacity == 0) return MAX_EDGE_MARGINAL_COST;

	const uint64_t a = std::min(queue_delay_scale, MAX_QUEUE_DELAY_SCALE);
	const uint64_t r = (flow >= effective_capacity) ? RHO_MAX : std::min<uint64_t>(RHO_MAX, (flow * RHO_SCALE) / effective_capacity);
	const uint64_t one_minus_r = RHO_SCALE - r;
	const uint64_t numer = a * (r * (2 * RHO_SCALE - r));
	const uint64_t denom = one_minus_r * one_minus_r;
	const uint64_t penalty = numer / denom;

	if (base_time >= MAX_EDGE_MARGINAL_COST || penalty >= MAX_EDGE_MARGINAL_COST - base_time) {
		return MAX_EDGE_MARGINAL_COST;
	}
	return base_time + penalty;
}

/**
 * Compute deterministic batch quota for a demand split across num_batches.
 * Distributes remainder deterministically to the earliest batches [0, demand % k).
 */
constexpr uint32_t ComputeBatchQuota(uint32_t total_demand, uint32_t unsatisfied_demand, uint32_t batch_index, uint32_t num_batches)
{
	if (unsatisfied_demand == 0 || num_batches == 0 || batch_index >= num_batches) return 0;
	const uint32_t base = total_demand / num_batches;
	const uint32_t extra = (batch_index < (total_demand % num_batches)) ? 1U : 0U;
	const uint32_t quota = base + extra;
	return std::min(unsatisfied_demand, quota);
}

/**
 * Deterministic workload budget check (NO wall-clock timers, preventing multiplayer desyncs).
 * Estimates total edge relaxations across k batches: k * num_nodes * num_edges.
 */
constexpr bool WithinDeterministicBudget(uint32_t num_nodes, uint32_t num_edges, uint32_t num_batches, uint64_t max_relaxation_budget)
{
	const uint64_t est_work = static_cast<uint64_t>(num_batches) * static_cast<uint64_t>(num_nodes) * static_cast<uint64_t>(num_edges);
	return est_work <= max_relaxation_budget;
}

} /* namespace mcf_incremental */

#endif /* MCF_INCREMENTAL_MATH_H */
