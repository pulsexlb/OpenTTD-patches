/** @file legacy_passenger_fare.h Archived settings from the pre-v15 fare format. */
#ifndef LEGACY_PASSENGER_FARE_H
#define LEGACY_PASSENGER_FARE_H

#include <array>
#include <cstdint>
#include <string>
#include <vector>

/** Distance bands, prices, comfort rates, speed bands, and selected class. */
using LegacyPassengerTariff = std::array<uint16_t, 16>;

/** Distance and comfort settings originally stored in a named fare template. */
using LegacyFareTemplateRates = std::array<uint16_t, 9>;

struct LegacyFareSeat {
	std::string name;
	uint16_t percent = 100;
	uint8_t builtin = 3;
	bool selected = false;
};

/** Save data only. New quotes use PassengerTariff, never these archived settings. */
struct LegacyScheduleFare {
	LegacyPassengerTariff tariff{};
	std::vector<LegacyFareSeat> seats;
};

#endif
