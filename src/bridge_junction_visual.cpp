/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_junction_visual.cpp Headless visual verification harness for mid-bridge rail junctions. */

#include "stdafx.h"
#include "bridge_junction_visual.h"

#include <filesystem>
#include <fstream>

#include "bridge.h"
#include "bridge_junction.h"
#include "bridge_map.h"
#include "bridge_signal.h"
#include "clear_map.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "core/backup_type.hpp"
#include "direction_func.h"
#include "gfx_func.h"
#include "landscape.h"
#include "map_func.h"
#include "pbs.h"
#include "rail.h"
#include "rail_cmd.h"
#include "rail_gui.h"
#include "screenshot.h"
#include "screenshot_gui.h"
#include "settings_type.h"
#include "tilehighlight_func.h"
#include "tilehighlight_type.h"
#include "train.h"
#include "transparency.h"
#include "tunnelbridge_cmd.h"
#include "tunnelbridge_map.h"
#include "viewport_func.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"

#include "safeguards.h"

extern bool _draw_bounding_boxes;
extern bool TrainController(Train *v, Vehicle *nomove, bool reverse);

static Point WorldToScreen(const Viewport *vp, int wx, int wy, int wz)
{
	const Point pt = RemapCoords(wx, wy, wz);
	return {
		vp->left + UnScaleByZoom(pt.x - vp->virtual_left, vp->zoom),
		vp->top + UnScaleByZoom(pt.y - vp->virtual_top, vp->zoom),
	};
}

static bool RenderAndSave(const std::filesystem::path &path)
{
	SetScreenshotWindowHidden(true);
	MarkWholeScreenDirty();
	DrawDirtyBlocks();
	SetScreenshotWindowHidden(false);
	return SaveCurrentScreenToPNG(path.string());
}

static void EnsureFlatPlateau(int x0, int y0, int w, int h, int height)
{
	for (int y = y0; y <= y0 + h; ++y) {
		for (int x = x0; x <= x0 + w; ++x) {
			const TileIndex t = TileXY(x, y);
			if (IsValidTile(t)) SetTileHeight(t, height);
		}
	}
	for (int y = y0; y < y0 + h; ++y) {
		for (int x = x0; x < x0 + w; ++x) {
			const TileIndex t = TileXY(x, y);
			if (IsValidTile(t)) MakeClear(t, ClearGround::Grass, 3);
		}
	}
}

static bool BuildBridgeX(int x1, int x2, int y, RailType rt, std::string &error)
{
	const TileIndex start = TileXY(x1, y);
	const TileIndex end = TileXY(x2, y);
	const CommandCost ret = Command<Commands::BuildBridge>::Do(DoCommandFlag::Execute, end, start, TransportType::Rail, BridgeType{0}, rt, BuildBridgeFlags::None);
	if (ret.Failed()) {
		error = "BuildBridge failed at y=" + std::to_string(y);
		return false;
	}
	return true;
}

static bool BuildJunction(TileIndex tile, Track track, RailType rt, std::string &error)
{
	const CommandCost ret = Command<Commands::BridgeJunctionTrack>::Do(DoCommandFlag::Execute, tile, rt, track, false);
	if (ret.Failed()) {
		error = "BridgeJunctionTrack failed";
		return false;
	}
	return true;
}

bool RunBridgeJunctionVisualTest(std::string_view out_dir_sv, std::string &error)
{
	if (_game_mode != GameMode::Normal) {
		error = "Must be in GameMode::Normal";
		return false;
	}
	if (_screen.dst_ptr == nullptr) {
		error = "No RAM screen buffer (run with -v null:blitter=32bpp-optimized)";
		return false;
	}
	Window *main_w = GetMainWindow();
	if (main_w == nullptr || main_w->viewport == nullptr) {
		error = "Main window viewport is unavailable";
		return false;
	}

	const std::filesystem::path out_dir(out_dir_sv);
	std::filesystem::create_directories(out_dir);

	/* Ensure an active player company with electrified rail available. */
	Company *company = Company::GetIfValid(CompanyID{0});
	if (company == nullptr) company = Company::Create();
	if (company == nullptr) {
		error = "Failed to create company";
		return false;
	}
	AutoRestoreBackup<CompanyID> cur_comp{_current_company, company->index};
	AutoRestoreBackup<CompanyID> loc_comp{_local_company, company->index};
	AutoRestoreBackup<bool> elrails{_settings_game.vehicle.disable_elrails, false};
	AutoRestoreBackup<bool> show_res{_settings_client.gui.show_track_reservation, true};
	AutoRestoreBackup<bool> orig_bbox{_draw_bounding_boxes, false};
	company->money = Money{100000000};
	company->avail_railtypes.Set(RAILTYPE_RAIL);
	company->avail_railtypes.Set(RAILTYPE_ELECTRIC);

	/* Clear transparency so bridges, catenary, and ground rails are all drawn normally. */
	_transparency_opt = {};
	_invisibility_opt = {};

	/* Deterministic flat green plateau larger than the camera viewport. */
	const int ox = static_cast<int>(Map::SizeX() / 2) - 5;
	const int oy = static_cast<int>(Map::SizeY() / 2) - 4;
	const int plateau_h = 1;
	EnsureFlatPlateau(ox - 16, oy - 16, 48, 44, plateau_h);
	const RailType rt = HasRailTypeAvail(company->index, RAILTYPE_ELECTRIC) ? RAILTYPE_ELECTRIC : RAILTYPE_RAIL;

	/* 2 parallel X-axis rail bridges with a 2x2 scissors crossover. */
	if (!BuildBridgeX(ox, ox + 10, oy, rt, error)) return false;
	if (!BuildBridgeX(ox, ox + 10, oy + 1, rt, error)) return false;
	const TileIndex rn1 = TileXY(ox, oy);
	const TileIndex rn2 = TileXY(ox, oy + 1);
	const TileIndex j1n = TileXY(ox + 3, oy);
	const TileIndex j1s = TileXY(ox + 3, oy + 1);
	const TileIndex j2n = TileXY(ox + 6, oy);
	const TileIndex j2s = TileXY(ox + 6, oy + 1);
	if (!BuildJunction(j1n, TRACK_RIGHT, rt, error)) return false;
	if (!BuildJunction(j1s, TRACK_LEFT, rt, error)) return false;
	if (!BuildJunction(j2n, TRACK_LOWER, rt, error)) return false;
	if (!BuildJunction(j2s, TRACK_UPPER, rt, error)) return false;

	/* Ground rail crossing directly beneath j1n & j1s to verify visual and picking separation. */
	for (int dy = -2; dy <= 3; ++dy) {
		Command<Commands::BuildRail>::Do(DoCommandFlag::Execute, TileXY(ox + 3, oy + dy), rt, TRACK_Y, BuildRailTrackFlags::None);
	}

	/* 3 parallel X-axis electrified rail bridges demonstrating pylon flip & middle suppression. */
	if (!BuildBridgeX(ox, ox + 10, oy + 5, rt, error)) return false;
	if (!BuildBridgeX(ox, ox + 10, oy + 6, rt, error)) return false;
	if (!BuildBridgeX(ox, ox + 10, oy + 7, rt, error)) return false;
	if (!BuildJunction(TileXY(ox + 4, oy + 5), TRACK_RIGHT, rt, error)) return false;
	if (!BuildJunction(TileXY(ox + 4, oy + 6), TRACK_LEFT, rt, error)) return false;
	if (!BuildJunction(TileXY(ox + 4, oy + 6), TRACK_RIGHT, rt, error)) return false;
	if (!BuildJunction(TileXY(ox + 4, oy + 7), TRACK_LEFT, rt, error)) return false;

	/* Show rail toolbar and focus viewport centered cleanly on BOTH bridge clusters. */
	Window *toolbar = ShowBuildRailToolbar(rt);
	if (toolbar == nullptr) {
		error = "Failed to open rail toolbar";
		return false;
	}
	/* 01: Wide overview at Normal zoom showing BOTH the 2-bridge scissors and 3-bridge catenary ladder. */
	Viewport *vp = main_w->viewport;
	vp->zoom = ZoomLevel::Normal;
	vp->virtual_width = ScaleByZoom(vp->width, vp->zoom);
	vp->virtual_height = ScaleByZoom(vp->height, vp->zoom);
	UpdateViewportSizeZoom(vp);
	const Point wide_center = RemapCoords((ox + 5) * TILE_SIZE, (oy + 4) * TILE_SIZE, GetBridgePixelHeight(rn1));
	vp->virtual_left = wide_center.x - vp->virtual_width / 2;
	vp->virtual_top = wide_center.y - vp->virtual_height / 2;
	main_w->viewport->follow_vehicle = VehicleID::Invalid();
	ClearViewportCaches();

	ResetObjectToPlace();
	_draw_bounding_boxes = false;
	if (!RenderAndSave(out_dir / "01_overview.png")) {
		error = "Failed to save 01_overview.png";
		return false;
	}

	/* 02: Wide overview with 3D sprite bounding-box wireframe overlay. */
	_draw_bounding_boxes = true;
	if (!RenderAndSave(out_dir / "02_bbox_overlay.png")) {
		error = "Failed to save 02_bbox_overlay.png";
		return false;
	}
	_draw_bounding_boxes = false;

	/* Switch to close-up 2x zoom centered right on the j1n/j1s crossover & ground underpass. */
	vp->zoom = ZoomLevel::In2x;
	vp->virtual_width = ScaleByZoom(vp->width, vp->zoom);
	vp->virtual_height = ScaleByZoom(vp->height, vp->zoom);
	UpdateViewportSizeZoom(vp);
	const Point close_center = RemapCoords((ox + 4) * TILE_SIZE, (oy + 1) * TILE_SIZE, GetBridgePixelHeight(rn1));
	vp->virtual_left = close_center.x - vp->virtual_width / 2;
	vp->virtual_top = close_center.y - vp->virtual_height / 2;
	ClearViewportCaches();

	if (!RenderAndSave(out_dir / "02b_closeup.png")) {
		error = "Failed to save 02b_closeup.png";
		return false;
	}

	/* Hover coordinates on j1n's deck plane: diagonal corner (TRACK_RIGHT) and axial center (TRACK_X). */
	const int bridge_z = GetBridgePixelHeight(rn1);
	const Point deck_diag_screen = WorldToScreen(vp, TileX(j1n) * TILE_SIZE + 13, TileY(j1n) * TILE_SIZE + 11, bridge_z);
	const Point deck_axial_screen = WorldToScreen(vp, TileX(j1n) * TILE_SIZE + 8, TileY(j1n) * TILE_SIZE + 8, bridge_z);
	const Point ground_under_screen = WorldToScreen(vp, TileX(j1n) * TILE_SIZE + 8, TileY(j1n) * TILE_SIZE + 8, plateau_h * TILE_HEIGHT);

	/* Activate Autorail in Ground mode and hover the exact screen pixel of j1n's deck. */
	_cursor.pos = deck_diag_screen;
	_cursor.in_window = true;
	SetObjectToPlace(GetRailTypeInfo(rt)->cursor.autorail, PAL_NONE, HT_RAIL, toolbar->window_class, toolbar->window_number);
	SetRailBridgeDeckBuildMode(false);
	const Point g_pos = _thd.pos;
	const TileIndex g_bridge = _thd.bridge_selection;
	const HighLightStyle g_style = _thd.drawstyle;
	if (!RenderAndSave(out_dir / "03_hover_ground_mode.png")) {
		error = "Failed to save 03_hover_ground_mode.png";
		return false;
	}

	/* Exact SAME screen pixel with explicit Bridge Deck mode ON and elevation locked to rn1's height. */
	SetRailBridgeDeckBuildMode(true);
	SetRailBridgeDeckEditHeight(GetBridgeHeight(rn1));
	const Point d_pos = _thd.pos;
	const TileIndex d_bridge = _thd.bridge_selection;
	const HighLightStyle d_style = _thd.drawstyle;
	if (!RenderAndSave(out_dir / "04_hover_deck_mode.png")) {
		error = "Failed to save 04_hover_deck_mode.png";
		return false;
	}

	/* Bridge Deck mode + bbox wireframe overlay for precise occlusion/highlight verification. */
	_draw_bounding_boxes = true;
	if (!RenderAndSave(out_dir / "04b_hover_deck_bbox.png")) {
		error = "Failed to save 04b_hover_deck_bbox.png";
		return false;
	}
	_draw_bounding_boxes = false;

	/* Hover an already-built axial track (or occupied slot) on j1n in Bridge Deck mode -> RED invalid preview. */
	_cursor.pos = deck_axial_screen;
	UpdateTileSelection();
	const Point a_pos = _thd.pos;
	const TileIndex a_bridge = _thd.bridge_selection;
	const HighLightStyle a_style = _thd.drawstyle;
	if (!RenderAndSave(out_dir / "05_hover_deck_invalid.png")) {
		error = "Failed to save 05_hover_deck_invalid.png";
		return false;
	}

	/* Verify partial-bridge reservation darkening: reserve rn1 -> j1n (TRACK_RIGHT) -> j1s (TRACK_LEFT) -> rs2. */
	SetRailBridgeDeckBuildMode(false);
	ResetObjectToPlace();
	const TileIndex rs2 = GetOtherBridgeEnd(rn2);
	TryReserveRailTrack(rn1, TRACK_X);
	TryReserveBridgeJunctionTrack(j1n, TRACK_RIGHT);
	TryReserveBridgeJunctionTrack(j1s, TRACK_LEFT);
	TryReserveRailTrack(rs2, TRACK_X);
	if (!RenderAndSave(out_dir / "05b_partial_reservation.png")) {
		error = "Failed to save 05b_partial_reservation.png";
		return false;
	}
	UnreserveRailTrack(rn1, TRACK_X);
	UnreserveRailTrack(rs2, TRACK_X);
	UnreserveBridgeJunctionTrack(j1n, TRACK_RIGHT);
	UnreserveBridgeJunctionTrack(j1s, TRACK_LEFT);

	/* Place physical PBS signals along bridge 1 & bridge 2 (skipping junctions) and capture rendered sprites. */
	const TileIndex sig_start = rn1 + TileOffsByAxis(Axis::X);
	const TileIndex sig_end = GetOtherBridgeEnd(rn1) - TileOffsByAxis(Axis::X);
	const TileIndex sig_b2 = rn2 + TileOffsByAxis(Axis::X) * 2;
	Command<Commands::BridgeSignalDrag>::Do(DoCommandFlag::Execute, sig_start, sig_end, SignalType::PathOneWay, SignalVariant::Electric, uint8_t{0}, false, uint8_t{2}, false, false);
	Command<Commands::BridgeSignal>::Do(DoCommandFlag::Execute, sig_b2, SignalType::Path, SignalVariant::Electric, uint8_t{0}, false, false);
	SetBridgeSignalStateByTrackdir(sig_start, TRACKDIR_X_SW, SignalState::Green);
	if (!RenderAndSave(out_dir / "05c_bridge_signals.png")) {
		error = "Failed to save 05c_bridge_signals.png";
		return false;
	}
	/* Also capture a tall truss/girder bridge (BridgeType 5 = Steel Cantilever) to verify SubSprite far-railing clipping. */
	auto set_bt = [](TileIndex ramp, BridgeType bt) {
		SB(_me[ramp].m6, 2, 4, bt);
		SB(_me[GetOtherBridgeEnd(ramp)].m6, 2, 4, bt);
	};
	const BridgeType orig_t1 = GetBridgeType(rn1);
	const BridgeType orig_t2 = GetBridgeType(rn2);
	set_bt(rn1, BridgeType{5});
	set_bt(rn2, BridgeType{5});
	if (!RenderAndSave(out_dir / "05d_steel_truss_crossover.png")) {
		error = "Failed to save 05d_steel_truss_crossover.png";
		return false;
	}
	set_bt(rn1, orig_t1);
	set_bt(rn2, orig_t2);
	ClearBridgeSignals();
	TryReserveBridgeJunctionTrack(j1n, TRACK_RIGHT);
	TryReserveBridgeJunctionTrack(j1s, TRACK_LEFT);
	/* Keep j1n & j1s reserved for the TrainController crossover motion frames below. */
	Train *v = Train::Create();
	v->SetFrontEngine();
	v->SetEngine();
	v->owner = company->index;
	v->tile = rn1;
	v->track = TRACK_BIT_WORMHOLE;
	v->direction = DiagDirToDir(DiagDirection::SW);
	v->x_pos = static_cast<int32_t>(TileX(j1n) * TILE_SIZE);
	v->y_pos = static_cast<int32_t>(TileY(j1n) * TILE_SIZE + TILE_SIZE / 2);
	v->z_pos = bridge_z;
	v->railtypes = company->avail_railtypes;
	v->gcache.cached_veh_length = VEHICLE_LENGTH;
	v->gcache.cached_total_length = VEHICLE_LENGTH;
	v->UpdatePosition();

	std::string frames_json = "[";
	for (int f = 0; f < 12; ++f) {
		for (int step = 0; step < 3; ++step) TrainController(v, nullptr, false);
		const std::string fname = fmt::format("06_motion_{:02d}.png", f);
		if (!RenderAndSave(out_dir / fname)) {
			error = "Failed to save " + fname;
			return false;
		}
		if (f > 0) frames_json += ",";
		frames_json += fmt::format("{{\"frame\":{},\"x\":{},\"y\":{},\"z\":{},\"tile_x\":{},\"tile_y\":{}}}",
				f, v->x_pos, v->y_pos, v->z_pos, TileX(v->tile), TileY(v->tile));
	}
	frames_json += "]";

	/* Write quantitative metadata for automated Python verification. */
	std::ofstream metrics(out_dir / "metrics.json");
	metrics << fmt::format(
			"{{\n"
			"  \"screen_w\": {}, \"screen_h\": {},\n"
			"  \"j1n_tile\": [{}, {}], \"rn1_tile\": [{}, {}], \"rn2_tile\": [{}, {}],\n"
			"  \"deck_diag_screen\": [{}, {}], \"deck_axial_screen\": [{}, {}], \"ground_under_screen\": [{}, {}],\n"
			"  \"hover_ground\": {{\"pos\": [{}, {}], \"bridge\": {}, \"drawstyle\": {}}},\n"
			"  \"hover_deck\": {{\"pos\": [{}, {}], \"bridge\": {}, \"drawstyle\": {}}},\n"
			"  \"hover_axial\": {{\"pos\": [{}, {}], \"bridge\": {}, \"drawstyle\": {}}},\n"
			"  \"motion\": {}\n"
			"}}\n",
			_screen.width, _screen.height,
			TileX(j1n), TileY(j1n), TileX(rn1), TileY(rn1), TileX(rn2), TileY(rn2),
			deck_diag_screen.x, deck_diag_screen.y, deck_axial_screen.x, deck_axial_screen.y, ground_under_screen.x, ground_under_screen.y,
			g_pos.x, g_pos.y, g_bridge != INVALID_TILE ? static_cast<int>(g_bridge.base()) : -1, to_underlying(g_style),
			d_pos.x, d_pos.y, d_bridge != INVALID_TILE ? static_cast<int>(d_bridge.base()) : -1, to_underlying(d_style),
			a_pos.x, a_pos.y, a_bridge != INVALID_TILE ? static_cast<int>(a_bridge.base()) : -1, to_underlying(a_style),
			frames_json);
	return true;
}
