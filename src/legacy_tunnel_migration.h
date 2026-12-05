/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef LEGACY_TUNNEL_MIGRATION_H
#define LEGACY_TUNNEL_MIGRATION_H

#include "tunnel_map.h"
#include <set>

/* Events may be pending at a save or multiplayer snapshot boundary. */
extern std::set<TunnelID> _legacy_tunnel_migration_retries;

void QueueLegacyTunnelMigrationOnRailRelease(TileIndex tile);

#endif
