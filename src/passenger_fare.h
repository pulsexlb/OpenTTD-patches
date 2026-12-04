/** @file passenger_fare.h Passenger tariffs. Stored values are one plus their displayed value; zero inherits. */
#ifndef PASSENGER_FARE_H
#define PASSENGER_FARE_H

#include <array>
#include <cstdint>

struct PassengerTariff {
	/** A tariff is one per-tile rate; the enum stays so the fare window and the
	 *  commands can address that single value like they used to address bands. */
	enum Field : uint8_t { PerTile, Fields };
	std::array<uint16_t, Fields> values{};
	uint16_t template_id = 0; ///< Company template selected by this vehicle, one-based. Zero uses its usual tariff.
	/** The default carries the value that the cargo payment rate for passengers produces. */
	static constexpr std::array<uint16_t, Fields> defaults{39};
	static constexpr std::array<uint16_t, Fields> maxima{1000};
	bool Active() const { return *this != PassengerTariff{}; }
	bool operator==(const PassengerTariff &) const = default;
	uint Get(Field f, const PassengerTariff &company, const PassengerTariff *schedule = nullptr) const
	{
		if (values[f]) return values[f] - 1;
		if (schedule && schedule->values[f]) return schedule->values[f] - 1;
		return company.values[f] ? company.values[f] - 1 : defaults[f];
	}

	/**
	 * Fare for one passenger over this distance, in hundredths of the base currency.
	 *
	 * @c aging_period is how many ticks a unit of cargo takes to age in the
	 * carrying wagon; a shorter period makes the fare decay faster over the
	 * journey. Operators that want a premium service raise their per-tile rate
	 * instead of relying on a speed multiplier.
	 */
	uint64_t Price(uint distance, uint aging_period, const PassengerTariff &company, const PassengerTariff *schedule = nullptr) const;
};

/** Operations on a company's named fare templates. The values are stable because
 *  they travel in the command payload. */
enum FareTemplateAction : uint8_t { FTA_CREATE = 5, FTA_RENAME, FTA_FIELD };

#endif
