/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNDERGROUND_RESERVATION_H
#define UNDERGROUND_RESERVATION_H

#include <set>
#include <span>

#include "underground_rail.h"
#include "vehicle_type.h"

bool ReserveBuriedSignalProgram(VehicleID train, const UndergroundRouteStep &step);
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
	};
	struct Occupant {
		VehicleID owner;
		size_t step;
	};
	std::map<VehicleID, Claim> claims;
	std::multimap<TileIndex, Occupant> occupied;

	static size_t NextSignal(const std::vector<UndergroundRouteStep> &route, size_t from)
	{
		for (size_t i = from + 1; i + 1 < route.size(); ++i) {
			const auto &step = route[i];
			auto rail = FindBuriedTile(std::min(step.entry_level, step.exit_level), step.tile);
			if (rail != _buried_tracks.end() && HasBit(rail->second.signals, step.direction)) return i;
		}
		return route.size();
	}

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

	bool TryReserve(VehicleID owner, const std::vector<UndergroundRouteStep> &route)
	{
		const size_t end = NextSignal(route, 0);
		/* Do not admit opposing trains into successive blocks of a single track. */
		for (const auto &[other, claim] : this->claims) {
			if (claim.end == claim.route.size() && end == route.size()) continue;
			for (size_t i = claim.first; i < claim.route.size(); ++i) {
				const auto &piece = claim.route[i];
				if (std::any_of(route.begin(), route.end(), [&](const auto &step) {
					return step.direction == ReverseTrackdir(piece.direction) && step.ConflictsWith(piece);
				})) return false;
			}
		}
		return this->Restore(owner, route, 0, end);
	}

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
	bool TryReserveFollowingPortal(VehicleID owner, const std::vector<UndergroundRouteStep> &route)
	{
		if (route.empty() || !Free(route, 0, NextSignal(route, 0))) return false;
		if (!this->Append(owner, route)) return false;
		/* An independent entrance, like the first portal of TryReserve, has
		 * no track signal of its own. Signals inside the new block still divide it. */
		auto &claim = this->claims.at(owner);
		this->CommitBlock(owner, claim, NextSignal(claim.route, claim.end));
		return true;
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
		if (this->Append(owner, suffix) && this->ExtendAtSignal(owner)) return true;
		this->ReleaseThrough(owner, this->claims.at(owner).route.size());
		const bool restored = this->Restore(owner, saved.route, saved.first, saved.end);
		assert(restored);
		return false;
	}

	bool ExtendAtSignal(VehicleID owner)
	{
		auto &claim = this->claims.at(owner);
		if (claim.end >= claim.route.size()) return true;
		const size_t end = NextSignal(claim.route, claim.end);
		if (!Free(claim.route, claim.end, end) || !ReserveBuriedSignalProgram(owner, claim.route[claim.end])) return false;
		this->CommitBlock(owner, claim, end);
		return true;
	}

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
