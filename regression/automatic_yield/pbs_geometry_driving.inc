/* Drive two routes which share exactly one tile, with disjoint or conflicting rails. */
#include "time_type.h"

namespace {
struct CrossingTrain {
    Train *train;
    Track track;
    uint stopped_ticks = 0;
    uint longest_stop = 0;
    uint stalls = 0;
    bool traversed = false;
    bool tail_clear = false;
};

std::vector<CrossingTrain> crossing_trains;
bool crossing_conflict;
TileIndex crossing_tile;
uint64_t path_requests = 0;
uint64_t path_failures = 0;
uint64_t path_time = 0;

void CrossingRequire(bool condition, const char *message)
{
    if (condition) return;
    fprintf(demo_log, "FAIL %s\n", message);
    fflush(demo_log);
    std::exit(43);
}

TileIndex CrossingStep(DiagDirection direction, uint distance)
{
    return crossing_tile + TileOffsByDiagDir(direction) * distance;
}

/** The two trains leave and clear the single track from separate terminal arms. */
void BuildOpposingTraffic()
{
    constexpr uint row = 65;
    constexpr uint west_turn = 54, east_turn = 86;
    for (uint x = 29; x < 112; ++x) DemoRail(x, row, TRACK_X);
    for (uint x : {west_turn, east_turn}) {
        const auto axial = x == west_turn ? DiagDirection::SW : DiagDirection::NE;
        for (Track track : {TRACK_UPPER, TRACK_LOWER, TRACK_LEFT, TRACK_RIGHT}) {
            const Trackdir td = TrackToTrackdir(track);
            const auto a = TrackdirToExitdir(td), b = TrackdirToExitdir(ReverseTrackdir(td));
            if ((a == axial && b == DiagDirection::SE) || (b == axial && a == DiagDirection::SE)) DemoRail(x, row, track);
        }
        for (uint y = row + 1; y < 97; ++y) DemoRail(x, y, TRACK_Y);
    }

    const std::array<std::pair<TileIndex, DiagDirection>, 4> termini{{
        {TileXY(28, row), DiagDirection::SW}, {TileXY(112, row), DiagDirection::NE},
        {TileXY(east_turn, 97), DiagDirection::NW}, {TileXY(west_turn, 97), DiagDirection::NW},
    }};
    for (const auto &[tile, dir] : termini) DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, tile, RAILTYPE_RAIL, dir), "opposing depot");
    const std::array<std::pair<TileIndex, Trackdir>, 4> signals{{
        {TileXY(49, row), TRACKDIR_X_SW}, {TileXY(91, row), TRACKDIR_X_SW},
        {TileXY(east_turn, 69), TRACKDIR_Y_NW}, {TileXY(west_turn, 69), TRACKDIR_Y_SE},
    }};
    for (const auto &[tile, td] : signals) {
        DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, tile, TrackdirToTrack(td), SignalType::PathOneWay,
            SignalVariant::Electric, 0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(td)), "opposing path signal");
    }
    for (uint i : {0u, 2u}) {
        const auto result = CmdBuildVehicle(DoCommandFlag::Execute, termini[i].first, EngineID{14}, false, INVALID_CARGO, ClientID::Invalid);
        DemoRequire(result, "opposing locomotive");
        Train *train = Train::Get(result.GetResultDataWithType().GetOrDefault<VehicleID>(VehicleID::Invalid()));
        Order finish;
        finish.MakeGoToDepot(GetDepotDestinationIndex(termini[i + 1].first), {}, ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS, ODATFB_HALT);
        DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{0}, finish)), "opposing depot order");
        crossing_trains.push_back({train, TRACK_X});
        DemoRequire(CmdStartStopVehicle(DoCommandFlag::Execute, train->index, true), "opposing depart");
    }
}

void CrossingBuild()
{
    demo_log = fopen(std::getenv("PXP_CROSSING_LOG"), "w");
    _current_company = OWNER_DEITY;
    DemoRequire(CmdFoundTown(DoCommandFlag::Execute, TileXY(120, 80), TownSize::Small, false, TownLayout::Original, false, 0, "Crossing"), "town");
    _game_mode = GameMode::Normal;
    Company *company = DoStartupNewCompany(DSNC_NONE);
    company->money = 10000000;
    _current_company = _local_company;
    SetLocalCompany(company->index);
    _current_company = company->index;
    _settings_game.vehicle.train_braking_model = TBM_REALISTIC;
    _settings_game.vehicle.never_expire_vehicles = true;
    _settings_game.difficulty.vehicle_breakdowns = static_cast<VehicleBreakdowns>(0);
    _pause_mode = {};
    crossing_tile = TileXY(70, 65);
    const std::string_view layout = std::getenv("PXP_CROSSING_LAYOUT");
    crossing_conflict = layout != "parallel";
    if (layout == "opposing") {
        BuildOpposingTraffic();
        path_requests = path_failures = path_time = 0;
        return;
    }
    const uint count = ParseInteger<uint>(std::getenv("PXP_CROSSING_TRAINS")).value();
    const std::array<Track, 2> tracks = crossing_conflict ? std::array{TRACK_X, TRACK_Y} : std::array{TRACK_UPPER, TRACK_LOWER};
    for (uint route = 0; route < tracks.size(); ++route) {
        const Track track = tracks[route];
        const Trackdir td = TrackToTrackdir(track);
        const auto entry = TrackdirToExitdir(ReverseTrackdir(td));
        const auto exit = TrackdirToExitdir(td);
        DemoRail(TileX(crossing_tile), TileY(crossing_tile), track);

        for (auto ray : {entry, exit}) {
            for (uint distance = 1; distance < 42; ++distance) {
                const TileIndex tile = CrossingStep(ray, distance);
                DemoRail(TileX(tile), TileY(tile), DiagDirToDiagTrack(ray));
            }
            DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, CrossingStep(ray, 42), RAILTYPE_RAIL, ReverseDiagDir(ray)), "endpoint depot");
            const auto direction = ray == entry ? ReverseDiagDir(ray) : ray;
            for (uint distance : {3u, 11u, 19u}) {
                DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, CrossingStep(ray, distance),
                    DiagDirToDiagTrack(ray), SignalType::PathOneWay, SignalVariant::Electric, 0, 1,
                    BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(DiagDirToDiagTrackdir(direction))), "path signal");
            }
        }
        const TileIndex station_tile = CrossingStep(exit, 25);
        DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute, station_tile, RAILTYPE_RAIL, DiagDirToAxis(exit),
            1, 5, StationClassID{0}, 0, StationID::Invalid(), false), "terminal station");

        for (uint i = route; i < count; i += tracks.size()) {
            const TileIndex depot = CrossingStep(entry, 42);
            auto build = [&](EngineID engine) {
                auto result = CmdBuildVehicle(DoCommandFlag::Execute, depot, engine, false, INVALID_CARGO, ClientID::Invalid);
                DemoRequire(result, "build train vehicle");
                return result.GetResultDataWithType().GetOrDefault<VehicleID>(VehicleID::Invalid());
            };
            Train *train = Train::Get(build(EngineID{14}));
            for (uint n = 0; n < ((i / 2) % 2 ? 9u : 1u); ++n) {
                DemoRequire(CmdMoveRailVehicle(DoCommandFlag::Execute, build(EngineID{27}), train->Last()->index,
                    MoveRailVehicleFlags::None), "attach wagon");
            }
            Order stop;
            stop.MakeGoToStation(GetStationIndex(station_tile));
            stop.SetLoadType(OrderLoadType::NoLoad);
            DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{0}, stop)), "station order");
            Order end;
            end.MakeGoToDepot(GetDepotDestinationIndex(CrossingStep(exit, 42)), {}, ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS, ODATFB_HALT);
            DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{1}, end)), "depot order");
            crossing_trains.push_back({train, track});
            DemoRequire(CmdStartStopVehicle(DoCommandFlag::Execute, train->index, true), "depart");
        }
    }
    path_requests = path_failures = path_time = 0;
}
}

void RecordPBSGeometryRequest(bool success, uint64_t duration)
{
    ++path_requests;
    if (!success) ++path_failures;
    path_time += duration;
}

void PBSGeometryDrivingTick()
{
    if (HasModalProgress() || _generating_world) return;
    if (_game_mode == GameMode::Editor && crossing_trains.empty()) CrossingBuild();
    if (_game_mode != GameMode::Normal || crossing_trains.empty()) return;
    static uint tick = 0, simultaneous = 0;
    static uint64_t queries = 0, query_time = 0;
    ++tick;
    bool all_finished = true;
    uint occupied_count = 0;
    TrackBits physically_occupied = TRACK_BIT_NONE;
    for (auto &entry : crossing_trains) {
        Train *train = entry.train;
        CrossingRequire(!train->vehstatus.Test(VehState::Crashed), "collision");
        bool present = false;
        for (const Train *part = train->First(); part != nullptr; part = part->Next()) {
            if (part->tile != crossing_tile) continue;
            CrossingRequire(part->track == TrackToTrackBits(entry.track), "unexpected track on the shared tile");
            present = true;
        }
        if (present) {
            CrossingRequire(!entry.tail_clear, "re-entered the shared tile");
            CrossingRequire(!TrackOverlapsTracks(physically_occupied, entry.track), "physically conflicting consists on the shared tile");
            physically_occupied |= TrackToTrackBits(entry.track);
            ++occupied_count;
            if (!entry.traversed) fprintf(demo_log, "ENTER tick=%u train=%u length=%u\n", tick, train->unitnumber, train->gcache.cached_total_length);
            entry.traversed = true;
        } else if (entry.traversed && !entry.tail_clear) {
            entry.tail_clear = true;
            fprintf(demo_log, "TAIL tick=%u train=%u reserved=%u\n", tick, train->unitnumber, unsigned(GetReservedTrackbits(crossing_tile)));
        }

        const bool stalled = train->flags.Test(VehicleRailFlag::Stuck);
        if (stalled && entry.stopped_ticks++ == 0) ++entry.stalls;
        if (!stalled) {
            entry.longest_stop = std::max(entry.longest_stop, entry.stopped_ticks);
            entry.stopped_ticks = 0;
        }
        if (!train->vehstatus.Test(VehState::Stopped)) all_finished = false;
        if ((tick & 7) == 0 && IsPlainRailTile(train->GetMovingFront()->tile)) {
            const auto begin = MicrosecondsRealtimeTicks();
            const Train *blocker = FindForeignTrainOnReservation(train);
            query_time += MicrosecondsRealtimeTicks() - begin;
            ++queries;
            if (blocker != nullptr && blocker->tile == crossing_tile) {
                CrossingRequire(TrackOverlapsTracks(blocker->track, entry.track), "foreign train on a disjoint track");
            }
        }
    }
    CrossingRequire(!TracksOverlap(GetReservedTrackbits(crossing_tile)), "overlapping PBS reservations");
    simultaneous += occupied_count > 1;
    if (all_finished) {
        uint waits = 0, longest = 0;
        for (const auto &entry : crossing_trains) {
            CrossingRequire(entry.tail_clear, "train did not clear the shared tile");
            waits += entry.stalls;
            longest = std::max(longest, entry.longest_stop);
        }
        CrossingRequire(GetReservedTrackbits(crossing_tile) == TRACK_BIT_NONE, "reservation not released");
        CrossingRequire(crossing_conflict ? simultaneous == 0 : simultaneous > 0, "concurrency expectation");
        fprintf(demo_log, "STRICT PASS trains=%zu crossing=%d ticks=%u concurrent=%u stuck_events=%u longest_wait=%u checks=%llu usec=%llu requests=%llu rejected=%llu path_usec=%llu\n",
            crossing_trains.size(), crossing_conflict, tick, simultaneous, waits, longest,
            static_cast<unsigned long long>(queries), static_cast<unsigned long long>(query_time),
            static_cast<unsigned long long>(path_requests), static_cast<unsigned long long>(path_failures),
            static_cast<unsigned long long>(path_time));
        fclose(demo_log);
        _exit_game = true;
    }
    if (tick > 20000) {
        fprintf(demo_log, "FAIL deadline tick=%u simultaneous=%u\n", tick, simultaneous);
        fclose(demo_log);
        std::exit(42);
    }
}

