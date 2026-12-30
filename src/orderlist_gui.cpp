/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file orderlist_gui.cpp The GUI for managing player-created order lists. */

#include "stdafx.h"
#include "order_base.h"
#include "order_cmd.h"
#include "order_func.h"
#include "orderlist_edit.h"
#include "orderlist_gui.h"
#include "vehicle_gui.h"
#include "vehicle_gui_base.h"
#include "schedule_group_gui.h"
#include "tilehighlight_func.h"
#include "command_func.h"
#include "company_func.h"
#include "company_base.h"
#include "dropdown_func.h"
#include "dropdown_type.h"
#include <map>
#include <set>
#include "window_gui.h"
#include "window_func.h"
#include "gfx_func.h"
#include "palette_func.h"
#include "zoom_func.h"
#include "textbuf_gui.h"
#include "strings_func.h"
#include "string_func.h"
#include "settings_gui.h"
#include "openttd.h"
#include "sortlist_type.h"
#include "stringfilter_type.h"
#include "querystring_gui.h"
#include "core/pool_func.hpp"
#include "core/geometry_func.hpp"
#include "widgets/orderlist_widget.h"
#include "table/sprites.h"
#include "table/strings.h"

static constexpr int SCHEDULE_BUTTON_WIDTH = 29;
static constexpr int SCHEDULE_BUTTON_HEIGHT = 28;
static constexpr int SCHEDULE_FOOTER_DIVIDER = SCHEDULE_BUTTON_HEIGHT / 3;

static constexpr NWidgetPart _nested_orderlist_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_OL_CAPTION), SetStringTip(STR_ORDER_LIST_CAPTION, STR_NULL),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_TEXTBTN, Colours::Grey, WID_OL_SORT_ORDER), SetStringTip(STR_BUTTON_SORT_BY, STR_TOOLTIP_SORT_ORDER),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_OL_SORT_CRITERIA), SetToolTip(STR_TOOLTIP_SORT_CRITERIA),
				NWidget(WWT_EDITBOX, Colours::Grey, WID_OL_FILTER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_LIST_FILTER_OSKTITLE, STR_LIST_FILTER_TOOLTIP),
			EndContainer(),
			NWidget(WWT_PANEL, Colours::Grey, WID_OL_ALL), SetFill(1, 0), SetResize(1, 0), SetToolTip(STR_ORDER_LIST_ALL_SCHEDULES_TOOLTIP), EndContainer(),

			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_MATRIX, Colours::Grey, WID_OL_LIST), SetMinimalSize(230, 0), SetMatrixDataTip(1, 0, STR_ORDER_LIST_LIST_TOOLTIP),
						SetFill(1, 0), SetResize(1, 1), SetScrollbar(WID_OL_SCROLLBAR),
				NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_OL_SCROLLBAR),
			EndContainer(),
			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_PUSHBTN, Colours::Grey, WID_OL_NEW), SetMinimalSize(SCHEDULE_BUTTON_WIDTH, SCHEDULE_BUTTON_HEIGHT), SetFill(0, 1),
						SetToolTip(STR_ORDER_LIST_NEW_TOOLTIP),
				NWidget(WWT_PUSHBTN, Colours::Grey, WID_OL_DELETE), SetMinimalSize(SCHEDULE_BUTTON_WIDTH, SCHEDULE_BUTTON_HEIGHT), SetFill(0, 1),
						SetToolTip(STR_ORDER_LIST_DELETE_TOOLTIP),
				NWidget(WWT_PUSHBTN, Colours::Grey, WID_OL_RENAME), SetMinimalSize(SCHEDULE_BUTTON_WIDTH, SCHEDULE_BUTTON_HEIGHT), SetFill(0, 1),
						SetToolTip(STR_ORDER_LIST_RENAME_TOOLTIP),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_OL_NEW_GROUP), SetFill(0, 1),
						SetStringTip(STR_ORDER_LIST_NEW_GROUP, STR_ORDER_LIST_NEW_GROUP_TOOLTIP),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_OL_COLLAPSE_ALL), SetFill(0, 1),
						SetStringTip(STR_GROUP_COLLAPSE_ALL, STR_GROUP_COLLAPSE_ALL),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_OL_EXPAND_ALL), SetFill(0, 1),
						SetStringTip(STR_GROUP_EXPAND_ALL, STR_GROUP_EXPAND_ALL),
				/* Keep extra height in the schedule list when train rows are taller. */
				NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(0, SCHEDULE_BUTTON_HEIGHT), SetFill(1, 0), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey, WID_OL_PUBLIC), SetMinimalSize(SCHEDULE_BUTTON_WIDTH, SCHEDULE_BUTTON_HEIGHT), SetFill(0, 1),
						SetToolTip(STR_ORDER_LIST_PUBLIC_TOOLTIP), EndContainer(),
			EndContainer(),
		EndContainer(),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_OL_TRAIN_SORT_ORDER), SetStringTip(STR_BUTTON_SORT_BY, STR_TOOLTIP_SORT_ORDER),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_OL_TRAIN_SORT_BY), SetFill(1, 0), SetResize(1, 0), SetToolTip(STR_TOOLTIP_SORT_CRITERIA),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_OL_TRAIN_CARGO), SetFill(1, 0), SetResize(1, 0), SetToolTip(STR_TOOLTIP_FILTER_CRITERIA),
			EndContainer(),
			NWidget(WWT_PANEL, Colours::Grey, WID_OL_TRAIN_COUNT), SetFill(1, 0), SetResize(1, 0), EndContainer(),
			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_MATRIX, Colours::Grey, WID_OL_TRAINS), SetMinimalSize(260, 0), SetMatrixDataTip(1, 0, STR_VEHICLE_LIST_TRAIN_LIST_TOOLTIP),
						SetFill(1, 0), SetResize(1, 1), SetScrollbar(WID_OL_TRAINS_SCROLL),
				NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_OL_TRAINS_SCROLL),
			EndContainer(),
			/* Match the slot manager's split footer while reserving the full height of our toolbar. */
			NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(1, SCHEDULE_FOOTER_DIVIDER), SetFill(1, 1), SetResize(1, 0), EndContainer(),
			NWidget(NWID_HORIZONTAL),
				NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(0, SCHEDULE_BUTTON_HEIGHT - SCHEDULE_FOOTER_DIVIDER), SetFill(1, 1), SetResize(1, 0), EndContainer(),
				NWidget(WWT_RESIZEBOX, Colours::Grey),
			EndContainer(),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _orderlist_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "order_list_manager", 650, 238,
	WindowClass::OrderList, WindowClass::None,
	WindowDefaultFlag::Construction,
	_nested_orderlist_widgets
);

typedef GUIList<const OrderList *, const bool &> GUIOrderList;

/** Draw on a logical pixel grid, scaling both edges together at fractional GUI scales. */
static void DrawScheduleButtonIcon(const Rect &r, WidgetID widget, bool is_public)
{
	const int x = CentreBounds(r.left, r.right, ScaleGUITrad(22));
	const int y = CentreBounds(r.top, r.bottom, ScaleGUITrad(20));
	auto fill = [x, y](int left, int top, int width, int height, PixelColour colour) {
		GfxFillRect(x + ScaleGUITrad(left), y + ScaleGUITrad(top),
				x + ScaleGUITrad(left + width) - 1, y + ScaleGUITrad(top + height) - 1, colour);
	};

	if (widget == WID_OL_PUBLIC) {
		/* The shackle opens to the right. Its shape distinguishes the states even without colour. */
		const int left = is_public ? 2 : 4;
		const int bow = left + (is_public ? 10 : 2);
		const int top = is_public ? 0 : 2;
		const Colours colour = is_public ? Colours::Green : Colours::Orange;
		fill(bow + 2, top, 6, 4, PC_BLACK);
		fill(bow + 1, top + 1, 8, 3, PC_BLACK);
		fill(bow, top + 3, 4, 7 - top, PC_BLACK);
		fill(bow + 6, top + 3, 4, is_public ? 4 : 5, PC_BLACK);
		fill(bow + 2, top + 1, 6, 2, PC_GREY);
		fill(bow + 1, top + 3, 2, 6 - top, PC_GREY);
		fill(bow + 7, top + 3, 2, is_public ? 3 : 4, PC_GREY);
		fill(bow + 3, top + 1, 4, 1, PC_WHITE);
		fill(bow + 1, top + 3, 1, 3, PC_WHITE);
		fill(bow + 7, top + 3, 1, 2, PC_WHITE);

		fill(left, 8, 14, 11, PC_BLACK);
		fill(left + 1, 9, 12, 9, GetColourGradient(colour, Shade::Dark));
		fill(left + 1, 9, 11, 8, GetColourGradient(colour, Shade::Lightest));
		fill(left + 2, 10, 10, 7, is_public ? PC_GREEN : GetColourGradient(colour, Shade::Normal));
		fill(left + 5, 11, 4, 3, PC_BLACK);
		fill(left + 6, 14, 2, 2, PC_BLACK);
		return;
	}

	/* Use the same ring-bound schedule under all three actions. */
	const bool rename = widget == WID_OL_RENAME;
	fill(1, 2, 15, 17, PC_VERY_DARK_BLUE);
	fill(2, 3, 13, 15, PC_LIGHT_BLUE);
	fill(2, 3, 13, 3, GetColourGradient(Colours::Blue, Shade::Normal));
	fill(2, 6, 12, 11, PC_WHITE);
	for (int tab : {4, 11}) {
		fill(tab, 0, 3, 5, PC_BLACK);
		fill(tab + 1, 1, 1, 3, PC_WHITE);
	}
	for (int line : {7, 10, 13}) {
		fill(3, line, 2, 2, PC_DARK_BLUE);
		fill(6, line, rename && line == 13 ? 2 : 7, 1, PC_DARK_GREY);
	}
	if (widget == WID_OL_NEW) {
		fill(13, 7, 5, 13, PC_BLACK);
		fill(9, 11, 13, 5, PC_BLACK);
		fill(14, 8, 3, 11, PC_GREEN);
		fill(10, 12, 11, 3, PC_GREEN);
		fill(14, 8, 1, 5, GetColourGradient(Colours::Green, Shade::Lightest));
		fill(10, 12, 4, 1, GetColourGradient(Colours::Green, Shade::Lightest));
	} else if (widget == WID_OL_DELETE) {
		for (int i = 0; i < 9; ++i) {
			fill(9 + i, 7 + i, 5, 5, PC_VERY_DARK_RED);
			fill(17 - i, 7 + i, 5, 5, PC_VERY_DARK_RED);
		}
		for (int i = 0; i < 9; ++i) {
			fill(10 + i, 8 + i, 3, 3, PC_RED);
			fill(18 - i, 8 + i, 3, 3, PC_RED);
		}
	} else if (rename) {
		/* Adjacent rows share black pixels on both sides, down to the graphite point. */
		static constexpr std::string_view pencil[] = {
			".........####.",
			"........##rr##",
			".......##wrrr#",
			"......##ywgrr#",
			".....##yyogg##",
			"....##yyooo##.",
			"...##yyooo##..",
			"..##yyooo##...",
			"..#yyooo##....",
			".##tyoo##.....",
			".#ttto##......",
			"##tt###.......",
			"#####.........",
			"##............",
		};
		for (size_t row = 0; row < std::size(pencil); ++row) {
			const auto line = pencil[row];
			for (size_t col = 0, end; col < line.size(); col = end) {
				end = col + 1;
				while (end < line.size() && line[end] == line[col]) ++end;
				PixelColour ink;
				switch (line[col]) {
					case '#': ink = PC_BLACK; break;
					case 'r': ink = PC_RED; break;
					case 'w': ink = PC_WHITE; break;
					case 'g': ink = PC_GREY; break;
					case 'y': ink = PC_YELLOW; break;
					case 'o': ink = PC_ORANGE; break;
					case 't': ink = PC_LIGHT_YELLOW; break;
					default: continue;
				}
				fill(8 + static_cast<int>(col), 3 + static_cast<int>(row), static_cast<int>(end - col), 1, ink);
			}
		}
	}
}

struct OrderListWindow : BaseVehicleListWindow {
	std::map<OrderListID, uint> train_counts;    ///< Counts before cargo filtering, including collapsed children.
	std::vector<std::pair<VehicleID, OrderListID>> train_rows; ///< Recheck the displayed assignment before opening a vehicle.
	std::set<OrderListID> matching_plans;          ///< Active schedule name filter, independent of collapsed groups.
	OrderListID shown_schedule = OrderListID::Invalid();
	uint train_height = 0;
	uint refresh_ticks = 0;
	Scrollbar *schedule_scroll = nullptr;                   ///< Vertical scrollbar of the list of order lists.
	WidgetID query_widget = WID_OL_CAPTION;         ///< Currently open query widget (rename dialog).
	std::vector<OrderListID> list{};                ///< The translation table linking panel indices to their related OrderListID.
	int selected = INT_MAX;                         ///< What item is currently selected in the panel.
	Dimension edit_btn_spr_dim{};                   ///< dimensions of the edit button sprite
	std::vector<uint> depths;                       ///< Indentation of each displayed row.
	std::set<OrderListID> collapsed;                ///< Local folder expansion state, never simulation state.
	OrderListID query_target = OrderListID::Invalid();
	OrderListID query_parent = OrderListID::Invalid();
	OrderListID drag_source = OrderListID::Invalid();
	OrderListID drag_target = OrderListID::Invalid();
	bool drag_root = false;

private:
	/* Runtime saved values */
	static Listing last_sorting;

	/* Constants for sorting order lists */
	static inline const StringID sorter_names[] = {
		STR_SORT_BY_ORDER_LIST_ID,
		STR_SORT_BY_NAME,
		STR_SORT_BY_OWNER,
	};
	static const std::initializer_list<GUIOrderList::SortFunction * const> sorter_funcs;

	StringFilter string_filter;             ///< Filter for order lists
	QueryString orderlist_editbox;          ///< Filter editbox

	GUIOrderList orders{OrderListWindow::last_sorting.order};

	static uint ScheduleRowHeight()
	{
		return std::max<int>(GetCharacterHeight(FontSize::Normal), SETTING_BUTTON_HEIGHT) + WidgetDimensions::scaled.matrix.Vertical();
	}

	struct RowLayout {
		int button_left;
		int text_left;
		int text_right;
		int fold_width;
		int count_left;
		int count_right;
	};

	RowLayout GetRowLayout(const Rect &r) const
	{
		const Rect inner = r.Shrink(WidgetDimensions::scaled.framerect);
		const bool rtl = _current_text_dir == TD_RTL;
		const int button_left = rtl ? inner.left : inner.right - SETTING_BUTTON_WIDTH + 1;
		const int gap = WidgetDimensions::scaled.hsep_normal;
		const int width = GetStringBoundingBox(GetString(STR_JUST_COMMA, 999999), FontSize::Small).width;
		const int count_left = rtl ? button_left + SETTING_BUTTON_WIDTH + gap : button_left - gap - width;
		const int count_right = count_left + width - 1;
		return {button_left,
			rtl ? count_right + gap : inner.left,
			rtl ? inner.right : count_left - gap,
			static_cast<int>(maxdim(GetSpriteSize(SPR_CIRCLE_FOLDED), GetSpriteSize(SPR_CIRCLE_UNFOLDED)).width),
			count_left, count_right};
	}

	void BuildSortOrderList()
	{
		if (this->orders.NeedRebuild()) {
			this->orders.clear();
			this->orders.reserve(OrderList::GetNumItems());

			for (OrderListID id : GetVisibleScheduleEntries(_local_company)) this->orders.push_back(OrderList::Get(id));

			this->orders.RebuildDone();
			this->SetDirty();
		}
		/* Always sort the order lists. */
		this->orders.Sort();
		this->SetWidgetDirty(WID_OL_LIST); // Force repaint of the displayed order lists.

		this->RebuildList();
	}

	void RebuildList()
	{
		std::optional<OrderListID> previously_selected;
		if (this->selected >= 0 && this->selected < (int)this->list.size()) previously_selected = this->list[this->selected];

		this->selected = INT_MAX;

		this->list.clear();
		this->depths.clear();
		this->list.reserve(this->orders.size());
		this->depths.reserve(this->orders.size());
		std::map<OrderListID, std::vector<const OrderList *>> children;
		this->matching_plans.clear();
		for (const OrderList *ol : this->orders) {
			OrderListID parent = ol->GetScheduleGroup();
			children[parent].push_back(ol);
			if (!this->string_filter.IsEmpty()) {
				this->string_filter.ResetState();
				this->string_filter.AddLine(GetOrderListDisplayName(ol));
				if (this->string_filter.GetState()) {
					this->matching_plans.insert(ol->index);
					while (parent != OrderListID::Invalid() && this->matching_plans.insert(parent).second) parent = OrderList::Get(parent)->GetScheduleGroup();
				}
			}
		}
		std::vector<std::pair<const OrderList *, uint>> pending;
		auto append_children = [&](OrderListID parent, uint depth) {
			auto &items = children[parent];
			std::stable_partition(items.begin(), items.end(), [](const OrderList *ol) { return ol->IsScheduleGroup(); });
			for (auto it = items.rbegin(); it != items.rend(); ++it) pending.emplace_back(*it, depth);
		};
		append_children(OrderListID::Invalid(), 0);
		while (!pending.empty()) {
			auto [ol, depth] = pending.back();
			pending.pop_back();
			if (!this->string_filter.IsEmpty() && !this->matching_plans.contains(ol->index)) continue;
			this->list.push_back(ol->index);
			this->depths.push_back(depth);
			if (previously_selected == ol->index) this->selected = (int)this->list.size() - 1;
			if (ol->IsScheduleGroup() && (!this->collapsed.contains(ol->index) || !this->string_filter.IsEmpty())) append_children(ol->index, depth + 1);
		}

		this->schedule_scroll->SetCount((int) this->list.size());
		const bool filtering = !this->string_filter.IsEmpty();
		this->SetWidgetDisabledState(WID_OL_COLLAPSE_ALL, filtering || std::ranges::none_of(this->depths, [](uint depth) { return depth > 0; }));
		this->SetWidgetDisabledState(WID_OL_EXPAND_ALL, filtering || std::ranges::none_of(this->list, [&](OrderListID id) { return this->collapsed.contains(id); }));
	}

	bool CanDropOn(OrderListID target) const
	{
		const OrderList *source = OrderList::GetIfValid(this->drag_source);
		const OrderList *group = OrderList::GetIfValid(target);
		if (source == nullptr || source->GetCompany() != _local_company) return false;
		if (target == OrderListID::Invalid()) return source->GetScheduleGroup() != target;
		if (group == nullptr || !group->IsScheduleGroup() || group->GetCompany() != _local_company || source->GetScheduleGroup() == target) return false;
		for (const OrderList *ancestor = group; ancestor != nullptr; ancestor = OrderList::GetIfValid(ancestor->GetScheduleGroup())) {
			if (ancestor == source) return false;
		}
		return true;
	}

	/** Sort by order list ID */
	static bool OrderListIDSorter(const OrderList * const &a, const OrderList * const &b, const bool &)
	{
		return a->index < b->index;
	}

	/** Sort by order list name */
	static bool OrderListNameSorter(const OrderList * const &a, const OrderList * const &b, const bool &)
	{
		int r = StrNaturalCompare(a->GetName(), b->GetName());
		return r != 0 ? r < 0 : a->index < b->index;
	}

	/** Sort by order list owner */
	static bool OrderListOwnerSorter(const OrderList * const &a, const OrderList * const &b, const bool &order)
	{
		if (a->GetCompany() == b->GetCompany()) return OrderListNameSorter(a, b, order);
		return a->GetCompany() < b->GetCompany();
	}

public:
	OrderListWindow(WindowDesc &desc) :
			BaseVehicleListWindow(desc, VehicleListIdentifier(VehicleListType::Company, VehicleType::Train, _local_company)),
			orderlist_editbox(MAX_LENGTH_ORDERLIST_NAME_CHARS * MAX_CHAR_LENGTH, MAX_LENGTH_ORDERLIST_NAME_CHARS)
	{
		this->grouping = GB_NONE;
		this->UpdateSortingFromGrouping();
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_OL_TRAINS_SCROLL);
		this->schedule_scroll = this->GetScrollbar(WID_OL_SCROLLBAR);
		this->FinishInitNested();
		this->owner = this->vli.company;

		this->orders.SetListing(this->last_sorting);
		this->orders.SetSortFuncs(OrderListWindow::sorter_funcs);
		this->orders.ForceRebuild();
		this->BuildSortOrderList();

		this->querystrings[WID_OL_FILTER] = &this->orderlist_editbox;
		this->orderlist_editbox.cancel_button = QueryString::ACTION_CLEAR;
	}

	virtual void OnClick(Point pt, WidgetID widget, int click_count) override
	{
		if (this->orders.NeedRebuild()) this->BuildSortOrderList();
		switch (widget) {
			case WID_OL_NEW:
				{
					Command<Commands::CreateOrderList>::Post(CommandCallback::CreateOrderList, TileIndex{}, std::string{}, this->SelectedParent(), false);
				}
				break;
			case WID_OL_NEW_GROUP:
				this->query_widget = widget;
				this->query_parent = this->SelectedParent();
				ShowQueryString(std::string{}, STR_ORDER_LIST_NEW_GROUP, MAX_LENGTH_ORDERLIST_NAME_CHARS, this, CS_ALPHANUMERAL, QueryStringFlag::LengthIsInChars);
				break;
			case WID_OL_COLLAPSE_ALL:
			case WID_OL_EXPAND_ALL:
				this->collapsed.clear();
				if (widget == WID_OL_COLLAPSE_ALL) {
					for (const OrderList *ol : this->orders) {
						if (ol->IsScheduleGroup()) this->collapsed.insert(ol->index);
					}
				}
				this->RebuildList();
				this->SetDirty();
				break;

			case WID_OL_ALL:
				/* Selection only; the bar itself is a drop target for ungrouping. */
				this->selected = INT_MAX;
				this->SetDirty();
				break;

			case WID_OL_RENAME:
				if (const OrderList *ol = this->GetSelectedOrderList(); ol != nullptr) {
					this->query_widget = WID_OL_RENAME;
					this->query_target = ol->index;
					ShowQueryString(GetString(STR_JUST_RAW_STRING, ol->GetName()),
							STR_ORDER_LIST_QUERY_RENAME, MAX_LENGTH_ORDERLIST_NAME_CHARS,
							this, CS_ALPHANUMERAL, QueryStringFlag::LengthIsInChars);
				}
				break;

			case WID_OL_PUBLIC:
				if (const OrderList *ol = this->GetSelectedOrderList(); ol != nullptr) {
					Command<Commands::SetOrderListPublic>::Post(this->list[this->selected], !ol->IsPublic());
				}
				break;

			case WID_OL_DELETE:
				if (this->selected != INT_MAX) {
					Command<Commands::DeleteOrderList>::Post(STR_ERROR_CAN_T_DELETE_ORDER_LIST, this->list[this->selected]);
				}
				break;

			case WID_OL_LIST: {
				int new_selected = this->schedule_scroll->GetScrolledRowFromWidget(pt.y, this, WID_OL_LIST, 0);
				bool opened_editor = false;
				if (new_selected >= 0 && new_selected < (int)this->list.size()) {
					const OrderList *ol = OrderList::Get(this->list[new_selected]);
					const RowLayout row = this->GetRowLayout(this->GetWidget<NWidgetBase>(WID_OL_LIST)->GetCurrentRect());
					const bool rtl = _current_text_dir == TD_RTL;
					const int text_left = row.text_left;
					const int text_right = row.text_right;
					const int indent = std::min<uint>(this->depths[new_selected] * WidgetDimensions::scaled.hsep_indent, (text_right - text_left) / 2);
					const int fold_left = rtl ? text_right - indent - row.fold_width + 1 : text_left + indent;
					if (ol->IsScheduleGroup() && this->string_filter.IsEmpty() && (click_count > 1 || (pt.x >= fold_left && pt.x < fold_left + row.fold_width))) {
						this->selected = new_selected;
						if (!this->collapsed.erase(ol->index)) this->collapsed.insert(ol->index);
						this->RebuildList();
						this->SetDirty();
						break;
					}
					const int btn_left = row.button_left;
					const int btn_right = btn_left + SETTING_BUTTON_WIDTH;
					if (!ol->IsScheduleGroup() && pt.x >= btn_left && pt.x < btn_right) {
						ShowOrderListEditor(this->list[new_selected]);
						opened_editor = true;
					}
				}
				this->selected = new_selected >= 0 && new_selected < (int)this->list.size() ? new_selected : INT_MAX;
				if (const OrderList *selected = this->GetSelectedOrderList(); !opened_editor && selected != nullptr && selected->GetCompany() == _local_company) {
					this->drag_source = selected->index;
					SetObjectToPlaceWnd(SPR_CURSOR_MOUSE, PAL_NONE, HT_DRAG, this);
				}
				this->SetDirty();
				break;
			}

			case WID_OL_TRAIN_SORT_ORDER:
				this->vehgroups.ToggleSortOrder();
				this->SetDirty();
				break;

			case WID_OL_TRAIN_SORT_BY:
				ShowDropDownMenu(this, this->GetVehicleSorterNames(), this->vehgroups.SortType(), widget, 0, this->GetSorterDisableMask(this->vli.vtype));
				break;

			case WID_OL_TRAIN_CARGO:
				ShowDropDownList(this, this->BuildCargoDropDownList(false), this->cargo_filter_criteria, widget);
				break;

			case WID_OL_TRAINS: {
				auto it = this->vscroll->GetScrolledItemFromWidget(this->train_rows, pt.y, this, widget);
				if (it == this->train_rows.end()) break;
				const Vehicle *v = Vehicle::GetIfValid(it->first);
				if (v != nullptr && v->type == VehicleType::Train && v->IsPrimaryVehicle() &&
						v->orders != nullptr && v->orders->index == it->second) ShowVehicleViewWindow(v);
				break;
			}

			case WID_OL_SORT_ORDER: // Click on sort order button
				this->orders.ToggleSortOrder();
				this->orders.ForceResort();
				this->BuildSortOrderList();
				this->SetWidgetDirty(WID_OL_SORT_ORDER);
				break;

			case WID_OL_SORT_CRITERIA: // Click on sort criteria dropdown
				ShowDropDownMenu(this, OrderListWindow::sorter_names, this->orders.SortType(), WID_OL_SORT_CRITERIA, 0, 0);
				break;

			default: break;
		}
	}

	void OnMouseDrag(Point pt, WidgetID widget) override
	{
		if (this->orders.NeedRebuild()) this->BuildSortOrderList();
		OrderListID target = OrderListID::Invalid();
		bool root = widget == WID_OL_ALL && this->CanDropOn(OrderListID::Invalid());
		if (widget == WID_OL_LIST) {
			int row = this->schedule_scroll->GetScrolledRowFromWidget(pt.y, this, WID_OL_LIST, 0);
			if (row >= 0 && row < (int)this->list.size() && this->CanDropOn(this->list[row])) target = this->list[row];
		}
		if (target != this->drag_target || root != this->drag_root) {
			this->drag_target = target;
			this->drag_root = root;
			this->SetWidgetDirty(WID_OL_LIST);
			this->SetWidgetDirty(WID_OL_ALL);
		}
	}

	void OnDragDrop(Point pt, WidgetID widget) override
	{
		if (this->orders.NeedRebuild()) this->BuildSortOrderList();
		if (widget == WID_OL_LIST) {
			int row = this->schedule_scroll->GetScrolledRowFromWidget(pt.y, this, WID_OL_LIST, 0);
			if (row >= 0 && row < (int)this->list.size() && this->CanDropOn(this->list[row])) {
				Command<Commands::MoveOrderListToGroup>::Post(this->drag_source, this->list[row]);
			}
		} else if (widget == WID_OL_ALL && this->CanDropOn(OrderListID::Invalid())) {
			Command<Commands::MoveOrderListToGroup>::Post(this->drag_source, OrderListID::Invalid());
		}
		this->drag_source = OrderListID::Invalid();
		this->drag_target = OrderListID::Invalid();
		this->drag_root = false;
		this->SetDirty();
	}

	virtual void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		switch (widget) {
			case WID_OL_TRAIN_SORT_BY:
				this->vehgroups.SetSortType(index);
				this->UpdateSortingInterval();
				this->SetDirty();
				break;
			case WID_OL_TRAIN_CARGO:
				this->SetCargoFilter(static_cast<CargoType>(index));
				this->vscroll->SetPosition(0);
				this->SetDirty();
				break;
			case WID_OL_SORT_CRITERIA:
				if (this->orders.SortType() != index) {
					this->orders.SetSortType(index);
					this->last_sorting = this->orders.GetListing(); // Store new sorting order.
					this->BuildSortOrderList();
				}
				break;
		}
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		WidgetID query = this->query_widget;
		this->query_widget = WID_OL_CAPTION;
		if (!str.has_value()) return;
		if (query == WID_OL_NEW_GROUP && !str->empty()) {
			Command<Commands::CreateOrderList>::Post(TileIndex{}, *str, this->query_parent, true);
		} else if (query == WID_OL_RENAME) {
			Command<Commands::RenameOrderList>::Post(STR_ERROR_CAN_T_RENAME_ORDER_LIST, TileIndex{}, this->query_target, *str);
		}
	}

	OrderListID SelectedParent() const
	{
		const OrderList *ol = this->GetSelectedOrderList();
		if (ol == nullptr || ol->GetCompany() != _local_company) return OrderListID::Invalid();
		return ol->IsScheduleGroup() ? ol->index : ol->GetScheduleGroup();
	}

	const OrderList *GetSelectedOrderList() const
	{
		if (this->selected < 0 || this->selected >= (int) this->list.size()) return nullptr;
		OrderListID id = this->list[this->selected];
		return OrderList::IsValidID(id) ? OrderList::Get(id) : nullptr;
	}

	/** A train is in just one active shared-order chain. A future call or a suspended plan is not an active assignment. */
	void UpdateScheduleTrains()
	{
		const OrderList *selected_plan = this->GetSelectedOrderList();
		const OrderListID id = selected_plan == nullptr ? OrderListID::Invalid() : selected_plan->index;
		if (this->shown_schedule != id) {
			this->shown_schedule = id;
			this->vscroll->SetPosition(0);
		}
		this->train_counts.clear();
		this->vehgroups.clear();
		this->vehicles.clear();
		for (const OrderList *plan : this->orders) {
			if (plan->IsScheduleGroup() || (!this->string_filter.IsEmpty() && !this->matching_plans.contains(plan->index))) continue;
			const size_t first = this->vehicles.size();
			for (const Vehicle *v = plan->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) {
				if (v->type == VehicleType::Train && v->orders == plan && v->IsPrimaryVehicle() && !v->IsVirtualOrCarried()) {
					this->vehicles.push_back(v);
				}
			}

			const uint count = static_cast<uint>(this->vehicles.size() - first);
			if (count == 0) continue;
			bool include = selected_plan == nullptr;
			for (const OrderList *parent = plan; parent != nullptr; parent = OrderList::GetIfValid(parent->GetScheduleGroup())) {
				this->train_counts[parent->index] += count;
				if (parent == selected_plan) include = true;
			}
			if (!include) this->vehicles.resize(first);
		}

		this->BuildVehicleGroups();
		this->vehgroups.ForceResort();
		this->SortVehicleList();
		this->train_rows.clear();
		for (const auto &group : this->vehgroups) {
			const Vehicle *v = group.GetSingleVehicle();
			this->train_rows.emplace_back(v->index, v->orders->index);
		}
	}

	void OnGameTick() override
	{
		/* Executing or returning from a schedule changes its train list without editing the schedule itself. */
		if (++this->refresh_ticks >= 16) {
			this->refresh_ticks = 0;
			if (!this->IsShaded()) this->SetDirty();
		}
	}

	virtual void OnPaint() override
	{
		if (this->orders.NeedRebuild()) this->BuildSortOrderList();
		this->UpdateScheduleTrains();
		bool no_company = _game_mode != GameMode::Editor && !Company::IsValidID(_local_company);
		this->SetWidgetDisabledState(WID_OL_NEW, no_company);
		this->SetWidgetDisabledState(WID_OL_NEW_GROUP, no_company);

		const OrderList *ol = this->GetSelectedOrderList();
		const bool owned = ol != nullptr && ol->GetCompany() == _local_company;
		const bool schedule = ol != nullptr && !ol->IsScheduleGroup();
		const bool is_public = schedule && ol->IsPublic();
		const bool in_use = owned && is_public && OrderListIsUsedByOtherCompany(ol);
		this->SetWidgetsDisabledState(!owned, WID_OL_RENAME, WID_OL_DELETE);
		this->SetWidgetDisabledState(WID_OL_PUBLIC, !owned || !schedule || in_use);
		this->SetWidgetLoweredState(WID_OL_PUBLIC, is_public);

		/* Show the current visibility on the button and the available action in the tooltip. */
		StringID tip = STR_ORDER_LIST_PUBLIC_TOOLTIP;
		if (owned && schedule) tip = is_public ? STR_ORDER_LIST_MAKE_PRIVATE : STR_ORDER_LIST_MAKE_PUBLIC;
		if (in_use) tip = STR_ORDER_LIST_PUBLIC_IN_USE_TOOLTIP;
		this->GetWidget<NWidgetCore>(WID_OL_PUBLIC)->SetToolTip(tip);
		this->DrawWidgets();
	}

	virtual void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		switch (widget) {
			case WID_OL_NEW:
			case WID_OL_DELETE:
			case WID_OL_RENAME:
			case WID_OL_PUBLIC:
				DrawScheduleButtonIcon(r, widget, this->IsWidgetLowered(WID_OL_PUBLIC));
				break;

			case WID_OL_TRAIN_SORT_ORDER:
				this->DrawSortButton(widget, this->vehgroups.IsDescSortOrder());
				break;

			case WID_OL_TRAIN_COUNT:
				DrawString(r.left, r.right, CentreBounds(r.top, r.bottom, GetCharacterHeight(FontSize::Normal)),
						GetString(STR_ORDER_LIST_TRAIN_COUNT, this->vehgroups.size(), this->vehicles.size()), TextColour::White, AlignmentH::Centre);
				break;

			case WID_OL_TRAINS:
				this->DrawVehicleListItems(VehicleID::Invalid(), this->train_height, r);
				break;

			case WID_OL_SORT_ORDER:
				this->DrawSortButton(widget, this->orders.IsDescSortOrder());
				break;

			case WID_OL_ALL: {
				/* Highlighted like a list row while it is the drop target. */
				if (this->drag_root) GfxFillRect(r.left + 1, r.top, r.right, r.bottom, PC_LIGHT_BLUE);
				const Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
				DrawString(ir.left, ir.right, ir.top + (r.Height() - GetCharacterHeight(FontSize::Normal)) / 2, STR_ORDER_LIST_ALL_SCHEDULES, TextColour::White);
				break;
			}

			case WID_OL_LIST: {
				Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
				int y = r.top;
				if (this->schedule_scroll->GetCount() == 0) {
					DrawString(ir.left, ir.right, ir.top, STR_STATION_LIST_NONE);
					return;
				}

				bool rtl = _current_text_dir == TD_RTL;
				const RowLayout row = this->GetRowLayout(r);
				const int btn_left = row.button_left;
				const int text_left = row.text_left;
				const int text_right = row.text_right;

				for (int32_t i = this->schedule_scroll->GetPosition(); this->schedule_scroll->IsVisible(i) && i < this->schedule_scroll->GetCount(); i++) {
					OrderListID id = this->list[i];

					if (i == this->selected || id == this->drag_target) GfxFillRect(r.WithY(y, y + this->ScheduleRowHeight() - 1).Shrink(WidgetDimensions::scaled.bevel), id == this->drag_target ? PC_LIGHT_BLUE : PC_DARK_GREY);

					if (OrderList::IsValidID(id)) {
						const OrderList *ol = OrderList::Get(id);

						Rect br{(int) btn_left, (int) y + ((int) this->ScheduleRowHeight() - SETTING_BUTTON_HEIGHT) / 2,
								(int) btn_left + SETTING_BUTTON_WIDTH - 1, (int) y + ((int) this->ScheduleRowHeight() + SETTING_BUTTON_HEIGHT) / 2 - 1};
						if (!ol->IsScheduleGroup()) {
							DrawFrameRect(br, Company::IsValidID(ol->GetCompany()) ? _company_colours[ol->GetCompany()] : Colours::Grey, {});
							DrawSprite(SPR_RENAME, PAL_NONE, CentreBounds(br.left, br.right, this->edit_btn_spr_dim.width), CentreBounds(br.top, br.bottom, this->edit_btn_spr_dim.height));
						}

						auto count = this->train_counts.find(id);
						DrawString(row.count_left, row.count_right, y + (this->ScheduleRowHeight() - GetCharacterHeight(FontSize::Small)) / 2,
								GetString(STR_JUST_COMMA, count == this->train_counts.end() ? 0 : count->second),
								i == this->selected ? TextColour::White : TextColour::Black, AlignmentH::ForceRight, false, FontSize::Small);
						std::string base_name = GetOrderListDisplayName(ol);
						std::string str = ol->IsScheduleGroup() || ol->IsPublic() ? base_name : GetString(STR_PLANS_LIST_ITEM_PLAN_PRIVATE) + base_name;
						int indent = std::min<uint>(this->depths[i] * WidgetDimensions::scaled.hsep_indent, (text_right - text_left) / 2);
						if (ol->IsScheduleGroup()) {
							SpriteID sprite = this->collapsed.contains(id) && this->string_filter.IsEmpty() ? SPR_CIRCLE_FOLDED : SPR_CIRCLE_UNFOLDED;
							Dimension dim = GetSpriteSize(sprite);
							DrawSprite(sprite, PAL_NONE, rtl ? text_right - indent - row.fold_width + 1 : text_left + indent, y + (this->ScheduleRowHeight() - dim.height) / 2);
						}
						/* Like the slot list, reserve the fold column even for leaf entries. */
						indent += row.fold_width + WidgetDimensions::scaled.hsep_normal;
						DrawString(text_left + (rtl ? 0 : indent), text_right - (rtl ? indent : 0), y + (this->ScheduleRowHeight() - GetCharacterHeight(FontSize::Normal)) / 2, str, i == this->selected ? TextColour::White : TextColour::Black);
					}
					y += this->ScheduleRowHeight();
				}
				break;
			}
		}
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_OL_TRAIN_SORT_BY:
				return GetString(this->GetVehicleSorterNames()[this->vehgroups.SortType()]);

			case WID_OL_TRAIN_CARGO:
				return GetString(this->GetCargoFilterLabel(this->cargo_filter_criteria));

			case WID_OL_SORT_CRITERIA:
				return GetString(OrderListWindow::sorter_names[this->orders.SortType()]);

			default:
				return this->Window::GetWidgetString(widget, stringid);
		}
	}

	virtual void OnResize() override
	{
		this->schedule_scroll->SetCapacityFromWidget(this, WID_OL_LIST);
		this->vscroll->SetCapacityFromWidget(this, WID_OL_TRAINS);
	}

	virtual void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &padding, Dimension &fill, Dimension &resize) override
	{
		switch (widget) {
			case WID_OL_TRAIN_SORT_ORDER:
			case WID_OL_SORT_ORDER: {
				Dimension d = GetStringBoundingBox(this->GetWidget<NWidgetCore>(widget)->GetString());
				d.width += padding.width + Window::SortButtonWidth() * 2; // Doubled since the string is centred and it also looks better.
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_OL_TRAIN_SORT_BY:
				size.width = GetStringListWidth(this->GetVehicleSorterNames()) + padding.width;
				break;

			case WID_OL_TRAIN_CARGO:
				size.width = std::max(size.width, GetDropDownListDimension(this->BuildCargoDropDownList(true)).width + padding.width);
				break;

			case WID_OL_LIST:
			case WID_OL_TRAINS: {
				if (widget == WID_OL_LIST) this->edit_btn_spr_dim = GetSpriteSize(SPR_RENAME);

				/* Start both lists at the same whole-row height. The split footer can round
				 * one pixel shorter than the toolbar at fractional GUI scales. */
				const uint row_height = this->ScheduleRowHeight();
				this->train_height = GetVehicleListHeight(VehicleType::Train, row_height);
				fill.height = resize.height = widget == WID_OL_LIST ? row_height : this->train_height;
				size.height = this->train_height * 3;
				break;
			}

			case WID_OL_SORT_CRITERIA: {
				Dimension d = GetStringListBoundingBox(OrderListWindow::sorter_names);
				d.width += padding.width;
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_OL_TRAIN_COUNT:
			case WID_OL_ALL: {
				/* Same height as a list row, so the bar reads as part of the sidebar. */
				Dimension d = widget == WID_OL_ALL ? GetStringBoundingBox(STR_ORDER_LIST_ALL_SCHEDULES) :
						GetStringBoundingBox(GetString(STR_ORDER_LIST_TRAIN_COUNT, 999999, 999999));
				d.width += padding.width + 2 * WidgetDimensions::scaled.framerect.Horizontal();
				d.height = this->ScheduleRowHeight();
				size = maxdim(size, d);
				break;
			}
		}
	}

	void OnEditboxChanged(WidgetID wid) override
	{
		if (wid == WID_OL_FILTER) {
			this->string_filter.SetFilterTerm(this->orderlist_editbox.text.GetText());
			this->vscroll->SetPosition(0);
			if (this->orders.NeedRebuild()) this->BuildSortOrderList();
			else this->RebuildList();
			this->SetDirty();
		}
	}

	virtual void OnInvalidateData(int data = 0, bool gui_scope = true) override
	{
		if (data != 0 && this->selected >= 0 && this->selected < (int)this->list.size()) {
			if (this->list[this->selected].base() == data) {
				/* Invalidate the selection if the selected order list has been deleted. */
				this->selected = INT_MAX;
			}
		}

		/* Coalesce bursts of command notifications into one rebuild on the GUI
		 * thread. A click also refreshes first, so it never uses deleted rows. */
		this->orders.ForceRebuild();
		this->SetDirty();
	}
};

Listing OrderListWindow::last_sorting = {false, 0};

/** Available order list sorting functions. */
const std::initializer_list<GUIOrderList::SortFunction * const> OrderListWindow::sorter_funcs = {
	&OrderListIDSorter,
	&OrderListNameSorter,
	&OrderListOwnerSorter,
};

/**
 * Callback after creating a new order list; opens the editor for it.
 */
void CcCreateOrderList(const CommandCost &result, [[maybe_unused]] const std::string &name, [[maybe_unused]] OrderListID parent, bool is_group)
{
	if (!result.Succeeded() || is_group) return;

	auto id = result.GetResultData<OrderListID>();
	ShowOrderListEditor(*id);
}

/** Display string for a list name: falls back to a default name when unset. */
std::string GetOrderListDisplayName(const OrderList *ol)
{
	if (ol->GetName().empty()) return GetString(STR_ORDER_LIST_DEFAULT_NAME, ol->index.base() + 1);
	return ol->GetName();
}

/** Show the window to manage player-created order lists. */
void ShowOrderListManager()
{
	if (BringWindowToFrontById(WindowClass::OrderList, 0) != nullptr) return;
	new OrderListWindow(_orderlist_desc);
}
