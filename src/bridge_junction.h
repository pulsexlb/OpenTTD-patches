/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_junction.h Mid-bridge rail junctions represented as floating custom bridge heads. */

#ifndef BRIDGE_JUNCTION_H
#define BRIDGE_JUNCTION_H

#include <map>

#include "command_type.h"
#include "direction_type.h"
#include "rail_type.h"
#include "tile_type.h"
#include "track_type.h"

struct Train;

/**
 * A switch/crossover node sitting on a rail bridge middle tile.
 * Ground _m[tile] stays untouched; the physical bridge ramps remain valid
 * TileType::TunnelBridge endpoints returned by GetNorthernBridgeEnd() /
 * GetSouthernBridgeEnd().
 */
struct BridgeJunction {
	TileIndex tile = INVALID_TILE;
	uint8_t height = 0;                   ///< Deck elevation (matches GetBridgeHeight(ramp)).
	Axis axis = Axis::X;                  ///< Axis of the underlying straight bridge.
	TrackBits tracks = TRACK_BIT_NONE;    ///< Laid tracks on this deck tile (always includes axial track).
	TrackBits reserved = TRACK_BIT_NONE;  ///< Non-overlapping reserved track bits on this deck tile.
	uint8_t seg_reserved = 0;             ///< DiagDirection bitmask of reserved axial bridge segments leaving this tile.
};

extern std::map<TileIndex, BridgeJunction> _bridge_junctions;

inline bool HasBridgeJunction(TileIndex tile)
{
	return !_bridge_junctions.empty() && _bridge_junctions.contains(tile);
}

inline BridgeJunction *GetBridgeJunction(TileIndex tile)
{
	if (_bridge_junctions.empty()) return nullptr;
	const auto it = _bridge_junctions.find(tile);
	return it == _bridge_junctions.end() ? nullptr : &it->second;
}

inline const BridgeJunction *GetBridgeJunctionConst(TileIndex tile)
{
	if (_bridge_junctions.empty()) return nullptr;
	const auto it = _bridge_junctions.find(tile);
	return it == _bridge_junctions.end() ? nullptr : &it->second;
}

TrackBits GetBridgeJunctionTrackBits(TileIndex tile);
TrackBits GetBridgeJunctionReservedTrackBits(TileIndex tile);
uint8_t GetBridgeJunctionHeight(TileIndex tile);
bool IsBridgeJunctionSegmentReserved(TileIndex from, DiagDirection dir);
/** Deprecated compatibility shim backed by the bridge deck reservation ledger. */
void SetBridgeJunctionSegmentReserved(TileIndex from, DiagDirection dir, bool reserved);
bool TryReserveBridgeJunctionTrack(TileIndex tile, Track track);
void UnreserveBridgeJunctionTrack(TileIndex tile, Track track);

/** True when a non-axial track on `j` connects across `side` to a matching adjacent bridge junction. */
bool IsBridgeJunctionConnectionSide(const BridgeJunction &j, DiagDirection side);
/** True when `from` (a bridge junction) can hand off a train across `exitdir` to an adjacent bridge junction `to`. */
bool CanConnectBridgeJunctions(TileIndex from, DiagDirection exitdir, TileIndex to);
/** Return the track bits on `j.tile` that touch its `side` edge. */
TrackBits GetBridgeJunctionSideTrackBits(const BridgeJunction &j, DiagDirection side);

/**
 * Find the next rail bridge segment endpoint (real ramp or floating junction)
 * starting from `from` along `dir`.
 * @pre IsRailBridgeHeadTile(from) || HasBridgeJunction(from)
 */
TileIndex GetBridgeRailSegmentEnd(TileIndex from, DiagDirection dir);

/** True if no visible train occupies `tile` at bridge elevation `height`. */
bool HasTrainOnBridgeTile(TileIndex tile, uint8_t height);
/** True if no visible train occupies any interior tile strictly between `a` and `b`. */
bool IsBridgeRailSegmentFree(TileIndex a, TileIndex b);
/** True if any bridge junction exists strictly between `ramp_n` and `ramp_s` (inclusive of middle tiles). */
bool BridgeHasJunctions(TileIndex ramp_n, TileIndex ramp_s);
/** True if the logical bridge sub-segment containing middle `tile` currently holds a reservation. */
bool IsBridgeRailMiddleTileReserved(TileIndex tile, TileIndex ramp_n, TileIndex ramp_s);
/** Clear any bridge junctions belonging to the bridge between `ramp_n` and `ramp_s`. */
void ClearBridgeJunctionsOnSpan(TileIndex ramp_n, TileIndex ramp_s);
/** Check whether bridge junctions block demolishing the bridge between `ramp_n` and `ramp_s`. */
CommandCost EnsureBridgeJunctionsFreeForDemolish(TileIndex ramp_n, TileIndex ramp_s);
/** Clear all bridge junctions (called on new game / load reset). */
void ClearBridgeJunctions();
bool HasAnyBridgeJunctions();
/** Validate a loaded BridgeJunction record; returns nullptr when valid, otherwise an error message. */
const char *ValidateBridgeJunctionForLoad(const BridgeJunction &j);
/** Validate and insert a loaded BridgeJunction record; returns nullptr on success. */
const char *InsertLoadedBridgeJunction(const BridgeJunction &j);

/** Track choices reachable on a junction when travelling from `enterdir` onto `tile`. */
TrackdirBits GetBridgeJunctionReachableTrackdirs(TileIndex tile, DiagDirection enterdir);
/** Choose the outgoing trackdir on a bridge junction for `train` entering from `enterdir`. */
Trackdir ChooseBridgeJunctionTrackdir(const Train *train, TileIndex tile, DiagDirection enterdir);

/** Precomputed catenary wire and pylon placement for a floating bridge junction. */
struct BridgeJunctionCatenaryLayout {
	TrackBits diagonal_wires = TRACK_BIT_NONE;     ///< Non-axial tracks that need full overhead wire sprites.
	bool draw_north_pylon = false;                 ///< True when the periodic northern pylon should be drawn.
	Direction north_pylon_dir = Direction::Invalid;
	bool draw_south_pylon = false;                 ///< True when the terminal southern pylon should be drawn.
	Direction south_pylon_dir = Direction::Invalid;
};

/**
 * Compute overhead wire tracks and pylon placement for a floating bridge junction.
 * Flips the pylon away from a connected lateral side onto the free outer edge,
 * and suppresses it when both lateral sides connect to neighbouring junctions.
 */
BridgeJunctionCatenaryLayout ComputeBridgeJunctionCatenaryLayout(const BridgeJunction &junction, uint num, uint length, bool tlg_flip);

/** Build or remove a switch/crossover track on a rail bridge middle tile. */
CommandCost CmdBridgeJunctionTrack(DoCommandFlags flags, TileIndex tile, RailType railtype, Track track, bool remove);
/** Build or remove continuous deck tracks across parallel rail bridges at the same elevation. */
CommandCost CmdBridgeJunctionTrackDrag(DoCommandFlags flags, TileIndex start_tile, TileIndex end_tile, RailType railtype, Track track, bool remove);

#endif /* BRIDGE_JUNCTION_H */
