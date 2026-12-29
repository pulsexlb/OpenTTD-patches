/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file derived_state_digest.h Hashes of derived state which joining clients rebuild from a snapshot. */

#ifndef DERIVED_STATE_DIGEST_H
#define DERIVED_STATE_DIGEST_H

#include <array>
#include <cstdint>
#include <string>

/**
 * Digest of runtime caches that are not part of the regular sync checksum.
 *
 * A joining client rebuilds these from the saved snapshot in AfterLoadGame(),
 * while the server and already-connected clients maintain them incrementally.
 * Comparing this digest when a client finishes loading detects join-time cache
 * divergence long before it manifests as a seed or state-checksum desync.
 */
struct DerivedStateDigest {
	uint64_t triggers = 0;   ///< Station/road-stop trigger masks and per-station random bits.
	uint64_t stations = 0;   ///< Station layout, buried levels, bridge indexes, catchment, rect.
	uint64_t roadstops = 0;  ///< Road-stop entries, occupancy and drive-through state.
	uint64_t orders = 0;     ///< Order-list derived counters, shared chains, destination refcounts.
	uint64_t cargo = 0;      ///< Station/vehicle cargo caches, packet layout, waiting-ticket index.
	uint64_t vehicles = 0;   ///< Vehicle positions, states and cargo summaries.
	uint64_t vehicle_runtime = 0; ///< Vehicle timers, flags, random state, order indices and loading queues.
	uint64_t vehicle_caches = 0;  ///< Vehicle NewGRF/ground/train/aircraft caches (after normalization/join correction).
	uint64_t passengers = 0; ///< Persisted passenger route/miss caches.
	uint64_t tile_order = 0; ///< Deterministic digests of vehicle-per-tile-hash iteration order.

	static constexpr size_t FIELD_COUNT = 10;

	std::array<uint64_t, FIELD_COUNT> ToArray() const;
	static DerivedStateDigest FromArray(const std::array<uint64_t, FIELD_COUNT> &values);

	bool operator==(const DerivedStateDigest &other) const
	{
		return this->ToArray() == other.ToArray();
	}
	bool operator!=(const DerivedStateDigest &other) const { return !(*this == other); }

	/** Names of the fields which differ from the other digest, or "none". */
	std::string DifferenceSummary(const DerivedStateDigest &other) const;
};

/**
 * Compute the derived-state digest of the current game.
 *
 * This may lazily build the waiting-ticket and order-destination caches so that
 * the digest compares the same representation on both peers. It must only be
 * called while the game state is stable (e.g. before taking a network snapshot
 * and immediately after loading one).
 */
DerivedStateDigest ComputeDerivedStateDigest();

#endif /* DERIVED_STATE_DIGEST_H */
