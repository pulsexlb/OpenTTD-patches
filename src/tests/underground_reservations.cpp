/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../map_func.h"
#include "../scope.h"
#include "../underground_reservation.h"

#include "../safeguards.h"

static UndergroundRouteStep StraightPiece(uint x, int16_t level = -2)
{
	return {TileXY(x, 10), TRACKDIR_X_SW, level, level};
}

TEST_CASE("Underground cut shares one exact physical piece", "[underground-reservations]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID old{1}, rear{2}, third{3};
	const auto ramp = UndergroundRouteStep{TileXY(11, 10), TRACKDIR_X_SW, -2, -1};
	const std::vector path{StraightPiece(10), ramp, StraightPiece(12, -1)};
	const std::vector back{path[0], path[1]}, front{path[1], path[2]};
	REQUIRE(reservations.Restore(old, path, 0));
	REQUIRE(reservations.CanSplit(old, back, front));
	CHECK_FALSE(reservations.HasSharedPieces());
	CHECK_FALSE(reservations.Split(old, old, old, back, front));
	REQUIRE(reservations.Split(old, rear, old, back, front));
	REQUIRE(reservations.GetSavedShares(rear).size() == 1);
	REQUIRE(reservations.GetSavedShares(old).size() == 1);
	CHECK(reservations.GetSavedShares(rear).front().peer == old);
	CHECK(reservations.GetSavedShares(old).front().peer == rear);
	CHECK_FALSE(reservations.Restore(third, {ramp}, 0));
	CHECK_FALSE(reservations.Restore(third, {StraightPiece(11, -1)}, 0));

	CHECK_FALSE(reservations.ReverseOccupied(rear, ramp.tile, -int(TILE_HEIGHT), TRACKDIR_Y_SE));
	REQUIRE(reservations.ReverseOccupied(rear, ramp.tile, -int(TILE_HEIGHT), ramp.direction));
	const auto shares = reservations.GetSavedShares(rear);
	REQUIRE(shares.size() == 1);
	CHECK(shares.front().step == 0);
	CHECK(reservations.IsDirectionReserved(ramp.tile, -2, TRACKDIR_X_NE));
	CHECK(reservations.IsDirectionReserved(ramp.tile, -2, TRACKDIR_X_SW));
	REQUIRE(reservations.CanMerge(old, rear, path));
	REQUIRE(reservations.Merge(old, rear, path));
	CHECK_FALSE(reservations.Claims().contains(rear));
	CHECK_FALSE(reservations.HasSharedPieces());
	CHECK_FALSE(reservations.IsFree(std::span(path).subspan(1, 1)));
}

TEST_CASE("Underground split and merge reject outside reservations without changes", "[underground-reservations]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID old{1}, rear{2}, third{3};
	const std::vector path{StraightPiece(10), StraightPiece(11), StraightPiece(12)};
	const std::vector back{path[0], path[1]}, front{path[1], path[2]};
	REQUIRE(reservations.Restore(old, path, 1));
	REQUIRE(reservations.Restore(third, {path[0]}, 0));
	CHECK_FALSE(reservations.CanSplit(old, back, front));
	CHECK_FALSE(reservations.Split(old, rear, old, back, front));
	CHECK(reservations.Claims().at(old).first == 1);
	CHECK_FALSE(reservations.Claims().contains(rear));
	REQUIRE(reservations.ReleaseThrough(third, 1));
	REQUIRE(reservations.Split(old, rear, old, back, front));

	const auto extra = StraightPiece(13);
	REQUIRE(reservations.Restore(third, {extra}, 0));
	const std::vector too_long{path[0], path[1], path[2], extra};
	CHECK_FALSE(reservations.CanMerge(old, rear, too_long));
	CHECK_FALSE(reservations.Merge(old, rear, too_long));
	CHECK(reservations.Claims().contains(rear));
	CHECK(reservations.HasSharedPieces());
}

TEST_CASE("A blocked underground redirect retains the shared cut and old continuation", "[underground-reservations]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID rear{1}, front{2}, third{3};
	const std::vector path{StraightPiece(10), StraightPiece(11), StraightPiece(12), StraightPiece(13), StraightPiece(14)};
	REQUIRE(reservations.Restore(front, path, 0));
	REQUIRE(reservations.Split(front, rear, front, {path[0], path[1]}, {path[1], path[2], path[3], path[4]}));
	const auto *claim = &reservations.Claims().at(front);
	UndergroundRouteStep turn = path[3];
	for (Trackdir td : SetTrackdirBitIterator(DiagdirReachesTrackdirs(DiagDirection::SW))) {
		if (TrackdirToTrack(td) != TRACK_X) {
			turn.direction = td;
			break;
		}
	}
	REQUIRE(turn.direction != path[3].direction);
	REQUIRE(turn.Continues(path[2]));
	const auto exit = TrackdirToExitdir(turn.direction);
	const UndergroundRouteStep blocker{TileAddByDiagDir(turn.tile, exit), DiagDirToDiagTrackdir(exit), -2, -2};
	REQUIRE(blocker.Continues(turn));
	REQUIRE(reservations.Restore(third, {blocker}, 0));
	CHECK_FALSE(reservations.RedirectAhead(front, 1, {turn, blocker}));
	CHECK(&reservations.Claims().at(front) == claim);
	CHECK(claim->route.back().tile == path[4].tile);
	CHECK(reservations.IsDirectionReserved(path[3].tile, -2, path[3].direction));
	CHECK(reservations.IsDirectionReserved(path[4].tile, -2, path[4].direction));
	CHECK(reservations.HasSharedPieces());

	REQUIRE(reservations.ReleaseThrough(third, 1));
	REQUIRE(reservations.RedirectAhead(front, 1, {turn, blocker}));
	CHECK(&reservations.Claims().at(front) == claim);
	CHECK(claim->route.back().tile == blocker.tile);
	CHECK(reservations.HasSharedPieces());
}

TEST_CASE("Underground coupling only shares the selected final piece", "[underground-reservations]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID moving{1}, waiting{2}, third{3};
	const auto start = StraightPiece(10), next = StraightPiece(11), goal = StraightPiece(12), beyond = StraightPiece(13);
	auto opposing = goal;
	opposing.direction = ReverseTrackdir(goal.direction);
	REQUIRE(reservations.Restore(moving, {start}, 0));
	REQUIRE(reservations.Restore(waiting, {opposing}, 0));
	REQUIRE(reservations.Restore(third, {StraightPiece(20)}, 0));
	CHECK_FALSE(reservations.AuthorizeCoupleContact(moving, waiting, StraightPiece(12, -1)));
	CHECK_FALSE(reservations.AuthorizeCoupleContact(moving, third, goal));
	REQUIRE(reservations.AuthorizeCoupleContact(moving, waiting, goal));
	CHECK_FALSE(reservations.RedirectAhead(moving, 0, {next, goal, beyond}));
	CHECK_FALSE(reservations.HasSharedPieces());
	REQUIRE(reservations.RedirectAhead(moving, 0, {next, goal}));
	REQUIRE(reservations.HasSharedPieces());
	CHECK_FALSE(reservations.AuthorizeCoupleContact(third, waiting, goal));
	CHECK_FALSE(reservations.Append(moving, {beyond}));

	UndergroundReservations saved;
	REQUIRE(saved.RestoreBatch({
		{waiting, {opposing}, 0, 1, INVALID_TILE, {}, {}, reservations.GetSavedShares(waiting)},
		{moving, {start, next, goal}, 0, 3, INVALID_TILE, {}, {}, reservations.GetSavedShares(moving)},
	}));
	CHECK(saved.HasSharedPieces());
	CHECK_FALSE(saved.Append(moving, {beyond}));
	REQUIRE(saved.ReleaseThrough(waiting, 1));
	CHECK_FALSE(saved.HasSharedPieces());
	CHECK(saved.Append(moving, {beyond}));
}

TEST_CASE("Underground batch restore rejects undeclared or malformed overlaps", "[underground-reservations]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID a{1}, b{2}, third{3};
	const auto flat = StraightPiece(10);
	UndergroundReservations::SavedClaim first{a, {flat}, 0, 1}, second{b, {flat}, 0, 1};
	CHECK_FALSE(reservations.RestoreBatch({first, second}));
	first.shared.push_back({0, b, false});
	CHECK_FALSE(reservations.RestoreBatch({second, first}));
	second.shared.push_back({0, a, false});
	CHECK_FALSE(reservations.RestoreBatch({first, second, {third, {flat}, 0, 1}}));
	second.route.front().exit_level++;
	CHECK_FALSE(reservations.RestoreBatch({first, second}));
	second.route.front() = flat;
	second.route.front().direction = TRACKDIR_Y_SE;
	CHECK_FALSE(reservations.RestoreBatch({first, second}));
	CHECK(reservations.Claims().empty());
	second.route.front() = flat;
	second.route.front().direction = ReverseTrackdir(flat.direction);
	REQUIRE(reservations.RestoreBatch({second, first}));
	CHECK(reservations.HasSharedPieces());
}
