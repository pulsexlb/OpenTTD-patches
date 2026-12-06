/** @file cargopacket_fare.h Passenger fare allocation shared by booking and savegame loading. */
#ifndef CARGOPACKET_FARE_H
#define CARGOPACKET_FARE_H

#include <cstdint>
#include <vector>

/** Keys below FARE_OPERATOR are planned locked alighting stations; FARE_LEG_PENDING marks a planned pending (untimed) leg;
 * keys in [FARE_OPERATOR, FARE_LEG_PENDING) identify legacy completed carrier shares. */
static constexpr uint32_t FARE_OPERATOR = 1U << 16;
static constexpr uint32_t FARE_LEG_PENDING = 1U << 18;
static constexpr uint32_t FARE_STATION_MASK = (1U << 16) - 1;

/** Repair wrapped negative shares while preserving the locked fare and itinerary order. */
bool RepairWrappedPassengerFareShares(std::vector<uint32_t> &shares, int32_t fare);

#endif /* CARGOPACKET_FARE_H */
