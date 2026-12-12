/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file train_data.h Simulation-side Debug Port observations. */
#ifndef DEBUG_PORT_TRAIN_DATA_H
#define DEBUG_PORT_TRAIN_DATA_H

#include "debug_port.h"
#include <memory>
#include <optional>
#include <vector>

namespace DebugPort {

/** The last real speed calculation in the sampled game loop, never a replay. */
struct Limits {
	int strict = -1;
	int advisory = -1;
	int input_speed = 0;
	int64_t tick = 0;
	const char *strict_source = nullptr;
	const char *advisory_source = nullptr;

	void Note(const char *source, int cap, int advice)
	{
		if (cap != this->strict) this->strict_source = source;
		if (advice != this->advisory) this->advisory_source = source;
		this->strict = cap;
		this->advisory = advice;
	}
};

struct RoomCheck {
	int64_t tick;
	int remaining;
	int distance;
	int margin;
};

struct Piece {
	uint32_t tile;
	int entry_level;
	int exit_level;
	int direction;
};

struct TrainData {
	uint32_t id, company, unit, head, tail;
	int x, y, z, direction, speed, track, design, curve, rail;
	uint32_t order, destination, order_index;
	bool loading, stopped, stuck, crashed, adapting;
	bool head_buried, tail_buried, depot, structure;
	std::optional<int16_t> head_depot_level, tail_depot_level;
	int restriction, signal_restriction;
	Limits limits{};
	std::optional<RoomCheck> check;
	struct Lookahead {
		uint32_t end_tile;
		int remaining, horizon, retry_in;
		bool depot_end;
		std::optional<int> signal_in;
	};
	std::optional<Lookahead> pbs;
	struct Reservation {
		size_t first, end, route_size;
		uint32_t joined_exit;
		std::optional<Piece> start, last, next;
	};
	std::optional<Reservation> buried;
};

struct Fleet {
	Snapshot snapshot;
	uint64_t number;
	std::vector<TrainData> trains;
};

/* Game thread only. Only enable instrumentation for a requested sample. */
extern bool collecting;
void CancelTrainSample();
void BeginTrainSample(int64_t tick, uint32_t frame);
Limits &ObserveSpeed(uint32_t id, int speed, const char *initial);
void ObserveRoom(uint32_t id, int remaining, int distance, int margin);
std::shared_ptr<const Fleet> CaptureTrains(Snapshot snapshot);

} // namespace DebugPort
#endif
