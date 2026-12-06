/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file passenger_query_topology.cpp Time-independent structural topology over private query snapshots. */
#include "stdafx.h"
#include "passenger_query_topology.h"

#include "core/bitmath_func.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <set>
#include <utility>

#include "safeguards.h"

namespace {

using Snapshot = PassengerQuerySnapshot;
using Action = Snapshot::Action;

/** One directed stop visit of a carrier, projected from the snapshot orders. */
struct Occurrence {
	StationID station;
	uint raw; ///< Raw order index in the plan.
	bool board, alight, deliver, must_leave, external;
	std::vector<uint> succ_raw; ///< Raw order indices of the calls that can follow this stop, filled during projection.
	std::vector<uint> succ; ///< Occurrence indices of the following stops, resolved after projection.
};

struct CarrierTopology {
	std::vector<Occurrence> stops;
	uint current_stop = UINT_MAX; ///< Stop captured at the carrier's present position, if any.
	bool finite = false; ///< Projection is a bounded prefix (rejoin, returns home or finite horizon).
	bool failed = false; ///< Structural failure or ambiguity; the mask must not prune this carrier.
	bool ambiguous = false; ///< An unknown conditional branch lies on the executed projection.
	std::vector<char> cyclic; ///< Per stop, whether the visit lies on a verified recurring cycle.
};

/** Whether the carrier may board passengers at the station at all (terminal existence and exclusivity). */
bool TerminalAllows(const Snapshot &snapshot, const Snapshot::Carrier &carrier, StationID station)
{
	if (station == StationID::Invalid()) return false;
	const auto terminal = snapshot.terminals.find(station);
	if (terminal == snapshot.terminals.end()) return false;
	return terminal->second.exclusive == CompanyID::Invalid() || terminal->second.exclusive == carrier.owner;
}

/** The arms a raw order can continue to. Unconditional jumps follow their
 * target only; unknown conditions keep both the fallthrough and the target. */
std::vector<uint> OrderArms(const Snapshot::Plan &plan, uint raw)
{
	const uint count = static_cast<uint>(plan.orders.size());
	const auto &step = plan.orders[raw];
	if (step.action == Action::Branch) {
		const bool valid = step.branch < count && step.branch != raw;
		if (step.unconditional) {
			if (valid) return {step.branch};
		} else {
			std::vector<uint> arms{(raw + 1) % count};
			if (valid) arms.push_back(step.branch);
			return arms;
		}
	}
	return {(raw + 1) % count};
}

/** The next passenger calls reachable from a raw order, without timing.
 * Nested branches are expanded on both arms; the result is memoized per plan. */
struct RawTransitions {
	std::vector<uint> calls; ///< Raw indices of the next station calls on any arm.
	bool conditional = false; ///< An unknown conditional branch lies between this call and the next ones.
	bool stop = false; ///< An arm runs into a stop action and cannot continue.
};

class PlanTransitions {
public:
	PlanTransitions(const Snapshot::Plan &plan) : plan(plan), cache(plan.orders.size()), finite_cache(plan.orders.size()) { }

	const RawTransitions &Get(uint raw, bool finite)
	{
		auto &slot = (finite ? this->finite_cache : this->cache)[raw];
		if (!slot) {
			RawTransitions t;
			const uint count = static_cast<uint>(this->plan.orders.size());
			std::set<uint> seen;
			std::deque<uint> frontier;
			auto push = [&](uint from, uint to) {
				if (finite && to <= from) return;
				if (seen.insert(to).second) frontier.push_back(to);
			};
			for (uint arm : OrderArms(this->plan, raw)) push(raw, arm);
			while (!frontier.empty()) {
				const uint r = frontier.front();
				frontier.pop_front();
				const auto &step = this->plan.orders[r];
				if (step.action == Action::Stop) {
					t.stop = true;
					continue;
				}
				if (step.action == Action::Branch) {
					t.conditional |= !step.unconditional;
					for (uint arm : OrderArms(this->plan, r)) push(r, arm);
					continue;
				}
				if (step.action == Action::Move && step.station != StationID::Invalid()) {
					t.calls.push_back(r);
					continue;
				}
				push(r, (r + 1) % count);
			}
			slot = std::move(t);
		}
		return *slot;
	}

private:
	const Snapshot::Plan &plan;
	std::vector<std::optional<RawTransitions>> cache, finite_cache;
};

/** Project the stop order without timetable or shunting predictions. Both
 * arms of unknown conditionals are kept as candidate continuations. */
CarrierTopology WalkCarrier(const Snapshot &snapshot, const Snapshot::Carrier &carrier, PlanTransitions &transitions, const std::atomic<bool> &cancelled)
{
	CarrierTopology result;
	if (carrier.plan >= snapshot.plans.size()) { result.failed = true; return result; }
	const auto &plan = snapshot.plans[carrier.plan];
	const uint count = static_cast<uint>(plan.orders.size());
	if (count == 0) return result;
	if (carrier.current >= count) { result.failed = true; return result; }
	/* The parent can continue after executing another plan. Its own boardings
	 * are still usable, but the extra calls are not represented in this graph. */
	result.failed = std::ranges::any_of(plan.orders, [](const auto &step) { return step.action == Action::Execute; });
	result.finite = carrier.returns_home;

	std::map<uint, uint> occurrence_of;
	std::vector<char> enqueued(count, 0);
	std::deque<uint> pending;
	auto enqueue = [&](uint raw) {
		if (!enqueued[raw]) {
			enqueued[raw] = 1;
			pending.push_back(raw);
		}
	};
	enqueue(carrier.current);

	while (!pending.empty()) {
		if (cancelled.load(std::memory_order_relaxed)) { result.failed = true; return result; }
		const uint raw = pending.front();
		pending.pop_front();
		const auto &step = plan.orders[raw];
		if (step.action == Action::Stop) {
			result.failed = true;
			continue;
		}
		const bool is_call = step.action == Action::Move && step.station != StationID::Invalid();
		uint occ = UINT_MAX;
		if (is_call) {
			auto [it, fresh] = occurrence_of.insert({raw, UINT_MAX});
			if (!fresh) continue; // This call already has its occurrence and arms.
			const auto terminal = snapshot.terminals.find(step.station);
			if (terminal == snapshot.terminals.end()) {
				result.failed = true;
				continue;
			}
			const bool exclusive_ok = terminal->second.exclusive == CompanyID::Invalid() || terminal->second.exclusive == carrier.owner;
			result.stops.push_back({step.station, raw, step.board && exclusive_ok, step.alight, step.deliver, step.must_leave, terminal->second.external, {}, {}});
			occ = static_cast<uint>(result.stops.size() - 1);
			it->second = occ;
			if (raw == carrier.current) result.current_stop = occ;
		} else if (step.action == Action::Branch) {
			/* Only the current order reaches here directly; nested branches are
			 * handled during call resolution. */
			result.ambiguous |= !step.unconditional;
		}
		const auto &next = transitions.Get(raw, result.finite);
		result.failed |= next.stop;
		result.ambiguous |= next.conditional;
		for (uint call : next.calls) {
			if (occ != UINT_MAX) result.stops[occ].succ_raw.push_back(call);
			enqueue(call);
		}
	}

	for (auto &stop : result.stops) {
		for (uint raw : stop.succ_raw) {
			const auto it = occurrence_of.find(raw);
			if (it != occurrence_of.end() && it->second != UINT_MAX) stop.succ.push_back(it->second);
		}
	}

	/* Mark the stops on a verified recurring cycle. */
	const size_t total = result.stops.size();
	result.cyclic.assign(total, 0);
	if (total != 0) {
		std::vector<int> index(total, -1), low(total, 0);
		std::vector<uint> stack;
		std::vector<char> on_stack(total, 0);
		int counter = 0;
		struct Frame { uint v; size_t child; };
		for (size_t root = 0; root < total; ++root) {
			if (index[root] != -1) continue;
			std::vector<Frame> frames{{static_cast<uint>(root), 0}};
			index[root] = low[root] = counter++;
			stack.push_back(static_cast<uint>(root));
			on_stack[root] = 1;
			while (!frames.empty()) {
				Frame &frame = frames.back();
				if (frame.child < result.stops[frame.v].succ.size()) {
					const uint w = result.stops[frame.v].succ[frame.child++];
					if (index[w] == -1) {
						index[w] = low[w] = counter++;
						stack.push_back(w);
						on_stack[w] = 1;
						frames.push_back({w, 0});
					} else if (on_stack[w]) {
						low[frame.v] = std::min(low[frame.v], index[w]);
					}
					continue;
				}
				if (low[frame.v] == index[frame.v]) {
					std::vector<uint> members;
					bool self_loop = false;
					for (;;) {
						const uint member = stack.back();
						stack.pop_back();
						on_stack[member] = 0;
						members.push_back(member);
						const auto &stop = result.stops[member];
						self_loop |= std::find(stop.succ.begin(), stop.succ.end(), member) != stop.succ.end();
						if (member == frame.v) break;
					}
					if (members.size() > 1 || self_loop) {
						for (uint member : members) result.cyclic[member] = 1;
					}
				}
				const uint done = frame.v;
				frames.pop_back();
				if (!frames.empty()) low[frames.back().v] = std::min(low[frames.back().v], low[done]);
			}
		}
	}

	if (result.ambiguous) result.failed = true;

	/* The current platform may already be closed. Later visits to the same
	 * order can still board if the stop is part of a verified recurring cycle. */
	if (result.current_stop != UINT_MAX && !result.cyclic[result.current_stop] && carrier.loading_here && !carrier.allow_current_boarding) {
		result.stops[result.current_stop].board = false;
	}
	return result;
}

enum class NodeKind : uint8_t { Station, Departure, Arrival };

struct Node {
	NodeKind kind;
	StationID station = StationID::Invalid();
	size_t carrier = 0;
	uint stop = 0;
};

struct Edge {
	uint to;
	uint cost;
};

/** Stop-occurrence graph shared by all carriers of the snapshot. */
struct Graph {
	std::vector<Node> nodes;
	std::vector<std::vector<Edge>> adj, radj;
	std::map<StationID, uint> stations;

	uint Station(StationID id)
	{
		auto it = this->stations.find(id);
		if (it != this->stations.end()) return it->second;
		const uint index = static_cast<uint>(this->nodes.size());
		this->nodes.push_back({NodeKind::Station, id, 0, 0});
		this->adj.emplace_back();
		this->radj.emplace_back();
		this->stations.emplace(id, index);
		return index;
	}

	uint Add(Node node)
	{
		const uint index = static_cast<uint>(this->nodes.size());
		this->nodes.push_back(node);
		this->adj.emplace_back();
		this->radj.emplace_back();
		return index;
	}

	void Link(uint from, uint to, uint cost)
	{
		this->adj[from].push_back({to, cost});
		this->radj[to].push_back({from, cost});
	}
};

/** 0-1 shortest ride distances from the source over the given direction.
 * Ignoring previous carriers here gives an optimistic bound for pruning. */
std::vector<uint> ZeroOneDistances(const Graph &graph, uint source, const std::atomic<bool> &cancelled, bool reverse)
{
	std::vector<uint> dist(graph.nodes.size(), PassengerQueryTopology::Unreachable);
	const auto &edges = reverse ? graph.radj : graph.adj;
	std::deque<uint> queue;
	dist[source] = 0;
	queue.push_back(source);
	uint checks = 0;
	while (!queue.empty()) {
		if (++checks % 256 == 0 && cancelled.load(std::memory_order_relaxed)) return {};
		const uint u = queue.front();
		queue.pop_front();
		for (const Edge &edge : edges[u]) {
			const uint candidate = dist[u] + edge.cost;
			if (candidate >= dist[edge.to]) continue;
			dist[edge.to] = candidate;
			if (edge.cost == 0) queue.push_front(edge.to); else queue.push_back(edge.to);
		}
	}
	return dist;
}

/** Find a real transfer path. At a station, two arrivals on different
 * carriers suffice: each next departure excludes only its own carrier. */
std::vector<uint> FindFallbackPath(const Graph &graph, uint source, uint target, const std::vector<uint> &remaining, const std::atomic<bool> &cancelled)
{
	struct Label { uint node, previous, rides; size_t carrier; };
	std::vector<Label> labels;
	std::vector<std::array<uint, 2>> best(graph.nodes.size(), {UINT_MAX, UINT_MAX});
	std::deque<uint> queue;
	auto add = [&](Label label, bool boarding) {
		auto &at = best[label.node];
		const bool second = graph.nodes[label.node].kind == NodeKind::Station && at[0] != UINT_MAX && labels[at[0]].carrier != label.carrier;
		auto &entry = at[second];
		if (entry != UINT_MAX && labels[entry].rides <= label.rides) return;
		entry = static_cast<uint>(labels.size());
		labels.push_back(label);
		if (boarding) queue.push_back(entry); else queue.push_front(entry);
		if (at[1] != UINT_MAX && labels[at[1]].rides < labels[at[0]].rides) std::swap(at[0], at[1]);
	};
	add({source, UINT_MAX, 0, SIZE_MAX}, false);
	uint checks = 0;
	while (!queue.empty()) {
		if (++checks % 256 == 0 && cancelled.load(std::memory_order_relaxed)) return {};
		const uint index = queue.front();
		queue.pop_front();
		const Label label = labels[index];
		const auto &at = best[label.node];
		if (at[0] != index && at[1] != index) continue;
		if (label.node == target) {
			std::vector<uint> path;
			for (uint step = index; step != UINT_MAX; step = labels[step].previous) path.push_back(labels[step].node);
			std::ranges::reverse(path);
			return path;
		}
		for (const Edge &edge : graph.adj[label.node]) {
			if (edge.to == source || remaining[edge.to] == PassengerQueryTopology::Unreachable) continue;
			if (edge.cost != 0 && label.carrier == graph.nodes[edge.to].carrier) continue;
			const size_t arriving = graph.nodes[edge.to].kind == NodeKind::Station ? graph.nodes[label.node].carrier : SIZE_MAX;
			add({edge.to, index, label.rides + edge.cost, arriving}, edge.cost != 0);
		}
	}
	return {};
}

/** Station sequence of a verified graph witness. Station nodes only appear at
 * ride boundaries, so consecutive duplicates are collapsed defensively. */
std::vector<StationID> WitnessStations(const Graph &graph, const std::vector<uint> &path)
{
	std::vector<StationID> stations;
	for (uint node : path) {
		const Node &at = graph.nodes[node];
		if (at.kind != NodeKind::Station) continue;
		if (!stations.empty() && stations.back() == at.station) continue;
		stations.push_back(at.station);
	}
	if (stations.size() < 2) stations.clear();
	return stations;
}

std::optional<PassengerQueryRoute> BuildFallbackRoute(const Snapshot &snapshot, const Graph &graph, const std::vector<uint> &path)
{
	if (path.empty()) return std::nullopt;

	PassengerQueryRoute route;
	route.fare = -1;
	size_t last_carrier = SIZE_MAX;
	for (size_t i = 0; i < path.size();) {
		const Node &node = graph.nodes[path[i]];
		if (node.kind != NodeKind::Departure) {
			if (node.kind == NodeKind::Arrival) return std::nullopt;
			++i;
			continue;
		}
		if (i == 0 || graph.nodes[path[i - 1]].kind != NodeKind::Station) return std::nullopt;
		const size_t carrier = node.carrier;
		const uint unit = static_cast<uint>(carrier);
		size_t end = 0, j = i + 1;
		bool closed = false;
		while (j < path.size()) {
			const Node &visit = graph.nodes[path[j]];
			if (visit.kind != NodeKind::Arrival || visit.carrier != carrier) return std::nullopt;
			if (j + 1 >= path.size()) return std::nullopt;
			const Node &next = graph.nodes[path[j + 1]];
			if (next.kind == NodeKind::Departure && next.carrier == carrier) { j += 2; continue; }
			if (next.kind == NodeKind::Station && next.station == visit.station) { end = j; j += 2; closed = true; break; }
			return std::nullopt;
		}
		if (!closed) return std::nullopt;
		const Node &stop = graph.nodes[path[end]];
		if (node.station == stop.station) { i = j; continue; }
		if (last_carrier == carrier) return std::nullopt;
		PassengerQueryLeg leg;
		leg.vehicle = snapshot.carriers[unit].id;
		leg.from = node.station;
		leg.to = stop.station;
		leg.departure = -1;
		leg.arrival = -1;
		leg.seats = UINT_MAX;
		leg.bus = snapshot.carriers[unit].bus;
		route.legs.push_back(std::move(leg));
		last_carrier = carrier;
		i = j;
	}
	if (route.legs.empty()) return std::nullopt;
	return route;
}

/** Explicit work bounds for candidate path extraction. */
constexpr size_t MaxCandidatePaths = 24;
constexpr size_t MaxCandidateTuples = 8192;
constexpr size_t MaxCandidateSteps = 100'000;

/** Extracts distinct station sequences and the structurally compatible rides
 * of every segment, bounded work reported through the limited flag. */
struct CandidateBuilder {
	const Snapshot &snapshot;
	const std::vector<CarrierTopology> &walks;
	const Graph &graph;
	const std::vector<uint> &forward, &backward;
	const uint to_node;
	const std::atomic<bool> &cancelled;

	uint max_depth = 0;
	std::vector<StationID> stack; ///< Station sequence under construction, starting at the origin.
	std::set<std::vector<StationID>> seen; ///< Station sequences already collected.
	std::vector<PassengerQueryCandidatePath> paths;
	std::map<StationID, std::vector<std::pair<size_t, uint>>> departures; ///< Boardable stop per station.
	std::map<StationID, std::vector<StationID>> successors;
	size_t steps = 0, tuples = 0;
	bool limited = false, depth_limited = false;

	CandidateBuilder(const Snapshot &snapshot, const std::vector<CarrierTopology> &walks, const Graph &graph,
			const std::vector<uint> &forward, const std::vector<uint> &backward, uint to_node, const std::atomic<bool> &cancelled)
		: snapshot(snapshot), walks(walks), graph(graph), forward(forward), backward(backward), to_node(to_node), cancelled(cancelled)
	{
		for (size_t v = 0; v < walks.size(); ++v) {
			const auto &walk = walks[v];
			for (uint k = 0; k < walk.stops.size(); ++k) {
				const Occurrence &occ = walk.stops[k];
				if (!occ.board) continue;
				this->departures[occ.station].push_back({v, k});
			}
		}
	}

	bool OverBudget()
	{
		if (++this->steps > MaxCandidateSteps) this->limited = true;
		if ((this->steps & 255) == 0 && this->cancelled.load(std::memory_order_relaxed)) this->limited = true;
		return this->limited;
	}

	uint BackwardRemaining(StationID id) const
	{
		const auto it = this->graph.stations.find(id);
		return it == this->graph.stations.end() ? PassengerQueryTopology::Unreachable : this->backward[it->second];
	}

	/** Stations reachable by riding from the given boarding stop, following
	 * both arms of unknown conditionals without materializing permutations. */
	void RideStops(size_t carrier, uint stop, std::vector<StationID> &out)
	{
		const auto &walk = this->walks[carrier];
		std::vector<char> visited(walk.stops.size(), 0);
		std::deque<uint> queue{stop};
		visited[stop] = 1;
		uint guard = 0;
		while (!queue.empty()) {
			if (++guard > walk.stops.size() + 1 || this->OverBudget()) return;
			const uint m = queue.front();
			queue.pop_front();
			const Occurrence &occ = walk.stops[m];
			if (m != stop && occ.alight && (occ.station == this->snapshot.to ? occ.deliver : !occ.external)) {
				if (std::find(out.begin(), out.end(), occ.station) == out.end()) out.push_back(occ.station);
			}
			/* A forced exit ends the ride here, but the boarding stop itself is
			 * an unload-before-boarding call: a new passenger rides onward. */
			if (occ.must_leave && m != stop) continue;
			for (uint s : occ.succ) {
				if (!visited[s]) {
					visited[s] = 1;
					queue.push_back(s);
				}
			}
		}
	}

	/** All structurally compatible rides of one carrier over one segment. */
	void CollectLeg(size_t carrier, uint stop, StationID to, std::vector<PassengerQueryCandidateRide> &out, bool &ok)
	{
		const auto &walk = this->walks[carrier];
		std::vector<char> visited(walk.stops.size(), 0);
		std::deque<uint> queue{stop};
		visited[stop] = 1;
		uint guard = 0;
		while (!queue.empty()) {
			if (++guard > walk.stops.size() + 1 || this->OverBudget()) {
				ok = false;
				return;
			}
			const uint m = queue.front();
			queue.pop_front();
			const Occurrence &occ = walk.stops[m];
			if (m != stop && occ.station == to && occ.alight && (to == this->snapshot.to ? occ.deliver : !occ.external)) {
				out.push_back({carrier, walk.stops[stop].raw, occ.raw});
				if (++this->tuples > MaxCandidateTuples) {
					this->limited = true;
					ok = false;
					return;
				}
			}
			/* A forced exit ends the ride here, but the boarding stop itself is
			 * an unload-before-boarding call: a new passenger rides onward. */
			if (occ.must_leave && m != stop) continue;
			for (uint s : occ.succ) {
				if (!visited[s]) {
					visited[s] = 1;
					queue.push_back(s);
				}
			}
		}
	}

	/** Drop same-carrier adjacent rides without a complete compatible chain:
	 * a passenger never transfers onto the same vehicle at a segment boundary.
	 * Two linear passes keep only rides that chain from the start and to the end. */
	static void PruneAdjacentSameCarrier(std::vector<std::vector<PassengerQueryCandidateRide>> &legs)
	{
		if (legs.size() < 2) return;
		auto filter = [](auto &rides, const auto &neighbours) {
			if (neighbours.empty()) {
				rides.clear();
				return;
			}
			const size_t only = neighbours.front().carrier;
			if (std::ranges::all_of(neighbours, [only](const auto &ride) { return ride.carrier == only; })) {
				std::erase_if(rides, [only](const auto &ride) { return ride.carrier == only; });
			}
		};
		for (size_t i = 1; i < legs.size(); ++i) filter(legs[i], legs[i - 1]);
		for (size_t i = legs.size() - 1; i > 0; --i) filter(legs[i - 1], legs[i]);
	}

	/** Collect the rides of one station sequence and keep it when every
	 * segment retains at least one complete compatible chain. */
	void RecordPath()
	{
		if (this->stack.size() < 2) return;
		if (!this->seen.insert(this->stack).second) return;
		if (this->paths.size() >= MaxCandidatePaths) {
			this->limited = true;
			return;
		}
		PassengerQueryCandidatePath path;
		path.stations = this->stack;
		path.legs.resize(path.stations.size() - 1);
		bool ok = true;
		for (size_t j = 0; j + 1 < path.stations.size() && ok; ++j) {
			const auto boardings = this->departures.find(path.stations[j]);
			if (boardings == this->departures.end()) {
				ok = false;
				break;
			}
			for (const auto &[carrier, stop] : boardings->second) {
				if (!ok) break;
				this->CollectLeg(carrier, stop, path.stations[j + 1], path.legs[j], ok);
			}
		}
		if (!ok) return; // The work bound was hit; the partial group is dropped.
		PruneAdjacentSameCarrier(path.legs);
		if (std::any_of(path.legs.begin(), path.legs.end(), [](const auto &leg) { return leg.empty(); })) return;
		this->paths.push_back(std::move(path));
	}

	const std::vector<StationID> &Successors(StationID at)
	{
		auto [it, fresh] = this->successors.try_emplace(at);
		if (!fresh || at == this->snapshot.to) return it->second;
		const auto boardings = this->departures.find(at);
		if (boardings != this->departures.end()) {
			for (const auto &[carrier, stop] : boardings->second) {
				this->RideStops(carrier, stop, it->second);
				if (this->limited) break;
			}
		}
		std::erase_if(it->second, [&](StationID next) { return this->BackwardRemaining(next) == PassengerQueryTopology::Unreachable; });
		std::ranges::sort(it->second, [&](StationID a, StationID b) {
			return std::tuple{this->BackwardRemaining(a), a} < std::tuple{this->BackwardRemaining(b), b};
		});
		return it->second;
	}

	/** Enumerate loopless station sequences, short ones first across successive depth limits. */
	void Expand()
	{
		struct Frame { const std::vector<StationID> &children; size_t next = 0; };
		this->stack = {this->snapshot.from};
		std::set<StationID> on_path{this->snapshot.from};
		std::vector<Frame> frames{{this->Successors(this->snapshot.from)}};
		this->depth_limited = false;
		while (!frames.empty() && !this->limited) {
			if (this->OverBudget()) break;
			auto &frame = frames.back();
			if (frame.next == frame.children.size()) {
				on_path.erase(this->stack.back());
				this->stack.pop_back();
				frames.pop_back();
				continue;
			}
			const StationID next = frame.children[frame.next++];
			if (on_path.contains(next)) continue;
			if (this->stack.size() + this->BackwardRemaining(next) > this->max_depth) {
				this->depth_limited = true;
				continue;
			}
			this->stack.push_back(next);
			if (next == this->snapshot.to) {
				this->RecordPath();
				this->stack.pop_back();
			} else {
				on_path.insert(next);
				frames.push_back({this->Successors(next)});
			}
		}
		this->stack.clear();
	}
};

void CollectCandidatePaths(const Snapshot &snapshot, const std::vector<CarrierTopology> &walks, const Graph &graph,
		const std::vector<uint> &forward, const std::vector<uint> &backward, const std::vector<uint> &witness_nodes,
		PassengerQueryTopology &topology, const std::atomic<bool> &cancelled)
{
	if (forward.empty() || backward.empty()) return;
	const uint to_node = graph.stations.at(snapshot.to);
	if (forward[to_node] == PassengerQueryTopology::Unreachable) return;

	CandidateBuilder builder(snapshot, walks, graph, forward, backward, to_node, cancelled);

	/* The graph witness is reported first; the wider expansion only
	 * adds station sequences that differ from it. */
	const auto witness = WitnessStations(graph, witness_nodes);
	if (!witness.empty()) {
		builder.stack = witness;
		builder.RecordPath();
		builder.stack.clear();
	}

	for (uint rides = forward[to_node]; rides < graph.stations.size() && !builder.limited && !cancelled.load(std::memory_order_relaxed); ++rides) {
		builder.max_depth = rides;
		builder.Expand();
		if (!builder.depth_limited) break;
	}

	topology.paths = std::move(builder.paths);
	if (builder.limited) {
		topology.paths_limited = true;
		topology.complete = false;
	}
}

} // namespace

uint PassengerQueryTopology::Remaining(StationID id) const
{
	const auto it = this->remaining.find(id);
	return it == this->remaining.end() ? Unreachable : it->second;
}

bool PassengerQueryTopology::Allows(size_t carrier, uint order) const
{
	if (carrier >= this->boardings.size()) return false;
	const auto &bits = this->boardings[carrier];
	if (order / 8 >= bits.size()) return false;
	return HasBit(bits[order / 8], order % 8);
}

PassengerQueryTopology BuildPassengerQueryTopology(const PassengerQuerySnapshot &snapshot, const std::atomic<bool> &cancelled)
{
	PassengerQueryTopology topology;
	topology.complete = !snapshot.limited;
	if (cancelled.load(std::memory_order_relaxed)) { topology.complete = false; return topology; }

	std::vector<PlanTransitions> transitions;
	transitions.reserve(snapshot.plans.size());
	for (const auto &plan : snapshot.plans) transitions.emplace_back(plan);

	std::vector<CarrierTopology> walks;
	walks.reserve(snapshot.carriers.size());
	topology.boardings.resize(snapshot.carriers.size());
	for (const auto &carrier : snapshot.carriers) {
		if (carrier.plan >= snapshot.plans.size()) {
			CarrierTopology failed;
			failed.failed = true;
			walks.push_back(std::move(failed));
		} else {
			walks.push_back(WalkCarrier(snapshot, carrier, transitions[carrier.plan], cancelled));
		}
		const auto &walk = walks.back();
		topology.stop_count += walk.stops.size();
		if (walk.failed || walk.finite) topology.complete = false;
	}

	Graph graph;
	const uint from_node = graph.Station(snapshot.from);
	const uint to_node = graph.Station(snapshot.to);
	std::vector<std::vector<std::pair<uint, uint>>> boarding_nodes(snapshot.carriers.size());
	/* All stop nodes are allocated first so successor links never reference
	 * a visit that has not been created yet. */
	for (size_t v = 0; v < walks.size(); ++v) {
		const auto &walk = walks[v];
		auto &nodes = boarding_nodes[v];
		nodes.resize(walk.stops.size());
		for (size_t k = 0; k < walk.stops.size(); ++k) {
			const Occurrence &occ = walk.stops[k];
			const uint dep = graph.Add({NodeKind::Departure, occ.station, v, static_cast<uint>(k)});
			const uint arr = graph.Add({NodeKind::Arrival, occ.station, v, static_cast<uint>(k)});
			nodes[k] = {dep, arr};
		}
	}
	for (size_t v = 0; v < walks.size(); ++v) {
		const auto &walk = walks[v];
		const auto &nodes = boarding_nodes[v];
		for (size_t k = 0; k < walk.stops.size(); ++k) {
			const Occurrence &occ = walk.stops[k];
			const auto [dep, arr] = nodes[k];
			/* Boarding costs the ride being taken. */
			if (occ.board) graph.Link(graph.Station(occ.station), dep, 1);
			/* Staying aboard through a stop costs nothing; a forced exit ends the ride. */
			if (!occ.must_leave) graph.Link(arr, dep, 0);
			/* Alighting returns the stop; the target is only served by a delivering call. */
			if (occ.alight && (occ.station == snapshot.to ? occ.deliver : !occ.external)) graph.Link(arr, graph.Station(occ.station), 0);
			for (uint s : occ.succ) {
				/* The vehicle continues at the next stop, over both arms of an
				 * unknown conditional for an optimistic structural bound. */
				graph.Link(dep, nodes[s].second, 0);
			}
		}
	}

	if (cancelled.load(std::memory_order_relaxed)) { topology.complete = false; return topology; }

	const auto forward = ZeroOneDistances(graph, from_node, cancelled, false);
	if (forward.empty()) { topology.complete = false; return topology; }
	const auto backward = ZeroOneDistances(graph, to_node, cancelled, true);
	if (backward.empty()) { topology.complete = false; return topology; }

	for (const auto &[station, node] : graph.stations) {
		if (backward[node] != PassengerQueryTopology::Unreachable) topology.remaining.emplace(station, backward[node]);
	}

	for (size_t v = 0; v < walks.size(); ++v) {
		const auto &carrier = snapshot.carriers[v];
		const auto &walk = walks[v];
		if (carrier.plan >= snapshot.plans.size()) continue;
		const auto &plan = snapshot.plans[carrier.plan];
		auto &bits = topology.boardings[v];
		bits.assign((plan.orders.size() + 7) / 8, 0);
		if (walk.failed) {
			/* Ambiguous projection: keep every boarding the plan could offer so
			 * the mask never prunes a valid forecast call. */
			for (uint i = 0; i < plan.orders.size(); ++i) {
				if (plan.orders[i].board && TerminalAllows(snapshot, carrier, plan.orders[i].station)) SetBit(bits[i / 8], i % 8);
			}
		} else {
			for (size_t k = 0; k < walk.stops.size(); ++k) {
				const Occurrence &occ = walk.stops[k];
				if (!occ.board) continue;
				const auto station = graph.stations.find(occ.station);
				if (station == graph.stations.end()) continue;
				if (forward[station->second] == PassengerQueryTopology::Unreachable) continue;
				if (backward[boarding_nodes[v][k].first] == PassengerQueryTopology::Unreachable) continue;
				SetBit(bits[occ.raw / 8], occ.raw % 8);
			}
		}
		if (std::any_of(bits.begin(), bits.end(), [](uint8_t byte) { return byte != 0; })) topology.carriers.push_back(v);
	}

	if (forward[to_node] != PassengerQueryTopology::Unreachable && !cancelled.load(std::memory_order_relaxed)) {
		const auto fallback = FindFallbackPath(graph, from_node, to_node, backward, cancelled);
		if (!fallback.empty()) topology.route = BuildFallbackRoute(snapshot, graph, fallback);
		CollectCandidatePaths(snapshot, walks, graph, forward, backward, fallback, topology, cancelled);
	}
	return topology;
}
