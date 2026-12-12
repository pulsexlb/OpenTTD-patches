/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file debug_port.h Main-thread interface for the local debug service. */
#ifndef DEBUG_PORT_H
#define DEBUG_PORT_H

#include <cstdint>

namespace DebugPort {

/** Plain values and static literals only. Never publish a pointer to game data. */
struct Snapshot {
	const char *role = "starting";
	const char *mode = "starting";
	bool networked = false;
	bool paused = false;
	int64_t tick = 0;
	uint32_t frame = 0;
};

struct RecordingStatus {
	bool native;
	bool failed;
	bool tool_active;
	uint32_t trains;
	uint64_t events;
};

RecordingStatus GetRecordingStatus();
void OpenCaptureDirectory();
void Start();
void StartAuthorizedClient();
bool HasFleetScanner();
void Stop();
bool Enabled();
uint16_t ListeningPort();
void Publish(Snapshot snapshot);

} // namespace DebugPort
#endif
