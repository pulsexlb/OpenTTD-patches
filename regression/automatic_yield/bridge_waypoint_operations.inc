/* Deck waypoint operations exercised through the normal construction commands. */
#include "waypoint_cmd.h"
#include "waypoint_base.h"
#include "waypoint_func.h"

namespace bridge_waypoint_operations {

static constexpr uint Y = bridge_layers::CROSS_Y;
static TileIndex Deck(uint x) { return TileXY(x, Y); }
static constexpr DoCommandFlag EXEC = DoCommandFlag::Execute;

static CommandCost Change(TileIndex tile, uint8_t length, bool remove = false,
		StationID join = StationID::Invalid(), bool adjacent = false, uint16_t style = 0)
{
	return CmdBridgePlatform(EXEC, tile, length, remove, join, adjacent, STAT_CLASS_WAYP, style, 1);
}

static void CheckReload(bool legacy)
{
	const auto *wp = GetBridgeWaypoint(Deck(44));
	assert(wp != nullptr && wp->bridge_ramp == Deck(bridge_layers::ENTRANCE_X));
	if (legacy) {
		assert(wp->bridge_waypoint_tiles.size() == 1 && wp->GetBridgeWaypointStyle(Deck(44)) == 0);
		return;
	}
	assert(wp->name == "Bridge operations");
	assert(wp->xy == Deck(47) && HasBit(wp->waypoint_flags, WPF_HIDE_LABEL) == false);
	assert(GetBridgeWaypoint(Deck(43)) == wp && GetBridgeWaypoint(Deck(46)) == wp);
	assert(GetBridgeWaypoint(Deck(47)) == nullptr);
	assert(GetBridgeWaypoint(Deck(48)) == wp && GetBridgeWaypoint(Deck(49)) == wp);
	assert(GetBridgeWaypointArea(Deck(43), wp).w == 4 && GetBridgeWaypointArea(Deck(48), wp).w == 2);
	assert(GetBridgeWaypointByRamp(Deck(bridge_layers::EXIT_X)) == GetBridgeWaypoint(Deck(65)));
	const auto *ground = Waypoint::GetByTile(TileXY(45, Y - 3));
	assert(ground != wp && ground->name == "Ground operations");
	if (std::getenv("PXP_BRIDGE_GRF") != nullptr) {
		const auto custom = TileXY(44, Y - 1);
		assert(GetBridgeWaypoint(custom)->GetBridgeWaypointStyle(custom) >> 8);
	}
	const auto *upper = GetBridgeWaypoint(TileXY(45, Y + 5));
	assert(upper != nullptr && upper != wp && Waypoint::GetByTile(TileXY(45, Y + 5)) != upper);
}

static void CheckConstruction(const Waypoint *wp)
{
	_settings_game.station.distant_join_stations = true;
	const auto id = wp->index;
	auto *company = Company::Get(_current_company);
	const auto base = company->infrastructure.station;

	DemoRequire(CmdRenameWaypoint(EXEC, id, "Bridge operations"), "rename bridge waypoint");
	DemoRequire(Change(Deck(43), 1), "automatically join deck waypoint");
	DemoRequire(Change(Deck(45), 2), "extend deck waypoint");
	assert(GetBridgeWaypoint(Deck(43)) == wp && GetBridgeWaypoint(Deck(46)) == wp);
	assert(company->infrastructure.station == base + 3);
	DemoRequire(Change(Deck(48), 2, false, id, true), "explicitly join after a gap");
	assert(GetBridgeWaypoint(Deck(47)) == nullptr && GetBridgeWaypoint(Deck(48)) == wp);
	assert(Change(Deck(44), 1, false, StationID::Invalid(), true).Failed());
	DemoRequire(Change(Deck(44), 1), "replace selected deck tile");
	DemoRequire(Change(Deck(44), 1, false, id, true), "replace with same explicit target");
	assert(wp->name == "Bridge operations" && wp->index == id);
	assert(company->infrastructure.station == base + 5);
	assert(Change(Deck(44), 1, false, id, true, UINT16_MAX).Failed());
	assert(GetBridgeWaypoint(Deck(44)) == wp && wp->bridge_waypoint_tiles.size() == 6);

	DemoRequire(Change(Deck(45), 1, true), "remove middle deck waypoint tile");
	assert(GetBridgeWaypoint(Deck(45)) == nullptr && GetBridgeWaypointArea(Deck(44), wp).w == 2);
	assert(GetBridgeWaypointArea(Deck(46), wp).w == 1);
	assert(company->infrastructure.station == base + 4);
	DemoRequire(Change(Deck(45), 1), "restore middle without changing identity");
	DemoRequire(Change(Deck(50), 1, false, NEW_STATION, true), "separate adjacent waypoint");
	const auto separate = GetBridgeWaypoint(Deck(50))->index;
	assert(separate != id);
	assert(Change(Deck(49), 2).Failed());
	assert(GetBridgeWaypoint(Deck(49)) == wp && GetBridgeWaypoint(Deck(50))->index == separate);
	DemoRequire(Change(Deck(50), 1, true), "remove complete independent waypoint");
	assert(GetBridgeWaypoint(Deck(50)) == nullptr && !Waypoint::Get(separate)->IsInUse());
	DemoRequire(Change(Deck(51), 1), "rebuild recently removed waypoint");
	assert(GetBridgeWaypoint(Deck(51))->index == separate);
	DemoRequire(Change(Deck(51), 1, true), "remove rebuilt waypoint");
	assert(company->infrastructure.station == base + 5);

	const auto land = TileXY(45, Y - 3), land_next = TileXY(45, Y - 2);
	auto ground = [&](TileIndex tile, StationID join, bool ctrl) {
		return CmdBuildRailWaypoint(EXEC, tile, Axis::Y, 1, 1, STAT_CLASS_WAYP, 0, join, ctrl);
	};
	DemoRequire(ground(land, StationID::Invalid(), false), "build ground waypoint");
	const auto ground_id = GetStationIndex(land);
	DemoRequire(CmdRenameWaypoint(EXEC, ground_id, "Ground operations"), "rename ground waypoint");
	DemoRequire(ground(land_next, StationID::Invalid(), false), "auto join ground waypoint");
	assert(GetStationIndex(land_next) == ground_id);
	DemoRequire(ground(TileXY(45, Y - 5), ground_id, true), "explicit join ground waypoint");
	DemoRequire(ground(land, StationID::Invalid(), false), "replace ground waypoint");
	DemoRequire(CmdRemoveFromRailWaypoint(EXEC, land_next, land_next, true), "remove ground waypoint tile");
	assert(!IsRailWaypointTile(land_next) && GetStationIndex(land) == ground_id);
	assert(Change(Deck(47), 1, false, ground_id, true).Failed());
	assert(ground(land_next, id, true).Failed());

	auto parallel = [](uint y) {
		DemoRequire(CmdBuildBridge(EXEC, TileXY(bridge_layers::EXIT_X, y), TileXY(bridge_layers::ENTRANCE_X, y),
				TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None), "parallel bridge");
	};
	parallel(Y - 1);
	const auto neighbour = TileXY(44, Y - 1);
	DemoRequire(Change(neighbour, 1), "independent adjacent deck");
	assert(GetBridgeWaypoint(neighbour)->index != id);
	assert(Change(TileXY(43, Y - 1), 1, false, id, true).Failed());

	for (uint x : {bridge_layers::ENTRANCE_X, bridge_layers::EXIT_X}) {
		for (uint dx = 0; dx < 2; ++dx) {
			for (uint dy = 0; dy < 2; ++dy) SetTileHeight(TileXY(x + dx, Y + 5 + dy), 4);
		}
	}
	const auto under = TileXY(45, Y + 5);
	DemoRequire(ground(under, NEW_STATION, true), "build ground waypoint below the high bridge");
	parallel(Y + 5);
	const auto upper_ramp = TileXY(bridge_layers::ENTRANCE_X, Y + 5);
	assert(GetBridgeHeight(upper_ramp) != GetBridgeHeight(wp->bridge_ramp));
	DemoRequire(Change(under, 1), "build deck waypoint over a ground waypoint");
	assert(GetBridgeWaypoint(under)->index != GetStationIndex(under));
	assert(Change(TileXY(44, Y + 5), 1, false, id, true).Failed());

	assert(Change(Deck(65), 2).Failed());
	DemoRequire(Change(Deck(66), 1, false, NEW_STATION, true), "build from bridge ramp");
	assert(GetBridgeWaypoint(Deck(65)) != nullptr && GetBridgeWaypoint(Deck(66)) == nullptr);
	DemoRequire(CmdMoveWaypointName(EXEC, id, Deck(47)), "move deck sign into its bounding rectangle");
	DemoRequire(CmdSetWaypointLabelHidden(EXEC, id, true), "hide deck sign");
	assert(HasBit(wp->waypoint_flags, WPF_HIDE_LABEL));
	DemoRequire(CmdSetWaypointLabelHidden(EXEC, id, false), "show deck sign");
	DemoRequire(Change(Deck(44), 1), "retain moved sign on replacement");

	if (std::getenv("PXP_BRIDGE_GRF") != nullptr) {
		const auto neighbour_id = GetBridgeWaypoint(neighbour)->index;
		bool replaced = false;
		for (uint n = 0; n < StationClass::GetClassCount() && !replaced; ++n) {
			const StationClassID cls{static_cast<uint16_t>(n)};
			const auto *collection = StationClass::Get(cls);
			if (!IsWaypointClass(*collection)) continue;
			for (uint16_t i = 0; i < collection->GetSpecCount(); ++i) {
				if (collection->GetSpec(i) == nullptr ||
						CmdBridgePlatform({}, neighbour, 1, false, StationID::Invalid(), false, cls, i, 1).Failed()) continue;
				DemoRequire(CmdBridgePlatform(EXEC, neighbour, 1, false, StationID::Invalid(), false, cls, i, 1), "replace deck with a NewGRF waypoint");
				replaced = true;
				break;
			}
		}
		assert(replaced && GetBridgeWaypoint(neighbour)->index == neighbour_id && GetBridgeWaypoint(neighbour)->GetBridgeWaypointStyle(neighbour) >> 8);
		puts("PASS NewGRF waypoint replaced the same deck tile");
	}

	assert(CmdBuildBridge({}, TileXY(54, Y + 1), TileXY(54, Y - 2),
			TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None).Failed());
	CheckReload(false);
	puts("PASS operations: same-deck adjacency, Ctrl command, replacement, gaps, resize, ID reuse, name, ground/parallel/high deck isolation");
}

static bool RunGroundComparison()
{
	const char *action = std::getenv("PXP_GROUND_WAYPOINT");
	if (action == nullptr) return false;
	const bool reverse = std::string_view(action) == "reverse";
	static Train *train = nullptr;
	static StationID waypoint, goal;
	static Direction starting_direction;
	static bool arrived = false, stopped = false, reversed = false;
	static unsigned ticks = 0;
	const auto target = TileXY(45, 82);

	if (train == nullptr) {
		if (_game_mode != GameMode::Editor) return true;
		Train *lead, *following;
		bridge_layers::Build(lead, following, train);
		bridge_layers::Toggle(lead);
		DemoRequire(CmdBuildRailWaypoint(EXEC, target, Axis::Y, 1, 1, STAT_CLASS_WAYP, 0, NEW_STATION, true), "ground comparison waypoint");
		waypoint = GetStationIndex(target);
		goal = GetStationIndex(TileXY(45, 105));
		_settings_game.pf.reserve_paths = true;
		if (reverse) {
			const auto terminal = TileXY(45, 60);
			DemoRequire(CmdBuildRailStation(EXEC, terminal, RAILTYPE_RAIL, Axis::Y, 1, 4, STAT_CLASS_DFLT, 0, NEW_STATION, true),
					"ground reverse destination");
			goal = GetStationIndex(terminal);
		}
		Order point;
		point.MakeGoToWaypoint(waypoint);
		point.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
		point.SetWaypointFlags(reverse ? OrderWaypointFlag::Reverse : OrderWaypointFlag::Stop);
		DemoRequire(CmdInsertOrder(EXEC, InsertOrderCmdData(train->index, VehicleOrderID{0}, point)), "ground waypoint order");
		DemoRequire(CmdDeleteOrder(EXEC, OrderTargetType::Vehicle, train->index.base(), VehicleOrderID{1}), "remove previous ground destination");
		Order departure;
		departure.MakeGoToStation(goal);
		DemoRequire(CmdInsertOrder(EXEC, InsertOrderCmdData(train->index, VehicleOrderID{1}, departure)), "ground departure order");
		if (!reverse) DemoRequire(CmdChangeTimetable(EXEC, OrderTargetType::Vehicle, train->index.base(), VehicleOrderID{0}, MTF_WAIT_TIME, 120, {}), "ground dwell");
		if (train->cur_implicit_order_index != 0) DemoRequire(CmdSkipToOrder(EXEC, train->index, VehicleOrderID{0}), "select ground waypoint");
		starting_direction = train->GetMovingFront()->GetMovingDirection();
		bridge_layers::Toggle(train);
		return true;
	}

	arrived |= train->last_station_visited == waypoint;
	stopped |= arrived && train->cur_speed == 0 && train->last_station_visited == waypoint;
	reversed |= arrived && train->GetMovingFront()->GetMovingDirection() != starting_direction;
	if (train->last_station_visited == goal && train->current_order.IsAnyLoadingType()) {
		assert(arrived && (reverse ? reversed : stopped) && !train->vehstatus.Test(VehState::Crashed));
		printf("PASS bridge comparison ground %s ticks=%u stopped=%d reversed=%d\n", action, ticks, stopped, reversed);
		_exit_game = true;
	}
	if (++ticks > 16000) std::exit(2);
	return true;
}

} // namespace bridge_waypoint_operations
