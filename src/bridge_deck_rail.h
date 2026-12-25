/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_deck_rail.h Ground-aligned virtual track and PBS reservation layer for bridge decks. */

#ifndef BRIDGE_DECK_RAIL_H
#define BRIDGE_DECK_RAIL_H

#include <map>

#include "track_type.h"
#include "direction_type.h"
#include "tile_type.h"
#include "vehicle_type.h"

struct Train;

/**
 * Per-tile virtual rail state on a bridge middle tile.
 * Mirrors ground tile+trackdir semantics without touching the ground tile below the bridge.
 */
struct BridgeDeckRail {
	TrackBits tracks = TRACK_BIT_NONE;        ///< Laid tracks on the bridge deck at this tile.
	TrackBits reserved = TRACK_BIT_NONE;      ///< Reserved track bits (subset of tracks).
	uint8_t reserved_dirs = 0;               ///< DiagDirection bitmask of booked travel directions.
	VehicleID owner = VehicleID::Invalid();   ///< Primary consist holding the reservation on this tile.
};

extern std::map<TileIndex, BridgeDeckRail> _bridge_deck_rail;

bool IsBridgeDeckRailTile(TileIndex tile); ///< True for bridge middle tiles (not ramps) carrying rail (plain, junction, signal, or platform).
TrackBits GetBridgeDeckTrackBits(TileIndex tile);
TrackBits GetBridgeDeckReservedTrackBits(TileIndex tile);
uint8_t GetBridgeDeckReservedDirs(TileIndex tile);
VehicleID GetBridgeDeckReservationOwner(TileIndex tile);

/** Unified reservation/unreservation primitives (mirroring TryReserveRailTrackdir / UnreserveRailTrackdir). */
bool TryReserveBridgeDeckTrackdir(const Train *v, TileIndex tile, Trackdir td);
void UnreserveBridgeDeckTrackdir(TileIndex tile, Trackdir td);
void UnreserveBridgeDeckTrackdirIfOwner(TileIndex tile, Trackdir td, VehicleID owner);
void ReleaseBridgeDeckReservationsForOwner(VehicleID owner);

/** Recompute BridgeJunction::reserved/seg_reserved and BridgeSignal::seg_reserved/states from the canonical ledger. */
void SyncBridgeDeckNodeMirrors(TileIndex tile);

/** Clear ledger entries on a bridge span (bridge demolished or span cleared). */
void ClearBridgeDeckRailOnSpan(TileIndex ramp_n, TileIndex ramp_s);

/** Rebuild clean ledger state after loading a savegame: drop stale persisted reservations. */
void ReconcileLoadedBridgeDeckReservations();

#endif /* BRIDGE_DECK_RAIL_H */
