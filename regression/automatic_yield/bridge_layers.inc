/* Three player-operated trains on two levels at the same map coordinate. */
#include "tunnelbridge_cmd.h"
#include "bridge_map.h"

namespace bridge_layers {

constexpr uint CROSS_X = 45;
constexpr uint CROSS_Y = 80;
constexpr uint ENTRANCE_X = 30;
constexpr uint EXIT_X = 66;

static TileIndex PhysicalTile(const Train *part)
{
	return TileVirtXY(part->x_pos, part->y_pos);
}

static void Toggle(Train *v)
{
	DemoRequire(CmdStartStopVehicle(DoCommandFlag::Execute, v->index, true), "start/stop train");
}

static Train *Buy(TileIndex depot, StationID station, const char *name)
{
	const auto result = CmdBuildVehicle(DoCommandFlag::Execute, depot, EngineID{11}, false, INVALID_CARGO, ClientID::Invalid);
	DemoRequire(result, "buy engine");
	Train *train = Train::Get(result.GetResultDataWithType().GetOrDefault<VehicleID>(VehicleID::Invalid()));
	for (int i = 0; i < 3; ++i) {
		const auto wagon = CmdBuildVehicle(DoCommandFlag::Execute, depot, EngineID{27}, false, INVALID_CARGO, ClientID::Invalid);
		DemoRequire(wagon, "buy wagon");
		const auto id = wagon.GetResultDataWithType().GetOrDefault<VehicleID>(VehicleID::Invalid());
		DemoRequire(CmdMoveRailVehicle(DoCommandFlag::Execute, id, train->Last()->index, MoveRailVehicleFlags::None), "couple");
	}
	DemoRequire(CmdRenameVehicle(DoCommandFlag::Execute, train->index, name), "name");
	Order order;
	order.MakeGoToStation(station);
	DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{0}, order)), "order");
	return train;
}

static void Build(Train *&lead, Train *&following, Train *&ground)
{
	_current_company = OWNER_DEITY;
	DemoRequire(CmdFoundTown(DoCommandFlag::Execute, TileXY(100, 15), TownSize::Small, false, TownLayout::Original, false, 0, "Bridge test"), "found town");
	_game_mode = GameMode::Normal;
	Company *company = DoStartupNewCompany(DSNC_NONE);
	_current_company = _local_company;
	SetLocalCompany(company->index);
	_current_company = company->index;
	company->money = 10000000;
	_pause_mode = {};
	for (uint x = 11; x < ENTRANCE_X; ++x) DemoRail(x, CROSS_Y, TRACK_X);
	for (uint x = EXIT_X + 1; x <= 100; ++x) DemoRail(x, CROSS_Y, TRACK_X);
	for (uint y = 51; y <= 111; ++y) DemoRail(CROSS_X, y, TRACK_Y);
	DemoRequire(CmdBuildBridge(DoCommandFlag::Execute, TileXY(EXIT_X, CROSS_Y), TileXY(ENTRANCE_X, CROSS_Y),
			TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None), "bridge");
	DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, TileXY(10, CROSS_Y), RAILTYPE_RAIL, DiagDirection::SW), "bridge depot");
	DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, TileXY(CROSS_X, 50), RAILTYPE_RAIL, DiagDirection::SE), "ground depot");
	auto station = [](TileIndex t, Axis axis) {
		DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute, t, RAILTYPE_RAIL, axis, 1, 6, StationClassID{0}, 0, StationID::Invalid(), false), "station");
		return GetStationIndex(t);
	};
	const StationID upper = station(TileXY(94, CROSS_Y), Axis::X);
	const StationID lower = station(TileXY(CROSS_X, 105), Axis::Y);
	DemoSignal(18, CROSS_Y);
	DemoSignal(ENTRANCE_X - 2, CROSS_Y);
	DemoSignal(EXIT_X + 5, CROSS_Y);
	DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(CROSS_X, 70), TRACK_Y, SignalType::Path, SignalVariant::Electric,
			0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_Y_SE)), "ground signal");
	lead = Buy(TileXY(10, CROSS_Y), upper, "桥面前车");
	following = Buy(TileXY(10, CROSS_Y), upper, "桥面后车");
	ground = Buy(TileXY(CROSS_X, 50), lower, "地面列车");
	Toggle(lead);
}

static bool Overlap(const Train *lead, const Train *ground)
{
	for (const Train *part = lead; part != nullptr; part = part->Next()) {
		if (PhysicalTile(part) == PhysicalTile(ground) && part->track == TRACK_BIT_WORMHOLE && part->z_pos > ground->z_pos) return true;
	}
	return false;
}

static void Snapshot(const Train *lead, const Train *following, const Train *ground)
{
	const auto crossing = TileXY(CROSS_X, CROSS_Y);
	assert(IsBridgeAbove(crossing) && GetBridgeAxis(crossing) == Axis::X);
	assert(GetTrainForReservation(GetNorthernBridgeEnd(crossing), TRACK_X) == lead);
	assert(GetTrainForReservation(crossing, TRACK_Y) == ground);
	assert(GetSignalStateByTrackdir(TileXY(ENTRANCE_X - 2, CROSS_Y), TRACKDIR_X_SW) == SignalState::Red);
	for (auto *train : {lead, following, ground}) {
		for (auto *v = train; v != nullptr; v = v->Next()) {
			fprintf(demo_log, "SNAP %u %d %d %d tile=%u track=%u speed=%u\n", v->index.base(), v->x_pos, v->y_pos, v->z_pos, v->tile.base(), uint(v->track), v->cur_speed);
		}
	}
	fprintf(demo_log, "SNAP reservations %u %u %u\n", uint(GetBridgeReservationTrackBits(TileXY(ENTRANCE_X, CROSS_Y))),
			uint(GetBridgeReservationTrackBits(TileXY(EXIT_X, CROSS_Y))), uint(GetRailReservationTrackBits(TileXY(CROSS_X, CROSS_Y))));
}

static void Tick()
{
	if (HasModalProgress() || _generating_world) return;
	static Train *lead = nullptr, *following = nullptr, *ground = nullptr;
	static uint ticks = 0, waited = 0;
	static bool stopped = false, ground_started = false, crossed = false, released = false, checked_route = false;
	const bool reload = std::getenv("PXP_SERVICE_RELOAD") != nullptr;
	const auto path = std::string(std::getenv("PXP_DEMO_OUTPUT"));
	if (lead == nullptr) {
		if (_game_mode != (reload ? GameMode::Normal : GameMode::Editor)) return;
		demo_log = fopen((path + (reload ? "/reload.log" : "/run.log")).c_str(), "w");
		if (!reload) {
			Build(lead, following, ground);
		} else {
			for (auto *v : Train::Iterate()) {
				if (!v->IsPrimaryVehicle()) continue;
				if (v->unitnumber == 1) lead = v;
				if (v->unitnumber == 2) following = v;
				if (v->unitnumber == 3) ground = v;
			}
			assert(lead && following && ground);
			assert(Overlap(lead, ground) && lead->cur_speed == 0 && following->cur_speed == 0);
			Snapshot(lead, following, ground);
			stopped = ground_started = crossed = checked_route = true;
			SetLocalCompany(lead->owner);
			_current_company = lead->owner;
			_pause_mode = {};
		}
	}
	const auto entrance = TileXY(ENTRANCE_X, CROSS_Y);
	const auto exit = TileXY(EXIT_X, CROSS_Y);
	const auto crossing = TileXY(CROSS_X, CROSS_Y);
	if (!checked_route && TileX(PhysicalTile(lead)) == 16) {
		auto deck = YapfTrainPlanRoute(lead, lead->tile, TRACKDIR_X_SW, 256, {}, TileXY(85, CROSS_Y), TRACKDIR_X_SW);
		auto below = YapfTrainPlanRoute(ground, TileXY(CROSS_X, 52), TRACKDIR_Y_SE, 256, {}, TileXY(CROSS_X, 102), TRACKDIR_Y_SE);
		assert(deck.complete && below.complete);
		assert(std::any_of(deck.path.begin(), deck.path.end(), [&](const auto &s) { return s.wormhole_from == entrance && s.tile == exit; }));
		assert(std::none_of(deck.path.begin(), deck.path.end(), [&](const auto &s) { return s.tile == crossing; }));
		assert(std::any_of(below.path.begin(), below.path.end(), [&](const auto &s) { return s.tile == crossing && s.trackdir == TRACKDIR_Y_SE; }));
		/* A projected bridge point selects the directed across track at its
		 * entry ramp. Requiring the surface track at the same (x,y) instead
		 * must not allow a path across the deck to satisfy the request. */
		const auto via_deck = std::pair(GetNorthernBridgeEnd(crossing), TRACKDIR_X_SW);
		const auto via_ground = std::pair(crossing, TRACKDIR_Y_SE);
		const auto via = [](const Train *v, TileIndex from, Trackdir td, TileIndex target, const auto &point) {
			return YapfTrainPlanRoute(v, from, td, 256, {}, target, td, 256, point);
		};
		const auto upper_target = TileXY(85, CROSS_Y);
		const auto lower_origin = TileXY(CROSS_X, 52);
		const auto lower_target = TileXY(CROSS_X, 102);
		assert(via(lead, lead->tile, TRACKDIR_X_SW, upper_target, via_deck).complete);
		assert(via(ground, lower_origin, TRACKDIR_Y_SE, lower_target, via_ground).complete);
		assert(via(lead, lead->tile, TRACKDIR_X_SW, upper_target, via_ground).reason == YapfRailRouteReason::NoPath);
		assert(via(ground, lower_origin, TRACKDIR_Y_SE, lower_target, via_deck).reason == YapfRailRouteReason::NoPath);
		checked_route = true;
	}
	if (!stopped && TileX(PhysicalTile(lead)) >= CROSS_X) {
		assert(lead->track == TRACK_BIT_WORMHOLE && checked_route);
		Toggle(lead);
		Toggle(following);
		stopped = true;
	}
	if (stopped && !released) {
		assert(TileX(PhysicalTile(following)) < ENTRANCE_X);
		if (lead->cur_speed == 0 && following->cur_speed == 0 && TileX(PhysicalTile(following)) >= ENTRANCE_X - 4) {
			if (++waited == 100 && !ground_started) {
				Toggle(ground);
				ground_started = true;
			}
		}
		if (!crossed && ground_started && PhysicalTile(ground) == crossing && Overlap(lead, ground)) {
			Snapshot(lead, following, ground);
			AutoRestoreBackup pause(_pause_mode, _pause_mode);
			_pause_mode.Set(PauseMode::Normal);
			ScrollMainWindowToTile(crossing, true);
			const auto result = SaveOrLoad(path + "/bridge-overlap.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false);
			if (result != SaveLoadResult::Ok) std::exit(3);
			crossed = true;
		}
		if (crossed && TileY(PhysicalTile(ground->Last())) > CROSS_Y + 1) {
			assert(lead->cur_speed == 0 && following->cur_speed == 0);
			Toggle(lead);
			released = true;
		}
	}
	/* This bridge has a single PBS block. Observe the front and the actual tail
	 * every tick, including during the leader's acceleration out of the span. */
	if (released && TileX(PhysicalTile(lead->Last())) < EXIT_X) {
		assert(TileX(PhysicalTile(following)) < ENTRANCE_X);
	}
	if (released && TileX(PhysicalTile(following->Last())) > EXIT_X) {
		assert(!following->vehstatus.Test(VehState::Crashed) && !lead->vehstatus.Test(VehState::Crashed) && !ground->vehstatus.Test(VehState::Crashed));
		fprintf(demo_log, "STRICT PASS bridge layers route=1 overlap=1 ground_cleared=1 follower_crossed=1 reload=%u\n", reload);
		_exit_game = true;
	}
	if (++ticks % 500 == 0) {
		fprintf(demo_log, "tick=%u lead=%u speed=%u following=%u speed=%u ground=%u waited=%u\n", ticks, TileX(PhysicalTile(lead)), lead->cur_speed, TileX(PhysicalTile(following)), following->cur_speed, TileY(PhysicalTile(ground)), waited);
		fflush(demo_log);
	}
	if (ticks > 12000) std::exit(3);
}

} // namespace bridge_layers
