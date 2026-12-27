/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "../stdafx.h"
#include "../3rdparty/catch2/catch.hpp"
#include "../bridge.h"
#include "../company_type.h"
#include "../extraplanar_infra.h"
#include "../extraplanar_rail.h"
#include "../map_func.h"
#include "../rail.h"
#include "../scope.h"
#include "../tile_map.h"
#include "../underground_rail.h"

#include "../safeguards.h"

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
