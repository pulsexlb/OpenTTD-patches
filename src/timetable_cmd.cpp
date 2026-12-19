/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file timetable_cmd.cpp Commands related to time tabling. */

#include "stdafx.h"
#include "command_func.h"
#include "company_func.h"
#include "date_func.h"
#include "date_type.h"
#include "debug.h"
#include "window_func.h"
#include "vehicle_base.h"
#include "train.h"
#include "station_base.h"
#include "vehicle_func.h"
#include "settings_type.h"
#include "company_base.h"
#include "settings_type.h"
#include "scope.h"
#include "string_func.h"
#include "timetable_cmd.h"
#include "schdispatch.h"
#include "passenger_journey.h"
#include "order_cmd.h"

#include "widgets/vehicle_widget.h"

#include "table/strings.h"

#include "safeguards.h"

/**
 * Change/update a particular timetable entry.
 * @param v            The vehicle to change the timetable of.
 * @param order_number The index of the timetable in the order list.
 * @param val          The new data of the timetable entry.
 * @param mtf          Which part of the timetable entry to change.
 * @param timetabled   If the new value is explicitly timetabled.
 * @param ignore_lock  If the change should be applied even if the value is locked.
 */
CommandCost CmdSetOrderServiceNumber(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, VehicleOrderID index, uint8_t mode, const std::string &number)
{
	if (mode > 2 || (mode == 1 ? number.empty() : !number.empty()) || Utf8StringLength(number) >= MAX_LENGTH_VEHICLE_NAME_CHARS) return CMD_ERROR;
	OrderList *ol = nullptr;
	Owner owner = INVALID_OWNER;
	if (target_type == OrderTargetType::OrderList) {
		if (id >= OrderListID::End().base()) return CMD_ERROR;
		ol = OrderList::GetIfValid(OrderListID(static_cast<uint16_t>(id)));
		if (ol == nullptr || !ol->IsPlayerCreated() || ol->IsScheduleGroup()) return CMD_ERROR;
		owner = ol->GetCompany();
	} else if (target_type == OrderTargetType::Vehicle) {
		Vehicle *v = Vehicle::GetIfValid(VehicleID(id));
		if (v == nullptr || v->type != VehicleType::Train || !v->IsPrimaryVehicle()) return CMD_ERROR;
		ol = v->orders;
		owner = v->owner;
	} else return CMD_ERROR;
	CommandCost ret = CheckOwnership(owner);
	if (ret.Failed()) return ret;
	Order *order = ol != nullptr ? ol->GetOrderAt(index) : nullptr;
	if (order == nullptr || !order->IsServiceNumberChangePoint()) return CMD_ERROR;
	if (flags.Test(DoCommandFlag::Execute)) {
		order->SetServiceNumber(mode, number);
		/* Editing the instruction is not executing it: inbound trains keep their number. */
		for (Vehicle *v = ol->GetFirstSharedVehicle(); v != nullptr; v = v->NextShared()) {
			const bool external_here = order->IsExternalTripOrder() && v->current_order.GetDestination() == order->GetDestination() &&
					(v->IsInExternalTrip() || v->current_order.IsExternalTripOrder());
			if (v->cur_real_order_index == index && (external_here || v->current_order.IsDerivedFrom(*order))) {
				v->current_order.SetServiceNumber(mode, number);
				if (v->current_order.IsAnyLoadingType() && v->last_station_visited == order->GetDestination()) v->ApplyStationServiceNumber(*order);
				if (external_here && v->IsInExternalTrip()) v->ApplyStationServiceNumber(*order);
			}
		}
		RefreshEditedDepartureTickets(ol->index, index, *order);
		InvalidateWindowClassesData(WindowClass::VehicleOrders);
		InvalidateWindowClassesData(WindowClass::OrderList);
		InvalidateWindowClassesData(WindowClass::OrderListEditor);
		InvalidateWindowClassesData(WindowClass::OrderListSchedule);
		InvalidateWindowClassesData(WindowClass::VehicleTimetable);
		InvalidateWindowClassesData(WindowClass::OrderListTimetable);
		InvalidateWindowClassesData(WindowClass::DepartureBoard);
	}
	return CommandCost();
}

static void ChangeTimetable(Vehicle *v, VehicleOrderID order_number, uint32_t val, ModifyTimetableFlags mtf, bool timetabled, bool ignore_lock = false)
{
	Order *order = v->GetOrder(order_number);
	assert(order != nullptr);
	if (order->HasNoTimetableTimes()) return;
	/* Coupling orders have no wait time of their own: flags bit 3 stores the
	 * "use the waiting consist's schedule" option, so #Order::SetWaitTimetabled
	 * refuses to mark them wait-timetabled. Booking a wait time anyway would
	 * inflate the cached timetable duration without the order ever contributing
	 * it (see #OrderList::DebugCheckSanity), so refuse wait-time changes
	 * entirely. Travel times are unaffected: they live in flags bit 7. */
	if (mtf == MTF_WAIT_TIME && order->IsType(OT_GOTO_COUPLE)) return;

	const OrderListID order_list = v->orders->index;
	const TimetableTicks old_wait_time = order->GetWaitTime();
	const bool old_wait_timetabled = order->IsWaitTimetabled();
	const TimetableTicks old_travel_time = order->GetTravelTime();
	const bool old_travel_timetabled = order->IsTravelTimetabled();
	const int old_dispatch_index = order->GetDispatchScheduleIndex();

	int total_delta = 0;
	int timetable_delta = 0;

	switch (mtf) {
		case MTF_WAIT_TIME:
			if (!ignore_lock && order->IsWaitFixed()) return;
			if (!order->IsType(OT_CONDITIONAL)) {
				total_delta = val - order->GetWaitTime();
				timetable_delta = (timetabled ? val : 0) - order->GetTimetabledWait();
			}
			order->SetWaitTime(val);
			order->SetWaitTimetabled(timetabled);
			if (v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch) && timetabled && order->IsScheduledDispatchOrder(true)) {
				for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
					if (u->cur_implicit_order_index == order_number && order->IsBaseStationOrder() && u->last_station_visited == order->GetDestination()) {
						u->lateness_counter += timetable_delta;
					}
				}
			}
			break;

		case MTF_TRAVEL_TIME:
			if (!ignore_lock && order->IsTravelFixed()) return;
			if (!order->IsType(OT_CONDITIONAL)) {
				total_delta = val - order->GetTravelTime();
				timetable_delta = (timetabled ? val : 0) - order->GetTimetabledTravel();
			}
			if (order->IsType(OT_CONDITIONAL)) assert_msg(val == order->GetTravelTime(), "{} == {}", val, order->GetTravelTime());
			order->SetTravelTime(val);
			order->SetTravelTimetabled(timetabled);
			break;

		case MTF_TRAVEL_SPEED:
			order->SetMaxSpeed(val);
			break;

		case MTF_SET_WAIT_FIXED:
			order->SetWaitFixed(val != 0);
			break;

		case MTF_SET_TRAVEL_FIXED:
			order->SetTravelFixed(val != 0);
			break;

		case MTF_SET_LEAVE_TYPE:
			order->SetLeaveType((OrderLeaveType)val);
			break;

		case MTF_ASSIGN_SCHEDULE:
			if ((int)val >= 0) {
				for (int n = 0; n < v->GetNumOrders(); n++) {
					Order *o = v->GetOrder(n);
					if (o->GetDispatchScheduleIndex() == (int)val) {
						o->SetDispatchScheduleIndex(-1);
					}
				}
			}
			order->SetDispatchScheduleIndex((int)val);
			break;

		default:
			NOT_REACHED();
	}
	v->orders->UpdateTotalDuration(total_delta);
	v->orders->UpdateTimetableDuration(timetable_delta);

	const bool timings_changed = order->GetWaitTime() != old_wait_time || order->IsWaitTimetabled() != old_wait_timetabled ||
			order->GetTravelTime() != old_travel_time || order->IsTravelTimetabled() != old_travel_timetabled ||
			order->GetDispatchScheduleIndex() != old_dispatch_index;
	if (timings_changed) PassengerServices::InvalidateOrderListTimings(order_list);

	SetTimetableWindowsDirty(v, (mtf == MTF_ASSIGN_SCHEDULE) ? STWDF_SCHEDULED_DISPATCH : STWDF_NONE);

	for (v = v->FirstShared(); v != nullptr; v = v->NextShared()) {
		if (v->cur_real_order_index == order_number && v->current_order.IsDerivedFrom(*order)) {
			switch (mtf) {
				case MTF_WAIT_TIME:
					v->current_order.SetWaitTime(val);
					v->current_order.SetWaitTimetabled(timetabled);
					break;

				case MTF_TRAVEL_TIME:
					v->current_order.SetTravelTime(val);
					v->current_order.SetTravelTimetabled(timetabled);
					break;

				case MTF_TRAVEL_SPEED:
					v->current_order.SetMaxSpeed(val);
					break;

				case MTF_SET_WAIT_FIXED:
					v->current_order.SetWaitFixed(val != 0);
					break;

				case MTF_SET_TRAVEL_FIXED:
					v->current_order.SetTravelFixed(val != 0);
					break;

				case MTF_SET_LEAVE_TYPE:
					v->current_order.SetLeaveType((OrderLeaveType)val);
					break;

				case MTF_ASSIGN_SCHEDULE:
					v->current_order.SetDispatchScheduleIndex((int)val);
					break;

				default:
					NOT_REACHED();
			}
		}
	}
}

/**
 * Change/update a particular timetable entry of a player-created order list.
 * Mirrors ChangeTimetable() but without any vehicle-state handling: lists have
 * no executing vehicle, so lateness syncing, current-order mirroring and
 * dispatch-flag checks do not apply.
 */
static void ChangeTimetableOnOrderList(OrderList *ol, VehicleOrderID order_number, uint32_t val, ModifyTimetableFlags mtf, bool timetabled, bool ignore_lock = false)
{
	Order *order = ol->GetOrderAt(order_number);
	assert(order != nullptr);
	/* Coupling orders have no wait time of their own: flags bit 3 stores the
	 * "use the waiting consist's schedule" option, so #Order::SetWaitTimetabled
	 * refuses to mark them wait-timetabled. Booking a wait time anyway would
	 * inflate the cached timetable duration without the order ever contributing
	 * it (see #OrderList::DebugCheckSanity), so refuse wait-time changes
	 * entirely. Travel times are unaffected: they live in flags bit 7. */
	if (mtf == MTF_WAIT_TIME && order->IsType(OT_GOTO_COUPLE)) return;

	const TimetableTicks old_wait_time = order->GetWaitTime();
	const bool old_wait_timetabled = order->IsWaitTimetabled();
	const TimetableTicks old_travel_time = order->GetTravelTime();
	const bool old_travel_timetabled = order->IsTravelTimetabled();
	const int old_dispatch_index = order->GetDispatchScheduleIndex();

	int total_delta = 0;
	int timetable_delta = 0;

	switch (mtf) {
		case MTF_WAIT_TIME:
			if (!ignore_lock && order->IsWaitFixed()) return;
			if (!order->IsType(OT_CONDITIONAL)) {
				total_delta = val - order->GetWaitTime();
				timetable_delta = (timetabled ? val : 0) - order->GetTimetabledWait();
			}
			order->SetWaitTime(val);
			order->SetWaitTimetabled(timetabled);
			break;

		case MTF_TRAVEL_TIME:
			if (!ignore_lock && order->IsTravelFixed()) return;
			if (!order->IsType(OT_CONDITIONAL)) {
				total_delta = val - order->GetTravelTime();
				timetable_delta = (timetabled ? val : 0) - order->GetTimetabledTravel();
			}
			if (order->IsType(OT_CONDITIONAL)) assert_msg(val == order->GetTravelTime(), "{} == {}", val, order->GetTravelTime());
			order->SetTravelTime(val);
			order->SetTravelTimetabled(timetabled);
			break;

		case MTF_TRAVEL_SPEED:
			order->SetMaxSpeed(val);
			break;

		case MTF_SET_WAIT_FIXED:
			order->SetWaitFixed(val != 0);
			break;

		case MTF_SET_TRAVEL_FIXED:
			order->SetTravelFixed(val != 0);
			break;

		case MTF_SET_LEAVE_TYPE:
			order->SetLeaveType((OrderLeaveType)val);
			break;

		case MTF_ASSIGN_SCHEDULE:
			if ((int)val >= 0) {
				for (int n = 0; n < (int)ol->GetNumOrders(); n++) {
					Order *o = ol->GetOrderAt(n);
					if (o->GetDispatchScheduleIndex() == (int)val) {
						o->SetDispatchScheduleIndex(-1);
					}
				}
			}
			order->SetDispatchScheduleIndex((int)val);
			break;

		default:
			NOT_REACHED();
	}
	ol->UpdateTotalDuration(total_delta);
	ol->UpdateTimetableDuration(timetable_delta);

	const bool timings_changed = order->GetWaitTime() != old_wait_time || order->IsWaitTimetabled() != old_wait_timetabled ||
			order->GetTravelTime() != old_travel_time || order->IsTravelTimetabled() != old_travel_timetabled ||
			order->GetDispatchScheduleIndex() != old_dispatch_index;
	if (timings_changed) PassengerServices::InvalidateOrderListTimings(ol->index);

	/* Refresh the standalone order-list windows and any vehicles sharing this list. */
	SetTimetableWindowsDirty(nullptr, STWDF_SCHEDULED_DISPATCH);
}

/**
 * Change timetable data of an order in a player-created order list.
 * The player edits every value by hand: there is no previous estimate that
 * could be empty, so the HasNoTimetableTimes() guard of the vehicle path does
 * not apply. Vehicle-type based restrictions are dropped as well.
 */
static CommandCost CmdChangeTimetableOnStandaloneList(DoCommandFlags flags, OrderList *ol, VehicleOrderID order_number, ModifyTimetableFlags mtf, uint32_t data, ModifyTimetableCtrlFlags ctrl_flags)
{
	CommandCost ret = CheckOwnership(ol->GetCompany());
	if (ret.Failed()) return ret;

	Order *order = ol->GetOrderAt(order_number);
	if (order == nullptr || order->IsType(OT_IMPLICIT)) return CMD_ERROR;

	if (mtf >= MTF_END) return CMD_ERROR;

	bool clear_field = ctrl_flags.Test(ModifyTimetableCtrlFlag::ClearField);

	TimetableTicks wait_time   = order->GetWaitTime();
	TimetableTicks travel_time = order->GetTravelTime();
	int max_speed   = order->GetMaxSpeed();
	bool wait_fixed = order->IsWaitFixed();
	bool travel_fixed = order->IsTravelFixed();
	OrderLeaveType leave_type = order->GetLeaveType();
	int dispatch_index = order->GetDispatchScheduleIndex();
	switch (mtf) {
		case MTF_WAIT_TIME:
			wait_time = data;
			if (clear_field && wait_time != 0) return CMD_ERROR;
			break;

		case MTF_TRAVEL_TIME:
			travel_time = data;
			if (clear_field && travel_time != 0) return CMD_ERROR;
			break;

		case MTF_TRAVEL_SPEED:
			max_speed = static_cast<uint16_t>(data);
			if (max_speed == 0) max_speed = UINT16_MAX; // Disable speed limit.
			break;

		case MTF_SET_WAIT_FIXED:
			wait_fixed = data != 0;
			break;

		case MTF_SET_TRAVEL_FIXED:
			travel_fixed = data != 0;
			break;

		case MTF_SET_LEAVE_TYPE:
			leave_type = (OrderLeaveType)data;
			if (leave_type >= OLT_END) return CMD_ERROR;
			break;

		case MTF_ASSIGN_SCHEDULE:
			dispatch_index = (int)data;
			if (dispatch_index < -1 || dispatch_index >= (int)ol->GetScheduledDispatchScheduleCount()) return CMD_ERROR;
			break;

		default:
			NOT_REACHED();
	}

	if (wait_time != order->GetWaitTime() || leave_type != order->GetLeaveType()) {
		switch (order->GetType()) {
			case OT_GOTO_STATION:
				if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) {
					if (mtf == MTF_WAIT_TIME && clear_field) break;
					return CommandCost(STR_ERROR_TIMETABLE_NOT_STOPPING_HERE);
				}
				break;

			default: break;
		}
	}

	if (dispatch_index != order->GetDispatchScheduleIndex()) {
		switch (order->GetType()) {
			case OT_GOTO_STATION:
				if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) {
					if (mtf == MTF_ASSIGN_SCHEDULE && dispatch_index == -1) break;
					return CommandCost(STR_ERROR_TIMETABLE_NOT_STOPPING_HERE);
				}
				break;

			default: break;
		}
	}

	if (travel_time != order->GetTravelTime() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;
	if (travel_fixed != order->IsTravelFixed() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;
	if (max_speed != order->GetMaxSpeed() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;
	if (leave_type != order->GetLeaveType() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		switch (mtf) {
			case MTF_WAIT_TIME:
				/* Set time if changing the value or confirming an estimated time as timetabled. */
				if (wait_time != order->GetWaitTime() || (clear_field == order->IsWaitTimetabled())) {
					ChangeTimetableOnOrderList(ol, order_number, wait_time, MTF_WAIT_TIME, !clear_field, true);
				}
				break;

			case MTF_TRAVEL_TIME:
				if (travel_time != order->GetTravelTime() || (clear_field == order->IsTravelTimetabled())) {
					ChangeTimetableOnOrderList(ol, order_number, travel_time, MTF_TRAVEL_TIME, !clear_field, true);
				}
				break;

			case MTF_TRAVEL_SPEED:
				if (max_speed != order->GetMaxSpeed()) {
					ChangeTimetableOnOrderList(ol, order_number, max_speed, MTF_TRAVEL_SPEED, max_speed != UINT16_MAX, true);
				}
				break;

			case MTF_SET_WAIT_FIXED:
				if (wait_fixed != order->IsWaitFixed()) {
					ChangeTimetableOnOrderList(ol, order_number, wait_fixed ? 1 : 0, MTF_SET_WAIT_FIXED, false, true);
				}
				break;

			case MTF_SET_TRAVEL_FIXED:
				if (travel_fixed != order->IsTravelFixed()) {
					ChangeTimetableOnOrderList(ol, order_number, travel_fixed ? 1 : 0, MTF_SET_TRAVEL_FIXED, false, true);
				}
				break;

			case MTF_SET_LEAVE_TYPE:
				if (leave_type != order->GetLeaveType()) {
					ChangeTimetableOnOrderList(ol, order_number, leave_type, MTF_SET_LEAVE_TYPE, true);
				}
				break;

			case MTF_ASSIGN_SCHEDULE:
				if (dispatch_index != order->GetDispatchScheduleIndex()) {
					ChangeTimetableOnOrderList(ol, order_number, dispatch_index, MTF_ASSIGN_SCHEDULE, true);
				}
				break;

			default: NOT_REACHED();
		}
	}

	return CommandCost();
}

/**
 * Change timetable data of an order.
 * @param flags Operation to perform.
 * @param is_list whether #id refers to an order list instead of a vehicle
 * @param id ID of the vehicle or order list
 * @param order_number Order index to modify.
 * @param mtf Timetable data to change (@see ModifyTimetableFlags)
 * @param data The data to modify as specified by \c mtf.
 *             0 to clear times, UINT16_MAX to clear speed limit.
 * @param ctrl_flags Control flags (ModifyTimetableCtrlFlag::ClearField to clear timetable wait/travel time)
 * @return the cost of this operation or an error
 */
CommandCost CmdChangeTimetable(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, VehicleOrderID order_number, ModifyTimetableFlags mtf, uint32_t data, ModifyTimetableCtrlFlags ctrl_flags)
{
	const bool is_list = target_type == OrderTargetType::OrderList;
	if (is_list) {
		OrderList *ol = OrderList::GetIfValid(OrderListID(static_cast<uint16_t>(id)));
		if (id >= OrderListID::End().base() || ol == nullptr || !ol->IsPlayerCreated() || ol->IsScheduleGroup()) return CMD_ERROR;
		return CmdChangeTimetableOnStandaloneList(flags, ol, order_number, mtf, data, ctrl_flags);
	}

	Vehicle *v = Vehicle::GetIfValid(VehicleID(id));
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	Order *order = v->GetOrder(order_number);
	if (order == nullptr || order->IsType(OT_IMPLICIT) || order->HasNoTimetableTimes()) return CMD_ERROR;

	if (mtf >= MTF_END) return CMD_ERROR;

	bool clear_field = ctrl_flags.Test(ModifyTimetableCtrlFlag::ClearField);

	TimetableTicks wait_time   = order->GetWaitTime();
	TimetableTicks travel_time = order->GetTravelTime();
	int max_speed   = order->GetMaxSpeed();
	bool wait_fixed = order->IsWaitFixed();
	bool travel_fixed = order->IsTravelFixed();
	OrderLeaveType leave_type = order->GetLeaveType();
	int dispatch_index = order->GetDispatchScheduleIndex();
	switch (mtf) {
		case MTF_WAIT_TIME:
			wait_time = data;
			if (clear_field && wait_time != 0) return CMD_ERROR;
			break;

		case MTF_TRAVEL_TIME:
			travel_time = data;
			if (clear_field && travel_time != 0) return CMD_ERROR;
			break;

		case MTF_TRAVEL_SPEED:
			max_speed = static_cast<uint16_t>(data);
			if (max_speed == 0) max_speed = UINT16_MAX; // Disable speed limit.
			break;

		case MTF_SET_WAIT_FIXED:
			wait_fixed = data != 0;
			if (v->type != VehicleType::Train && wait_fixed && order->IsType(OT_GOTO_WAYPOINT)) {
				return CommandCost(STR_ERROR_TIMETABLE_ONLY_WAIT_AT_STATIONS);
			}
			break;

		case MTF_SET_TRAVEL_FIXED:
			travel_fixed = data != 0;
			break;

		case MTF_SET_LEAVE_TYPE:
			leave_type = (OrderLeaveType)data;
			if (leave_type >= OLT_END) return CMD_ERROR;
			break;

		case MTF_ASSIGN_SCHEDULE:
			dispatch_index = (int)data;
			if (dispatch_index < -1 || dispatch_index >= (int)v->orders->GetScheduledDispatchScheduleCount()) return CMD_ERROR;
			break;

		default:
			NOT_REACHED();
	}

	if (wait_time != order->GetWaitTime() || leave_type != order->GetLeaveType()) {
		switch (order->GetType()) {
			case OT_GOTO_STATION:
				if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) {
					if (mtf == MTF_WAIT_TIME && clear_field) break;
					return CommandCost(STR_ERROR_TIMETABLE_NOT_STOPPING_HERE);
				}
				break;

			case OT_GOTO_WAYPOINT:
				if (v->type != VehicleType::Train && !clear_field) {
					return CommandCost(STR_ERROR_TIMETABLE_ONLY_WAIT_AT_STATIONS);
				}
				break;

			case OT_GOTO_DEPOT:
				break;

			case OT_CONDITIONAL:
				break;

			default: return CommandCost(STR_ERROR_TIMETABLE_ONLY_WAIT_AT_STATIONS);
		}
	}

	if (dispatch_index != order->GetDispatchScheduleIndex()) {
		switch (order->GetType()) {
			case OT_GOTO_STATION:
				if (order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION) {
					if (mtf == MTF_ASSIGN_SCHEDULE && dispatch_index == -1) break;
					return CommandCost(STR_ERROR_TIMETABLE_NOT_STOPPING_HERE);
				}
				break;

			case OT_GOTO_DEPOT:
			case OT_GOTO_WAYPOINT:
				break;

			default: return CommandCost(STR_ERROR_TIMETABLE_ONLY_WAIT_AT_STATIONS);
		}
	}

	if (travel_time != order->GetTravelTime() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;
	if (travel_fixed != order->IsTravelFixed() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;
	if (max_speed != order->GetMaxSpeed() && (order->IsType(OT_CONDITIONAL) || v->type == VehicleType::Aircraft)) return CMD_ERROR;
	if (leave_type != order->GetLeaveType() && order->IsType(OT_CONDITIONAL)) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		switch (mtf) {
			case MTF_WAIT_TIME:
				/* Set time if changing the value or confirming an estimated time as timetabled. */
				if (wait_time != order->GetWaitTime() || (clear_field == order->IsWaitTimetabled())) {
					ChangeTimetable(v, order_number, wait_time, MTF_WAIT_TIME, !clear_field, true);
				}
				break;

			case MTF_TRAVEL_TIME:
				/* Set time if changing the value or confirming an estimated time as timetabled. */
				if (travel_time != order->GetTravelTime() || (clear_field == order->IsTravelTimetabled())) {
					ChangeTimetable(v, order_number, travel_time, MTF_TRAVEL_TIME, !clear_field, true);
				}
				break;

			case MTF_TRAVEL_SPEED:
				if (max_speed != order->GetMaxSpeed()) {
					ChangeTimetable(v, order_number, max_speed, MTF_TRAVEL_SPEED, max_speed != UINT16_MAX, true);
				}
				break;

			case MTF_SET_WAIT_FIXED:
				if (wait_fixed != order->IsWaitFixed()) {
					ChangeTimetable(v, order_number, wait_fixed ? 1 : 0, MTF_SET_WAIT_FIXED, false, true);
				}
				break;

			case MTF_SET_TRAVEL_FIXED:
				if (travel_fixed != order->IsTravelFixed()) {
					ChangeTimetable(v, order_number, travel_fixed ? 1 : 0, MTF_SET_TRAVEL_FIXED, false, true);
				}
				break;

			case MTF_SET_LEAVE_TYPE:
				if (leave_type != order->GetLeaveType()) {
					ChangeTimetable(v, order_number, leave_type, MTF_SET_LEAVE_TYPE, true);
				}
				break;

			case MTF_ASSIGN_SCHEDULE:
				if (dispatch_index != order->GetDispatchScheduleIndex()) {
					ChangeTimetable(v, order_number, dispatch_index, MTF_ASSIGN_SCHEDULE, true);
				}
				break;

			default:
				break;
		}

		/* Unbunching data is no longer valid for any vehicle in this shared order group. */
		Vehicle *u = v->FirstShared();
		for (; u != nullptr; u = u->NextShared()) {
			u->ResetDepotUnbunching();
		}
	}

	return CommandCost();
}

/**
 * Change timetable data of all orders of a vehicle.
 * @param flags Operation to perform.
 * @param is_list whether #id refers to an order list instead of a vehicle
 * @param id ID of the vehicle or order list
 * @param mtf Timetable data to change (@see ModifyTimetableFlags)
 * @param data The data to modify as specified by \c mtf.
 *             0 to clear times, UINT16_MAX to clear speed limit.
 * @param ctrl_flags Control flags (ModifyTimetableCtrlFlag::ClearField to clear timetable wait/travel time)
 * @return the cost of this operation or an error
 */
CommandCost CmdBulkChangeTimetable(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, ModifyTimetableFlags mtf, uint32_t data, ModifyTimetableCtrlFlags ctrl_flags)
{
	const bool is_list = target_type == OrderTargetType::OrderList;
	if (is_list) {
		OrderList *ol = OrderList::GetIfValid(OrderListID(static_cast<uint16_t>(id)));
		if (id >= OrderListID::End().base() || ol == nullptr || !ol->IsPlayerCreated() || ol->IsScheduleGroup()) return CMD_ERROR;

		CommandCost ret = CheckOwnership(ol->GetCompany());
		if (ret.Failed()) return ret;

		if (mtf >= MTF_END) return CMD_ERROR;
		if (ol->GetNumOrders() == 0) return CMD_ERROR;

		if (flags.Test(DoCommandFlag::Execute)) {
			for (VehicleOrderID order_number = 0; order_number < ol->GetNumOrders(); order_number++) {
				Order *order = ol->GetOrderAt(order_number);
				if (order == nullptr || order->IsType(OT_IMPLICIT)) continue;

				/* Waypoints have no editable wait time; coupling orders have no wait
				 * time at all and use the same flags bit as the "use the waiting
				 * consist's schedule" option. Skip both so that bulk timetable edits
				 * cannot toggle that option. */
				if (mtf == MTF_WAIT_TIME &&
						(order->IsType(OT_GOTO_COUPLE) ||
						 (!ctrl_flags.Test(ModifyTimetableCtrlFlag::ClearField) && order->IsType(OT_GOTO_WAYPOINT)))) {
					continue;
				}

				CmdChangeTimetable(flags, OrderTargetType::OrderList, id, order_number, mtf, data, ctrl_flags);
			}
		}
		return CommandCost();
	}

	Vehicle *v = Vehicle::GetIfValid(VehicleID(id));
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (mtf >= MTF_END) return CMD_ERROR;

	if (v->GetNumOrders() == 0) return CMD_ERROR;

	if (flags.Test(DoCommandFlag::Execute)) {
		for (VehicleOrderID order_number = 0; order_number < v->GetNumOrders(); order_number++) {
			Order *order = v->GetOrder(order_number);
			if (order == nullptr || order->IsType(OT_IMPLICIT)) continue;

			/* Waypoints have no editable wait time; coupling orders have no wait
			 * time at all and use the same flags bit as the "use the waiting
			 * consist's schedule" option. Skip both so that bulk timetable edits
			 * cannot toggle that option. */
			if (mtf == MTF_WAIT_TIME &&
					(order->IsType(OT_GOTO_COUPLE) ||
					 (!ctrl_flags.Test(ModifyTimetableCtrlFlag::ClearField) && order->IsType(OT_GOTO_WAYPOINT)))) {
				continue;
			}

			Command<Commands::ChangeTimetable>::Do(flags, OrderTargetType::Vehicle, v->index.base(), order_number, mtf, data, ctrl_flags);
		}
	}

	return CommandCost();
}


/**
 * Clear the lateness counter to make the vehicle on time.
 * @param flags Operation to perform.
 * @param veh Vehicle with the orders to change.
 * @param apply_to_group Set to reset the late counter for all vehicles sharing the orders.
 * @return the cost of this operation or an error
 */
CommandCost CmdSetVehicleOnTime(DoCommandFlags flags, VehicleID veh, bool apply_to_group)
{
	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle() || v->orders == nullptr) return CMD_ERROR;

	/* A vehicle can't be late if its timetable hasn't started.
	 * If we're setting all vehicles in the group, we handle that below. */
	if (!apply_to_group && !v->vehicle_flags.Test(VehicleFlag::TimetableStarted)) return CommandCost(STR_ERROR_TIMETABLE_NOT_STARTED);

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		if (apply_to_group) {
			int32_t most_late = 0;
			for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
				/* A vehicle can't be late if its timetable hasn't started. */
				if (!v->vehicle_flags.Test(VehicleFlag::TimetableStarted)) continue;

				if (u->lateness_counter > most_late) {
					most_late = u->lateness_counter;
				}

				/* Unbunching data is no longer valid. */
				u->ResetDepotUnbunching();
			}
			if (most_late > 0) {
				for (Vehicle *u = v->FirstShared(); u != nullptr; u = u->NextShared()) {
					/* A vehicle can't be late if its timetable hasn't started. */
					if (!v->vehicle_flags.Test(VehicleFlag::TimetableStarted)) continue;

					u->lateness_counter -= most_late;
					SetWindowDirty(WindowClass::VehicleTimetable, u->index);
				}
			}
		} else {
			v->lateness_counter = 0;
			/* Unbunching data is no longer valid. */
			v->ResetDepotUnbunching();
			SetWindowDirty(WindowClass::VehicleTimetable, v->index);
		}
	}

	return CommandCost();
}

/**
 * Order vehicles based on their timetable. The vehicles will be sorted in order
 * they would reach the first station.
 * @copydoc GUIList::Sorter
 */
static bool VehicleTimetableSorter(Vehicle * const &a, Vehicle * const &b)
{
	VehicleOrderID a_order = a->cur_real_order_index;
	VehicleOrderID b_order = b->cur_real_order_index;
	int j = (int)b_order - (int)a_order;

	/* Are we currently at an ordered station (un)loading? */
	bool a_load = (a->current_order.IsType(OT_LOADING) && a->current_order.GetNonStopType() != ONSF_STOP_EVERYWHERE) || a->current_order.IsType(OT_LOADING_ADVANCE);
	bool b_load = (b->current_order.IsType(OT_LOADING) && b->current_order.GetNonStopType() != ONSF_STOP_EVERYWHERE) || b->current_order.IsType(OT_LOADING_ADVANCE);

	/* If the current order is not loading at the ordered station, decrease the order index by one since we have
	 * not yet arrived at the station (and thus the timetable entry; still in the travelling of the previous one).
	 * Since the ?_order variables are unsigned the -1 will flow under and place the vehicles going to order #0 at
	 * the begin of the list with vehicles arriving at #0. */
	if (!a_load) a_order--;
	if (!b_load) b_order--;

	/* First check the order index that accounted for loading, then just the raw one. */
	int i = (int)b_order - (int)a_order;
	if (i != 0) return i < 0;
	if (j != 0) return j < 0;

	/* Look at the time we spent in this order; the higher, the closer to its destination. */
	i = b->current_order_time - a->current_order_time;
	if (i != 0) return i < 0;

	/* If all else is equal, use some unique index to sort it the same way. */
	int k = b->unitnumber - a->unitnumber;
	if (k != 0) return k < 0;

	return b->index < a->index;
}

/**
 * Set the start date of the timetable.
 * @param flags Operation to perform.
 * @param veh Vehicle ID.
 * @param timetable_all Set to set timetable start for all vehicles sharing this order
 * @param start_state_tick The state tick when the timetable starts.
 * @return The error or cost of the operation.
 */
CommandCost CmdSetTimetableStart(DoCommandFlags flags, VehicleID veh, bool timetable_all, StateTicks start_state_tick)
{
	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle() || v->orders == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	/* Don't let a timetable start more than 15 unscaled years into the future... */
	if (start_state_tick - _state_ticks > 15 * DAY_TICKS * DAYS_IN_LEAP_YEAR) return CMD_ERROR;
	/* ...or 1 unscaled year in the past. */
	if (_state_ticks - start_state_tick > DAY_TICKS * DAYS_IN_LEAP_YEAR) return CMD_ERROR;

	if (timetable_all && !v->orders->IsCompleteTimetable()) return CommandCost(STR_ERROR_TIMETABLE_INCOMPLETE);

	if (flags.Test(DoCommandFlag::Execute)) {
		std::vector<Vehicle *> vehs;

		if (timetable_all) {
			for (Vehicle *w = v->orders->GetFirstSharedVehicle(); w != nullptr; w = w->NextShared()) {
				vehs.push_back(w);
			}
			SetTimetableWindowsDirty(v);
		} else {
			vehs.push_back(v);
			SetWindowDirty(WindowClass::VehicleTimetable, v->index);
		}

		int total_duration = v->orders->GetTimetableTotalDuration();
		int num_vehs = (uint)vehs.size();

		if (num_vehs >= 2) {
			std::sort(vehs.begin(), vehs.end(), &VehicleTimetableSorter);
		}

		int idx = 0;

		for (Vehicle *w : vehs) {
			w->lateness_counter = 0;
			w->vehicle_flags.Reset(VehicleFlag::TimetableStarted);
			/* Do multiplication, then division to reduce rounding errors. */
			w->timetable_start = start_state_tick + ((idx * total_duration) / num_vehs);

			/* Unbunching data is no longer valid. */
			v->ResetDepotUnbunching();

			++idx;
		}

	}

	return CommandCost();
}


/**
 * Start or stop filling the timetable automatically from the time the vehicle
 * actually takes to complete it. When starting to autofill the current times
 * are cleared and the timetable will start again from scratch.
 * @param flags Operation to perform.
 * @param veh Vehicle index.
 * @param autofill Enable or disable autofill
 * @param preserve_wait_time Set to preserve waiting times in non-destructive mode
 * @return the cost of this operation or an error
 */
CommandCost CmdAutofillTimetable(DoCommandFlags flags, VehicleID veh, bool autofill, bool preserve_wait_time)
{
	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle() || v->orders == nullptr) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		if (autofill) {
			/* Start autofilling the timetable, which clears the
			 * "timetable has started" bit. Times are not cleared anymore, but are
			 * overwritten when the order is reached now. */
			v->vehicle_flags.Set(VehicleFlag::AutofillTimetable);
			v->vehicle_flags.Reset(VehicleFlag::TimetableStarted);

			/* Overwrite waiting times only if they got longer */
			if (preserve_wait_time) v->vehicle_flags.Set(VehicleFlag::AutofillPreserveWaitTime);

			v->timetable_start = StateTicks{0};
			v->lateness_counter = 0;
		} else {
			v->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
			v->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);
		}

		for (Vehicle *v2 = v->FirstShared(); v2 != nullptr; v2 = v2->NextShared()) {
			if (v2 != v) {
				/* Stop autofilling; only one vehicle at a time can perform autofill */
				v2->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
				v2->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);
			}
		}
		SetTimetableWindowsDirty(v);
	}

	return CommandCost();
}

/**
* Start or stop automatic management of timetables.
 * @param flags Operation to perform.
 * @param veh Vehicle index.
 * @param automate Whether to enable/disable automation.
 * @return the cost of this operation or an error
 */
CommandCost CmdAutomateTimetable(DoCommandFlags flags, VehicleID veh, bool automate)
{
	Vehicle *v = Vehicle::GetIfValid(veh);
	if (v == nullptr || !IsCompanyBuildableVehicleType(v) || !v->IsPrimaryVehicle()) return CMD_ERROR;

	CommandCost ret = CheckOwnership(v->owner);
	if (ret.Failed()) return ret;

	if (flags.Test(DoCommandFlag::Execute)) {
		for (Vehicle *v2 = v->FirstShared(); v2 != nullptr; v2 = v2->NextShared()) {
			if (automate) {
				/* Automated timetable. Set flags and clear current times if also auto-separating. */
				v2->vehicle_flags.Set(VehicleFlag::AutomateTimetable);
				v2->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
				v2->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);
				if (v2->vehicle_flags.Test(VehicleFlag::TimetableSeparation)) v2->timetable_start = StateTicks{0};
				v2->StopSeparation();
			} else {
				/* De-automate timetable. Clear flags. */
				v2->vehicle_flags.Reset(VehicleFlag::AutomateTimetable);
				v2->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
				v2->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);
				v2->vehicle_flags.Reset(VehicleFlag::SeparationActive);
			}
		}
		SetTimetableWindowsDirty(v);
	}

	return CommandCost();
}

/**
 * Enable or disable auto timetable separation
 * @param flags Operation to perform.
 * @param target_type The target type (vehicle or order list).
 * @param id The vehicle or order list index.
 * @param separation Whether to enable/disable auto separatiom.
 * @return the cost of this operation or an error
 */
CommandCost CmdTimetableSeparation(DoCommandFlags flags, OrderTargetType target_type, uint32_t id, bool separation)
{
	Vehicle *v = nullptr;
	OrderList *ol = ResolveSchDispatchTarget(target_type, id, &v);
	if (ol == nullptr) return CMD_ERROR;

	CommandCost ret = CheckSchDispatchOwnership(target_type, ol, v);
	if (ret.Failed()) return ret;

	if (separation && (ol->IsPlayerCreated() ? ol->IsDispatchEnabled() : (v != nullptr && v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch)))) return CommandCost(STR_ERROR_SEPARATION_MUTUALLY_EXCLUSIVE);
	if (separation && v != nullptr && v->HasUnbunchingOrder()) return CommandCost(STR_ERROR_SEPARATION_MUTUALLY_EXCLUSIVE);

	if (flags.Test(DoCommandFlag::Execute)) {
		if (ol->IsPlayerCreated()) {
			/* The list owns the separation state; all vehicles sharing it mirror
			 * the state in their flags so the runtime and vehicle UIs agree. */
			ol->SetSeparationEnabled(separation);
			for (Vehicle *v2 = ol->GetFirstSharedVehicle(); v2 != nullptr; v2 = v2->NextShared()) {
				v2->vehicle_flags.Set(VehicleFlag::TimetableSeparation, separation);
				v2->vehicle_flags.Reset(VehicleFlag::SeparationActive);
				if (separation) v2->timetable_start = StateTicks{0};
			}
		} else if (v != nullptr) {
			for (Vehicle *v2 = v->FirstShared(); v2 != nullptr; v2 = v2->NextShared()) {
				v2->vehicle_flags.Set(VehicleFlag::TimetableSeparation, separation);
				v2->vehicle_flags.Reset(VehicleFlag::SeparationActive);
				if (separation) v2->timetable_start = StateTicks{0};
			}
		}
		SetTimetableWindowsDirty(v, STWDF_SCHEDULED_DISPATCH);
		InvalidateStandaloneOrderGUIs();
	}

	return CommandCost();
}

/**
 * Total timetable length of \a ol including the schedules it executes.
 * The execute-schedule orders themselves carry no times, but a full pass of a
 * list takes the executed schedule's cycle as well, so that length belongs to
 * the cycle of the list executing it (recursively).
 * @param ol The order list to measure.
 * @param depth Recursion guard for (already runtime-prevented) recursion.
 * @return The length in ticks using the raw times.
 */
static Ticks GetEffectiveTotalDuration(const OrderList *ol, uint depth)
{
	if (ol == nullptr || depth > 8) return 0;
	Ticks total = ol->GetTotalDuration();
	for (VehicleOrderID i = 0; i < ol->GetNumOrders(); i++) {
		const Order *order = ol->GetOrderAt(i);
		if (order == nullptr || !order->IsExecuteScheduleOrder()) continue;
		total += GetEffectiveTotalDuration(OrderList::GetIfValid(order->GetDestination().ToOrderListID()), depth + 1);
	}
	return total;
}

/**
 * Same as GetEffectiveTotalDuration() but using the timetabled times.
 * @return The length in ticks, or INVALID_TICKS when any involved list has an
 *         incomplete timetable.
 */
static Ticks GetEffectiveTimetableTotalDuration(const OrderList *ol, uint depth)
{
	if (ol == nullptr || depth > 8) return INVALID_TICKS;
	Ticks total = ol->GetTimetableTotalDuration();
	if (total == INVALID_TICKS) return INVALID_TICKS;
	for (VehicleOrderID i = 0; i < ol->GetNumOrders(); i++) {
		const Order *order = ol->GetOrderAt(i);
		if (order == nullptr || !order->IsExecuteScheduleOrder()) continue;
		const Ticks sub = GetEffectiveTimetableTotalDuration(OrderList::GetIfValid(order->GetDestination().ToOrderListID()), depth + 1);
		if (sub == INVALID_TICKS) return INVALID_TICKS;
		total += sub;
	}
	return total;
}

/** Can the cycle of an executed schedule be used for separation? */
static bool IsExecutedScheduleUsable(const OrderList *ol, uint depth)
{
	if (ol == nullptr || depth > 8 || !ol->IsCompleteTimetable()) return false;
	for (VehicleOrderID i = 0; i < ol->GetNumOrders(); i++) {
		const Order *order = ol->GetOrderAt(i);
		if (order == nullptr || !order->IsExecuteScheduleOrder()) continue;
		if (!IsExecutedScheduleUsable(OrderList::GetIfValid(order->GetDestination().ToOrderListID()), depth + 1)) return false;
	}
	return true;
}

static inline bool IsOrderUsableForSeparation(const Order *order)
{
	/* An executed schedule contributes its full cycle to this list, which is
	 * only known once that schedule is completely timetabled. */
	if (order->IsExecuteScheduleOrder()) {
		return IsExecutedScheduleUsable(OrderList::GetIfValid(order->GetDestination().ToOrderListID()), 0);
	}
	if (order->HasNoTimetableTimes()) return true;

	if (order->GetWaitTime() == 0 && !order->IsWaitTimetabled() && order->IsType(OT_GOTO_STATION) && !(order->GetNonStopType() & ONSF_NO_STOP_AT_DESTINATION_STATION)) {
		// non-station orders are permitted to have 0 wait times
		// Decouple stations never load, so their wait time is timetabled as
		// zero on purpose; that is a valid state for separation.
		if (order->GetDecouple() != ODF_DECOUPLE) return false;
	}

	if (order->GetTravelTime() == 0 && !order->IsTravelTimetabled()) {
		// 0 travel times are permitted, if explicitly timetabled
		return false;
	}

	return true;
}

std::vector<TimetableProgress> PopulateSeparationState(const Vehicle *v_start)
{
	std::vector<TimetableProgress> out;
	if (v_start->GetNumOrders() == 0) return out;
	for (const Vehicle *v = v_start->FirstShared(); v != nullptr; v = v->NextShared()) {
		if (!v->vehicle_flags.Test(VehicleFlag::SeparationActive)) continue;
		bool separation_valid = true;
		const int n = v->cur_real_order_index;
		int cumulative_ticks = 0;
		bool vehicle_ok = true;
		int order_count = n * 2;
		for (int i = 0; i < n; i++) {
			const Order *order = v->GetOrder(i);
			if (order->IsType(OT_CONDITIONAL)) {
				vehicle_ok = false;
				break;
			}
			if (!IsOrderUsableForSeparation(order)) separation_valid = false;
			cumulative_ticks += order->GetTravelTime() + order->GetWaitTime();
			/* A passed execute-schedule order took the whole executed cycle. */
			if (order->IsExecuteScheduleOrder()) {
				cumulative_ticks += GetEffectiveTotalDuration(OrderList::GetIfValid(order->GetDestination().ToOrderListID()), 0);
			}
		}
		if (!vehicle_ok) continue;

		const Order *order = v->GetOrder(n);
		if (order->IsType(OT_CONDITIONAL)) continue;
		if (!IsOrderUsableForSeparation(order)) separation_valid = false;
		if (order->IsType(OT_GOTO_DEPOT) && (order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service) || order->GetDepotActionType() & ODATFB_HALT)) {
			// Do not try to separate vehicles on depot service or halt orders
			separation_valid = false;
		}
		if (order->IsSlotCounterOrder() || order->IsType(OT_DUMMY) || order->IsType(OT_LABEL) || order->IsExecuteScheduleOrder()) {
			// Do not try to separate vehicles on slot, change counter, or invalid orders
			separation_valid = false;
		}
		int order_ticks;
		if (order->GetType() == OT_GOTO_STATION && (v->current_order.IsType(OT_LOADING) || v->current_order.IsType(OT_LOADING_ADVANCE)) &&
				v->last_station_visited == order->GetDestination()) {
			order_count++;
			order_ticks = order->GetTravelTime() + v->current_loading_time;
			cumulative_ticks += order->GetTravelTime() + std::min(v->current_loading_time, order->GetWaitTime());
		} else {
			order_ticks = v->current_order_time;
			cumulative_ticks += std::min(v->current_order_time, order->GetTravelTime());
		}

		out.push_back({ v->index, order_count, order_ticks, separation_valid ? cumulative_ticks : -1 });
	}

	std::sort(out.begin(), out.end());

	return out;
}

void UpdateSeparationOrder(Vehicle *v_start)
{
	v_start->vehicle_flags.Set(VehicleFlag::SeparationActive);

	std::vector<TimetableProgress> progress_array = PopulateSeparationState(v_start);
	if (progress_array.size() < 2) return;

	const uint duration = GetEffectiveTotalDuration(v_start->orders, 0);
	Vehicle *v = Vehicle::Get(progress_array.back().id);
	Vehicle *v_ahead = Vehicle::Get(progress_array.front().id);
	uint behind_index = (uint)progress_array.size() - 1;
	for (uint i = 0; i < progress_array.size(); i++) {
		const TimetableProgress &info_behind = progress_array[behind_index];
		behind_index = i;
		Vehicle *v_behind = v;

		const TimetableProgress &info = progress_array[i];
		v = v_ahead;

		uint ahead_index = (i + 1 == progress_array.size()) ? 0 : i + 1;
		const TimetableProgress &info_ahead = progress_array[ahead_index];
		v_ahead = Vehicle::Get(info_ahead.id);

		if (v->vehicle_flags.Test(VehicleFlag::TimetableStarted) &&
				v_ahead->vehicle_flags.Test(VehicleFlag::TimetableStarted) &&
				v_behind->vehicle_flags.Test(VehicleFlag::TimetableStarted)) {
			if (info_behind.IsValidForSeparation() && info.IsValidForSeparation() && info_ahead.IsValidForSeparation()) {
				/*
				 * The below is equivalent to:
				 * int separation_ahead = info_ahead.cumulative_ticks - info.cumulative_ticks;
				 * int separation_behind = info.cumulative_ticks - info_behind.cumulative_ticks;
				 * int separation_delta = separation_ahead - separation_behind;
				 */
				int separation_delta = info_ahead.cumulative_ticks + info_behind.cumulative_ticks - (2 * info.cumulative_ticks);

				if (i == 0) {
					separation_delta -= duration;
				} else if (ahead_index == 0) {
					separation_delta += duration;
				}

				Company *owner = Company::GetIfValid(v->owner);
				uint8_t timetable_separation_rate = owner ? owner->settings.auto_timetable_separation_rate : 100;
				int new_lateness = separation_delta / 2;
				v->lateness_counter = (new_lateness * timetable_separation_rate +
						v->lateness_counter * (100 - timetable_separation_rate)) / 100;
			}
		}
	}
}

/**
 * Get next scheduled dispatch time
 * @param ds Dispatch schedule.
 * @param leave_time Leave time.
 * @return Pair of:
 * * Dispatch time, or INVALID_STATE_TICKS
 * * Index of departure slot, or -1
 */
std::pair<StateTicks, int> GetScheduledDispatchTime(const DispatchSchedule &ds, StateTicks leave_time)
{
	const uint32_t dispatch_duration = ds.GetScheduledDispatchDuration();
	const int32_t max_delay          = ds.GetScheduledDispatchDelay();
	const StateTicks minimum         = leave_time - max_delay;
	StateTicks begin_time            = ds.GetScheduledDispatchStartTick();
	if (ds.GetScheduledDispatchReuseSlots()) {
		begin_time -= dispatch_duration;
	}

	int32_t last_dispatched_offset = ds.GetScheduledDispatchLastDispatch();

	if (minimum < begin_time) {
		const uint32_t duration_adjust = (uint32_t)CeilDivT<uint64_t>((begin_time - minimum).base(), dispatch_duration);
		begin_time -= dispatch_duration * duration_adjust;
		last_dispatched_offset += dispatch_duration * duration_adjust;
	}

	if (ds.GetScheduledDispatchLastDispatch() == INVALID_SCHEDULED_DISPATCH_OFFSET || ds.GetScheduledDispatchReuseSlots()) {
		last_dispatched_offset = -1;
	}

	StateTicks first_slot = INVALID_STATE_TICKS;
	int first_slot_index = -1;

	/* Find next available slots */
	int slot_idx = 0;
	for (const DispatchSlot &slot : ds.GetScheduledDispatch()) {
		int this_slot = slot_idx++;

		auto current_offset = slot.offset;
		if (current_offset >= dispatch_duration) continue;

		int32_t threshold = last_dispatched_offset;
		if (HasBit(slot.flags, DispatchSlot::SDSF_REUSE_SLOT)) threshold--;
		if ((int32_t)current_offset <= threshold) {
			current_offset += ((threshold + dispatch_duration - current_offset) / dispatch_duration) * dispatch_duration;
		}

		StateTicks current_departure = begin_time + current_offset;
		if (current_departure < minimum) {
			current_departure += ((minimum + dispatch_duration - current_departure - 1) / dispatch_duration) * dispatch_duration;
		}

		if (first_slot == INVALID_STATE_TICKS || first_slot > current_departure) {
			first_slot = current_departure;
			first_slot_index = this_slot;
		}
	}

	return std::make_pair(first_slot, first_slot_index);
}

LastDispatchRecord MakeLastDispatchRecord(const DispatchSchedule &ds, StateTicks slot, int slot_index)
{
	uint8_t record_flags = 0;
	if (slot_index == 0) SetBit(record_flags, LastDispatchRecord::RF_FIRST_SLOT);
	if (slot_index == (int)(ds.GetScheduledDispatch().size() - 1)) SetBit(record_flags, LastDispatchRecord::RF_LAST_SLOT);
	const DispatchSlot &dispatch_slot = ds.GetScheduledDispatch()[slot_index];
	return {
		slot,
		dispatch_slot.offset,
		dispatch_slot.flags,
		dispatch_slot.route_id,
		record_flags,
	};
}

/**
 * Update the timetable for the vehicle.
 * @param v The vehicle to update the timetable for.
 * @param travelling Whether we just travelled or waited at a station.
 */
void UpdateVehicleTimetable(Vehicle *v, bool travelling)
{
	if (!travelling) v->current_loading_time++; // +1 because this time is one tick behind
	uint time_taken = v->current_order_time;
	uint time_loading = v->current_loading_time;

	v->current_order_time = 0;
	v->current_loading_time = 0;

	if (v->current_order.IsType(OT_IMPLICIT)) return; // no timetabling of auto orders

	if (v->cur_real_order_index >= v->GetNumOrders()) return;
	Order *real_current_order = v->GetOrder(v->cur_real_order_index);
	if (travelling && v->type == VehicleType::Train && _settings_game.linkgraph.passenger_through_fares && _settings_game.linkgraph.passenger_route_fares) {
		Train *train = Train::From(v);
		const bool scheduled_stop = real_current_order->IsType(OT_GOTO_STATION) || real_current_order->IsType(OT_GOTO_WAYPOINT);
		const auto *stop = scheduled_stop ? BaseStation::GetIfValid(real_current_order->GetDestination().ToStationID()) : nullptr;
		if (stop != nullptr) {
			const TileIndex tile = TileVirtXY(v->x_pos, v->y_pos);
			if (train->fare_origin != INVALID_TILE) {
				const uint delta = DistanceManhattan(tile, train->fare_last_tile);
				if (delta <= 8 && delta <= UINT32_MAX - train->fare_tiles) real_current_order->RecordFareDistance(train->fare_origin, stop->xy, train->fare_tiles + delta);
			}
			train->fare_origin = stop->xy;
			train->fare_tiles = 0;
			train->fare_last_tile = tile;
		} else {
			train->fare_origin = INVALID_TILE;
		}
	}
	Order *real_timetable_order = v->cur_timetable_order_index != INVALID_VEH_ORDER_ID ? v->GetOrder(v->cur_timetable_order_index) : nullptr;

	auto guard = scope_guard([v, travelling]() {
		/* On next call, when updating waiting time, use current order even if travel field of current order isn't being updated */
		if (travelling) v->cur_timetable_order_index = v->cur_real_order_index;
	});

	VehicleOrderID first_manual_order = 0;
	for (Order *o : v->Orders()) {
		if (!o->HasNoTimetableTimes() && !o->IsType(OT_IMPLICIT)) break;
		++first_manual_order;
	}

	bool just_started = false;
	bool set_scheduled_dispatch = false;

	/* Start scheduled dispatch at first opportunity */
	if (v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch) && v->cur_implicit_order_index != INVALID_VEH_ORDER_ID) {
		Order *real_implicit_order = v->GetOrder(v->cur_implicit_order_index);
		if (real_implicit_order->IsScheduledDispatchOrder(true) && travelling) {
			DispatchSchedule &ds = v->orders->GetDispatchScheduleByIndex(real_implicit_order->GetDispatchScheduleIndex());

			/* Update scheduled information */
			ds.UpdateScheduledDispatch(v);

			const int wait_offset = real_current_order->GetTimetabledWait();

			StateTicks slot;
			int slot_index;
			std::tie(slot, slot_index) = GetScheduledDispatchTime(ds, _state_ticks + wait_offset);

			if (slot != INVALID_STATE_TICKS) {
				just_started = !v->vehicle_flags.Test(VehicleFlag::TimetableStarted);
				v->vehicle_flags.Set(VehicleFlag::TimetableStarted);
				v->lateness_counter = (_state_ticks - slot + wait_offset).AsTicks();
				ds.SetScheduledDispatchLastDispatch((slot - ds.GetScheduledDispatchStartTick()).AsTicks());
				SetTimetableWindowsDirty(v, STWDF_SCHEDULED_DISPATCH);
				set_scheduled_dispatch = true;
				v->dispatch_records[static_cast<uint16_t>(real_implicit_order->GetDispatchScheduleIndex())] = MakeLastDispatchRecord(ds, slot, slot_index);
				if (_settings_client.gui.show_vehicle_route_id_vehicle_view) {
					SetWindowWidgetDirty(WindowClass::VehicleView, v->index, WID_VV_CAPTION);
				}
			}
		}
	}

	/* Start automated timetables at first opportunity */
	if (!v->vehicle_flags.Test(VehicleFlag::TimetableStarted) && v->vehicle_flags.Test(VehicleFlag::AutomateTimetable)) {
		v->vehicle_flags.Reset(VehicleFlag::SeparationActive);
		v->vehicle_flags.Set(VehicleFlag::TimetableStarted);
		/* If the lateness is set by scheduled dispatch above, do not reset */
		if (!v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch)) v->lateness_counter = 0;
		if (v->vehicle_flags.Test(VehicleFlag::TimetableSeparation)) UpdateSeparationOrder(v);
		SetTimetableWindowsDirty(v);
		return;
	}

	/* This vehicle is arriving at the first destination in the timetable. */
	if (!v->IsExecutingSchedule() && v->cur_real_order_index == first_manual_order && travelling) {
		/* If the start date hasn't been set, or it was set automatically when
		 * the vehicle last arrived at the first destination, update it to the
		 * current time. Otherwise set the late counter appropriately to when
		 * the vehicle should have arrived. */
		if (!set_scheduled_dispatch) just_started = !v->vehicle_flags.Test(VehicleFlag::TimetableStarted);

		if (v->timetable_start != 0) {
			v->lateness_counter = (_state_ticks - v->timetable_start).AsTicks();
			v->timetable_start = StateTicks{0};
		}

		v->vehicle_flags.Set(VehicleFlag::TimetableStarted);
		SetWindowDirty(WindowClass::VehicleTimetable, v->index);
	}

	if (!v->vehicle_flags.Test(VehicleFlag::TimetableStarted)) return;
	if (real_timetable_order == nullptr) return;

	bool autofilling = v->vehicle_flags.Test(VehicleFlag::AutofillTimetable);
	bool is_conditional = real_timetable_order->IsType(OT_CONDITIONAL);
	bool remeasure_wait_time = !is_conditional && (!real_timetable_order->IsWaitTimetabled() ||
			(autofilling && !v->vehicle_flags.Test(VehicleFlag::AutofillPreserveWaitTime)));

	if (travelling && remeasure_wait_time) {
		/* We just finished travelling and want to remeasure the loading time,
		 * so do not apply any restrictions for the loading to finish. */
		v->current_order.SetWaitTime(0);
	}

	bool travel_field = travelling;
	if (is_conditional) {
		if (travelling) {
			/* conditional orders use the wait field for the jump-taken travel time */
			travel_field = false;
		} else {
			/* doesn't make sense to update wait time for conditional orders */
			return;
		}
	} else {
		assert_msg(real_timetable_order == real_current_order, "{}, {}", v->cur_real_order_index, v->cur_timetable_order_index);
	}

	if (just_started) return;

	/* Before modifying waiting times, check whether we want to preserve bigger ones. */
	if ((travelling || time_taken > real_timetable_order->GetWaitTime() || remeasure_wait_time)) {
		/* Round the time taken up to the nearest timetable rounding factor
		 * (default: day), as this will avoid confusion for people who are
		 * timetabling in days, and can be adjusted later by people who aren't.
		 * For trains/aircraft multiple movement cycles are done in one
		 * tick. This makes it possible to leave the station and process
		 * e.g. a depot order in the same tick, causing it to not fill
		 * the timetable entry like is done for road vehicles/ships.
		 * Thus always make sure at least one tick is used between the
		 * processing of different orders when filling the timetable. */
		Company *owner = Company::GetIfValid(v->owner);
		uint rounding_factor = owner != nullptr ? owner->settings.timetable_autofill_rounding : 0;
		if (rounding_factor == 0) {
			if (_settings_game.game_time.time_in_minutes) {
				rounding_factor = _settings_game.game_time.ticks_per_minute;
			} else if (EconTime::UsingWallclockUnits()) {
				rounding_factor = TICKS_PER_SECOND;
			} else {
				rounding_factor = DAY_TICKS;
			}
		}
		uint time_to_set = CeilDiv(std::max(time_taken, 1U), rounding_factor) * rounding_factor;

		if (travel_field && (autofilling || !real_timetable_order->IsTravelTimetabled())) {
			ChangeTimetable(v, v->cur_timetable_order_index, time_to_set, MTF_TRAVEL_TIME, autofilling);
		} else if (!travel_field && (autofilling || !real_timetable_order->IsWaitTimetabled())) {
			ChangeTimetable(v, v->cur_timetable_order_index, time_to_set, MTF_WAIT_TIME, autofilling);
		}
	}

	if (v->cur_real_order_index == first_manual_order && travelling) {
		/* If we just started we would have returned earlier and have not reached
		 * this code. So obviously, we have completed our round: So turn autofill
		 * off again. */
		v->vehicle_flags.Reset(VehicleFlag::AutofillTimetable);
		v->vehicle_flags.Reset(VehicleFlag::AutofillPreserveWaitTime);
	} else if (autofilling) {
		if (!set_scheduled_dispatch) v->lateness_counter = 0;
		return;
	}

	uint timetabled = travel_field ? real_timetable_order->GetTimetabledTravel() :
			real_timetable_order->GetTimetabledWait();

	/* Update the timetable to gradually shift order times towards the actual travel times. */
	if (timetabled != 0 && v->vehicle_flags.Test(VehicleFlag::AutomateTimetable)) {
		int32_t new_time;
		if (travelling) {
			new_time = time_taken;
			if (new_time > (int32_t)timetabled * 4 && new_time > (int32_t)timetabled + 3000 && !(real_timetable_order->IsType(OT_GOTO_DEPOT) && real_timetable_order->GetDepotOrderType().Test(OrderDepotTypeFlag::Service))) {
				/* Possible jam, clear time and restart timetable for all vehicles.
				 * Otherwise we risk trains blocking 1-lane stations for long times. */
				ChangeTimetable(v, v->cur_timetable_order_index, 0, travel_field ? MTF_TRAVEL_TIME : MTF_WAIT_TIME, false);
				if (!v->vehicle_flags.Test(VehicleFlag::ScheduledDispatch)) {
					for (Vehicle *v2 = v->FirstShared(); v2 != nullptr; v2 = v2->NextShared()) {
						/* Clear VehicleFlag::TimetableStarted but do not clear VehicleFlag::SeparationActive */
						v2->vehicle_flags.Reset(VehicleFlag::TimetableStarted);
						v2->lateness_counter = 0;
					}
				}
				SetTimetableWindowsDirty(v);
				return;
			} else if (new_time >= (int32_t)timetabled / 2) {
				/* Compute running average, with sign conversion to avoid negative overflow.
				 * This is biased to favour negative adjustments */
				if (new_time < (int32_t)timetabled) {
					new_time = ((int32_t)timetabled * 3 + new_time * 2 + 2) / 5;
				} else {
					new_time = ((int32_t)timetabled * 9 + new_time + 5) / 10;
				}
			} else {
				/* new time is less than half the old time, set value directly */
			}
		} else {
			new_time = time_loading;
			/* Compute running average, with sign conversion to avoid negative overflow.
			 * This is biased to favour positive adjustments */
			if (new_time > (int32_t)timetabled) {
				new_time = ((int32_t)timetabled * 3 + new_time * 2 + 2) / 5;
			} else {
				new_time = ((int32_t)timetabled * 9 + new_time + 5) / 10;
			}
		}

		if (new_time < 1) new_time = 1;
		if (new_time != (int32_t)timetabled) {
			ChangeTimetable(v, v->cur_timetable_order_index, new_time, travel_field ? MTF_TRAVEL_TIME : MTF_WAIT_TIME, true);
			timetabled = travel_field ? real_timetable_order->GetTimetabledTravel() : real_timetable_order->GetTimetabledWait();
		}
	} else if (timetabled == 0 && v->vehicle_flags.Test(VehicleFlag::AutomateTimetable)) {
		/* Add times for orders that are not yet timetabled, even while not autofilling */
		const int32_t new_time = travelling ? time_taken : time_loading;
		if (travel_field) {
			ChangeTimetable(v, v->cur_timetable_order_index, new_time, MTF_TRAVEL_TIME, true);
			timetabled = real_timetable_order->GetTimetabledTravel();
		} else {
			ChangeTimetable(v, v->cur_timetable_order_index, new_time, MTF_WAIT_TIME, true);
			timetabled = real_timetable_order->GetTimetabledWait();
		}
	}

	bool is_timetabled = travel_field ? real_timetable_order->IsTravelTimetabled() :
			real_timetable_order->IsWaitTimetabled();

	/* Vehicles will wait at stations if they arrive early even if they are not
	 * timetabled to wait there, so make sure the lateness counter is updated
	 * when this happens. */
	if (timetabled == 0 && !is_timetabled && (travelling || v->lateness_counter >= 0)) return;

	if (set_scheduled_dispatch) {
		// do nothing
	} else if (v->vehicle_flags.Test(VehicleFlag::TimetableSeparation) && v->vehicle_flags.Test(VehicleFlag::TimetableStarted)) {
		v->current_order_time = time_taken;
		v->current_loading_time = time_loading;
		UpdateSeparationOrder(v);
		v->current_order_time = 0;
		v->current_loading_time = 0;
	} else if (!real_timetable_order->HasNoTimetableTimes()) {
		/* Orders that cannot carry timetable times (decouple markers, wait-for-
		 * couple orders, slot/counter/label orders) have no timetabled duration
		 * to settle against: their IsTravelTimetabled()/IsWaitTimetabled() only
		 * pretend to be timetabled in order to lock the timetable fields.
		 * Without this check the actual time spent is charged in full to the
		 * lateness counter, e.g. the whole inbound leg of a wait-for-couple
		 * order. */
		v->lateness_counter -= (timetabled - time_taken);
	}

	/* When we are more late than this timetabled bit takes we (somewhat expensively)
	 * check how many ticks the (fully filled) timetable has. If a timetable cycle is
	 * shorter than the amount of ticks we are late we reduce the lateness by the
	 * length of a full cycle till lateness is less than the length of a timetable
	 * cycle. When the timetable isn't fully filled the cycle will be INVALID_TICKS. */
	if (v->lateness_counter > (int)timetabled) {
		Ticks cycle = GetEffectiveTimetableTotalDuration(v->orders, 0);
		if (cycle != INVALID_TICKS && v->lateness_counter > cycle) {
			if (cycle == 0) {
				v->lateness_counter = 0;
			} else {
				v->lateness_counter %= cycle;
			}
		}
	}

	SetTimetableWindowsDirty(v);
}
