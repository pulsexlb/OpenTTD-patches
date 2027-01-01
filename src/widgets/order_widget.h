/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file order_widget.h Types related to the order widgets. */

#ifndef WIDGETS_ORDER_WIDGET_H
#define WIDGETS_ORDER_WIDGET_H

#include "../cargo_type.h"

/** Widgets of the #OrdersWindow class. */
enum OrderWidgets : WidgetID {
	WID_O_CAPTION,                   ///< Caption of the window.
	WID_O_TIMETABLE_VIEW,            ///< Toggle timetable view.
	WID_O_ORDER_LIST,                ///< Order list panel.
	WID_O_SCROLLBAR,                 ///< Order list scrollbar.
	WID_O_SKIP,                      ///< Skip current order.
	WID_O_MGMT_BTN,                  ///< Management button.
	WID_O_MGMT_LIST_BTN,             ///< Management list button.
	WID_O_DELETE,                    ///< Delete selected order.
	WID_O_STOP_SHARING,              ///< Stop sharing orders.
	WID_O_EXIT_EXECUTE,              ///< Exit the currently executed schedule.
	WID_O_NON_STOP,                  ///< Goto non-stop to destination.
	WID_O_DEPOT_UNBUNCHING,          ///< Toggle unbunching.
	WID_O_GOTO,                      ///< Goto destination.
	WID_O_FULL_LOAD,                 ///< Select full load.
	WID_O_UNLOAD,                    ///< Select unload.
	WID_O_SEL_EXTERNAL_REFIT,       ///< Ship/aircraft load-row refit or external settings.
	WID_O_SEL_EXTERNAL_CITY,        ///< Destination selector for external flight orders only.
	WID_O_EXTERNAL_CITY,            ///< Change the destination of an existing external flight.
	WID_O_AUTO_REFIT_STATE,         ///< Dedicated stop auto-refit mode and status.
	WID_O_REFIT,                     ///< Select refit.
	WID_O_DEPOT_ACTION,              ///< Dropdown to select the depot action (stop, service if needed, unbunch).
	WID_O_REFIT_DROPDOWN,            ///< Open refit options.
	WID_O_WAYPOINT_STOP,             ///< Stop after clearing the waypoint
	WID_O_REVERSE,                   ///< Select waypoint reverse type
	WID_O_COND_VARIABLE,             ///< Choose condition variable.
	WID_O_COND_COMPARATOR,           ///< Choose condition type.
	WID_O_COND_VALUE,                ///< Choose condition value.
	WID_O_COND_CARGO,                ///< Choose condition cargo.
	WID_O_COND_AUX_CARGO,            ///< Choose condition cargo.
	WID_O_COND_COUPLE_TARGET_KIND,   ///< Choose whether the waiting train slot condition tests a slot or a slot group.
	WID_O_COND_SLOT,                 ///< Choose condition slot.
	WID_O_COND_SLOT_GROUP,           ///< Choose condition slot group.
	WID_O_COND_COUNTER,              ///< Choose condition counter.
	WID_O_COND_TIME_DATE,            ///< Choose time/date value.
	WID_O_COND_TIMETABLE,            ///< Choose timetable value.
	WID_O_COND_SCHED_SELECT,         ///< Choose scheduled dispatch schedule.
	WID_O_COND_SCHED_VALUE,          ///< Choose scheduled dispatch value.
	WID_O_COND_AUX_VIA,              ///< Condition via button.
	WID_O_COND_SCHED_TEST,           ///< Choose scheduled dispatch test.
	WID_O_COND_AUX_STATION,          ///< Condition station button.
	WID_O_COND_AUX_REFIT_MODE,       ///< Condition refit mode button.
	WID_O_SLOT,                      ///< Choose slot to try acquire/release.
	WID_O_COUNTER_OP,                ///< Choose counter operation.
	WID_O_CHANGE_COUNTER,            ///< Choose counter to change.
	WID_O_COUNTER_VALUE,             ///< Choose counter value.
	WID_O_TEXT_LABEL,                ///< Choose text label.
	WID_O_DEPARTURE_VIA_TYPE,        ///< Choose departure board via subtype.
	WID_O_SEL_COND_VALUE,            ///< Widget for conditional value or conditional cargo type.
	WID_O_SEL_COND_AUX,              ///< Widget for auxiliary conditional cargo type. WID_O_SEL_COND_AUX... IDs must be sequential.
	WID_O_SEL_COND_AUX2,             ///< Widget for auxiliary conditional via button.
	WID_O_SEL_COND_AUX3,             ///< Widget for auxiliary conditional station button.
	WID_O_SEL_COND_AUX4,             ///< Widget for auxiliary conditional refit mode button.
	WID_O_SEL_MGMT,                  ///< Widget for management buttons.
	WID_O_SEL_TOP_LEFT,              ///< #NWID_SELECTION widget for left part of the top row of the 'your train' order window.
	WID_O_SEL_TOP_MIDDLE,            ///< #NWID_SELECTION widget for middle part of the top row of the 'your train' order window.
	WID_O_SEL_TOP_RIGHT,             ///< #NWID_SELECTION widget for right part of the top row of the 'your train' order window.
	WID_O_SEL_TOP_ROW_GROUNDVEHICLE, ///< #NWID_SELECTION widget for the top row of the 'your train' order window.
	WID_O_SEL_TOP_ROW,               ///< #NWID_SELECTION widget for the top row of the 'your non-trains' order window.
	WID_O_SEL_BOTTOM_MIDDLE,         ///< #NWID_SELECTION widget for the middle part of the bottom row of the 'your train' order window.
	WID_O_SEL_SHARED,                ///< #NWID_SELECTION widget for WID_O_SHARED_ORDER_LIST and WID_O_ADD_VEH_GROUP
	WID_O_SHARED_ORDER_LIST,         ///< Open list of shared vehicles.
	WID_O_ADD_VEH_GROUP,             ///< Add single vehicle to new group button.
	WID_O_SEL_OCCUPANCY,             ///< #NWID_SELECTION widget for the occupancy list panel.
	WID_O_OCCUPANCY_LIST,            ///< Occupancy list panel.
	WID_O_OCCUPANCY_TOGGLE,          ///< Toggle display of occupancy measures.
	WID_O_DECOUPLE,                  ///< Decouple at station.
	WID_O_SEL_DECOUPLE_VALUE,        ///< Numeric fallback for standalone schedules.
	WID_O_DECOUPLE_VALUE,            ///< Select number of units for decoupling.
	WID_O_SEL_DECOUPLE_PREVIEW,      ///< Show consist preview for a selected decouple order.
	WID_O_DECOUPLE_PREVIEW,          ///< Click a coupling to change the retained count.
	WID_O_DECOUPLE_SCROLLBAR,        ///< Scroll the decoupling consist preview.
	WID_O_COUPLE_SLOT,               ///< Select trace restrict slot for coupling.
	WID_O_COUPLE_STATION,            ///< Select the station to couple at.
	WID_O_COUPLE_MORE,               ///< Open the window with the remaining coupling criteria.
	WID_O_COUPLE_USE_WAITING,        ///< Toggle using the waiting train's schedule when coupling.
	WID_O_ORDERS_FIRST,              ///< Select orders for first part of decoupled train.
	WID_O_ORDERS_SECOND,             ///< Select orders for second part of decoupled train.
	WID_O_WAIT_COUPLE_COMPANY,       ///< Select the approaching locomotive's company.
	WID_O_WAIT_COUPLE_SLOT,          ///< Acquire before waiting and return after coupling.
	WID_O_WAIT_COUPLE_STATION,       ///< Select the station a waiting train travels to before holding.
	WID_O_WAIT_COUPLE_MORE,          ///< Open the window with the remaining wait-for-coupling criteria.
	WID_O_PLAN_FARE,                 ///< Edit the displayed schedule's passenger fare.
};

/** Widgets of the #CargoTypeOrdersWindow class. */
enum CargoTypeOrdersWidgets : WidgetID {
	WID_CTO_CAPTION,                                                            ///< Caption of the window.
	WID_CTO_HEADER,                                                             ///< Window header.
	WID_CTO_CLOSEBTN,                                                           ///< Close button.
	WID_CTO_SET_TO_ALL_LABEL,                                                   ///< 'Set to all' dropdown label
	WID_CTO_SET_TO_ALL_DROPDOWN,                                                ///< 'Set to all' dropdown
	WID_CTO_CARGO_ROW_FIRST,                                                    ///< First cargo type order row.
	WID_CTO_CARGO_ROW_LAST = WID_CTO_CARGO_ROW_FIRST + NUM_CARGO - 1,           ///< Last cargo type order row.
	WID_CTO_CARGO_LABEL_FIRST,                                                  ///< First cargo label.
	WID_CTO_CARGO_LABEL_LAST = WID_CTO_CARGO_LABEL_FIRST + NUM_CARGO - 1,       ///< Last cargo label.
	WID_CTO_CARGO_DROPDOWN_FIRST,                                               ///< First order dropdown.
	WID_CTO_CARGO_DROPDOWN_LAST = WID_CTO_CARGO_DROPDOWN_FIRST + NUM_CARGO - 1, ///< Last order dropdown.
	WID_CTO_SELECT,                                                             ///< Right column select panel
};

/** Widgets of the #DecoupleSchedulePickerWindow class. */
enum DecoupleSchedulePickerWidgets : WidgetID {
	WID_DSP_CAPTION,  ///< Caption of the window.
	WID_DSP_FILTER,   ///< Filter of name.
	WID_DSP_LIST,     ///< List of order lists.
	WID_DSP_SCROLL,   ///< Scrollbar of the list.
	WID_DSP_COLLAPSE_ALL, ///< Collapse schedule groups.
	WID_DSP_EXPAND_ALL,   ///< Expand schedule groups.
};

#endif /* WIDGETS_ORDER_WIDGET_H */
