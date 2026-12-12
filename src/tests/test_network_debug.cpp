/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file test_network_debug.cpp Tests for network debug related functions. */

#include "../stdafx.h"

#include "../3rdparty/catch2/catch.hpp"

#include "../network/core/tcp_game.h"
#include "../network/network_debug_access.h"
#include "../console_func.h"
#include "../debug_port/train_data.h"
#include "../debug_port/native_capture.h"
#include <fstream>
#include <random>


TEST_CASE("GetPacketGameTypeName")
{
	uint number_of_tests = 0;
#define CHECK_NAME(pkttype) number_of_tests++; CHECK(GetPacketGameTypeName(PacketGameType:: pkttype) == std::string_view{#pkttype})
	CHECK_NAME(ServerFull);
	CHECK_NAME(ServerBanned);
	CHECK_NAME(ClientJoin);
	CHECK_NAME(ServerError);
	CHECK_NAME(ClientUnused);
	CHECK_NAME(ServerUnused);
	CHECK_NAME(ServerGameInfo);
	CHECK_NAME(ClientGameInfo);
	CHECK_NAME(ServerNewGame);
	CHECK_NAME(ServerShutdown);
	CHECK_NAME(ServerGameInfoExtended);
	CHECK_NAME(ServerAuthenticationRequest);
	CHECK_NAME(ClientAuthenticationResponse);
	CHECK_NAME(ServerEnableEncryption);
	CHECK_NAME(ClientIdentify);
	CHECK_NAME(ServerCheckNewGRFs);
	CHECK_NAME(ClientNewGRFsChecked);
	CHECK_NAME(ServerNeedCompanyPassword);
	CHECK_NAME(ClientCompanyPassword);
	CHECK_NAME(ClientSettingsPassword);
	CHECK_NAME(ServerSettingsAccess);
	CHECK_NAME(ServerWelcome);
	CHECK_NAME(ServerClientInfo);
	CHECK_NAME(ClientGetMap);
	CHECK_NAME(ServerWaitForMap);
	CHECK_NAME(ServerMapBegin);
	CHECK_NAME(ServerMapSize);
	CHECK_NAME(ServerMapData);
	CHECK_NAME(ServerMapDone);
	CHECK_NAME(ClientMapOk);
	CHECK_NAME(ServerClientJoined);
	CHECK_NAME(ServerFrame);
	CHECK_NAME(ClientAck);
	CHECK_NAME(ServerSync);
	CHECK_NAME(ClientCommand);
	CHECK_NAME(ServerCommand);
	CHECK_NAME(ClientChat);
	CHECK_NAME(ServerChat);
	CHECK_NAME(ServerExternalChat);
	CHECK_NAME(ClientRemoteConsoleCommand);
	CHECK_NAME(ServerRemoteConsoleCommand);
	CHECK_NAME(ClientMove);
	CHECK_NAME(ServerMove);
	CHECK_NAME(ClientSetPassword);
	CHECK_NAME(ClientSetName);
	CHECK_NAME(ServerCompanyUpdate);
	CHECK_NAME(ServerConfigurationUpdate);
	CHECK_NAME(ClientQuit);
	CHECK_NAME(ServerQuit);
	CHECK_NAME(ClientError);
	CHECK_NAME(ServerErrorQuit);
	CHECK_NAME(ClientDesyncLog);
	CHECK_NAME(ServerDesyncLog);
	CHECK_NAME(ClientDesyncMessage);
	CHECK_NAME(ClientDesyncSyncData);
	CHECK_NAME(ClientDebugAccess);
	CHECK_NAME(ClientDebugControl);
	CHECK_NAME(ServerDebugAccess);
#undef CHECK_NAME
	CHECK(number_of_tests == static_cast<uint>(PacketGameType::End));
}

TEST_CASE("Debug access is independent for each game connection")
{
	NetworkDebugAccess access;
	const auto a = ClientID::First;
	const auto b = static_cast<ClientID>(to_underlying(a) + 1);
	auto first = [](const auto &k) { return k == NetworkDebugPasswordKey("fixture one"); };
	auto second = [](const auto &k) { return k == NetworkDebugPasswordKey("fixture two"); };
	CHECK(access.Authenticate(a, first) == DebugAccessReply::Disabled);
	access.Configure("fixture one");
	CHECK(access.Authenticate(a, second) == DebugAccessReply::Denied);
	CHECK_FALSE(access.Authorized(a));
	CHECK(access.Authenticate(a, first) == DebugAccessReply::Granted);
	CHECK(access.Authenticate(b, first) == DebugAccessReply::Granted);
	REQUIRE(access.Revoke(a));
	CHECK_FALSE(access.Authorized(a));
	CHECK(access.Authorized(b));
	access.Logout(a);
	CHECK(access.Authenticate(a, first) == DebugAccessReply::Revoked);
	access.Disconnect(a);
	CHECK_FALSE(access.Authorized(a));
	CHECK(access.Authenticate(a, first) == DebugAccessReply::Granted);
	access.Logout(a);
	CHECK_FALSE(access.Authorized(a));
	CHECK(access.Authorized(b));
	access.Configure("fixture two");
	CHECK_FALSE(access.Authorized(b));
	CHECK(access.Authenticate(b, first) == DebugAccessReply::Denied);
	CHECK(access.Authenticate(b, second) == DebugAccessReply::Granted);
	access.Configure({});
	CHECK_FALSE(access.Enabled());
	CHECK_FALSE(access.Authorized(b));
	CHECK(access.Authenticate(b, second) == DebugAccessReply::Disabled);
}

TEST_CASE("Debug access cooldown is connection specific and cannot be cleared by logout")
{
	NetworkDebugAccess access;
	access.Configure("fixture");
	const auto now = std::chrono::steady_clock::now();
	const auto a = ClientID::First;
	const auto b = static_cast<ClientID>(to_underlying(a) + 1);
	auto fail = [](const auto &) { return false; };
	auto pass = [](const auto &) { return true; };
	for (int n = 0; n < 4; ++n) CHECK(access.Authenticate(a, fail, now) == DebugAccessReply::Denied);
	CHECK(access.Authenticate(a, fail, now) == DebugAccessReply::Cooldown);
	access.Logout(a);
	CHECK(access.Authenticate(a, pass, now + std::chrono::seconds(29)) == DebugAccessReply::Cooldown);
	CHECK(access.Authenticate(b, pass, now) == DebugAccessReply::Granted);
	CHECK(access.Authenticate(a, pass, now + std::chrono::seconds(30)) == DebugAccessReply::Granted);
	access.Disconnect(a);
	CHECK_FALSE(access.Authorized(a));
	CHECK(access.Authorized(b));
}

TEST_CASE("Debug credentials are excluded from console history and command traces")
{
	CHECK(IConsoleContainsDebugPassword("settings_debug fixture"));
	CHECK(IConsoleContainsDebugPassword("  debug_access \"fixture phrase\""));
	CHECK(IConsoleContainsDebugPassword("debugaccess fixture"));
	CHECK(IConsoleContainsDebugPassword(" DeBUG_Access fixture"));
	CHECK(IConsoleContainsDebugPassword("if_year 0 99 settingsdebug fixture"));
	CHECK_FALSE(IConsoleContainsDebugPassword("debug_status"));
	CHECK_FALSE(IConsoleContainsDebugPassword("debug_clients"));
	CHECK_FALSE(IConsoleContainsDebugPassword("debug_logout"));
}

TEST_CASE("Debug panel opens on the first expected grant only")
{
	using State = NetworkDebugSession::State;
	using Action = NetworkDebugSession::Action;
	NetworkDebugSession session;
	CHECK(session.Receive(DebugAccessReply::Granted, 1, 2) == Action::Ignore);
	CHECK(session.Receive(DebugAccessReply::Status, 2, 3) == Action::Ignore);
	session.state = State::Pending;
	CHECK(session.Receive(DebugAccessReply::Status, 3, 4) == Action::Ignore);
	REQUIRE(session.Receive(DebugAccessReply::Granted, 4, 5000000000ULL) == Action::Open);
	CHECK(session.frame == 4);
	CHECK(session.tick == 5000000000ULL);
	session.stopped = true;
	CHECK(session.Receive(DebugAccessReply::Granted, 5, 6) == Action::Ignore);
	CHECK(session.Receive(DebugAccessReply::Status, 6, 7) == Action::Refresh);
	CHECK(session.frame == 6);
	CHECK(session.tick == 7);
	CHECK(session.stopped);
	CHECK(session.Receive(DebugAccessReply::Revoked, 0, 0) == Action::Close);
	CHECK(session.state == State::Idle);
	CHECK(session.tick == 0);
	CHECK_FALSE(session.stopped);
	CHECK(session.Receive(DebugAccessReply::Status, 8, 9) == Action::Ignore);
}

TEST_CASE("Debug logout and denial cannot leave a panel authorized")
{
	using State = NetworkDebugSession::State;
	using Action = NetworkDebugSession::Action;
	NetworkDebugSession session;
	for (auto reply : {DebugAccessReply::Denied, DebugAccessReply::Disabled, DebugAccessReply::Cooldown}) {
		session.state = State::Pending;
		CHECK(session.Receive(reply, 0, 0) == Action::Close);
		CHECK(session.state == State::Idle);
	}
	/* An early login can be denied while joining. Only a fresh request may open the panel. */
	CHECK(session.Receive(DebugAccessReply::Granted, 1, 2) == Action::Ignore);
	session.state = State::Pending;
	CHECK(session.Receive(DebugAccessReply::Granted, 1, 2) == Action::Open);
	session.state = State::LoggingOut;
	CHECK(session.Receive(DebugAccessReply::Granted, 1, 2) == Action::Ignore);
	CHECK(session.Receive(DebugAccessReply::Status, 2, 3) == Action::Ignore);
	CHECK(session.Receive(DebugAccessReply::LoggedOut, 0, 0) == Action::Close);
	CHECK(session.state == State::Idle);
}

TEST_CASE("Stopping the debug panel API discards unfinished speed samples")
{
	REQUIRE_FALSE(DebugPort::Enabled());
	DebugPort::collecting = true;
	DebugPort::ObserveSpeed(1, 42, "first");
	DebugPort::Stop();
	CHECK_FALSE(DebugPort::collecting);
	CHECK(DebugPort::ListeningPort() == 0);
}

namespace {
struct LocalCaptureFixture {
	std::filesystem::path dir = std::filesystem::temp_directory_path() / ("pxp-native-" + std::to_string(std::random_device{}()));
	LocalCaptureFixture() { REQUIRE(std::filesystem::create_directory(this->dir)); }
	~LocalCaptureFixture()
	{
		std::error_code error;
		std::filesystem::remove_all(this->dir, error);
	}

	nlohmann::json Read(const std::string &name)
	{
		std::ifstream file(this->dir / "run" / name);
		return nlohmann::json::parse(std::string(std::istreambuf_iterator<char>(file), {}));
	}
};
} // namespace

TEST_CASE("Native debug key is persistent and never replaces an invalid file")
{
	LocalCaptureFixture test;
	std::array<uint8_t, 32> first{}, second{};
	REQUIRE(DebugPort::LoadLocalKey(test.dir, first));
	CHECK(std::filesystem::file_size(test.dir / "debug.key") == 64);
	REQUIRE(DebugPort::LoadLocalKey(test.dir, second));
	CHECK(first == second);
	std::ofstream(test.dir / "debug.key") << "invalid";
	CHECK_FALSE(DebugPort::LoadLocalKey(test.dir, second));
	CHECK(std::filesystem::file_size(test.dir / "debug.key") == 7);
}

TEST_CASE("Native debug capture keeps completed windows on disconnect and exposes previews")
{
	LocalCaptureFixture test;
	DebugPort::CaptureStats stats;
	uint32_t frame = 0;
	DebugPort::RecordNativeSession(test.dir / "run", "test", stats, [&]() -> std::shared_ptr<const DebugPort::Fleet> {
		if (frame == 2) {
			const auto preview = test.Read("preview.json");
			REQUIRE(preview.size() == 4);
			CHECK(preview["128"]["min_speed"] == 86);
			CHECK(preview["128"]["triggers"][1]["kind"] == "pbs_gap");
		}
		if (frame == 52) return {};
		auto fleet = std::make_shared<DebugPort::Fleet>();
		++frame;
		fleet->snapshot = {"client", "game", true, false, frame, frame};
		fleet->number = frame;
		for (uint32_t i = 1; i <= 128; ++i) {
			DebugPort::TrainData t{};
			t.id = t.unit = i;
			t.company = 13;
			t.speed = frame == 1 || frame == 51 ? 199 : 86;
			if (frame == 1) t.pbs = DebugPort::TrainData::Lookahead{0, 64, 0, 0, false, {}};
			fleet->trains.push_back(t);
		}
		return fleet;
	});
	const auto status = test.Read("status.json");
	CHECK(status["events"] == 256);
	CHECK(status["retained"] == 128);
	CHECK(status["partial_retained"] == 32);
	CHECK(status["pending"] == 0);
	CHECK(status["state"] == "disconnected");
	CHECK_FALSE(stats.recording.load());
	const auto event = test.Read("event-0128.json");
	CHECK(event["state"] == "complete");
	CHECK(event["samples"].size() == 50);
	CHECK(event["before"] == 1);
	CHECK(event["samples"][0]["train"]["pbs"]["remaining"] == 64);
}

TEST_CASE("Native debug capture separates timetable stops, exclusions and changed destinations")
{
	LocalCaptureFixture test;
	DebugPort::CaptureStats stats;
	uint32_t frame = 0;
	DebugPort::RecordNativeSession(test.dir / "run", "test", stats, [&]() -> std::shared_ptr<const DebugPort::Fleet> {
		if (frame == 3) return {};
		auto fleet = std::make_shared<DebugPort::Fleet>();
		++frame;
		fleet->snapshot = {"client", "game", true, false, frame, frame};
		fleet->number = frame;
		for (uint32_t i = 1; i <= 42; ++i) {
			DebugPort::TrainData t{};
			t.id = t.unit = i;
			t.speed = frame == 1 ? 199 : 0;
			t.destination = i == 41 ? frame : 0;
			t.depot = i == 42;
			t.loading = frame == 3;
			fleet->trains.push_back(t);
		}
		return fleet;
	});
	const auto status = test.Read("status.json");
	CHECK(status["events"] == 40);
	CHECK(status["station_stops"] == 40);
	CHECK(status["retained"] == 32);
	CHECK(test.Read("event-0001.json")["classification"] == "station_stop");
}
