/* SPDX-License-Identifier: GPL-2.0-or-later */

/** @file bridge_junction_visual.h Headless visual verification harness for mid-bridge rail junctions. */

#ifndef BRIDGE_JUNCTION_VISUAL_H
#define BRIDGE_JUNCTION_VISUAL_H

#include <string>
#include <string_view>

/** Build a deterministic test layout and dump PNG screenshots, bbox overlays, and metrics.json. */
bool RunBridgeJunctionVisualTest(std::string_view out_dir, std::string &error);

#endif /* BRIDGE_JUNCTION_VISUAL_H */
