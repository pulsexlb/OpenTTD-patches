/* Native PBS acceptance for an unsignalled, bidirectional single-track bridge. */
#include "tunnelbridge_map.h"
#include "bridge_map.h"

namespace bridge_pbs_test {

struct Span {
    TileIndex first, last;
    bool Booked() const { return HasAcrossBridgeReservation(first) && HasAcrossBridgeReservation(last); }
    bool Empty() const { return TunnelBridgeIsFree(first, last, nullptr, TBIFM_ACROSS_ONLY).Succeeded(); }
};

static std::vector<Span> spans;
static std::vector<VehicleID> trains;
static VehicleID retry_train = VehicleID::Invalid();
static VehicleID lower_train = VehicleID::Invalid();
static bool rotated;
static uint length;
static std::string_view mode;
static bool audit_suffix;
static const auto EXEC = DoCommandFlag::Execute;

static void Check(bool condition, const char *message)
{
    if (condition) return;
    fprintf(stderr, "FAIL %s\n", message);
    std::exit(41);
}
static TileIndex At(uint x, uint y = 64) { return rotated ? TileXY(y, x) : TileXY(x, y); }
static uint Along(TileIndex tile) { return rotated ? TileY(tile) : TileX(tile); }
static DiagDirection Forward() { return rotated ? DiagDirection::SE : DiagDirection::SW; }
static DiagDirection Branch() { return rotated ? DiagDirection::SW : DiagDirection::SE; }
static Track Straight() { return DiagDirToDiagTrack(Forward()); }

static void Rail(TileIndex tile, Track track)
{
    DemoRail(TileX(tile), TileY(tile), track);
}

static void Signal(TileIndex tile, Track track, uint8_t faces, bool through = false)
{
    DemoRequire(CmdBuildSingleSignal(EXEC, tile, track, SignalType::Path, SignalVariant::Electric,
        0, 1, BuildSignalFlags::None, {}, 0, faces), "path signal");
    if (through) SetSignalAlwaysReserveThrough(tile, track, true);
}

static void Depot(TileIndex tile, DiagDirection out)
{
    DemoRequire(CmdBuildTrainDepot(EXEC, tile, RAILTYPE_RAIL, out), "terminal depot");
}

static void Save(const char *name)
{
    const auto file = std::string(std::getenv("PXP_DEMO_OUTPUT")) + "/" + name + ".sav";
    Check(SaveOrLoad(file, SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false)
        == SaveLoadResult::Ok, "write scenario");
}

static void Buy(uint i)
{
    const bool forward = (i % 2 == 0);
    const auto source = At(forward ? 20 : 113);
    auto build = [&](EngineID engine) {
        auto result = CmdBuildVehicle(EXEC, source, engine, false, INVALID_CARGO, ClientID::Invalid);
        DemoRequire(result, "buy vehicle");
        return result.GetResultDataWithType().GetOrDefault<VehicleID>(VehicleID::Invalid());
    };
    Train *train = Train::Get(build(EngineID{14}));
    for (uint wagon = 0; wagon < (i < 2 ? 12u : 2u); ++wagon) {
        DemoRequire(CmdMoveRailVehicle(EXEC, build(EngineID{27}), train->Last()->index,
            MoveRailVehicleFlags::None), "attach wagon");
    }
    Order order;
    order.MakeGoToDepot(GetDepotDestinationIndex(At(forward ? 95 : 34, 91)), {},
        ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS, ODATFB_HALT);
    DemoRequire(CmdInsertOrder(EXEC, InsertOrderCmdData(train->index, VehicleOrderID{0}, order)), "terminal order");
    trains.push_back(train->index);
}
static void Dispatch(uint i)
{
    DemoRequire(CmdStartStopVehicle(EXEC, trains.at(i), true), "dispatch");
}

static void Build()
{
    _current_company = OWNER_DEITY;
    DemoRequire(CmdFoundTown(EXEC, TileXY(100, 15), TownSize::Small, false, TownLayout::Original, false, 0, "Bridge PBS"), "town");
    _game_mode = GameMode::Normal;
    auto *company = DoStartupNewCompany(DSNC_NONE);
    _current_company = _local_company;
    SetLocalCompany(company->index);
    _current_company = company->index;
    company->money = 10000000;
    _settings_game.vehicle.train_braking_model = TBM_REALISTIC;
    _settings_game.pf.reserve_paths = true;
    _pause_mode = {};

    if (rotated) {
        for (uint x = 13; x <= 115; ++x) {
            for (uint y = 57; y <= 93; ++y) SetTileHeight(At(x, y), 4);
        }
    }
    if (mode == "chain") {
        for (uint x = 84; x <= 89; ++x) {
            for (uint y = 62; y <= 67; ++y) SetTileHeight(At(x, y), 5);
        }
    }
    for (uint x = 21; x < 113; ++x) Rail(At(x), Straight());
    for (uint x : {34u, 95u}) {
        for (Track track : {TRACK_UPPER, TRACK_LOWER, TRACK_LEFT, TRACK_RIGHT}) {
            const auto td = TrackToTrackdir(track);
            const auto dir = x == 34 ? Forward() : ReverseDiagDir(Forward());
            if (!((TrackdirToExitdir(td) == dir && TrackdirToExitdir(ReverseTrackdir(td)) == Branch()) ||
                  (TrackdirToExitdir(td) == Branch() && TrackdirToExitdir(ReverseTrackdir(td)) == dir))) continue;
            Rail(At(x), track);
        }
        for (uint y = 65; y < 91; ++y) Rail(At(x, y), DiagDirToDiagTrack(Branch()));
        Depot(At(x, 91), ReverseDiagDir(Branch()));
    }

    Depot(At(20), Forward());
    Depot(At(113), ReverseDiagDir(Forward()));
    std::vector<std::pair<uint, uint>> rails{{46, 46 + length}};
    if (mode == "chain") rails.emplace_back(72, 78);
    for (auto [a, b] : rails) {
        for (uint x = a; x <= b; ++x) DemoRequire(CmdRemoveSingleRail(EXEC, At(x), Straight()), "remove surface rail");
        DemoRequire(CmdBuildBridge(EXEC, At(b), At(a), TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None), "build bridge");
        spans.push_back({At(a), At(b)});
        fprintf(stderr, "BRIDGE axis=%s first=%u last=%u height=%u\n", rotated ? "y" : "x", a, b, GetBridgeHeight(At(a)));
        for (uint x : {a - 1, b + 1}) {
            Signal(At(x), Straight(), SignalOnTrack(Straight()), true);
            Check(HasPbsSignalOnTrackdir(At(x), DiagDirToDiagTrackdir(Forward())) &&
                HasPbsSignalOnTrackdir(At(x), DiagDirToDiagTrackdir(ReverseDiagDir(Forward()))), "two PBS faces on approach");
        }
    }

    for (uint x : {27u, 106u}) Signal(At(x), Straight(),
        SignalAlongTrackdir(DiagDirToDiagTrackdir(x == 27 ? Forward() : ReverseDiagDir(Forward()))));
    if (mode == "chain") {
        for (uint x = 83; x <= 89; ++x) DemoRequire(CmdRemoveSingleRail(EXEC, At(x), Straight()), "clear tunnel alignment");
        UpdateSignalsInBuffer();
        DemoRequire(CmdBuildTunnel(EXEC, At(83), TransportType::Rail, RAILTYPE_RAIL), "build connecting tunnel");
        Check(GetOtherTunnelBridgeEnd(At(83)) == At(89), "native tunnel endpoints");
        for (uint x = 45; x <= 64; ++x) Rail(At(x, 68), Straight());
        for (uint y = 59; y <= 66; ++y) Rail(At(50, y), DiagDirToDiagTrack(Branch()));
        Depot(At(50, 58), Branch());
        Depot(At(50, 67), ReverseDiagDir(Branch()));
        auto bought = CmdBuildVehicle(EXEC, At(50, 58), EngineID{14}, false, INVALID_CARGO, ClientID::Invalid);
        DemoRequire(bought, "buy ground-level crossing train");
        lower_train = bought.GetResultDataWithType().GetOrDefault<VehicleID>(VehicleID::Invalid());
        Order order;
        order.MakeGoToDepot(GetDepotDestinationIndex(At(50, 67)), {}, ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS, ODATFB_HALT);
        DemoRequire(CmdInsertOrder(EXEC, InsertOrderCmdData(lower_train, VehicleOrderID{0}, order)), "ground-level crossing order");
    }
    for (uint i = 0; i < 6; ++i) Buy(i);

    const auto &span = spans.front();
    Check(!IsTunnelBridgeWithSignalSimulation(span.first) && !IsTunnelBridgeWithSignalSimulation(span.last), "unsignalled bridge");
    Check(span.Empty() && !HasAcrossBridgeReservation(span.first) && !HasAcrossBridgeReservation(span.last), "initial bridge empty");
    Save("idle");
    if (!audit_suffix) {
        for (TileIndex ramp : {span.first, span.last}) {
            Check(TryReserveRailTrack(ramp, Straight()), "inject lone PBS bit");
            Check(span.Empty() && GetTrainForReservation(ramp, Straight()) == nullptr && !TryReserveRailTrack(ramp, Straight()), "lone bit has no owner and blocks native reservation");
            Save(ramp == span.first ? "orphan-first" : "orphan-last");
            UnreserveRailTrack(ramp, Straight());
        }
    }
    if (mode == "alternating") {
        Dispatch(rotated ? 1 : 0);
    } else if (mode == "batch") {
        for (uint i : {0u, 2u, 4u}) Dispatch(i);
    } else {
        for (uint i = 0; i < trains.size(); ++i) Dispatch(i);
        Save("network-start");
    }
}

static bool Occupies(const Train *train, const Span &span)
{
    for (auto *part = train->First(); part != nullptr; part = part->Next()) {
        if (part->track == TRACK_BIT_WORMHOLE && (part->tile == span.first || part->tile == span.last)) return true;
    }
    return false;
}

static std::vector<std::tuple<TileIndex, Track, const Train *>> SurfaceReservations()
{
    std::vector<std::tuple<TileIndex, Track, const Train *>> result;
    for (uint x = 21; x < 113; ++x) {
        const auto tile = At(x);
        if (!IsPlainRailTile(tile)) continue;
        for (Track track : SetTrackBitIterator(GetReservedTrackbits(tile))) {
            result.emplace_back(tile, track, GetTrainForReservation(tile, track));
        }
    }
    return result;
}

/* Observe stable simulation states. A missing owner must persist across
 * several samples before treating it as a disconnected reservation. */
static bool AuditSuffix(uint tick, bool finished)
{
    static std::map<std::pair<TileIndex, Track>, uint> unattributed;
    if (tick % 8 != 0 && !finished) return true;
    const auto reservations = SurfaceReservations();
    auto previous = std::move(unattributed);
    unattributed.clear();
    for (const auto &[tile, track, train] : reservations) {
        if (train != nullptr) continue;
        const auto key = std::pair{tile, track};
        const uint count = previous.contains(key) ? previous.at(key) + 1 : 1;
        if (count >= 5 || finished) {
            fprintf(stderr, "ORPHAN tick=%u tile=%u,%u track=%u reserved=%u finished=%u\n",
                tick, TileX(tile), TileY(tile), uint(track), uint(GetReservedTrackbits(tile)), finished);
            return false;
        }
        unattributed.emplace(key, count);
    }
    return !finished || reservations.empty();
}

static void AuditWithdrawal(Train *owner, const Span &span, bool forward, uint stage, uint tick)
{
    const auto before = SurfaceReservations();
    const auto exit = forward ? span.last : span.first;
    const auto direction = forward ? Forward() : ReverseDiagDir(Forward());
    const auto delta = TileOffsByDiagDir(direction);
    const auto inspect = (stage == 2 ? owner->GetMovingFront()->tile : exit) + delta;
    uint ahead = 0, foreign = 0;
    const auto beyond = [&](TileIndex tile) { return forward ? Along(tile) >= Along(inspect) : Along(tile) <= Along(inspect); };
    for (const auto &[tile, track, train] : before) {
        if (train == owner && beyond(tile)) ++ahead;
        if (train != nullptr && train != owner) ++foreign;
    }
    Check(ahead != 0, "withdrawing train has an actual reservation on the far side");
    Save(stage == 0 ? "audit-approach" : stage == 1 ? "audit-live" : "audit-tail");
    FreeTrainTrackReservation(owner);
    for (const auto &[tile, track, train] : before) {
        if (train == owner && beyond(tile)) {
            Check(!HasReservedTracks(tile, TrackToTrackBits(track)), "withdrawal left a future ordinary exit track reserved");
        } else if (train != nullptr && train != owner) {
            Check(HasReservedTracks(tile, TrackToTrackBits(track)) &&
                GetTrainForReservation(tile, track) == train, "foreign reservation changed on withdrawal");
        }
    }
    Check(!HasReservedTracks(inspect, TrackToTrackBits(Straight())), "withdrawal left a future ordinary exit track reserved");
    if (stage != 0) Check(span.Booked(), "withdrawal lost the occupied bridge");
    const bool retried = TryPathReserve(owner, true);
    fprintf(stderr, "AUDIT WITHDRAW tick=%u stage=%u owner=%u exit=%u,%u released_tracks=%u foreign_tracks=%u retry=%u\n",
        tick, stage, owner->index.base(), TileX(exit), TileY(exit), ahead, foreign, retried);
}

static void Observe()
{
    static uint tick = 0;
    static uint next = 1;
    static std::vector<std::array<bool, 6>> traversed(spans.size());
    static std::array<bool, 2> attached{};
    static bool held_while_tail = false, saved = false, contested = false;
    static bool lower_started = false, lower_crossed = false;
    static bool reverse_batch_started = false;
    static bool waited_for_occupied_exit = false;
    static std::vector<bool> first_span_directions;
    static std::array<bool, 6> crossed_tunnel{};
    static uint audit_stage = 0;
    const uint audit_train = rotated ? 1 : 0;
    ++tick;
    uint finished = 0;
    for (size_t i = 0; i < trains.size(); ++i) {
        const auto *train = Train::Get(trains[i]);
        Check(!train->vehstatus.Test(VehState::Crashed), "train collision");
        if (train->IsStoppedInDepot() && train->tile != At(20) && train->tile != At(113)) ++finished;
        if (mode == "chain") crossed_tunnel[i] |= Occupies(train, {At(83), At(89)});
    }
    if (mode == "alternating" && finished == next && next < trains.size()) Dispatch(next++ ^ uint(rotated));
    if (mode == "batch" && finished == 3 && !reverse_batch_started) {
        for (uint i : {1u, 3u, 5u}) Dispatch(i);
        reverse_batch_started = true;
    }
    if ((mode == "contended" || mode == "chain") && !contested) {
        const auto *east = Train::Get(trains[0]);
        const auto *west = Train::Get(trains[1]);
        contested = (east->flags.Test(VehicleRailFlag::Stuck) || west->flags.Test(VehicleRailFlag::Stuck)) &&
            !east->IsInDepot() && !west->IsInDepot();
        if (contested) fprintf(stderr, "CONTENTION tick=%u\n", tick);
    }
    for (size_t b = 0; b < spans.size(); ++b) {
        const auto &span = spans[b];
        uint on_bridge = 0;
        for (size_t i = 0; i < trains.size(); ++i) {
            const auto *train = Train::Get(trains[i]);
            if (!Occupies(train, span)) continue;
            ++on_bridge;
            Check(span.Booked(), "occupied bridge must have both ends reserved");
            const auto *opposing = Train::Get(trains[(i % 2) ^ 1]);
            const auto far_ramp = i % 2 == 0 ? span.last : span.first;
            const auto *front = train->GetMovingFront();
            const uint x = Along(TileVirtXY(front->x_pos, front->y_pos));
            const bool front_clear = x > Along(span.last) || x < Along(span.first);
            if (b == 0 && front_clear && !opposing->IsInDepot() && opposing->flags.Test(VehicleRailFlag::Stuck)) {
                for (const auto *part = train->First(); part != nullptr; part = part->Next()) {
                    if (TileVirtXY(part->x_pos, part->y_pos) != far_ramp) continue;
                    waited_for_occupied_exit = true;
                    break;
                }
            }
            if (!traversed[b][i]) {
                Check(front->GetMovingDirection() == DiagDirToDir(i % 2 == 0 ? Forward() : ReverseDiagDir(Forward())), "correct travel direction");
                traversed[b][i] = true;
                if (b == 0) first_span_directions.push_back(i % 2 == 0);
                fprintf(stderr, "ENTER tick=%u span=%zu train=%zu direction=%s\n", tick, b, i, i % 2 == 0 ? "forward" : "reverse");
            }
            held_while_tail |= front_clear;
            if (audit_suffix && b == 0 && i == audit_train && audit_stage != 0 && audit_stage < 3) {
                if ((audit_stage == 1 && (front->track & TRACK_BIT_WORMHOLE)) ||
                        (audit_stage == 2 && front_clear && IsPlainRailTile(front->tile))) {
                    AuditWithdrawal(Train::Get(trains[i]), span, i == 0, audit_stage++, tick);
                }
            }
            if (!audit_suffix && !saved && b == 0) {
                Save("live");
                const auto removed = i % 2 == 0 ? span.last : span.first;
                UnreserveRailTrack(removed, Straight());
                Save("live-one-end");
                Check(TryReserveRailTrack(removed, Straight()), "restore injected test bit");
                saved = true;
            }
        }
        Check(on_bridge <= 1, "opposing trains shared a span");
        Check(HasAcrossBridgeReservation(span.first) == HasAcrossBridgeReservation(span.last), "unexpected half reservation");
        if (b == 0 && on_bridge != 0 && lower_train != VehicleID::Invalid() && !lower_started) {
            DemoRequire(CmdStartStopVehicle(EXEC, lower_train, true), "start ground-level crossing");
            lower_started = true;
        }
    }
    if (lower_train != VehicleID::Invalid()) {
        const auto *lower = Train::Get(lower_train);
        Check(!lower->vehstatus.Test(VehState::Crashed), "train below the bridge collided");
        lower_crossed |= lower->tile == At(50, 64);
    }
    if (audit_suffix && audit_stage == 0) {
        const auto &span = spans.front();
        auto *owner = Train::Get(trains[audit_train]);
        if (span.Booked() && span.Empty() && !owner->IsInDepot() &&
                GetTrainForReservation(rotated ? span.last : span.first, Straight()) == owner) {
            AuditWithdrawal(owner, span, !rotated, audit_stage++, tick);
        }
    }
    if (!audit_suffix && (!attached[0] || !attached[1])) {
        const auto &span = spans.front();
        for (uint i : {0u, 1u}) {
            if (attached[i]) continue;
            const auto *train = Train::Get(trains[i]);
            const auto ramp = i == 0 ? span.first : span.last;
            const auto front = train->GetMovingFront()->tile;
            if (!span.Booked() || !span.Empty() || GetTrainForReservation(ramp, Straight()) != train ||
                front == At(20) || front == At(113)) continue;
            Save(i == 0 ? "approach-first" : "approach-last");
            if (mode == "alternating") {
                auto *owner = Train::Get(trains[i]);
                FreeTrainTrackReservation(owner);
                Check(!HasAcrossBridgeReservation(span.first) && !HasAcrossBridgeReservation(span.last),
                    "alternate withdrawal cleared both ends");
                Check(TryPathReserve(owner, true) && span.Booked(), "alternate retry reserved both ends");
                fprintf(stderr, "RETRY alternating tick=%u direction=%s\n", tick, i == 0 ? "forward" : "reverse");
            }
            attached[i] = true;
            break;
        }
    }
    if (audit_suffix) Check(AuditSuffix(tick, finished == trains.size()), "unattributed ordinary track reservation");
    if (finished == trains.size()) {
        for (size_t b = 0; b < spans.size(); ++b) {
            Check(std::ranges::all_of(traversed[b], [](bool crossed) { return crossed; }), "all trains crossed in their original direction");
            Check(spans[b].Empty() && !spans[b].Booked(), "clean and clear bridge after all tails");
        }
        Check(held_while_tail && (audit_suffix ? audit_stage == 3 : (saved && attached[0] && attached[1])), "all protection and withdrawal stages observed");
        if (mode == "contended" || mode == "chain") {
            Check(contested && waited_for_occupied_exit, "opposing request waited for the occupied ramp and tail");
        }
        if (mode == "alternating") {
            const bool forward_first = !rotated;
            Check(first_span_directions == std::vector<bool>{forward_first, !forward_first, forward_first, !forward_first, forward_first, !forward_first}, "directions alternated");
        }
        if (mode == "batch") {
            Check(first_span_directions == std::vector<bool>{true, true, true, false, false, false}, "three successive passages in each direction");
        }
        if (mode == "chain") Check(std::ranges::all_of(crossed_tunnel, [](bool crossed) { return crossed; }), "all trains passed the connecting tunnel");
        if (lower_train != VehicleID::Invalid()) Check(lower_crossed && Train::Get(lower_train)->IsStoppedInDepot(), "ground-level train crossed independently");
        fprintf(stderr, "PASS traffic ticks=%u trains=%zu spans=%zu tail=protected contenders=%u occupied_exit_wait=%u\n",
            tick, trains.size(), spans.size(), contested, waited_for_occupied_exit);
        _exit_game = true;
    }
    Check(tick < 23000, "traffic timed out");
}

static bool Reload(std::string_view state)
{
    const Span span{At(46), At(46 + length)};
    const bool first = HasAcrossBridgeReservation(span.first), last = HasAcrossBridgeReservation(span.last);
    fprintf(stderr, "RELOAD %.*s first=%u last=%u occupied=%u\n", int(state.size()), state.data(), first, last, !span.Empty());
    if (state == "idle" || state.starts_with("orphan")) Check(!first && !last && span.Empty(), "empty unrelated bridge bits cleaned");
    if (state.starts_with("orphan")) {
        const auto depot = At(state == "orphan-first" ? 20 : 113);
        for (const auto *train : Train::IterateFrontOnly()) {
            if (train->tile != depot) continue;
            retry_train = train->index;
            break;
        }
        Check(retry_train != VehicleID::Invalid(), "stationary train for restored path");
        DemoRequire(CmdStartStopVehicle(EXEC, retry_train, true), "dispatch after orphan was removed");
        _pause_mode = {};
        return false;
    }
    if (state == "live") Check(first && last && !span.Empty(), "complete live crossing retained");
    if (state == "live-one-end") Check(first != last && !span.Empty(), "occupied crossing retained despite missing opposite bit");
    if (state.starts_with("approach")) {
        const bool from_first = state == "approach-first";
        const auto ramp = from_first ? span.first : span.last;
        const auto other = from_first ? span.last : span.first;
        const auto direction = from_first ? Forward() : ReverseDiagDir(Forward());
        auto *owner = GetTrainForReservation(ramp, Straight());
        Check(first && last && span.Empty() && owner != nullptr, "complete approach available");
        /* Isolate the one-end case from a separate fault, disconnected
         * reservations on the far side of a deliberately split route. */
        FreeTrainTrackReservation(Train::Get(owner->index), other, DiagDirToDiagTrackdir(direction));
        UnreserveRailTrack(other, Straight());
        Save(from_first ? "attached-first" : "attached-last");
    }
    if (state.starts_with("attached")) {
        const auto from_first = state == "attached-first";
        const auto ramp = from_first ? span.first : span.last;
        Check(span.Empty() && first == from_first && last != from_first, "connected approach retained");
        auto *owner = GetTrainForReservation(ramp, Straight());
        Check(owner != nullptr, "restored approach owner");
        const VehicleID id = owner->index;
        FreeTrainTrackReservation(Train::Get(id));
        Check(!HasAcrossBridgeReservation(span.first) && !HasAcrossBridgeReservation(span.last), "withdrawal cleared detached bit");
        const bool requested = TryPathReserve(Train::Get(id), true);
        fprintf(stderr, "RETRY direction=%s owner=%u immediate=%u both=%u\n", from_first ? "forward" : "reverse", id.base(), requested, span.Booked());
        retry_train = id;
        _pause_mode = {};
        return false;
    }
    fprintf(stderr, "PASS reload\n");
    return true;
}

static bool WatchRetry()
{
    static uint tick = 0;
    static bool crossed = false;
    const Span span{At(46), At(46 + length)};
    const auto *train = Train::Get(retry_train);
    Check(!train->vehstatus.Test(VehState::Crashed), "retrying train collided");
    if (Occupies(train, span)) {
        Check(span.Booked(), "retrying train occupied bridge without both ends");
        crossed = true;
    }
    /* The next train can acquire both ends in the same tick that the old
     * path is released. Wait for the rest of the traffic to clear too. */
    bool all_stopped = true;
    for (const auto *other : Train::IterateFrontOnly()) all_stopped &= other->IsStoppedInDepot();
    if (crossed && all_stopped) {
        Check(span.Empty() && !HasAcrossBridgeReservation(span.first) && !HasAcrossBridgeReservation(span.last), "retry released both ends");
        fprintf(stderr, "PASS reload and completed a native crossing ticks=%u\n", tick);
        return true;
    }
    if (++tick % 1000 == 0) {
        const auto end = FollowTrainReservation(train, nullptr, FollowTrainReservationFlag::OkayUnused);
        fprintf(stderr, "RETRY tick=%u front=%u,%u end=%u,%u stuck=%u bits=%u,%u\n", tick,
            TileX(train->tile), TileY(train->tile), TileX(end.tile), TileY(end.tile),
            train->flags.Test(VehicleRailFlag::Stuck), HasAcrossBridgeReservation(span.first), HasAcrossBridgeReservation(span.last));
    }
    Check(tick < 23000, "reloaded traffic did not finish");
    return false;
}

static bool WatchNaturalReload(std::string_view state)
{
    static uint tick = 0;
    const Span span{At(46), At(46 + length)};
    if (tick == 0) {
        Check(span.Booked(), "normal reload recovered the complete bridge reservation");
        Check(span.Empty() == (state == "audit-approach"), "normal reload recovered actual vehicle occupancy");
        fprintf(stderr, "AUDIT RELOAD %.*s occupied=%u\n", int(state.size()), state.data(), !span.Empty());
        _pause_mode = {};
    }
    bool stopped = true;
    for (const auto *train : Train::IterateFrontOnly()) {
        Check(!train->vehstatus.Test(VehState::Crashed), "reloaded train collided");
        stopped &= train->IsStoppedInDepot();
    }
    Check(AuditSuffix(tick++, stopped), "reloaded ordinary track reservation retained without an owner");
    if (stopped) {
        Check(span.Empty() && !HasAcrossBridgeReservation(span.first) && !HasAcrossBridgeReservation(span.last), "reloaded trains released both ends");
        fprintf(stderr, "PASS reload and released ordinary exit tracks ticks=%u\n", tick);
    }
    Check(tick < 23000, "natural reload did not finish");
    return stopped;
}

} // namespace bridge_pbs_test

void BridgePBSTestTick()
{
    using namespace bridge_pbs_test;
    if (std::getenv("PXP_YIELD_RAIL_BRIDGE") != nullptr) {
        AutoYieldDemoTick();
        return;
    }
    const char *test = std::getenv("PXP_BRIDGE_PBS");
    if (test == nullptr || HasModalProgress() || _generating_world) return;
    static const bool initialized = [&] {
        rotated = std::string_view(std::getenv("PXP_BRIDGE_AXIS")) == "y";
        length = ParseInteger<uint>(std::getenv("PXP_BRIDGE_LENGTH")).value();
        mode = test;
        audit_suffix = std::getenv("PXP_BRIDGE_AUDIT") != nullptr;
        return true;
    }();
    if (!initialized) return;
    if (_game_mode == GameMode::Editor && trains.empty()) Build();
    if (_game_mode != GameMode::Normal) return;
    if (retry_train != VehicleID::Invalid()) {
        _exit_game = WatchRetry();
    } else if (const char *state = std::getenv("PXP_BRIDGE_RELOAD")) {
        _exit_game = audit_suffix ? WatchNaturalReload(state) : Reload(state);
    } else if (!trains.empty()) {
        Observe();
    }
}
