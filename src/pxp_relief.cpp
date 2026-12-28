/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file pxp_relief.cpp Coordinate a bounded tunnel retreat using ordinary train commands. */
#include "stdafx.h"
#include "pxp_relief.h"
#include "openttd.h"
#include "train.h"
#include "console_func.h"
#include "network/network.h"
#include "network/network_func.h"
#include "sl/saveload.h"
#include "sl/saveload_func.h"
#include "fileio_func.h"
#include "core/backup_type.hpp"
#include "date_func.h"
#include "progress.h"
#include "error.h"
#include "error_func.h"
#include "textbuf_gui.h"
#include "window_func.h"
#include "strings_func.h"
#include "table/strings.h"
#include "command_func.h"
#include "train_cmd.h"
#include "vehicle_cmd.h"
#include "extraplanar_rail.h"
#include "rail_map.h"
#include "road_map.h"
#include "station_map.h"
#include "pbs.h"
#include "company_base.h"
#include "company_func.h"
#include <set>
#include <cstdlib>
#include "safeguards.h"

namespace RailRelief {

struct Refused { const char *reason; };
[[noreturn]] static void Reject(const char *reason) { throw Refused{reason}; }

static bool ScheduledWait(const Train *v)
{
	return v->current_order.IsAnyLoadingType() || v->current_order.IsType(OT_WAITING) ||
			v->flags.Test(VehicleRailFlag::WaitingRestriction) || v->flags.Test(VehicleRailFlag::Reversing) ||
			v->flags.Test(VehicleRailFlag::SameDirDecouplePending);
}

static bool Waiting(const Train *v)
{
	if (!v->IsPrimaryVehicle() || v->vehstatus.Test(VehState::Stopped) || v->vehstatus.Test(VehState::Crashed) ||
			v->cur_speed != 0 || v->force_proceed != TFP_NONE || v->IsInDepot()) return false;
	if (v->flags.Test(VehicleRailFlag::Stuck)) return true;

	/* Realistic braking can hold a train at its tunnel reservation limit
	 * without setting Stuck. Find and Advance still require the full cycle. */
	if (!v->lookahead || v->current_order.IsAnyLoadingType() || v->flags.Test(VehicleRailFlag::WaitingRestriction)) return false;
	const auto &la = *v->lookahead;
	if (la.current_position < la.reservation_end_position) return false;
	const auto span = GetExtraplanarRailSpan(la.reservation_end_tile);
	if (!span || !span->tunnel) return false;
	const Train *head = v->GetMovingFront();
	if (IsTrainPartInsideRailSpan(head)) return head->tile == la.reservation_end_tile;
	return head->GetMovingDirection() == DiagDirToDir(span->inward_dir) &&
			TileAddByDiagDir(head->tile, span->inward_dir) == la.reservation_end_tile;
}

static bool Contains(const Train *v, TileIndex t, bool in_span)
{
	for (auto *u = v; u; u = u->Next()) {
		if (TileVirtXY(u->x_pos, u->y_pos) == t && IsTrainPartInsideRailSpan(u) == in_span) return true;
	}
	return false;
}

/** Bounded geometric conflict check. Never used as a reservation or as authority to proceed. */
static bool Reaches(TileIndex start, DiagDirection exit, TileIndex target, int depth, TrackBits occupied)
{
	if (depth <= 0) return false;
	const TileIndex t = TileAddByDiagDir(start, exit);
	if (!IsValidTile(t) || (!IsPlainRailTile(t) && !IsLevelCrossingTile(t))) return false;
	const TrackBits rail = IsLevelCrossingTile(t) ? GetCrossingRailBits(t) : GetTrackBits(t);
	auto tracks = TrackBitsToTrackdirBits(rail) & DiagdirReachesTrackdirs(exit);
	while (tracks != TRACKDIR_BIT_NONE) {
		Trackdir td = FindFirstTrackdir(tracks);
		tracks &= ~TrackdirToTrackdirBits(td);
		if (t == target && TrackOverlapsTracks(occupied, TrackdirToTrack(td))) return true;
		if (Reaches(t, TrackdirToExitdir(td), target, depth - 1, occupied)) return true;
	}
	return false;
}

struct Plan {
	/* yield, opposing train, train in first tunnel, queue at far_mouth end,
	 * adjacent platform blocker, and approach to hold. */
	std::array<VehicleID, 6> ids{};
	TileIndex mouth{}, edge{}, end{};
	bool y = false;
	int sign = 0;
	int Distance(TileIndex t) const
	{
		return sign * (y ? int(TileY(t)) - int(TileY(edge)) : int(TileX(t)) - int(TileX(edge)));
	}
	int Progress(const Train *v) const { return sign * (y ? v->y_pos : v->x_pos); }
	bool Clear(const Train *v, int limit) const
	{
		for (; v; v = v->Next()) if (Distance(TileVirtXY(v->x_pos, v->y_pos)) < limit) return false;
		return true;
	}
	bool operator==(const Plan &) const = default;
};

/* A consist can coast beyond the platform before it actually stops.
 * Bound the spill track by the stationary approach, not the platform sign. */
static void CheckRetreat(const Plan &plan, const Train *yield, const Train *hold)
{
	const int stop = plan.Distance(hold->GetMovingFront()->tile);
	const auto span = GetExtraplanarRailSpan(plan.mouth);
	if (!span || !span->tunnel || !IsRailStationTile(plan.end) || !IsRailStationTile(plan.edge)) Reject("layout changed");
	if (plan.Distance(hold->GetMovingFront()->tile) <= plan.Distance(plan.end) + 1) Reject("no room");
	const auto axis = DiagDirToAxis(span->inward_dir);
	if ((axis == Axis::Y) != plan.y || !IsTileOwner(plan.end, yield->owner)) Reject("platform changed");
	const auto track = AxisToTrack(axis);
	const auto bits = TrackToTrackBits(track);
	auto t = plan.end;
	const auto back = span->outward_dir;
	for (int i = plan.Distance(plan.end) + 1; i < stop; ++i) {
		const auto next = TileAddByDiagDir(t, back);
		if (!IsPlainRailTile(next) || GetTrackBits(next) != bits) {
			if (i <= plan.Distance(plan.end) + 1) Reject("no braking margin");
			break;
		}
		t = next;
		const auto reserved = GetReservedTrackbits(t);
		const Train *owner = (reserved & bits) == TRACK_BIT_NONE ? nullptr : GetTrainForReservation(t, track);
		if ((GetTrackBits(t) & bits) == TRACK_BIT_NONE || !IsTileOwner(t, yield->owner)) Reject("retreat geometry");
		if (reserved != TRACK_BIT_NONE && (reserved != bits || owner != yield)) Reject("retreat protected");
	}
	for (auto *u = yield; u; u = u->Next()) {
		if (plan.Distance(u->tile) > plan.Distance(t)) Reject("retreat overrun");
		if (plan.Distance(u->tile) > plan.Distance(plan.end) &&
				((plan.y ? TileX(u->tile) != TileX(plan.end) : TileY(u->tile) != TileY(plan.end)) ||
				u->track != bits || (GetReservedTrackbits(u->tile) & bits) == TRACK_BIT_NONE)) Reject("retreat track");
	}
}

static std::optional<Plan> Find()
{
	std::vector<Train *> waiting;
	for (Train *v : Train::IterateFrontOnly()) if (Waiting(v)) waiting.push_back(v);
	std::optional<Plan> result;
	for (Train *yield : waiting) {
		const Train *head = yield->GetMovingFront(), *tail = yield->GetMovingBack();
		if (!IsPlainRailTile(head->tile) || !IsRailStationTile(tail->tile)) continue;
		const auto dir = DirToDiagDir(head->GetMovingDirection());
		if (DiagDirToDir(dir) != head->GetMovingDirection()) continue;
		const auto mouth = TileAddByDiagDir(head->tile, dir);
		const auto span = GetExtraplanarRailSpan(mouth);
		if (!span || !span->tunnel || span->inward_dir != dir) continue;
		const auto far_mouth = span->other_end;
		const auto back = ReverseDiagDir(dir);
		const auto axis = DiagDirToAxis(dir);
		const auto track = AxisToTrackBits(axis);
		const auto station = GetStationIndex(tail->tile);
		auto platform = [&](TileIndex t) {
			return IsRailStationTile(t) && GetStationIndex(t) == station && !IsDiagonalRailStationTile(t) && GetRailStationAxis(t) == axis;
		};
		if (!platform(tail->tile)) continue;
		TileIndex edge = tail->tile, end = tail->tile;
		while (platform(TileAddByDiagDir(edge, dir))) edge = TileAddByDiagDir(edge, dir);
		while (platform(TileAddByDiagDir(end, back))) end = TileAddByDiagDir(end, back);
		Plan plan;
		plan.mouth = mouth;
		plan.edge = edge;
		plan.end = end;
		plan.y = TileY(mouth) != TileY(far_mouth);
		plan.sign = (plan.y ? TileY(mouth) > TileY(far_mouth) : TileX(mouth) > TileX(far_mouth)) ? 1 : -1;
		if (plan.Distance(end) < 3 || plan.Distance(head->tile) >= -2) continue;
		/* The station may reserve an entire platform for its occupant. Never
		 * accept another holder, an unidentifiable claim or a second consist. */
		for (const Train *part : Train::Iterate()) {
			if (part->First() == yield) continue;
			auto tile = TileVirtXY(part->x_pos, part->y_pos);
			if (platform(tile) && (plan.y ? TileX(tile) == TileX(edge) : TileY(tile) == TileY(edge))) return std::nullopt;
		}
		bool safe = true;
		for (auto *u = yield; u; u = u->Next()) {
			if ((!IsPlainRailTile(u->tile) && !platform(u->tile)) || IsTrainPartInsideRailSpan(u) ||
					(GetReservedTrackbits(u->tile) & u->track) == TRACK_BIT_NONE) safe = false;
		}
		for (auto t = tail->tile; t != end;) {
			t = TileAddByDiagDir(t, back);
			if (GetReservedTrackbits(t) != TRACK_BIT_NONE &&
					(GetReservedTrackbits(t) != track || GetTrainForReservation(t, AxisToTrack(axis)) != yield)) safe = false;
		}
		if (!safe) continue;
		for (auto *inside : waiting) {
			const auto exit = TileAddByDiagDir(far_mouth, back);
			if (!Contains(inside, exit, true) || inside->GetMovingFront()->GetMovingDirection() != DiagDirToDir(dir)) continue;
			for (auto *queue : waiting) {
				const auto entry = queue->GetMovingFront()->tile;
				if ((!IsPlainRailTile(entry) && !IsLevelCrossingTile(entry)) || queue->GetMovingFront()->GetMovingDirection() != DiagDirToDir(back)) continue;
				const auto second = TileAddByDiagDir(entry, back);
				const auto second_span = GetExtraplanarRailSpan(second);
				if (!second_span || !second_span->tunnel || second_span->inward_dir != back || DistanceManhattan(far_mouth, second) != 1) continue;
				const auto opposite = second_span->other_end;
				if (DistanceManhattan(mouth, opposite) != 1 || TileHeight(mouth) != TileHeight(opposite)) continue;
				bool conflict = false;
				for (auto *u = queue; u; u = u->Next()) {
					if (IsPlainRailTile(u->tile) && Reaches(far_mouth, dir, u->tile, 10, u->track)) { conflict = true; break; }
				}
				if (!conflict) continue;
				for (auto *pass : waiting) {
					auto *front = pass->GetMovingFront();
					if (!Contains(pass, TileAddByDiagDir(opposite, dir), true) || !IsPlainRailTile(front->tile) ||
							front->GetMovingDirection() != DiagDirToDir(back)) continue;
					auto t = front->tile;
					bool fouled = false;
					for (int step = 0; step < 16; ++step) {
						t = TileAddByDiagDir(t, back);
						if (!IsPlainRailTile(t) || (GetTrackBits(t) & track) == TRACK_BIT_NONE) break;
						if (Contains(yield, t, false) && TrackOverlapsTracks(GetReservedTrackbits(t), AxisToTrack(axis))) fouled = true;
					}
					if (!fouled || !platform(t) || plan.Distance(t) != 0) continue;
					/* Only accept a conflict outside the platform. The last approach
					 * tile must be clear before any normal departure is requested. */
					const auto throat = TileAddByDiagDir(t, dir);
					if (!IsPlainRailTile(throat) || Contains(yield, throat, false)) continue;
					for (auto *blocker : waiting) {
						if (blocker->GetMovingFront()->tile != t || blocker->GetMovingFront()->GetMovingDirection() != DiagDirToDir(dir)) continue;
						for (auto *hold : waiting) {
							auto *h = hold->GetMovingFront();
							if (hold->owner != yield->owner || !IsPlainRailTile(h->tile) || DistanceManhattan(h->tile, end) > 8 ||
									plan.Distance(h->tile) <= plan.Distance(end)) continue;
							const auto td = h->GetVehicleTrackdir();
							if (td == INVALID_TRACKDIR || !Reaches(h->tile, TrackdirToExitdir(td), TileAddByDiagDir(end, back), 8, track)) continue;
							plan.ids = {yield->index, pass->index, inside->index, queue->index, blocker->index, hold->index};
							if (std::set<VehicleID>(plan.ids.begin(), plan.ids.end()).size() != plan.ids.size()) continue;
							if (result) Reject("ambiguous cycle");
							result = plan;
						}
					}
				}
			}
		}
	}
	return result;
}

/* Match the consist and ordered list of destinations, even after reversing. */
struct Identity {
	std::vector<std::pair<VehicleID, EngineID>> parts;
	std::vector<std::pair<OrderType, uint16_t>> route;
	explicit Identity(const Train *v)
	{
		for (auto *u = v; u; u = u->Next()) this->parts.emplace_back(u->index, u->engine_type);
		for (VehicleOrderID i = 0; i < v->GetNumOrders(); ++i) {
			const Order *o = v->GetOrder(i);
			this->route.emplace_back(o->GetType(), o->GetDestination().value);
		}
	}
	bool operator==(const Identity &) const = default;
};

enum class Decision { Observe, Pending, Approved, Cancelled };

/* A client never initiates an automatic manoeuvre. A dedicated server has
 * no player company, so its operator must explicitly designate one. */
static bool CanDispatch(CompanyID owner)
{
	if (!Company::IsValidHumanID(owner)) return false;
	if (!_network_dedicated) return owner == _local_company;
	const char *company = std::getenv("PXP_AUTO_RELIEF_COMPANY");
	return _network_server && company != nullptr && fmt::format("{}", owner.base() + 1) == company;
}

static bool LocalGame()
{
	return !_networking && !_network_dedicated && !_network_server && !_exit_game && _game_mode == GameMode::Normal &&
			_switch_mode == SwitchMode::None && !HasModalProgress() && Company::IsValidHumanID(_local_company);
}

template <typename... Args>
static void Notice(StringID msg, const Args &...args)
{
	IConsolePrint(CC_DEFAULT, GetString(msg, args...));
	Debug(misc, 1, "relief notice {}", GetString(msg, args...));
	if (!_network_dedicated) ShowErrorMessage(GetEncodedString(msg, args...), {}, msg == STR_PXP_RELIEF_ABORT ? WarningLevel::Critical : WarningLevel::Info);
}

/** Never persisted. Loading another game invalidates the decision and all vehicle references. */
struct Session {
	Plan plan;
	Decision decision = Decision::Observe;
	std::array<TileIndex, 6> initial{};
	std::array<CompanyID, 6> owners{};
	std::array<uint, 6> numbers{};
	std::vector<Identity> identities;
	int64_t start = _state_ticks.base();
	int64_t released = 0;
	int initial_lead = 0;
	enum class Phase { Observe, Held, Retreat, Brake, Return, Resume, Released, Done };
	Phase phase = Phase::Observe;
	bool retreated = false, resumed = false;
	bool automatic = false;
	bool network = _networking;
	enum class Pending { None, Hold, Retreat, Brake, Return, Resume, Release };
	Pending pending = Pending::None;
	int64_t sent = 0;
	static constexpr int MAX_WAIT = 2400;
	uint8_t aspect = _settings_game.vehicle.realistic_braking_aspect_limited;
	decltype(_settings_game.vehicle.train_braking_model) braking = _settings_game.vehicle.train_braking_model;
	std::string backup;
	explicit Session(const Plan &p) : plan(p)
	{
		for (size_t i = 0; i < plan.ids.size(); ++i) {
			auto *v = Train::Get(plan.ids[i]);
			initial[i] = TileVirtXY(v->GetMovingFront()->x_pos, v->GetMovingFront()->y_pos);
			owners[i] = v->owner;
			numbers[i] = v->unitnumber;
			identities.emplace_back(v);
		}
		initial_lead = plan.Progress(Train::Get(plan.ids[0])->GetMovingFront());
	}

	bool Backup()
	{
		WaitTillSaved();
		for (int slot = 0; slot < 100; ++slot) {
			auto file = fmt::format("pxp-before-relief-{}-{}.sav", _state_ticks.base(), slot);
			if (FioCheckFileExists(file, Subdirectory::Save)) continue;
			if (SaveOrLoad(file, SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::Save, false) != SaveLoadResult::Ok ||
					!FioCheckFileExists(file, Subdirectory::Save)) return false;
			backup = std::move(file);
			return true;
		}
		return false;
	}

	void Advance();
};

static std::optional<Session> session;
static int64_t next_scan = 0;
static bool suspended = false;

/* UI callbacks must not post commands or start a save while a window is closing. */
static void Decide(Window *, bool yes)
{
	if (session && session->decision == Decision::Pending) session->decision = yes ? Decision::Approved : Decision::Cancelled;
}

void Reset()
{
	const bool pending = session && session->decision == Decision::Pending;
	session.reset();
	next_scan = 0;
	suspended = false;
	/* Close only our own stale prompt. Close() calls Decide(false). */
	if (pending) RemoveExistingQueryWindow(GetMainWindow(), Decide);
}

void Session::Advance()
{
	const auto now = _state_ticks.base();
	const auto elapsed = now - start;
	if (elapsed < 0 || elapsed > 12000 || (phase < Phase::Released && elapsed > MAX_WAIT)) Reject("time limit");
	if (aspect != _settings_game.vehicle.realistic_braking_aspect_limited || braking != _settings_game.vehicle.train_braking_model) Reject("braking changed");
	std::array<Train *, 6> actors;
	for (size_t i = 0; i < actors.size(); ++i) {
		auto *v = Train::GetIfValid(plan.ids[i]);
		if (!v || !v->IsPrimaryVehicle() || v->unitnumber != numbers[i] || v->owner != owners[i] ||
				Identity(v) != identities[i] || v->vehstatus.Test(VehState::Crashed) || v->force_proceed != TFP_NONE) Reject("identity or safety");
		if (automatic && (phase == Phase::Observe || phase == Phase::Held) && ScheduledWait(v)) Reject("scheduled wait");
		if ((phase == Phase::Observe || (phase == Phase::Held && i != 5)) && (!Waiting(v) || TileVirtXY(v->GetMovingFront()->x_pos, v->GetMovingFront()->y_pos) != initial[i])) Reject("queue moved");
		actors[i] = v;
	}
	auto *yield = actors[0], *pass = actors[1], *hold = actors[5];
	if (!CanDispatch(owners[0]) || network != _networking) Reject("changed company");
	auto reverse_direction = [&]() { return plan.Progress(yield->GetMovingFront()) > plan.Progress(yield->GetMovingBack()); };
	auto stopped = [](Train *v) { return v->vehstatus.Test(VehState::Stopped); };
	if (pending != Pending::None) {
		/* Post queues a server command. Never retry a toggle. Wait for its
		 * effect in the authoritative simulation before advancing. */
		if (now - sent > 128) Reject("command timeout");
		bool applied = false;
		switch (pending) {
			case Pending::Hold: applied = stopped(hold); break;
			case Pending::Retreat: applied = reverse_direction(); break;
			case Pending::Brake: applied = stopped(yield); break;
			case Pending::Return: applied = !reverse_direction(); break;
			case Pending::Resume: applied = !stopped(yield); break;
			case Pending::Release: applied = !stopped(hold); break;
			default: Reject("unknown command");
		}
		if (!applied) return;
		pending = Pending::None;
	}
	if (phase >= Phase::Held && phase <= Phase::Resume) {
		if (hold->cur_speed || !hold->vehstatus.Test(VehState::Stopped) || hold->GetMovingFront()->tile != initial[5]) Reject("hold changed");
		CheckRetreat(plan, yield, hold);
	}
	auto post = [&](Train *v, bool reverse, bool stop, Pending action) {
		if ((v != yield && v != hold) || v->owner != owners[0] ||
				(reverse ? (v != yield || v->cur_speed != 0) : stopped(v) == stop)) Reject("unauthorised or stale command");
		AutoRestoreBackup scope(_current_company, v->owner);
		const bool ok = reverse ? Command<Commands::ReverseTrainDirection>::Post(v->tile, v->index, false) :
				Command<Commands::StartStopVehicle>::Post(v->tile, v->index, false);
		Debug(misc, 1, "relief {} train={} action={} ok={}", now, v->unitnumber, reverse ? "reverse" : stop ? "stop" : "start", ok);
		if (!ok || (!network && !reverse && stopped(v) != stop)) Reject("native command refused");
		if (network) {
			pending = action;
			sent = now;
		}
	};
	if (phase == Phase::Observe) {
		if (elapsed < 512 || decision == Decision::Pending) return;
		if (Find() != plan || reverse_direction() || plan.Clear(yield, 1) || plan.Clear(pass, -1)) Reject("changed or already clear");
		CheckRetreat(plan, yield, hold);
		if (!automatic && decision == Decision::Observe) {
			Debug(misc, 1, "relief preview {} company={} hold={} retreat={} pass={}", now, owners[0].base()+1, numbers[5], numbers[0], numbers[1]);
			IConsoleClose();
			ShowQuery(GetEncodedString(STR_PXP_RELIEF_TITLE), GetEncodedString(STR_PXP_RELIEF_ASK,
					owners[0].base()+1, TileX(plan.mouth), TileY(plan.mouth), numbers[5], numbers[0], numbers[1]), nullptr, Decide, true);
			decision = Decision::Pending;
			return;
		}
		if (!automatic && decision != Decision::Approved) Reject("no consent");
		if (!Backup()) {
			Notice(STR_PXP_RELIEF_FAILED);
			phase = Phase::Done;
			return;
		}
		Notice(STR_PXP_RELIEF_RUN, backup);
		start = now;
		post(hold, false, true, Pending::Hold);
		phase = Phase::Held;
		if (network) return;
	}
	if (phase == Phase::Held) {
		if (!stopped(hold) || hold->cur_speed || !Waiting(yield) || reverse_direction() ||
				yield->GetMovingFront()->tile != initial[0] || plan.Clear(pass, -1)) Reject("changed before retreat");
		CheckRetreat(plan, yield, hold);
		post(yield, true, false, Pending::Retreat);
		phase = Phase::Retreat;
		if (network) return;
		if (!reverse_direction()) Reject("no retreat");
	} else if (phase == Phase::Retreat) {
		if (stopped(yield) || !reverse_direction() || !stopped(hold) || hold->cur_speed) Reject("approach moved");
		retreated |= yield->cur_speed && reverse_direction() && plan.Progress(yield->GetMovingBack()) > initial_lead;
		/* Request a normal stop as the rear approaches the first clear
		 * platform tile. This is only an estimate. Reject undershoot and
		 * overrun independently of the estimate. Never alter train physics. */
		const TrainDecelerationStats stats(yield, yield->GetMovingFront()->z_pos);
		if (stats.uncapped_deceleration_x2 <= 0) Reject("unsupported braking");
		const int edge_pos = (plan.y ? int(TileY(plan.edge)) : int(TileX(plan.edge))) * TILE_SIZE + TILE_SIZE / 2;
		const int remaining = plan.sign * edge_pos + TILE_SIZE - plan.Progress(yield->GetMovingBack());
		const int64_t coast = int64_t(yield->cur_speed) * yield->cur_speed / stats.uncapped_deceleration_x2;
		if (remaining <= coast) {
			if (!retreated) Reject("retreat not confirmed");
			post(yield, false, true, Pending::Brake);
			phase = Phase::Brake;
		}
	} else if (phase == Phase::Brake) {
		if (!reverse_direction() || !stopped(hold) || !stopped(yield) || hold->cur_speed) Reject("unexpected release");
		if (yield->cur_speed == 0 && !plan.Clear(yield, 1)) Reject("insufficient retreat");
		if (yield->cur_speed == 0 && plan.Clear(pass, -1)) {
			post(yield, true, false, Pending::Return);
			phase = Phase::Return;
		}
	} else if (phase == Phase::Return) {
		if (reverse_direction() || !stopped(hold) || !stopped(yield) || !plan.Clear(pass, -1)) Reject("no return");
		CheckRetreat(plan, yield, hold);
		post(yield, false, false, Pending::Resume);
		phase = Phase::Resume;
	} else if (phase == Phase::Resume) {
		if (reverse_direction() || !stopped(hold) || stopped(yield) || !plan.Clear(pass, -1)) Reject("conflict");
		resumed |= yield->cur_speed && !reverse_direction();
		if (resumed && !plan.Clear(yield, 1)) {
			post(hold, false, false, Pending::Release);
			released = elapsed;
			phase = Phase::Released;
		}
	} else if (phase == Phase::Released && elapsed > released + 100) {
		for (auto *v : actors) if (stopped(v)) Reject("unrestored train");
		if (reverse_direction()) Reject("heading");
		for (size_t i : {1U, 2U, 3U}) {
			if (Contains(actors[i], initial[i], true) || Contains(actors[i], initial[i], false)) return;
		}
		Debug(misc, 1, "relief cleared {}", now);
		Notice(STR_PXP_RELIEF_DONE, backup);
		phase = Phase::Done;
	}
}

bool Preview(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, GetString(STR_PXP_RELIEF_HELP));
		return true;
	}
	if (argv.size() != 1) return false;
	if (!LocalGame()) {
		IConsolePrint(CC_ERROR, GetString(STR_PXP_RELIEF_UNAVAILABLE));
		return true;
	}
	/* A manual preview takes priority over a passive observation. */
	if (session && session->automatic && session->phase == Session::Phase::Observe) Reset();
	if (session) {
		IConsolePrint(CC_ERROR, GetString(STR_PXP_RELIEF_BUSY));
		return true;
	}
	try {
		auto plan = Find();
		if (!plan) Reject("unsupported");
		auto *yield = Train::Get(plan->ids[0]);
		auto *hold = Train::Get(plan->ids[5]);
		if (yield->owner != _local_company || hold->owner != _local_company) {
			Notice(STR_PXP_RELIEF_OWNER, yield->unitnumber, hold->unitnumber, yield->owner.base()+1);
			return true;
		}
		CheckRetreat(*plan, yield, hold);
		session.emplace(*plan);
		Notice(STR_PXP_RELIEF_SCAN);
	} catch (const Refused &e) {
		Debug(misc, 1, "relief refused {}", e.reason);
		Notice(STR_PXP_RELIEF_NONE);
	}
	return true;
}

/* Observe only. Start a manoeuvre after a second full geometry check and
 * a successful backup. A failed attempt never retries a partial operation. */
void Tick()
{
	if (_exit_game || _game_mode != GameMode::Normal || (_networking && !_network_server)) {
		if (session) Reset();
		return;
	}
	if (_pause_mode.Any() || _switch_mode != SwitchMode::None || HasModalProgress()) return;
	const auto now = _state_ticks.base();
	if (!session) {
		if (suspended || now < next_scan) return;
		if (_network_dedicated && std::getenv("PXP_AUTO_RELIEF_COMPANY") == nullptr) return;
		next_scan = now + 512;
		try {
			auto plan = Find();
			if (!plan || !CanDispatch(Train::Get(plan->ids[0])->owner)) return;
			for (auto id : plan->ids) {
				const Train *v = Train::Get(id);
				if (ScheduledWait(v)) return;
			}
			CheckRetreat(*plan, Train::Get(plan->ids[0]), Train::Get(plan->ids[5]));
			session.emplace(*plan);
			session->automatic = true;
			Debug(misc, 1, "relief observation {} at {},{}", now, TileX(plan->mouth), TileY(plan->mouth));
		} catch (const Refused &) {}
		return;
	}
	if (session->decision == Decision::Cancelled) {
		Reset();
		suspended = true;
		Notice(STR_PXP_RELIEF_CANCEL);
		return;
	}
	try {
		session->Advance();
		if (session->phase != Session::Phase::Done) return;
	} catch (const Refused &e) {
		Debug(misc, 1, "relief interrupted {} phase={} {}", now, static_cast<int>(session->phase), e.reason);
		if (!session->backup.empty()) {
			Notice(STR_PXP_RELIEF_ABORT, session->backup);
			Reset();
			suspended = true;
			return;
		}
		else if (!session->automatic) Notice(STR_PXP_RELIEF_STALE);
	}
	Reset();
	next_scan = now + 12000;
}

} // namespace RailRelief
