/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file train_gui.cpp GUI for trains. */

#include "stdafx.h"
#include "window_gui.h"
#include "command_func.h"
#include "company_func.h"
#include "train.h"
#include "train_cmd.h"
#include "strings_func.h"
#include "vehicle_func.h"
#include "vehicle_gui_base.h"
#include "zoom_func.h"
#include "settings_type.h"
#include "core/backup_type.hpp"
#include "roadveh_transport.h"

#include "table/strings.h"

#include "safeguards.h"

uint16_t GetTrainVehicleMaxSpeed(const Train *u, const RailVehicleInfo &rvi_u, const Train *front);

/**
 * Callback for building wagons.
 */
void CcBuildWagon(const CommandCost &result, TileIndex tile)
{
	if (result.Failed()) return;

	auto veh_id = result.GetResultData<VehicleID>();
	if (!veh_id.has_value()) return;

	const Train *wagon = Train::GetIfValid(*veh_id);
	if (wagon == nullptr) return;

	/* find a locomotive in the depot. */
	const Vehicle *found = nullptr;
	for (const Train *t = Train::From(GetFirstVehicleOnTile(tile, VehicleType::Train)); t != nullptr; t = t->HashTileNext()) {
		if (t->owner == wagon->owner && t->z_pos == wagon->z_pos &&
				t->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) == wagon->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) && t->IsPrimaryVehicle() && t->IsStoppedInDepot()) {
			if (found != nullptr) return; // must be exactly one.
			found = t;
		}
	}

	/* if we found a loco, */
	if (found != nullptr) {
		found = found->Last();
		/* put the new wagon at the end of the loco. */
		Command<Commands::MoveRailVehicle>::Post(found->tile, *veh_id, found->index, MoveRailVehicleFlags::None);
		InvalidateVehicleListWindows(VehicleType::Train);
	}
}

/**
 * Highlight the position where a rail vehicle is dragged over by drawing a light gray background.
 * @param px        The current x position to draw from.
 * @param max_width The maximum space available to draw.
 * @param y         The vertical centre position to draw from.
 * @param selection Selected vehicle that is dragged.
 * @param chain     Whether a whole chain is dragged.
 * @return The width of the highlight mark.
 */
static int HighlightDragPosition(int px, int max_width, int y, VehicleID selection, bool chain)
{
	bool rtl = _current_text_dir == TD_RTL;

	assert(selection != VehicleID::Invalid());
	Train *first = Train::Get(selection);
	/* Walk the chain rather than following the articulated flag. A reversed unit
	 * keeps its base behind its articulated parts, so HasArticulatedPart() stops at
	 * the base in the middle of the unit: the marker would be short by that part
	 * and land in the wrong place. Select the unit range by unit_main instead. */
	Train *last = chain ? first->Last() : first->GetUnitChainLast();

	int dragged_width = 0;
	for (Train *t = first; t != nullptr; t = t->Next()) {
		dragged_width += t->GetDisplayImageWidth(nullptr);
		if (t == last) break;
	}

	int drag_hlight_left = rtl ? std::max(px - dragged_width + 1, 0) : px;
	int drag_hlight_right = rtl ? px : std::min(px + dragged_width, max_width) - 1;
	int drag_hlight_width = std::max(drag_hlight_right - drag_hlight_left + 1, 0);

	if (drag_hlight_width > 0) {
		int height = ScaleSpriteTrad(12);
		int top = y - height / 2;
		Rect r = {drag_hlight_left, top, drag_hlight_right, top + height - 1};
		/* Sprite-scaling is used here as the area is from sprite size */
		GfxFillRect(r.Shrink(ScaleSpriteTrad(1)), GetColourGradient(Colours::Grey, Shade::Lightest));
	}

	return drag_hlight_width;
}

/**
 * Draws an image of a whole train
 * @param v         Front vehicle
 * @param r         Rect to draw at
 * @param selection Selected vehicle to draw a frame around
 * @param image_type Context where the image is being drawn.
 * @param skip      Number of pixels to skip at the front (for scrolling)
 * @param drag_dest The vehicle another one is dragged over, \c VehicleID::Invalid() if none.
 */
void DrawTrainImage(const Train *v, const Rect &r, VehicleID selection, EngineImageType image_type, int skip, VehicleID drag_dest)
{
	bool rtl = _current_text_dir == TD_RTL;
	Direction dir = rtl ? Direction::E : Direction::W;

	DrawPixelInfo tmp_dpi;
	/* Position of highlight box */
	int highlight_l = 0;
	int highlight_r = 0;
	int max_width = r.Width();

	if (!FillDrawPixelInfo(&tmp_dpi, r)) return;

	{
		AutoRestoreBackup dpi_backup(_cur_dpi, &tmp_dpi);

		bool do_overlays = ShowCargoIconOverlay();
		/* List of overlays, only used if cargo icon overlays are enabled. */
		static std::vector<CargoIconOverlay> overlays;

		int px = rtl ? max_width + skip : -skip;
		int y = r.Height() / 2;
		bool sel_started = false;
		const Vehicle *sel_unit_main = nullptr;
		bool dragging = (drag_dest != VehicleID::Invalid());
		bool drag_at_end_of_train = (drag_dest == v->index); // Head index is used to mark dragging at end of train.
		for (; v != nullptr && (rtl ? px > 0 : px < max_width); v = v->Next()) {
			if (dragging && !drag_at_end_of_train && drag_dest == v->index) {
				/* Highlight the drag-and-drop destination inside the train. */
				int drag_hlight_width = HighlightDragPosition(px, max_width, y, selection, _cursor.vehchain);
				px += rtl ? -drag_hlight_width : drag_hlight_width;
			}

			Point offset;
			int width = Train::From(v)->GetDisplayImageWidth(&offset);

			if (rtl ? px + width > 0 : px - width < max_width) {
				PaletteID pal = v->vehstatus.Test(VehState::Crashed) ? PALETTE_CRASH : GetVehiclePalette(v);
				VehicleSpriteSeq seq;
				v->GetImage(dir, image_type, &seq);
				seq.Draw(px + (rtl ? -offset.x : offset.x), y + offset.y, pal, v->vehstatus.Test(VehState::Crashed));
			}

			if (v->index == selection) {
				/* Set the highlight position */
				highlight_l = rtl ? px - width : px;
				highlight_r = rtl ? px - 1 : px + width - 1;
				sel_started = true;
				/* A dual-headed half is a single vehicle for depot drags, even
				 * though both halves share unit_main. */
				sel_unit_main = v->IsMultiheaded() ? nullptr : v->GetUnitMain();
			} else if (sel_started && (_cursor.vehchain ||
					(!v->IsMultiheaded() && v->HasUnitMain() && sel_unit_main != nullptr && v->GetUnitMain() == sel_unit_main))) {
				/* Extend over the selected unit. Unit membership comes from unit_main,
				 * not from the articulated flag: a reversed unit stores its base behind
				 * its articulated parts, so the flag reports a unit boundary in the
				 * middle of the unit and the frame stops short of the base. Dual-headed
				 * halves are the exception: vanilla selects only the clicked half. */
				if (rtl) {
					highlight_l -= width;
				} else {
					highlight_r += width;
				}
			} else {
				sel_started = false;
			}

			if (do_overlays) AddCargoIconOverlay(overlays, px, width, v);
			px += rtl ? -width : width;
		}

		if (do_overlays) {
			DrawCargoIconOverlays(overlays, y);
			overlays.clear();
		}

		if (dragging && drag_at_end_of_train) {
			/* Highlight the drag-and-drop destination at the end of the train. */
			HighlightDragPosition(px, max_width, y, selection, _cursor.vehchain);
		}
	}

	if (highlight_l != highlight_r) {
		/* Draw the highlight. Now done after drawing all the engines, as
		 * the next engine after the highlight could overlap it. */
		int height = ScaleSpriteTrad(12);
		Rect hr = {highlight_l, 0, highlight_r, height - 1};
		DrawFrameRect(hr.Translate(r.left, CentreBounds(r.top, r.bottom, height)).Expand(WidgetDimensions::scaled.bevel), Colours::White, FrameFlag::BorderOnly);
	}
}

/** Helper struct for the cargo details information */
struct CargoSummaryItem {
	CargoType cargo;  ///< The cargo that is carried
	StringID subtype; ///< STR_EMPTY if none
	uint capacity;    ///< Amount that can be carried
	uint amount;      ///< Amount that is carried
	StationID source; ///< One of the source stations

	/**
	 * Used by std::find() and similar functions.
	 * @param other The other item.
	 * @return \c true iff both items have the same cargo.
	 */
	inline bool operator == (const CargoSummaryItem &other) const
	{
		return !(this->cargo != other.cargo);
	}
};

static const uint TRAIN_DETAILS_MIN_INDENT  = 32; ///< Minimum indent level in the train details window
static const uint TRAIN_DETAILS_MAX_INDENT  = 72; ///< Maximum indent level in the train details window; wider than this and we start on a new line

/** Container for the cargo summary information. */
typedef std::vector<CargoSummaryItem> CargoSummary;
/** Reused container of cargo details */
static CargoSummary _cargo_summary;

/**
 * Draw the details cargo tab for the given vehicle at the given position
 *
 * @param item  Data to draw
 * @param left  The left most coordinate to draw
 * @param right The right most coordinate to draw
 * @param y     The y coordinate
 */
static void TrainDetailsCargoTab(const CargoSummaryItem *item, int left, int right, int y)
{
	std::string str;
	if (!IsValidCargoType(item->cargo)) {
		str = GetString(STR_QUANTITY_N_A);
	} else if (item->amount == 0) {
		str = GetString(STR_VEHICLE_DETAILS_CARGO_EMPTY);
	} else if (item->source == StationID::Invalid()) {
		/* RoRo: the amount is the road vehicles on this wagon, which come from no station of this train. */
		str = GetString(STR_JUST_CARGO, item->cargo, item->amount);
	} else if (FreightWagonMult(item->cargo) > 1) {
		str = GetString(STR_VEHICLE_DETAILS_CARGO_FROM_MULT, item->cargo, item->amount, item->source, _settings_game.vehicle.freight_trains);
	} else {
		str = GetString(STR_VEHICLE_DETAILS_CARGO_FROM, item->cargo, item->amount, item->source);
	}
	DrawString(left, right, y, str, TextColour::LightBlue);
}

/**
 * Resolve the purchased unit a details row shows: the complete contiguous run
 * of unit members around \a v, in chain order.
 *
 * Membership follows unit_main when the pointers are consistent. When a
 * member's pointer was dropped or is stale, the contiguous articulated run
 * around \a v keeps the unit together -- in either chain layout, including
 * the reversed (part-first) layout a flipped couple produces, where the base
 * sits behind its parts and a plain articulated-flag walk would split the
 * unit into several rows or skip the base. Parts which name another unit's
 * base are never swallowed, so a neighbouring reversed unit keeps its own row.
 * @param v     The row's vehicle (any member of the unit).
 * @param first First chain member of the unit.
 * @param last  Last chain member of the unit.
 */
static void GetDetailsUnitRun(const Train *v, const Train *&first, const Train *&last)
{
	const Train *main = Train::From(v->GetUnitMain());
	if (main->IsMultiheaded()) {
		/* Dual-headed halves are separate detail rows; their content lines
		 * cover only the front half (vanilla semantics). */
		first = main;
		last = main;
		return;
	}
	first = v;
	last = v;

	/* Extend towards the chain head over members of the same unit. */
	while (first->Previous() != nullptr) {
		const Train *p = Train::From(first->Previous());
		if (p->GetUnitMain() == main) { first = p; continue; }
		/* A part with a dropped pointer stays in the part run around a part. */
		if (p->IsArticulatedPart() && !p->HasUnitMain()) { first = p; continue; }
		break;
	}

	/* Extend towards the chain tail over members of the same unit. An
	 * unresolved part (dropped pointer) still trails the run; a part which
	 * names another base never does. */
	for (const Train *u = v->Next(); u != nullptr; u = u->Next()) {
		if (u->GetUnitMain() == main) { last = u; continue; }
		if (u->IsArticulatedPart() && !u->HasUnitMain()) { last = u; continue; }
		break;
	}
}

/**
 * The unit whose info a details row shows: the row vehicle itself for a
 * dual-headed half, the unit's base otherwise. A reversed (part-first) unit's
 * row starts at an articulated part, but name, value, speed and line count
 * come from the base, exactly like an un-reversed consist.
 */
static const Train *GetDetailsRowUnit(const Train *v)
{
	return v->IsMultiheaded() ? v : Train::From(v->GetUnitMain());
}

/**
 * Draw the details info tab for the given vehicle at the given position
 *
 * @param v     current vehicle
 * @param left  The left most coordinate to draw
 * @param right The right most coordinate to draw
 * @param y     The y coordinate
 */
static void TrainDetailsInfoTab(const Train *v, int left, int right, int y, uint8_t line_number)
{
	/* The row's info belongs to the unit's base: a reversed unit's row starts
	 * at one of its articulated parts, which carries neither the value nor the
	 * identity of the purchased vehicle. */
	const Train *main = GetDetailsRowUnit(v);
	const RailVehicleInfo *rvi = RailVehInfo(main->engine_type);

	auto get_speed = [&]() -> uint16_t {
		const bool show_speed = !UsesWagonOverride(main) && (_settings_game.vehicle.wagon_speed_limits || rvi->railveh_type != RailVehicleType::Wagon);
		return show_speed ? GetVehicleProperty(main, PROP_TRAIN_SPEED, rvi->max_speed) : 0;
	};

	/* Weight of the whole articulated vehicle: the weight of every part of the group. */
	auto get_group_weight = [&]() -> uint32_t {
		uint32_t weight = 0;
		const Train *unit_first;
		const Train *unit_last;
		GetDetailsUnitRun(main, unit_first, unit_last);
		for (const Train *u = unit_first; u != nullptr; u = u->Next()) {
			weight += u->GetSelfWeight();
			if (u == unit_last) break;
		}
		return weight;
	};
	auto get_group_max_weight = [&]() -> uint32_t {
		uint32_t weight = 0;
		const Train *unit_first;
		const Train *unit_last;
		GetDetailsUnitRun(main, unit_first, unit_last);
		for (const Train *u = unit_first; u != nullptr; u = u->Next()) {
			weight += u->GetSelfMaxWeight();
			if (u == unit_last) break;
		}
		return weight;
	};

	format_buffer buffer;
	auto append = [&]<typename... T>(StringID str, T&&... params) {
		AppendStringInPlace(buffer, str, std::forward<T>(params)...);
	};
	auto draw = [&]<typename... T>(StringID str, T&&... params) {
		AppendStringInPlace(buffer, str, std::forward<T>(params)...);
		DrawString(left, right, y, buffer);
	};

	if (rvi->railveh_type == RailVehicleType::Wagon) {
		auto name_param = PackEngineNameDParam(main->engine_type, EngineNameContext::VehicleDetails);
		uint16_t speed = get_speed();
		if (speed > 0) {
			append(STR_VEHICLE_DETAILS_TRAIN_WAGON_VALUE_AND_SPEED, name_param, main->value, speed);
		} else {
			append(STR_VEHICLE_DETAILS_TRAIN_WAGON_VALUE, name_param, main->value);
		}
		draw(STR_VEHICLE_DETAILS_TRAIN_SELF_WEIGHT, get_group_weight(), get_group_max_weight());
	} else {
		switch (line_number) {
			case 0: {
				auto name_param = PackEngineNameDParam(main->engine_type, EngineNameContext::VehicleDetails);
				uint16_t speed = get_speed();
				if (speed > 0) {
					append(STR_VEHICLE_DETAILS_TRAIN_ENGINE_BUILT_AND_VALUE_AND_SPEED, name_param, main->build_year, main->value, speed);
				} else {
					append(STR_VEHICLE_DETAILS_TRAIN_ENGINE_BUILT_AND_VALUE, name_param, main->build_year, main->value);
				}
				draw(STR_VEHICLE_DETAILS_TRAIN_SELF_WEIGHT, get_group_weight(), get_group_max_weight());
				break;
			}

			case 1:
				draw(STR_VEHICLE_INFO_RELIABILITY_BREAKDOWNS, ToPercent16(main->reliability), ToPercent16(main->GetEngine()->reliability), main->breakdowns_since_last_service);
				break;

			case 2: {
				StringID breakdown_status;
				StringParameter p1{};
				StringParameter p2{};

				if (main->breakdown_ctr == 1) {
					if (_settings_game.vehicle.improved_breakdowns) {
						breakdown_status = STR_VEHICLE_STATUS_BROKEN_DOWN_VEL_SHORT;
						p1 = STR_BREAKDOWN_TYPE_CRITICAL + main->breakdown_type;
						if (main->breakdown_type == BREAKDOWN_LOW_SPEED) {
							p2 = std::min<int>(main->Primary()->GetCurrentMaxSpeed(), main->breakdown_severity);
						} else if (main->breakdown_type == BREAKDOWN_LOW_POWER) {
							p2 = main->breakdown_severity * 100 / 256;
						}
					} else {
						breakdown_status = STR_VEHICLE_STATUS_BROKEN_DOWN;
					}
				} else {
					if (main->flags.Test(VehicleRailFlag::NeedRepair)) {
						breakdown_status = STR_NEED_REPAIR;
						p1 = GetTrainVehicleMaxSpeed(main, main->GetEngine()->VehInfo<RailVehicleInfo>(), main->Primary());
					} else {
						breakdown_status = STR_RUNNING;
					}
				}
				draw(STR_CURRENT_STATUS, breakdown_status, std::move(p1), std::move(p2));
				break;
			}

			default:
				NOT_REACHED();
		}
	}
}

/**
 * Draw the details capacity tab for the given vehicle at the given position
 *
 * @param item  Data to draw
 * @param left  The left most coordinate to draw
 * @param right The right most coordinate to draw
 * @param y     The y coordinate
 */
static void TrainDetailsCapacityTab(const CargoSummaryItem *item, int left, int right, int y)
{
	std::string str;
	if (!IsValidCargoType(item->cargo)) {
		/* Draw subtype only */
		str = GetString(STR_VEHICLE_INFO_NO_CAPACITY, item->subtype);
	} else if (FreightWagonMult(item->cargo) > 1) {
		str = GetString(STR_VEHICLE_INFO_CAPACITY_MULT, item->cargo, item->capacity, item->subtype, _settings_game.vehicle.freight_trains);
	} else {
		str = GetString(STR_VEHICLE_INFO_CAPACITY, item->cargo, item->capacity, item->subtype);
	}
	DrawString(left, right, y, str);
}

/**
 * Collects the cargo transported
 * @param v Vehicle to process
 * @param summary Space for the result
 */
static void GetCargoSummaryOfArticulatedVehicle(const Train *v, CargoSummary &summary)
{
	summary.clear();
	const Train *unit_first;
	const Train *unit_last;
	GetDetailsUnitRun(v, unit_first, unit_last);
	for (const Train *u = unit_first; u != nullptr; u = u->Next()) {
		if (!u->GetEngine()->CanCarryCargo()) {
			/* Stop at the end of the unit before skipping on: a continue below
			 * the end check used to run past it and add the following units. */
			if (u == unit_last) break;
			continue;
		}

		CargoSummaryItem new_item;
		new_item.cargo = u->cargo_cap > 0 ? u->cargo_type : INVALID_CARGO;
		new_item.subtype = GetCargoSubtypeText(u);
		if (new_item.cargo == INVALID_CARGO && new_item.subtype == STR_EMPTY) {
			if (u == unit_last) break;
			continue;
		}

		auto item = std::ranges::find(summary, new_item);
		if (item == std::end(summary)) {
			item = summary.emplace(std::end(summary));
			item->cargo = new_item.cargo;
			item->subtype = new_item.subtype;
			item->capacity = 0;
			item->amount = 0;
			item->source = StationID::Invalid();
		}

		item->capacity += u->cargo_cap;
		item->amount += RVTransportGetPartCargoAmount(u);
		if (item->source == StationID::Invalid()) item->source = u->cargo.GetFirstStation();
		if (u == unit_last) break;
	}
}

/**
 * Get the length of an articulated vehicle.
 * @param v the vehicle to get the length of.
 * @return the length in pixels.
 */
static uint GetLengthOfArticulatedVehicle(const Train *v)
{
	uint length = 0;
	const Train *unit_first;
	const Train *unit_last;
	GetDetailsUnitRun(v, unit_first, unit_last);
	for (const Train *u = unit_first; u != nullptr; u = u->Next()) {
		length += u->GetDisplayImageWidth();
		if (u == unit_last) break;
	}
	return length;
}

/**
 * Determines the number of lines in the train details window
 * @param veh_id Train
 * @param det_tab Selected details tab
 * @return Number of line
 */
static const Train *GetTrainDetailsNext(const Train *v)
{
	/* Details are shown per physical vehicle: dual-headed halves are separate
	 * rows, and wrapped wagons between them must not be skipped. */
	if (v->IsMultiheaded()) return v->Next() != nullptr ? Train::From(v->Next()) : nullptr;
	/* Advance past the complete unit run around v. GetNextVehicle() cannot be
	 * used here: its unit_main walk stops at a member with a dropped pointer
	 * and its articulated-flag fallback mishandles the reversed (part-first)
	 * layout a flipped couple produces, both of which split one purchased
	 * unit into several detail rows. */
	const Train *unit_first;
	const Train *unit_last;
	GetDetailsUnitRun(v, unit_first, unit_last);
	return unit_last->Next() != nullptr ? Train::From(unit_last->Next()) : nullptr;
}

int GetTrainDetailsWndVScroll(VehicleID veh_id, TrainDetailsWindowTabs det_tab)
{
	int num = 0;

	if (det_tab == TDW_TAB_TOTALS) { // Total cargo tab
		CargoArray max_cargo{};
		for (const Vehicle *v = Vehicle::Get(veh_id)->First(); v != nullptr; v = v->Next()) {
			max_cargo[v->cargo_type] += v->cargo_cap;
		}

		num = max_cargo.GetCount();
		num += 2; // needs two more because first line is description string and we have the feeder share
	} else if (det_tab == TDW_TAB_PERF) {
		num = 1; // empty and full weights
		if (_settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) {
			num += 3; // needs three more: speed, power/weight ratio, TE/weight ratio
		}
	} else if (det_tab == TDW_TAB_CARRIED) {
		/* RoRo: the "carried" tab lists the road vehicles this train carries, one per line (and one
		 * line saying that there are none). */
		std::vector<const Vehicle *> carried;
		RVTransportGetCarriedVehicles(Vehicle::Get(veh_id), carried);
		num = std::max<int>(1, carried.size());
	} else {
		for (const Train *v = Train::Get(veh_id)->First(); v != nullptr; v = GetTrainDetailsNext(v)) {
			GetCargoSummaryOfArticulatedVehicle(v, _cargo_summary);
			num += std::max(1u, (unsigned)_cargo_summary.size());

			uint length = GetLengthOfArticulatedVehicle(v);
			if (length > (uint)ScaleSpriteTrad(TRAIN_DETAILS_MAX_INDENT)) num++;

			/* RoRo: the road vehicles this wagon carries are listed below its own lines. */
			std::vector<const Vehicle *> carried;
			RVTransportGetPartCarriedVehicles(v, carried);
			num += static_cast<int>(carried.size());
		}
		/* Info tab: engines show two more lines (reliability, status) beside their first line. */
		if (det_tab == TDW_TAB_INFO) num += 2 * Train::Get(veh_id)->tcache.cached_num_engines;
	}

	return num;
}

/**
 * Text of one line of the "carried road vehicles" tab (RoRo): the vehicle, its cargo, its recorded
 * weight and the station it wants to get off at.
 * @param rv The carried road vehicle (front vehicle).
 * @return The text of the line.
 */
static std::string TrainDetailsCarriedVehicleLine(const Vehicle *rv)
{
	format_buffer buffer;
	AppendStringInPlace(buffer, STR_VEHICLE_DETAILS_CARRIED_ROAD_VEHICLE, rv->index);
	/* A carried train records its weight carriage by carriage on the holds it spans, so the
	 * displayed weight is the sum over the whole consist. */
	uint32_t weight = 0;
	for (const Vehicle *u = rv->First(); u != nullptr; u = u->Next()) weight += u->transported_weight;
	AppendStringInPlace(buffer, STR_VEHICLE_DETAILS_CARRIED_ROAD_VEHICLE_EXTRA, weight);
	AppendStringInPlace(buffer, STR_JUST_CARGO, rv->cargo_type, rv->cargo.StoredCount());

	const StationID dest = RVTransportGetDeclaredDestination(rv);
	if (dest != StationID::Invalid()) {
		buffer.append(" -> ");
		buffer.append(GetString(STR_STATION_NAME, dest));
	}
	return buffer.to_string();
}

/**
 * Road vehicle shown on this line of the train details "carried road vehicles" tab, for the click
 * handler of the details window.
 * @param veh_id The train (front vehicle) whose details are shown.
 * @param row The line number, counted the same way as GetTrainDetailsWndVScroll() counts them.
 * @return The carried road vehicle, or nullptr when there is none on that line.
 */
const Vehicle *GetTrainDetailsCarriedVehicleRow(VehicleID veh_id, int row)
{
	if (row < 0) return nullptr;
	std::vector<const Vehicle *> carried;
	RVTransportGetCarriedVehicles(Vehicle::Get(veh_id), carried);
	if (row >= (int)carried.size()) return nullptr;
	return carried[row];
}

/**
 * A road vehicle row of the last drawn train details tab: the wagon it is on and its position in
 * that wagon's list. The per-vehicle tabs list every wagon's road vehicles below the wagon itself,
 * so which road vehicle is drawn on a line cannot be derived from the vehicle list alone.
 */
struct TrainCarriedRowLayout {
	VehicleID part = VehicleID::Invalid(); ///< wagon (part) the road vehicle is on
	uint8_t index = 0;                     ///< position of the road vehicle in that wagon's list
};

/** Road vehicle rows of the last drawn train details tab, by scroll line. */
static std::vector<TrainCarriedRowLayout> _train_carried_rows;

/** Remember which road vehicle is drawn on which line of the tab being drawn. */
static void SetTrainCarriedRowLayout(int line, VehicleID part, uint8_t index)
{
	if (line < 0) return;
	if (static_cast<int>(_train_carried_rows.size()) <= line) _train_carried_rows.resize(line + 1);
	_train_carried_rows[line] = {part, index};
}

/**
 * Road vehicle drawn on this line of the last drawn train details tab, for the click handler of the
 * details window (see VehicleDetailsWindow::OnClick()). The entry is re-resolved on the wagon it was
 * recorded for, so a line which no longer lists that road vehicle (the train changed since the draw)
 * yields nothing instead of the wrong vehicle.
 * @param line The scroll line, counted the same way as GetTrainDetailsWndVScroll() counts them.
 * @return The carried road vehicle, or nullptr when there is none on that line.
 */
const Vehicle *GetTrainDetailsCarriedRowAtLine(int line)
{
	if (line < 0 || line >= static_cast<int>(_train_carried_rows.size())) return nullptr;
	const TrainCarriedRowLayout &row = _train_carried_rows[line];
	const Vehicle *part = Vehicle::GetIfValid(row.part);
	if (part == nullptr) return nullptr;

	std::vector<const Vehicle *> carried;
	RVTransportGetPartCarriedVehicles(part, carried);
	if (row.index >= carried.size()) return nullptr;
	return carried[row.index];
}

/**
 * Draw the details for the given vehicle at the given position
 *
 * @param v     current vehicle
 * @param r     the Rect to draw within
 * @param vscroll_pos Position of scrollbar
 * @param vscroll_cap Number of lines currently displayed
 * @param det_tab Selected details tab
 */
void DrawTrainDetails(const Train *v, const Rect &r, int vscroll_pos, uint16_t vscroll_cap, TrainDetailsWindowTabs det_tab)
{
	bool rtl = _current_text_dir == TD_RTL;
	int line_height = r.Height();
	int sprite_y_offset = line_height / 2;
	int text_y_offset = (line_height - GetCharacterHeight(FontSize::Normal)) / 2;

	/* The lines drawn below are counted from the first one the scrollbar shows, so the line a row
	 * ends up on is this offset minus the running position; the click handler needs it. */
	const int first_line = vscroll_pos;
	_train_carried_rows.clear();

	/* draw the first 3 details tabs */
	if (det_tab != TDW_TAB_TOTALS && det_tab != TDW_TAB_PERF && det_tab != TDW_TAB_CARRIED) {
		int bar_width = ScaleGUITrad(4);
		Rect content = rtl ? Rect{r.left, r.top, r.right - bar_width, r.bottom} : Rect{r.left + bar_width, r.top, r.right, r.bottom};
		Direction dir = rtl ? Direction::E : Direction::W;
		int x = rtl ? content.right : content.left;
		uint8_t line_number = 0;
		/* The loop below advances 'v' itself, so keep the front vehicle for the code after it. */
		const Train *front = v->First();
		for (v = front; v != nullptr && vscroll_pos > -vscroll_cap; v = GetTrainDetailsNext(v)) {
			GetCargoSummaryOfArticulatedVehicle(v, _cargo_summary);
			/* Draw company colour bar on the left edge of this unit's row */
			{
				PixelColour col = GetColourGradient(_company_colours[v->owner], Shade::Normal);
				if (!rtl) {
					GfxFillRect(r.left, r.top - line_height * vscroll_pos, r.left + bar_width - 1, r.top - line_height * vscroll_pos + line_height - 1, col);
				} else {
					GfxFillRect(r.right - bar_width, r.top - line_height * vscroll_pos, r.right - 1, r.top - line_height * vscroll_pos + line_height - 1, col);
				}
			}


			/* Draw sprites */
			uint dx = 0;
			int px = x;
			const Train *unit_first;
			const Train *unit_last;
			GetDetailsUnitRun(v, unit_first, unit_last);
			for (const Train *u = unit_first; u != nullptr; u = u->Next()) {
				Point offset;
				int width = u->GetDisplayImageWidth(&offset);
				if (vscroll_pos <= 0 && vscroll_pos > -vscroll_cap && line_number == 0) {
					int pitch = 0;
					const Engine *e = Engine::Get(u->engine_type);
					if (e->GetGRF() != nullptr) {
						pitch = ScaleSpriteTrad(e->GetGRF()->traininfo_vehicle_pitch);
					}
					PaletteID pal = u->vehstatus.Test(VehState::Crashed) ? PALETTE_CRASH : GetVehiclePalette(u);
					VehicleSpriteSeq seq;
					u->GetImage(dir, EngineImageType::InDetails, &seq);
					seq.Draw(px + (rtl ? -offset.x : offset.x), r.top - line_height * vscroll_pos + sprite_y_offset + pitch, pal, u->vehstatus.Test(VehState::Crashed));
				}
				px += rtl ? -width : width;
				dx += width;
				if (u == unit_last) break;
			}

			bool separate_sprite_row = (dx > (uint)ScaleSpriteTrad(TRAIN_DETAILS_MAX_INDENT));
			if (separate_sprite_row) {
				vscroll_pos--;
				dx = 0;
			}

			int sprite_width = std::max<int>(dx, ScaleSpriteTrad(TRAIN_DETAILS_MIN_INDENT)) + WidgetDimensions::scaled.hsep_normal;
			Rect dr = r.Indent(sprite_width, rtl);
			uint num_lines = std::max(1u, (unsigned)_cargo_summary.size());
			for (uint i = 0; i < num_lines;) {
				if (vscroll_pos <= 0 && vscroll_pos > -vscroll_cap) {
					int py = r.top - line_height * vscroll_pos + text_y_offset;
					if (i > 0 || separate_sprite_row) {
						if (vscroll_pos != 0) GfxFillRect(r.WithY(py - WidgetDimensions::scaled.matrix.top - 1, py - WidgetDimensions::scaled.matrix.top), GetColourGradient(Colours::Grey, Shade::Light));
					}
					switch (det_tab) {
						case TDW_TAB_CARGO:
							if (i < _cargo_summary.size()) {
								TrainDetailsCargoTab(&_cargo_summary[i], dr.left, dr.right, py);
							} else {
								DrawString(dr.left, dr.right, py, STR_QUANTITY_N_A, TextColour::LightBlue);
							}
							break;

						case TDW_TAB_INFO:
							if (i == 0) TrainDetailsInfoTab(v, dr.left, dr.right, py, line_number);
							break;

						case TDW_TAB_CAPACITY:
							if (i < _cargo_summary.size()) {
								TrainDetailsCapacityTab(&_cargo_summary[i], dr.left, dr.right, py);
							} else {
								DrawString(dr.left, dr.right, py, GetString(STR_VEHICLE_INFO_NO_CAPACITY, STR_EMPTY));
							}
							break;

						default: NOT_REACHED();
					}
				}
				if (det_tab != 1 || line_number >= (GetDetailsRowUnit(Train::From(v))->IsWagon() ? 0 : 2)) {
					line_number = 0;
					i++;
				} else {
					line_number++;
				}
				vscroll_pos--;
			}

			/* RoRo: the road vehicles this wagon carries are listed below its own lines. They move with
			 * the wagon when a train is split into parts or joined again, so this is what shows which
			 * vehicle really sits on which wagon. */
			std::vector<const Vehicle *> carried;
			RVTransportGetPartCarriedVehicles(v, carried);
			for (size_t i = 0; i < carried.size(); i++) {
				const int line = first_line - vscroll_pos;
				if (vscroll_pos <= 0 && vscroll_pos > -vscroll_cap) {
					const int py = r.top - line_height * vscroll_pos + text_y_offset;
					GfxFillRect(r.WithY(py - WidgetDimensions::scaled.matrix.top - 1, py - WidgetDimensions::scaled.matrix.top), GetColourGradient(Colours::Grey, Shade::Light));
					DrawString(dr.left + WidgetDimensions::scaled.framerect.left, dr.right, py, TrainDetailsCarriedVehicleLine(carried[i]));
				}
				SetTrainCarriedRowLayout(line, v->index, static_cast<uint8_t>(i));
				vscroll_pos--;
			}
		}
	} else if (det_tab == TDW_TAB_CARRIED) {
		/* RoRo: the road vehicles this train carries, one per line. Clicking a line opens the window of
		 * that vehicle (see VehicleDetailsWindow::OnClick()). */
		std::vector<const Vehicle *> carried;
		RVTransportGetCarriedVehicles(Vehicle::Get(v->index), carried);
		if (carried.empty()) {
			if (vscroll_pos <= 0 && vscroll_pos > -vscroll_cap) {
				DrawString(r.left, r.right, r.top - line_height * vscroll_pos + text_y_offset, STR_VEHICLE_DETAILS_CARRIED_ROAD_VEHICLE_NONE, TextColour::LightBlue);
			}
			vscroll_pos--;
		} else {
			for (const Vehicle *rv : carried) {
				if (vscroll_pos <= 0 && vscroll_pos > -vscroll_cap) {
					const int py = r.top - line_height * vscroll_pos + text_y_offset;
					GfxFillRect(r.WithY(py - WidgetDimensions::scaled.matrix.top - 1, py - WidgetDimensions::scaled.matrix.top), GetColourGradient(Colours::Grey, Shade::Light));
					DrawString(r.left + WidgetDimensions::scaled.framerect.left, r.right, py, TrainDetailsCarriedVehicleLine(rv));
				}
				vscroll_pos--;
			}
		}
	} else if (det_tab == TDW_TAB_PERF) {
		int y = r.top;
		int empty_weight = 0;
		int loaded_weight = 0;
		for (const Train *u = v->First(); u != nullptr; u = u->Next()) {
			const auto weight_without_cargo = u->GetWeightWithoutCargo();
			empty_weight  += weight_without_cargo;
			/* "Fully loaded" is the wagon's cargo capacity, or the road vehicles on it when those are
			 * heavier: a part never holds more tonnes than its capacity, so the larger of the two is
			 * what it weighs at most. */
			loaded_weight += weight_without_cargo + std::max<uint32_t>(u->GetCargoWeight(u->cargo_cap), RVTransportGetPartCarriedTonnes(u));
		}

		if (--vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
			DrawString(r.left, r.right, y + text_y_offset, GetString(STR_VEHICLE_DETAILS_TRAIN_TOTAL_WEIGHT, empty_weight, loaded_weight));
			y += line_height;
		}

		if (_settings_game.vehicle.train_acceleration_model != AccelerationModel::Original) {
			if (--vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
				const int empty_max_speed = GetTrainEstimatedMaxAchievableSpeed(v, empty_weight, v->GetDisplayMaxSpeed());
				const int loaded_max_speed = GetTrainEstimatedMaxAchievableSpeed(v, loaded_weight, v->GetDisplayMaxSpeed());
				DrawString(r.left, r.right, y + text_y_offset, GetString(STR_VEHICLE_DETAILS_TRAIN_MAX_SPEED, empty_max_speed, loaded_max_speed));
				y += line_height;
			}

			if (--vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
				const int64_t empty_power_weight_ratio = GetTrainPowerToWeightRatio(v, empty_weight);
				const int64_t loaded_power_weight_ratio = GetTrainPowerToWeightRatio(v, loaded_weight);
				DrawString(r.left, r.right, y + text_y_offset, GetString(STR_VEHICLE_DETAILS_TRAIN_POWER_WEIGHT_RATIO, empty_power_weight_ratio, loaded_power_weight_ratio));
				y += line_height;
			}

			if (--vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
				const int64_t empty_force_weight_ratio = GetTrainMaxTractiveEffortToWeightRatio(v, empty_weight);
				const int64_t loaded_force_weight_ratio = GetTrainMaxTractiveEffortToWeightRatio(v, loaded_weight);
				DrawString(r.left, r.right, y + text_y_offset, GetString(STR_VEHICLE_DETAILS_TRAIN_TE_WEIGHT_RATIO, empty_force_weight_ratio, loaded_force_weight_ratio));
				y += line_height;
			}
		}
	} else {
		int y = r.top;
		CargoArray act_cargo{};
		CargoArray max_cargo{};
		Money feeder_share = 0;

		for (const Train *u = v->First(); u != nullptr; u = u->Next()) {
			act_cargo[u->cargo_type] += RVTransportGetPartCargoAmount(u);
			max_cargo[u->cargo_type] += u->cargo_cap;
			feeder_share             += u->cargo.GetFeederShare();
		}

		if (--vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
			DrawString(r.left, r.right, y + text_y_offset, STR_VEHICLE_DETAILS_TRAIN_TOTAL_CAPACITY_TEXT);
			y += line_height;
		}

		/* Indent the total cargo capacity details */
		Rect ir = r.Indent(WidgetDimensions::scaled.hsep_indent, rtl);
		for (const CargoSpec *cs : _sorted_cargo_specs) {
			CargoType c = cs->Index();
			if (max_cargo[c] > 0 && --vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
				format_buffer str;
				if (FreightWagonMult(c) > 1) {
					AppendStringInPlace(str, STR_VEHICLE_DETAILS_TRAIN_TOTAL_CAPACITY_MULT, c, act_cargo[c], c, max_cargo[c], _settings_game.vehicle.freight_trains);
				} else {
					AppendStringInPlace(str, STR_VEHICLE_DETAILS_TRAIN_TOTAL_CAPACITY, c, act_cargo[c], c, max_cargo[c]);
				}
				DrawString(ir.left, ir.right, y + text_y_offset, str);
				y += line_height;
			}
		}

		if (--vscroll_pos < 0 && vscroll_pos >= -vscroll_cap) {
			DrawString(r.left, r.right, y + text_y_offset, GetString(STR_VEHICLE_INFO_FEEDER_CARGO_VALUE, feeder_share));
		}
	}
}
