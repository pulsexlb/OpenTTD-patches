/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file station_gui.cpp The GUI for stations. */

#include "stdafx.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "debug.h"
#include "gui.h"
#include "querystring_gui.h"
#include "textbuf_gui.h"
#include "company_func.h"
#include "command_func.h"
#include "vehicle_gui.h"
#include "cargotype.h"
#include "station_gui.h"
#include "rail_platform_geometry.h"
#include "strings_func.h"
#include "string_func.h"
#include "window_func.h"
#include "viewport_func.h"
#include "dropdown_type.h"
#include "dropdown_func.h"
#include "station_base.h"
#include "station_cmd.h"
#include "airport_cmd.h"
#include "waypoint_base.h"
#include "tilehighlight_func.h"
#include "company_base.h"
#include "sortlist_type.h"
#include "core/geometry_func.hpp"
#include "vehiclelist.h"
#include "sound_func.h"
#include "town.h"
#include "linkgraph/linkgraph.h"
#include "zoom_func.h"
#include "departures_gui.h"
#include "graph_gui.h"
#include "zoning.h"
#include "newgrf_debug.h"
#include "roadveh.h"
#include "cheat_func.h"
#include "newgrf_callbacks.h"
#include "newgrf_cargo.h"
#include "core/format.hpp"
#include "3rdparty/robin_hood/robin_hood.h"

#include "widgets/misc_widget.h"
#include "widgets/station_widget.h"
#include "widgets/misc_widget.h"

#include "table/strings.h"

#include "dropdown_common_type.h"

#include <chrono>
#include <cstdio>
#include <set>
#include <vector>

#include "passenger_journey.h"
#include "passenger_query.h"
#include "palette_func.h"
#include "vehicle_func.h"
#include "train.h"
#include "safeguards.h"


enum StationRatingTooltipMode {
	SRTM_OFF,
	SRTM_SIMPLE,
	SRTM_DETAILED,
};

struct StationTypeFilter
{
	using StationType = Station;

	static bool IsValidID(StationID id) { return Station::IsValidID(id); }
	static bool IsValidBaseStation(const BaseStation *st) { return Station::IsExpected(st); }
	static bool IsAcceptableWaypointTile(TileIndex) { return false; }
	static constexpr bool IsWaypoint() { return false; }
};

template <bool ROAD, TileType TILE_TYPE>
struct GenericWaypointTypeFilter
{
	using StationType = Waypoint;

	static bool IsValidID(StationID id) { return Waypoint::IsValidID(id) && HasBit(Waypoint::Get(id)->waypoint_flags, WPF_ROAD) == ROAD; }
	static bool IsValidBaseStation(const BaseStation *st) { return Waypoint::IsExpected(st) && HasBit(Waypoint::From(st)->waypoint_flags, WPF_ROAD) == ROAD; }
	static bool IsAcceptableWaypointTile(TileIndex tile) { return IsTileType(tile, TILE_TYPE); }
	static constexpr bool IsWaypoint() { return true; }
};
using RailWaypointTypeFilter = GenericWaypointTypeFilter<false, TileType::Railway>;
using RoadWaypointTypeFilter = GenericWaypointTypeFilter<true, TileType::Road>;

/**
 * Calculates and draws the accepted or supplied cargo around the selected tile(s)
 * @param r Rect where the string is to be drawn.
 * @param sct which type of cargo is to be displayed (passengers/non-passengers)
 * @param rad radius around selected tile(s) to be searched
 * @param supplies if supplied cargoes should be drawn, else accepted cargoes
 * @return Returns the y value below the string that was drawn
 */
int DrawStationCoverageAreaText(const Rect &r, StationCoverageType sct, int rad, bool supplies)
{
	TileIndex tile = TileVirtXY(_thd.pos.x, _thd.pos.y);
	CargoTypes cargo_mask{};
	const bool line = (_thd.drawstyle & HT_DRAG_MASK) == HT_LINE && _thd.select_proc == DDSP_DIAGONAL_STATION;
	BitmapTileArea coverage;
	int width = _thd.size.x / TILE_SIZE;
	int height = _thd.size.y / TILE_SIZE;
	if (line && _thd.selend.x != -1) {
		const TileIndex start = TileVirtXY(_thd.selstart.x, _thd.selstart.y);
		const TileIndex end = TileVirtXY(_thd.selend.x, _thd.selend.y);
		const auto pieces = GetDiagonalStationDrag(start, end, static_cast<Track>(_thd.drawstyle & HT_DIR_MASK));
		if (!pieces.empty()) {
			coverage.Initialize(TileArea(start, end).Expand(rad));
			for (const auto &piece : pieces) coverage.SetTiles(TileArea(piece.tile, 1, 1).Expand(rad));
			tile = coverage.tile;
			width = coverage.w;
			height = coverage.h;
			rad = 0;
		}
	}
	if ((_thd.drawstyle == HT_RECT && tile < Map::Size()) || !coverage.IsEmpty()) {
		CargoArray cargoes{};
		if (supplies) {
			cargoes = GetProductionAroundTiles(tile, width, height, rad, line ? &coverage : nullptr);
		} else {
			cargoes = GetAcceptanceAroundTiles(tile, width, height, rad, line ? &coverage : nullptr).first;
		}

		/* Convert cargo counts to a set of cargo bits, and draw the result. */
		for (CargoType cargo : EnumRange(NUM_CARGO)) {
			switch (sct) {
				case SCT_PASSENGERS_ONLY: if (!IsCargoInClass(cargo, CargoClass::Passengers)) continue; break;
				case SCT_NON_PASSENGERS_ONLY: if (IsCargoInClass(cargo, CargoClass::Passengers)) continue; break;
				case SCT_ALL: break;
				default: NOT_REACHED();
			}
			if (cargoes[cargo] >= (supplies ? 1U : 8U)) cargo_mask.Set(cargo);
		}
	}
	return DrawStringMultiLine(r, GetString(supplies ? STR_STATION_BUILD_SUPPLIES_CARGO : STR_STATION_BUILD_ACCEPTS_CARGO, cargo_mask));
}

/**
 * Find stations adjacent to the current tile highlight area, so that existing coverage
 * area can be drawn.
 */
template <typename T>
void FindStationsAroundSelection()
{
	/* With distant join we don't know which station will be selected, so don't show any */
	if (_ctrl_pressed) {
		SetViewportCatchmentSpecializedStation<typename T::StationType>(nullptr, true);
		return;
	}

	/* Tile area for TileHighlightData */
	TileArea location(TileVirtXY(_thd.pos.x, _thd.pos.y), _thd.size.x / TILE_SIZE - 1, _thd.size.y / TILE_SIZE - 1);

	if constexpr (std::is_same_v<T, StationTypeFilter>) {
		if (_underground_rail_view && GetTileMaxZ(location.tile) > _rail_slice_level) {
			TileArea footprint(location.tile, std::max(1, _thd.size.x / int(TILE_SIZE)), std::max(1, _thd.size.y / int(TILE_SIZE)));
			Station *adjacent = nullptr;
			auto result = FindAdjacentUndergroundStation(footprint, _rail_slice_level, _local_company, adjacent);
			SetViewportCatchmentSpecializedStation<Station>(result.Succeeded() ? adjacent : nullptr, true);
			return;
		}
	}
	/* If the current tile is already a station, then it must be the nearest station. */
	if (IsTileType(location.tile, TileType::Station) && GetTileOwner(location.tile) == _local_company) {
		typename T::StationType *st = T::StationType::GetByTile(location.tile);
		if (st != nullptr && T::IsValidBaseStation(st)) {
			SetViewportCatchmentSpecializedStation<typename T::StationType>(st, true);
			return;
		}
	}

	/* Extended area by one tile */
	uint x = TileX(location.tile);
	uint y = TileY(location.tile);

	/* Waypoints can only be built on existing rail/road tiles, so don't extend area if not highlighting a rail tile. */
	int max_c = T::IsWaypoint() && !T::IsAcceptableWaypointTile(location.tile) ? 0 : 1;
	TileArea ta(TileXY(std::max<int>(0, x - max_c), std::max<int>(0, y - max_c)), TileXY(std::min<int>(Map::MaxX(), x + location.w + max_c), std::min<int>(Map::MaxY(), y + location.h + max_c)));

	typename T::StationType *adjacent = nullptr;

	/* Direct loop instead of ForAllStationsAroundTiles as we are not interested in catchment area */
	for (TileIndex tile : ta) {
		if (IsTileType(tile, TileType::Station) && GetTileOwner(tile) == _local_company) {
			typename T::StationType *st = T::StationType::GetByTile(tile);
			if (st == nullptr || !T::IsValidBaseStation(st)) continue;
			if (adjacent != nullptr && st != adjacent) {
				/* Multiple nearby, distant join is required. */
				adjacent = nullptr;
				break;
			}
			adjacent = st;
		}
	}
	SetViewportCatchmentSpecializedStation<typename T::StationType>(adjacent, true);
}

/**
 * Check whether we need to redraw the station coverage text.
 * If it is needed actually make the window for redrawing.
 * @param w the window to check.
 */
void CheckRedrawStationCoverage(Window *w)
{
	/* Test if ctrl state changed */
	static bool _last_ctrl_pressed;
	if (_ctrl_pressed != _last_ctrl_pressed) {
		_thd.dirty = 0xff;
		_last_ctrl_pressed = _ctrl_pressed;
	}

	if (_thd.dirty & 1) {
		_thd.dirty &= ~1;
		w->SetDirty();

		if (_settings_client.gui.station_show_coverage && _thd.drawstyle == HT_RECT) {
			FindStationsAroundSelection<StationTypeFilter>();
		}
	}
}

bool CheckRedrawWaypointCoverageCommon(Window *w)
{
	/* Test if ctrl state changed */
	static bool _last_ctrl_pressed;
	if (_ctrl_pressed != _last_ctrl_pressed) {
		_thd.dirty = 0xff;
		_last_ctrl_pressed = _ctrl_pressed;
	}

	if (_thd.dirty & 1) {
		_thd.dirty &= ~1;
		w->SetDirty();

		if (_thd.drawstyle == HT_RECT) {
			return true;
		}
	}

	return false;
}

void CheckRedrawRailWaypointCoverage(Window *w)
{
	if (CheckRedrawWaypointCoverageCommon(w)) FindStationsAroundSelection<RailWaypointTypeFilter>();
}

void CheckRedrawRoadWaypointCoverage(Window *w)
{
	if (CheckRedrawWaypointCoverageCommon(w)) FindStationsAroundSelection<RoadWaypointTypeFilter>();
}

/**
 * Draw small boxes of cargo amount and ratings data at the given
 * coordinates. If amount exceeds 576 units, it is shown 'full', same
 * goes for the rating: at above 90% orso (224) it is also 'full'
 *
 * @param left   left most coordinate to draw the box at
 * @param right  right most coordinate to draw the box at
 * @param y      coordinate to draw the box at
 * @param cargo  Cargo type
 * @param amount Cargo amount
 * @param rating ratings data for that particular cargo
 */
static void StationsWndShowStationRating(int left, int right, int y, CargoType cargo, uint amount, uint8_t rating)
{
	static const uint units_full  = 576; ///< number of units to show station as 'full'
	static const uint rating_full = 224; ///< rating needed so it is shown as 'full'

	const CargoSpec *cs = CargoSpec::Get(cargo);
	if (!cs->IsValid()) return;

	int padding = ScaleGUITrad(1);
	int width = right - left;
	PixelColour colour = cs->rating_colour;
	TextColour tc = GetContrastColour(colour);
	uint w = std::min(amount + 5, units_full) * width / units_full;

	int height = GetCharacterHeight(FontSize::Small) + padding - 1;

	if (amount > 30) {
		/* Draw total cargo (limited) on station */
		GfxFillRect(left, y, left + w - 1, y + height, colour);
	} else {
		/* Draw a (scaled) one pixel-wide bar of additional cargo meter, useful
		 * for stations with only a small amount (<=30) */
		uint rest = ScaleGUITrad(amount) / 5;
		if (rest != 0) {
			GfxFillRect(left, y + height - rest, left + padding - 1, y + height, colour);
		}
	}

	DrawString(left + padding, right, y, cs->abbrev, tc, {AlignmentH::Centre, AlignmentV::Middle}, false, FontSize::Small);

	/* Draw green/red ratings bar (fits under the waiting bar) */
	y += height + padding + 1;
	GfxFillRect(left + padding, y, right - padding - 1, y + padding - 1, PC_RED);
	w = std::min<uint>(rating, rating_full) * (width - padding - padding) / rating_full;
	if (w != 0) GfxFillRect(left + padding, y, left + w - 1, y + padding - 1, PC_GREEN);
}

typedef GUIList<const Station*, const CargoTypes &> GUIStationList;

/**
 * The list of stations per company.
 */
class CompanyStationsWindow : public Window {
protected:
	/** Runtime saved values. */
	struct FilterState {
		Listing last_sorting;
		StationFacilities facilities; ///< types of stations of interest
		bool include_no_rating; ///< Whether we should include stations with no cargo rating.
		CargoTypes cargoes; ///< bitmap of cargo types to include
	};

	static inline FilterState initial_state = {
		{false, 0},
		{StationFacility::Train, StationFacility::TruckStop, StationFacility::BusStop, StationFacility::Airport, StationFacility::Dock},
		true,
		ALL_CARGOTYPES,
	};

	/** Strings describing how stations are sorted. */
	static inline const StringID sorter_names[] = {
		STR_SORT_BY_NAME,
		STR_SORT_BY_FACILITY,
		STR_SORT_BY_WAITING_TOTAL,
		STR_SORT_BY_WAITING_AVAILABLE,
		STR_SORT_BY_RATING_MAX,
		STR_SORT_BY_RATING_MIN,
		STR_SORT_BY_VEHICLES_CALLING,
	};
	static const std::initializer_list<GUIStationList::SortFunction * const> sorter_funcs; ///< Functions to sort stations.

	static robin_hood::unordered_flat_map<StationID, uint> station_vehicle_calling_counts;

	StringFilter string_filter{}; ///< Filter for name
	QueryString name_editbox; ///< Filter editbox

	FilterState filter{};
	GUIStationList stations{filter.cargoes};
	Scrollbar *vscroll = nullptr;
	uint rating_width = 0;
	bool filter_expanded = false;
	std::array<uint16_t, NUM_CARGO> stations_per_cargo_type{}; ///< Number of stations with a rating for each cargo type.
	uint16_t stations_per_cargo_type_no_rating = 0; ///< Number of stations without a rating.

	/**
	 * (Re)Build station list
	 *
	 * @param owner company whose stations are to be in list
	 */
	void BuildStationsList(const Owner owner)
	{
		if (!this->stations.NeedRebuild()) return;

		Debug(misc, 3, "Building station list for company {}", owner);

		this->stations.clear();
		this->stations_per_cargo_type.fill(0);
		this->stations_per_cargo_type_no_rating = 0;

		for (const Station *st : Station::Iterate()) {
			if (this->filter.facilities.Any(st->facilities)) { // only stations with selected facilities
				if (st->owner == owner || (st->owner == OWNER_NONE && HasStationInUse(st->index, true, owner))) {
					this->string_filter.ResetState();
					this->string_filter.AddLine(st->GetCachedName());
					if (!this->string_filter.GetState()) continue;

					bool has_rating = false;
					/* Add to the station/cargo counts. */
					for (CargoType cargo : EnumRange(NUM_CARGO)) {
						if (st->goods[cargo].HasRating()) this->stations_per_cargo_type[cargo]++;
					}
					for (CargoType cargo : EnumRange(NUM_CARGO)) {
						if (st->goods[cargo].HasRating()) {
							has_rating = true;
							if (this->filter.cargoes.Test(cargo)) {
								this->stations.push_back(st);
								break;
							}
						}
					}
					/* Stations with no cargo rating. */
					if (!has_rating) {
						if (this->filter.include_no_rating) this->stations.push_back(st);
						this->stations_per_cargo_type_no_rating++;
					}
				}
			}
		}

		this->stations.RebuildDone();

		this->vscroll->SetCount(this->stations.size()); // Update the scrollbar
	}

	/** Sort stations by their name. @copydoc GUIList::SorterWithFilter */
	static bool StationNameSorter(const Station * const &a, const Station * const &b, [[maybe_unused]] const CargoTypes &filter)
	{
		int r = StrNaturalCompare(a->GetCachedName(), b->GetCachedName()); // Sort by name (natural sorting).
		if (r == 0) return a->index < b->index;
		return r < 0;
	}

	/** Sort stations by their type. @copydoc GUIList::SorterWithFilter */
	static bool StationTypeSorter(const Station * const &a, const Station * const &b, [[maybe_unused]] const CargoTypes &filter)
	{
		return a->facilities < b->facilities;
	}

	/** Sort stations by their waiting cargo. @copydoc GUIList::SorterWithFilter */
	static bool StationWaitingTotalSorter(const Station * const &a, const Station * const &b, const CargoTypes &filter)
	{
		int diff = 0;

		for (CargoType cargo : filter) {
			diff += a->goods[cargo].CargoTotalCount() - b->goods[cargo].CargoTotalCount();
		}

		return diff < 0;
	}

	/** Sort stations by their available waiting cargo. @copydoc GUIList::SorterWithFilter */
	static bool StationWaitingAvailableSorter(const Station * const &a, const Station * const &b, const CargoTypes &filter)
	{
		int diff = 0;

		for (CargoType cargo : filter) {
			diff += a->goods[cargo].CargoAvailableCount() - b->goods[cargo].CargoAvailableCount();
		}

		return diff < 0;
	}

	/** Sort stations by their rating. @copydoc GUIList::SorterWithFilter */
	static bool StationRatingMaxSorter(const Station * const &a, const Station * const &b, const CargoTypes &filter)
	{
		uint8_t maxr1 = 0;
		uint8_t maxr2 = 0;

		for (CargoType cargo : filter) {
			if (a->goods[cargo].HasRating()) maxr1 = std::max(maxr1, a->goods[cargo].rating);
			if (b->goods[cargo].HasRating()) maxr2 = std::max(maxr2, b->goods[cargo].rating);
		}

		return maxr1 < maxr2;
	}

	/** Sort stations by their rating. @copydoc GUIList::SorterWithFilter */
	static bool StationRatingMinSorter(const Station * const &a, const Station * const &b, const CargoTypes &filter)
	{
		uint8_t minr1 = 255;
		uint8_t minr2 = 255;

		for (CargoType cargo : filter) {
			if (a->goods[cargo].HasRating()) minr1 = std::min(minr1, a->goods[cargo].rating);
			if (b->goods[cargo].HasRating()) minr2 = std::min(minr2, b->goods[cargo].rating);
		}

		return minr1 > minr2;
	}

	static void PrepareStationVehiclesCallingSorter(StationFacilities facilities)
	{
		station_vehicle_calling_counts.clear();

		auto can_vehicle_use_facility = [&](const Vehicle *v) -> bool {
			switch (v->type) {
				case VehicleType::Train:
					return facilities.Test(StationFacility::Train);

				case VehicleType::Road:
					return facilities.Test(RoadVehicle::From(v)->IsBus() ? StationFacility::BusStop : StationFacility::TruckStop);

				case VehicleType::Aircraft:
					return facilities.Test(StationFacility::Airport);

				case VehicleType::Ship:
					return facilities.Test(StationFacility::Dock);

				default:
					return false;
			}
		};

		robin_hood::unordered_flat_set<StationID> seen_stations;
		for (const OrderList *l : OrderList::Iterate()) {
			if (facilities != StationFacilities{ StationFacility::Train, StationFacility::TruckStop, StationFacility::BusStop, StationFacility::Airport, StationFacility::Dock }) {
				/* Player-created schedule lists may have no vehicles at all. */
				const Vehicle *first_shared = l->GetFirstSharedVehicle();
				if (first_shared == nullptr || !can_vehicle_use_facility(first_shared)) continue;
			}

			seen_stations.clear();
			for (const Order *order : l->Orders()) {
				if (order->IsType(OT_GOTO_STATION) || order->IsType(OT_IMPLICIT)) {
					seen_stations.insert(order->GetDestination().ToStationID());
				}
			}
			if (!seen_stations.empty()) {
				uint vehicles = l->GetNumVehicles();
				for (StationID id : seen_stations) {
					station_vehicle_calling_counts[id] += vehicles;
				}
			}
		}
	}

	/** Sort stations by the number of vehicles calling */
	static bool StationVehiclesCallingSorter(const Station * const &a, const Station * const &b, const CargoTypes &)
	{
		auto get_count = [](const Station * const &st) {
			auto iter = station_vehicle_calling_counts.find(st->index);
			return iter != station_vehicle_calling_counts.end() ? iter->second : 0;
		};

		return get_count(a) < get_count(b);
	}

	/** Sort the stations list */
	void SortStationsList()
	{
		if (this->sorter_funcs.begin()[this->stations.SortType()] == &StationVehiclesCallingSorter && this->stations.WouldSort()) {
			PrepareStationVehiclesCallingSorter(this->filter.facilities);
		}
		if (!this->stations.Sort()) return;

		/* Set the modified widget dirty */
		this->SetWidgetDirty(WID_STL_LIST);
	}

public:
	CompanyStationsWindow(WindowDesc &desc, WindowNumber window_number) : Window(desc), name_editbox(MAX_LENGTH_STATION_NAME_CHARS * MAX_CHAR_LENGTH, MAX_LENGTH_STATION_NAME_CHARS)
	{
		this->invalidation_policy = WindowInvalidationPolicy::NoQueue;

		/* Load initial filter state. */
		this->filter = CompanyStationsWindow::initial_state;
		if (this->filter.cargoes == ALL_CARGOTYPES) this->filter.cargoes = _cargo_mask;

		this->stations.SetListing(this->filter.last_sorting);
		this->stations.SetSortFuncs(CompanyStationsWindow::sorter_funcs);
		this->stations.ForceRebuild();
		this->stations.NeedResort();
		this->SortStationsList();

		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_STL_SCROLLBAR);
		this->FinishInitNested(window_number);
		this->owner = (Owner)this->window_number;

		this->querystrings[WID_STL_FILTER] = &this->name_editbox;
		this->name_editbox.cancel_button = QueryString::ACTION_CLEAR;

		if (this->filter.cargoes == ALL_CARGOTYPES) this->filter.cargoes = _cargo_mask;

		for (StationFacility facil : this->filter.facilities.IterateSetBits()) {
			this->LowerWidget(WID_STL_TRAIN + to_underlying(facil));
		}

		this->GetWidget<NWidgetCore>(WID_STL_SORTDROPBTN)->SetString(CompanyStationsWindow::sorter_names[this->stations.SortType()]);
	}

	void Close(int data = 0) override
	{
		/* Save filter state. */
		this->filter.last_sorting = this->stations.GetListing();
		CompanyStationsWindow::initial_state = this->filter;
		this->Window::Close(data);
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_STL_SORTBY: {
				Dimension d = GetStringBoundingBox(this->GetWidget<NWidgetCore>(widget)->GetString());
				d.width += padding.width + Window::SortButtonWidth() * 2; // Doubled since the string is centred and it also looks better.
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_STL_SORTDROPBTN: {
				Dimension d = GetStringListBoundingBox(CompanyStationsWindow::sorter_names);
				d.width += padding.width;
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_STL_LIST:
				fill.height = resize.height = std::max(GetCharacterHeight(FontSize::Normal), GetCharacterHeight(FontSize::Small) + ScaleGUITrad(3));
				size.height = padding.height + 5 * resize.height;

				/* Determine appropriate width for mini station rating graph */
				this->rating_width = 0;
				for (const CargoSpec *cs : _sorted_standard_cargo_specs) {
					this->rating_width = std::max(this->rating_width, GetStringBoundingBox(cs->abbrev, FontSize::Small).width);
				}
				/* Approximately match original 16 pixel wide rating bars by multiplying string width by 1.6 */
				this->rating_width = this->rating_width * 16 / 10;
				break;
		}
	}

	void OnPaint() override
	{
		this->BuildStationsList((Owner)this->window_number);
		this->SortStationsList();

		this->DrawWidgets();
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		switch (widget) {
			case WID_STL_SORTBY:
				/* draw arrow pointing up/down for ascending/descending sorting */
				this->DrawSortButton(WID_STL_SORTBY, this->stations.IsDescSortOrder());
				break;

			case WID_STL_LIST: {
				bool rtl = _current_text_dir == TD_RTL;
				Rect tr = r.Shrink(WidgetDimensions::scaled.framerect);
				uint line_height = this->GetWidget<NWidgetBase>(widget)->resize_y;
				/* Spacing between station name and first rating graph. */
				int text_spacing = WidgetDimensions::scaled.hsep_wide;
				/* Spacing between additional rating graphs. */
				int rating_spacing = WidgetDimensions::scaled.hsep_normal;

				auto [first, last] = this->vscroll->GetVisibleRangeIterators(this->stations);
				for (auto it = first; it != last; ++it) {
					const Station *st = *it;
					assert(st->xy != INVALID_TILE);

					/* Do not do the complex check HasStationInUse here, it may be even false
					 * when the order had been removed and the station list hasn't been removed yet */
					assert(st->owner == owner || st->owner == OWNER_NONE);

					int x = DrawString(tr.left, tr.right, tr.top + (line_height - GetCharacterHeight(FontSize::Normal)) / 2, GetString(STR_STATION_LIST_STATION, st->index, st->facilities));
					x += rtl ? -text_spacing : text_spacing;

					/* show cargo waiting and station ratings */
					for (const CargoSpec *cs : _sorted_standard_cargo_specs) {
						CargoType cargo_type = cs->Index();
						if (st->goods[cargo_type].HasRating()) {
							/* For RTL we work in exactly the opposite direction. So
							 * decrement the space needed first, then draw to the left
							 * instead of drawing to the left and then incrementing
							 * the space. */
							if (rtl) {
								x -= rating_width + rating_spacing;
								if (x < tr.left) break;
							}
							StationsWndShowStationRating(x, x + rating_width, tr.top, cargo_type, st->goods[cargo_type].CargoTotalCount(), st->goods[cargo_type].rating);
							if (!rtl) {
								x += rating_width + rating_spacing;
								if (x > tr.right) break;
							}
						}
					}
					tr.top += line_height;
				}

				if (this->vscroll->GetCount() == 0) { // company has no stations
					DrawString(tr.left, tr.right, tr.top + (line_height - GetCharacterHeight(FontSize::Normal)) / 2, STR_STATION_LIST_NONE);
					return;
				}
				break;
			}
		}
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_STL_CAPTION) {
			return GetString(STR_STATION_LIST_CAPTION, this->window_number, this->vscroll->GetCount());
		}

		if (widget == WID_STL_CARGODROPDOWN) {
			if (this->filter.cargoes.None()) return GetString(this->filter.include_no_rating ? STR_STATION_LIST_CARGO_FILTER_ONLY_NO_RATING : STR_STATION_LIST_CARGO_FILTER_NO_CARGO_TYPES);
			if (this->filter.cargoes == _cargo_mask) return GetString(this->filter.include_no_rating ? STR_STATION_LIST_CARGO_FILTER_ALL_AND_NO_RATING : STR_CARGO_TYPE_FILTER_ALL);
			if (HasExactlyOneBit(this->filter.cargoes) && !this->filter.include_no_rating) return GetString(CargoSpec::Get(*this->filter.cargoes.begin())->name);
			return GetString(STR_STATION_LIST_CARGO_FILTER_MULTIPLE);
		}

		return this->Window::GetWidgetString(widget, stringid);
	}

	DropDownList BuildCargoDropDownList(bool expanded) const
	{
		/* Define a custom item consisting of check mark, count string, icon and name string. */
		using DropDownListCargoItem = DropDownCheck<DropDownString<DropDownListIconItem, FontSize::Small, true>>;

		DropDownList list;
		list.push_back(MakeDropDownListStringItem(STR_STATION_LIST_CARGO_FILTER_SELECT_ALL, CargoFilterCriteria::CF_SELECT_ALL));
		list.push_back(MakeDropDownListDividerItem());

		bool any_hidden = false;

		uint16_t count = this->stations_per_cargo_type_no_rating;
		if (count == 0 && !expanded) {
			any_hidden = true;
		} else {
			list.push_back(std::make_unique<DropDownString<DropDownListCheckedItem, FontSize::Small, true>>(fmt::format("{}", count), 0, this->filter.include_no_rating, GetString(STR_STATION_LIST_CARGO_FILTER_NO_RATING), CargoFilterCriteria::CF_NO_RATING, false, count == 0));
		}

		Dimension d = GetLargestCargoIconSize();
		for (const CargoSpec *cs : _sorted_cargo_specs) {
			count = this->stations_per_cargo_type[cs->Index()];
			if (count == 0 && !expanded) {
				any_hidden = true;
			} else {
				list.push_back(std::make_unique<DropDownListCargoItem>(this->filter.cargoes.Test(cs->Index()), fmt::format("{}", count), d, cs->GetCargoIcon(), PAL_NONE, GetString(cs->name), cs->Index(), false, count == 0));
			}
		}

		if (!expanded && any_hidden) {
			if (list.size() > 2) list.push_back(MakeDropDownListDividerItem());
			list.push_back(MakeDropDownListStringItem(STR_STATION_LIST_CARGO_FILTER_EXPAND, CargoFilterCriteria::CF_EXPAND_LIST));
		}

		return list;
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_STL_LIST: {
				auto it = this->vscroll->GetScrolledItemFromWidget(this->stations, pt.y, this, WID_STL_LIST, WidgetDimensions::scaled.framerect.top);
				if (it == this->stations.end()) return; // click out of list bound

				const Station *st = *it;
				/* do not check HasStationInUse - it is slow and may be invalid */
				assert(st->owner == (Owner)this->window_number || st->owner == OWNER_NONE);

				if (_ctrl_pressed) {
					ShowExtraViewportWindow(st->xy);
				} else {
					ScrollMainWindowToTile(st->xy);
				}
				break;
			}

			case WID_STL_TRAIN:
			case WID_STL_TRUCK:
			case WID_STL_BUS:
			case WID_STL_AIRPLANE:
			case WID_STL_SHIP:
				if (_ctrl_pressed) {
					this->filter.facilities.Flip(static_cast<StationFacility>(widget - WID_STL_TRAIN));
					this->ToggleWidgetLoweredState(widget);
				} else {
					for (StationFacility facil : this->filter.facilities.IterateSetBits()) {
						this->RaiseWidget(WID_STL_TRAIN + to_underlying(facil));
					}
					this->filter.facilities = static_cast<StationFacility>(widget - WID_STL_TRAIN);
					this->LowerWidget(widget);
				}
				this->stations.ForceRebuild();
				this->SetDirty();
				SndClickBeep();
				break;

			case WID_STL_FACILALL:
				for (WidgetID i = WID_STL_TRAIN; i <= WID_STL_SHIP; i++) {
					this->LowerWidget(i);
				}

				this->filter.facilities = {StationFacility::Train, StationFacility::TruckStop, StationFacility::BusStop, StationFacility::Airport, StationFacility::Dock};
				this->stations.ForceRebuild();
				this->SetDirty();
				break;

			case WID_STL_SORTBY: // flip sorting method asc/desc
				this->stations.ToggleSortOrder();
				this->SetDirty();
				break;

			case WID_STL_SORTDROPBTN: // select sorting criteria dropdown menu
				ShowDropDownMenu(this, CompanyStationsWindow::sorter_names, this->stations.SortType(), WID_STL_SORTDROPBTN, 0, 0);
				break;

			case WID_STL_CARGODROPDOWN: {
				static std::string cargo_filter;
				this->filter_expanded = false;
				ShowDropDownList(this, this->BuildCargoDropDownList(this->filter_expanded), -1, widget, 0, {DropDownOption::Persist, DropDownOption::Filterable}, &cargo_filter);
				break;
			}
		}
	}

	void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		if (widget == WID_STL_SORTDROPBTN) {
			if (this->stations.SortType() != index) {
				this->stations.SetSortType(index);

				/* Display the current sort variant */
				this->GetWidget<NWidgetCore>(WID_STL_SORTDROPBTN)->SetString(CompanyStationsWindow::sorter_names[this->stations.SortType()]);

				this->SetDirty();
			}
		}

		if (widget == WID_STL_CARGODROPDOWN) {
			FilterState oldstate = this->filter;

			if (index >= 0 && index < NUM_CARGO) {
				if (_ctrl_pressed) {
					this->filter.cargoes.Flip(static_cast<CargoType>(index));
				} else {
					this->filter.cargoes = static_cast<CargoType>(index);
					this->filter.include_no_rating = false;
				}
			} else if (index == CargoFilterCriteria::CF_NO_RATING) {
				if (_ctrl_pressed) {
					this->filter.include_no_rating = !this->filter.include_no_rating;
				} else {
					this->filter.include_no_rating = true;
					this->filter.cargoes.Reset();
				}
			} else if (index == CargoFilterCriteria::CF_SELECT_ALL) {
				this->filter.cargoes = _cargo_mask;
				this->filter.include_no_rating = true;
			} else if (index == CargoFilterCriteria::CF_EXPAND_LIST) {
				this->filter_expanded = true;
				ReplaceDropDownList(this, this->BuildCargoDropDownList(this->filter_expanded));
				return;
			}

			if (oldstate.cargoes != this->filter.cargoes || oldstate.include_no_rating != this->filter.include_no_rating) {
				this->stations.ForceRebuild();
				this->SetDirty();

				/* Only refresh the list if it's changed. */
				if (_ctrl_pressed) ReplaceDropDownList(this, this->BuildCargoDropDownList(this->filter_expanded));
			}

			/* Always close the list if ctrl is not pressed. */
			if (!_ctrl_pressed) HideDropDownMenu(this);
		}
	}

	void OnGameTick() override
	{
		if (this->stations.NeedResort()) {
			Debug(misc, 3, "Periodic rebuild station list company {}", this->window_number);
			this->SetDirty();
		}
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_STL_LIST, WidgetDimensions::scaled.framerect.Vertical());
	}

	void OnEditboxChanged(WidgetID wid) override
	{
		if (wid == WID_STL_FILTER) {
			this->string_filter.SetFilterTerm(this->name_editbox.text.GetText());
			this->InvalidateData(TDIWD_FORCE_REBUILD);
		}
	}

	/**
	 * Some data on this window has become invalid.
	 * @param data Information about the changed data.
	 * @param gui_scope Whether the call is done from GUI scope. You may not do everything when not in GUI scope. See #InvalidateWindowData() for details.
	 */
	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (data == 0) {
			/* This needs to be done in command-scope to enforce rebuilding before resorting invalid data */
			this->stations.ForceRebuild();
		} else {
			this->stations.ForceResort();
		}
	}
};

robin_hood::unordered_flat_map<StationID, uint> CompanyStationsWindow::station_vehicle_calling_counts;

/* Available station sorting functions */
const std::initializer_list<GUIStationList::SortFunction * const> CompanyStationsWindow::sorter_funcs = {
	&StationNameSorter,
	&StationTypeSorter,
	&StationWaitingTotalSorter,
	&StationWaitingAvailableSorter,
	&StationRatingMaxSorter,
	&StationRatingMinSorter,
	&StationVehiclesCallingSorter
};

static constexpr std::initializer_list<NWidgetPart> _nested_company_stations_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_STL_CAPTION),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_STL_TRAIN), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetStringTip(STR_TRAIN, STR_STATION_LIST_USE_CTRL_TO_SELECT_MORE_TOOLTIP), SetFill(0, 1),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_STL_TRUCK), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetStringTip(STR_LORRY, STR_STATION_LIST_USE_CTRL_TO_SELECT_MORE_TOOLTIP), SetFill(0, 1),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_STL_BUS), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetStringTip(STR_BUS, STR_STATION_LIST_USE_CTRL_TO_SELECT_MORE_TOOLTIP), SetFill(0, 1),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_STL_SHIP), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetStringTip(STR_SHIP, STR_STATION_LIST_USE_CTRL_TO_SELECT_MORE_TOOLTIP), SetFill(0, 1),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_STL_AIRPLANE), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetStringTip(STR_PLANE, STR_STATION_LIST_USE_CTRL_TO_SELECT_MORE_TOOLTIP), SetFill(0, 1),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_STL_FACILALL), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetStringTip(STR_ABBREV_ALL, STR_STATION_LIST_SELECT_ALL_FACILITIES_TOOLTIP), SetTextStyle(TextColour::Black, FontSize::Small), SetFill(0, 1),
		NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(5, 0), SetFill(0, 1), EndContainer(),
		NWidget(WWT_DROPDOWN, Colours::Grey, WID_STL_CARGODROPDOWN), SetFill(1, 0), SetToolTip(STR_STATION_LIST_USE_CTRL_TO_SELECT_MORE_TOOLTIP),
		NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), SetFill(1, 1), EndContainer(),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_STL_SORTBY), SetMinimalSize(0, 12), SetStringTip(STR_BUTTON_SORT_BY, STR_TOOLTIP_SORT_ORDER),
		NWidget(WWT_DROPDOWN, Colours::Grey, WID_STL_SORTDROPBTN), SetMinimalSize(0, 12), SetStringTip(STR_SORT_BY_NAME, STR_TOOLTIP_SORT_CRITERIA), // widget_data gets overwritten.
		NWidget(WWT_EDITBOX, Colours::Grey, WID_STL_FILTER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_LIST_FILTER_OSKTITLE, STR_LIST_FILTER_TOOLTIP),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_STL_LIST), SetMinimalSize(346, 125), SetResize(1, 10), SetToolTip(STR_STATION_LIST_TOOLTIP), SetScrollbar(WID_STL_SCROLLBAR), EndContainer(),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_STL_SCROLLBAR),
			NWidget(WWT_RESIZEBOX, Colours::Grey),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _company_stations_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "list_stations", 358, 162,
	WindowClass::StationList, WindowClass::None,
	{},
	_nested_company_stations_widgets
);

/**
 * Opens window with list of company's stations
 *
 * @param company whose stations' list show
 */
void ShowCompanyStations(CompanyID company)
{
	if (!Company::IsValidID(company)) return;

	AllocateWindowDescFront<CompanyStationsWindow>(_company_stations_desc, company);
}

static constexpr std::initializer_list<NWidgetPart> _nested_station_view_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_IMGBTN, Colours::Grey, WID_SV_RENAME), SetAspect(WidgetDimensions::ASPECT_RENAME), SetSpriteTip(SPR_RENAME, STR_NULL),
		NWidget(WWT_CAPTION, Colours::Grey, WID_SV_CAPTION),
		NWidget(WWT_PUSHIMGBTN, Colours::Grey, WID_SV_LOCATION), SetAspect(WidgetDimensions::ASPECT_LOCATION), SetSpriteTip(SPR_GOTO_LOCATION, STR_STATION_VIEW_CENTER_TOOLTIP),
		NWidget(WWT_DEBUGBOX, Colours::Grey),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_SV_GROUP), SetMinimalSize(81, 12), SetFill(1, 1), SetStringTip(STR_STATION_VIEW_GROUP),
		NWidget(WWT_DROPDOWN, Colours::Grey, WID_SV_GROUP_BY), SetMinimalSize(168, 12), SetResize(1, 0), SetFill(0, 1), SetToolTip(STR_TOOLTIP_GROUP_ORDER),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_SORT_ORDER), SetMinimalSize(81, 12), SetFill(1, 1), SetStringTip(STR_BUTTON_SORT_BY, STR_TOOLTIP_SORT_ORDER),
		NWidget(WWT_DROPDOWN, Colours::Grey, WID_SV_SORT_BY), SetMinimalSize(168, 12), SetResize(1, 0), SetFill(0, 1), SetToolTip(STR_TOOLTIP_SORT_CRITERIA),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_SV_WAITING), SetMinimalSize(237, 44), SetResize(1, 10), SetScrollbar(WID_SV_SCROLLBAR), EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_SV_SCROLLBAR),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey, WID_SV_ACCEPT_RATING_LIST), SetMinimalSize(249, 23), SetResize(1, 0), EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_ACCEPTS_RATINGS), SetMinimalSize(46, 12), SetResize(1, 0), SetFill(1, 1),
				SetStringTip(STR_STATION_VIEW_RATINGS_BUTTON, STR_STATION_VIEW_RATINGS_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_HISTORY), SetMinimalSize(60, 12), SetResize(1, 0), SetFill(1, 1),
				SetStringTip(STR_STATION_VIEW_HISTORY_BUTTON, STR_STATION_VIEW_HISTORY_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_TICKET_QUERY), SetFill(1, 1), SetStringTip(STR_TQ_TITLE, STR_TQ_TITLE),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_DEPARTURES), SetMinimalSize(46, 12), SetResize(1, 0), SetFill(1, 1),
				SetStringTip(STR_STATION_VIEW_DEPARTURES_BUTTON, STR_STATION_VIEW_DEPARTURES_TOOLTIP),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_SV_CLOSE_AIRPORT_SEL),
			NWidget(WWT_TEXTBTN, Colours::Grey, WID_SV_CLOSE_AIRPORT), SetMinimalSize(45, 12), SetResize(1, 0), SetFill(1, 1),
					SetStringTip(STR_STATION_VIEW_CLOSE_AIRPORT, STR_STATION_VIEW_CLOSE_AIRPORT_TOOLTIP),
		EndContainer(),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_SV_CATCHMENT), SetMinimalSize(45, 12), SetResize(1, 0), SetFill(1, 1), SetStringTip(STR_BUTTON_CATCHMENT, STR_TOOLTIP_CATCHMENT),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_TRAINS), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetFill(0, 1), SetStringTip(STR_TRAIN, STR_STATION_VIEW_SCHEDULED_TRAINS_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_ROADVEHS), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetFill(0, 1), SetStringTip(STR_LORRY, STR_STATION_VIEW_SCHEDULED_ROAD_VEHICLES_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_SHIPS), SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetFill(0, 1), SetStringTip(STR_SHIP, STR_STATION_VIEW_SCHEDULED_SHIPS_TOOLTIP),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_SV_PLANES),  SetAspect(WidgetDimensions::ASPECT_VEHICLE_ICON), SetFill(0, 1), SetStringTip(STR_PLANE, STR_STATION_VIEW_SCHEDULED_AIRCRAFT_TOOLTIP),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

enum SortOrder : uint8_t {
	SO_DESCENDING,
	SO_ASCENDING
};

class CargoDataEntry;

/** Ways of sorting cargo in the UI. */
enum class CargoSortType : uint8_t {
	AsGrouping,    ///< by the same principle the entries are being grouped
	Count,         ///< by amount of cargo
	StationString, ///< by station name
	StationID,     ///< by station id
	CargoType,     ///< by cargo type
};

class CargoSorter {
public:
	using is_transparent = void;
	CargoSorter(CargoSortType t = CargoSortType::StationID, SortOrder o = SO_ASCENDING) : type(t), order(o) {}
	CargoSortType GetSortType() {return this->type;}
	bool operator()(const CargoDataEntry &cd1, const CargoDataEntry &cd2) const;
	bool operator()(const CargoDataEntry &cd1, const std::unique_ptr<CargoDataEntry> &cd2) const { return this->operator()(cd1, *cd2); }
	bool operator()(const std::unique_ptr<CargoDataEntry> &cd1, const CargoDataEntry &cd2) const { return this->operator()(*cd1, cd2); }
	bool operator()(const std::unique_ptr<CargoDataEntry> &cd1, const std::unique_ptr<CargoDataEntry> &cd2) const { return this->operator()(*cd1, *cd2); }

private:
	CargoSortType type;
	SortOrder order;

	template <class Tid>
	bool SortId(Tid st1, Tid st2) const;
	bool SortCount(const CargoDataEntry &cd1, const CargoDataEntry &cd2) const;
	bool SortStation(StationID st1, StationID st2) const;
};

typedef std::set<std::unique_ptr<CargoDataEntry>, CargoSorter> CargoDataSet;

/**
 * A cargo data entry representing one possible row in the station view window's
 * top part. Cargo data entries form a tree where each entry can have several
 * children. Parents keep track of the sums of their children's cargo counts.
 */
class CargoDataEntry {
public:
	CargoDataEntry();
	~CargoDataEntry();

	/**
	 * Insert a new child or retrieve an existing child using a station ID as ID.
	 * @param station ID of the station for which an entry shall be created or retrieved
	 * @return a child entry associated with the given station.
	 */
	CargoDataEntry &InsertOrRetrieve(StationID station)
	{
		return this->InsertOrRetrieve<StationID>(station);
	}

	/**
	 * Insert a new child or retrieve an existing child using a cargo type as ID.
	 * @param cargo type of the cargo for which an entry shall be created or retrieved
	 * @return a child entry associated with the given cargo.
	 */
	CargoDataEntry &InsertOrRetrieve(CargoType cargo)
	{
		return this->InsertOrRetrieve<CargoType>(cargo);
	}

	void Update(uint count);

	/**
	 * Remove a child associated with the given station.
	 * @param station ID of the station for which the child should be removed.
	 */
	void Remove(StationID station)
	{
		CargoDataEntry t(station);
		this->Remove(t);
	}

	/**
	 * Remove a child associated with the given cargo.
	 * @param cargo type of the cargo for which the child should be removed.
	 */
	void Remove(CargoType cargo)
	{
		CargoDataEntry t(cargo);
		this->Remove(t);
	}

	/**
	 * Retrieve a child for the given station. Return nullptr if it doesn't exist.
	 * @param station ID of the station the child we're looking for is associated with.
	 * @return a child entry for the given station or nullptr.
	 */
	CargoDataEntry *Retrieve(StationID station) const
	{
		CargoDataEntry t(station);
		return this->Retrieve(this->children->find(t));
	}

	/**
	 * Retrieve a child for the given cargo. Return nullptr if it doesn't exist.
	 * @param cargo type of the cargo the child we're looking for is associated with.
	 * @return a child entry for the given cargo or nullptr.
	 */
	CargoDataEntry *Retrieve(CargoType cargo) const
	{
		CargoDataEntry t(cargo);
		return this->Retrieve(this->children->find(t));
	}

	void Resort(CargoSortType type, SortOrder order);

	/**
	 * Get the station ID for this entry.
	 * @return The station this cargo is at.
	 */
	StationID GetStation() const { return this->station; }

	/**
	 * Get the cargo type for this entry.
	 * @return The type of cargo.
	 */
	CargoType GetCargo() const { return this->cargo; }

	/**
	 * Get the cargo count for this entry.
	 * @return The amount of cargo.
	 */
	uint GetCount() const { return this->count; }

	/**
	 * Get the parent entry for this entry.
	 * @return The parent entry, can be \c nullptr.
	 */
	CargoDataEntry *GetParent() const { return this->parent; }

	/**
	 * Get the number of children for this entry.
	 * @return The number of children.
	 */
	uint GetNumChildren() const { return this->num_children; }

	/**
	 * Get an iterator pointing to the begin of the set of children.
	 * @return Iterator at the begin of our children.
	 */
	CargoDataSet::iterator Begin() const { return this->children->begin(); }

	/**
	 * Get an iterator pointing to the end of the set of children.
	 * @return Iterator at the end of our children.
	 */
	CargoDataSet::iterator End() const { return this->children->end(); }

	/**
	 * Has this entry transfers.
	 * @return \c true iff the transfers state has been set.
	 */
	bool HasTransfers() const { return this->transfers; }

	/**
	 * Set the transfers state.
	 * @param value The new transfers state.
	 */
	void SetTransfers(bool value) { this->transfers = value; }

	void Clear();

	CargoDataEntry(StationID station, uint count, CargoDataEntry *parent);
	CargoDataEntry(CargoType cargo, uint count, CargoDataEntry *parent);
	CargoDataEntry(StationID station);
	CargoDataEntry(CargoType cargo);

private:
	CargoDataEntry *Retrieve(CargoDataSet::iterator i) const;

	template <class Tid>
	CargoDataEntry &InsertOrRetrieve(Tid s);

	void Remove(CargoDataEntry &entry);
	void IncrementSize();

	CargoDataEntry *parent;   ///< the parent of this entry.
	const union {
		StationID station;    ///< ID of the station this entry is associated with.
		struct {
			CargoType cargo;  ///< ID of the cargo this entry is associated with.
			bool transfers;   ///< If there are transfers for this cargo.
		};
	};
	uint num_children;        ///< the number of subentries belonging to this entry.
	uint count;               ///< sum of counts of all children or amount of cargo for this entry.
	std::unique_ptr<CargoDataSet> children;   ///< the children of this entry.
};

CargoDataEntry::CargoDataEntry() :
	parent(nullptr),
	station(StationID::Invalid()),
	num_children(0),
	count(0),
	children(std::make_unique<CargoDataSet>(CargoSorter(CargoSortType::CargoType)))
{}

CargoDataEntry::CargoDataEntry(CargoType cargo, uint count, CargoDataEntry *parent) :
	parent(parent),
	cargo(cargo),
	num_children(0),
	count(count),
	children(std::make_unique<CargoDataSet>())
{}

CargoDataEntry::CargoDataEntry(StationID station, uint count, CargoDataEntry *parent) :
	parent(parent),
	station(station),
	num_children(0),
	count(count),
	children(std::make_unique<CargoDataSet>())
{}

CargoDataEntry::CargoDataEntry(StationID station) :
	parent(nullptr),
	station(station),
	num_children(0),
	count(0),
	children(nullptr)
{}

CargoDataEntry::CargoDataEntry(CargoType cargo) :
	parent(nullptr),
	cargo(cargo),
	num_children(0),
	count(0),
	children(nullptr)
{}

CargoDataEntry::~CargoDataEntry()
{
	this->Clear();
}

/**
 * Delete all subentries, reset count and num_children and adapt parent's count.
 */
void CargoDataEntry::Clear()
{
	if (this->children != nullptr) this->children->clear();
	if (this->parent != nullptr) this->parent->count -= this->count;
	this->count = 0;
	this->num_children = 0;
}

/**
 * Remove a subentry from this one and delete it.
 * @param entry The entry to be removed. This may also be a synthetic entry
 * which only contains the ID of the entry to be removed. In this case child is
 * not deleted.
 */
void CargoDataEntry::Remove(CargoDataEntry &entry)
{
	CargoDataSet::iterator i = this->children->find(entry);
	if (i != this->children->end()) this->children->erase(i);
}

/**
 * Retrieve a subentry or insert it if it doesn't exist, yet.
 * @tparam ID type of ID: either StationID or CargoType
 * @param child_id ID of the child to be inserted or retrieved.
 * @return the new or retrieved subentry
 */
template <class Tid>
CargoDataEntry &CargoDataEntry::InsertOrRetrieve(Tid child_id)
{
	CargoDataEntry tmp(child_id);
	CargoDataSet::iterator i = this->children->find(tmp);
	if (i == this->children->end()) {
		IncrementSize();
		return **(this->children->insert(std::make_unique<CargoDataEntry>(child_id, 0, this)).first);
	} else {
		assert(this->children->value_comp().GetSortType() != CargoSortType::Count);
		return **i;
	}
}

/**
 * Update the count for this entry and propagate the change to the parent entry
 * if there is one.
 * @param count the amount to be added to this entry
 */
void CargoDataEntry::Update(uint count)
{
	this->count += count;
	if (this->parent != nullptr) this->parent->Update(count);
}

/**
 * Increment
 */
void CargoDataEntry::IncrementSize()
{
	 ++this->num_children;
	 if (this->parent != nullptr) this->parent->IncrementSize();
}

void CargoDataEntry::Resort(CargoSortType type, SortOrder order)
{
	auto new_children = std::make_unique<CargoDataSet>(CargoSorter(type, order));
	new_children->merge(*this->children);
	this->children = std::move(new_children);
}

CargoDataEntry *CargoDataEntry::Retrieve(CargoDataSet::iterator i) const
{
	if (i == this->children->end()) {
		return nullptr;
	} else {
		assert(this->children->value_comp().GetSortType() != CargoSortType::Count);
		return i->get();
	}
}

bool CargoSorter::operator()(const CargoDataEntry &cd1, const CargoDataEntry &cd2) const
{
	switch (this->type) {
		case CargoSortType::StationID:
			return this->SortId<StationID>(cd1.GetStation(), cd2.GetStation());
		case CargoSortType::CargoType:
			return this->SortId<CargoType>(cd1.GetCargo(), cd2.GetCargo());
		case CargoSortType::Count:
			return this->SortCount(cd1, cd2);
		case CargoSortType::StationString:
			return this->SortStation(cd1.GetStation(), cd2.GetStation());
		default:
			NOT_REACHED();
	}
}

template <class Tid>
bool CargoSorter::SortId(Tid st1, Tid st2) const
{
	return (this->order == SO_ASCENDING) ? st1 < st2 : st2 < st1;
}

bool CargoSorter::SortCount(const CargoDataEntry &cd1, const CargoDataEntry &cd2) const
{
	uint c1 = cd1.GetCount();
	uint c2 = cd2.GetCount();
	if (c1 == c2) {
		return this->SortStation(cd1.GetStation(), cd2.GetStation());
	} else if (this->order == SO_ASCENDING) {
		return c1 < c2;
	} else {
		return c2 < c1;
	}
}

bool CargoSorter::SortStation(StationID st1, StationID st2) const
{
	if (!Station::IsValidID(st1)) {
		return Station::IsValidID(st2) ? this->order == SO_ASCENDING : this->SortId(st1, st2);
	} else if (!Station::IsValidID(st2)) {
		return order == SO_DESCENDING;
	}

	int res = StrNaturalCompare(Station::Get(st1)->GetCachedName(), Station::Get(st2)->GetCachedName()); // Sort by name (natural sorting).
	if (res == 0) {
		return this->SortId(st1, st2);
	} else {
		return (this->order == SO_ASCENDING) ? res < 0 : res > 0;
	}
}

/** Resolve an order's passenger stop. Defined in passenger_journey.cpp. */
StationID PassengerStop(const Order &order);

/** Forecast calls for a vehicle using the GUI-only plan cache, applying the
 * same visibility rules as PassengerServices::ForecastService() so GUI reads
 * never touch the simulation's shared caches. */
static std::optional<std::vector<PassengerForecastCall>> IsolatedPassengerCalls(const Vehicle &vehicle, CargoType cargo)
{
	if (!vehicle.IsPrimaryVehicle() || vehicle.vehstatus.Any({VehState::Stopped, VehState::Crashed}) ||
			vehicle.cur_real_order_index >= vehicle.GetNumOrders()) return std::nullopt;
	bool capacity = false;
	for (const Vehicle *part = vehicle.First(); part != nullptr; part = part->Next()) {
		if (part->cargo_type == cargo && part->cargo_cap != 0) {
			capacity = true;
			break;
		}
	}
	if (!capacity) return std::nullopt;
	auto forecast = ForecastPassengerVehicle(vehicle, cargo, true, 3);
	if (!forecast) return std::nullopt;
	auto calls = std::move(forecast->calls);
	const uint count = std::max<uint>(1, vehicle.GetNumOrders());
	for (auto it = calls.begin(); it != calls.end(); ++it) {
		const Station *station = Station::GetIfValid(it->station);
		if (station == nullptr) {
			calls.erase(it, calls.end());
			break;
		}
		if (it->board && (it->section >= 2 * count ||
				(!station->IsExternalMarket() && station->owner == OWNER_NONE && station->town->exclusive_counter != 0 &&
				station->town->exclusivity != vehicle.owner))) {
			it->board = false;
		}
		it->visit = static_cast<uint8_t>(std::min<uint>(it->section / count, 2));
	}
	return calls;
}

/** GUI-side replacement for PassengerServices::DepartureDelay() using the isolated cache. */
static std::optional<int64_t> IsolatedDepartureDelay(const Vehicle *train, StationID station, VehicleOrderID order, uint8_t visit)
{
	const CargoType cargo = GetCargoTypeByLabel(CT_PASSENGERS);
	if (train == nullptr || cargo == INVALID_CARGO || order >= train->GetNumOrders()) return std::nullopt;
	const Order *boarding = train->GetOrder(order);
	if (PassengerStop(*boarding) != station || IsFullLoadOrderLoadType(boarding->GetCargoLoadType(cargo))) return std::nullopt;
	auto calls = IsolatedPassengerCalls(*train, cargo);
	if (!calls) return std::nullopt;
	for (const PassengerForecastCall &call : *calls) {
		if (call.station == station && call.order == order && call.visit == visit && call.board && call.timed) return call.departure;
	}
	return std::nullopt;
}

/**
 * The StationView window
 */
struct StationViewWindow : public Window {
	/**
	 * A row being displayed in the cargo view (as opposed to being "hidden" behind a plus sign).
	 */
	struct RowDisplay {
		RowDisplay(CargoDataEntry *f, StationID n) : filter(f), next_station(n) {}
		RowDisplay(CargoDataEntry *f, CargoType n) : filter(f), next_cargo(n) {}

		/**
		 * Parent of the cargo entry belonging to the row.
		 */
		CargoDataEntry *filter;
		union {
			/**
			 * ID of the station belonging to the entry actually displayed if it's to/from/via.
			 */
			StationID next_station;

			/**
			 * ID of the cargo belonging to the entry actually displayed if it's cargo.
			 */
			CargoType next_cargo;
		};
	};

	typedef std::vector<RowDisplay> CargoDataVector;

	static const int NUM_COLUMNS = 4; ///< Number of "columns" in the cargo view: cargo, from, via, to

	/**
	 * Type of data invalidation.
	 */
	enum Invalidation : uint16_t {
		INV_FLOWS = 0x100, ///< The planned flows have been recalculated and everything has to be updated.
		INV_CARGO = 0x200  ///< Some cargo has been added or removed.
	};

	/**
	 * Type of grouping used in each of the "columns".
	 */
	enum Grouping : uint8_t {
		GR_SOURCE,      ///< Group by source of cargo ("from").
		GR_NEXT,        ///< Group by next station ("via").
		GR_DESTINATION, ///< Group by estimated final destination ("to").
		GR_CARGO,       ///< Group by cargo type.
	};

	/**
	 * Display mode of the cargo view.
	 */
	enum Mode : uint8_t {
		MODE_WAITING, ///< Show cargo waiting at the station.
		MODE_PLANNED  ///< Show cargo planned to pass through the station.
	};

	uint expand_shrink_width = 0; ///< The width allocated to the expand/shrink 'button'
	int rating_lines = RATING_LINES; ///< Number of lines in the cargo ratings view.
	int accepts_lines = ACCEPTS_LINES; ///< Number of lines in the accepted cargo view.
	int line_height = 0; ///< Height of a cargo line.
	Dimension cargo_icon_size{}; ///< Size of largest cargo icon.
	Scrollbar *vscroll = nullptr;

	/* Height of the #WID_SV_ACCEPT_RATING_LIST widget for different views. */
	static constexpr uint RATING_LINES = 13; ///< Height in lines of the cargo ratings view.
	static constexpr uint ACCEPTS_LINES = 3; ///< Height in lines of the accepted cargo view.

	/** Names of the sorting options in the dropdown. */
	static inline const StringID sort_names[] = {
		STR_STATION_VIEW_WAITING_STATION,
		STR_STATION_VIEW_WAITING_AMOUNT,
		STR_STATION_VIEW_PLANNED_STATION,
		STR_STATION_VIEW_PLANNED_AMOUNT,
	};
	/** Names of the grouping options in the dropdown. */
	static inline const StringID group_names[] = {
		STR_STATION_VIEW_GROUP_S_V_D,
		STR_STATION_VIEW_GROUP_S_D_V,
		STR_STATION_VIEW_GROUP_V_S_D,
		STR_STATION_VIEW_GROUP_V_D_S,
		STR_STATION_VIEW_GROUP_D_S_V,
		STR_STATION_VIEW_GROUP_D_V_S,
		STR_PASSENGER_SERVICE_GROUP,
	};

	/**
	 * Sort types of the different 'columns'.
	 * In fact only CargoSortType::Count and CargoSortType::AsGrouping are active and you can only
	 * sort all the columns in the same way. The other options haven't been
	 * included in the GUI due to lack of space.
	 */
	std::array<CargoSortType, NUM_COLUMNS> sortings{};

	/** Sort order (ascending/descending) for the 'columns'. */
	std::array<SortOrder, NUM_COLUMNS> sort_orders{};

	int scroll_to_row = INT_MAX;                 ///< If set, scroll the main viewport to the station pointed to by this row.
	int grouping_index = 0;                      ///< Currently selected entry in the grouping drop down.
	bool passenger_group_default = false;

	void ApplyGroupingPreference()
	{
		const auto &settings = _settings_game.linkgraph;
		const CargoType pax = GetCargoTypeByLabel(CT_PASSENGERS);
		this->passenger_group_default = this->current_mode == MODE_WAITING && pax != INVALID_CARGO && settings.AssignPassengerDestinations() && settings.GetDistributionType(pax) != DistributionType::Manual;
		int index = this->passenger_group_default ? _settings_client.gui.station_gui_ticket_group_order : _settings_client.gui.station_gui_group_order;
		if (this->current_mode == MODE_PLANNED && group_names[index] == STR_PASSENGER_SERVICE_GROUP) index = 0;
		this->SelectGroupBy(index);
	}
	int ratings_list_y = 0;                      ///< Y coordinate of first line in station ratings panel.
	Mode current_mode{};                         ///< Currently selected display mode of cargo view.
	std::array<Grouping, NUM_COLUMNS> groupings; ///< Grouping modes for the different columns.

	CargoDataEntry expanded_rows{}; ///< Parent entry of currently expanded rows.
	CargoDataEntry cached_destinations{}; ///< Cache for the flows passing through this station.
	std::map<int, StationID> journey_rows; ///< Visible destination rows, indexed by their top pixel.
	std::set<StationID> fixed_destinations;
	CargoDataVector displayed_rows{}; ///< Parent entry of currently displayed rows (including collapsed ones).

	/* Keep expansion state by the whole branch: the same public number may belong to several schedules. */
	struct ServiceKey {
		int id;
		std::string number;
		VehicleID train = VehicleID::Invalid();
		VehicleOrderID call = INVALID_VEH_ORDER_ID;
		uint8_t visit = 0;
		StationID bus_stop = StationID::Invalid();
		int32_t through_fare = -1;
		uint32_t through_distance = 0;
		bool fare_pending = false;
		auto operator<=>(const ServiceKey &) const = default;
	};
	using ServicePath = std::vector<ServiceKey>;

	/** Depth below the optional public service number, starting with the train row. */
	static size_t BookedTrainDepth(const ServicePath &path)
	{
		return path.size() - (!path.empty() && !path.front().number.empty() ? 1 : 0);
	}
	struct ServiceNode {
		uint count = 0;
		bool expanded = false;
		bool has_children = false;
		bool untimed = false;
		std::string number; ///< Public number of an individual trip.
		bool show_empty = false; ///< Keep a booked service, train, or trip visible with zero current passengers.
		std::map<ServiceKey, ServiceNode> children;
		ServiceNode &Add(ServiceKey key, uint count)
		{
			auto &node = this->children[std::move(key)];
			node.count += count;
			return node;
		}
	};
	enum class TicketSection : uint8_t { Pending, Connections, Booked, Reserved };
	struct ServiceRow {
		TicketSection section;
		ServicePath path;
		std::string label;
		bool expandable;
		uint count;
		bool untimed = false;
	};
	std::vector<ServiceRow> service_rows;
	std::set<ServicePath> expanded_services;
	std::map<size_t, size_t> visible_services;
	std::set<TicketSection> open_ticket_sections{TicketSection::Booked};

	bool ShowPassengerServices(CargoType cargo) const
	{
		return group_names[this->grouping_index] == STR_PASSENGER_SERVICE_GROUP && this->current_mode == MODE_WAITING &&
				cargo != INVALID_CARGO && cargo == GetCargoTypeByLabel(CT_PASSENGERS);
	}

	std::string ServiceLabel(CargoType cargo, size_t depth, const ServiceKey &key, uint count) const
	{
		const auto id = key.id;
		const auto &number = key.number;
		if (depth == 1 && id == -2) return GetString(STR_STATION_VIEW_RESERVED, cargo, count);
		StationID stop{static_cast<uint16_t>(id)};
		switch (depth) {
			case 4: return GetString(this->GetGroupingString(GR_SOURCE, stop), cargo, count, stop);
			case 1: {
				if (id == -9) {
					auto text = GetString(STR_PASSENGER_SERVICE_BUS, cargo, count, key.bus_stop);
					if (!number.empty()) text += GetString(STR_PASSENGER_PLANNED_TRAIN, number);
					return text;
				}
				if (id == -8) return GetString(STR_PASSENGER_SERVICE_TRANSFER_WAIT, cargo, count);
				if (id == -7) return GetString(STR_PASSENGER_SERVICE_FULL, cargo, count);
				if (id == -3) return GetString(STR_PASSENGER_SERVICE_NO_DESTINATION, cargo, count);
				if (id == -4 || id == -5 || id == -6) {
					auto label = GetString(id == -4 ? STR_PASSENGER_REBOOK_DEPARTED : id == -5 ? STR_PASSENGER_REBOOK_CHANGED : STR_PASSENGER_REBOOK_CONNECTION, cargo, count);
					if (!number.empty()) label += " · " + number;
					return label;
				}
				if (id < 0) return GetString(_settings_game.linkgraph.passenger_ticketing ? STR_PASSENGER_SERVICE_PENDING : STR_PASSENGER_DESTINATION_KNOWN, cargo, count);
				std::string result;
				if (!number.empty()) result = number + " · ";
				if (const Vehicle *train = Vehicle::GetIfValid(key.train); train != nullptr) {
					/* A custom vehicle name replaces its fleet number in the standard formatter. */
					if (train->name.empty()) {
						result += GetString(STR_PASSENGER_DEPARTURE_NEXT, train->index);
					} else {
						result += GetString(STR_PASSENGER_DEPARTURE_NAMED, train->index, train->unitnumber);
					}
				} else {
					result += GetString(STR_PASSENGER_SERVICE_SCHEDULE, id);
				}
				return result;
			}
			case 2: return stop == StationID::Invalid() ? GetString(STR_PASSENGER_SERVICE_ALIGHT_PENDING, cargo, count) : GetString(STR_PASSENGER_SERVICE_ALIGHT, cargo, count, stop);
			case 3: {
				auto label = GetString(STR_PASSENGER_SERVICE_DESTINATION, cargo, count, stop);
				if (key.through_fare >= 0) label += GetString(key.fare_pending ? STR_PASSENGER_PENDING_FARE : STR_PASSENGER_LOCKED_FARE, key.through_fare);
				if (key.through_distance) label += GetString(STR_PASSENGER_TICKET_DISTANCE, key.through_distance);
				return label;
			}
			default: NOT_REACHED();
		}
	}

	void AppendServiceRows(CargoType cargo, TicketSection section, const ServiceNode &parent, ServicePath &path)
	{
		using Entry = decltype(parent.children)::value_type;
		const bool booked = section == TicketSection::Booked;
		const bool trains = booked && BookedTrainDepth(path) == 0;
		const bool departures = booked && BookedTrainDepth(path) == 1;
		std::vector<const Entry *> siblings;
		for (const auto &entry : parent.children) {
			if (entry.second.count != 0 || entry.second.show_empty) siblings.push_back(&entry);
		}
		auto rank = [&](const Entry *left, const Entry *right) {
			if (departures) {
				if (left->first.visit != right->first.visit) return left->first.visit < right->first.visit;
				return left->first.call < right->first.call;
			}
			if (this->sortings[1] == CargoSortType::Count && left->second.count != right->second.count) return left->second.count < right->second.count;
			if (path.empty()) {
				const int cmp = StrNaturalCompare(left->first.number, right->first.number);
				if (cmp != 0) return cmp < 0;
			} else if (!trains) {
				const Station *a = Station::GetIfValid(StationID{static_cast<uint16_t>(left->first.id)});
				const Station *b = Station::GetIfValid(StationID{static_cast<uint16_t>(right->first.id)});
				if (a != nullptr && b != nullptr) {
					const int cmp = StrNaturalCompare(a->GetCachedName(), b->GetCachedName());
					if (cmp != 0) return cmp < 0;
				} else if (a != b) {
					return a == nullptr;
				}
			}
			return left->first < right->first;
		};
		std::sort(siblings.begin(), siblings.end(), [&](const Entry *a, const Entry *b) { return departures || this->sort_orders[1] == SO_ASCENDING ? rank(a, b) : rank(b, a); });
		for (const Entry *entry : siblings) {
			const auto &[key, node] = *entry;
			path.push_back(key);
			size_t depth = path.size();
			if (section != TicketSection::Booked && depth > 1) ++depth; // Unbooked passengers have no boarding or alighting call.
			if (booked) {
				const size_t train_depth = BookedTrainDepth(path);
				depth = train_depth <= 2 ? 1 : train_depth - 1;
			}
			const bool expandable = node.has_children || (!booked && depth == 1 && key.id != -3);
			std::string label;
			if (departures) {
				label = GetString(key.visit == 0 ? STR_PASSENGER_TRIP_CURRENT : STR_PASSENGER_TRIP_NEXT);
				if (!node.number.empty() && node.number != path.front().number) label += " · " + node.number;
			} else if (booked && path.size() == 1 && !key.number.empty()) {
				label = key.number;
			} else {
				label = this->ServiceLabel(cargo, depth, key, node.count);
			}
			if (booked && depth == 3 && path[path.size() - 2].id != key.id) {
				const auto *change = Station::GetIfValid(StationID{static_cast<uint16_t>(path[path.size() - 2].id)});
				/* A mixed-mode interchange can continue by bus, ship or air without a rail ticket. */
				if (change && !change->facilities.Any({StationFacility::BusStop, StationFacility::Dock, StationFacility::Airport})) {
					label += GetString(STR_PASSENGER_LIST_CONNECTION_AT, change->index);
				}
			}
			this->service_rows.push_back({section, path, std::move(label), expandable, node.count, node.untimed});
			if (node.expanded) this->AppendServiceRows(cargo, section, node, path);
			path.pop_back();
		}
	}

	void BuildServiceRows(CargoType cargo, const StationCargoList &packets)
	{
		std::array<ServiceNode, 4> sections;
		PassengerServices::ReplayCache boarding_numbers(true);
		struct BookedCall {
			std::vector<const CargoPacket *> packets;
			const PassengerTicket *number_source = nullptr;
			uint current_count = 0;
		};
		std::map<ServiceKey, BookedCall> booked_calls;
		auto add_destinations = [](ServiceNode &service, const CargoPacket &packet, bool booked) {
			if (packet.passenger_destination == StationID::Invalid()) return;
			service.has_children = true;
			if (!service.expanded) return;
			const uint count = packet.Count();
			auto &destinations = booked ? service.Add({packet.ticket.alight.base(), {}}, count) : service;
			destinations.has_children = true;
			if (!destinations.expanded) return;
			ServiceKey destination{packet.passenger_destination.base(), {}};
			destination.through_fare = packet.through_fare;
			destination.through_distance = packet.through_distance;
			destination.fare_pending = packet.fare_pending;
			auto &dest = destinations.Add(std::move(destination), count);
			dest.has_children = true;
			if (dest.expanded) dest.Add({packet.GetFirstStation().base(), {}}, count);
		};
		/* Look up expanded paths once per repaint. Hidden descendants only
		 * need a count and a plus sign until the player expands that row. */
		for (TicketSection section : this->open_ticket_sections) {
			for (const ServicePath &path : this->expanded_services) {
				ServiceNode *node = &sections[to_underlying(section)];
				for (const auto &key : path) node = &node->children[key];
				node->expanded = true;
			}
		}
		for (const auto &[next, bucket] : *packets.Packets()) {
			for (const CargoPacket *packet : bucket) {
				const PassengerTicket &ticket = packet->ticket;
				const bool booked = _settings_game.linkgraph.passenger_ticketing &&
						_settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual && ticket.train != VehicleID::Invalid();
				const bool awaiting_connection = _settings_game.linkgraph.passenger_ticketing &&
						(ticket.rebooking == PassengerRebooking::Bus || ticket.rebooking == PassengerRebooking::Connection || ticket.rebooking == PassengerRebooking::Departed || ticket.rebooking == PassengerRebooking::ServiceChanged);
				const TicketSection section = booked ? TicketSection::Booked : awaiting_connection ? TicketSection::Connections : TicketSection::Pending;
				ServiceNode &parent = sections[to_underlying(section)];
				const uint count = packet->Count();
				parent.count += count;
				if (!this->open_ticket_sections.contains(section)) continue;
				if (booked) {
					auto &call = booked_calls[{ticket.schedule.base(), {}, ticket.train, ticket.call}];
					call.packets.push_back(packet);
					if (call.number_source == nullptr || (ticket.visit == 0 && call.number_source->visit != 0)) call.number_source = &ticket;
					if (ticket.visit == 0) call.current_count += count;
					continue;
				}
				ServiceKey key{-1, {}};
				if (ticket.rebooking == PassengerRebooking::Bus && awaiting_connection) {
					key = {-9, ticket.number};
					key.bus_stop = ticket.alight;
				} else if (ticket.rebooking == PassengerRebooking::Connection && awaiting_connection) {
					key = {-8, {}};
				} else if (!awaiting_connection && packet->passenger_destination == StationID::Invalid()) {
					key = {-3, {}};
				} else if (_settings_game.linkgraph.passenger_ticketing && ticket.rebooking != PassengerRebooking::None) {
					key = {-3 - static_cast<int>(ticket.rebooking), ticket.number};
				}
				add_destinations(parent.Add(std::move(key), count), *packet, false);
			}
		}
		const StationID station{static_cast<uint16_t>(this->window_number)};
		auto &booked = sections[to_underlying(TicketSection::Booked)];
		for (const auto &[call_key, call] : booked_calls) {
			/* Use this trip's number when available. Keep the next trip under
			 * the same train even when it has a different public number. */
			const ServiceKey service_key{call_key.id, std::string(boarding_numbers.BookedNumber(*call.number_source, station))};
			ServiceNode *trains = &booked;
			if (!service_key.number.empty()) {
				trains = &booked.Add(service_key, call.current_count);
				trains->show_empty = trains->has_children = true;
				if (!trains->expanded) continue;
			}
			const ServiceKey train_key{call_key.id, {}, call_key.train};
			auto &train = trains->Add(train_key, call.current_count);
			train.show_empty = train.has_children = true;
			if (!train.expanded) continue;
			for (uint8_t visit : {0, 1}) {
				ServiceKey trip = call_key;
				trip.visit = visit;
				train.children[std::move(trip)].show_empty = true;
			}
			for (const CargoPacket *packet : call.packets) {
				ServiceKey trip = call_key;
				trip.visit = packet->ticket.visit;
				auto &entry = train.Add(std::move(trip), packet->Count());
				if (entry.count == packet->Count()) entry.number = boarding_numbers.BookedNumber(packet->ticket, station);
				entry.untimed |= packet->ticket.untimed;
				add_destinations(entry, *packet, true);
			}
		}
		sections[to_underlying(TicketSection::Reserved)].count = packets.ReservedCount();
		static constexpr StringID labels[] = {STR_PASSENGER_LIST_PENDING, STR_PASSENGER_LIST_CONNECTIONS, STR_PASSENGER_LIST_BOOKED, STR_PASSENGER_LIST_RESERVED};
		ServicePath path;
		for (TicketSection section : {TicketSection::Pending, TicketSection::Connections, TicketSection::Booked, TicketSection::Reserved}) {
			const auto &node = sections[to_underlying(section)];
			if (node.count == 0) continue;
			const bool walkup = section == TicketSection::Pending && !_settings_game.linkgraph.passenger_ticketing;
			this->service_rows.push_back({section, {}, GetString(walkup ? STR_PASSENGER_LIST_WALKUP : labels[to_underlying(section)]), section != TicketSection::Reserved, node.count});
			if (this->open_ticket_sections.contains(section)) this->AppendServiceRows(cargo, section, node, path);
		}
	}


	bool place_object_active = false;

	StationViewWindow(WindowDesc &desc, WindowNumber window_number) : Window(desc)
	{
		const Station *st = Station::Get(window_number);
		this->CreateNestedTree();
		this->GetWidget<NWidgetStacked>(WID_SV_CLOSE_AIRPORT_SEL)->SetDisplayedPlane(st->facilities.Test(StationFacility::Airport) ? 0 : SZSP_NONE);
		this->vscroll = this->GetScrollbar(WID_SV_SCROLLBAR);
		/* Nested widget tree creation is done in two steps to ensure that this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS) exists in UpdateWidgetSize(). */
		this->FinishInitNested(window_number);

		this->groupings[0] = GR_CARGO;
		this->sortings[0] = CargoSortType::AsGrouping;
		this->ApplyGroupingPreference();
		this->SelectSortBy(_settings_client.gui.station_gui_sort_by);
		this->sort_orders[0] = SO_ASCENDING;
		this->SelectSortOrder((SortOrder)_settings_client.gui.station_gui_sort_order);
		this->owner = st->owner;
		ZoningStationWindowOpenClose(st);
	}

	void OnInit() override
	{
		this->cargo_icon_size = GetLargestCargoIconSize();
		this->line_height = std::max<int>(GetCharacterHeight(FontSize::Normal), this->cargo_icon_size.height);
		this->expand_shrink_width = std::max(GetCharacterWidth(FontSize::Normal, '-'), GetCharacterWidth(FontSize::Normal, '+'));

		const Station *st = Station::Get(this->window_number);
		SetWidgetDisabledState(WID_SV_HISTORY, st->station_cargo_history_cargoes.None());
	}

	void Close([[maybe_unused]] int data = 0) override
	{
		ZoningStationWindowOpenClose(Station::Get(window_number));
		CloseWindowById(WindowClass::TrainList,       VehicleListIdentifier(VehicleListType::Station, VehicleType::Train,    this->owner, this->window_number).ToWindowNumber(), false);
		CloseWindowById(WindowClass::RoadVehicleList, VehicleListIdentifier(VehicleListType::Station, VehicleType::Road,     this->owner, this->window_number).ToWindowNumber(), false);
		CloseWindowById(WindowClass::ShipList,        VehicleListIdentifier(VehicleListType::Station, VehicleType::Ship,     this->owner, this->window_number).ToWindowNumber(), false);
		CloseWindowById(WindowClass::AircraftList,    VehicleListIdentifier(VehicleListType::Station, VehicleType::Aircraft, this->owner, this->window_number).ToWindowNumber(), false);

		SetViewportCatchmentStation(Station::Get(this->window_number), false);
		this->Window::Close();
	}

	/**
	 * Show a certain cargo entry characterized by source/next/dest station, cargo type and amount of cargo at the
	 * right place in the cargo view. I.e. update as many rows as are expanded following that characterization.
	 * @param data Root entry of the tree.
	 * @param cargo Cargo type of the entry to be shown.
	 * @param source Source station of the entry to be shown.
	 * @param next Next station the cargo to be shown will visit.
	 * @param dest Final destination of the cargo to be shown.
	 * @param count Amount of cargo to be shown.
	 */
	void ShowCargo(CargoDataEntry *data, CargoType cargo, StationID source, StationID next, StationID dest, uint count)
	{
		if (count == 0) return;
		bool auto_distributed = _settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual;
		const CargoDataEntry *expand = &this->expanded_rows;
		for (int i = 0; i < NUM_COLUMNS && expand != nullptr; ++i) {
			switch (groupings[i]) {
				case GR_CARGO:
					assert(i == 0);
					data = &data->InsertOrRetrieve(cargo);
					data->SetTransfers(source != this->window_number);
					expand = expand->Retrieve(cargo);
					break;
				case GR_SOURCE:
					if (auto_distributed || source != this->window_number) {
						data = &data->InsertOrRetrieve(source);
						expand = expand->Retrieve(source);
					}
					break;
				case GR_NEXT:
					if (auto_distributed) {
						data = &data->InsertOrRetrieve(next);
						expand = expand->Retrieve(next);
					}
					break;
				case GR_DESTINATION:
					if (auto_distributed) {
						data = &data->InsertOrRetrieve(dest);
						expand = expand->Retrieve(dest);
					}
					break;
			}
		}
		data->Update(count);
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_SV_WAITING:
				fill.height = resize.height = this->line_height;
				size.height = 7 * resize.height + padding.height;
				break;

			case WID_SV_ACCEPT_RATING_LIST:
				size.height = ((this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS)->GetString() == STR_STATION_VIEW_RATINGS_BUTTON) ? this->accepts_lines : this->rating_lines) * GetCharacterHeight(FontSize::Normal) + padding.height;
				break;

			case WID_SV_GROUP_BY:
			case WID_SV_SORT_BY: {
				uint width = 0;
				for (StringID str : StationViewWindow::group_names) {
					width = std::max(width, GetStringBoundingBox(str).width);
				}
				for (StringID str : StationViewWindow::sort_names) {
					width = std::max(width, GetStringBoundingBox(str).width);
				}
				size.width = width + padding.width;
				break;
			}
		}
	}

	bool OnTooltip(Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		if (widget == WID_SV_WAITING) {
			const int row = this->vscroll->GetScrolledRowFromWidget(pt.y, this, widget, WidgetDimensions::scaled.framerect.top) - this->vscroll->GetPosition();
			if (auto item = this->visible_services.find(row); item != this->visible_services.end()) {
				const ServiceRow &service = this->service_rows[item->second];
				if (service.section != TicketSection::Booked || BookedTrainDepth(service.path) != 3) return false;
				const ServiceKey &booking = service.path[service.path.size() - 2];
				const auto *train = Vehicle::GetIfValid(booking.train);
				const auto *stop = Station::GetIfValid(StationID{static_cast<uint16_t>(service.path.back().id)});
				const Station *from = Station::Get(this->window_number);
				if (train == nullptr || train->orders == nullptr || train->orders->index.base() != booking.id || stop == nullptr) return false;
				const auto fare = EstimatePassengerLegFare(*train, booking.call, *from, *stop);
				if (!fare) return false;
				GuiShowTooltips(this, GetEncodedString(_settings_game.linkgraph.passenger_through_fares ? STR_PASSENGER_ROUTE_FARE_TOOLTIP : STR_PASSENGER_LEG_FARE_TOOLTIP, from->index, stop->index, *fare), close_cond);
				return true;
			}
			auto it = this->journey_rows.upper_bound(pt.y);
			if (it == this->journey_rows.begin()) return false;
			--it;
			if (pt.y >= it->first + static_cast<int>(this->line_height)) return false;
				const PassengerJourney choice = PassengerServices(nullptr, true).Choose(StationID(this->window_number), it->second);
			if (choice.train == VehicleID::Invalid() || choice.arrival < 0) {
				GuiShowTooltips(this, GetEncodedString(STR_PASSENGER_JOURNEY_UNKNOWN), close_cond);
			} else {
				const int minute = std::max<int>(1, _settings_game.game_time.ticks_per_minute);
				StringID reason = choice.alternative_arrival < 0 ? STR_PASSENGER_JOURNEY_ONLY :
						choice.arrival < choice.alternative_arrival ? STR_PASSENGER_JOURNEY_EARLIER :
						choice.arrival > choice.alternative_arrival ? STR_PASSENGER_JOURNEY_FEWER : STR_PASSENGER_JOURNEY_TIE;
				const int64_t difference = (std::abs(choice.arrival - choice.alternative_arrival) + minute - 1) / minute;
				GuiShowTooltips(this, GetEncodedString(choice.alight == it->second ? STR_PASSENGER_JOURNEY_DIRECT : STR_PASSENGER_JOURNEY_CHANGE,
						choice.train, choice.alight, (choice.arrival + minute - 1) / minute, reason, difference), close_cond);
			}
			return true;
		}
		if (widget == WID_SV_RENAME) {
			GuiShowTooltips(this, GetEncodedString(STR_STATION_VIEW_RENAME_TOOLTIP_EXTRA, STR_STATION_VIEW_EDIT_TOOLTIP, STR_BUTTON_DEFAULT), close_cond);
			return true;
		}

		if (widget != WID_SV_ACCEPT_RATING_LIST || this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS)->GetString() == STR_STATION_VIEW_RATINGS_BUTTON ||
				_settings_client.gui.station_rating_tooltip_mode == SRTM_OFF) {
			return false;
		}

		int ofs_y = pt.y - this->ratings_list_y;
		if (ofs_y < 0) return false;

		const Station *st = Station::Get(this->window_number);
		for (const CargoSpec *cs : _sorted_standard_cargo_specs) {
			const GoodsEntry *ge = &st->goods[cs->Index()];
			if (!ge->HasRating() && ge->IsSupplyAllowed()) continue;
			ofs_y -= GetCharacterHeight(FontSize::Normal);
			if (ofs_y < 0) {
				if (ge->HasRating()) GuiShowStationRatingTooltip(this, st, cs);
				break;
			}
		}

		return true;
	}

	void OnPaint() override
	{
		const Station *st = Station::Get(this->window_number);
		this->service_rows.clear();
		this->visible_services.clear();
		this->fixed_destinations.clear();
		this->journey_rows.clear();
		CargoDataEntry cargo;
		BuildCargoList(&cargo, st);

		this->vscroll->SetCount(cargo.GetNumChildren() + this->service_rows.size());

		EnumBitSet<VehicleType, uint8_t> have_veh_types{};
		IterateOrderRefcountMapForDestinationID(st->index, [&](CompanyID cid, OrderType order_type, VehicleType veh_type, uint32_t refcount) {
			have_veh_types.Set(veh_type);
			return true;
		});

		/* disable some buttons */
		this->SetWidgetDisabledState(WID_SV_RENAME,   st->owner != _local_company);
		this->SetWidgetDisabledState(WID_SV_TRAINS,   !st->facilities.Test(StationFacility::Train) && !have_veh_types.Test(VehicleType::Train));
		this->SetWidgetDisabledState(WID_SV_ROADVEHS, !st->facilities.Test(StationFacility::TruckStop) && !st->facilities.Test(StationFacility::BusStop) && !have_veh_types.Test(VehicleType::Road));
		this->SetWidgetDisabledState(WID_SV_SHIPS,    !st->facilities.Test(StationFacility::Dock) && !have_veh_types.Test(VehicleType::Ship));
		this->SetWidgetDisabledState(WID_SV_PLANES,   !st->facilities.Test(StationFacility::Airport) && !have_veh_types.Test(VehicleType::Aircraft));
		this->SetWidgetDisabledState(WID_SV_CLOSE_AIRPORT, !st->facilities.Test(StationFacility::Airport) || st->owner != _local_company || st->owner == OWNER_NONE); // Also consider SE, where _local_company == OWNER_NONE
		this->SetWidgetLoweredState(WID_SV_CLOSE_AIRPORT, st->facilities.Test(StationFacility::Airport) && st->airport.IsClosed());

		extern const Station *_viewport_highlight_station;
		this->SetWidgetDisabledState(WID_SV_CATCHMENT, st->facilities.None());
		this->SetWidgetLoweredState(WID_SV_CATCHMENT, _viewport_highlight_station == st);

		this->DrawWidgets();

		if (!this->IsShaded()) {
			/* Draw 'accepted cargo' or 'cargo ratings'. */
			const NWidgetBase *wid = this->GetWidget<NWidgetBase>(WID_SV_ACCEPT_RATING_LIST);
			const Rect r = wid->GetCurrentRect();
			if (this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS)->GetString() == STR_STATION_VIEW_RATINGS_BUTTON) {
				int lines = this->DrawAcceptedCargo(r);
				if (lines > this->accepts_lines) { // Resize the widget, and perform re-initialization of the window.
					this->accepts_lines = lines;
					this->ReInit();
					return;
				}
			} else {
				int lines = this->DrawCargoRatings(r);
				if (lines > this->rating_lines) { // Resize the widget, and perform re-initialization of the window.
					this->rating_lines = lines;
					this->ReInit();
					return;
				}
			}

			/* Draw arrow pointing up/down for ascending/descending sorting */
			this->DrawSortButton(WID_SV_SORT_ORDER, sort_orders[1] != SO_ASCENDING);

			int pos = this->vscroll->GetPosition();

			int maxrows = this->vscroll->GetCapacity();

			displayed_rows.clear();

			/* Draw waiting cargo. */
			NWidgetBase *nwi = this->GetWidget<NWidgetBase>(WID_SV_WAITING);
			Rect waiting_rect = nwi->GetCurrentRect().Shrink(WidgetDimensions::scaled.framerect);
			this->DrawEntries(cargo, waiting_rect, pos, maxrows, 0);
			scroll_to_row = INT_MAX;
		}
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_SV_CAPTION) {
			const Station *st = Station::Get(this->window_number);
			return GetString(STR_STATION_VIEW_CAPTION, st->index, st->facilities);
		}

		return this->Window::GetWidgetString(widget, stringid);
	}

	/**
	 * Rebuild the cache for estimated destinations which is used to quickly show the "destination" entries
	 * even if we actually don't know the destination of a certain packet from just looking at it.
	 * @param cargo Cargo to recalculate the cache for.
	 */
	void RecalcDestinations(CargoType cargo)
	{
		const Station *st = Station::Get(this->window_number);
		CargoDataEntry &entry = cached_destinations.InsertOrRetrieve(cargo);
		entry.Clear();

		if (st->goods[cargo].data == nullptr) return;

		const FlowStatMap &flows = st->goods[cargo].data->flows;
		for (const auto &it : flows) {
			StationID from = it.GetOrigin();
			CargoDataEntry &source_entry = entry.InsertOrRetrieve(from);
			uint32_t prev_count = 0;
			for (const auto &flow_it : it) {
				StationID via = flow_it.second;
				CargoDataEntry &via_entry = source_entry.InsertOrRetrieve(via);
				if (via == this->window_number) {
					via_entry.InsertOrRetrieve(via).Update(flow_it.first - prev_count);
				} else {
					EstimateDestinations(cargo, from, via, flow_it.first - prev_count, via_entry);
				}
				prev_count = flow_it.first;
			}
		}
	}

	/**
	 * Estimate the amounts of cargo per final destination for a given cargo, source station and next hop and
	 * save the result as children of the given CargoDataEntry.
	 * @param cargo type of the cargo to estimate destinations for.
	 * @param source Source station of the given batch of cargo.
	 * @param next Intermediate hop to start the calculation at ("next hop").
	 * @param count Size of the batch of cargo.
	 * @param dest CargoDataEntry to save the results in.
	 */
	void EstimateDestinations(CargoType cargo, StationID source, StationID next, uint count, CargoDataEntry &dest, uint depth = 0)
	{
		if (depth <= 128 && Station::IsValidID(next) && Station::IsValidID(source)) {
			CargoDataEntry tmp;
			const GoodsEntry &ge = Station::Get(next)->goods[cargo];

			if (ge.data != nullptr) {
				const FlowStatMap &flowmap = ge.data->flows;
				FlowStatMap::const_iterator map_it = flowmap.find(source);
				if (map_it != flowmap.end()) {
					uint32_t prev_count = 0;
					for (FlowStat::const_iterator i = map_it->begin(); i != map_it->end(); ++i) {
						tmp.InsertOrRetrieve(i->second).Update(i->first - prev_count);
						prev_count = i->first;
					}
				}
			}

			if (tmp.GetCount() == 0) {
				dest.InsertOrRetrieve(StationID::Invalid()).Update(count);
			} else {
				uint sum_estimated = 0;
				while (sum_estimated < count) {
					for (CargoDataSet::iterator i = tmp.Begin(); i != tmp.End() && sum_estimated < count; ++i) {
						CargoDataEntry &child = **i;
						uint estimate = DivideApprox(child.GetCount() * count, tmp.GetCount());
						if (estimate == 0) estimate = 1;

						sum_estimated += estimate;
						if (sum_estimated > count) {
							estimate -= sum_estimated - count;
							sum_estimated = count;
						}

						if (estimate > 0) {
							if (child.GetStation() == next) {
								dest.InsertOrRetrieve(next).Update(estimate);
							} else {
								EstimateDestinations(cargo, source, child.GetStation(), estimate, dest, depth + 1);
							}
						}
					}

				}
			}
		} else {
			dest.InsertOrRetrieve(StationID::Invalid()).Update(count);
		}
	}

	/**
	 * Build up the cargo view for PLANNED mode and a specific cargo.
	 * @param cargo Cargo to show.
	 * @param flows The current station's flows for that cargo.
	 * @param entry The CargoDataEntry to save the results in.
	 */
	void BuildFlowList(CargoType cargo, const FlowStatMap &flows, CargoDataEntry *entry)
	{
		const CargoDataEntry *source_dest = this->cached_destinations.Retrieve(cargo);
		for (FlowStatMap::const_iterator it = flows.begin(); it != flows.end(); ++it) {
			if (it->IsInvalid()) continue;
			StationID from = it->GetOrigin();
			const CargoDataEntry *source_entry = source_dest->Retrieve(from);
			for (FlowStat::const_iterator flow_it = it->begin(); flow_it != it->end(); ++flow_it) {
				const CargoDataEntry *via_entry = source_entry->Retrieve(flow_it->second);
				for (CargoDataSet::iterator dest_it = via_entry->Begin(); dest_it != via_entry->End(); ++dest_it) {
					CargoDataEntry &dest_entry = **dest_it;
					ShowCargo(entry, cargo, from, flow_it->second, dest_entry.GetStation(), dest_entry.GetCount());
				}
			}
		}
	}

	/**
	 * Build up the cargo view for WAITING mode and a specific cargo.
	 * @param cargo Cargo to show.
	 * @param packets The current station's cargo list for that cargo.
	 * @param entry The CargoDataEntry to save the result in.
	 */
	void BuildCargoList(CargoType cargo, const StationCargoList &packets, CargoDataEntry *entry, bool fixed_waiting)
	{
		const CargoDataEntry *source_dest = this->cached_destinations.Retrieve(cargo);
		for (StationCargoList::ConstIterator it = packets.Packets()->begin(); it != packets.Packets()->end(); it++) {
			const CargoPacket *cp = *it;
			StationID next = it.GetKey();
			if (fixed_waiting || cp->passenger_destination != StationID::Invalid()) {
				if (cp->passenger_destination != StationID::Invalid()) this->fixed_destinations.insert(cp->passenger_destination);
				/* Display the stop on the ticket when it supersedes the CargoDist hop. */
				if (fixed_waiting && (cp->ticket.train != VehicleID::Invalid() || cp->ticket.rebooking == PassengerRebooking::Bus) && cp->ticket.alight != StationID::Invalid()) next = cp->ticket.alight;
				this->ShowCargo(entry, cargo, cp->GetFirstStation(), next, cp->passenger_destination, cp->Count());
				continue;
			}

			const CargoDataEntry *source_entry = source_dest->Retrieve(cp->GetFirstStation());
			if (source_entry == nullptr) {
				this->ShowCargo(entry, cargo, cp->GetFirstStation(), next, StationID::Invalid(), cp->Count());
				continue;
			}

			const CargoDataEntry *via_entry = source_entry->Retrieve(next);
			if (via_entry == nullptr) {
				this->ShowCargo(entry, cargo, cp->GetFirstStation(), next, StationID::Invalid(), cp->Count());
				continue;
			}

			uint remaining = cp->Count();
			for (CargoDataSet::iterator dest_it = via_entry->Begin(); dest_it != via_entry->End();) {
				CargoDataEntry &dest_entry = **dest_it;

				/* Advance iterator here instead of in the for statement to test whether this is the last entry */
				++dest_it;

				uint val;
				if (dest_it == via_entry->End()) {
					/* Allocate all remaining waiting cargo to the last destination to avoid
					 * waiting cargo being "lost", and the displayed total waiting cargo
					 * not matching GoodsEntry::TotalCount() */
					val = remaining;
				} else {
					val = std::min<uint>(remaining, DivideApprox(cp->Count() * dest_entry.GetCount(), via_entry->GetCount()));
					remaining -= val;
				}
				this->ShowCargo(entry, cargo, cp->GetFirstStation(), next, dest_entry.GetStation(), val);
			}
		}
		this->ShowCargo(entry, cargo, NEW_STATION, NEW_STATION, NEW_STATION, packets.ReservedCount());
	}

	/**
	 * Build up the cargo view for all cargoes.
	 * @param entry The root cargo entry to save all results in.
	 * @param st The station to calculate the cargo view from.
	 */
	void BuildCargoList(CargoDataEntry *entry, const Station *st)
	{
		for (CargoType cargo : EnumRange(NUM_CARGO)) {
			if (this->current_mode == MODE_WAITING && st->goods[cargo].ConstCargoList().TotalCount() == 0) continue;
			if (this->ShowPassengerServices(cargo)) {
				const auto &packets = st->goods[cargo].ConstCargoList();
				if (packets.TotalCount() != 0) {
					entry->InsertOrRetrieve(cargo).Update(packets.TotalCount());
					this->BuildServiceRows(cargo, packets);
				}
				continue;
			}
			const bool fixed_waiting = this->current_mode == MODE_WAITING && cargo == GetCargoTypeByLabel(CT_PASSENGERS) &&
					_settings_game.linkgraph.AssignPassengerDestinations() && _settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual;
			if (!fixed_waiting && this->cached_destinations.Retrieve(cargo) == nullptr) {
				this->RecalcDestinations(cargo);
			}

			if (this->current_mode == MODE_WAITING) {
				this->BuildCargoList(cargo, st->goods[cargo].ConstCargoList(), entry, fixed_waiting);
			} else {
				this->BuildFlowList(cargo, st->goods[cargo].ConstFlows(), entry);
			}
		}
	}

	/**
	 * Mark a specific row, characterized by its CargoDataEntry, as expanded.
	 * @param entry The row to be marked as expanded.
	 */
	void SetDisplayedRow(const CargoDataEntry &entry)
	{
		std::vector<StationID> stations;
		const CargoDataEntry *parent = entry.GetParent();
		if (parent->GetParent() == nullptr) {
			this->displayed_rows.push_back(RowDisplay(&this->expanded_rows, entry.GetCargo()));
			return;
		}

		StationID next = entry.GetStation();
		while (parent->GetParent()->GetParent() != nullptr) {
			stations.push_back(parent->GetStation());
			parent = parent->GetParent();
		}

		CargoType cargo = parent->GetCargo();
		CargoDataEntry *filter = this->expanded_rows.Retrieve(cargo);
		while (!stations.empty()) {
			filter = filter->Retrieve(stations.back());
			stations.pop_back();
		}

		this->displayed_rows.push_back(RowDisplay(filter, next));
	}

	/**
	 * Select the correct string for an entry referring to the specified station.
	 * @param station Station the entry is showing cargo for.
	 * @param here String to be shown if the entry refers to the same station as this station GUI belongs to.
	 * @param other_station String to be shown if the entry refers to a specific other station.
	 * @param any String to be shown if the entry refers to "any station".
	 * @return One of the three given strings or STR_STATION_VIEW_RESERVED, depending on what station the entry refers to.
	 */
	StringID GetEntryString(StationID station, StringID here, StringID other_station, StringID any) const
	{
		if (station == this->window_number) {
			return here;
		} else if (station == StationID::Invalid()) {
			return any;
		} else if (station == NEW_STATION) {
			return STR_STATION_VIEW_RESERVED;
		} else {
			return other_station;
		}
	}

	StringID GetGroupingString(Grouping grouping, StationID station) const
	{
		switch (grouping) {
			case GR_SOURCE: return this->GetEntryString(station, STR_STATION_VIEW_FROM_HERE, STR_STATION_VIEW_FROM, STR_STATION_VIEW_FROM_ANY);
			case GR_NEXT: return this->GetEntryString(station, STR_STATION_VIEW_VIA_HERE, STR_STATION_VIEW_VIA, STR_STATION_VIEW_VIA_ANY);
			case GR_DESTINATION: return this->GetEntryString(station, STR_STATION_VIEW_TO_HERE, STR_STATION_VIEW_TO, STR_STATION_VIEW_TO_ANY);
			default: NOT_REACHED();
		}
	}

	/**
	 * Determine if we need to show the special "non-stop" string.
	 * @param cd Entry we are going to show.
	 * @param station Station the entry refers to.
	 * @param column The "column" the entry will be shown in.
	 * @return either STR_STATION_VIEW_VIA or STR_STATION_VIEW_NONSTOP.
	 */
	StringID SearchNonStop(CargoDataEntry &cd, StationID station, int column)
	{
		assert(column < NUM_COLUMNS);
		CargoDataEntry *parent = cd.GetParent();
		for (int i = column - 1; i > 0; --i) {
			if (this->groupings[i] == GR_DESTINATION) {
				if (parent->GetStation() == station) {
					return STR_STATION_VIEW_NONSTOP;
				} else {
					return STR_STATION_VIEW_VIA;
				}
			}
			parent = parent->GetParent();
		}

		if (column < NUM_COLUMNS - 1 && this->groupings[column + 1] == GR_DESTINATION) {
			CargoDataSet::iterator begin = cd.Begin();
			CargoDataSet::iterator end = cd.End();
			if (begin != end && ++(cd.Begin()) == end && (*(begin))->GetStation() == station) {
				return STR_STATION_VIEW_NONSTOP;
			} else {
				return STR_STATION_VIEW_VIA;
			}
		}

		return STR_STATION_VIEW_VIA;
	}

	/**
	* Draw icons of waiting cargo.
	* @param cargo type of cargo
	* @param waiting number of waiting units
	* @param r Rect to draw within
	*/
	void DrawCargoIcons(CargoType cargo, uint waiting, const Rect &r) const
	{
		int width = ScaleSpriteTrad(10);
		uint num = std::min<uint>((waiting + (width / 2)) / width, r.Width() / width); // maximum is width / 10 icons so it won't overflow
		if (num == 0) return;

		SpriteID sprite = CargoSpec::Get(cargo)->GetCargoIcon();

		int x = _current_text_dir == TD_RTL ? r.left : r.right - num * width;
		int y = CentreBounds(r.top, r.bottom, this->cargo_icon_size.height);
		do {
			DrawSprite(sprite, PAL_NONE, x, y);
			x += width;
		} while (--num);
	}

	/**
	 * Draw the given cargo entries in the station GUI.
	 * @param entry Root entry for all cargo to be drawn.
	 * @param r Screen rectangle to draw into.
	 * @param pos Current row to be drawn to (counted down from 0 to -maxrows, same as vscroll->GetPosition()).
	 * @param maxrows Maximum row to be drawn.
	 * @param column Current "column" being drawn.
	 * @param cargo Current cargo being drawn (if cargo column has been passed).
	 * @return row (in "pos" counting) after the one we have last drawn to.
	 */
	int DrawEntries(CargoDataEntry &entry, const Rect &r, int pos, int maxrows, int column, CargoType cargo = INVALID_CARGO)
	{
		assert(column < NUM_COLUMNS);
		if (this->sortings[column] == CargoSortType::AsGrouping) {
			if (this->groupings[column] != GR_CARGO) {
				entry.Resort(CargoSortType::StationString, this->sort_orders[column]);
			}
		} else {
			entry.Resort(CargoSortType::Count, this->sort_orders[column]);
		}
		int text_y_offset = (this->line_height - GetCharacterHeight(FontSize::Normal)) / 2;
		for (CargoDataSet::iterator i = entry.Begin(); i != entry.End(); ++i) {
			CargoDataEntry &cd = **i;

			Grouping grouping = this->groupings[column];
			if (grouping == GR_CARGO) cargo = cd.GetCargo();
			bool auto_distributed = _settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual;

			if (pos > -maxrows && pos <= 0) {
				StringID str = STR_EMPTY;
				StationID station = StationID::Invalid();
				int y = r.top - pos * this->line_height;
				if (this->groupings[column] == GR_CARGO) {
					str = STR_STATION_VIEW_WAITING_CARGO;
				} else {
					if (!auto_distributed) grouping = GR_SOURCE;
					station = cd.GetStation();
					str = this->GetGroupingString(grouping, station);
					if (grouping == GR_DESTINATION && station == StationID::Invalid() && this->passenger_group_default && cargo == GetCargoTypeByLabel(CT_PASSENGERS)) str = STR_PASSENGER_SERVICE_NO_DESTINATION;
					if (grouping == GR_NEXT && str == STR_STATION_VIEW_VIA) str = this->SearchNonStop(cd, station, column);

					if (pos == -this->scroll_to_row && Station::IsValidID(station)) {
						ScrollMainWindowToTile(Station::Get(station)->xy);
					}
				}

				bool rtl = _current_text_dir == TD_RTL;
				Rect text = r.Indent(column * WidgetDimensions::scaled.hsep_indent, rtl).Indent(this->expand_shrink_width, !rtl);
				Rect shrink = r.WithWidth(this->expand_shrink_width, !rtl);

				std::string label = GetString(str, cargo, cd.GetCount(), station);
				if (_settings_game.linkgraph.AssignPassengerDestinations() && this->current_mode == MODE_WAITING && grouping == GR_DESTINATION &&
						cargo == GetCargoTypeByLabel(CT_PASSENGERS) && this->fixed_destinations.contains(station)) {
					this->journey_rows.emplace(y, station);
					label += GetString(STR_PASSENGER_JOURNEY_HINT);
				}
				int label_end = DrawString(text.left, text.right, y + text_y_offset, label);
				if (grouping == GR_CARGO && !this->ShowPassengerServices(cargo)) {
					const int gap = WidgetDimensions::scaled.hsep_normal;
					Rect icons{rtl ? text.left : label_end + gap, y, rtl ? label_end - gap : text.right, y + this->line_height - 1};
					if (icons.Width() > 0) this->DrawCargoIcons(cargo, cd.GetCount(), icons);
				}

				if (column < NUM_COLUMNS - 1 && !(grouping == GR_CARGO && this->ShowPassengerServices(cargo))) {
					std::string_view sym;
					if (cd.GetNumChildren() > 0) {
						sym = "-";
					} else if (auto_distributed && str != STR_STATION_VIEW_RESERVED) {
						sym = "+";
					} else {
						/* Only draw '+' if there is something to be shown. */
						const GoodsEntry &ge = Station::Get(this->window_number)->goods[cargo];
						if (grouping == GR_CARGO && (ge.CargoReservedCount() > 0 || cd.HasTransfers())) {
							sym = "+";
						}
					}
					if (!sym.empty()) DrawString(shrink.left, shrink.right, y + text_y_offset, sym, TextColour::Yellow);
				}
				this->SetDisplayedRow(cd);
			}
			--pos;
			if (grouping == GR_CARGO && this->ShowPassengerServices(cargo)) {
				for (size_t index = 0; index < this->service_rows.size(); ++index, --pos) {
					if (pos > 0 || pos <= -maxrows) continue;
					const ServiceRow &row = this->service_rows[index];
					const bool rtl = _current_text_dir == TD_RTL;
					const Rect line = r.Indent(row.path.size() * WidgetDimensions::scaled.hsep_indent, rtl).Indent(this->expand_shrink_width, !rtl);
					const int y = r.top - pos * this->line_height;
					const bool header = row.path.empty();
					const bool booked = row.section == TicketSection::Booked;
					const size_t train_depth = booked ? BookedTrainDepth(row.path) : 0;
					const bool departure = booked && train_depth == 2;
					if (header || (booked && train_depth <= 2)) {
						const std::string total = GetString(STR_PASSENGER_SERVICE_COUNT, cargo, row.count);
						const int width = std::min<int>(line.Width(), GetStringBoundingBox(total).width);
						const Rect amount = line.WithWidth(width, !rtl);
						const Rect name = line.Indent(width + WidgetDimensions::scaled.hsep_normal, !rtl);
						std::string label = row.label;
						if (departure && row.count != 0) {
							const auto &key = row.path.back();
							auto delay = row.untimed ? std::nullopt : IsolatedDepartureDelay(Vehicle::GetIfValid(key.train), StationID{static_cast<uint16_t>(this->window_number)}, key.call, key.visit);
							label += delay ? GetString(STR_PASSENGER_LIST_DEPARTURE, STR_JUST_TT_TIME, _state_ticks + *delay) : GetString(STR_PASSENGER_SERVICE_TIME_PENDING);
						}
						if (name.left <= name.right) DrawString(name.left, name.right, y + text_y_offset, label);
						DrawString(amount.left, amount.right, y + text_y_offset, total);
					} else {
						DrawString(line.left, line.right, y + text_y_offset, row.label);
					}
					if (row.expandable) {
						Rect marker = r.WithWidth(this->expand_shrink_width, !rtl);
						const bool expanded = header ? this->open_ticket_sections.contains(row.section) : this->expanded_services.contains(row.path);
						DrawString(marker.left, marker.right, y + text_y_offset, expanded ? "-" : "+", TextColour::Yellow);
					}

					this->visible_services.emplace(this->displayed_rows.size(), index);
					this->displayed_rows.emplace_back(nullptr, StationID::Invalid());
				}
				continue;
			}
			if ((auto_distributed || column == 0) && column < NUM_COLUMNS - 1) {
				pos = this->DrawEntries(cd, r, pos, maxrows, column + 1, cargo);
			}
		}
		return pos;
	}

	/**
	 * Draw accepted cargo in the #WID_SV_ACCEPT_RATING_LIST widget.
	 * @param r Rectangle of the widget.
	 * @return Number of lines needed for drawing the accepted cargo.
	 */
	int DrawAcceptedCargo(const Rect &r) const
	{
		const Station *st = Station::Get(this->window_number);
		Rect tr = r.Shrink(WidgetDimensions::scaled.framerect);

		int bottom = DrawStringMultiLine(tr.left, tr.right, tr.top, INT32_MAX, GetString(STR_STATION_VIEW_ACCEPTS_CARGO, GetAcceptanceMask(st)));
		return CeilDiv(bottom - r.top - WidgetDimensions::scaled.framerect.top, GetCharacterHeight(FontSize::Normal));
	}

	/**
	 * Draw cargo ratings in the #WID_SV_ACCEPT_RATING_LIST widget.
	 * @param r Rectangle of the widget.
	 * @return Number of lines needed for drawing the cargo ratings.
	 */
	int DrawCargoRatings(const Rect &r)
	{
		const Station *st = Station::Get(this->window_number);
		bool rtl = _current_text_dir == TD_RTL;
		Rect tr = r.Shrink(WidgetDimensions::scaled.framerect);

		if (st->town->exclusive_counter > 0) {
			tr.top = DrawStringMultiLine(tr, GetString(st->town->exclusivity == st->owner ? STR_STATION_VIEW_EXCLUSIVE_RIGHTS_SELF : STR_STATION_VIEW_EXCLUSIVE_RIGHTS_COMPANY, st->town->exclusivity));
			tr.top += WidgetDimensions::scaled.vsep_wide;
		}

		if (EconTime::UsingWallclockUnits()) {
			DrawString(tr, ReplaceWallclockMinutesUnit() ? STR_STATION_VIEW_SUPPLY_RATINGS_TITLE_PRODUCTION_INTERVAL : STR_STATION_VIEW_SUPPLY_RATINGS_TITLE_MINUTE);
		} else {
			DrawString(tr, STR_STATION_VIEW_SUPPLY_RATINGS_TITLE_MONTH);
		}
		tr.top += GetCharacterHeight(FontSize::Normal);

		this->ratings_list_y = tr.top;

		for (const CargoSpec *cs : _sorted_standard_cargo_specs) {
			const GoodsEntry *ge = &st->goods[cs->Index()];
			if (!ge->HasRating()) {
				if (!ge->IsSupplyAllowed()) {
					Rect rating_rect = tr.Indent(WidgetDimensions::scaled.hsep_indent, rtl);
					int x = DrawString(rating_rect, cs->name, TextColour::White);
					if (x != 0) {
						int line_y = rating_rect.top + (GetCharacterHeight(FontSize::Normal) / 2) - 1;
						GfxDrawLine(rating_rect.left, line_y, x, line_y, PC_WHITE, 1);
					}
					tr.top += GetCharacterHeight(FontSize::Normal);
				}
				continue;
			}

			const LinkGraph *lg = LinkGraph::GetIfValid(ge->link_graph);

			Rect rating_rect = tr.Indent(WidgetDimensions::scaled.hsep_indent, rtl);
			int x = DrawString(rating_rect, GetString(STR_STATION_VIEW_CARGO_SUPPLY_RATING,
					cs->name,
					lg != nullptr ? lg->Monthly((*lg)[ge->node].Supply()) : 0,
					STR_CARGO_RATING_APPALLING + (ge->rating >> 5),
					ToPercent8(ge->rating)));
			if (!ge->IsSupplyAllowed() && x != 0) {
				int line_y = rating_rect.top + (GetCharacterHeight(FontSize::Normal) / 2) - 1;
				GfxDrawLine(rating_rect.left, line_y, x, line_y, PC_WHITE, 1);
			}
			tr.top += GetCharacterHeight(FontSize::Normal);
		}
		return CeilDiv(tr.top - r.top - WidgetDimensions::scaled.framerect.top, GetCharacterHeight(FontSize::Normal));
	}

	/**
	 * Expand or collapse a specific row.
	 * @param filter Parent of the row.
	 * @param next ID pointing to the row.
	 */
	template <class Tid>
	void HandleCargoWaitingClick(CargoDataEntry *filter, Tid next)
	{
		if (filter->Retrieve(next) != nullptr) {
			filter->Remove(next);
		} else {
			filter->InsertOrRetrieve(next);
		}
	}

	void HandleCargoWaitingClick(int row, int click_x)
	{
		if (row < 0 || (uint)row >= this->displayed_rows.size()) return;
		const RowDisplay &clicked = this->displayed_rows[row];
		if (auto it = this->visible_services.find(row); it != this->visible_services.end()) {
			const ServiceRow &service = this->service_rows[it->second];
			const Rect area = this->GetWidget<NWidgetBase>(WID_SV_WAITING)->GetCurrentRect().Shrink(WidgetDimensions::scaled.framerect);
			const bool rtl = _current_text_dir == TD_RTL;
			const Rect marker = area.WithWidth(this->expand_shrink_width, !rtl);
			const bool booked = service.section == TicketSection::Booked;
			const size_t train_depth = booked ? BookedTrainDepth(service.path) : 0;
			if (service.path.empty()) {
				if (service.expandable && this->open_ticket_sections.erase(service.section) == 0) this->open_ticket_sections.insert(service.section);
			} else if (booked && train_depth == 1 && (click_x < marker.left || click_x > marker.right)) {
				const auto &key = service.path.back();
				const Vehicle *v = Vehicle::GetIfValid(key.train);
				/* A booked leg names a rail, air or water vehicle; a bus ticket only
				 * names a direction and has no single working to open. */
				if (v != nullptr && v->type != VehicleType::Road && v->orders != nullptr && v->orders->index.base() == key.id) ShowVehicleViewWindow(v);
			} else if (_ctrl_pressed && (booked ? train_depth > 2 : service.path.size() > 1) && service.path.back().id >= 0) {
				StationID id{static_cast<uint16_t>(service.path.back().id)};
				if (Station::IsValidID(id)) ScrollMainWindowToTile(Station::Get(id)->xy);
			} else if (service.expandable) {
				if (this->expanded_services.erase(service.path) == 0) this->expanded_services.insert(service.path);
			}
		} else if (clicked.filter == &this->expanded_rows && this->ShowPassengerServices(clicked.next_cargo)) {
			return; // Passenger total. Each ticket section has its own expansion control.
		} else if (_ctrl_pressed) {
			this->scroll_to_row = row;
		} else {
			RowDisplay &display = this->displayed_rows[row];
			if (display.filter == &this->expanded_rows) {
				this->HandleCargoWaitingClick<CargoType>(display.filter, display.next_cargo);
			} else {
				this->HandleCargoWaitingClick<StationID>(display.filter, display.next_station);
			}
		}
		this->SetWidgetDirty(WID_SV_WAITING);
		this->SetWidgetDirty(WID_SV_SCROLLBAR);
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		Window *w = FindWindowByClass(WindowClass::QueryString);

		switch (widget) {
			case WID_SV_WAITING:
				this->HandleCargoWaitingClick(this->vscroll->GetScrolledRowFromWidget(pt.y, this, WID_SV_WAITING, WidgetDimensions::scaled.framerect.top) - this->vscroll->GetPosition(), pt.x);
				break;

			case WID_SV_CATCHMENT:
				SetViewportCatchmentStation(Station::Get(this->window_number), !this->IsWidgetLowered(WID_SV_CATCHMENT));

				if (w != nullptr && this->IsWidgetLowered(WID_SV_CATCHMENT)) {
					if (w->parent->window_class == WindowClass::StationView && w->IsWidgetLowered(WID_QS_MOVE)) SetViewportStationRect(Station::Get(w->parent->window_number), true);
					if (w->parent->window_class == WindowClass::WaypointView && w->IsWidgetLowered(WID_QS_MOVE)) SetViewportWaypointRect(Waypoint::Get(w->parent->window_number), true);
				}
				break;

			case WID_SV_LOCATION:
				if (_ctrl_pressed) {
					ShowExtraViewportWindow(Station::Get(this->window_number)->xy);
				} else {
					ScrollMainWindowToTile(Station::Get(this->window_number)->xy);
				}
				break;

			case WID_SV_ACCEPTS_RATINGS: {
				/* Swap between 'accepts' and 'ratings' view. */
				int height_change;
				NWidgetCore *nwi = this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS);
				if (this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS)->GetString() == STR_STATION_VIEW_RATINGS_BUTTON) {
					nwi->SetStringTip(STR_STATION_VIEW_ACCEPTS_BUTTON, STR_STATION_VIEW_ACCEPTS_TOOLTIP); // Switch to accepts view.
					height_change = this->rating_lines - this->accepts_lines;
				} else {
					nwi->SetStringTip(STR_STATION_VIEW_RATINGS_BUTTON, STR_STATION_VIEW_RATINGS_TOOLTIP); // Switch to ratings view.
					height_change = this->accepts_lines - this->rating_lines;
				}
				this->ReInit(0, height_change * GetCharacterHeight(FontSize::Normal));
				break;
			}

			case WID_SV_RENAME:
				if (_ctrl_pressed) {
					this->ToggleWidgetLoweredState(widget);
					this->SetWidgetDirty(widget);
					if (this->IsWidgetLowered(widget)) {
						this->place_object_active = true;
						SetObjectToPlaceWnd(ANIMCURSOR_PICKSTATION, PAL_NONE, HT_RECT, this);
					} else {
						ResetObjectToPlace();
					}
					break;
				}
				ResetObjectToPlace();
				this->HandleButtonClick(widget);
				ShowQueryString(GetString(STR_STATION_NAME, this->window_number), STR_STATION_VIEW_EDIT_STATION_SIGN, MAX_LENGTH_STATION_NAME_CHARS,
						this, CS_ALPHANUMERAL, {QueryStringFlag::EnableDefault, QueryStringFlag::LengthIsInChars, QueryStringFlag::EnableMove});
				break;

			case WID_SV_CLOSE_AIRPORT:
				Command<Commands::OpenCloseAirport>::Post(this->window_number);
				break;

			case WID_SV_TRAINS:   // Show list of scheduled trains to this station
			case WID_SV_ROADVEHS: // Show list of scheduled road-vehicles to this station
			case WID_SV_SHIPS:    // Show list of scheduled ships to this station
			case WID_SV_PLANES: { // Show list of scheduled aircraft to this station
				Owner owner = Station::Get(this->window_number)->owner;
				ShowVehicleListWindow(owner, (VehicleType)(widget - WID_SV_TRAINS), (StationID)this->window_number);
				break;
			}

			case WID_SV_SORT_BY: {
				/* The initial selection is composed of current mode and
				 * sorting criteria for columns 1, 2, and 3. Column 0 is always
				 * sorted by cargo type. The others can theoretically be sorted
				 * by different things but there is no UI for that. */
				ShowDropDownMenu(this, StationViewWindow::sort_names,
						this->current_mode * 2 + (this->sortings[1] == CargoSortType::Count ? 1 : 0),
						WID_SV_SORT_BY, 0, 0);
				break;
			}

			case WID_SV_GROUP_BY: {
				auto names = std::span<const StringID>(group_names);
				if (this->current_mode == MODE_PLANNED) names = names.first(names.size() - 1);
				ShowDropDownMenu(this, names, this->grouping_index, WID_SV_GROUP_BY, 0, 0);
				break;
			}

			case WID_SV_SORT_ORDER: { // flip sorting method asc/desc
				this->SelectSortOrder(this->sort_orders[1] == SO_ASCENDING ? SO_DESCENDING : SO_ASCENDING);
				this->SetTimeout();
				this->LowerWidget(WID_SV_SORT_ORDER);
				break;
			}

			case WID_SV_HISTORY: {
				ShowStationCargo((StationID)this->window_number);
				break;
			}

			case WID_SV_TICKET_QUERY: ShowPassengerTicketQuery(StationID{static_cast<uint16_t>(this->window_number)}); break;
			case WID_SV_DEPARTURES: {
				ShowDeparturesWindow((StationID)this->window_number);
				break;
			}

			case WID_SV_ACCEPT_RATING_LIST: {
				if (this->owner != _local_company || !_ctrl_pressed || this->GetWidget<NWidgetCore>(WID_SV_ACCEPTS_RATINGS)->GetString() == STR_STATION_VIEW_RATINGS_BUTTON) break;
				int row = this->GetRowFromWidget(pt.y, WID_SV_ACCEPT_RATING_LIST, WidgetDimensions::scaled.framerect.top, GetCharacterHeight(FontSize::Normal));
				if (row < 1) break;
				const Station *st = Station::Get(this->window_number);
				for (const CargoSpec *cs : _sorted_standard_cargo_specs) {
					const GoodsEntry *ge = &st->goods[cs->Index()];
					if (!ge->HasRating() && ge->IsSupplyAllowed()) continue;
					if (row == 1) {
						Command<Commands::SetStationCargoAllowedSupply>::Post(STR_ERROR_CAN_T_DO_THIS, this->window_number, cs->Index(), !ge->IsSupplyAllowed());
					}
					row--;
				}
				break;
			}
		}
	}

	void OnPlaceObject(Point pt, TileIndex tile) override
	{
		if (IsTileType(tile, TileType::Station)) {
			Command<Commands::ExchangeStationNames>::Post(STR_ERROR_CAN_T_EXCHANGE_STATION_NAMES, this->window_number, GetStationIndex(tile));
			ResetObjectToPlace();
		}
	}

	void OnPlaceObjectAbort() override
	{
		this->place_object_active = false;
		this->RaiseWidget(WID_SV_RENAME);
		this->SetWidgetDirty(WID_SV_RENAME);
	}

	void OnTimeout() override
	{
		if (!this->place_object_active) {
			this->RaiseWidget(WID_SV_RENAME);
			this->SetWidgetDirty(WID_SV_RENAME);
		}
	}

	/**
	 * Select a new sort order for the cargo view.
	 * @param order New sort order.
	 */
	void SelectSortOrder(SortOrder order)
	{
		this->sort_orders[1] = this->sort_orders[2] = this->sort_orders[3] = order;
		_settings_client.gui.station_gui_sort_order = this->sort_orders[1];
		this->SetDirty();
	}

	/**
	 * Select a new sort criterium for the cargo view.
	 * @param index Row being selected in the sort criteria drop down.
	 */
	void SelectSortBy(int index)
	{
		const Mode previous_mode = this->current_mode;
		_settings_client.gui.station_gui_sort_by = index;
		switch (StationViewWindow::sort_names[index].base()) {
			case STR_STATION_VIEW_WAITING_STATION.base():
				this->current_mode = MODE_WAITING;
				this->sortings[1] = this->sortings[2] = this->sortings[3] = CargoSortType::AsGrouping;
				break;
			case STR_STATION_VIEW_WAITING_AMOUNT.base():
				this->current_mode = MODE_WAITING;
				this->sortings[1] = this->sortings[2] = this->sortings[3] = CargoSortType::Count;
				break;
			case STR_STATION_VIEW_PLANNED_STATION.base():
				this->current_mode = MODE_PLANNED;
				this->sortings[1] = this->sortings[2] = this->sortings[3] = CargoSortType::AsGrouping;
				break;
			case STR_STATION_VIEW_PLANNED_AMOUNT.base():
				this->current_mode = MODE_PLANNED;
				this->sortings[1] = this->sortings[2] = this->sortings[3] = CargoSortType::Count;
				break;
			default:
				NOT_REACHED();
		}
		/* Display the current sort variant */
		if (this->current_mode != previous_mode) this->ApplyGroupingPreference();
		this->GetWidget<NWidgetCore>(WID_SV_SORT_BY)->SetString(StationViewWindow::sort_names[index]);
		this->SetDirty();
	}

	/**
	 * Select a new grouping mode for the cargo view.
	 * @param index Row being selected in the grouping drop down.
	 */
	void SelectGroupBy(int index)
	{
		if (this->grouping_index != index) {
			this->displayed_rows.clear();
			this->visible_services.clear();
			this->journey_rows.clear();
			this->expanded_rows.Clear();
			this->vscroll->SetPosition(0);
		}
		this->grouping_index = index;
		this->GetWidget<NWidgetCore>(WID_SV_GROUP_BY)->SetString(StationViewWindow::group_names[index]);
		switch (StationViewWindow::group_names[index].base()) {
			case STR_PASSENGER_SERVICE_GROUP.base():
			case STR_STATION_VIEW_GROUP_S_V_D.base():
				this->groupings[1] = GR_SOURCE;
				this->groupings[2] = GR_NEXT;
				this->groupings[3] = GR_DESTINATION;
				break;
			case STR_STATION_VIEW_GROUP_S_D_V.base():
				this->groupings[1] = GR_SOURCE;
				this->groupings[2] = GR_DESTINATION;
				this->groupings[3] = GR_NEXT;
				break;
			case STR_STATION_VIEW_GROUP_V_S_D.base():
				this->groupings[1] = GR_NEXT;
				this->groupings[2] = GR_SOURCE;
				this->groupings[3] = GR_DESTINATION;
				break;
			case STR_STATION_VIEW_GROUP_V_D_S.base():
				this->groupings[1] = GR_NEXT;
				this->groupings[2] = GR_DESTINATION;
				this->groupings[3] = GR_SOURCE;
				break;
			case STR_STATION_VIEW_GROUP_D_S_V.base():
				this->groupings[1] = GR_DESTINATION;
				this->groupings[2] = GR_SOURCE;
				this->groupings[3] = GR_NEXT;
				break;
			case STR_STATION_VIEW_GROUP_D_V_S.base():
				this->groupings[1] = GR_DESTINATION;
				this->groupings[2] = GR_NEXT;
				this->groupings[3] = GR_SOURCE;
				break;
		}
		this->SetDirty();
	}

	void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		if (widget == WID_SV_SORT_BY) {
			this->SelectSortBy(index);
		} else {
			(this->passenger_group_default ? _settings_client.gui.station_gui_ticket_group_order : _settings_client.gui.station_gui_group_order) = index;
			this->SelectGroupBy(index);
		}
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!str.has_value()) return;

		Command<Commands::RenameStation>::Post(STR_ERROR_CAN_T_RENAME_STATION, this->window_number, _ctrl_pressed, *str);
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_SV_WAITING, WidgetDimensions::scaled.framerect.Vertical());
	}

	/**
	 * Some data on this window has become invalid. Invalidate the cache for the given cargo if necessary.
	 * @param data Information about the changed data. If it's a valid cargo type, invalidate the cargo data.
	 * @param gui_scope Whether the call is done from GUI scope. You may not do everything when not in GUI scope. See #InvalidateWindowData() for details.
	 */
	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (gui_scope) {
			if (data >= 0 && data < NUM_CARGO) {
				this->cached_destinations.Remove((CargoType)data);
			} else {
				this->ApplyGroupingPreference();
				this->ReInit();
			}
		}
	}

	bool IsNewGRFInspectable() const override
	{
		return ::IsNewGRFInspectable(GrfSpecFeature::FakeStationStruct, this->window_number);
	}

	void ShowNewGRFInspectWindow() const override
	{
		::ShowNewGRFInspectWindow(GrfSpecFeature::FakeStationStruct, this->window_number);
	}
};

static WindowDesc _station_view_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "view_station", 249, 117,
	WindowClass::StationView, WindowClass::None,
	{},
	_nested_station_view_widgets
);

/**
 * Opens StationViewWindow for given station
 *
 * @param station station which window should be opened
 */
void ShowStationViewWindow(StationID station)
{
	AllocateWindowDescFront<StationViewWindow>(_station_view_desc, station);
}

/** Struct containing TileIndex and StationID */
struct TileAndStation {
	TileIndex tile;    ///< TileIndex
	StationID station; ///< StationID
};

static std::vector<TileAndStation> _deleted_stations_nearby;
static std::vector<StationID> _stations_nearby_list;

/**
 * Add station on this tile to _stations_nearby_list if it's fully within the
 * station spread.
 * @param tile Tile just being checked
 * @param ctx Pointer to TileArea context
 * @tparam T the station filter type
 */
template <class T>
static void AddNearbyStation(TileIndex tile, TileArea *ctx)
{
	/* First check if there were deleted stations here */
	for (auto it = _deleted_stations_nearby.begin(); it != _deleted_stations_nearby.end(); /* nothing */) {
		if (it->tile == tile) {
			_stations_nearby_list.push_back(it->station);
			it = _deleted_stations_nearby.erase(it);
		} else {
			++it;
		}
	}

	if constexpr (std::is_same_v<T, StationTypeFilter>) {
		for (int z = int(GetTileZ(tile)) - 1; z <= int(GetTileZ(tile)); ++z) {
			auto it = _buried_tracks.find({z, tile});
			if (it != _buried_tracks.end() && it->second.facility != UINT16_MAX) {
				auto *below = Station::GetIfValid(StationID{it->second.facility});
				if (below != nullptr && below->owner == _local_company && std::ranges::find(_stations_nearby_list, below->index) == _stations_nearby_list.end() &&
						below->rect.BeforeAddRect(ctx->tile, ctx->w, ctx->h, StationRect::ADD_TEST).Succeeded()) _stations_nearby_list.push_back(below->index);
			}
			auto road_it = _buried_roads.find({z, tile});
			if (road_it == _buried_roads.end() || road_it->second.facility == UINT16_MAX) continue;
			auto *road_below = Station::GetIfValid(StationID{road_it->second.facility});
			if (road_below != nullptr && road_below->owner == _local_company && std::ranges::find(_stations_nearby_list, road_below->index) == _stations_nearby_list.end() &&
					road_below->rect.BeforeAddRect(ctx->tile, ctx->w, ctx->h, StationRect::ADD_TEST).Succeeded()) _stations_nearby_list.push_back(road_below->index);
		}
		Station *deck = GetBridgePlatform(tile);
		if (deck != nullptr && deck->owner == _local_company && std::ranges::find(_stations_nearby_list, deck->index) == _stations_nearby_list.end() &&
				deck->rect.BeforeAddRect(ctx->tile, ctx->w, ctx->h, StationRect::ADD_TEST).Succeeded()) _stations_nearby_list.push_back(deck->index);
	}
	/* Check if own station and if we stay within station spread */
	if (!IsTileType(tile, TileType::Station)) return;

	StationID sid = GetStationIndex(tile);

	/* This station is (likely) a waypoint */
	if (!T::IsValidID(sid)) return;

	BaseStation *st = BaseStation::Get(sid);
	if (st->owner != _local_company || std::ranges::find(_stations_nearby_list, sid) != _stations_nearby_list.end()) return;

	if (st->rect.BeforeAddRect(ctx->tile, ctx->w, ctx->h, StationRect::ADD_TEST).Succeeded()) {
		_stations_nearby_list.push_back(sid);
	}
}

/**
 * Circulate around the to-be-built station to find stations we could join.
 * Make sure that only stations are returned where joining wouldn't exceed
 * station spread and are our own station.
 * @param ta Base tile area of the to-be-built station
 * @param distant_join Search for adjacent stations (false) or stations fully
 *                     within station spread
 * @tparam T the station filter type, for stations to look for
 */
template <class T>
static void FindStationsNearby(TileArea ta, bool distant_join, int16_t level, TileIndex bridge_ramp, std::span<const RailPlatformPosition> pieces = {})
{
	TileArea ctx = ta;

	_stations_nearby_list.clear();
	_stations_nearby_list.push_back(NEW_STATION);
	_deleted_stations_nearby.clear();

	if (bridge_ramp != INVALID_TILE) {
		for (auto *wp : Waypoint::Iterate()) {
			if (wp->bridge_ramp != bridge_ramp || wp->owner != _local_company) continue;
			if (DistanceMax(ta.tile, wp->xy) >= _settings_game.station.station_spread) continue;
			if (wp->rect.BeforeAddRect(ta.tile, ta.w, ta.h, StationRect::ADD_TEST).Succeeded()) _stations_nearby_list.push_back(wp->index);
		}
		return;
	}

	if (level != INT16_MIN) {
		if (!distant_join) {
			for (const auto id : GetAdjacentBuriedFacilities(ta, level, _local_company, T::IsWaypoint(), pieces)) {
				auto *st = BaseStation::Get(id);
				if (T::IsValidBaseStation(st) && st->rect.BeforeAddRect(ta.tile, ta.w, ta.h, StationRect::ADD_TEST).Succeeded()) _stations_nearby_list.push_back(id);
			}
			return;
		}
		for (auto *st : BaseStation::Iterate()) {
			if (!T::IsValidBaseStation(st)) continue;
			if (Waypoint::IsExpected(st) && Waypoint::From(st)->bridge_ramp != INVALID_TILE) continue;
			if (st->owner != _local_company || !st->IsInUse()) continue;
			if (st->rect.BeforeAddRect(ta.tile, ta.w, ta.h, StationRect::ADD_TEST).Succeeded()) _stations_nearby_list.push_back(st->index);
		}
		return;
	}

	/* Look for deleted stations */
	for (const BaseStation *st : BaseStation::Iterate()) {
		if (T::IsValidBaseStation(st) && !st->IsInUse() && st->owner == _local_company) {
			if (Waypoint::IsExpected(st) && Waypoint::From(st)->bridge_ramp != INVALID_TILE) continue;
			/* Include only within station spread (yes, it is strictly less than) */
			if (std::max(DistanceMax(ta.tile, st->xy), DistanceMax(TileAddXY(ta.tile, ta.w - 1, ta.h - 1), st->xy)) < _settings_game.station.station_spread) {
				_deleted_stations_nearby.emplace_back(st->xy, st->index);

				/* Add the station when it's within where we're going to build */
				if (IsInsideBS(TileX(st->xy), TileX(ctx.tile), ctx.w) &&
						IsInsideBS(TileY(st->xy), TileY(ctx.tile), ctx.h)) {
					AddNearbyStation<T>(st->xy, &ctx);
				}
			}
		}
	}

	/* Add stations that are within station tile area. Stations do not have to occupy all tiles */
	for (auto t : ta) {
		AddNearbyStation<T>(t, &ctx);
	}

	/* Only search tiles where we have a chance to stay within the station spread.
	 * The complete check needs to be done in the callback as we don't know the
	 * extent of the found station, yet. */
	if (distant_join && std::min(ta.w, ta.h) >= _settings_game.station.station_spread) return;
	uint max_dist = distant_join ? _settings_game.station.station_spread - std::min(ta.w, ta.h) : 1;

	for (auto tile : SpiralTileSequence(TileAddByDir(ctx.tile, Direction::N), max_dist, ta.w, ta.h)) {
		AddNearbyStation<T>(tile, &ctx);
	}
}

static constexpr std::initializer_list<NWidgetPart> _nested_select_station_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::DarkGreen),
		NWidget(WWT_CAPTION, Colours::DarkGreen, WID_JS_CAPTION), SetStringTip(STR_JOIN_STATION_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
		NWidget(WWT_DEFSIZEBOX, Colours::DarkGreen),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::DarkGreen, WID_JS_PANEL), SetResize(1, 0), SetScrollbar(WID_JS_SCROLLBAR), EndContainer(),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_VSCROLLBAR, Colours::DarkGreen, WID_JS_SCROLLBAR),
			NWidget(WWT_RESIZEBOX, Colours::DarkGreen),
		EndContainer(),
	EndContainer(),
};

/**
 * Window for selecting stations/waypoints to (distant) join to.
 * @tparam T The type of station to join with
 */
template <class T>
struct SelectStationWindow : Window {
	int16_t level;
	TileIndex bridge_ramp;
	StationPickerCmdProc select_station_proc{};
	TileArea area{}; ///< Location of new station
	std::vector<RailPlatformPosition> pieces; ///< Actual footprint of a buried diagonal drag.
	Scrollbar *vscroll = nullptr;

	SelectStationWindow(WindowDesc &desc, TileArea ta, StationPickerCmdProc&& proc, int16_t level, TileIndex bridge_ramp, std::span<const RailPlatformPosition> pieces) :
		Window(desc), level(level), bridge_ramp(bridge_ramp),
		select_station_proc(std::move(proc)),
		area(ta), pieces(pieces.begin(), pieces.end())
	{
		this->invalidation_policy = WindowInvalidationPolicy::QueueSingle;
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_JS_SCROLLBAR);
		this->GetWidget<NWidgetCore>(WID_JS_CAPTION)->SetString(T::IsWaypoint() ? STR_JOIN_WAYPOINT_CAPTION : STR_JOIN_STATION_CAPTION);
		this->FinishInitNested(0);
		this->OnInvalidateData(0);

		_thd.freeze = true;
	}

	void Close([[maybe_unused]] int data = 0) override
	{
		SetViewportCatchmentSpecializedStation<typename T::StationType>(nullptr, true);

		_thd.freeze = false;
		this->Window::Close();
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		if (widget != WID_JS_PANEL) return;

		/* Determine the widest string */
		Dimension d = GetStringBoundingBox(T::IsWaypoint() ? STR_JOIN_WAYPOINT_CREATE_SPLIT_WAYPOINT : STR_JOIN_STATION_CREATE_SPLIT_STATION);
		for (const auto &station : _stations_nearby_list) {
			if (station == NEW_STATION) continue;
			const BaseStation *st = BaseStation::Get(station);
			d = maxdim(d, GetStringBoundingBox(T::IsWaypoint()
				? GetString(STR_STATION_LIST_WAYPOINT, st->index)
				: GetString(STR_STATION_LIST_STATION, st->index, st->facilities)));
		}

		fill.height = resize.height = d.height;
		d.height *= 5;
		d.width += padding.width;
		d.height += padding.height;
		size = d;
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget != WID_JS_PANEL) return;

		Rect tr = r.Shrink(WidgetDimensions::scaled.framerect);
		auto [first, last] = this->vscroll->GetVisibleRangeIterators(_stations_nearby_list);
		for (auto it = first; it != last; ++it, tr.top += this->resize.step_height) {
			if (*it == NEW_STATION) {
				DrawString(tr, T::IsWaypoint() ? STR_JOIN_WAYPOINT_CREATE_SPLIT_WAYPOINT : STR_JOIN_STATION_CREATE_SPLIT_STATION);
			} else {
				const BaseStation *st = BaseStation::Get(*it);
				DrawString(tr, T::IsWaypoint()
					? GetString(STR_STATION_LIST_WAYPOINT, st->index)
					: GetString(STR_STATION_LIST_STATION, st->index, st->facilities));
			}
		}

	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		if (widget != WID_JS_PANEL) return;

		auto it = this->vscroll->GetScrolledItemFromWidget(_stations_nearby_list, pt.y, this, WID_JS_PANEL, WidgetDimensions::scaled.framerect.top);
		if (it == _stations_nearby_list.end()) return;

		/* Execute stored Command */
		this->select_station_proc(false, *it);

		/* Close Window; this might cause double frees! */
		CloseWindowById(WindowClass::JoinStation, 0);
	}

	void OnRealtimeTick([[maybe_unused]] uint delta_ms) override
	{
		if (_thd.dirty & 2) {
			_thd.dirty &= ~2;
			this->SetDirty();
		}
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_JS_PANEL, WidgetDimensions::scaled.framerect.Vertical());
	}

	/**
	 * Some data on this window has become invalid.
	 * @param data Information about the changed data.
	 * @param gui_scope Whether the call is done from GUI scope. You may not do everything when not in GUI scope. See #InvalidateWindowData() for details.
	 */
	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!gui_scope) return;
		const bool distant = this->level == INT16_MIN || _settings_game.station.distant_join_stations;
		FindStationsNearby<T>(this->area, distant, this->level, this->bridge_ramp, this->pieces);
		this->vscroll->SetCount(_stations_nearby_list.size());
		this->SetDirty();
	}

	void OnMouseOver([[maybe_unused]] Point pt, WidgetID widget) override
	{
		if (widget != WID_JS_PANEL) {
			SetViewportCatchmentSpecializedStation<typename T::StationType>(nullptr, true);
			return;
		}

		/* Show coverage area of station under cursor */
		auto it = this->vscroll->GetScrolledItemFromWidget(_stations_nearby_list, pt.y, this, WID_JS_PANEL, WidgetDimensions::scaled.framerect.top);
		const typename T::StationType *st = it == _stations_nearby_list.end() || *it == NEW_STATION ? nullptr : T::StationType::Get(*it);
		SetViewportCatchmentSpecializedStation<typename T::StationType>(st, true);
	}
};

static WindowDesc _select_station_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "build_station_join", 200, 180,
	WindowClass::JoinStation, WindowClass::None,
	WindowDefaultFlag::Construction,
	_nested_select_station_widgets
);


/**
 * Check whether we need to show the station selection window.
 * @param proc Callback to check whether we can build.
 * @return whether we need to show the station selection window.
 */
static bool StationJoinerNeeded(const StationPickerCmdProc &proc, bool buried)
{
	/* On a cut plane, a picker may still select a touching facility. */
	if (!buried && !_settings_game.station.distant_join_stations) return false;

	/* If a window is already opened and we didn't ctrl-click,
	 * return true (i.e. just flash the old window) */
	Window *selection_window = FindWindowById(WindowClass::JoinStation, 0);
	if (selection_window != nullptr) {
		/* Abort current distant-join and start new one */
		selection_window->Close();
		UpdateTileSelection();
	}

	/* only show the popup, if we press ctrl */
	if (!_ctrl_pressed) return false;

	/* Now check if we could build there */
	return proc(true, StationID::Invalid());
}

/**
 * Show the station selection window when needed. If not, build the station.
 * @param ta Area to build the station in
 * @param proc Callback to check whether we can build.
 * @tparam T the class to find stations for
 */
template <class T>
void ShowSelectBaseStationIfNeeded(TileArea ta, StationPickerCmdProc&& proc, int16_t level = INT16_MIN, TileIndex bridge_ramp = INVALID_TILE, std::span<const RailPlatformPosition> pieces = {})
{
	const bool buried = level != INT16_MIN;
	if (StationJoinerNeeded(proc, buried)) {
		FindStationsNearby<T>(ta, false, level, bridge_ramp, pieces);
		if (!buried || _settings_game.station.distant_join_stations || _stations_nearby_list.size() > 1) {
			if (!_settings_client.gui.persistent_buildingtools) ResetObjectToPlace();
			new SelectStationWindow<T>(_select_station_desc, ta, std::move(proc), level, bridge_ramp, pieces);
			return;
		}
	}
	proc(false, StationID::Invalid());
}

/**
 * Show the station selection window when needed. If not, build the station.
 * @param ta Area to build the station in
 * @param proc Function called to execute the build command.
 */
void ShowSelectStationIfNeeded(TileArea ta, StationPickerCmdProc proc, int16_t level, std::span<const RailPlatformPosition> pieces)
{
	ShowSelectBaseStationIfNeeded<StationTypeFilter>(ta, std::move(proc), level, INVALID_TILE, pieces);
}

/**
 * Show the rail waypoint selection window when needed. If not, build the waypoint.
 * @param ta Area to build the waypoint in
 * @param proc Function called to execute the build command.
 */
void ShowSelectRailWaypointIfNeeded(TileArea ta, StationPickerCmdProc proc, int16_t level, TileIndex bridge_ramp)
{
	ShowSelectBaseStationIfNeeded<RailWaypointTypeFilter>(ta, std::move(proc), level, bridge_ramp);
}

/**
 * Show the road waypoint selection window when needed. If not, build the waypoint.
 * @param ta Area to build the waypoint in
 * @param proc Function called to execute the build command.
 */
void ShowSelectRoadWaypointIfNeeded(TileArea ta, StationPickerCmdProc proc)
{
	ShowSelectBaseStationIfNeeded<RoadWaypointTypeFilter>(ta, std::move(proc));
}

static constexpr NWidgetPart _nested_station_rating_tooltip_widgets[] = {
	NWidget(WWT_PANEL, Colours::Grey, WID_TT_BACKGROUND), SetMinimalSize(64, 32), EndContainer(),
};

static WindowDesc _station_rating_tooltip_desc(__FILE__, __LINE__,
	WindowPosition::Manual, nullptr, 0, 0,
	WindowClass::StationRatingTooltip, WindowClass::None,
	{},
	_nested_station_rating_tooltip_widgets
	);

bool GetNewGrfRating(const Station *st, const CargoSpec *cs, const GoodsEntry *ge, int *new_grf_rating);
int GetSpeedRating(const GoodsEntry *ge);
int GetWaitTimeRating(const CargoSpec *cs, const GoodsEntry *ge);
int GetWaitingCargoRating(const Station *st, const GoodsEntry *ge);
int GetStatueRating(const Station *st);
int GetVehicleAgeRating(const GoodsEntry *ge);

static const TextColour _rate_colours[] = { TextColour::Orange, TextColour::Gold, TextColour::Yellow, TextColour::Green };

struct StationRatingTooltipWindow : public Window
{
private:
	const Station *st;
	const CargoSpec *cs;
	bool newgrf_rating_used = false;

	static const uint RATING_TOOLTIP_MAX_LINES = 9;
	static const uint RATING_TOOLTIP_NEWGRF_INDENT = 20;

public:
	std::string data[RATING_TOOLTIP_MAX_LINES + 1]{};

	StationRatingTooltipWindow(Window *parent, const Station *st, const CargoSpec *cs) : Window(_station_rating_tooltip_desc), st(st), cs(cs)
	{
		this->parent = parent;
		this->InitNested();
		this->flags.Reset(WindowFlag::WhiteBorder);
	}

	Point OnInitialPosition(int16_t sm_width, int16_t sm_height, int window_number) override
	{
		const int scr_top = GetMainViewTop() + 2;
		const int scr_bot = GetMainViewBottom() - 2;

		Point pt {};
		pt.y = Clamp(_cursor.pos.y + _cursor.total_size.y + _cursor.total_offs.y + 5, scr_top, scr_bot);
		if (pt.y + sm_height > scr_bot) pt.y = std::min(_cursor.pos.y + _cursor.total_offs.y - 5, scr_bot) - sm_height;
		pt.x = sm_width >= _screen.width ? 0 : Clamp(_cursor.pos.x - (sm_width >> 1), 0, _screen.width - sm_width);

		return pt;
	}

	static int RoundRating(const int rating) {
		return RoundDivSU(rating * 101, 256);
	}

	void OnInit() override
	{
		const GoodsEntry *ge = &this->st->goods[this->cs->Index()];

		this->data[0] = GetString(STR_STATION_RATING_TOOLTIP_RATING_DETAILS, this->cs->name);

		if (!ge->HasRating()) {
			this->data[1] = {};
			return;
		}

		uint line_nr = 1;

		/* Calculate target rating. */
		bool skip = false;
		int total_rating = 0;

		const bool detailed = _settings_client.gui.station_rating_tooltip_mode == SRTM_DETAILED;

		auto to_display_speed = [&](uint speed) -> uint {
			switch (ge->last_vehicle_type) {
				case VehicleType::Ship:
					return speed / 2;

				case VehicleType::Aircraft:
					/* Undo conversion in GetSpeedOldUnits */
					return (speed * 128) / 10;

				default:
					return speed;
			}
		};

		auto get_vtype_rating_str = [](VehicleType vt) -> StringID {
			switch (vt) {
				case VehicleType::Train:
					return STR_STATION_RATING_TOOLTIP_TRAIN;
				case VehicleType::Road:
					return STR_STATION_RATING_TOOLTIP_ROAD_VEHICLE;
				case VehicleType::Ship:
					return STR_STATION_RATING_TOOLTIP_SHIP;
				case VehicleType::Aircraft:
					return STR_STATION_RATING_TOOLTIP_AIRCRAFT;
				default:
					return STR_STATION_RATING_TOOLTIP_INVALID;
			}
		};

		if (_cheats.station_rating.value) {
			total_rating = 255;
			skip = true;
			this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_USING_CHEAT);
			line_nr++;
		} else if (cs->callback_mask.Test(CargoCallbackMask::StationRatingCalc)) {
			int new_grf_rating;
			this->newgrf_rating_used = GetNewGrfRating(st, cs, ge, &new_grf_rating);

			if (this->newgrf_rating_used) {
				skip = true;
				total_rating += new_grf_rating;
				new_grf_rating = RoundRating(new_grf_rating);

				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_NEWGRF_RATING, STR_STATION_RATING_TOOLTIP_NEWGRF_RATING_0 + (new_grf_rating <= 0 ? 0 : 1), new_grf_rating);
				line_nr++;

				const uint last_speed = ge->HasVehicleEverTriedLoading() && ge->IsSupplyAllowed() ? ge->last_speed : 0xFF;
				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_NEWGRF_SPEED, last_speed == 0xFF ? STR_STATION_RATING_TOOLTIP_AT_LEAST_VELOCITY : STR_JUST_VELOCITY, to_display_speed(last_speed), get_vtype_rating_str(ge->last_vehicle_type));
				line_nr++;

				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_NEWGRF_WAITUNITS, std::min(ge->max_waiting_cargo, 0xFFFFu));
				line_nr++;

				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_NEWGRF_WAITTIME, (ge->time_since_pickup * STATION_RATING_TICKS) / DAY_TICKS);
				line_nr++;
			}
		}

		if (!skip) {
			/* Speed */
			{
				const auto speed_rating = GetSpeedRating(ge);
				const auto rounded_speed_rating = RoundRating(speed_rating);

				TextColour colour;
				if (ge->last_speed == 255) {
					colour = TextColour::Green;
				} else if (rounded_speed_rating == 0) {
					colour = TextColour::Red;
				} else {
					colour = _rate_colours[std::min(3, speed_rating / 42)];
				}
				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_SPEED,
						detailed ? STR_STATION_RATING_MAX_PERCENTAGE : STR_EMPTY,
						17,
						colour,
						ge->last_speed == 0xFF ? STR_STATION_RATING_TOOLTIP_AT_LEAST_VELOCITY : STR_JUST_VELOCITY,
						to_display_speed(ge->last_speed),
						detailed ? STR_STATION_RATING_PERCENTAGE_COMMA : STR_EMPTY,
						rounded_speed_rating,
						get_vtype_rating_str(ge->last_vehicle_type));
				line_nr++;

				total_rating += speed_rating;
			}

			/* Wait time */
			{
				const auto wait_time_rating = GetWaitTimeRating(cs, ge);

				TextColour wait_time_stage = TextColour::Red;

				if (wait_time_rating >= 130) {
					wait_time_stage = TextColour::Green;
				} else if (wait_time_rating >= 95) {
					wait_time_stage = TextColour::Yellow;
				} else if (wait_time_rating >= 50) {
					wait_time_stage = TextColour::Gold;
				} else if (wait_time_rating >= 25) {
					wait_time_stage = TextColour::Orange;
				}

				this->data[line_nr] = GetString((ge->last_vehicle_type == VehicleType::Ship) ? STR_STATION_RATING_TOOLTIP_WAITTIME_SHIP : STR_STATION_RATING_TOOLTIP_WAITTIME,
						detailed ? STR_STATION_RATING_MAX_PERCENTAGE : STR_EMPTY,
						51,
						STR_STATION_RATING_TOOLTIP_WAITTIME_VALUE,
						wait_time_stage,
						(ge->time_since_pickup * STATION_RATING_TICKS) / DAY_TICKS,
						detailed ? STR_STATION_RATING_PERCENTAGE_COMMA : STR_EMPTY,
						RoundRating(wait_time_rating));
				line_nr++;

				total_rating += wait_time_rating;
			}

			/* Waiting cargo */
			{
				const auto cargo_rating = GetWaitingCargoRating(st, ge);

				TextColour wait_units_stage = TextColour::Red;

				if (cargo_rating >= 40) {
					wait_units_stage = TextColour::Green;
				} else if (cargo_rating >= 30) {
					wait_units_stage = TextColour::Yellow;
				} else if (cargo_rating >= 0) {
					wait_units_stage = TextColour::Gold;
				} else if (cargo_rating >= -35) {
					wait_units_stage = TextColour::Orange;
				}

				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_WAITUNITS,
						detailed ? STR_STATION_RATING_MAX_PERCENTAGE_COMMA : STR_EMPTY,
						16,
						wait_units_stage,
						ge->max_waiting_cargo,
						detailed ? STR_STATION_RATING_PERCENTAGE_COMMA : STR_EMPTY,
						RoundRating(cargo_rating));
				line_nr++;

				total_rating += cargo_rating;
			}
		}

		if (!_cheats.station_rating.value) {
			/* Statue */
			const auto statue_rating = GetStatueRating(st);
			if (statue_rating > 0 || detailed) {
				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_STATUE,
						detailed ? STR_STATION_RATING_MAX_PERCENTAGE : STR_EMPTY,
						10,
						(statue_rating > 0) ? STR_STATION_RATING_TOOLTIP_STATUE_YES : STR_STATION_RATING_TOOLTIP_STATUE_NO,
						detailed ? STR_STATION_RATING_PERCENTAGE_COMMA : STR_EMPTY,
						(statue_rating > 0) ? 10 : 0);
				line_nr++;

				total_rating += statue_rating;
			}

			/* Vehicle age */
			{
				const auto age_rating = GetVehicleAgeRating(ge);

				TextColour age_stage = TextColour::Orange;

				if (age_rating >= 33) {
					age_stage = TextColour::Green;
				} else if (age_rating >= 20) {
					age_stage = TextColour::Yellow;
				} else if (age_rating >= 10) {
					age_stage = TextColour::Gold;
				}

				this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_AGE,
						detailed ? STR_STATION_RATING_MAX_PERCENTAGE : STR_EMPTY,
						13,
						age_stage,
						ge->last_age,
						detailed ? STR_STATION_RATING_PERCENTAGE_COMMA : STR_EMPTY,
						RoundRating(age_rating));
				line_nr++;

				total_rating += age_rating;
			}
		}

		total_rating = Clamp(total_rating, 0, 255);

		if (detailed) {
			this->data[line_nr] = GetString(STR_STATION_RATING_TOOLTIP_TOTAL_RATING, ToPercent8(total_rating));
			line_nr++;
		}

		this->data[line_nr] = {};
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &padding, Dimension &fill, Dimension &resize) override
	{
		if (widget != 0) return;

		size.height = WidgetDimensions::scaled.framerect.Vertical() + 2;

		for (uint i = 0; i <= RATING_TOOLTIP_MAX_LINES; i++) {
			if (this->data[i].empty()) break;

			uint width = GetStringBoundingBox(this->data[i]).width + WidgetDimensions::scaled.framerect.Horizontal() + 2;
			if (this->newgrf_rating_used && i >= 2 && i <= 4) {
				width += RATING_TOOLTIP_NEWGRF_INDENT;
			}
			size.width = std::max(size.width, width);
			size.height += GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.vsep_normal;
		}

		size.height -= WidgetDimensions::scaled.vsep_normal;
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		/* draw widget outlines */
		GfxFillRect(r.left, r.top, r.right, r.top + WidgetDimensions::scaled.bevel.top - 1, PC_BLACK);
		GfxFillRect(r.left, r.bottom - WidgetDimensions::scaled.bevel.bottom + 1, r.right, r.bottom, PC_BLACK);
		GfxFillRect(r.left, r.top, r.left + WidgetDimensions::scaled.bevel.left - 1,  r.bottom, PC_BLACK);
		GfxFillRect(r.right - WidgetDimensions::scaled.bevel.right + 1, r.top, r.right, r.bottom, PC_BLACK);

		int y = r.top + WidgetDimensions::scaled.framerect.top + 1;
		const int left0 = r.left + WidgetDimensions::scaled.framerect.left + 1;
		const int right0 = r.right - WidgetDimensions::scaled.framerect.right - 1;

		DrawString(left0, right0, y, this->data[0], TextColour::LightBlue, {AlignmentH::Centre, AlignmentV::Middle});

		y += GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.vsep_normal;

		for (uint i = 1; i <= RATING_TOOLTIP_MAX_LINES; i++) {
			if (this->data[i].empty()) break;

			int left = left0, right = right0;

			if (this->newgrf_rating_used && i >= 2 && i <= 4) {
				if (_current_text_dir == TD_RTL) {
					right -= RATING_TOOLTIP_NEWGRF_INDENT;
				} else {
					left += RATING_TOOLTIP_NEWGRF_INDENT;
				}
			}

			DrawString(left, right, y, this->data[i], TextColour::Black);

			y += GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.vsep_normal;
		}
	}

	void OnMouseLoop() override
	{
		if (!_cursor.in_window || !(_settings_client.gui.hover_delay_ms == 0 ? _right_button_down : _mouse_hovering)) {
			this->Close();
		}
	}
};

void GuiShowStationRatingTooltip(Window *parent, const Station *st, const CargoSpec *cs) {
	CloseWindowById(WindowClass::StationRatingTooltip, 0);
	new StationRatingTooltipWindow(parent, st, cs);
}

bool ShouldShowBaseStationViewportLabel(const BaseStation *bst)
{
	if (!_display_opt.Test(Station::IsExpected(bst) ? DisplayOption::ShowStationNames : DisplayOption::ShowWaypointNames)) return false;
	if (_display_opt.Test(DisplayOption::ShowCompetitorSigns) && (_local_company != bst->owner && bst->owner != OWNER_NONE)) return false;
	if (Waypoint::IsExpected(bst) && HasBit(Waypoint::From(bst)->waypoint_flags, WPF_HIDE_LABEL) && _settings_client.gui.allow_hiding_waypoint_labels &&
			!HasBit(_extra_display_opt, XDO_SHOW_HIDDEN_SIGNS)) return false;
	return true;
}

/** Passenger departures are quoted on demand. Painting or browsing a result never runs a sale. */
namespace {
enum TicketQueryWidget : WidgetID {
	TQ_FROM, TQ_FROM_MAP, TQ_SWAP, TQ_TO, TQ_TO_MAP, TQ_TIME, TQ_FILTER, TQ_AVAILABLE, TQ_SEARCH, TQ_STAMP, TQ_LIST, TQ_SCROLL, TQ_DIRECT, TQ_CHANGE, TQ_EARLIEST, TQ_PREV, TQ_NEXT,
};
static constexpr NWidgetPart ticket_query_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey), SetStringTip(STR_TQ_TITLE),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_DROPDOWN, Colours::Grey, TQ_FROM), SetStringTip(STR_EMPTY), SetMinimalSize(156, 14), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, TQ_FROM_MAP), SetStringTip(STR_TQ_PICK),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, TQ_SWAP), SetStringTip(STR_TQ_SWAP),
		NWidget(WWT_DROPDOWN, Colours::Grey, TQ_TO), SetStringTip(STR_EMPTY), SetMinimalSize(156, 14), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, TQ_TO_MAP), SetStringTip(STR_TQ_PICK),
		NWidget(WWT_PUSHTXTBTN, Colours::LightBlue, TQ_SEARCH), SetStringTip(STR_TQ_RUN), SetMinimalSize(52, 16),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, TQ_PREV), SetStringTip(STR_TQ_PREV), SetMinimalSize(90, 16), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_DROPDOWN, Colours::Grey, TQ_TIME), SetStringTip(STR_EMPTY), SetMinimalSize(180, 16), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, TQ_NEXT), SetStringTip(STR_TQ_NEXT), SetMinimalSize(90, 16), SetFill(1, 0), SetResize(1, 0),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::LightBlue, TQ_FILTER), SetStringTip(STR_TQ_ALL), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_TEXTBTN, Colours::LightBlue, TQ_DIRECT), SetStringTip(STR_TQ_DIRECT), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_TEXTBTN, Colours::LightBlue, TQ_CHANGE), SetStringTip(STR_TQ_CHANGE), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_TEXTBTN, Colours::LightBlue, TQ_EARLIEST), SetStringTip(STR_TQ_FAST), SetFill(1, 0), SetResize(1, 0),
		NWidget(WWT_TEXTBTN, Colours::Grey, TQ_AVAILABLE), SetStringTip(STR_TQ_SEATS, STR_TQ_STOCK_HELP), SetFill(1, 0), SetResize(1, 0),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey), NWidget(WWT_TEXT, Colours::Grey, TQ_STAMP), SetStringTip(STR_EMPTY), SetFill(1, 0), SetResize(1, 0), EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, TQ_LIST), SetMinimalSize(500, 130), SetResize(1, 1), SetScrollbar(TQ_SCROLL), EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Grey, TQ_SCROLL),
	EndContainer(),
	NWidget(NWID_HORIZONTAL), NWidget(WWT_PANEL, Colours::Grey), SetFill(1, 0), SetResize(1, 0), EndContainer(), NWidget(WWT_RESIZEBOX, Colours::Grey), EndContainer(),
};
static WindowDesc ticket_query_desc(__FILE__, __LINE__, WindowPosition::Automatic, "ticket_query", 660, 300,
		WindowClass::PassengerTicketQuery, WindowClass::None, {}, ticket_query_widgets);

struct TicketQueryWindow : Window {
	enum class Section { Current, Later, Untimed };
	/* Nonnegative choices are relative timetable days. Negative choices are
	 * rolling windows (hours), or the original delayed starts (minutes). */
	static constexpr int MAX_DAY = 14; ///< Today is day one of the fifteen-day booking window.
	int period = -24;
	bool later_open = false, untimed_open = false;
	static constexpr size_t SECTION_HEADER = SIZE_MAX;

	static std::string PeriodName(int value)
	{
		switch (value) {
			case 0: return GetString(STR_TQ_TODAY);
			case 1: return GetString(STR_TQ_TOMORROW);
			case 2: return GetString(STR_TQ_NEXTDAY);
			case -30: case -60: case -120: return GetString(STR_TQ_LATER, -value);
			default: return value < 0 ? GetString(STR_TQ_ROLL, -value) : GetString(STR_TQ_DAY, value);
		}
	}

	int64_t DepartureHorizon(StateTicks clock, int64_t ticks_per_minute) const
	{
		const auto midnight = _settings_time.ToTickMinutes(clock).ToSameDayClockTime(0, 0);
		return _settings_time.FromTickMinutes(midnight).base() - clock.base() + (MAX_DAY + 1) * 1440 * ticks_per_minute;
	}

	std::pair<int64_t, int64_t> DepartureRange(StateTicks clock, int64_t ticks_per_minute) const
	{
		const int64_t day = 1440 * ticks_per_minute;
		if (period < 0) {
			if (period == -24 || period == -72 || period == -168) return {0, -period * 60 * ticks_per_minute};
			const int64_t start = -period * ticks_per_minute;
			return {start, start + day};
		}
		const auto midnight = _settings_time.ToTickMinutes(clock).ToSameDayClockTime(0, 0);
		const int64_t start = _settings_time.FromTickMinutes(midnight).base() - clock.base() + period * day;
		return {std::max<int64_t>(0, start), start + day};
	}

	/* Keep header hit testing and drawing on the same percentage boundaries. */
	static constexpr int bounds[] = {0, 23, 42, 57, 71, 84, 100};
	enum class Sort : uint8_t { Departure = 2, Duration, Seats, Fare };
	Sort sort_by = Sort::Departure;
	bool descending = false;

	struct Offer {
		size_t legs;
		int64_t elapsed = -1, seats = -1, fare = -1;
		int64_t SortValue(Sort column) const
		{
			switch (column) {
				case Sort::Departure: return this->departure_offset;
				case Sort::Duration: return this->elapsed;
				case Sort::Seats: return this->seats;
				case Sort::Fare: return this->fare;
				default: NOT_REACHED();
			}
		}
		int64_t arrival;
		int64_t departure_offset = -1;
		Section section = Section::Current;
		bool available, open = false;
		std::string summary, kind, departure, arrival_time, duration, availability, price;
		/* vehicle: the ride's carrier, drawing its type icon; invalid hides it. */
		struct Detail { std::string title, journey; VehicleID vehicle = VehicleID::Invalid(); bool available = false; };
		std::vector<Detail> detail;
		std::vector<StationID> stations; ///< Stations in travel order, drawn on the map while expanded.
		std::vector<ViewportRouteLabel> labels; ///< Vehicle numbers at boarding and transfer stations.
		Colours route_colour = Colours::White;
	};
	struct Line { size_t offer; size_t detail; Section section = Section::Current; };
	std::vector<Offer> offers;
	std::vector<Line> lines;
	StationID from, to = StationID::Invalid();
	int filter = 0;
	bool only_available = false, searched = false;
	bool query_pending = false, query_limited = false, query_failed = false, query_topology_only = false;
	std::shared_ptr<PassengerQueryJob> query;
	WidgetID picking = TQ_FROM_MAP;
	std::string stamp, origin_name, destination_name;
	size_t visible_offers = 0;
	Scrollbar *scroll;
	std::vector<NWidgetBase *> company_widgets; ///< Widgets following the local company's colour.
	static constexpr WidgetID filter_buttons[] = {TQ_FILTER, TQ_DIRECT, TQ_CHANGE, TQ_EARLIEST};

	TicketQueryWindow(StationID origin) : Window(ticket_query_desc), from(origin)
	{
		this->CreateNestedTree();
		this->scroll = this->GetScrollbar(TQ_SCROLL);
		this->FinishInitNested(0);
		this->UseCompanyColour();
		this->ResetResults();
	}
	/** The caption is filled with the owning company's colour, so the window belongs to the local company. */
	void SetWindowOwner() { this->owner = _local_company; }
	~TicketQueryWindow() override
	{
		CancelPassengerQuery(query);
		RemoveViewportClientRoute();
	}

	/* The window follows the local company's colour scheme, though the query lists every company's services. */
	static Colours CompanyColour() { return _company_colours[_local_company]; }
	static PixelColour Shade(Shade shade) { return GetColourGradient(CompanyColour(), shade); }
	/** The action buttons take the company colour. The title bar widgets stay grey, as in the vehicle
	 *  lists: DrawCaption() frames them in grey and fills them with the owner's colour. */
	void UseCompanyColour()
	{
		if (company_widgets.empty()) {
			for (const auto &[index, widget] : this->widget_lookup) {
				const auto *core = dynamic_cast<const NWidgetCore *>(widget);
				if (core == nullptr) continue;
				if (core->colour != Colours::Grey) company_widgets.push_back(widget);
			}
		}
		for (NWidgetBase *widget : company_widgets) static_cast<NWidgetCore *>(widget)->colour = CompanyColour();
		this->SetWindowOwner();
	}
	void OnPaint() override
	{
		/* A colour scheme change repaints the screen, but the widget colours are set once. */
		if (this->owner != _local_company) this->SetWindowOwner();
		if (std::any_of(company_widgets.begin(), company_widgets.end(), [](const NWidgetBase *widget) { return static_cast<const NWidgetCore *>(widget)->colour != CompanyColour(); })) {
			this->UseCompanyColour();
		}
		this->Window::OnPaint();
	}
	/** The black and white vehicle type icon the station view shows, as its string draws it. */
	static StringID VehicleTypeIcon(VehicleID vehicle)
	{
		switch (Vehicle::Get(vehicle)->type) {
			case VehicleType::Train: return STR_TRAIN;
			case VehicleType::Road: return STR_LORRY;
			case VehicleType::Ship: return STR_SHIP;
			default: return STR_PLANE;
		}
	}
	/** Draws the icon before a text line; returns its width. */
	static int DrawVehicleTypeIcon(VehicleID vehicle, int left, int right, int baseline_y)
	{
		return DrawString(left, right, baseline_y, GetString(VehicleTypeIcon(vehicle)));
	}

	StringID QueryStatus() const
	{
		if (query_pending || query != nullptr) return STR_TQ_LOADING;
		if (query_failed) return STR_TQ_FAILED;
		if (query_topology_only) return STR_TQ_TOPOLOGY_ONLY;
		return query_limited ? STR_TQ_LIMITED : STR_TQ_EMPTY;
	}

	static std::string StationName(StationID id)
	{
		return Station::IsValidID(id) ? GetString(STR_STATION_NAME, id) : GetString(STR_TQ_CHOOSE);
	}
	std::string GetWidgetString(WidgetID w, StringID str) const override
	{
		switch (w) {
			case TQ_FROM: return GetString(STR_TQ_FROM, StationName(from));
			case TQ_TO: return GetString(STR_TQ_TO, StationName(to));
			case TQ_TIME: return PeriodName(period);
			case TQ_STAMP:
				if (!searched) return GetString(from == to && Station::IsValidID(from) ? STR_TQ_SAME : STR_TQ_START);
				return fmt::format("{} · {}", GetString(STR_TQ_RESULTS, visible_offers, stamp), GetString(QueryStatus()));
			default: return Window::GetWidgetString(w, str);
		}
	}
	void UpdateLines()
	{
		lines.clear();
		visible_offers = 0;
		for (size_t i = 0; i < std::size(filter_buttons); ++i) SetWidgetLoweredState(filter_buttons[i], i == static_cast<size_t>(filter));
		std::stable_sort(offers.begin(), offers.end(), [&](const Offer &a, const Offer &b) {
			if (a.section != b.section) return a.section < b.section;
			const auto x = filter == 3 ? a.arrival : a.SortValue(sort_by);
			const auto y = filter == 3 ? b.arrival : b.SortValue(sort_by);
			/* Unknown values follow known ones in either direction. Sold out is known zero. */
			if ((x < 0) != (y < 0)) return x >= 0;
			if (x >= 0 && x != y) return filter != 3 && descending ? x > y : x < y;
			const auto known = [](int64_t value) { return value < 0 ? INT64_MAX : value; };
			return std::tuple{known(a.departure_offset), known(a.arrival), a.legs} <
					std::tuple{known(b.departure_offset), known(b.arrival), b.legs};
		});
		SetWidgetDisabledState(TQ_PREV, period <= 0);
		SetWidgetDisabledState(TQ_NEXT, period >= MAX_DAY);
		Section section = Section::Current;
		size_t header = 0;
		for (size_t i = 0; i < offers.size(); ++i) {
			auto &o = offers[i];
			if (only_available && !o.available) continue;
			/* A graph route has no known number of rides or transfers. */
			if (o.legs != 0 && ((filter == 1 && o.legs != 1) || (filter == 2 && o.legs == 1))) continue;
			if (o.section != section) {
				section = o.section;
				header = lines.size();
				lines.push_back({SECTION_HEADER, 0, section});
			}
			if (section != Section::Current) {
				++lines[header].detail;
				if (!(section == Section::Later ? later_open : untimed_open)) continue;
			}
			++visible_offers;
			lines.push_back({i, 0});
			if (o.open) {
				for (size_t j = 0; j < o.detail.size(); ++j) {
					if (!only_available || o.detail[j].available) lines.push_back({i, j + 1});
				}
			}
		}
		scroll->SetCount(lines.size());
		UpdateRoute();
		SetDirty();
	}
	void ResetResults()
	{
		CancelPassengerQuery(query);
		query_pending = query_limited = query_failed = query_topology_only = false;
		searched = false;
		offers.clear();
		later_open = untimed_open = false;
		UpdateLines();
		SetWidgetDisabledState(TQ_SEARCH, from == to || !Station::IsValidID(from) || !Station::IsValidID(to));
	}
	void OnInvalidateData(int, bool gui_scope) override
	{
		if (gui_scope) this->ResetResults();
	}
	void Search()
	{
		ResetResults();
		if (IsWidgetDisabled(TQ_SEARCH)) return;
		query_pending = true;
		SetDirty();
	}

	void OnRealtimeTick(uint) override
	{
		if (query_pending) {
			query_pending = false;
			auto snapshot = CapturePassengerQuery(from, to, 0);
			const auto [begin, end] = DepartureRange(snapshot.clock, snapshot.ticks_per_minute);
			snapshot.earliest = begin;
			const int64_t horizon = DepartureHorizon(snapshot.clock, snapshot.ticks_per_minute);
			query = StartPassengerQuery(std::move(snapshot), end, horizon);
			return;
		}
		if (auto result = TakePassengerQueryResult(query)) {
			query.reset();
			if (!Station::IsValidID(from) || !Station::IsValidID(to)) { ResetResults(); return; }
			ShowResults(std::move(*result));
		}
	}

	void ShowResults(PassengerQueryResult &&result)
	{
		searched = true;
		query_limited = result.limited;
		query_failed = result.failed;
		query_topology_only = result.topology_only;
		const auto clock = result.clock;
		auto time = [clock](int64_t offset) {
			if (offset < 0) return GetString(STR_TQ_TIME);
			const auto when = clock + StateTicksDelta{offset};
			auto text = GetString(STR_JUST_TT_TIME_ABS, when);
			if (_settings_time.time_in_minutes) {
				const auto days = _settings_time.ToTickMinutes(when).DayNumber().base() - _settings_time.ToTickMinutes(clock).DayNumber().base();
				if (days > 0) text += fmt::format(" (+{})", GetString(STR_UNITS_DAYS, days));
			}
			return text;
		};
		stamp = time(0);
		origin_name = StationName(from);
		destination_name = StationName(to);
		const int ticks_per_minute = result.ticks_per_minute;
		const bool selling = result.selling;
		auto vehicle_name = [](VehicleID vehicle) {
			return Vehicle::IsValidID(vehicle) ? GetString(STR_VEHICLE_NAME, vehicle) : fmt::format("#{}", vehicle.base());
		};
		/* A leg is drawn in its carrier's route overlay colour, as the orders window draws the orders. */
		auto line_colour = [](VehicleID vehicle) {
			const Vehicle *v = Vehicle::IsValidID(vehicle) ? Vehicle::Get(vehicle) : nullptr;
			return v != nullptr && v->orders != nullptr ? v->orders->GetRouteOverlayColour() : Colours::White;
		};
		auto route_times = [](const PassengerQueryRoute &route, int64_t &departure, int64_t &end) {
			departure = route.legs.front().departure;
			end = route.legs.back().arrival;
		};
		auto route_available = [&](const PassengerQueryRoute &route, uint &room, bool &bus, bool &pending) {
			room = UINT_MAX;
			bus = pending = false;
			for (const auto &leg : route.legs) {
				if (!leg.bus) room = std::min(room, leg.seats);
				bus |= leg.bus;
				pending |= leg.seats == UINT_MAX;
			}
			const int64_t end = route.legs.back().arrival;
			return selling && room != 0 && !bus && !pending && (route.legs.size() == 1 || end >= 0);
		};
		/* A leg's candidate vehicles appear in the group details; mark those that a verified itinerary also uses.
		 * The stations and labels of the itinerary drawn on the map are collected alongside. */
		const PassengerQueryRoute *mapped = nullptr;
		auto push_group_details = [&](const PassengerQueryGroup &group, Offer &o) {
			std::vector<std::set<VehicleID>> confirmed(std::max(group.candidates.size(), group.stations.size() > 0 ? group.stations.size() - 1 : 0));
			for (const auto &route : group.routes) {
				uint room;
				bool bus, pending;
				const bool available = route_available(route, room, bus, pending);
				const size_t detail_start = o.detail.size();
				int64_t departure, end;
				route_times(route, departure, end);
				o.detail.push_back({GetString(STR_TQ_VERIFIED), fmt::format("{} → {}", time(departure), time(end))});
				for (size_t i = 0; i < route.legs.size(); ++i) {
					const auto &leg = route.legs[i];
					confirmed[i].insert(leg.vehicle);
					const auto name = !leg.number.empty() ? leg.number : vehicle_name(leg.vehicle);
					if (&route == mapped) {
						/* Every stop of the leg is drawn: where it is boarded, those it passes and where the passenger gets off. */
						const Colours colour = line_colour(leg.vehicle);
						const auto step = [colour](StationID stop, const std::string &number) {
							return ViewportRouteLabel{stop, {GetString(STR_TQ_MAP_STEP, number)}, colour};
						};
						if (!o.stations.empty() && o.stations.back() == leg.from) {
							/* Boarding where the previous leg alighted: one box names both rides around the wait. */
							const int64_t wait = route.legs[i - 1].arrival < 0 || leg.departure < 0 ? -1 : (leg.departure - route.legs[i - 1].arrival) / ticks_per_minute;
							o.labels.back().lines.push_back(GetString(STR_TQ_MAP_WAIT, wait < 0 ? GetString(STR_TQ_UNSURE) : GetString(STR_TQ_DURATION, wait)));
							o.labels.back().lines.push_back(GetString(STR_TQ_MAP_STEP, name));
							o.labels.back().colour = colour;
						} else {
							o.stations.push_back(leg.from);
							o.labels.push_back(step(leg.from, name));
						}
						for (StationID stop : leg.via) {
							o.stations.push_back(stop);
							o.labels.push_back(step(stop, name));
						}
						o.stations.push_back(leg.to);
						o.labels.push_back(step(leg.to, !leg.last_number.empty() ? leg.last_number : name));
					}
					if (i != 0) {
						const auto prev = route.legs[i - 1].arrival;
						o.detail.push_back({GetString(STR_TQ_MARGIN, leg.from, prev < 0 || leg.departure < 0 ? GetString(STR_TQ_UNSURE) : GetString(STR_TQ_DURATION, (leg.departure - prev) / ticks_per_minute)), {}, VehicleID::Invalid()});
					}
					const bool unknown_room = leg.seats == UINT_MAX;
					o.detail.push_back({fmt::format("{}    {}", name,
							unknown_room ? GetString(STR_TQ_UNSURE) : leg.bus ? GetString(STR_TQ_BUS) : !selling ? GetString(STR_TQ_WALKUP) :
							leg.estimated_seats ? GetString(STR_TQ_ROOM_ESTIMATE, leg.seats) : GetString(STR_TQ_ROOM, leg.seats)),
							fmt::format("{} {} → {} {}", time(leg.departure), StationName(leg.from), time(leg.arrival), StationName(leg.to))});
					o.detail.back().vehicle = leg.vehicle;
					if (!leg.last_number.empty() && leg.number != leg.last_number) o.detail.push_back({GetString(STR_TQ_RENUMBER, leg.last_number), {}, VehicleID::Invalid()});
				}
				for (size_t i = detail_start; i < o.detail.size(); ++i) o.detail[i].available = available;
			}
			const bool show_prefix = group.routes.empty() && !group.timed_prefix.empty();
			if (show_prefix) {
				o.detail.push_back({GetString(STR_TQ_UNSURE), {}, VehicleID::Invalid()});
				for (const auto &leg : group.timed_prefix) {
					const auto name = !leg.number.empty() ? leg.number : vehicle_name(leg.vehicle);
					o.detail.push_back({name, fmt::format("{} {} → {} {}", time(leg.departure), StationName(leg.from), time(leg.arrival), StationName(leg.to)), leg.vehicle});
				}
			}
			bool any_candidate = false;
			for (size_t i = 0; i < group.candidates.size(); ++i) {
				for (VehicleID vehicle : group.candidates[i]) {
					if (show_prefix && i < group.timed_prefix.size() && vehicle == group.timed_prefix[i].vehicle) continue;
					if (!any_candidate) o.detail.push_back({GetString(STR_TQ_CANDIDATES), {}, VehicleID::Invalid()});
					any_candidate = true;
					o.detail.push_back({fmt::format("{} · {}", vehicle_name(vehicle), confirmed[i].contains(vehicle) ? GetString(STR_TQ_CANDIDATE) : GetString(STR_TQ_TIME)),
							fmt::format("{} → {}", StationName(group.stations[i]), StationName(group.stations[i + 1])), vehicle});
				}
			}
		};
		if (!result.link_path.empty()) {
			Offer o{};
			o.arrival = -1;
			o.summary = fmt::format("{} → {}", origin_name, destination_name);
			o.kind = GetString(STR_TQ_LINK_GRAPH);
			o.departure = o.arrival_time = o.duration = GetString(STR_TQ_TIME);
			o.availability = GetString(STR_TQ_UNSURE);
			o.price = "—";
			for (size_t i = 1; i < result.link_path.size(); ++i) {
				o.detail.push_back({fmt::format("{} → {}", StationName(result.link_path[i - 1]), StationName(result.link_path[i])), {}, VehicleID::Invalid()});
			}
			o.stations = result.link_path;
			offers.push_back(std::move(o));
		}
		/* Only the boarding time belongs to the selected window. Never truncate
		 * an overnight journey or count an on-board renumbering as a transfer. */
		const auto [begin, end_exclusive] = DepartureRange(clock, ticks_per_minute);
		using Service = std::pair<CompanyID, std::string>;
		auto service = [&](const PassengerQueryLeg &leg) -> Service {
			const auto *v = Vehicle::GetIfValid(leg.vehicle);
			return {v == nullptr ? CompanyID::Invalid() : v->owner,
					leg.number.empty() ? fmt::format("#{}", leg.vehicle.base()) : leg.number};
		};
		std::map<Service, const PassengerQueryRoute *> nearest;
		for (const auto &group : result.groups) {
			if (group.stations.size() != 2) continue;
			for (const auto &route : group.routes) {
				const auto &leg = route.legs.front();
				if (leg.departure < begin) continue;
				auto &best = nearest[service(leg)];
				if (best == nullptr || leg.departure < best->legs.front().departure) best = &route;
			}
		}
		int64_t fastest_direct = INT64_MAX;
		for (const auto &group : result.groups) for (const auto &route : group.routes) {
			uint room;
			bool bus, pending;
			if (route.legs.size() == 1 && route.legs.front().departure >= begin && route.legs.front().departure < end_exclusive && route_available(route, room, bus, pending)) fastest_direct = std::min(fastest_direct, route.legs.front().arrival);
		}
		auto add_offer = [&](const PassengerQueryGroup &group, Section section) {
			const size_t legs = group.stations.size() - 1;
			/* Head the group with the fastest verified itinerary; prefer an available one so seats and fare match a bookable journey. */
			const PassengerQueryRoute *verified = nullptr;
			for (const auto &route : group.routes) {
				if (verified == nullptr || route.legs.back().arrival < verified->legs.back().arrival) verified = &route;
			}
			const PassengerQueryRoute *shown = nullptr;
			for (const auto &route : group.routes) {
				uint room; bool bus, pending;
				if (route_available(route, room, bus, pending) && (shown == nullptr || route.legs.back().arrival < shown->legs.back().arrival)) shown = &route;
			}
			if (shown == nullptr) shown = verified;
			Offer o{};
			o.legs = legs;
			o.section = section;
			if (shown != nullptr) {
				const auto &route = *shown;
				const auto &legs_ref = route.legs;
				const int64_t end = legs_ref.back().arrival;
				o.arrival = end;
				uint room;
				bool bus, pending;
				o.available = route_available(route, room, bus, pending);
				if (selling && !pending && (room == 0 || (!bus && (legs_ref.size() == 1 || end >= 0)))) o.seats = room;
				if (!query_topology_only) o.fare = route.fare;
				const bool estimated = std::ranges::any_of(legs_ref, [](const auto &leg) { return leg.estimated_seats; });
				o.availability = !selling ? GetString(STR_TQ_WALKUP) : pending ? GetString(legs == 1 ? STR_TQ_PENDING : STR_TQ_UNSURE) : room == 0 ? GetString(STR_TQ_SOLD) :
						legs_ref.size() > 1 && end < 0 ? GetString(STR_TQ_UNSURE) : bus ? GetString(STR_TQ_BUS) :
						estimated ? GetString(STR_TQ_ROOM_ESTIMATE, room) : GetString(STR_TQ_ROOM, room);
				const int64_t first_departure = legs_ref.front().departure;
				if (first_departure >= 0 && end >= first_departure) {
					o.elapsed = end - first_departure;
					const auto minutes = o.elapsed / ticks_per_minute;
					o.duration = GetString(STR_TQ_ELAPSED_HOURS_MINUTES, minutes / 60, minutes % 60);
				} else {
					o.duration = GetString(STR_TQ_TIME);
				}
				std::string names;
				for (size_t i = 0; i < legs_ref.size(); ++i) {
					const auto &leg = legs_ref[i];
					if (i != 0) names += " → ";
					names += !leg.number.empty() ? leg.number : vehicle_name(leg.vehicle);
				}
				o.summary = std::move(names);
				o.departure_offset = first_departure;
				o.departure = time(first_departure);
				o.arrival_time = time(end);
				o.price = query_topology_only ? "—" : route.fare < 0 ? GetString(STR_TQ_PRICE) : GetString(STR_JUST_CURRENCY_LONG, route.fare);
				if (legs_ref.size() > 1 && end >= 0 && fastest_direct != INT64_MAX && fastest_direct - end >= ticks_per_minute) {
					o.detail.push_back({GetString(STR_TQ_EARLIER, (fastest_direct - end) / ticks_per_minute), {}, VehicleID::Invalid()});
				}
			} else {
				o.arrival = -1;
				std::string stations;
				for (size_t i = 0; i < group.stations.size(); ++i) {
					if (i != 0) stations += " → ";
					stations += StationName(group.stations[i]);
				}
				o.summary = std::move(stations);
				o.stations = group.stations;
				o.availability = GetString(STR_TQ_UNSURE);
				o.duration = o.arrival_time = GetString(STR_TQ_TIME);
				if (!group.timed_prefix.empty()) o.departure_offset = group.timed_prefix.front().departure;
				o.departure = time(o.departure_offset);
				o.price = "—";
			}
			o.route_colour = Colours::White;
			mapped = shown;
			push_group_details(group, o);
			o.kind = legs == 1 ? GetString(STR_TQ_DIRECT) : GetString(STR_TQ_CHANGES, legs - 1);
			offers.push_back(std::move(o));
		};
		for (auto &group : result.groups) {
			if (group.stations.size() < 2) continue;
			if (!group.timed_prefix.empty()) {
				const auto departure = group.timed_prefix.front().departure;
				if (departure >= 0 && (departure < begin || departure >= end_exclusive)) group.timed_prefix.clear();
			}
			if (group.stations.size() != 2 || group.routes.empty()) {
				const bool had_routes = !group.routes.empty();
				std::erase_if(group.routes, [&](const PassengerQueryRoute &route) {
					const int64_t departure = route.legs.front().departure;
					return departure >= 0 && (departure < begin || departure >= end_exclusive);
				});
				if (had_routes && group.routes.empty() && group.timed_prefix.empty()) continue;
				const bool timed = std::ranges::any_of(group.routes, [](const auto &route) { return route.legs.front().departure >= 0; }) ||
						(!group.timed_prefix.empty() && group.timed_prefix.front().departure >= 0);
				add_offer(group, timed ? Section::Current : Section::Untimed);
				continue;
			}

			/* A verified direct ride is one departure, including any en-route number change.
			 * The query already deduplicates by carrier, boarding section, departure and destination. */
			PassengerQueryGroup ride{group.stations, {}, {}};
			std::set<VehicleID> verified;
			for (auto &route : group.routes) {
				const auto &leg = route.legs.front();
				verified.insert(leg.vehicle);
				if (leg.departure >= 0 && leg.departure < begin) continue;
				if (leg.departure >= DepartureHorizon(clock, ticks_per_minute)) continue;
				if (leg.departure >= end_exclusive && nearest.at(service(leg)) != &route) continue;
				const auto section = leg.departure < 0 ? Section::Untimed : leg.departure < end_exclusive ? Section::Current : Section::Later;
				ride.routes.push_back(std::move(route));
				add_offer(ride, section);
				ride.routes.clear();
			}

			/* Keep unconfirmed vehicles separate instead of repeating them under every departure. */
			if (!group.candidates.empty()) {
				auto &candidates = group.candidates.front();
				std::erase_if(candidates, [&](VehicleID id) { return verified.contains(id); });
				if (!candidates.empty()) {
					group.routes.clear();
					add_offer(group, Section::Untimed);
				}
			}
		}
		scroll->SetPosition(0);
		UpdateLines();
	}
	/** An expanded offer draws its stations on the map; the first open one wins. */
	void UpdateRoute() const
	{
		const Offer *shown = nullptr;
		for (const auto &line : lines) {
			if (line.offer == SECTION_HEADER || line.detail != 0) continue;
			const auto &o = offers[line.offer];
			if (o.open && !o.stations.empty()) { shown = &o; break; }
		}
		if (shown == nullptr) RemoveViewportClientRoute();
		else SetViewportClientRoute(shown->stations, shown->labels, shown->route_colour);
	}
	static int HeaderHeight() { return GetCharacterHeight(FontSize::Normal) + ScaleGUITrad(4); }
	static int RowHeight() { return 2 * GetCharacterHeight(FontSize::Normal) + ScaleGUITrad(5); }

	void DrawWidget(const Rect &r, WidgetID w) const override
	{
		if (w != TQ_LIST) return;
		const Rect area = r.Shrink(WidgetDimensions::scaled.framerect);
		const int pad = ScaleGUITrad(3);
		const int line_height = GetCharacterHeight(FontSize::Normal);
		auto cell = [&](int col, int y, const std::string &value, PixelColour colour) {
			DrawString(area.left + area.Width() * bounds[col] / 100 + pad,
					area.left + area.Width() * bounds[col + 1] / 100 - pad, y, value,
					ExtendedTextColour{colour, {ExtendedTextColourFlag::NoShade}});
		};
		GfxFillRect(area, GREY_SCALE(14));
		GfxFillRect(area.WithHeight(HeaderHeight()), Shade(Shade::Dark));
		constexpr StringID headers[] = {STR_TQ_SERVICE, STR_TQ_STATIONS, STR_TQ_TIMES, STR_TQ_ELAPSED, STR_TQ_STOCK, STR_TQ_FARE};
		static_assert(std::size(headers) + 1 == std::size(bounds));
		for (size_t col = 0; col < std::size(headers); ++col) {
			const bool active = filter != 3 && col == static_cast<size_t>(sort_by);
			const int left = area.left + area.Width() * bounds[col] / 100;
			const int right = area.left + area.Width() * bounds[col + 1] / 100 - 1;
			DrawString(left + pad, right - (active ? SortButtonWidth() : pad), area.top + ScaleGUITrad(2),
					GetString(headers[col]), ExtendedTextColour{PC_WHITE, {ExtendedTextColourFlag::NoShade}});
			if (active) {
				const Rect arrow{right - SortButtonWidth() + 1, area.top, right, area.top + HeaderHeight() - 1};
				DrawSpriteIgnorePadding(descending ? SPR_ARROW_DOWN : SPR_ARROW_UP, PAL_NONE, arrow, {AlignmentH::Centre, AlignmentV::Middle});
			}
		}

		int y = area.top + HeaderHeight();
		if (lines.empty() && (searched || query_pending || query != nullptr)) DrawString(area.left + pad, area.right, y + pad, QueryStatus(), PC_BLACK);
		for (size_t i = scroll->GetPosition(); i < lines.size() && y + RowHeight() <= area.bottom + 1; ++i, y += RowHeight()) {
			const auto &line = lines[i];
			const Rect row = area.WithY(y, y + RowHeight() - 1);
			if (line.offer == SECTION_HEADER) {
				const bool later = line.section == Section::Later;
				const bool open = later ? later_open : untimed_open;
				GfxFillRect(row, Shade(Shade::Lighterest));
				DrawString(row.left + pad, row.right - pad, y + (RowHeight() - line_height) / 2,
						(open ? "- " : "+ ") + GetString(later ? STR_TQ_OTHER : STR_TQ_UNKNOWN, line.detail), PC_BLACK);
				continue;
			}
			const auto &o = offers[line.offer];
			if (line.detail != 0) {
				GfxFillRect(row, Shade(Shade::Lighterest));
				const auto &detail = o.detail[line.detail - 1];
				int text_left = row.left + 3 * pad;
				const int title_y = y + (detail.journey.empty() ? (RowHeight() - line_height) / 2 : ScaleGUITrad(2));
				if (Vehicle::IsValidID(detail.vehicle)) text_left += DrawVehicleTypeIcon(detail.vehicle, text_left, row.right - pad, title_y) + pad;
				const ExtendedTextColour ink{PC_BLACK, {ExtendedTextColourFlag::NoShade}};
				DrawString(text_left, row.right - pad, title_y, detail.title, ink);
				if (!detail.journey.empty()) DrawString(row.left + 3 * pad, row.right - pad, title_y + line_height, detail.journey, ink);
				continue;
			}
			GfxFillRect(row.WithY(row.bottom, row.bottom), GetColourGradient(Colours::Grey, Shade::Light));
			const int top = y + ScaleGUITrad(2);
			const int bottom = top + line_height;
			cell(0, top, (o.open ? "− " : "+ ") + o.summary, PC_BLACK);
			cell(0, bottom, o.kind, PC_BLACK);
			cell(1, top, origin_name, PC_BLACK);
			cell(1, bottom, destination_name, PC_BLACK);
			cell(2, top, o.departure, PC_BLACK);
			cell(2, bottom, o.arrival_time, PC_BLACK);
			cell(3, top, o.duration, PC_BLACK);
			cell(4, top, o.availability, o.available ? GetColourGradient(Colours::DarkGreen, Shade::Darker) : PC_BLACK);
			cell(5, top, o.price, PC_VERY_DARK_BROWN);
		}
	}
	void OnResize() override
	{
		const int available = int(GetWidget<NWidgetBase>(TQ_LIST)->current_y) - int(WidgetDimensions::scaled.framerect.Vertical());
		scroll->SetCapacity(std::max(1, (available - HeaderHeight()) / RowHeight()));
	}
	void OnClick(Point pt, WidgetID w, int) override
	{
		DropDownList list;
		switch (w) {
			case TQ_FROM: case TQ_TO: {
				std::vector<std::pair<std::string, StationID>> stations;
				for (const Station *s : Station::Iterate()) if (IsPassengerTerminal(*s)) stations.emplace_back(StationName(s->index), s->index);
				std::stable_sort(stations.begin(), stations.end(), [](const auto &a, const auto &b) { return StrNaturalCompare(a.first, b.first) < 0; });
				for (auto &[name, id] : stations) list.push_back(MakeDropDownListStringItem(std::move(name), id.base()));
				if (!list.empty()) ShowDropDownList(this, std::move(list), (w == TQ_FROM ? from : to).base(), w, 0, {DropDownOption::Filterable});
				break;
			}
			case TQ_FROM_MAP: case TQ_TO_MAP:
				picking = w;
				SetObjectToPlaceWnd(ANIMCURSOR_PICKSTATION, PAL_NONE, HT_RECT, this);
				break;
			case TQ_SWAP: std::swap(from, to); ResetResults(); break;
			case TQ_TIME:
				for (int n : {-24, -72, -168, -30, -60, -120}) list.push_back(MakeDropDownListStringItem(PeriodName(n), MAX_DAY - n));
				for (int n = 0; n <= MAX_DAY; ++n) list.push_back(MakeDropDownListStringItem(PeriodName(n), n));
				ShowDropDownList(this, std::move(list), period < 0 ? MAX_DAY - period : period, w);
				break;
			case TQ_PREV: case TQ_NEXT:
				period = std::clamp(std::max(0, period) + (w == TQ_NEXT ? 1 : -1), 0, MAX_DAY);
				Search();
				break;
			case TQ_FILTER: case TQ_DIRECT: case TQ_CHANGE: case TQ_EARLIEST:
				filter = std::find(std::begin(filter_buttons), std::end(filter_buttons), w) - std::begin(filter_buttons);
				scroll->SetPosition(0);
				UpdateLines();
				break;
			case TQ_AVAILABLE: only_available = !only_available; SetWidgetLoweredState(w, only_available); UpdateLines(); break;
			case TQ_SEARCH: Search(); break;
			case TQ_LIST: {
				const Rect area = GetWidget<NWidgetBase>(TQ_LIST)->GetCurrentRect().Shrink(WidgetDimensions::scaled.framerect);
				if (!area.Contains(pt)) break;
				if (pt.y < area.top + HeaderHeight()) {
					for (size_t col = static_cast<size_t>(Sort::Departure); col <= static_cast<size_t>(Sort::Fare); ++col) {
						if (pt.x < area.left + area.Width() * bounds[col] / 100 || pt.x >= area.left + area.Width() * bounds[col + 1] / 100) continue;
						const auto chosen = static_cast<Sort>(col);
						descending = filter != 3 && sort_by == chosen ? !descending : chosen == Sort::Seats;
						sort_by = chosen;
						if (filter == 3) filter = 0;
						scroll->SetPosition(0);
						UpdateLines();
						break;
					}
					break;
				}
				const int visible = (pt.y - area.top - HeaderHeight()) / RowHeight();
				if (visible >= scroll->GetCapacity()) break;
				int row = visible + scroll->GetPosition();
				if (row < 0 || static_cast<size_t>(row) >= lines.size()) break;
				if (lines[row].offer == SECTION_HEADER) {
					auto &open = lines[row].section == Section::Later ? later_open : untimed_open;
					open = !open;
					UpdateLines();
				} else if (lines[row].detail == 0) {
					auto &o = offers[lines[row].offer];
					o.open = !o.open;
					UpdateLines();
				}
				break;
			}
		}
	}
	void OnDropdownSelect(WidgetID w, int value, int) override
	{
		if (w == TQ_TIME) {
			const int choice = value > MAX_DAY ? MAX_DAY - value : value;
			if (value < 0 || (choice < 0 && choice != -24 && choice != -72 && choice != -168 && choice != -30 && choice != -60 && choice != -120)) return;
			period = choice;
			Search();
			return;
		}
		if (w == TQ_FROM || w == TQ_TO) (w == TQ_FROM ? from : to) = StationID{static_cast<uint16_t>(value)};
		ResetResults();
	}
	void OnPlaceObject(Point, TileIndex tile) override
	{
		if (!IsTileType(tile, TileType::Station)) return;
		const auto *s = Station::GetByTile(tile);
		if (!s || !IsPassengerTerminal(*s)) return;
		(picking == TQ_FROM_MAP ? from : to) = s->index;
		ResetObjectToPlace();
		ResetResults();
	}
};
}
void ShowPassengerTicketQuery(StationID origin)
{
	auto *w = static_cast<TicketQueryWindow *>(BringWindowToFrontById(WindowClass::PassengerTicketQuery, 0));
	if (w == nullptr) w = new TicketQueryWindow(origin);
	else if (origin != StationID::Invalid()) w->from = origin;
	else return;
	w->ResetResults();
}
