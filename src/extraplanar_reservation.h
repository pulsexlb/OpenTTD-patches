/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_reservation.h Shared reservation state machine for extraplanar rail networks. */

#ifndef EXTRAPLANAR_RESERVATION_H
#define EXTRAPLANAR_RESERVATION_H

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "direction_func.h"
#include "extraplanar_rail.h"
#include "map_func.h"
#include "tile_map.h"
#include "track_func.h"
#include "vehicle_type.h"

struct TraceRestrictProgram;

bool IsWrongWayBuriedSignal(const ExtraplanarRouteStep &step);
bool ReserveBuriedSignalProgram(VehicleID train, const ExtraplanarRouteStep &step);
void AnnounceBuriedPortalReservation(const Train *train, const ExtraplanarRouteStep &entry);
void RecoverDetachedPortalPrefix(const Train *train);
void ReleaseBuriedSignalAtTail(VehicleID train, const ExtraplanarRouteStep &step);
void MarkUndergroundReservationDirty(const ExtraplanarRouteStep &piece);
void MarkUndergroundReservationChanged(const ExtraplanarRouteStep &piece);
void MarkPreviousBuriedSignalsDirty(const std::vector<ExtraplanarRouteStep> &route, size_t first, size_t end);

/* Shared signal/portal helpers used by the reservation engine and train controller. */
std::optional<uint8_t> ExtraplanarSignalStyle(const ExtraplanarRouteStep &step);
const TraceRestrictProgram *ExtraplanarProgramFacing(const ExtraplanarRouteStep &step);
bool IsExtraplanarReservationDetector(const TraceRestrictProgram *program, const ExtraplanarRouteStep &entry);
std::optional<uint16_t> ExtraplanarSignalSpeedTrack(const ExtraplanarRouteStep &step);
bool StageExtraplanarSignalPass(const Train *train, const ExtraplanarRouteStep &step);
bool ReserveBuriedPortalExitSignal(VehicleID id, const ExtraplanarRouteStep &step, bool must_join = false);
bool ReserveBuriedExitAhead(Train *train, const ExtraplanarRouteStep *here, const ExtraplanarRouteStep *mouth,
		bool required = false, std::optional<int> surface_distance = {}, bool *exit_unreachable = nullptr);
int GetTileMarginInFrontOfTrain(const Train *v, int x_pos, int y_pos, Direction vdir);

/** A committed extraplanar path. The caller advances first only after the rear
 * of the last vehicle clears the corresponding rail piece. */
class ExtraplanarReservations {
	using PhysicalPiece = std::tuple<TileIndex, Track, int16_t, int16_t>;
	struct SharedPiece {
		VehicleID peer;
		bool contact_stop; ///< The approaching train may not extend past this coupling contact.
	};
	struct Claim {
		std::vector<ExtraplanarRouteStep> route;
		size_t first = 0;
		size_t end = 0; ///< First piece beyond the last reserved block.
		TileIndex joined_exit = INVALID_TILE; ///< Most recently joined native PBS continuation.
		std::vector<TileIndex> earlier_exits{};
		std::vector<TileIndex> announced_entries{}; ///< Detector actions already executed at committed portal entries.
		std::map<PhysicalPiece, SharedPiece> shared{}; ///< Reciprocal grants on exact, direction-independent pieces.
		bool suffix_discarded = false; ///< A planned unbooked tail was dropped and still needs replanning.
		bool HasJoinedExit(TileIndex tile) const
		{
			return tile != INVALID_TILE && (tile == joined_exit || std::ranges::find(earlier_exits, tile) != earlier_exits.end());
		}
		void AddJoinedExit(TileIndex exit)
		{
			if (exit == INVALID_TILE || this->HasJoinedExit(exit)) return;
			if (this->joined_exit != INVALID_TILE) this->earlier_exits.push_back(this->joined_exit);
			this->joined_exit = exit;
		}
		void ForgetExit(TileIndex tile)
		{
			std::erase(earlier_exits, tile);
			if (tile != joined_exit) return;
			joined_exit = earlier_exits.empty() ? INVALID_TILE : earlier_exits.back();
			if (!earlier_exits.empty()) earlier_exits.pop_back();
		}
		void ForgetPortal(const ExtraplanarRouteStep &step)
		{
			/* Releasing a different level at the same coordinates does not
			 * release the portal or its detector. */
			if (!IsExtraplanarPortal(step)) return;
			if (IsExtraplanarPortalExit(step)) {
				this->ForgetExit(step.tile);
			} else {
				std::erase(this->announced_entries, step.tile);
			}
		}
	};
	struct Occupant {
		VehicleID owner;
		size_t step;
	};
	struct CoupleContact {
		VehicleID waiting;
		ExtraplanarRouteStep goal;
	};
	std::map<VehicleID, Claim> claims;
	std::multimap<TileIndex, Occupant> occupied;
	std::map<VehicleID, CoupleContact> couple_contacts; ///< Uncommitted approach authorisations, by approaching train.

	static PhysicalPiece GetPhysicalPiece(const ExtraplanarRouteStep &step)
	{
		return {step.tile, TrackdirToTrack(step.direction), std::min(step.entry_level, step.exit_level), std::max(step.entry_level, step.exit_level)};
	}

	static bool SameStep(const ExtraplanarRouteStep &a, const ExtraplanarRouteStep &b)
	{
		return a.tile == b.tile && a.direction == b.direction && a.entry_level == b.entry_level && a.exit_level == b.exit_level;
	}

	static std::span<const ExtraplanarRouteStep> Reserved(const Claim &claim)
	{
		return std::span(claim.route).subspan(claim.first, claim.end - claim.first);
	}

	const ExtraplanarRouteStep &GetStep(const Occupant &occupant) const
	{
		return this->claims.at(occupant.owner).route[occupant.step];
	}

	auto FindOccupied(VehicleID owner, size_t step, TileIndex tile)
	{
		const auto [begin, end] = this->occupied.equal_range(tile);
		const auto found = std::find_if(begin, end, [=](const auto &item) {
			return item.second.owner == owner && item.second.step == step;
		});
		assert(found != end);
		return found;
	}

	/** Copy portal state, not its side effects. Only identical, still-held portal faces carry it. */
	static void KeepPortals(Claim &to, const Claim &from)
	{
		const auto has_portal = [&](TileIndex tile, bool exit) {
			return std::ranges::any_of(Reserved(to), [=](const auto &step) {
				return step.tile == tile && IsExtraplanarPortal(step) && IsExtraplanarPortalExit(step) == exit;
			});
		};
		for (TileIndex exit : from.earlier_exits) {
			if (has_portal(exit, true)) to.AddJoinedExit(exit);
		}
		if (from.joined_exit != INVALID_TILE && has_portal(from.joined_exit, true)) to.AddJoinedExit(from.joined_exit);
		for (TileIndex entry : from.announced_entries) {
			if (has_portal(entry, false) && std::ranges::find(to.announced_entries, entry) == to.announced_entries.end()) {
				to.announced_entries.push_back(entry);
			}
		}
	}

	static size_t NextSignal(const std::vector<ExtraplanarRouteStep> &route, size_t from)
	{
		for (size_t i = from + 1; i < route.size(); ++i) {
			const auto &step = route[i];
			if (i + 1 == route.size() && !IsExtraplanarPortalExit(step)) break;
			const auto *rail = FindExtraplanarRailPiece(step);
			if (rail != nullptr && HasBit(rail->signals, step.direction)) return i;
		}
		return route.size();
	}

	struct BlockPlan {
		size_t end;
		bool requires_surface;
	};
	std::optional<BlockPlan> PlanBlock(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, size_t from);
	bool TryReserveInitial(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, TileIndex *required_outlet, bool depot_departure);
	bool JoinRequiredOutlet(VehicleID owner, size_t outlet);
	void RollbackBlock(VehicleID owner, Claim &path, size_t previous_end);

	template <typename Ignore>
	bool Free(std::span<const ExtraplanarRouteStep> route, size_t first, size_t end, Ignore ignore) const
	{
		for (size_t i = first; i < end; ++i) {
			const auto [a, b] = this->occupied.equal_range(route[i].tile);
			for (auto it = a; it != b; ++it) {
				const auto &other = it->second;
				if (route[i].ConflictsWith(this->GetStep(other)) && !ignore(i, other)) return false;
			}
		}
		return true;
	}

	bool Free(std::span<const ExtraplanarRouteStep> route, size_t first, size_t end) const
	{
		return this->Free(route, first, end, [](size_t, const Occupant &) { return false; });
	}

	/** A coupling contact is the only overlapping piece at the named endpoint. */
	std::optional<Occupant> FindContactOccupant(VehicleID waiting, const ExtraplanarRouteStep &goal) const
	{
		std::optional<Occupant> target;
		const auto [a, b] = this->occupied.equal_range(goal.tile);
		for (auto it = a; it != b; ++it) {
			const auto &other = it->second;
			const auto &piece = this->GetStep(other);
			if (!goal.ConflictsWith(piece)) continue;
			if (target.has_value() || other.owner != waiting || GetPhysicalPiece(goal) != GetPhysicalPiece(piece)) return std::nullopt;
			target = other;
		}
		return target;
	}

	std::optional<Occupant> GetContactOccupant(VehicleID moving, const ExtraplanarRouteStep &goal) const
	{
		const auto contact = this->couple_contacts.find(moving);
		if (contact == this->couple_contacts.end() || !SameStep(contact->second.goal, goal)) return std::nullopt;
		return this->FindContactOccupant(contact->second.waiting, goal);
	}

	bool FreeForBlock(VehicleID owner, std::span<const ExtraplanarRouteStep> route, size_t first, size_t end) const;
	const Occupant *FindOpposingReservation(VehicleID owner, const ExtraplanarRouteStep &step, const std::optional<Occupant> &contact = std::nullopt) const;
	void DebugBlockRejection(VehicleID owner, std::string_view reason, const ExtraplanarRouteStep &step, size_t index, const Occupant *blocker = nullptr) const;

	void SharePiece(VehicleID owner, VehicleID peer, const ExtraplanarRouteStep &step, bool contact_stop)
	{
		const auto key = GetPhysicalPiece(step);
		this->claims.at(owner).shared.emplace(key, SharedPiece{peer, contact_stop});
		this->claims.at(peer).shared.emplace(key, SharedPiece{owner, false});
	}

	/** Remove active sharing on a released piece and discard stale approach grants. */
	void ForgetSharedPiece(VehicleID owner, const ExtraplanarRouteStep &step)
	{
		if (this->couple_contacts.empty() && this->claims.at(owner).shared.empty()) return;
		const auto key = GetPhysicalPiece(step);
		auto &shared = this->claims.at(owner).shared;
		const auto found = shared.find(key);
		if (found != shared.end()) {
			this->claims.at(found->second.peer).shared.erase(key);
			shared.erase(found);
		}
		std::erase_if(this->couple_contacts, [&](const auto &item) {
			return item.second.waiting == owner && GetPhysicalPiece(item.second.goal) == key;
		});
	}

	void AddOccupancy(VehicleID owner, const Claim &claim)
	{
		for (size_t i = claim.first; i < claim.end; ++i) {
			this->occupied.emplace(claim.route[i].tile, Occupant{owner, i});
			MarkUndergroundReservationChanged(claim.route[i]);
		}
	}

	void CommitBlock(VehicleID owner, Claim &claim, size_t end)
	{
		MarkPreviousBuriedSignalsDirty(claim.route, claim.first, claim.end);
		if (end > claim.end && end == claim.route.size()) {
			if (const auto target = this->GetContactOccupant(owner, claim.route.back())) {
				this->SharePiece(owner, target->owner, claim.route.back(), true);
				this->couple_contacts.erase(owner);
			}
		}
		for (size_t i = claim.end; i < end; ++i) {
			this->occupied.emplace(claim.route[i].tile, Occupant{owner, i});
			MarkUndergroundReservationChanged(claim.route[i]);
		}
		claim.end = end;
	}

	bool CanAppendTo(VehicleID owner, std::span<const ExtraplanarRouteStep> retained, std::span<const ExtraplanarRouteStep> suffix, bool entering_portal = false) const;

	/** Drop the forward reservation only, leaving the claim and its held prefix in place. */
	void ReleaseSuffix(VehicleID owner, Claim &claim, size_t end)
	{
		MarkPreviousBuriedSignalsDirty(claim.route, claim.first, claim.end);
		while (claim.end > end) {
			const size_t i = --claim.end;
			const auto &piece = claim.route[i];
			this->occupied.erase(this->FindOccupied(owner, i, piece.tile));
			this->ForgetSharedPiece(owner, piece);
			claim.ForgetPortal(piece);
			MarkUndergroundReservationChanged(piece);
		}
	}

public:
	struct SavedShare {
		size_t step;
		VehicleID peer;
		bool contact_stop;
	};

	struct SavedCoupleContact {
		VehicleID waiting;
		ExtraplanarRouteStep goal;
	};

	struct SavedClaim {
		VehicleID owner;
		std::vector<ExtraplanarRouteStep> route;
		size_t first;
		size_t end;
		TileIndex joined_exit = INVALID_TILE;
		std::vector<TileIndex> earlier_exits{};
		std::vector<TileIndex> announced_entries{};
		std::vector<SavedShare> shared{};
		bool suffix_discarded = false;
		std::optional<SavedCoupleContact> couple_contact{};
	};

	const auto &Claims() const { return this->claims; }

	bool HasPendingCoupleContacts() const { return !this->couple_contacts.empty(); }

	bool GetSavedCoupleContact(VehicleID owner, SavedCoupleContact &out) const
	{
		const auto contact = this->couple_contacts.find(owner);
		if (contact == this->couple_contacts.end()) return false;
		out = SavedCoupleContact{contact->second.waiting, contact->second.goal};
		return true;
	}

	/** Whether the step is this train's pending coupling contact goal. It is
	 * occupied by the waiting train, so it is not a conflicting platform. */
	bool IsCoupleContactGoal(VehicleID owner, const ExtraplanarRouteStep &step) const
	{
		const auto contact = this->couple_contacts.find(owner);
		return contact != this->couple_contacts.end() && SameStep(contact->second.goal, step);
	}

	bool HasSharedPieces() const
	{
		return std::ranges::any_of(this->claims, [](const auto &item) { return !item.second.shared.empty(); });
	}

	std::vector<SavedShare> GetSavedShares(VehicleID owner) const
	{
		std::vector<SavedShare> result;
		const auto &claim = this->claims.at(owner);
		if (claim.shared.empty()) return result;
		for (size_t i = claim.first; i < claim.end; ++i) {
			const auto share = claim.shared.find(GetPhysicalPiece(claim.route[i]));
			if (share != claim.shared.end()) result.push_back({i, share->second.peer, share->second.contact_stop});
		}
		return result;
	}

	void MarkEntryAnnounced(VehicleID owner, TileIndex entry)
	{
		auto &entries = this->claims.at(owner).announced_entries;
		if (std::ranges::find(entries, entry) == entries.end()) entries.push_back(entry);
	}

	void SetJoinedExit(VehicleID owner, TileIndex exit)
	{
		this->claims.at(owner).AddJoinedExit(exit);
	}

	void ForgetJoinedExit(VehicleID owner, TileIndex exit)
	{
		this->claims.at(owner).ForgetExit(exit);
	}

	bool IsFree(std::span<const ExtraplanarRouteStep> route) const { return this->Free(route, 0, route.size()); }
	/** Occupancy lookup for planning. The caller's own claim is not an obstacle;
	 * shared contact pieces still are, exactly as in a normal reservation test. */
	bool IsFreeFor(VehicleID owner, const ExtraplanarRouteStep &step) const
	{
		return this->Free(std::span(&step, 1), 0, 1, [owner](size_t, const Occupant &other) {
			return other.owner == owner;
		});
	}
	bool HasOpposingReservation(VehicleID owner, const ExtraplanarRouteStep &step) const { return this->FindOpposingReservation(owner, step) != nullptr; }

	/** Derive the displayed aspect of a layered head from the claim that owns it.
	 *
	 * @todo Layered block signalling is intentionally not aligned with the
	 * surface system yet. There is no stored per-head SignalState: a head only
	 * shows an aspect when a claim already covers it, and the aspect chain is
	 * read from that claim. The native block walker (ExploreSegment) does visit
	 * buried pieces and derives auto_green for unreserved one-way heads, but
	 * the planner only sees reservation occupancy through
	 * EvaluateBuriedOccupancyPenalty, never a red signal, pre-signal or aspect.
	 * Aligning this fully needs a SignalState per ExtraplanarRailPiece head,
	 * updates through UpdateSignalsAroundSegment, save/load support and search
	 * costs based on that state. Deferred because it re-imports the native
	 * signal update/staleness bug class and changes the save format. */
	uint8_t GetSignalAspect(TileIndex tile, int level, Trackdir td) const;

	/** Preview a block without acquiring track or slots. A blocked path
	 * returns nullopt, zero means to keep searching beyond the exit. */
	std::optional<size_t> ProbeSignalEnd(const Train &train, const std::vector<ExtraplanarRouteStep> &route);

	/** Can the entire train wait before the first protected extraplanar signal? */
	bool HasEntryWaitingPosition(const std::vector<ExtraplanarRouteStep> &route, uint train_length) const
	{
		const size_t end = NextSignal(route, 0);
		if (end == route.size()) return false;
		uint length = 0;
		for (size_t step = 0; step < end; ++step) {
			length += IsDiagonalTrackdir(route[step].direction) ? TILE_SIZE : TILE_SIZE / 2;
		}
		return length >= train_length;
	}

	TrackBits GetReservedTracks(TileIndex tile, int level) const
	{
		TrackBits tracks = TRACK_BIT_NONE;
		const auto [begin, end] = this->occupied.equal_range(tile);
		for (auto it = begin; it != end; ++it) {
			const auto &piece = this->claims.at(it->second.owner).route[it->second.step];
			if (std::min(piece.entry_level, piece.exit_level) == level) tracks |= TrackToTrackBits(TrackdirToTrack(piece.direction));
		}
		return tracks;
	}

	bool IsDirectionReserved(TileIndex tile, int level, Trackdir td) const
	{
		const auto [begin, end] = this->occupied.equal_range(tile);
		return std::any_of(begin, end, [&](const auto &item) {
			const auto &piece = this->claims.at(item.second.owner).route[item.second.step];
			return piece.direction == td && std::min(piece.entry_level, piece.exit_level) == level;
		});
	}

	bool TryReserve(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, TileIndex *required_outlet = nullptr);

	/** Book the first physical block for a fully sheltered extraplanar consist. */
	bool TryReserveDepotDeparture(const Train &train, TileIndex tile, int16_t level);

	/** The cleared prefix remains part of the driven route but may already be
	 * reserved by a following train. Ordinary claims are always exclusive. */
	bool Restore(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, size_t first, size_t end = SIZE_MAX,
			const Occupant *contact = nullptr)
	{
		if (end == SIZE_MAX) end = route.size();
		if (owner == VehicleID::Invalid() || first >= end || end > route.size() || this->claims.contains(owner)) return false;
		const bool shared_contact = contact != nullptr && end == route.size() && first < end &&
				contact->owner != VehicleID::Invalid() && contact->owner != owner && this->claims.contains(contact->owner) &&
				[&] {
					const auto &other = this->claims.at(contact->owner);
					return contact->step >= other.first && contact->step < other.end;
				}() && GetPhysicalPiece(route.back()) == GetPhysicalPiece(this->GetStep(*contact));
		if (contact != nullptr && !shared_contact) return false;
		bool usable_contact = false;
		const bool free = this->Free(route, first, end, [&](size_t i, const Occupant &other) {
			if (!shared_contact || i + 1 != end) return false;
			if (other.owner != contact->owner || other.step != contact->step) return false;
			usable_contact = true;
			return true;
		});
		if (!free || (shared_contact && !usable_contact)) return false;
		const auto claim = this->claims.emplace(owner, Claim{route, first, end}).first;
		if (usable_contact) this->SharePiece(owner, contact->owner, route.back(), true);
		this->AddOccupancy(owner, claim->second);
		if (usable_contact) this->couple_contacts.erase(owner);
		return true;
	}

	/** Validate all saved ownership and mutual sharing before making any claim live. */
	bool RestoreBatch(std::vector<SavedClaim> records)
	{
		if (!this->claims.empty()) return false;
		ExtraplanarReservations staged;
		for (auto &record : records) {
			if (record.owner == VehicleID::Invalid() || record.first >= record.end || record.end > record.route.size()) return false;
			if (!std::ranges::all_of(record.route, [](const auto &step) { return IsValidTrackdir(step.direction); })) return false;
			Claim claim{std::move(record.route), record.first, record.end, record.joined_exit,
					std::move(record.earlier_exits), std::move(record.announced_entries)};
			/* A dropped tail must stay pending across a save or a join. */
			if (record.suffix_discarded && (claim.end != claim.route.size() || claim.end == 0)) return false;
			claim.suffix_discarded = record.suffix_discarded;
			std::set<VehicleID> peers;
			for (const auto &share : record.shared) {
				if (share.step < claim.first || share.step >= claim.end || share.peer == record.owner || share.peer == VehicleID::Invalid() ||
						(share.contact_stop && share.step + 1 != claim.route.size()) || !peers.insert(share.peer).second ||
						!claim.shared.emplace(GetPhysicalPiece(claim.route[share.step]), SharedPiece{share.peer, share.contact_stop}).second) return false;
			}
			if (!staged.claims.emplace(record.owner, std::move(claim)).second) return false;
		}
		for (const auto &[owner, claim] : staged.claims) {
			for (size_t i = claim.first; i < claim.end; ++i) {
				const auto &piece = claim.route[i];
				staged.occupied.emplace(piece.tile, Occupant{owner, i});
			}
		}
		for (const auto &[owner, claim] : staged.claims) {
			size_t confirmed_shares = 0;
			for (const auto &step : Reserved(claim)) {
				const auto key = GetPhysicalPiece(step);
				const auto share = claim.shared.find(key);
				const auto [a, b] = staged.occupied.equal_range(step.tile);
				bool matched_peer = false;
				for (auto it = a; it != b; ++it) {
					const auto &other = it->second;
					if (other.owner == owner || !step.ConflictsWith(staged.GetStep(other))) continue;
					if (matched_peer || share == claim.shared.end() || other.owner != share->second.peer || GetPhysicalPiece(staged.GetStep(other)) != key) return false;
					const auto &other_shares = staged.claims.at(other.owner).shared;
					const auto reciprocal = other_shares.find(key);
					if (reciprocal == other_shares.end() || reciprocal->second.peer != owner || (share->second.contact_stop && reciprocal->second.contact_stop)) return false;
					matched_peer = true;
				}
				if (matched_peer) ++confirmed_shares;
			}
			if (confirmed_shares != claim.shared.size()) return false;
		}
		for (const auto &record : records) {
			if (!record.couple_contact.has_value()) continue;
			const auto &contact = *record.couple_contact;
			const auto claim = staged.claims.find(record.owner);
			if (claim == staged.claims.end() || contact.waiting == VehicleID::Invalid() ||
					contact.waiting == record.owner || !staged.claims.contains(contact.waiting) ||
					!IsValidTrackdir(contact.goal.direction) || contact.goal.tile >= Map::Size() ||
					IsExtraplanarPortal(contact.goal)) return false;
			/* A contact is an approach authorisation: the waiting train must
			 * still hold the exact piece, and the approach must not own it. */
			if (!staged.FindContactOccupant(contact.waiting, contact.goal)) return false;
			const auto &waiting_claim = staged.claims.at(contact.waiting);
			const auto stored = waiting_claim.shared.find(GetPhysicalPiece(contact.goal));
			if (stored != waiting_claim.shared.end() && stored->second.peer == record.owner) return false;
			staged.couple_contacts.emplace(record.owner, CoupleContact{contact.waiting, contact.goal});
		}
		*this = std::move(staged);
		return true;
	}

	/** Reserve at most one exact endpoint already held by the selected waiting consist.
	 * Nothing is shared until that final piece is actually booked by the approach. */
	bool AuthorizeCoupleContact(VehicleID moving, VehicleID waiting, const ExtraplanarRouteStep &goal)
	{
		const auto claim = this->claims.find(moving);
		if (moving == waiting || !IsValidTrackdir(goal.direction) ||
				goal.tile >= Map::Size() || IsExtraplanarPortal(goal)) return false;
		const auto key = GetPhysicalPiece(goal);
		if (claim != this->claims.end()) {
			for (const auto &[piece, share] : claim->second.shared) {
				if (share.peer == waiting) return piece == key;
			}
		}
		if (!this->FindContactOccupant(waiting, goal)) return false;
		this->couple_contacts.insert_or_assign(moving, CoupleContact{waiting, goal});
		return true;
	}

	void CancelCoupleContact(VehicleID moving) { this->couple_contacts.erase(moving); }

	/** A split consists of two successive slices of the old path, overlapping
	 * at their cut at most. A cleared piece must still be free to reacquire it. */
	bool CanSplit(VehicleID owner, std::span<const ExtraplanarRouteStep> rear, std::span<const ExtraplanarRouteStep> front) const
	{
		const auto found = this->claims.find(owner);
		if (found == this->claims.end() || rear.empty() || front.empty()) return false;
		const auto &claim = found->second;
		const bool shared_cut = SameStep(rear.back(), front.front());
		const size_t rear_prefix = rear.size() - shared_cut;
		if (claim.first >= claim.end || front.size() > claim.end) return false;
		const size_t cut = claim.end - front.size();
		if (rear_prefix > cut || cut - rear_prefix > claim.first ||
				!std::equal(rear.begin(), rear.end(), claim.route.begin() + cut - rear_prefix, SameStep) ||
				!std::equal(front.begin(), front.end(), claim.route.begin() + cut, SameStep)) return false;

		std::multimap<TileIndex, const ExtraplanarRouteStep *> rear_by_tile;
		for (const auto &piece : rear) rear_by_tile.emplace(piece.tile, &piece);
		for (const auto &piece : front) {
			const auto [a, b] = rear_by_tile.equal_range(piece.tile);
			for (auto it = a; it != b; ++it) {
				if (piece.ConflictsWith(*it->second) && !(shared_cut && &piece == &front.front() && it->second == &rear.back())) return false;
			}
		}
		const auto replaced = [=](size_t, const Occupant &other) { return other.owner == owner; };
		return this->Free(rear, 0, rear.size(), replaced) && this->Free(front, 0, front.size(), replaced);
	}

	bool Split(VehicleID owner, VehicleID rear_owner, VehicleID front_owner, const std::vector<ExtraplanarRouteStep> &rear, const std::vector<ExtraplanarRouteStep> &front)
	{
		if (rear_owner == front_owner || rear_owner == VehicleID::Invalid() || front_owner == VehicleID::Invalid() ||
				(rear_owner != owner && this->claims.contains(rear_owner)) || (front_owner != owner && this->claims.contains(front_owner)) ||
				!this->CanSplit(owner, rear, front)) return false;
		const auto &original = this->claims.at(owner);
		Claim back{rear, 0, rear.size()}, nose{front, 0, front.size()};
		KeepPortals(back, original);
		KeepPortals(nose, original);
		const bool shared_cut = SameStep(back.route.back(), nose.route.front());
		/* A duplicated portal exit has one native continuation: it belongs to the front. */
		if (shared_cut && IsExtraplanarPortalExit(back.route.back())) back.ForgetExit(back.route.back().tile);

		this->ReleaseThrough(owner, original.route.size());
		const auto a = this->claims.emplace(rear_owner, std::move(back)).first;
		const auto b = this->claims.emplace(front_owner, std::move(nose)).first;
		if (shared_cut) this->SharePiece(rear_owner, front_owner, a->second.route.back(), false);
		this->AddOccupancy(rear_owner, a->second);
		this->AddOccupancy(front_owner, b->second);
		return true;
	}

	bool CanMerge(VehicleID keeper, VehicleID other, std::span<const ExtraplanarRouteStep> footprint) const
	{
		if (keeper == other || footprint.empty() || !this->claims.contains(keeper) || !this->claims.contains(other)) return false;
		bool has_keeper = false, has_other = false;
		const bool free = this->Free(footprint, 0, footprint.size(), [&](size_t i, const Occupant &occupant) {
			if (occupant.owner != keeper && occupant.owner != other) return false;
			if (GetPhysicalPiece(footprint[i]) == GetPhysicalPiece(this->GetStep(occupant))) {
				(occupant.owner == keeper ? has_keeper : has_other) = true;
			}
			return true;
		});
		if (!free || !has_keeper || !has_other) return false;
		/* Reject interleaved or repeated physical pieces in the new footprint. */
		std::multimap<TileIndex, const ExtraplanarRouteStep *> seen;
		for (const auto &step : footprint) {
			const auto [a, b] = seen.equal_range(step.tile);
			if (std::any_of(a, b, [&](const auto &item) { return step.ConflictsWith(*item.second); })) return false;
			seen.emplace_hint(b, step.tile, &step);
		}
		return std::adjacent_find(footprint.begin(), footprint.end(), [](const auto &a, const auto &b) {
			return !b.Continues(a) && !(IsExtraplanarPortalExit(a) && IsExtraplanarPortal(b) && !IsExtraplanarPortalExit(b));
		}) == footprint.end();
	}

	bool Merge(VehicleID keeper, VehicleID other, const std::vector<ExtraplanarRouteStep> &footprint)
	{
		if (!this->CanMerge(keeper, other, footprint)) return false;
		auto &claim = this->claims.at(keeper);
		const auto &second = this->claims.at(other);
		Claim merged{footprint, 0, footprint.size()};
		/* Rebuild exit order from the surviving route, irrespective of which
		 * vehicle ID was chosen to keep the combined consist. */
		for (const auto &step : footprint) {
			if (IsExtraplanarPortalExit(step) && (claim.HasJoinedExit(step.tile) || second.HasJoinedExit(step.tile))) merged.AddJoinedExit(step.tile);
		}
		KeepPortals(merged, claim);
		KeepPortals(merged, second);
		this->ReleaseThrough(other, second.route.size());
		this->ReleaseSuffix(keeper, claim, claim.first);
		this->CancelCoupleContact(keeper);
		claim = std::move(merged);
		this->AddOccupancy(keeper, claim);
		return true;
	}

	/** Reverse only the occupied part. The next block in the new travel
	 * direction must be acquired normally, including after a save/reload. */
	bool ReverseOccupied(VehicleID owner, TileIndex head, int z, Trackdir motion = INVALID_TRACKDIR)
	{
		const auto it = this->claims.find(owner);
		if (it == this->claims.end()) return false;
		auto &claim = it->second;
		const auto begin = claim.route.begin() + claim.first;
		const auto end = claim.route.begin() + claim.end;
		/* The nose stands on the most recent pass of its directed track. */
		const bool match_direction = IsValidTrackdir(motion);
		const auto front = std::find_if(std::make_reverse_iterator(end), std::make_reverse_iterator(begin), [=](const auto &step) {
			return (!match_direction || step.direction == motion) && step.MatchesPosition(head, z);
		});
		if (front == std::make_reverse_iterator(begin)) return false;
		const auto nose = front.base();
		std::vector<ExtraplanarRouteStep> footprint(begin, nose);
		std::reverse(footprint.begin(), footprint.end());
		for (auto &piece : footprint) {
			piece.direction = ReverseTrackdir(piece.direction);
			std::swap(piece.entry_level, piece.exit_level);
		}
		Claim reversed{std::move(footprint), 0, static_cast<size_t>(nose - begin)};
		KeepPortals(reversed, claim);
		this->ReleaseSuffix(owner, claim, nose - claim.route.begin());
		this->CancelCoupleContact(owner);
		reversed.shared = std::move(claim.shared);
		/* Reversing away from a booked contact does not grant forward passage
		 * through the waiting train, nor does it revoke their standing overlap. */
		for (auto &item : reversed.shared) item.second.contact_stop = false;
		std::vector<decltype(this->occupied)::iterator> pieces;
		for (size_t i = claim.first; i < claim.end; ++i) pieces.push_back(this->FindOccupied(owner, i, claim.route[i].tile));
		for (size_t i = 0; i < pieces.size(); ++i) pieces[i]->second.step = pieces.size() - 1 - i;
		claim = std::move(reversed);
		for (const auto &piece : claim.route) MarkUndergroundReservationChanged(piece);
		return true;
	}

	/** Reserve the next entrance while the tail still owns the preceding exit.
	 * The gap is surface railway and remains managed by native PBS. */
	bool TryReserveFollowingPortal(VehicleID owner, const std::vector<ExtraplanarRouteStep> &route, TileIndex *required_outlet = nullptr);

	/** Undo a following portal appended by a native PBS transaction that failed. */
	void RollbackFollowingPortal(VehicleID owner, size_t appended)
	{
		auto &path = this->claims.at(owner);
		const size_t previous_end = path.route.size() - appended;
		assert(previous_end > path.first && previous_end <= path.end);
		this->RollbackBlock(owner, path, previous_end);
		path.route.resize(previous_end);
	}

	/** Plan a continuation; only a fresh portal admission considers other trains' plans. */
	bool Append(VehicleID owner, const std::vector<ExtraplanarRouteStep> &suffix, bool entering_portal = false)
	{
		auto &claim = this->claims.at(owner);
		if (claim.end != claim.route.size() || suffix.empty() || !this->CanAppendTo(owner, Reserved(claim), suffix, entering_portal)) return false;
		/* Retain one released approach piece so first == 0 still means
		 * that the train has not cleared the original entry. */
		if (claim.first > 1) {
			const size_t drop = claim.first - 1;
			for (size_t i = claim.first; i < claim.end; ++i) {
				const auto [a, b] = this->occupied.equal_range(claim.route[i].tile);
				const auto occupied_piece = std::find_if(a, b, [owner, i](const auto &item) {
					return item.second.owner == owner && item.second.step == i;
				});
				assert(occupied_piece != b);
				occupied_piece->second.step -= drop;
			}
			claim.route.erase(claim.route.begin(), claim.route.begin() + drop);
			claim.first -= drop;
			claim.end -= drop;
		}
		claim.route.insert(claim.route.end(), suffix.begin(), suffix.end());
		claim.suffix_discarded = false;
		return true;
	}

	/** Replace only the unbooked route. Existing blocks and slot ownership stay intact. */
	bool ReplaceUnreservedSuffix(VehicleID owner, const std::vector<ExtraplanarRouteStep> &suffix)
	{
		auto &claim = this->claims.at(owner);
		if (claim.end >= claim.route.size() || suffix.empty() || !suffix.front().Continues(claim.route[claim.end - 1])) return false;
		std::vector<ExtraplanarRouteStep> previous(claim.route.begin() + claim.end, claim.route.end());
		claim.route.resize(claim.end);
		if (this->Append(owner, suffix)) return true;
		claim.route.insert(claim.route.end(), previous.begin(), previous.end());
		return false;
	}

	/** Try reserving a different continuation without cancelling any owned rail.
	 * On a failed block/signalling check, recover the original planned suffix. */
	bool TryReplaceUnreservedSuffixAndExtend(VehicleID owner, const std::vector<ExtraplanarRouteStep> &suffix)
	{
		auto &claim = this->claims.at(owner);
		std::vector<ExtraplanarRouteStep> previous(claim.route.begin() + claim.end, claim.route.end());
		if (!this->ReplaceUnreservedSuffix(owner, suffix)) return false;
		if (this->ExtendAtSignal(owner)) return true;
		claim.route.resize(claim.end);
		claim.route.insert(claim.route.end(), previous.begin(), previous.end());
		return false;
	}

	/** Discard the planned but unbooked tail, leaving the reserved blocks
	 * and their portal bookkeeping in place. The caller replans from
	 * claim.route.back() afterwards. */
	bool DiscardUnreservedSuffix(VehicleID owner, size_t reserved_end)
	{
		const auto found = this->claims.find(owner);
		if (found == this->claims.end()) return false;
		auto &claim = found->second;
		if (claim.end != reserved_end || claim.end >= claim.route.size()) return false;
		for (size_t i = claim.end; i < claim.route.size(); ++i) {
			const auto &piece = claim.route[i];
			claim.ForgetPortal(piece);
			MarkUndergroundReservationChanged(piece);
		}
		claim.route.resize(claim.end);
		claim.suffix_discarded = true;
		this->CancelCoupleContact(owner);
		return true;
	}

	/** Stop treating a discarded tail as pending, e.g. when an outlet keeps
	 * its native surface continuation and is replanned on approach. */
	void ClearSuffixDiscarded(VehicleID owner)
	{
		const auto found = this->claims.find(owner);
		if (found != this->claims.end()) found->second.suffix_discarded = false;
	}

	/**
	 * What a train has planned but not booked yet is no longer possible. It plans anew.
	 * Behind an outlet it goes on over the surface, and plans when it comes to the next entrance.
	 */
	void DropPlan(VehicleID owner)
	{
		const auto found = this->claims.find(owner);
		if (found == this->claims.end() || found->second.end == 0 || !this->DiscardUnreservedSuffix(owner, found->second.end)) return;
		if (IsExtraplanarPortalExit(found->second.route.back())) this->ClearSuffixDiscarded(owner);
	}

	/** Track has gone: whoever has planned to go over it plans anew. */
	void DropPlansOverMissingRail()
	{
		for (const auto &[id, claim] : this->claims) {
			if (std::any_of(claim.route.begin() + claim.end, claim.route.end(), IsExtraplanarRailMissing)) this->DropPlan(id);
		}
	}

	/** Trim ahead of a stopped footprint without touching its held pieces. */
	bool TrimTo(VehicleID owner, size_t last)
	{
		const auto found = this->claims.find(owner);
		if (found == this->claims.end() || last < found->second.first || last >= found->second.end) return false;
		auto &claim = found->second;
		this->ReleaseSuffix(owner, claim, last + 1);
		claim.route.resize(last + 1);
		this->CancelCoupleContact(owner);
		return true;
	}

	/** Redirect forward rail without rebooking the old footprint or any
	 * unchanged forward pieces. Put the same occupancy nodes back on failure. */
	bool RedirectAhead(VehicleID owner, size_t pivot, const std::vector<ExtraplanarRouteStep> &suffix)
	{
		const auto found = this->claims.find(owner);
		if (found == this->claims.end()) return false;
		auto &claim = found->second;
		if (pivot < claim.first || pivot >= claim.end || suffix.empty() || !suffix.front().Continues(claim.route[pivot])) return false;
		size_t held = 0;
		while (held < suffix.size() && pivot + 1 + held < claim.end && SameStep(suffix[held], claim.route[pivot + 1 + held])) ++held;
		const size_t retained_end = pivot + 1 + held;
		if (!this->CanAppendTo(owner, Reserved(claim).first(retained_end - claim.first), std::span(suffix).subspan(held))) return false;

		Claim replacement{std::vector(claim.route.begin(), claim.route.begin() + retained_end), claim.first, retained_end};
		replacement.route.insert(replacement.route.end(), suffix.begin() + held, suffix.end());
		KeepPortals(replacement, claim);
		replacement.shared = claim.shared;
		auto old_contacts = this->couple_contacts;
		std::vector<decltype(this->occupied)::node_type> detached;
		std::vector<std::pair<VehicleID, decltype(claim.shared)::node_type>> detached_shares;
		for (size_t i = retained_end; i < claim.end; ++i) {
			const auto &step = claim.route[i];
			const auto key = GetPhysicalPiece(step);
			const auto share = replacement.shared.find(key);
			if (share != replacement.shared.end()) {
				const auto peer = share->second.peer;
				detached_shares.emplace_back(peer, this->claims.at(peer).shared.extract(key));
				replacement.shared.erase(share);
			}
			std::erase_if(this->couple_contacts, [&](const auto &item) {
				return item.second.waiting == owner && GetPhysicalPiece(item.second.goal) == key;
			});
			detached.push_back(this->occupied.extract(this->FindOccupied(owner, i, step.tile)));
		}
		Claim saved = std::exchange(claim, std::move(replacement));
		if (!this->ExtendAtSignal(owner)) {
			claim = std::move(saved);
			for (auto &node : detached) this->occupied.insert(std::move(node));
			for (auto &[peer, grant] : detached_shares) this->claims.at(peer).shared.insert(std::move(grant));
			this->couple_contacts = std::move(old_contacts);
			return false;
		}
		if (const auto contact = this->couple_contacts.find(owner); contact != this->couple_contacts.end() &&
				!SameStep(contact->second.goal, claim.route.back())) this->couple_contacts.erase(contact);
		if (!detached.empty()) MarkPreviousBuriedSignalsDirty(saved.route, saved.first, saved.end);
		for (size_t i = retained_end; i < saved.end; ++i) MarkUndergroundReservationChanged(saved.route[i]);
		return true;
	}

	bool ExtendAtSignal(VehicleID owner);

	/** Observe the centre of the rear vehicle. Its trailing edge has to cross
	 * the boundary before the previous piece can be offered to another train.
	 * The movement controller supplies observations in route order. */
	void ObserveTail(VehicleID owner, int x, int y, uint length)
	{
		auto claim = this->claims.find(owner);
		if (claim == this->claims.end()) return;
		const auto &path = claim->second;
		const auto exitdir = TrackdirToExitdir(path.route[path.first].direction);
		const TileIndex next = TileAddByDiagDir(path.route[path.first].tile, exitdir);
		if (TileVirtXY(x, y) != next) return;
		const auto delta = TileIndexDiffCByDiagDir(exitdir);
		const int local_x = x % TILE_SIZE, local_y = y % TILE_SIZE;
		const int depth = delta.x > 0 ? local_x : delta.x < 0 ? TILE_SIZE - 1 - local_x :
				delta.y > 0 ? local_y : TILE_SIZE - 1 - local_y;
		if (depth >= static_cast<int>((length + 1) / 2)) {
			ReleaseBuriedSignalAtTail(owner, path.route[path.first]);
			this->ReleaseThrough(owner, path.first + 1);
		}
	}

	/** Release the cleared prefix; duplicate progress notifications are harmless. */
	bool ReleaseThrough(VehicleID owner, size_t cleared_count)
	{
		auto claim = this->claims.find(owner);
		if (claim == this->claims.end() || cleared_count > claim->second.route.size()) return false;
		auto &path = claim->second;
		while (path.first < std::min(cleared_count, path.end)) {
			const auto &piece = path.route[path.first];
			this->occupied.erase(this->FindOccupied(owner, path.first, piece.tile));
			this->ForgetSharedPiece(owner, piece);
			path.ForgetPortal(piece);
			MarkUndergroundReservationChanged(piece);
			++path.first;
		}
		if (cleared_count == path.route.size()) {
			this->CancelCoupleContact(owner);
			this->claims.erase(claim);
		}
		return true;
	}
};

extern ExtraplanarReservations _underground_reservations;
inline ExtraplanarReservations &GetExtraplanarReservations() { return _underground_reservations; }

#endif /* EXTRAPLANAR_RESERVATION_H */
