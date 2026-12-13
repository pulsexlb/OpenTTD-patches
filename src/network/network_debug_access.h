/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file network_debug_access.h In-memory debug permissions for active client connections. */

#ifndef NETWORK_DEBUG_ACCESS_H
#define NETWORK_DEBUG_ACCESS_H

#include "core/tcp_game.h"
#include "../3rdparty/monocypher/monocypher.h"
#include <map>

/** A grant belongs to one game connection. It cannot confer RCON or settings access. */
class NetworkDebugAccess {
	using Clock = std::chrono::steady_clock;
	struct Grant {
		bool active = false;
		bool revoked = false;
		uint failures = 0;
		Clock::time_point retry{};
	};
	std::map<ClientID, Grant> grants;
	std::string password_key;

public:
	NetworkDebugAccess() = default;
	NetworkDebugAccess(const NetworkDebugAccess &) = delete;
	NetworkDebugAccess &operator=(const NetworkDebugAccess &) = delete;
	~NetworkDebugAccess() { this->Configure({}); }

	bool Enabled() const { return !this->password_key.empty(); }

	void Configure(std::string_view password)
	{
		this->grants.clear();
		crypto_wipe(this->password_key.data(), this->password_key.size());
		this->password_key.clear();
		if (!password.empty()) this->password_key = NetworkDebugPasswordKey(password);
	}

	bool Authorized(ClientID id) const
	{
		auto it = this->grants.find(id);
		return this->Enabled() && it != this->grants.end() && it->second.active;
	}

	void Disconnect(ClientID id) { this->grants.erase(id); }

	void Logout(ClientID id)
	{
		if (auto it = this->grants.find(id); it != this->grants.end()) it->second.active = false;
	}

	bool Revoke(ClientID id)
	{
		if (!this->Authorized(id)) return false;
		auto &grant = this->grants.at(id);
		grant.active = false;
		grant.revoked = true;
		return true;
	}

	/** Verify only after checking connection-specific revocation and throttling. */
	template <typename Verify>
	DebugAccessReply Authenticate(ClientID id, Verify verify, Clock::time_point now = Clock::now())
	{
		if (!this->Enabled()) return DebugAccessReply::Disabled;
		auto &grant = this->grants[id];
		if (grant.revoked) return DebugAccessReply::Revoked;
		if (now < grant.retry) return DebugAccessReply::Cooldown;
		if (!verify(this->password_key)) {
			grant.active = false;
			if (++grant.failures >= 5) {
				grant.failures = 0;
				grant.retry = now + std::chrono::seconds(30);
				return DebugAccessReply::Cooldown;
			}
			return DebugAccessReply::Denied;
		}
		grant = {};
		grant.active = true;
		return DebugAccessReply::Granted;
	}
};

/** Client state belongs to the connection, not to the lifetime of a panel. */
struct NetworkDebugSession {
	enum class State { Idle, Pending, Granted, LoggingOut };
	enum class Action { Ignore, Open, Refresh, Close };

	State state = State::Idle;
	uint32_t frame = 0;
	uint64_t tick = 0;
	bool stopped = false;

	/** Only the first expected grant may open a window or start the listener. */
	Action Receive(DebugAccessReply reply, uint32_t frame, uint64_t tick)
	{
		if (this->state == State::LoggingOut && reply != DebugAccessReply::LoggedOut) return Action::Ignore;
		if (reply == DebugAccessReply::Granted) {
			if (this->state != State::Pending) return Action::Ignore;
			this->state = State::Granted;
		} else if (reply == DebugAccessReply::Status) {
			if (this->state != State::Granted) return Action::Ignore;
		} else {
			*this = {};
			return Action::Close;
		}
		this->frame = frame;
		this->tick = tick;
		return reply == DebugAccessReply::Granted ? Action::Open : Action::Refresh;
	}
};

#endif /* NETWORK_DEBUG_ACCESS_H */
