/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file network_sync.h Variables and function used for network sync tracking. */

#ifndef NETWORK_SYNC_H
#define NETWORK_SYNC_H

#include "../3rdparty/cpp-ring-buffer/ring_buffer.hpp"

/* Sync debugging */
struct NetworkSyncRecord {
	uint32_t frame;
	uint32_t seed_1;
	uint64_t state_checksum;
};
extern jgr::ring_buffer<NetworkSyncRecord> _network_sync_records;
extern jgr::ring_buffer<uint> _network_sync_record_counts;
extern bool _record_sync_records;
/** Frames retained by a client for desync reporting; must be <= the server's window. */
inline constexpr size_t SYNC_CLIENT_HISTORY_FRAMES = 1024;
/** Frames retained by the server so it can compare all records sent by a client. */
inline constexpr size_t SYNC_SERVER_HISTORY_FRAMES = 2048;
/** Sync checks missed because the client had not reached the announced sync frame yet. */
extern uint32_t _network_sync_missed_checks;

/** Bytes needed to encode one sync-history frame (its record count plus its records). */
inline size_t SyncHistoryFrameBytes(uint32_t record_count)
{
	return sizeof(uint32_t) + static_cast<size_t>(record_count) * (2 * sizeof(uint32_t) + sizeof(uint64_t));
}

/**
 * Number of newest frames of the sync history that fit into \a max_bytes.
 * The ClientDesyncSyncData packet has a uint32 frame count followed by, for each
 * frame, a uint32 record count and its records; the oldest frames are dropped first.
 */
inline size_t SyncHistoryFramesThatFit(const jgr::ring_buffer<uint> &record_counts, size_t max_bytes)
{
	size_t frames = 0;
	size_t used = 0;
	for (size_t i = record_counts.size(); i > 0; --i) {
		const size_t frame_bytes = SyncHistoryFrameBytes(record_counts[i - 1]);
		if (used + frame_bytes > max_bytes) break;
		used += frame_bytes;
		++frames;
	}
	return frames;
}

enum NetworkSyncRecordEvents : uint32_t {
	NSRE_BEGIN,
	NSRE_CMD,
	NSRE_CALDATE_INC,
	NSRE_ECONDATE_INC,
	NSRE_AUX_TILE,
	NSRE_TILE,
	NSRE_TOWN,
	NSRE_TREE,
	NSRE_STATION,
	NSRE_INDUSTRY,
	NSRE_PRE_DATES,
	NSRE_PRE_COMPANY_STATE,
	NSRE_VEH_PERIODIC,
	NSRE_VEH_LOAD_UNLOAD,
	NSRE_VEH_EFFECT,
	NSRE_VEH_TRAIN,
	NSRE_VEH_ROAD,
	NSRE_VEH_AIR,
	NSRE_VEH_SHIP,
	NSRE_VEH_OTHER,
	NSRE_VEH_SELL,
	NSRE_VEH_TBTR,
	NSRE_VEH_AUTOREPLACE,
	NSRE_VEH_REPAIR,
	NSRE_COUPLE,
	NSRE_FRAME_DONE,
	NSRE_LAST,
};

void RecordSyncEventData(NetworkSyncRecordEvents event);
const char *GetSyncRecordEventName(NetworkSyncRecordEvents event);

inline void RecordSyncEvent(NetworkSyncRecordEvents event)
{
	if (_record_sync_records) {
		RecordSyncEventData(event);
	}
}

#endif /* NETWORK_SYNC_H */
