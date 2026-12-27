/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_reservation.cpp Out-of-line implementation of the shared extraplanar reservation state machine. */

#include "stdafx.h"
#include "extraplanar_reservation.h"

#include <algorithm>
#include <string>
#include "buried_rail_depot.h"
#include "debug.h"
#include "depot_base.h"
#include "newgrf_newsignals.h"
#include "pbs.h"
#include "settings_type.h"
#include "signal_func.h"
#include "tracerestrict.h"
#include "train.h"
#include "underground_detector.h"
#include "underground_rail.h"

#include "safeguards.h"

static bool SampleExtraplanarWait(const Train *primary)
{
	return primary->tick_counter % 128 == 0;
}

static const Train *GetExtraplanarReservationTrain(VehicleID owner)
{
	const Train *train = Train::GetIfValid(owner);
	return train != nullptr ? train->Primary() : nullptr;
}

static std::string ExtraplanarReservationUnit(const Train *train)
{
	return train != nullptr ? fmt::format("{}", train->unitnumber) : "unknown";
}

static bool IsEntireConsistShelteredAt(const Train &train, TileIndex tile, int16_t level)
{
	for (const Train *part = train.First(); part != nullptr; part = part->Next()) {
		const auto *depot = GetShelteredBuriedRailDepot(*part);
		if (depot == nullptr || depot->xy != tile || depot->buried_level != level) return false;
	}
	return true;
}

std::optional<uint8_t> ExtraplanarSignalStyle(const ExtraplanarRouteStep &step)
{
	const auto *rail = GetExtraplanarRailPieceExact(std::min(step.entry_level, step.exit_level), step.tile);
	if (rail == nullptr || !HasBit(rail->signals, step.direction)) return std::nullopt;
	return rail->signal_styles[TrackdirToTrack(step.direction)];
}

const TraceRestrictProgram *ExtraplanarProgramFacing(const ExtraplanarRouteStep &step)
{
	const auto *rail = GetExtraplanarRailPieceExact(std::min(step.entry_level, step.exit_level), step.tile);
	if (rail == nullptr || !HasBit(rail->signals, step.direction)) return nullptr;
	return GetBuriedSignalProgram(*rail, TrackdirToTrack(step.direction));
}

ExtraplanarLegacySignal GetBuriedLegacySignal(const ExtraplanarRouteStep &step)
{
	if (!IsExtraplanarPortal(step)) return ExtraplanarLegacySignal::None;
	const auto *rail = GetExtraplanarRailPieceExact(step.entry_level, step.tile);
	if (rail == nullptr || !HasBit(rail->signals, step.direction)) return ExtraplanarLegacySignal::None;
	const auto context = rail->legacy_signal;
	if ((context == ExtraplanarLegacySignal::PbsOutlet || context == ExtraplanarLegacySignal::Bidirectional) && IsExtraplanarPortalExit(step)) {
		return ExtraplanarLegacySignal::PbsOutlet;
	}
	if (context == ExtraplanarLegacySignal::EntranceEnd || context == ExtraplanarLegacySignal::Bidirectional) {
		const auto dir = GetExtraplanarPortalInwardDir(step.tile);
		if (IsValidDiagDirection(dir) && step.direction == DiagDirToDiagTrackdir(dir)) return ExtraplanarLegacySignal::EntranceEnd;
	}
	return ExtraplanarLegacySignal::None;
}

bool IsExtraplanarReservationDetector(const TraceRestrictProgram *program, const ExtraplanarRouteStep &entry)
{
	if (program == nullptr || program->actions_used_flags != TRPAUF_SLOT_ACQUIRE || GetBuriedLegacySignal(entry) != ExtraplanarLegacySignal::None) return false;
	/* Release-on-reserve uses the same action flag. It must not release an
	 * existing protection early as a side effect of an arrival announcement. */
	for (const auto &item : TraceRestrictInstructionIterateWrapper(program->items)) {
		const auto command = item.Instruction();
		if (command.GetType() == TRIT_SLOT_GROUP || (command.GetType() == TRIT_SLOT &&
				command.GetCombinedAuxCondOpField() != TRSCOF_ACQUIRE_TRY)) return false;
	}
	return true;
}

std::optional<uint16_t> ExtraplanarSignalSpeedTrack(const ExtraplanarRouteStep &step)
{
	const int level = std::min(step.entry_level, step.exit_level);
	const auto *rail = FindExtraplanarRailPieceConst(level, step.tile);
	if (rail == nullptr || !HasBit(rail->signals, step.direction)) return std::nullopt;
	return GetExtraplanarSignalSpeedKey(level, TrackdirToTrack(step.direction));
}

std::map<VehicleID, UndergroundDetectorApproach> _underground_detector_approaches;

void RecordBlockedDetectorApproach(const Train *train, const std::vector<ExtraplanarRouteStep> &route)
{
	if (route.empty()) return;
	const auto &entry = route.front();
	if (!IsExtraplanarReservationDetector(ExtraplanarProgramFacing(entry), entry)) return;
	for (size_t i = 0; i < route.size(); ++i) {
		const auto &piece = route[i];
		if (i != 0 && ExtraplanarSignalStyle(piece)) break;
		for (const auto &[owner, claim] : _underground_reservations.Claims()) {
			if (owner == train->index) continue;
			if (std::none_of(claim.route.begin() + claim.first, claim.route.begin() + claim.end, [&](const auto &other) {
				return piece.direction == other.direction && piece.ConflictsWith(other);
			})) continue;
			_underground_detector_approaches[train->index] = {entry.tile, train->dest_tile, train->cur_real_order_index,
					train->current_order.GetDestination().base(), static_cast<uint8_t>(train->current_order.GetType())};
			return;
		}
	}
}

bool IsPredictedDetectorTarget(const Train *train, TraceRestrictSlotID slot)
{
	auto it = _underground_detector_approaches.find(train->index);
	if (it == _underground_detector_approaches.end()) return false;
	const auto &approach = it->second;
	if (train->vehstatus.Any({VehState::Stopped, VehState::Crashed}) || train->dest_tile != approach.destination ||
			train->cur_real_order_index != approach.order_index || train->current_order.GetType() != approach.order_type ||
			train->current_order.GetDestination().base() != approach.order_destination) return false;
	const auto portal = GetExtraplanarPortalInfo(approach.entry);
	if (!portal.has_value()) return false;
	const ExtraplanarRouteStep entry{approach.entry, DiagDirToDiagTrackdir(portal->inward_dir), portal->level, portal->level};
	const auto *program = ExtraplanarProgramFacing(entry);
	if (!IsExtraplanarReservationDetector(program, entry)) return false;
	const auto *rail = GetExtraplanarRailPieceExact(portal->level, entry.tile);
	if (rail == nullptr) return false;
	TraceRestrictProgramInput input(entry.tile, entry.direction, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
	input.buried_signal_owner = static_cast<Owner>(rail->owner);
	input.buried_signal_level = portal->level;
	TraceRestrictWaitPrediction probe{slot};
	TraceRestrictProgramResult ignored;
	program->Execute(train, input, ignored, &probe);
	return probe.matched;
}

/** A non-blocking slot detector announces a train when the incoming PBS path
 * commits. Front and rear passage actions keep their own physical timing. */
void AnnounceBuriedPortalReservation(const Train *train, const ExtraplanarRouteStep &entry)
{
	if (!IsExtraplanarPortal(entry) || IsExtraplanarPortalExit(entry)) return;
	auto approach = _underground_detector_approaches.find(train->index);
	if (approach != _underground_detector_approaches.end() && approach->second.entry == entry.tile) {
		_underground_detector_approaches.erase(approach);
	}
	const auto *program = ExtraplanarProgramFacing(entry);
	if (!IsExtraplanarReservationDetector(program, entry)) return;
	const auto &announced = _underground_reservations.Claims().at(train->index).announced_entries;
	if (std::ranges::find(announced, entry.tile) != announced.end()) return;
	if (ReserveBuriedSignalProgram(train->index, entry)) _underground_reservations.MarkEntryAnnounced(train->index, entry.tile);
}

bool IsChainedExtraplanarPortalExit(const std::vector<ExtraplanarRouteStep> &route, size_t index)
{
	return index + 1 < route.size() && IsExtraplanarPortalExit(route[index]) &&
			IsExtraplanarPortal(route[index + 1]) && !IsExtraplanarPortalExit(route[index + 1]) &&
			route[index + 1].Continues(route[index]);
}

bool StageExtraplanarSignalPass(const Train *train, const ExtraplanarRouteStep &step)
{
	const auto *program = ExtraplanarProgramFacing(step);
	if (program == nullptr) return true;
	const auto legacy = GetBuriedLegacySignal(step);
	if (legacy == ExtraplanarLegacySignal::PbsOutlet && !CanPassBuriedLegacyOutlet(train, step)) return false;
	TraceRestrictProgramInput input(step.tile, step.direction,
			legacy != ExtraplanarLegacySignal::None ? nullptr : &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
	input.buried_signal_level = std::min(step.entry_level, step.exit_level);
	const auto *rail = GetExtraplanarRailPieceExact(input.buried_signal_level, step.tile);
	assert(rail != nullptr);
	input.buried_signal_owner = static_cast<Owner>(rail->owner);
	/* Native simulated entrances with realistic braking acquire ordinary slots
	 * when the incoming reservation ends there, not at front passage. */
	if (legacy != ExtraplanarLegacySignal::EntranceEnd || _settings_game.vehicle.train_braking_model != TBM_REALISTIC) {
		input.permitted_slot_operations = TRPISP_ACQUIRE_TEMP_STATE;
	}
	TraceRestrictProgramResult result;
	program->Execute(train, input, result);
	/* The native outlet tests route denial separately with the directional
	 * predecessor. An action preflight has the native live context instead. */
	const auto blocked = legacy == ExtraplanarLegacySignal::PbsOutlet ? TRPRF_WAIT_AT_PBS : TRPRF_DENY | TRPRF_WAIT_AT_PBS;
	return !(result.flags & blocked);
}

bool ReserveBuriedSignalProgram(VehicleID id, const ExtraplanarRouteStep &step)
{
	if (ExtraplanarProgramFacing(step) == nullptr) return ReserveBuriedPortalExitSignal(id, step);
	const auto *train = Train::Get(id);
	TraceRestrictSlotReservation slots(id);
	if (!StageExtraplanarSignalPass(train, step) || !ReserveBuriedPortalExitSignal(id, step)) return false;
	slots.Commit(train);
	return true;
}

void MarkPreviousBuriedSignalsDirty(const std::vector<ExtraplanarRouteStep> &route, size_t first, size_t end)
{
	if (!_underground_rail_view || _extra_aspects == 0) return;
	uint remaining = GetMaximumSignalAspect();
	while (end > first && remaining != 0) {
		const auto &step = route[--end];
		const auto style = ExtraplanarSignalStyle(step);
		if (!style) continue;
		MarkUndergroundReservationDirty(step);
		if (!HasBit(_signal_style_masks.non_aspect_inc, *style)) --remaining;
	}
}

uint8_t ExtraplanarReservations::GetSignalAspect(TileIndex tile, int level, Trackdir td) const
{
	const auto [begin, end] = this->occupied.equal_range(tile);
	for (auto it = begin; it != end; ++it) {
		const auto &path = this->claims.at(it->second.owner);
		const auto &head = path.route[it->second.step];
		if (head.direction != td || std::min(head.entry_level, head.exit_level) != level) continue;
		const auto style = ExtraplanarSignalStyle(head);
		if (!style) continue;
		if (_extra_aspects == 0 || HasBit(_signal_style_masks.combined_normal_shunt, *style)) return 1;
		uint8_t aspect = 1;
		for (size_t i = it->second.step + 1; i < path.end; ++i) {
			const auto next = ExtraplanarSignalStyle(path.route[i]);
			if (!next) continue;
			if (HasBit(_signal_style_masks.combined_normal_shunt, *next)) return aspect;
			if (!HasBit(_signal_style_masks.non_aspect_inc, *next)) aspect = IncrementAspectForSignal(aspect, false);
			if (aspect == GetMaximumSignalAspect()) return aspect;
		}
		const auto &last = path.route[path.end - 1];
		const Train *owner = Train::GetIfValid(it->second.owner);
		if (owner != nullptr && owner->lookahead && owner->lookahead->flags.Test(TrainReservationLookAheadFlag::BuriedExitApproach) && IsExtraplanarPortalExit(last)) {
			for (const auto &item : owner->lookahead->items) {
				if (item.start >= owner->lookahead->reservation_end_position) break;
				if (item.type != TRLIT_SIGNAL || HasBit(item.data_aux, TRSLAI_BURIED)) continue;
				if (HasBit(item.data_aux, TRSLAI_COMBINED_SHUNT)) break;
				if (!HasBit(item.data_aux, TRSLAI_NO_ASPECT_INC)) aspect = IncrementAspectForSignal(aspect, false);
				if (aspect == GetMaximumSignalAspect()) break;
			}
		}
		return aspect;
	}
	const auto *rail = GetExtraplanarRailPieceExact(level, tile);
	return rail != nullptr && HasBit(rail->auto_green & rail->signals, td) &&
			GetBuriedSignalProgram(*rail, TrackdirToTrack(td)) == nullptr ? 1 : 0;
}

const ExtraplanarReservations::Occupant *ExtraplanarReservations::FindOpposingReservation(VehicleID owner,
		const ExtraplanarRouteStep &step, const std::optional<Occupant> &contact) const
{
	const auto [begin, end] = this->occupied.equal_range(step.tile);
	for (auto it = begin; it != end; ++it) {
		const auto &other = it->second;
		if (other.owner == owner || (contact && other.owner == contact->owner && other.step == contact->step)) continue;
		const auto &blocking = this->GetStep(other);
		if (step.direction == ReverseTrackdir(blocking.direction) && step.ConflictsWith(blocking)) return &other;
	}
	return nullptr;
}

void ExtraplanarReservations::DebugBlockRejection(VehicleID owner, std::string_view reason,
		const ExtraplanarRouteStep &step, size_t index, const Occupant *blocker) const
{
	if (GetDebugLevel(DebugLevelID::buried) < 2) return;
	const Train *train = GetExtraplanarReservationTrain(owner);
	if (train != nullptr && !SampleExtraplanarWait(train)) return;
	if (blocker == nullptr) {
		Debug(buried, 2, "unit={} company={} veh={} buried-rail: block rejected reason={} request={} request_levels={}..{} request_td={} route_index={}",
				ExtraplanarReservationUnit(train), train == nullptr ? INVALID_OWNER : train->owner, owner,
				reason, step.tile, step.entry_level, step.exit_level, static_cast<int>(step.direction), index);
		return;
	}
	const Train *blocker_train = GetExtraplanarReservationTrain(blocker->owner);
	const auto &held = this->GetStep(*blocker);
	const auto &booked = this->claims.at(blocker->owner);
	Debug(buried, 2, "unit={} company={} veh={} buried-rail: block rejected reason={} request={} request_levels={}..{} request_td={} route_index={} "
			"blocker_unit={} blocker_company={} blocker_veh={} blocker_state=reserved blocker={} blocker_levels={}..{} blocker_td={} blocker_index={} blocker_claim=[{},{})/{}",
			ExtraplanarReservationUnit(train), train == nullptr ? INVALID_OWNER : train->owner, owner,
			reason, step.tile, step.entry_level, step.exit_level, static_cast<int>(step.direction), index,
			ExtraplanarReservationUnit(blocker_train), blocker_train == nullptr ? INVALID_OWNER : blocker_train->owner, blocker->owner,
			held.tile, held.entry_level, held.exit_level, static_cast<int>(held.direction), blocker->step, booked.first, booked.end, booked.route.size());
}

bool ExtraplanarReservations::FreeForBlock(VehicleID owner, std::span<const ExtraplanarRouteStep> route, size_t first, size_t end) const
{
	/* Signal edits can change an unbooked route between planning and reservation. */
	for (size_t i = first; i < end; ++i) {
		if (IsWrongWayBuriedSignal(route[i])) {
			this->DebugBlockRejection(owner, "wrong-way-signal", route[i], i);
			return false;
		}
	}
	const auto contact = end == route.size() && first < end ? this->GetContactOccupant(owner, route.back()) : std::nullopt;
	return this->Free(route, first, end, [&](size_t i, const Occupant &other) {
		if (i + 1 == route.size() && contact && other.owner == contact->owner && other.step == contact->step) return true;
		this->DebugBlockRejection(owner, "reserved-track", route[i], i, &other);
		return false;
	});
}

bool ExtraplanarReservations::CanAppendTo(VehicleID owner, std::span<const ExtraplanarRouteStep> retained,
		std::span<const ExtraplanarRouteStep> suffix, bool entering_portal) const
{
	if (suffix.empty()) return true;
	const auto &claim = this->claims.at(owner);
	auto reject = [&](std::string_view reason, const ExtraplanarRouteStep &requested, size_t index, const ExtraplanarRouteStep &blocking,
			VehicleID other, std::string_view state, std::optional<size_t> other_step = std::nullopt) {
		if (GetDebugLevel(DebugLevelID::buried) < 2) return false;
		const Train *train = GetExtraplanarReservationTrain(owner);
		if (train != nullptr && !SampleExtraplanarWait(train)) return false;
		const Train *blocker = GetExtraplanarReservationTrain(other);
		const auto booked = this->claims.find(other);
		const auto range = booked == this->claims.end() ? std::string{"none"} : fmt::format("[{},{})/{}", booked->second.first, booked->second.end, booked->second.route.size());
		Debug(buried, 2, "unit={} company={} veh={} buried-rail: append rejected reason={} claim=[{},{})/{} suffix_index={} suffix_size={} "
				"request={} request_levels={}..{} request_td={} blocker_unit={} blocker_company={} blocker_veh={} "
				"blocker_state={} blocker={} blocker_levels={}..{} blocker_td={} blocker_index={} blocker_claim={}",
				ExtraplanarReservationUnit(train), train == nullptr ? INVALID_OWNER : train->owner, owner, reason,
				claim.first, claim.end, claim.route.size(), index, suffix.size(),
				requested.tile, requested.entry_level, requested.exit_level, static_cast<int>(requested.direction),
				ExtraplanarReservationUnit(blocker), blocker == nullptr ? INVALID_OWNER : blocker->owner, other, state,
				blocking.tile, blocking.entry_level, blocking.exit_level, static_cast<int>(blocking.direction),
				other_step.has_value() ? fmt::format("{}", *other_step) : std::string{"none"}, range);
		return false;
	};

	if (!claim.shared.empty()) {
		for (const auto &step : retained) {
			const auto it = claim.shared.find(GetPhysicalPiece(step));
			if (it != claim.shared.end() && it->second.contact_stop) {
				return reject("contact-stop", suffix.front(), 0, step, it->second.peer, "shared");
			}
		}
	}

	/* Positions must be unique while they can still be occupied. A
	 * return trip may legitimately cross a tile cleared on the outward run.
	 * While a dropped suffix is still pending, every append skips both
	 * checks: the replacement tail may revisit a tile the initial plan
	 * already crossed or that the tail itself crosses. Each block is
	 * checked against the opposing reservations when it is booked. */
	std::set<TileIndex> tiles;
	if (!claim.suffix_discarded) {
		for (const auto &step : retained) tiles.insert(step.tile);
	}
	const auto contact = this->GetContactOccupant(owner, suffix.back());
	if (!claim.suffix_discarded) {
		for (size_t index = 0; index < suffix.size(); ++index) {
			const auto &step = suffix[index];
			if (tiles.insert(step.tile).second) continue;
			if (GetDebugLevel(DebugLevelID::buried) < 2) return false;
			const auto held = std::ranges::find(retained, step.tile, &ExtraplanarRouteStep::tile);
			if (held != retained.end()) {
				return reject("repeat-tile", step, index, *held, owner, "retained", claim.first + (held - retained.begin()));
			}
			const auto earlier = std::ranges::find(suffix.first(index), step.tile, &ExtraplanarRouteStep::tile);
			return reject("repeat-tile", step, index, *earlier, owner, "earlier-candidate", earlier - suffix.begin());
		}
	}
	for (size_t index = 0; index < suffix.size(); ++index) {
		const auto &step = suffix[index];
		const auto allowed = index + 1 == suffix.size() ? contact : std::nullopt;
		if (const auto *blocker = this->FindOpposingReservation(owner, step, allowed); blocker != nullptr) {
			return reject("opposing-route", step, index, this->GetStep(*blocker), blocker->owner, "reserved", blocker->step);
		}
		if (!entering_portal) continue;
		for (const auto &[other, booked] : this->claims) {
			if (other == owner) continue;
			for (size_t i = booked.end; i < booked.route.size(); ++i) {
				const auto &blocking = booked.route[i];
				if (step.direction == ReverseTrackdir(blocking.direction) && step.ConflictsWith(blocking)) {
					return reject("opposing-route", step, index, blocking, other, "planned", i);
				}
			}
		}
	}
	return true;
}

/** A signal on an interior outlet still protects its block and slots,
 * but has no surface rail to book. The surrounding transaction owns the slots. */
static bool ReserveBuriedBlockSignal(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, size_t index)
{
	if (!IsChainedExtraplanarPortalExit(route, index)) return ReserveBuriedSignalProgram(owner, route[index]);
	const auto *train = Train::GetIfValid(owner);
	return train != nullptr && StageExtraplanarSignalPass(train, route[index]);
}

/** Find a legal block end without publishing any track or slot changes.
 * Crossing a rejected waiting position still requires permission to pass its
 * signal and the ability to reserve every piece to the next stopping point. */
std::optional<ExtraplanarReservations::BlockPlan> ExtraplanarReservations::PlanBlock(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, size_t from)
{
	const Train *train = Train::GetIfValid(owner);
	const auto reject = [&](std::string_view reason, size_t index) -> std::optional<BlockPlan> {
		this->DebugBlockRejection(owner, reason, route[index], index);
		return std::nullopt;
	};
	size_t end = NextSignal(route, from);
	if (!this->FreeForBlock(owner, route, from, end)) return std::nullopt;
	while (end < route.size()) {
		const auto &step = route[end];
		const auto *program = ExtraplanarProgramFacing(step);
		if (program == nullptr || GetBuriedLegacySignal(step) == ExtraplanarLegacySignal::PbsOutlet ||
				!(program->actions_used_flags & (TRPAUF_PBS_RES_END_WAIT | TRPAUF_PBS_RES_END_SLOT))) break;
		if (train == nullptr) return reject("missing-train", end);

		{
			TraceRestrictSlotReservation candidate(owner);
			TraceRestrictProgramInput input(step.tile, step.direction, &VehiclePosTraceRestrictPreviousSignalCallback, nullptr);
			input.buried_signal_level = std::min(step.entry_level, step.exit_level);
			const auto *signal_rail = GetExtraplanarRailPieceExact(input.buried_signal_level, step.tile);
			assert(signal_rail != nullptr);
			input.buried_signal_owner = static_cast<Owner>(signal_rail->owner);
			input.permitted_slot_operations = TRPISP_PBS_RES_END_TEMP;
			TraceRestrictProgramResult result;
			program->Execute(train, input, result);
			if (!(result.flags & TRPRF_PBS_RES_END_WAIT)) {
				candidate.Commit(train);
				break;
			}
		}

		if (IsExtraplanarPortalExit(step) && !IsChainedExtraplanarPortalExit(route, end)) {
			if (end + 1 != route.size() || !step.Continues(route[end - 1])) return reject("disconnected-outlet", end);
			if (!this->FreeForBlock(owner, route, end, end + 1)) return std::nullopt;
			if (!StageExtraplanarSignalPass(train, step)) return reject("outlet-program", end);
			return BlockPlan{end, true};
		}
		const size_t next = NextSignal(route, end);
		if (!this->FreeForBlock(owner, route, end, next)) return std::nullopt;
		for (size_t i = end; i < next; ++i) {
			const auto &piece = route[i];
			if (!piece.Continues(route[i - 1])) return reject("disconnected-track", i);
			if (IsExtraplanarPortal(piece)) {
				/* No implicit surface continuation across an unprotected exit. */
				if (IsExtraplanarPortalExit(piece) && i + 1 < route.size() && !IsChainedExtraplanarPortalExit(route, i)) return reject("unprotected-outlet", i);
				continue;
			}
			const auto *rail = FindExtraplanarRailPiece(piece);
			if (rail == nullptr || !(rail->bits & TrackToTrackBits(TrackdirToTrack(piece.direction)))) return reject("missing-track", i);
		}
		if (!ReserveBuriedBlockSignal(owner, route, end)) return reject("signal-program", end);
		end = next;
	}
	/* Protect the facing signal track too, as IsWaitingPositionFree does
	 * for a surface PBS head. Do not acquire it as part of this block. */
	if (end < route.size() && !this->Free(route, end, end + 1)) return reject("signal-occupied", end);
	return BlockPlan{end, false};
}

std::optional<size_t> ExtraplanarReservations::ProbeSignalEnd(const Train &train, const std::vector<ExtraplanarRouteStep> &route)
{
	if (route.empty()) return std::nullopt;
	TraceRestrictSlotReservation probe(train.index);
	const auto plan = this->PlanBlock(train.index, route, 0);
	if (!plan) return std::nullopt;
	if (plan->requires_surface) return 0;
	if (plan->end == route.size()) {
		const auto &exit = route.back();
		if (!IsExtraplanarPortalExit(exit) || !IsSafeWaitingPosition(&train, exit.tile, exit.direction, false, _settings_game.pf.forbid_90_deg)) return 0;
		if (!IsWaitingPositionFree(&train, exit.tile, exit.direction, _settings_game.pf.forbid_90_deg)) return std::nullopt;
		return plan->end;
	}
	uint length = 0;
	for (const auto &step : std::span(route).first(plan->end)) length += BuriedTrackLength(step);
	return length >= train.gcache.cached_total_length ? plan->end : 0;
}

void ExtraplanarReservations::RollbackBlock(VehicleID owner, Claim &path, size_t previous_end)
{
	while (path.end > previous_end) {
		const size_t step = --path.end;
		path.ForgetPortal(path.route[step]);
		this->ForgetSharedPiece(owner, path.route[step]);
		const auto [begin, end] = this->occupied.equal_range(path.route[step].tile);
		const auto found = std::find_if(begin, end, [&](const auto &entry) {
			return entry.second.owner == owner && entry.second.step == step;
		});
		assert(found != end);
		this->occupied.erase(found);
		MarkUndergroundReservationChanged(path.route[step]);
	}
}

bool ExtraplanarReservations::JoinRequiredOutlet(VehicleID owner, size_t outlet)
{
	auto &claim = this->claims.at(owner);
	if (!ReserveBuriedPortalExitSignal(owner, claim.route[outlet], true)) return false;
	this->CommitBlock(owner, claim, outlet + 1);
	auto *train = Train::Get(owner);
	if (train->UsingRealisticBraking()) FillTrainReservationLookAhead(train);
	return true;
}

bool ExtraplanarReservations::TryReserveDepotDeparture(const Train &train, TileIndex tile, int16_t level)
{
	if (train.Primary() != &train || train.cur_speed != 0 || train.subspeed != 0) return false;
	if (FindBuriedRailDepot(tile, level) == nullptr || !IsEntireConsistShelteredAt(train, tile, level)) return false;
	const auto route = PlanBuriedRailDepotDeparture(train, tile, level);
	if (route.size() < 2 || (IsExtraplanarPortal(route[1]) && (route.size() != 2 || !IsExtraplanarPortalExit(route[1])))) return false;
	return this->TryReserveInitial(train.index, route, nullptr, true);
}

bool ExtraplanarReservations::TryReserve(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, TileIndex *required_outlet)
{
	return this->TryReserveInitial(owner, route, required_outlet, false);
}

bool ExtraplanarReservations::TryReserveInitial(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, TileIndex *required_outlet, bool depot_departure)
{
	if (owner == VehicleID::Invalid() || route.empty() || this->claims.contains(owner)) return false;
	TraceRestrictSlotReservation slots(owner);
	size_t from = 0;
	if (depot_departure && NextSignal(route, 0) == 1) {
		/* A depot-only reservation cannot authorise departure. Treat the
		 * adjacent signal as the departure signal within the same attempt. */
		const Train *train = Train::GetIfValid(owner);
		if (train == nullptr || !this->Free(route, 0, 1) || !StageExtraplanarSignalPass(train, route[1])) return false;
		from = 1;
	}
	const auto plan = this->PlanBlock(owner, route, from);
	if (!plan) return false;
	/* Do not publish a depot-only block or a deferred surface request. */
	if (depot_departure && (plan->end < 2 || plan->requires_surface)) return false;

	/* Do not admit opposing trains into successive blocks of a single track. */
	for (const auto &[other, claim] : this->claims) {
		if (claim.end == claim.route.size() && plan->end == route.size()) continue;
		for (size_t i = claim.first; i < claim.route.size(); ++i) {
			const auto &piece = claim.route[i];
			if (std::ranges::any_of(route, [&](const auto &step) {
				return step.direction == ReverseTrackdir(piece.direction) && step.ConflictsWith(piece);
			})) return false;
		}
	}
	const bool deferred = plan->requires_surface && required_outlet != nullptr;
	const auto contact = plan->end == route.size() && plan->end > 0 ? this->GetContactOccupant(owner, route.back()) : std::nullopt;
	if (!this->Restore(owner, route, 0, plan->end + deferred, contact ? &*contact : nullptr)) return false;
	if (depot_departure && IsExtraplanarPortalExit(route[1])) {
		/* With no intermediate rail, book native PBS before exposing the
		 * first vehicle. A refused join must leave the entire train in depot. */
		auto *train = Train::Get(owner);
		const auto &path = this->claims.at(owner).route;
		auto previous = std::move(train->lookahead);
		/* The sheltered nose can still face the inbound direction. */
		const auto *front = train->GetMovingFront();
		const int distance = std::max(0, GetTileMarginInFrontOfTrain(front, front->x_pos, front->y_pos, TrackdirToDirection(path[0].direction)));
		if (!ReserveBuriedExitAhead(train, &path[0], &path[1], true, distance)) {
			train->lookahead = std::move(previous);
			this->ReleaseThrough(owner, route.size());
			return false;
		}
	}
	if (plan->requires_surface) {
		if (deferred) {
			*required_outlet = route[plan->end].tile;
		} else if (!this->JoinRequiredOutlet(owner, plan->end)) {
			this->ReleaseThrough(owner, route.size());
			return false;
		}
	}
	slots.Commit(Train::GetIfValid(owner));
	return true;
}

bool ExtraplanarReservations::TryReserveFollowingPortal(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, TileIndex *required_outlet)
{
	if (route.empty()) return false;
	TraceRestrictSlotReservation slots(owner);
	const auto plan = this->PlanBlock(owner, route, 0);
	if (!plan || !this->Append(owner, route, true)) return false;
	auto &claim = this->claims.at(owner);
	const size_t end = claim.end + plan->end;
	const bool deferred = plan->requires_surface && required_outlet != nullptr;
	this->CommitBlock(owner, claim, end + deferred);
	if (plan->requires_surface) {
		if (deferred) {
			*required_outlet = route[plan->end].tile;
		} else if (!this->JoinRequiredOutlet(owner, end)) {
			this->RollbackFollowingPortal(owner, route.size());
			return false;
		}
	}
	slots.Commit(Train::GetIfValid(owner));
	return true;
}

bool ExtraplanarReservations::ExtendAtSignal(VehicleID owner)
{
	auto &claim = this->claims.at(owner);
	if (claim.end >= claim.route.size()) return true;
	/* Plans can coexist. Recheck against actual opposing reservations before
	 * each extension so neither train advances towards a held opposing route. */
	if (this->claims.size() > 1) {
		const auto contact = this->GetContactOccupant(owner, claim.route.back());
		for (size_t i = claim.end; i < claim.route.size(); ++i) {
			const auto allowed = i + 1 == claim.route.size() ? contact : std::nullopt;
			if (const auto *blocker = this->FindOpposingReservation(owner, claim.route[i], allowed); blocker != nullptr) {
				this->DebugBlockRejection(owner, "opposing-reservation-ahead", claim.route[i], i, blocker);
				return false;
			}
		}
	}
	const auto &start = claim.route[claim.end];
	TraceRestrictSlotReservation slots(owner);
	const bool outlet = IsExtraplanarPortalExit(start) && !IsChainedExtraplanarPortalExit(claim.route, claim.end);
	if (!outlet && !ReserveBuriedBlockSignal(owner, claim.route, claim.end)) {
		this->DebugBlockRejection(owner, "signal-program", start, claim.end);
		return false;
	}
	const auto plan = this->PlanBlock(owner, claim.route, claim.end);
	if (!plan) return false;
	if (outlet && !ReserveBuriedSignalProgram(owner, start)) {
		this->DebugBlockRejection(owner, "outlet-signal", start, claim.end);
		return false;
	}
	const auto previous_end = claim.end;
	this->CommitBlock(owner, claim, plan->end);
	if (plan->requires_surface && !this->JoinRequiredOutlet(owner, plan->end)) {
		this->DebugBlockRejection(owner, "surface-continuation", claim.route[plan->end], plan->end);
		this->RollbackBlock(owner, claim, previous_end);
		return false;
	}
	if (!outlet && !plan->requires_surface && plan->end == claim.route.size() && IsExtraplanarPortalExit(claim.route.back())) {
		/* A signal inside a tunnel must not clear just to the mouth. A
		 * following crossing can compact the released prefix, so roll back
		 * relative to the first occupied piece, not a stale route index. */
		const auto kept = previous_end - claim.first;
		const auto &exit = claim.route.back();
		auto *train = Train::Get(owner);
		const bool stop = IsSafeWaitingPosition(train, exit.tile, exit.direction, true, _settings_game.pf.forbid_90_deg);
		if (!(stop ? IsWaitingPositionFree(train, exit.tile, exit.direction, _settings_game.pf.forbid_90_deg) :
				ReserveBuriedPortalExitSignal(owner, exit, true))) {
			this->RollbackBlock(owner, claim, claim.first + kept);
			return false;
		}
		if (!stop && train->UsingRealisticBraking()) FillTrainReservationLookAhead(train);
	}
	slots.Commit(Train::GetIfValid(owner));
	return true;
}
