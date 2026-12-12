/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file native_capture.cpp Background incident recorder for an authorized game client. */
#include "../stdafx.h"
#include "native_capture.h"
#include "../3rdparty/monocypher/monocypher.h"

#include <charconv>
#include <ctime>
#include <deque>
#include <fstream>
#include <map>
#include <random>
#include <set>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "../safeguards.h"

namespace DebugPort {
namespace fs = std::filesystem;
using Json = nlohmann::json;

fs::path NativeDataDirectory()
{
#ifdef _WIN32
	const auto *base = _wgetenv(L"LOCALAPPDATA");
	if (base != nullptr && *base != 0 && fs::path(base).is_absolute()) return fs::path(base) / "PXP";
#else
	const auto *base = std::getenv("HOME");
	if (base != nullptr && fs::path(base).is_absolute()) return fs::path(base) / ".config" / "PXP";
#endif
	return {};
}

/** Share the per-user local key with the read-only tools. Never overwrite a malformed key. */
bool LoadLocalKey(const fs::path &root, std::array<uint8_t, 32> &key)
{
	if (!root.is_absolute()) return false;
	fs::create_directories(root);
	const auto path = root / "debug.key";
	if (!fs::exists(path)) {
		std::random_device rng;
		constexpr char hex[] = "0123456789abcdef";
		std::array<char, 64> text;
		for (auto &digit : text) digit = hex[rng() & 15];
#ifdef _WIN32
		HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) return false;
		DWORD length = 0;
		bool ok = WriteFile(file, text.data(), text.size(), &length, nullptr) && length == text.size();
		ok = CloseHandle(file) && ok;
#else
		int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0) return false;
		bool ok = write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
		ok = close(fd) == 0 && ok;
#endif
		crypto_wipe(text.data(), text.size());
		if (!ok) return false;
	}
	if (!fs::is_regular_file(fs::symlink_status(path)) || fs::file_size(path) != 64) return false;
#ifndef _WIN32
	struct stat info{};
	if (stat(path.c_str(), &info) != 0 || info.st_uid != geteuid() || (info.st_mode & 0077) != 0) return false;
#endif
	std::array<char, 64> text{};
	std::ifstream file(path, std::ios::binary);
	bool ok = static_cast<bool>(file.read(text.data(), text.size()));
	for (size_t i = 0; ok && i < key.size(); ++i) {
		const char *start = &text[i * 2];
		auto result = std::from_chars(start, start + 2, key[i], 16);
		ok = result.ec == std::errc{} && result.ptr == start + 2;
	}
	crypto_wipe(text.data(), text.size());
	return ok;
}

namespace {

constexpr size_t BEFORE = 32;
constexpr size_t AFTER = 48;
constexpr size_t CAPACITY = 128;
constexpr size_t QUARTER = CAPACITY / 4;

void Save(const fs::path &path, const std::string &data)
{
	auto temp = path;
	temp += ".tmp";
	std::ofstream file;
	file.exceptions(std::ios::badbit | std::ios::failbit);
	file.open(temp, std::ios::binary | std::ios::trunc);
	file.write(data.data(), data.size());
	file.close();
#ifdef _WIN32
	/* Readers may have a brief handle open on the previous index. */
	for (int i = 0; i < 20; ++i) {
		if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return;
		if (GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_ACCESS_DENIED) break;
		Sleep(2);
	}
	throw std::runtime_error("Unable to replace capture file");
#else
	fs::rename(temp, path);
#endif
}

std::string UtcNow()
{
	std::time_t raw = std::time(nullptr);
	std::tm utc{};
#ifdef _WIN32
	gmtime_s(&utc, &raw);
#else
	gmtime_r(&raw, &utc);
#endif
	char text[32]{};
	std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S+00:00", &utc);
	return text;
}

struct Observation {
	int64_t tick;
	uint32_t frame;
	uint64_t snapshot;
	TrainData train;
};

struct Incident {
	uint64_t id;
	size_t before;
	int peak, minimum;
	std::string classification = "suspected";
	Json triggers = Json::array();
	std::vector<Observation> samples;

	void Trigger(const char *kind, const Snapshot &stamp)
	{
		for (const auto &item : this->triggers) if (item["kind"] == kind) return;
		this->triggers.push_back({{"kind", kind}, {"tick", stamp.tick}, {"frame", stamp.frame}});
	}

	Json Export(const std::string &session, const char *state) const
	{
		const auto &first = this->samples[this->before];
		Json rows = Json::array();
		for (const auto &s : this->samples) {
			rows.push_back({{"tick", s.tick}, {"frame", s.frame}, {"snapshot", s.snapshot}, {"train", ScanRow(s.train)}});
		}
		return {{"session", session}, {"role", "client"}, {"id", this->id}, {"state", state},
				{"vehicle_id", first.train.id}, {"company", first.train.company}, {"unit", first.train.unit},
				{"trigger_tick", first.tick}, {"trigger_frame", first.frame}, {"before", this->before},
				{"peak_speed", this->peak}, {"min_speed", this->minimum}, {"classification", this->classification},
				{"triggers", this->triggers}, {"samples", std::move(rows)}};
	}
};

struct Track {
	std::deque<Observation> history;
	std::optional<Incident> active;
	bool latched = false;
	uint64_t seen = 0;
};

const char *Excluded(const TrainData &t)
{
	if (t.loading) return "loading";
	if (t.depot) return "depot";
	if (t.stopped) return "stopped";
	if (t.crashed) return "crashed";
	return nullptr;
}

bool Curve(const char *source, int cap, int peak, int speed)
{
	return source != nullptr && (std::string_view(source) == "curve" || std::string_view(source) == "curve_ahead") &&
			cap < peak && std::abs(cap - speed) <= 2;
}

struct Slot {
	size_t index;
	bool station, partial;
	const char *state;
	Incident event;
};

/** Only this thread touches the history. Serialize retained windows, never the entire live fleet. */
struct Recorder {
	const fs::path &run;
	const std::string &session;
	CaptureStats &stats;
	std::map<std::tuple<uint32_t, uint32_t, uint32_t>, Track> tracks;
	std::map<uint64_t, Slot> slots;
	std::set<size_t> dirty;
	uint64_t total = 0, stations = 0;
	size_t scheduled = 0, partial = 0;
	Json last = nullptr;

	Recorder(const fs::path &run, const std::string &session, CaptureStats &stats) :
			run(run), session(session), stats(stats) {}

	void Store(Track &track, const char *state)
	{
		if (!track.active) return;
		auto event = std::move(*track.active);
		track.active.reset();
		const bool station = event.classification == "station_stop" &&
				std::all_of(event.triggers.begin(), event.triggers.end(), [](const Json &trigger) {
					return trigger["kind"] == "speed_drop" || trigger["kind"] == "unexpected_stop";
				});
		if (station) ++this->stations;
		const bool incomplete = std::string_view(state) != "complete";
		const bool station_only = station && this->scheduled >= QUARTER;
		size_t index = this->slots.size() + 1;
		if (station_only || this->slots.size() >= CAPACITY) {
			const bool protect = incomplete && this->slots.size() - this->partial <= CAPACITY - QUARTER;
			auto old = std::find_if(this->slots.begin(), this->slots.end(), [&](const auto &item) {
				return (!station_only || item.second.station) && (!protect || item.second.partial);
			});
			if (old == this->slots.end() || old->first > event.id) return;
			index = old->second.index;
			this->scheduled -= old->second.station;
			this->partial -= old->second.partial;
			this->slots.erase(old);
		}
		this->scheduled += station;
		this->partial += incomplete;
		this->dirty.insert(index);
		const auto id = event.id;
		this->slots.emplace(id, Slot{index, station, incomplete, state, std::move(event)});
	}

	void Observe(Track &track, const Fleet &fleet, const TrainData &t)
	{
		const auto &stamp = fleet.snapshot;
		track.seen = fleet.number;
		auto &buf = track.history;
		const auto *previous = buf.empty() ? nullptr : &buf.back().train;
		const char *reason = Excluded(t);
		if (!reason && previous && previous->destination != t.destination) reason = "destination_changed";
		if (reason) {
			buf.clear();
			previous = nullptr;
		}
		int peak = 0;
		for (const auto &row : buf) peak = std::max(peak, row.train.speed);
		const bool dropping = previous && peak - t.speed >= 20 && (peak - t.speed) * 5 >= peak;
		const bool drop = dropping && (!track.latched || track.active);
		track.latched = dropping;
		const bool stop = previous && previous->speed > 0 && t.speed == 0;
		const bool gap = previous && previous->speed > 0 && previous->pbs && !previous->pbs->depot_end &&
				previous->pbs->remaining >= 32 && (!t.pbs || (!t.pbs->depot_end && t.pbs->remaining <= 0));
		const bool lost = previous && previous->buried && !t.buried && t.head_buried;
		if (!track.active && (drop || stop || gap || lost)) {
			auto &event = track.active.emplace();
			event.id = ++this->total;
			event.before = buf.size();
			event.peak = peak;
			event.minimum = t.speed;
			event.samples.reserve(buf.size() + 1 + AFTER);
			event.samples.assign(buf.begin(), buf.end());
		}
		Observation row{stamp.tick, stamp.frame, fleet.number, t};
		if (track.active) {
			auto &event = *track.active;
			event.samples.push_back(row);
			event.minimum = std::min(event.minimum, t.speed);
			if (drop) event.Trigger("speed_drop", stamp);
			if (stop) event.Trigger("unexpected_stop", stamp);
			if (gap) event.Trigger("pbs_gap", stamp);
			if (lost) event.Trigger("underground_claim_lost", stamp);
			auto &kind = event.classification;
			if (kind == "suspected" || kind == "curve_limit") {
				const auto &caps = t.limits;
				if (reason) {
					kind = reason;
				} else if (event.triggers.size() > 1) {
					kind = "suspected";
				} else if (event.triggers[0]["kind"] == "speed_drop" && caps.tick == stamp.tick &&
						(Curve(caps.strict_source, caps.strict, peak, t.speed) || Curve(caps.advisory_source, caps.advisory, peak, t.speed))) {
					kind = "curve_limit";
				}
			}
			if (t.loading) kind = "station_stop";
			if (event.samples.size() >= event.before + 1 + AFTER) this->Store(track, "complete");
		}
		if (!Excluded(t)) {
			if (buf.size() == BEFORE) buf.pop_front();
			buf.push_back(row);
		}
	}

	/** A static, local index remains usable without Python or a running game. */
	void WriteIndex(const char *state)
	{
		std::string html = R"(<!doctype html><html lang="zh-CN"><meta charset="utf-8"><title>PXP 列车记录</title>
<style>body{font:16px system-ui;color:#172942;background:#f4f7fc;margin:4%}table{background:white;border-collapse:collapse;width:100%}th,td{border-bottom:1px solid #dae1ec;padding:.65em;text-align:right}th{background:#23466c;color:white}a{color:#0867be}</style>
<h1>PXP 列车记录</h1><p>触发记录包含正常停车。点击编号查看采样数据，刷新页面更新列表。</p>)";
		html += "状态 " + std::string(state) + " · 列车 " + std::to_string(this->tracks.size()) +
				" · 累计触发 " + std::to_string(this->total) + " · 已保留 " + std::to_string(this->slots.size());
		html += "<table><tr><th>编号</th><th>公司</th><th>车号</th><th>触发帧</th><th>峰值</th><th>最低</th><th>分类</th><th>采样状态</th></tr>";
		for (auto it = this->slots.rbegin(); it != this->slots.rend(); ++it) {
			const auto &slot = it->second;
			const auto &e = slot.event;
			const auto &start = e.samples[e.before];
			html += "<tr><td><a href=\"event-" + std::to_string(10000 + slot.index).substr(1) +
					".json\">" + std::to_string(e.id) + "</a></td><td>" + std::to_string(start.train.company) +
					"</td><td>" + std::to_string(start.train.unit) + "</td><td>" + std::to_string(start.frame) +
					"</td><td>" + std::to_string(e.peak) + "</td><td>" + std::to_string(e.minimum) +
					"</td><td>" + e.classification + "</td><td>" + slot.state + "</td></tr>";
		}
		Save(this->run / "index.html", html + "</table></html>");
	}

	void Flush(const char *state)
	{
		Json index = Json::object(), preview = Json::object(), ids = Json::array();
		for (const auto &[id, slot] : this->slots) {
			index[std::to_string(id)] = slot.index;
			if (this->dirty.count(slot.index) == 0) continue;
			const auto name = "event-" + std::to_string(10000 + slot.index).substr(1) + ".json";
			Save(this->run / name, slot.event.Export(this->session, slot.state).dump());
		}
		this->dirty.clear();
		std::map<uint64_t, const Incident *> active;
		size_t pending = 0;
		for (const auto &[key, track] : this->tracks) {
			if (!track.active) continue;
			++pending;
			active.emplace(track.active->id, &*track.active);
			if (active.size() > 4) active.erase(active.begin());
		}
		for (const auto &[id, event] : active) {
			ids.push_back(id);
			preview[std::to_string(id)] = event->Export(this->session, "recording");
		}
		Save(this->run / "preview.json", preview.dump());
		Json info = {{"state", state}, {"session", this->session}, {"events", this->total}, {"last", this->last},
				{"trains", this->tracks.size()}, {"timeouts", 0}, {"updated_utc", UtcNow()}, {"slots", index},
				{"retained", this->slots.size()}, {"partial_retained", this->partial}, {"station_stops", this->stations},
				{"pending", pending}, {"preview_ids", ids}, {"native", true}};
		this->WriteIndex(state);
		Save(this->run / "status.json", info.dump());
		this->stats.trains = static_cast<uint32_t>(this->tracks.size());
		this->stats.events = this->total;
	}

	void EndWindows(const char *state)
	{
		for (auto &[key, track] : this->tracks) this->Store(track, state);
	}

	void Feed(const Fleet &fleet)
	{
		const auto &s = fleet.snapshot;
		if (!this->last.is_null()) {
			if (s.tick < this->last["tick"].get<int64_t>() || s.frame < this->last["frame"].get<uint32_t>()) {
				this->EndWindows("timeline_reset");
				this->tracks.clear();
			} else if (s.tick == this->last["tick"] && s.paused == this->last["paused"].get<bool>()) {
				return;
			}
		}
		this->last = {{"frame", s.frame}, {"tick", s.tick}, {"snapshot", fleet.number},
				{"role", s.role}, {"mode", s.mode}, {"paused", s.paused}};
		if (!s.paused) {
			for (const auto &t : fleet.trains) this->Observe(this->tracks[{t.id, t.company, t.unit}], fleet, t);
			for (auto it = this->tracks.begin(); it != this->tracks.end();) {
				if (it->second.seen == fleet.number) {
					++it;
				} else {
					this->Store(it->second, "train_missing");
					it = this->tracks.erase(it);
				}
			}
		}
		this->Flush("recording");
		this->stats.recording = true;
	}
};
} // namespace

void RecordNativeSession(const fs::path &run, const std::string &session, CaptureStats &stats,
		const std::function<std::shared_ptr<const Fleet>()> &next)
{
	if (!fs::create_directories(run)) throw std::runtime_error("Capture directory already exists");
	Json settings = {{"port", 3980}, {"interval_ms", 500}, {"before", BEFORE}, {"after", AFTER},
			{"drop_percent", 20}, {"min_drop", 20}, {"max_events", CAPACITY}, {"count", 0},
			{"company", nullptr}, {"unit", nullptr}, {"vehicle_id", nullptr}};
	Save(run / "settings.json", settings.dump());
	Recorder recorder{run, session, stats};
	recorder.Flush("starting");
	while (auto fleet = next()) {
		const auto &s = fleet->snapshot;
		if (!s.networked || std::string_view(s.role) != "client" || std::string_view(s.mode) != "game") break;
		recorder.Feed(*fleet);
	}
	stats.recording = false;
	recorder.EndWindows("disconnected");
	recorder.Flush("disconnected");
}
} // namespace DebugPort
