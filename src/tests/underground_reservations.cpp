/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../economy_func.h"
#include "../map_func.h"
#include "../newgrf_commons.h"
#include "../newgrf_newsignals.h"
#include "../rail_cmd.h"
#include "../rail_map.h"
#include "../scope.h"
#include "../settings_type.h"
#include "../signal_func.h"
#include "../table/strings.h"
#include "../tunnelbridge_cmd.h"
#include "../underground_reservation.h"
#include "../infrastructure_func.h"
#include "../rail.h"
#include "../sl/extended_ver_sl.h"
#include "../train.h"

#include "../safeguards.h"

static UndergroundRouteStep StraightPiece(uint x, int16_t level = -2)
{
	return {TileXY(x, 10), TRACKDIR_X_SW, level, level};
}

/** Every kind of track on the tiles that the pieces of these tests lie on: only what is there can be booked. */
static void LayTracks()
{
	REQUIRE(_buried_tracks.empty());
	for (int16_t level : {-2, -1}) {
		for (uint x = 9; x <= 21; x++) for (uint y = 8; y <= 12; y++) {
			_buried_tracks.emplace(std::pair{level, TileXY(x, y)}, BuriedTrack{TileXY(x, y), level, 0, TRACK_BIT_ALL, 0});
		}
	}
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

TEST_CASE("Underground occupancy lookup ignores only the caller's claim", "[underground-reservations]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] { DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID owner{1}, other{2};
	const std::vector path{StraightPiece(10), StraightPiece(11)};
	REQUIRE(reservations.Restore(owner, path, 0));
	CHECK(reservations.IsFreeFor(owner, path[0]));
	CHECK_FALSE(reservations.IsFreeFor(other, path[0]));
	CHECK(reservations.IsFreeFor(other, StraightPiece(12)));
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
	LayTracks();
	auto cleanup = scope_guard([] { _buried_tracks.clear(); DeallocateMap(); });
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
	LayTracks();
	auto cleanup = scope_guard([] { _buried_tracks.clear(); DeallocateMap(); });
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

TEST_CASE("Buried continuation does not treat an opposing plan as a reservation", "[underground-reservations]")
{
	AllocateMap(64, 64);
	LayTracks();
	auto cleanup = scope_guard([] { _buried_tracks.clear(); DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID a{1}, b{2};
	const std::vector suffix{StraightPiece(11), StraightPiece(12)};
	std::vector opposing{StraightPiece(14), StraightPiece(13), StraightPiece(12)};
	for (auto &step : opposing) step.direction = ReverseTrackdir(step.direction);
	REQUIRE(reservations.Restore(a, {StraightPiece(10)}, 0));
	REQUIRE(reservations.Restore(b, opposing, 0, 1));

	/* A new entrance is still held back, while a train already on the
	 * line can plan and book the free pieces. The second train must then stop. */
	CHECK_FALSE(reservations.Append(a, suffix, true));
	REQUIRE(reservations.Append(a, suffix));
	CHECK(reservations.IsFree(suffix));
	REQUIRE(reservations.ExtendAtSignal(a));
	CHECK_FALSE(reservations.ExtendAtSignal(b));
	CHECK(reservations.Claims().at(b).end == 1);
	CHECK(reservations.IsDirectionReserved(suffix.back().tile, -2, TRACKDIR_X_SW));
	CHECK_FALSE(reservations.IsDirectionReserved(suffix.back().tile, -2, TRACKDIR_X_NE));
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

TEST_CASE("Underground coupling contact survives a batch restore", "[underground-reservations]")
{
	AllocateMap(64, 64);
	LayTracks();
	auto cleanup = scope_guard([] { _buried_tracks.clear(); DeallocateMap(); });
	UndergroundReservations reservations;
	const VehicleID moving{1}, waiting{2};
	const auto start = StraightPiece(10), goal = StraightPiece(11);
	auto opposing = goal;
	opposing.direction = ReverseTrackdir(goal.direction);
	REQUIRE(reservations.Restore(moving, {start}, 0));
	REQUIRE(reservations.Restore(waiting, {opposing}, 0));
	REQUIRE(reservations.AuthorizeCoupleContact(moving, waiting, goal));

	UndergroundReservations::SavedCoupleContact contact{};
	REQUIRE(reservations.GetSavedCoupleContact(moving, contact));
	CHECK(reservations.HasPendingCoupleContacts());
	CHECK(contact.waiting == waiting);
	CHECK_FALSE(reservations.IsCoupleContactGoal(waiting, goal));
	CHECK(reservations.IsCoupleContactGoal(moving, goal));
	CHECK_FALSE(reservations.IsCoupleContactGoal(moving, StraightPiece(12)));

	std::vector<UndergroundReservations::SavedClaim> records{
		{moving, {start, goal}, 0, 1, INVALID_TILE, {}, {}, {}, false, contact},
		{waiting, {opposing}, 0, 1},
	};
	UndergroundReservations saved;
	REQUIRE(saved.RestoreBatch(records));
	CHECK(saved.IsCoupleContactGoal(moving, goal));
	CHECK_FALSE(saved.HasSharedPieces());
	REQUIRE(saved.RedirectAhead(moving, 0, {goal}));
	CHECK(saved.HasSharedPieces());
	CHECK_FALSE(saved.HasPendingCoupleContacts());

	/* A stale goal that the approach has not planned is not a valid contact. */
	auto stale = records;
	stale.front().couple_contact->goal = StraightPiece(12);
	UndergroundReservations rejected;
	CHECK_FALSE(rejected.RestoreBatch(stale));
}

struct PortalSignalFixture {
	AutoRestoreBackup<BuriedTrackMap> rails{_buried_tracks, BuriedTrackMap{}};
	AutoRestoreBackup<std::map<TileIndex, uint32_t>> portals{_unfinished_portals, std::map<TileIndex, uint32_t>{}};
	AutoRestoreBackup<UndergroundReservations> reservations{_underground_reservations, UndergroundReservations{}};
	AutoRestoreBackup<CompanyID> company{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> height_limit{_settings_game.construction.map_height_limit, 15};
	AutoRestoreBackup<uint16_t> styles{_enabled_new_signal_styles_mask, 1};

	PortalSignalFixture()
	{
		AllocateMap(64, 64);
		_current_company = Company::Create()->index;
		for (uint y : {10u, 11u}) {
			SetTileHeight(TileXY(13, y), 1); // Inward slope on the left mouth.
			SetTileHeight(TileXY(20, y), 2); // Outward slope at the top of the buried grade.
			for (uint x = 21; x <= 23; ++x) SetTileHeight(TileXY(x, y), 1);
		}
		for (uint x : {12u, 20u}) {
			const auto tile = TileXY(x, 10);
			SetTileType(tile, TileType::Object);
			SetTileOwner(tile, _current_company);
			_unfinished_portals.emplace(tile, 0);
		}
		for (uint x : {10u, 11u, 21u, 22u}) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
		for (uint x = 13; x < 20; ++x) this->AddBuriedRail(x, x < 18 ? 0 : 1, x == 17 ? DiagDirection::SW : DiagDirection::Invalid);
		this->AddBuriedRail(18, 0); // Independent rail directly below the high route.
	}

	~PortalSignalFixture()
	{
		UpdateSignalsInBuffer();
		ResetBuriedSignalBlocks();
		_company_pool.CleanPool();
		DeallocateMap();
	}

	BuriedTrack &AddBuriedRail(uint x, int16_t level, DiagDirection uphill = DiagDirection::Invalid)
	{
		const auto tile = TileXY(x, 10);
		return _buried_tracks.emplace(std::pair{level, tile}, BuriedTrack{tile, level, 0, TRACK_BIT_X, _current_company.base(), uphill}).first->second;
	}
};

TEST_CASE_METHOD(PortalSignalFixture, "Ctrl signal autofill crosses a graded rail portal in either direction", "[buried-signals]")
{
	const auto inlet = GetBuriedRailPortal(TileXY(12, 10));
	const auto outlet = GetBuriedRailPortal(TileXY(20, 10));
	REQUIRE(inlet.has_value());
	REQUIRE(outlet.has_value());
	REQUIRE(inlet->direction == TRACKDIR_X_SW);
	REQUIRE(outlet->direction == TRACKDIR_X_NE);
	REQUIRE(outlet->entry_level == 1);

	SECTION("Surface start") {
		auto drag = [&](DoCommandFlags flags) {
			return Command<Commands::BuildSignalLong>::Do(flags, TileXY(10, 10), TileXY(11, 10), TRACK_X, SignalType::PathOneWay,
					SignalVariant::Electric, 0, false, SignalDragFlags::Autofill, 2);
		};
		const auto estimate = drag({});
		REQUIRE(estimate.Succeeded());
		CHECK_FALSE(HasSignalOnTrackdir(TileXY(22, 10), TRACKDIR_X_SW));
		const auto result = drag(DoCommandFlag::Execute);
		REQUIRE(result.Succeeded());
		CHECK(result.GetCost() == estimate.GetCost());
		CHECK(HasBit(_buried_tracks.at({0, TileXY(14, 10)}).signals, TRACKDIR_X_SW));
		CHECK(HasBit(_buried_tracks.at({1, TileXY(18, 10)}).signals, TRACKDIR_X_SW));
		CHECK(HasSignalOnTrackdir(TileXY(22, 10), TRACKDIR_X_SW));
	}
	SECTION("Buried start down the grade") {
		REQUIRE(Command<Commands::BuriedSignal>::Do(DoCommandFlag::Execute, TileXY(18, 10), TileXY(19, 10), 1, TRACK_X,
				to_underlying(SignalType::PathOneWay), to_underlying(SignalVariant::Electric), 1, false, 0, false, SignalDragFlags::Autofill, to_underlying(INVALID_TRACKDIR), BuildSignalFlags::None, RemoveSignalFlags::None).Succeeded());
		CHECK(HasBit(_buried_tracks.at({0, TileXY(15, 10)}).signals, TRACKDIR_X_NE));
		CHECK(HasSignalOnTrackdir(TileXY(11, 10), TRACKDIR_X_NE));
	}
	CHECK(_buried_tracks.at({0, TileXY(18, 10)}).signals == 0);
}

TEST_CASE_METHOD(PortalSignalFixture, "Clicking a buried signal to change direction does not charge for construction", "[buried-signals]")
{
	AutoRestoreBackup<Money> build_price{_price[Price::BuildSignals], Money{80}};
	AutoRestoreBackup<Money> clear_price{_price[Price::ClearSignals], Money{20}};
	const auto tile = TileXY(14, 10);
	const Trackdir facing = TrackToTrackdir(TRACK_X);
	const auto edit = [&](DoCommandFlags flags, bool remove = false) {
		return Command<Commands::BuriedSignal>::Do(flags, tile, tile, 0, TRACK_X, to_underlying(SignalType::Path),
				to_underlying(SignalVariant::Electric), 1, remove, 0, false, {}, to_underlying(INVALID_TRACKDIR), BuildSignalFlags::None, RemoveSignalFlags::None);
	};
	Company::Get(_current_company)->money = 1000;
	const auto check_click = [&](Trackdir expected, Money expected_cost) {
		const auto estimate = edit({});
		REQUIRE(estimate.Succeeded());
		CHECK(estimate.GetCost() == expected_cost);
		const auto result = edit(DoCommandFlag::Execute);
		REQUIRE(result.Succeeded());
		CHECK(result.GetCost() == expected_cost);
		const auto signals = _buried_tracks.at({0, tile}).signals;
		CHECK(HasBit(signals, expected));
		CHECK_FALSE(HasBit(signals, ReverseTrackdir(expected)));
	};
	check_click(facing, Money{80});
	check_click(ReverseTrackdir(facing), Money{});
	check_click(facing, Money{});
	const auto remove = edit(DoCommandFlag::Execute, true);
	REQUIRE(remove.Succeeded());
	CHECK(remove.GetCost() == Money{20});
}

TEST_CASE_METHOD(PortalSignalFixture, "Buried signal edits ignore planned rail but revalidate it at reservation", "[buried-signals]")
{
	const auto facing = TrackToTrackdir(TRACK_X);
	const auto against = ReverseTrackdir(facing);
	const auto back = ReverseDiagDir(TrackdirToExitdir(against));
	const auto tile = TileXY(15, 10);
	const auto approach = TileAddByDiagDir(tile, back);
	const bool inside_block = GENERATE(false, true);
	std::vector<UndergroundRouteStep> route{{approach, against, 0, 0}, {tile, against, 0, 0}};
	if (inside_block) route.insert(route.begin(), {TileAddByDiagDir(approach, back), against, 0, 0});
	const VehicleID train{42};
	REQUIRE(_underground_reservations.Restore(train, route, 0, 1));

	const auto edit = [&](DoCommandFlags flags, SignalType type, bool convert = false) {
		return Command<Commands::BuriedSignal>::Do(flags, tile, tile, 0, TRACK_X, to_underlying(type),
				to_underlying(SignalVariant::Electric), 1, false, 0, convert, {}, to_underlying(INVALID_TRACKDIR), BuildSignalFlags::None, RemoveSignalFlags::None);
	};
	REQUIRE(edit({}, SignalType::PathOneWay).Succeeded());
	REQUIRE(edit(DoCommandFlag::Execute, SignalType::PathOneWay).Succeeded());
	CHECK(HasBit(_buried_tracks.at({0, tile}).signals, facing));
	CHECK_FALSE(_underground_reservations.ExtendAtSignal(train));
	CHECK(_underground_reservations.Claims().at(train).end == 1);
	CHECK_FALSE(_underground_reservations.IsDirectionReserved(tile, 0, against));

	/* The head still faces the other way, but the converted signal now allows passage. */
	REQUIRE(edit(DoCommandFlag::Execute, SignalType::Path, true).Succeeded());
	REQUIRE(_underground_reservations.ExtendAtSignal(train));
	CHECK(_underground_reservations.IsDirectionReserved(tile, 0, against));
	CHECK(edit({}, SignalType::PathOneWay).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
}

TEST_CASE_METHOD(PortalSignalFixture, "Buried signal edits use the selected track and layer", "[buried-signals]")
{
	const auto parallels = TileXY(15, 10);
	const auto stacked = TileXY(18, 10);
	_buried_tracks.at({0, parallels}).bits = TRACK_BIT_HORZ;
	REQUIRE(_underground_reservations.Restore(VehicleID{42}, {{parallels, TrackToTrackdir(TRACK_LOWER), 0, 0}}, 0));
	REQUIRE(_underground_reservations.Restore(VehicleID{43}, {StraightPiece(18, 0)}, 0));
	const auto edit = [&](TileIndex tile, int16_t level, Track track, bool remove = false) {
		return Command<Commands::BuriedSignal>::Do(DoCommandFlag::Execute, tile, tile, level, track, to_underlying(SignalType::Path),
				to_underlying(SignalVariant::Electric), 1, remove, 0, false, {}, to_underlying(INVALID_TRACKDIR), BuildSignalFlags::None, RemoveSignalFlags::None);
	};
	REQUIRE(edit(parallels, 0, TRACK_UPPER).Succeeded());
	CHECK(edit(parallels, 0, TRACK_UPPER, true).Succeeded());
	CHECK(edit(parallels, 0, TRACK_LOWER).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
	CHECK(edit(stacked, 1, TRACK_X).Succeeded());
	CHECK(edit(stacked, 0, TRACK_X).GetErrorMessage() == STR_ERROR_TRAIN_IN_THE_WAY);
}

TEST_CASE_METHOD(PortalSignalFixture, "Buried sprites do not inherit surface snow", "[buried-visuals]")
{
	AutoRestoreBackup climate(_settings_game.game_creation.landscape, LandscapeType::Arctic);
	const TileIndex tile = TileXY(11, 10);
	SetRailGroundType(tile, RailGroundType::SnowOrDesert);
	CHECK(GetTerrainType(tile) == 4);
	CHECK(GetTerrainType(tile, TileContext::Underground) == 0);
	CHECK(GetTerrainType(tile) == 4);
	SetRailGroundType(tile, RailGroundType::HalfTileSnow);
	CHECK(GetTerrainType(tile, TileContext::UpperHalftile) == 4);
	CHECK(GetTerrainType(tile, TileContext::Underground) == 0);
	SetRailGroundType(tile, RailGroundType::Barren);
	CHECK(GetTerrainType(tile) == GetTerrainType(tile, TileContext::Underground));
}

TEST_CASE_METHOD(PortalSignalFixture, "Cross-layer signal display follows clear heads without changing their authority", "[buried-visuals][buried-signals]")
{
	const auto facing = GENERATE(TRACKDIR_X_SW, TRACKDIR_X_NE);
	const bool reverse = facing == TRACKDIR_X_NE;
	const uint entry = reverse ? 21 : 11, exit = reverse ? 11 : 21;
	const int16_t high = 1;
	AutoRestoreBackup<uint8_t> aspects(_extra_aspects, 2);
	AutoRestoreBackup masks(_signal_style_masks, SignalStyleMasks{});
	auto signal = [&](uint x, uint y) {
		REQUIRE(Command<Commands::BuildSignal>::Do(DoCommandFlag::Execute, TileXY(x, y), TRACK_X, SignalType::PathOneWay,
				SignalVariant::Electric, 0, 1, BuildSignalFlags{}, SCG_CURRENT_GROUP, 0, SignalAlongTrackdir(facing)).Succeeded());
	};
	for (uint x = 10; x <= 22; x++) MakeRailNormal(TileXY(x, 24), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x : {10u, 11u, 14u, 18u, 21u, 22u}) {
		signal(x, 24);
		if (x < 12 || x > 20) {
			signal(x, 10);
		} else {
			auto &rail = _buried_tracks.at({x == 14 ? 0 : high, TileXY(x, 10)});
			SetBit(rail.signals, facing);
			SetBit(rail.one_way, TRACK_X);
		}
	}
	InvalidateBuriedSignalBlocks();
	UpdateSignalsInBuffer();
	UpdateAllSignalAspects();
	auto view = [&](uint x) { return GetSignalDisplayAspect(TileXY(x, 10), facing, x == 14 ? 0 : x == 18 ? high : INT16_MIN); };
	const uint first = reverse ? 18 : 14, last = reverse ? 14 : 18;
	const auto stored = GetSignalAspect(TileXY(entry, 10), TRACK_X);
	CAPTURE(facing, stored);
	REQUIRE(stored == 1);
	REQUIRE(GetSignalAspectGeneric(TileXY(entry, 24), facing, false) == 3);
	for (uint x : {10u, 11u, 14u, 18u, 21u, 22u}) {
		CAPTURE(x);
		CHECK(view(x) == GetSignalAspectGeneric(TileXY(x, 24), facing, false));
	}
	CHECK(GetSignalAspect(TileXY(entry, 10), TRACK_X) == stored);
	CHECK(GetSignalStateByTrackdir(TileXY(entry, 10), facing) == SignalState::Green);
	CHECK(GetSignalDisplayAspect(TileXY(18, 10), facing, 0) == 0);
	CHECK(GetSignalDisplayAspect(TileXY(first, 10), ReverseTrackdir(facing), reverse ? high : 0) == 0);
	SECTION("The first occupied block is red and its predecessor is yellow") {
		const VehicleID train{42};
		REQUIRE(_underground_reservations.Restore(train, {StraightPiece(16, 0)}, 0));
		UpdateSignalsInBuffer();
		CHECK(view(first) == 0);
		CHECK(view(entry) == 1);
		CHECK(_underground_reservations.GetReservedTracks(TileXY(16, 10), 0) == TRACK_BIT_X);
		REQUIRE(_underground_reservations.ReleaseThrough(train, 1));
		UpdateSignalsInBuffer();
		CHECK(view(first) == 3);
		CHECK(view(entry) == 3);
	}
	SECTION("A red surface head remains restrictive across the outlet") {
		SetSignalStateByTrackdir(TileXY(exit, 10), facing, SignalState::Red);
		CHECK(view(exit) == 0);
		CHECK(view(last) == 1);
		CHECK(view(first) == 2);
	}
	SECTION("No invented aspect at a broken connection or unresolved turnout") {
		auto &rail = _buried_tracks.at({0, TileXY(16, 10)});
		rail.bits = TRACK_BIT_X | TRACK_BIT_Y;
		CHECK(view(first) == 1);
		const VehicleID train{44};
		REQUIRE(_underground_reservations.Restore(train, {{rail.tile, facing, 0, 0}}, 0));
		CHECK(view(first) == 3);
		REQUIRE(_underground_reservations.ReleaseThrough(train, 1));
		REQUIRE(_underground_reservations.Restore(train, {{rail.tile, ReverseTrackdir(facing), 0, 0}}, 0));
		CHECK(view(first) == 1);
		REQUIRE(_underground_reservations.ReleaseThrough(train, 1));
		rail.bits = TRACK_BIT_Y;
		CHECK(view(first) == 1);
	}
	SECTION("Claimed heads show the following clear surface blocks without extending the claim") {
		const int16_t level = reverse ? 0 : high;
		const auto tile = TileXY(last, 10);
		const VehicleID train{45};
		REQUIRE(_underground_reservations.Restore(train, {{tile, facing, level, level}}, 0));
		UpdateSignalsInBuffer();
		REQUIRE(_underground_reservations.GetSignalAspect(tile, level, facing) == 1);
		CHECK(view(last) == 3);
		CHECK(_underground_reservations.IsDirectionReserved(tile, level, facing));
		CHECK(_underground_reservations.GetReservedTracks(TileXY(reverse ? 13 : 19, 10), level) == TRACK_BIT_NONE);
		auto &rail = _buried_tracks.at({level, tile});
		rail.signal_styles[TRACK_X] = 1;
		SetBit(_signal_style_masks.combined_normal_shunt, 1);
		CHECK(view(last) == 1);
	}
	SECTION("An occupied entry stays red") {
		const uint x = reverse ? 19 : 13;
		REQUIRE(_underground_reservations.Restore(VehicleID{46}, {{TileXY(x, 10), facing, int16_t(reverse), int16_t(reverse)}}, 0));
		UpdateSignalsInBuffer();
		REQUIRE(GetSignalStateByTrackdir(TileXY(entry, 10), facing) == SignalState::Red);
		CHECK(view(entry) == 0);
	}
	SECTION("A controlled mouth and a wrong-way signal limit the displayed aspect") {
		auto &mouth = AddBuriedRail(reverse ? 20 : 12, reverse ? high : 0);
		SetBit(mouth.signals, facing);
		SetBit(mouth.one_way, TRACK_X);
		CHECK(view(entry) == 1);
		SetBit(mouth.auto_green, facing);
		CHECK(view(entry) == 3);
		mouth.signals = TrackdirToTrackdirBits(ReverseTrackdir(facing));
		CHECK(view(entry) == 1);
	}
	SECTION("A non-incrementing style contributes no spare block") {
		SetSignalStateByTrackdir(TileXY(exit, 10), facing, SignalState::Red);
		_buried_tracks.at({reverse ? 0 : high, TileXY(last, 10)}).signal_styles[TRACK_X] = 1;
		SetBit(_signal_style_masks.non_aspect_inc, 1);
		CHECK(view(first) == 1);
	}
	SECTION("Two-aspect signals are unchanged") {
		_extra_aspects = 0;
		CHECK(view(entry) == 1);
		CHECK(view(first) == 1);
	}
}

TEST_CASE_METHOD(PortalSignalFixture, "Rail portal signals use real cross-layer block occupancy", "[buried-signals]")
{
	const Trackdir facing = TRACKDIR_X_SW;
	const auto approach = TileXY(11, 10);
	const auto below = TileXY(16, 10);
	REQUIRE(Command<Commands::BuildSignal>::Do(DoCommandFlag::Execute, approach, TRACK_X, SignalType::PathOneWay, SignalVariant::Electric,
			0, 1, BuildSignalFlags{}, SCG_CURRENT_GROUP, 0, SignalAlongTrackdir(facing)).Succeeded());
	auto &rail = _buried_tracks.at({0, below});
	SetBit(rail.signals, facing);
	SetBit(rail.one_way, TRACK_X);
	InvalidateBuriedSignalBlocks();
	UpdateSignalsInBuffer();
	CHECK(GetSignalStateByTrackdir(approach, facing) == SignalState::Green);
	CHECK(_underground_reservations.GetSignalAspect(below, 0, facing) == 1);

	const VehicleID first{42}, second{43};
	REQUIRE(_underground_reservations.Restore(first, {StraightPiece(14, 0)}, 0));
	REQUIRE(_underground_reservations.Restore(second, {{TileXY(20, 10), facing, 1, 1}}, 0));
	UpdateSignalsInBuffer();
	CHECK(GetSignalStateByTrackdir(approach, facing) == SignalState::Red);
	CHECK(_underground_reservations.GetSignalAspect(below, 0, facing) == 0);

	REQUIRE(_underground_reservations.ReleaseThrough(first, 1));
	REQUIRE(_underground_reservations.ReleaseThrough(second, 1));
	REQUIRE(_underground_reservations.Restore(second, {StraightPiece(18, 0)}, 0));
	UpdateSignalsInBuffer();
	CHECK(GetSignalStateByTrackdir(approach, facing) == SignalState::Green);
	CHECK(_underground_reservations.GetSignalAspect(below, 0, facing) == 1);

	ClrBit(rail.one_way, TRACK_X);
	InvalidateBuriedSignalBlocks();
	UpdateSignalsInBuffer();
	CHECK(_underground_reservations.GetSignalAspect(below, 0, facing) == 0);
}

TEST_CASE_METHOD(PortalSignalFixture, "A plan that was dropped stays dropped in a saved world", "[underground-reservations]")
{
	const auto facing = TrackToTrackdir(TRACK_X);
	const VehicleID train{42};
	REQUIRE(_underground_reservations.Restore(train, {{TileXY(13, 10), facing, 0, 0}, {TileXY(14, 10), facing, 0, 0}}, 0, 1));
	const auto versions = _sl_xv_feature_versions;
	auto restore = scope_guard([&] { _sl_xv_feature_versions = versions; });
	SlXvSetCurrentState();
	CHECK(_sl_xv_feature_versions[XSLFI_UNDERGROUND_RAIL] < 24);
	REQUIRE(_underground_reservations.DiscardUnreservedSuffix(train, 1));
	REQUIRE(_underground_reservations.Claims().at(train).suffix_discarded);
	SlXvSetCurrentState();
	CHECK(_sl_xv_feature_versions[XSLFI_UNDERGROUND_RAIL] == 24);
	_underground_reservations.ClearSuffixDiscarded(train);
	SlXvSetCurrentState();
	CHECK(_sl_xv_feature_versions[XSLFI_UNDERGROUND_RAIL] < 24);
}

TEST_CASE_METHOD(PortalSignalFixture, "A train in a mouth stands on the track of that mouth, wherever it set out from", "[buried-rail-type]")
{
	if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
	const auto drop_vehicles = scope_guard([]() { _vehicle_pool.CleanPool(); });
	const auto label = [](RailType railtype) { return FlattenNewGRFLabel(GetRailTypeInfo(railtype)->label); };
	const TileIndex left = TileXY(12, 10), right = TileXY(20, 10), depot = TileXY(15, 10);
	for (auto &[place, rail] : _buried_tracks) rail.label = label(RAILTYPE_ELECTRIC);
	_unfinished_portals.at(left) = label(RAILTYPE_MONO);
	_unfinished_portals.at(right) = label(RAILTYPE_ELECTRIC);

	Train *part = Train::Create();
	part->owner = _current_company;
	part->track = TRACK_BIT_X;
	part->vehstatus.Set(VehState::Hidden);
	part->flags.Set(VehicleRailFlag::OnBuriedTrack);
	const auto railtype_at = [&](TileIndex tile, int level) {
		part->x_pos = TileX(tile) * TILE_SIZE + TILE_SIZE / 2;
		part->y_pos = TileY(tile) * TILE_SIZE + TILE_SIZE / 2;
		part->z_pos = level * TILE_HEIGHT;
		return part->GetRunningRailType();
	};

	/* The tile of a part below the ground stays the one from which it set out: a depot down there, or the mouth by which it came in. */
	for (const TileIndex from : {depot, left, right}) {
		CAPTURE(from);
		part->tile = from;
		CHECK(railtype_at(right, 1) == RAILTYPE_ELECTRIC);
		CHECK(railtype_at(left, 0) == RAILTYPE_MONO);
		CHECK(railtype_at(TileXY(16, 10), 0) == RAILTYPE_ELECTRIC);
	}
}

TEST_CASE_METHOD(PortalSignalFixture, "A way below the ground ends where the track of a company ends that goes", "[underground-reservations]")
{
	AutoRestoreBackup sharing(_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)], true);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, TBM_ORIGINAL);
	const auto facing = TrackToTrackdir(TRACK_X);
	const CompanyID other = Company::Create()->index;
	Train *v = Train::Create();
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); });
	v->owner = _current_company;
	v->track = TRACK_BIT_X;
	v->SetFrontEngine();
	v->x_pos = 15 * TILE_SIZE + 8;
	v->y_pos = 10 * TILE_SIZE + 8;
	std::vector<UndergroundRouteStep> route;
	for (uint x = 13; x <= 16; x++) route.push_back({TileXY(x, 10), facing, 0, 0});
	/* What of the way goes with the other company, and how much of it was booked. */
	struct Case { uint from, to, booked; size_t first, left; bool planned_anew; };
	const Case c = GENERATE(Case{17, 17, 2, 0, 4, false}, Case{15, 16, 2, 0, 2, true}, Case{16, 16, 4, 0, 3, false}, Case{13, 13, 4, 1, 4, false}, Case{13, 14, 4, 2, 4, false});
	CAPTURE(c.from, c.to, c.booked);
	for (uint x = c.from; x <= c.to; x++) for (auto &[key, rail] : _buried_tracks) if (key.second == TileXY(x, 10)) rail.owner = other.base();
	REQUIRE(_underground_reservations.Restore(v->index, route, 0, c.booked));
	CHECK_FALSE(HandleRemovedWayBelowGround(*v, other));
	const auto &claim = _underground_reservations.Claims().at(v->index);
	CHECK(claim.first == c.first);
	CHECK(claim.route.size() == c.left);
	CHECK(claim.suffix_discarded == c.planned_anew);
}

TEST_CASE_METHOD(PortalSignalFixture, "Whoever has planned to go over track below the ground plans anew when it is taken away", "[buried-signals]")
{
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	const auto facing = TrackToTrackdir(TRACK_X);
	const auto step = [facing](uint x) { return UndergroundRouteStep{TileXY(x, 10), facing, 0, 0}; };
	/* The signal at 14 is the end of what is booked. */
	REQUIRE(Command<Commands::BuriedSignal>::Do(DoCommandFlag::Execute, TileXY(14, 10), TileXY(14, 10), 0, TRACK_X, to_underlying(SignalType::Path),
			to_underlying(SignalVariant::Electric), 1, false, 0, false, SignalDragFlags{}, to_underlying(INVALID_TRACKDIR), BuildSignalFlags::None, RemoveSignalFlags::None).Succeeded());
	const VehicleID train{42};
	REQUIRE(_underground_reservations.Restore(train, {step(13), step(14), step(15), step(16)}, 0, 1));
	const auto &claim = _underground_reservations.Claims().at(train);
	const auto remove = [](uint x, DoCommandFlags flags) { return CmdBuriedTrack(flags, TileXY(x, 10), TileXY(x, 10), RAILTYPE_RAIL, TRACK_X, 0, true); };
	CHECK(remove(13, DoCommandFlag::Execute).GetErrorMessage() == STR_ERROR_UNDERGROUND_TRACK_RESERVED);

	const uint gone = GENERATE(0u, 15u, 16u);
	CAPTURE(gone);
	if (gone != 0) {
		REQUIRE(remove(gone, {}).Succeeded());
		CHECK(claim.route.size() == 4);
		SECTION("somebody takes it away") {
			REQUIRE(remove(gone, DoCommandFlag::Execute).Succeeded());
			CHECK(claim.route.size() == 1);
			CHECK(claim.suffix_discarded);
		}
		SECTION("it goes in another way") {
			_buried_tracks.erase({0, TileXY(gone, 10)});
			CHECK_FALSE(_underground_reservations.ExtendAtSignal(train));
		}
	}
	_underground_reservations.ExtendAtSignal(train);
	CHECK(claim.end == (gone == 0 ? 4 : 1));
}

TEST_CASE_METHOD(PortalSignalFixture, "A train that has not come in yet keeps nothing below the ground when the company of the mouth goes", "[underground-reservations]")
{
	AutoRestoreBackup sharing(_settings_game.economy.infrastructure_sharing[to_underlying(VehicleType::Train)], true);
	AutoRestoreBackup<uint8_t> braking(_settings_game.vehicle.train_braking_model, TBM_ORIGINAL);
	const CompanyID other = Company::Create()->index;
	Train *v = Train::Create();
	auto cleanup = scope_guard([] { _vehicle_pool.CleanPool(); });
	v->owner = _current_company;
	v->track = TRACK_BIT_X;
	v->SetFrontEngine();
	v->tile = TileXY(11, 10);
	v->x_pos = 11 * TILE_SIZE + 8;
	v->y_pos = 10 * TILE_SIZE + 8;
	SetTileOwner(TileXY(12, 10), other);
	std::vector<UndergroundRouteStep> route;
	for (uint x = 12; x <= 16; x++) route.push_back({TileXY(x, 10), TRACKDIR_X_SW, 0, 0});
	REQUIRE(IsBuriedPortal(route.front()));
	REQUIRE(_underground_reservations.Restore(v->index, route, 0, 4));
	CHECK_FALSE(HandleRemovedWayBelowGround(*v, other));
	CHECK_FALSE(_underground_reservations.Claims().contains(v->index));
}

TEST_CASE_METHOD(PortalSignalFixture, "Whoever has planned to go up a ramp plans anew when it is taken away, from its upper end as well as from its lower one", "[buried-signals]")
{
	Company::Get(_current_company)->avail_railtypes.Set(RAILTYPE_RAIL);
	const std::vector<UndergroundRouteStep> route{{TileXY(15, 10), TRACKDIR_X_SW, 0, 0}, {TileXY(16, 10), TRACKDIR_X_SW, 0, 0}, {TileXY(17, 10), TRACKDIR_X_SW, 0, 1}, {TileXY(18, 10), TRACKDIR_X_SW, 1, 1}};
	const VehicleID train{42};
	REQUIRE(_underground_reservations.Restore(train, route, 0, 1));
	const int16_t level = GENERATE(as<int16_t>{}, 0, 1);
	CAPTURE(level);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(17, 10), TileXY(17, 10), RAILTYPE_RAIL, TRACK_X, level, true).Succeeded());
	const auto &claim = _underground_reservations.Claims().at(train);
	CHECK(claim.route.size() == 1);
	CHECK(claim.suffix_discarded);
}
