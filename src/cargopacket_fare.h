/** @file cargopacket_fare.h Passenger fare allocation shared by booking and savegame loading. */
#ifndef CARGOPACKET_FARE_H
#define CARGOPACKET_FARE_H

#include <cstdint>
#include <vector>

/** Repair wrapped negative shares while preserving the locked fare and itinerary order. */
bool RepairWrappedPassengerFareShares(std::vector<uint32_t> &shares, int32_t fare);

#endif /* CARGOPACKET_FARE_H */
