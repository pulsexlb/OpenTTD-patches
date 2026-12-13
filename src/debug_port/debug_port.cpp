/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file debug_port.cpp Read-only local debugging transport. */
#include "../stdafx.h"
#include "debug_port.h"
#include "train_data.h"
#include "native_capture.h"
#include "../tile_type.h"
#include "../network/core/os_abstraction.h"
#ifdef _WIN32
#include <shellapi.h>
#endif
#include "../3rdparty/monocypher/monocypher.h"
#include "../3rdparty/nlohmann/json.hpp"
#include "../debug.h"

#include <charconv>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>

#include "../safeguards.h"

namespace DebugPort {
namespace {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Key = std::array<uint8_t, 32>;
using namespace std::chrono_literals;

constexpr size_t MAX_BODY = 4096;
constexpr size_t MAX_CLIENTS = 4;
constexpr uint32_t SYNC_INTERVAL = 10;
constexpr int VERSION = 1;

struct Socket {
	SOCKET fd = INVALID_SOCKET;

	Socket() = default;
	Socket(const Socket &) = delete;
	Socket &operator=(const Socket &) = delete;
	~Socket() { this->Close(); }

	void Close()
	{
		if (this->fd != INVALID_SOCKET) closesocket(this->fd);
		this->fd = INVALID_SOCKET;
	}
};

struct Sample {
	Snapshot snapshot{};
	Clock::time_point captured{};
};

struct State {
	Socket listener;
	uint16_t port = 0;
	bool authorized_client = false;
	std::atomic<bool> scanning{false};
	Key key{};
	std::thread worker;
	std::thread recorder;
	std::string session;
	std::filesystem::path run;
	CaptureStats stats;
	std::atomic<bool> tool_active{false};
	std::atomic<bool> stopping{false};
	std::mutex mutex;
	Sample latest;
	std::atomic<bool> requested{false};
	std::atomic<bool> sync_requested{false};
	/* Main thread only. A client may poll the network many times between ticks. */
	int64_t requested_tick = 0;
	Clock::time_point wait_until{};
	std::shared_ptr<const Fleet> fleet;
	std::shared_ptr<const Fleet> aligned;

	~State()
	{
		this->stopping = true;
		if (this->worker.joinable()) this->worker.join();
		this->listener.Close();
		if (this->recorder.joinable()) this->recorder.join();
		crypto_wipe(this->key.data(), this->key.size());
	}
};

/* Only the main thread accesses the owning pointer. The worker gets a stable
 * reference and is joined before either the listener or Winsock is released. */
std::unique_ptr<State> service;

bool Decode(std::string_view text, Key &out)
{
	if (text.size() != out.size() * 2) return false;
	for (auto &byte : out) {
		auto result = std::from_chars(text.data(), text.data() + 2, byte, 16);
		if (result.ec != std::errc{} || result.ptr != text.data() + 2) return false;
		text.remove_prefix(2);
	}
	return true;
}

std::string RandomHex(std::random_device &rng)
{
	static constexpr char digits[] = "0123456789abcdef";
	std::string value;
	for (int i = 0; i < 8; ++i) {
		uint32_t word = rng();
		for (int j = 0; j < 8; ++j, word >>= 4) value.push_back(digits[word & 15]);
	}
	return value;
}

using FleetPtr = std::shared_ptr<const Fleet>;

bool Number(const Json &params, const char *name, uint64_t max = UINT32_MAX)
{
	auto it = params.find(name);
	return it != params.end() && it->is_number_unsigned() && it->get<uint64_t>() <= max;
}

bool Selector(const Json &params)
{
	return (params.size() == 1 && Number(params, "vehicle_id")) ||
			(params.size() == 2 && Number(params, "company", 255) && params["company"] != 0 && Number(params, "unit"));
}

Json TrainRow(const TrainData &t)
{
	return {{"vehicle_id", t.id}, {"company", t.company}, {"unit", t.unit}, {"speed", t.speed},
			{"x", t.x / int(TILE_SIZE)}, {"y", t.y / int(TILE_SIZE)}, {"z", t.z}, {"destination", t.destination}, {"loading", t.loading},
			{"underground", t.head_buried}, {"claim", t.buried.has_value()}};
}

Json Tile(uint32_t id)
{
	return id == UINT32_MAX ? Json(nullptr) : Json(id);
}

Json Step(const std::optional<Piece> &piece)
{
	if (!piece) return nullptr;
	return {{"tile", piece->tile}, {"entry_level", piece->entry_level}, {"exit_level", piece->exit_level},
			{"direction", piece->direction}};
}

} // namespace

/** Single-train and fleet captures must use the same braking and PBS evidence. */
Json ScanRow(const TrainData &t)
{
	auto data = TrainRow(t);
	data.update({{"tail_underground", t.tail_buried}, {"depot", t.depot}, {"stopped", t.stopped},
			{"stuck", t.stuck}, {"crashed", t.crashed},
			{"head_depot_level", t.head_depot_level ? Json(*t.head_depot_level) : Json(nullptr)},
			{"tail_depot_level", t.tail_depot_level ? Json(*t.tail_depot_level) : Json(nullptr)},
			{"braking", nullptr}, {"pbs", nullptr}, {"braking_check", nullptr}, {"reservation", nullptr}});
	const auto &caps = t.limits;
	if (caps.strict_source != nullptr) {
		data["braking"] = {{"tick", caps.tick}, {"speed_before", caps.input_speed}, {"strict", caps.strict},
				{"advisory", caps.advisory}, {"strict_source", caps.strict_source}, {"advisory_source", caps.advisory_source}};
	}
	if (const auto &check = t.check) {
		data["braking_check"] = {{"tick", check->tick}, {"remaining", check->remaining}, {"required", check->distance},
				{"margin", check->margin}, {"enough", check->remaining > int64_t(check->distance) + check->margin}};
	}
	if (const auto &pbs = t.pbs) {
		data["pbs"] = {{"end_tile", Tile(pbs->end_tile)}, {"remaining", pbs->remaining}, {"horizon", pbs->horizon},
				{"extend_in", pbs->retry_in}, {"depot_end", pbs->depot_end},
				{"signal_in", pbs->signal_in ? Json(*pbs->signal_in) : Json(nullptr)}};
	}
	if (const auto &path = t.buried) {
		data["reservation"] = {{"owner_id", t.id}, {"first", path->first}, {"end", path->end},
				{"route_size", path->route_size}, {"joined_exit", Tile(path->joined_exit)}};
	}
	return data;
}

namespace {
Json Detail(const TrainData &t)
{
	auto data = ScanRow(t);
	data.update({{"x_pos", t.x}, {"y_pos", t.y}, {"head_id", t.head}, {"tail_id", t.tail}, {"direction", t.direction}, {"track_bits", t.track},
			{"order_type", t.order}, {"order_index", t.order_index}, {"wormhole", t.structure},
			{"design_speed", t.design}, {"curve_limit", t.curve}, {"track_limit", t.rail},
			{"speed_restriction", t.restriction}, {"signal_restriction", t.signal_restriction}, {"adaptation_enabled", t.adapting}});
	if (const auto &path = t.buried) {
		data["reservation"].update({{"start", Step(path->start)}, {"last", Step(path->last)}, {"next_unreserved", Step(path->next)}});
	}
	return data;
}

Json Stamp(const Fleet &fleet)
{
	const auto &s = fleet.snapshot;
	return {{"snapshot", fleet.number}, {"tick", s.tick}, {"frame", s.networked ? Json(s.frame) : Json(nullptr)},
			{"role", s.role}, {"mode", s.mode}, {"paused", s.paused}};
}

Json FindTrain(const Fleet &fleet, const Json &selector)
{
	auto data = Stamp(fleet);
	data["train"] = nullptr;
	const TrainData *match = nullptr;
	for (const auto &train : fleet.trains) {
		if (selector.contains("vehicle_id") ? selector["vehicle_id"] != train.id :
				(selector["company"] != train.company || selector["unit"] != train.unit)) continue;
		if (match != nullptr) {
			data["reason"] = "ambiguous_train";
			return data;
		}
		match = &train;
	}
	if (match != nullptr) {
		data["train"] = Detail(*match);
	} else {
		data["reason"] = "train_not_found";
	}
	return data;
}

struct Peer {
	Socket socket;
	std::string nonce;
	std::string input;
	std::string output;
	bool authenticated = false;
	Clock::time_point scanning_until{};
	Clock::time_point deadline = Clock::now() + 5s;
	Clock::time_point next{};
	std::chrono::milliseconds interval{0};
	uint64_t sequence = 0;

	/* One pinned enumeration per connection. Pages never span two game loops. */
	FleetPtr page;
	std::optional<uint32_t> company;
	size_t cursor = 0;
	std::optional<uint32_t> scan_id;
	Json selector;
	Json pending;
	bool sync_pending = false;
	uint64_t after = 0;
	Clock::time_point sample_deadline{};

	Json Page()
	{
		auto data = Stamp(*this->page);
		auto &rows = data["trains"] = Json::array();
		const auto &trains = this->page->trains;
		while (this->cursor < trains.size() && rows.size() < (this->scan_id ? 4U : 16U)) {
			const auto &t = trains[this->cursor++];
			if (!this->company || *this->company == t.company) rows.push_back(this->scan_id ? ScanRow(t) : TrainRow(t));
		}
		if (this->cursor == trains.size()) {
			data["next"] = nullptr;
			this->page.reset();
			this->scan_id.reset();
		} else {
			data["next"] = this->cursor;
		}
		return data;
	}

	void Schedule(Json query, const FleetPtr &fleet, State &state)
	{
		this->pending = std::move(query);
		this->after = fleet ? fleet->number : 0;
		this->sample_deadline = Clock::now() + 3s;
		this->sync_pending = this->pending.contains("method") && this->pending["method"] == "train.sync";
		if (!this->sync_pending) state.requested.store(true, std::memory_order_release);
	}

	void Complete(const FleetPtr &fleet, const std::string &session)
	{
		const bool ready = fleet && fleet->number > this->after;
		if (!ready && Clock::now() < this->sample_deadline) return;
		const bool event = !this->pending.contains("id");
		Json reply;
		if (event) {
			reply = {{"event", "train.state"}, {"seq", ++this->sequence}};
		} else {
			reply["id"] = this->pending["id"];
		}
		if (!ready) {
			reply["error"] = "sample_timeout";
		} else if (!event && (this->pending["method"] == "train.list" || this->pending["method"] == "train.scan" ||
				(this->sync_pending && !Selector(this->pending["params"])))) {
			this->page = fleet;
			this->cursor = 0;
			if (this->sync_pending || this->pending["method"] == "train.scan") this->scan_id = this->pending["id"].get<uint32_t>();
			this->company.reset();
			const auto &params = this->pending["params"];
			if (params.contains("company")) this->company = params["company"].get<uint32_t>();
			reply["result"] = this->Page();
		} else {
			reply[event ? "data" : "result"] = FindTrain(*fleet, event ? this->selector : this->pending["params"]);
		}
		this->pending = nullptr;
		this->sync_pending = false;
		this->Queue(std::move(reply), session);
	}

	void Queue(Json msg, const std::string &session)
	{
		msg["v"] = VERSION;
		msg["session"] = session;
		std::string body = msg.dump();
		const uint32_t length = htonl(static_cast<uint32_t>(body.size()));
		this->output.assign(reinterpret_cast<const char *>(&length), sizeof(length));
		this->output += body;
		this->deadline = Clock::now() + 5s;
	}

	bool Authenticate(const Json &params, const std::string &session, const Key &key)
	{
		if (params.size() != 1 || !params.contains("proof") || !params["proof"].is_string()) return false;
		Key received{}, expected{};
		if (!Decode(params["proof"].get_ref<const std::string &>(), received)) return false;
		const std::string message = "PXP-Debug/1\n" + session + "\n" + this->nonce;
		crypto_blake2b_keyed(expected.data(), expected.size(), key.data(), key.size(),
				reinterpret_cast<const uint8_t *>(message.data()), message.size());
		bool ok = crypto_verify32(expected.data(), received.data()) == 0;
		crypto_wipe(expected.data(), expected.size());
		return ok;
	}

	bool Request(const Json &req, const Json &status, const std::string &session, State &state, const FleetPtr &fleet)
	{
		if (!req.is_object() || req.size() != 4 || !req.contains("v") || !req["v"].is_number_unsigned() || req["v"] != VERSION ||
				!req.contains("id") || !req["id"].is_number_unsigned() || req["id"].get<uint64_t>() > 0x7fffffff ||
				!req.contains("method") || !req["method"].is_string() || !req.contains("params") || !req["params"].is_object()) return false;

		const auto &method = req["method"];
		const auto &params = req["params"];
		Json reply = {{"id", req["id"]}};
		if (!this->authenticated) {
			if (method != "auth" || !this->Authenticate(params, session, state.key)) return false;
			this->authenticated = true;
			reply["result"] = {{"read_only", true}, {"topics", {"game.tick", "train.state"}}};
		} else if (method == "ping" && params.empty()) {
			reply["result"] = "pong";
		} else if (method == "status" && params.empty()) {
			reply["result"] = status;
			auto &info = reply["result"];
			info["authorized"] = state.authorized_client && status["role"] == "client";
#ifdef _WIN32
			info["pid"] = GetCurrentProcessId();
#else
			info["pid"] = getpid();
#endif
		} else if (((method == "train.get" || method == "train.sync") && Selector(params)) ||
				((method == "train.list" || method == "train.scan" || method == "train.sync") &&
				(params.empty() || (params.size() == 1 && Number(params, "company", 255) && params["company"] != 0)))) {
			if (method == "train.sync" && (status["mode"] != "game" || status["role"] == "offline")) {
				reply["error"] = "network_game_required";
				this->Queue(std::move(reply), session);
				return true;
			}
			if (method == "train.scan" && params.empty()) this->scanning_until = Clock::now() + 5s;
			this->Schedule(req, fleet, state);
			return true;
		} else if (method == "train.list" && params.size() == 2 && Number(params, "snapshot", UINT64_MAX) && Number(params, "cursor")) {
			if (this->page && params["snapshot"] == this->page->number && params["cursor"] == this->cursor) {
				reply["result"] = this->Page();
			} else {
				reply["error"] = "invalid_cursor";
			}
		} else if (method == "subscribe" && params.contains("topic") &&
				Number(params, "interval_ms", 60000) && params["interval_ms"].get<uint32_t>() >= 50) {
			Json target = params;
			target.erase("topic");
			target.erase("interval_ms");
			if ((params["topic"] == "game.tick" && target.empty()) || (params["topic"] == "train.state" && Selector(target))) {
				this->selector = std::move(target);
				this->interval = std::chrono::milliseconds(params["interval_ms"].get<int>());
				this->next = Clock::now();
				reply["result"] = params;
			} else {
				reply["error"] = "unsupported_method_or_params";
			}
		} else if (method == "unsubscribe" && params.empty()) {
			this->interval = 0ms;
			reply["result"] = true;
		} else {
			reply["error"] = "unsupported_method_or_params";
		}
		this->Queue(std::move(reply), session);
		return true;
	}

	/* Limit each peer to one pending reply, one bounded input buffer and one
	 * request per pass. No unbounded backlog even when a subscriber stops reading. */
	bool Pump(const Json &status, const std::string &session, State &state, const FleetPtr &fleet, const FleetPtr &aligned)
	{
		const auto now = Clock::now();
		if (now >= this->deadline) return false;
		/* Send bounded batches from a pinned scan. One frame in memory per
		 * peer, no busy waiting on backpressure, no interleaved requests. */
		for (int batch = 0; !this->output.empty(); ++batch) {
			int flags = 0;
#ifdef MSG_NOSIGNAL
			flags = MSG_NOSIGNAL;
#endif
			auto n = send(this->socket.fd, this->output.data(), static_cast<int>(this->output.size()), flags);
			if (n < 0) return NetworkError::GetLast().WouldBlock();
			if (n == 0) return false;
			this->output.erase(0, n);
			if (!this->output.empty()) return true;
			if (this->authenticated) this->deadline = now + 120s;
			if (!this->scan_id) break;
			const uint32_t id = *this->scan_id;
			this->Queue({{"id", id}, {"result", this->Page()}}, session);
			if (batch == 47) return true;
		}

		if (!this->pending.is_null()) {
			this->Complete(this->sync_pending ? aligned : fleet, session);
			return true;
		}

		char buffer[1024];
		const auto n = recv(this->socket.fd, buffer, sizeof(buffer), 0);
		if (n == 0 || (n < 0 && !NetworkError::GetLast().WouldBlock())) return false;
		if (n > 0) this->input.append(buffer, n);
		if (this->input.size() > 2 * MAX_BODY) return false;
		if (this->input.size() >= 4) {
			uint32_t size;
			std::memcpy(&size, this->input.data(), 4);
			size = ntohl(size);
			if (size == 0 || size > MAX_BODY) return false;
			if (this->input.size() >= 4 + size) {
				const auto data = std::string_view(this->input).substr(4, size);
				/* Protocol v1 is flat apart from params. Bound JSON nesting before parsing. */
				if (std::count(data.begin(), data.end(), '{') > 2 || data.find_first_of("[\0", 0, 2) != std::string_view::npos) return false;
				Json req = Json::parse(data.begin(), data.end(), nullptr, false);
				this->input.erase(0, 4 + size);
				return this->Request(req, status, session, state, fleet);
			}
		}
		if (this->interval.count() && now >= this->next) {
			this->next = now + this->interval;
			if (this->selector.empty()) {
				this->Queue({{"event", "game.tick"}, {"seq", ++this->sequence}, {"data", status}}, session);
			} else {
				this->Schedule(Json::object(), fleet, state);
			}
		}
		return true;
	}
};

/** Wait for a fresh sim-side observation. No socket or game object is touched by the recorder. */
void RunRecorder(State &state)
{
	try {
		auto due = Clock::now();
		RecordNativeSession(state.run, state.session, state.stats, [&]() -> FleetPtr {
			while (!state.stopping && Clock::now() < due) std::this_thread::sleep_for(10ms);
			if (state.stopping) return {};
			due = Clock::now() + 500ms;
			uint64_t previous = 0;
			{
				std::lock_guard lock(state.mutex);
				if (state.fleet) previous = state.fleet->number;
				state.requested = true;
			}
			while (!state.stopping) {
				std::this_thread::sleep_for(10ms);
				std::lock_guard lock(state.mutex);
				if (state.fleet && state.fleet->number != previous) return state.fleet;
			}
			return {};
		});
	} catch (const std::exception &) {
		state.stats.recording = false;
		state.stats.failed = true;
		Debug(net, 0, "Debug recording stopped. Check the local capture directory and available space.");
	}
}

void Run(State &state)
{
	std::random_device rng;
	const auto &session = state.session;
	auto tool_until = Clock::time_point{};
	std::array<std::unique_ptr<Peer>, MAX_CLIENTS> peers;
	while (!state.stopping) {
		state.tool_active.store(Clock::now() < tool_until, std::memory_order_relaxed);
		SOCKET accepted = accept(state.listener.fd, nullptr, nullptr);
		if (accepted != INVALID_SOCKET) {
			auto peer = std::make_unique<Peer>();
			peer->socket.fd = accepted;
			auto slot = std::find(peers.begin(), peers.end(), nullptr);
			if (slot != peers.end() && SetNonBlocking(accepted)) {
#ifdef SO_NOSIGPIPE
				int on = 1;
				setsockopt(accepted, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
				peer->nonce = RandomHex(rng);
				peer->Queue({{"event", "hello"}, {"nonce", peer->nonce}}, session);
				*slot = std::move(peer);
			}
		}
		if (std::any_of(peers.begin(), peers.end(), [](const auto &peer) { return peer != nullptr; })) {
			Sample sample;
			FleetPtr fleet, aligned;
			{
				std::lock_guard lock(state.mutex);
				sample = state.latest;
				fleet = state.fleet;
				aligned = state.aligned;
			}
			const Snapshot &s = sample.snapshot;
			Json status = {{"role", s.role}, {"mode", s.mode}, {"paused", s.paused}, {"tick", s.tick},
					{"frame", s.networked ? Json(s.frame) : Json(nullptr)},
					{"age_ms", std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - sample.captured).count()}};
			for (auto &peer : peers) {
				if (peer && !peer->Pump(status, session, state, fleet, aligned)) peer.reset();
				if (peer && peer->authenticated) tool_until = Clock::now() + 5s;
			}
			state.scanning.store(std::any_of(peers.begin(), peers.end(), [now = Clock::now()](const auto &peer) {
				return peer && peer->scanning_until > now;
			}), std::memory_order_relaxed);
			state.sync_requested.store(std::any_of(peers.begin(), peers.end(), [](const auto &peer) {
				return peer && peer->sync_pending;
			}), std::memory_order_release);
		}
		std::this_thread::sleep_for(10ms);
	}
}

} // namespace

static void StartService(bool authorized_client)
{
	const char *port_text = std::getenv("PXP_DEBUG_PORT");
	if (service) return;
	const char *key_text = std::getenv("PXP_DEBUG_KEY");
	/* Explicit launchers own their recorder. Only a server grant enables the built-in one. */
	const bool native = port_text == nullptr && key_text == nullptr;
	if (native && !authorized_client) return;
	auto state = std::make_unique<State>();
	uint16_t port = 3980;
	if (!native) {
		if (!port_text || !key_text) return;
		const auto *end = port_text + std::strlen(port_text);
		auto parsed = std::from_chars(port_text, end, port);
		if (parsed.ec != std::errc{} || parsed.ptr != end || port == 0 || !Decode(key_text, state->key)) {
			Debug(net, 0, "Debug Port disabled: expected valid PXP_DEBUG_PORT and 32-byte hex PXP_DEBUG_KEY");
			return;
		}
	}
	auto &fd = state->listener.fd;
	fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	sockaddr_in address{};
	address.sin_family = AF_INET;
	address.sin_port = htons(port);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#ifdef _WIN32
	int exclusive = 1;
	if (fd != INVALID_SOCKET && setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&exclusive), sizeof(exclusive)) != 0) {
		Debug(net, 0, "Debug Port disabled: exclusive bind unavailable");
		return;
	}
#endif
	if (fd == INVALID_SOCKET || !SetNonBlocking(fd) || bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 ||
			listen(fd, MAX_CLIENTS) != 0) {
		Debug(net, 0, "Debug Port disabled: cannot listen on 127.0.0.1:{}", port);
		return;
	}
	state->authorized_client = authorized_client;
	state->latest.captured = Clock::now();
	try {
		std::random_device rng;
		state->session = RandomHex(rng);
		if (native) {
			const auto root = NativeDataDirectory();
			if (!LoadLocalKey(root, state->key)) {
				Debug(net, 0, "Debug Port disabled: cannot initialize private local key");
				return;
			}
			state->run = root / "captures" / ("capture-auto-" + state->session + "-native");
			state->recorder = std::thread(RunRecorder, std::ref(*state));
		}
		state->worker = std::thread([ptr = state.get()] {
			try {
				Run(*ptr);
			} catch (const std::exception &) {
				ptr->stopping = true;
				ptr->listener.Close();
				Debug(net, 0, "Debug Port worker stopped");
			}
		});
	} catch (const std::exception &) {
		Debug(net, 0, "Debug Port disabled: cannot initialize local data or start thread");
		return;
	}
	state->port = port;
	service = std::move(state);
	Debug(net, 1, "Read-only Debug Port listening on 127.0.0.1:{}", port);
}

void Start()
{
	StartService(false);
}

void StartAuthorizedClient()
{
	StartService(true);
}

bool HasFleetScanner()
{
	return service && (service->stats.recording.load() || service->scanning.load(std::memory_order_relaxed));
}

RecordingStatus GetRecordingStatus()
{
	if (!service) return {};
	return {!service->run.empty(), service->stats.failed.load(), service->tool_active.load(),
			service->stats.trains.load(), service->stats.events.load()};
}

void OpenCaptureDirectory()
{
#ifdef _WIN32
	if (!service || service->run.empty() || !service->stats.recording) return;
	ShellExecuteW(nullptr, L"explore", service->run.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
}

void Stop()
{
	CancelTrainSample();
	service.reset();
}

uint16_t ListeningPort()
{
	return service ? service->port : 0;
}

bool Enabled()
{
	return service != nullptr;
}

void BeginTrainSample(int64_t tick, uint32_t frame)
{
	/* Arm observers just before a shared frame boundary. A client may catch
	 * up by several frames. Only publish the actual resulting frame below. */
	if (collecting) return;
	const bool due = (frame + 1) % SYNC_INTERVAL == 0 && service->sync_requested.load(std::memory_order_acquire);
	if (due || service->requested.load(std::memory_order_acquire)) {
		service->requested.exchange(false);
		collecting = true;
		service->requested_tick = tick;
		service->wait_until = Clock::now() + 250ms;
	}
}

void Publish(Snapshot snapshot)
{
	FleetPtr fleet;
	/* Do not consume a request on an idle network poll before trains have run.
	 * Paused games still answer immediately and stalled clients have a bounded wait. */
	if (collecting && (!snapshot.networked || snapshot.paused || snapshot.tick != service->requested_tick ||
			std::string_view(snapshot.mode) != "game" || Clock::now() >= service->wait_until)) {
		collecting = false;
		fleet = CaptureTrains(snapshot);
	}
	std::unique_lock lock(service->mutex, std::try_to_lock);
	if (!lock.owns_lock()) {
		if (fleet) service->requested.store(true);
		return;
	}
	service->latest = {snapshot, Clock::now()};
	if (fleet) {
		if (snapshot.networked && !snapshot.paused && snapshot.frame % SYNC_INTERVAL == 0 &&
				snapshot.tick != service->requested_tick && std::string_view(snapshot.mode) == "game") {
			service->aligned = fleet;
		}
		service->fleet.swap(fleet);
	}
}

} // namespace DebugPort
