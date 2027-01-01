/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file order_gui.cpp GUI related to orders. */

#include "stdafx.h"
#include "underground_rail.h"
#include "underground_road.h"
#include "command_func.h"
#include "viewport_func.h"
#include "depot_map.h"
#include "roadveh.h"
#include "timetable.h"
#include "strings_func.h"
#include "company_func.h"
#include "company_gui.h"
#include "dropdown_type.h"
#include "dropdown_common_type.h"
#include "dropdown_func.h"
#include "textbuf_gui.h"
#include "string_func.h"
#include "tilehighlight_func.h"
#include "network/network.h"
#include "station_base.h"
#include "bridge_map.h"
#include "depot_base.h"
#include "buried_rail_depot.h"
#include "external_city.h"
#include "depot_map.h"
#include "roadveh_transport.h"
#include "industry.h"
#include "waypoint_base.h"
#include "waypoint_func.h"
#include "core/geometry_func.hpp"
#include "infrastructure_func.h"
#include "hotkeys.h"
#include "aircraft.h"
#include "aircraft_cmd.h"
#include "pbs_air.h"
#include "train.h"
#include "train_cmd.h"
#include "vehicle_gui.h"
#include "gui.h"
#include "date_func.h"
#include "engine_func.h"
#include "vehicle_func.h"
#include "vehiclelist.h"
#include "error.h"
#include "tracerestrict.h"
#include "tracerestrict_cmd.h"
#include "scope.h"
#include "zoom_func.h"
#include "order_cmd.h"
#include "timetable_cmd.h"
#include "orderlist_edit.h"
#include "schedule_group_gui.h"
#include "company_base.h"
#include "toolbar_gui.h"
#include "group_cmd.h"
#include "group.h"
#include "core/backup_type.hpp"
#include "core/string_consumer.hpp"
#include "fios.h"
#include "time_type.h"

#include "widgets/order_widget.h"

#include "gfx_func.h"
#include "window_func.h"
#include "querystring_gui.h"
#include "stringfilter_type.h"
#include "table/strings.h"
#include "table/control_codes.h"
#include "core/utf8.hpp"

#include "safeguards.h"

static std::string GetScheduleGroupArrow(bool collapsed)
{
	const auto [glyph, length] = EncodeUtf8(collapsed ? (_current_text_dir == TD_RTL ? SCC_LEFT_ARROW : SCC_RIGHT_ARROW) : SCC_DOWN_ARROW);
	return std::string(glyph, length);
}

/** The attached dropdown shows groups expanded and includes the arrow in the label. */
static std::string GetScheduleChoiceName(const OrderList &ol)
{
	std::string name = GetOrderListDisplayName(&ol);
	if (!ol.IsScheduleGroup()) return name;
	return GetScheduleGroupArrow(false) + " " + name;
}

enum CargoTypeOrdersWindowVariant {
	CTOWV_LOAD   = 0,
	CTOWV_UNLOAD = 1,
};

/** Cargo type orders strings for load dropdowns. */
static const StringID _cargo_type_load_order_dropdown[] = {
	STR_ORDER_DROP_LOAD_IF_POSSIBLE,      // OrderLoadType::LoadIfPossible
	STR_EMPTY,
	STR_CARGO_TYPE_ORDERS_DROP_FULL_LOAD, // OrderLoadType::FullLoad
	STR_EMPTY,
	STR_ORDER_DROP_NO_LOADING,            // OrderLoadType::NoLoad
};
static const uint32_t _cargo_type_load_order_dropdown_hidden_mask = 0xA; // 01010

/** Cargo type orders strings for unload dropdowns. */
static const StringID _cargo_type_unload_order_dropdown[] = {
	STR_ORDER_DROP_UNLOAD_IF_ACCEPTED, // OrderUnloadType::UnloadIfPossible
	STR_ORDER_DROP_UNLOAD,             // OrderUnloadType::Unload
	STR_ORDER_DROP_TRANSFER,           // OrderUnloadType::Transfer
	STR_EMPTY,
	STR_ORDER_DROP_NO_UNLOADING,       // OrderUnloadType::NoUnload
};
static const uint32_t _cargo_type_unload_order_dropdown_hidden_mask = 0x8; // 01000

DropDownList GetSlotDropDownList(Owner owner, TraceRestrictSlotID slot_id, int &selected, VehicleType vehtype, bool show_other_types);
DropDownList GetSlotGroupDropDownList(Owner owner, TraceRestrictSlotGroupID slot_group_id, int &selected, VehicleType vehtype);
DropDownList GetGroupDropDownList(Owner owner, GroupID group_id, int &selected, bool include_default = true, VehicleType vehtype = VehicleType::Train);
DropDownList GetCounterDropDownList(Owner owner, TraceRestrictCounterID ctr_id, int &selected);

StringID GetSlotGroupWarning(TraceRestrictSlotGroupID slot_group, Owner owner);

static bool ModifyOrder(const Vehicle *v, VehicleOrderID order_id, ModifyOrderFlags mof, uint16_t data, bool error_msg = true)
{
	return Command<Commands::ModifyOrder>::Post(error_msg ? STR_ERROR_CAN_T_MODIFY_THIS_ORDER : (StringID)0, v->tile, OrderTargetType::Vehicle, v->index.base(), order_id, mof, data, {}, {});
}

struct CargoTypeOrdersWindow : public Window {
private:
	CargoTypeOrdersWindowVariant variant;

	const Vehicle *vehicle = nullptr;               ///< Vehicle owning the orders being displayed and manipulated.
	VehicleOrderID order_id = INVALID_VEH_ORDER_ID; ///< Index of the order concerned by this window.

	VehicleOrderID order_count = 0;                 ///< Count of the orders of the vehicle owning this window
	const Order *order = nullptr;                   ///< Order pointer at construction time;

	static const uint8_t CARGO_ICON_WIDTH  = 12;
	static const uint8_t CARGO_ICON_HEIGHT =  8;

	std::span<const StringID> cargo_type_order_dropdown{}; ///< Strings used to populate order dropdowns.
	uint32_t cargo_type_order_dropdown_hmask = 0;          ///< Hidden mask for order dropdowns.

	uint max_cargo_name_width = 0;     ///< Greatest width of cargo names.
	uint max_cargo_dropdown_width = 0; ///< Greatest width of order names.

	uint set_to_all_dropdown_sel = 0;  ///< Selected entry for the 'set to all' dropdown

	/**
	 * Initialize \c max_cargo_name_width and \c max_cargo_dropdown_width.
	 * @post \c max_cargo_name_width
	 * @post \c max_cargo_dropdown_width
	 */
	void InitMaxWidgetWidth()
	{
		this->max_cargo_name_width = 0;
		for (int i = 0; i < (int)_sorted_standard_cargo_specs.size(); i++) {
			this->max_cargo_name_width = std::max(this->max_cargo_name_width, GetStringBoundingBox(GetString(_sorted_cargo_specs[i]->name)).width);
		}
		this->max_cargo_dropdown_width = 0;
		for (StringID str : this->cargo_type_order_dropdown) {
			this->max_cargo_dropdown_width = std::max(this->max_cargo_dropdown_width, GetStringBoundingBox(GetString(str)).width);
		}
	}

	/** Populate the selected entry of order dropdowns. */
	void InitDropdownSelectedTypes()
	{
		StringID tooltip = STR_CARGO_TYPE_LOAD_ORDERS_DROP_TOOLTIP + this->variant;
		const Order *order = this->vehicle->GetOrder(this->order_id);
		for (int i = 0; i < (int)_sorted_standard_cargo_specs.size(); i++) {
			const CargoSpec *cs = _sorted_cargo_specs[i];
			const CargoType cargo_id = cs->Index();
			uint8_t order_type = (this->variant == CTOWV_LOAD) ? (uint8_t) order->GetCargoLoadTypeRaw(cargo_id) : (uint8_t) order->GetCargoUnloadTypeRaw(cargo_id);
			this->GetWidget<NWidgetCore>(WID_CTO_CARGO_DROPDOWN_FIRST + i)->SetStringTip(this->cargo_type_order_dropdown[order_type], tooltip);
		}
		this->GetWidget<NWidgetCore>(WID_CTO_SET_TO_ALL_DROPDOWN)->SetString(this->cargo_type_order_dropdown[this->set_to_all_dropdown_sel]);
	}

	/**
	 * Returns the load/unload type of this order for the specified cargo.
	 * @param cargo_id The cargo index for which we want the load/unload type.
	 * @return an OrderLoadType if \c load_variant = true, an OrderUnloadType otherwise.
	 */
	uint8_t GetOrderActionTypeForCargo(CargoType cargo_id)
	{
		const Order *order = this->vehicle->GetOrder(this->order_id);
		return (this->variant == CTOWV_LOAD) ? to_underlying(order->GetCargoLoadTypeRaw(cargo_id)) : to_underlying(order->GetCargoUnloadTypeRaw(cargo_id));
	}

	bool CheckOrderStillValid() const
	{
		if (this->vehicle->GetNumOrders() != this->order_count) return false;
		if (this->vehicle->GetOrder(this->order_id) != this->order) return false;
		return true;
	}

public:
	/**
	 * Instantiate a new CargoTypeOrdersWindow.
	 * @param desc The window description.
	 * @param v The vehicle the order belongs to.
	 * @param order_id Which order to display/edit.
	 * @param variant Which aspect of the order to display/edit: load or unload.
	 * @pre \c v != nullptr
	 */
	CargoTypeOrdersWindow(WindowDesc &desc, const Vehicle *v, VehicleOrderID order_id, CargoTypeOrdersWindowVariant variant) : Window(desc)
	{
		this->variant = variant;
		this->cargo_type_order_dropdown = (this->variant == CTOWV_LOAD) ? _cargo_type_load_order_dropdown : _cargo_type_unload_order_dropdown;
		this->cargo_type_order_dropdown_hmask = (this->variant == CTOWV_LOAD) ? _cargo_type_load_order_dropdown_hidden_mask : _cargo_type_unload_order_dropdown_hidden_mask;
		this->InitMaxWidgetWidth();

		this->vehicle = v;
		this->order_id = order_id;
		this->order_count = v->GetNumOrders();
		this->order = v->GetOrder(order_id);
		if (this->order->IsExternalTripOrder() && variant == CTOWV_UNLOAD) this->cargo_type_order_dropdown_hmask |= (1U << to_underlying(OrderUnloadType::Transfer)) | (1U << to_underlying(OrderUnloadType::Unload));
		this->set_to_all_dropdown_sel = 0;

		this->CreateNestedTree();
		this->GetWidget<NWidgetCore>(WID_CTO_HEADER)->SetStringTip(STR_CARGO_TYPE_ORDERS_LOAD_TITLE + this->variant, STR_NULL);
		this->GetWidget<NWidgetStacked>(WID_CTO_SELECT)->SetDisplayedPlane((_sorted_standard_cargo_specs.size() >= 32) ? 0 : SZSP_NONE);
		this->InitDropdownSelectedTypes();
		this->FinishInitNested(v->index);

		this->owner = v->owner;
	}

	void Close(int data = 0) override
	{
		FocusWindowById(WindowClass::VehicleOrders, this->window_number);
		this->Window::Close();
	}

	virtual void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &padding, Dimension &fill, Dimension &resize) override
	{
		if (widget == WID_CTO_HEADER) {
			size.height = std::max(size.height, (uint) GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.framerect.Vertical());
		} else if (WID_CTO_CARGO_LABEL_FIRST <= widget && widget <= WID_CTO_CARGO_LABEL_LAST) {
			size.width  = std::max(size.width, WidgetDimensions::scaled.framerect.left + this->CARGO_ICON_WIDTH + WidgetDimensions::scaled.framerect.Horizontal() + this->max_cargo_name_width + padding.width);
			size.height = std::max(size.height, (uint) GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.framerect.Vertical());
		} else if ((WID_CTO_CARGO_DROPDOWN_FIRST <= widget && widget <= WID_CTO_CARGO_DROPDOWN_LAST) || widget == WID_CTO_SET_TO_ALL_DROPDOWN) {
			size.width  = std::max(size.width, WidgetDimensions::scaled.dropdowntext.Horizontal() + this->max_cargo_dropdown_width + NWidgetLeaf::GetDropdownBoxDimension().width);
			size.height = std::max(size.height, (uint) WidgetDimensions::scaled.dropdowntext.Vertical() + GetCharacterHeight(FontSize::Normal));
		} else if (widget == WID_CTO_SET_TO_ALL_LABEL) {
			size.width = std::max(size.width, this->max_cargo_name_width + WidgetDimensions::scaled.framerect.right + padding.width);
			size.height = std::max(size.height, (uint) GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.framerect.Vertical());
		}
	}

	virtual void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (WID_CTO_CARGO_LABEL_FIRST <= widget && widget <= WID_CTO_CARGO_LABEL_LAST) {
			Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
			const CargoSpec *cs = _sorted_cargo_specs[widget - WID_CTO_CARGO_LABEL_FIRST];
			bool rtl = (_current_text_dir == TD_RTL);

			/* Draw cargo icon. */
			int rect_left   = rtl ? ir.right - this->CARGO_ICON_WIDTH : ir.left;
			int rect_right  = rect_left + this->CARGO_ICON_WIDTH;
			int rect_top    = ir.top + ((ir.bottom - ir.top) - this->CARGO_ICON_HEIGHT) / 2;
			int rect_bottom = rect_top + this->CARGO_ICON_HEIGHT;
			GfxFillRect(rect_left, rect_top, rect_right, rect_bottom, PC_BLACK);
			GfxFillRect(rect_left + 1, rect_top + 1, rect_right - 1, rect_bottom - 1, cs->legend_colour);

			/* Draw cargo name */
			int text_left  = rtl ? ir.left : rect_right + WidgetDimensions::scaled.framerect.left;
			int text_right = rtl ? rect_left - WidgetDimensions::scaled.framerect.left : ir.right;
			int text_top   = ir.top;
			DrawString(text_left, text_right, text_top, GetString(cs->name), TextColour::Black);
		}
	}

	virtual void OnClick(Point pt, WidgetID widget, int click_count) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		if (widget == WID_CTO_CLOSEBTN) {
			this->Close();
		} else if (WID_CTO_CARGO_DROPDOWN_FIRST <= widget && widget <= WID_CTO_CARGO_DROPDOWN_LAST) {
			const CargoSpec *cs = _sorted_cargo_specs[widget - WID_CTO_CARGO_DROPDOWN_FIRST];
			const CargoType cargo_id = cs->Index();

			ShowDropDownMenu(this, this->cargo_type_order_dropdown, this->GetOrderActionTypeForCargo(cargo_id), widget, 0, this->cargo_type_order_dropdown_hmask);
		} else if (widget == WID_CTO_SET_TO_ALL_DROPDOWN) {
			ShowDropDownMenu(this, this->cargo_type_order_dropdown, this->set_to_all_dropdown_sel, widget, 0, this->cargo_type_order_dropdown_hmask);
		}
	}

	virtual void OnDropdownSelect(WidgetID widget, int action_type, int) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		ModifyOrderFlags mof = (this->variant == CTOWV_LOAD) ? MOF_CARGO_TYPE_LOAD : MOF_CARGO_TYPE_UNLOAD;
		if (WID_CTO_CARGO_DROPDOWN_FIRST <= widget && widget <= WID_CTO_CARGO_DROPDOWN_LAST) {
			const CargoSpec *cs = _sorted_cargo_specs[widget - WID_CTO_CARGO_DROPDOWN_FIRST];
			const CargoType cargo_id = cs->Index();
			uint8_t order_action_type = this->GetOrderActionTypeForCargo(cargo_id);

			if (action_type == order_action_type) return;

			Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->vehicle->tile, OrderTargetType::Vehicle, this->vehicle->index.base(), this->order_id, mof, action_type, cargo_id, {});

			this->GetWidget<NWidgetCore>(widget)->SetStringTip(this->cargo_type_order_dropdown[this->GetOrderActionTypeForCargo(cargo_id)], STR_CARGO_TYPE_LOAD_ORDERS_DROP_TOOLTIP + this->variant);
			this->SetWidgetDirty(widget);
		} else if (widget == WID_CTO_SET_TO_ALL_DROPDOWN) {
			Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->vehicle->tile, OrderTargetType::Vehicle, this->vehicle->index.base(), this->order_id, mof, action_type, INVALID_CARGO, {});

			for (int i = 0; i < (int)_sorted_standard_cargo_specs.size(); i++) {
				const CargoSpec *cs = _sorted_cargo_specs[i];
				const CargoType cargo_id = cs->Index();
				if (action_type != this->GetOrderActionTypeForCargo(cargo_id)) {
					this->GetWidget<NWidgetCore>(i + WID_CTO_CARGO_DROPDOWN_FIRST)->SetStringTip(this->cargo_type_order_dropdown[this->GetOrderActionTypeForCargo(cargo_id)], STR_CARGO_TYPE_LOAD_ORDERS_DROP_TOOLTIP + this->variant);
					this->SetWidgetDirty(i + WID_CTO_CARGO_DROPDOWN_FIRST);
				}
			}

			if (action_type != (int) this->set_to_all_dropdown_sel) {
				this->set_to_all_dropdown_sel = action_type;
				this->GetWidget<NWidgetCore>(widget)->SetString(this->cargo_type_order_dropdown[this->set_to_all_dropdown_sel]);
				this->SetWidgetDirty(widget);
			}
		}
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (!this->CheckOrderStillValid()) {
			return {};
		}
		if (widget == WID_CTO_CAPTION) {
			if (this->vehicle->GetOrder(this->order_id)->IsExternalTripOrder()) return GetString(this->variant == CTOWV_LOAD ? STR_EXTERNAL_CARGO_LOAD_CAPTION : STR_EXTERNAL_CARGO_UNLOAD_CAPTION);
			return GetString(STR_CARGO_TYPE_ORDERS_LOAD_CAPTION + this->variant,
					this->vehicle->index, this->order_id + 1, this->vehicle->GetOrder(this->order_id)->GetDestination());
		}
		return this->Window::GetWidgetString(widget, stringid);
	}

	/**
	 * Some data on this window has become invalid.
	 * @param data Information about the changed data.
	 * @param gui_scope Whether the call is done from GUI scope. You may not do everything when not in GUI scope. See #InvalidateWindowData() for details.
	 */
	virtual void OnInvalidateData(int data = 0, bool gui_scope = true) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		if (gui_scope) {
			this->InitDropdownSelectedTypes();
			this->SetDirty();
		}
	}
};

/**
 * Make a list of panel for each available cargo type.
 * Each panel contains a label to display the cargo name.
 * @return A vertical container of cargo type orders rows.
 * @post \c *biggest_index contains the largest used index in the tree.
 */
static std::unique_ptr<NWidgetBase> MakeCargoTypeOrdersRows(bool right)
{
	std::unique_ptr<NWidgetVertical> ver = std::make_unique<NWidgetVertical>();

	const bool dual_column = (_sorted_standard_cargo_specs.size() >= 32);
	if (right && !dual_column) return ver;

	const uint second_column_start = static_cast<uint>(dual_column ? (_sorted_standard_cargo_specs.size() + 1) / 2 : _sorted_standard_cargo_specs.size());
	const uint start = (right ? second_column_start : 0);
	const uint end = (right ? static_cast<uint>(_sorted_standard_cargo_specs.size()) : second_column_start);

	for (uint i = start; i < end; i++) {
		/* Cargo row */
		std::unique_ptr<NWidgetBackground> panel = std::make_unique<NWidgetBackground>(WWT_PANEL, Colours::Grey, WID_CTO_CARGO_ROW_FIRST + i);
		std::unique_ptr<NWidgetHorizontal> horiz = std::make_unique<NWidgetHorizontal>();

		/* Cargo label */
		std::unique_ptr<NWidgetBackground> label = std::make_unique<NWidgetBackground>(WWT_PANEL, Colours::Grey, WID_CTO_CARGO_LABEL_FIRST + i);
		label->SetFill(1, 0);
		label->SetResize(1, 0);
		horiz->Add(std::move(label));

		/* Orders dropdown */
		std::unique_ptr<NWidgetLeaf> dropdown = std::make_unique<NWidgetLeaf>(WWT_DROPDOWN, Colours::Grey, WID_CTO_CARGO_DROPDOWN_FIRST + i, WidgetData{}, STR_EMPTY);
		dropdown->SetFill(1, 0);
		dropdown->SetResize(1, 0);
		horiz->Add(std::move(dropdown));

		panel->Add(std::move(horiz));
		ver->Add(std::move(panel));
	}

	return ver;
}

static std::unique_ptr<NWidgetBase> MakeCargoTypeOrdersRowsLeft()
{
	return MakeCargoTypeOrdersRows(false);
}

static std::unique_ptr<NWidgetBase> MakeCargoTypeOrdersRowsRight()
{
	return MakeCargoTypeOrdersRows(true);
}

/** Widgets definition of CargoTypeOrdersWindow. */
static constexpr NWidgetPart _nested_cargo_type_orders_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_CTO_CAPTION), SetToolTip(STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(WWT_LABEL, Colours::Invalid, WID_CTO_HEADER), SetFill(1, 0), SetResize(1, 0), SetToolTip(STR_NULL),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(NWID_HORIZONTAL),
			NWidgetFunction(MakeCargoTypeOrdersRowsLeft),
			NWidget(NWID_SELECTION, Colours::Grey, WID_CTO_SELECT),
				NWidgetFunction(MakeCargoTypeOrdersRowsRight),
			EndContainer(),
		EndContainer(),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(1, 4), SetFill(1, 0), SetResize(1, 0), EndContainer(), // SPACER
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CTO_SET_TO_ALL_LABEL), SetPadding(0, 0, 0, 12 + WidgetDimensions::unscaled.framerect.Horizontal()), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_CARGO_TYPE_ORDERS_SET_TO_ALL_LABEL, STR_CARGO_TYPE_ORDERS_SET_TO_ALL_TOOLTIP),
		EndContainer(),
		NWidget(WWT_DROPDOWN, Colours::Grey, WID_CTO_SET_TO_ALL_DROPDOWN), SetFill(1, 0), SetResize(1, 0), SetToolTip(STR_CARGO_TYPE_ORDERS_SET_TO_ALL_TOOLTIP),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_CTO_CLOSEBTN), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_CARGO_TYPE_ORDERS_CLOSE_BUTTON, STR_TOOLTIP_CLOSE_WINDOW),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

/** Window description for the 'load' variant of CargoTypeOrdersWindow. */
static WindowDesc _cargo_type_load_orders_widgets (__FILE__, __LINE__,
	WindowPosition::Automatic, nullptr, 195, 186,
	WindowClass::VehicleCargoTypeLoadOrders, WindowClass::VehicleOrders,
	WindowDefaultFlag::Construction,
	_nested_cargo_type_orders_widgets
);

/** Window description for the 'unload' variant of CargoTypeOrdersWindow. */
static WindowDesc _cargo_type_unload_orders_widgets (__FILE__, __LINE__,
	WindowPosition::Automatic, nullptr, 195, 186,
	WindowClass::VehicleCargoTypeUnloadOrders, WindowClass::VehicleOrders,
	WindowDefaultFlag::Construction,
	_nested_cargo_type_orders_widgets
);

/**
 * Show the CargoTypeOrdersWindow for an order.
 * @param v The vehicle the order belongs to.
 * @param parent The parent window.
 * @param order_id Which order to display/edit.
 * @param variant Which aspect of the order to display/edit: load or unload.
 * @pre \c v != nullptr
 */
void ShowCargoTypeOrdersWindow(const Vehicle *v, Window *parent, VehicleOrderID order_id, CargoTypeOrdersWindowVariant variant)
{
	if (v == nullptr) return; // standalone order lists do not support per-cargo order editing
	WindowDesc &desc = (variant == CTOWV_LOAD) ? _cargo_type_load_orders_widgets : _cargo_type_unload_orders_widgets;
	CloseWindowById(desc.cls, v->index);
	CargoTypeOrdersWindow *w = new CargoTypeOrdersWindow(desc, v, order_id, variant);
	w->parent = parent;
}




/** Widgets of the #RVTransportWindow (road vehicle transport, RoRo). */
enum RVTransportWidgets : WidgetID {
	WID_RVT_CAPTION,          ///< Caption of the window.
	WID_RVT_LOAD_STATE_LABEL, ///< Label of the candidate load state criterion.
	WID_RVT_LOAD_STATE,       ///< Candidate load state criterion.
	WID_RVT_CARGO_LABEL,      ///< Label of the candidate cargo criterion.
	WID_RVT_CARGO,            ///< Candidate cargo criterion.
	WID_RVT_CARGO_MODE_LABEL, ///< Label of the candidate cargo mode criterion.
	WID_RVT_CARGO_MODE,       ///< Candidate cargo mode criterion (can carry / is carrying).
	WID_RVT_MIN_WAIT_LABEL,   ///< Label of the minimum waiting time criterion.
	WID_RVT_MIN_WAIT,         ///< Minimum waiting time criterion.
	WID_RVT_SLOT_LABEL,       ///< Label of the trace restrict slot criterion.
	WID_RVT_SLOT,             ///< Trace restrict slot criterion.
	WID_RVT_SLOT_VTYPE_PREV,  ///< Switch the slot dropdown to the previous vehicle type.
	WID_RVT_SLOT_VTYPE,       ///< Vehicle type whose slots the slot dropdown shows.
	WID_RVT_SLOT_VTYPE_NEXT,  ///< Switch the slot dropdown to the next vehicle type.
	WID_RVT_SLOT_GROUP_LABEL, ///< Label of the trace restrict slot group criterion.
	WID_RVT_SLOT_GROUP,       ///< Trace restrict slot group criterion.
	WID_RVT_SLOT_GROUP_VTYPE_PREV, ///< Switch the slot group dropdown to the previous vehicle type.
	WID_RVT_SLOT_GROUP_VTYPE, ///< Vehicle type whose slot groups the slot group dropdown shows.
	WID_RVT_SLOT_GROUP_VTYPE_NEXT, ///< Switch the slot group dropdown to the next vehicle type.
	WID_RVT_GROUP_LABEL,      ///< Label of the vehicle group criterion.
	WID_RVT_GROUP,            ///< Vehicle group criterion.
	WID_RVT_GROUP_VTYPE_PREV, ///< Switch the vehicle group dropdown to the previous vehicle type.
	WID_RVT_GROUP_VTYPE,      ///< Vehicle type whose vehicle groups the group dropdown shows.
	WID_RVT_GROUP_VTYPE_NEXT, ///< Switch the vehicle group dropdown to the next vehicle type.
	WID_RVT_MAX_LABEL,        ///< Label of the per-visit load limit.
	WID_RVT_MAX,              ///< Per-visit load limit (how many road vehicles are taken at once).
	WID_RVT_CLOSE,            ///< Close button.
};

/** Values used by the dropdowns of the road vehicle transport window. */
static const int RVTC_CARGO_ANY = 0xFF;         ///< "Any cargo" entry of the cargo dropdown.
static const int RVTC_CARGO_MODE_ANY = 2;        ///< Cargo criterion: unrestricted (entry of the cargo mode dropdown).
static const int RVTC_CARGO_MODE_CAN_CARRY = 0; ///< Cargo criterion: the candidate must be able to carry the cargo.
static const int RVTC_CARGO_MODE_CARRYING = 1;  ///< Cargo criterion: the candidate must currently carry the cargo.

/** Value of the "any" entry of the trace restrict slot criterion. The slot list itself is built with
 * trace restrict slot ids, which start at 0, so this needs a value no slot id can have. */
static const int RVTC_SLOT_ANY = 0xFFFE;

/** Value of the "any" entry of the trace restrict slot group criterion (valid slot group ids are
 * below 0xFFF0, so no slot group id can have this value). */
static const int RVTC_SLOT_GROUP_ANY = 0xFFFF;

/** Value of the "any" entry of the vehicle group criterion (the group pool is limited to 64000
 * entries, so no group id can have this value). */
static const int RVTC_GROUP_ANY = 0xFFFF;

/** Waiting times which the "minimum waiting time" criterion offers (in days). */
static const uint16_t _rv_transport_min_wait_presets[] = { 0, 1, 2, 5, 10, 30, 60 };

	/** Numbers of road vehicles the per-visit load limit offers (0 = no limit). */
	static const uint8_t _rv_transport_max_presets[] = { 0, 1, 2, 3, 5, 10 };

/** Vehicle types the trace restrict slot selector cycles through. */
static const VehicleType _rv_transport_slot_types[] = { VehicleType::Road, VehicleType::Train };

/**
 * Complete text of the load state criterion for a button: a widget string can only be a plain
 * StringID (it cannot carry a parameter), so every value has a string of its own.
 */
static StringID RVTransportLoadStateCriterionText(uint8_t state)
{
	if (state == RVTLS_EMPTY) return STR_RV_TRANSPORT_CRITERIA_LOAD_STATE_EMPTY;
	if (state == RVTLS_FULL) return STR_RV_TRANSPORT_CRITERIA_LOAD_STATE_FULL;
	return STR_RV_TRANSPORT_CRITERIA_LOAD_STATE_ANY;
}

/** Complete text of the minimum waiting time criterion for a button (one string per preset). */
static StringID RVTransportMinWaitCriterionText(uint16_t days)
{
	switch (days) {
		case 0:  return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_NONE;
		case 1:  return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_1;
		case 2:  return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_2;
		case 5:  return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_5;
		case 10: return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_10;
		case 30: return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_30;
		case 60: return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_60;
		default: return STR_RV_TRANSPORT_CRITERIA_MIN_WAIT_CUSTOM; // a value set from the console, not a preset
	}
}

/**
 * Complete text of the per-visit load limit button. As with the other criteria, a widget string cannot
 * carry a parameter, so the presets have strings of their own and everything else is "custom".
 */
static StringID RVTransportMaxLoadText(uint8_t max_load)
{
	switch (max_load) {
		case 0:  return STR_RV_TRANSPORT_CRITERIA_MAX_ANY;
		case 1:  return STR_RV_TRANSPORT_CRITERIA_MAX_1;
		case 2:  return STR_RV_TRANSPORT_CRITERIA_MAX_2;
		case 3:  return STR_RV_TRANSPORT_CRITERIA_MAX_3;
		case 5:  return STR_RV_TRANSPORT_CRITERIA_MAX_5;
		case 10: return STR_RV_TRANSPORT_CRITERIA_MAX_10;
		default: return STR_RV_TRANSPORT_CRITERIA_MAX_CUSTOM;
	}
}

/**
 * The content a criteria window edits: either a vehicle's order list or a standalone (player
 * created) order list. Both order editing windows in this file work on either, so the target
 * abstracted here is what their order access, their commands and their owner/type lookups go through.
 */
struct OrderCriteriaTarget {
	const Vehicle *vehicle = nullptr;              ///< Vehicle whose orders are edited, or nullptr for a standalone list.
	OrderListID list_id = OrderListID::Invalid();  ///< Standalone order list, when there is no vehicle.
	Owner owner = OWNER_NONE;                      ///< Owner whose slots/groups the criteria dropdowns show.
	VehicleType ref_type = VehicleType::Train;     ///< Vehicle type whose slots/groups the criteria dropdowns show.
	WindowClass parent_class = WindowClass::VehicleOrders; ///< Class of the order window the criteria window was opened from.
	WindowNumber window_number = 0;                ///< Window number of that order window.

	bool IsList() const { return this->vehicle == nullptr; }

	const Order *GetOrder(VehicleOrderID i) const
	{
		return this->IsList() ? OrderList::Get(this->list_id)->GetOrderAt(i) : this->vehicle->GetOrder(i);
	}

	uint GetNumOrders() const
	{
		return this->IsList() ? (uint)OrderList::Get(this->list_id)->GetNumOrders() : (uint)this->vehicle->GetNumOrders();
	}

	OrderTargetType TargetKind() const { return this->IsList() ? OrderTargetType::OrderList : OrderTargetType::Vehicle; }
	uint32_t TargetId() const { return this->IsList() ? this->list_id.base() : this->vehicle->index.base(); }
	TileIndex CmdTile() const { return this->IsList() ? TileIndex{} : this->vehicle->tile; } // TileIndex{} == 0 passes the command tile gate for tile-less commands
};

/**
 * Window with every road vehicle transport (RoRo) setting of one station order: whether road
 * vehicles are loaded here (or unloaded here, for a road vehicle itself), whether the carrier waits
 * for them, and which road vehicles are taken (load state, cargo, minimum waiting time, declared
 * destination). The order window only has one entry which opens this window.
 */
class RVTransportWindow : public Window {
private:
	OrderCriteriaTarget target; ///< Vehicle or standalone order list whose order is edited.
	VehicleOrderID order_id;    ///< Order which is being edited.
	const Order *order;         ///< The order itself (used to check the window is still valid).
	uint order_count;           ///< Number of orders the target had when the window was opened.

	/**
	 * Snapshot of the settings which are shown, so that the buttons and dropdowns can be refreshed
	 * when the order changes. The order commands are executed asynchronously, and they do not
	 * invalidate this window, so the state is polled instead of relying on an invalidation.
	 */
	struct SettingsSnapshot {
		uint8_t flags = 0;
		uint8_t load_state = 0;
		uint8_t cargo_mode = 0;
		uint8_t cargo = 0;
		uint16_t min_wait = 0;
		uint16_t slot = 0;
		uint16_t slot_group = 0;
		uint16_t group = 0;
		uint8_t max_load = 0;

		bool operator==(const SettingsSnapshot &other) const
		{
			return this->flags == other.flags && this->load_state == other.load_state && this->cargo_mode == other.cargo_mode &&
					this->cargo == other.cargo && this->min_wait == other.min_wait && this->slot == other.slot &&
					this->slot_group == other.slot_group && this->group == other.group &&
					this->max_load == other.max_load;
		}
	};

	SettingsSnapshot last_settings{}; ///< Settings the widgets currently show.

	VehicleType slot_veh_type = VehicleType::Road;       ///< Vehicle type whose slots the slot dropdown shows (train / road vehicle).
	VehicleType slot_group_veh_type = VehicleType::Road; ///< Vehicle type whose slot groups the slot group dropdown shows (train / road vehicle).
	VehicleType group_veh_type = VehicleType::Road;      ///< Vehicle type whose vehicle groups the group dropdown shows (train / road vehicle).

	/** Cycle a criterion dropdown's vehicle type by the given step (either direction wraps). */
	void CycleCriterionVehType(VehicleType &cur, ModifyOrderFlags clear_mof, int step)
	{
		const size_t count = lengthof(_rv_transport_slot_types);
		size_t i = 0;
		for (; i < count; ++i) {
			if (_rv_transport_slot_types[i] == cur) break;
		}
		const VehicleType new_type = _rv_transport_slot_types[(i + count + step % (int)count) % count];
		if (new_type == cur) return;
		cur = new_type;
		/* The selected value belongs to the previous type, so clear the criterion. */
		this->ModifyOrder(clear_mof, uint16_t{0});
		this->UpdateWidgetTexts();
		this->SetDirty();
	}

	/** Cycle the slot dropdown's vehicle type by the given step (either direction wraps). */
	void CycleSlotVehType(int step)
	{
		this->CycleCriterionVehType(this->slot_veh_type, MOF_RV_SLOT, step);
	}

	/** Cycle the slot group dropdown's vehicle type by the given step (either direction wraps). */
	void CycleSlotGroupVehType(int step)
	{
		this->CycleCriterionVehType(this->slot_group_veh_type, MOF_RV_SLOT_GROUP, step);
	}

	/** Cycle the vehicle group dropdown's vehicle type by the given step (either direction wraps). */
	void CycleGroupVehType(int step)
	{
		this->CycleCriterionVehType(this->group_veh_type, MOF_RV_GROUP, step);
	}

	/** Derive the slot dropdown's vehicle type from the order's currently selected slot. */
	void UpdateSlotVehTypeFromOrder()
	{
		const uint16_t slot_raw = this->order->GetRVTransportSlot();
		if (slot_raw != 0) {
			const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{static_cast<uint16_t>(slot_raw - 1)});
			if (slot != nullptr) this->slot_veh_type = slot->vehicle_type;
		}
		const uint16_t sg_raw = this->order->GetRVTransportSlotGroup();
		if (sg_raw != 0) {
			const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(TraceRestrictSlotGroupID{static_cast<uint16_t>(sg_raw - 1)});
			if (sg != nullptr) this->slot_group_veh_type = sg->vehicle_type;
		}
		const uint16_t grp_raw = this->order->GetRVTransportGroup();
		if (grp_raw != 0) {
			const Group *g = Group::GetIfValid(GroupID{static_cast<uint16_t>(grp_raw - 1)});
			if (g != nullptr) this->group_veh_type = g->vehicle_type;
		}
	}

	/** Read the settings which the widgets should show. */
	SettingsSnapshot GetSettings() const
	{
		SettingsSnapshot s;
		s.flags = this->order->GetRVTransportFlags();
		s.load_state = this->order->GetRVTransportLoadState();
		s.cargo_mode = this->order->GetRVTransportCargoMode();
		s.cargo = this->order->GetRVTransportCargo();
		s.min_wait = this->order->GetRVTransportMinWait();
		s.slot = this->order->GetRVTransportSlot();
		s.slot_group = this->order->GetRVTransportSlotGroup();
		s.group = this->order->GetRVTransportGroup();
		s.max_load = this->order->GetRVTransportMax();
		return s;
	}

	/** Show the current settings on the buttons and dropdowns. */
	void UpdateWidgetTexts()
	{
		/* The window only contains the selection criteria; the load/unload toggles live in the
		 * order window's load/unload dropdowns now. */
		this->GetWidget<NWidgetCore>(WID_RVT_LOAD_STATE)->SetString(RVTransportLoadStateCriterionText(this->order->GetRVTransportLoadState()));

		const uint8_t cargo_mode = this->order->GetRVTransportCargoMode();
		const CargoType cargo = static_cast<CargoType>(this->order->GetRVTransportCargo());
		if (cargo_mode == RVTC_ANY || !IsValidCargoType(cargo)) {
			this->GetWidget<NWidgetCore>(WID_RVT_CARGO)->SetString(STR_ORDER_RV_LOAD_STATE_ANY);
		} else {
			this->GetWidget<NWidgetCore>(WID_RVT_CARGO)->SetString(CargoSpec::Get(cargo)->name);
		}
		/* The cargo mode dropdown names the current restriction, or "any" when there is none. */
		this->GetWidget<NWidgetCore>(WID_RVT_CARGO_MODE)->SetString(cargo_mode == RVTC_ANY ? STR_ORDER_RV_LOAD_STATE_ANY :
				(cargo_mode == RVTC_CAN_CARRY ? STR_RV_TRANSPORT_CRITERIA_CAN_CARRY : STR_RV_TRANSPORT_CRITERIA_IS_CARRYING));

		this->GetWidget<NWidgetCore>(WID_RVT_MIN_WAIT)->SetString(RVTransportMinWaitCriterionText(this->order->GetRVTransportMinWait()));

		/* Trace restrict slot ("路签"): the road vehicle must be an occupant of that slot. */
		const uint16_t slot_raw = this->order->GetRVTransportSlot();
		if (slot_raw == 0) {
			this->GetWidget<NWidgetCore>(WID_RVT_SLOT)->SetString(STR_ORDER_RV_LOAD_STATE_ANY);
		} else {
			const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{static_cast<uint16_t>(slot_raw - 1)});
			/* A widget string cannot carry a parameter, so a deleted slot is shown as "any" as well. */
			this->GetWidget<NWidgetCore>(WID_RVT_SLOT)->SetString((slot != nullptr) ? STR_RV_TRANSPORT_CRITERIA_SLOT_SET : STR_ORDER_RV_LOAD_STATE_ANY);
		}
		/* Which vehicle type's slots the slot dropdown shows. */
		this->GetWidget<NWidgetCore>(WID_RVT_SLOT_VTYPE)->SetString(this->slot_veh_type == VehicleType::Train ?
				STR_RV_TRANSPORT_CRITERIA_SLOT_TRAIN : STR_RV_TRANSPORT_CRITERIA_SLOT_ROAD);

		/* Trace restrict slot group ("路签组"): the candidate must hold a slot of that group. */
		const uint16_t sg_raw = this->order->GetRVTransportSlotGroup();
		if (sg_raw == 0) {
			this->GetWidget<NWidgetCore>(WID_RVT_SLOT_GROUP)->SetString(STR_ORDER_COUPLE_ANY_GROUP);
		} else {
			const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(TraceRestrictSlotGroupID{static_cast<uint16_t>(sg_raw - 1)});
			this->GetWidget<NWidgetCore>(WID_RVT_SLOT_GROUP)->SetString((sg != nullptr) ? STR_RV_TRANSPORT_CRITERIA_SLOT_GROUP_SET : STR_ORDER_COUPLE_ANY_GROUP);
		}
		/* Which vehicle type's slot groups the slot group dropdown shows. */
		this->GetWidget<NWidgetCore>(WID_RVT_SLOT_GROUP_VTYPE)->SetString(this->slot_group_veh_type == VehicleType::Train ?
				STR_RV_TRANSPORT_CRITERIA_SLOT_TRAIN : STR_RV_TRANSPORT_CRITERIA_SLOT_ROAD);

		/* Vehicle group ("载具组"): the candidate must belong to that group. */
		const uint16_t grp_raw = this->order->GetRVTransportGroup();
		if (grp_raw == 0) {
			this->GetWidget<NWidgetCore>(WID_RVT_GROUP)->SetString(STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
		} else {
			const Group *g = Group::GetIfValid(GroupID{static_cast<uint16_t>(grp_raw - 1)});
			this->GetWidget<NWidgetCore>(WID_RVT_GROUP)->SetString((g != nullptr) ? STR_RV_TRANSPORT_CRITERIA_GROUP_SET : STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
		}
		/* Which vehicle type's groups the group dropdown shows. */
		this->GetWidget<NWidgetCore>(WID_RVT_GROUP_VTYPE)->SetString(this->group_veh_type == VehicleType::Train ?
				STR_RV_TRANSPORT_CRITERIA_SLOT_TRAIN : STR_RV_TRANSPORT_CRITERIA_SLOT_ROAD);

		this->GetWidget<NWidgetCore>(WID_RVT_MAX)->SetString(RVTransportMaxLoadText(this->order->GetRVTransportMax()));
	}

	/**
	 * Show the name of the selected trace restrict slot on the slot dropdown. The widget string
	 * mechanism is bypassed because the text carries the slot's name as a parameter.
	 */
	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_RVT_SLOT) {
			const uint16_t slot_raw = this->order->GetRVTransportSlot();
			if (slot_raw != 0) {
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{static_cast<uint16_t>(slot_raw - 1)});
				if (slot != nullptr) return slot->name;
			}
			return GetString(STR_ORDER_RV_LOAD_STATE_ANY);
		}
		if (widget == WID_RVT_SLOT_GROUP) {
			const uint16_t sg_raw = this->order->GetRVTransportSlotGroup();
			if (sg_raw != 0) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(TraceRestrictSlotGroupID{static_cast<uint16_t>(sg_raw - 1)});
				if (sg != nullptr) return GetString(STR_TRACE_RESTRICT_SLOT_GROUP_NAME, sg->index.base());
			}
			return GetString(STR_ORDER_COUPLE_ANY_GROUP);
		}
		if (widget == WID_RVT_GROUP) {
			const uint16_t grp_raw = this->order->GetRVTransportGroup();
			if (grp_raw != 0) {
				const Group *g = Group::GetIfValid(GroupID{static_cast<uint16_t>(grp_raw - 1)});
				if (g != nullptr) return GetString(STR_GROUP_NAME, g->index);
			}
			return GetString(STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
		}
		return Window::GetWidgetString(widget, stringid);
	}

	/** Is the edited order still there? */
	bool CheckOrderStillValid() const
	{
		if (this->target.GetNumOrders() != this->order_count) return false;
		return this->target.GetOrder(this->order_id) == this->order;
	}

	/** Apply an order change through the real order modification command. */
	void ModifyOrder(ModifyOrderFlags mof, uint16_t data, CargoType cargo = INVALID_CARGO, std::string text = {})
	{
		if (!this->CheckOrderStillValid()) return;
		Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->target.CmdTile(), this->target.TargetKind(), this->target.TargetId(),
				this->order_id, mof, data, cargo, text);
	}

	/** Currently selected cargo of the cargo criterion, or INVALID_CARGO when the criterion is off. */
	CargoType GetSelectedCargo() const
	{
		if (this->order->GetRVTransportCargoMode() == RVTC_ANY) return INVALID_CARGO;
		const CargoType cargo = static_cast<CargoType>(this->order->GetRVTransportCargo());
		return IsValidCargoType(cargo) ? cargo : INVALID_CARGO;
	}

	/** Build the dropdown which selects the load state criterion. */
	DropDownList BuildLoadStateList() const
	{
		const uint8_t current = this->order->GetRVTransportLoadState();
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == RVTLS_ANY, STR_ORDER_RV_LOAD_STATE_ANY, RVTLS_ANY));
		list.push_back(MakeDropDownListCheckedItem(current == RVTLS_EMPTY, STR_ORDER_RV_LOAD_STATE_EMPTY, RVTLS_EMPTY));
		list.push_back(MakeDropDownListCheckedItem(current == RVTLS_FULL, STR_ORDER_RV_LOAD_STATE_FULL, RVTLS_FULL));
		return list;
	}

	/** Build the dropdown which selects the cargo criterion. */
	DropDownList BuildCargoList() const
	{
		const CargoType current = this->GetSelectedCargo();
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == INVALID_CARGO, STR_ORDER_RV_LOAD_STATE_ANY, RVTC_CARGO_ANY));
		list.push_back(MakeDropDownListDividerItem());
		for (const CargoSpec *cs : _sorted_cargo_specs) {
			list.push_back(MakeDropDownListCheckedItem(current == cs->Index(), cs->name, cs->Index()));
		}
		return list;
	}

	/** Build the dropdown which selects the cargo mode criterion. */
	DropDownList BuildCargoModeList() const
	{
		const uint8_t current = this->order->GetRVTransportCargoMode();
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == RVTC_ANY, STR_ORDER_RV_LOAD_STATE_ANY, RVTC_CARGO_MODE_ANY));
		list.push_back(MakeDropDownListDividerItem());
		list.push_back(MakeDropDownListCheckedItem(current == RVTC_CAN_CARRY, STR_RV_TRANSPORT_CRITERIA_CAN_CARRY, RVTC_CARGO_MODE_CAN_CARRY));
		list.push_back(MakeDropDownListCheckedItem(current == RVTC_IS_CARRYING, STR_RV_TRANSPORT_CRITERIA_IS_CARRYING, RVTC_CARGO_MODE_CARRYING));
		return list;
	}

	/** Build the dropdown which selects the minimum waiting time criterion. */
	DropDownList BuildMinWaitList() const
	{
		const uint16_t current = this->order->GetRVTransportMinWait();
		DropDownList list;
		for (const uint16_t days : _rv_transport_min_wait_presets) {
			std::string text = (days == 0) ? GetString(STR_ORDER_RV_MIN_WAIT_NONE) : GetString(STR_ORDER_RV_MIN_WAIT_DAYS, days);
			list.push_back(MakeDropDownListCheckedItem(current == days, std::move(text), days));
		}
		return list;
	}

	/** Build the dropdown which selects the per-visit load limit (how many road vehicles are taken). */
	DropDownList BuildMaxList() const
	{
		const uint8_t current = this->order->GetRVTransportMax();
		DropDownList list;
		for (const uint8_t max_load : _rv_transport_max_presets) {
			std::string text = (max_load == 0) ? GetString(STR_RV_TRANSPORT_CRITERIA_MAX_ANY) : GetString(STR_RV_TRANSPORT_CRITERIA_MAX_N, max_load);
			list.push_back(MakeDropDownListCheckedItem(current == max_load, std::move(text), max_load));
		}
		return list;
	}

	/**
	 * Build the dropdown which selects the trace restrict slot criterion ("路签").
	 *
	 * This is the list the "try acquire trace restrict slot" order offers: a normal click shows the own
	 * company's road vehicle slots, holding shift also shows the other companies' public ones grouped
	 * per company, and holding control shows the recently used ones. The criterion needs an "any" entry
	 * of its own, which takes the place of the entry which creates a new trace restrict slot - this
	 * window cannot create one.
	 */
	DropDownList BuildSlotList() const
	{
		const uint16_t current = this->order->GetRVTransportSlot();
		const TraceRestrictSlotID slot_id = (current == 0) ? TraceRestrictSlotID{} : TraceRestrictSlotID{static_cast<uint16_t>(current - 1)};

		int selected;
		DropDownList slots = GetSlotDropDownList(this->target.owner, slot_id, selected, this->slot_veh_type, false);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == 0, STR_ORDER_RV_LOAD_STATE_ANY, RVTC_SLOT_ANY));
		for (auto &item : slots) {
			/* Leave out the entry which creates a new trace restrict slot, and the divider which
			 * separates it from the slots: the "any" entry above is in its place. */
			if (item->result == NEW_TRACE_RESTRICT_SLOT_ID.base()) continue;
			if (list.size() == 1 && item->result == -1) continue;
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the trace restrict slot group criterion ("路签组").
	 *
	 * Same list as the "try acquire slot in group" order offers; the criterion needs an "any"
	 * entry of its own. The vehicle type selector decides whether train or road vehicle slot
	 * groups are shown.
	 */
	DropDownList BuildSlotGroupList() const
	{
		const uint16_t current = this->order->GetRVTransportSlotGroup();
		const TraceRestrictSlotGroupID sg_id = (current == 0) ? TraceRestrictSlotGroupID{} : TraceRestrictSlotGroupID{static_cast<uint16_t>(current - 1)};

		int selected;
		DropDownList groups = GetSlotGroupDropDownList(this->target.owner, sg_id, selected, this->slot_group_veh_type);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == 0, STR_ORDER_COUPLE_ANY_GROUP, RVTC_SLOT_GROUP_ANY));
		for (auto &item : groups) {
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the vehicle group criterion ("载具组"). The vehicle type
	 * selector decides whether train or road vehicle groups are shown. */
	DropDownList BuildGroupList() const
	{
		const uint16_t current = this->order->GetRVTransportGroup();
		const GroupID group_id = (current == 0) ? GroupID::Invalid() : GroupID{static_cast<uint16_t>(current - 1)};

		int selected;
		DropDownList groups = GetGroupDropDownList(this->target.owner, group_id, selected, false, this->group_veh_type);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == 0, STR_ORDER_COUPLE_ANY_VEHICLE_GROUP, RVTC_GROUP_ANY));
		for (auto &item : groups) {
			list.push_back(std::move(item));
		}
		return list;
	}

public:
	RVTransportWindow(WindowDesc &desc, const OrderCriteriaTarget &target, VehicleOrderID order_id) : Window(desc)
	{
		this->target = target;
		this->order_id = order_id;
		this->order_count = target.GetNumOrders();
		this->order = target.GetOrder(order_id);

		this->CreateNestedTree();
		/* Show the type of the selected slot (train / road vehicle) on the slot type selector. */
		this->UpdateSlotVehTypeFromOrder();
		/* Set the widget texts before the layout is computed, so that the dropdowns are sized to fit
		 * their current value (there is no fixed minimum width for them). */
		this->UpdateWidgetTexts();
		this->FinishInitNested(target.window_number);
		this->last_settings = this->GetSettings();
		this->owner = target.owner;
	}

	/**
	 * Refresh the widgets when the order changed. The order commands run asynchronously and do not
	 * invalidate this window, and the game may well be paused while the player edits, so this polls
	 * from the realtime tick (which runs regardless of the pause state).
	 */
	void OnRealtimeTick([[maybe_unused]] uint delta_ms) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		this->order = this->target.GetOrder(this->order_id);
		const SettingsSnapshot current = this->GetSettings();
		if (!(current == this->last_settings)) {
			this->last_settings = current;
			this->UpdateWidgetTexts();
			/* Re-run the layout so the dropdowns fit the (possibly longer) new value. */
			this->ReInit();
			this->SetDirty();
		}
	}

	void Close(int data = 0) override
	{
		FocusWindowById(this->target.parent_class, this->target.window_number);
		this->Window::Close();
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}

		switch (widget) {

			/* A dropdown widget has to open its list itself. */
			case WID_RVT_LOAD_STATE:
				ShowDropDownList(this, this->BuildLoadStateList(), -1, WID_RVT_LOAD_STATE, 0);
				return;
			case WID_RVT_CARGO:
				ShowDropDownList(this, this->BuildCargoList(), -1, WID_RVT_CARGO, 0);
				return;
			case WID_RVT_CARGO_MODE:
				ShowDropDownList(this, this->BuildCargoModeList(), -1, WID_RVT_CARGO_MODE, 0);
				return;
			case WID_RVT_MIN_WAIT:
				ShowDropDownList(this, this->BuildMinWaitList(), -1, WID_RVT_MIN_WAIT, 0);
				return;
			case WID_RVT_SLOT:
				/* The list works with trace restrict slot ids, the criterion stores them offset by one. */
				ShowDropDownList(this, this->BuildSlotList(),
						(this->order->GetRVTransportSlot() == 0) ? RVTC_SLOT_ANY : static_cast<int>(this->order->GetRVTransportSlot() - 1),
						WID_RVT_SLOT, 0);
				return;

			case WID_RVT_SLOT_VTYPE_PREV:
				this->CycleSlotVehType(-1);
				return;
			case WID_RVT_SLOT_VTYPE_NEXT:
				this->CycleSlotVehType(1);
				return;
			case WID_RVT_SLOT_VTYPE:
				this->CycleSlotVehType(1);
				return;
			case WID_RVT_SLOT_GROUP:
				/* The list works with trace restrict slot group ids, the criterion stores them offset by one. */
				ShowDropDownList(this, this->BuildSlotGroupList(),
						(this->order->GetRVTransportSlotGroup() == 0) ? RVTC_SLOT_GROUP_ANY : static_cast<int>(this->order->GetRVTransportSlotGroup() - 1),
						WID_RVT_SLOT_GROUP, 0);
				return;
			case WID_RVT_SLOT_GROUP_VTYPE_PREV:
				this->CycleSlotGroupVehType(-1);
				return;
			case WID_RVT_SLOT_GROUP_VTYPE_NEXT:
				this->CycleSlotGroupVehType(1);
				return;
			case WID_RVT_SLOT_GROUP_VTYPE:
				this->CycleSlotGroupVehType(1);
				return;
			case WID_RVT_GROUP:
				/* The list works with group ids, the criterion stores them offset by one. */
				ShowDropDownList(this, this->BuildGroupList(),
						(this->order->GetRVTransportGroup() == 0) ? RVTC_GROUP_ANY : static_cast<int>(this->order->GetRVTransportGroup() - 1),
						WID_RVT_GROUP, 0);
				return;
			case WID_RVT_GROUP_VTYPE_PREV:
				this->CycleGroupVehType(-1);
				return;
			case WID_RVT_GROUP_VTYPE_NEXT:
				this->CycleGroupVehType(1);
				return;
			case WID_RVT_GROUP_VTYPE:
				this->CycleGroupVehType(1);
				return;
			case WID_RVT_MAX:
				ShowDropDownList(this, this->BuildMaxList(), -1, WID_RVT_MAX, 0);
				return;

			case WID_RVT_CLOSE:
				this->Close();
				return;

			default:
				return;
		}

		InvalidateWindowData(WindowClass::VehicleOrders, this->window_number, 0);
		this->SetDirty();
	}

	void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		if (!this->CheckOrderStillValid()) return;

		const CargoType cargo = this->GetSelectedCargo();
		switch (widget) {
			case WID_RVT_LOAD_STATE:
				this->ModifyOrder(MOF_RV_LOAD_STATE, static_cast<uint16_t>(index));
				break;

			case WID_RVT_CARGO:
				/* Keep the current mode (can carry / is carrying) and only change the cargo. */
				if (index == RVTC_CARGO_ANY) {
					this->ModifyOrder(MOF_RV_CARGO_MODE, RVTC_ANY, INVALID_CARGO);
				} else {
					const uint8_t mode = (this->order->GetRVTransportCargoMode() == RVTC_IS_CARRYING) ? RVTC_IS_CARRYING : RVTC_CAN_CARRY;
					this->ModifyOrder(MOF_RV_CARGO_MODE, mode, static_cast<CargoType>(index));
				}
				break;

			case WID_RVT_CARGO_MODE:
				if (index == RVTC_CARGO_MODE_ANY) {
					/* Unrestricted: clear the whole cargo criterion. */
					this->ModifyOrder(MOF_RV_CARGO_MODE, RVTC_ANY, INVALID_CARGO);
				} else if (cargo == INVALID_CARGO) {
					/* A mode without a cargo is meaningless: start with the first cargo of the game. */
					if (!_sorted_cargo_specs.empty()) {
						this->ModifyOrder(MOF_RV_CARGO_MODE, (index == RVTC_CARGO_MODE_CARRYING) ? RVTC_IS_CARRYING : RVTC_CAN_CARRY,
								_sorted_cargo_specs.front()->Index());
					}
				} else {
					this->ModifyOrder(MOF_RV_CARGO_MODE, (index == RVTC_CARGO_MODE_CARRYING) ? RVTC_IS_CARRYING : RVTC_CAN_CARRY, cargo);
				}
				break;

			case WID_RVT_MIN_WAIT:
				this->ModifyOrder(MOF_RV_MIN_WAIT, static_cast<uint16_t>(index));
				break;

			case WID_RVT_SLOT:
				/* The list works with trace restrict slot ids, the criterion stores them offset by one,
				 * with 0 meaning "any". */
				if (index == RVTC_SLOT_ANY) {
					this->ModifyOrder(MOF_RV_SLOT, uint16_t{0});
				} else if (index >= 0) {
					TraceRestrictRecordRecentSlot(TraceRestrictSlotID{static_cast<uint16_t>(index)});
					this->ModifyOrder(MOF_RV_SLOT, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_RVT_SLOT_GROUP:
				/* The list works with trace restrict slot group ids, the criterion stores them offset
				 * by one, with 0 meaning "any". */
				if (index == RVTC_SLOT_GROUP_ANY) {
					this->ModifyOrder(MOF_RV_SLOT_GROUP, uint16_t{0});
				} else if (index >= 0) {
					TraceRestrictRecordRecentSlotGroup(TraceRestrictSlotGroupID{static_cast<uint16_t>(index)});
					this->ModifyOrder(MOF_RV_SLOT_GROUP, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_RVT_GROUP:
				/* The list works with group ids, the criterion stores them offset by one, with 0
				 * meaning "any". */
				if (index == RVTC_GROUP_ANY) {
					this->ModifyOrder(MOF_RV_GROUP, uint16_t{0});
				} else if (index >= 0) {
					this->ModifyOrder(MOF_RV_GROUP, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_RVT_MAX:
				this->ModifyOrder(MOF_RV_MAX, static_cast<uint16_t>(index));
				break;

			default:
				return;
		}

		InvalidateWindowData(WindowClass::VehicleOrders, this->window_number, 0);
		this->SetDirty();
	}

	bool OnTooltip(Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		switch (widget) {
			case WID_RVT_SLOT:
			case WID_RVT_SLOT_GROUP:
				GuiShowTooltips(this, TraceRestrictPrepareSlotCounterSelectTooltip(this->GetWidget<NWidgetCore>(widget)->GetToolTip(), this->slot_veh_type), close_cond);
				return true;

			default:
				return false;
		}
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		this->order = this->target.GetOrder(this->order_id);
		this->UpdateWidgetTexts();
		this->ReInit();
		this->SetDirty();
	}
};

/** Widgets of the road vehicle transport window. */
static constexpr NWidgetPart _nested_rv_transport_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_RVT_CAPTION), SetStringTip(STR_RV_TRANSPORT_CRITERIA_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_LOAD_STATE_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_LOAD_STATE, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_LOAD_STATE), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_CARGO_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_CARGO, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_CARGO), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_CARGO_MODE_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_CARGO_MODE, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_CARGO_MODE), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_MIN_WAIT_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_MIN_WAIT, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_MIN_WAIT), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_SLOT_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_SLOT, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_SLOT), SetFill(0, 0), SetResize(0, 0), SetToolTip(STR_RV_TRANSPORT_CRITERIA_SLOT_TOOLTIP),
			NWidget(WWT_PUSHARROWBTN, Colours::Grey, WID_RVT_SLOT_VTYPE_PREV), SetMinimalSize(12, 0), SetArrowWidgetTypeTip(ArrowWidgetType::Left, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_RVT_SLOT_VTYPE), SetMinimalSize(40, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_SLOT_ROAD, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
			NWidget(WWT_PUSHARROWBTN, Colours::Grey, WID_RVT_SLOT_VTYPE_NEXT), SetMinimalSize(12, 0), SetArrowWidgetTypeTip(ArrowWidgetType::Right, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_SLOT_GROUP_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_SLOT_GROUP, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_SLOT_GROUP), SetFill(0, 0), SetResize(0, 0), SetToolTip(STR_RV_TRANSPORT_CRITERIA_SLOT_GROUP_TOOLTIP),
			NWidget(WWT_PUSHARROWBTN, Colours::Grey, WID_RVT_SLOT_GROUP_VTYPE_PREV), SetMinimalSize(12, 0), SetArrowWidgetTypeTip(ArrowWidgetType::Left, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_RVT_SLOT_GROUP_VTYPE), SetMinimalSize(40, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_SLOT_ROAD, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
			NWidget(WWT_PUSHARROWBTN, Colours::Grey, WID_RVT_SLOT_GROUP_VTYPE_NEXT), SetMinimalSize(12, 0), SetArrowWidgetTypeTip(ArrowWidgetType::Right, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_GROUP_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_GROUP, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_GROUP), SetFill(0, 0), SetResize(0, 0),
			NWidget(WWT_PUSHARROWBTN, Colours::Grey, WID_RVT_GROUP_VTYPE_PREV), SetMinimalSize(12, 0), SetArrowWidgetTypeTip(ArrowWidgetType::Left, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_RVT_GROUP_VTYPE), SetMinimalSize(40, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_SLOT_ROAD, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
			NWidget(WWT_PUSHARROWBTN, Colours::Grey, WID_RVT_GROUP_VTYPE_NEXT), SetMinimalSize(12, 0), SetArrowWidgetTypeTip(ArrowWidgetType::Right, STR_RV_TRANSPORT_CRITERIA_SLOT_TYPE_TIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_RVT_MAX_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_RV_TRANSPORT_CRITERIA_MAX, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_RVT_MAX), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_RVT_CLOSE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_CARGO_TYPE_ORDERS_CLOSE_BUTTON, STR_TOOLTIP_CLOSE_WINDOW),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

/** Window description of the road vehicle transport window. */
static WindowDesc _rv_transport_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "road_vehicle_transport_criteria", 260, 130,
	WindowClass::VehicleRVTransportCriteria, WindowClass::VehicleOrders,
	WindowDefaultFlag::Construction,
	_nested_rv_transport_widgets
);

/**
 * Show the window with all road vehicle transport settings of an order.
 * @param parent The parent order window.
 * @param target The vehicle or standalone order list the order belongs to.
 * @param order_id Which order to edit.
 */
void ShowRVTransportWindow(Window *parent, const OrderCriteriaTarget &target, VehicleOrderID order_id)
{
	CloseWindowById(WindowClass::VehicleRVTransportCriteria, target.window_number);
	RVTransportWindow *w = new RVTransportWindow(_rv_transport_desc, target, order_id);
	w->parent = parent;
}

/** Map a couple candidate rejection reason to its diagnostic string. */
static StringID GetCoupleCandidateResultString(CoupleCandidateResult result)
{
	switch (result) {
		case CoupleCandidateResult::NotWaiting:  return STR_COUPLE_DIAGNOSTIC_NOT_WAITING;
		case CoupleCandidateResult::Claimed:     return STR_COUPLE_DIAGNOSTIC_CLAIMED;
		case CoupleCandidateResult::Crashed:     return STR_COUPLE_DIAGNOSTIC_CRASHED;
		case CoupleCandidateResult::Stopped:     return STR_COUPLE_DIAGNOSTIC_STOPPED;
		case CoupleCandidateResult::Owner:       return STR_COUPLE_DIAGNOSTIC_OWNER;
		case CoupleCandidateResult::Load:        return STR_COUPLE_DIAGNOSTIC_LOAD;
		case CoupleCandidateResult::Cargo:       return STR_COUPLE_DIAGNOSTIC_CARGO;
		case CoupleCandidateResult::UnitCount:   return STR_COUPLE_DIAGNOSTIC_UNIT_COUNT;
		case CoupleCandidateResult::Slot:        return STR_COUPLE_DIAGNOSTIC_SLOT;
		case CoupleCandidateResult::SlotGroup:   return STR_COUPLE_DIAGNOSTIC_SLOT_GROUP;
		case CoupleCandidateResult::Group:       return STR_COUPLE_DIAGNOSTIC_GROUP;
		case CoupleCandidateResult::WaitingCompany: return STR_WAIT_COUPLE_COMPANY_MISMATCH;
		case CoupleCandidateResult::Traction: return STR_WAIT_COUPLE_TRACTION_MISMATCH;
		case CoupleCandidateResult::WaitPartnerSlot: return STR_WAIT_COUPLE_PARTNER_SLOT_MISMATCH;
		case CoupleCandidateResult::WaitPartnerSlotGroup: return STR_WAIT_COUPLE_PARTNER_SLOT_GROUP_MISMATCH;
		case CoupleCandidateResult::WaitPartnerPower: return STR_WAIT_COUPLE_POWER_MISMATCH;
		case CoupleCandidateResult::WaitSplitPartner: return STR_WAIT_COUPLE_SPLIT_PARTNER_MISMATCH;
		case CoupleCandidateResult::WaitPartnerGroup: return STR_WAIT_COUPLE_PARTNER_GROUP_MISMATCH;
		case CoupleCandidateResult::ServiceNumber: return STR_COUPLE_DIAGNOSTIC_SERVICE_NUMBER;
		case CoupleCandidateResult::Station:     return STR_COUPLE_DIAGNOSTIC_STATION;
		case CoupleCandidateResult::Platform:    return STR_COUPLE_DIAGNOSTIC_PLATFORM;
		case CoupleCandidateResult::Slower:      return STR_COUPLE_DIAGNOSTIC_SLOWER;
		case CoupleCandidateResult::Faster:      return STR_COUPLE_DIAGNOSTIC_FASTER;
		case CoupleCandidateResult::SpeedRange:  return STR_COUPLE_DIAGNOSTIC_SPEED_RANGE;
		case CoupleCandidateResult::Arrangement: return STR_COUPLE_DIAGNOSTIC_ARRANGEMENT;
		default:                                  return STR_NULL;
	}
}

/** Build the coupling report on demand; no pathfinder or claim state is changed. */
static void ShowCoupleDiagnostics(const Train *moving, const Order *order, VehicleOrderID sel)
{
	if (moving == nullptr || order == nullptr || !order->IsType(OT_GOTO_COUPLE)) return;

	constexpr size_t RESULT_COUNT = to_underlying(CoupleCandidateResult::Arrangement) + 1;
	std::array<uint, RESULT_COUNT> counts{};

	for (Train *candidate : Train::Iterate()) {
		if (candidate != candidate->First() || candidate == moving->First()) continue;
		CoupleCandidateResult result = GetCoupleCandidateResult(moving, *order, candidate, candidate->tile, true, UINT32_MAX);
		counts[to_underlying(result)]++;
	}

	std::string report;
	const Train *target = Train::GetIfValid(moving->couple_target);
	bool active = moving->current_order.IsType(OT_GOTO_COUPLE) && moving->cur_implicit_order_index == sel;
	/* The early check at a checkpoint runs the couple order before it becomes
	 * the executing order; a held train is still running this order. */
	if (!active) active = IsCoupleCheckpointEngaged(moving, order);
	if (active && target != nullptr) {
		report = GetString(STR_COUPLE_DIAGNOSTIC_TARGET, target->Primary()->index);
		const Train *claimant = GetCoupleClaimant(target);
		report += "\n";
		report += claimant == moving ? GetString(STR_COUPLE_DIAGNOSTIC_CLAIM_SELF) :
				(claimant != nullptr ? GetString(STR_COUPLE_DIAGNOSTIC_CLAIM_OTHER, claimant->index) : GetString(STR_COUPLE_DIAGNOSTIC_CLAIM_NONE));
	} else if (counts[to_underlying(CoupleCandidateResult::Valid)] != 0) {
		report = GetString(STR_COUPLE_DIAGNOSTIC_PATH_UNKNOWN);
	} else {
		report = GetString(STR_COUPLE_DIAGNOSTIC_NO_CANDIDATE);
	}
	if (!active) report = GetString(STR_COUPLE_DIAGNOSTIC_NOT_ACTIVE) + "\n" + report;

	for (size_t i = 0; i < counts.size(); i++) {
		CoupleCandidateResult result = static_cast<CoupleCandidateResult>(i);
		if (counts[i] == 0 || result == CoupleCandidateResult::Valid || result == CoupleCandidateResult::NotCoupleOrder) continue;
		report += "\n";
		report += GetString(STR_COUPLE_DIAGNOSTIC_REJECTION, GetCoupleCandidateResultString(result), counts[i]);
	}

	ShowErrorMessage(GetEncodedString(STR_COUPLE_DIAGNOSTIC_CAPTION), GetEncodedString(STR_JUST_RAW_STRING, report), WarningLevel::Info);
}

/** Build the wait-for-coupling claim report on demand; no claim state is changed. */
static void ShowWaitCoupleDiagnostics(const Train *waiting, const Order *order, VehicleOrderID sel)
{
	if (waiting == nullptr || order == nullptr || !order->IsType(OT_WAIT_COUPLE)) return;

	/* A claim only applies while this is the wait order being executed. For a
	 * later order the train is not waiting yet, so nothing can have claimed it. */
	const bool active = waiting->current_order.IsType(OT_WAIT_COUPLE) && waiting->cur_real_order_index == sel;
	const Train *claimant = active ? GetCoupleClaimant(waiting) : nullptr;
	const std::string report = claimant != nullptr
			? GetString(STR_WAIT_COUPLE_DIAGNOSTIC_CLAIMED, claimant->index)
			: GetString(STR_WAIT_COUPLE_DIAGNOSTIC_NONE);
	ShowErrorMessage(GetEncodedString(STR_WAIT_COUPLE_DIAGNOSTIC_CAPTION), GetEncodedString(STR_JUST_RAW_STRING, report), WarningLevel::Info);
}

/** Widgets of the #CoupleOptionsWindow (coupling selection criteria of a train couple order). */
enum CoupleCriteriaWidgets : WidgetID {
	WID_CPO_CAPTION,          ///< Caption of the window.
	WID_CPO_CHECK_POINT_LABEL, ///< Label of the early couple check point criterion.
	WID_CPO_CHECK_POINT,      ///< Early couple check point criterion (none / an earlier station or waypoint order).
	WID_CPO_SLOT_GROUP_LABEL, ///< Label of the trace restrict slot group criterion.
	WID_CPO_SLOT_GROUP,       ///< Trace restrict slot group criterion.
	WID_CPO_GROUP_LABEL,      ///< Label of the vehicle group criterion.
	WID_CPO_GROUP,            ///< Vehicle group criterion.
	WID_CPO_LOAD_LABEL,       ///< Label of the load state criterion.
	WID_CPO_LOAD,             ///< Load state criterion (any / empty / full).
	WID_CPO_CARGO_LABEL,      ///< Label of the cargo criterion.
	WID_CPO_CARGO,            ///< Cargo criterion.
	WID_CPO_VALUE_LABEL,      ///< Label of the unit count criterion.
	WID_CPO_VALUE,            ///< Unit count criterion (opens a query).
	WID_CPO_SERVICE_NUMBER_LABEL, ///< Label of the service number criterion.
	WID_CPO_SERVICE_NUMBER,   ///< Service number criterion (opens a text query).
	WID_CPO_SPEED_LABEL,
	WID_CPO_SPEED_LABEL1,
	WID_CPO_SPEED_MIN_MODE,
	WID_CPO_SPEED_VALUE1, ///< Virtual widget id used to route the manual value text query of row 0.
	WID_CPO_SPEED_LABEL2,
	WID_CPO_SPEED_MAX_MODE,
	WID_CPO_SPEED_VALUE2, ///< Virtual widget id used to route the manual value text query of row 1.
	WID_CPO_DIAGNOSTICS,      ///< Show coupling target and candidate diagnostics.
	WID_CPO_CLOSE,            ///< Close button.
};

/** Value of the "any cargo" entry of the cargo dropdown (no cargo type can have this index). */
static const int CPO_CARGO_ANY = 0xFF;

/** Value of the "any vehicle group" entry of the vehicle group dropdown (the group pool is limited
 * to 64000 entries, so no group id can have this value). */
static const int CPO_GROUP_ANY = 0xFFFF;

/** Value of the "any slot group" entry of the slot group dropdown (valid slot group ids are
 * below 0xFFF0, so no slot group id can have this value). */
static const int CPO_SLOT_GROUP_ANY = 0xFFFF;

/** Values of the load state dropdown entries. */
static const int CPO_LOAD_ANY = 0;
static const int CPO_LOAD_EMPTY = 1;
static const int CPO_LOAD_FULL = 2;

/**
 * Window with every selection criterion of a train couple order which does not have its own
 * button in the order window: the trace restrict slot group, the vehicle group, the load state,
 * the cargo type and the unit count of the consist to couple with.
 */
class CoupleOptionsWindow : public Window {
private:
	OrderCriteriaTarget target; ///< Vehicle or standalone order list whose order is edited.
	VehicleOrderID order_id;    ///< Order which is being edited.
	const Order *order;         ///< The order itself (used to check the window is still valid).
	uint order_count;           ///< Number of orders the target had when the window was opened.

	/** Snapshot of the criteria which are shown, to refresh the dropdowns when the order changes. */
	struct SettingsSnapshot {
		uint16_t check_point = 0; ///< Early check point (station id + 1), 0 when none.
		uint8_t load = 0;
		uint8_t cargo = 0;
		uint8_t units = 0;
		bool reject_slower = false;
		bool reject_faster = false;
		std::array<uint8_t, 2> speed_comparators{};
		std::array<uint16_t, 2> speed_values{};
		std::array<uint8_t, 2> speed_units{};
		uint16_t slot_group = 0;
		uint16_t group = 0;
		std::string service_number{};

		bool operator==(const SettingsSnapshot &other) const
		{
			return this->check_point == other.check_point && this->load == other.load && this->cargo == other.cargo && this->units == other.units &&
					this->slot_group == other.slot_group && this->group == other.group && this->service_number == other.service_number &&
					this->reject_slower == other.reject_slower && this->reject_faster == other.reject_faster &&
					this->speed_comparators == other.speed_comparators && this->speed_values == other.speed_values && this->speed_units == other.speed_units;
		}
	};

	SettingsSnapshot last_settings{}; ///< Settings the widgets currently show.

	WidgetID query_text_widget = INVALID_WIDGET; ///< Widget which opened the text query.

	/** Read the criteria which the widgets should show. */
	SettingsSnapshot GetSettings() const
	{
		SettingsSnapshot s;
		s.check_point = this->order->HasCoupleCheckPoint() ? this->order->GetCoupleCheckPoint().base() + 1 : 0;
		s.load = to_underlying(this->order->GetCoupleLoad());
		s.cargo = this->order->HasCoupleCargoType() ? (uint8_t)this->order->GetCoupleCargoType() : (uint8_t)CARGO_NO_REFIT;
		s.units = this->order->GetNumCouple();
		s.reject_slower = this->order->GetCoupleRejectSlower();
		s.reject_faster = this->order->GetCoupleRejectFaster();
		for (uint row = 0; row < 2; row++) {
			s.speed_comparators[row] = this->order->GetCoupleSpeedComparator(row);
			s.speed_values[row] = this->order->GetCoupleSpeedValue(row);
			s.speed_units[row] = this->order->GetCoupleSpeedUnit(row);
		}
		s.slot_group = this->order->GetCoupleSlotGroup().base();
		s.group = this->order->GetCoupleGroup().base();
		s.service_number = std::string(this->order->GetCoupleServiceNumber());
		return s;
	}

	/** Show the current criteria on the dropdowns. The parameterized names (slot group name,
	 * vehicle group name, cargo name, unit count) are resolved by #GetWidgetString; these are the
	 * fallbacks used while no parameter is available. */
	void UpdateWidgetTexts()
	{
		this->GetWidget<NWidgetCore>(WID_CPO_CHECK_POINT)->SetString(STR_ORDER_COUPLE_CHECK_NONE);
		this->GetWidget<NWidgetCore>(WID_CPO_SLOT_GROUP)->SetString(STR_ORDER_COUPLE_ANY_GROUP);
		this->GetWidget<NWidgetCore>(WID_CPO_GROUP)->SetString(STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
		this->GetWidget<NWidgetCore>(WID_CPO_LOAD)->SetString(STR_ORDER_COUPLE_ANY + to_underlying(this->order->GetCoupleLoad()));
		this->GetWidget<NWidgetCore>(WID_CPO_CARGO)->SetString(STR_ORDER_COUPLE_ANY_CARGO);
		/* Static fallback; the parameterised value is resolved by GetWidgetString. */
		this->GetWidget<NWidgetCore>(WID_CPO_SERVICE_NUMBER)->SetString(STR_ORDER_COUPLE_SERVICE_NUMBER_ANY);
		for (uint row = 0; row < 2; row++) {
			const auto mode = this->order->GetCoupleSpeedBoundMode(row);
			/* Manual mode text ("value unit") is resolved per render by #GetWidgetString. */
			this->GetWidget<NWidgetCore>(row == 0 ? WID_CPO_SPEED_MIN_MODE : WID_CPO_SPEED_MAX_MODE)->SetString(
					mode == CoupleSpeedBoundMode::OwnMax ? STR_ORDER_COUPLE_SPEED_OWN_MAX : mode == CoupleSpeedBoundMode::Manual ? STR_ORDER_COUPLE_SPEED_MANUAL : STR_ORDER_COUPLE_SPEED_DISABLED);
		}
	}

	/** Open the manual value text query for \a row. */
	void ShowSpeedValueQuery(uint row)
	{
		this->query_text_widget = row == 0 ? WID_CPO_SPEED_VALUE1 : WID_CPO_SPEED_VALUE2;
		ShowQueryString(GetString(STR_JUST_INT, ConvertVelocityUnitValue(this->order->GetCoupleSpeedValue(row), this->order->GetCoupleSpeedUnit(row), GetVelocityUnitCode(VehicleType::Train))),
				GetEncodedString(STR_ORDER_COUPLE_SPEED_QUERY, GetVelocityUnitName(VehicleType::Train)), 7, this, CS_NUMERAL, {});
	}

	/** Is the edited order still there? */
	bool CheckOrderStillValid() const
	{
		if (this->target.GetNumOrders() != this->order_count) return false;
		return this->target.GetOrder(this->order_id) == this->order;
	}

	/** Apply an order change through the real order modification command. */
	void ModifyOrder(ModifyOrderFlags mof, uint16_t data, CargoType cargo = INVALID_CARGO, std::string text = {})
	{
		if (!this->CheckOrderStillValid()) return;
		Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->target.CmdTile(), this->target.TargetKind(), this->target.TargetId(),
				this->order_id, mof, data, cargo, text);
	}

	/** Currently selected cargo of the cargo criterion, or INVALID_CARGO when the criterion is off. */
	CargoType GetSelectedCargo() const
	{
		if (!this->order->HasCoupleCargoType()) return INVALID_CARGO;
		const CargoType cargo = this->order->GetCoupleCargoType();
		return IsValidCargoType(cargo) ? cargo : INVALID_CARGO;
	}

	/** Build the dropdown which selects the early couple check point: none, or a station/waypoint
	 * order before the couple order. Entries carry the stored "station + 1" value; "none" is 0. */
	DropDownList BuildCheckPointList() const
	{
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(!this->order->HasCoupleCheckPoint(), STR_ORDER_COUPLE_CHECK_NONE, 0, false));
		for (uint i = 0; i < this->order_id; ++i) {
			const Order *point = this->target.GetOrder(i);
			if (point == nullptr || (!point->IsType(OT_GOTO_STATION) && !point->IsType(OT_GOTO_WAYPOINT))) continue;
			const StationID station = point->GetDestination().ToStationID();
			const int result = station.base() + 1;
			const bool checked = this->order->HasCoupleCheckPoint() && this->order->GetCoupleCheckPoint() == station;
			std::string name = GetString(point->IsType(OT_GOTO_WAYPOINT) ? STR_WAYPOINT_NAME : STR_STATION_NAME, station);
			auto item = MakeDropDownListCheckedItem(checked, GetString(STR_ORDER_COUPLE_CHECK_ITEM, GetString(STR_ORDER_INDEX, i + 1), name), result, false);
			/* Embedded station/string colours must not hide text on the selected background. */
			item->colour_flags.Set(ExtendedTextColourFlag::Forced);
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the trace restrict slot group criterion. The list works
	 * with raw slot group ids, with the "any" entry using a value no group id can have. */
	DropDownList BuildSlotGroupList() const
	{
		const TraceRestrictSlotGroupID current = this->order->GetCoupleSlotGroup();

		int selected;
		DropDownList groups = GetSlotGroupDropDownList(this->target.owner, current, selected, this->target.ref_type);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == TraceRestrictSlotGroupID::Invalid(), STR_ORDER_COUPLE_ANY_GROUP, CPO_SLOT_GROUP_ANY));
		for (auto &item : groups) {
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the vehicle group criterion. */
	DropDownList BuildGroupList() const
	{
		const GroupID current = this->order->GetCoupleGroup();

		int selected;
		/* The default group is left out: a train in the default group has no user-assigned group,
		 * so "any vehicle group" is the appropriate criterion for it. */
		DropDownList groups = GetGroupDropDownList(this->target.owner, current, selected, false, this->target.ref_type);

		DropDownList list;
		/* "Any" needs a result value no group id can have: the first user-created group has id 0. */
		list.push_back(MakeDropDownListCheckedItem(current == GroupID::Invalid(), STR_ORDER_COUPLE_ANY_VEHICLE_GROUP, CPO_GROUP_ANY));
		for (auto &item : groups) {
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the load state criterion. */
	DropDownList BuildLoadList() const
	{
		const uint8_t current = to_underlying(this->order->GetCoupleLoad());
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == ODC_ANY, STR_ORDERS_COUPLE_LOAD_ANY, CPO_LOAD_ANY));
		list.push_back(MakeDropDownListCheckedItem(current == ODC_IS_EMPTY, STR_ORDERS_COUPLE_LOAD_EMPTY, CPO_LOAD_EMPTY));
		list.push_back(MakeDropDownListCheckedItem(current == ODC_IS_FULL, STR_ORDERS_COUPLE_LOAD_FULL, CPO_LOAD_FULL));
		return list;
	}

	/** Build the dropdown which selects the cargo criterion. */
	DropDownList BuildCargoList() const
	{
		const CargoType current = this->GetSelectedCargo();
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == INVALID_CARGO, STR_ORDER_COUPLE_ANY_CARGO, CPO_CARGO_ANY));
		list.push_back(MakeDropDownListDividerItem());
		for (const CargoSpec *cs : _sorted_cargo_specs) {
			list.push_back(MakeDropDownListCheckedItem(current == cs->Index(), cs->name, cs->Index()));
		}
		return list;
	}

public:
	CoupleOptionsWindow(WindowDesc &desc, const OrderCriteriaTarget &target, VehicleOrderID order_id) : Window(desc)
	{
		this->target = target;
		this->order_id = order_id;
		this->order_count = target.GetNumOrders();
		this->order = target.GetOrder(order_id);

		this->CreateNestedTree();
		/* Set the widget texts before the layout is computed, so that the dropdowns are sized to fit
		 * their current value. */
		this->UpdateWidgetTexts();
		this->FinishInitNested(target.window_number);
		if (target.vehicle == nullptr || target.vehicle->type != VehicleType::Train) {
			/* Standalone order lists have no train whose coupling could be diagnosed. */
			this->DisableWidget(WID_CPO_DIAGNOSTICS);
		}
		this->last_settings = this->GetSettings();
		this->owner = target.owner;
	}

	void Close(int data = 0) override
	{
		FocusWindowById(this->target.parent_class, this->target.window_number);
		this->Window::Close();
	}

	/**
	 * Refresh the widgets when the order changed. The order commands run asynchronously and do not
	 * invalidate this window, and the game may well be paused while the player edits, so this polls
	 * from the realtime tick (which runs regardless of the pause state).
	 */
	void OnRealtimeTick([[maybe_unused]] uint delta_ms) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		this->order = this->target.GetOrder(this->order_id);
		const SettingsSnapshot current = this->GetSettings();
		if (!(current == this->last_settings)) {
			this->last_settings = current;
			this->UpdateWidgetTexts();
			this->ReInit();
			this->SetDirty();
		}
	}

	/**
	 * Show the name of the selected slot group / vehicle group / unit count on its widget. The widget
	 * string mechanism is bypassed because the text carries a parameter.
	 */
	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_CPO_CHECK_POINT: {
				if (!this->order->HasCoupleCheckPoint()) return GetString(STR_ORDER_COUPLE_CHECK_NONE);
				const StationID station = this->order->GetCoupleCheckPoint();
				for (uint i = 0; i < this->order_id; ++i) {
					const Order *point = this->target.GetOrder(i);
					if (point != nullptr && (point->IsType(OT_GOTO_STATION) || point->IsType(OT_GOTO_WAYPOINT)) && point->GetDestination().ToStationID() == station) {
						std::string name = GetString(point->IsType(OT_GOTO_WAYPOINT) ? STR_WAYPOINT_NAME : STR_STATION_NAME, station);
						return GetString(STR_ORDER_INDEX, i + 1) + name;
					}
				}
				if (Waypoint::IsValidID(station)) return GetString(STR_WAYPOINT_NAME, station);
				if (Station::IsValidID(station)) return GetString(STR_STATION_NAME, station);
				return GetString(STR_ORDER_COUPLE_CHECK_MISSING);
			}

			case WID_CPO_SLOT_GROUP: {
				const uint16_t slot_group = this->order->GetCoupleSlotGroup().base();
				if (slot_group != INVALID_TRACE_RESTRICT_SLOT_GROUP.base()) {
					const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(slot_group);
					if (sg != nullptr) return GetString(STR_TRACE_RESTRICT_SLOT_GROUP_NAME, slot_group);
				}
				return GetString(STR_ORDER_COUPLE_ANY_GROUP);
			}

			case WID_CPO_GROUP: {
				const Group *g = Group::GetIfValid(this->order->GetCoupleGroup());
				if (g != nullptr) return GetString(STR_GROUP_NAME, g->index);
				return GetString(STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
			}

			case WID_CPO_CARGO: {
				if (!this->order->HasCoupleCargoType()) return GetString(STR_ORDER_COUPLE_ANY_CARGO);
				const CargoType cargo = this->order->GetCoupleCargoType();
				if (IsValidCargoType(cargo)) return GetString(CargoSpec::Get(cargo)->name);
				return GetString(STR_ORDER_COUPLE_ANY_CARGO);
			}

			case WID_CPO_VALUE:
				return GetString(STR_JUST_INT, this->order->GetNumCouple());

			case WID_CPO_SERVICE_NUMBER: {
				const std::string_view number = this->order->GetCoupleServiceNumber();
				if (number.empty()) return GetString(STR_ORDER_COUPLE_SERVICE_NUMBER_ANY);
				return GetString(STR_ORDER_COUPLE_SERVICE_NUMBER_VALUE, std::string(number));
			}

			case WID_CPO_SPEED_LABEL1:
			case WID_CPO_SPEED_LABEL2:
				return GetString(widget == WID_CPO_SPEED_LABEL1 ? STR_ORDER_COUPLE_SPEED_LABEL1 : STR_ORDER_COUPLE_SPEED_LABEL2);

			case WID_CPO_SPEED_MIN_MODE:
			case WID_CPO_SPEED_MAX_MODE: {
				const uint row = widget == WID_CPO_SPEED_MIN_MODE ? 0 : 1;
				const auto mode = this->order->GetCoupleSpeedBoundMode(row);
				if (mode == CoupleSpeedBoundMode::Manual) {
					const uint8_t comparator = this->order->GetCoupleSpeedComparator(row);
					const uint8_t bound = to_underlying(row == 0 ? OrderConditionComparator::MoreThanOrEqual : OrderConditionComparator::LessThanOrEqual) + 1;
					std::string value = GetString(STR_ORDER_COUPLE_SPEED_VALUE, this->order->GetCoupleSpeedValue(row), GetVelocityUnitNameForCode(this->order->GetCoupleSpeedUnit(row)));
					/* Do not silently reinterpret an older saved comparison on opening the window. */
					if (comparator >= 1 && comparator <= 6 && comparator != bound) value = GetString(STR_TRACE_RESTRICT_CONDITIONAL_COMPARATOR_EQUALS + comparator - 1) + value;
					if (row == 0 ? this->order->GetCoupleRejectFaster() : this->order->GetCoupleRejectSlower()) value += " *";
					return value;
				}
				return GetString(mode == CoupleSpeedBoundMode::OwnMax ? STR_ORDER_COUPLE_SPEED_OWN_MAX : STR_ORDER_COUPLE_SPEED_DISABLED);
			}

			default:
				return Window::GetWidgetString(widget, stringid);
		}
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}

		switch (widget) {
			case WID_CPO_CHECK_POINT:
				ShowDropDownList(this, this->BuildCheckPointList(), -1, WID_CPO_CHECK_POINT, 0,
						{DropDownOption::Filterable, DropDownOption::ClickOnly}, DDSF_SHARED);
				return;
			case WID_CPO_SLOT_GROUP:
				ShowDropDownList(this, this->BuildSlotGroupList(), -1, WID_CPO_SLOT_GROUP, 0);
				return;
			case WID_CPO_GROUP:
				ShowDropDownList(this, this->BuildGroupList(), -1, WID_CPO_GROUP, 0);
				return;
			case WID_CPO_LOAD:
				ShowDropDownList(this, this->BuildLoadList(), -1, WID_CPO_LOAD, 0);
				return;
			case WID_CPO_CARGO:
				ShowDropDownList(this, this->BuildCargoList(), -1, WID_CPO_CARGO, 0);
				return;
			case WID_CPO_VALUE:
				this->query_text_widget = WID_CPO_VALUE;
				ShowQueryString(GetString(STR_JUST_INT, this->order->GetNumCouple()), STR_ORDER_COUPLE_VALUE_CAPT, 4, this, CS_NUMERAL, {});
				return;
			case WID_CPO_SERVICE_NUMBER:
				this->query_text_widget = WID_CPO_SERVICE_NUMBER;
				ShowQueryString(GetString(STR_JUST_RAW_STRING, this->order->GetCoupleServiceNumber()),
						STR_ORDER_COUPLE_SERVICE_NUMBER_QUERY, MAX_LENGTH_VEHICLE_NAME_CHARS, this, CS_ALPHANUMERAL,
						{QueryStringFlag::EnableDefault, QueryStringFlag::LengthIsInChars});
				return;
			case WID_CPO_SPEED_MIN_MODE:
			case WID_CPO_SPEED_MAX_MODE: {
				const uint row = widget == WID_CPO_SPEED_MIN_MODE ? 0 : 1;
				DropDownList list;
				const StringID labels[] = {STR_ORDER_COUPLE_SPEED_DISABLED, STR_ORDER_COUPLE_SPEED_OWN_MAX, STR_ORDER_COUPLE_SPEED_MANUAL};
				for (uint mode = 0; mode < lengthof(labels); mode++) {
					auto item = MakeDropDownListStringItem(labels[mode], mode);
					/* Highlighting must override the labels' embedded black colour. */
					item->colour_flags.Set(ExtendedTextColourFlag::Forced);
					list.push_back(std::move(item));
				}
				ShowDropDownList(this, std::move(list), to_underlying(this->order->GetCoupleSpeedBoundMode(row)), widget, 0);
				return;
			}
			case WID_CPO_SPEED_VALUE1:
			case WID_CPO_SPEED_VALUE2:
				this->ShowSpeedValueQuery(widget == WID_CPO_SPEED_VALUE1 ? 0 : 1);
				return;

			case WID_CPO_DIAGNOSTICS:
				if (this->target.vehicle != nullptr && this->target.vehicle->type == VehicleType::Train) {
					ShowCoupleDiagnostics(Train::From(this->target.vehicle)->Primary(), this->order, this->order_id);
				}
				return;

			case WID_CPO_CLOSE:
				this->Close();
				return;

			default:
				return;
		}
	}

	void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		if (!this->CheckOrderStillValid()) return;

		switch (widget) {
			case WID_CPO_CHECK_POINT: {
				/* Recheck eligibility after edits from another window or a network client. */
				bool valid = index == 0;
				for (uint i = 0; !valid && i < this->order_id; ++i) {
					const Order *point = this->target.GetOrder(i);
					valid = point != nullptr && (point->IsType(OT_GOTO_STATION) || point->IsType(OT_GOTO_WAYPOINT)) && point->GetDestination().base() + 1 == index;
				}
				if (valid) this->ModifyOrder(MOF_COUPLE_CHECK_POINT, static_cast<uint16_t>(index));
				break;
			}

			case WID_CPO_SPEED_MIN_MODE:
			case WID_CPO_SPEED_MAX_MODE:
				if (index >= 0 && index <= 2) {
					this->ModifyOrder(widget == WID_CPO_SPEED_MIN_MODE ? MOF_COUPLE_SPEED_MIN_MODE : MOF_COUPLE_SPEED_MAX_MODE, index);
					/* Manual asks for the numeric value right away; the mode dropdown shows it after the edit. */
					if (index == to_underlying(CoupleSpeedBoundMode::Manual)) this->ShowSpeedValueQuery(widget == WID_CPO_SPEED_MIN_MODE ? 0 : 1);
				}
				break;
			case WID_CPO_SLOT_GROUP:
				/* The dropdown result is the raw slot group id; the order stores group id + 1
				 * with 0 meaning "any". */
				if (index == CPO_SLOT_GROUP_ANY) {
					this->ModifyOrder(MOF_COUPLE_SLOT_GROUP, 0);
				} else if (index >= 0) {
					this->ModifyOrder(MOF_COUPLE_SLOT_GROUP, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_CPO_GROUP:
				/* The dropdown result is the group id itself (0 = the first user-created group),
				 * except for the "any" entry; the order stores group id + 1 with 0 meaning "any". */
				if (index == CPO_GROUP_ANY) {
					this->ModifyOrder(MOF_COUPLE_GROUP, 0);
				} else if (index >= 0) {
					this->ModifyOrder(MOF_COUPLE_GROUP, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_CPO_LOAD:
				this->ModifyOrder(MOF_COUPLE_LOAD, index == CPO_LOAD_EMPTY ? ODC_IS_EMPTY : (index == CPO_LOAD_FULL ? ODC_IS_FULL : ODC_ANY));
				break;

			case WID_CPO_CARGO:
				if (index == CPO_CARGO_ANY) {
					this->ModifyOrder(MOF_COUPLE_CARGO, 0, CARGO_NO_REFIT);
				} else if (index >= 0) {
					this->ModifyOrder(MOF_COUPLE_CARGO, 0, static_cast<CargoType>(index));
				}
				break;

			default:
				return;
		}

		this->SetDirty();
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!str.has_value()) return;
		if (this->query_text_widget == WID_CPO_SERVICE_NUMBER) {
			this->query_text_widget = INVALID_WIDGET;
			this->ModifyOrder(MOF_COUPLE_SERVICE_NUMBER, 0, INVALID_CARGO, *str);
			return;
		}
		if (str->empty()) return;
		auto try_value = ParseInteger<uint>(*str);
		if (!try_value.has_value()) return;
		if (this->query_text_widget == WID_CPO_VALUE) {
			this->ModifyOrder(MOF_COUPLE_VALUE, Clamp(*try_value, 0U, 127U));
		} else if (this->query_text_widget == WID_CPO_SPEED_VALUE1 || this->query_text_widget == WID_CPO_SPEED_VALUE2) {
			if (*try_value > UINT16_MAX) {
				ShowErrorMessage(GetEncodedString(STR_ORDER_COUPLE_SPEED_INVALID), {}, WarningLevel::Error);
				return;
			}
			this->ModifyOrder(this->query_text_widget == WID_CPO_SPEED_VALUE1 ? MOF_COUPLE_SPEED_VALUE1 : MOF_COUPLE_SPEED_VALUE2, *try_value, static_cast<CargoType>(GetVelocityUnitCode(VehicleType::Train)));
		}
	}

	bool OnTooltip(Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		switch (widget) {
			case WID_CPO_SLOT_GROUP:
				GuiShowTooltips(this, TraceRestrictPrepareSlotCounterSelectTooltip(this->GetWidget<NWidgetCore>(widget)->GetToolTip(), this->target.ref_type), close_cond);
				return true;

			default:
				return false;
		}
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		this->order = this->target.GetOrder(this->order_id);
		this->UpdateWidgetTexts();
		this->ReInit();
		this->SetDirty();
	}
};

/** Widgets of the coupling criteria window. */
static constexpr NWidgetPart _nested_couple_options_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_CPO_CAPTION), SetStringTip(STR_ORDER_COUPLE_OPTIONS_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_CHECK_POINT_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_COUPLE_CHECK_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_CHECK_POINT), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_SLOT_GROUP_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_COUPLE_SLOT_GROUP_LABEL, STR_NULL),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_SLOT_GROUP), SetFill(0, 0), SetResize(0, 0), SetToolTip(STR_ORDER_COUPLE_SLOT_GROUP_TOOLTIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_GROUP_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_COUPLE_GROUP_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_GROUP), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_LOAD_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_COUPLE_LOAD_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_LOAD), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_CARGO_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_COUPLE_CARGO_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_CARGO), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_VALUE_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_COUPLE_VALUE_LABEL, STR_NULL),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CPO_VALUE), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_SERVICE_NUMBER_LABEL), SetFill(1, 0), SetResize(1, 0),
					SetStringTip(STR_ORDER_COUPLE_SERVICE_NUMBER_LABEL, STR_ORDER_COUPLE_SERVICE_NUMBER_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CPO_SERVICE_NUMBER), SetMinimalSize(96, 12), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL), SetPIP(2, 4, 2),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_SPEED_LABEL), SetStringTip(STR_ORDER_COUPLE_SPEED_LABEL, STR_ORDER_COUPLE_SPEED_RANGE_TOOLTIP),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_SPEED_LABEL1), SetStringTip(STR_ORDER_COUPLE_SPEED_LABEL1, STR_ORDER_COUPLE_SPEED_RANGE_TOOLTIP),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_SPEED_MIN_MODE), SetStringTip(STR_ORDER_COUPLE_SPEED_DISABLED, STR_ORDER_COUPLE_SPEED_RANGE_TOOLTIP),
			NWidget(WWT_TEXT, Colours::Invalid, WID_CPO_SPEED_LABEL2), SetStringTip(STR_ORDER_COUPLE_SPEED_LABEL2, STR_ORDER_COUPLE_SPEED_RANGE_TOOLTIP),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_CPO_SPEED_MAX_MODE), SetStringTip(STR_ORDER_COUPLE_SPEED_DISABLED, STR_ORDER_COUPLE_SPEED_RANGE_TOOLTIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL), SetPIP(2, 4, 2),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_CPO_DIAGNOSTICS), SetFill(1, 0), SetResize(1, 0),
												SetStringTip(STR_COUPLE_DIAGNOSTIC_BUTTON, STR_COUPLE_DIAGNOSTIC_TOOLTIP),
		EndContainer(),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_CPO_CLOSE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_CARGO_TYPE_ORDERS_CLOSE_BUTTON, STR_TOOLTIP_CLOSE_WINDOW),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

/** Window description of the coupling criteria window. */
static WindowDesc _couple_options_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "couple_criteria", 240, 173,
	WindowClass::VehicleCoupleCriteria, WindowClass::VehicleOrders,
	WindowDefaultFlag::Construction,
	_nested_couple_options_widgets
);

/**
 * Show the window with all coupling selection criteria of a couple order.
 * @param parent The parent order window.
 * @param target The vehicle or standalone order list the order belongs to.
 * @param order_id Which order to edit.
 */
void ShowCoupleOptionsWindow(Window *parent, const OrderCriteriaTarget &target, VehicleOrderID order_id)
{
	CloseWindowById(WindowClass::VehicleCoupleCriteria, target.window_number);
	CoupleOptionsWindow *w = new CoupleOptionsWindow(_couple_options_desc, target, order_id);
	w->parent = parent;
}

/** Widgets of the #WaitCoupleOptionsWindow (selection criteria of a wait-for-coupling order). */
enum WaitCoupleCriteriaWidgets : WidgetID {
	WID_WCP_CAPTION,             ///< Caption of the window.
	WID_WCP_SLOT_LABEL,          ///< Label of the approaching train's slot criterion.
	WID_WCP_SLOT,                ///< Trace restrict slot the approaching train must hold ("路签").
	WID_WCP_SLOT_GROUP_LABEL,    ///< Label of the approaching train's slot group criterion.
	WID_WCP_SLOT_GROUP,          ///< Slot group the approaching train must hold a slot of ("路签组").
	WID_WCP_GROUP_LABEL,         ///< Label of the approaching train's vehicle group criterion.
	WID_WCP_GROUP,               ///< Vehicle group the approaching train must belong to ("载具组").
	WID_WCP_POWER_MODE,
	WID_WCP_POWER_VALUE,
	WID_WCP_SPLIT_PARTNER,
	WID_WCP_TRACTION_LABEL,      ///< Label of the traction class criterion.
	WID_WCP_TRACTION,            ///< Traction class criterion (any / steam / diesel / electric).
	WID_WCP_DIAGNOSTICS,         ///< Show whether a waiting train has been claimed.
	WID_WCP_CLOSE,               ///< Close button.
};

/**
 * Window with the selection criteria of a wait-for-coupling order which do not have their own
 * button in the order window: the trace restrict slot, slot group and vehicle group the
 * approaching train must satisfy, the traction class of its locomotive, and the claim
 * diagnostics.
 */
class WaitCoupleOptionsWindow : public Window {
private:
	OrderCriteriaTarget target; ///< Vehicle or standalone order list whose order is edited.
	VehicleOrderID order_id;    ///< Order which is being edited.
	const Order *order;         ///< The order itself (used to check the window is still valid).
	uint order_count;           ///< Number of orders the target had when the window was opened.

	/** Snapshot of the criteria which are shown, to refresh the dropdowns when the order changes. */
	struct SettingsSnapshot {
		bool split_partner = false;
		WaitCouplePowerMode power_mode{};
		uint16_t power_hp = 0;
		uint8_t traction = 0;
		uint16_t slot = 0;        ///< Slot id + 1, 0 = any.
		uint16_t slot_group = 0;  ///< Slot group id + 1, 0 = any.
		uint16_t group = 0;       ///< Group id + 1, 0 = any.

		bool operator==(const SettingsSnapshot &other) const
		{
			return this->split_partner == other.split_partner && this->power_mode == other.power_mode && this->power_hp == other.power_hp &&
					this->traction == other.traction && this->slot == other.slot && this->slot_group == other.slot_group && this->group == other.group;
		}
	};

	SettingsSnapshot last_settings{}; ///< Settings the widgets currently show.

	/** Is the edited order still there? */
	bool CheckOrderStillValid() const
	{
		if (this->target.GetNumOrders() != this->order_count) return false;
		return this->target.GetOrder(this->order_id) == this->order;
	}

	/** Apply an order change through the real order modification command. */
	void ModifyOrder(ModifyOrderFlags mof, uint16_t data)
	{
		if (!this->CheckOrderStillValid()) return;
		Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->target.CmdTile(), this->target.TargetKind(), this->target.TargetId(),
				this->order_id, mof, data, INVALID_CARGO, {});
	}

	/** Read the criteria which the widgets should show. */
	SettingsSnapshot GetSettings() const
	{
		SettingsSnapshot s;
		s.split_partner = this->order->RequiresSplitPartner();
		s.power_mode = this->order->GetWaitCouplePowerMode();
		s.power_hp = this->order->GetWaitCouplePowerValue();
		s.traction = this->order->GetWaitCoupleTraction();
		s.slot = this->order->HasWaitCouplePartnerSlot() ? this->order->GetWaitCouplePartnerSlot().base() + 1 : 0;
		s.slot_group = this->order->HasWaitCouplePartnerSlotGroup() ? this->order->GetWaitCouplePartnerSlotGroup().base() + 1 : 0;
		s.group = this->order->HasWaitCouplePartnerGroup() ? this->order->GetWaitCouplePartnerGroup().base() + 1 : 0;
		return s;
	}

	/** Show the current criteria on the dropdowns. The parameterized names (slot name, slot group
	 * name, vehicle group name) are resolved by #GetWidgetString; these are the fallbacks used
	 * while no parameter is available. */
	void UpdateWidgetTexts()
	{
		this->GetWidget<NWidgetCore>(WID_WCP_SLOT)->SetString(STR_ORDER_WAIT_COUPLE_PARTNER_SLOT_ANY);
		this->GetWidget<NWidgetCore>(WID_WCP_SLOT_GROUP)->SetString(STR_ORDER_COUPLE_ANY_GROUP);
		this->GetWidget<NWidgetCore>(WID_WCP_GROUP)->SetString(STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
		this->GetWidget<NWidgetCore>(WID_WCP_POWER_MODE)->SetString(STR_WAIT_COUPLE_POWER_ANY + to_underlying(this->order->GetWaitCouplePowerMode()));
		this->SetWidgetLoweredState(WID_WCP_SPLIT_PARTNER, this->order->RequiresSplitPartner());
		this->SetWidgetDisabledState(WID_WCP_POWER_VALUE, this->order->GetWaitCouplePowerMode() == WaitCouplePowerMode::Any);
		this->GetWidget<NWidgetCore>(WID_WCP_TRACTION)->SetString(STR_WAIT_COUPLE_TRACTION_ANY + this->order->GetWaitCoupleTraction());
	}

	/** Build the dropdown which selects the trace restrict slot the approaching train must hold.
	 * The list works with raw slot ids, with the "any" entry using the invalid slot sentinel. */
	DropDownList BuildPartnerSlotList() const
	{
		const TraceRestrictSlotID current = this->order->GetWaitCouplePartnerSlot();

		int selected;
		DropDownList slots = GetSlotDropDownList(this->target.owner, current, selected, this->target.ref_type, false);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == TraceRestrictSlotID::Invalid(), STR_ORDER_WAIT_COUPLE_PARTNER_SLOT_ANY, INVALID_TRACE_RESTRICT_SLOT_ID.base()));
		for (auto &item : slots) {
			/* Leave out the entry which creates a new trace restrict slot, and the divider which
			 * separates it from the slots: the "any" entry above is in its place. */
			if (item->result == NEW_TRACE_RESTRICT_SLOT_ID.base()) continue;
			if (list.size() == 1 && item->result == -1) continue;
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the slot group the approaching train must hold a slot of. */
	DropDownList BuildPartnerSlotGroupList() const
	{
		const TraceRestrictSlotGroupID current = this->order->GetWaitCouplePartnerSlotGroup();

		int selected;
		DropDownList groups = GetSlotGroupDropDownList(this->target.owner, current, selected, this->target.ref_type);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == TraceRestrictSlotGroupID::Invalid(), STR_ORDER_COUPLE_ANY_GROUP, CPO_SLOT_GROUP_ANY));
		for (auto &item : groups) {
			list.push_back(std::move(item));
		}
		return list;
	}

	/** Build the dropdown which selects the vehicle group the approaching train must belong to. */
	DropDownList BuildPartnerGroupList() const
	{
		const GroupID current = this->order->GetWaitCouplePartnerGroup();

		int selected;
		/* The default group is left out: a train in the default group has no user-assigned group,
		 * so "any vehicle group" is the appropriate criterion for it. */
		DropDownList groups = GetGroupDropDownList(this->target.owner, current, selected, false, this->target.ref_type);

		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(current == GroupID::Invalid(), STR_ORDER_COUPLE_ANY_VEHICLE_GROUP, CPO_GROUP_ANY));
		for (auto &item : groups) {
			list.push_back(std::move(item));
		}
		return list;
	}

public:
	WaitCoupleOptionsWindow(WindowDesc &desc, const OrderCriteriaTarget &target, VehicleOrderID order_id) : Window(desc)
	{
		this->target = target;
		this->order_id = order_id;
		this->order_count = target.GetNumOrders();
		this->order = target.GetOrder(order_id);

		this->CreateNestedTree();
		/* Set the widget texts before the layout is computed, so that the dropdowns are sized to
		 * fit their current value. */
		this->UpdateWidgetTexts();
		this->FinishInitNested(target.window_number);
		if (target.vehicle == nullptr || target.vehicle->type != VehicleType::Train) {
			/* Standalone schedules have no train whose claim could be queried. */
			this->DisableWidget(WID_WCP_DIAGNOSTICS);
		}
		this->last_settings = this->GetSettings();
		this->owner = target.owner;
	}

	void Close(int data = 0) override
	{
		FocusWindowById(this->target.parent_class, this->target.window_number);
		this->Window::Close();
	}

	/**
	 * Refresh the widgets when the order changed. The order commands run asynchronously and do not
	 * invalidate this window, and the game may well be paused while the player edits, so this polls
	 * from the realtime tick (which runs regardless of the pause state).
	 */
	void OnRealtimeTick([[maybe_unused]] uint delta_ms) override
	{
		if (!this->CheckOrderStillValid()) {
			this->Close();
			return;
		}
		this->order = this->target.GetOrder(this->order_id);
		const SettingsSnapshot current = this->GetSettings();
		if (!(current == this->last_settings)) {
			this->last_settings = current;
			this->UpdateWidgetTexts();
			this->ReInit();
			this->SetDirty();
		}
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_WCP_SLOT:
				ShowDropDownList(this, this->BuildPartnerSlotList(), -1, WID_WCP_SLOT, 0,
						{DropDownOption::Filterable, DropDownOption::ClickOnly}, DDSF_SHARED);
				break;

			case WID_WCP_SLOT_GROUP:
				ShowDropDownList(this, this->BuildPartnerSlotGroupList(), -1, WID_WCP_SLOT_GROUP, 0);
				break;

			case WID_WCP_GROUP:
				ShowDropDownList(this, this->BuildPartnerGroupList(), -1, WID_WCP_GROUP, 0);
				break;

			case WID_WCP_SPLIT_PARTNER:
				this->ModifyOrder(MOF_WAIT_COUPLE_SPLIT_PARTNER, !this->order->RequiresSplitPartner());
				break;
			case WID_WCP_POWER_MODE: {
				static constexpr StringID choices[] = {STR_WAIT_COUPLE_POWER_ANY, STR_WAIT_COUPLE_POWER_GREATER, STR_WAIT_COUPLE_POWER_LESS, STR_WAIT_COUPLE_POWER_EQUAL};
				ShowDropDownMenu(this, choices, to_underlying(this->order->GetWaitCouplePowerMode()), widget, 0, 0);
				break;
			}
			case WID_WCP_POWER_VALUE:
				ShowQueryString(GetString(STR_JUST_INT, this->order->GetWaitCouplePowerValue()), GetEncodedString(STR_WAIT_COUPLE_POWER_QUERY), 6, this, CS_NUMERAL, {});
				break;
			case WID_WCP_TRACTION: {
				static constexpr StringID choices[] = {
					STR_WAIT_COUPLE_TRACTION_ANY, STR_WAIT_COUPLE_TRACTION_STEAM,
					STR_WAIT_COUPLE_TRACTION_DIESEL, STR_WAIT_COUPLE_TRACTION_ELECTRIC,
				};
				ShowDropDownMenu(this, choices, this->order->GetWaitCoupleTraction(), widget, 0, 0);
				break;
			}

			case WID_WCP_DIAGNOSTICS:
				if (this->target.vehicle != nullptr && this->target.vehicle->type == VehicleType::Train) {
					::ShowWaitCoupleDiagnostics(Train::From(this->target.vehicle)->Primary(), this->order, this->order_id);
				}
				break;

			case WID_WCP_CLOSE:
				this->Close();
				break;

			default:
				break;
		}
	}

	void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		switch (widget) {
			case WID_WCP_SLOT:
				/* The list works with raw slot ids; the "any" entry is the invalid slot sentinel. */
				this->ModifyOrder(MOF_WAIT_COUPLE_PARTNER_SLOT, static_cast<uint16_t>(index));
				break;

			case WID_WCP_SLOT_GROUP:
				/* The dropdown result is the raw slot group id; the order stores group id + 1
				 * with 0 meaning "any". */
				if (index == CPO_SLOT_GROUP_ANY) {
					this->ModifyOrder(MOF_WAIT_COUPLE_PARTNER_SLOT_GROUP, 0);
				} else if (index >= 0) {
					this->ModifyOrder(MOF_WAIT_COUPLE_PARTNER_SLOT_GROUP, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_WCP_GROUP:
				/* The dropdown result is the group id itself, except for the "any" entry; the order
				 * stores group id + 1 with 0 meaning "any". */
				if (index == CPO_GROUP_ANY) {
					this->ModifyOrder(MOF_WAIT_COUPLE_PARTNER_GROUP, 0);
				} else if (index >= 0) {
					this->ModifyOrder(MOF_WAIT_COUPLE_PARTNER_GROUP, static_cast<uint16_t>(index + 1));
				}
				break;

			case WID_WCP_POWER_MODE:
				this->ModifyOrder(MOF_WAIT_COUPLE_POWER_MODE, index);
				break;
			case WID_WCP_TRACTION:
				this->ModifyOrder(MOF_WAIT_COUPLE_TRACTION, static_cast<uint16_t>(index));
				break;

			default:
				break;
		}
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!str || str->empty()) return;
		auto hp = ParseInteger<uint>(*str);
		if (!hp || *hp > UINT16_MAX) {
			ShowErrorMessage(GetEncodedString(STR_WAIT_COUPLE_POWER_QUERY), {}, WarningLevel::Error);
			return;
		}
		this->ModifyOrder(MOF_WAIT_COUPLE_POWER_VALUE, *hp);
	}

	/**
	 * Show the name of the selected slot / slot group / vehicle group on its widget. The widget
	 * string mechanism is bypassed because the text carries a parameter.
	 */
	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_WCP_POWER_VALUE: return GetString(STR_WAIT_COUPLE_POWER_VALUE, this->order->GetWaitCouplePowerValue());
			case WID_WCP_SLOT: {
				const auto slot = this->order->GetWaitCouplePartnerSlot();
				return TraceRestrictSlot::IsValidID(slot) ? GetString(STR_TRACE_RESTRICT_SLOT_NAME, slot.base()) : GetString(STR_ORDER_WAIT_COUPLE_PARTNER_SLOT_ANY);
			}

			case WID_WCP_SLOT_GROUP: {
				const auto slot_group = this->order->GetWaitCouplePartnerSlotGroup();
				return TraceRestrictSlotGroup::IsValidID(slot_group) ? GetString(STR_TRACE_RESTRICT_SLOT_GROUP_NAME, slot_group.base()) : GetString(STR_ORDER_COUPLE_ANY_GROUP);
			}

			case WID_WCP_GROUP: {
				const auto group = this->order->GetWaitCouplePartnerGroup();
				return Group::IsValidID(group) ? GetString(STR_GROUP_NAME, group) : GetString(STR_ORDER_COUPLE_ANY_VEHICLE_GROUP);
			}

			default:
				return Window::GetWidgetString(widget, stringid);
		}
	}
};

/** Widgets of the wait-for-coupling criteria window. */
static constexpr NWidgetPart _nested_wait_couple_options_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_WCP_CAPTION), SetStringTip(STR_ORDER_WAIT_COUPLE_OPTIONS_CAPTION, STR_TOOLTIP_WINDOW_TITLE_DRAG_THIS),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(WWT_PANEL, Colours::Grey),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXTBTN, Colours::Grey, WID_WCP_SPLIT_PARTNER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_WAIT_COUPLE_SPLIT_PARTNER, STR_WAIT_COUPLE_SPLIT_PARTNER_TOOLTIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_WCP_SLOT_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_WAIT_COUPLE_PARTNER_SLOT_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_WCP_SLOT), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_WCP_SLOT_GROUP_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_WAIT_COUPLE_PARTNER_SLOT_GROUP_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_WCP_SLOT_GROUP), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_WCP_GROUP_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_WAIT_COUPLE_PARTNER_GROUP_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_WCP_GROUP), SetFill(0, 0), SetResize(0, 0),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid), SetFill(1, 0), SetStringTip(STR_WAIT_COUPLE_POWER_LABEL, STR_NULL),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_WCP_POWER_MODE),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_WCP_POWER_VALUE), SetMinimalSize(65, 0), SetStringTip(STR_WAIT_COUPLE_POWER_VALUE, STR_WAIT_COUPLE_POWER_QUERY),
		EndContainer(),
		NWidget(NWID_HORIZONTAL),
			NWidget(WWT_TEXT, Colours::Invalid, WID_WCP_TRACTION_LABEL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_WAIT_COUPLE_TRACTION_BUTTON, STR_WAIT_COUPLE_TRACTION_TOOLTIP),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_WCP_TRACTION), SetFill(0, 0), SetResize(0, 0), SetToolTip(STR_WAIT_COUPLE_TRACTION_TOOLTIP),
		EndContainer(),
		NWidget(NWID_HORIZONTAL), SetPIP(2, 4, 2),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_WCP_DIAGNOSTICS), SetFill(1, 0), SetResize(1, 0),
													SetStringTip(STR_COUPLE_DIAGNOSTIC_BUTTON, STR_WAIT_COUPLE_DIAGNOSTIC_TOOLTIP),
		EndContainer(),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_WCP_CLOSE), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_CARGO_TYPE_ORDERS_CLOSE_BUTTON, STR_TOOLTIP_CLOSE_WINDOW),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

/** Window description of the wait-for-coupling criteria window. */
static WindowDesc _wait_couple_options_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "wait_couple_criteria", 200, 118,
	WindowClass::VehicleWaitCoupleCriteria, WindowClass::VehicleOrders,
	WindowDefaultFlag::Construction,
	_nested_wait_couple_options_widgets
);

/**
 * Show the window with all selection criteria of a wait-for-coupling order.
 * @param parent The parent order window.
 * @param target The vehicle or standalone order list the order belongs to.
 * @param order_id Which order to edit.
 */
void ShowWaitCoupleOptionsWindow(Window *parent, const OrderCriteriaTarget &target, VehicleOrderID order_id)
{
	CloseWindowById(WindowClass::VehicleWaitCoupleCriteria, target.window_number);
	WaitCoupleOptionsWindow *w = new WaitCoupleOptionsWindow(_wait_couple_options_desc, target, order_id);
	w->parent = parent;
}

/** Order load types that could be given to station orders. */
static const StringID _station_load_types[][8][8] = {
	{
		/* No refitting. */
		{
			INVALID_STRING_ID,
			INVALID_STRING_ID,
			STR_ORDER_FULL_LOAD,
			STR_ORDER_FULL_LOAD_ANY,
			STR_ORDER_NO_LOAD,
			INVALID_STRING_ID,
			STR_ORDER_CARGO_TYPE_LOAD,
			INVALID_STRING_ID,
		}, {
			STR_ORDER_UNLOAD,
			INVALID_STRING_ID,
			STR_ORDER_UNLOAD_FULL_LOAD,
			STR_ORDER_UNLOAD_FULL_LOAD_ANY,
			STR_ORDER_UNLOAD_NO_LOAD,
			INVALID_STRING_ID,
			STR_ORDER_UNLOAD_CARGO_TYPE_LOAD,
			INVALID_STRING_ID,
		}, {
			STR_ORDER_TRANSFER,
			INVALID_STRING_ID,
			STR_ORDER_TRANSFER_FULL_LOAD,
			STR_ORDER_TRANSFER_FULL_LOAD_ANY,
			STR_ORDER_TRANSFER_NO_LOAD,
			INVALID_STRING_ID,
			STR_ORDER_TRANSFER_CARGO_TYPE_LOAD,
			INVALID_STRING_ID,
		}, {
			/* Unload and transfer do not work together. */
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
		}, {
			STR_ORDER_NO_UNLOAD,
			INVALID_STRING_ID,
			STR_ORDER_NO_UNLOAD_FULL_LOAD,
			STR_ORDER_NO_UNLOAD_FULL_LOAD_ANY,
			STR_ORDER_NO_UNLOAD_NO_LOAD,
			INVALID_STRING_ID,
			STR_ORDER_NO_UNLOAD_CARGO_TYPE_LOAD,
			INVALID_STRING_ID,
		}, {
			STR_ORDER_CARGO_TYPE_UNLOAD,
			INVALID_STRING_ID,
			STR_ORDER_CARGO_TYPE_UNLOAD_FULL_LOAD,
			STR_ORDER_CARGO_TYPE_UNLOAD_FULL_LOAD_ANY,
			STR_ORDER_CARGO_TYPE_UNLOAD_NO_LOAD,
			INVALID_STRING_ID,
			STR_ORDER_CARGO_TYPE_UNLOAD_CARGO_TYPE_LOAD,
			INVALID_STRING_ID,
		}, {
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
		}, {
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
		}
	}, {
		/* With auto-refitting. No loading and auto-refitting do not work together. */
		{
			STR_ORDER_AUTO_REFIT,
			INVALID_STRING_ID,
			STR_ORDER_FULL_LOAD_REFIT,
			STR_ORDER_FULL_LOAD_ANY_REFIT,
			INVALID_STRING_ID,
			INVALID_STRING_ID,
			STR_ORDER_CARGO_TYPE_LOAD_REFIT,
			INVALID_STRING_ID,
		}, {
			STR_ORDER_UNLOAD_REFIT,
			INVALID_STRING_ID,
			STR_ORDER_UNLOAD_FULL_LOAD_REFIT,
			STR_ORDER_UNLOAD_FULL_LOAD_ANY_REFIT,
			INVALID_STRING_ID,
			INVALID_STRING_ID,
			STR_ORDER_UNLOAD_CARGO_TYPE_LOAD_REFIT,
			INVALID_STRING_ID,
		}, {
			STR_ORDER_TRANSFER_REFIT,
			INVALID_STRING_ID,
			STR_ORDER_TRANSFER_FULL_LOAD_REFIT,
			STR_ORDER_TRANSFER_FULL_LOAD_ANY_REFIT,
			INVALID_STRING_ID,
			INVALID_STRING_ID,
			STR_ORDER_TRANSFER_CARGO_TYPE_LOAD_REFIT,
			INVALID_STRING_ID,
		}, {
			/* Unload and transfer do not work together. */
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
		}, {
			STR_ORDER_NO_UNLOAD_REFIT,
			INVALID_STRING_ID,
			STR_ORDER_NO_UNLOAD_FULL_LOAD_REFIT,
			STR_ORDER_NO_UNLOAD_FULL_LOAD_ANY_REFIT,
			INVALID_STRING_ID,
			INVALID_STRING_ID,
			STR_ORDER_NO_UNLOAD_CARGO_TYPE_LOAD_REFIT,
			INVALID_STRING_ID,
		}, {
			STR_ORDER_CARGO_TYPE_UNLOAD_REFIT,
			INVALID_STRING_ID,
			STR_ORDER_CARGO_TYPE_UNLOAD_FULL_LOAD_REFIT,
			STR_ORDER_CARGO_TYPE_UNLOAD_FULL_LOAD_ANY_REFIT,
			INVALID_STRING_ID,
			INVALID_STRING_ID,
			STR_ORDER_CARGO_TYPE_UNLOAD_CARGO_TYPE_LOAD_REFIT,
			INVALID_STRING_ID,
		}, {
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
		}, {
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
			INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID, INVALID_STRING_ID,
		}
	}
};

static const StringID _order_non_stop_dropdown[] = {
	STR_ORDER_GO_TO,
	STR_ORDER_GO_NON_STOP_TO,
	STR_ORDER_GO_VIA,
	STR_ORDER_GO_NON_STOP_VIA,
};

static const StringID _order_full_load_dropdown[] = {
	STR_ORDER_DROP_LOAD_IF_POSSIBLE,
	STR_EMPTY,
	STR_ORDER_DROP_FULL_LOAD_ALL,
	STR_ORDER_DROP_FULL_LOAD_ANY,
	STR_ORDER_DROP_NO_LOADING,
	STR_EMPTY,
	STR_ORDER_DROP_CARGO_TYPE_LOAD,
};

static const StringID _order_unload_dropdown[] = {
	STR_ORDER_DROP_UNLOAD_IF_ACCEPTED,
	STR_ORDER_DROP_UNLOAD,
	STR_ORDER_DROP_TRANSFER,
	STR_EMPTY,
	STR_ORDER_DROP_NO_UNLOADING,
	STR_ORDER_DROP_CARGO_TYPE_UNLOAD,
};

/**
 * Result values of the road vehicle transport (RoRo) entries which the order window appends to the
 * load and unload dropdowns, and to the manage-order dropdown of a road vehicle's own orders. The
 * values must not collide with the OrderLoadType/OrderUnloadType values used by the standard
 * entries.
 */
enum RVTransportDropDownResult {
	RVDD_TRANSPORT     = 0x100, ///< Open the window with the road vehicle transport (RoRo) selection criteria.
	RVDD_LOAD_ANY      = 0x101, ///< Carrier: load any road vehicles.
	RVDD_LOAD_MATCH    = 0x102, ///< Carrier: only load road vehicles heading for the carrier's next stop.
	RVDD_LOAD_WAIT     = 0x103, ///< Carrier: keep waiting until road vehicles have been loaded.
	RVDD_UNLOAD        = 0x111, ///< Carrier: unload the road vehicles which want to get off here.
	RVDD_UNLOAD_ALL    = 0x112, ///< Carrier: unload every road vehicle here.
	RVDD_RV_WAIT       = 0x700, ///< Road vehicle: wait to be transported here. Kept out of the 0x1xx-0x6xx ranges used by the order management menu.
	RVDD_RV_UNLOAD     = 0x701, ///< Road vehicle: be unloaded here.
};

enum ExternalReturnDropDownResult {
	ERDD_RETURN_SAME = 0x800, ///< Return through the original entrance / departure airport.
	ERDD_RETURN_PICK = 0x801, ///< Pick an exit or airport on the map.
};

enum OrderDropDownID {
	ODDI_GO_TO,
	ODDI_GO_TO_NEAREST_DEPOT,
	ODDI_CONDITIONAL,
	ODDI_SHARE,
	ODDI_INSERT_FROM_VEHICLE,
	ODDI_TRY_ACQUIRE_SLOT,
	ODDI_EXECUTE_SCHEDULE,
	ODDI_RELEASE_SLOT,
	ODDI_RELEASE_SLOT_GROUP,
	ODDI_CHANGE_COUNTER,
	ODDI_LABEL_TEXT,
	ODDI_LABEL_DEPARTURES_VIA,
	ODDI_WAIT_FOR_COUPLE,
	ODDI_GO_TO_COUPLE,
	ODDI_DECOUPLE_SAME_DIR,
	ODDI_DECOUPLE_KEEP_LATENESS,
	ODDI_EXTERNAL_FLIGHT,
};

static const StringID _order_decouple_orders_drowdown[] = {
	/* Index must match _order_decouple_orders_drowdown_flags (value 2 is the
	 * retired ODOF_INHERIT_ORDERS and is not selectable). */
	STR_ORDERS_DECOUPLE_KEEP_ORDERS,          // 0
	STR_ORDERS_DECOUPLE_KEEP_ORDERS_NO_LOAD,  // 1
	STR_ORDERS_DECOUPLE_LOAD_AND_WAIT,        // 2
	STR_ORDERS_DECOUPLE_WAIT_FOR_COUPLE,      // 3
	STR_ORDERS_DECOUPLE_LOAD_AND_SCHEDULE,    // 4
	STR_ORDERS_DECOUPLE_EXECUTE_SCHEDULE,     // 5
};

/* Dropdown index -> OrderDecoupleOrdersFlags; the dropdown skips the retired value 2. */
static const OrderDecoupleOrdersFlags _order_decouple_orders_drowdown_flags[] = {
	ODOF_KEEP_ORDERS,
	ODOF_KEEP_ORDERS_NO_LOAD,
	ODOF_LOAD_AND_WAIT,
	ODOF_WAIT_FOR_COUPLE,
	ODOF_LOAD_AND_SCHEDULE,
	ODOF_EXECUTE_SCHEDULE,
};

static_assert(lengthof(_order_decouple_orders_drowdown) == lengthof(_order_decouple_orders_drowdown_flags));

/**
 * Get the dropdown index of a decouple orders flag, so the current selection
 * can be marked when the dropdown is opened.
 */
static int DecoupleOrdersDropdownIndex(OrderDecoupleOrdersFlags flag)
{
	for (uint i = 0; i < lengthof(_order_decouple_orders_drowdown_flags); i++) {
		if (_order_decouple_orders_drowdown_flags[i] == flag) return i;
	}
	return 0; // Unreachable: the order accessors clamp to a valid flag.
}

static const StringID _order_manage_list_dropdown[] = {
	STR_ORDER_REVERSE_ORDER_LIST,
	STR_ORDER_APPEND_REVERSED_ORDER_LIST,
	STR_ORDER_EXPORT_ORDER_LIST,
	STR_ORDER_IMPORT_ORDER_LIST_REPLACE,
	STR_ORDER_IMPORT_ORDER_LIST_APPEND,
	STR_ORDER_IMPORT_ORDER_LIST_APPEND_REVERSED
};

struct OrdersWindow;

void ShowDecoupleSchedulePicker(OrdersWindow &w, bool first, OrderDecoupleOrdersFlags type, SchedulePickerMode mode);

/** Capture modifiers at click time, before the dropdown's delayed select callback.
 * Either the part button or the subsequent schedule action can supply the modifier. */
struct DecoupleScheduleActionItem : DropDownListCheckedItem {
	using DropDownListCheckedItem::DropDownListCheckedItem;
	const SchedulePickerMode opening_mode = GetSchedulePickerMode(_shift_pressed, _ctrl_pressed);

	int OnClick(const Rect &, const Point &) const override
	{
		return to_underlying(GetSchedulePickerMode(_shift_pressed, _ctrl_pressed, this->opening_mode));
	}
};

/** Variables for conditional orders; this defines the order of appearance in the dropdown box */
static const OrderConditionVariable _order_conditional_variable[] = {
	OrderConditionVariable::LoadPercentage,
	OrderConditionVariable::CargoLoadPercentage,
	OrderConditionVariable::Reliability,
	OrderConditionVariable::MaxReliability,
	OrderConditionVariable::MaxSpeed,
	OrderConditionVariable::Age,
	OrderConditionVariable::RemainingLifetime,
	OrderConditionVariable::RequiresService,
	OrderConditionVariable::CargoWaiting,
	OrderConditionVariable::CargoWaitingAmount,
	OrderConditionVariable::CargoWaitingAmountPercentage,
	OrderConditionVariable::CargoAcceptance,
	OrderConditionVariable::FreePlatforms,
	OrderConditionVariable::SlotOccupancy,
	OrderConditionVariable::VehicleInSlot,
	OrderConditionVariable::VehicleInSlotGroup,
	OrderConditionVariable::CoupleTargetSlot,
	OrderConditionVariable::CounterValue,
	OrderConditionVariable::TimeDate,
	OrderConditionVariable::Timetable,
	OrderConditionVariable::DispatchSlot,
	OrderConditionVariable::Percent,
	OrderConditionVariable::DrivingBackwards,
	OrderConditionVariable::DecouplePart,
	OrderConditionVariable::Unconditionally,
};

static const StringID _order_conditional_condition[] = {
	STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS,
	STR_ORDER_CONDITIONAL_COMPARATOR_NOT_EQUALS,
	STR_ORDER_CONDITIONAL_COMPARATOR_LESS_THAN,
	STR_ORDER_CONDITIONAL_COMPARATOR_LESS_EQUALS,
	STR_ORDER_CONDITIONAL_COMPARATOR_MORE_THAN,
	STR_ORDER_CONDITIONAL_COMPARATOR_MORE_EQUALS,
	STR_ORDER_CONDITIONAL_COMPARATOR_IS_TRUE,
	STR_ORDER_CONDITIONAL_COMPARATOR_IS_FALSE,
};

static const StringID _order_conditional_condition_has[] = {
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS_NO,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS_LESS_THAN,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS_LESS_EQUALS,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS_MORE_THAN,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS_MORE_EQUALS,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS,
	STR_ORDER_CONDITIONAL_COMPARATOR_HAS_NO,
};

static const StringID _order_conditional_condition_accepts[] = {
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_ACCEPTS,
	STR_ORDER_CONDITIONAL_COMPARATOR_DOES_NOT_ACCEPT,
};

static const StringID _order_conditional_condition_occupancy[] = {
	STR_ORDER_CONDITIONAL_COMPARATOR_OCCUPANCY_EMPTY,
	STR_ORDER_CONDITIONAL_COMPARATOR_OCCUPANCY_NOT_EMPTY,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_FULLY_OCCUPIED,
	STR_ORDER_CONDITIONAL_COMPARATOR_NOT_YET_FULLY_OCCUPIED,
};

static const StringID _order_conditional_condition_is_in_slot[] = {
	STR_ORDER_CONDITIONAL_COMPARATOR_TRAIN_IN_ACQUIRE_SLOT,
	STR_ORDER_CONDITIONAL_COMPARATOR_TRAIN_NOT_IN_ACQUIRE_SLOT,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_TRAIN_IN_SLOT,
	STR_ORDER_CONDITIONAL_COMPARATOR_TRAIN_NOT_IN_SLOT,
};

static const StringID _order_conditional_condition_is_in_slot_non_train[] = {
	STR_ORDER_CONDITIONAL_COMPARATOR_VEHICLE_IN_ACQUIRE_SLOT,
	STR_ORDER_CONDITIONAL_COMPARATOR_VEHICLE_NOT_IN_ACQUIRE_SLOT,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_VEHICLE_IN_SLOT,
	STR_ORDER_CONDITIONAL_COMPARATOR_VEHICLE_NOT_IN_SLOT,
};

static const StringID _order_conditional_condition_dispatch_slot_first[] = {
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_FIRST,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_NOT_FIRST,
};

static const StringID _order_conditional_condition_dispatch_slot_last[] = {
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_LAST,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_NOT_LAST,
};

static const StringID _order_conditional_condition_dispatch_slot_tag[] = {
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_HAS_TAG,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_DOESNT_HAVE_TAG,
};

static const StringID _order_conditional_condition_dispatch_slot_route[] = {
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_NULL,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_USES_ROUTE,
	STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_DOESNT_USE_ROUTE,
};

extern uint ConvertSpeedToDisplaySpeed(uint speed, VehicleType type);
extern uint ConvertDisplaySpeedToSpeed(uint speed, VehicleType type);

static const StringID _order_depot_action_dropdown[] = {
	STR_ORDER_DROP_GO_ALWAYS_DEPOT,
	STR_ORDER_DROP_SERVICE_DEPOT,
	STR_ORDER_DROP_HALT_DEPOT,
	STR_ORDER_DROP_UNBUNCH,
	STR_ORDER_DROP_SELL_DEPOT,
	STR_EXTERNAL_TRIP_ACTION,
};

static int DepotActionStringIndex(const Order *order)
{
	if (order->IsExternalTripOrder()) return DA_EXTERNAL;
	if (order->GetDepotActionType() & ODATFB_SELL) {
		return DA_SELL;
	} else if (order->GetDepotActionType() & ODATFB_HALT) {
		return DA_STOP;
	} else if (order->GetDepotActionType() & ODATFB_UNBUNCH) {
		return DA_SERVICE;
	} else if (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) {
		return DA_SERVICE;
	} else {
		return DA_ALWAYS_GO;
	}
}

/**
 * With the train_no_depot_temporary_stop setting every train always stops in a depot, so the
 * depot action of a train order is fixed to "stop" and cannot be changed by the player.
 */
static bool IsDepotActionFixedToStop(const Vehicle *v, const Order *order)
{
	return _settings_game.vehicle.train_no_depot_temporary_stop &&
			v != nullptr && v->type == VehicleType::Train &&
			order != nullptr && order->IsType(OT_GOTO_DEPOT) && !order->IsExternalTripOrder();
}

static bool CanChooseExternalTrip(const Vehicle *v, const Order *order)
{
	if (!_settings_game.vehicle.external_connections || (v != nullptr && v->type != VehicleType::Train && v->type != VehicleType::Road && v->type != VehicleType::Ship) ||
			order == nullptr || !order->IsType(OT_GOTO_DEPOT) || (order->GetDepotActionType() & ODATFB_NEAREST_DEPOT)) return false;
	const Depot *depot = Depot::GetIfValid(order->GetDestination().ToDepotID());
	return depot != nullptr && Vehicle::IsExternalPortal(depot->xy);
}

static const StringID _order_refit_action_dropdown[] = {
	STR_ORDER_DROP_REFIT_AUTO,
	STR_ORDER_DROP_REFIT_AUTO_ANY,
};

static const StringID _order_time_date_dropdown[] = {
	STR_TRACE_RESTRICT_TIME_MINUTE,
	STR_TRACE_RESTRICT_TIME_HOUR,
	STR_TRACE_RESTRICT_TIME_HOUR_MINUTE,
	STR_TRACE_RESTRICT_TIME_DAY,
	STR_TRACE_RESTRICT_TIME_MONTH,
};

static const StringID _order_timetable_dropdown[] = {
	STR_TRACE_RESTRICT_TIMETABLE_LATENESS,
	STR_TRACE_RESTRICT_TIMETABLE_EARLINESS,
};

StringID OrderStringForVariable(const Vehicle *v, OrderConditionVariable ocv)
{
	if (ocv > OrderConditionVariable::End) return STR_UNDEFINED;
	const bool is_train = (v != nullptr && v->type == VehicleType::Train);
	if (ocv == OrderConditionVariable::VehicleInSlot && !is_train) return STR_ORDER_CONDITIONAL_VEHICLE_IN_SLOT;
	if (ocv == OrderConditionVariable::VehicleInSlotGroup && !is_train) return STR_ORDER_CONDITIONAL_VEHICLE_IN_SLOT_GROUP;

	static constexpr std::array<StringID, to_underlying(OrderConditionVariable::End)> ocv_names{
		STR_ORDER_CONDITIONAL_LOAD_PERCENTAGE,
		STR_ORDER_CONDITIONAL_RELIABILITY,
		STR_ORDER_CONDITIONAL_MAX_SPEED,
		STR_ORDER_CONDITIONAL_AGE,
		STR_ORDER_CONDITIONAL_REQUIRES_SERVICE,
		STR_ORDER_CONDITIONAL_UNCONDITIONALLY,
		STR_ORDER_CONDITIONAL_REMAINING_LIFETIME,
		STR_ORDER_CONDITIONAL_MAX_RELIABILITY,
		STR_ORDER_CONDITIONAL_CARGO_WAITING,
		STR_ORDER_CONDITIONAL_ACCEPTANCE_DROPDOWN,
		STR_ORDER_CONDITIONAL_FREE_PLATFORMS,
		STR_ORDER_CONDITIONAL_PERCENT,
		STR_ORDER_CONDITIONAL_SLOT_OCCUPANCY,
		STR_ORDER_CONDITIONAL_TRAIN_IN_SLOT,
		STR_ORDER_CONDITIONAL_CARGO_LOAD_PERCENTAGE,
		STR_ORDER_CONDITIONAL_CARGO_WAITING_AMOUNT,
		STR_ORDER_CONDITIONAL_COUNTER_VALUE,
		STR_ORDER_CONDITIONAL_TIME_DATE_VALUE,
		STR_ORDER_CONDITIONAL_TIMETABLE_STATE,
		STR_ORDER_CONDITIONAL_DISPATCH_SLOT,
		STR_ORDER_CONDITIONAL_CARGO_WAITING_AMOUNT_PERCENTAGE,
		STR_ORDER_CONDITIONAL_TRAIN_IN_SLOT_GROUP,
		STR_ORDER_CONDITIONAL_DRIVING_BACKWARDS,
		STR_ORDER_CONDITIONAL_DECOUPLE_PART,
		STR_ORDER_CONDITIONAL_COUPLE_TARGET_SLOT
	};
	return ocv_names[to_underlying(ocv)];
}

static StringID GetDepotOrderGoToString(const Order &order)
{
	if (order.GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) {
		return (order.GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) ? STR_ORDER_SERVICE_NON_STOP_AT : STR_ORDER_SERVICE_AT;
	} else {
		return (order.GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) ? STR_ORDER_GO_NON_STOP_TO : STR_ORDER_GO_TO;
	}
}

/**
 * Append the "(...)" group which the order list shows for a station order of a road vehicle carrier:
 * the road vehicle transport parts of the order (wait, load, unload) inside the parentheses,
 * followed by a single "(other options)" marker when selection criteria are set, instead of listing
 * every criterion in the order list. The group replaces the normal-cargo load/unload parentheses,
 * which for a carrier order would only say "no loading / no unloading".
 * @param line The line to append to.
 * @param order The station order.
 */
/** Standalone text of a normal-cargo load type, for the road vehicle transport order summary. */
static StringID RVTransportCargoLoadText(OrderLoadType load)
{
	switch (load) {
		case OrderLoadType::FullLoad:      return STR_ORDER_DROP_FULL_LOAD_ALL;
		case OrderLoadType::FullLoadAny:   return STR_ORDER_DROP_FULL_LOAD_ANY;
		case OrderLoadType::NoLoad:        return STR_ORDER_DROP_NO_LOADING;
		case OrderLoadType::CargoTypeLoad: return STR_ORDER_DROP_CARGO_TYPE_LOAD;
		default:                           return STR_ORDER_RV_CARGO_LOAD_DEFAULT; // LoadIfPossible
	}
}

/** Standalone text of a normal-cargo unload type, for the road vehicle transport order summary. */
static StringID RVTransportCargoUnloadText(OrderUnloadType unload)
{
	switch (unload) {
		case OrderUnloadType::Unload:          return STR_ORDER_DROP_UNLOAD;
		case OrderUnloadType::Transfer:        return STR_ORDER_DROP_TRANSFER;
		case OrderUnloadType::NoUnload:        return STR_ORDER_DROP_NO_UNLOADING;
		case OrderUnloadType::CargoTypeUnload: return STR_ORDER_DROP_CARGO_TYPE_UNLOAD;
		default:                               return STR_ORDER_RV_CARGO_UNLOAD_DEFAULT; // UnloadIfPossible
	}
}

static void AppendRVTransportOrderSummary(format_buffer &line, const Order &order)
{
	const uint8_t rvf = order.GetRVTransportFlags();
	line.push_back(' ');
	line.push_back('(');
	bool first = true;
	auto part = [&](StringID str) {
		if (str == INVALID_STRING_ID) return;
		if (!first) line.append(", ");
		first = false;
		line.append(GetString(str));
	};
	if ((rvf & ORVTF_WAIT) != 0) part(STR_ORDER_DROP_WAIT_FOR_ROAD_VEHICLES);
	/* The load side is either road vehicles or normal cargo (they are mutually exclusive); the
	 * normal-cargo side is shown with its own wording, so a mixed order shows both parts. */
	if ((rvf & ORVTF_LOAD) != 0) {
		part(((rvf & ORVTF_MATCH_DEST) != 0) ? STR_ORDER_DROP_RV_LOAD_NEXT : STR_ORDER_DROP_LOAD_ROAD_VEHICLES);
	} else {
		part(RVTransportCargoLoadText(order.GetLoadType()));
	}
	if ((rvf & ORVTF_UNLOAD) != 0) {
		part(((rvf & ORVTF_UNLOAD_ALL) != 0) ? STR_ORDER_DROP_UNLOAD_ALL_ROAD_VEHICLES : STR_ORDER_DROP_UNLOAD_ROAD_VEHICLES);
	} else {
		part(RVTransportCargoUnloadText(order.GetUnloadType()));
	}
	if (order.GetRVTransportLoadState() != RVTLS_ANY || order.GetRVTransportCargoMode() != RVTC_ANY ||
			order.GetRVTransportMinWait() != 0 || order.GetRVTransportSlot() != 0 || order.GetRVTransportSlotGroup() != 0 ||
			order.GetRVTransportGroup() != 0 || order.GetRVTransportMax() != 0) {
		line.push_back(' ');
		line.append(GetString(STR_ORDER_RV_TRANSPORT_MORE_OPTIONS));
	}
	line.push_back(')');
}

/**
 * Draws an order in order or timetable GUI
 * @param v Vehicle the order belongs to
 * @param order The order to draw
 * @param order_index Index of the order in the orders of the vehicle
 * @param y Y position for drawing
 * @param selected True, if the order is selected
 * @param timetable True, when drawing in the timetable GUI
 * @param left Left border for text drawing
 * @param middle X position between order index and order text
 * @param right Right border for text drawing
 */
/**
 * Build the "order index: name" label of a couple order's early check point.
 * Looks for the station/waypoint order before the couple order that references
 * the check point, so the label tracks the list like the selection dropdown.
 * Falls back to the bare station/waypoint name, and to a "missing" note when
 * neither the owning order nor the location exists anymore.
 * @param orders the order list being displayed (may be nullptr for standalone use).
 * @param order_index index of the displayed couple order within \a orders.
 * @param order the GOTO_COUPLE order to label.
 * @return formatted parameter for STR_ORDER_COUPLE_CHECK_AT.
 */
static std::string GetCoupleCheckPointLabel(const OrderList *orders, int order_index, const Order &order)
{
	const StationID station = order.GetCoupleCheckPoint();
	if (orders != nullptr) {
		for (int i = 0; i < order_index; ++i) {
			const Order *point = orders->GetOrderAt(i);
			if (point == nullptr || (!point->IsType(OT_GOTO_STATION) && !point->IsType(OT_GOTO_WAYPOINT))) continue;
			if (point->GetDestination().ToStationID() != station) continue;
			std::string name = GetString(point->IsType(OT_GOTO_WAYPOINT) ? STR_WAYPOINT_NAME : STR_STATION_NAME, station);
			return GetString(STR_ORDER_INDEX, i + 1) + name;
		}
	}
	if (Waypoint::IsValidID(station)) return GetString(STR_WAYPOINT_NAME, station);
	if (Station::IsValidID(station)) return GetString(STR_STATION_NAME, station);
	return GetString(STR_ORDER_COUPLE_CHECK_MISSING);
}

void DrawOrderString(const Vehicle *v, const Order *order, int order_index, int y, bool selected, bool timetable, int left, int middle, int right, bool dispatch_enabled, const OrderList *orders)
{
	bool rtl = _current_text_dir == TD_RTL;

	SpriteID sprite = rtl ? SPR_ARROW_LEFT : SPR_ARROW_RIGHT;
	Dimension sprite_size = GetSpriteSize(sprite);
	if (v != nullptr && v->cur_real_order_index == order_index) {
		/* Draw two arrows before the next real order. */
		DrawSprite(sprite, PAL_NONE, rtl ? right -     sprite_size.width : left,                     y + ((int)GetCharacterHeight(FontSize::Normal) - (int)sprite_size.height) / 2);
		DrawSprite(sprite, PAL_NONE, rtl ? right - 2 * sprite_size.width : left + sprite_size.width, y + ((int)GetCharacterHeight(FontSize::Normal) - (int)sprite_size.height) / 2);
	} else if (v != nullptr && v->cur_implicit_order_index == order_index) {
		/* Draw one arrow before the next implicit order; the next real order will still get two arrows. */
		DrawSprite(sprite, PAL_NONE, rtl ? right -     sprite_size.width : left,                     y + ((int)GetCharacterHeight(FontSize::Normal) - (int)sprite_size.height) / 2);
	}

	ExtendedTextColour colour{TextColour::Black};
	if (order->IsType(OT_IMPLICIT)) {
		colour = ExtendedTextColour{selected ? TextColour::Silver : TextColour::Grey, ExtendedTextColourFlag::NoShade};
	} else {
		if (selected) {
			colour = TextColour::White;
		} else {
			Colours order_colour = order->GetColour();
			if (order_colour != Colours::Invalid) colour = _colour_value[order_colour];
		}
	}

	DrawString(left, rtl ? right - 2 * sprite_size.width - 3 : middle, y, GetString(STR_ORDER_INDEX, order_index + 1), colour, AlignmentH::ForceRight);

	bool timetable_wait_time_valid = false;
	format_buffer line;

	switch (order->GetType()) {
		case OT_DUMMY:
			AppendStringInPlace(line, STR_INVALID_ORDER);
			break;

		case OT_IMPLICIT:
			AppendStringInPlace(line, STR_ORDER_GO_TO_STATION, STR_ORDER_GO_TO, order->GetDestination().ToStationID());
			if (!timetable) AppendStringInPlace(line, STR_ORDER_IMPLICIT);
			break;

		case OT_GOTO_STATION: {
			OrderLoadType load = order->GetLoadType();
			OrderUnloadType unload = order->GetUnloadType();
			const Station *dest_station = Station::GetIfValid(order->GetDestination().ToStationID());
			bool valid_station = order->IsExternalFlightOrder() || dest_station == nullptr || ((v != nullptr) ? CanVehicleUseStation(v, dest_station) : true);

			if (order->IsExternalFlightOrder()) {
				const auto *city = ExternalCity::GetIfValid(GetExternalOrderCity(*order));
				AppendStringInPlace(line, STR_EXTERNAL_GO_TO_CITY, city == nullptr ? GetString(STR_EXTERNAL_FLIGHT_CITY_UNDEFINED) : std::string(city->name));
				if (Station::IsValidID(order->GetExternalReturnAirport())) AppendStringInPlace(line, STR_EXTERNAL_FLIGHT_RETURN_SUFFIX, order->GetExternalReturnAirport());
			} else AppendStringInPlace(line, valid_station ? STR_ORDER_GO_TO_STATION : STR_ORDER_GO_TO_STATION_CAN_T_USE_STATION,
					STR_ORDER_GO_TO + ((v == nullptr || v->IsGroundVehicle()) ? order->GetNonStopType() : 0),
					order->GetDestination().ToStationID());

			/* A fixed-wing aircraft whose destination airport has no landing-enabled
			 * runway long enough for its speed gets a red warning appended to the order. */
			if (valid_station && v != nullptr && v->type == VehicleType::Aircraft) {
				const Aircraft *ac = Aircraft::From(v);
				const Station *dst = Station::GetIfValid(order->GetDestination().ToStationID());
				if (!ac->IsHelicopter() && dst != nullptr && IsValidTile(dst->airport.tile) &&
						GetStationMaxLandingRunwayLength(dst) < GetAircraftRequiredRunwayLength(ac)) {
					line.push_back(' ');
					AppendStringInPlace(line, STR_ORDER_RUNWAY_TOO_SHORT);
				}
			}

			if (timetable) {
				/* Show only wait time in the timetable window. */
				if (order->GetWaitTime() > 0 || order->IsWaitTimetabled()) {
					auto [str, value] = GetTimetableParameters(order->GetWaitTime());
					AppendStringInPlace(line, order->IsWaitTimetabled() ? STR_TIMETABLE_STAY_FOR : STR_TIMETABLE_STAY_FOR_ESTIMATED, str, value);
				}
				timetable_wait_time_valid = true;
			} else {
				/* Show non-stop, refit and stop location only in the order window. */
				/* The road vehicle transport feature has two independent sets of bits, so an order can
				 * carry both readings at once: the carrier ones (load/unload road vehicles) are
				 * summarised in the parentheses below, the road vehicle's own ones ("wait to be
				 * transported" / "be unloaded here") as a suffix. Which of them has any effect
				 * depends on the vehicle running the order; a vehicle-less standalone/shared order
				 * list simply shows what it carries. */
				const uint8_t rvf = order->GetRVTransportFlags();
				const bool rv_transport = (rvf & (ORVTF_LOAD | ORVTF_UNLOAD)) != 0;
				const bool rv_own = (rvf & (ORVTF_OWN_WAIT | ORVTF_OWN_UNLOAD)) != 0;

				if (!(order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) {
					if (rv_transport) {
						/* A road vehicle carrier's order shows its road vehicle transport parts
						 * inside the parentheses instead of the normal-cargo load/unload text. */
						AppendRVTransportOrderSummary(line, *order);
					} else {
						StringID str = _station_load_types[order->IsRefit()][to_underlying(unload)][to_underlying(load)];
						if (str != INVALID_STRING_ID) {
							if (order->IsRefit()) {
								AppendStringInPlace(line, str, order->IsAutoRefit() ? STR_ORDER_AUTO_REFIT_ANY : CargoSpec::Get(order->GetRefitCargo())->name);
							} else {
								AppendStringInPlace(line, str);
							}
						}
					}
				}

				if ((v == nullptr || v->type == VehicleType::Train) && (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) == 0) {
					/* Only show the stopping location if other than the default chosen by the player. */
					if (!_settings_client.gui.hide_default_stop_location || order->GetStopLocation() != _settings_client.gui.stop_location) {
						AppendStringInPlace(line, STR_ORDER_STOP_LOCATION_NEAR_END + to_underlying(order->GetStopLocation()));
					}
				}
				if (order->GetDecouple() == ODF_DECOUPLE) {
					line.push_back(' ');
					AppendStringInPlace(line, STR_ORDER_DECOUPLE);
				}
				if ((v != nullptr && v->type == VehicleType::Road) && order->GetRoadVehTravelDirection() != DiagDirection::Invalid) {
					line.push_back(' ');
					AppendStringInPlace(line, STR_ORDER_RV_DIR_NE + to_underlying(order->GetRoadVehTravelDirection()));
				}

				/* RoRo: the road vehicle's own "wait to be transported" / "be unloaded here" toggles as
				 * a suffix. A carrier's own road vehicle transport parts are already in the
				 * parentheses above, and its selection criteria are only shown as the "(other
				 * options)" marker (see AppendRVTransportOrderSummary). */
				if (rv_own) {
					if ((rvf & ORVTF_OWN_WAIT) != 0) {
						line.push_back(' ');
						AppendStringInPlace(line, STR_ORDER_DROP_WAIT_TO_BE_TRANSPORTED);
					}
					if ((rvf & ORVTF_OWN_UNLOAD) != 0) {
						line.push_back(' ');
						AppendStringInPlace(line, STR_ORDER_DROP_BE_UNLOADED_HERE);
					}
				}
			}
			break;
		}

		case OT_GOTO_DEPOT: {
			/* For standalone lists derive the depot wording from the depot tile. */
			VehicleType dvt = v != nullptr ? v->type : VehicleType::Train;
			if (v == nullptr) {
				const Depot *dep = Depot::GetIfValid(order->GetDestination().ToDepotID());
				if (dep != nullptr && dep->IsBuried()) {
					dvt = GetDepotVehicleType(*dep);
				} else if (dep != nullptr && !dep->IsBuried()) {
					TileIndex dt = dep->xy;
					if (IsHangarTile(dt))               dvt = VehicleType::Aircraft;
					else if (IsShipDepotTile(dt))       dvt = VehicleType::Ship;
					else if (IsRoadDepotTile(dt))       dvt = VehicleType::Road;
					else                                dvt = VehicleType::Train;
				}
			}
			if (order->IsExternalTripOrder()) {
				const Depot *portal = Depot::GetIfValid(order->GetDestination().ToDepotID());
				const ExternalCity *city = portal == nullptr ? nullptr : ExternalCity::GetIfValid(GetExternalCityForEntrance(portal->xy));
				if (city != nullptr) AppendStringInPlace(line, STR_EXTERNAL_GO_TO_CITY, city->name);
				else AppendStringInPlace(line, STR_EXTERNAL_GO_TO_UNASSIGNED);
				if (!timetable) {
					const StringID policy = _station_load_types[order->IsRefit()][to_underlying(order->GetUnloadType())][to_underlying(order->GetLoadType())];
					if (policy != INVALID_STRING_ID) {
						if (order->IsRefit()) AppendStringInPlace(line, policy, order->IsAutoRefit() ? STR_ORDER_AUTO_REFIT_ANY : CargoSpec::Get(order->GetRefitCargo())->name);
						else AppendStringInPlace(line, policy);
					}
				}
				if (const Depot *exit=Depot::GetIfValid(order->GetExternalReturnDepot());exit!=nullptr&&Depot::IsExternalConnection(exit->xy)) {
					const ExternalCity *return_city=ExternalCity::GetIfValid(GetExternalCityForEntrance(exit->xy));
					AppendStringInPlace(line,STR_EXTERNAL_RETURN_SUFFIX,return_city==nullptr?GetString(STR_EXTERNAL_UNASSIGNED_CITY):std::string(return_city->name),TileX(exit->xy),TileY(exit->xy));
				}
			} else if (!(order->GetDepotActionType() & ODATFB_NEAREST_DEPOT)) {
				AppendStringInPlace(line, STR_ORDER_GO_TO_DEPOT_FORMAT, GetDepotOrderGoToString(*order), dvt, order->GetDestination().ToDepotID());
			} else if (dvt == VehicleType::Aircraft) {
				/* Going to the nearest hangar. */
				AppendStringInPlace(line, STR_ORDER_GO_TO_NEAREST_HANGAR_FORMAT, GetDepotOrderGoToString(*order));
			} else {
				/* Going to the nearest depot; standalone lists fall back to generic wording. */
				AppendStringInPlace(line, STR_ORDER_GO_TO_NEAREST_DEPOT_FORMAT, GetDepotOrderGoToString(*order),
						STR_ORDER_TRAIN_DEPOT + to_underlying(dvt));
			}

			if (!timetable && (order->GetDepotActionType() & ODATFB_SELL)) {
				AppendStringInPlace(line, STR_ORDER_SELL_ORDER);
			} else {
				/* Do not show stopping in the depot in the timetable window. */
				if (!timetable && ((order->GetDepotActionType() & ODATFB_HALT) || IsDepotActionFixedToStop(v, order))) {
					AppendStringInPlace(line, STR_ORDER_STOP_ORDER);
				}

				/* External orders already display their refit policy above, including
				 * CARGO_AUTO_REFIT, which is not an index into CargoSpec. */
				if (!timetable && order->IsRefit() && !order->IsExternalTripOrder()) {
					AppendStringInPlace(line, (order->GetDepotActionType() & ODATFB_HALT) ? STR_ORDER_REFIT_STOP_ORDER : STR_ORDER_REFIT_ORDER, CargoSpec::Get(order->GetRefitCargo())->name);
				}
			}

			if (timetable) {
				if (order->GetWaitTime() > 0 || order->IsWaitTimetabled()) {
					auto [str, value] = GetTimetableParameters(order->GetWaitTime());
					AppendStringInPlace(line, order->IsWaitTimetabled() ? STR_TIMETABLE_STAY_FOR : STR_TIMETABLE_STAY_FOR_ESTIMATED, str, value);
				}
				timetable_wait_time_valid = !(order->GetDepotActionType() & ODATFB_HALT);
			}

			/* Show unbunching depot in both order and timetable windows. */
			if (order->GetDepotActionType() & ODATFB_UNBUNCH) {
				AppendStringInPlace(line, STR_ORDER_WAIT_TO_UNBUNCH);
			}
			break;
		}

		case OT_GOTO_WAYPOINT: {
			StringID str = (order->GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS) ? STR_ORDER_GO_NON_STOP_TO_WAYPOINT : STR_ORDER_GO_TO_WAYPOINT;
			if (order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse)) str += STR_ORDER_GO_TO_WAYPOINT_REVERSE - STR_ORDER_GO_TO_WAYPOINT;
			AppendStringInPlace(line, str, order->GetDestination().ToStationID());
			if (timetable && order->IsWaitTimetabled()) {
				auto [str, value] = GetTimetableParameters(order->GetWaitTime());
				AppendStringInPlace(line, STR_TIMETABLE_STAY_FOR, str, value);
				timetable_wait_time_valid = true;
			}
			if (!timetable && v != nullptr && v->type == VehicleType::Road && order->GetRoadVehTravelDirection() != DiagDirection::Invalid) {
				line.push_back(' ');
				AppendStringInPlace(line, STR_ORDER_RV_DIR_NE + to_underlying(order->GetRoadVehTravelDirection()));
			}
			break;
		}

		case OT_CONDITIONAL: {
			auto get_station_params = [&order]() -> std::pair<StringParameter, StringParameter> {
				const Station *st = Station::GetIfValid(order->GetConditionStationID());
				if (st == nullptr) {
					return { STR_ORDER_CONDITIONAL_UNDEFINED_STATION, std::monostate{} };
				} else {
					return { STR_STATION_NAME, st->index };
				}
			};

			const OrderConditionVariable ocv = order->GetConditionVariable();
			/* handle some non-ordinary cases separately */
			if (ocv == OrderConditionVariable::Unconditionally) {
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_UNCONDITIONAL, order->GetConditionSkipToOrder() + 1);
			} else if (ocv == OrderConditionVariable::Percent) {
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_PERCENT_DISPLAY, order->GetConditionSkipToOrder() + 1,
						order->GetConditionValue());
			} else if (ocv == OrderConditionVariable::FreePlatforms) {
				auto [str, value] = get_station_params();
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_FREE_PLATFORMS_DISPLAY,
						order->GetConditionSkipToOrder() + 1,
						str,
						value,
						STR_ORDER_CONDITIONAL_COMPARATOR_HAS + to_underlying(order->GetConditionComparator()),
						order->GetConditionValue());
			} else if (ocv == OrderConditionVariable::SlotOccupancy) {
				StringID comparator;
				switch (order->GetConditionComparator()) {
					case OrderConditionComparator::IsTrue:
					case OrderConditionComparator::IsFalse:
					case OrderConditionComparator::Equal:
					case OrderConditionComparator::NotEqual: {
						comparator = _order_conditional_condition_occupancy[to_underlying(order->GetConditionComparator())];
						break;
					}
					default:
						NOT_REACHED();
				}
				if (TraceRestrictSlot::IsValidID(order->GetXData())) {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_SLOT,
							order->GetConditionSkipToOrder() + 1,
							order->GetXData(),
							comparator);
				} else {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_INVALID_SLOT,
							order->GetConditionSkipToOrder() + 1,
							STR_TRACE_RESTRICT_VARIABLE_UNDEFINED,
							comparator);
				}
			} else if (ocv == OrderConditionVariable::VehicleInSlot) {
				StringID comparator;
				switch (order->GetConditionComparator()) {
					case OrderConditionComparator::IsTrue:
					case OrderConditionComparator::IsFalse:
					case OrderConditionComparator::Equal:
					case OrderConditionComparator::NotEqual: {
						const StringID *strs = (v != nullptr && v->type == VehicleType::Train) ? _order_conditional_condition_is_in_slot : _order_conditional_condition_is_in_slot_non_train;
						comparator = strs[to_underlying(order->GetConditionComparator())];
						break;
					}
					default:
						NOT_REACHED();
				}
				if (TraceRestrictSlot::IsValidID(order->GetXData())) {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_IN_SLOT,
							order->GetConditionSkipToOrder() + 1,
							comparator,
							order->GetXData());
				} else {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_IN_INVALID_SLOT,
							order->GetConditionSkipToOrder() + 1,
							comparator,
							STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
				}
			} else if (ocv == OrderConditionVariable::VehicleInSlotGroup) {
				StringID comparator;
				switch (order->GetConditionComparator()) {
					case OrderConditionComparator::IsTrue:
					case OrderConditionComparator::IsFalse: {
						const StringID *strs = (v != nullptr && v->type == VehicleType::Train) ? _order_conditional_condition_is_in_slot : _order_conditional_condition_is_in_slot_non_train;
						comparator = strs[to_underlying(order->GetConditionComparator())];
						break;
					}
					default:
						NOT_REACHED();
				}
				if (TraceRestrictSlotGroup::IsValidID(order->GetXData())) {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_IN_SLOT_GROUP,
							order->GetConditionSkipToOrder() + 1,
							comparator,
							STR_TRACE_RESTRICT_SLOT_GROUP_NAME,
							order->GetXData());
				} else {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_IN_SLOT_GROUP,
							order->GetConditionSkipToOrder() + 1,
							comparator,
							STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED,
							std::monostate{});
				}
			} else if (ocv == OrderConditionVariable::CargoLoadPercentage) {
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_LOAD_PERCENTAGE_DISPLAY,
						order->GetConditionSkipToOrder() + 1,
						CargoSpec::Get(order->GetConditionValue())->name,
						STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator()),
						order->GetXData());
			} else if (ocv == OrderConditionVariable::CargoWaitingAmount || ocv == OrderConditionVariable::CargoWaitingAmountPercentage) {
				const bool percent_mode = (ocv == OrderConditionVariable::CargoWaitingAmountPercentage);
				std::array<StringParameter, 10> tmp_params{};

				tmp_params[0] = order->GetConditionSkipToOrder() + 1;
				tmp_params[1] = CargoSpec::Get(order->GetConditionValue())->name;
				std::tie(tmp_params[2], tmp_params[3]) = get_station_params();

				auto output_condition_value = [&](uint param_offset) {
					if (percent_mode) {
						bool refit = HasBit(order->GetXData2(), 16);
						StringID capacity_str = refit ? STR_ORDER_CONDITIONAL_CARGO_WAITING_PERCENT_CAPACITY_REFIT : STR_ORDER_CONDITIONAL_CARGO_WAITING_PERCENT_CAPACITY;
						_temp_special_strings[0] = GetString(capacity_str, order->GetXDataLow(), CargoSpec::Get(order->GetConditionValue())->name);
						tmp_params[param_offset] = SPECSTR_TEMP_START;
					} else {
						tmp_params[param_offset] = order->GetConditionValue();
						tmp_params[param_offset + 1] = order->GetXDataLow();
					}
				};

				StringID substr;
				if (!order->HasConditionViaStation()) {
					substr = percent_mode ? STR_ORDER_CONDITIONAL_CARGO_WAITING_GENERAL_DISPLAY : STR_ORDER_CONDITIONAL_CARGO_WAITING_AMOUNT_DISPLAY;
					tmp_params[4] = STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator());
					output_condition_value(5);
				} else {
					substr = percent_mode ? STR_ORDER_CONDITIONAL_CARGO_WAITING_GENERAL_VIA_DISPLAY : STR_ORDER_CONDITIONAL_CARGO_WAITING_AMOUNT_VIA_DISPLAY;
					const Station *via_st = Station::GetIfValid(order->GetConditionViaStationID());
					if (via_st == nullptr) {
						tmp_params[4] = STR_ORDER_CONDITIONAL_UNDEFINED_STATION;
					} else {
						tmp_params[4] = STR_STATION_NAME;
						tmp_params[5] = via_st->index;
					}
					tmp_params[6] = STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator());
					output_condition_value(7);
				}
				AppendStringWithArgsInPlace(line, substr, tmp_params);
			} else if (ocv == OrderConditionVariable::CounterValue) {
				if (TraceRestrictCounter::IsValidID(order->GetXDataHigh())) {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_COUNTER,
							order->GetConditionSkipToOrder() + 1,
							order->GetXDataHigh(),
							STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator()),
							order->GetXDataLow());
				} else {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_INVALID_COUNTER,
							order->GetConditionSkipToOrder() + 1,
							STR_TRACE_RESTRICT_VARIABLE_UNDEFINED,
							STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator()),
							order->GetXDataLow());
				}
			} else if (ocv == OrderConditionVariable::TimeDate) {
				AppendStringInPlace(line, (order->GetConditionValue() == TRTDVF_HOUR_MINUTE) ? STR_ORDER_CONDITIONAL_TIME_HHMM : STR_ORDER_CONDITIONAL_NUM,
						order->GetConditionSkipToOrder() + 1,
						STR_TRACE_RESTRICT_TIME_MINUTE_ITEM + order->GetConditionValue(),
						STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator()),
						order->GetXData());
			} else if (ocv == OrderConditionVariable::Timetable) {
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_TIMETABLE,
						order->GetConditionSkipToOrder() + 1,
						STR_TRACE_RESTRICT_TIMETABLE_LATENESS + order->GetConditionValue(),
						STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator()),
						order->GetXData());
			} else if (ocv == OrderConditionVariable::DispatchSlot) {
				const DispatchSchedule *selected_schedule = nullptr;
				uint16_t schedule_id = order->GetConditionDispatchScheduleID();
				std::string schedule_str;
				if (schedule_id != UINT16_MAX) {
					bool have_name = false;
					if (v != nullptr && schedule_id < v->orders->GetScheduledDispatchScheduleCount()) {
						const DispatchSchedule &ds = v->orders->GetDispatchScheduleByIndex(schedule_id);
						selected_schedule = &ds;
						if (!ds.ScheduleName().empty()) {
							schedule_str = ds.ScheduleName();
							have_name = true;
						}
					}
					if (!have_name) {
						schedule_str = GetString(STR_TIMETABLE_ASSIGN_SCHEDULE_ID, schedule_id + 1);
					}
				} else {
					schedule_str = GetString(STR_TIMETABLE_ASSIGN_SCHEDULE_NONE);
				}

				const uint16_t value = order->GetConditionValue();
				StringID cond_str;
				switch ((OrderDispatchConditionModes)GB(value, ODCB_MODE_START, ODCB_MODE_COUNT)) {
					case ODCM_FIRST_LAST:
						cond_str = STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_FIRST + ((order->GetConditionComparator() == OrderConditionComparator::IsFalse) ? 1 : 0) +
								(HasBit(value, ODFLCB_LAST_SLOT) ? 2 : 0);
						break;

					case OCDM_TAG: {
						StringID str = (order->GetConditionComparator() == OrderConditionComparator::IsFalse) ? STR_ORDER_CONDITIONAL_DISPATCH_SLOT_DOESNT_HAVE_TAG : STR_ORDER_CONDITIONAL_DISPATCH_SLOT_HAS_TAG;
						uint tag_id = GB(value, ODFLCB_TAG_START, ODFLCB_TAG_COUNT);
						std::string_view name;
						if (selected_schedule != nullptr) {
							name = selected_schedule->GetSupplementaryName(DispatchSchedule::SupplementaryNameType::DepartureTag, tag_id);
							if (!name.empty()) str++;
						}
						_temp_special_strings[0] = GetString(str, tag_id + 1, name);
						cond_str = SPECSTR_TEMP_START;
						break;
					}

					case OCDM_ROUTE_ID: {
						uint16_t route_id = order->GetXData2Low();
						uint stroffset = (order->GetConditionComparator() == OrderConditionComparator::IsFalse) ? 1 : 0;
						if (route_id == 0) {
							cond_str = STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_DEF_ROUTE + stroffset;
						} else {
							std::string_view name;
							if (selected_schedule != nullptr) {
								name = selected_schedule->GetSupplementaryName(DispatchSchedule::SupplementaryNameType::RouteID, route_id);
							}
							if (name.empty()) name = GetStringPtr(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED);
							_temp_special_strings[0] = GetString(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_ROUTE + stroffset, name);
							cond_str = SPECSTR_TEMP_START;
						}
						break;
					}

					default:
						cond_str = STR_UNDEFINED;
						break;
				}

				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_DISPATCH_SLOT_DISPLAY,
						order->GetConditionSkipToOrder() + 1,
						std::move(schedule_str),
						STR_TRACE_RESTRICT_DISPATCH_SLOT_NEXT + GB(value, ODCB_SRC_START, ODCB_SRC_COUNT),
						cond_str);
			} else if (ocv == OrderConditionVariable::CargoAcceptance) {
				auto [str, value] = get_station_params();
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_CARGO_ACCEPTANCE,
						order->GetConditionSkipToOrder() + 1,
						str,
						value,
						STR_ORDER_CONDITIONAL_COMPARATOR_ACCEPTS + to_underlying(order->GetConditionComparator()) - to_underlying(OrderConditionComparator::IsTrue),
						CargoSpec::Get(order->GetConditionValue())->name);
			} else if (ocv == OrderConditionVariable::CargoWaiting) {
				auto [str, value] = get_station_params();
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_CARGO_WAITING_DISPLAY,
						order->GetConditionSkipToOrder() + 1,
						str,
						value,
						STR_ORDER_CONDITIONAL_COMPARATOR_HAS + to_underlying(order->GetConditionComparator()) - to_underlying(OrderConditionComparator::IsTrue),
						CargoSpec::Get(order->GetConditionValue())->name);
			} else if (ocv == OrderConditionVariable::DecouplePart) {
				AppendStringInPlace(line, STR_ORDER_CONDITIONAL_DECOUPLE_PART_DISPLAY,
						order->GetConditionSkipToOrder() + 1,
						STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(order->GetConditionComparator()),
						STR_ORDER_CONDITIONAL_DECOUPLE_PART_NONE + order->GetConditionValue());
			} else if (ocv == OrderConditionVariable::CoupleTargetSlot) {
				const StringID comparator = STR_ORDER_CONDITIONAL_COMPARATOR_HAS + to_underlying(order->GetConditionComparator()) - to_underlying(OrderConditionComparator::IsTrue);
				if (order->GetConditionValue() == to_underlying(CoupleTargetSlotMode::SlotGroup)) {
					if (TraceRestrictSlotGroup::IsValidID(order->GetXDataLow())) {
						AppendStringInPlace(line, STR_ORDER_CONDITIONAL_COUPLE_TARGET_SLOT_GROUP_DISPLAY,
								order->GetConditionSkipToOrder() + 1,
								comparator,
								STR_TRACE_RESTRICT_SLOT_GROUP_NAME,
								order->GetXDataLow());
					} else {
						AppendStringInPlace(line, STR_ORDER_CONDITIONAL_COUPLE_TARGET_SLOT_GROUP_DISPLAY,
								order->GetConditionSkipToOrder() + 1,
								comparator,
								STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED,
								std::monostate{});
					}
				} else if (TraceRestrictSlot::IsValidID(order->GetXDataLow())) {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_COUPLE_TARGET_SLOT_DISPLAY,
							order->GetConditionSkipToOrder() + 1,
							comparator,
							order->GetXDataLow());
				} else {
					AppendStringInPlace(line, STR_ORDER_CONDITIONAL_COUPLE_TARGET_SLOT_INVALID,
							order->GetConditionSkipToOrder() + 1,
							comparator,
							STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
				}
			} else {
				OrderConditionComparator occ = order->GetConditionComparator();
				uint value = order->GetConditionValue();
				if (ocv == OrderConditionVariable::MaxSpeed) {
					value = ConvertSpeedToDisplaySpeed(value, v != nullptr ? v->type : VehicleType::Train);
				}
				AppendStringInPlace(line, (occ == OrderConditionComparator::IsTrue || occ == OrderConditionComparator::IsFalse) ? STR_ORDER_CONDITIONAL_TRUE_FALSE : STR_ORDER_CONDITIONAL_NUM,
						order->GetConditionSkipToOrder() + 1,
						(ocv == OrderConditionVariable::FreePlatforms) ? STR_ORDER_CONDITIONAL_NEXT_STATION : OrderStringForVariable(v, ocv),
						STR_ORDER_CONDITIONAL_COMPARATOR_EQUALS + to_underlying(occ),
						value);
			}

			if (timetable && (order->IsWaitTimetabled() || order->GetWaitTime() > 0)) {
				auto [str, value] = GetTimetableParameters(order->GetWaitTime());
				AppendStringInPlace(line, order->IsWaitTimetabled() ? STR_TIMETABLE_AND_TRAVEL_FOR : STR_TIMETABLE_AND_TRAVEL_FOR_ESTIMATED, str, value);
			}

			break;
		}

		case OT_SLOT: {
			StringID str;
			switch (order->GetSlotSubType()) {
				case OSST_RELEASE:
					str = STR_ORDER_RELEASE_SLOT;
					break;

				case OSST_TRY_ACQUIRE:
					str = STR_ORDER_TRY_ACQUIRE_SLOT;
					break;

				default:
					NOT_REACHED();
					break;
			}
			if (order->GetDestination() == INVALID_TRACE_RESTRICT_SLOT_ID) {
				AppendStringInPlace(line, str, STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED, std::monostate{});
			} else {
				AppendStringInPlace(line, str, STR_TRACE_RESTRICT_SLOT_NAME, order->GetDestination().base());
			}
			break;
		}

		case OT_SLOT_GROUP: {
			StringID str;
			switch (order->GetSlotGroupSubType()) {
				case OSGST_RELEASE:
					str = STR_ORDER_RELEASE_SLOT_GROUP;
					break;

				default:
					NOT_REACHED();
					break;
			}
			if (order->GetDestination() == INVALID_TRACE_RESTRICT_SLOT_GROUP) {
				AppendStringInPlace(line, str, STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED, std::monostate{});
			} else {
				StringID warning = GetSlotGroupWarning(order->GetDestination().ToSlotGroupID(), v != nullptr ? v->owner : OWNER_NONE);
				AppendStringInPlace(line, str, warning != STR_NULL ? warning : STR_TRACE_RESTRICT_SLOT_GROUP_NAME, order->GetDestination().base());
			}
			break;
		}

		case OT_COUNTER: {
			StringID str;
			switch (static_cast<TraceRestrictCounterCondOpField>(order->GetCounterOperation())) {
				case TRCCOF_INCREASE:
					str = STR_TRACE_RESTRICT_COUNTER_INCREASE_ITEM;
					break;

				case TRCCOF_DECREASE:
					str = STR_TRACE_RESTRICT_COUNTER_DECREASE_ITEM;
					break;

				case TRCCOF_SET:
					str = STR_TRACE_RESTRICT_COUNTER_SET_ITEM;
					break;

				default:
					NOT_REACHED();
					break;
			}
			if (order->GetDestination() == INVALID_TRACE_RESTRICT_COUNTER_ID) {
				AppendStringInPlace(line, str, STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED, std::monostate{}, order->GetXData());
			} else {
				AppendStringInPlace(line, str, STR_TRACE_RESTRICT_COUNTER_NAME, order->GetDestination(), order->GetXData());
			}
			break;
		}

		case OT_EXECUTE_SCHEDULE: {
			OrderListID target_id = order->GetDestination().ToOrderListID();
			const OrderList *target = OrderList::GetIfValid(target_id);
			if (target == nullptr) {
				AppendStringInPlace(line, STR_ORDER_EXECUTE_SCHEDULE_UNDEFINED, STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED, std::monostate{});
			} else {
				std::string name = target->GetName().empty() ? GetString(STR_ORDER_LIST_DEFAULT_NAME, target->index.base() + 1) : target->GetName();
				AppendStringInPlace(line, STR_ORDER_EXECUTE_SCHEDULE, name);
			}
			break;
		}

		case OT_LABEL: {
			auto get_destination_string = [&]() -> StringID {
				if (Waypoint::IsValidID(order->GetDestination().ToStationID())) {
					return STR_WAYPOINT_NAME;
				} else {
					return STR_STATION_NAME;
				}
			};
			switch (order->GetLabelSubType()) {
				case OLST_TEXT: {
					const char *text = order->GetLabelText();
					AppendStringInPlace(line, STR_ORDER_LABEL_TEXT, StrEmpty(text) ? "" : text);
					break;
				}

				case OLST_DEPARTURES_VIA:
					AppendStringInPlace(line, STR_ORDER_LABEL_DEPARTURES_VIA, STR_ORDER_LABEL_DEPARTURES_SHOW_AS_VIA,
							get_destination_string(), order->GetDestination().ToStationID());
					break;

				case OLST_DEPARTURES_REMOVE_VIA:
					AppendStringInPlace(line, STR_ORDER_LABEL_DEPARTURES_VIA, STR_ORDER_LABEL_DEPARTURES_REMOVE_VIA,
							get_destination_string(), order->GetDestination().ToStationID());
					break;

				case OLST_ERROR:
					switch (order->GetLabelError()) {
						case OrderLabelError::ParseError:
							AppendStringInPlace(line, STR_ORDER_PARSE_ERROR);
							break;

						default:
							AppendStringInPlace(line, STR_ORDER_UNKNOWN_ERROR);
							break;
					}
					break;

				default:
					AppendStringInPlace(line, STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED);
					break;
			}
			break;
		}

		case OT_GOTO_COUPLE: {
			std::vector<StringParameter> couple_params;
			if (const Station *cst = order->HasCoupleStation() ? Station::GetIfValid(order->GetCoupleStation()) : nullptr; cst != nullptr) {
				couple_params.emplace_back(STR_STATION_NAME);
				couple_params.emplace_back(cst->index);
			} else {
				/* The {STRING1} code always consumes one argument; pad so the
				 * following load-condition parameter keeps its position. */
				couple_params.emplace_back(STR_ORDER_COUPLE_ANY_STATION);
				couple_params.emplace_back(std::monostate{});
			}
			couple_params.emplace_back(STR_ORDER_COUPLE_ANY + to_underlying(order->GetCoupleLoad()));
			StringID couple_str = STR_ORDER_GO_TO_COUPLE;
			if (order->HasCoupleCargoType()) {
				couple_str = STR_ORDER_GO_TO_COUPLE_CARGO;
				couple_params.emplace_back(CargoSpec::Get(order->GetCoupleCargoType())->name);
			}
			AppendStringWithArgsInPlace(line, couple_str, couple_params);
			uint num_c = order->GetNumCouple();
			if (num_c > 0) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_UNITS, num_c);
			}
			if (order->HasCoupleSlot()) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SLOT, STR_TRACE_RESTRICT_SLOT_NAME, order->GetCoupleSlot().base());
			}
			if (order->HasCoupleSlotGroup()) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(order->GetCoupleSlotGroup());
				if (sg != nullptr) {
					AppendStringInPlace(line, STR_ORDER_COUPLE_SLOT_GROUP, STR_TRACE_RESTRICT_SLOT_GROUP_NAME, sg->index.base());
				}
			}
			if (order->HasCoupleGroup()) {
				const Group *g = Group::GetIfValid(order->GetCoupleGroup());
				if (g != nullptr) {
					AppendStringInPlace(line, STR_ORDER_COUPLE_GROUP, STR_GROUP_NAME, g->index);
				}
			}
			if (order->GetCoupleUseWaitingSchedule()) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_USE_WAITING_SCHEDULE_SUFFIX);
			}
			/* Compact speed suffix: collapsed bounds, or one entry per bound. */
			const uint8_t bound_min = to_underlying(OrderConditionComparator::MoreThanOrEqual) + 1;
			const uint8_t bound_max = to_underlying(OrderConditionComparator::LessThanOrEqual) + 1;
			const auto mode0 = order->GetCoupleSpeedBoundMode(0);
			const auto mode1 = order->GetCoupleSpeedBoundMode(1);
			const uint8_t cmp0 = order->GetCoupleSpeedComparator(0);
			const uint8_t cmp1 = order->GetCoupleSpeedComparator(1);
			if (mode0 == CoupleSpeedBoundMode::OwnMax && mode1 == CoupleSpeedBoundMode::OwnMax) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_OWN_BOTH);
			} else if (cmp0 == bound_min && cmp1 == bound_max && order->GetCoupleSpeedUnit(0) == order->GetCoupleSpeedUnit(1)) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_BOTH, order->GetCoupleSpeedValue(0), order->GetCoupleSpeedValue(1), GetVelocityUnitNameForCode(order->GetCoupleSpeedUnit(0)));
			} else if (mode0 == CoupleSpeedBoundMode::OwnMax && mode1 == CoupleSpeedBoundMode::Manual && cmp1 == bound_max) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_RANGE_OWN_FIRST, STR_ORDER_COUPLE_SPEED_OWN_PLAIN, order->GetCoupleSpeedValue(1), GetVelocityUnitNameForCode(order->GetCoupleSpeedUnit(1)));
			} else if (mode1 == CoupleSpeedBoundMode::OwnMax && mode0 == CoupleSpeedBoundMode::Manual && cmp0 == bound_min) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_RANGE_OWN_SECOND, order->GetCoupleSpeedValue(0), GetVelocityUnitNameForCode(order->GetCoupleSpeedUnit(0)), STR_ORDER_COUPLE_SPEED_OWN_PLAIN);
			} else {
				if (mode0 == CoupleSpeedBoundMode::OwnMax) {
					AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_OWN_MIN);
				} else if (cmp0 != 0) {
					AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_ONE, STR_TRACE_RESTRICT_CONDITIONAL_COMPARATOR_EQUALS + cmp0 - 1, order->GetCoupleSpeedValue(0), GetVelocityUnitNameForCode(order->GetCoupleSpeedUnit(0)));
				}
				if (mode1 == CoupleSpeedBoundMode::OwnMax) {
					AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_OWN_MAX);
				} else if (cmp1 != 0) {
					AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_ONE, STR_TRACE_RESTRICT_CONDITIONAL_COMPARATOR_EQUALS + cmp1 - 1, order->GetCoupleSpeedValue(1), GetVelocityUnitNameForCode(order->GetCoupleSpeedUnit(1)));
				}
			}
			/* A legacy relative condition not covered by the bound modes keeps its effect. */
			if ((order->GetCoupleRejectSlower() && mode1 != CoupleSpeedBoundMode::OwnMax) ||
					(order->GetCoupleRejectFaster() && mode0 != CoupleSpeedBoundMode::OwnMax)) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SPEED_SUFFIX_LEGACY);
			}

			if (order->HasCoupleServiceNumber()) {
				AppendStringInPlace(line, STR_ORDER_COUPLE_SERVICE_NUMBER_SUFFIX, std::string(order->GetCoupleServiceNumber()));
			}
			if (order->HasCoupleCheckPoint()) AppendStringInPlace(line, STR_ORDER_COUPLE_CHECK_AT, GetCoupleCheckPointLabel(orders, order_index, *order));
			break;
		}

		case OT_WAIT_COUPLE:
			AppendStringInPlace(line, STR_ORDER_WAIT_FOR_COUPLE);
			if (TraceRestrictSlot::IsValidID(order->GetWaitCoupleSlot())) AppendStringInPlace(line, STR_WAIT_COUPLE_SLOT_SUFFIX, order->GetWaitCoupleSlot().base());
			if (const uint16_t companies = order->GetWaitCoupleCompanyMask(); companies != 0) {
				for (uint8_t company = 0; company < MAX_COMPANIES; ++company) {
					if (!HasBit(companies, company)) continue;
					const CompanyID id{company};
					if (Company::IsValidID(id)) AppendStringInPlace(line, STR_WAIT_COUPLE_COMPANY_SUFFIX, id);
					else AppendStringInPlace(line, STR_WAIT_COUPLE_COMPANY_MISSING);
				}
			}
			if (order->GetWaitCoupleTraction() != 0) {
				AppendStringInPlace(line, STR_WAIT_COUPLE_TRACTION_SUFFIX, STR_WAIT_COUPLE_TRACTION_ANY + order->GetWaitCoupleTraction());
			}
			if (order->HasWaitCouplePartnerSlot()) AppendStringInPlace(line, STR_WAIT_COUPLE_PARTNER_SLOT_SUFFIX, order->GetWaitCouplePartnerSlot().base());
			if (order->RequiresSplitPartner()) AppendStringInPlace(line, STR_WAIT_COUPLE_SPLIT_PARTNER_SUFFIX);
			if (order->HasWaitCouplePartnerSlotGroup()) {
				const TraceRestrictSlotGroup *sg = TraceRestrictSlotGroup::GetIfValid(order->GetWaitCouplePartnerSlotGroup());
				if (sg != nullptr) AppendStringInPlace(line, STR_WAIT_COUPLE_PARTNER_SLOT_GROUP_SUFFIX, sg->index.base());
			}
			if (order->HasWaitCouplePartnerGroup()) {
				const Group *g = Group::GetIfValid(order->GetWaitCouplePartnerGroup());
				if (g != nullptr) AppendStringInPlace(line, STR_WAIT_COUPLE_PARTNER_GROUP_SUFFIX, STR_GROUP_NAME, g->index);
			}
			if (order->HasWaitCoupleStation() && Station::IsValidID(order->GetWaitCoupleStation())) AppendStringInPlace(line, STR_ORDER_WAIT_COUPLE_AT, order->GetWaitCoupleStation());
			break;

		case OT_DECOUPLE: {
			uint num_d = order->GetNumDecouple();
			auto decouple_orders_str = [&](OrderDecoupleOrdersFlags type, OrderListID schedule_id) -> std::string {
				switch (type) {
					case ODOF_KEEP_ORDERS: return GetString(STR_ORDER_DECOUPLE_KEEP_ORDERS);
					case ODOF_KEEP_ORDERS_NO_LOAD: return GetString(STR_ORDER_DECOUPLE_KEEP_ORDERS_NO_LOAD);
					case ODOF_WAIT_FOR_COUPLE: return GetString(STR_ORDER_DECOUPLE_WAIT_FOR_COUPLE);
					case ODOF_LOAD_AND_WAIT: return GetString(STR_ORDER_DECOUPLE_LOAD_AND_WAIT);
					case ODOF_EXECUTE_SCHEDULE:
					case ODOF_LOAD_AND_SCHEDULE: {
						const OrderList *ol = OrderList::GetIfValid(schedule_id);
						std::string name = (ol == nullptr || ol->GetName().empty()) ? GetString(STR_ORDER_LIST_DEFAULT_NAME, schedule_id.base() + 1) : ol->GetName();
						return GetString(type == ODOF_LOAD_AND_SCHEDULE ? STR_ORDER_DECOUPLE_LOAD_AND_SCHEDULE : STR_ORDER_DECOUPLE_USE_SCHEDULE, name);
					}
					default: NOT_REACHED();
				}
			};
			AppendStringInPlace(line, num_d == 0 ? STR_ORDER_DECOUPLE_DETAILS_AUTO : STR_ORDER_DECOUPLE_DETAILS, num_d,
					decouple_orders_str(order->GetDecoupleFirstOrdersType(), order->GetDecoupleFirstScheduleID()),
					decouple_orders_str(order->GetDecoupleSecondOrdersType(), order->GetDecoupleSecondScheduleID()));
			/* Each split part can independently keep the original direction. */
			if (order->GetDecoupleFirstSameDirExit()) AppendStringInPlace(line, STR_ORDER_DECOUPLE_SAME_DIR_FIRST);
			if (order->GetDecoupleSecondSameDirExit()) AppendStringInPlace(line, STR_ORDER_DECOUPLE_SAME_DIR_SECOND);
			if (order->GetDecoupleKeepLateness(true)) AppendStringInPlace(line, STR_ORDER_DECOUPLE_KEEP_LATENESS_FIRST);
			if (order->GetDecoupleKeepLateness(false)) AppendStringInPlace(line, STR_ORDER_DECOUPLE_KEEP_LATENESS_SECOND);
			break;
		}

		default: NOT_REACHED();
	}

	/* Check range for aircraft. */
	if (v != nullptr && v->type == VehicleType::Aircraft && Aircraft::From(v)->GetRange() > 0 && order->IsGotoOrder()) {
		const Order *next = v->orders->GetNext(order);
		if (GetOrderDistance(order, next, v) > Aircraft::From(v)->acache.cached_max_range_sqr) {
			AppendStringInPlace(line, STR_ORDER_OUT_OF_RANGE);
		}
	}

	if (timetable && timetable_wait_time_valid && order->GetLeaveType() != OLT_NORMAL) {
		AppendStringInPlace(line, STR_TIMETABLE_LEAVE_EARLY_ORDER + order->GetLeaveType() - OLT_LEAVE_EARLY);
	}

	if (!timetable && order->IsServiceNumberChangePoint()) {
		if (order->GetServiceNumberMode() == 1) AppendStringInPlace(line, STR_ORDER_SERVICE_SUFFIX, order->GetServiceNumber());
		if (order->GetServiceNumberMode() == 2) AppendStringInPlace(line, STR_ORDER_SERVICE_DISPATCH_SUFFIX);
	}
	if (!timetable && order->IsType(OT_GOTO_WAYPOINT) && order->GetWaypointFlags().Test(OrderWaypointFlag::Stop)) AppendStringInPlace(line, STR_ORDER_WAYPOINT_STOP_SUFFIX);
	int edge = DrawString(rtl ? left : middle, rtl ? middle : right, y, line, colour);
	line.clear();

	if (dispatch_enabled && order->IsScheduledDispatchOrder(false) && edge != 0 && orders != nullptr) {
		StringID str = (order->IsWaitTimetabled() || !timetable) ? STR_TIMETABLE_SCHEDULED_DISPATCH_ORDER : STR_TIMETABLE_SCHEDULED_DISPATCH_ORDER_NO_WAIT_TIME;
		const DispatchSchedule &ds = orders->GetDispatchScheduleByIndex(order->GetDispatchScheduleIndex());
		if (!ds.ScheduleName().empty()) {
			AppendStringInPlace(line, str, STR_TIMETABLE_SCHEDULED_DISPATCH_ORDER_NAMED_SCHEDULE, ds.ScheduleName());
		} else {
			AppendStringInPlace(line, str, orders->GetScheduledDispatchScheduleCount() > 1 ? STR_TIMETABLE_SCHEDULED_DISPATCH_ORDER_SCHEDULE_INDEX : STR_EMPTY,
					order->GetDispatchScheduleIndex() + 1);
		}
		edge = DrawString(rtl ? left : edge + 3, rtl ? edge - 3 : right, y, line, colour);
	}

	if (timetable && (timetable_wait_time_valid || order->IsType(OT_CONDITIONAL)) && order->IsWaitFixed() && edge != 0) {
		Dimension lock_d = GetSpriteSize(SPR_LOCK);
		DrawPixelInfo tmp_dpi;
		if (FillDrawPixelInfo(&tmp_dpi, rtl ? left : middle, y, rtl ? middle - left : right - middle, lock_d.height)) {
			AutoRestoreBackup dpi_backup(_cur_dpi, &tmp_dpi);

			DrawSprite(SPR_LOCK, PAL_NONE, rtl ? edge - 3 - lock_d.width - left : edge + 3 - middle, 0);
		}
	}
}

static void MakeBuriedDepotOrder(Order &order, const Depot &depot)
{
	order.MakeGoToDepot(depot.index, {OrderDepotTypeFlag::PartOfOrders},
			(_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) ? ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS : ONSF_STOP_EVERYWHERE);
	if (_ctrl_pressed) order.SetDepotOrderType({OrderDepotTypeFlag::PartOfOrders, OrderDepotTypeFlag::Service});
}

/**
 * Get the order command a vehicle can do in a given tile.
 * @param v Vehicle involved.
 * @param tile Tile being queried.
 * @return The order associated to vehicle v in given tile (or empty order if vehicle can do nothing in the tile).
 */
static const BaseStation *GetBridgeOrderTarget(TileIndex tile, bool select_deck)
{
	if (!select_deck && IsTileType(tile, TileType::Station)) return nullptr;
	if (select_deck) {
		if (const auto *wp = GetBridgeWaypoint(tile)) return wp;
	}
	if (const Station *st = GetBridgePlatform(tile)) return st;
	if (const auto *st = GetBridgePlatformByRamp(tile)) return st;
	return GetBridgeWaypointByRamp(tile);
}

static Order MakeRailWaypointOrder(StationID id)
{
	Order order;
	order.MakeGoToWaypoint(id);
	if (_settings_client.gui.new_nonstop != _ctrl_pressed || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
	return order;
}


static Order GetOrderCmdFromTile(const Vehicle *v, TileIndex tile, bool select_deck = false)
{
	/* Override the index as it is not coming from a pool, so would not be initialised correctly. */
	Order order;
	if (_underground_rail_view && GetTileMaxZ(tile) > _rail_slice_level) {
		if (v->type == VehicleType::Train) {
			auto it = FindBuriedTile(GetUndergroundGround(_rail_slice_level, tile).second, tile);
			if (it != _buried_tracks.end() && it->second.IsDepot()) {
				const auto *depot = GetBuriedRailDepot(tile, it->second.level);
				if (depot != nullptr && IsInfraUsageAllowed(v->type, v->owner, GetDepotOwner(*depot))) MakeBuriedDepotOrder(order, *depot);
				return order;
			}
			if (it != _buried_tracks.end() && it->second.facility != UINT16_MAX) {
				const StationID id{it->second.facility};
				if (!IsInfraUsageAllowed(v->type, v->owner, BaseStation::Get(id)->owner)) return order;
				if (Waypoint::IsValidID(id)) return MakeRailWaypointOrder(id);
				order.MakeGoToStation(id);
				if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
				/* Match the surface station path: the configured default
				 * applies to buried stations too, not just NearEnd. */
				order.SetStopLocation(_settings_client.gui.stop_location);
				if (_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
				return order;
			}
			return order;
		}
		if (v->type == VehicleType::Road) {
			const int ground = GetUndergroundGround(_rail_slice_level, tile).second;
			const auto road = FindBuriedRoadTile(ground, tile);
			if (road != _buried_roads.end() && road->second.IsDepot()) {
				const auto *depot = FindBuriedRoadDepot(tile, road->second.level);
				if (depot != nullptr && IsInfraUsageAllowed(v->type, v->owner, GetDepotOwner(*depot)) &&
						road->second.roadtype < ROADTYPE_END &&
						RoadVehicle::From(v)->compatible_roadtypes.Test(static_cast<RoadType>(road->second.roadtype))) {
					MakeBuriedDepotOrder(order, *depot);
				}
				return order;
			}
			const StationID id = GetBuriedRoadStationAt(tile, ground);
			if (id == StationID::Invalid()) return order;
			if (!IsInfraUsageAllowed(v->type, v->owner, Station::Get(id)->owner)) return order;
			order.MakeGoToStation(id);
			if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
			if ((_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) && v->IsGroundVehicle()) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
			/* A road vehicle has no choice of stop location; the order default is not valid for it. */
			order.SetStopLocation(OrderStopLocation::FarEnd);
			return order;
		}
		return order; // Surface stations at this coordinate are above the cut.
	}

	/* A bus or lorry can be sent to a stop standing on a road bridge deck. */
	if (v->type == VehicleType::Road) {
		const BridgeRoadStopEntry deck = GetBridgeRoadStop(tile);
		if (deck.rs != nullptr && IsInfraUsageAllowed(v->type, v->owner, deck.st->owner)) {
			order.MakeGoToStation(deck.st->index);
			if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
			if ((_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) && v->IsGroundVehicle()) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
			/* A road vehicle has no choice of stop location; the order default is not valid for it. */
			order.SetStopLocation(OrderStopLocation::FarEnd);
			return order;
		}
	}

	/* Clicking either bridge end also selects the elevated station when a
	 * ground station shares its coordinates. */
	if (const BaseStation *deck = GetBridgeOrderTarget(tile, select_deck); deck != nullptr && v->type == VehicleType::Train && IsInfraUsageAllowed(v->type, v->owner, deck->owner)) {
		if (Waypoint::IsExpected(deck)) return MakeRailWaypointOrder(deck->index);
		order.MakeGoToStation(deck->index);
		order.SetStopLocation(_settings_client.gui.stop_location);
		if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
		if (_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
		return order;
	}

	/* check depot first */
	if (IsDepotTypeTile(tile, (TransportType)(uint)v->type) && IsInfraTileUsageAllowed(v->type, v->owner, tile)) {
		if (v->type == VehicleType::Road && ((GetPresentRoadTypes(tile) & RoadVehicle::From(v)->compatible_roadtypes).None())) {
			order.Free();
			return order;
		}
		order.MakeGoToDepot(GetDepotDestinationIndex(tile),
				{OrderDepotTypeFlag::PartOfOrders},
				((_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) && v->IsGroundVehicle()) ? ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS : ONSF_STOP_EVERYWHERE);

		if (_ctrl_pressed) order.SetDepotOrderType((order.GetDepotOrderType() ^ OrderDepotTypeFlags{OrderDepotTypeFlag::Service}));
		if (Depot::IsExternalConnection(tile)) {
			order.SetDepotOrderType(OrderDepotTypeFlags{OrderDepotTypeFlag::PartOfOrders});
			order.SetDepotActionType(ODATF_SERVICE_ONLY);
			order.SetDepotExtraFlags(OrderDepotExtraFlags{}.Set(OrderDepotExtraFlag::ExternalTrip));
		}


		return order;
	}

	/* check rail waypoint */
	if (IsRailWaypointTile(tile) &&
			v->type == VehicleType::Train &&
			IsInfraTileUsageAllowed(VehicleType::Train, v->owner, tile)) {
		return MakeRailWaypointOrder(GetStationIndex(tile));
	}

	/* check road waypoint */
	if (IsRoadWaypointTile(tile) &&
			v->type == VehicleType::Road &&
			IsInfraTileUsageAllowed(VehicleType::Road, v->owner, tile)) {
		order.MakeGoToWaypoint(GetStationIndex(tile));
		if (_settings_client.gui.new_nonstop != _ctrl_pressed || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_ANY_STATION);
		return order;
	}

	/* check buoy (no ownership) */
	if (IsBuoyTile(tile) && v->type == VehicleType::Ship) {
		order.MakeGoToWaypoint(GetStationIndex(tile));
		return order;
	}

	/* check for station or industry with neutral station */
	if (IsTileType(tile, TileType::Station) || IsTileType(tile, TileType::Industry)) {
		const Station *st = nullptr;

		if (IsTileType(tile, TileType::Station)) {
			st = Station::GetByTile(tile);
		} else {
			const Industry *in = Industry::GetByTile(tile);
			st = in->neutral_station;
		}
		if (st != nullptr && IsInfraUsageAllowed(v->type, v->owner, st->owner)) {
			StationFacilities facil;
			switch (v->type) {
				case VehicleType::Ship:     facil = StationFacility::Dock;    break;
				case VehicleType::Train:    facil = StationFacility::Train;   break;
				case VehicleType::Aircraft: facil = StationFacility::Airport; break;
				case VehicleType::Road:     facil = {StationFacility::BusStop, StationFacility::TruckStop}; break;
				default: NOT_REACHED();
			}
			if (st->facilities.Any(facil)) {
				order.MakeGoToStation(st->index);
				if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
				if ((_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) && v->IsGroundVehicle()) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
				order.SetStopLocation(v->type == VehicleType::Train ? _settings_client.gui.stop_location : OrderStopLocation::FarEnd);
				return order;
			}
		}
	}

	/* not found */
	order.Free();
	return order;
}

/**
 * Tile-to-order conversion for standalone order lists.
 * Unlike the vehicle version there is no transport type, so every destination
 * type is accepted and infrastructure permission checks are skipped.
 */
static Order GetOrderCmdFromTileStandalone(TileIndex tile, bool select_deck = false)
{
	Order order;
	if (_underground_rail_view && GetTileMaxZ(tile) > _rail_slice_level) {
		auto it = FindBuriedTile(GetUndergroundGround(_rail_slice_level, tile).second, tile);
		if (it != _buried_tracks.end() && it->second.IsDepot()) {
			const auto *depot = GetBuriedRailDepot(tile, it->second.level);
			if (depot != nullptr) MakeBuriedDepotOrder(order, *depot);
			return order;
		}
		if (it != _buried_tracks.end() && it->second.facility != UINT16_MAX) {
			const StationID id{it->second.facility};
			if (Waypoint::IsValidID(id)) order.MakeGoToWaypoint(id);
			else {
				order.MakeGoToStation(id);
				if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
				/* Match the surface station path: the configured default
				 * applies to buried stations too, not just NearEnd. */
				order.SetStopLocation(_settings_client.gui.stop_location);
			}
			if (_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
			return order;
		}
		const int ground = GetUndergroundGround(_rail_slice_level, tile).second;
		const auto buried_road = FindBuriedRoadTile(ground, tile);
		if (buried_road != _buried_roads.end() && buried_road->second.IsDepot()) {
			const auto *depot = FindBuriedRoadDepot(tile, buried_road->second.level);
			if (depot != nullptr) MakeBuriedDepotOrder(order, *depot);
			return order;
		}
		const StationID road_id = GetBuriedRoadStationAt(tile, ground);
		if (road_id != StationID::Invalid()) {
			order.MakeGoToStation(road_id);
			if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
			if (_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
			order.SetStopLocation(OrderStopLocation::FarEnd);
			return order;
		}
		return order; // Surface stations at this coordinate are above the cut.
	}

	/* A stop standing on a road bridge deck has no station tile of its own. */
	if (const BridgeRoadStopEntry deck = GetBridgeRoadStop(tile); deck.rs != nullptr) {
		order.MakeGoToStation(deck.st->index);
		if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
		if (_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
		order.SetStopLocation(OrderStopLocation::FarEnd);
		return order;
	}

	/* Clicking either bridge end also selects the elevated station when a
	 * ground station shares its coordinates. */
	if (const BaseStation *deck = GetBridgeOrderTarget(tile, select_deck); deck != nullptr) {
		if (Waypoint::IsExpected(deck)) return MakeRailWaypointOrder(deck->index);
		order.MakeGoToStation(deck->index);
		order.SetStopLocation(_settings_client.gui.stop_location);
		if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
		if (_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) order.SetNonStopType(ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
		return order;
	}

	/* check depot first */
	if (IsRailDepotTile(tile) || IsRoadDepotTile(tile) || IsShipDepotTile(tile) || IsHangarTile(tile)) {
		order.MakeGoToDepot(GetDepotDestinationIndex(tile),
				{OrderDepotTypeFlag::PartOfOrders},
				(_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) ? ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS : ONSF_STOP_EVERYWHERE);
		if (_ctrl_pressed) order.SetDepotOrderType((order.GetDepotOrderType() ^ OrderDepotTypeFlags{OrderDepotTypeFlag::Service}));
		if (Depot::IsExternalConnection(tile)) {
			order.SetDepotOrderType(OrderDepotTypeFlags{OrderDepotTypeFlag::PartOfOrders});
			order.SetDepotActionType(ODATF_SERVICE_ONLY);
			order.SetDepotExtraFlags(OrderDepotExtraFlags{}.Set(OrderDepotExtraFlag::ExternalTrip));
		}
		return order;
	}

	/* waypoints and buoys */
	if (IsRailWaypointTile(tile) || IsRoadWaypointTile(tile) || IsBuoyTile(tile)) {
		order.MakeGoToWaypoint(GetStationIndex(tile));
		return order;
	}

	/* stations */
	if (IsTileType(tile, TileType::Station) || IsTileType(tile, TileType::Industry)) {
		const BaseStation *st = nullptr;
		if (IsTileType(tile, TileType::Station)) {
			st = Station::GetByTile(tile);
		} else {
			const Industry *in = Industry::GetByTile(tile);
			st = in->neutral_station;
		}
		if (st != nullptr && st->facilities != StationFacilities{}) {
			order.MakeGoToStation(st->index);
			if (_ctrl_pressed) order.SetLoadType(OrderLoadType::FullLoadAny);
			order.SetStopLocation(_settings_client.gui.stop_location);
			return order;
		}
	}

	order.Free();
	return order;
}

/** Hotkeys for order window. */
enum OrderHotKeys : int32_t {
	OHK_SKIP,
	OHK_DELETE,
	OHK_GOTO,
	OHK_NONSTOP,
	OHK_VIA,
	OHK_FULLLOAD,
	OHK_UNLOAD,
	OHK_NEAREST_DEPOT,
	OHK_ALWAYS_SERVICE,
	OHK_TRANSFER,
	OHK_NO_UNLOAD,
	OHK_NO_LOAD,
	OHK_REFIT,
	OHK_DUPLICATE,
	OHK_RETARGET_JUMP,
	OHK_CLOSE,
};

/**
 * %Order window code for all vehicles.
 *
 * At the bottom of the window two button rows are located for changing the orders of the vehicle.
 *
 * \section top-row Top row
 * The top-row is for manipulating an individual order. What row is displayed depends on the type of vehicle, and whether or not you are the owner of the vehicle.
 *
 * The top-row buttons of one of your trains or road vehicles is one of the following three cases:
 * \verbatim
 * +-----------------+-----------------+-----------------+-----------------+
 * |    NON-STOP     |    FULL_LOAD    |     UNLOAD      |      REFIT      | (normal)
 * +-----------------+-----+-----------+-----------+-----+-----------------+
 * |       COND_VAR        |    COND_COMPARATOR    |      COND_VALUE       | (for conditional orders)
 * +-----------------+-----+-----------+-----------+-----+-----------------+
 * |    NON-STOP     |      REFIT      |     SERVICE     |     (empty)     | (for depot orders)
 * +-----------------+-----------------+-----------------+-----------------+
 * \endverbatim
 *
 * Airplanes and ships have one of the following three top-row button rows:
 * \verbatim
 * +-----------------+-----------------+-----------------+
 * |    FULL_LOAD    |     UNLOAD      |      REFIT      | (normal)
 * +-----------------+-----------------+-----------------+
 * |    COND_VAR     | COND_COMPARATOR |   COND_VALUE    | (for conditional orders)
 * +-----------------+--------+--------+-----------------+
 * |            REFIT         |          SERVICE         | (for depot order)
 * +--------------------------+--------------------------+
 * \endverbatim
 *
 * \section bottom-row Bottom row
 * The second row (the bottom row) is for manipulating the list of orders:
 * \verbatim
 * +-----------------+-----------------+-----------------+
 * |      SKIP       |     DELETE      |      GOTO       |
 * +-----------------+-----------------+-----------------+
 * \endverbatim
 *
 * For vehicles of other companies, both button rows are not displayed.
 */
struct OrdersWindow : public GeneralVehicleWindow {
private:
	/** Under what reason are we using the PlaceObject functionality? */
	enum OrderPlaceObjectState : uint8_t {
		OPOS_NONE,
		OPOS_GOTO,
		OPOS_CONDITIONAL,
		OPOS_SHARE,
		OPOS_INSERT_FROM_VEHICLE,
		OPOS_COND_VIA,
		OPOS_COND_STATION,
		OPOS_CONDITIONAL_RETARGET,
		OPOS_DEPARTURE_VIA,
		OPOS_COUPLE_STATION,
		OPOS_WAIT_COUPLE_STATION,
		OPOS_EXTERNAL_RETURN,
		OPOS_END,
	};

	/** Displayed planes of the #NWID_SELECTION widgets. */
	enum DisplayPane : uint8_t {
		/* WID_O_SEL_TOP_ROW_GROUNDVEHICLE */
		DP_GROUNDVEHICLE_ROW_NORMAL      = 0, ///< Display the row for normal/depot orders in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_CONDITIONAL = 1, ///< Display the row for conditional orders in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_SLOT        = 2, ///< Display the row for release slot orders in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_COUNTER     = 3, ///< Display the row for change counter orders in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_TEXT_LABEL  = 4, ///< Display the row for text label orders in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_DEPARTURES  = 5, ///< Display the row for departure via label orders in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_EMPTY       = 6, ///< Display the row for no buttons in the top row of the train/rv order window.
		DP_GROUNDVEHICLE_ROW_COUPLE      = 7, ///< Display the row for couple orders in the top row of the train order window.
		DP_GROUNDVEHICLE_ROW_DECOUPLE    = 8, ///< Display the row for decouple options of a decouple flagged order in the train order window.
		DP_GROUNDVEHICLE_ROW_WAIT_COUPLE = 9, ///< Display the row for wait for couple orders in the top row of the train order window.

		/* WID_O_SEL_TOP_LEFT */
		DP_LEFT_LOAD       = 0, ///< Display 'load' in the left button of the top row of the train/rv order window.
		DP_LEFT_REFIT      = 1, ///< Display 'refit' in the left button of the top row of the train/rv order window.
		DP_LEFT_REVERSE    = 2, ///< Display 'reverse' in the left button of the top row of the train/rv order window.

		/* WID_O_SEL_TOP_MIDDLE */
		DP_MIDDLE_UNLOAD   = 0, ///< Display 'unload' in the middle button of the top row of the train/rv order window.
		DP_MIDDLE_WAYPOINT_STOP = 2, ///< Stop after the whole train passes the waypoint.
		DP_MIDDLE_SERVICE  = 1, ///< Display 'service' in the middle button of the top row of the train/rv order window.
		DP_MIDDLE_EMPTY    = 3, ///< External journeys need only the settings/return control.

		/* WID_O_SEL_TOP_RIGHT */
		DP_RIGHT_EMPTY     = 0, ///< Display an empty panel in the right button of the top row of the train/rv order window.
		DP_RIGHT_EXTERNAL  = 2,
		DP_RIGHT_REFIT     = 1, ///< Display 'refit' in the right button of the top  row of the train/rv order window.

		/* WID_O_SEL_TOP_ROW */
		DP_ROW_LOAD        = 0, ///< Display 'load' / 'unload' / 'refit' buttons in the top row of the ship/airplane order window.
		DP_ROW_DEPOT       = 1, ///< Display 'refit' / 'service' buttons in the top row of the ship/airplane order window.
		DP_ROW_CONDITIONAL = 2, ///< Display the conditional order buttons in the top row of the ship/airplane order window.
		DP_ROW_SLOT        = 3, ///< Display the release slot buttons in the top row of the ship/airplane order window.
		DP_ROW_COUNTER     = 4, ///< Display the change counter buttons in the top row of the ship/airplane order window.
		DP_ROW_TEXT_LABEL  = 5, ///< Display the text label buttons in the top row of the ship/airplane order window.
		DP_ROW_DEPARTURES  = 6, ///< Display the row for departure via label orders in the top row of the ship/airplane order window.
		DP_ROW_EMPTY       = 7, ///< Display no buttons in the top row of the ship/airplane order window.

		/* WID_O_SEL_COND_VALUE */
		DP_COND_VALUE_NUMBER       = 0, ///< Display number widget
		DP_COND_VALUE_NUMBER_SHORT = 1, ///< Display number widget (short)
		DP_COND_VALUE_CARGO        = 2, ///< Display dropdown widget cargo types
		DP_COND_VALUE_SLOT         = 3, ///< Display dropdown widget tracerestrict slots
		DP_COND_VALUE_SLOT_GROUP   = 4, ///< Display dropdown widget tracerestrict slot groups
		DP_COND_VALUE_SCHED        = 5, ///< Display dropdown widget scheduled dispatch condition

		/* WID_O_SEL_COND_AUX */
		DP_COND_AUX_CARGO = 0, ///< Display dropdown widget cargo types
		DP_COND_TIME_DATE = 1, ///< Display dropdown for current time/date field
		DP_COND_TIMETABLE = 2, ///< Display dropdown for timetable field
		DP_COND_COUNTER = 3,   ///< Display dropdown widget counters
		DP_COND_SCHED_SELECT = 4, ///< Display dropdown for scheduled dispatch schedule selection
		DP_COND_AUX_COUPLE_TARGET_KIND = 5, ///< Display dropdown for the claimed waiting train slot condition target kind

		/* WID_O_SEL_COND_AUX2 */
		DP_COND_AUX2_VIA = 0, ///< Display via button
		DP_COND_AUX2_SCHED_TEST = 1, ///< Display dropdown for scheduled dispatch test selection

		/* WID_O_SEL_COND_AUX3 */
		DP_COND_AUX3_STATION = 0, ///< Display station button

		/* WID_O_SEL_COND_AUX4 */
		DP_COND_AUX4_REFIT_MODE = 0, ///< Display refit mode button

		/* WID_O_SEL_BOTTOM_MIDDLE */
		DP_BOTTOM_MIDDLE_DELETE        = 0, ///< Display 'delete' in the middle button of the bottom row of the vehicle order window.
		DP_BOTTOM_MIDDLE_STOP_SHARING  = 1, ///< Display 'stop sharing' in the middle button of the bottom row of the vehicle order window.
		DP_BOTTOM_MIDDLE_EXIT_EXECUTE  = 2, ///< Display 'exit execution' in the middle button of the bottom row of the vehicle order window.

		/* WID_O_SEL_SHARED */
		DP_SHARED_LIST       = 0, ///< Display shared order list button
		DP_SHARED_VEH_GROUP  = 1, ///< Display add veh to new group button

		/* WID_O_SEL_MGMT */
		DP_MGMT_BTN          = 0, ///< Display order management button
		DP_MGMT_LIST_BTN     = 1, ///< Display order list management button
	};

	int selected_order = -1;
	VehicleOrderID order_over = INVALID_VEH_ORDER_ID; ///< Order over which another order is dragged, \c INVALID_VEH_ORDER_ID if none.
	OrderPlaceObjectState goto_type = OPOS_NONE;
	TileIndex stacked_order_tile = INVALID_TILE;
	Scrollbar *vscroll = nullptr;
	Scrollbar *decouple_scroll = nullptr;
	int current_decouple_plane = SZSP_NONE;
	bool primary_shared_orders = false; ///< Home sharing includes vehicles currently executing a sub-schedule.
	bool can_do_refit = false;     ///< Vehicle chain can be refitted in depot.
	bool can_do_autorefit = false; ///< Vehicle chain can be auto-refitted.
	int query_text_widget = -1;    ///< widget which most recently called ShowQueryString
	std::array<int, 4> current_aux_planes{};
	int current_value_plane = 0;
	int current_external_city_plane = SZSP_NONE;
	int current_mgmt_plane = 0;
	OrderListID list_id = OrderListID::Invalid(); ///< Target list id when editing a standalone (player-created) order list.

public:
	/** Owner the picked schedule must be visible to. */
	Owner TargetOwner() const { return this->HasVehicle() ? this->vehicle->owner : (this->order_list != nullptr ? this->order_list->GetCompany() : OWNER_NONE); }

	/** Build the target of a criteria window (which edits the same order content this window does). */
	OrderCriteriaTarget CriteriaTarget() const
	{
		OrderCriteriaTarget t;
		t.vehicle = this->vehicle;
		t.list_id = this->HasVehicle() ? OrderListID::Invalid() : this->list_id;
		t.owner = this->TargetOwner();
		t.ref_type = this->RefType();
		t.parent_class = this->window_class;
		t.window_number = this->window_number;
		return t;
	}

private:
	VehicleOrderID service_number_query_index = INVALID_VEH_ORDER_ID;
	const Order *service_number_query_order = nullptr;
	OrderListID service_number_query_list = OrderListID::Invalid();
	VehicleOrderID external_pick_index = INVALID_VEH_ORDER_ID;
	const Order *external_pick_order = nullptr;
	OrderListID external_pick_list = OrderListID::Invalid();
	TileIndex external_pick_origin = INVALID_TILE;
	ExternalCityID external_pick_city = ExternalCityID::Invalid();
	bool CanSetStationServiceNumber() const
	{
		const Order *o = this->selected_order >= 0 ? OrderAt(this->selected_order) : nullptr;
		return IsLocalTarget() && this->RefType() == VehicleType::Train && o != nullptr && o->IsServiceNumberChangePoint();
	}

	/* ---- target mode helpers: order-content access goes through these ---- */
	VehicleOrderID NumOrders() const { return this->HasVehicle() ? this->vehicle->GetNumOrders() : (this->order_list != nullptr ? this->order_list->GetNumOrders() : 0); }
	const Order *OrderAt(VehicleOrderID i) const { return this->HasVehicle() ? this->vehicle->GetOrder(i) : (this->order_list != nullptr ? this->order_list->GetOrderAt(i) : nullptr); }
	bool IsLocalTarget() const
	{
		/* Coupling may re-key a competitor's read-only window to our train.
		 * Ownership alone does not mean this tree has editing controls. */
		return this->TargetOwner() == _local_company && this->GetWidget<NWidgetStacked>(WID_O_SEL_BOTTOM_MIDDLE) != nullptr;
	}
	bool IsDispatchEnabled() const {
		if (this->HasVehicle()) {
			if (this->vehicle->orders != nullptr && this->vehicle->orders->IsPlayerCreated()) return this->vehicle->orders->IsDispatchEnabled();
			return this->vehicle->vehicle_flags.Test(VehicleFlag::ScheduledDispatch);
		}
		return this->order_list != nullptr && this->order_list->IsDispatchEnabled();
	}
	OrderTargetType TargetKind() const { return this->HasVehicle() ? OrderTargetType::Vehicle : OrderTargetType::OrderList; }
	uint32_t TargetId() const { return this->HasVehicle() ? this->vehicle->index.base() : this->list_id.base(); }
	TileIndex CmdTile() const { return this->HasVehicle() ? this->vehicle->tile : TileIndex{}; } // TileIndex{} == 0 passes the command tile gate for tile-less commands
	VehicleType RefType() const { return this->HasVehicle() ? this->vehicle->type : VehicleType::Train; }
	const OrderList *Target() const { return this->GetTargetOrders(); }

	const Order *SelectedExecuteSchedule() const
	{
		const Order *order = this->selected_order >= 0 ? this->OrderAt(this->selected_order) : nullptr;
		return order != nullptr && order->IsType(OT_EXECUTE_SCHEDULE) ? order : nullptr;
	}

	const OrderList *FarePlan() const
	{
		if (const Order *order = this->SelectedExecuteSchedule()) {
			const OrderList *plan = OrderList::GetIfValid(order->GetDestination().ToOrderListID());
			return plan != nullptr && plan->IsVisibleToCompany(_local_company) ? plan : nullptr;
		}
		return this->Target();
	}

	void PostInsert(const Order &order, VehicleOrderID sel)
	{
		if (this->HasVehicle()) {
			DoCommandP<Commands::InsertOrder>(this->CmdTile(), InsertOrderCmdData(this->vehicle->index, sel, order), STR_ERROR_CAN_T_INSERT_NEW_ORDER, CommandCallback::InsertOrder);
		} else {
			DoCommandP<Commands::InsertOrder>(this->CmdTile(), InsertOrderCmdData(this->list_id, sel, order), STR_ERROR_CAN_T_INSERT_NEW_ORDER, CommandCallback::InsertOrder);
		}
	}

	void PostModify(VehicleOrderID sel_ord, ModifyOrderFlags mof, uint16_t data, CargoType cargo = {}, std::string text = {})
	{
		if (this->HasVehicle()) {
			Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->CmdTile(), OrderTargetType::Vehicle, this->vehicle->index.base(), sel_ord, mof, data, cargo, std::move(text));
		} else {
			Command<Commands::ModifyOrder>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->CmdTile(), OrderTargetType::OrderList, this->list_id.base(), sel_ord, mof, data, cargo, std::move(text));
		}
	}

	bool PostMove(VehicleOrderID from_order, VehicleOrderID to_order, uint16_t count)
	{
		if (this->HasVehicle()) {
			return Command<Commands::MoveOrder>::Post(STR_ERROR_CAN_T_MOVE_THIS_ORDER, this->CmdTile(), OrderTargetType::Vehicle, this->vehicle->index.base(), from_order, to_order, count);
		}
		return Command<Commands::MoveOrder>::Post(STR_ERROR_CAN_T_MOVE_THIS_ORDER, this->CmdTile(), OrderTargetType::OrderList, this->list_id.base(), from_order, to_order, count);
	}

	bool PostDelete(VehicleOrderID sel)
	{
		if (this->HasVehicle()) {
			return Command<Commands::DeleteOrder>::Post(STR_ERROR_CAN_T_DELETE_THIS_ORDER, this->CmdTile(), OrderTargetType::Vehicle, this->vehicle->index.base(), sel);
		}
		return Command<Commands::DeleteOrder>::Post(STR_ERROR_CAN_T_DELETE_THIS_ORDER, this->CmdTile(), OrderTargetType::OrderList, this->list_id.base(), sel);
	}

	bool drag_selected = false;    ///< Order being dragged was the selected order.
	Point drag_start_pt{};         ///< Start point for order drags.
	uint64_t drag_start_time_us{}; ///< Start time for order drags, from MicrosecondsRealtimeTicks().

	/**
	 * Return the memorised selected order.
	 * @return the memorised order if it is a valid one
	 *  else return the number of orders
	 */
	VehicleOrderID OrderGetSel() const
	{
		int num = this->selected_order;
		return (num >= 0 && num < NumOrders()) ? num : NumOrders();
	}

	/**
	 * Calculate the selected order.
	 * The calculation is based on the relative (to the window) y click position and
	 *  the position of the scrollbar.
	 *
	 * @param y Y-value of the click relative to the window origin
	 * @return The selected order if the order is valid, else return \c INVALID_VEH_ORDER_ID.
	 */
	VehicleOrderID GetOrderFromPt(int y)
	{
		int32_t sel = this->vscroll->GetScrolledRowFromWidget(y, this, WID_O_ORDER_LIST, WidgetDimensions::scaled.framerect.top);
		if (sel == INT32_MAX) return INVALID_VEH_ORDER_ID;
		/* One past the orders is the 'End of Orders' line. */
		assert(IsInsideBS(sel, 0, NumOrders() + 1));
		return sel;
	}

	/**
	 * Determine which strings should be displayed in the conditional comparator dropdown
	 *
	 * @param order the order to evaluate
	 * @return the StringIDs to display
	 */
	static std::span<const StringID> GetComparatorStrings(const Vehicle *v, const Order *order)
	{
		if (order == nullptr) return _order_conditional_condition;
		switch (order->GetConditionVariable()) {
			case OrderConditionVariable::FreePlatforms:
			case OrderConditionVariable::CargoWaiting:
			case OrderConditionVariable::CoupleTargetSlot:
				return _order_conditional_condition_has;

			case OrderConditionVariable::CargoAcceptance:
				return _order_conditional_condition_accepts;

			case OrderConditionVariable::SlotOccupancy:
				return _order_conditional_condition_occupancy;

			case OrderConditionVariable::VehicleInSlot:
			case OrderConditionVariable::VehicleInSlotGroup:
				return (v != nullptr && v->type == VehicleType::Train) ? _order_conditional_condition_is_in_slot : _order_conditional_condition_is_in_slot_non_train;

			case OrderConditionVariable::DispatchSlot: {
				const uint16_t value = order->GetConditionValue();
				switch ((OrderDispatchConditionModes)GB(value, ODCB_MODE_START, ODCB_MODE_COUNT)) {
					case ODCM_FIRST_LAST:
						return HasBit(value, ODFLCB_LAST_SLOT) ? _order_conditional_condition_dispatch_slot_last : _order_conditional_condition_dispatch_slot_first;

					case OCDM_TAG:
						return _order_conditional_condition_dispatch_slot_tag;

					case OCDM_ROUTE_ID:
						return _order_conditional_condition_dispatch_slot_route;

					default:
						return _order_conditional_condition;
				}
			}

			default:
				return _order_conditional_condition;
		}
	}

	bool InsertNewOrder(const Order &order)
	{
		this->PostInsert(order, this->OrderGetSel());
		return true;
	}

	bool InsertNewOrderAt(const Order &order, VehicleOrderID sel)
	{
		this->PostInsert(order, sel);
		return true;
	}

	bool ModifyOrder(VehicleOrderID sel_ord, ModifyOrderFlags mof, uint16_t data, bool error_msg = true, CargoType cargo = {}, std::string text = {})
	{
		this->PostModify(sel_ord, mof, data, cargo, std::move(text));
		return true;
	}

	/** Duplicate the selected order in place (works for both vehicle and standalone-list targets). */
	void OrderClick_Duplicate()
	{
		VehicleOrderID sel = this->OrderGetSel();
		const Order *src = this->OrderAt(sel);
		if (src == nullptr) return;
		/* Decouple orders and their station orders form an inseparable pair;
		 * duplicating either one would create a decouple without its station
		 * (or vice versa), so refuse via every entry point (menu, hotkey). */
		if (src->IsType(OT_DECOUPLE) || (src->IsType(OT_GOTO_STATION) && src->GetDecouple() == ODF_DECOUPLE)) return;

		Order copy(*src);
		copy.SetTravelTimetabled(false);
		copy.SetTravelTime(0);
		copy.SetTravelFixed(false);
		copy.SetDispatchScheduleIndex(-1);
		this->PostInsert(copy, sel + 1);
	}

	/**
	 * Is this vehicle a dedicated road vehicle carrier, i.e. every cargo-carrying part of its chain
	 * is refitted to the dedicated road vehicle transport cargo? A dedicated carrier never
	 * transports normal cargo, so its order buttons and dropdowns advertise (and its new orders
	 * default to) road vehicle transport; every other vehicle defaults to the normal-cargo options.
	 */
	bool IsVehicleOnlyCarrier() const
	{
		return RVTransportVehicleCarriesOnlyVehicles(this->vehicle);
	}

	/**
	 * Whether the vehicle's own transport options ("wait to be transported" / "be unloaded here")
	 * apply to the order being edited. They only make sense on a vehicle which can itself be carried
	 * by a carrier (a road vehicle or a train), but a standalone/shared order list is not bound to a
	 * vehicle and may be run by any of them, so such a list offers the options as well; the flags
	 * simply do nothing for the vehicle types which never act on them.
	 * @return true when the options have to be offered.
	 */
	bool OwnTransportTogglesApply() const
	{
		if (!this->HasVehicle()) return true;
		return this->vehicle->type == VehicleType::Road || this->vehicle->type == VehicleType::Train;
	}

	/**
	 * Is this a road vehicle (as opposed to a carrier or a train)? A carried vehicle's own toggles
	 * live in the manage-order menu, so its station order buttons keep the normal-cargo labels.
	 */
	bool IsRoadVehicle() const
	{
		return this->HasVehicle() && this->vehicle->type == VehicleType::Road;
	}

	/**
	 * Whether the carrier side of the road vehicle transport options ("load road vehicles" /
	 * "unload road vehicles" and the selection criteria) is offered for the order being edited.
	 * That is the case for every vehicle type but a road vehicle - a road vehicle is never a
	 * carrier of other road vehicles - and for a standalone/shared order list, which may be run
	 * by a carrier just as well as by a road vehicle.
	 * @return true when the options have to be offered.
	 */
	bool CarrierTransportTogglesApply() const
	{
		return !this->HasVehicle() || this->vehicle->type != VehicleType::Road;
	}

	/**
	 * Build the road vehicle transport entries of the load dropdown: the two load modes ("load any"
	 * / "load for the next stop") as plain entries, the "wait for road vehicles" checkbox (it can be
	 * active together with either load mode) and the entry which opens the selection criteria window.
	 * "Wait" and the criteria-window entry are only usable while the order actually loads road
	 * vehicles, as they are meaningful only in that mode.
	 * @param order The selected station order.
	 * @return The list of entries.
	 */
	DropDownList BuildRVLoadDropDown(const Order *order) const
	{
		DropDownList list;
		const uint8_t rvf = order->GetRVTransportFlags();
		const bool loads = (rvf & ORVTF_LOAD) != 0;
		list.push_back(MakeDropDownListStringItem(STR_ORDER_DROP_RV_LOAD_ANY, RVDD_LOAD_ANY));
		list.push_back(MakeDropDownListStringItem(STR_ORDER_DROP_RV_LOAD_NEXT, RVDD_LOAD_MATCH));
		list.push_back(MakeDropDownListCheckedItem((rvf & ORVTF_WAIT) != 0, STR_ORDER_DROP_WAIT_FOR_ROAD_VEHICLES, RVDD_LOAD_WAIT, false, !loads));
		list.push_back(MakeDropDownListStringItem(STR_ORDER_DROP_RV_LOAD_OPTIONS, RVDD_TRANSPORT, false, !loads));
		return list;
	}

	/**
	 * Build the road vehicle transport entries of the unload dropdown: the two unload options as
	 * plain entries. There is no criteria entry because the selection criteria only concern loading.
	 * @return The list of entries.
	 */
	DropDownList BuildRVUnloadDropDown() const
	{
		DropDownList list;
		list.push_back(MakeDropDownListStringItem(STR_ORDER_DROP_UNLOAD_ROAD_VEHICLES, RVDD_UNLOAD));
		list.push_back(MakeDropDownListStringItem(STR_ORDER_DROP_UNLOAD_ALL_ROAD_VEHICLES, RVDD_UNLOAD_ALL));
		return list;
	}

	/**
	 * Build the standard cargo load/unload dropdown entries.
	 * @param unload Whether to build the unload entries (instead of the load entries).
	 * @return The list of entries.
	 */
	DropDownList BuildCargoLoadUnloadDropDown(bool unload) const
	{
		DropDownList list;
		const StringID *array = unload ? _order_unload_dropdown : _order_full_load_dropdown;
		const uint count = unload ? lengthof(_order_unload_dropdown) : lengthof(_order_full_load_dropdown);
		for (uint i = 0; i < count; i++) {
			if (array[i] == STR_EMPTY) continue;
			const Order *order = OrderAt(this->OrderGetSel());
			if (unload && order != nullptr && order->IsExternalTripOrder() && (i == to_underlying(OrderUnloadType::Transfer) || i == to_underlying(OrderUnloadType::Unload))) continue;
			list.push_back(MakeDropDownListStringItem(array[i], i));
		}
		return list;
	}

	/**
	 * Build the contents of the load dropdown.
	 * Both the normal-cargo load types and the road vehicle transport options are offered, separated
	 * by a divider; which group comes first depends on whether this vehicle is a dedicated road
	 * vehicle carrier. The normal-cargo and road vehicle transport loads are mutually exclusive, so
	 * choosing one clear the other.
	 * @return The dropdown list.
	 */
	DropDownList BuildLoadDropDownList() const
	{
		const Order *order = OrderAt(this->OrderGetSel());
		const bool station = (order != nullptr) && order->IsType(OT_GOTO_STATION);
		const bool is_carrier = this->CarrierTransportTogglesApply();

		DropDownList cargo_items = this->BuildCargoLoadUnloadDropDown(false);
		/* The road vehicle transport options only apply to a carrier (train/ship/aircraft) order; a
		 * road vehicle's own "wait to be transported" toggle lives in the manage-order menu. */
		DropDownList rv_items = (station && is_carrier) ? this->BuildRVLoadDropDown(order) : DropDownList{};

		DropDownList list;
		if (this->IsVehicleOnlyCarrier()) {
			/* A dedicated carrier presents the road vehicle transport options first. */
			for (auto &i : rv_items) list.push_back(std::move(i));
			if (!rv_items.empty()) list.push_back(MakeDropDownListDividerItem());
			for (auto &i : cargo_items) list.push_back(std::move(i));
		} else {
			for (auto &i : cargo_items) list.push_back(std::move(i));
			if (!rv_items.empty()) list.push_back(MakeDropDownListDividerItem());
			for (auto &i : rv_items) list.push_back(std::move(i));
		}
		return list;
	}

	/**
	 * Build the contents of the unload dropdown.
	 * Both the normal-cargo unload types and the road vehicle transport options are offered, separated
	 * by a divider; which group comes first depends on whether this vehicle is a dedicated road
	 * vehicle carrier. The normal-cargo and road vehicle transport unloads are mutually exclusive, so
	 * choosing one clear the other.
	 * @return The dropdown list.
	 */
	DropDownList BuildUnloadDropDownList() const
	{
		const Order *order = OrderAt(this->OrderGetSel());
		const bool station = (order != nullptr) && order->IsType(OT_GOTO_STATION);
		const bool is_carrier = this->CarrierTransportTogglesApply();

		DropDownList cargo_items = this->BuildCargoLoadUnloadDropDown(true);
		/* The road vehicle transport options only apply to a carrier (train/ship/aircraft) order; a
		 * road vehicle's own "be unloaded here" toggle lives in the manage-order menu. */
		DropDownList rv_items = (station && is_carrier) ? this->BuildRVUnloadDropDown() : DropDownList{};

		DropDownList list;
		if (this->IsVehicleOnlyCarrier()) {
			/* A dedicated carrier presents the road vehicle transport options first. */
			for (auto &i : rv_items) list.push_back(std::move(i));
			if (!rv_items.empty()) list.push_back(MakeDropDownListDividerItem());
			for (auto &i : cargo_items) list.push_back(std::move(i));
		} else {
			for (auto &i : cargo_items) list.push_back(std::move(i));
			if (!rv_items.empty()) list.push_back(MakeDropDownListDividerItem());
			for (auto &i : rv_items) list.push_back(std::move(i));
		}
		return list;
	}

	/**
	 * Handle the click on the goto button.
	 * @param type The variant of goto button/dropdown options.
	 */
	void OrderClick_Goto(OrderPlaceObjectState type)
	{
		assert(type > OPOS_NONE && type < OPOS_END);

		static const HighLightStyle goto_place_style[OPOS_END - 1] = {
			HT_RECT | HT_VEHICLE, // OPOS_GOTO
			HT_NONE,              // OPOS_CONDITIONAL
			HT_VEHICLE,           // OPOS_SHARE
			HT_VEHICLE,           // OPOS_INSERT_FROM_VEHICLE
			HT_RECT,              // OPOS_COND_VIA
			HT_RECT,              // OPOS_COND_STATION
			HT_NONE,              // OPOS_CONDITIONAL_RETARGET
			HT_RECT,              // OPOS_DEPARTURE_VIA
			HT_RECT,              // OPOS_COUPLE_STATION
			HT_RECT,              // OPOS_WAIT_COUPLE_STATION
			HT_RECT,              // OPOS_EXTERNAL_RETURN
		};
		SetObjectToPlaceWnd(ANIMCURSOR_PICKSTATION, PAL_NONE, goto_place_style[type - 1], this);
		this->goto_type = type;
		this->SetWidgetDirty(WID_O_GOTO);
		this->SetWidgetDirty(WID_O_COND_AUX_VIA);
		this->SetWidgetDirty(WID_O_COND_AUX_STATION);
		this->SetWidgetDirty(WID_O_MGMT_BTN);
		this->SetWidgetDirty(WID_O_COUPLE_STATION);
		this->SetWidgetDirty(WID_O_WAIT_COUPLE_STATION);
	}

	void OrderClick_WaitForCouple()
	{
		Order order;
		order.MakeWaitCouple();
		this->PostInsert(order, this->OrderGetSel());
	}

	void OrderClick_Couple()
	{
		Order order;
		order.MakeGoToCouple();
		this->PostInsert(order, this->OrderGetSel());
	}

	/** Build the coupling report on demand; no pathfinder or claim state is changed. */
	void ShowCoupleDiagnostics()
	{
		if (!this->HasVehicle() || this->vehicle->type != VehicleType::Train) return;
		::ShowCoupleDiagnostics(Train::From(this->vehicle)->Primary(), this->OrderAt(this->OrderGetSel()), this->OrderGetSel());
	}

public:
	/**
	 * Get the modify-order flag storing a decouple schedule picker selection.
	 * @param first true for the first part of the train, false for the second
	 * @param type the decouple orders type the selection applies to
	 */
	ModifyOrderFlags DecoupleScheduleMof(bool first, OrderDecoupleOrdersFlags type) const
	{
		if (type == ODOF_LOAD_AND_SCHEDULE) {
			return first ? MOF_DECOUPLE_FIRST_LOAD_SCHEDULE : MOF_DECOUPLE_SECOND_LOAD_SCHEDULE;
		}
		return first ? MOF_DECOUPLE_FIRST_SCHEDULE : MOF_DECOUPLE_SECOND_SCHEDULE;
	}

	/** Shift selects another company's schedules here. It must not turn the selection into a cost estimate. */
	void ApplyScheduleChoice(ModifyOrderFlags mof, OrderListID id)
	{
		if (!this->IsLocalTarget()) return;
		if (id != OrderListID::Invalid()) {
			const OrderList *ol = OrderList::GetIfValid(id);
			if (ol == nullptr || !ol->IsVisibleToCompany(this->TargetOwner())) return;
		}

		const auto payload = CmdPayload<Commands::ModifyOrder>::Make(this->TargetKind(), this->TargetId(), this->OrderGetSel(), mof, id.base(), CargoType{}, {});
		if (DoCommandP<Commands::ModifyOrder>(this->CmdTile(), payload, STR_ERROR_CAN_T_MODIFY_THIS_ORDER, CommandCallback::None, 0, DCIF_NO_ESTIMATE) &&
				id != OrderListID::Invalid()) {
			RecordRecentSchedule(id);
		}
	}

	/**
	 * Apply a schedule picked in the decouple schedule picker window.
	 * @param first true for the first part of the train, false for the second
	 * @param type the decouple orders type the selection applies to
	 * @param id the picked order list
	 */
	void DecoupleSchedulePicked(bool first, OrderDecoupleOrdersFlags type, OrderListID id)
	{
		const Order *order = this->OrderAt(this->OrderGetSel());
		if (order == nullptr || !order->IsType(OT_DECOUPLE)) return;
		this->ApplyScheduleChoice(this->DecoupleScheduleMof(first, type), id);
	}

	/**
	 * Handle a selection in the decouple orders dropdown.
	 * @param index the selected dropdown index
	 * @param first true for the first part of the train, false for the second
	 * @param click_result The picker mode captured when a schedule action was clicked.
	 */
	void OrderClick_OrdersType(int index, bool first, int click_result)
	{
		if (index < 0 || (uint)index >= lengthof(_order_decouple_orders_drowdown_flags)) return;
		OrderDecoupleOrdersFlags flag = _order_decouple_orders_drowdown_flags[index];
		if (flag == ODOF_EXECUTE_SCHEDULE || flag == ODOF_LOAD_AND_SCHEDULE) {
			/* Open the schedule picker window for this part. */
			auto mode = click_result < 0 ? SchedulePickerMode::Own : static_cast<SchedulePickerMode>(click_result);
			ShowDecoupleSchedulePicker(*this, first, flag, mode);
			return;
		}
		this->ModifyOrder(this->OrderGetSel(), first ? MOF_FIRST_ORDERS : MOF_SECOND_ORDERS, to_underlying(flag));
	}

private:

	/**
	 * Handle the click on the full load button.
	 * @param load_type Load flag to apply. If matches existing load type, toggles to default of 'load if possible'.
	 * @param toggle If we toggle or not (used for hotkey behavior)
	 */
	void OrderClick_FullLoad(OrderLoadType load_type, bool toggle = false)
	{
		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);

		if (order == nullptr) return;

		/* RoRo: choosing a normal-cargo load leaves road vehicle transport - loading road vehicles
		 * and its selection options (destination match, waiting) are mutually exclusive with loading
		 * normal cargo. A road vehicle's own "wait to be transported" is a separate toggle and is not
		 * touched here. */
		if (order->IsType(OT_GOTO_STATION) && this->CarrierTransportTogglesApply()) {
			const uint8_t flags = order->GetRVTransportFlags() & ~(ORVTF_LOAD | ORVTF_MATCH_DEST | ORVTF_WAIT);
			if (flags != order->GetRVTransportFlags()) this->ModifyOrder(sel_ord, MOF_RV_TRANSPORT, flags);
		}

		if (toggle && order->GetLoadType() == load_type) {
			load_type = OrderLoadType::LoadIfPossible; // reset to 'default'
		}
		if (order->GetLoadType() != load_type) {
			this->ModifyOrder(sel_ord, MOF_LOAD, to_underlying(load_type));
		}

		/* A standalone list has no engine to offer cargo types for, so the per-cargo
		 * window (which needs the vehicle) is only reachable for a vehicle's orders. */
		if (load_type == OrderLoadType::CargoTypeLoad && this->HasVehicle()) ShowCargoTypeOrdersWindow(this->vehicle, this, sel_ord, CTOWV_LOAD);
	}

	/**
	 * Handle the click on the full load button of a road vehicle carrier: toggles between the
	 * default "load any road vehicles" and "load road vehicles going to the next stop", like the
	 * cargo button toggles the full load type.
	 */
	void OrderClick_RVLoadToggle()
	{
		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);
		if (order == nullptr || !order->IsType(OT_GOTO_STATION)) return;

		uint8_t flags = order->GetRVTransportFlags() | ORVTF_LOAD;
		flags ^= ORVTF_MATCH_DEST;
		if (flags != order->GetRVTransportFlags()) this->ModifyOrder(sel_ord, MOF_RV_TRANSPORT, flags);

		/* RoRo: loading road vehicles is mutually exclusive with loading normal cargo. */
		if (order->GetLoadType() != OrderLoadType::NoLoad) {
			this->ModifyOrder(sel_ord, MOF_LOAD, to_underlying(OrderLoadType::NoLoad));
		}
	}

	/**
	 * Handle the click on the unload button of a road vehicle carrier: toggles between the default
	 * "unload the road vehicles which want to get off here" and "unload all road vehicles", like
	 * the cargo button toggles the unload type.
	 */
	void OrderClick_RVUnloadToggle()
	{
		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);
		if (order == nullptr || !order->IsType(OT_GOTO_STATION)) return;

		uint8_t flags = order->GetRVTransportFlags() | ORVTF_UNLOAD;
		flags ^= ORVTF_UNLOAD_ALL;
		if (flags != order->GetRVTransportFlags()) this->ModifyOrder(sel_ord, MOF_RV_TRANSPORT, flags);

		/* RoRo: unloading road vehicles is mutually exclusive with unloading normal cargo. */
		if (order->GetUnloadType() != OrderUnloadType::NoUnload) {
			this->ModifyOrder(sel_ord, MOF_UNLOAD, to_underlying(OrderUnloadType::NoUnload));
		}
	}

	/**
	 * Handle a road vehicle transport load choice from the load dropdown: set the given vehicle
	 * transport load flags, and (being mutually exclusive) stop loading normal cargo. The normal-cargo
	 * load type is always reset, so that the two systems never load at the same station order.
	 */
	void OrderClick_RVLoad(uint8_t load_flags)
	{
		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);
		if (order == nullptr || !order->IsType(OT_GOTO_STATION)) return;

		/* Only the load-side bits change: unloading road vehicles is an independent choice which may
		 * stay set on the same order (the mutual exclusion is only between loading and unloading
		 * *normal cargo*). */
		const uint8_t flags = (order->GetRVTransportFlags() & (ORVTF_UNLOAD | ORVTF_UNLOAD_ALL)) |
				(load_flags & (ORVTF_LOAD | ORVTF_MATCH_DEST | ORVTF_WAIT));
		if (flags != order->GetRVTransportFlags()) this->ModifyOrder(sel_ord, MOF_RV_TRANSPORT, flags);
		if (order->GetLoadType() != OrderLoadType::NoLoad) {
			this->ModifyOrder(sel_ord, MOF_LOAD, to_underlying(OrderLoadType::NoLoad));
		}
	}

	/**
	 * Handle a road vehicle transport unload choice from the unload dropdown: set the given vehicle
	 * transport unload flags, and (being mutually exclusive) stop unloading normal cargo.
	 */
	void OrderClick_RVUnload(uint8_t unload_flags)
	{
		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);
		if (order == nullptr || !order->IsType(OT_GOTO_STATION)) return;

		/* Only the unload-side bits change: loading road vehicles is an independent choice which may
		 * stay set on the same order. */
		const uint8_t flags = (order->GetRVTransportFlags() & (ORVTF_LOAD | ORVTF_MATCH_DEST | ORVTF_WAIT)) |
				(unload_flags & (ORVTF_UNLOAD | ORVTF_UNLOAD_ALL));
		if (flags != order->GetRVTransportFlags()) this->ModifyOrder(sel_ord, MOF_RV_TRANSPORT, flags);
		if (order->GetUnloadType() != OrderUnloadType::NoUnload) {
			this->ModifyOrder(sel_ord, MOF_UNLOAD, to_underlying(OrderUnloadType::NoUnload));
		}
	}

	/**
	 * Handle the click on the service.
	 * @param i The optional depot action to modify the order with.
	 */
	void OrderClick_Service(int i)
	{
		VehicleOrderID sel_ord = this->OrderGetSel();

		if (i < 0) {
			const Order *order = OrderAt(sel_ord);
			if (order == nullptr) return;
			i = (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) ? DA_ALWAYS_GO : DA_SERVICE;
		}
		this->ModifyOrder(sel_ord, MOF_DEPOT_ACTION, i);
	}

	/**
	 * Handle the click on the service in nearest depot button.
	 */
	void OrderClick_NearestDepot()
	{
		Order order;
		order.MakeGoToDepot(DepotID::Invalid(), {OrderDepotTypeFlag::PartOfOrders},
				(_settings_client.gui.new_nonstop || _settings_game.order.nonstop_only) && this->RefType() != VehicleType::Ship ? ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS : ONSF_STOP_EVERYWHERE);
		order.SetDepotActionType(ODATFB_NEAREST_DEPOT);

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the try acquire slot button.
	 */
	void OrderClick_TryAcquireSlot()
	{
		Order order;
		order.MakeTryAcquireSlot();

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the execute-schedule button.
	 */
	void OrderClick_ExecuteSchedule()
	{
		Order order;
		order.MakeExecuteSchedule();

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the release slot button.
	 */
	void OrderClick_ReleaseSlot()
	{
		Order order;
		order.MakeReleaseSlot();

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the release slot group button.
	 */
	void OrderClick_ReleaseSlotGroup()
	{
		Order order;
		order.MakeReleaseSlotGroup();

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the change counter button.
	 */
	void OrderClick_ChangeCounter()
	{
		Order order;
		order.MakeChangeCounter();

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the text label button.
	 */
	void OrderClick_TextLabel()
	{
		Order order;
		order.MakeLabel(OLST_TEXT);

		this->InsertNewOrder(order);
	}

	/**
	 * Handle the click on the unload button.
	 * @param unload_type Unload flag to apply. If matches existing unload type, toggles to default of 'unload if possible'.
	 * @param toggle If we toggle or not (used for hotkey behavior)
	 */
	void OrderClick_Unload(OrderUnloadType unload_type, bool toggle = false)
	{
		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);

		if (order == nullptr) return;

		/* RoRo: choosing a normal-cargo unload leaves road vehicle transport - unloading road vehicles
		 * (and unload-all) is mutually exclusive with unloading normal cargo. A road vehicle's own
		 * "be unloaded here" is a separate toggle and is not touched here. */
		if (order->IsType(OT_GOTO_STATION) && this->CarrierTransportTogglesApply()) {
			const uint8_t flags = order->GetRVTransportFlags() & ~(ORVTF_UNLOAD | ORVTF_UNLOAD_ALL);
			if (flags != order->GetRVTransportFlags()) this->ModifyOrder(sel_ord, MOF_RV_TRANSPORT, flags);
		}

		if (toggle && order->GetUnloadType() == unload_type) {
			unload_type = OrderUnloadType::UnloadIfPossible;
		}
		if (order->GetUnloadType() == unload_type && unload_type != OrderUnloadType::CargoTypeUnload) return; // If we still match, do nothing

		if (order->GetUnloadType() != unload_type) {
			this->ModifyOrder(sel_ord, MOF_UNLOAD, to_underlying(unload_type));
		}

		if (unload_type == OrderUnloadType::Transfer || unload_type == OrderUnloadType::Unload) {
			/* Transfer and unload orders with leave empty as default */
			this->ModifyOrder(sel_ord, MOF_LOAD, to_underlying(OrderLoadType::NoLoad), false);
			this->SetWidgetDirty(WID_O_FULL_LOAD);
		} else if (unload_type == OrderUnloadType::CargoTypeUnload) {
			if (this->HasVehicle()) ShowCargoTypeOrdersWindow(this->vehicle, this, sel_ord, CTOWV_UNLOAD);
		}
	}

	/**
	 * Handle the click on the nonstop button.
	 * @param non_stop what non-stop type to use; -1 to use the 'next' one, -2 to toggle the via state.
	 */
	void OrderClick_Nonstop(int non_stop)
	{
		if (this->HasVehicle() && !this->vehicle->IsGroundVehicle()) return;

		VehicleOrderID sel_ord = this->OrderGetSel();
		const Order *order = OrderAt(sel_ord);

		if (order == nullptr || order->GetNonStopType() == non_stop) return;

		/* Keypress if negative, so 'toggle' to the next */
		if (non_stop == -1) {
			non_stop = order->GetNonStopType() ^ ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS;
		} else if (non_stop == -2) {
			if (!order->IsType(OT_GOTO_STATION)) return;
			non_stop = order->GetNonStopType() ^ ONSF_NO_STOP_AT_DESTINATION_STATION;
		}

		this->SetWidgetDirty(WID_O_NON_STOP);
		this->ModifyOrder(sel_ord, MOF_NON_STOP, non_stop);
	}

	/**
	 * Handle the click on the skip button.
	 * If ctrl is pressed, skip to selected order, else skip to current order + 1
	 */
	void OrderClick_Skip()
	{
		if (!this->HasVehicle()) return; // skipping needs an executing vehicle

		/* Don't skip when there's nothing to skip */
		if (_ctrl_pressed && this->vehicle->cur_implicit_order_index == this->OrderGetSel()) return;
		if (NumOrders() <= 1) return;

		Command<Commands::SkipToOrder>::Post(_ctrl_pressed ? STR_ERROR_CAN_T_SKIP_TO_ORDER : STR_ERROR_CAN_T_SKIP_ORDER,
				this->vehicle->tile, this->vehicle->index, _ctrl_pressed ? this->OrderGetSel() : ((this->vehicle->cur_implicit_order_index + 1) % NumOrders()));
	}

	/**
	 * Handle the click on the delete button.
	 */
	void OrderClick_Delete()
	{
		/* When networking, move one order lower */
		int selected = this->selected_order + (int)_networking;

		if (this->PostDelete(this->OrderGetSel())) {
			this->selected_order = selected >= NumOrders() ? -1 : selected;
			this->UpdateButtonState();
		}
	}

	/**
	 * Handle the click on the 'stop sharing' button.
	 * If 'End of Shared Orders' isn't selected, do nothing. If Ctrl is pressed, call OrderClick_Delete and exit.
	 * To stop sharing this vehicle order list, we copy the orders of a vehicle that share this order list. That way we
	 * exit the group of shared vehicles while keeping the same order list.
	 */
	void OrderClick_StopSharing()
	{
		if (!this->HasVehicle() || this->vehicle->IsExecutingSchedule()) return;
		/* Don't try to stop sharing orders if 'End of Shared Orders' isn't selected. */
		if (this->selected_order != NumOrders()) return;
		const Vehicle *other_shared = this->vehicle->GetOtherPrimarySharedVehicle();
		if (other_shared == nullptr) return;
		/* If Ctrl is pressed, delete the order list as if we clicked the 'Delete' button. */
		if (_ctrl_pressed) {
			this->OrderClick_Delete();
			return;
		}

		/* The other vehicle may be executing a sub-schedule; copy its home list. */
		if (Command<Commands::CloneOrder>::Post(STR_ERROR_CAN_T_STOP_SHARING_ORDER_LIST, this->vehicle->tile, CO_COPY_PRIMARY, this->vehicle->index, other_shared->index)) {
			this->UpdateButtonState();
		}
	}

	/**
	 * Handle the click on the refit button.
	 * If ctrl is pressed, cancel refitting, else show the refit window.
	 * @param i Selected refit command.
	 * @param auto_refit Select refit for auto-refitting.
	 */
	void OrderClick_Refit(int i, bool auto_refit)
	{
		/* A standalone/shared order list has no vehicle, and Commands::OrderRefit (the only
		 * way to set the refit cargo of an order) works on a vehicle's orders only, so there
		 * is nothing to do here. */
		if (!this->HasVehicle()) return;

		if (_ctrl_pressed) {
			/* Cancel refitting */
			Command<Commands::OrderRefit>::Post(this->vehicle->tile, this->vehicle->index, this->OrderGetSel(), CARGO_NO_REFIT);
		} else {
			if (i == 1) { // Auto-refit to available cargo type.
				Command<Commands::OrderRefit>::Post(this->vehicle->tile, this->vehicle->index, this->OrderGetSel(), CARGO_AUTO_REFIT);
			} else {
				ShowVehicleRefitWindow(this->vehicle, this->OrderGetSel(), this, auto_refit);
			}
		}
	}

	void OrderClick_RefitHotkey()
	{
		if (const Order *order = OrderAt(this->OrderGetSel()); order != nullptr && order->IsExternalTripOrder()) {
			this->OrderClick_Refit(0, true);
			return;
		}
		if (this->IsWidgetActiveInLayout(WID_O_REFIT)) {
			this->OrderClick_Refit(0, false);
		} else if (this->IsWidgetActiveInLayout(WID_O_REFIT_DROPDOWN)) {
			this->OrderClick_Refit(0, true);
		}
	}

	void OrderClick_DuplicateHotkey()
	{
		this->OrderClick_Duplicate();
	}

	void OrderClick_RetargetJumpHotkey()
	{
		VehicleOrderID sel = this->OrderGetSel();
		const Order *order = OrderAt(sel);
		if (order != nullptr && order->IsType(OT_CONDITIONAL)) {
			this->OrderClick_Goto(OPOS_CONDITIONAL_RETARGET);
		}
	}

	/**
	 * Handle the click on the reverse order list button.
	 */
	void OrderClick_ReverseOrderList(ReverseOrderOperation subcommand)
	{
		Command<Commands::ReverseOrderList>::Post(STR_ERROR_CAN_T_MOVE_THIS_ORDER, this->vehicle->tile, this->vehicle->index, subcommand);
	}

	/** Cache auto-refittability of the vehicle chain. */
	void UpdateAutoRefitState()
	{
		this->can_do_refit = false;
		this->can_do_autorefit = false;
		for (const Vehicle *w = this->vehicle; w != nullptr; w = w->IsArticulatedCallbackVehicleType() ? w->Next() : nullptr) {
			if (IsEngineRefittable(w->engine_type)) this->can_do_refit = true;
			if (Engine::Get(w->engine_type)->info.misc_flags.Test(EngineMiscFlag::AutoRefit)) this->can_do_autorefit = true;
		}
	}

	int GetOrderManagementPlane() const
	{
		/* List mode always shows the per-order management button. */
		if (!this->HasVehicle()) return DP_MGMT_BTN;
		return this->selected_order == NumOrders() ? DP_MGMT_LIST_BTN : DP_MGMT_BTN;
	}

public:
	OrdersWindow(WindowDesc &desc, const Vehicle *v) : GeneralVehicleWindow(desc, v)
	{
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_O_SCROLLBAR);
		/* Hide the optional destination row before measuring the window. Its
		 * cached plane already starts hidden, so the first button update would
		 * otherwise hide it without recomputing the space it occupied. */
		if (auto *city = this->GetWidget<NWidgetStacked>(WID_O_SEL_EXTERNAL_CITY); city != nullptr) {
			city->SetDisplayedPlane(this->current_external_city_plane);
		}
		if (auto *preview = this->GetWidget<NWidgetStacked>(WID_O_SEL_DECOUPLE_PREVIEW); preview != nullptr) {
			preview->SetDisplayedPlane(SZSP_NONE);
			this->decouple_scroll = this->GetScrollbar(WID_O_DECOUPLE_SCROLLBAR);
			this->GetWidget<NWidgetStacked>(WID_O_SEL_DECOUPLE_VALUE)->SetDisplayedPlane(SZSP_NONE);
		}
		if (NWidgetCore *nwid = this->GetWidget<NWidgetCore>(WID_O_DEPOT_ACTION); nwid != nullptr) {
			nwid->SetToolTip(STR_ORDER_TRAIN_DEPOT_ACTION_TOOLTIP + to_underlying(v->type));
		}
		this->GetWidget<NWidgetStacked>(WID_O_SEL_OCCUPANCY)->SetDisplayedPlane(_settings_client.gui.show_order_occupancy_by_default ? 0 : SZSP_NONE);
		this->SetWidgetLoweredState(WID_O_OCCUPANCY_TOGGLE, _settings_client.gui.show_order_occupancy_by_default);
		this->current_aux_planes.fill(SZSP_NONE);
		this->current_value_plane = DP_COND_VALUE_NUMBER;
		this->current_mgmt_plane = this->GetOrderManagementPlane();
		if (v->owner == _local_company) {
			auto setup_plane = [&](WidgetID id, int current, bool independent) {
				NWidgetStacked *sel = this->GetWidget<NWidgetStacked>(id);
				sel->independent_planes = independent;
				sel->SetDisplayedPlane(current);
			};
			for (size_t i = 0; i < this->current_aux_planes.size(); i++) {
				setup_plane((WidgetID)(WID_O_SEL_COND_AUX + i), this->current_aux_planes[i], true);
			}
			setup_plane(WID_O_SEL_COND_VALUE, this->current_value_plane, true);
			setup_plane(WID_O_SEL_MGMT, this->current_mgmt_plane, false);
		}
		this->FinishInitNested(v->index);

		this->owner = v->owner;

		this->UpdateAutoRefitState();

		if (_settings_client.gui.quick_goto && v->owner == _local_company) {
			/* If there are less than 2 station, make Go To active. */
			int station_orders = 0;
			for (const Order *order : v->Orders()) {
				if (order->IsType(OT_GOTO_STATION)) station_orders++;
			}

			if (station_orders < 2) this->OrderClick_Goto(OPOS_GOTO);
		}
		this->OnInvalidateData(VIWD_MODIFY_ORDERS);
	}

	/**
	 * Editor window for a standalone (player-created) order list.
	 * Uses the train layout, as it contains every possible editing row; all
	 * vehicle-type gates are relaxed for the standalone target.
	 */
	OrdersWindow(WindowDesc &desc, OrderListID id) : GeneralVehicleWindow(desc, nullptr)
	{
		this->order_list = OrderList::GetIfValid(id);
		assert(this->order_list != nullptr);
		this->list_id = id;

		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_O_SCROLLBAR);
		if (auto *preview = this->GetWidget<NWidgetStacked>(WID_O_SEL_DECOUPLE_PREVIEW); preview != nullptr) {
			preview->SetDisplayedPlane(SZSP_NONE);
			this->decouple_scroll = this->GetScrollbar(WID_O_DECOUPLE_SCROLLBAR);
		}
		/* No occupancy data without executing vehicles. */
		if (auto *occupancy = this->GetWidget<NWidgetStacked>(WID_O_SEL_OCCUPANCY); occupancy != nullptr) occupancy->SetDisplayedPlane(SZSP_NONE);
		this->current_aux_planes.fill(SZSP_NONE);
		this->current_value_plane = DP_COND_VALUE_NUMBER;
		{
			/* The read-only layout for another company's schedule has none of the editing
			 * selectors, so they are set up only when they are part of this tree. */
			auto setup_plane = [&](WidgetID wid, int current, bool independent) {
				NWidgetStacked *sel = this->GetWidget<NWidgetStacked>(wid);
				if (sel == nullptr) return;
				sel->independent_planes = independent;
				sel->SetDisplayedPlane(current);
			};
			for (size_t i = 0; i < this->current_aux_planes.size(); i++) {
				setup_plane((WidgetID)(WID_O_SEL_COND_AUX + i), this->current_aux_planes[i], true);
			}
			setup_plane(WID_O_SEL_COND_VALUE, this->current_value_plane, true);
			setup_plane(WID_O_SEL_MGMT, DP_MGMT_BTN, false);
			this->current_mgmt_plane = DP_MGMT_BTN;
		}
		this->FinishInitNested(id.base());

		this->owner = this->order_list->GetCompany();

		this->OnInvalidateData(VIWD_MODIFY_ORDERS);
	}

	void Close(int data = 0) override
	{
		CloseWindowById(WindowClass::VehicleCargoTypeLoadOrders, this->window_number, false);
		if (this->goto_type == OPOS_EXTERNAL_RETURN) ResetObjectToPlace();
		CloseWindowById(WindowClass::VehicleCargoTypeUnloadOrders, this->window_number, false);
		CloseWindowById(WindowClass::DecoupleSchedulePicker, this->window_number, false);
		if (this->HasVehicle()) FocusWindowById(WindowClass::VehicleView, this->window_number);
		this->GeneralVehicleWindow::Close();
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_O_PLAN_FARE:
				size.width = std::max(GetStringBoundingBox(STR_FARE_PLAN_BUTTON).width, GetStringBoundingBox(STR_FARE_REFERENCED_PLAN).width) + padding.width;
				break;
			case WID_O_DECOUPLE_PREVIEW:
				size.height = ScaleGUITrad(GetVehicleHeight(VehicleType::Train) + 12) + GetCharacterHeight(FontSize::Normal) + padding.height + 2 * WidgetDimensions::scaled.vsep_normal;
				break;

			case WID_O_SEL_DECOUPLE_PREVIEW:
				/* A hidden (SZSP_NONE) plane reports no resize in either direction. The
				 * vertical body aggregates resize widths as lcm, so a hidden selection
				 * would zero out the horizontal resize step of the whole window. Keep
				 * the chain alive with a unit step while the plane stays zero-sized. */
				resize.width = 1;
				break;

			case WID_O_OCCUPANCY_LIST:
				size.width = GetStringBoundingBox(GetString(STR_ORDERS_OCCUPANCY_PERCENT, GetParamMaxValue(100))).width + 10 + WidgetDimensions::unscaled.framerect.Horizontal();
				/* FALL THROUGH */

			case WID_O_SEL_OCCUPANCY:
			case WID_O_ORDER_LIST:
				resize.height = GetCharacterHeight(FontSize::Normal);
				size.height = 6 * resize.height + padding.height;
				break;

			case WID_O_COND_VARIABLE: {
				Dimension d = {0, 0};
				for (const auto &ocv : _order_conditional_variable) {
					if (this->RefType() != VehicleType::Train && (ocv == OrderConditionVariable::FreePlatforms || ocv == OrderConditionVariable::DecouplePart || ocv == OrderConditionVariable::CoupleTargetSlot)) {
						continue;
					}
					d = maxdim(d, GetStringBoundingBox(OrderStringForVariable(this->vehicle, ocv)));
				}
				d.width += padding.width;
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_O_COND_COMPARATOR: {
				Dimension d = GetStringListBoundingBox(_order_conditional_condition);
				d.width += padding.width;
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_O_DELETE: {
				Dimension d = maxdim(GetStringBoundingBox(STR_ORDERS_DELETE_BUTTON), GetStringBoundingBox(STR_ORDERS_DELETE_ALL_BUTTON));
				d.width += padding.width;
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_O_OCCUPANCY_TOGGLE:
				size.width = GetStringBoundingBox(GetString(STR_ORDERS_OCCUPANCY_PERCENT, GetParamMaxValue(100))).width + 10 + WidgetDimensions::unscaled.framerect.Horizontal();
				break;

			case WID_O_TIMETABLE_VIEW: {
				Dimension d = GetStringBoundingBox(STR_ORDERS_TIMETABLE_VIEW);
				Dimension spr_d = GetSpriteSize(SPR_WARNING_SIGN);
				d.width += spr_d.width + WidgetDimensions::scaled.hsep_normal;
				d.height = std::max(d.height, spr_d.height);
				d.width += padding.width;
				d.height += padding.height;
				size = maxdim(size, d);
				break;
			}

			case WID_O_SHARED_ORDER_LIST:
			case WID_O_ADD_VEH_GROUP:
				size.width = std::max(size.width, NWidgetLeaf::GetResizeBoxDimension().width);
				break;
		}
	}

	/**
	 * Some data on this window has become invalid.
	 * @param data Information about the changed data.
	 * @param gui_scope Whether the call is done from GUI scope. You may not do everything when not in GUI scope. See #InvalidateWindowData() for details.
	 */
	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		switch (data) {
			case VIWD_AUTOREPLACE:
				/* Autoreplace replaced the vehicle */
				this->vehicle = Vehicle::Get(this->window_number);
				[[fallthrough]];

			case VIWD_CONSIST_CHANGED:
				/* Vehicle composition was changed. */
				this->UpdateAutoRefitState();
				break;

			case VIWD_REMOVE_ALL_ORDERS:
				/* Removed / replaced all orders (after deleting / sharing) */
				if (this->selected_order == -1) break;

				this->CloseChildWindows();
				HideDropDownMenu(this);
				this->selected_order = -1;
				break;

			case VIWD_MODIFY_ORDERS:
				/* Some other order changes */
				break;

			default:
				if (gui_scope) break; // only do this once; from command scope
				this->OnOrderMove(GB(data, 0, 16), GB(data, 16, 16), 1);
				break;
		}

		this->vscroll->SetCount(NumOrders() + 1);
		if (gui_scope) {
			if (this->HasVehicle() &&
					(this->GetWidget<NWidgetStacked>(WID_O_SEL_BOTTOM_MIDDLE) != nullptr) != (this->vehicle->owner == _local_company)) {
				/* The surviving primary can belong to another company. Rebuild
				 * the window in GUI scope using that vehicle's proper layout. */
				const Vehicle *v = this->vehicle;
				this->Close();
				ShowOrdersWindow(v);
				return;
			}
			this->UpdateButtonState();
			if (this->GetWidget<NWidgetCore>(WID_O_WAIT_COUPLE_COMPANY) != nullptr && this->IsWidgetLowered(WID_O_WAIT_COUPLE_COMPANY)) {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order != nullptr && order->IsType(OT_WAIT_COUPLE)) ReplaceDropDownList(this, this->BuildWaitCoupleCompanyList(*order), -1);
			}
			InvalidateWindowClassesData(WindowClass::VehicleCargoTypeLoadOrders, 0);
			InvalidateWindowClassesData(WindowClass::VehicleCargoTypeUnloadOrders, 0);
		}
	}

	void OnOrderMove(VehicleOrderID from, VehicleOrderID to, uint16_t count)
	{
		/* Moving an order. If one of these is INVALID_VEH_ORDER_ID, then
		 * the order is being created / removed */
		if (this->selected_order == -1) return;

		if (from == to || count == 0) return; // no need to change anything

		if (this->selected_order < from || this->selected_order >= from + count) {
			/* Moving from preceding order? */
			if (from < this->selected_order) this->selected_order -= count;
			/* Moving to   preceding order? */
			if (to <= this->selected_order) this->selected_order += count;
			return;
		}

		/* Now we are modifying the selected order */
		if (to == INVALID_VEH_ORDER_ID) {
			/* Deleting selected order */
			this->CloseChildWindows();
			HideDropDownMenu(this);
			this->selected_order = -1;
			return;
		}

		/* Moving selected order */
		this->selected_order = to;

		/* Scroll to the new order. */
		if (from == INVALID_VEH_ORDER_ID && to != INVALID_VEH_ORDER_ID && !this->vscroll->IsVisible(to)) {
			this->vscroll->ScrollTowards(to);
		}
	}

	virtual EventState OnCTRLStateChange() override
	{
		this->UpdateButtonState();
		return EventState::NotHandled;
	}

	void UpdateButtonState()
	{
		this->primary_shared_orders = this->HasVehicle() && this->vehicle->GetOtherPrimarySharedVehicle() != nullptr;
		if (!IsLocalTarget()) {
			/* The read-only layout for another company's schedule has no occupancy pane at all. */
			if (auto *occupancy = this->GetWidget<NWidgetStacked>(WID_O_SEL_OCCUPANCY); occupancy != nullptr) {
				occupancy->SetDisplayedPlane(IsWidgetLowered(WID_O_OCCUPANCY_TOGGLE) ? 0 : SZSP_NONE);
			}
			return; // No buttons are displayed with competitor order windows.
		}

		bool executing_schedule = this->HasVehicle() && this->vehicle->IsExecutingSchedule();
		bool shared_orders = executing_schedule ? this->vehicle->IsOrderListShared() : this->primary_shared_orders;
		this->SetWidgetDisabledState(WID_O_STOP_SHARING, executing_schedule);
		VehicleOrderID sel = this->OrderGetSel();
		const Order *order = OrderAt(sel);

		this->SetWidgetDisabledState(WID_O_AUTO_REFIT_STATE, !this->HasVehicle() || !this->IsStopRefitOrder(order));

		/* Second row. */
		/* skip */
		this->SetWidgetDisabledState(WID_O_SKIP, !this->HasVehicle() || NumOrders() <= 1);

		/* delete / stop sharing / exit execution */
		NWidgetStacked *delete_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_BOTTOM_MIDDLE);
		if (executing_schedule && this->selected_order == NumOrders()) {
			/* The 'End of executed schedule' order is selected, show the 'exit execution' button. */
			delete_sel->SetDisplayedPlane(DP_BOTTOM_MIDDLE_EXIT_EXECUTE);
		} else if (shared_orders && !executing_schedule && this->selected_order == NumOrders()) {
			/* The 'End of Shared Orders' order is selected, show the 'stop sharing' button. */
			delete_sel->SetDisplayedPlane(DP_BOTTOM_MIDDLE_STOP_SHARING);
		} else {
			/* The 'End of Shared Orders' order isn't selected, show the 'delete' button. */
			delete_sel->SetDisplayedPlane(DP_BOTTOM_MIDDLE_DELETE);
			this->SetWidgetDisabledState(WID_O_DELETE,
				(uint)NumOrders() + ((shared_orders || NumOrders() != 0) ? 1 : 0) <= (uint)this->selected_order);

			/* Set the tooltip of the 'delete' button depending on whether the
			 * 'End of Orders' order or a regular order is selected. */
			NWidgetCore *nwi = this->GetWidget<NWidgetCore>(WID_O_DELETE);
			if (this->selected_order == NumOrders()) {
				nwi->SetStringTip(STR_ORDERS_DELETE_ALL_BUTTON, STR_ORDERS_DELETE_ALL_TOOLTIP);
			} else {
				nwi->SetStringTip(STR_ORDERS_DELETE_BUTTON, STR_ORDERS_DELETE_TOOLTIP);
			}
		}

		/* First row. */
		this->RaiseWidget(WID_O_FULL_LOAD);
		this->RaiseWidget(WID_O_UNLOAD);

		/* Selection widgets. */
		/* Train or road vehicle. */
		NWidgetStacked *train_row_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_TOP_ROW_GROUNDVEHICLE);
		NWidgetStacked *left_sel      = this->GetWidget<NWidgetStacked>(WID_O_SEL_TOP_LEFT);
		NWidgetStacked *middle_sel    = this->GetWidget<NWidgetStacked>(WID_O_SEL_TOP_MIDDLE);
		NWidgetStacked *right_sel     = this->GetWidget<NWidgetStacked>(WID_O_SEL_TOP_RIGHT);
		/* Ship or airplane. */
		NWidgetStacked *row_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_TOP_ROW);
		if (auto *external_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_EXTERNAL_REFIT); external_sel != nullptr) {
			external_sel->SetDisplayedPlane(order != nullptr && order->IsExternalTripOrder() ? 1 : 0);
		}
		auto *external_city_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_EXTERNAL_CITY);
		if (external_city_sel != nullptr) external_city_sel->SetDisplayedPlane(order != nullptr && order->IsExternalFlightOrder() ? 0 : SZSP_NONE);
		assert(row_sel != nullptr || (train_row_sel != nullptr && left_sel != nullptr && middle_sel != nullptr && right_sel != nullptr));

		NWidgetStacked *aux_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_AUX);
		NWidgetStacked *aux2_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_AUX2);
		NWidgetStacked *aux3_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_AUX3);
		NWidgetStacked *aux4_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_AUX4);
		NWidgetStacked *mgmt_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_MGMT);
		mgmt_sel->SetDisplayedPlane(this->GetOrderManagementPlane());

		auto *preview_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_DECOUPLE_PREVIEW);
		if (preview_sel != nullptr) preview_sel->SetDisplayedPlane(this->GetDecouplePreviewOrder() != nullptr ? 0 : SZSP_NONE);

		auto aux_plane_guard = scope_guard([&]() {
			bool reinit = false;
			auto reinit_on_plane_change = [&reinit](NWidgetStacked *sel, int &current) {
				if (current != sel->shown_plane) {
					current = sel->shown_plane;
					reinit = true;
				}
			};
			if (preview_sel != nullptr) reinit_on_plane_change(preview_sel, this->current_decouple_plane);
			if (external_city_sel != nullptr) reinit_on_plane_change(external_city_sel, this->current_external_city_plane);
			reinit_on_plane_change(aux_sel, this->current_aux_planes[0]);
			reinit_on_plane_change(aux2_sel, this->current_aux_planes[1]);
			reinit_on_plane_change(aux3_sel, this->current_aux_planes[2]);
			reinit_on_plane_change(aux4_sel, this->current_aux_planes[3]);
			reinit_on_plane_change(this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE), this->current_value_plane);

			if ((this->current_mgmt_plane == SZSP_NONE) != (mgmt_sel->shown_plane == SZSP_NONE)) {
				this->current_mgmt_plane = mgmt_sel->shown_plane;
				reinit = true;
			} else if (this->current_mgmt_plane != mgmt_sel->shown_plane) {
				this->current_mgmt_plane = mgmt_sel->shown_plane;
			}
			if (reinit) this->ReInit();
		});

		aux_sel->SetDisplayedPlane(SZSP_NONE);
		aux2_sel->SetDisplayedPlane(SZSP_NONE);
		aux3_sel->SetDisplayedPlane(SZSP_NONE);
		aux4_sel->SetDisplayedPlane(SZSP_NONE);

		if (order == nullptr) {
			if (row_sel != nullptr) {
				row_sel->SetDisplayedPlane(DP_ROW_LOAD);
			} else {
				train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_NORMAL);
				left_sel->SetDisplayedPlane(DP_LEFT_LOAD);
				middle_sel->SetDisplayedPlane(DP_MIDDLE_UNLOAD);
				right_sel->SetDisplayedPlane(DP_RIGHT_EMPTY);
				this->DisableWidget(WID_O_NON_STOP);
				this->RaiseWidget(WID_O_NON_STOP);
			}
			this->DisableWidget(WID_O_FULL_LOAD);
			this->DisableWidget(WID_O_UNLOAD);
			this->DisableWidget(WID_O_REFIT_DROPDOWN);
			this->DisableWidget(WID_O_MGMT_BTN);
		} else {
			this->SetWidgetDisabledState(WID_O_FULL_LOAD, (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) != 0); // full load
			this->SetWidgetDisabledState(WID_O_UNLOAD,    (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) != 0); // unload
			this->EnableWidget(WID_O_MGMT_BTN);

				/* RoRo: vehicle carriers show their own load/unload option on the buttons; for a
				 * road vehicle itself the toggles live in the manage-order menu now. A train may be
				 * both a carrier and itself carried, so it keeps the carrier button labels. */
				{
					/* this->vehicle is nullptr while a standalone/shared order list is edited; such a
					 * list is not a carrier, so it gets the normal cargo button labels. */
					const bool is_vehicle_only = !this->IsRoadVehicle() && this->IsVehicleOnlyCarrier();
				if (is_vehicle_only) {
					/* Fixed labels, like the cargo buttons always show "full load any cargo" /
					 * "unload all": the pressed state and the dropdown show which of the two
					 * options (any / next stop, matching / unload all) is currently active. */
					this->GetWidget<NWidgetCore>(WID_O_FULL_LOAD)->SetString(STR_ORDER_DROP_RV_LOAD_NEXT);
					this->GetWidget<NWidgetCore>(WID_O_UNLOAD)->SetString(STR_ORDER_DROP_UNLOAD_ALL_ROAD_VEHICLES);
				} else {
					this->GetWidget<NWidgetCore>(WID_O_FULL_LOAD)->SetString(STR_ORDER_TOGGLE_FULL_LOAD);
					this->GetWidget<NWidgetCore>(WID_O_UNLOAD)->SetString(STR_ORDER_TOGGLE_UNLOAD);
				}
			}

			switch (order->GetType()) {
				case OT_GOTO_STATION:
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_LOAD);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_NORMAL);
						left_sel->SetDisplayedPlane(DP_LEFT_LOAD);
						middle_sel->SetDisplayedPlane(DP_MIDDLE_UNLOAD);
						right_sel->SetDisplayedPlane(DP_RIGHT_REFIT);
						this->EnableWidget(WID_O_NON_STOP);
						this->SetWidgetLoweredState(WID_O_NON_STOP, order->GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
					}
					/* RoRo: a dedicated road vehicle carrier marks the "next stop" / "unload all" options
					 * as pressed; every other vehicle shows the plain cargo pressed states. */
					if (!this->IsVehicleOnlyCarrier()) {
						this->SetWidgetLoweredState(WID_O_FULL_LOAD, order->GetLoadType() == OrderLoadType::FullLoadAny);
						this->SetWidgetLoweredState(WID_O_UNLOAD, order->GetUnloadType() == OrderUnloadType::Unload);
					} else {
						this->SetWidgetLoweredState(WID_O_FULL_LOAD, (order->GetRVTransportFlags() & ORVTF_MATCH_DEST) != 0);
						this->SetWidgetLoweredState(WID_O_UNLOAD, (order->GetRVTransportFlags() & ORVTF_UNLOAD_ALL) != 0);
					}

				/* Can only do refitting when stopping at the destination and loading cargo.
				 * Also enable the button if a refit is already set to allow clearing it. */
				this->SetWidgetDisabledState(WID_O_REFIT_DROPDOWN,
						order->GetLoadType() == OrderLoadType::NoLoad || (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) ||
						((!this->can_do_refit || !this->can_do_autorefit) && !order->IsRefit()));

					break;

				case OT_GOTO_WAYPOINT:
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_LOAD);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_NORMAL);
						left_sel->SetDisplayedPlane(DP_LEFT_REVERSE);
						middle_sel->SetDisplayedPlane(DP_MIDDLE_WAYPOINT_STOP);
						this->EnableWidget(WID_O_WAYPOINT_STOP);
						this->SetWidgetLoweredState(WID_O_WAYPOINT_STOP, order->GetWaypointFlags().Test(OrderWaypointFlag::Stop));
						right_sel->SetDisplayedPlane(DP_RIGHT_EMPTY);
						this->EnableWidget(WID_O_NON_STOP);
						this->SetWidgetLoweredState(WID_O_NON_STOP, order->GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
						this->EnableWidget(WID_O_REVERSE);
						this->SetWidgetLoweredState(WID_O_REVERSE, order->GetWaypointFlags().Test(OrderWaypointFlag::Reverse));
					}
					this->DisableWidget(WID_O_UNLOAD);
					this->DisableWidget(WID_O_REFIT_DROPDOWN);
					break;

				case OT_GOTO_DEPOT:
					if (order->IsExternalTripOrder()) {
						this->GetWidget<NWidgetCore>(WID_O_UNLOAD)->SetString(STR_ORDER_DROP_NO_UNLOADING);
						this->SetWidgetLoweredState(WID_O_FULL_LOAD, order->GetLoadType() == OrderLoadType::FullLoadAny);
						this->SetWidgetLoweredState(WID_O_UNLOAD, order->GetUnloadType() == OrderUnloadType::NoUnload);
					}
					this->SetWidgetDisabledState(WID_O_DEPOT_ACTION, IsDepotActionFixedToStop(this->vehicle, order) && !CanChooseExternalTrip(this->vehicle, order));
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(order->IsExternalTripOrder() ? DP_ROW_LOAD : DP_ROW_DEPOT);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_NORMAL);
						left_sel->SetDisplayedPlane(order->IsExternalTripOrder() ? DP_LEFT_LOAD : DP_LEFT_REFIT);
						middle_sel->SetDisplayedPlane(order->IsExternalTripOrder() ? DP_MIDDLE_UNLOAD : DP_MIDDLE_SERVICE);
						right_sel->SetDisplayedPlane(order->IsExternalTripOrder() ? DP_RIGHT_EXTERNAL : DP_RIGHT_EMPTY);
						this->EnableWidget(WID_O_NON_STOP);
						this->SetWidgetLoweredState(WID_O_NON_STOP, order->GetNonStopType() & ONSF_NO_STOP_AT_INTERMEDIATE_STATIONS);
					}
				/* Disable refit button if the order is no 'always go' order.
				 * However, keep the service button enabled for refit-orders to allow clearing refits (without knowing about ctrl). */
				this->SetWidgetDisabledState(WID_O_REFIT,
							!order->IsExternalTripOrder() && (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service) || (order->GetDepotActionType() & ODATFB_HALT) ||
							(!this->can_do_refit && !order->IsRefit())));
					break;

				case OT_CONDITIONAL: {
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_CONDITIONAL);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_CONDITIONAL);
					}

					OrderConditionVariable ocv = (order == nullptr) ? OrderConditionVariable::LoadPercentage : order->GetConditionVariable();
					bool is_cargo = (ocv == OrderConditionVariable::CargoAcceptance || ocv == OrderConditionVariable::CargoWaiting);
					bool is_slot_occupancy = (ocv == OrderConditionVariable::SlotOccupancy || ocv == OrderConditionVariable::VehicleInSlot);
					bool is_slot_group_occupancy = (ocv == OrderConditionVariable::VehicleInSlotGroup);
					bool is_auxiliary_cargo = (ocv == OrderConditionVariable::CargoLoadPercentage || ConditionVariableTestsCargoWaitingAmount(ocv));
					bool is_counter = (ocv == OrderConditionVariable::CounterValue);
					bool is_time_date = (ocv == OrderConditionVariable::TimeDate);
					bool is_timetable = (ocv == OrderConditionVariable::Timetable);
					bool is_sched_dispatch = (ocv == OrderConditionVariable::DispatchSlot);

					if (is_cargo) {
						if (order == nullptr || !CargoSpec::Get(order->GetConditionValue())->IsValid()) {
							this->GetWidget<NWidgetCore>(WID_O_COND_CARGO)->SetString(STR_NEWGRF_INVALID_CARGO);
						} else {
							this->GetWidget<NWidgetCore>(WID_O_COND_CARGO)->SetString(CargoSpec::Get(order->GetConditionValue())->name);
						}
						this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_CARGO);
					} else if (is_slot_occupancy) {
						TraceRestrictSlotID slot_id = (order != nullptr && TraceRestrictSlot::IsValidID(order->GetXDataLow()) ? TraceRestrictSlotID(order->GetXDataLow()) : INVALID_TRACE_RESTRICT_SLOT_ID);

						this->GetWidget<NWidgetCore>(WID_O_COND_SLOT)->SetString((slot_id != INVALID_TRACE_RESTRICT_SLOT_ID) ? STR_TRACE_RESTRICT_SLOT_NAME : STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
						this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_SLOT);
					} else if (is_slot_group_occupancy) {
						TraceRestrictSlotGroupID slot_group_id = (order != nullptr && TraceRestrictSlotGroup::IsValidID(order->GetXDataLow()) ? TraceRestrictSlotGroupID(order->GetXDataLow()) : INVALID_TRACE_RESTRICT_SLOT_GROUP);

						this->GetWidget<NWidgetCore>(WID_O_COND_SLOT_GROUP)->SetString((slot_group_id != INVALID_TRACE_RESTRICT_SLOT_GROUP) ? STR_TRACE_RESTRICT_SLOT_GROUP_NAME : STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
						this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_SLOT_GROUP);
					} else if (ocv == OrderConditionVariable::CoupleTargetSlot) {
						const bool group_mode = (order != nullptr && order->GetConditionValue() == to_underlying(CoupleTargetSlotMode::SlotGroup));
						if (group_mode) {
							TraceRestrictSlotGroupID slot_group_id = (order != nullptr && TraceRestrictSlotGroup::IsValidID(order->GetXDataLow()) ? TraceRestrictSlotGroupID(order->GetXDataLow()) : INVALID_TRACE_RESTRICT_SLOT_GROUP);
							this->GetWidget<NWidgetCore>(WID_O_COND_SLOT_GROUP)->SetString((slot_group_id != INVALID_TRACE_RESTRICT_SLOT_GROUP) ? STR_TRACE_RESTRICT_SLOT_GROUP_NAME : STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
							this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_SLOT_GROUP);
						} else {
							TraceRestrictSlotID slot_id = (order != nullptr && TraceRestrictSlot::IsValidID(order->GetXDataLow()) ? TraceRestrictSlotID(order->GetXDataLow()) : INVALID_TRACE_RESTRICT_SLOT_ID);
							this->GetWidget<NWidgetCore>(WID_O_COND_SLOT)->SetString((slot_id != INVALID_TRACE_RESTRICT_SLOT_ID) ? STR_TRACE_RESTRICT_SLOT_NAME : STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
							this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_SLOT);
						}
					} else if (is_sched_dispatch) {
						this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_SCHED);
						OrderDispatchConditionModes mode = ODCM_FIRST_LAST;
						if (order != nullptr) mode = (OrderDispatchConditionModes)GB(order->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT);
						this->SetWidgetDisabledState(WID_O_COND_SCHED_VALUE, mode != OCDM_TAG && mode != OCDM_ROUTE_ID);
					} else if (ConditionVariableTestsCargoWaitingAmount(ocv)) {
						this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_NUMBER_SHORT);
					} else {
						this->GetWidget<NWidgetStacked>(WID_O_SEL_COND_VALUE)->SetDisplayedPlane(DP_COND_VALUE_NUMBER);
					}

					if (is_auxiliary_cargo) {
						if (order == nullptr || !CargoSpec::Get(order->GetConditionValue())->IsValid()) {
							this->GetWidget<NWidgetCore>(WID_O_COND_AUX_CARGO)->SetString(STR_NEWGRF_INVALID_CARGO);
						} else {
							this->GetWidget<NWidgetCore>(WID_O_COND_AUX_CARGO)->SetString(CargoSpec::Get(order->GetConditionValue())->name);
						}
						aux_sel->SetDisplayedPlane(DP_COND_AUX_CARGO);
					} else if (is_counter) {
						TraceRestrictCounterID ctr_id = (order != nullptr && TraceRestrictCounter::IsValidID(order->GetXDataHigh()) ? TraceRestrictCounterID(order->GetXDataHigh()) : INVALID_TRACE_RESTRICT_COUNTER_ID);

						this->GetWidget<NWidgetCore>(WID_O_COND_COUNTER)->SetString((ctr_id != INVALID_TRACE_RESTRICT_COUNTER_ID) ? STR_TRACE_RESTRICT_COUNTER_NAME : STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
						aux_sel->SetDisplayedPlane(DP_COND_COUNTER);
					} else if (is_time_date) {
						this->GetWidget<NWidgetCore>(WID_O_COND_TIME_DATE)->SetString(STR_TRACE_RESTRICT_TIME_MINUTE_ITEM + order->GetConditionValue());
						aux_sel->SetDisplayedPlane(DP_COND_TIME_DATE);
					} else if (is_timetable) {
						this->GetWidget<NWidgetCore>(WID_O_COND_TIMETABLE)->SetString(STR_TRACE_RESTRICT_TIMETABLE_LATENESS + order->GetConditionValue());
						aux_sel->SetDisplayedPlane(DP_COND_TIMETABLE);
					} else if (is_sched_dispatch) {
						aux_sel->SetDisplayedPlane(DP_COND_SCHED_SELECT);
					} else if (ocv == OrderConditionVariable::CoupleTargetSlot) {
						const bool group_mode = (order != nullptr && order->GetConditionValue() == to_underlying(CoupleTargetSlotMode::SlotGroup));
						this->GetWidget<NWidgetCore>(WID_O_COND_COUPLE_TARGET_KIND)->SetString(group_mode ? STR_ORDER_CONDITIONAL_COUPLE_TARGET_KIND_SLOT_GROUP : STR_ORDER_CONDITIONAL_COUPLE_TARGET_KIND_SLOT);
						aux_sel->SetDisplayedPlane(DP_COND_AUX_COUPLE_TARGET_KIND);
					} else {
						aux_sel->SetDisplayedPlane(SZSP_NONE);
					}

					if (ConditionVariableTestsCargoWaitingAmount(ocv)) {
						aux2_sel->SetDisplayedPlane(DP_COND_AUX2_VIA);
					} else if (is_sched_dispatch) {
						this->GetWidget<NWidgetCore>(WID_O_COND_SCHED_TEST)->SetString(STR_TRACE_RESTRICT_DISPATCH_SLOT_SHORT_NEXT + GB(order->GetConditionValue(), ODCB_SRC_START, ODCB_SRC_COUNT));
						aux2_sel->SetDisplayedPlane(DP_COND_AUX2_SCHED_TEST);
					} else {
						aux2_sel->SetDisplayedPlane(SZSP_NONE);
					}

					if (ConditionVariableHasStationID(ocv)) {
						aux3_sel->SetDisplayedPlane(DP_COND_AUX3_STATION);
					} else {
						aux3_sel->SetDisplayedPlane(SZSP_NONE);
					}

					if (ocv == OrderConditionVariable::CargoWaitingAmountPercentage) {
						aux4_sel->SetDisplayedPlane(DP_COND_AUX4_REFIT_MODE);
						this->SetWidgetLoweredState(WID_O_COND_AUX_REFIT_MODE, HasBit(order->GetXData2(), 16));
					} else {
						aux4_sel->SetDisplayedPlane(SZSP_NONE);
					}

					/* Set the strings for the dropdown boxes. */
					this->GetWidget<NWidgetCore>(WID_O_COND_VARIABLE)->SetString(OrderStringForVariable(this->vehicle, ocv));
					this->GetWidget<NWidgetCore>(WID_O_COND_COMPARATOR)->SetString(GetComparatorStrings(this->vehicle, order)[to_underlying(order->GetConditionComparator())]);
					this->GetWidget<NWidgetCore>(WID_O_COND_VALUE)->SetString((ocv == OrderConditionVariable::TimeDate && order->GetConditionValue() == TRTDVF_HOUR_MINUTE) ? STR_JUST_TIME_HHMM : STR_JUST_COMMA);
					this->SetWidgetDisabledState(WID_O_COND_COMPARATOR, ocv == OrderConditionVariable::Unconditionally || ocv == OrderConditionVariable::Percent);
					this->SetWidgetDisabledState(WID_O_COND_VALUE, ocv == OrderConditionVariable::DrivingBackwards || ocv == OrderConditionVariable::RequiresService || ocv == OrderConditionVariable::Unconditionally);
					break;
				}

				case OT_SLOT: {
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_SLOT);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_SLOT);
					}

					NWidgetCore *slot_widget = this->GetWidget<NWidgetCore>(WID_O_SLOT);
					slot_widget->SetToolTip((order != nullptr && order->GetSlotSubType() == OSST_RELEASE) ? STR_ORDER_RELEASE_SLOT_TOOLTIP : STR_ORDER_TRY_ACQUIRE_SLOT_TOOLTIP);
					break;
				}

				case OT_SLOT_GROUP: {
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_SLOT);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_SLOT);
					}

					NWidgetCore *slot_widget = this->GetWidget<NWidgetCore>(WID_O_SLOT);
					slot_widget->SetToolTip(STR_ORDER_RELEASE_SLOT_GROUP_TOOLTIP);
					break;
				}

				case OT_COUNTER: {
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_COUNTER);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_COUNTER);
					}

					TraceRestrictCounterID ctr_id = (order != nullptr && TraceRestrictCounter::IsValidID(order->GetDestination().base()) ? order->GetDestination().ToCounterID() : INVALID_TRACE_RESTRICT_COUNTER_ID);

					this->GetWidget<NWidgetCore>(WID_O_CHANGE_COUNTER)->SetString((ctr_id != INVALID_TRACE_RESTRICT_COUNTER_ID) ? STR_TRACE_RESTRICT_COUNTER_NAME : STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
					break;
				}

				case OT_LABEL: {
					std::pair<int, int> sections = { DP_ROW_EMPTY, DP_GROUNDVEHICLE_ROW_EMPTY };
					if (order->GetLabelSubType() == OLST_TEXT) {
						sections = { DP_ROW_TEXT_LABEL, DP_GROUNDVEHICLE_ROW_TEXT_LABEL };
					} else if (IsDeparturesOrderLabelSubType(order->GetLabelSubType())) {
						sections = { DP_ROW_DEPARTURES, DP_GROUNDVEHICLE_ROW_DEPARTURES };
					}
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(sections.first);
					} else {
						train_row_sel->SetDisplayedPlane(sections.second);
					}
					break;
				}

				case OT_EXECUTE_SCHEDULE: {
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_SLOT);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_SLOT);
					}

					this->GetWidget<NWidgetCore>(WID_O_SLOT)->SetToolTip(STR_ORDER_EXECUTE_SCHEDULE_TOOLTIP);
					break;
				}

				case OT_WAIT_COUPLE:
					train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_WAIT_COUPLE);
					/* The widget only exists in the ground-vehicle window layout. */
					if (this->widget_lookup.find(WID_O_WAIT_COUPLE_STATION) != this->widget_lookup.end()) {
						this->SetWidgetLoweredState(WID_O_WAIT_COUPLE_STATION, order->HasWaitCoupleStation());
					}
					break;

				case OT_GOTO_COUPLE: {
					if (this->HasVehicle()) assert(this->vehicle->type == VehicleType::Train);
					train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_COUPLE);
					this->SetWidgetLoweredState(WID_O_COUPLE_STATION, order->HasCoupleStation());
					if (this->widget_lookup.find(WID_O_COUPLE_USE_WAITING) != this->widget_lookup.end()) {
						this->SetWidgetLoweredState(WID_O_COUPLE_USE_WAITING, order->GetCoupleUseWaitingSchedule());
					}
					break;
				}

				case OT_DECOUPLE: {
					if (this->HasVehicle()) assert(this->vehicle->type == VehicleType::Train);
					train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_DECOUPLE);
					this->DisableWidget(WID_O_DELETE);
					break;
				}

				default: // every other order
					if (row_sel != nullptr) {
						row_sel->SetDisplayedPlane(DP_ROW_LOAD);
					} else {
						train_row_sel->SetDisplayedPlane(DP_GROUNDVEHICLE_ROW_NORMAL);
						left_sel->SetDisplayedPlane(DP_LEFT_LOAD);
						middle_sel->SetDisplayedPlane(DP_MIDDLE_UNLOAD);
						right_sel->SetDisplayedPlane(DP_RIGHT_EMPTY);
						this->DisableWidget(WID_O_NON_STOP);
					}
					this->DisableWidget(WID_O_FULL_LOAD);
					this->DisableWidget(WID_O_UNLOAD);
					this->DisableWidget(WID_O_REFIT_DROPDOWN);
					break;
			}
		}

		if (NWidgetStacked *shared_sel = this->GetWidget<NWidgetStacked>(WID_O_SEL_SHARED); shared_sel != nullptr) {
			if (!this->HasVehicle()) {
				/* Keep the slot occupied (no layout gap) but inert for standalone lists. */
				shared_sel->SetDisplayedPlane(DP_SHARED_LIST);
				this->SetWidgetDisabledState(WID_O_SHARED_ORDER_LIST, true);
			} else {
				shared_sel->SetDisplayedPlane(_ctrl_pressed ? DP_SHARED_VEH_GROUP : DP_SHARED_LIST);
			}
		}

		/* Disable list of vehicles with the same shared orders if there is no list.
		 * A standalone order list has no vehicle to show, so the button stays inert there. */
		this->SetWidgetDisabledState(WID_O_SHARED_ORDER_LIST,
				!this->HasVehicle() || !(shared_orders || _settings_client.gui.enable_single_veh_shared_order_gui));

		if (this->HasVehicle()) {
			this->GetWidget<NWidgetStacked>(WID_O_SEL_OCCUPANCY)->SetDisplayedPlane(IsWidgetLowered(WID_O_OCCUPANCY_TOGGLE) ? 0 : SZSP_NONE);
		}

		this->SetDirty();
	}

	/** The inline preview follows the currently selected order, never a cached order index. */
	const Order *GetDecouplePreviewOrder() const
	{
		if (!this->HasVehicle() || this->vehicle->type != VehicleType::Train || !this->IsLocalTarget()) return nullptr;
		const Order *order = this->OrderAt(this->OrderGetSel());
		return order != nullptr && order->IsType(OT_DECOUPLE) ? order : nullptr;
	}

	static int GetCutPosition(const Train *v, const Train *cut)
	{
		int position = 0;
		for (const Train *u = v->First(); u != cut; u = u->Next()) position += u->GetDisplayImageWidth();
		return position;
	}

	void DrawDecouplePreview(const Rect &r) const
	{
		const Order *order = this->GetDecouplePreviewOrder();
		if (order == nullptr) return;
		const Train *v = Train::From(this->vehicle)->Primary();
		const Train *cut = GetDecoupleVehicleForCount(const_cast<Train *>(v), order->GetNumDecouple());
		Rect image = r.Shrink(WidgetDimensions::scaled.framerect);
		DrawString(image.left, image.right, image.top, GetString(STR_DECOUPLE_PREVIEW_COUNT, order->GetNumDecouple()), TextColour::Black);
		image.top += GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.vsep_normal;
		DrawTrainImage(v->First(), image.WithHeight(ScaleGUITrad(GetVehicleHeight(VehicleType::Train)), false),
				VehicleID::Invalid(), EngineImageType::InDetails, this->decouple_scroll->GetPosition());
		auto draw_cut = [&](const Train *boundary, bool selected) {
			int offset = GetCutPosition(v, boundary) - this->decouple_scroll->GetPosition();
			int x = _current_text_dir == TD_RTL ? image.right - offset : image.left + offset;
			if (!IsInsideMM(x, image.left, image.right + 1)) return;
			int unit = ScaleGUITrad(1);
			int marker_top = image.bottom - ScaleGUITrad(8);
			auto fill = [&](int half_width, int top, int bottom, PixelColour colour) {
				GfxFillRect(std::max(image.left, x - half_width), top, std::min(image.right, x + half_width), bottom, colour);
			};
			if (selected) {
				fill(2 * unit, image.top, marker_top, PC_BLACK);
				fill(unit, image.top, marker_top, PC_YELLOW);
			}
			fill(4 * unit, marker_top, image.bottom, PC_BLACK);
			fill(3 * unit, marker_top + unit, image.bottom - unit, selected ? PC_YELLOW : PC_WHITE);
		};
		for (const DecoupleCut &boundary : GetDecoupleCuts(const_cast<Train *>(v))) draw_cut(boundary.vehicle, false);
		/* Automatic orders can choose a cut beyond the manual field's 127 limit. */
		if (cut != nullptr) draw_cut(cut, true);
	}

	void SelectDecoupleCut(Point pt)
	{
		const Order *order = this->GetDecouplePreviewOrder();
		if (order == nullptr) return;
		if (_ctrl_pressed) {
			this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_VALUE, 0);
			return;
		}
		Rect r = this->GetWidget<NWidgetBase>(WID_O_DECOUPLE_PREVIEW)->GetCurrentRect().Shrink(WidgetDimensions::scaled.framerect);
		int image_top = r.top + GetCharacterHeight(FontSize::Normal) + WidgetDimensions::scaled.vsep_normal;
		if (pt.y < image_top) {
			this->query_text_widget = WID_O_DECOUPLE_VALUE;
			ShowQueryString(GetString(STR_JUST_INT, order->GetNumDecouple()), STR_ORDER_DECOUPLE_VALUE_CAPT, 4, this, CS_NUMERAL, {});
			return;
		}
		if (pt.y > r.bottom) return;
		Train *v = Train::Get(this->vehicle->index)->Primary();
		int wanted = (_current_text_dir == TD_RTL ? r.right - pt.x : pt.x - r.left) + this->decouple_scroll->GetPosition();
		int best_distance = INT_MAX;
		uint best_count = 0;
		for (const DecoupleCut &boundary : GetDecoupleCuts(v)) {
			int distance = std::abs(GetCutPosition(v, boundary.vehicle) - wanted);
			if (distance < best_distance) {
				best_distance = distance;
				best_count = boundary.num_keep;
			}
		}
		if (best_count == 0) return;
		this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_VALUE, best_count);
	}

	void OnPaint() override
	{
		if (this->widget_lookup.find(WID_O_PLAN_FARE) != this->widget_lookup.end()) {
			const OrderList *plan = this->FarePlan();
			this->SetWidgetDisabledState(WID_O_PLAN_FARE, plan == nullptr || plan->IsScheduleGroup());
		}
		if (!IsLocalTarget()) {
			this->selected_order = -1; // Disable selection any selected row at a competitor order window.
		} else {
			this->SetWidgetLoweredState(WID_O_GOTO, this->goto_type != OPOS_NONE && this->goto_type != OPOS_COND_VIA
					&& this->goto_type != OPOS_COND_STATION && this->goto_type != OPOS_CONDITIONAL_RETARGET
					&& this->goto_type != OPOS_COUPLE_STATION && this->goto_type != OPOS_WAIT_COUPLE_STATION);
			this->SetWidgetLoweredState(WID_O_COND_AUX_VIA, this->goto_type == OPOS_COND_VIA);
			this->SetWidgetLoweredState(WID_O_COND_AUX_STATION, this->goto_type == OPOS_COND_STATION);
			{
				/* The couple widgets only exist in the ground-vehicle window layout. */
				const Order *sel_order = OrderAt(this->OrderGetSel());
				if (this->widget_lookup.find(WID_O_COUPLE_STATION) != this->widget_lookup.end()) {
					this->SetWidgetLoweredState(WID_O_COUPLE_STATION, this->goto_type == OPOS_COUPLE_STATION
							|| (sel_order != nullptr && sel_order->IsType(OT_GOTO_COUPLE) && sel_order->HasCoupleStation()));
				}
				if (this->widget_lookup.find(WID_O_COUPLE_USE_WAITING) != this->widget_lookup.end()) {
					this->SetWidgetLoweredState(WID_O_COUPLE_USE_WAITING,
							sel_order != nullptr && sel_order->IsType(OT_GOTO_COUPLE) && sel_order->GetCoupleUseWaitingSchedule());
				}
				if (this->widget_lookup.find(WID_O_WAIT_COUPLE_STATION) != this->widget_lookup.end()) {
					this->SetWidgetLoweredState(WID_O_WAIT_COUPLE_STATION, this->goto_type == OPOS_WAIT_COUPLE_STATION
							|| (sel_order != nullptr && sel_order->IsType(OT_WAIT_COUPLE) && sel_order->HasWaitCoupleStation()));
				}
			}
			this->SetWidgetLoweredState(WID_O_MGMT_BTN, this->goto_type == OPOS_CONDITIONAL_RETARGET);
		}
		if (this->GetDecouplePreviewOrder() != nullptr) {
			uint width = 0;
			for (const Train *u = Train::From(this->vehicle)->First(); u != nullptr; u = u->Next()) width += u->GetDisplayImageWidth();
			this->decouple_scroll->SetCount(width);
		}
		this->DrawWidgets();
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		switch (widget) {
			case WID_O_DECOUPLE_PREVIEW:
				this->DrawDecouplePreview(r);
				break;

			case WID_O_ORDER_LIST:
				DrawOrderListWidget(r);
				break;

			case WID_O_OCCUPANCY_LIST:
				DrawOccupancyListWidget(r);
				break;

			case WID_O_TIMETABLE_VIEW:
				DrawTimetableButtonWidget(r);
				break;
		}
	}

	void DrawOrderListWidget(const Rect &r) const
	{
		Rect ir = r.Shrink(WidgetDimensions::scaled.frametext, WidgetDimensions::scaled.framerect);
		bool rtl = _current_text_dir == TD_RTL;
		uint64_t max_value = GetParamMaxValue(NumOrders(), 2);
		int index_column_width = GetStringBoundingBox(GetString(STR_ORDER_INDEX, max_value)).width + 2 * GetSpriteSize(rtl ? SPR_ARROW_RIGHT : SPR_ARROW_LEFT).width + WidgetDimensions::scaled.hsep_normal;
		int middle = rtl ? ir.right - index_column_width : ir.left + index_column_width;

		int y = ir.top;
		int line_height = this->GetWidget<NWidgetBase>(WID_O_ORDER_LIST)->resize_y;

		int i = this->vscroll->GetPosition();
		const Order *order = OrderAt(i);
		/* First draw the highlighting underground if it exists. */
		if (this->order_over != INVALID_VEH_ORDER_ID) {
			while (order != nullptr) {
				/* Don't draw anything if it extends past the end of the window. */
				if (!this->vscroll->IsVisible(i)) break;

				if (i != this->selected_order && i == this->order_over) {
					/* Highlight dragged order destination. */
					int top = (this->order_over < this->selected_order ? y : y + line_height) - WidgetDimensions::scaled.framerect.top;
					int bottom = std::min(top + 2, ir.bottom);
					top = std::max(top - 3, ir.top);
					GfxFillRect(ir.left, top, ir.right, bottom, GetColourGradient(Colours::Grey, Shade::Lightest));
					break;
				}
				y += line_height;

				i++;
				order = this->Target()->GetNextNoWrap(order);
			}

			/* Reset counters for drawing the orders. */
			y = ir.top;
			i = this->vscroll->GetPosition();
			order = OrderAt(i);
		}

		/* Draw the orders. */
		while (order != nullptr) {
			/* Don't draw anything if it extends past the end of the window. */
			if (!this->vscroll->IsVisible(i)) break;

			DrawOrderString(this->vehicle, order, i, y, i == this->selected_order, false, ir.left, middle, ir.right,
					this->IsDispatchEnabled(), this->Target());
			y += line_height;

			i++;
			order = this->Target()->GetNextNoWrap(order);
		}

		if (this->vscroll->IsVisible(i)) {
			std::string str;
			if (this->HasVehicle() && this->vehicle->IsExecutingSchedule()) {
				/* The vehicle is away executing another schedule: show which one ends here. */
				const OrderList *executed = this->vehicle->orders;
				std::string name = executed->GetName().empty() ? GetString(STR_ORDER_LIST_DEFAULT_NAME, executed->index.base() + 1) : executed->GetName();
				str = GetString(STR_ORDERS_END_OF_EXECUTE_SCHEDULE, name);
			} else {
				str = GetString(this->primary_shared_orders ? STR_ORDERS_END_OF_SHARED_ORDERS : STR_ORDERS_END_OF_ORDERS);
			}
			DrawString(rtl ? ir.left : middle, rtl ? middle : ir.right, y, str, (i == this->selected_order) ? TextColour::White : TextColour::Black);
		}
	}

	void DrawOccupancyListWidget(const Rect &r) const
	{
		Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
		int y = ir.top;
		int line_height = this->GetWidget<NWidgetBase>(WID_O_ORDER_LIST)->resize_y;

		int i = this->vscroll->GetPosition();

		/* Draw the orders. */
		while (i < NumOrders()) {
			/* Don't draw anything if it extends past the end of the window. */
			if (!this->vscroll->IsVisible(i)) break;

			const Order *order = OrderAt(i);

			uint8_t occupancy = order->GetOccupancy();
			if (occupancy > 0) {
				ExtendedTextColour colour;
				if (order->UseOccupancyValueForAverage()) {
					colour = (i == this->selected_order) ? TextColour::White : TextColour::Black;
				} else {
					colour = ExtendedTextColour{(i == this->selected_order) ? TextColour::Silver : TextColour::Grey, ExtendedTextColourFlag::NoShade};
				}
				DrawString(ir.left, ir.right, y, GetString(STR_ORDERS_OCCUPANCY_PERCENT, occupancy - 1), colour);
			}
			y += line_height;

			i++;
		}
	}

	void DrawTimetableButtonWidget(const Rect &r) const
	{
		const bool rtl = _current_text_dir == TD_RTL;
		bool clicked = this->GetWidget<NWidgetCore>(WID_O_TIMETABLE_VIEW)->IsLowered();
		Dimension d = GetStringBoundingBox(STR_ORDERS_TIMETABLE_VIEW);

		int left = r.left + clicked;
		int right = r.right + clicked;

		extern bool HaveTimetableWarnings(const Vehicle *v);
		if (this->HasVehicle() && HaveTimetableWarnings(this->vehicle)) {
			const Dimension warning_dimensions = GetSpriteSize(SPR_WARNING_SIGN);
			int spr_offset = std::max(0, ((int)(r.bottom - r.top + 1) - (int)warning_dimensions.height) / 2); // Offset for rendering the sprite vertically centered
			DrawSprite(SPR_WARNING_SIGN, 0, rtl ? right - warning_dimensions.width - 2 : left + 2, r.top + spr_offset);
			if (rtl) {
				right -= warning_dimensions.width;
			} else {
				left += warning_dimensions.width;
			}
		}
		int offset = std::max(0, ((int)(r.bottom - r.top + 1) - (int)d.height) / 2); // Offset for rendering the text vertically centered
		DrawString(left, right, r.top + offset + clicked, STR_ORDERS_TIMETABLE_VIEW, TextColour::FromString, AlignmentH::Centre);
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_O_PLAN_FARE:
				return GetString(this->SelectedExecuteSchedule() ? STR_FARE_REFERENCED_PLAN : STR_FARE_PLAN_BUTTON);
			case WID_O_EXTERNAL_CITY: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order == nullptr || !order->IsExternalFlightOrder()) return this->Window::GetWidgetString(widget, stringid);
				const auto city = GetExternalOrderCity(*order);
				return ExternalCity::IsValidID(city) ? std::string(ExternalCity::Get(city)->name) : GetString(STR_EXTERNAL_FLIGHT_DESTINATION);
			}
			case WID_O_AUTO_REFIT_STATE: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (!this->IsStopRefitOrder(order)) return GetString(STR_ORDER_STOP_REFIT_UNAVAILABLE);
				if (order->IsAutoRefit()) return GetString(STR_ORDER_STOP_REFIT_AVAILABLE, STR_ORDER_DROP_REFIT_AUTO_ANY);
				const CargoType cargo = order->GetRefitCargo();
				if (cargo < NUM_CARGO && CargoSpec::Get(cargo)->IsValid()) return GetString(STR_ORDER_STOP_REFIT_FIXED, CargoSpec::Get(cargo)->name);
				return GetString(STR_ORDER_STOP_REFIT_NONE);
			}
			case WID_O_WAIT_COUPLE_SLOT: {
				const auto *order = OrderAt(this->OrderGetSel());
				const auto slot = order == nullptr ? TraceRestrictSlotID::Invalid() : order->GetWaitCoupleSlot();
				return TraceRestrictSlot::IsValidID(slot) ? GetString(STR_WAIT_COUPLE_SLOT_BUTTON, slot.base()) : GetString(STR_WAIT_COUPLE_SLOT_NONE);
			}
			case WID_O_COND_VALUE: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_CONDITIONAL)) {
					if (order->GetConditionVariable() == OrderConditionVariable::DecouplePart) {
						return GetString(STR_ORDER_CONDITIONAL_DECOUPLE_PART_NONE + order->GetConditionValue());
					}
					uint value;
					switch (order->GetConditionVariable()) {
						case OrderConditionVariable::CargoLoadPercentage:
						case OrderConditionVariable::TimeDate:
							value = order->GetXData();
							break;

						case OrderConditionVariable::Timetable:
							value = order->GetXData();
							if (!_settings_client.gui.timetable_in_ticks) value /= TimetableDisplayUnitSize();
							break;

						case OrderConditionVariable::CargoWaitingAmount:
						case OrderConditionVariable::CargoWaitingAmountPercentage:
						case OrderConditionVariable::CounterValue:
							value = order->GetXDataLow();
							break;

						default:
							value = order->GetConditionValue();
							break;
					}
					if (order->GetConditionVariable() == OrderConditionVariable::MaxSpeed) value = ConvertSpeedToDisplaySpeed(value, this->RefType());
					if (order->GetConditionVariable() == OrderConditionVariable::CargoWaitingAmount) value = ConvertCargoQuantityToDisplayQuantity(static_cast<CargoType>(order->GetConditionValue()), value);
					return GetString(STR_JUST_COMMA, value);
				}
				return {};
			}

			case WID_O_COND_COMPARATOR: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_CONDITIONAL)) {
					if (order->GetConditionVariable() == OrderConditionVariable::DispatchSlot) {
						return GetString(stringid, GB(order->GetConditionValue(), ODFLCB_TAG_START, ODFLCB_TAG_COUNT) + 1);
					}
					return GetString(stringid);
				}
				return {};
			}

			case WID_O_COND_SLOT:
			case WID_O_COND_SLOT_GROUP:
			case WID_O_COND_COUNTER: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_CONDITIONAL)) {
					uint32_t value = (widget == WID_O_COND_COUNTER) ? order->GetXDataHigh() : order->GetXDataLow();
					return GetString(stringid, value);
				}
				return GetString(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
			}

			case WID_O_COND_SCHED_SELECT: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);
				if (order == nullptr || !order->IsType(OT_CONDITIONAL)) return GetString(STR_TIMETABLE_ASSIGN_SCHEDULE_NONE);

				uint schedule_index = order->GetConditionDispatchScheduleID();
				if (order->GetConditionVariable() == OrderConditionVariable::DispatchSlot && schedule_index != UINT16_MAX) {
					if (schedule_index < this->Target()->GetScheduledDispatchScheduleCount()) {
						const DispatchSchedule &ds = this->Target()->GetDispatchScheduleByIndex(schedule_index);
						if (!ds.ScheduleName().empty()) {
							return ds.ScheduleName();
						}
					}
					return GetString(STR_TIMETABLE_ASSIGN_SCHEDULE_ID, schedule_index + 1);
				} else {
					return GetString(STR_TIMETABLE_ASSIGN_SCHEDULE_NONE);
				}
			}

			case WID_O_COND_SCHED_VALUE: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_CONDITIONAL)) {
					if (order->GetConditionVariable() == OrderConditionVariable::DispatchSlot) {
						uint16_t value = order->GetConditionValue();
						switch ((OrderDispatchConditionModes)GB(value, ODCB_MODE_START, ODCB_MODE_COUNT)) {
							case OCDM_TAG:
								return GetString(STR_SCHDISPATCH_TAG_DEPARTURE, GB(order->GetConditionValue(), ODFLCB_TAG_START, ODFLCB_TAG_COUNT) + 1);

							case OCDM_ROUTE_ID: {
								uint16_t route_id = order->GetXData2Low();
								if (route_id == 0) {
									return GetString(STR_ORDER_CONDITIONAL_DISPATCH_SLOT_DEF_ROUTE);
								} else {
									uint schedule_index = order->GetConditionDispatchScheduleID();
									if (order != nullptr && order->IsType(OT_CONDITIONAL) && order->GetConditionVariable() == OrderConditionVariable::DispatchSlot && schedule_index != UINT16_MAX) {
										if (schedule_index < this->Target()->GetScheduledDispatchScheduleCount()) {
											const DispatchSchedule &ds = this->Target()->GetDispatchScheduleByIndex(schedule_index);
											std::string_view name = ds.GetSupplementaryName(DispatchSchedule::SupplementaryNameType::RouteID, route_id);
											if (!name.empty()) return std::string{name};
										}
									}
									return GetString(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED_RED);
								}
							}

							default:
								break;
						}
					}
				}
				return {};
			}

			case WID_O_CAPTION:
				if (!this->HasVehicle()) {
					const OrderList *ol = this->order_list;
					const std::string name = ol->GetName().empty() ? GetString(STR_ORDER_LIST_DEFAULT_NAME, ol->index.base() + 1) : ol->GetName();
					/* A schedule of another company is only ever previewed, so name its owner. */
					if (ol->GetCompany() != _local_company) return GetString(STR_ORDER_LIST_ORDERS_OTHER_CAPTION, ol->GetCompany(), name);
					return GetString(STR_JUST_RAW_STRING, name);
				}
				return GetString(STR_ORDERS_CAPTION, this->vehicle->index);

			case WID_O_DEPOT_ACTION: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);
				if (order == nullptr || !order->IsType(OT_GOTO_DEPOT)) return {};
				if (order->IsExternalTripOrder()) return GetString(STR_EXTERNAL_TRIP_ACTION);
				if (IsDepotActionFixedToStop(this->vehicle, order)) return GetString(STR_ORDER_DROP_HALT_DEPOT);

				/* Select the current action selected in the dropdown. The flags don't match the dropdown so we can't just use an index. */
				if (order->GetDepotActionType() & ODATFB_SELL) {
					return GetString( STR_ORDER_DROP_SELL_DEPOT);
				} else if (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service)) {
					return GetString(STR_ORDER_DROP_SERVICE_DEPOT);
				} else if (order->GetDepotActionType() & ODATFB_HALT) {
					return GetString(STR_ORDER_DROP_HALT_DEPOT);
				} else if (order->GetDepotActionType() & ODATFB_UNBUNCH) {
					return GetString(STR_ORDER_DROP_UNBUNCH);
				} else {
					return GetString(STR_ORDER_DROP_GO_ALWAYS_DEPOT);
				}
			}

			case WID_O_OCCUPANCY_TOGGLE:
				if (!this->HasVehicle()) return {};
				const_cast<Vehicle *>(this->vehicle)->RecalculateOrderOccupancyAverage();
				if (this->vehicle->order_occupancy_average >= 16) {
					return GetString(STR_ORDERS_OCCUPANCY_PERCENT, this->vehicle->order_occupancy_average - 16);
				}
				return {};

			case WID_O_SLOT: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsExecuteScheduleOrder()) {
					const OrderList *target = OrderList::GetIfValid(order->GetDestination().ToOrderListID());
					if (target == nullptr) return GetString(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
					std::string name = target->GetName().empty() ? GetString(STR_ORDER_LIST_DEFAULT_NAME, target->index.base() + 1) : target->GetName();
					return GetString(STR_JUST_RAW_STRING, name);
				} else if (order != nullptr && order->IsType(OT_SLOT)) {
					if (order->GetDestination() == INVALID_TRACE_RESTRICT_SLOT_ID) {
						return GetString(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
					} else {
						return GetString(STR_TRACE_RESTRICT_SLOT_NAME, order->GetDestination().base());
					}
				} else if (order != nullptr && order->IsType(OT_SLOT_GROUP)) {
					if (order->GetDestination() == INVALID_TRACE_RESTRICT_SLOT_GROUP) {
						return GetString(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED);
					} else {
						return GetString(STR_TRACE_RESTRICT_SLOT_GROUP_NAME, order->GetDestination().base());
					}
				}
				return {};
			}

			case WID_O_COUPLE_SLOT: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);
				if (order != nullptr && order->IsType(OT_GOTO_COUPLE) && order->HasCoupleSlot()) {
					return GetString(STR_TRACE_RESTRICT_SLOT_NAME, order->GetCoupleSlot().base());
				}
				return GetString(STR_ORDER_COUPLE_ANY_SLOT);
			}

			case WID_O_COUNTER_OP: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_COUNTER)) {
					return GetString(STR_TRACE_RESTRICT_COUNTER_INCREASE + order->GetCounterOperation());
				}
				return {};
			}

			case WID_O_CHANGE_COUNTER: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_COUNTER)) {
					TraceRestrictCounterID value = order->GetDestination().ToCounterID();
					return GetString(stringid, value);
				}
				return {};
			}

			case WID_O_COUNTER_VALUE: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_COUNTER)) {
					return GetString(STR_JUST_COMMA, order->GetXData());
				}
				return {};
			}

			case WID_O_DEPARTURE_VIA_TYPE: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);

				if (order != nullptr && order->IsType(OT_LABEL) && IsDeparturesOrderLabelSubType(order->GetLabelSubType())) {
					switch (order->GetLabelSubType()) {
						case OLST_DEPARTURES_VIA:
							return GetString(STR_ORDER_LABEL_DEPARTURES_SHOW_AS_VIA);

						case OLST_DEPARTURES_REMOVE_VIA:
							return GetString(STR_ORDER_LABEL_DEPARTURES_REMOVE_VIA_SHORT);

						default:
							break;
					}
				}
				return {};
			}

			default:
				return this->Window::GetWidgetString(widget, stringid);
		}
	}

	void OnClick(Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_O_ORDER_LIST: {
				if (this->goto_type == OPOS_CONDITIONAL) {
					VehicleOrderID order_id = this->GetOrderFromPt(_cursor.pos.y - this->top);
					if (order_id != INVALID_VEH_ORDER_ID) {
						Order order;
						order.MakeConditional(order_id);

						this->InsertNewOrder(order);
					}
					ResetObjectToPlace();
					break;
				}
				if (this->goto_type == OPOS_CONDITIONAL_RETARGET) {
					VehicleOrderID order_id = this->GetOrderFromPt(_cursor.pos.y - this->top);
					if (order_id != INVALID_VEH_ORDER_ID) {
						this->ModifyOrder(this->OrderGetSel(), MOF_COND_DESTINATION, order_id);
					}
					ResetObjectToPlace();
					break;
				}

				VehicleOrderID sel = this->GetOrderFromPt(pt.y);

				if (_ctrl_pressed && sel < NumOrders()) {
					TileIndex xy = OrderAt(sel)->GetLocation(this->HasVehicle() ? this->vehicle : nullptr);
					if (xy == INVALID_TILE) xy = OrderAt(sel)->GetAuxiliaryLocation(_shift_pressed);
					if (xy != INVALID_TILE) ScrollMainWindowToTile(xy);
					return;
				}

				/* This order won't be selected any more, close all child windows and dropdowns */
				this->CloseChildWindows();
				HideDropDownMenu(this);

				const bool was_selected = (sel == this->selected_order);

				if (sel == INVALID_VEH_ORDER_ID || !IsLocalTarget()) {
					/* Deselect clicked order */
					this->selected_order = -1;
					this->UpdateButtonState();
					return;
				} else if (sel == this->selected_order) {
					if (sel >= NumOrders()) {
						this->UpdateButtonState();
						return;
					}

					const Order *order = OrderAt(sel);

					if (order->IsType(OT_LABEL) && order->GetLabelSubType() == OLST_TEXT && click_count > 1) {
						if (this->IsWidgetActiveInLayout(WID_O_TEXT_LABEL)) this->OnClick({}, WID_O_TEXT_LABEL, click_count);
						return;
					}
					if (this->RefType() == VehicleType::Train && order->IsType(OT_GOTO_STATION) && click_count > 1) {
						OrderStopLocation osl = static_cast<OrderStopLocation>((to_underlying(order->GetStopLocation()) + 1) % to_underlying(OrderStopLocation::End));
						if (osl == OrderStopLocation::Through && !_settings_client.gui.show_adv_load_mode_features) {
							osl = OrderStopLocation::NearEnd;
						}
						if (osl == OrderStopLocation::Through && this->HasVehicle()) {
							for (const Vehicle *u = this->vehicle; u != nullptr; u = u->Next()) {
								/* Passengers may not be through-loaded */
								if (u->cargo_cap > 0 && IsCargoInClass(u->cargo_type, CargoClass::Passengers)) {
									osl = OrderStopLocation::NearEnd;
									break;
								}
							}
						}
						this->ModifyOrder(sel, MOF_STOP_LOCATION, to_underlying(osl));
						return;
					}
					if (this->HasVehicle() && this->vehicle->type == VehicleType::Road && (order->IsType(OT_GOTO_STATION) || order->IsType(OT_GOTO_WAYPOINT)) && click_count > 1) {
						DiagDirection current = order->GetRoadVehTravelDirection();
						if (_settings_client.gui.show_adv_load_mode_features || current != DiagDirection::Invalid) {
							uint dir = (to_underlying(current) + 1) & 0xFF;
							if (dir >= to_underlying(DiagDirection::End)) dir = to_underlying(DiagDirection::Invalid);
							this->ModifyOrder(sel, MOF_RV_TRAVEL_DIR, dir);
							return;
						}
					}
				} else {
					/* Select clicked order */
					this->selected_order = sel;
					this->UpdateButtonState();
				}

				if (IsLocalTarget()) {
					/* Activate drag and drop */
					this->drag_selected = was_selected;
					this->drag_start_pt = pt;
					this->drag_start_time_us = MicrosecondsRealtimeTicks();
					SetObjectToPlaceWnd(SPR_CURSOR_MOUSE, PAL_NONE, HT_DRAG, this);
				}

				break;
			}

			case WID_O_SKIP:
				this->OrderClick_Skip();
				break;

			case WID_O_MGMT_LIST_BTN: {
				uint disabled_mask = (NumOrders() < 2 ? 1 : 0) | (NumOrders() < 3 ? 2 : 0);
				uint order_count = NumOrders();
				for (uint i = 0; i < order_count; i++) {
					if (OrderAt(i)->IsType(OT_CONDITIONAL)) {
						disabled_mask |= 2;
						break;
					}
				}
				ShowDropDownMenu(this, _order_manage_list_dropdown, -1, widget, disabled_mask, 0, 0, DDSF_SHARED);
				break;
			}

			case WID_O_MGMT_BTN: {
				VehicleOrderID sel = this->OrderGetSel();
				const Order *order = OrderAt(sel);
				if (order == nullptr) break;

				DropDownList list;
				/* A decouple order is bound to the station order before it and
				 * cannot exist on its own; duplicating either member of the pair
				 * would create a broken list, so offer no duplicate entry. */
				const bool bound_decouple = order->IsType(OT_DECOUPLE) || (order->IsType(OT_GOTO_STATION) && order->GetDecouple() == ODF_DECOUPLE);
				if (!bound_decouple) list.push_back(MakeDropDownListStringItem(STR_ORDER_DUPLICATE_ORDER, 0, false));
				if (order->IsType(OT_CONDITIONAL)) list.push_back(MakeDropDownListStringItem(STR_ORDER_CHANGE_JUMP_TARGET, 1, false));

				/* Standalone lists act like trains here: every per-order option is available,
				 * except constraints that need a real consist (passenger through-load scan). */
				const bool train_like = this->RefType() == VehicleType::Train;
				if (train_like && order->IsType(OT_GOTO_STATION) && (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) == 0) {
					const OrderStopLocation osl = order->GetStopLocation();
					list.push_back(MakeDropDownListDividerItem());
					list.push_back(MakeDropDownListCheckedItem(osl == OrderStopLocation::NearEnd, STR_ORDER_STOP_LOCATION_NEAR_END, 0x200 + to_underlying(OrderStopLocation::NearEnd), false));
					list.push_back(MakeDropDownListCheckedItem(osl == OrderStopLocation::Middle, STR_ORDER_STOP_LOCATION_MIDDLE, 0x200 + to_underlying(OrderStopLocation::Middle), false));
					list.push_back(MakeDropDownListCheckedItem(osl == OrderStopLocation::FarEnd, STR_ORDER_STOP_LOCATION_FAR_END, 0x200 + to_underlying(OrderStopLocation::FarEnd), false));
					if (osl == OrderStopLocation::Through || _settings_client.gui.show_adv_load_mode_features) {
						bool allowed = _settings_client.gui.show_adv_load_mode_features;
						if (allowed && this->HasVehicle()) {
							for (const Vehicle *u = this->vehicle; u != nullptr; u = u->Next()) {
								/* Passengers may not be through-loaded */
								if (u->cargo_cap > 0 && IsCargoInClass(u->cargo_type, CargoClass::Passengers)) {
									allowed = false;
									break;
								}
							}
						}
						list.push_back(MakeDropDownListCheckedItem(osl == OrderStopLocation::Through, STR_ORDER_STOP_LOCATION_THROUGH, 0x200 + to_underlying(OrderStopLocation::Through), !allowed));
					}
					list.push_back(MakeDropDownListCheckedItem(order->GetDecouple() == ODF_DECOUPLE, STR_ORDERS_DECOUPLE_DROP, 0x500, false));
				}

				/* Service number selection for scheduled stops, previously an external dropdown. */
				if (CanSetStationServiceNumber()) {
					const uint8_t mode = order->GetServiceNumberMode();
					list.push_back(MakeDropDownListDividerItem());
					list.push_back(MakeDropDownListCheckedItem(mode == 0, STR_ORDER_SERVICE_UNCHANGED, 0x600, false));
					list.push_back(MakeDropDownListCheckedItem(mode == 1, STR_TIMETABLE_SET_SERVICE_NUMBER, 0x601, false));
					list.push_back(MakeDropDownListCheckedItem(mode == 2, STR_TIMETABLE_DISPATCH_SERVICE_NUMBER, 0x602, false));
				}

				/* External return entrance lives with the other per-order settings. */
				if (order->IsExternalTripOrder()) {
					list.push_back(MakeDropDownListDividerItem());
					if (order->IsExternalFlightOrder()) {
						list.push_back(MakeDropDownListCheckedItem(order->GetExternalReturnAirport() == StationID::Invalid(), STR_EXTERNAL_FLIGHT_RETURN_HOME, ERDD_RETURN_SAME, false));
						list.push_back(MakeDropDownListCheckedItem(order->GetExternalReturnAirport() != StationID::Invalid(), STR_EXTERNAL_FLIGHT_RETURN_PICK, ERDD_RETURN_PICK, false));
					} else {
						const Depot *origin = Depot::GetIfValid(order->GetDestination().ToDepotID());
						const bool no_city = origin == nullptr || GetExternalCityForEntrance(origin->xy) == ExternalCityID::Invalid();
						list.push_back(MakeDropDownListCheckedItem(order->GetExternalReturnDepot() == DepotID::Invalid(), STR_EXTERNAL_RETURN_SAME, ERDD_RETURN_SAME, false));
						list.push_back(MakeDropDownListCheckedItem(order->GetExternalReturnDepot() != DepotID::Invalid(), STR_EXTERNAL_RETURN_PICK, ERDD_RETURN_PICK, no_city));
					}
				}

				if (this->HasVehicle() && this->vehicle->type == VehicleType::Road && (order->IsType(OT_GOTO_STATION) || order->IsType(OT_GOTO_WAYPOINT))) {
					const DiagDirection dir = order->GetRoadVehTravelDirection();
					if (_settings_client.gui.show_adv_load_mode_features || dir != DiagDirection::Invalid) {
						list.push_back(MakeDropDownListDividerItem());
						list.push_back(MakeDropDownListCheckedItem(dir == DiagDirection::Invalid, STR_ORDER_RV_DIR_ANY, 0x300 + to_underlying(DiagDirection::Invalid), false));
						list.push_back(MakeDropDownListCheckedItem(dir == DiagDirection::NE, STR_ORDER_RV_DIR_NE, 0x300 + to_underlying(DiagDirection::NE), false));
						list.push_back(MakeDropDownListCheckedItem(dir == DiagDirection::SE, STR_ORDER_RV_DIR_SE, 0x300 + to_underlying(DiagDirection::SE), false));
						list.push_back(MakeDropDownListCheckedItem(dir == DiagDirection::SW, STR_ORDER_RV_DIR_SW, 0x300 + to_underlying(DiagDirection::SW), false));
						list.push_back(MakeDropDownListCheckedItem(dir == DiagDirection::NW, STR_ORDER_RV_DIR_NW, 0x300 + to_underlying(DiagDirection::NW), false));
					}
				}

				if (this->OwnTransportTogglesApply() && order->IsType(OT_GOTO_STATION)) {
					/* RoRo: a vehicle's own transport toggles live in this menu. They are also
					 * offered for a standalone list, which is not bound to a vehicle type. */
					const uint8_t rvf = order->GetRVTransportFlags();
					list.push_back(MakeDropDownListDividerItem());
					list.push_back(MakeDropDownListCheckedItem((rvf & ORVTF_OWN_WAIT) != 0, STR_ORDER_DROP_WAIT_TO_BE_TRANSPORTED, RVDD_RV_WAIT, false));
					list.push_back(MakeDropDownListCheckedItem((rvf & ORVTF_OWN_UNLOAD) != 0, STR_ORDER_DROP_BE_UNLOADED_HERE, RVDD_RV_UNLOAD, false));
				}

				if (!order->IsType(OT_IMPLICIT)) {
					list.push_back(MakeDropDownListDividerItem());
					const Colours current_colour = order->GetColour();
					list.push_back(MakeDropDownListCheckedItem(current_colour == Colours::Invalid, STR_COLOUR_DEFAULT, 0x100 + to_underlying(Colours::Invalid), false));
					auto add_colour = [&](Colours colour) {
						list.push_back(MakeDropDownListCheckedItem(current_colour == colour, STR_COLOUR_DARK_BLUE + to_underlying(colour), 0x100 + to_underlying(colour), false));
					};
					add_colour(Colours::Yellow);
					add_colour(Colours::LightBlue);
					add_colour(Colours::Green);
					add_colour(Colours::Orange);
					add_colour(Colours::Pink);
				}

				if (this->HasVehicle()) {
					list.push_back(MakeDropDownListDividerItem());
					list.push_back(MakeDropDownListStringItem(STR_ORDER_IMPORT_ORDER_LIST_INSERT, 0x400, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_IMPORT_ORDER_LIST_INSERT_REVERSED, 0x401, false));
				}

				if (list.empty()) break; /* Decouple orders offer no per-order actions. */
				ShowDropDownList(this, std::move(list), -1, widget, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_DELETE:
				this->OrderClick_Delete();
				break;

			case WID_O_STOP_SHARING:
				this->OrderClick_StopSharing();
				break;

			case WID_O_EXIT_EXECUTE:
				if (this->HasVehicle() && this->vehicle->IsExecutingSchedule()) {
					Command<Commands::ExitExecuteSchedule>::Post(STR_ERROR_CAN_T_EXIT_EXECUTE_SCHEDULE, this->vehicle->tile, this->vehicle->index);
				}
				break;

			case WID_O_NON_STOP:
				if (this->GetWidget<NWidgetLeaf>(widget)->ButtonHit(pt)) {
					this->OrderClick_Nonstop(-1);
				} else {
					const Order *o = OrderAt(this->OrderGetSel());
					if (o == nullptr) break;
					ShowDropDownMenu(this, _order_non_stop_dropdown, o->GetNonStopType(), WID_O_NON_STOP, _settings_game.order.nonstop_only ? 5 : 0,
							o->IsType(OT_GOTO_STATION) ? 0 : (o->IsType(OT_GOTO_WAYPOINT) ? 3 : 12), 0, DDSF_SHARED);
				}
				break;

			case WID_O_GOTO:
				if (this->GetWidget<NWidgetLeaf>(widget)->ButtonHit(pt)) {
					if (this->goto_type != OPOS_NONE) {
						ResetObjectToPlace();
					} else {
						this->OrderClick_Goto(OPOS_GOTO);
					}
				} else {
					if (this->goto_type == OPOS_COND_VIA || this->goto_type == OPOS_COND_STATION || this->goto_type == OPOS_EXTERNAL_RETURN) ResetObjectToPlace();
					int sel;
					switch (this->goto_type) {
						case OPOS_NONE:                 sel = -1; break;
						case OPOS_GOTO:                 sel = ODDI_GO_TO; break;
						case OPOS_CONDITIONAL:          sel = ODDI_CONDITIONAL; break;
						case OPOS_SHARE:                sel = ODDI_SHARE; break;
						case OPOS_INSERT_FROM_VEHICLE:  sel = ODDI_INSERT_FROM_VEHICLE; break;
						case OPOS_CONDITIONAL_RETARGET: sel = -1; break;
						case OPOS_COUPLE_STATION: sel = -1; break;
						case OPOS_WAIT_COUPLE_STATION: sel = -1; break;
						case OPOS_DEPARTURE_VIA:        sel = ODDI_LABEL_DEPARTURES_VIA; break;
						default: NOT_REACHED();
					}
					DropDownList list;
					list.push_back(MakeDropDownListStringItem(STR_ORDER_GO_TO, ODDI_GO_TO, false));
					if (this->RefType() == VehicleType::Aircraft && _settings_game.vehicle.external_connections) list.push_back(MakeDropDownListStringItem(STR_EXTERNAL_FLIGHT_MENU, ODDI_EXTERNAL_FLIGHT));
					list.push_back(MakeDropDownListStringItem((this->RefType() == VehicleType::Aircraft) ? STR_ORDER_GO_TO_NEAREST_HANGAR : STR_ORDER_GO_TO_NEAREST_DEPOT, ODDI_GO_TO_NEAREST_DEPOT, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL, ODDI_CONDITIONAL, false));
					if (this->HasVehicle()) list.push_back(MakeDropDownListStringItem(STR_ORDER_SHARE, ODDI_SHARE, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_INSERT_FROM_VEHICLE, ODDI_INSERT_FROM_VEHICLE, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_TRY_ACQUIRE_SLOT_BUTTON, ODDI_TRY_ACQUIRE_SLOT, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_EXECUTE_SCHEDULE_BUTTON, ODDI_EXECUTE_SCHEDULE, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_RELEASE_SLOT_BUTTON, ODDI_RELEASE_SLOT, false));
					if (TraceRestrictSlotGroup::GetNumItems() > 0) {
						list.push_back(MakeDropDownListStringItem(STR_ORDER_RELEASE_SLOT_GROUP_BUTTON, ODDI_RELEASE_SLOT_GROUP, false));
					}
					if (_settings_client.gui.show_adv_tracerestrict_features) {
						list.push_back(MakeDropDownListStringItem(STR_ORDER_CHANGE_COUNTER_BUTTON, ODDI_CHANGE_COUNTER, false));
					}
					list.push_back(MakeDropDownListStringItem(STR_ORDER_LABEL_TEXT_BUTTON, ODDI_LABEL_TEXT, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_LABEL_DEPARTURES_VIA_BUTTON, ODDI_LABEL_DEPARTURES_VIA, false));
					if (this->RefType() == VehicleType::Train) {
						/* Real trains and standalone (player-created) lists, which act like trains. */
						list.push_back(MakeDropDownListStringItem(STR_ORDER_WAIT_FOR_COUPLE, ODDI_WAIT_FOR_COUPLE, false));
						list.push_back(MakeDropDownListStringItem(STR_ORDERS_GO_TO_COUPLE, ODDI_GO_TO_COUPLE, false));
					}

					ShowDropDownList(this, std::move(list), sel, WID_O_GOTO, 0, this->RefType() == VehicleType::Aircraft ? DropDownOptions{DropDownOption::ClickOnly} : DropDownOptions{}, DDSF_SHARED);
				}
				break;

			case WID_O_FULL_LOAD:
				if (this->GetWidget<NWidgetLeaf>(widget)->ButtonHit(pt)) {
					if (this->IsVehicleOnlyCarrier()) {
						this->OrderClick_RVLoadToggle();
					} else {
						this->OrderClick_FullLoad(OrderLoadType::FullLoadAny, true);
					}
				} else {
					/* RoRo: both the normal-cargo and the road vehicle transport options are listed; the
					 * current selection marks whichever of the two the order uses at the moment. */
					const Order *lo = OrderAt(this->OrderGetSel());
					int sel = (lo != nullptr) ? to_underlying(lo->GetLoadType()) : 0;
					if (lo != nullptr && lo->IsType(OT_GOTO_STATION) && this->CarrierTransportTogglesApply() && (lo->GetRVTransportFlags() & ORVTF_LOAD) != 0) {
						sel = ((lo->GetRVTransportFlags() & ORVTF_MATCH_DEST) != 0) ? RVDD_LOAD_MATCH : RVDD_LOAD_ANY;
					}
					ShowDropDownList(this, this->BuildLoadDropDownList(), sel, WID_O_FULL_LOAD, 0, DropDownOptions{}, DDSF_SHARED);
				}
				break;

			case WID_O_UNLOAD:
				if (this->GetWidget<NWidgetLeaf>(widget)->ButtonHit(pt)) {
					if (this->IsVehicleOnlyCarrier()) {
						this->OrderClick_RVUnloadToggle();
					} else {
						const Order *order = OrderAt(this->OrderGetSel());
						this->OrderClick_Unload(order != nullptr && order->IsExternalTripOrder() ? OrderUnloadType::NoUnload : OrderUnloadType::Unload, true);
					}
				} else {
					/* RoRo: both the normal-cargo and the road vehicle transport options are listed; the
					 * current selection marks whichever of the two the order uses at the moment. */
					const Order *lo = OrderAt(this->OrderGetSel());
					int sel = (lo != nullptr) ? to_underlying(lo->GetUnloadType()) : 0;
					if (lo != nullptr && lo->IsType(OT_GOTO_STATION) && this->CarrierTransportTogglesApply() && (lo->GetRVTransportFlags() & ORVTF_UNLOAD) != 0) {
						sel = ((lo->GetRVTransportFlags() & ORVTF_UNLOAD_ALL) != 0) ? RVDD_UNLOAD_ALL : RVDD_UNLOAD;
					}
					ShowDropDownList(this, this->BuildUnloadDropDownList(), sel, WID_O_UNLOAD, 0, DropDownOptions{}, DDSF_SHARED);
				}
				break;

			case WID_O_AUTO_REFIT_STATE:
				this->ShowStopRefitOptions();
				break;

			case WID_O_EXTERNAL_CITY:
				if (const Order *order = OrderAt(this->OrderGetSel()); order != nullptr && order->IsExternalFlightOrder()) {
					ResetObjectToPlace();
					this->external_pick_index = this->selected_order;
					this->external_pick_order = order;
					this->external_pick_list = this->Target()->index;
					this->external_pick_city = GetExternalOrderCity(*order);
					this->ShowExternalFlightCities(widget);
				}
				break;

			case WID_O_REFIT:
				this->OrderClick_Refit(0, false);
				break;

			case WID_O_DEPOT_ACTION: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order != nullptr && order->IsExternalTripOrder()) break;
				uint disabled = CanChooseExternalTrip(this->vehicle, order) ? 0 : 1 << DA_EXTERNAL;
				if (IsDepotActionFixedToStop(this->vehicle, order)) disabled |= ((1 << DA_END) - 1) & ~((1 << DA_STOP) | (1 << DA_EXTERNAL));
				ShowDropDownMenu(this, _order_depot_action_dropdown, DepotActionStringIndex(order),
						WID_O_DEPOT_ACTION, disabled, _settings_client.gui.show_depot_sell_gui ? 0 : (1 << DA_SELL), 0, DDSF_SHARED);
				break;
			}

			case WID_O_REFIT_DROPDOWN:
				if (this->GetWidget<NWidgetLeaf>(widget)->ButtonHit(pt)) {
					this->OrderClick_Refit(0, true);
				} else {
					ShowDropDownMenu(this, _order_refit_action_dropdown, 0, WID_O_REFIT_DROPDOWN, 0, 0, 0, DDSF_SHARED);
				}
				break;

			case WID_O_COND_SLOT: {
				int selected;
				const Order *order = OrderAt(this->OrderGetSel());
				TraceRestrictSlotID value{order->GetXDataLow()};
				DropDownList list = GetSlotDropDownList(this->TargetOwner(), value, selected, this->RefType(), order->GetConditionVariable() == OrderConditionVariable::SlotOccupancy);
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_COND_SLOT, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_SLOT_GROUP: {
				int selected;
				const Order *order = OrderAt(this->OrderGetSel());
				TraceRestrictSlotGroupID value{order->GetXDataLow()};
				DropDownList list = GetSlotGroupDropDownList(this->TargetOwner(), value, selected, this->RefType());
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_COND_SLOT_GROUP, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_COUPLE_TARGET_KIND: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order == nullptr) break;
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_COUPLE_TARGET_KIND_SLOT, to_underlying(CoupleTargetSlotMode::Slot), false));
				list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_COUPLE_TARGET_KIND_SLOT_GROUP, to_underlying(CoupleTargetSlotMode::SlotGroup), false));
				const int selected = (order->GetConditionValue() == to_underlying(CoupleTargetSlotMode::SlotGroup)) ? to_underlying(CoupleTargetSlotMode::SlotGroup) : to_underlying(CoupleTargetSlotMode::Slot);
				ShowDropDownList(this, std::move(list), selected, WID_O_COND_COUPLE_TARGET_KIND, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_COUNTER: {
				int selected;
				TraceRestrictCounterID value{OrderAt(this->OrderGetSel())->GetXDataHigh()};
				DropDownList list = GetCounterDropDownList(this->TargetOwner(), value, selected);
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_COND_COUNTER, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_TIME_DATE: {
				ShowDropDownMenu(this, _order_time_date_dropdown, OrderAt(this->OrderGetSel())->GetConditionValue(),
						WID_O_COND_TIME_DATE, _settings_game.game_time.time_in_minutes ? 0 : 7, 0, 0, DDSF_SHARED);
				break;
			}

			case WID_O_COND_TIMETABLE: {
				ShowDropDownMenu(this, _order_timetable_dropdown, OrderAt(this->OrderGetSel())->GetConditionValue(),
						WID_O_COND_TIMETABLE, 0, 0, 0, DDSF_SHARED);
				break;
			}

			case WID_O_COND_SCHED_SELECT: {
				int selected = OrderAt(this->OrderGetSel())->GetConditionDispatchScheduleID();
				if (selected == UINT16_MAX) selected = -1;

				uint count = this->Target()->GetScheduledDispatchScheduleCount();
				DropDownList list;
				for (uint i = 0; i < count; ++i) {
					const DispatchSchedule &ds = this->Target()->GetDispatchScheduleByIndex(i);
					if (ds.ScheduleName().empty()) {
						list.push_back(MakeDropDownListStringItem(GetString(STR_TIMETABLE_ASSIGN_SCHEDULE_ID, i + 1), i, false));
					} else {
						list.push_back(MakeDropDownListStringItem(std::string{ds.ScheduleName()}, i, false));
					}
				}
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_COND_SCHED_SELECT, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_SCHED_TEST: {
				uint16_t value = OrderAt(this->OrderGetSel())->GetConditionValue();
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_DISPATCH_SLOT_VEH, ODCS_VEH, false));
				list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_DISPATCH_SLOT_NEXT, ODCS_NEXT, false));
				list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_DISPATCH_SLOT_LAST, ODCS_LAST, false));
				ShowDropDownList(this, std::move(list), GB(value, ODCB_SRC_START, ODCB_SRC_COUNT), WID_O_COND_SCHED_TEST, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_SCHED_VALUE: {
				DropDownList list;

				const Order *order = OrderAt(this->OrderGetSel());
				const DispatchSchedule *ds = nullptr;
				uint16_t slot_flags = 0;
				uint schedule_index = order->GetConditionDispatchScheduleID();
				if (schedule_index < this->Target()->GetScheduledDispatchScheduleCount()) {
					ds = &(this->Target()->GetDispatchScheduleByIndex(schedule_index));
					for (const DispatchSlot &slot : ds->GetScheduledDispatch()) {
						slot_flags |= slot.flags;
					}
				}

				if ((OrderDispatchConditionModes)GB(order->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT) == OCDM_ROUTE_ID) {
					list.push_back(MakeDropDownListStringItem(GetString(STR_ORDER_CONDITIONAL_DISPATCH_SLOT_DEF_ROUTE), 1 << 16, false));

					if (ds != nullptr) {
						std::vector<std::pair<DispatchSlotRouteID, std::string_view>> route_names = ds->GetSortedRouteIDNames();
						for (const auto &it : route_names) {
							list.push_back(MakeDropDownListStringItem(std::string{it.second}, (1 << 16) | it.first));
						}
					}

					ShowDropDownList(this, std::move(list), (1 << 16) | order->GetXData2Low(), WID_O_COND_SCHED_VALUE, 0, DropDownOptions{}, DDSF_SHARED);
					return;
				}

				for (uint8_t tag = 0; tag < DispatchSchedule::DEPARTURE_TAG_COUNT; tag++) {
					if (HasBit(slot_flags, tag + DispatchSlot::SDSF_FIRST_TAG)) {
						int tag_cond_value = 0;
						SB(tag_cond_value, ODCB_MODE_START, ODCB_MODE_COUNT, OCDM_TAG);
						SB(tag_cond_value, ODFLCB_TAG_START, ODFLCB_TAG_COUNT, tag);
						std::string_view name;
						if (ds != nullptr) {
							name = ds->GetSupplementaryName(DispatchSchedule::SupplementaryNameType::DepartureTag, tag);
						}
						if (name.empty()) {
							list.push_back(MakeDropDownListStringItem(GetString(STR_SCHDISPATCH_TAG_DEPARTURE, tag + 1), tag_cond_value, false));
						} else {
							list.push_back(MakeDropDownListStringItem(GetString(STR_SCHDISPATCH_TAG_DEPARTURE_NAMED, tag + 1, name), tag_cond_value, false));
						}
					}
				}

				int selected = (order->GetConditionValue() & GetBitMaskSC<uint16_t>(ODFLCB_TAG_START, ODFLCB_TAG_COUNT));
				SB(selected, ODCB_MODE_START, ODCB_MODE_COUNT, OCDM_TAG);
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_COND_SCHED_VALUE, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_WAYPOINT_STOP: {
				const auto selected = this->OrderGetSel();
				const Order *order = OrderAt(selected);
				if (order != nullptr && order->IsType(OT_GOTO_WAYPOINT)) {
					auto flags = order->GetWaypointFlags();
					flags.Flip(OrderWaypointFlag::Stop);
					if (flags.Test(OrderWaypointFlag::Stop)) flags.Reset(OrderWaypointFlag::Reverse);
					this->ModifyOrder(selected, MOF_WAYPOINT_FLAGS, flags.base());
				}
				break;
			}

			case WID_O_REVERSE: {
				VehicleOrderID sel_ord = this->OrderGetSel();
				const Order *order = OrderAt(sel_ord);

				if (order == nullptr) break;

				auto flags = order->GetWaypointFlags();
				flags.Flip(OrderWaypointFlag::Reverse);
				if (flags.Test(OrderWaypointFlag::Reverse)) flags.Reset(OrderWaypointFlag::Stop);
				this->ModifyOrder(sel_ord, MOF_WAYPOINT_FLAGS, flags.base());
				break;
			}

			case WID_O_COND_CARGO:
			case WID_O_COND_AUX_CARGO: {
				uint value = OrderAt(this->OrderGetSel())->GetConditionValue();
				DropDownList list;
				for (size_t i = 0; i < _sorted_standard_cargo_specs.size(); ++i) {
					const CargoSpec *cs = _sorted_cargo_specs[i];
					list.push_back(MakeDropDownListStringItem(cs->name, cs->Index(), false));
				}
				if (!list.empty()) ShowDropDownList(this, std::move(list), value, widget, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_AUX_VIA: {
				if (this->goto_type != OPOS_NONE) {
					ResetObjectToPlace();
				} else if (OrderAt(this->OrderGetSel())->HasConditionViaStation()) {
					this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_3, ORDER_NO_VIA_STATION.base());
				} else {
					this->OrderClick_Goto(OPOS_COND_VIA);
				}
				break;
			}

			case WID_O_COND_AUX_STATION: {
				if (this->goto_type != OPOS_NONE) {
					ResetObjectToPlace();
				} else {
					this->OrderClick_Goto(OPOS_COND_STATION);
				}
				break;
			}

			case WID_O_COND_AUX_REFIT_MODE: {
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_4, HasBit(OrderAt(this->OrderGetSel())->GetXData2(), 16) ? 0 : 1);
				break;
			}

			case WID_O_PLAN_FARE:
				if (const OrderList *list = this->FarePlan()) ShowScheduleTariff(*list);
				break;

			case WID_O_TIMETABLE_VIEW:
					this->HasVehicle() ? ShowTimetableWindow(this->vehicle)
					                  : ShowOrderListTimetable(this->list_id);
				break;

			case WID_O_COND_VARIABLE: {
				const OrderConditionVariable current_ocv = OrderAt(this->OrderGetSel())->GetConditionVariable();
				DropDownList list;
				for (const auto &ocv : _order_conditional_variable) {
					if (this->RefType() != VehicleType::Train && (ocv == OrderConditionVariable::FreePlatforms || ocv == OrderConditionVariable::DrivingBackwards || ocv == OrderConditionVariable::DecouplePart || ocv == OrderConditionVariable::CoupleTargetSlot)) {
						continue;
					}
					if (current_ocv != ocv) {
						if (ocv == OrderConditionVariable::CounterValue && !_settings_client.gui.show_adv_tracerestrict_features) {
							continue;
						}
						if ((ocv == OrderConditionVariable::DispatchSlot) && this->Target()->GetScheduledDispatchScheduleCount() == 0) {
							continue;
						}
					}
					list.push_back(MakeDropDownListStringItem(OrderStringForVariable(this->vehicle, ocv), to_underlying(ocv), false));
				}
				ShowDropDownList(this, std::move(list), to_underlying(current_ocv), WID_O_COND_VARIABLE, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COND_COMPARATOR: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o->GetConditionVariable() == OrderConditionVariable::DispatchSlot) {
					DropDownList list;

					const int true_cond = ((int)OrderConditionComparator::IsTrue) << 16;
					const int false_cond = ((int)OrderConditionComparator::IsFalse) << 16;
					int first_last_value = 0;
					SB(first_last_value, ODCB_MODE_START, ODCB_MODE_COUNT, ODCM_FIRST_LAST);
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_FIRST, true_cond | first_last_value, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_NOT_FIRST, false_cond | first_last_value, false));
					SetBit(first_last_value, ODFLCB_LAST_SLOT);
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_LAST, true_cond | first_last_value, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_IS_NOT_LAST, false_cond | first_last_value, false));

					const DispatchSchedule *ds = nullptr;
					uint16_t slot_flags = 0;
					uint schedule_index = o->GetConditionDispatchScheduleID();
					if (schedule_index < this->Target()->GetScheduledDispatchScheduleCount()) {
						ds = &(this->Target()->GetDispatchScheduleByIndex(schedule_index));
						for (const DispatchSlot &slot : ds->GetScheduledDispatch()) {
							slot_flags |= slot.flags;
						}
					}

					if ((slot_flags & GetBitMaskFL<uint16_t>(DispatchSlot::SDSF_FIRST_TAG, DispatchSlot::SDSF_LAST_TAG)) != 0) {
						int tag_cond_value = 0;
						SB(tag_cond_value, ODCB_MODE_START, ODCB_MODE_COUNT, OCDM_TAG);
						list.push_back(MakeDropDownListStringItem(GetString(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_HAS_TAG), true_cond | tag_cond_value, false));
						list.push_back(MakeDropDownListStringItem(GetString(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_DOESNT_HAVE_TAG), false_cond | tag_cond_value, false));
					}

					if (ds != nullptr && ds->HasSupplementaryNameOfType(DispatchSchedule::SupplementaryNameType::RouteID)) {
						int route_cond_value = 0;
						SB(route_cond_value, ODCB_MODE_START, ODCB_MODE_COUNT, OCDM_ROUTE_ID);
						list.push_back(MakeDropDownListStringItem(GetString(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_USES_ROUTE), true_cond | route_cond_value, false));
						list.push_back(MakeDropDownListStringItem(GetString(STR_ORDER_CONDITIONAL_COMPARATOR_DISPATCH_SLOT_DOESNT_USE_ROUTE), false_cond | route_cond_value, false));
					}

					uint16_t select_mask = GetBitMaskSC<uint16_t>(ODCB_MODE_START, ODCB_MODE_COUNT);
					if ((OrderDispatchConditionModes)GB(o->GetConditionValue(), ODCB_MODE_START, ODCB_MODE_COUNT) == ODCM_FIRST_LAST) {
						SetBit(select_mask, ODFLCB_LAST_SLOT);
					}
					int selected = (((int)o->GetConditionComparator()) << 16) | (o->GetConditionValue() & select_mask);
					ShowDropDownList(this, std::move(list), selected, WID_O_COND_COMPARATOR, 0, DropDownOptions{}, DDSF_SHARED);
					break;
				}
				uint mask;
				switch (o->GetConditionVariable()) {
					case OrderConditionVariable::RequiresService:
					case OrderConditionVariable::CargoAcceptance:
					case OrderConditionVariable::CargoWaiting:
					case OrderConditionVariable::VehicleInSlotGroup:
					case OrderConditionVariable::DispatchSlot:
					case OrderConditionVariable::DrivingBackwards:
					case OrderConditionVariable::CoupleTargetSlot:
						mask = 0x3F;
						break;

					case OrderConditionVariable::DecouplePart:
						mask = 0xFC;
						break;

					case OrderConditionVariable::VehicleInSlot:
					case OrderConditionVariable::SlotOccupancy:
						mask = 0x3C;
						break;

					case OrderConditionVariable::Timetable:
						mask = 0xC3;
						break;

					default:
						mask = 0xC0;
						break;
				}
				ShowDropDownMenu(this, GetComparatorStrings(this->vehicle, o), to_underlying(o->GetConditionComparator()), WID_O_COND_COMPARATOR, 0, mask, 0, DDSF_SHARED);
				break;
			}

			case WID_O_COND_VALUE: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order != nullptr && order->IsType(OT_CONDITIONAL) && order->GetConditionVariable() == OrderConditionVariable::DecouplePart) {
					/* Pick one of the three decouple-part values from a dropdown. */
					DropDownList list;
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_DECOUPLE_PART_NONE, 0, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_DECOUPLE_PART_FIRST, 1, false));
					list.push_back(MakeDropDownListStringItem(STR_ORDER_CONDITIONAL_DECOUPLE_PART_SECOND, 2, false));
					ShowDropDownList(this, std::move(list), order->GetConditionValue(), WID_O_COND_VALUE, 0, DropDownOptions{}, DDSF_SHARED);
					break;
				}
				uint value;
				CharSetFilter charset_filter = CS_NUMERAL;
				switch (order->GetConditionVariable()) {
					case OrderConditionVariable::CargoLoadPercentage:
					case OrderConditionVariable::TimeDate:
						value = order->GetXData();
						break;

					case OrderConditionVariable::Timetable:
						value = order->GetXData();
						if (!_settings_client.gui.timetable_in_ticks) {
							value /= TimetableDisplayUnitSize();
							charset_filter = CS_NUMERAL_DECIMAL;
						}
						break;

					case OrderConditionVariable::CargoWaitingAmount:
					case OrderConditionVariable::CargoWaitingAmountPercentage:
					case OrderConditionVariable::CounterValue:
						value = order->GetXDataLow();
						break;

					default:
						value = order->GetConditionValue();
						break;
				}
				if (order->GetConditionVariable() == OrderConditionVariable::MaxSpeed) value = ConvertSpeedToDisplaySpeed(value, this->RefType());
				if (order->GetConditionVariable() == OrderConditionVariable::CargoWaitingAmount) value = ConvertCargoQuantityToDisplayQuantity(static_cast<CargoType>(order->GetConditionValue()), value);
				this->query_text_widget = widget;
				ShowQueryString(GetString(STR_JUST_INT, value), STR_ORDER_CONDITIONAL_VALUE_CAPT, (order->GetConditionVariable() == OrderConditionVariable::CargoWaitingAmount) ? 12 : 6, this, charset_filter, {});
				break;
			}

			case WID_O_SHARED_ORDER_LIST:
				ShowVehicleListWindow(this->vehicle);
				break;

			case WID_O_ADD_VEH_GROUP: {
				this->query_text_widget = WID_O_ADD_VEH_GROUP;
				ShowQueryString({}, STR_GROUP_RENAME_CAPTION, MAX_LENGTH_GROUP_NAME_CHARS, this, CS_ALPHANUMERAL, {QueryStringFlag::EnableDefault, QueryStringFlag::LengthIsInChars});
				break;
			}

			case WID_O_OCCUPANCY_TOGGLE:
				ToggleWidgetLoweredState(WID_O_OCCUPANCY_TOGGLE);
				this->UpdateButtonState();
				this->ReInit();
				break;

			case WID_O_SLOT: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr) return;
				if (o->IsExecuteScheduleOrder()) {
					DropDownList list;
					int selected = -1;
					OrderListID current = o->GetDestination().ToOrderListID();
					const auto mode = GetSchedulePickerMode(_shift_pressed, _ctrl_pressed);
					if (mode == SchedulePickerMode::Own) {
						list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_VARIABLE_UNDEFINED, OrderListID::Invalid().base(), false));
						if (current == OrderListID::Invalid()) selected = OrderListID::Invalid().base();
					}

					for (const auto &row : GetSchedulePickerRows(this->TargetOwner(), mode)) {
						if (row.IsHeading()) {
							if (list.size() > 1) list.push_back(MakeDropDownListDividerItem());
							auto heading = MakeCompanyDropDownListItem(row.company, false);
							heading->result = -1;
							list.push_back(std::move(heading));
							continue;
						}
						const OrderList *ol = OrderList::Get(row.id);
						if (ol->IsScheduleGroup()) {
							list.push_back(std::make_unique<DropDownUnselectable<DropDownListIndentStringItem>>(row.depth, GetScheduleChoiceName(*ol), -1, false));
						} else {
							list.push_back(MakeDropDownListIndentStringItem(row.depth, GetScheduleChoiceName(*ol), row.id.base(), false));
							if (row.id == current) selected = row.id.base();
						}
					}
					if (list.empty()) list.push_back(MakeDropDownListStringItem(STR_STATION_LIST_NONE, -1, true));
					ShowDropDownList(this, std::move(list), selected, WID_O_SLOT, 0, DropDownOption::Filterable, DDSF_SHARED);
					break;
				}
				if (o->IsType(OT_SLOT_GROUP)) {
					int selected;
					TraceRestrictSlotGroupID value = OrderAt(this->OrderGetSel())->GetDestination().ToSlotGroupID();
					DropDownList list = GetSlotGroupDropDownList(this->TargetOwner(), value, selected, this->RefType());
					if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_SLOT, 0, DropDownOptions{}, DDSF_SHARED);
					break;
				}

				int selected;
				TraceRestrictSlotID value = OrderAt(this->OrderGetSel())->GetDestination().ToSlotID();
				DropDownList list = GetSlotDropDownList(this->TargetOwner(), value, selected, this->RefType(), false);
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_SLOT, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COUNTER_OP: {
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_COUNTER_INCREASE, 0, false));
				list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_COUNTER_DECREASE, 1, false));
				list.push_back(MakeDropDownListStringItem(STR_TRACE_RESTRICT_COUNTER_SET, 2, false));
				int selected = OrderAt(this->OrderGetSel())->GetCounterOperation();
				ShowDropDownList(this, std::move(list), selected, WID_O_COUNTER_OP, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_CHANGE_COUNTER: {
				int selected;
				TraceRestrictCounterID value = OrderAt(this->OrderGetSel())->GetDestination().ToCounterID();
				DropDownList list = GetCounterDropDownList(this->TargetOwner(), value, selected);
				if (!list.empty()) ShowDropDownList(this, std::move(list), selected, WID_O_CHANGE_COUNTER, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COUNTER_VALUE: {
				const Order *order = OrderAt(this->OrderGetSel());
				this->query_text_widget = widget;
				ShowQueryString(GetString(STR_JUST_INT, order->GetXData()), STR_TRACE_RESTRICT_VALUE_CAPTION, 10, this, CS_NUMERAL, {});
				break;
			}

			case WID_O_TEXT_LABEL: {
				const Order *order = OrderAt(this->OrderGetSel());
				this->query_text_widget = widget;
				ShowQueryString(order->GetLabelText(), STR_ORDER_LABEL_TEXT_CAPTION, NUM_CARGO - 1, this, CS_ALPHANUMERAL, {});
				break;
			}

			case WID_O_DEPARTURE_VIA_TYPE: {
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_ORDER_LABEL_DEPARTURES_SHOW_AS_VIA, OLST_DEPARTURES_VIA, false));
				list.push_back(MakeDropDownListStringItem(STR_ORDER_LABEL_DEPARTURES_REMOVE_VIA, OLST_DEPARTURES_REMOVE_VIA, false));
				int selected = OrderAt(this->OrderGetSel())->GetLabelSubType();
				ShowDropDownList(this, std::move(list), selected, WID_O_DEPARTURE_VIA_TYPE, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COUPLE_SLOT: {
				const Order *order = OrderAt(this->OrderGetSel());
				int selected = (order != nullptr && order->IsType(OT_GOTO_COUPLE) && order->HasCoupleSlot()) ? (int)order->GetCoupleSlot().base() : (int)INVALID_TRACE_RESTRICT_SLOT_ID.base();
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_ORDER_COUPLE_ANY_SLOT, (int)INVALID_TRACE_RESTRICT_SLOT_ID.base(), false));
				int slot_selected = (order != nullptr && order->IsType(OT_GOTO_COUPLE) && order->HasCoupleSlot()) ? (int)order->GetCoupleSlot().base() : -1;
				DropDownList slot_list = GetSlotDropDownList(this->TargetOwner(), TraceRestrictSlotID{(uint16_t)slot_selected}, slot_selected, this->RefType(), false);
				list.insert(list.end(), std::make_move_iterator(slot_list.begin()), std::make_move_iterator(slot_list.end()));
				ShowDropDownList(this, std::move(list), selected, WID_O_COUPLE_SLOT, 0, DropDownOptions{}, DDSF_SHARED);
				break;
			}

			case WID_O_COUPLE_STATION: {
				const Order *sel_order = OrderAt(this->OrderGetSel());
				if (this->goto_type != OPOS_NONE) {
					/* Cancel station picking. */
					ResetObjectToPlace();
				} else if (sel_order != nullptr && sel_order->IsType(OT_GOTO_COUPLE) && sel_order->HasCoupleStation()) {
					/* Restriction active: second click clears it. */
					this->ModifyOrder(this->OrderGetSel(), MOF_COUPLE_STATION, 0);
				} else {
					/* Start picking a station on the map. */
					this->OrderClick_Goto(OPOS_COUPLE_STATION);
				}
				break;
			}

			case WID_O_WAIT_COUPLE_MORE: {
				const Order *sel_order = OrderAt(this->OrderGetSel());
				if (sel_order == nullptr || !sel_order->IsType(OT_WAIT_COUPLE)) break;
				ShowWaitCoupleOptionsWindow(this, this->CriteriaTarget(), this->OrderGetSel());
				break;
			}

			case WID_O_WAIT_COUPLE_SLOT: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order == nullptr || !order->IsType(OT_WAIT_COUPLE)) break;
				const auto selected = order->GetWaitCoupleSlot();
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_WAIT_COUPLE_SLOT_NONE, INVALID_TRACE_RESTRICT_SLOT_ID.base()));
				int slot_selected = selected.base();
				auto slots = GetSlotDropDownList(this->TargetOwner(), selected, slot_selected, this->RefType(), false);
				std::erase_if(slots, [](const auto &item) { return item->result == NEW_TRACE_RESTRICT_SLOT_ID.base(); });
				list.insert(list.end(), std::make_move_iterator(slots.begin()), std::make_move_iterator(slots.end()));
				ShowDropDownList(this, std::move(list), selected.base(), widget, 0, {DropDownOption::Filterable, DropDownOption::ClickOnly}, DDSF_SHARED);
				break;
			}

			case WID_O_WAIT_COUPLE_COMPANY: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order == nullptr || !order->IsType(OT_WAIT_COUPLE)) break;
				ShowDropDownList(this, this->BuildWaitCoupleCompanyList(*order), -1, widget, 0, {DropDownOption::Persist, DropDownOption::ClickOnly});
				break;
			}

			case WID_O_WAIT_COUPLE_STATION: {
				const Order *sel_order = OrderAt(this->OrderGetSel());
				if (this->goto_type != OPOS_NONE) {
					/* Cancel station picking. */
					ResetObjectToPlace();
				} else if (sel_order != nullptr && sel_order->IsType(OT_WAIT_COUPLE) && sel_order->HasWaitCoupleStation()) {
					/* Waiting place active: second click clears it, so the train holds where it is. */
					this->ModifyOrder(this->OrderGetSel(), MOF_WAIT_COUPLE_STATION, 0);
				} else {
					/* Start picking the station to travel to before holding. */
					this->OrderClick_Goto(OPOS_WAIT_COUPLE_STATION);
				}
				break;
			}

			case WID_O_COUPLE_MORE:
				ShowCoupleOptionsWindow(this, this->CriteriaTarget(), this->OrderGetSel());
				break;

			case WID_O_COUPLE_USE_WAITING: {
				const Order *sel_order = OrderAt(this->OrderGetSel());
				if (sel_order == nullptr || !sel_order->IsType(OT_GOTO_COUPLE)) break;
				this->ModifyOrder(this->OrderGetSel(), MOF_COUPLE_USE_WAITING_SCHEDULE, sel_order->GetCoupleUseWaitingSchedule() ? 0 : 1);
				/* Keep the button visually in the new state; OnPaint re-syncs it from the order. */
				this->SetWidgetLoweredState(WID_O_COUPLE_USE_WAITING, sel_order->GetCoupleUseWaitingSchedule() == 0);
				this->SetWidgetDirty(WID_O_COUPLE_USE_WAITING);
				break;
			}

			case WID_O_DECOUPLE_VALUE: {
				const Order *order = OrderAt(this->OrderGetSel());
				this->query_text_widget = widget;
				ShowQueryString(GetString(STR_JUST_INT, order->GetNumDecouple()), STR_ORDER_DECOUPLE_VALUE_CAPT, 4, this, CS_NUMERAL, {});
				break;
			}

			case WID_O_DECOUPLE_PREVIEW:
				this->SelectDecoupleCut(pt);
				break;

			case WID_O_ORDERS_FIRST:
			case WID_O_ORDERS_SECOND: {
				/* Clicking anywhere opens the dropdown; the selection is only changed there. */
				const Order *order = OrderAt(this->OrderGetSel());
				int selected = 0;
				if (order != nullptr && order->IsType(OT_DECOUPLE)) {
					OrderDecoupleOrdersFlags flag = (widget == WID_O_ORDERS_FIRST) ? order->GetDecoupleFirstOrdersType() : order->GetDecoupleSecondOrdersType();
					selected = DecoupleOrdersDropdownIndex(flag);
				}
				bool first = widget == WID_O_ORDERS_FIRST;
				DropDownList list;
				for (uint i = 0; i < lengthof(_order_decouple_orders_drowdown); i++) {
					const auto flag = _order_decouple_orders_drowdown_flags[i];
					const bool checked = static_cast<int>(i) == selected;
					if (flag == ODOF_EXECUTE_SCHEDULE || flag == ODOF_LOAD_AND_SCHEDULE) {
						list.push_back(std::make_unique<DecoupleScheduleActionItem>(0, checked, GetString(_order_decouple_orders_drowdown[i]), i, false, false));
					} else {
						list.push_back(MakeDropDownListCheckedItem(checked, _order_decouple_orders_drowdown[i], i, false));
					}
				}
				if (order != nullptr && order->IsType(OT_DECOUPLE)) {
					bool checked = first ? order->GetDecoupleFirstSameDirExit() : order->GetDecoupleSecondSameDirExit();
					list.push_back(MakeDropDownListDividerItem());
					list.push_back(MakeDropDownListCheckedItem(checked, STR_ORDER_DECOUPLE_SAME_DIR_EXIT, ODDI_DECOUPLE_SAME_DIR, false));
					list.push_back(MakeDropDownListCheckedItem(order->GetDecoupleKeepLateness(first), STR_ORDER_DECOUPLE_KEEP_LATENESS, ODDI_DECOUPLE_KEEP_LATENESS, false));
				}
				ShowDropDownList(this, std::move(list), selected, widget);
				break;
			}
		}
	}

	void OnQueryTextFinished(std::optional<std::string> str) override final
	{
		OnQueryTextFinished(str, {});
	}

	void OnQueryTextFinished(std::optional<std::string> str, std::optional<std::string> str2) override
	{
		if (this->query_text_widget == WID_O_MGMT_BTN) {
			if (!str.has_value() || !IsLocalTarget() || this->Target() == nullptr || this->Target()->index != this->service_number_query_list || OrderAt(this->service_number_query_index) != this->service_number_query_order) return;
			Command<Commands::SetOrderServiceNumber>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->TargetKind(), this->TargetId(), this->service_number_query_index, uint8_t(str->empty() ? 0 : 1), *str);
			return;
		}
		if (this->query_text_widget == WID_O_COND_VALUE && str.has_value() && !str->empty()) {
			VehicleOrderID sel = this->OrderGetSel();
			auto try_value = ParseInteger<uint>(*str);
			if (!try_value.has_value()) return;
			uint value = *try_value;

			switch (OrderAt(sel)->GetConditionVariable()) {
				case OrderConditionVariable::MaxSpeed:
					value = Clamp(ConvertDisplaySpeedToSpeed(value, this->RefType()), 0, 2047);
					break;

				case OrderConditionVariable::Percent:
				case OrderConditionVariable::Reliability:
				case OrderConditionVariable::MaxReliability:
				case OrderConditionVariable::LoadPercentage:
				case OrderConditionVariable::CargoLoadPercentage:
					value = Clamp(value, 0, 100);
					break;

				case OrderConditionVariable::CargoWaitingAmount:
					value = Clamp(ConvertDisplayQuantityToCargoQuantity(static_cast<CargoType>(OrderAt(sel)->GetConditionValue()), value), 0, 0xFFFF);
					break;

				case OrderConditionVariable::CounterValue:
				case OrderConditionVariable::TimeDate:
				case OrderConditionVariable::CargoWaitingAmountPercentage:
					value = Clamp(value, 0, 0xFFFF);
					break;

				case OrderConditionVariable::Timetable: {
					value = Clamp(ParseTimetableDuration(*str), 0, 0xFFFF);
					break;
				}

				default:
					value = Clamp(value, 0, 2047);
					break;
			}
			this->ModifyOrder(sel, MOF_COND_VALUE, value);
		}

		if (this->query_text_widget == WID_O_COUNTER_VALUE && str.has_value() && !str->empty()) {
			auto try_value = ParseInteger<uint>(*str);
			if (!try_value.has_value()) return;

			VehicleOrderID sel = this->OrderGetSel();
			uint value = Clamp<uint>(*try_value, 0, 0xFFFF);
			this->ModifyOrder(sel, MOF_COUNTER_VALUE, value);
		}

		if (this->query_text_widget == WID_O_DECOUPLE_VALUE && str.has_value() && !str->empty()) {
			auto try_value = ParseInteger<uint>(*str);
			if (!try_value.has_value()) return;
			this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_VALUE, Clamp<uint>(*try_value, 0, 127));
		}

		if (this->query_text_widget == WID_O_ADD_VEH_GROUP && this->HasVehicle()) {
			Command<Commands::CreateGroupFromList>::Post(STR_ERROR_GROUP_CAN_T_CREATE, VehicleListIdentifier(VehicleListType::SingleVehicle, this->vehicle->type, this->vehicle->owner, this->vehicle->index), CargoFilterCriteria::CF_ANY, str.has_value() ? *str : std::string{});
		}

		if (this->query_text_widget == WID_O_TEXT_LABEL && str.has_value()) {
			this->PostModify(this->OrderGetSel(), MOF_LABEL_TEXT, {}, {}, *str);
		}

		if (!str.has_value() || str->empty()) return;

		auto create_slot_counter = [&](ModifyOrderFlags mof, bool counter) {
			using Payload = CmdPayload<Commands::ModifyOrder>;
			OrderTargetType tt = this->TargetKind();
			uint32_t tid = this->TargetId();
			Payload follow_up_payload = Payload::Make(tt, tid, this->OrderGetSel(), mof, {}, {}, {});
			TraceRestrictFollowUpCmdData follow_up{ BaseCommandContainer<Commands::ModifyOrder>((StringID)0, this->CmdTile(), std::move(follow_up_payload)) };
			if (counter) {
				TraceRestrictCreateCounterCmdData data;
				data.name = std::move(*str);
				data.follow_up_cmd = std::move(follow_up);
				DoCommandP<Commands::CreateTracerestrictCounter>(data, STR_TRACE_RESTRICT_ERROR_COUNTER_CAN_T_CREATE, CommandCallback::CreateTraceRestrictCounter);
			} else {
				TraceRestrictCreateSlotCmdData data;
				data.vehtype = this->RefType();
				data.parent = INVALID_TRACE_RESTRICT_SLOT_GROUP;
				data.name = std::move(*str);
				data.max_occupancy = TRACE_RESTRICT_SLOT_DEFAULT_MAX_OCCUPANCY;

				if (str2.has_value() && !str2->empty()) {
					auto try_value = ParseInteger<uint>(*str2);
					if (!try_value.has_value()) return;
					data.max_occupancy = *try_value;
				}

				data.follow_up_cmd = std::move(follow_up);
				DoCommandP<Commands::CreateTracerestrictSlot>(data, STR_TRACE_RESTRICT_ERROR_SLOT_CAN_T_CREATE, CommandCallback::CreateTraceRestrictSlot);
			}
		};
		switch (this->query_text_widget) {
			case WID_O_COND_SLOT:
				create_slot_counter(MOF_COND_VALUE, false);
				break;

			case WID_O_COND_COUNTER:
				create_slot_counter(MOF_COND_VALUE_2, true);
				break;

			case WID_O_SLOT:
				create_slot_counter(MOF_SLOT, false);
				break;

			case WID_O_COUPLE_SLOT:
				create_slot_counter(MOF_COUPLE_SLOT, false);
				break;

			case WID_O_CHANGE_COUNTER:
				create_slot_counter(MOF_COUNTER_ID, true);
				break;

			default:
				break;
		}
	}

	DropDownList BuildWaitCoupleCompanyList(const Order &order) const
	{
		DropDownList list;
		const uint16_t mask = order.GetWaitCoupleCompanyMask();
		list.push_back(MakeDropDownListCheckedItem(mask == 0, STR_WAIT_COUPLE_TRACTION_ANY, CompanyID::Invalid().base()));
		for (const Company *company : Company::Iterate()) {
			list.push_back(MakeDropDownListCheckedItem(HasBit(mask, company->index.base()), GetString(STR_COMPANY_NAME, company->index), company->index.base()));
		}
		return list;
	}

	void ShowExternalFlightCities(WidgetID widget)
	{
		DropDownList list;
		for (const auto *city : ExternalCity::Iterate()) {
			if (Station::IsValidID(city->market_station) && GetExternalFlightBoundary(city->index, this->CmdTile()) != INVALID_TILE) {
				list.push_back(MakeDropDownListStringItem(std::string(city->name), 10000 + city->index.base()));
			}
		}
		const int selected = this->external_pick_city == ExternalCityID::Invalid() ? -1 : 10000 + this->external_pick_city.base();
		ShowDropDownList(this, std::move(list), selected, widget, 0, {DropDownOption::ClickOnly});
	}

	static bool IsStopRefitOrder(const Order *order)
	{
		return order != nullptr && (order->IsType(OT_GOTO_STATION) || order->IsExternalTripOrder());
	}

	bool CanSetStopRefit(const Order &order) const
	{
		return this->HasVehicle() && this->can_do_autorefit && this->can_do_refit &&
			order.GetLoadType() != OrderLoadType::NoLoad &&
			(order.IsExternalTripOrder() || !(order.GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION));
	}

	void ShowStopRefitOptions()
	{
		const Order *order = OrderAt(this->OrderGetSel());
		if (!this->IsLocalTarget() || !this->HasVehicle() || !this->IsStopRefitOrder(order)) return;
		const bool unavailable = !this->CanSetStopRefit(*order);
		DropDownList list;
		list.push_back(MakeDropDownListCheckedItem(!order->IsRefit(), STR_ORDER_STOP_REFIT_OFF_OPTION, 0));
		list.push_back(MakeDropDownListCheckedItem(order->IsAutoRefit(), STR_ORDER_DROP_REFIT_AUTO_ANY, 1, unavailable));
		list.push_back(MakeDropDownListCheckedItem(order->IsRefit() && !order->IsAutoRefit(), STR_ORDER_DROP_REFIT_AUTO, 2, unavailable));
		ShowDropDownList(this, std::move(list), order->IsAutoRefit() ? 1 : order->IsRefit() ? 2 : 0, WID_O_AUTO_REFIT_STATE, 0, {DropDownOption::ClickOnly});
	}

	void ApplyExternalReturnOption(const Order &order, bool same)
	{
		if (same) {
			this->ModifyOrder(this->OrderGetSel(), MOF_EXTERNAL_RETURN_DEPOT, UINT16_MAX);
			return;
		}
		if (!IsLocalTarget()) return;
		if (order.IsExternalFlightOrder()) {
			const auto city = GetExternalOrderCity(order);
			if (city == ExternalCityID::Invalid()) return;
			this->OrderClick_Goto(OPOS_EXTERNAL_RETURN);
			this->external_pick_index = this->selected_order;
			this->external_pick_order = &order;
			this->external_pick_list = this->Target()->index;
			this->external_pick_origin = INVALID_TILE;
			this->external_pick_city = city;
			return;
		}
		const Depot *origin = Depot::GetIfValid(order.GetDestination().ToDepotID());
		if (origin == nullptr || GetExternalCityForEntrance(origin->xy) == ExternalCityID::Invalid()) return;
		this->OrderClick_Goto(OPOS_EXTERNAL_RETURN);
		this->external_pick_index = this->selected_order;
		this->external_pick_order = &order;
		this->external_pick_list = this->Target()->index;
		this->external_pick_origin = origin->xy;
		this->external_pick_city = ExternalCityID::Invalid();
		SetExternalReturnHighlight(origin->xy, this->TargetOwner(), this->HasVehicle() && this->vehicle->type == VehicleType::Train ? Train::From(this->vehicle)->compatible_railtypes : RailTypes{UINT64_MAX},
			this->HasVehicle() && this->vehicle->type == VehicleType::Road ? RoadVehicle::From(this->vehicle)->compatible_roadtypes : RoadTypes{UINT64_MAX});
		ScrollMainWindowToTile(origin->xy, true);
	}

	bool ExternalPickValid() const
	{
		const Order *order = OrderAt(this->external_pick_index);
		if (!IsLocalTarget() || this->selected_order != this->external_pick_index || this->Target() == nullptr ||
				this->Target()->index != this->external_pick_list || order == nullptr || order != this->external_pick_order) return false;
		if (order->IsExternalFlightOrder()) {
			return GetExternalOrderCity(*order) == this->external_pick_city;
		}
		const Depot *origin = order != nullptr && order->IsExternalTripOrder() ? Depot::GetIfValid(order->GetDestination().ToDepotID()) : nullptr;
		return origin != nullptr && origin->xy == this->external_pick_origin;
	}

	void OnGameTick() override
	{
		if (this->goto_type == OPOS_EXTERNAL_RETURN && !this->ExternalPickValid()) ResetObjectToPlace();
	}

	void OnDropdownSelect(WidgetID widget, int index, int click_result) override
	{
		switch (widget) {
			case WID_O_AUTO_REFIT_STATE: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (!this->IsLocalTarget() || !this->HasVehicle() || !this->IsStopRefitOrder(order)) break;
				if (index == 0) {
					Command<Commands::OrderRefit>::Post(this->vehicle->tile, this->vehicle->index, this->OrderGetSel(), CARGO_NO_REFIT);
				} else if (this->CanSetStopRefit(*order)) {
					if (index == 1) Command<Commands::OrderRefit>::Post(this->vehicle->tile, this->vehicle->index, this->OrderGetSel(), CARGO_AUTO_REFIT);
					if (index == 2) ShowVehicleRefitWindow(this->vehicle, this->OrderGetSel(), this, true);
				}
				break;
			}
			case WID_O_EXTERNAL_CITY:
				if (this->ExternalPickValid()) {
					if (index == -1) {
						this->ModifyOrder(this->external_pick_index, MOF_EXTERNAL_FLIGHT_CITY, UINT16_MAX);
					} else if (index >= 10000 && index < 10064) {
						this->ModifyOrder(this->external_pick_index, MOF_EXTERNAL_FLIGHT_CITY, index - 10000);
					}
				}
				break;
			case WID_O_REFIT:
				if (const Order *order=OrderAt(this->OrderGetSel());order!=nullptr&&order->IsExternalTripOrder()) {
					if (index == -3) { this->OrderClick_Refit(1, true); break; }
					if (index == -4) { this->OrderClick_Refit(0, true); break; }
					if (index == -5) {
						if (this->HasVehicle()) Command<Commands::OrderRefit>::Post(this->vehicle->tile, this->vehicle->index, this->OrderGetSel(), CARGO_NO_REFIT);
						break;
					}
				}
				break;

			case WID_O_WAIT_COUPLE_SLOT:
				this->ModifyOrder(this->OrderGetSel(), MOF_WAIT_COUPLE_SLOT, index);
				break;

			case WID_O_WAIT_COUPLE_COMPANY:
				this->ModifyOrder(this->OrderGetSel(), MOF_WAIT_COUPLE_COMPANY, index == CompanyID::Invalid().base() ? 0 : 0x8000 + index);
				break;

			case WID_O_NON_STOP:
				this->OrderClick_Nonstop(index);
				break;

			case WID_O_FULL_LOAD:
				switch (index) {
					case RVDD_TRANSPORT:
						/* RoRo: open the window with the road vehicle transport selection criteria. */
						HideDropDownMenu(this);
						ShowRVTransportWindow(this, this->CriteriaTarget(), this->OrderGetSel());
						return;
					case RVDD_LOAD_ANY:
						this->OrderClick_RVLoad(ORVTF_LOAD);
						return;
					case RVDD_LOAD_MATCH:
						this->OrderClick_RVLoad(ORVTF_LOAD | ORVTF_MATCH_DEST);
						return;
					case RVDD_LOAD_WAIT: {
						const Order *o = OrderAt(this->OrderGetSel());
						if (o == nullptr) return;
						uint8_t flags = (o->GetRVTransportFlags() | ORVTF_LOAD) ^ ORVTF_WAIT;
						this->OrderClick_RVLoad(flags);
						return;
					}
					default:
						break;
				}
				this->OrderClick_FullLoad(static_cast<OrderLoadType>(index));
				break;

			case WID_O_UNLOAD:
				switch (index) {
					case RVDD_UNLOAD:
						this->OrderClick_RVUnload(ORVTF_UNLOAD);
						return;
					case RVDD_UNLOAD_ALL:
						this->OrderClick_RVUnload(ORVTF_UNLOAD | ORVTF_UNLOAD_ALL);
						return;
					default:
						break;
				}
				this->OrderClick_Unload(static_cast<OrderUnloadType>(index));
				break;

			case WID_O_GOTO:
				if (index <= -2) {
					if (this->goto_type != OPOS_GOTO || this->stacked_order_tile == INVALID_TILE) break;
					const TileIndex tile = std::exchange(this->stacked_order_tile, INVALID_TILE);
					const Station *deck = GetBridgePlatform(tile);
					const StationID selected{static_cast<uint16_t>(-index - 2)};
					const bool upper = deck != nullptr && deck->index == selected;
					const Order order = this->HasVehicle() ? GetOrderCmdFromTile(this->vehicle, tile, upper) : GetOrderCmdFromTileStandalone(tile, upper);
					if (order.IsType(OT_GOTO_STATION) && order.GetDestination() == selected && this->InsertNewOrder(order) && !_settings_client.gui.quick_goto) ResetObjectToPlace();
					break;
				}
				switch (index) {
					case ODDI_EXTERNAL_FLIGHT: {
						Order order; order.MakeExternalFlight();
						this->PostInsert(order, this->OrderGetSel());
						break;
					}
					case ODDI_GO_TO:                this->OrderClick_Goto(OPOS_GOTO); break;
					case ODDI_GO_TO_NEAREST_DEPOT:  this->OrderClick_NearestDepot(); break;
					case ODDI_CONDITIONAL:          this->OrderClick_Goto(OPOS_CONDITIONAL); break;
					case ODDI_SHARE:                this->OrderClick_Goto(OPOS_SHARE); break;
					case ODDI_INSERT_FROM_VEHICLE:  this->OrderClick_Goto(OPOS_INSERT_FROM_VEHICLE); break;
					case ODDI_TRY_ACQUIRE_SLOT:     this->OrderClick_TryAcquireSlot(); break;
					case ODDI_EXECUTE_SCHEDULE:     this->OrderClick_ExecuteSchedule(); break;
					case ODDI_RELEASE_SLOT:         this->OrderClick_ReleaseSlot(); break;
					case ODDI_RELEASE_SLOT_GROUP:   this->OrderClick_ReleaseSlotGroup(); break;
					case ODDI_CHANGE_COUNTER:       this->OrderClick_ChangeCounter(); break;
					case ODDI_LABEL_TEXT:           this->OrderClick_TextLabel(); break;
					case ODDI_LABEL_DEPARTURES_VIA: this->OrderClick_Goto(OPOS_DEPARTURE_VIA); break;
					case ODDI_WAIT_FOR_COUPLE:       this->OrderClick_WaitForCouple(); break;
					case ODDI_GO_TO_COUPLE:          this->OrderClick_Couple(); break;
					default: NOT_REACHED();
				}
				break;

			case WID_O_ORDERS_FIRST:
				if (index == ODDI_DECOUPLE_KEEP_LATENESS) {
					const Order *o = OrderAt(this->OrderGetSel());
					if (o != nullptr && o->IsType(OT_DECOUPLE)) this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_FIRST_KEEP_LATENESS, o->GetDecoupleKeepLateness(true) ? 0 : 1);
					break;
				}
				if (index == ODDI_DECOUPLE_SAME_DIR) {
					const Order *o = OrderAt(this->OrderGetSel());
					if (o != nullptr && o->IsType(OT_DECOUPLE)) this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_FIRST_SAME_DIR, o->GetDecoupleFirstSameDirExit() ? 0 : 1);
					break;
				}
				this->OrderClick_OrdersType(index, true, click_result);
				break;

			case WID_O_ORDERS_SECOND:
				if (index == ODDI_DECOUPLE_KEEP_LATENESS) {
					const Order *o = OrderAt(this->OrderGetSel());
					if (o != nullptr && o->IsType(OT_DECOUPLE)) this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_SECOND_KEEP_LATENESS, o->GetDecoupleKeepLateness(false) ? 0 : 1);
					break;
				}
				if (index == ODDI_DECOUPLE_SAME_DIR) {
					const Order *o = OrderAt(this->OrderGetSel());
					if (o != nullptr && o->IsType(OT_DECOUPLE)) this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE_SECOND_SAME_DIR, o->GetDecoupleSecondSameDirExit() ? 0 : 1);
					break;
				}
				this->OrderClick_OrdersType(index, false, click_result);
				break;

			case WID_O_DEPOT_ACTION:
				this->OrderClick_Service(index);
				break;

			case WID_O_REFIT_DROPDOWN:
				this->OrderClick_Refit(index, true);
				break;

			case WID_O_COND_VARIABLE:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VARIABLE, index);
				break;

			case WID_O_COND_COMPARATOR: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr) return;
				if (o->GetConditionVariable() == OrderConditionVariable::DispatchSlot) {
					this->ModifyOrder(this->OrderGetSel(), MOF_COND_COMPARATOR, index >> 16);

					const uint16_t old_value = o->GetConditionValue();

					const OrderDispatchConditionModes old_mode = (OrderDispatchConditionModes)GB(old_value, ODCB_MODE_START, ODCB_MODE_COUNT);
					const OrderDispatchConditionModes new_mode = (OrderDispatchConditionModes)GB(index, ODCB_MODE_START, ODCB_MODE_COUNT);

					if (old_mode == new_mode && new_mode != ODCM_FIRST_LAST) {
						/* No MOF_COND_VALUE required */
						break;
					}

					uint16_t new_value = (old_value & GetBitMaskSC<uint16_t>(ODCB_SRC_START, ODCB_SRC_COUNT)) | (index & 0xFFFF);

					if (old_mode != new_mode && new_mode == OCDM_TAG) {
						const DispatchSchedule *ds = nullptr;
						uint16_t slot_flags = 0;
						uint schedule_index = o->GetConditionDispatchScheduleID();
						if (schedule_index < this->Target()->GetScheduledDispatchScheduleCount()) {
							ds = &(this->Target()->GetDispatchScheduleByIndex(schedule_index));
							for (const DispatchSlot &slot : ds->GetScheduledDispatch()) {
								slot_flags |= slot.flags;
							}
						}

						for (uint8_t tag = 0; tag < DispatchSchedule::DEPARTURE_TAG_COUNT; tag++) {
							if (HasBit(slot_flags, tag + DispatchSlot::SDSF_FIRST_TAG)) {
								/* Pick first usable tag for new tag value */
								SB(new_value, ODFLCB_TAG_START, ODFLCB_TAG_COUNT, tag);
								break;
							}
						}
					}

					this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, new_value);
				} else {
					this->ModifyOrder(this->OrderGetSel(), MOF_COND_COMPARATOR, index);
				}
				break;
			}

			case WID_O_COND_CARGO:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, index);
				break;

			case WID_O_COND_VALUE:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, index);
				break;

			case WID_O_COND_AUX_CARGO:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_2, index);
				break;

			case WID_O_COND_COUPLE_TARGET_KIND: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr || o->GetConditionValue() == index) break;
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, index == to_underlying(CoupleTargetSlotMode::SlotGroup) ? INVALID_TRACE_RESTRICT_SLOT_GROUP.base() : INVALID_TRACE_RESTRICT_SLOT_ID.base());
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_2, index);
				break;
			}

			case WID_O_COND_SLOT:
				if (index == NEW_TRACE_RESTRICT_SLOT_ID) {
					this->query_text_widget = widget;
					ShowSlotCreationQueryString(*this);
					break;
				}
				TraceRestrictRecordRecentSlot(TraceRestrictSlotID(index));
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, index);
				break;

			case WID_O_COND_SLOT_GROUP:
				TraceRestrictRecordRecentSlotGroup(TraceRestrictSlotGroupID(index));
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, index);
				break;

			case WID_O_COND_COUNTER:
				if (index == NEW_TRACE_RESTRICT_COUNTER_ID) {
					this->query_text_widget = widget;
					ShowQueryString({}, STR_TRACE_RESTRICT_COUNTER_CREATE_CAPTION, MAX_LENGTH_TRACE_RESTRICT_SLOT_NAME_CHARS, this, CS_ALPHANUMERAL, {QueryStringFlag::EnableDefault, QueryStringFlag::LengthIsInChars});
					break;
				}
				TraceRestrictRecordRecentCounter(TraceRestrictCounterID(index));
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_2, index);
				break;

			case WID_O_COND_TIME_DATE:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_2, index);
				break;

			case WID_O_COND_TIMETABLE:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_2, index);
				break;

			case WID_O_COND_SCHED_SELECT:
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_2, index);
				break;

			case WID_O_COND_SCHED_VALUE: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr) return;
				if (o->GetConditionVariable() == OrderConditionVariable::DispatchSlot) {
					switch (index >> 16) {
						case 0:
							this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, (o->GetConditionValue() & GetBitMaskSC<uint16_t>(ODCB_SRC_START, ODCB_SRC_COUNT)) | index);
							break;

						case 1:
							this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE_3, index & 0xFFFF);
							break;
					}
				}
				break;
			}

			case WID_O_COND_SCHED_TEST: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr) return;
				const uint16_t mask = GetBitMaskSC<uint16_t>(ODCB_SRC_START, ODCB_SRC_COUNT);
				uint16_t value = (o->GetConditionValue() & ~mask);
				SB(value, ODCB_SRC_START, ODCB_SRC_COUNT, index);
				this->ModifyOrder(this->OrderGetSel(), MOF_COND_VALUE, value);
				break;
			}

			case WID_O_SLOT: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr) return;
				if (o->IsExecuteScheduleOrder()) {
					if (index >= 0) this->ApplyScheduleChoice(MOF_EXECUTE_SCHEDULE, OrderListID(index));
					break;
				}
				if (o->IsType(OT_SLOT_GROUP)) {
					TraceRestrictRecordRecentSlotGroup(TraceRestrictSlotGroupID(index));
					this->ModifyOrder(this->OrderGetSel(), MOF_SLOT_GROUP, index);
					break;
				}

				if (index == NEW_TRACE_RESTRICT_SLOT_ID) {
					this->query_text_widget = widget;
					ShowSlotCreationQueryString(*this);
					break;
				}
				TraceRestrictRecordRecentSlot(TraceRestrictSlotID(index));
				this->ModifyOrder(this->OrderGetSel(), MOF_SLOT, index);
				break;
			}

			case WID_O_COUPLE_SLOT: {
				const Order *o = OrderAt(this->OrderGetSel());
				if (o == nullptr) return;
				if (index == NEW_TRACE_RESTRICT_SLOT_ID) {
					this->query_text_widget = widget;
					ShowSlotCreationQueryString(*this);
					break;
				}
				if (index == (int)INVALID_TRACE_RESTRICT_SLOT_ID.base()) {
					this->ModifyOrder(this->OrderGetSel(), MOF_COUPLE_SLOT, INVALID_TRACE_RESTRICT_SLOT_ID.base());
					break;
				}
				TraceRestrictRecordRecentSlot(TraceRestrictSlotID(index));
				this->ModifyOrder(this->OrderGetSel(), MOF_COUPLE_SLOT, index);
				break;
			}

			case WID_O_COUNTER_OP:
				this->ModifyOrder(this->OrderGetSel(), MOF_COUNTER_OP, index);
				break;

			case WID_O_CHANGE_COUNTER:
				if (index == NEW_TRACE_RESTRICT_COUNTER_ID) {
					this->query_text_widget = widget;
					ShowQueryString({}, STR_TRACE_RESTRICT_COUNTER_CREATE_CAPTION, MAX_LENGTH_TRACE_RESTRICT_SLOT_NAME_CHARS, this, CS_ALPHANUMERAL, {QueryStringFlag::EnableDefault, QueryStringFlag::LengthIsInChars});
					break;
				}
				TraceRestrictRecordRecentCounter(TraceRestrictCounterID(index));
				this->ModifyOrder(this->OrderGetSel(), MOF_COUNTER_ID, index);
				break;

			case WID_O_DEPARTURE_VIA_TYPE:
				this->ModifyOrder(this->OrderGetSel(), MOF_DEPARTURES_SUBTYPE, index);
				break;

			case WID_O_MGMT_LIST_BTN:
				/* The whole list-management dropdown needs an executing vehicle. */
				if (!this->HasVehicle()) break;
				switch (index) {
					case 0: this->OrderClick_ReverseOrderList(ReverseOrderOperation::Reverse); break;
					case 1: this->OrderClick_ReverseOrderList(ReverseOrderOperation::AppendReversed); break;
					case 2: ShowSaveLoadDialog(AbstractFileType::Orderlist, SaveLoadOperation::Save, FiosOrderListInfo(this->GetVehicle())); break;
					case 3: ShowSaveLoadDialog(AbstractFileType::Orderlist, SaveLoadOperation::Load, FiosOrderListInfo(this->GetVehicle())); break;
					case 4: ShowSaveLoadDialog(AbstractFileType::Orderlist, SaveLoadOperation::Load, FiosOrderListInfo(this->GetVehicle(), this->GetVehicle()->GetNumOrders())); break;
					case 5: ShowSaveLoadDialog(AbstractFileType::Orderlist, SaveLoadOperation::Load, FiosOrderListInfo(this->GetVehicle(), this->GetVehicle()->GetNumOrders(), true)); break;
					default: NOT_REACHED();
				}
				break;

			case WID_O_MGMT_BTN:
				if (this->goto_type == OPOS_CONDITIONAL_RETARGET) {
					ResetObjectToPlace();
					break;
				}
				if (index >= 0x100 && index <= 0x100 + to_underlying(Colours::Invalid)) {
					this->ModifyOrder(this->OrderGetSel(), MOF_COLOUR, index & 0xFF);
					break;
				}
				if (index >= 0x200 && index < 0x200 + to_underlying(OrderStopLocation::End)) {
					this->ModifyOrder(this->OrderGetSel(), MOF_STOP_LOCATION, index & 0xFF);
					break;
				}
				if (index >= 0x300 && index <= 0x300 + to_underlying(DiagDirection::Invalid)) {
					this->ModifyOrder(this->OrderGetSel(), MOF_RV_TRAVEL_DIR, index & 0xFF);
					break;
				}
				if (index >= 0x600 && index <= 0x602) {
					/* Service number selection moved from the former external dropdown. */
					if (!CanSetStationServiceNumber()) break;
					if (index != 0x601) {
						Command<Commands::SetOrderServiceNumber>::Post(STR_ERROR_CAN_T_MODIFY_THIS_ORDER, this->TargetKind(), this->TargetId(), VehicleOrderID(this->selected_order), uint8_t(index - 0x600), std::string{});
					} else {
						this->query_text_widget = WID_O_MGMT_BTN;
						this->service_number_query_index = this->selected_order;
						this->service_number_query_order = OrderAt(this->selected_order);
						this->service_number_query_list = this->Target()->index;
						ShowQueryString(GetString(STR_JUST_RAW_STRING, this->service_number_query_order->GetServiceNumber()), STR_TIMETABLE_SET_SERVICE_NUMBER, MAX_LENGTH_VEHICLE_NAME_CHARS, this, CS_ALPHANUMERAL, {QueryStringFlag::EnableDefault, QueryStringFlag::LengthIsInChars});
					}
					break;
				}
				if (index == RVDD_RV_WAIT || index == RVDD_RV_UNLOAD) {
					/* RoRo: toggle a road vehicle's own "wait to be transported" / "be unloaded here". The
					 * two are mutually exclusive - a vehicle cannot wait to be taken and be put down at the
					 * same station - so switching one on switches the other off. Clicking the one that is
					 * already set still turns it off again. */
					const Order *o = OrderAt(this->OrderGetSel());
					if (o == nullptr) break;
					const bool wait = (index == RVDD_RV_WAIT);
					const uint8_t bit = wait ? ORVTF_OWN_WAIT : ORVTF_OWN_UNLOAD;
					const uint8_t other = wait ? ORVTF_OWN_UNLOAD : ORVTF_OWN_WAIT;
					uint8_t flags = o->GetRVTransportFlags();
					if ((flags & bit) != 0) {
						flags &= ~bit;
					} else {
						flags = (uint8_t)((flags & ~other) | bit);
					}
					if (flags != o->GetRVTransportFlags()) this->ModifyOrder(this->OrderGetSel(), MOF_RV_TRANSPORT, flags);
					break;				}
				if (index == ERDD_RETURN_SAME || index == ERDD_RETURN_PICK) {
					const Order *order = OrderAt(this->OrderGetSel());
					if (order != nullptr && order->IsExternalTripOrder()) this->ApplyExternalReturnOption(*order, index == ERDD_RETURN_SAME);
					break;
				}
				switch (index) {
					case 0:
						this->OrderClick_Duplicate();
						break;

					case 1:
						this->OrderClick_Goto(OPOS_CONDITIONAL_RETARGET);
						break;

					case 0x400:
						if (!this->HasVehicle()) break;
						ShowSaveLoadDialog(AbstractFileType::Orderlist, SaveLoadOperation::Load, FiosOrderListInfo(this->GetVehicle(), this->OrderGetSel()));
						break;

					case 0x401:
						if (!this->HasVehicle()) break;
						ShowSaveLoadDialog(AbstractFileType::Orderlist, SaveLoadOperation::Load, FiosOrderListInfo(this->GetVehicle(), this->OrderGetSel(), true));
						break;

					case 0x500:
						{
							const Order *dec_order = OrderAt(this->OrderGetSel());
							if (dec_order == nullptr) break;
							this->ModifyOrder(this->OrderGetSel(), MOF_DECOUPLE, dec_order->GetDecouple() == ODF_DECOUPLE ? ODF_NOTHING : ODF_DECOUPLE);
						}
						break;

					default:
						NOT_REACHED();
				}
				break;
		}
	}

	void OnDragDrop(Point pt, WidgetID widget) override
	{
		switch (widget) {
			case WID_O_ORDER_LIST: {
				VehicleOrderID from_order = this->OrderGetSel();
				VehicleOrderID to_order = this->GetOrderFromPt(pt.y);

				if (!(from_order == to_order || from_order == INVALID_VEH_ORDER_ID || from_order > NumOrders() || to_order == INVALID_VEH_ORDER_ID || to_order > NumOrders()) &&
						this->PostMove(from_order, to_order, 1)) {
					this->selected_order = -1;
					this->UpdateButtonState();
				}
				if (this->drag_selected && from_order == to_order && from_order < this->NumOrders() &&
						EuclideanDistanceSquared(pt, this->drag_start_pt) <= 40 && (MicrosecondsRealtimeTicks() - this->drag_start_time_us) < 250000) {
					const Order *order = this->OrderAt(from_order);
					if (order != nullptr && order->IsType(OT_LABEL) && order->GetLabelSubType() == OLST_TEXT) {
						if (this->IsWidgetActiveInLayout(WID_O_TEXT_LABEL)) this->OnClick({}, WID_O_TEXT_LABEL, 1);
					}
				}
				break;
			}

			case WID_O_DELETE:
				this->OrderClick_Delete();
				break;

			case WID_O_STOP_SHARING:
				this->OrderClick_StopSharing();
				break;

			case WID_O_EXIT_EXECUTE:
				if (this->HasVehicle() && this->vehicle->IsExecutingSchedule()) {
					Command<Commands::ExitExecuteSchedule>::Post(STR_ERROR_CAN_T_EXIT_EXECUTE_SCHEDULE, this->vehicle->tile, this->vehicle->index);
				}
				break;
		}

		ResetObjectToPlace();

		if (this->order_over != INVALID_VEH_ORDER_ID) {
			/* End of drag-and-drop, hide dragged order destination highlight. */
			this->order_over = INVALID_VEH_ORDER_ID;
			this->SetWidgetDirty(WID_O_ORDER_LIST);
		}
	}

	EventState OnHotkey(int hotkey) override
	{
		if (!IsLocalTarget()) return EventState::NotHandled;

		switch (hotkey) {
			case OHK_SKIP:           this->OrderClick_Skip(); break;
			case OHK_DELETE:         this->OrderClick_Delete(); break;
			case OHK_GOTO:           this->OrderClick_Goto(OPOS_GOTO); break;
			case OHK_NONSTOP:        this->OrderClick_Nonstop(-1); break;
			case OHK_VIA:            this->OrderClick_Nonstop(-2); break;
			case OHK_FULLLOAD:       this->OrderClick_FullLoad(OrderLoadType::FullLoadAny, true); break;
			case OHK_UNLOAD: {       const Order *order = OrderAt(this->OrderGetSel());
						this->OrderClick_Unload(order != nullptr && order->IsExternalTripOrder() ? OrderUnloadType::NoUnload : OrderUnloadType::Unload, true); break; }
			case OHK_NEAREST_DEPOT:  this->OrderClick_NearestDepot(); break;
			case OHK_ALWAYS_SERVICE: this->OrderClick_Service(-1); break;
			case OHK_TRANSFER:       this->OrderClick_Unload(OrderUnloadType::Transfer, true); break;
			case OHK_NO_UNLOAD:      this->OrderClick_Unload(OrderUnloadType::NoUnload, true); break;
			case OHK_NO_LOAD:        this->OrderClick_FullLoad(OrderLoadType::NoLoad, true); break;
			case OHK_REFIT:          this->OrderClick_RefitHotkey(); break;
			case OHK_DUPLICATE:      this->OrderClick_DuplicateHotkey(); break;
			case OHK_RETARGET_JUMP:  this->OrderClick_RetargetJumpHotkey(); break;
			case OHK_CLOSE:          this->Close(); break;
			default: return EventState::NotHandled;
		}
		return EventState::Handled;
	}

	void OnPlaceObject([[maybe_unused]] Point pt, TileIndex tile) override
	{
		if (this->goto_type == OPOS_EXTERNAL_RETURN) {
			if (!this->ExternalPickValid()) { ResetObjectToPlace(); return; }
			if (this->OrderAt(this->external_pick_index)->IsExternalFlightOrder()) {
				const Station *airport = IsAirportTile(tile) ? Station::GetByTile(tile) : nullptr;
				if (airport == nullptr || !IsInfraUsageAllowed(VehicleType::Aircraft, this->TargetOwner(), airport->owner) ||
						(this->HasVehicle() && !CanVehicleUseStation(this->vehicle, airport))) {
					ShowErrorMessage(GetEncodedString(STR_ERROR_CAN_T_MODIFY_THIS_ORDER), GetEncodedString(STR_EXTERNAL_FLIGHT_RETURN_PICK_INVALID), WarningLevel::Info);
					return;
				}
				if (this->ModifyOrder(this->external_pick_index, MOF_EXTERNAL_RETURN_DEPOT, airport->index.base())) ResetObjectToPlace();
				return;
			}
			if (!IsExternalReturnHighlighted(tile)) {
				ShowErrorMessage(GetEncodedString(STR_ERROR_CAN_T_MODIFY_THIS_ORDER), GetEncodedString(STR_EXTERNAL_RETURN_PICK_INVALID), WarningLevel::Info);
				return;
			}
			if (this->ModifyOrder(this->external_pick_index, MOF_EXTERNAL_RETURN_DEPOT, GetDepotIndex(tile).base())) ResetObjectToPlace();
			return;
		}
		if (this->goto_type == OPOS_GOTO) {
			const TileIndex hit = GetRailBridgeDeckBelowCursor();
			if (hit != INVALID_TILE && GetBridgeWaypoint(hit) != nullptr) {
				const Order order = this->HasVehicle() ? GetOrderCmdFromTile(this->vehicle, hit, true) : GetOrderCmdFromTileStandalone(hit, true);
				if (order.IsType(OT_GOTO_WAYPOINT) && this->InsertNewOrder(order) && !_settings_client.gui.quick_goto) ResetObjectToPlace();
				return;
			}
			/* The bridge ends select their nearest station. A middle station can
			 * be completely hidden by another station at ground level. */
			if ((!this->HasVehicle() || this->vehicle->type == VehicleType::Train) && IsRailStationTile(tile)) {
				const Station *deck = GetBridgePlatform(tile);
				if (deck != nullptr && GetBridgePlatformByRamp(GetNorthernBridgeEnd(tile)) != deck &&
						GetBridgePlatformByRamp(GetSouthernBridgeEnd(tile)) != deck) {
					const Order upper = this->HasVehicle() ? GetOrderCmdFromTile(this->vehicle, tile, true) : GetOrderCmdFromTileStandalone(tile, true);
					const Order lower = this->HasVehicle() ? GetOrderCmdFromTile(this->vehicle, tile) : GetOrderCmdFromTileStandalone(tile);
					if (upper.IsType(OT_GOTO_STATION) && upper.GetDestination() == deck->index) {
						if (lower.IsType(OT_GOTO_STATION)) {
							DropDownList choices;
							for (const Order *choice : {&upper, &lower}) {
								const StationID id = choice->GetDestination().ToStationID();
								choices.push_back(MakeDropDownListStringItem(GetString(STR_STATION_NAME, id), -2 - static_cast<int>(id.base())));
							}
							this->stacked_order_tile = tile;
							ShowDropDownList(this, std::move(choices), -1, WID_O_GOTO);
						} else if (this->InsertNewOrder(upper) && !_settings_client.gui.quick_goto) {
							ResetObjectToPlace();
						}
						return;
					}
				}
			}
			const Order cmd = this->HasVehicle() ? GetOrderCmdFromTile(this->vehicle, tile) : GetOrderCmdFromTileStandalone(tile);
			if (cmd.IsType(OT_NOTHING)) return;

			if (this->InsertNewOrder(cmd)) {
				/* With quick goto the Go To button stays active */
				if (!_settings_client.gui.quick_goto) ResetObjectToPlace();
			}
		} else if (this->goto_type == OPOS_COND_VIA || this->goto_type == OPOS_COND_STATION) {
			if (IsTileType(tile, TileType::Station) || IsTileType(tile, TileType::Industry)) {
				const Station *st = nullptr;

				if (IsTileType(tile, TileType::Station)) {
					st = Station::GetByTile(tile);
				} else {
					const Industry *in = Industry::GetByTile(tile);
					st = in->neutral_station;
				}
				if (st != nullptr && (this->HasVehicle() ? IsInfraUsageAllowed(this->vehicle->type, this->vehicle->owner, st->owner) : true)) {
					if (this->ModifyOrder(this->OrderGetSel(), (this->goto_type == OPOS_COND_VIA ? MOF_COND_VALUE_3 : MOF_COND_STATION_ID), st->index.base())) {
						ResetObjectToPlace();
					}
				}
			}
		} else if (this->goto_type == OPOS_COUPLE_STATION || this->goto_type == OPOS_WAIT_COUPLE_STATION) {
			const Station *st = nullptr;

			if (_underground_rail_view && GetTileMaxZ(tile) > _rail_slice_level) {
				/* In the cut view the surface tile says nothing about the buried station. */
				auto it = FindBuriedTile(GetUndergroundGround(_rail_slice_level, tile).second, tile);
				if (it != _buried_tracks.end() && it->second.facility != UINT16_MAX) {
					const StationID id{it->second.facility};
					if (Station::IsValidID(id)) st = Station::Get(id);
				}
			} else {
				/* A platform on a bridge deck is not a station tile, so look it up before the tile. */
				st = GetBridgePlatform(tile);
				if (st == nullptr) st = GetBridgePlatformByRamp(tile);
				if (st == nullptr && IsTileType(tile, TileType::Station)) {
					/* Waypoints and buoys are station tiles but not stations: resolving them with
					 * Station::GetByTile would pick whatever station has the same index. */
					if (!IsRailWaypointTile(tile) && !IsRoadWaypointTile(tile) && !IsBuoyTile(tile)) st = Station::GetByTile(tile);
				} else if (st == nullptr && IsTileType(tile, TileType::Industry)) {
					const Industry *in = Industry::GetByTile(tile);
					st = in->neutral_station;
				}
			}
			/* A train can only travel to, or couple at, a station it can actually reach on rails. */
			if (st != nullptr && st->train_station.tile != INVALID_TILE && (this->HasVehicle() ? IsInfraUsageAllowed(this->vehicle->type, this->vehicle->owner, st->owner) : true)) {
				/* Encoded as station ID + 1; 0 clears the entry. */
				const ModifyOrderFlags mof = this->goto_type == OPOS_WAIT_COUPLE_STATION ? MOF_WAIT_COUPLE_STATION : MOF_COUPLE_STATION;
				if (this->ModifyOrder(this->OrderGetSel(), mof, st->index.base() + 1)) {
					ResetObjectToPlace();
				}
			}
		} else if (this->goto_type == OPOS_DEPARTURE_VIA) {
			if (IsTileType(tile, TileType::Station) || IsTileType(tile, TileType::Industry)) {
				const BaseStation *st = nullptr;

				if (IsTileType(tile, TileType::Station)) {
					st = BaseStation::GetByTile(tile);
				} else {
					const Industry *in = Industry::GetByTile(tile);
					st = in->neutral_station;
				}
				if (st != nullptr && (this->HasVehicle() ? IsInfraUsageAllowed(this->vehicle->type, this->vehicle->owner, st->owner) : true)) {
					Order order;
					order.MakeLabel(OLST_DEPARTURES_VIA);
					order.SetDestination(st->index);

					if (this->InsertNewOrder(order)) {
						ResetObjectToPlace();
					}
				}
			}
		}
	}

	bool OnVehicleSelect(const Vehicle *v) override
	{
		if (!this->HasVehicle()) {
			/* A standalone schedule has no vehicle to share with; importing a vehicle's
			 * orders inserts a copy at the selected position instead. */
			if (this->goto_type != OPOS_GOTO && this->goto_type != OPOS_INSERT_FROM_VEHICLE) return false;
			if (Command<Commands::InsertOrdersFromVeh>::Post(STR_ERROR_CAN_T_COPY_ORDER_LIST, CommandCallback::InsertOrdersFromVehicle, this->CmdTile(), OrderTargetType::OrderList, this->list_id.base(), v->index, this->OrderGetSel())) {
				this->selected_order = -1;
				ResetObjectToPlace();
			}
			return true;
		}
		if (this->goto_type == OPOS_INSERT_FROM_VEHICLE) {
			if (Command<Commands::InsertOrdersFromVeh>::Post(STR_ERROR_CAN_T_COPY_ORDER_LIST, CommandCallback::InsertOrdersFromVehicle, this->vehicle->tile, OrderTargetType::Vehicle, this->vehicle->index.base(), v->index, this->OrderGetSel())) {
				this->selected_order = -1;
				ResetObjectToPlace();
			}
			return true;
		}

		/* v is vehicle getting orders. Only copy/clone orders if vehicle doesn't have any orders yet.
		 * We disallow copying orders of other vehicles if we already have at least one order entry
		 * ourself as it easily copies orders of vehicles within a station when we mean the station.
		 * Obviously if you press CTRL on a non-empty orders vehicle you know what you are doing
		 * TODO: give a warning message */
		bool share_order = _ctrl_pressed || this->goto_type == OPOS_SHARE;
		if (NumOrders() != 0 && !share_order) return false;

		if (Command<Commands::CloneOrder>::Post(share_order ? STR_ERROR_CAN_T_SHARE_ORDER_LIST : STR_ERROR_CAN_T_COPY_ORDER_LIST,
				this->vehicle->tile, share_order ? CO_SHARE_PRIMARY : CO_COPY_PRIMARY, this->vehicle->index, v->index)) {
			this->selected_order = -1;
			ResetObjectToPlace();
		}
		return true;
	}

	/**
	 * Clones an order list from a vehicle list.  If this doesn't make sense (because not all vehicles in the list have the same orders), then it displays an error.
	 * @param begin Begin iterator of the vehicle list.
	 * @param end End iterator of the vehicle list.
	 * @return This always returns true, which indicates that the contextual action handled the mouse click.
	 *         Note that it's correct behaviour to always handle the click even though an error is displayed,
	 *         because users aren't going to expect the default action to be performed just because they overlooked that cloning doesn't make sense.
	 */
	bool OnVehicleSelect(VehicleList::const_iterator begin, VehicleList::const_iterator end) override
	{
		const bool standalone = !this->HasVehicle();
		if (standalone && this->goto_type != OPOS_GOTO && this->goto_type != OPOS_INSERT_FROM_VEHICLE) return false;

		const bool insert = this->goto_type == OPOS_INSERT_FROM_VEHICLE;
		const bool share_order = !standalone && (_ctrl_pressed || this->goto_type == OPOS_SHARE);
		if (!standalone && NumOrders() != 0 && !share_order && !insert) return false;

		if (!share_order) {
			/* If CTRL is not pressed: If all the vehicles in this list have the same orders, then copy orders */
			const bool compare_primary = !standalone && !insert;
			if (AllEqual(begin, end, [compare_primary](const Vehicle *v1, const Vehicle *v2) {
				return VehiclesHaveSameOrderList(v1, v2, compare_primary);
			})) {
				OnVehicleSelect(*begin);
			} else {
				ShowErrorMessage(GetEncodedString(STR_ERROR_CAN_T_COPY_ORDER_LIST), GetEncodedString(STR_ERROR_CAN_T_COPY_ORDER_VEHICLE_LIST), WarningLevel::Info);
			}
		} else {
			/* If CTRL is pressed: If all the vehicles in this list share orders, then copy orders */
			if (AllEqual(begin, end, [this](const Vehicle *v1, const Vehicle *v2) {
				if (this->goto_type == OPOS_INSERT_FROM_VEHICLE) return v1->FirstShared() == v2->FirstShared();
				const OrderList *orders = v1->GetPrimaryOrderList();
				return orders != nullptr && orders == v2->GetPrimaryOrderList();
			})) {
				OnVehicleSelect(*begin);
			} else {
				ShowErrorMessage(GetEncodedString(STR_ERROR_CAN_T_SHARE_ORDER_LIST), GetEncodedString(STR_ERROR_CAN_T_SHARE_ORDER_VEHICLE_LIST), WarningLevel::Info);
			}
		}

		return true;
	}

	void OnPlaceObjectAbort() override
	{
		if (this->goto_type == OPOS_EXTERNAL_RETURN) ClearExternalReturnHighlight();
		this->goto_type = OPOS_NONE;
		this->SetWidgetDirty(WID_O_GOTO);
		this->SetWidgetDirty(WID_O_COND_AUX_VIA);
		this->SetWidgetDirty(WID_O_COND_AUX_STATION);
		this->SetWidgetDirty(WID_O_MGMT_BTN);
		this->SetWidgetDirty(WID_O_COUPLE_STATION);
		this->SetWidgetDirty(WID_O_WAIT_COUPLE_STATION);

		/* Remove drag highlighting if it exists. */
		if (this->order_over != INVALID_VEH_ORDER_ID) {
			this->order_over = INVALID_VEH_ORDER_ID;
			this->SetWidgetDirty(WID_O_ORDER_LIST);
		}
	}

	void OnMouseDrag(Point pt, WidgetID widget) override
	{
		if (this->selected_order != -1 && widget == WID_O_ORDER_LIST) {
			/* An order is dragged.. */
			VehicleOrderID from_order = this->OrderGetSel();
			VehicleOrderID to_order = this->GetOrderFromPt(pt.y);
			uint num_orders = NumOrders();

			if (from_order != INVALID_VEH_ORDER_ID && from_order <= num_orders) {
				if (to_order != INVALID_VEH_ORDER_ID && to_order <= num_orders) { // ..over an existing order.
					this->order_over = to_order;
					this->SetWidgetDirty(widget);
				} else if (from_order != to_order && this->order_over != INVALID_VEH_ORDER_ID) { // ..outside of the order list.
					this->order_over = INVALID_VEH_ORDER_ID;
					this->SetWidgetDirty(widget);
				}
			}
		}
	}

	void OnResize() override
	{
		/* Update the scroll bar */
		this->vscroll->SetCapacityFromWidget(this, WID_O_ORDER_LIST, WidgetDimensions::scaled.framerect.Vertical());
		if (this->decouple_scroll != nullptr && this->current_decouple_plane != SZSP_NONE) {
			this->decouple_scroll->SetCapacity(this->GetWidget<NWidgetBase>(WID_O_DECOUPLE_PREVIEW)->current_x - WidgetDimensions::scaled.framerect.Horizontal());
		}
	}

	bool OnTooltip(Point pt, WidgetID widget, TooltipCloseCondition close_cond) override
	{
		if (const Order *order=OrderAt(this->OrderGetSel());order!=nullptr&&order->IsExternalTripOrder()&&widget==WID_O_MGMT_BTN) {
			GuiShowTooltips(this,GetEncodedString(STR_EXTERNAL_TRIP_SETTINGS_HELP),close_cond);return true;
		}

		switch (widget) {
			case WID_O_SHARED_ORDER_LIST: {
				if (IsLocalTarget()) {
					GuiShowTooltips(this, GetEncodedString(STR_ORDERS_VEH_WITH_SHARED_ORDERS_LIST_TOOLTIP_EXTRA, STR_ORDERS_VEH_WITH_SHARED_ORDERS_LIST_TOOLTIP), close_cond);
					return true;
				}
				return false;
			}

			case WID_O_COND_SLOT:
			case WID_O_COND_SLOT_GROUP:
			case WID_O_COND_COUNTER:
			case WID_O_COUPLE_SLOT:
			case WID_O_CHANGE_COUNTER:
				GuiShowTooltips(this, TraceRestrictPrepareSlotCounterSelectTooltip(this->GetWidget<NWidgetCore>(widget)->GetToolTip(), this->RefType()), close_cond);
				return true;

			case WID_O_ORDERS_FIRST:
			case WID_O_ORDERS_SECOND:
				GuiShowTooltips(this, GetEncodedString(STR_TRACE_RESTRICT_OTHER_COMPANY_TOOLTIP_EXTRA, STR_TRACE_RESTRICT_RECENTLY_USED_TOOLTIP_EXTRA,
						this->GetWidget<NWidgetCore>(widget)->GetToolTip()), close_cond);
				return true;

			case WID_O_SLOT: {
				const Order *order = OrderAt(this->OrderGetSel());
				if (order != nullptr && order->IsExecuteScheduleOrder()) return false;
				GuiShowTooltips(this, TraceRestrictPrepareSlotCounterSelectTooltip(this->GetWidget<NWidgetCore>(widget)->GetToolTip(), this->RefType()), close_cond);
				return true;
			}

			default:
				return false;
		}
	}

	const Vehicle *GetVehicle()
	{
		return this->vehicle;
	}

	void ScrollTowardsOrder(VehicleOrderID order_pos)
	{
		this->vscroll->SetCount(NumOrders() + 1);
		this->vscroll->ScrollTowards(order_pos);
		this->SetDirty();
	}

	static inline HotkeyList hotkeys{"order", {
		Hotkey('D', "skip", OHK_SKIP),
		Hotkey('F', "delete", OHK_DELETE),
		Hotkey('G', "goto", OHK_GOTO),
		Hotkey('H', "nonstop", OHK_NONSTOP),
		Hotkey(0, "via", OHK_VIA),
		Hotkey('J', "fullload", OHK_FULLLOAD),
		Hotkey('K', "unload", OHK_UNLOAD),
		Hotkey(0, "nearest_depot", OHK_NEAREST_DEPOT),
		Hotkey(0, "always_service", OHK_ALWAYS_SERVICE),
		Hotkey(0, "transfer", OHK_TRANSFER),
		Hotkey(0, "no_unload", OHK_NO_UNLOAD),
		Hotkey(0, "no_load", OHK_NO_LOAD),
		Hotkey(0, "refit", OHK_REFIT),
		Hotkey(0, "duplicate", OHK_DUPLICATE),
		Hotkey(0, "retarget_jump", OHK_RETARGET_JUMP),
		Hotkey(0, "close", OHK_CLOSE),
	}};
};

/** Nested widget definition for the decouple schedule picker popup. */
static constexpr NWidgetPart _nested_decouple_schedule_picker_widgets[] = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_DSP_CAPTION), SetStringTip(STR_ORDER_PICK_SCHEDULE_CAPTION, STR_NULL),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),

	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_EDITBOX, Colours::Grey, WID_DSP_FILTER), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_LIST_FILTER_OSKTITLE, STR_LIST_FILTER_TOOLTIP),
	EndContainer(),

	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey),
			NWidget(WWT_INSET, Colours::Grey, WID_DSP_LIST), SetFill(1, 1), SetPadding(2, 1, 2, 2), SetResize(1, 1), SetScrollbar(WID_DSP_SCROLL), SetToolTip(STR_ORDER_PICK_SCHEDULE_LIST_TOOLTIP),
			EndContainer(),
		EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_DSP_SCROLL),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_DSP_COLLAPSE_ALL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_GROUP_COLLAPSE_ALL, STR_GROUP_COLLAPSE_ALL),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_DSP_EXPAND_ALL), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_GROUP_EXPAND_ALL, STR_GROUP_EXPAND_ALL),
	EndContainer(),
};

static WindowDesc _decouple_schedule_picker_desc(__FILE__, __LINE__,
	WindowPosition::Manual, "decouple_schedule_picker", 320, 220,
	WindowClass::DecoupleSchedulePicker, WindowClass::None,
	WindowDefaultFlag::Construction,
	_nested_decouple_schedule_picker_widgets
);

/**
 * Window to pick the schedule a decoupled train part adopts after decoupling.
 * Lists the same player-created, visible order lists the old attached dropdown
 * offered, in its own popup window.
 */
struct DecoupleSchedulePickerWindow : Window {
	OrdersWindow *orders_window = nullptr;  ///< Orders window the picked schedule is applied to; may be closed while the picker is open.
	bool first = true;                      ///< True when picking for the first part of the train.
	OrderDecoupleOrdersFlags orders_type = ODOF_EXECUTE_SCHEDULE; ///< Decouple orders type the picked schedule applies to.
	Owner owner = OWNER_NONE;               ///< Owner the schedule must be visible to.
	const SchedulePickerMode mode;          ///< Fixed for the lifetime of this picker, including filtering.
	std::vector<SchedulePickerRow> list;
	std::set<OrderListID> collapsed{};
	StringFilter string_filter;             ///< Filter for schedule names.
	QueryString filter_editbox;             ///< Filter editbox.
	Scrollbar *vscroll = nullptr;           ///< Vertical scrollbar of the list of order lists.

	DecoupleSchedulePickerWindow(OrdersWindow *orders_window, bool first, OrderDecoupleOrdersFlags type, Owner owner, SchedulePickerMode mode)
		: Window(_decouple_schedule_picker_desc), orders_window(orders_window), first(first), orders_type(type), owner(owner), mode(mode),
		filter_editbox(64 * MAX_CHAR_LENGTH, 64)
	{
		this->invalidation_policy = WindowInvalidationPolicy::QueueSingle;
		this->CreateNestedTree();
		this->vscroll = this->GetScrollbar(WID_DSP_SCROLL);
		this->FinishInitNested(orders_window != nullptr ? (WindowNumber)(uint32_t)orders_window->window_number : (WindowNumber)0);

		this->querystrings[WID_DSP_FILTER] = &this->filter_editbox;
		this->filter_editbox.cancel_button = QueryString::ACTION_CLEAR;

		this->RebuildList();
	}

	Point OnInitialPosition(int16_t sm_width, int16_t sm_height, int window_number) override
	{
		/* Open near the cursor. Prefer below-right; flip when that would go off screen. View is clamped
		 * between the main toolbar and the status bar. */
		int scr_top = GetMainViewTop();
		int scr_bot = GetMainViewBottom();

		Point pt;
		pt.x = SoftClamp(_cursor.pos.x - (sm_width >> 1), 0, _screen.width - sm_width);
		pt.y = _cursor.pos.y + 12;
		if (pt.y + sm_height > scr_bot) pt.y = std::max(_cursor.pos.y - sm_height - 12, scr_top);
		return pt;
	}

	void RebuildList()
	{
		const bool filtering = !this->string_filter.IsEmpty();
		std::set<OrderListID> matches;
		if (filtering) {
			for (const auto &row : GetSchedulePickerRows(this->owner, this->mode)) {
				if (row.IsHeading()) continue;
				const OrderList *ol = OrderList::Get(row.id);
				this->string_filter.ResetState();
				this->string_filter.AddLine(GetOrderListDisplayName(ol));
				if (!this->string_filter.GetState()) continue;
				/* Retain the ancestor chain of each matching public or private plan. */
				while (ol != nullptr && matches.insert(ol->index).second) {
					ol = OrderList::GetIfValid(ol->GetScheduleGroup());
				}
			}
		}
		this->list = GetSchedulePickerRows(this->owner, this->mode, filtering ? &matches : nullptr, filtering ? nullptr : &this->collapsed);
		this->SetWidgetDisabledState(WID_DSP_COLLAPSE_ALL, filtering || std::ranges::none_of(this->list, [](const auto &row) { return row.depth > 0; }));
		this->SetWidgetDisabledState(WID_DSP_EXPAND_ALL, filtering || std::ranges::none_of(this->list, [&](const auto &row) { return this->collapsed.contains(row.id); }));
		this->vscroll->SetCount((uint)this->list.size());
		this->SetDirty();
	}

	void UpdateWidgetSize(WidgetID widget, [[maybe_unused]] Dimension &size, [[maybe_unused]] const Dimension &padding, Dimension &fill, Dimension &resize) override
	{
		switch (widget) {
			case WID_DSP_LIST:
				resize.height = std::max<uint>(GetCharacterHeight(FontSize::Normal), GetSpriteSize(SPR_COMPANY_ICON).height) + WidgetDimensions::scaled.dropdowntext.Vertical();
				size.height = 5 * resize.height + WidgetDimensions::scaled.framerect.Vertical();
				break;
		}
	}

	/** Frame the visible part of each top-level group, keeping the normal row height and hit area. */
	Rect DrawGroupRow(const Rect &r, int i, bool group, bool rtl) const
	{
		const auto &row = this->list[i];
		const bool first = row.depth == 0 || i == this->vscroll->GetPosition();
		const bool last = i + 1 == this->vscroll->GetCount() || !this->vscroll->IsVisible(i + 1) || this->list[i + 1].depth == 0;
		const int edge = ScaleGUITrad(1);
		const Rect frame = r.Shrink(edge, first ? edge : 0, edge, last ? edge : 0);
		const Rect inside = frame.Shrink(edge, first ? edge : 0, edge, last ? edge : 0);
		const PixelColour light = GetColourGradient(Colours::Grey, Shade::Lightest);
		const PixelColour dark = GetColourGradient(Colours::Grey, Shade::Dark);
		GfxFillRect(frame.WithWidth(edge, false), light);
		GfxFillRect(frame.WithWidth(edge, true), dark);
		if (first) GfxFillRect(frame.WithHeight(edge), light);
		if (last) GfxFillRect(frame.WithHeight(edge, true), dark);

		GfxFillRect(inside, group ? GREY_SCALE(7) : GREY_SCALE(9));
		if (group) {
			GfxFillRect(inside.WithWidth(ScaleGUITrad(3), rtl), GetColourGradient(_company_colours[row.company], Shade::Normal));
		} else if (!last) {
			const Rect line = inside.Shrink(ScaleGUITrad(6), 0);
			GfxFillRect(line.WithHeight(1, true), dark);
		}
		return inside.Indent(ScaleGUITrad(2), rtl);
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		switch (widget) {
			case WID_DSP_LIST: {
				Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
				if (this->list.empty()) {
					DrawString(ir, STR_STATION_LIST_NONE);
					return;
				}
				const bool rtl = _current_text_dir == TD_RTL;
				const int height = this->resize.step_height;
				const Dimension icon = GetSpriteSize(SPR_COMPANY_ICON);
				int y = ir.top;
				for (int i = this->vscroll->GetPosition(); this->vscroll->IsVisible(i) && i < this->vscroll->GetCount(); ++i, y += height) {
					const auto &row = this->list[i];
					if (!Company::IsValidID(row.company)) continue;
					Rect text = ir.WithY(y, y + height - 1);
					const int text_y = CentreBounds(text.top, text.bottom, GetCharacterHeight(FontSize::Normal));
					TextColour colour = TextColour::Black;
					std::string name;
					if (row.IsHeading()) {
						DrawCompanyIcon(row.company, text.WithWidth(icon.width, rtl).left, CentreBounds(text.top, text.bottom, icon.height));
						name = GetString(STR_COMPANY_NAME_COMPANY_NUM, row.company, row.company);
					} else {
						const OrderList *ol = OrderList::GetIfValid(row.id);
						if (ol == nullptr) continue;
						const bool group = ol->IsScheduleGroup();
						if (group || row.depth > 0) {
							text = this->DrawGroupRow(text, i, group, rtl);
						} else if (i > this->vscroll->GetPosition()) {
							/* Ungrouped and recently used plans keep their flat list layout. */
							DropDownListDividerItem(-1).Draw(text.WithY(y - 1, y), {}, false, -1, Colours::Grey);
						}
						/* A plan shares its parent group's text column. Only nested groups add an indent. */
						const uint depth = !group && row.depth > 0 ? row.depth - 1 : row.depth;
						text = text.Indent(std::min<uint>(depth * WidgetDimensions::scaled.hsep_indent, ir.Width() / 2), rtl);
						if (group) {
							colour = TextColour::White;
							const Rect arrow = text.WithWidth(icon.width, rtl);
							const bool collapsed = this->collapsed.contains(row.id) && this->string_filter.IsEmpty();
							DrawString(arrow.left, arrow.right, text_y, GetScheduleGroupArrow(collapsed), colour, AlignmentH::Centre);
						}
						name = GetOrderListDisplayName(ol);
					}
					text = text.Indent(icon.width + WidgetDimensions::scaled.hsep_normal, rtl);
					DrawString(text.left, text.right, text_y, name, colour);
				}
				break;
			}
		}
	}

	void OnResize() override
	{
		this->vscroll->SetCapacityFromWidget(this, WID_DSP_LIST, WidgetDimensions::scaled.framerect.Vertical());
	}

	void OnClick(Point pt, WidgetID widget, int) override
	{
		switch (widget) {
			case WID_DSP_COLLAPSE_ALL:
			case WID_DSP_EXPAND_ALL:
				this->collapsed.clear();
				if (widget == WID_DSP_COLLAPSE_ALL) this->collapsed = GetVisibleScheduleGroups(this->owner);
				this->RebuildList();
				break;
			case WID_DSP_LIST: {
				int row = this->vscroll->GetScrolledRowFromWidget(pt.y, this, WID_DSP_LIST, WidgetDimensions::scaled.framerect.top);
				if (row < 0 || (size_t)row >= this->list.size() || this->list[row].IsHeading()) break;
				OrderListID id = this->list[row].id;
				const OrderList *ol = OrderList::GetIfValid(id);
				if (ol == nullptr || ol->GetCompany() != this->list[row].company) break;
				if (ol->IsScheduleGroup()) {
					if (!this->string_filter.IsEmpty()) break;
					if (!this->collapsed.erase(id)) this->collapsed.insert(id);
					this->RebuildList();
					break;
				}
				if (!ol->IsVisibleToCompany(this->owner)) break;
				if (this->orders_window != nullptr) this->orders_window->DecoupleSchedulePicked(this->first, this->orders_type, id);
				this->Close();
				break;
			}
		}
	}

	void OnEditboxChanged(WidgetID widget) override
	{
		if (widget != WID_DSP_FILTER) return;
		this->string_filter.SetFilterTerm(this->filter_editbox.text.GetText());
		this->RebuildList();
	}

	void OnInvalidateData(int, bool gui_scope) override
	{
		if (gui_scope) this->RebuildList();
	}
};

/**
 * Open the decouple schedule picker window for one part of a decoupled train.
 * @param w the orders window the picker belongs to
 * @param first true for the first part of the train, false for the second
 * @param type the decouple orders type the picked schedule applies to
 * @param mode The company or history scope captured when selecting the action.
 */
void ShowDecoupleSchedulePicker(OrdersWindow &w, bool first, OrderDecoupleOrdersFlags type, SchedulePickerMode mode)
{
	/* An empty history is valid. Do not search all orders or fall back to a different scope. */
	if (mode != SchedulePickerMode::Recent) {
		bool any = false;
		for (const OrderList *ol : OrderList::Iterate()) {
			if ((ol->GetCompany() == w.TargetOwner()) != (mode == SchedulePickerMode::Own)) continue;
			if (!ol->IsVisibleToCompany(w.TargetOwner())) continue;
			any = true;
			break;
		}
		if (!any) {
			ShowErrorMessage(GetEncodedString(STR_ERROR_NO_SCHEDULE_AVAILABLE), {}, WarningLevel::Warning);
			return;
		}
	}

	CloseWindowById(WindowClass::DecoupleSchedulePicker, w.window_number, false);
	new DecoupleSchedulePickerWindow(&w, first, type, w.TargetOwner(), mode);
}

/** Refresh the schedule manager and the order windows of vehicles sharing this home list. */
void InvalidatePrimaryOrderSharingWindows(OrderListID home)
{
	if (home == OrderListID::Invalid()) return;
	for (Window *w : Window::Iterate()) {
		/* A nested call or return changes the active train lists even when the home list stays the same. */
		if (w->window_class == WindowClass::OrderList) {
			w->SetDirty();
			continue;
		}
		if (w->window_class != WindowClass::VehicleOrders) continue;
		const Vehicle *v = Vehicle::GetIfValid(VehicleID(w->window_number));
		if (v == nullptr) continue;
		const OrderList *orders = v->GetPrimaryOrderList();
		if (orders != nullptr && orders->index == home) w->InvalidateData(VIWD_MODIFY_ORDERS, false);
	}
}

void InvalidateOrderListWindowOnOrderMove(VehicleID veh, VehicleOrderID from, VehicleOrderID to, uint16_t count)
{
	OrdersWindow *w = dynamic_cast<OrdersWindow *>(FindWindowById(WindowClass::VehicleOrders, veh));
	if (w != nullptr) {
		w->InvalidateData(VIWD_MODIFY_ORDERS, false);
		w->OnOrderMove(from, to, count);
	}
}

/** Nested widget definition for "your" train orders. */
static constexpr std::initializer_list<NWidgetPart> _nested_orders_train_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_O_CAPTION),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_PLAN_FARE), SetStringTip(STR_FARE_PLAN_BUTTON),
		NWidget(WWT_PUSHBTN, Colours::Grey, WID_O_TIMETABLE_VIEW), SetMinimalSize(61, 14), SetToolTip(STR_ORDERS_TIMETABLE_VIEW_TOOLTIP),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_OCCUPANCY_TOGGLE), SetMinimalSize(36, 12), SetStringTip(STR_ORDERS_OCCUPANCY_BUTTON, STR_ORDERS_OCCUPANCY_BUTTON_TOOLTIP),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_O_ORDER_LIST), SetMinimalSize(372, 62), SetToolTip(STR_ORDERS_LIST_TOOLTIP), SetResize(1, 1), SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_OCCUPANCY),
			NWidget(WWT_PANEL, Colours::Grey, WID_O_OCCUPANCY_LIST), SetMinimalSize(50, 0), SetFill(0, 1), SetToolTip(STR_ORDERS_OCCUPANCY_LIST_TOOLTIP),
															SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_O_SCROLLBAR),
	EndContainer(),


	/* First button row. */
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_TOP_ROW_GROUNDVEHICLE),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_NON_STOP), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_NON_STOP, STR_ORDER_TOOLTIP_NON_STOP), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_TOP_LEFT),
					NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_FULL_LOAD), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_TOGGLE_FULL_LOAD, STR_ORDER_TOOLTIP_FULL_LOAD), SetResize(1, 0),
					NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_REFIT), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_REFIT, STR_ORDER_REFIT_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_REVERSE), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_REVERSE, STR_ORDER_REVERSE_TOOLTIP), SetResize(1, 0),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_TOP_MIDDLE),
					NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_UNLOAD), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_TOGGLE_UNLOAD, STR_ORDER_TOOLTIP_UNLOAD), SetResize(1, 0),
					NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_DEPOT_ACTION), SetMinimalSize(93, 12), SetFill(1, 0),
															SetResize(1, 0),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_WAYPOINT_STOP), SetMinimalSize(93, 12), SetFill(1, 0),
						SetStringTip(STR_ORDER_WAYPOINT_STOP_BUTTON, STR_ORDER_WAYPOINT_STOP_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(93, 12), SetFill(1, 0), SetResize(1, 0), EndContainer(),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_TOP_RIGHT),
					NWidget(WWT_PANEL, Colours::Grey), SetMinimalSize(93, 12), SetFill(1, 0), SetResize(1, 0), EndContainer(),
					NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_REFIT_DROPDOWN), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_REFIT_AUTO, STR_ORDER_REFIT_AUTO_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_AUTO_REFIT_STATE), SetMinimalSize(93, 12), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_STOP_REFIT_NONE, STR_ORDER_STOP_REFIT_HELP),
				EndContainer(),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_VARIABLE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_VARIABLE_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_AUX_CARGO), SetMinimalSize(124, 12), SetFill(1, 0),
													SetToolTip(STR_ORDER_CONDITIONAL_CARGO_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_TIME_DATE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_TIME_DATE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_TIMETABLE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_TIMETABLE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_COUNTER), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_COUNTER_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SCHED_SELECT), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SCHED_SELECT_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_COUPLE_TARGET_KIND), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_COUPLE_TARGET_KIND_TOOLTIP), SetResize(1, 0),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX3),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_COND_AUX_STATION), SetMinimalSize(72, 12),
													SetStringTip(STR_ORDER_CONDITIONAL_STATION, STR_ORDER_CONDITIONAL_STATION_TOOLTIP),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX2),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_COND_AUX_VIA), SetMinimalSize(36, 12),
													SetStringTip(STR_ORDER_CONDITIONAL_VIA, STR_ORDER_CONDITIONAL_VIA_TOOLTIP),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SCHED_TEST), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SCHED_TEST_TOOLTIP), SetResize(1, 0),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX4),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_COND_AUX_REFIT_MODE), SetMinimalSize(72, 12),
													SetStringTip(STR_ORDER_CONDITIONAL_REFIT_MODE, STR_ORDER_CONDITIONAL_REFIT_MODE_TOOLTIP),
				EndContainer(),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_COMPARATOR), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_COMPARATOR_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_VALUE),
					NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COND_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_VALUE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COND_VALUE), SetMinimalSize(62, 12), SetFill(0, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_VALUE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_CARGO), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_CARGO_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SLOT), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SLOT_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SLOT_GROUP), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SLOT_GROUP_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SCHED_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SLOT_GROUP_TOOLTIP), SetResize(1, 0),
				EndContainer(),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_SLOT), SetMinimalSize(124, 12), SetFill(1, 0), SetResize(1, 0),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COUNTER_OP), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_TRACE_RESTRICT_COUNTER_OP_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_CHANGE_COUNTER), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_ORDER_CHANGE_COUNTER_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COUNTER_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_TRACE_RESTRICT_COND_VALUE_TOOLTIP), SetResize(1, 0),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_TEXT_LABEL), SetMinimalSize(124, 12), SetFill(1, 0),
														SetStringTip(STR_ORDER_LABEL_TEXT_BUTTON, STR_ORDER_LABEL_TEXT_BUTTON_TOOLTIP), SetResize(1, 0),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_DEPARTURE_VIA_TYPE), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_ORDER_LABEL_DEPARTURES_VIA_TYPE_TOOLTIP), SetResize(1, 0),
			EndContainer(),
			NWidget(WWT_PANEL, Colours::Grey), SetFill(1, 0), SetResize(1, 0), EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COUPLE_SLOT), SetMinimalSize(112, 12), SetFill(1, 0),
												SetStringTip(STR_ORDER_COUPLE_SLOT_BUTTON, STR_ORDER_COUPLE_SLOT_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COUPLE_STATION), SetMinimalSize(112, 12), SetFill(1, 0),
												SetStringTip(STR_ORDER_COUPLE_STATION_BUTTON, STR_ORDER_COUPLE_STATION_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COUPLE_USE_WAITING), SetMinimalSize(112, 12), SetFill(1, 0),
												SetStringTip(STR_ORDER_COUPLE_USE_WAITING_BUTTON, STR_ORDER_COUPLE_USE_WAITING_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COUPLE_MORE), SetMinimalSize(112, 12), SetFill(1, 0),
												SetStringTip(STR_ORDER_COUPLE_MORE_BUTTON, STR_ORDER_COUPLE_MORE_TOOLTIP), SetResize(1, 0),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_ORDERS_FIRST), SetMinimalSize(124, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_DECOUPLE_FIRST_KEEP_ORDERS_BUTTON, STR_ORDER_DECOUPLE_FIRST_ORDERS_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_ORDERS_SECOND), SetMinimalSize(124, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_DECOUPLE_SECOND_KEEP_ORDERS_BUTTON, STR_ORDER_DECOUPLE_SECOND_ORDERS_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_DECOUPLE_VALUE),
					NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_DECOUPLE_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetStringTip(STR_ORDERS_DECOUPLE_VALUE_BUTTON, STR_ORDER_DECOUPLE_VALUE_TOOLTIP), SetResize(1, 0),
				EndContainer(),
			EndContainer(),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_WAIT_COUPLE_SLOT), SetMinimalSize(112, 12), SetFill(1, 0), SetResize(1, 0),
													SetStringTip(STR_WAIT_COUPLE_SLOT_NONE, STR_WAIT_COUPLE_SLOT_TOOLTIP),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_WAIT_COUPLE_COMPANY), SetMinimalSize(112, 12), SetFill(1, 0),
													SetStringTip(STR_WAIT_COUPLE_COMPANY_BUTTON, STR_WAIT_COUPLE_COMPANY_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_WAIT_COUPLE_STATION), SetMinimalSize(112, 12), SetFill(1, 0),
														SetStringTip(STR_ORDER_COUPLE_STATION_BUTTON, STR_ORDER_WAIT_COUPLE_STATION_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_WAIT_COUPLE_MORE), SetMinimalSize(112, 12), SetFill(1, 0),
														SetStringTip(STR_ORDER_WAIT_COUPLE_MORE_BUTTON, STR_ORDER_WAIT_COUPLE_MORE_TOOLTIP), SetResize(1, 0),
			EndContainer(),
		EndContainer(),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_SHARED),
			NWidget(WWT_PUSHIMGBTN, Colours::Grey, WID_O_SHARED_ORDER_LIST), SetAspect(1), SetSpriteTip(SPR_SHARED_ORDERS_ICON, STR_ORDERS_VEH_WITH_SHARED_ORDERS_LIST_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_ADD_VEH_GROUP), SetAspect(1), SetStringTip(STR_BLACK_PLUS, STR_ORDERS_NEW_GROUP_TOOLTIP),
		EndContainer(),
	EndContainer(),

	NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_DECOUPLE_PREVIEW),
		NWidget(NWID_VERTICAL),
			NWidget(WWT_PANEL, Colours::Grey, WID_O_DECOUPLE_PREVIEW), SetFill(1, 0), SetResize(1, 0), SetToolTip(STR_ORDERS_DECOUPLE_PREVIEW_TOOLTIP), SetScrollbar(WID_O_DECOUPLE_SCROLLBAR), EndContainer(),
			NWidget(NWID_HSCROLLBAR, Colours::Grey, WID_O_DECOUPLE_SCROLLBAR),
		EndContainer(),
	EndContainer(),

	/* Second button row. */
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
			NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_MGMT),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_MGMT_BTN), SetMinimalSize(100, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_MANAGE_ORDER, STR_ORDERS_MANAGE_ORDER_TOOLTIP), SetResize(1, 0), SetAlignment({AlignmentH::Start, AlignmentV::Top}),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_MGMT_LIST_BTN), SetMinimalSize(100, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_MANAGE_LIST, STR_ORDERS_MANAGE_LIST_TOOLTIP), SetResize(1, 0),
			EndContainer(),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_SKIP), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_SKIP_BUTTON, STR_ORDERS_SKIP_TOOLTIP), SetResize(1, 0),
			NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_BOTTOM_MIDDLE),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_DELETE), SetMinimalSize(100, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_DELETE_BUTTON, STR_ORDERS_DELETE_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_STOP_SHARING), SetMinimalSize(100, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_STOP_SHARING_BUTTON, STR_ORDERS_STOP_SHARING_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_EXIT_EXECUTE), SetMinimalSize(100, 12), SetFill(1, 0),
														SetStringTip(STR_ORDERS_EXIT_EXECUTE_BUTTON, STR_ORDERS_EXIT_EXECUTE_TOOLTIP), SetResize(1, 0),
			EndContainer(),
			NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_GOTO), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_GO_TO_BUTTON, STR_ORDERS_GO_TO_TOOLTIP_EXTRA), SetResize(1, 0),
		EndContainer(),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

/** Order-editor description for standalone (player-created) order lists. */
static WindowDesc _orderlist_editor_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "view_order_list_editor", 384, 100,
	WindowClass::OrderListEditor, WindowClass::None,
	WindowDefaultFlag::Construction,
	_nested_orders_train_widgets,
	&OrdersWindow::hotkeys
);

static WindowDesc _orders_train_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "view_vehicle_orders_train", 384, 100,
	WindowClass::VehicleOrders, WindowClass::VehicleView,
	WindowDefaultFlag::Construction,
	_nested_orders_train_widgets,
	&OrdersWindow::hotkeys
);

/** Nested widget definition for "your" orders (non-train). */
static constexpr std::initializer_list<NWidgetPart> _nested_orders_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_O_CAPTION),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_PLAN_FARE), SetStringTip(STR_FARE_PLAN_BUTTON),
		NWidget(WWT_PUSHBTN, Colours::Grey, WID_O_TIMETABLE_VIEW), SetMinimalSize(61, 14), SetToolTip(STR_ORDERS_TIMETABLE_VIEW_TOOLTIP),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_OCCUPANCY_TOGGLE), SetMinimalSize(36, 12), SetStringTip(STR_ORDERS_OCCUPANCY_BUTTON, STR_ORDERS_OCCUPANCY_BUTTON_TOOLTIP),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_O_ORDER_LIST), SetMinimalSize(372, 62), SetToolTip(STR_ORDERS_LIST_TOOLTIP), SetResize(1, 1), SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_OCCUPANCY),
			NWidget(WWT_PANEL, Colours::Grey, WID_O_OCCUPANCY_LIST), SetMinimalSize(50, 0), SetFill(0, 1), SetToolTip(STR_ORDERS_OCCUPANCY_LIST_TOOLTIP),
															SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		EndContainer(),
		NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_O_SCROLLBAR),
	EndContainer(),

	/* First button row. */
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_TOP_ROW),
			/* Load + unload + refit + destination buttons. */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_FULL_LOAD), SetMinimalSize(93, 12), SetFill(1, 0),
														SetStringTip(STR_ORDER_TOGGLE_FULL_LOAD, STR_ORDER_TOOLTIP_FULL_LOAD), SetResize(1, 0),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_UNLOAD), SetMinimalSize(93, 12), SetFill(1, 0),
														SetStringTip(STR_ORDER_TOGGLE_UNLOAD, STR_ORDER_TOOLTIP_UNLOAD), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_EXTERNAL_REFIT),
					NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_REFIT_DROPDOWN), SetMinimalSize(93, 12), SetFill(1, 0),
															SetStringTip(STR_ORDER_REFIT_AUTO, STR_ORDER_REFIT_AUTO_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_AUTO_REFIT_STATE), SetMinimalSize(93, 12), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_ORDER_STOP_REFIT_NONE, STR_ORDER_STOP_REFIT_HELP),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_EXTERNAL_CITY),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_EXTERNAL_CITY), SetMinimalSize(93, 12), SetFill(1, 0), SetResize(1, 0), SetStringTip(STR_EXTERNAL_FLIGHT_DESTINATION, STR_EXTERNAL_FLIGHT_DESTINATION_HELP),
				EndContainer(),
			EndContainer(),
			/* Refit + service buttons. */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_REFIT), SetMinimalSize(186, 12), SetFill(1, 0),
													SetStringTip(STR_ORDER_REFIT, STR_ORDER_REFIT_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_DEPOT_ACTION), SetMinimalSize(124, 12), SetFill(1, 0),
													SetResize(1, 0),
			EndContainer(),

			/* Buttons for setting a condition. */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_VARIABLE), SetMinimalSize(124, 12), SetFill(1, 0),
													SetToolTip(STR_ORDER_CONDITIONAL_VARIABLE_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_AUX_CARGO), SetMinimalSize(124, 12), SetFill(1, 0),
													SetToolTip(STR_ORDER_CONDITIONAL_CARGO_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_TIME_DATE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_TIME_DATE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_TIMETABLE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_TIMETABLE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_COUNTER), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_COUNTER_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SCHED_SELECT), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SCHED_SELECT_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_COUPLE_TARGET_KIND), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_COUPLE_TARGET_KIND_TOOLTIP), SetResize(1, 0),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX3),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_COND_AUX_STATION), SetMinimalSize(72, 12),
													SetStringTip(STR_ORDER_CONDITIONAL_STATION, STR_ORDER_CONDITIONAL_STATION_TOOLTIP),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX2),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_COND_AUX_VIA), SetMinimalSize(36, 12),
													SetStringTip(STR_ORDER_CONDITIONAL_VIA, STR_ORDER_CONDITIONAL_VIA_TOOLTIP),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SCHED_TEST), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SCHED_TEST_TOOLTIP), SetResize(1, 0),
				EndContainer(),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_AUX4),
					NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_COND_AUX_REFIT_MODE), SetMinimalSize(72, 12),
													SetStringTip(STR_ORDER_CONDITIONAL_REFIT_MODE, STR_ORDER_CONDITIONAL_REFIT_MODE_TOOLTIP),
				EndContainer(),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_COMPARATOR), SetMinimalSize(124, 12), SetFill(1, 0),
													SetToolTip(STR_ORDER_CONDITIONAL_COMPARATOR_TOOLTIP), SetResize(1, 0),
				NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_COND_VALUE),
					NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COND_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_VALUE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COND_VALUE), SetMinimalSize(62, 12), SetFill(0, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_VALUE_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_CARGO), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_CARGO_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SLOT), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SLOT_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SLOT_GROUP), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SLOT_GROUP_TOOLTIP), SetResize(1, 0),
					NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COND_SCHED_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
															SetToolTip(STR_ORDER_CONDITIONAL_SLOT_GROUP_TOOLTIP), SetResize(1, 0),
				EndContainer(),
			EndContainer(),

			/* Buttons for releasing a slot. */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_SLOT), SetMinimalSize(124, 12), SetFill(1, 0), SetResize(1, 0),
			EndContainer(),

			/* Buttons for changing a counter. */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_COUNTER_OP), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_TRACE_RESTRICT_COUNTER_OP_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_CHANGE_COUNTER), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_ORDER_CHANGE_COUNTER_TOOLTIP), SetResize(1, 0),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_COUNTER_VALUE), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_TRACE_RESTRICT_COND_VALUE_TOOLTIP), SetResize(1, 0),
			EndContainer(),

			/* Buttons for changing a text label */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_TEXT_LABEL), SetMinimalSize(124, 12), SetFill(1, 0),
														SetStringTip(STR_ORDER_LABEL_TEXT_BUTTON, STR_ORDER_LABEL_TEXT_BUTTON_TOOLTIP), SetResize(1, 0),
			EndContainer(),

			/* Buttons for changing a departure board via order */
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_PANEL, Colours::Grey), SetResize(1, 0), EndContainer(),
				NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_DEPARTURE_VIA_TYPE), SetMinimalSize(124, 12), SetFill(1, 0),
														SetToolTip(STR_ORDER_LABEL_DEPARTURES_VIA_TYPE_TOOLTIP), SetResize(1, 0),
			EndContainer(),

			/* No buttons */
			NWidget(WWT_PANEL, Colours::Grey), SetFill(1, 0), SetResize(1, 0), EndContainer(),
		EndContainer(),

		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_SHARED),
			NWidget(WWT_PUSHIMGBTN, Colours::Grey, WID_O_SHARED_ORDER_LIST), SetAspect(1), SetSpriteTip(SPR_SHARED_ORDERS_ICON, STR_ORDERS_VEH_WITH_SHARED_ORDERS_LIST_TOOLTIP),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_ADD_VEH_GROUP), SetAspect(1), SetStringTip(STR_BLACK_PLUS, STR_ORDERS_NEW_GROUP_TOOLTIP),
		EndContainer(),
	EndContainer(),

	/* Second button row. */
	NWidget(NWID_HORIZONTAL),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_MGMT),
			NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_MGMT_BTN), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_MANAGE_ORDER, STR_ORDERS_MANAGE_ORDER_TOOLTIP), SetResize(1, 0), SetAlignment({AlignmentH::Start, AlignmentV::Top}),
			NWidget(WWT_DROPDOWN, Colours::Grey, WID_O_MGMT_LIST_BTN), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_MANAGE_LIST, STR_ORDERS_MANAGE_LIST_TOOLTIP), SetResize(1, 0),
		EndContainer(),
		NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_SKIP), SetMinimalSize(100, 12), SetFill(1, 0),
												SetStringTip(STR_ORDERS_SKIP_BUTTON, STR_ORDERS_SKIP_TOOLTIP), SetResize(1, 0),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_BOTTOM_MIDDLE),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_DELETE), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_DELETE_BUTTON, STR_ORDERS_DELETE_TOOLTIP), SetResize(1, 0),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_STOP_SHARING), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_STOP_SHARING_BUTTON, STR_ORDERS_STOP_SHARING_TOOLTIP), SetResize(1, 0),
			NWidget(WWT_PUSHTXTBTN, Colours::Grey, WID_O_EXIT_EXECUTE), SetMinimalSize(100, 12), SetFill(1, 0),
													SetStringTip(STR_ORDERS_EXIT_EXECUTE_BUTTON, STR_ORDERS_EXIT_EXECUTE_TOOLTIP), SetResize(1, 0),
		EndContainer(),
		NWidget(NWID_BUTTON_DROPDOWN, Colours::Grey, WID_O_GOTO), SetMinimalSize(100, 12), SetFill(1, 0),
											SetStringTip(STR_ORDERS_GO_TO_BUTTON, STR_ORDERS_GO_TO_TOOLTIP_EXTRA), SetResize(1, 0),
		NWidget(WWT_RESIZEBOX, Colours::Grey),
	EndContainer(),
};

static WindowDesc _orders_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "view_vehicle_orders", 384, 100,
	WindowClass::VehicleOrders, WindowClass::VehicleView,
	WindowDefaultFlag::Construction,
	_nested_orders_widgets,
	&OrdersWindow::hotkeys
);

/** Nested widget definition for competitor orders. */
static constexpr std::initializer_list<NWidgetPart> _nested_other_orders_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_O_CAPTION),
		NWidget(WWT_PUSHBTN, Colours::Grey, WID_O_TIMETABLE_VIEW), SetMinimalSize(61, 14), SetToolTip(STR_ORDERS_TIMETABLE_VIEW_TOOLTIP),
		NWidget(WWT_TEXTBTN, Colours::Grey, WID_O_OCCUPANCY_TOGGLE), SetMinimalSize(36, 12), SetStringTip(STR_ORDERS_OCCUPANCY_BUTTON, STR_ORDERS_OCCUPANCY_BUTTON_TOOLTIP),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_O_ORDER_LIST), SetMinimalSize(372, 72), SetToolTip(STR_ORDERS_LIST_TOOLTIP), SetResize(1, 1), SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		NWidget(NWID_SELECTION, Colours::Invalid, WID_O_SEL_OCCUPANCY),
			NWidget(WWT_PANEL, Colours::Grey, WID_O_OCCUPANCY_LIST), SetMinimalSize(50, 0), SetFill(0, 1), SetToolTip(STR_ORDERS_OCCUPANCY_LIST_TOOLTIP),
															SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		EndContainer(),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_O_SCROLLBAR),
			NWidget(WWT_RESIZEBOX, Colours::Grey),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _other_orders_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "view_vehicle_orders_competitor", 384, 86,
	WindowClass::VehicleOrders, WindowClass::VehicleView,
	WindowDefaultFlag::Construction,
	_nested_other_orders_widgets,
	&OrdersWindow::hotkeys
);

/**
 * Nested widget definition for another company's standalone schedule. Like the competitor vehicle
 * layout it carries no editing rows, so the orders can only be looked at. Occupancy is left out
 * entirely: it is a property of vehicles running the schedule, not of the schedule itself.
 */
static constexpr std::initializer_list<NWidgetPart> _nested_other_orderlist_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, Colours::Grey),
		NWidget(WWT_CAPTION, Colours::Grey, WID_O_CAPTION),
		NWidget(WWT_PUSHBTN, Colours::Grey, WID_O_TIMETABLE_VIEW), SetMinimalSize(61, 14), SetToolTip(STR_ORDERS_TIMETABLE_VIEW_TOOLTIP),
		NWidget(WWT_SHADEBOX, Colours::Grey),
		NWidget(WWT_DEFSIZEBOX, Colours::Grey),
		NWidget(WWT_STICKYBOX, Colours::Grey),
	EndContainer(),
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_PANEL, Colours::Grey, WID_O_ORDER_LIST), SetMinimalSize(372, 72), SetToolTip(STR_ORDERS_LIST_TOOLTIP), SetResize(1, 1), SetScrollbar(WID_O_SCROLLBAR), EndContainer(),
		NWidget(NWID_VERTICAL),
			NWidget(NWID_VSCROLLBAR, Colours::Grey, WID_O_SCROLLBAR),
			NWidget(WWT_RESIZEBOX, Colours::Grey),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _orderlist_other_desc(__FILE__, __LINE__,
	WindowPosition::Automatic, "view_order_list_competitor", 384, 86,
	WindowClass::OrderListEditor, WindowClass::None,
	WindowDefaultFlag::Construction,
	_nested_other_orderlist_widgets,
	&OrdersWindow::hotkeys
);

void ShowOrdersWindow(const Vehicle *v)
{
	if (v->type == VehicleType::Train) v = v->Primary();
	CloseWindowById(WindowClass::VehicleDetails, v->index, false);
	CloseWindowById(WindowClass::VehicleTimetable, v->index, false);
	if (BringWindowToFrontById(WindowClass::VehicleOrders, v->index) != nullptr) return;

	/* Using a different WindowDescs for _local_company causes problems.
	 * Due to this we have to close order windows in ChangeWindowOwner/CloseCompanyWindows,
	 * because we cannot change switch the WindowDescs and keeping the old WindowDesc results
	 * in crashed due to missing widget.
	 * TODO Rewrite the order GUI to not use different WindowDescs.
	 */
	if (v->owner != _local_company) {
		new OrdersWindow(_other_orders_desc, v);
	} else {
		new OrdersWindow(v->IsGroundVehicle() ? _orders_train_desc : _orders_desc, v);
	}
}

void CcInsertOrder(const CommandCost &result, const InsertOrderCmdData &data)
{
	if (!result.Succeeded()) return;

	auto pos = result.GetResultData<VehicleOrderID>();
	if (!pos.has_value()) return;

	if (data.is_list) {
		OrdersWindow *lw = dynamic_cast<OrdersWindow *>(FindWindowById(WindowClass::OrderListEditor, data.list.base()));
		if (lw != nullptr) lw->ScrollTowardsOrder(*pos);
		return;
	}

	OrdersWindow *w = dynamic_cast<OrdersWindow *>(FindWindowById(WindowClass::VehicleOrders, data.veh));
	if (w == nullptr) return;

	w->ScrollTowardsOrder(*pos);
}

void CcInsertOrdersFromVehicle(const CommandCost &result, OrderTargetType target_type, uint32_t target_id, VehicleID veh_src, VehicleOrderID insert_pos)
{
	if (!result.Succeeded()) return;

	OrdersWindow *w = nullptr;
	if (target_type == OrderTargetType::OrderList) {
		w = dynamic_cast<OrdersWindow *>(FindWindowById(WindowClass::OrderListEditor, target_id));
	} else {
		w = dynamic_cast<OrdersWindow *>(FindWindowById(WindowClass::VehicleOrders, VehicleID(target_id)));
	}
	if (w == nullptr) return;

	w->ScrollTowardsOrder(insert_pos);
}

/**
 * Show the window for a standalone player-created order list: the editor for the local company's
 * own schedules, a read-only preview for another company's public ones. Folders have no orders, so
 * they have no window at all.
 * @param id the id of the order list.
 */
void ShowOrderListEditor(OrderListID id)
{
	const OrderList *ol = OrderList::GetIfValid(id);
	if (ol == nullptr || !ol->IsPlayerCreated() || ol->IsScheduleGroup()) return;

	const bool local = ol->GetCompany() == _local_company;
	if (!local && !ol->IsVisibleToCompany(_local_company)) return;

	if (BringWindowToFrontById(WindowClass::OrderListEditor, id.base()) != nullptr) return;
	new OrdersWindow(local ? _orderlist_editor_desc : _orderlist_other_desc, id);
}
