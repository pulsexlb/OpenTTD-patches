/** @file legacy_passenger_fare_sl.h Save-only compatibility for archived fare settings. */
#ifndef LEGACY_PASSENGER_FARE_SL_H
#define LEGACY_PASSENGER_FARE_SL_H

#include "../legacy_passenger_fare.h"
#include "saveload.h"

template <class Owner, auto GetSeats>
struct LegacyFareSeatsHandler final : TypedSaveLoadStructHandler<LegacyFareSeatsHandler<Owner, GetSeats>, Owner> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad entries[] = {
			NSLT("name", SLE_SSTR(LegacyFareSeat, name, SLE_STR)),
			NSLT("percent", SLE_VAR(LegacyFareSeat, percent, SLE_UINT16)),
			NSLT("builtin", SLE_VAR(LegacyFareSeat, builtin, SLE_UINT8)),
			NSLT("selected", SLE_VAR(LegacyFareSeat, selected, SLE_BOOL)),
		};
		return entries;
	}

	void Save(Owner *owner) const override
	{
		auto &seats = GetSeats(*owner);
		SlSetStructListLength(seats.size());
		for (auto &seat : seats) SlObjectSaveFiltered(&seat, this->GetLoadDescription());
	}

	void Load(Owner *owner) const override
	{
		auto &seats = GetSeats(*owner);
		seats.resize(SlGetStructListLength(256));
		size_t selected = 0;
		for (auto &seat : seats) {
			SlObjectLoadFiltered(&seat, this->GetLoadDescription());
			if (seat.percent > 500 || seat.builtin > 3 || (seat.name.empty() && seat.builtin == 3)) SlErrorCorrupt("Invalid archived fare comfort level");
			selected += seat.selected;
		}
		if (!seats.empty() && selected != 1) SlErrorCorrupt("Invalid archived fare level selection");
	}

	void LoadCheck(Owner *owner) const override { this->Load(owner); }
};

#endif
