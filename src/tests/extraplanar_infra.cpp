/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../blueprint_cmd.h"
#include "../bridge.h"
#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../core/pool_func.hpp"
#include "../economy_func.h"
#include "../engine_base.h"
#include "../extraplanar_infra.h"
#include "../extraplanar_rail.h"
#include "../extraplanar_reservation.h"
#include "../gfx_type.h"
#include "../landscape_cmd.h"
#include "../map_func.h"
#include "../network/network.h"
#include "../newgrf_object.h"
#include "../object_base.h"
#include "../object_map.h"
#include "../order_base.h"
#include "../order_func.h"
#include "../pbs.h"
#include "../rail.h"
#include "../rail_cmd.h"
#include "../rail_map.h"
#include "../scope.h"
#include "../settings_type.h"
#include "../signal_func.h"
#include "../sl/extended_ver_sl.h"
#include "../sl/saveload.h"
#include "../sl/saveload_filter.h"
#include "../sl/saveload_func.h"
#include "../sl/saveload_internal.h"
#include "../station_base.h"
#include "../station_map.h"
#include "../table/strings.h"
#include "../terraform_cmd.h"
#include "../tile_map.h"
#include "../town.h"
#include "../train.h"
#include "../tunnelbridge_cmd.h"
#include "../underground_rail.h"
#include "../underground_road.h"
#include "../vehicle_func.h"

#include "../safeguards.h"

extern std::string _savegame_format;
extern SaveLoadResult LoadWithFilterChunksOnly(std::shared_ptr<LoadFilter> reader);
extern VehicleRailFlags GetMissingTrainConsistFlags(const Train *part);
extern void UpdateVehicleTileHash(Vehicle *v, bool remove);

static void SetFlatMapHeight(uint height)
{
	for (TileIndex t(0); t < Map::Size(); ++t) {
		SetTileHeight(t, height);
	}
}

TEST_CASE("ExtraplanarInfra - 3D voxel query classifies underground, surface, empty air, and bridge", "[extraplanar-infra]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		ClearExtraplanarInfra();
		_buried_tracks.clear();
		_unfinished_portals.clear();
		DeallocateMap();
	});

	SetFlatMapHeight(3);
	const TileIndex mid = TileXY(12, 10);

	/* Strictly below terrain (level 1 < z=3) without rail: UndergroundSolid, auto-excavatable. */
	const auto solid = QueryExtraplanarVoxel(1, mid);
	CHECK(solid.domain == ExtraplanarVoxelDomain::UndergroundSolid);
	CHECK(solid.infra_kind == ExtraplanarInfraKind::UndergroundCavity);
	CHECK(solid.can_build_rail);
	CHECK(solid.restricted_track_dir == DiagDirection::Invalid);
	CHECK(CanExtraplanarVoxelAcceptTrack(solid, TRACK_X));
	CHECK(CanExtraplanarVoxelAcceptTrack(solid, TRACK_UPPER));

	/* Add buried rail at level 1 -> domain becomes UndergroundTunnel. */
	_buried_tracks[{1, mid}] = ExtraplanarRailPiece{mid, 1, 0x5241494CU, TRACK_BIT_X, 0};
	const auto tunnel = QueryExtraplanarVoxel(1, mid);
	CHECK(tunnel.domain == ExtraplanarVoxelDomain::UndergroundTunnel);
	CHECK(tunnel.infra_kind == ExtraplanarInfraKind::UndergroundCavity);
	CHECK(tunnel.rail != nullptr);
	CHECK(tunnel.can_build_rail);

	/* On terrain surface (level 3 == z=3) without portal/bridgehead -> Surface, not extraplanar rail. */
	const auto ground = QueryExtraplanarVoxel(3, mid);
	CHECK(ground.domain == ExtraplanarVoxelDomain::Surface);
	CHECK(ground.infra_kind == ExtraplanarInfraKind::None);
	CHECK_FALSE(ground.can_build_rail);
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(ground, TRACK_X));

	/* Strictly above terrain (level 5 > z=3) without bridge -> AerialEmpty, rail forbidden. */
	const auto air = QueryExtraplanarVoxel(5, mid);
	CHECK(air.domain == ExtraplanarVoxelDomain::AerialEmpty);
	CHECK(air.infra_kind == ExtraplanarInfraKind::None);
	CHECK_FALSE(air.can_build_rail);
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(air, TRACK_X));

	/* Add an elevated bridge span at level 5 spanning x=10..15, y=10 (north flat, south ramp). */
	ExtraplanarBridgeSpan span{};
	span.north_end = TileXY(10, 10);
	span.south_end = TileXY(15, 10);
	span.deck_level = 5;
	span.axis = Axis::X;
	span.bridge_type = 0;
	span.owner = Owner{0};
	span.north_flat = true;
	span.south_flat = false;
	const uint32_t span_id = AddExtraplanarBridgeSpan(span);
	REQUIRE(span_id != 0);

	/* Middle deck cell allows all 6 track directions and reports bridge speed limit. */
	const auto deck = QueryExtraplanarVoxel(5, mid);
	CHECK(deck.domain == ExtraplanarVoxelDomain::AerialBridge);
	CHECK(deck.infra_kind == ExtraplanarInfraKind::BridgeDeck);
	REQUIRE(deck.infra != nullptr);
	CHECK(deck.infra->span_id == span_id);
	CHECK(deck.can_build_rail);
	CHECK(deck.restricted_track_dir == DiagDirection::Invalid);
	CHECK(deck.max_speed == GetBridgeSpec(0)->speed);
	CHECK(CanExtraplanarVoxelAcceptTrack(deck, TRACK_X));
	CHECK(CanExtraplanarVoxelAcceptTrack(deck, TRACK_Y));
	CHECK(CanExtraplanarVoxelAcceptTrack(deck, TRACK_UPPER));
	CHECK(CanExtraplanarVoxelAcceptTrack(deck, TRACK_LOWER));
	CHECK(CanExtraplanarVoxelAcceptTrack(deck, TRACK_LEFT));
	CHECK(CanExtraplanarVoxelAcceptTrack(deck, TRACK_RIGHT));
	CHECK_FALSE(ShouldExtraplanarHideVehicle(mid, 5));

	/* Flat north bridgehead: unrestricted portal, hides_vehicle == false, is_ramp == false. */
	const auto north_q = QueryExtraplanarVoxel(5, span.north_end);
	CHECK(north_q.domain == ExtraplanarVoxelDomain::AerialBridge);
	CHECK(north_q.infra_kind == ExtraplanarInfraKind::BridgeHeadFlat);
	CHECK(north_q.can_build_rail);
	CHECK(north_q.restricted_track_dir == DiagDirection::Invalid);
	REQUIRE(north_q.portal.has_value());
	CHECK(north_q.portal->kind == ExtraplanarPortalKind::BridgeHeadFlat);
	CHECK(north_q.portal->inward_dir == DiagDirection::SW);
	CHECK(north_q.portal->outward_dir == DiagDirection::NE);
	CHECK(north_q.portal->level == 5);
	CHECK(north_q.portal->surface_level == 5);
	CHECK_FALSE(north_q.portal->hides_vehicle);
	CHECK_FALSE(north_q.portal->is_ramp);
	CHECK(CanExtraplanarVoxelAcceptTrack(north_q, TRACK_X));
	CHECK(CanExtraplanarVoxelAcceptTrack(north_q, TRACK_UPPER));
	CHECK(FindExtraplanarPortalApproach(TileXY(9, 10), TRACKDIR_X_SW) == span.north_end);

	/* Sloped south bridgehead: restricted to normal inward track (TRACK_X), is_ramp == true. */
	const auto south_q = QueryExtraplanarVoxel(5, span.south_end);
	CHECK(south_q.domain == ExtraplanarVoxelDomain::AerialBridge);
	CHECK(south_q.infra_kind == ExtraplanarInfraKind::BridgeHeadRamp);
	CHECK(south_q.can_build_rail);
	CHECK(south_q.restricted_track_dir == DiagDirection::NE);
	REQUIRE(south_q.portal.has_value());
	CHECK(south_q.portal->kind == ExtraplanarPortalKind::BridgeHeadRamp);
	CHECK(south_q.portal->inward_dir == DiagDirection::NE);
	CHECK(south_q.portal->outward_dir == DiagDirection::SW);
	CHECK(south_q.portal->level == 5);
	CHECK(south_q.portal->surface_level == 4);
	CHECK_FALSE(south_q.portal->hides_vehicle);
	CHECK(south_q.portal->is_ramp);
	CHECK(CanExtraplanarVoxelAcceptTrack(south_q, TRACK_X));
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(south_q, TRACK_Y));
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(south_q, TRACK_UPPER));
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(south_q, TRACK_LOWER));

	/* Ramp portal step checks entry/exit elevation transition cleanly. */
	const auto ramp_in = GetExtraplanarPortalStep(span.south_end);
	REQUIRE(ramp_in.has_value());
	CHECK(ramp_in->entry_level == 4);
	CHECK(ramp_in->exit_level == 5);
	CHECK(IsExtraplanarPortal(*ramp_in));
	CHECK_FALSE(IsExtraplanarPortalExit(*ramp_in));

	const ExtraplanarRouteStep ramp_out{span.south_end, TRACKDIR_X_SW, 5, 4};
	CHECK(IsExtraplanarPortal(ramp_out));
	CHECK(IsExtraplanarPortalExit(ramp_out));

	/* Removing the span restores AerialEmpty and removes bridgeheads cleanly. */
	REQUIRE(RemoveExtraplanarBridgeSpan(span_id));
	CHECK(QueryExtraplanarVoxel(5, mid).domain == ExtraplanarVoxelDomain::AerialEmpty);
	CHECK_FALSE(HasExtraplanarPortal(span.north_end));
	CHECK_FALSE(HasExtraplanarPortal(span.south_end));
	CHECK_FALSE(HasAnyExtraplanarPortals());
}

TEST_CASE("ExtraplanarInfra - stacked multi-level bridges and bridge piece table", "[extraplanar-infra]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		ClearExtraplanarInfra();
		_buried_tracks.clear();
		_unfinished_portals.clear();
		DeallocateMap();
	});

	SetFlatMapHeight(2);

	/* Lower bridge along X at level 4: x=8..14, y=10 (5 middle tiles). */
	ExtraplanarBridgeSpan lower{};
	lower.north_end = TileXY(8, 10);
	lower.south_end = TileXY(14, 10);
	lower.deck_level = 4;
	lower.axis = Axis::X;
	lower.bridge_type = 0;
	lower.owner = Owner{0};
	lower.north_flat = true;
	lower.south_flat = true;
	const uint32_t lower_id = AddExtraplanarBridgeSpan(lower);
	REQUIRE(lower_id != 0);

	/* Upper crossing bridge along Y at level 6: x=11, y=7..13 (crosses lower bridge at (11,10)!). */
	ExtraplanarBridgeSpan upper{};
	upper.north_end = TileXY(11, 7);
	upper.south_end = TileXY(11, 13);
	upper.deck_level = 6;
	upper.axis = Axis::Y;
	upper.bridge_type = 1;
	upper.owner = Owner{0};
	upper.north_flat = true;
	upper.south_flat = true;
	const uint32_t upper_id = AddExtraplanarBridgeSpan(upper);
	REQUIRE(upper_id != 0);

	/* Duplicate span at the exact same level & tile must be rejected. */
	ExtraplanarBridgeSpan conflict = upper;
	conflict.deck_level = 4;
	conflict.north_end = TileXY(11, 8);
	conflict.south_end = TileXY(11, 12);
	CHECK(AddExtraplanarBridgeSpan(conflict) == 0);

	/* Verify stacked crossing at (11, 10): level 4 -> lower X bridge, level 5 -> empty air, level 6 -> upper Y bridge. */
	const TileIndex cross = TileXY(11, 10);
	const auto q4 = QueryExtraplanarVoxel(4, cross);
	const auto q5 = QueryExtraplanarVoxel(5, cross);
	const auto q6 = QueryExtraplanarVoxel(6, cross);
	CHECK(q4.domain == ExtraplanarVoxelDomain::AerialBridge);
	REQUIRE(q4.infra != nullptr);
	CHECK(q4.infra->span_id == lower_id);
	CHECK(q4.infra->bridge_axis == Axis::X);
	CHECK(q5.domain == ExtraplanarVoxelDomain::AerialEmpty);
	CHECK(q6.domain == ExtraplanarVoxelDomain::AerialBridge);
	REQUIRE(q6.infra != nullptr);
	CHECK(q6.infra->span_id == upper_id);
	CHECK(q6.infra->bridge_axis == Axis::Y);

	/* Verify vanilla BridgePieces sequence for 5 middle tiles: NORTH, INNER_NORTH, MIDDLE_EVEN, INNER_SOUTH, SOUTH. */
	CHECK(FindExtraplanarInfraCell(4, TileXY(8, 10))->bridge_piece == BRIDGE_PIECE_HEAD);
	CHECK(FindExtraplanarInfraCell(4, TileXY(9, 10))->bridge_piece == BRIDGE_PIECE_NORTH);
	CHECK(FindExtraplanarInfraCell(4, TileXY(10, 10))->bridge_piece == BRIDGE_PIECE_INNER_NORTH);
	CHECK(FindExtraplanarInfraCell(4, TileXY(11, 10))->bridge_piece == BRIDGE_PIECE_MIDDLE_EVEN);
	CHECK(FindExtraplanarInfraCell(4, TileXY(12, 10))->bridge_piece == BRIDGE_PIECE_INNER_SOUTH);
	CHECK(FindExtraplanarInfraCell(4, TileXY(13, 10))->bridge_piece == BRIDGE_PIECE_SOUTH);
	CHECK(FindExtraplanarInfraCell(4, TileXY(14, 10))->bridge_piece == BRIDGE_PIECE_HEAD);

	/* Removing lower bridge leaves upper bridge completely intact. */
	REQUIRE(RemoveExtraplanarBridgeSpan(lower_id));
	CHECK(QueryExtraplanarVoxel(4, cross).domain == ExtraplanarVoxelDomain::AerialEmpty);
	CHECK(QueryExtraplanarVoxel(6, cross).domain == ExtraplanarVoxelDomain::AerialBridge);
}

TEST_CASE("ExtraplanarInfra - tunnel portal enforces normal track restriction", "[extraplanar-infra]")
{
	AllocateMap(64, 64);
	auto cleanup = scope_guard([] {
		ClearExtraplanarInfra();
		_buried_tracks.clear();
		_unfinished_portals.clear();
		DeallocateMap();
	});

	/* Build a SW-facing inclined slope at (10, 10) at z=2 (N/E=2, S/W=3 -> SLOPE_SW -> inward NE). */
	SetFlatMapHeight(2);
	SetTileHeight(TileXY(10, 11), 3);
	SetTileHeight(TileXY(11, 11), 3);
	const TileIndex mouth = TileXY(10, 10);
	const auto slope = GetTileSlope(mouth);
	const auto inward = GetInclinedSlopeDirection(slope);
	REQUIRE(inward != DiagDirection::Invalid);

	_unfinished_portals[mouth] = 0x5241494CU;

	const auto q = QueryExtraplanarVoxel(2, mouth);
	CHECK(q.domain == ExtraplanarVoxelDomain::Surface);
	CHECK(q.infra_kind == ExtraplanarInfraKind::TunnelPortal);
	CHECK(q.can_build_rail);
	CHECK(q.restricted_track_dir == inward);
	REQUIRE(q.portal.has_value());
	CHECK(q.portal->kind == ExtraplanarPortalKind::UndergroundTunnel);
	CHECK(q.portal->hides_vehicle);
	CHECK(CanExtraplanarVoxelAcceptTrack(q, DiagDirToDiagTrack(inward)));
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(q, TRACK_UPPER));
	CHECK_FALSE(CanExtraplanarVoxelAcceptTrack(q, TRACK_LOWER));
}

namespace {

class ExtraplanarBridgeE2EFixture {
protected:
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<CompanyID> current{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<CompanyID> local{_local_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint8_t> max_height{_settings_game.construction.map_height_limit, 15};
	AutoRestoreBackup<bool> slopes{_settings_game.construction.build_on_slopes, true};
	AutoRestoreBackup<uint8_t> max_bridge_height{_settings_game.construction.max_bridge_height, 16};
	AutoRestoreBackup<uint16_t> max_bridge_length{_settings_game.construction.max_bridge_length, 32};
	AutoRestoreBackup<uint8_t> length_limit{_settings_game.vehicle.max_train_length, uint8_t{8}};
	AutoRestoreBackup<uint8_t> backoff{_settings_game.pf.path_backoff_interval, 20};
	AutoRestoreBackup<uint8_t> pbs_wait{_settings_game.pf.wait_for_pbs_path, 20};
	AutoRestoreBackup<bool> forbid_90{_settings_game.pf.forbid_90_deg, true};
	AutoRestoreBackup<bool> reserve_paths{_settings_game.pf.reserve_paths, true};
	AutoRestoreBackup<AccelerationModel> accel_model{_settings_game.vehicle.train_acceleration_model, AccelerationModel::Realistic};
	AutoRestoreBackup<uint8_t> braking_model{_settings_game.vehicle.train_braking_model, TBM_REALISTIC};
	AutoRestoreBackup<uint8_t> acc_braking{_settings_game.vehicle.train_acc_braking_percent, 100};
	AutoRestoreBackup<uint8_t> slope_steepness{_settings_game.vehicle.train_slope_steepness, 3};
	AutoRestoreBackup<uint32_t> yapf_nodes{_settings_game.pf.yapf.max_search_nodes, 10000};
	AutoRestoreBackup<BridgeSpec> bridge_spec_0{_bridge[0], AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<RailTypes> rail_direct{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->compatible_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_power{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->powered_railtypes, RailTypes{RAILTYPE_RAIL}};
	AutoRestoreBackup<RailTypes> rail_compat{const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL))->indirect_compatible_railtypes, RailTypes{RAILTYPE_RAIL}};

	Company *company = nullptr;
	Engine *engine = nullptr;

	ExtraplanarBridgeE2EFixture()
	{
		REQUIRE(Company::GetNumItems() == 0);
		REQUIRE(Station::GetNumItems() == 0);
		REQUIRE(Vehicle::GetNumItems() == 0);
		REQUIRE(Engine::GetNumItems() == 0);

		ResetVehicleHash();
		AllocateMap(64, 64);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		auto *rti = const_cast<RailTypeInfo *>(GetRailTypeInfo(RAILTYPE_RAIL));
		rti->compatible_railtypes = RailTypes{RAILTYPE_RAIL};
		rti->powered_railtypes = RailTypes{RAILTYPE_RAIL};
		rti->indirect_compatible_railtypes = RailTypes{RAILTYPE_RAIL};
		if (ObjectSpec::Count() == 0) ResetObjects();
		ResetBridges();
		ClearBlueprintUndoStack();
		ClearExtraplanarInfra();
		_buried_tracks.clear();
		_buried_roads.clear();
		_underground_corners.clear();
		_unfinished_portals.clear();
		_underground_reservations = {};

		company = Company::Create();
		_current_company = _local_company = company->index;
		company->money = 100000000;
		company->clear_limit = 64U << 16;
		company->terraform_limit = 64U << 16;
		company->avail_railtypes.Set(RAILTYPE_RAIL);

		_bridge[0].avail_year = CalTime::MIN_YEAR;
		_bridge[0].min_length = 1;
		_bridge[0].max_length = 32;
		_bridge[0].speed = 32;
		_bridge[0].price = 80;
		ClrBit(_bridge[0].ctrl_flags, BSCF_INVALID_PILLAR_FLAGS);

		engine = Engine::Create(VehicleType::Train, 0);
	}

	~ExtraplanarBridgeE2EFixture()
	{
		PoolBase::Clean(PoolType::Normal);
		ResetVehicleHash();
		ClearOrderDestinationRefcountMap();
		ClearBlueprintUndoStack();
		ClearExtraplanarInfra();
		_buried_tracks.clear();
		_buried_roads.clear();
		_underground_corners.clear();
		_unfinished_portals.clear();
		_underground_reservations = {};
		DeallocateMap();
	}

	Station *BuildSurfaceStation(TileIndex tile)
	{
		Station *st = Station::Create(tile);
		st->owner = _current_company;
		st->facilities = {StationFacility::Train};
		st->train_station = TileArea(tile, 1, 1);
		st->rect.BeforeAddTile(tile, StationRect::ADD_FORCE);
		MakeRailStation(tile, _current_company, st->index, Axis::X, 0, RAILTYPE_RAIL);
		return st;
	}

	Train *SpawnTrain(uint x, uint y, int z_level, StationID destination, uint16_t max_speed = 120)
	{
		Train *v = Train::Create();
		v->SetEngine();
		v->SetFrontEngine();
		v->owner = _current_company;
		v->engine_type = engine->index;
		v->track = TRACK_BIT_X;
		v->direction = Direction::SW;
		v->compatible_railtypes.Set(RAILTYPE_RAIL);
		v->railtypes.Set(RAILTYPE_RAIL);
		v->tile = TileXY(x, y);
		v->x_pos = static_cast<int>(x * TILE_SIZE + TILE_SIZE / 2);
		v->y_pos = static_cast<int>(y * TILE_SIZE + TILE_SIZE / 2);
		v->z_pos = z_level * int(TILE_HEIGHT);
		v->vcache.cached_max_speed = max_speed;
		v->gcache.cached_max_track_speed = max_speed;
		v->tcache.cached_max_curve_speed = max_speed;
		v->gcache.cached_veh_length = VEHICLE_LENGTH;
		v->gcache.cached_total_length = VEHICLE_LENGTH;
		v->gcache.cached_power = 2000;
		v->gcache.cached_weight = 40;
		v->gcache.cached_max_te = 40000;
		v->tcache.cached_veh_weight = 40;
		v->UpdateAcceleration();
		UpdateVehicleTileHash(v, false);

		Order order{};
		order.MakeGoToStation(destination);
		order.SetStopLocation(OrderStopLocation::FarEnd);
		v->orders = OrderList::Create(Order(order), v);
		v->primary_order = v->orders->index;
		v->current_order = order;
		v->dest_tile = Station::Get(destination)->xy;
		REQUIRE(TryReserveRailTrack(v->tile, TRACK_X));
		return v;
	}
};

} /* namespace */

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - CmdBuriedTrack and CmdBuriedSignal enforce Infra constraints and billing", "[extraplanar-infra][extraplanar-bridge]")
{
	SetFlatMapHeight(3);

	/* Elevated bridge at deck_level=4 over z=3 terrain: north flat head, south ramp head. */
	ExtraplanarBridgeSpan span{};
	span.north_end = TileXY(10, 10);
	span.south_end = TileXY(15, 10);
	span.deck_level = 4;
	span.axis = Axis::X;
	span.bridge_type = 0;
	span.owner = _current_company;
	span.north_flat = true;
	span.south_flat = false;
	const uint32_t span_id = AddExtraplanarBridgeSpan(span);
	REQUIRE(span_id != 0);

	/* Unsupported empty air rejects rail construction. */
	const TileIndex empty_air = TileXY(12, 12);
	CHECK(CmdBuriedTrack(DoCommandFlag::Execute, empty_air, empty_air, RAILTYPE_RAIL, TRACK_X, 4, false).Failed());

	/* BridgeDeck accepts all 6 tracks (mid-bridge junctions/crossovers) with rail-only billing (no tunnel excavation). */
	const TileIndex deck = TileXY(12, 10);
	const auto deck_x = CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_X, 4, false);
	REQUIRE(deck_x.Succeeded());
	CHECK(deck_x.GetCost() == RailBuildCost(RAILTYPE_RAIL));
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_RIGHT, 4, false).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_Y, 4, false).Succeeded());

	/* BridgeHeadFlat accepts both straight and diagonal tracks. */
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, span.north_end, span.north_end, RAILTYPE_RAIL, TRACK_X, 4, false).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, span.north_end, span.north_end, RAILTYPE_RAIL, TRACK_UPPER, 4, false).Succeeded());

	/* BridgeHeadRamp accepts only normal inward track (TRACK_X) and rejects diagonal/perpendicular tracks. */
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, span.south_end, span.south_end, RAILTYPE_RAIL, TRACK_X, 4, false).Succeeded());
	CHECK(CmdBuriedTrack(DoCommandFlag::Execute, span.south_end, span.south_end, RAILTYPE_RAIL, TRACK_UPPER, 4, false).GetErrorMessage() == STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);
	CHECK(CmdBuriedTrack(DoCommandFlag::Execute, span.south_end, span.south_end, RAILTYPE_RAIL, TRACK_Y, 4, false).GetErrorMessage() == STR_ERROR_LAND_SLOPED_IN_WRONG_DIRECTION);

	/* PBS signal allowed on BridgeDeck (place, cycle/flip, remove) and rejected on BridgeHeadRamp. */
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, deck, deck, 4, TRACK_X, to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).Succeeded());
	const uint16_t sig_before = GetExtraplanarRailPieceExact(4, deck)->signals;
	CHECK(sig_before != 0);
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, deck, deck, 4, TRACK_X, to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).Succeeded());
	CHECK(GetExtraplanarRailPieceExact(4, deck)->signals != sig_before);
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, deck, deck, 4, TRACK_X, to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, true, 0, false, {}).Succeeded());
	CHECK(GetExtraplanarRailPieceExact(4, deck)->signals == 0);
	CHECK(CmdBuriedSignal(DoCommandFlag::Execute, span.south_end, span.south_end, 4, TRACK_X, to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).GetErrorMessage() == STR_ERROR_CAN_T_BUILD_SIGNALS_HERE);

	/* Removing all rails from BridgeDeck leaves Infra shell intact and charges clear-rail only (no clear-tunnel). */
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_RIGHT, 4, true).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_Y, 4, true).Succeeded());
	const auto clear_last = CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_X, 4, true);
	REQUIRE(clear_last.Succeeded());
	CHECK(clear_last.GetCost() == _price[Price::ClearRail]);
	CHECK(GetExtraplanarRailPieceExact(4, deck) == nullptr);
	CHECK(FindExtraplanarInfraCell(4, deck) != nullptr);
	CHECK(FindExtraplanarInfraCell(4, deck)->span_id == span_id);
}

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - E2E train crosses parallel bridges via mid-bridge crossover with speed cap", "[extraplanar-infra][extraplanar-bridge]")
{
	/* Valley at x=11..16 (z=1) flanked by embankments at z=3. */
	SetFlatMapHeight(3);
	for (uint x = 11; x <= 16; ++x) {
		for (uint y = 8; y <= 14; ++y) {
			SetTileHeight(TileXY(x, y), 1);
		}
	}

	/* Two parallel elevated bridges at deck_level=3, bridge speed cap = 32 km/h. */
	ExtraplanarBridgeSpan span_a{};
	span_a.north_end = TileXY(10, 10);
	span_a.south_end = TileXY(17, 10);
	span_a.deck_level = 3;
	span_a.axis = Axis::X;
	span_a.bridge_type = 0;
	span_a.owner = _current_company;
	span_a.north_flat = true;
	span_a.south_flat = true;
	REQUIRE(AddExtraplanarBridgeSpan(span_a) != 0);

	ExtraplanarBridgeSpan span_b = span_a;
	span_b.north_end = TileXY(10, 11);
	span_b.south_end = TileXY(17, 11);
	REQUIRE(AddExtraplanarBridgeSpan(span_b) != 0);

	/* Surface approach on y=10 (x=6..9), surface exit ONLY on y=11 (x=18..21) -> forces mid-bridge crossover! */
	for (uint x = 6; x <= 9; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x = 18; x <= 21; ++x) MakeRailNormal(TileXY(x, 11), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	Station *dest = BuildSurfaceStation(TileXY(21, 11));

	/* Aerial bridge tracks via CmdBuriedTrack:
	 * Bridge A: (10,10)..(12,10) TRACK_X, then crossover (13,10) TRACK_RIGHT -> (13,11) TRACK_LEFT,
	 * Bridge B: (14,11)..(17,11) TRACK_X, plus mid-bridge PBS signal at (15,11). */
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(12, 10), TileXY(10, 10), RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(13, 10), TileXY(13, 10), RAILTYPE_RAIL, TRACK_RIGHT, 3, false).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(13, 11), TileXY(13, 11), RAILTYPE_RAIL, TRACK_LEFT, 3, false).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(17, 11), TileXY(14, 11), RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, TileXY(15, 11), TileXY(15, 11), 3, TRACK_X,
			to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).Succeeded());

	Train *train = SpawnTrain(7, 10, 3, dest->index, 120);
	bool visited_crossover_a = false;
	bool visited_crossover_b = false;
	bool visited_bridge_signal = false;
	bool saw_bridge_speed_cap = false;
	bool ever_hidden = false;

	for (int tick = 0; tick < 1500 && train->last_station_visited != dest->index; ++tick) {
		REQUIRE(train->Tick());
		CHECK(GetMissingTrainConsistFlags(train) == VehicleRailFlags{});
		if (train->vehstatus.Test(VehState::Hidden)) ever_hidden = true;
		if (IsTrainOnExtraplanarRail(train)) {
			CHECK(train->z_pos == 3 * int(TILE_HEIGHT));
			const TileIndex pos = TileVirtXY(train->x_pos, train->y_pos);
			if (pos == TileXY(13, 10)) visited_crossover_a = true;
			if (pos == TileXY(13, 11)) visited_crossover_b = true;
			if (pos == TileXY(15, 11)) visited_bridge_signal = true;
			if (train->GetCurrentMaxSpeed() <= 32) saw_bridge_speed_cap = true;
			CHECK(train->GetCurrentMaxSpeed() <= 32);
		}
	}

	CHECK_FALSE(ever_hidden);
	CHECK(visited_crossover_a);
	CHECK(visited_crossover_b);
	CHECK(visited_bridge_signal);
	CHECK(saw_bridge_speed_cap);
	CHECK(train->last_station_visited == dest->index);
	CHECK(_underground_reservations.Claims().empty());
}

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - E2E train climbs and descends sloped BridgeHeadRamp", "[extraplanar-infra][extraplanar-bridge]")
{
	SetFlatMapHeight(2);

	/* Elevated bridge at deck_level=3 over flat z=2 terrain: both ends are sloped ramps (2 <-> 3). */
	ExtraplanarBridgeSpan span{};
	span.north_end = TileXY(10, 10);
	span.south_end = TileXY(15, 10);
	span.deck_level = 3;
	span.axis = Axis::X;
	span.bridge_type = 0;
	span.owner = _current_company;
	span.north_flat = false;
	span.south_flat = false;
	REQUIRE(AddExtraplanarBridgeSpan(span) != 0);

	for (uint x = 6; x <= 9; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x = 16; x <= 19; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	Station *dest = BuildSurfaceStation(TileXY(19, 10));

	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(15, 10), TileXY(10, 10), RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());

	Train *train = SpawnTrain(7, 10, 2, dest->index, 120);
	bool saw_ramp_climb_mid_z = false;
	bool saw_deck_z = false;
	bool saw_ramp_descent_mid_z = false;
	bool ever_hidden = false;

	for (int tick = 0; tick < 1500 && train->last_station_visited != dest->index; ++tick) {
		REQUIRE(train->Tick());
		CHECK(GetMissingTrainConsistFlags(train) == VehicleRailFlags{});
		if (train->vehstatus.Test(VehState::Hidden)) ever_hidden = true;
		if (IsTrainOnExtraplanarRail(train)) {
			const TileIndex pos = TileVirtXY(train->x_pos, train->y_pos);
			if (pos == span.north_end && train->z_pos > 2 * int(TILE_HEIGHT) && train->z_pos < 3 * int(TILE_HEIGHT)) {
				saw_ramp_climb_mid_z = true;
			}
			if (pos == TileXY(12, 10) && train->z_pos == 3 * int(TILE_HEIGHT)) {
				saw_deck_z = true;
			}
			if (pos == span.south_end && train->z_pos > 2 * int(TILE_HEIGHT) && train->z_pos < 3 * int(TILE_HEIGHT)) {
				saw_ramp_descent_mid_z = true;
			}
		}
	}

	CHECK_FALSE(ever_hidden);
	CHECK(saw_ramp_climb_mid_z);
	CHECK(saw_deck_z);
	CHECK(saw_ramp_descent_mid_z);
	CHECK(train->last_station_visited == dest->index);
	CHECK(train->z_pos == 2 * int(TILE_HEIGHT));
	CHECK(_underground_reservations.Claims().empty());
}

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - mid-bridge PBS signal separates two trains on elevated bridge", "[extraplanar-infra][extraplanar-bridge]")
{
	SetFlatMapHeight(2);
	_bridge[0].speed = 120;

	/* Long bridge (10,10)..(18,10) at deck_level=3 with ramp heads and two mid-bridge PBS signals. */
	ExtraplanarBridgeSpan span{};
	span.north_end = TileXY(10, 10);
	span.south_end = TileXY(18, 10);
	span.deck_level = 3;
	span.axis = Axis::X;
	span.bridge_type = 0;
	span.owner = _current_company;
	span.north_flat = false;
	span.south_flat = false;
	REQUIRE(AddExtraplanarBridgeSpan(span) != 0);

	for (uint x = 5; x <= 9; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	for (uint x = 19; x <= 26; ++x) MakeRailNormal(TileXY(x, 10), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	/* Surface PBS signal at (7,10) facing SW between follower (6,10) and leader (8,10),
	 * plus a surface PBS signal at (9,10) facing SW right before the bridgehead. */
	for (uint sx : {7u, 9u}) {
		const TileIndex st = TileXY(sx, 10);
		SB(_m[st].m5, 6, 2, to_underlying(RailTileType::Signals));
		SetPresentSignals(st, SignalAlongTrackdir(TRACKDIR_X_SW));
		SetSignalType(st, TRACK_X, SignalType::Path);
		SetSignalStates(st, 0);
	}
	/* Two-track station far end so leader clears the bridge onto its own branch. */
	MakeRailNormal(TileXY(22, 10), _current_company, TRACK_BIT_X | TRACK_BIT_RIGHT, RAILTYPE_RAIL);
	MakeRailNormal(TileXY(22, 11), _current_company, TRACK_BIT_LEFT, RAILTYPE_RAIL);
	for (uint x = 23; x <= 26; ++x) MakeRailNormal(TileXY(x, 11), _current_company, TRACK_BIT_X, RAILTYPE_RAIL);
	Station *dest_a = BuildSurfaceStation(TileXY(26, 10));
	Station *dest_b = BuildSurfaceStation(TileXY(26, 11));

	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(18, 10), TileXY(10, 10), RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());
	/* Click twice to orient each mid-bridge PBS signal facing SW (travel direction). */
	for (uint sx : {13u, 16u}) {
		const TileIndex sig_tile = TileXY(sx, 10);
		REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, sig_tile, sig_tile, 3, TRACK_X,
				to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).Succeeded());
		REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, sig_tile, sig_tile, 3, TRACK_X,
				to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).Succeeded());
		REQUIRE(HasBit(GetExtraplanarRailPieceExact(3, sig_tile)->signals, TRACKDIR_X_SW));
	}

	/* Slow leader ahead, fast follower behind. */
	Train *leader = SpawnTrain(8, 10, 2, dest_a->index, 24);
	Train *follower = SpawnTrain(6, 10, 2, dest_b->index, 120);

	bool both_on_bridge_concurrently = false;
	for (int tick = 0; tick < 2500 && (leader->last_station_visited != dest_a->index || follower->last_station_visited != dest_b->index); ++tick) {
		REQUIRE(leader->Tick());
		REQUIRE(follower->Tick());
		CHECK_FALSE(leader->vehstatus.Test(VehState::Crashed));
		CHECK_FALSE(follower->vehstatus.Test(VehState::Crashed));
		CHECK(GetMissingTrainConsistFlags(leader) == VehicleRailFlags{});
		CHECK(GetMissingTrainConsistFlags(follower) == VehicleRailFlags{});
		if (IsTrainOnExtraplanarRail(leader) && IsTrainOnExtraplanarRail(follower)) {
			both_on_bridge_concurrently = true;
			CHECK(leader->x_pos > follower->x_pos);
		}
	}

	INFO("leader=(" << leader->x_pos << "," << leader->y_pos << "," << leader->z_pos << ") speed=" << leader->cur_speed
			<< " visited=" << leader->last_station_visited.base()
			<< " follower=(" << follower->x_pos << "," << follower->y_pos << "," << follower->z_pos << ") speed=" << follower->cur_speed
			<< " visited=" << follower->last_station_visited.base()
			<< " claims=" << _underground_reservations.Claims().size());
	CHECK(both_on_bridge_concurrently);
	CHECK(leader->last_station_visited == dest_a->index);
	CHECK(follower->last_station_visited == dest_b->index);
	CHECK(_underground_reservations.Claims().empty());
}

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - CmdBuildExtraplanarBridge and CmdRemoveExtraplanarBridge enforce occupancy, stacking, and track separation", "[extraplanar-infra][extraplanar-bridge]")
{
	/* Valid stepped valley: z=2 across y=9..14, stepped to z=3 at y=8 and y=15, and z=4 at y<=7 and y>=16. */
	SetFlatMapHeight(2);
	for (uint x = 0; x < Map::SizeX(); ++x) {
		for (uint y = 0; y <= 7; ++y) SetTileHeight(TileXY(x, y), 4);
		SetTileHeight(TileXY(x, 8), 3);
		SetTileHeight(TileXY(x, 15), 3);
		for (uint y = 16; y < Map::SizeY(); ++y) SetTileHeight(TileXY(x, y), 4);
	}

	/* Lower ramp-head bridge along X at deck_level=3: (10,11)..(17,11). */
	const TileIndex low_n = TileXY(10, 11);
	const TileIndex low_s = TileXY(17, 11);
	const auto build_low = CmdBuildExtraplanarBridge(DoCommandFlag::Execute, low_s, low_n, 0, INT16_MIN);
	REQUIRE(build_low.Succeeded());
	CHECK(IsTileType(low_n, TileType::Object));
	CHECK(IsObjectType(low_n, OBJECT_OWNED_LAND));
	CHECK(IsTileType(low_s, TileType::Object));
	CHECK(IsObjectType(low_s, OBJECT_OWNED_LAND));
	const auto *low_head = FindExtraplanarBridgeHead(low_n);
	REQUIRE(low_head != nullptr);
	CHECK(low_head->level == 3);
	CHECK(low_head->kind == ExtraplanarInfraKind::BridgeHeadRamp);
	/* Empty bridge shell has no track yet. */
	CHECK(GetExtraplanarRailPieceExact(3, TileXY(13, 11)) == nullptr);

	/* Bridgehead tile rejects terraforming and accidental auto-clear. */
	CHECK(CmdTerraformLand(DoCommandFlag::Execute, low_n, SLOPE_N, true).Failed());
	CHECK(Command<Commands::LandscapeClear>::Do(DoCommandFlag::Auto, low_n).GetErrorMessage() == STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);

	/* Same-level crossing bridge along Y at deck_level=3 must be rejected. */
	CHECK(CmdBuildExtraplanarBridge(DoCommandFlag::Execute, TileXY(13, 13), TileXY(13, 9), 0, INT16_MIN).GetErrorMessage() == STR_ERROR_MUST_DEMOLISH_BRIDGE_FIRST);

	/* Upper stacked crossing bridge along Y at deck_level=5: (13,6)..(13,17) over the lower bridge at (13,11) succeeds! */
	const TileIndex high_n = TileXY(13, 6);
	const TileIndex high_s = TileXY(13, 17);
	const auto build_high = CmdBuildExtraplanarBridge(DoCommandFlag::Execute, high_s, high_n, 0, INT16_MIN);
	REQUIRE(build_high.Succeeded());
	CHECK(QueryExtraplanarVoxel(3, TileXY(13, 11)).domain == ExtraplanarVoxelDomain::AerialBridge);
	CHECK(QueryExtraplanarVoxel(5, TileXY(13, 11)).domain == ExtraplanarVoxelDomain::AerialBridge);

	/* Lay track on lower bridge deck; bridge demolition must be refused until track is removed! */
	const TileIndex deck = TileXY(13, 11);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());
	CHECK(CmdRemoveExtraplanarBridge(DoCommandFlag::Execute, deck, 3).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);
	CHECK(Command<Commands::LandscapeClear>::Do(DoCommandFlag::Execute, low_n).GetErrorMessage() == STR_ERROR_MUST_REMOVE_RAILROAD_TRACK);

	/* Removing the track allows demolishing via LandscapeClear on either bridgehead, cleaning both ends and Infra. */
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_X, 3, true).Succeeded());
	REQUIRE(Command<Commands::LandscapeClear>::Do(DoCommandFlag::Execute, low_n).Succeeded());
	CHECK(FindExtraplanarBridgeHead(low_n) == nullptr);
	CHECK(FindExtraplanarBridgeHead(low_s) == nullptr);
	CHECK(IsTileType(low_n, TileType::Clear));
	CHECK(IsTileType(low_s, TileType::Clear));
	CHECK(QueryExtraplanarVoxel(3, deck).domain == ExtraplanarVoxelDomain::AerialEmpty);
	/* Upper stacked bridge remains completely untouched. */
	CHECK(QueryExtraplanarVoxel(5, deck).domain == ExtraplanarVoxelDomain::AerialBridge);

	/* Bankruptcy demolition cleans both tracks and bridge shell without leaving floating rails. */
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, deck, deck, RAILTYPE_RAIL, TRACK_Y, 5, false).Succeeded());
	REQUIRE(CmdRemoveExtraplanarBridge(DoCommandFlags{DoCommandFlag::Execute, DoCommandFlag::Bankrupt}, high_n, INT16_MIN).Succeeded());
	CHECK(GetExtraplanarRailPieceExact(5, deck) == nullptr);
	CHECK(QueryExtraplanarVoxel(5, deck).domain == ExtraplanarVoxelDomain::AerialEmpty);
	CHECK(IsTileType(high_n, TileType::Clear));
	CHECK(IsTileType(high_s, TileType::Clear));
	CHECK(_extraplanar_bridge_spans.empty());
}

namespace {

struct MemorySaveFilter : SaveFilter {
	std::vector<uint8_t> bytes;
	MemorySaveFilter() : SaveFilter(nullptr) {}
	void Write(const uint8_t *data, size_t size) override
	{
		this->bytes.insert(this->bytes.end(), data, data + size);
	}
};

struct MemoryLoadFilter : LoadFilter {
	const std::vector<uint8_t> &bytes;
	size_t pos = 0;
	explicit MemoryLoadFilter(const std::vector<uint8_t> &bytes) : LoadFilter(nullptr), bytes(bytes) {}
	size_t Read(uint8_t *buf, size_t len) override
	{
		const size_t avail = std::min(len, this->bytes.size() - this->pos);
		if (avail > 0) {
			std::memcpy(buf, this->bytes.data() + this->pos, avail);
			this->pos += avail;
		}
		return avail;
	}
	void Reset() override { this->pos = 0; }
};

} /* namespace */

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - EBRG saveload chunk round-trips spans, tracks, and stays absent when unused", "[extraplanar-infra][extraplanar-bridge][saveload]")
{
	SetFlatMapHeight(2);
	AutoRestoreBackup format(_savegame_format, std::string{"none"});
	AutoRestoreBackup cursor(_cursor.sprites, std::vector<CursorSprite>{{0, 0, 0, 0}});

	/* 1. Save with zero extraplanar bridges -> XSLFI_EXTRAPLANAR_BRIDGES must stay 0 and EBRG chunk must be omitted. */
	{
		auto empty_snap = std::make_shared<MemorySaveFilter>();
		REQUIRE(SaveWithFilter(empty_snap, false, SMF_NONE) == SaveLoadResult::Ok);
		CHECK(_sl_xv_feature_versions[XSLFI_EXTRAPLANAR_BRIDGES] == 0);
		const std::string tag = "EBRG";
		CHECK(std::search(empty_snap->bytes.begin(), empty_snap->bytes.end(), tag.begin(), tag.end()) == empty_snap->bytes.end());
	}

	/* 2. Build an extraplanar bridge with tracks and a mid-bridge PBS signal, then save and reload! */
	const TileIndex north = TileXY(10, 10);
	const TileIndex south = TileXY(15, 10);
	REQUIRE(CmdBuildExtraplanarBridge(DoCommandFlag::Execute, south, north, 0, INT16_MIN).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, south, north, RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, TileXY(12, 10), TileXY(12, 10), RAILTYPE_RAIL, TRACK_RIGHT, 3, false).Succeeded());
	REQUIRE(CmdBuriedSignal(DoCommandFlag::Execute, TileXY(13, 10), TileXY(13, 10), 3, TRACK_X,
			to_underlying(SignalType::Path), to_underlying(SignalVariant::Electric), 1, false, 0, false, {}).Succeeded());

	const auto saved_spans = _extraplanar_bridge_spans;
	REQUIRE(saved_spans.size() == 1);
	const uint32_t expected_id = saved_spans.begin()->first;
	const uint16_t expected_signals = GetExtraplanarRailPieceExact(3, TileXY(13, 10))->signals;
	REQUIRE(expected_signals != 0);

	auto snap = std::make_shared<MemorySaveFilter>();
	REQUIRE(SaveWithFilter(snap, false, SMF_NONE) == SaveLoadResult::Ok);
	CHECK(_sl_xv_feature_versions[XSLFI_EXTRAPLANAR_BRIDGES] == 1);
	const std::string tag = "EBRG";
	CHECK(std::search(snap->bytes.begin(), snap->bytes.end(), tag.begin(), tag.end()) != snap->bytes.end());

	/* Wipe live pools, extraplanar infra, and buried tracks, then reload from the serialized bytes. */
	PoolBase::Clean(PoolType::Normal);
	ResetVehicleHash();
	ClearExtraplanarInfra();
	_buried_tracks.clear();
	_buried_roads.clear();
	_underground_corners.clear();
	_unfinished_portals.clear();
	_underground_reservations = {};
	DeallocateMap();
	REQUIRE(_extraplanar_bridge_spans.empty());
	REQUIRE(_extraplanar_infra.empty());

	auto loader = std::make_shared<MemoryLoadFilter>(snap->bytes);
	REQUIRE(LoadWithFilterChunksOnly(loader) == SaveLoadResult::Ok);

	/* Verify bridge span, 3D infra cells, bridgehead portal index, surface objects, tracks, and signals all round-tripped! */
	REQUIRE(_extraplanar_bridge_spans.size() == 1);
	const auto *reloaded = FindExtraplanarBridgeSpan(expected_id);
	REQUIRE(reloaded != nullptr);
	CHECK(reloaded->north_end == north);
	CHECK(reloaded->south_end == south);
	CHECK(reloaded->deck_level == 3);
	CHECK(reloaded->axis == Axis::X);
	CHECK(reloaded->bridge_type == 0);
	CHECK_FALSE(reloaded->north_flat);
	CHECK_FALSE(reloaded->south_flat);

	CHECK(FindExtraplanarBridgeHead(north) != nullptr);
	CHECK(FindExtraplanarBridgeHead(south) != nullptr);
	CHECK(IsTileType(north, TileType::Object));
	CHECK(IsObjectType(north, OBJECT_OWNED_LAND));
	CHECK(QueryExtraplanarVoxel(3, TileXY(12, 10)).domain == ExtraplanarVoxelDomain::AerialBridge);

	const auto *reloaded_deck = GetExtraplanarRailPieceExact(3, TileXY(12, 10));
	REQUIRE(reloaded_deck != nullptr);
	CHECK(HasBit(reloaded_deck->bits, TRACK_X));
	CHECK(HasBit(reloaded_deck->bits, TRACK_RIGHT));
	const auto *reloaded_sig = GetExtraplanarRailPieceExact(3, TileXY(13, 10));
	REQUIRE(reloaded_sig != nullptr);
	CHECK(reloaded_sig->signals == expected_signals);
}

int ClassifyUndergroundRailDrag(TileIndex start, TileIndex end, Track track, int level);

TEST_CASE_METHOD(ExtraplanarBridgeE2EFixture, "ExtraplanarBridge - Stage 2D deck index, drag classification, QueryCost, and rail conversion", "[extraplanar-infra][extraplanar-bridge][ui]")
{
	SetFlatMapHeight(2);
	/* Raise north/south embankments for a stacked upper bridge at level 5 over a lower bridge at level 3. */
	for (uint x = 14; x <= 18; ++x) {
		for (uint y = 8; y <= 12; ++y) SetTileHeight(TileXY(x, y), 3);
		for (uint y = 8; y <= 11; ++y) SetTileHeight(TileXY(x, y), 4);
		for (uint y = 19; y <= 23; ++y) SetTileHeight(TileXY(x, y), 3);
		for (uint y = 20; y <= 23; ++y) SetTileHeight(TileXY(x, y), 4);
	}

	const TileIndex low_n = TileXY(12, 15);
	const TileIndex low_s = TileXY(20, 15);
	const TileIndex high_n = TileXY(16, 10);
	const TileIndex high_s = TileXY(16, 21);
	const TileIndex cross = TileXY(16, 15);

	/* QueryCost returns 0 on clear flat terrain (no bridge-type price included in QueryCost). */
	const CommandCost query_cost = CmdBuildExtraplanarBridge(DoCommandFlag::QueryCost, low_s, low_n, 0, INT16_MIN);
	REQUIRE(query_cost.Succeeded());
	CHECK(query_cost.GetCost() == 0);

	REQUIRE(CmdBuildExtraplanarBridge(DoCommandFlag::Execute, low_s, low_n, 0, INT16_MIN).Succeeded());
	REQUIRE(CmdBuildExtraplanarBridge(DoCommandFlag::Execute, high_s, high_n, 0, INT16_MIN).Succeeded());

	/* Stacked bridge deck index returns both decks sorted ascending by level, and max level matches upper deck. */
	const auto decks = GetExtraplanarBridgeDecksAt(cross);
	REQUIRE(decks.size() == 2);
	CHECK(decks[0]->level == 3);
	CHECK(decks[1]->level == 5);
	CHECK(GetMaxExtraplanarBridgeLevelAt(cross) == 5);
	CHECK(GetExtraplanarBridgeLevelsAt(low_n) == std::vector<int>{3});
	CHECK(GetExtraplanarBridgeDecksAt(low_n).empty()); // Bridgehead, not middle deck.

	/* ClassifyUndergroundRailDrag routes pure aerial bridge drags to BuriedTrack (0), surface to (1), mixed to (-1). */
	CHECK(ClassifyUndergroundRailDrag(low_n, low_s, TRACK_X, 3) == 0);
	CHECK(ClassifyUndergroundRailDrag(TileXY(13, 15), TileXY(19, 15), TRACK_X, 3) == 0);
	CHECK(ClassifyUndergroundRailDrag(TileXY(10, 15), TileXY(11, 15), TRACK_X, 3) == 1);
	CHECK(ClassifyUndergroundRailDrag(TileXY(10, 15), TileXY(14, 15), TRACK_X, 3) == -1);

	/* Lay tracks on the lower bridge and convert railtype via CmdConvertBuriedRail (both area and track mode). */
	AutoRestoreBackup<bool> elrails_enabled{_settings_game.vehicle.disable_elrails, false};
	company->avail_railtypes.Set(RAILTYPE_ELECTRIC);
	REQUIRE(CmdBuriedTrack(DoCommandFlag::Execute, low_s, low_n, RAILTYPE_RAIL, TRACK_X, 3, false).Succeeded());
	const uint32_t elrail_label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_ELECTRIC)->label);
	REQUIRE(CmdConvertBuriedRail(DoCommandFlag::Execute, low_s, low_n, RAILTYPE_ELECTRIC, 3, INVALID_TRACK, false).Succeeded());
	for (uint x = 12; x <= 20; ++x) {
		const auto *piece = GetExtraplanarRailPieceExact(3, TileXY(x, 15));
		REQUIRE(piece != nullptr);
		CHECK(piece->label == elrail_label);
	}

	/* Single-track conversion back to standard rail also works on a bridge deck tile. */
	const uint32_t rail_label = FlattenNewGRFLabel(GetRailTypeInfo(RAILTYPE_RAIL)->label);
	REQUIRE(CmdConvertBuriedRail(DoCommandFlag::Execute, cross, cross, RAILTYPE_RAIL, 3, TRACK_X, false).Succeeded());
	CHECK(GetExtraplanarRailPieceExact(3, cross)->label == rail_label);

	/* Removing the upper bridge cleans the per-tile level index cleanly. */
	REQUIRE(CmdRemoveExtraplanarBridge(DoCommandFlag::Execute, cross, 5).Succeeded());
	CHECK(GetMaxExtraplanarBridgeLevelAt(cross) == 3);
	CHECK(GetExtraplanarBridgeDecksAt(cross).size() == 1);
}
