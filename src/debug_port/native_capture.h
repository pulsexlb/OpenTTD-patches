/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file native_capture.h Local recording of immutable client snapshots. */
#ifndef DEBUG_PORT_NATIVE_CAPTURE_H
#define DEBUG_PORT_NATIVE_CAPTURE_H

#include "train_data.h"
#include "../3rdparty/nlohmann/json.hpp"
#include <atomic>
#include <filesystem>
#include <functional>

namespace DebugPort {

struct CaptureStats {
	std::atomic<bool> recording{false};
	std::atomic<bool> failed{false};
	std::atomic<uint32_t> trains{0};
	std::atomic<uint64_t> events{0};
};

nlohmann::json ScanRow(const TrainData &train);
std::filesystem::path NativeDataDirectory();
bool LoadLocalKey(const std::filesystem::path &root, std::array<uint8_t, 32> &key);
void RecordNativeSession(const std::filesystem::path &run, const std::string &session, CaptureStats &stats,
		const std::function<std::shared_ptr<const Fleet>()> &next);

} // namespace DebugPort
#endif
