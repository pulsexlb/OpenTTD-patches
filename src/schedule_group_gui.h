/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file schedule_group_gui.h Hierarchical schedule entries shared by vehicle order pickers. */
#ifndef SCHEDULE_GROUP_GUI_H
#define SCHEDULE_GROUP_GUI_H

#include "order_base.h"
#include "string_func.h"
#include <algorithm>
#include <map>
#include <set>
#include <vector>

/** Localised fallback for unnamed schedules. Search the same text that is drawn. */
std::string GetOrderListDisplayName(const OrderList *ol);

struct ScheduleTreeEntry {
	const OrderList *order_list; ///< Schedule or group to display.
	uint depth; ///< Indentation depth in the schedule hierarchy.
};

/** Visible schedules, own groups, and the ancestors of other companies' public schedules. */
inline std::set<OrderListID> GetVisibleScheduleEntries(Owner owner)
{
	std::set<OrderListID> visible;
	for (const OrderList *ol : OrderList::Iterate()) {
		if (!ol->IsVisibleToCompany(owner) && !(ol->IsScheduleGroup() && ol->GetCompany() == owner)) continue;
		visible.insert(ol->index);
		for (OrderListID parent = ol->GetScheduleGroup(); parent != OrderListID::Invalid();) {
			const OrderList *group = OrderList::GetIfValid(parent);
			if (group == nullptr || !group->IsScheduleGroup() || group->GetCompany() != ol->GetCompany() || !visible.insert(parent).second) break;
			parent = group->GetScheduleGroup();
		}
	}
	return visible;
}

/**
 * Collect the schedule folders belonging to the tree @p owner may see.
 *
 * Folders have no public flag of their own (see #AreScheduleGroupsValid), so a folder of another
 * company is part of the tree exactly when a schedule below it is visible to @p owner. Marking the
 * folders this way keeps the grouping of a public schedule visible to the other companies instead
 * of dropping the schedule at the root.
 *
 * @param owner Company viewing the schedules.
 * @return Ids of the folders to show.
 */
inline std::set<OrderListID> GetVisibleScheduleGroups(Owner owner)
{
	std::set<OrderListID> groups;
	for (OrderListID id : GetVisibleScheduleEntries(owner)) {
		if (OrderList::Get(id)->IsScheduleGroup()) groups.insert(id);
	}
	return groups;
}

/**
 * Build the visible schedule tree, grouping siblings before sorting them by name.
 * @param owner Company viewing the schedules.
 * @param matches Optional set of matching entries, including their ancestors.
 * @param collapsed Optional set of groups whose children should be hidden.
 * @return Visible groups and schedules in display order.
 */
inline std::vector<ScheduleTreeEntry> GetVisibleScheduleTree(Owner owner, const std::set<OrderListID> *matches = nullptr, const std::set<OrderListID> *collapsed = nullptr)
{
	std::map<OrderListID, std::vector<const OrderList *>> children;
	for (OrderListID id : GetVisibleScheduleEntries(owner)) {
		const OrderList *ol = OrderList::Get(id);
		if (matches != nullptr && !matches->contains(ol->index)) continue;
		OrderListID parent = ol->GetScheduleGroup();
		children[parent].push_back(ol);
	}
	std::vector<ScheduleTreeEntry> result;
	std::vector<ScheduleTreeEntry> pending;
	auto append = [&](OrderListID parent, uint depth) {
		auto &items = children[parent];
		std::stable_sort(items.begin(), items.end(), [](const OrderList *a, const OrderList *b) {
			if (a->IsScheduleGroup() != b->IsScheduleGroup()) return a->IsScheduleGroup();
			int order = StrNaturalCompare(a->GetName(), b->GetName());
			return order != 0 ? order < 0 : a->index < b->index;
		});
		for (auto it = items.rbegin(); it != items.rend(); ++it) pending.push_back({*it, depth});
	};
	append(OrderListID::Invalid(), 0);
	while (!pending.empty()) {
		auto item = pending.back();
		pending.pop_back();
		result.push_back(item);
		if (item.order_list->IsScheduleGroup() && (collapsed == nullptr || !collapsed->contains(item.order_list->index))) append(item.order_list->index, item.depth + 1);
	}
	return result;
}

/** Shift takes priority over Ctrl, as it does in the slot picker. */
enum class SchedulePickerMode : uint8_t { Own, OtherCompanies, Recent };

constexpr SchedulePickerMode GetSchedulePickerMode(bool shift, bool ctrl, SchedulePickerMode fallback = SchedulePickerMode::Own)
{
	if (shift) return SchedulePickerMode::OtherCompanies;
	if (ctrl) return SchedulePickerMode::Recent;
	return fallback;
}

/* Shared by the two order editors. Cleared alongside the local slot history. */
void RecordRecentSchedule(OrderListID id);
void EraseRecentSchedule(OrderListID id);
std::vector<OrderListID> GetRecentSchedules();

/** A company heading is never a schedule, even when their numeric IDs coincide. */
struct SchedulePickerRow {
	OrderListID id;
	Owner company;
	uint depth;

	bool IsHeading() const { return this->id == OrderListID::Invalid(); }
};

/** Use the same company sections and visible folder hierarchy in both schedule pickers. */
inline std::vector<SchedulePickerRow> GetSchedulePickerRows(Owner owner, SchedulePickerMode mode,
		const std::set<OrderListID> *matches = nullptr, const std::set<OrderListID> *collapsed = nullptr)
{
	std::vector<SchedulePickerRow> rows;
	if (mode == SchedulePickerMode::Recent) {
		/* Keep most recently used order. Never walk the whole pool or include a private parent. */
		for (OrderListID id : GetRecentSchedules()) {
			const OrderList *ol = OrderList::GetIfValid(id);
			if (ol == nullptr || ol->GetCompany() != owner || !ol->IsVisibleToCompany(owner)) continue;
			if (matches != nullptr && !matches->contains(id)) continue;
			if (rows.empty()) rows.push_back({OrderListID::Invalid(), owner, 0});
			rows.push_back({id, owner, 0});
		}
		return rows;
	}

	std::map<Owner, std::vector<SchedulePickerRow>> companies;
	for (const ScheduleTreeEntry &entry : GetVisibleScheduleTree(owner, matches, collapsed)) {
		const Owner company = entry.order_list->GetCompany();
		if ((company == owner) != (mode == SchedulePickerMode::Own)) continue;
		companies[company].push_back({entry.order_list->index, company, entry.depth});
	}

	for (const auto &[company, items] : companies) {
		rows.push_back({OrderListID::Invalid(), company, 0});
		rows.insert(rows.end(), items.begin(), items.end());
	}
	return rows;
}

#endif /* SCHEDULE_GROUP_GUI_H */
