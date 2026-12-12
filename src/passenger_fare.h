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
		static constexpr std::array<uint16_t, Fields> defaults{25};
		static constexpr std::array<uint16_t, Fields> maxima{1000};
			static constexpr uint REFERENCE_TICKS_PER_TILE = 32;
			bool Active() const { return *this != PassengerTariff{}; }
			bool operator==(const PassengerTariff &) const = default;
			uint Get(Field f, const PassengerTariff &company, const PassengerTariff *schedule = nullptr) const
			{
				if (values[f]) return values[f] - 1;
				if (schedule && schedule->values[f]) return schedule->values[f] - 1;
				return company.values[f] ? company.values[f] - 1 : defaults[f];
			}

			/**
			 * Fare for one passenger over a distance and travel time, in hundredths of the base currency.
			 *
			 * Uses effective distance (with optional marginal decay beyond the configured threshold),
			 * speed scaling (square root or linear relative to the configured reference pace), and
			 * the carrying vehicle's cargo aging period relative to CARGO_AGING_TICKS.
			 */
			uint64_t Price(uint distance, uint64_t travel_time, uint aging_period, const PassengerTariff &company, const PassengerTariff *schedule = nullptr) const;
			uint64_t Price(uint distance, uint aging_period, const PassengerTariff &company, const PassengerTariff *schedule = nullptr) const;
};

/** Configured reference travel ticks per tile (clamped to >= 1). */
uint PassengerFareReferenceTicks();

/** Apply linear lateness penalty to a locked fare per passenger; result may be negative. */
int32_t ApplyPassengerFareLatePenalty(int32_t locked_fare, int64_t late_ticks, uint aging_period);

/** Operations on a company's named fare templates. The values are stable because
 *  they travel in the command payload. */
enum FareTemplateAction : uint8_t { FTA_CREATE = 5, FTA_RENAME, FTA_FIELD };

#endif
