#include "newgrf_station.h"
#include "terraform_cmd.h"
/* Three player-operated trains on two levels at the same map coordinate. */
#include "tunnelbridge_cmd.h"
#include "underground_rail.h"
#include "underground_reservation.h"
#include "tunnelbridge.h"
#include "bridge_map.h"
#include "bridge_signal_map.h"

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

static Train *Buy(TileIndex depot, StationID station, const char *name, EngineID engine = EngineID{11})
{
	const auto result = CmdBuildVehicle(DoCommandFlag::Execute, depot, engine, false, INVALID_CARGO, ClientID::Invalid);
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

static void Build(Train *&lead, Train *&following, Train *&ground, bool platform = false, bool stacked = false, bool subway = false, bool joined = false, bool laid = false)
{
	_current_company = OWNER_DEITY;
	DemoRequire(CmdFoundTown(DoCommandFlag::Execute, (platform ? TileXY(51, 83) : TileXY(100, 15)), TownSize::Small, false, TownLayout::Original, false, 0, "Bridge test"), "found town");
	_game_mode = GameMode::Normal;
	Company *company = DoStartupNewCompany(DSNC_NONE);
	_current_company = _local_company;
	SetLocalCompany(company->index);
	_current_company = company->index;
	company->money = 10000000;
	_pause_mode = {};
	if (subway) {
		const TileIndex entrance = TileXY(ENTRANCE_X, CROSS_Y), exit = TileXY(EXIT_X, CROSS_Y + 8);
		assert(CmdUndergroundRail({}, entrance, exit, RAILTYPE_RAIL).Failed());
		/* Raise the hill before placing the surface railway across it. */
		for (uint x = ENTRANCE_X + 1; x <= EXIT_X; ++x) {
			for (uint y = CROSS_Y - (std::getenv("PXP_DEPOT_TEST") ? 6 : 3); y <= CROSS_Y + 11; ++y) SetTileHeight(TileXY(x, y), GetTileZ(entrance) + 1);
		}
		const TileIndex low = TileXY(ENTRANCE_X + 6, CROSS_Y);
		SetTileHeight(low, GetTileZ(entrance));
		assert(CmdUndergroundRail({}, entrance, exit, RAILTYPE_RAIL).Failed());
		SetTileHeight(low, GetTileZ(entrance) + 1);
	}
	for (uint x = 11; x < ENTRANCE_X; ++x) DemoRail(x, CROSS_Y, TRACK_X);
	const uint end_y = subway ? CROSS_Y + 8 : CROSS_Y;
	for (uint x = EXIT_X + 1; x <= 100; ++x) DemoRail(x, end_y, TRACK_X);
	for (uint y = 51; y <= 111; ++y) DemoRail(CROSS_X, y, TRACK_Y);
	if (subway) {
		const TileIndex a = TileXY(ENTRANCE_X, CROSS_Y), b = TileXY(EXIT_X, end_y);
		if (laid) {
			DemoRequire(CmdLevelUnderground(DoCommandFlag::Execute, TileXY(56,95), TileXY(54,93), false, LevelMode::Lower, -9), "lower nine underground corners");
			assert(GetUndergroundGround(-9, TileXY(54,93)).second == -10);
			DemoRequire(CmdUndergroundPortal(DoCommandFlag::Execute, a, RAILTYPE_RAIL, INT16_MIN), "place isolated entrance");
			assert(_unfinished_portals.contains(a) && !IsTunnelTile(a));
			DemoRequire(CmdUndergroundPortal(DoCommandFlag::Execute, b, RAILTYPE_RAIL, INT16_MIN), "place independent exit");
			assert(_unfinished_portals.contains(b) && !IsTunnelTile(a) && !IsTunnelTile(b));
			const int16_t z = GetTileZ(a);
			auto lay = [&](uint x, uint y, uint xx, uint yy, Track track) {
				DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(xx, yy), TileXY(x, y), RAILTYPE_RAIL, track, z, false), "lay track");
			};
			lay(48,86,48,86,TRACK_Y); // Occupied tile on the old automatic alignment, outside the hand-laid route.
			lay(31,80,35,80,TRACK_X);
			DemoRequire(CmdUndergroundGrade(DoCommandFlag::Execute, TileXY(36,80), TileXY(37,80), z, -1), "lower ramp");
			DemoRequire(CmdUndergroundGrade(DoCommandFlag::Execute, TileXY(42,80), TileXY(43,80), z-1, 1), "raise ramp");
			lay(36,80,36,80,TRACK_X);
			DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(42,80), TileXY(37,80), RAILTYPE_RAIL, TRACK_X, z-1, false), "lower track");
			if (std::getenv("PXP_GRADE_MOUTH")) {
				DemoRequire(CmdUndergroundPortal(DoCommandFlag::Execute, TileXY(36,80), RAILTYPE_RAIL, z-1), "place underground grade entrance");
				assert(FindBuriedTile(z-1, TileXY(36,80))->second.portal_mouth);
			}
			lay(43,80,47,80,TRACK_X);
			auto bend = [&](int x,int y,DiagDirection in,DiagDirection out) {
				for (Track tr = TRACK_BEGIN; tr < TRACK_END; ++tr) {
					Trackdir td = TrackEnterdirToTrackdir(tr,in);
					if (IsValidTrackdir(td) && TrackdirToExitdir(td)==out) { lay(x,y,x,y,tr); return; }
				}
				std::abort();
			};
			bend(48,80,DiagDirection::SW,DiagDirection::SE);
			lay(48,81,48,83,TRACK_Y);
			bend(48,84,DiagDirection::SE,DiagDirection::SW);
			lay(49,84,55,84,TRACK_X);
			bend(56,84,DiagDirection::SW,DiagDirection::SE);
			lay(56,85,56,87,TRACK_Y);
			bend(56,88,DiagDirection::SE,DiagDirection::SW);
			assert(CmdUndergroundRail({},a,b,RAILTYPE_RAIL).Failed());
			assert(_unfinished_portals.contains(a) && _unfinished_portals.contains(b));
			const std::string path = std::getenv("PXP_DEMO_OUTPUT");
			assert(SaveOrLoad(path + "/open-portals.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			const TileIndex third = TileXY(66,80);
			DemoRequire(CmdUndergroundPortal(DoCommandFlag::Execute, third, RAILTYPE_RAIL, INT16_MIN), "third independent portal");
			lay(48,80,65,80,TRACK_X);
			lay(57,88,65,88,TRACK_X);
			std::vector<UndergroundRouteStep> route_b, route_a, route_straight;
			const auto junction = FindUndergroundConnections(a, b, &route_b);
			assert(junction.has_junction && junction.exits.size() == 2);
			TileDesc description{};
			GetTileDesc(a, description);
			assert(description.str == STR_UNDERGROUND_BRANCH_EXITS);
			assert(junction.exits.at(b) == 44);
			assert(junction.exits.at(third) == 36);
			const auto straight_return = FindUndergroundConnections(third, a, &route_straight);
			const auto bent_return = FindUndergroundConnections(b, a, &route_a);
			assert(route_b.size() == 43 && route_a.size() == 43 && route_straight.size() == 35);
			for (size_t i = 0; i < route_b.size(); ++i) {
				const auto &forward = route_b[i], &back = route_a[route_a.size() - 1 - i];
				assert(forward.tile == back.tile && forward.direction == ReverseTrackdir(back.direction));
				assert(forward.entry_level == back.exit_level && forward.exit_level == back.entry_level);
			}
			assert(straight_return.has_junction && straight_return.exits.at(a) == 36);
			assert(bent_return.has_junction && bent_return.exits.at(a) == 44);
			/* The last shared resource is the turnout, in both travel directions. */
			auto clashes = [&](const auto &piece) {
				return std::ranges::any_of(route_straight, [&](const auto &opposing) { return piece.ConflictsWith(opposing); });
			};
			auto turnout = std::ranges::find(route_b, TileXY(48,80), &UndergroundRouteStep::tile);
			assert(turnout != route_b.end() && clashes(*turnout));
			assert(std::all_of(route_b.begin(), turnout, clashes));
			assert(std::none_of(turnout + 1, route_b.end(), clashes));
			auto overhead = *turnout;
			overhead.entry_level += 2;
			overhead.exit_level += 2;
			assert(!turnout->ConflictsWith(overhead));
			if (std::getenv("PXP_UNDERGROUND_ORDER_TEST") != nullptr) {
				for (uint x = 67; x <= 90; ++x) DemoRail(x, 80, TRACK_X);
				auto destination = [&](int x, int y) {
					TileIndex tile = TileXY(x, y);
					DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute, tile, RAILTYPE_RAIL, Axis::X, 1, 4,
							StationClassID{0}, 0, NEW_STATION, true), "branch destination");
					return GetStationIndex(tile);
				};
				const auto straight = destination(85,80), curved = destination(85,88);
				const auto origin = destination(19,CROSS_Y);
				const TileIndex depot = TileXY(10, CROSS_Y);
				DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, depot, RAILTYPE_RAIL, DiagDirection::SW), "branch depot");
				if (std::getenv("PXP_FACILITY_TEST")) {
					const bool depot_test = std::getenv("PXP_DEPOT_TEST") != nullptr;
					const auto site = TileXY(53,80), end = TileXY(57,80), via = TileXY(39,depot_test ? 86 : 80);
					StationClassID cls{0};
					uint16_t spec = 0;
					if (getenv("PXP_CUSTOM_BRIDGE_STATION")) {
						bool found = false;
						for (uint c = 0; c < StationClass::GetClassCount() && !found; ++c) {
							const StationClassID candidate{static_cast<uint16_t>(c)};
							if (IsWaypointClass(*StationClass::Get(candidate))) continue;
							for (uint i = 0; i < StationClass::Get(candidate)->GetSpecCount(); ++i) {
								const auto *s = StationClass::Get(candidate)->GetSpec(i);
								if (!s || s->renderdata.empty() || CmdBuriedFacility({}, site, end, z, Axis::X, candidate, i, RAILTYPE_RAIL, StationID::Invalid(), false).Failed()) continue;
								cls = candidate; spec = i; found = true; break;
							}
						}
						assert(found);
					}
					if (depot_test) {
						const auto throat = TileXY(39,80);
						for (Track tr : SetTrackBitIterator(TRACK_BIT_ALL)) {
							for (auto approach : {DiagDirection::SW, DiagDirection::NE}) {
								const auto td = TrackEnterdirToTrackdir(tr, approach);
								if (IsValidTrackdir(td) && TrackdirToExitdir(td) == DiagDirection::SE)
									DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, throat, throat, RAILTYPE_RAIL, tr, z-1, false), "depot approach turnout");
							}
						}
						DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, via, TileXY(39,81), RAILTYPE_RAIL, TRACK_Y, z-1, false), "lay depot siding");
						DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, end, site, RAILTYPE_RAIL, TRACK_X, z, true), "clear station site");
						assert(!_buried_tracks.contains({z,site}) && !_buried_tracks.contains({z,end}));
						DemoRequire(CmdBuriedFacility({}, site, end, z, Axis::X, cls, spec, RAILTYPE_RAIL, StationID::Invalid(), false), "estimate empty station");
						assert(!_buried_tracks.contains({z,site}));
					}
					DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, site, end, z, Axis::X, cls, spec, RAILTYPE_RAIL, StationID::Invalid(), false), "underground station");
					if (depot_test && std::getenv("PXP_UPGRADE_PLATFORM")) {
						DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, via, via, RAILTYPE_RAIL, TRACK_Y, z-1, true), "clear future depot track");
						assert(!_buried_tracks.contains({z-1,via}));
						DemoRequire(CmdBuriedRailDepot({}, via, z-1, DiagDirection::NW, RAILTYPE_RAIL), "estimate underground depot on bare ground");
						assert(!_buried_tracks.contains({z-1,via}));
					}
					if (depot_test) DemoRequire(CmdBuriedRailDepot(DoCommandFlag::Execute, via, z-1, DiagDirection::NW, RAILTYPE_RAIL), "build single-entry buried depot");
					else DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, via, via, z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, StationID::Invalid(), false), "underground waypoint");
					StationID dest{_buried_tracks.at({z,site}).facility}, wp{_buried_tracks.at({z-1,via}).facility};
					if (!depot_test) {
						const auto count = Company::Get(_current_company)->infrastructure.station;
						for (DoCommandFlags f : {DoCommandFlags{}, DoCommandFlags{DoCommandFlag::Execute}}) {
							DemoRequire(CmdBuriedFacility(f, via, via, z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, StationID::Invalid(), false), "replace underground waypoint in place");
							assert(_buried_tracks.at({z-1,via}).facility == wp.base() && Company::Get(_current_company)->infrastructure.station == count);
						}
						const TileIndex adjacent = TileAddXY(via, 0, 1);
						const TileIndex separate = TileAddXY(via, 0, 2);
						for (TileIndex tile : {adjacent, separate}) {
							DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, tile, tile, RAILTYPE_RAIL, TRACK_X, z-1, false), "parallel track for waypoints");
						}
						assert(CmdBuriedFacility({}, via, TileAddXY(via,1,0), z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, StationID::Invalid(), false).Failed());
						DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, via, adjacent, z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, StationID::Invalid(), false), "drag waypoint across parallel tracks");
						assert(_buried_tracks.at({z-1,adjacent}).facility == wp.base());
						DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, separate, separate, z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, NEW_STATION, true), "independent control waypoint");
						assert(_buried_tracks.at({z-1,separate}).facility != wp.base());
						const auto empty_corner = TileAddXY(separate,1,0);
						DemoRequire(CmdRemoveBuriedFacility(DoCommandFlag::Execute, empty_corner, z-1, true, adjacent, true), "remove selection containing two waypoint IDs");
						assert(_buried_tracks.at({z-1,via}).facility == wp.base());
						for (TileIndex tile : {adjacent,separate}) assert(_buried_tracks.at({z-1,tile}).facility == UINT16_MAX && _buried_tracks.at({z-1,tile}).bits == TRACK_BIT_X);
						DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, separate, separate, z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, wp, true), "explicitly join earlier waypoint");
						assert(_buried_tracks.at({z-1,separate}).facility == wp.base());
						DemoRequire(CmdRemoveBuriedFacility(DoCommandFlag::Execute, separate, z-1, true, separate, false), "control remove waypoint and track");
						assert(!_buried_tracks.contains({z-1,separate}) && _buried_tracks.at({z-1,via}).facility == wp.base());
					} else {
						assert(CmdBuriedFacility({}, via, via, z-1, Axis::X, STAT_CLASS_WAYP, 0, RAILTYPE_RAIL, StationID::Invalid(), false).Failed());
					}
					if (depot_test) {
						auto extend = [&](int y, StationID join, bool ctrl) {
							DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, TileXY(53,y), TileXY(57,y), z, Axis::X, cls, spec, RAILTYPE_RAIL, join, ctrl), "join buried platforms");
							return StationID{_buried_tracks.at({z,TileXY(53,y)}).facility};
						};
						assert(extend(79, StationID::Invalid(), false) == dest);
						const auto low = TileXY(53,80), end_low = TileXY(57,80);
						DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, low, end_low, z-1, Axis::X, cls, spec, RAILTYPE_RAIL, StationID::Invalid(), false), "automatic adjacent floor join");
						assert(_buried_tracks.at({z-1,low}).facility == dest.base());
						DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, low, end_low, z-3, Axis::X, cls, spec, RAILTYPE_RAIL, dest, true), "control join over two floors");
						DemoRequire(CmdRemoveBuriedFacility(DoCommandFlag::Execute, low,z-1,false,end_low, true), "remove middle floor alone");
						assert(_buried_tracks.at({z-1,low}).facility == UINT16_MAX && _buried_tracks.at({z-3,low}).facility == dest.base() && _buried_tracks.at({z,low}).facility == dest.base());
						DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute, low, RAILTYPE_RAIL, Axis::X, 1, 5, cls, spec, StationID::Invalid(), false), "join surface to lower station");
						assert(GetStationIndex(low)==dest);
						const auto reference = TileXY(20,24);
						DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute, reference, RAILTYPE_RAIL, Axis::X, 2, 5, cls, spec, NEW_STATION, true), "reference ground canopy");
						for (uint row = 0; row < 2; ++row) {
							for (uint col = 0; col < 5; ++col) {
								const auto style = _buried_tracks.at({z,TileXY(53+col,79+row)}).style;
								assert((style & 0xFE) == (GetStationGfx(TileAddXY(reference,col,row)) & 0xFE));
							}
						}
						if (std::getenv("PXP_UPGRADE_PLATFORM")) {
							const auto selected = TileXY(56,80);
							const auto id = _buried_tracks.at({z-3,selected}).facility;
							const auto original_size = Company::Get(company->index)->infrastructure.station;
							const auto estimate = CmdClearBuriedArea({}, end_low, selected, z-3, false);
							DemoRequire(estimate, "estimate bulldozing the whole lower station floor");
							assert(_buried_tracks.at({z-3,low}).facility == id && _buried_tracks.at({z-3,selected}).facility == id);
							const auto clear = CmdClearBuriedArea(DoCommandFlag::Execute, end_low, selected, z-3, false);
							DemoRequire(clear, "bulldoze the whole lower station floor from a partial selection");
							assert(clear.GetCost() == estimate.GetCost());
							for (TileIndex tile : TileArea(low, end_low)) assert(!_buried_tracks.contains({z-3,tile}));
							assert(_buried_tracks.at({z,selected}).facility == id && GetStationIndex(selected) == dest);
							assert(Company::Get(company->index)->infrastructure.station + 5 == original_size);
						}

						if (std::getenv("PXP_UPGRADE_PLATFORM")) {
							const auto size = Company::Get(company->index)->infrastructure.station;
							const auto initial = _buried_tracks.at({z,low}).label;
							const auto middle = _buried_tracks.at({z-1,low}).label;
							DemoRequire(CmdConvertBuriedRail({}, end_low, low, RAILTYPE_ELECTRIC, z, INVALID_TRACK, false), "estimate underground electrification");
							assert(_buried_tracks.at({z,low}).label == initial);
							DemoRequire(CmdConvertBuriedRail(DoCommandFlag::Execute, end_low, low, RAILTYPE_ELECTRIC, z, INVALID_TRACK, false), "electrify station rectangle");
							assert(_buried_tracks.at({z,low}).label != initial && _buried_tracks.at({z-1,low}).label == middle && GetRailType(low)==RAILTYPE_RAIL);
							DemoRequire(CmdConvertBuriedRail(DoCommandFlag::Execute, end_low, low, RAILTYPE_RAIL, z, TRACK_X, false), "convert along track");
							DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, low, end_low, z, Axis::X, cls, spec, RAILTYPE_ELECTRIC, StationID::Invalid(), false), "electrify during station replacement");
							assert(_buried_tracks.at({z,low}).facility == dest.base() && _buried_tracks.at({z,low}).label != initial && Company::Get(company->index)->infrastructure.station == size);
						}
						if (std::getenv("PXP_LOWER_PLATFORM")) {
							_settings_game.station.station_spread = 24;
							DemoRequire(CmdBuriedFacility(DoCommandFlag::Execute, TileXY(40,80), TileXY(41,80), z-1, Axis::X, cls, spec, RAILTYPE_RAIL, dest, true), "connect second platform on lower route");
						}
						assert(extend(77, dest, true) == dest);
						assert(extend(76, NEW_STATION, true) != dest);
						assert(!_buried_tracks.contains({z,TileXY(54,78)}));
						assert(CmdBuriedFacility({}, TileXY(53,78), TileXY(57,78), z, Axis::X, cls, spec, RAILTYPE_RAIL, StationID::Invalid(), false).Succeeded());
						DemoRequire(CmdRemoveBuriedFacility(DoCommandFlag::Execute, TileXY(57,77), z, false, TileXY(57,77), true), "remove one joined platform tile");
						assert(_buried_tracks.at({z,TileXY(56,77)}).facility == dest.base());
					}
					auto *train = Buy(depot, origin, "地下站台验收");
					Order o;
					o.MakeGoToWaypoint(wp);
					if (std::getenv("PXP_WAYPOINT_STOP")) {
						o.SetWaypointFlags({OrderWaypointFlag::Stop});
					}
					if (depot_test) {
						assert(o.GetWaypointFlags().Test(OrderWaypointFlag::Stop));
						train->date_of_last_service = EconTime::Date{0};
					}
					DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{1}, o)), "order via");
					if (std::getenv("PXP_WAYPOINT_STOP")) {
						DemoRequire(CmdChangeTimetable(DoCommandFlag::Execute, OrderTargetType::Vehicle, train->index.base(), VehicleOrderID{1}, MTF_WAIT_TIME, 74, {}), "schedule waypoint dwell");
						DemoRequire(CmdChangeTimetable(DoCommandFlag::Execute, OrderTargetType::Vehicle, train->index.base(), VehicleOrderID{1}, MTF_TRAVEL_TIME, 800, {}), "allow approach time");
					}
					o.MakeGoToStation(dest); o.SetUnloadType(OrderUnloadType::Unload);
					DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{2}, o)), "stop below");
					o.MakeGoToStation(straight); o.SetUnloadType(OrderUnloadType::Unload);
					DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(train->index, VehicleOrderID{3}, o)), "surface stop");
					const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
					for (auto [from,to,count] : {std::tuple{origin,dest,7},std::tuple{dest,straight,13}}) {
						auto *packet = CargoPacket::Create(from,count,Source{company->index.base(),SourceType::Headquarters});
						packet->passenger_destination = to;
						Station::Get(from)->goods[pax].CreateData().cargo.Append(packet,to);
					}
					DemoSignal(24, CROSS_Y);
					DemoSignal(ENTRANCE_X - 2, CROSS_Y);
					for (auto x : {14u, EXIT_X + 3}) DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(x, CROSS_Y), TRACK_X, SignalType::Path, SignalVariant::Electric,
							0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_X_NE)), "return path signal");
					DemoRequire(CmdRenameStation(DoCommandFlag::Execute, origin, false, "地面始发站"), "name origin");
					DemoRequire(CmdRenameStation(DoCommandFlag::Execute, dest, false, "地下中央站"), "name below");
					DemoRequire(CmdRenameStation(DoCommandFlag::Execute, straight, false, "地面终点站"), "name terminus");
					Toggle(train);
					ScrollMainWindowToTile(site, true);
					assert(SaveOrLoad(path + "/station-orders.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
					fprintf(demo_log, "STRICT PASS built platform and waypoint with station orders\n");
					fflush(demo_log);
					_exit_game = true;
					return;
				}
				UndergroundReservations reservations;
				VehicleID first_owner = VehicleID::Invalid();
				for (const auto &[station, exit] : {std::pair{straight, third}, std::pair{curved, b}}) {
					Train *v = Buy(depot, station, exit == b ? "弯线目的站" : "直线目的站", std::getenv("PXP_BURIED_SIGNALS") ? (exit == b ? EngineID{14} : EngineID{0}) : EngineID{11});
					Order back;
					back.MakeGoToStation(origin);
					DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(v->index, VehicleOrderID{1}, back)), "return station order");
					v->current_order = *v->GetOrder(VehicleOrderID{0});
					std::vector<UndergroundRouteStep> selected;
					assert(PlanUndergroundExit(v, a, selected) == exit);
					const auto native = YapfTrainPlanRoute(v, TileXY(25,80), TRACKDIR_X_SW, 10000);
					assert(native.complete);
					assert(std::ranges::any_of(native.path, [&](const auto &step) { return step.tile == exit && step.wormhole_from == a; }));
					v->current_order = *v->GetOrder(VehicleOrderID{1});
					const auto returning = YapfTrainPlanRoute(v, TileXY(75,TileY(exit)), TRACKDIR_X_NE, 10000);
					assert(returning.complete);
					assert(std::ranges::any_of(returning.path, [&](const auto &step) { return step.tile == a && step.wormhole_from == exit; }));
					v->current_order = *v->GetOrder(VehicleOrderID{0});
					assert(selected.size() == junction.exits.at(exit) - 1);
					if (exit == third) {
						assert(reservations.TryReserve(v->index, selected));
						first_owner = v->index;
					} else {
						const size_t shared = turnout - route_b.begin();
						assert(!reservations.TryReserve(v->index, selected));
						assert(reservations.ReleaseThrough(first_owner, shared));
						assert(!reservations.TryReserve(v->index, selected));
						assert(reservations.ReleaseThrough(first_owner, shared + 1));
						assert(reservations.TryReserve(v->index, selected));
						if (std::getenv("PXP_RESERVATION_SAVE") != nullptr) {
							_underground_reservations = reservations;
							assert(SaveOrLoad(path + "/claims.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
							_underground_reservations = {};
						}
						assert(reservations.ReleaseThrough(first_owner, route_straight.size()));
						assert(!reservations.TryReserve(first_owner, route_a));
						assert(reservations.ReleaseThrough(v->index, selected.size()));
						assert(reservations.TryReserve(first_owner, route_a));
						fprintf(demo_log, "Reservation check: conflict before clearance, separate branches after clearance, reverse route after release\n");
					}
					fprintf(demo_log, "station order train %u exit (%u,%u) tiles %u\n", v->unitnumber, TileX(exit), TileY(exit), static_cast<uint>(selected.size()+1));
				}
				ScrollMainWindowToTile(a, true);
				assert(SaveOrLoad(path + "/station-orders.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
				fprintf(demo_log, "STRICT PASS both station orders selected their reachable exits; no driving asserted\n");
				fflush(demo_log);
				_exit_game = true;
				return;
			}

			ScrollMainWindowToTile(a, true);
			assert(SaveOrLoad(path + "/junction-portals.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			assert(CmdUndergroundRail({}, third, a, RAILTYPE_RAIL).Failed());
			assert(CmdUndergroundRail({}, b, a, RAILTYPE_RAIL).Failed());
			DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(65,88), TileXY(57,88), RAILTYPE_RAIL, TRACK_X, z, true), "remove branch approach");
			DemoRequire(CmdLandscapeClear(DoCommandFlag::Execute, third), "remove third portal");
			DemoRequire(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(65,80), TileXY(48,80), RAILTYPE_RAIL, TRACK_X, z, true), "restore single route");
			lay(57,88,65,88,TRACK_X);
			assert(IsTunnelTile(a) && IsTunnelTile(b) && _unfinished_portals.empty());
			assert(!Tunnel::GetByTile(a)->route_positions.contains(TileXY(48,86)) && _buried_tracks.contains({z,TileXY(48,86)}));
		}
		if (!laid) DemoRequire(CmdUndergroundRail(DoCommandFlag::Execute, a, b, RAILTYPE_RAIL), "dig curved route");
		if (laid) assert(IsTunnelInWay(TileXY(54,84), GetTileZ(a)));
		assert(IsTunnelInWay(TileXY(48, 84), GetTileZ(a)));
		assert(!IsTunnelInWay(TileXY(55, CROSS_Y), GetTileZ(a)));
		assert(CmdUndergroundRail({}, TileXY(40, 84), TileXY(52, 84), RAILTYPE_RAIL).Failed());
	} else DemoRequire(CmdBuildBridge(DoCommandFlag::Execute, TileXY(EXIT_X, CROSS_Y), TileXY(ENTRANCE_X, CROSS_Y),
			TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None), "bridge");
	DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, TileXY(10, CROSS_Y), RAILTYPE_RAIL, DiagDirection::SW), "bridge depot");
	DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute, TileXY(CROSS_X, 50), RAILTYPE_RAIL, DiagDirection::SE), "ground depot");
	auto station = [](TileIndex t, Axis axis, bool separate = false) {
		DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute, t, RAILTYPE_RAIL, axis, 1, 6, StationClassID{0}, 0, separate ? NEW_STATION : StationID::Invalid(), separate), "station");
		return GetStationIndex(t);
	};
	const StationID upper = station(TileXY(94, end_y), Axis::X);
	const StationID lower = station(TileXY(CROSS_X, 105), Axis::Y);
	DemoSignal(18, CROSS_Y);
	DemoSignal(ENTRANCE_X - 2, CROSS_Y);
	DemoSignal(EXIT_X + 5, end_y);
	DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(CROSS_X, 70), TRACK_Y, SignalType::Path, SignalVariant::Electric,
			0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_Y_SE)), "ground signal");
	lead = Buy(TileXY(10, CROSS_Y), upper, "桥面前车");
	following = Buy(TileXY(10, CROSS_Y), upper, "桥面后车");
	ground = Buy(TileXY(CROSS_X, 50), lower, "地面列车");
	if (subway) {
		Order back;
		back.MakeGoToStation(station(TileXY(19, CROSS_Y), Axis::X));
		DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(lead->index, VehicleOrderID{1}, back)), "return route");
	}
	if (platform) {
		const TileIndex site = TileXY(CROSS_X - 3, CROSS_Y);
		StationClassID selected{0};
		uint16_t type = 0;
		uint8_t width = 1;
		TileIndex corner = site;
		if (getenv("PXP_CUSTOM_BRIDGE_STATION") != nullptr) {
			width = 3;
			corner = TileAddXY(site, 0, -2);
			for (uint side = 1; side < width; ++side) {
				DemoRequire(CmdBuildBridge(DoCommandFlag::Execute, TileXY(EXIT_X, CROSS_Y-side), TileXY(ENTRANCE_X, CROSS_Y-side),
						TransportType::Rail, 0, RAILTYPE_RAIL, BuildBridgeFlags::None), "parallel railway bridge");
			}
			assert(CmdBridgePlatform({}, corner, 5, false, StationID::Invalid(), false, StationClassID{0}, 0, 4).Failed());
			bool found = false;
			for (uint c = 0; c < StationClass::GetClassCount() && !found; ++c) {
				StationClassID cls{static_cast<uint16_t>(c)};
				for (uint i = 0; i < StationClass::Get(cls)->GetSpecCount(); ++i) {
					const auto *spec = StationClass::Get(cls)->GetSpec(i);
					if (spec == nullptr || spec->renderdata.empty() || !CmdBridgePlatform({}, corner, 5, false, StationID::Invalid(), false, cls, i, width).Succeeded()) continue;
					selected = cls;
					type = i;
					found = true;
					break;
				}
			}
			assert(found);
		}
		DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, corner, 5, false, StationID::Invalid(), false, selected, type, width), "build bridge platform");
		const StationID deck = GetBridgePlatform(site)->index;
		for (TileIndex t : TileArea(corner, 5, width)) assert(GetBridgePlatform(t)->index == deck);
		if (stacked) {
			const TileIndex first = TileXY(CROSS_X, CROSS_Y - 5);
			const TileIndex overlap = TileXY(CROSS_X, CROSS_Y);
			StationID below = station(first, Axis::Y, true);
			DemoRequire(CmdRemoveFromRailStation(DoCommandFlag::Execute, first, overlap, true), "remove lower platform only");
			assert(GetBridgePlatform(overlap)->index == deck && !IsRailStationTile(overlap));
			below = station(first, Axis::Y, !joined);
			assert((joined == (below == deck)) && GetStationIndex(overlap) == below);
			const auto old_styles = Station::Get(deck)->bridge_platform_styles;
			const auto old_tiles = Station::Get(deck)->bridge_platform_tiles;
			const auto old_count = Company::Get(_current_company)->infrastructure.station;
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, overlap, 1, false, StationID::Invalid(), false, StationClassID{0}, 0, 1), "replace one deck tile above active ground station");
			assert(GetBridgePlatform(overlap)->index == deck && GetStationIndex(overlap) == below);
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, corner, 5, false, StationID::Invalid(), false, selected, type, width), "replace whole deck with original layout");
			const Station *rebuilt = Station::Get(deck);
			assert(rebuilt->bridge_platform_tiles == old_tiles && rebuilt->bridge_platform_styles.size() == old_styles.size());
			for (size_t i = 0; i < old_styles.size(); ++i) {
				const uint16_t style = rebuilt->bridge_platform_styles[i];
				assert((style & 0xFF) == (old_styles[i] & 0xFF));
				if (selected == StationClassID{0} && type == 0) assert((style >> 8) == 0);
				else assert(rebuilt->speclist[style >> 8].spec == StationClass::Get(selected)->GetSpec(type));
			}
			assert(Company::Get(_current_company)->infrastructure.station == old_count);
			if (width == 1) {
				DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, overlap, 1, true, StationID::Invalid(), false, StationClassID{0}, 0, 1), "remove middle deck tile above ground platform");
				assert(GetBridgePlatform(overlap) == nullptr && GetStationIndex(overlap) == below && IsRailStationTile(overlap));
				assert(GetBridgePlatform(overlap - 1)->index == deck && GetBridgePlatform(overlap + 1)->index == deck);
				if (CmdBridgePlatform({}, overlap, 1, false, deck, true, selected, type, 1).Succeeded()) {
					DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, overlap, 1, false, deck, true, selected, type, 1), "restore middle deck tile");
				} else {
					DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, overlap, 1, false, StationID::Invalid(), false, selected, type, 1), "restore adjacent deck tile");
				}
				assert(GetBridgePlatform(overlap)->index == deck);
			}
			if (getenv("PXP_CUSTOM_BRIDGE_STATION") != nullptr) {
				std::string path = std::getenv("PXP_DEMO_OUTPUT");
				assert(SaveOrLoad(path + "/deck-removal.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			}
			assert(CmdBuildSingleSignal({}, GetNorthernBridgeEnd(overlap), TRACK_X, SignalType::Path, SignalVariant::Electric,
					0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_X_SW)).Succeeded());
			Order ground_stop;
			ground_stop.MakeGoToStation(below);
			ground_stop.SetStopLocation(OrderStopLocation::FarEnd);
			DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(ground->index, VehicleOrderID{0}, ground_stop)), "ground platform order");
			DemoRequire(CmdSkipToOrder(DoCommandFlag::Execute, ground->index, VehicleOrderID{0}), "serve lower station");
			DemoRequire(CmdChangeTimetable(DoCommandFlag::Execute, OrderTargetType::Vehicle, ground->index.base(), VehicleOrderID{0}, MTF_WAIT_TIME, 350, {}), "lower platform dwell");
		}
		const StationID origin = station(TileXY(20, CROSS_Y), Axis::X);
		Order stop;
		stop.MakeGoToStation(deck);
		stop.SetStopLocation(OrderStopLocation::FarEnd);
		stop.SetUnloadType(OrderUnloadType::Unload);
		DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(lead->index, VehicleOrderID{0}, stop)), "deck order");
		stop.MakeGoToStation(origin);
		stop.SetUnloadType(OrderUnloadType::UnloadIfPossible);
		DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(lead->index, VehicleOrderID{0}, stop)), "origin order");
		DemoRequire(CmdChangeTimetable(DoCommandFlag::Execute, OrderTargetType::Vehicle, lead->index.base(), VehicleOrderID{1}, MTF_WAIT_TIME, 1800, {}), "platform dwell");
		DemoRequire(CmdSkipToOrder(DoCommandFlag::Execute, lead->index, VehicleOrderID{0}), "start at origin");
		const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
		for (auto [from, to, count] : {std::tuple{origin, deck, 7}, std::tuple{deck, upper, 13}}) {
			auto *packet = CargoPacket::Create(from, count, Source{company->index.base(), SourceType::Headquarters});
			packet->passenger_destination = to;
			Station::Get(from)->goods[pax].CreateData().cargo.Append(packet, to);
		}
	}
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

/** Observe native order arrival, loading and departure in both the original and reloaded game. */
static void PlatformTick(bool stacked = false, bool joined = false)
{
	if (HasModalProgress() || _generating_world) return;
	static Train *lead = nullptr, *following = nullptr, *ground = nullptr;
	static bool started_traffic = false, arrived = false, passed_below = false, unloaded = false, loaded = false;
	static uint ticks = 0;
	const bool reload = std::getenv("PXP_SERVICE_RELOAD") != nullptr;
	const auto path = std::string(std::getenv("PXP_DEMO_OUTPUT"));
	if (lead == nullptr) {
		if (_game_mode != (reload ? GameMode::Normal : GameMode::Editor)) return;
		demo_log = fopen((path + (reload ? "/reload.log" : "/run.log")).c_str(), "w");
		if (!reload) Build(lead, following, ground, true, stacked, false, joined);
		else {
			for (Train *v : Train::Iterate()) {
				if (!v->IsPrimaryVehicle()) continue;
				if (v->unitnumber == 1) lead = v;
				if (v->unitnumber == 2) following = v;
				if (v->unitnumber == 3) ground = v;
			}
			assert(lead && following && ground && Overlap(lead, ground));
			arrived = true;
			_pause_mode = {};
			SetLocalCompany(lead->owner);
			_current_company = lead->owner;
		}
	}
	const Station *deck = GetBridgePlatform(TileXY(CROSS_X, CROSS_Y));
	assert(deck != nullptr);
	uint aboard = 0;
	for (const Train *v = lead; v != nullptr; v = v->Next()) aboard += v->cargo.StoredCount();
	if (!reload && !started_traffic && TileX(PhysicalTile(lead)) >= CROSS_X - 6 && aboard == 7) {
		Toggle(following);
		Toggle(ground);
		started_traffic = true;
		AutoRestoreBackup pause(_pause_mode, _pause_mode);
		_pause_mode.Set(PauseMode::Normal);
		ScrollMainWindowToTile(TileXY(CROSS_X, CROSS_Y), true);
		assert(SaveOrLoad(path + "/bridge-approach.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
	}
	if (lead->current_order.IsType(OT_LOADING) && lead->last_station_visited == deck->index) {
		assert(lead->cur_speed == 0 && lead->track == TRACK_BIT_WORMHOLE && deck->train_station.Contains(PhysicalTile(lead)));
		if (!arrived) {
			fprintf(demo_log, "deck arrival passengers=%u x=%d y=%d\n", aboard, lead->x_pos, lead->y_pos);
			assert(aboard == 7 && started_traffic);
			arrived = true;
		}

		bool original_aboard = false;
		uint outgoing_test_passengers = 0;
		for (const Train *unit = lead; unit != nullptr; unit = unit->Next()) {
			for (const CargoPacket *cp : *unit->cargo.Packets()) {
				original_aboard |= cp->passenger_destination == deck->index;
				if (cp->GetFirstStation() == deck->index && cp->GetSource().type == SourceType::Headquarters &&
						cp->passenger_destination == GetStationIndex(TileXY(94, CROSS_Y))) outgoing_test_passengers += cp->Count();
			}
		}
		unloaded |= !original_aboard;

		loaded |= outgoing_test_passengers == 13;
		if (!passed_below && PhysicalTile(ground) == TileXY(CROSS_X, CROSS_Y) && Overlap(lead, ground) &&
				(!stacked || (ground->current_order.IsType(OT_LOADING) && ground->last_station_visited == GetStationIndex(PhysicalTile(ground))))) {
			assert(loaded && unloaded);
			if (stacked) {
				assert(ground->cur_speed == 0 && (joined == (ground->last_station_visited == lead->last_station_visited)));
				assert(GetSignalStateByTrackdir(TileXY(ENTRANCE_X - 2, CROSS_Y), TRACKDIR_X_SW) == SignalState::Red);
				fprintf(demo_log, "Both stations loading: surface=%u deck=%u, ground and deck orders with red upper approach\n", ground->last_station_visited.base(), deck->index.base());
			}
			if (!reload) {
				AutoRestoreBackup pause(_pause_mode, _pause_mode);
				_pause_mode.Set(PauseMode::Normal);
				ScrollMainWindowToTile(PhysicalTile(lead), true);
				assert(SaveOrLoad(path + "/bridge-platform.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			}
			passed_below = true;
		}
	}
	if (arrived && TileX(PhysicalTile(lead->Last())) < EXIT_X) assert(TileX(PhysicalTile(following)) < ENTRANCE_X);
	if (passed_below && TileX(PhysicalTile(following->Last())) > EXIT_X) {
		assert(loaded && unloaded && !lead->vehstatus.Test(VehState::Crashed) && !ground->vehstatus.Test(VehState::Crashed));
		fprintf(demo_log, "STRICT PASS bridge order, alight, board, ground crossing and release reload=%u\n", reload);
		_exit_game = true;
	}
	if (++ticks % 300 == 0) {
		fprintf(demo_log, "tick=%u x=%u yground=%u order=%u type=%d speed=%u pax=%u stock=%u\n", ticks, TileX(PhysicalTile(lead)), TileY(PhysicalTile(ground)), lead->cur_real_order_index, lead->current_order.GetType(), lead->cur_speed, aboard, deck->goods[GetCargoTypeByLabel(CT_PASSENGERS)].ConstCargoList().AvailableCount());
		fflush(demo_log);
	}
	if (ticks > 24000) std::exit(3);
}

/** Two independent deck destinations share the native bridge signal blocks. */
static void MultiStationTick(bool bidirectional)
{
	if (HasModalProgress() || _generating_world) return;
	const bool reload = std::getenv("PXP_SERVICE_RELOAD") != nullptr;
	const std::string folder = std::getenv("PXP_DEMO_OUTPUT");
	const TileIndex north = TileXY(ENTRANCE_X, CROSS_Y), south = TileXY(EXIT_X, CROSS_Y);
	const TileIndex first = TileXY(42, CROSS_Y), second = TileXY(55, CROSS_Y);
	static Train *lead = nullptr, *following = nullptr, *ground = nullptr;
	static bool served_first = false, held = false, served_second = false, ground_crossed = false;
	static uint stationary_ticks = 0, ticks = 0;
	if (lead == nullptr) {
		if (_game_mode != (reload ? GameMode::Normal : GameMode::Editor)) return;
		demo_log = fopen((folder + (reload ? "/reload.log" : "/run.log")).c_str(), "w");
		if (reload) {
			for (Train *v : Train::Iterate()) {
				if (!v->IsPrimaryVehicle()) continue;
				if (v->unitnumber == 1) lead = v;
				if (v->unitnumber == 2) following = v;
				if (v->unitnumber == 3) ground = v;
			}
			assert(lead && following && ground);
			served_first = held = true;
			_pause_mode = {};
			SetLocalCompany(lead->owner);
			_current_company = lead->owner;
		} else {
			Build(lead, following, ground, true);
			DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, north, TRACK_X, SignalType::Path, SignalVariant::Electric,
					0, 4, bidirectional ? BuildSignalFlags::PermitBidiTunnelBridge : BuildSignalFlags::None, {}, 0,
					bidirectional ? 0 : SignalAlongTrackdir(TRACKDIR_X_SW)), "signal deck with station");
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, second, 5, false, StationID::Invalid(), false, StationClassID{0}, 0, 1), "second station on signalled deck");
			assert(CmdBridgePlatform({}, first - 1, 3, false, StationID::Invalid(), false, StationClassID{0}, 0, 1).Succeeded());
			assert(CmdBridgePlatform({}, first - 1, 3, false, NEW_STATION, true, StationClassID{0}, 0, 1).Failed());
			const TileIndex temporary = TileXY(61, CROSS_Y);
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary, 1, false, NEW_STATION, true, StationClassID{0}, 0, 1), "third independent station");
			Station *third = GetBridgePlatform(temporary);
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary + 1, 1, false, StationID::Invalid(), false, StationClassID{0}, 0, 1), "join adjacent deck");
			assert(GetBridgePlatform(temporary + 1) == third && GetBridgePlatformArea(temporary, third).w == 2);
			_settings_game.station.distant_join_stations = true;
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary + 3, 1, false, third->index, true, StationClassID{0}, 0, 1), "join selected station across gap");
			assert(GetBridgePlatform(temporary + 3) == third && GetBridgePlatform(temporary + 2) == nullptr);
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary + 3, 1, true, StationID::Invalid(), false, StationClassID{0}, 0, 1), "remove only detached platform");
			assert(GetBridgePlatform(temporary) == third);
			assert(CmdBridgePlatform({}, south, 1, true, StationID::Invalid(), false, StationClassID{0}, 0, 1).Failed());
			assert(CmdBridgePlatform({}, temporary, 3, true, StationID::Invalid(), false, StationClassID{0}, 0, 1).Failed());
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary, 1, true, StationID::Invalid(), false, StationClassID{0}, 0, 1), "remove clicked tile only");
			assert(GetBridgePlatform(temporary) == nullptr && GetBridgePlatform(temporary + 1) == third);
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary, 1, false, third->index, true, StationClassID{0}, 0, 1), "restore first tile");
			DemoRequire(CmdBridgePlatform(DoCommandFlag::Execute, temporary, 2, true, StationID::Invalid(), false, StationClassID{0}, 0, 1), "remove selected two tiles");
			assert(GetBridgePlatform(temporary) == nullptr && GetBridgePlatform(first) && GetBridgePlatform(second));
			Order next;
			next.MakeGoToStation(GetBridgePlatform(second)->index);
			DemoRequire(CmdInsertOrder(DoCommandFlag::Execute, InsertOrderCmdData(lead->index, VehicleOrderID{2}, next)), "second bridge stop");
			Toggle(ground);
		}
	}
	const Station *a = GetBridgePlatform(first), *b = GetBridgePlatform(second);
	assert(a != nullptr && b != nullptr && a != b && GetBridgePlatformByRamp(north) == a && GetBridgePlatformByRamp(south) == b);
	assert(IsTunnelBridgeSignalSimulationBidirectional(north) == bidirectional);
	assert(IsTunnelBridgeWithSignalSimulation(north) && !lead->vehstatus.Test(VehState::Crashed) && !following->vehstatus.Test(VehState::Crashed));
	const bool loading = lead->current_order.IsType(OT_LOADING);
	if (loading && lead->last_station_visited == a->index) {
		assert(a->train_station.Contains(PhysicalTile(lead)) && lead->cur_speed == 0);
		if (!served_first) { Toggle(following); served_first = true; }
		if (following->cur_speed == 0 && (following->track == TRACK_BIT_WORMHOLE ||
				(bidirectional && TileX(PhysicalTile(following)) >= ENTRANCE_X - 3 && GetSignalStateByTrackdir(TileXY(ENTRANCE_X - 2, CROSS_Y), TRACKDIR_X_SW) == SignalState::Red))) {
			assert(following->x_pos < lead->Last()->x_pos);
			if (following->track == TRACK_BIT_WORMHOLE) {
				assert(GetBridgeEntranceSimulatedSignalState(north, following->tunnel_bridge_signal_num) == SignalState::Red);
			}
			if (++stationary_ticks == 15 && !held) {
				held = true;
				fprintf(demo_log, "Lead loading at first deck station, follower stopped at x=%d, lead rear x=%d\n", following->x_pos, lead->Last()->x_pos);
				AutoRestoreBackup pause(_pause_mode, _pause_mode);
				_pause_mode.Set(PauseMode::Normal);
				ScrollMainWindowToTile(first, true);
				assert(SaveOrLoad(folder + "/bridge-platform.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			}
		}
	}
	if (loading && lead->last_station_visited == b->index) {
		assert(served_first && b->train_station.Contains(PhysicalTile(lead)) && lead->cur_speed == 0);
		served_second = true;
	}
	ground_crossed |= TileY(PhysicalTile(ground)) > CROSS_Y;
	if (served_second && held && ground_crossed && TileX(PhysicalTile(following->Last())) > EXIT_X) {
		const uint spacing = GetTunnelBridgeSignalSimulationSpacing(north);
		for (uint i = 0; i < GetTunnelBridgeLength(north, south) / spacing; ++i) {
			assert(GetBridgeEntranceSimulatedSignalState(north, i) == SignalState::Green);
		}
		fprintf(demo_log, "STRICT PASS two ordered bridge stops, native signal held and released follower, ground crossed reload=%u\n", reload);
		_exit_game = true;
	}
	if (++ticks % 250 == 0) {
		fprintf(demo_log, "tick=%u lead=%u type=%d order=%u follower=%u speed=%u held=%d second=%d\n", ticks, TileX(PhysicalTile(lead)), lead->current_order.GetType(), lead->cur_real_order_index, TileX(PhysicalTile(following)), following->cur_speed, held, served_second);
		fflush(demo_log);
	}
	if (ticks > 10000) std::exit(3);
}

/** Run actual station orders from the saved two-exit layout. */
static void FacilityDrivingTick()
{
	if (HasModalProgress() || _generating_world || _game_mode != GameMode::Normal) return;
	static uint ticks = 0;
	static bool departing = false, loaded = false, saved_approach = false, serviced = false;
	static unsigned waypoint_wait_ticks = 0;
	const std::string folder = std::getenv("PXP_DEMO_OUTPUT");
	if (ticks == 0) demo_log = fopen((folder + "/movement.log").c_str(), "w");
	_pause_mode = {};
	++ticks;
	for (Train *v : Train::Iterate()) {
		if (!v->IsPrimaryVehicle()) continue;
		uint cargo = 0;
		for (Train *part = v; part; part = part->Next()) cargo += part->cargo.StoredCount();
		const auto tile = TileVirtXY(v->x_pos,v->y_pos);
		if (ticks % 100 == 0) {
			fprintf(demo_log,"tick %u tile %u,%u z %d order %u speed %u cargo %u\n",ticks,TileX(tile),TileY(tile),v->z_pos,v->cur_real_order_index,v->cur_speed,cargo);
			fflush(demo_log);
		}
		if (cargo == 7 && v->cur_speed) departing = true;
		if (std::getenv("PXP_WAYPOINT_STOP") && v->current_order.IsType(OT_WAITING) && v->cur_real_order_index == VehicleOrderID{1}) {
			assert(tile == TileXY(39,80) && cargo == 7 && v->cur_speed == 0);
			if (waypoint_wait_ticks == 0) fprintf(demo_log, "arrival wait %u lateness %d current order time %u\n", v->current_order.GetTimetabledWait(), v->lateness_counter, v->current_order_time);
			++waypoint_wait_ticks;
		}
		if (std::getenv("PXP_DEPOT_TEST") && v->current_order.IsType(OT_WAITING) && v->cur_real_order_index == VehicleOrderID{1}) {
			if (TileX(tile) != 39 || cargo != 7 || v->cur_speed != 0 || v->date_of_last_service != EconTime::CurDate()) { fprintf(demo_log,"depot wait x%u cargo%u speed%u last%d day%d track%u\n",TileX(tile),cargo,v->cur_speed,v->date_of_last_service.base(),EconTime::CurDate().base(),v->track); fflush(demo_log); }
			assert(TileX(tile) == 39 && cargo == 7 && v->cur_speed == 0 && v->date_of_last_service == EconTime::CurDate());
			if (!serviced) assert(SaveOrLoad(folder + "/serviced.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			serviced = true;
		}
		if (!saved_approach && TileX(tile) == 35 && v->vehstatus.Test(VehState::Hidden)) {
			saved_approach = true;
			assert(SaveOrLoad(folder + "/slope-approach.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
		}
		if (v->current_order.IsType(OT_LOADING) && v->vehstatus.Test(VehState::Hidden) && cargo == 13) {
			if (ticks == 1 && std::getenv("PXP_FACILITY_RELOAD_LOADED")) {
				assert(v->last_station_visited == v->GetOrder(VehicleOrderID{2})->GetDestination().ToStationID());
				departing = true; // The loaded checkpoint starts after the first exchange.
			}
			if (std::getenv("PXP_LOWER_PLATFORM")) {
				assert(TileX(tile) >= 40 && TileX(tile) <= 41 && v->z_pos == (int(GetTileZ(TileXY(30,80))) - 1) * int(TILE_HEIGHT));
			} else {
				assert(TileX(tile) >= 53 && TileX(tile) <= 57);
			}
			assert(departing && v->cur_speed == 0);
			if (!loaded) assert(SaveOrLoad(folder + "/passengers-aboard.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
			loaded = true;
		}
		if (loaded && v->current_order.IsType(OT_LOADING) && TileX(tile) >= 85 && cargo == 0) {
			if (std::getenv("PXP_DEPOT_TEST") && !std::getenv("PXP_FACILITY_RELOAD_LOADED")) assert(serviced);
			if (std::getenv("PXP_WAYPOINT_STOP")) {
				fprintf(demo_log, "Waypoint stopped for %u ticks before serving next station\n", waypoint_wait_ticks);
				fflush(demo_log);
				assert(waypoint_wait_ticks >= 74);
			}
			fprintf(demo_log,"STRICT PASS boarded 7 at origin, passed waypoint, exchanged for 13 underground, delivered at surface\n");
			fflush(demo_log); _exit_game = true;
		}
	}
	assert(ticks < 6000);
}

static void JunctionDrivingTick()
{
	if (HasModalProgress() || _generating_world || _game_mode != GameMode::Normal) return;
	static Train *front = nullptr, *following = nullptr;
	static uint ticks = 0;
	static bool entered = false, tail_passed = false, following_released = false, following_entered = false;
	const bool signals = std::getenv("PXP_BURIED_SIGNALS") != nullptr;
	static bool red_stop = false, passed_signal = false;
	const bool crossing_reload = std::getenv("PXP_JUNCTION_CROSSING") != nullptr;
	static bool straight_arrived = false, curved_arrived = false, front_returned = false, following_returned = false;
	if (front == nullptr) {
		for (Train *v : Train::Iterate()) {
			if (!v->IsPrimaryVehicle()) continue;
			if (v->unitnumber == 1) front = v;
			if (v->unitnumber == 2) following = v;
		}
		assert(front && following);
		SetLocalCompany(front->owner);
		_current_company = front->owner;
		_pause_mode = {};
		const std::string folder = std::getenv("PXP_DEMO_OUTPUT");
		demo_log = fopen((folder + (crossing_reload ? "/crossing-reload.log" : "/movement.log")).c_str(), "w");
		if (crossing_reload) {
			assert(_underground_reservations.Claims().contains(front->index));
			if (signals) assert(TileX(PhysicalTile(following)) == 32 && following->cur_speed == 0);
			else assert(front->vehstatus.Test(VehState::Hidden) && TileX(PhysicalTile(front)) > 48 && TileX(PhysicalTile(front->Last())) <= 48);
			entered = true;
			if (signals && _underground_reservations.Claims().contains(following->index)) {
				following_released = true;
				following_entered = following->vehstatus.Test(VehState::Hidden);
			}
		} else {
		DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(14, CROSS_Y), TRACK_X, SignalType::Path, SignalVariant::Electric,
				0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_X_NE)), "origin platform exit signal");
		if (signals) {
			const auto tile = TileXY(33,CROSS_Y);
			const int16_t z = GetTileZ(TileXY(ENTRANCE_X,CROSS_Y));
			const auto first = TileXY(51,CROSS_Y), last = TileXY(59,CROSS_Y);
			DemoRequire(CmdBuriedSignal(DoCommandFlag::Execute,last,first,z,TRACK_X,to_underlying(SignalType::PathOneWay),1,4,false,0,false,{}), "drag underground one-way semaphores");
			for (uint x=51; x<=59; ++x) {
				const auto &rail = FindBuriedTile(z,TileXY(x,CROSS_Y))->second;
				assert(HasBit(rail.signals,TRACKDIR_X_SW) == ((x-51)%4 == 0));
			}
			const auto entrance=TileXY(ENTRANCE_X,CROSS_Y), exit=TileXY(EXIT_X,CROSS_Y);
			assert(FindUndergroundConnections(entrance).exits.contains(exit));
			assert(!FindUndergroundConnections(exit).exits.contains(entrance));
			DemoRequire(CmdBuriedSignal(DoCommandFlag::Execute,last,first,z,TRACK_X,to_underlying(SignalType::Path),0,1,true,0,false,{}), "remove buried signals by dragging");
			assert(FindUndergroundConnections(exit).exits.contains(entrance));
			for (int i=0; i<2; ++i) DemoRequire(CmdBuriedSignal(DoCommandFlag::Execute, tile, tile, z, TRACK_X, to_underlying(SignalType::Path), 0, 1, false,0,false,{}), "place and turn buried path signal");
			assert(HasBit(FindBuriedTile(z,tile)->second.signals, TRACKDIR_X_SW));
			if (std::getenv("PXP_TEST_SIGNAL_STYLE")) {
				uint8_t selected = 1;
				while (selected <= _num_new_signal_styles && (!HasBit(_enabled_new_signal_styles_mask, selected) || !_new_signal_styles[selected-1].electric_mask.Test(SignalType::Path))) ++selected;
				assert(selected <= _num_new_signal_styles);
				DemoRequire(CmdBuriedSignal(DoCommandFlag::Execute, tile, tile, z, TRACK_X, to_underlying(SignalType::Path), 0, 1, false,selected,true,{}), "replace style with actual NewGRF");
				assert(FindBuriedTile(z,tile)->second.signal_styles[TRACK_X] == selected && HasBit(FindBuriedTile(z,tile)->second.signals, TRACKDIR_X_SW));
			}
		}
		DemoSignal(16, CROSS_Y);
		DemoSignal(24, CROSS_Y);
		DemoSignal(ENTRANCE_X - 2, CROSS_Y);
		for (uint y : {CROSS_Y, CROSS_Y + 8}) {
			DemoRequire(CmdBuildSingleSignal(DoCommandFlag::Execute, TileXY(EXIT_X + 3, y), TRACK_X, SignalType::Path, SignalVariant::Electric,
					0, 1, BuildSignalFlags::None, {}, 0, SignalAlongTrackdir(TRACKDIR_X_NE)), "return entrance signal");
		}
		Toggle(front);
		}
	}
	if (++ticks == 64 && !crossing_reload) {
		Toggle(following);
		const std::string folder = std::getenv("PXP_DEMO_OUTPUT");
		assert(SaveOrLoad(folder + "/junction-departure.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
	}
	const auto head = PhysicalTile(front), tail = PhysicalTile(front->Last()), second = PhysicalTile(following);
	const auto turnout = TileXY(48, CROSS_Y);
	if (front->vehstatus.Test(VehState::Hidden) && front->tile == TileXY(ENTRANCE_X,CROSS_Y) && TileX(head) >= ENTRANCE_X && TileX(head) <= EXIT_X) entered = true;
	static bool checkpoint = false;
	if (!checkpoint && !crossing_reload && entered && (signals ? (following_entered && TileX(second) == 32 && following->cur_speed == 0) : (TileX(head) > TileX(turnout) && TileX(tail) <= TileX(turnout)))) {
		checkpoint = true;
		const std::string folder = std::getenv("PXP_DEMO_OUTPUT");
		assert(SaveOrLoad(folder + "/junction-crossing.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
	}
	/* The rear of a wagon can still foul the turnout after its centre crosses the tile boundary. */
	if (entered && TileX(tail) > TileX(turnout) && front->Last()->x_pos - int(front->Last()->gcache.cached_veh_length) / 2 >= int((TileX(turnout) + 1) * TILE_SIZE)) tail_passed = true;
	if (!signals && entered && !tail_passed) assert(!_underground_reservations.Claims().contains(following->index));
	const TileIndex entrance_signal = TileXY(ENTRANCE_X - 2, CROSS_Y);
	if (entered && !following_released && HasReservedTracks(entrance_signal, TRACK_BIT_X) &&
			GetTrainForReservation(entrance_signal, TRACK_X) == following) {
		assert((signals || tail_passed) && TileX(head) < EXIT_X);
		following_released = true;
		fprintf(demo_log, "ENTRY RELEASE tick=%u front_x=%d rear_x=%d switch_end_x=%d exit_x=%d\n", ticks,
				front->x_pos, front->Last()->x_pos, int(TileX(turnout) + 1) * TILE_SIZE, EXIT_X * TILE_SIZE);
	}
	if (!following_entered && following->vehstatus.Test(VehState::Hidden) && following->tile == TileXY(ENTRANCE_X,CROSS_Y) && TileX(second) > ENTRANCE_X) {
		assert(following_released);
		following_entered = true;
	}
	if (signals && following_entered && TileX(second) == 32 && following->cur_speed == 0) red_stop = true;
	if (red_stop && TileX(second) > 33) passed_signal = true;
	straight_arrived |= front->current_order.IsType(OT_LOADING) && IsRailStation(head) && GetStationIndex(head) == GetStationIndex(TileXY(85,80));
	curved_arrived |= following->current_order.IsType(OT_LOADING) && IsRailStation(second) && GetStationIndex(second) == GetStationIndex(TileXY(85,88));
	const auto origin = GetStationIndex(TileXY(19,CROSS_Y));
	front_returned |= straight_arrived && front->current_order.IsType(OT_LOADING) && IsRailStation(head) && GetStationIndex(head) == origin;
	following_returned |= curved_arrived && following->current_order.IsType(OT_LOADING) && IsRailStation(second) && GetStationIndex(second) == origin;
	if ((ticks % 512) == 0) {
		fprintf(demo_log, "claims=%zu front_owner=%d follower_owner=%d\n", _underground_reservations.Claims().size(), _underground_reservations.Claims().contains(front->index), _underground_reservations.Claims().contains(following->index));
		fprintf(demo_log, "%u front=(%u,%u) tail=(%u,%u) following=(%u,%u) entered=%d tail_clear=%d following_entered=%d arrivals=%d/%d\n",
				ticks, TileX(head), TileY(head), TileX(tail), TileY(tail), TileX(second), TileY(second), entered, tail_passed, following_entered, straight_arrived, curved_arrived);
		fflush(demo_log);
	}
	if (front_returned && following_returned && following_entered) {
		if (signals) { fprintf(demo_log, "buried red stop=%u passed=%u\n",red_stop,passed_signal); fflush(demo_log); assert(red_stop && passed_signal); }
		fprintf(demo_log, "STRICT PASS both trains served their assigned stations and returned after turnout clearance\n");
		fclose(demo_log);
		_exit_game = true;
	}
	if (ticks >= 12000) {
		fprintf(demo_log, "FAIL outbound junction movement did not complete in 12000 ticks\n");
		fflush(demo_log);
		std::exit(3);
	}
}

static void UndergroundTick(bool solo, bool laid = false)
{
	if (HasModalProgress() || _generating_world) return;
	static Train *lead = nullptr, *follower = nullptr, *ground = nullptr;
	static bool held = false, cross = false, outbound = false;
	static uint ticks = 0, bend_count = 0;
	const bool reload = std::getenv("PXP_SERVICE_RELOAD") != nullptr;
	const std::string folder = std::getenv("PXP_DEMO_OUTPUT");
	if (lead == nullptr) {
		if (_game_mode != (reload ? GameMode::Normal : GameMode::Editor)) return;
		demo_log = fopen((folder + (reload ? "/reload.log" : "/run.log")).c_str(), "w");
		if (reload) {
			if (std::getenv("PXP_UNDERGROUND_ORDER_TEST") != nullptr) {
				uint count = 0;
				for (const Train *v : Train::Iterate()) {
					if (!v->IsPrimaryVehicle()) continue;
					std::vector<UndergroundRouteStep> route;
					const TileIndex expected = TileXY(66, v->unitnumber == 1 ? 80 : 88);
					assert(PlanUndergroundExit(v, TileXY(30,80), route) == expected && !route.empty());
					++count;
				}
				assert(count == 2);
				if (std::getenv("PXP_RESERVATION_SAVE") != nullptr) {
					const auto &claims = _underground_reservations.Claims();
					assert(claims.size() == 2);
					for (const Train *v : Train::Iterate()) {
						if (!v->IsPrimaryVehicle()) continue;
						const auto &claim = claims.at(v->index);
						std::vector<UndergroundRouteStep> planned;
						PlanUndergroundExit(v, TileXY(30,80), planned);
						assert(planned.size() == claim.route.size());
						assert(claim.first == (v->unitnumber == 1 ? 18u : 0u));
						for (size_t i = 0; i < planned.size(); ++i) {
							assert(planned[i].tile == claim.route[i].tile && planned[i].direction == claim.route[i].direction);
							assert(planned[i].entry_level == claim.route[i].entry_level && planned[i].exit_level == claim.route[i].exit_level);
						}
					}
					fprintf(demo_log, "Both train claims, cleared prefix and contested turnout restored\n");
				}
				fprintf(demo_log, "STRICT PASS both station orders retained their exits on reload\n");
				fflush(demo_log);
				_exit_game = true;
				return;
			}
			for (auto *v : Train::Iterate()) {
				if (!v->IsPrimaryVehicle()) continue;
				if (v->unitnumber == 1) lead = v;
				if (v->unitnumber == 2) follower = v;
				if (v->unitnumber == 3) ground = v;
			}
			assert(lead && follower && ground && lead->vehstatus.Test(VehState::Hidden));
			SetLocalCompany(lead->owner);
			_current_company = lead->owner;
			_pause_mode = {};
			held = cross = true;
		} else {
			Build(lead, follower, ground, false, false, true, false, laid);
			if (_exit_game) return;
		}
	}
	if (laid) assert(GetUndergroundGround(-9, TileXY(54,93)).second == -10 && GetUndergroundCorner(-9, TileXY(56,95)) == -10);
	const TileIndex tile = PhysicalTile(lead);
	static bool saved_on_grade = false;
	if (laid && !reload && !saved_on_grade && tile == TileXY(36,80) && lead->z_pos % int(TILE_HEIGHT) != 0) {
		saved_on_grade = true;
		ScrollMainWindowToTile(tile, true);
		assert(SaveOrLoad(folder + "/grade-moving.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
	}
	if (laid && TileY(tile)==80 && TileX(tile)>=37 && TileX(tile)<=41 && lead->track == TRACK_BIT_WORMHOLE) assert(lead->z_pos == (int(GetTileZ(TileXY(30,80)))-1)*int(TILE_HEIGHT));
	const TileIndex crossing = TileXY(CROSS_X, CROSS_Y);
	const TileIndex a = TileXY(ENTRANCE_X, CROSS_Y), b = TileXY(EXIT_X, CROSS_Y + 8);
	/* Measure a real rear vehicle at the bend in each direction. The
	 * observations do not control the signals or either train. */
	
	static bool watching[2]{}, cleared[2]{};
	if (laid && cross) {
		const size_t leg = outbound ? 1 : 0;
		const auto entering = outbound ? DiagDirection::NW : DiagDirection::SW;
		const auto leaving = outbound ? DiagDirection::NE : DiagDirection::SE;
		const TileIndex bend = TileXY(48,80);
		const TileIndex next = TileAddByDiagDir(bend, leaving);
		const Train *rear = lead->GetMovingBack();
		const Train *moving_front = lead->GetMovingFront();
		if (moving_front->vehstatus.Test(VehState::Hidden) && !cleared[leg]) {
			const auto choices = DiagdirReachesTrackdirs(entering);
			auto direction = INVALID_TRACKDIR;
			for (Trackdir td : SetTrackdirBitIterator(choices)) {
				if (TrackdirToExitdir(td) == leaving) direction = td;
			}
			assert(IsValidTrackdir(direction));
			const UndergroundRouteStep observed{bend, direction, 0, 0};
			if (!watching[leg]) {
				const UndergroundRouteStep after{next, DiagDirToDiagTrackdir(leaving), 0, 0};
				assert(_underground_reservations.TryReserve(lead->index, {observed, after}));
				if (!reload && leg == 0) {
					AutoRestoreBackup pause(_pause_mode, _pause_mode);
					_pause_mode.Set(PauseMode::Normal);
					assert(SaveOrLoad(folder + "/tail-claim.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
				}
				watching[leg] = true;
			}
			if (_underground_reservations.TryReserve(follower->index, {observed})) {
				assert(_underground_reservations.ReleaseThrough(follower->index, 1));
				assert(PhysicalTile(rear) == next && PhysicalTile(moving_front) != a && PhysicalTile(moving_front) != b);
				fprintf(demo_log, "Rear clear of bend on leg %zu while front underground; rear=(%d,%d) length=%u\n", leg, rear->x_pos, rear->y_pos, rear->gcache.cached_veh_length);
				cleared[leg] = true;
			}
		}
	}
	if (!held && tile == crossing) {
		assert(lead->vehstatus.Test(VehState::Hidden));
		Toggle(lead);
		if (!solo) Toggle(follower);
		Toggle(ground);
		held = true;
	}
	if (held && !cross && PhysicalTile(ground) == crossing) {
		assert(!ground->vehstatus.Test(VehState::Hidden) && lead->cur_speed == 0 && lead->track == TRACK_BIT_WORMHOLE);
		assert(GetTrainForReservation(a, TRACK_X) == lead && GetTrainForReservation(crossing, TRACK_Y) == ground);
		assert(GetSignalStateByTrackdir(TileXY(ENTRANCE_X - 2, CROSS_Y), TRACKDIR_X_SW) == SignalState::Red);
		assert(TileX(PhysicalTile(follower)) < ENTRANCE_X);
		bool overlap = false;
		for (Train *part = lead; part; part = part->Next()) overlap |= PhysicalTile(part) == crossing;
		assert(overlap);
		Toggle(lead);
		{
			AutoRestoreBackup pause(_pause_mode, _pause_mode);
			_pause_mode.Set(PauseMode::Normal);
			ScrollMainWindowToTile(crossing, true);
			assert(SaveOrLoad(folder + "/underground.sav", SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::None, false) == SaveLoadResult::Ok);
		}
		cross = true;
	}
	if (cross && !outbound && lead->vehstatus.Test(VehState::Hidden)) {
		assert(TileX(PhysicalTile(follower)) < ENTRANCE_X);
		if (tile == TileXY(48, 84)) ++bend_count;
	}
	if (tile == b && !lead->vehstatus.Test(VehState::Hidden)) {
		assert(cross && bend_count > 0 && (!laid || cleared[0]));
		outbound = true;
	}
	if (outbound && (solo ? lead->last_station_visited == GetStationIndex(TileXY(20, CROSS_Y)) && TileX(tile) < ENTRANCE_X :
			lead->last_station_visited == GetStationIndex(TileXY(94, CROSS_Y + 8)) && TileX(PhysicalTile(follower->Last())) > EXIT_X)) {
		if (laid && solo) assert(cleared[1] && _underground_reservations.Claims().empty());
		for (auto *v : {lead, follower, ground}) assert(!v->vehstatus.Test(VehState::Crashed));
		fprintf(demo_log, "STRICT PASS overlapping surface train, red signal, both underground bends, follower release or return to origin solo=%u reload=%u\n", solo, reload);
		_exit_game = true;
	}
	if (++ticks % 500 == 0) {
		fprintf(demo_log, "%u lead=(%u,%u) speed=%u track=%u follower=%u ground=%u held=%d crossed=%d out=%d orders=%u/%u\n", ticks, TileX(tile), TileY(tile), lead->cur_speed, uint(lead->track), TileX(PhysicalTile(follower)), TileY(PhysicalTile(ground)), held, cross, outbound, lead->last_station_visited.base(), follower->last_station_visited.base());
		fflush(demo_log);
	}
	if (ticks > 20000) std::exit(3);
}

} // namespace bridge_layers
