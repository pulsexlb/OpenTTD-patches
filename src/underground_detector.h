/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UNDERGROUND_DETECTOR_H
#define UNDERGROUND_DETECTOR_H

#include "underground_rail.h"
#include "vehicle_type.h"
#include "tracerestrict_id_type.h"
#include <map>

/** Selected native route blocked behind another train at a directed detector.
 * This record owns neither a slot nor any piece of track. */
struct UndergroundDetectorApproach {
	TileIndex entry, destination;
	uint16_t order_index, order_destination;
	uint8_t order_type;
};
extern std::map<VehicleID, UndergroundDetectorApproach> _underground_detector_approaches;
void RecordBlockedDetectorApproach(const Train *train, const std::vector<UndergroundRouteStep> &route);
bool IsPredictedDetectorTarget(const Train *train, TraceRestrictSlotID slot);

/** Read only interpreter contexts for detector announcements and departure holds. */
struct TraceRestrictWaitPrediction {
	TraceRestrictSlotID detector_slot = TraceRestrictSlotID::Invalid();
	bool matched = false;
};
#endif
