/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_signal.h Physical single-tile PBS signals on rail bridge decks. */

#ifndef BRIDGE_SIGNAL_H
#define BRIDGE_SIGNAL_H

#include <map>

#include "command_type.h"
#include "direction_type.h"
#include "rail_type.h"
#include "signal_type.h"
#include "tile_type.h"
#include "track_type.h"

/**
 * A physical single-tile PBS signal sitting on a rail bridge middle tile.
 * Ground _m[tile] and physical bridge ramps stay untouched.
 */
struct BridgeSignal {
	TileIndex tile = INVALID_TILE;
	uint8_t height = 0;                               ///< Deck elevation (matches GetBridgeHeight(ramp)).
	Axis axis = Axis::X;                              ///< Axis of the underlying straight bridge.
	SignalType type = SignalType::Path;               ///< Only SignalType::Path or SignalType::PathOneWay.
	SignalVariant variant = SignalVariant::Electric;  ///< Electric or Semaphore.
	uint8_t style = 0;                                ///< NewSignalStyle index (0 = default).
	uint8_t present = 0;                              ///< Bitmask using SignalAlongTrackdir() for axial trackdirs.
	uint8_t states = 0;                               ///< SignalState bitmask (bit set = Green, clear = Red).
	uint8_t seg_reserved = 0;                         ///< DiagDirection bitmask of reserved axial bridge sub-segments leaving this tile.
};

extern std::map<TileIndex, BridgeSignal> _bridge_signals;

inline bool HasBridgeSignal(TileIndex tile)
{
	return !_bridge_signals.empty() && _bridge_signals.contains(tile);
}

inline BridgeSignal *GetBridgeSignal(TileIndex tile)
{
	if (_bridge_signals.empty()) return nullptr;
	const auto it = _bridge_signals.find(tile);
	return it == _bridge_signals.end() ? nullptr : &it->second;
}

inline const BridgeSignal *GetBridgeSignalConst(TileIndex tile)
{
	if (_bridge_signals.empty()) return nullptr;
	const auto it = _bridge_signals.find(tile);
	return it == _bridge_signals.end() ? nullptr : &it->second;
}

/** True when `sigtype` is a valid physical bridge deck signal type (strictly PBS only). */
inline bool IsBridgeDeckSignalTypeAllowed(SignalType sigtype)
{
	return sigtype == SignalType::Path || sigtype == SignalType::PathOneWay;
}

/** True if `tile` has a physical bridge deck signal facing `td`. */
bool HasBridgeSignalOnTrackdir(TileIndex tile, Trackdir td);
/** True if `tile` has a one-way PBS bridge deck signal blocking travel along `td`. */
bool HasBridgeOnewaySignalBlockingTrackdir(TileIndex tile, Trackdir td);
/** Get current signal state (Red/Green) on a bridge deck signal facing `td`. */
SignalState GetBridgeSignalStateByTrackdir(TileIndex tile, Trackdir td);
/** Set current signal state (Red/Green) on a bridge deck signal facing `td`. */
void SetBridgeSignalStateByTrackdir(TileIndex tile, Trackdir td, SignalState state);

/** Check or set the logical sub-segment reservation flag leaving a bridge signal along `dir`.
 * Setter is a deprecated compatibility shim backed by the bridge deck reservation ledger. */
bool IsBridgeSignalSegmentReserved(TileIndex from, DiagDirection dir);
void SetBridgeSignalSegmentReserved(TileIndex from, DiagDirection dir, bool reserved);

/** Reserve/unreserve the approach or exit side of a physical bridge deck PBS signal.
 * Ground-aligned: the signal tile itself is one track; approach has no separate reservation. */
bool TryReserveBridgeSignalApproach(TileIndex tile, Trackdir td);
void UnreserveBridgeSignalApproach(TileIndex tile, Trackdir td);
bool TryReserveBridgeSignalExit(TileIndex tile, Trackdir td);
void UnreserveBridgeSignalExit(TileIndex tile, Trackdir td);
/** Try to reserve the onward bridge sub-segment past a red bridge deck signal for a waiting train. */
bool TryReserveBridgeSignalProceed(const struct Train *v, TileIndex sig_tile, Trackdir td);

/** True if any physical bridge deck signal exists strictly between `ramp_n` and `ramp_s`. */
bool BridgeHasSignals(TileIndex ramp_n, TileIndex ramp_s);
/** Clear all bridge deck signals on the span between `ramp_n` and `ramp_s` (updating infrastructure counts). */
void ClearBridgeSignalsOnSpan(TileIndex ramp_n, TileIndex ramp_s);
/** Check whether bridge deck signals block demolishing the bridge between `ramp_n` and `ramp_s`. */
CommandCost EnsureBridgeSignalsFreeForDemolish(TileIndex ramp_n, TileIndex ramp_s);
/** Clear all bridge deck signals (called on new game / load reset). */
void ClearBridgeSignals();
bool HasAnyBridgeSignals();

/** Number of signal directions (faces) represented by one bridge signal. */
uint GetBridgeSignalInfrastructureCount(const BridgeSignal &s);
/** Number of signal directions on the middle tiles strictly between two bridge ramps. */
uint CountBridgeSignalsOnSpan(TileIndex ramp_n, TileIndex ramp_s);

/** Validate a loaded BridgeSignal record; returns nullptr when valid, otherwise an error message. */
const char *ValidateBridgeSignalForLoad(const BridgeSignal &s);
/** Validate and insert a loaded BridgeSignal record; returns nullptr on success. */
const char *InsertLoadedBridgeSignal(const BridgeSignal &s);

/** Build, flip, convert, or remove a single physical PBS signal on a rail bridge middle tile. */
CommandCost CmdBridgeSignal(DoCommandFlags flags, TileIndex tile, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style, bool remove, bool convert);
/** Drag-fill or drag-remove physical PBS signals along a rail bridge middle span. */
CommandCost CmdBridgeSignalDrag(DoCommandFlags flags, TileIndex start_tile, TileIndex end_tile, SignalType sigtype, SignalVariant sigvar, uint8_t signal_style, bool remove, uint8_t signal_density);

#endif /* BRIDGE_SIGNAL_H */
