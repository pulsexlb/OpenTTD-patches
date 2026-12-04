/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNDERGROUND_RESERVATION_H
#define UNDERGROUND_RESERVATION_H

#include <optional>
#include <set>
#include <span>

#include "underground_rail.h"
#include "vehicle_type.h"

bool ReserveBuriedSignalProgram(VehicleID train, const UndergroundRouteStep &step);
void AnnounceBuriedPortalReservation(const Train *train, const UndergroundRouteStep &entry);
void RecoverDetachedPortalPrefix(const Train *train);
void ReleaseBuriedSignalAtTail(VehicleID train, const UndergroundRouteStep &step);
void MarkUndergroundReservationDirty(const UndergroundRouteStep &piece);
void MarkPreviousBuriedSignalsDirty(const std::vector<UndergroundRouteStep> &route, size_t first, size_t end);

/** A committed underground path. The caller advances first only after the rear
 * of the last vehicle clears the corresponding rail piece. */
class UndergroundReservations {
	struct Claim {
		std::vector<UndergroundRouteStep> route;
		size_t first = 0;
		size_t end = 0; ///< First piece beyond the last reserved block.
		TileIndex joined_exit = INVALID_TILE; ///< Most recently joined native PBS continuation.
		std::vector<TileIndex> earlier_exits{};
		std::vector<TileIndex> announced_entries{}; ///< Detector actions already executed at committed portal entries.
		bool HasJoinedExit(TileIndex tile) const
		{
			return tile != INVALID_TILE && (tile == joined_exit || std::ranges::find(earlier_exits, tile) != earlier_exits.end());
		}
		void ForgetExit(TileIndex tile)
		{
			std::erase(earlier_exits, tile);
			if (tile != joined_exit) return;
			joined_exit = earlier_exits.empty() ? INVALID_TILE : earlier_exits.back();
			if (!earlier_exits.empty()) earlier_exits.pop_back();
		}
		void ForgetPortal(const UndergroundRouteStep &step)
		{
			/* Releasing a different level at the same coordinates does not
			 * release the portal or its detector. */
			if (!IsBuriedPortal(step)) return;
			if (IsBuriedPortalExit(step)) {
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
	std::map<VehicleID, Claim> claims;
	std::multimap<TileIndex, Occupant> occupied;

	static size_t NextSignal(const std::vector<UndergroundRouteStep> &route, size_t from)
	{
		for (size_t i = from + 1; i < route.size(); ++i) {
			const auto &step = route[i];
			if (i + 1 == route.size() && !IsBuriedPortalExit(step)) break;
			auto rail = FindBuriedTile(std::min(step.entry_level, step.exit_level), step.tile);
			if (rail != _buried_tracks.end() && HasBit(rail->second.signals, step.direction)) return i;
		}
		return route.size();
	}

	struct BlockPlan {
		size_t end;
		bool requires_surface;
	};
	std::optional<BlockPlan> PlanBlock(VehicleID owner, const std::vector<UndergroundRouteStep> &route, size_t from);
	bool JoinRequiredOutlet(VehicleID owner, size_t outlet);
	void RollbackBlock(VehicleID owner, Claim &path, size_t previous_end);

	bool Free(std::span<const UndergroundRouteStep> route, size_t first, size_t end) const
	{
		for (size_t i = first; i < end; ++i) {
			const auto [a, b] = this->occupied.equal_range(route[i].tile);
			for (auto it = a; it != b; ++it) {
				const auto &other = it->second;
				if (route[i].ConflictsWith(this->claims.at(other.owner).route[other.step])) return false;
			}
		}
		return true;
	}

	void CommitBlock(VehicleID owner, Claim &claim, size_t end)
	{
		MarkPreviousBuriedSignalsDirty(claim.route, claim.first, claim.end);
		for (size_t i = claim.end; i < end; ++i) {
			this->occupied.emplace(claim.route[i].tile, Occupant{owner, i});
			MarkUndergroundReservationDirty(claim.route[i]);
		}
		claim.end = end;
	}

public:
	const auto &Claims() const { return this->claims; }

	void MarkEntryAnnounced(VehicleID owner, TileIndex entry)
	{
		this->claims.at(owner).announced_entries.push_back(entry);
	}

	void SetJoinedExit(VehicleID owner, TileIndex exit)
	{
		auto &claim = this->claims.at(owner);
		if (exit == INVALID_TILE || claim.HasJoinedExit(exit)) return;
		if (claim.joined_exit != INVALID_TILE) claim.earlier_exits.push_back(claim.joined_exit);
		claim.joined_exit = exit;
	}

	void ForgetJoinedExit(VehicleID owner, TileIndex exit)
	{
		this->claims.at(owner).ForgetExit(exit);
	}

	bool IsFree(std::span<const UndergroundRouteStep> route) const { return this->Free(route, 0, route.size()); }
	uint8_t GetSignalAspect(TileIndex tile, int level, Trackdir td) const;

	/** Can the entire train wait before the first protected underground signal? */
	bool HasEntryWaitingPosition(const std::vector<UndergroundRouteStep> &route, uint train_length) const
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
			return piece.direction == td && std::min(piece.entry_level,piece.exit_level) == level;
		});
	}

	bool TryReserve(VehicleID owner, const std::vector<UndergroundRouteStep> &route, TileIndex *required_outlet = nullptr);

	/** The cleared prefix remains part of the driven route but may already be
	 * reserved by a following train when restoring a game. */
	bool Restore(VehicleID owner, const std::vector<UndergroundRouteStep> &route, size_t first, size_t end = SIZE_MAX)
	{
		if (end == SIZE_MAX) end = route.size();
		if (owner == VehicleID::Invalid() || first >= end || end > route.size() || this->claims.contains(owner) || !Free(route, first, end)) return false;
		this->claims.emplace(owner, Claim{route, first, end});
		for (size_t i = first; i < end; ++i) {
			this->occupied.emplace(route[i].tile, Occupant{owner, i});
			MarkUndergroundReservationDirty(route[i]);
		}
		return true;
	}

	/** Reverse only the occupied part. The next block in the new travel
	 * direction must be acquired normally, including after a save/reload. */
	bool ReverseOccupied(VehicleID owner, TileIndex head, int z)
	{
		const auto &claim = this->claims.at(owner);
		const auto begin = claim.route.begin() + claim.first;
		const auto end = claim.route.begin() + claim.end;
		const auto front = std::find_if(begin, end, [head, z](const auto &step) { return step.MatchesPosition(head, z); });
		if (front == end) return false;
		const auto nose = std::next(front) == end ? end : std::next(front, 2);
		std::vector<UndergroundRouteStep> footprint(begin, nose);
		std::reverse(footprint.begin(), footprint.end());
		for (auto &piece : footprint) {
			piece.direction = ReverseTrackdir(piece.direction);
			std::swap(piece.entry_level, piece.exit_level);
		}
		this->ReleaseThrough(owner, claim.route.size());
		/* These pieces were owned by this train until this same operation. */
		const bool restored = this->Restore(owner, footprint, 0);
		assert(restored);
		return restored;
	}

	/** Reserve the next entrance while the tail still owns the preceding exit.
	 * The gap is surface railway and remains managed by native PBS. */
	bool TryReserveFollowingPortal(VehicleID owner, const std::vector<UndergroundRouteStep> &route, TileIndex *required_outlet = nullptr);

	/** Undo a following portal appended by a native PBS transaction that failed. */
	void RollbackFollowingPortal(VehicleID owner, size_t appended)
	{
		auto &path = this->claims.at(owner);
		const size_t previous_end = path.route.size() - appended;
		assert(previous_end > path.first && previous_end <= path.end);
		this->RollbackBlock(owner, path, previous_end);
		path.route.resize(previous_end);
	}

	bool Append(VehicleID owner, const std::vector<UndergroundRouteStep> &suffix)
	{
		auto &claim = this->claims.at(owner);
		if (claim.end != claim.route.size() || suffix.empty()) return false;
		/* Positions must be unique while they can still be occupied. A
		 * return trip may legitimately cross a tile cleared on the outward run. */
		std::set<TileIndex> tiles;
		for (size_t i = claim.first; i < claim.end; ++i) tiles.insert(claim.route[i].tile);
		for (const auto &step : suffix) {
			if (!tiles.insert(step.tile).second) return false;
			for (const auto &[other, booked] : this->claims) {
				if (other == owner) continue;
				for (size_t i = booked.first; i < booked.route.size(); ++i) {
					if (step.direction == ReverseTrackdir(booked.route[i].direction) && step.ConflictsWith(booked.route[i])) return false;
				}
			}
		}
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
		return true;
	}

	/** Replace only the unbooked route. Existing blocks and slot ownership stay intact. */
	bool ReplaceUnreservedSuffix(VehicleID owner, const std::vector<UndergroundRouteStep> &suffix)
	{
		auto &claim = this->claims.at(owner);
		if (claim.end >= claim.route.size() || suffix.empty() || !suffix.front().Continues(claim.route[claim.end - 1])) return false;
		std::vector<UndergroundRouteStep> previous(claim.route.begin() + claim.end, claim.route.end());
		claim.route.resize(claim.end);
		if (this->Append(owner, suffix)) return true;
		claim.route.insert(claim.route.end(), previous.begin(), previous.end());
		return false;
	}

	/** Try reserving a different continuation without cancelling any owned rail.
	 * On a failed block/signalling check, recover the original planned suffix. */
	bool TryReplaceUnreservedSuffixAndExtend(VehicleID owner, const std::vector<UndergroundRouteStep> &suffix)
	{
		auto &claim = this->claims.at(owner);
		std::vector<UndergroundRouteStep> previous(claim.route.begin() + claim.end, claim.route.end());
		if (!this->ReplaceUnreservedSuffix(owner, suffix)) return false;
		if (this->ExtendAtSignal(owner)) return true;
		claim.route.resize(claim.end);
		claim.route.insert(claim.route.end(), previous.begin(), previous.end());
		return false;
	}

	/** At a standstill retain the physical footprint, including the nose, while
	 * replacing a forward reservation for an obsolete order. Roll back on conflict. */
	bool RedirectAhead(VehicleID owner, size_t pivot, const std::vector<UndergroundRouteStep> &suffix)
	{
		const Claim saved = this->claims.at(owner);
		if (pivot < saved.first || pivot >= saved.end || suffix.empty()) return false;
		std::vector<UndergroundRouteStep> footprint(saved.route.begin(), saved.route.begin() + pivot + 1);
		this->ReleaseThrough(owner, saved.route.size());
		const bool held = this->Restore(owner, footprint, saved.first);
		assert(held);
		const auto retained = std::span(footprint).subspan(saved.first);
		const auto has_portal = [&](TileIndex tile, bool exit) {
			return std::ranges::any_of(retained, [=](const auto &step) {
				return step.tile == tile && IsBuriedPortal(step) && IsBuriedPortalExit(step) == exit;
			});
		};
		for (TileIndex exit : saved.earlier_exits) {
			if (has_portal(exit, true)) this->SetJoinedExit(owner, exit);
		}
		if (has_portal(saved.joined_exit, true)) this->SetJoinedExit(owner, saved.joined_exit);
		for (TileIndex entrance : saved.announced_entries) {
			if (has_portal(entrance, false)) this->MarkEntryAnnounced(owner, entrance);
		}
		if (this->Append(owner, suffix) && this->ExtendAtSignal(owner)) return true;
		this->ReleaseThrough(owner, this->claims.at(owner).route.size());
		const bool restored = this->Restore(owner, saved.route, saved.first, saved.end);
		assert(restored);
		this->claims.at(owner).earlier_exits = saved.earlier_exits;
		this->claims.at(owner).joined_exit = saved.joined_exit;
		this->claims.at(owner).announced_entries = saved.announced_entries;
		return false;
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
			const auto [begin, end] = this->occupied.equal_range(path.route[path.first].tile);
			auto it = std::find_if(begin, end, [&](const auto &entry) {
				return entry.second.owner == owner && entry.second.step == path.first;
			});
			assert(it != end);
			path.ForgetPortal(path.route[path.first]);
			this->occupied.erase(it);
			MarkUndergroundReservationDirty(path.route[path.first]);
			++path.first;
		}
		if (cleared_count == path.route.size()) this->claims.erase(claim);
		return true;
	}
};

extern UndergroundReservations _underground_reservations;
#endif
