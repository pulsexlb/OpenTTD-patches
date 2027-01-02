/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file cargopacket.cpp Implementation of the cargo packets. */

#include "stdafx.h"
#include "command_type.h"
#include "debug.h"
#include "date_func.h"
#include "station_base.h"
#include "core/pool_func.hpp"
#include "core/random_func.hpp"
#include "core/hash_func.hpp"
#include "economy_base.h"
#include "economy_func.h"
#include "cargoaction.h"
#include "cargopacket_fare.h"
#include "passenger_journey.h"
#include "vehicle_base.h"
#include "cargotype.h"
#include "order_type.h"
#include "company_func.h"
#include "company_base.h"
#include "external_city.h"
#include "core/backup_type.hpp"
#include "string_func.h"
#include "strings_func.h"
#include "settings_type.h"
#include "3rdparty/cpp-btree/btree_map.h"

#include "table/strings.h"

#include <bit>
#include <vector>
#include <set>
#include "3rdparty/cpp-btree/btree_set.h"
#include <map>

#include "safeguards.h"

/* Initialize the cargopacket-pool */
CargoPacketPool _cargopacket_pool("CargoPacket");
INSTANTIATE_POOL_METHODS(CargoPacket)

btree::btree_map<uint64_t, Money> _cargo_packet_deferred_payments;

/** Source of CargoPacket::retain_serial. Only uniqueness within this process is
 * needed: the value is never saved and never decides anything by itself. */
static uint64_t _cargo_packet_serial = 0;

/** Groups priced per background sale pass. A platform with a large waiting list
 * is finished over several passes instead of one long stall; the scheduler puts
 * the station back in the queue while anything is left. */
static constexpr uint PASSENGER_SALE_BATCH = 32;

/** Derived index. The saved packets are authoritative, including after joining a game. */
static std::map<VehicleID, btree::btree_set<CargoPacketID>> _waiting_tickets;
static bool _waiting_tickets_ready = false;

static void EnsureWaitingTicketIndex()
{
	if (_waiting_tickets_ready) return;
	_waiting_tickets.clear();
	for (const CargoPacket *p : CargoPacket::Iterate()) {
		if (p->ticket.train != VehicleID::Invalid()) _waiting_tickets[p->ticket.train].insert(p->index);
	}
	_waiting_tickets_ready = true;
}

std::vector<const CargoPacket *> CargoPacket::TicketsForTrain(VehicleID train)
{
	EnsureWaitingTicketIndex();
	std::vector<const CargoPacket *> result;
	auto it = _waiting_tickets.find(train);
	if (it != _waiting_tickets.end()) {
		result.reserve(it->second.size());
		for (CargoPacketID id : it->second) result.push_back(CargoPacket::Get(id));
	}
	return result;
}

void CargoPacket::InvalidateWaitingTicketIndex()
{
	/* Only the derived index is dropped. _cargo_packet_deferred_payments is
	 * authoritative saved state and must not be cleared here. */
	_waiting_tickets.clear();
	_waiting_tickets_ready = false;
}

static uint64_t DigestMix(uint64_t hash, uint64_t value)
{
	hash ^= value;
	hash *= 1099511628211ULL;
	return hash;
}

uint64_t CargoPacket::GetWaitingTicketDigest()
{
	/* Deliberately compare the actual index representation, not a canonical
	 * rebuild from packets: a stale incremental index is exactly what the
	 * join-time digest is meant to detect. */
	EnsureWaitingTicketIndex();
	uint64_t hash = 14695981039346656037ULL;
	hash = DigestMix(hash, _waiting_tickets.size());
	for (const auto &[train, tickets] : _waiting_tickets) {
		hash = DigestMix(hash, train.base());
		hash = DigestMix(hash, tickets.size());
		for (CargoPacketID id : tickets) hash = DigestMix(hash, id.base());
	}
	return hash;
}

uint64_t CargoPacket::GetDeferredPaymentDigest()
{
	uint64_t hash = 14695981039346656037ULL;
	hash = DigestMix(hash, _cargo_packet_deferred_payments.size());
	for (const auto &[key, payment] : _cargo_packet_deferred_payments) {
		hash = DigestMix(hash, key);
		hash = DigestMix(hash, static_cast<uint64_t>(static_cast<int64_t>(payment)));
	}
	return hash;
}

void CargoPacket::SetPassengerTicket(PassengerTicket replacement)
{
	const VehicleID old_train = this->ticket.train;
	const VehicleID new_train = replacement.train;
	if (_waiting_tickets_ready && old_train != new_train) {
		if (old_train != VehicleID::Invalid()) {
			auto it = _waiting_tickets.find(old_train);
			if (it != _waiting_tickets.end()) {
				it->second.erase(this->index);
				if (it->second.empty()) _waiting_tickets.erase(it);
			}
		}
		if (new_train != VehicleID::Invalid()) _waiting_tickets[new_train].insert(this->index);
	}
	this->ticket = std::move(replacement);
	if (old_train != VehicleID::Invalid()) PassengerSeatInventory::InvalidateVehicle(old_train);
	if (new_train != VehicleID::Invalid() && new_train != old_train) PassengerSeatInventory::InvalidateVehicle(new_train);
}

void ClearCargoPacketDeferredPayments() {
	_waiting_tickets_ready = false;
	_waiting_tickets.clear();
	_cargo_packet_deferred_payments.clear();
}

bool RepairWrappedPassengerFareShares(std::vector<uint32_t> &shares, int32_t fare)
{
	if (fare < 0 || shares.size() % 2 != 0) return false;

	int64_t total = 0;
	bool wrapped = false;
	for (size_t i = 1; i < shares.size(); i += 2) {
		const auto amount = std::bit_cast<int32_t>(shares[i]);
		wrapped |= amount < 0;
		total += amount;
	}
	if (!wrapped || total != fare) return false;

	/* A falling cumulative quote reduces prior allocations. Walking backwards
	 * keeps the resulting cumulative amounts monotone and the final fare fixed. */
	int64_t allocated = fare;
	for (size_t i = shares.size(); i != 0; i -= 2) {
		total -= std::bit_cast<int32_t>(shares[i - 1]);
		const int64_t previous = std::clamp<int64_t>(total, 0, allocated);
		shares[i - 1] = static_cast<uint32_t>(allocated - previous);
		allocated = previous;
	}
	return true;
}

void ChangeOwnershipOfCargoPacketDeferredPayments(Owner old_owner, Owner new_owner)
{
	for (CargoPacket *packet : CargoPacket::Iterate()) {
		auto &shares = packet->fare_shares;
		for (size_t i = 0; i + 1 < shares.size(); i += 2) {
			if ((shares[i] & FARE_LEG_PENDING) != 0 || shares[i] < FARE_OPERATOR || (shares[i] - FARE_OPERATOR) / 4 != old_owner.base()) continue;
			shares[i] = FARE_OPERATOR + (new_owner == INVALID_OWNER ? MAX_COMPANIES : new_owner.base()) * 4 + (shares[i] % 4);
		}
		auto &settled = packet->fare_settled;
		for (size_t i = 0; i + 1 < settled.size(); i += 2) {
			if (settled[i] < 0 || static_cast<uint>(settled[i]) / 4 != old_owner.base()) continue;
			settled[i] = static_cast<int32_t>((new_owner == INVALID_OWNER ? MAX_COMPANIES : new_owner.base()) * 4 + (static_cast<uint>(settled[i]) % 4));
		}
		auto &miles = packet->fare_mileage;
		for (uint type = 0; type < 4; ++type) {
			const uint old_slot = old_owner.base() * 4 + type;
			if (old_slot >= miles.size() || miles[old_slot] == 0) continue;
			const uint32_t distance = std::exchange(miles[old_slot], 0);
			if (new_owner != INVALID_OWNER) {
				const uint slot = new_owner.base() * 4 + type;
				if (slot >= miles.size()) miles.resize(slot + 1);
				miles[slot] = ClampTo<uint32_t>(uint64_t(miles[slot]) + distance);
			}
		}
		while (!miles.empty() && miles.back() == 0) miles.pop_back();
	}
	std::vector<std::pair<uint64_t, Money>> to_merge;
	auto iter = _cargo_packet_deferred_payments.begin();
	while (iter != _cargo_packet_deferred_payments.end()) {
		uint64_t k = iter->first;
		if ((CompanyID) GB(k, 24, 8) == old_owner) {
			if (new_owner != INVALID_OWNER) {
				SB(k, 24, 8, new_owner.base());
				to_merge.push_back({ k, iter->second });
			}
			iter = _cargo_packet_deferred_payments.erase(iter);
		} else {
			++iter;
		}
	}
	for (auto &m : to_merge) {
		_cargo_packet_deferred_payments[m.first] += m.second;
	}
}

inline uint64_t CargoPacketDeferredPaymentKey(CargoPacketID id, CompanyID cid, VehicleType type)
{
	return (((uint64_t) id.base()) << 32) | (cid.base() << 24) | (to_underlying(type) << 22);
}

template <typename F>
inline void IterateCargoPacketDeferredPayments(CargoPacketID index, bool erase_range, F functor)
{
	auto start_iter = _cargo_packet_deferred_payments.lower_bound(CargoPacketDeferredPaymentKey(index, (CompanyID) 0, (VehicleType) 0));
	auto iter = start_iter;
	for (; iter != _cargo_packet_deferred_payments.end() && iter->first >> 32 == index; ++iter) {
		functor(iter->second, (CompanyID) GB(iter->first, 24, 8), (VehicleType) GB(iter->first, 22, 2));
	}
	if (erase_range) {
		_cargo_packet_deferred_payments.erase(start_iter, iter);
	}
}

std::string DumpCargoPacketDeferredPaymentStats()
{
	Money payments[256][4] = {};
	for (auto &it : _cargo_packet_deferred_payments) {
		payments[GB(it.first, 24, 8)][GB(it.first, 22, 2)] += it.second;
	}

	format_buffer buffer;
	for (uint i = 0; i < 256; i++) {
		for (uint j = 0; j < 4; j++) {
			if (payments[i][j] != 0) {
				AppendStringInPlace(buffer, STR_COMPANY_NAME, i);
				buffer.append(" (");
				AppendStringInPlace(buffer, STR_REPLACE_VEHICLE_TRAIN + j);
				buffer.append("): ");
				AppendStringInPlace(buffer, STR_JUST_CURRENCY_LONG, payments[i][j]);
				buffer.push_back('\n');
			}
		}
	}
	buffer.format("Deferred payment count: {}\n", _cargo_packet_deferred_payments.size());
	buffer.format("Total cargo packets: {}\n", CargoPacket::GetNumItems());
	return buffer.to_string();
}

/**
 * Create a new packet for savegame loading.
 * @param index Index into the cargo packet pool.
 */
CargoPacket::CargoPacket(CargoPacketID index) : PoolItemBase(index)
{
	this->retain_serial = ++_cargo_packet_serial;
}

/**
 * Creates a new cargo packet.
 *
 * @param index Index into the cargo packet pool.
 * @param first_station Source station of the packet.
 * @param count         Number of cargo entities to put in this packet.
 * @param source        Source of the packet (for subsidies).
 * @pre count != 0
 */
CargoPacket::CargoPacket(CargoPacketID index, StationID first_station,uint16_t count, Source source) :
		PoolItemBase(index),
		count(count),
		source(source),
		first_station(first_station)
{
	dbg_assert(count != 0);
	this->retain_serial = ++_cargo_packet_serial;
}

/**
 * Create a new cargo packet. Used for older savegames to load in their partial data.
 *
 * @param index Index into the cargo packet pool.
 * @param count              Number of cargo entities to put in this packet.
 * @param periods_in_transit Number of cargo aging periods the cargo has been in transit.
 * @param first_station      Station the cargo was initially loaded.
 * @param source_xy          Station location the cargo was initially loaded.
 * @param feeder_share       Feeder share the packet has already accumulated.
 */
CargoPacket::CargoPacket(CargoPacketID index, uint16_t count, uint16_t periods_in_transit, StationID first_station, TileIndex source_xy, Money feeder_share) :
		PoolItemBase(index),
		count(count),
		periods_in_transit(periods_in_transit),
		feeder_share(feeder_share),
		source_xy(source_xy),
		first_station(first_station)
{
	assert(count != 0);
	this->retain_serial = ++_cargo_packet_serial;
}

/**
 * Creates a new cargo packet. Used when loading or splitting packets.
 *
 * @param index Index into the cargo packet pool.
 * @param count         Number of cargo entities to put in this packet.
 * @param feeder_share  Feeder share the packet has already accumulated.
 * @param original      The original packet we are splitting.
 */
CargoPacket::CargoPacket(CargoPacketID index, uint16_t count, Money feeder_share, const CargoPacket &original) :
		PoolItemBase(index),
		count(count),
		periods_in_transit(original.periods_in_transit),
		feeder_share(feeder_share),
		source_xy(original.source_xy),
		travelled(original.travelled),
		source(original.source),
		first_station(original.first_station),
		next_hop(original.next_hop)
{
	this->SetPassengerTicket(original.ticket);
	this->through_fare = original.through_fare;
	this->through_distance = original.through_distance;
	this->fare_shares = original.fare_shares;
	this->fare_interchange = original.fare_interchange;
	this->fare_mileage = original.fare_mileage;
	this->fare_pending = original.fare_pending;
	this->fare_leg_active = original.fare_leg_active;
	this->fare_leg_locked = original.fare_leg_locked;
	this->fare_leg_locked_price = original.fare_leg_locked_price;
	this->fare_leg_distance = original.fare_leg_distance;
	this->fare_leg_start_lateness = original.fare_leg_start_lateness;
	this->fare_leg_start_travel_ticks = original.fare_leg_start_travel_ticks;
	this->fare_settled = original.fare_settled;
	this->passenger_alight = original.passenger_alight;
	this->passenger_destination = original.passenger_destination;
	this->external_source_city = original.external_source_city;
	this->external_distance = original.external_distance;
	dbg_assert(count != 0);
	this->retain_serial = ++_cargo_packet_serial;
#ifdef WITH_FULL_ASSERTS
	this->flags |= (original.flags & CPF_IN_VEHICLE);
#endif /* WITH_FULL_ASSERTS */
}

/** Destroy the packet. */
CargoPacket::~CargoPacket()
{
	if (CleaningPool()) return;
	if (this->ticket.train != VehicleID::Invalid()) this->SetPassengerTicket({});

	if (this->flags & CPF_HAS_DEFERRED_PAYMENT) {
		IterateCargoPacketDeferredPayments(this->index, true, [](Money &payment, CompanyID cid, VehicleType type) { });
	}
}

/**
 * Split this packet in two and return the split off part.
 * @param new_size Size of the split part.
 * @return Split off part, or nullptr if no packet could be allocated!
 */
CargoPacket *CargoPacket::Split(uint new_size)
{
	if (!CargoPacket::CanAllocateItem()) return nullptr;
	/* The count is 16 bit: a larger or negative (wrapped) size would create a huge
	 * packet and leave this one wrapped around zero, inventing cargo. */
	if (new_size == 0 || new_size >= this->count) return nullptr;

	Money fs = this->GetFeederShare(new_size);
	CargoPacket *cp_new = CargoPacket::Create(new_size, fs, *this);
	this->feeder_share -= fs;

	if (this->flags & CPF_HAS_DEFERRED_PAYMENT) {
		std::vector<std::pair<uint64_t, Money>> to_add;
		IterateCargoPacketDeferredPayments(this->index, false, [&](Money &payment, CompanyID cid, VehicleType type) {
			Money share = payment * new_size / static_cast<uint>(this->count);
			payment -= share;
			to_add.push_back({ CargoPacketDeferredPaymentKey(cp_new->index, cid, type), share });
		});
		for (auto &m : to_add) {
			_cargo_packet_deferred_payments[m.first] = m.second;
		}
		cp_new->flags |= CPF_HAS_DEFERRED_PAYMENT;
	}

	this->count -= new_size;
	PassengerSeatInventory::ReleaseRetained(*this);
	return cp_new;
}

/**
 * Merge another packet into this one.
 * @param cp Packet to be merged in.
 */
void CargoPacket::Merge(CargoPacket *cp)
{
	this->count += cp->count;
	this->feeder_share += cp->feeder_share;
	this->ticket.reviewed = this->ticket.reviewed && cp->ticket.reviewed;
	this->ticket.capacity = std::max(this->ticket.capacity, cp->ticket.capacity);

	if (cp->flags & CPF_HAS_DEFERRED_PAYMENT) {
		std::vector<std::pair<uint64_t, Money>> to_merge;
		IterateCargoPacketDeferredPayments(cp->index, true, [&](Money &payment, CompanyID cid, VehicleType type) {
			to_merge.push_back({ CargoPacketDeferredPaymentKey(this->index, cid, type), payment });
		});
		cp->flags &= ~CPF_HAS_DEFERRED_PAYMENT;

		for (auto &m : to_merge) {
			_cargo_packet_deferred_payments[m.first] += m.second;
		}
		this->flags |= CPF_HAS_DEFERRED_PAYMENT;
	}

	delete cp;
}

/**
 * Reduce the packet by the given amount and remove the feeder share.
 * @param count Amount to be removed.
 */
void CargoPacket::Reduce(uint count)
{
	dbg_assert(count < this->count);
	this->feeder_share -= this->GetFeederShare(count);
	if (this->flags & CPF_HAS_DEFERRED_PAYMENT) {
		IterateCargoPacketDeferredPayments(this->index, false, [&](Money &payment, CompanyID cid, VehicleType type) {
			payment -= payment * count / static_cast<uint>(this->count);
		});
	}
	this->count -= count;
	PassengerSeatInventory::ReleaseRetained(*this);
}

void CargoPacket::RegisterDeferredCargoPayment(CompanyID cid, VehicleType type, Money payment)
{
	this->flags |= CPF_HAS_DEFERRED_PAYMENT;
	_cargo_packet_deferred_payments[CargoPacketDeferredPaymentKey(this->index, cid, type)] += payment;
}

void CargoPacket::LockThroughFare(const Station &from, const Vehicle *carrier, StationID alight)
{
	if (!_settings_game.linkgraph.passenger_through_fares || this->through_fare >= 0 ||
			from.index != this->first_station || this->source_xy != INVALID_TILE) return;
	const Station *to = Station::GetIfValid(this->passenger_destination);
	if (to == nullptr || to == &from) return;
	if (this->ticket.quoted_fare >= 0) {
		this->through_fare = this->ticket.quoted_fare;
		this->through_distance = this->ticket.quoted_distance;
		this->fare_pending = this->ticket.quoted_pending;
		this->fare_shares = this->ticket.quoted_shares;
		return;
	}
	const uint distance = PassengerFareDistance(from, *to);
	if (!carrier) carrier = Vehicle::GetIfValid(this->ticket.train);
	const uint aging = PassengerFareAgingPeriod(carrier);
	if (carrier != nullptr) {
		const auto call = this->ticket.call != INVALID_VEH_ORDER_ID ? this->ticket.call : carrier->cur_real_order_index;
		if (alight == StationID::Invalid()) alight = this->ticket.alight;
		if (alight == StationID::Invalid()) alight = this->GetNextHop();
		if (alight == StationID::Invalid() && CanContinuePassengerLeg(*carrier, to->index, GetCargoTypeByLabel(CT_PASSENGERS))) alight = to->index;
		const Station *change = Station::GetIfValid(alight);
		const auto known = change ? PassengerBookedLegInfo(*carrier, call, from.index, alight) : std::nullopt;
		uint first = known ? known->distance : (change ? PassengerFareDistance(from, *change) : distance);
		const uint rest = change && change != to ? PassengerFareDistance(*change, *to) : 0;
		if (!known && rest == 0) first = distance;
		const bool first_timetabled = known && known->timetabled;
			const uint64_t first_time = (known && known->measured) ? known->travel_time : uint64_t(first) * PassengerFareReferenceTicks();
		this->through_distance = ClampTo<uint32_t>(uint64_t(first) + rest);
		const uint64_t initial_cents = Company::Get(carrier->owner)->QuotePassengerFare(first, first_time, aging, carrier->passenger_tariff, carrier->orders ? &carrier->orders->passenger_tariff : nullptr);
		const uint32_t initial = ClampTo<uint32_t>((initial_cents + 50) / 100);
		const uint32_t remainder = rest ? ClampTo<uint32_t>((PassengerTariff{}.Price(rest, aging, PassengerTariff{}) + 50) / 100) : 0;
		this->through_fare = ClampTo<int32_t>(uint64_t(initial) + remainder);
		this->fare_pending = !first_timetabled || rest != 0;
		const StationID first_stop = change ? change->index : to->index;
		this->fare_shares = {first_stop.base() | (first_timetabled ? 0U : FARE_LEG_PENDING), initial};
		if (rest && change) {
			this->fare_shares.insert(this->fare_shares.end(), {to->index.base() | FARE_LEG_PENDING, remainder});
		}
		return;
	}
	this->through_distance = distance;
	this->through_fare = ClampTo<int32_t>((PassengerTariff{}.Price(distance, aging, PassengerTariff{}) + 50) / 100);
	this->fare_pending = true;
}

void CargoPacket::BeginFareLeg(const Vehicle &carrier, StationID from, StationID alight, VehicleOrderID call)
{
	if (!_settings_game.linkgraph.passenger_through_fares || this->passenger_destination == StationID::Invalid()) return;
	if (alight == StationID::Invalid()) alight = this->GetNextHop();
	if (alight == StationID::Invalid()) alight = this->passenger_destination;
	if (call == INVALID_VEH_ORDER_ID) call = carrier.cur_real_order_index;
	const auto known = alight != StationID::Invalid() ? PassengerBookedLegInfo(carrier, call, from, alight) : std::nullopt;
	this->fare_leg_active = true;
	this->fare_leg_distance = known ? known->distance : 0;
	this->fare_leg_start_lateness = carrier.lateness_counter;
	this->fare_leg_start_travel_ticks = carrier.travel_ticks;
	this->fare_leg_locked = false;
	this->fare_leg_locked_price = 0;

	/* Match the next planned leg in fare_shares if available. */
	for (size_t i = 0; i + 1 < this->fare_shares.size(); i += 2) {
		const uint32_t key = this->fare_shares[i];
		const bool is_planned = key < FARE_OPERATOR || (key & FARE_LEG_PENDING) != 0;
		if (!is_planned) break;
		const StationID stop{static_cast<uint16_t>(key & FARE_STATION_MASK)};
		if (stop == alight) {
			if ((key & FARE_LEG_PENDING) == 0) {
				this->fare_leg_locked = true;
				this->fare_leg_locked_price = static_cast<int32_t>(this->fare_shares[i + 1]);
			}
			return;
		}
	}

	/* No matching pre-quoted planned leg (e.g. walk-up or rerouted onward leg):
	 * lock now only if this carrier's leg has a complete timetable. */
	if (known && known->timetabled) {
		const uint64_t cents = Company::Get(carrier.owner)->QuotePassengerFare(known->distance, known->travel_time, PassengerFareAgingPeriod(&carrier),
				carrier.passenger_tariff, carrier.orders ? &carrier.orders->passenger_tariff : nullptr);
		this->fare_leg_locked = true;
		this->fare_leg_locked_price = ClampTo<int32_t>((cents + 50) / 100);
	}
}

int32_t CargoPacket::SettleCurrentFareLeg(const Vehicle &carrier, TileIndex tile, uint offmap) const
{
	const uint aging = PassengerFareAgingPeriod(&carrier);
	if (this->fare_leg_locked) {
		const int64_t late_delta = int64_t(carrier.lateness_counter) - int64_t(this->fare_leg_start_lateness);
		return ApplyPassengerFareLatePenalty(this->fare_leg_locked_price, late_delta, aging);
	}
	const uint64_t actual_ticks = carrier.travel_ticks > this->fare_leg_start_travel_ticks ?
			carrier.travel_ticks - this->fare_leg_start_travel_ticks : 1;
	const uint dist = this->fare_leg_distance > 0 ? this->fare_leg_distance : (this->FareLegDistance(tile) + offmap);
	const uint64_t cents = Company::Get(carrier.owner)->QuotePassengerFare(dist, actual_ticks, aging,
			carrier.passenger_tariff, carrier.orders ? &carrier.orders->passenger_tariff : nullptr);
	return ClampTo<int32_t>((cents + 50) / 100);
}

uint CargoPacket::FareLegDistance(TileIndex tile) const
{
	return this->fare_interchange == INVALID_TILE ? this->GetDistance(tile) : DistanceManhattan(this->fare_interchange, tile);
}

void CargoPacket::RecordFareTransfer(const Vehicle &carrier, TileIndex tile, StationID station)
{
	const uint distance = this->FareLegDistance(tile);
	this->fare_interchange = tile;
	const uint slot = carrier.owner.base() * 4 + to_underlying(carrier.type);
	if (this->fare_leg_active) {
		const int32_t earned = this->SettleCurrentFareLeg(carrier, tile, 0);
		bool merged = false;
		for (size_t i = 0; i + 1 < this->fare_settled.size(); i += 2) {
			if (this->fare_settled[i] != static_cast<int32_t>(slot)) continue;
			this->fare_settled[i + 1] = ClampTo<int32_t>(int64_t(this->fare_settled[i + 1]) + earned);
			merged = true;
			break;
		}
		if (!merged) this->fare_settled.insert(this->fare_settled.end(), {static_cast<int32_t>(slot), earned});
		/* Consume planned legs up to this transfer station. */
		size_t end = 0;
		bool matched = false;
		while (end + 1 < this->fare_shares.size()) {
			const uint32_t key = this->fare_shares[end];
			if (key >= FARE_OPERATOR && (key & FARE_LEG_PENDING) == 0) break;
			end += 2;
			if ((key & FARE_STATION_MASK) == station.base()) {
				matched = true;
				break;
			}
		}
		if (matched) this->fare_shares.erase(this->fare_shares.begin(), this->fare_shares.begin() + end);
		this->fare_leg_active = false;
		this->fare_leg_locked = false;
		this->fare_leg_locked_price = 0;
		this->fare_leg_distance = 0;
		return;
	}
	if (!this->fare_shares.empty()) {
		/* Unfinished sections are in itinerary order. Completed portions carry
		 * the actual operator even if the remaining journey is rebooked. */
		uint32_t earned = 0;
		size_t end = 0;
		while (end < this->fare_shares.size() && this->fare_shares[end] < FARE_OPERATOR) {
			earned += this->fare_shares[end + 1];
			end += 2;
			if (this->fare_shares[end - 2] == station.base()) break;
		}
		if (end && this->fare_shares[end - 2] == station.base()) {
			this->fare_shares.erase(this->fare_shares.begin(), this->fare_shares.begin() + end);
		} else {
			earned = 0;
			if (end && distance != 0) {
				const Station *next = Station::GetIfValid(StationID{static_cast<uint16_t>(this->fare_shares[0])});
				if (next) {
					const uint remaining = DistanceManhattan(tile, next->xy);
					earned = uint64_t(this->fare_shares[1]) * distance / (uint64_t(distance) + remaining);
					this->fare_shares[1] -= earned;
				}
			}
		}
		for (size_t i = 0; earned && i < this->fare_shares.size(); i += 2) {
			if (this->fare_shares[i] != FARE_OPERATOR + slot) continue;
			this->fare_shares[i + 1] += earned;
			earned = 0;
		}
		if (earned) this->fare_shares.insert(this->fare_shares.end(), {FARE_OPERATOR + slot, earned});
	}
	if (distance == 0) return;
	if (slot >= this->fare_mileage.size()) this->fare_mileage.resize(slot + 1);
	this->fare_mileage[slot] = ClampTo<uint32_t>(uint64_t(this->fare_mileage[slot]) + distance);
}

/** Credit completed carriers once for the passengers actually delivered. Weights are per person,
 * so a split, partial unloading or a later delivery does not consume the other passengers' shares. */
Money CargoPacket::SettleThroughFare(uint accepted, const Vehicle &carrier, TileIndex tile, uint offmap) const
{
	static constexpr ExpensesType revenues[] = {ExpensesType::TrainRevenue, ExpensesType::RoadVehRevenue, ExpensesType::ShipRevenue, ExpensesType::AircraftRevenue};
	const uint final_slot = carrier.owner.base() * 4 + to_underlying(carrier.type);
	if (this->fare_leg_active || !this->fare_settled.empty()) {
		if (accepted == 0) return 0;
		Money final_total = this->fare_leg_active ? Money(this->SettleCurrentFareLeg(carrier, tile, offmap)) * accepted : Money{0};
		for (size_t i = 0; i + 1 < this->fare_settled.size(); i += 2) {
			const int32_t slot = this->fare_settled[i];
			const Money share = Money(this->fare_settled[i + 1]) * accepted;
			if (slot == static_cast<int32_t>(final_slot)) {
				final_total += share;
				continue;
			}
			if (slot < 0 || static_cast<uint>(slot) >= MAX_COMPANIES * 4) continue;
			const CompanyID company{static_cast<uint8_t>(slot / 4)};
			if (!Company::IsValidID(company) || share == 0) continue;
			SubtractMoneyFromCompany(company, CommandCost(revenues[slot % 4], -share));
		}
		return final_total;
	}
	Money remaining = Money(this->through_fare) * accepted;
	if (!this->fare_shares.empty()) {
		for (size_t i = 0; i + 1 < this->fare_shares.size(); i += 2) {
			if ((this->fare_shares[i] & FARE_LEG_PENDING) != 0 || this->fare_shares[i] < FARE_OPERATOR) continue;
			const uint slot = this->fare_shares[i] - FARE_OPERATOR;
			if (slot == final_slot || slot >= MAX_COMPANIES * 4) continue;
			const CompanyID company{static_cast<uint8_t>(slot / 4)};
			if (!Company::IsValidID(company)) continue;
			const Money share = Money(this->fare_shares[i + 1]) * accepted;
			SubtractMoneyFromCompany(company, CommandCost(revenues[slot % 4], -share));
			remaining -= share;
		}
		return remaining;
	}
	if (this->fare_mileage.empty() || accepted == 0) return remaining;
	const uint64_t total = std::accumulate(this->fare_mileage.begin(), this->fare_mileage.end(), uint64_t(this->FareLegDistance(tile)) + offmap);
	if (total == 0) return remaining;
	for (uint slot = 0; slot < this->fare_mileage.size(); ++slot) {
		if (!this->fare_mileage[slot] || slot == final_slot) continue;
		const CompanyID company{static_cast<uint8_t>(slot / 4)};
		if (!Company::IsValidID(company)) continue;
		const Money share = Money(uint64_t(this->through_fare) * this->fare_mileage[slot] / total) * accepted;
		if (share == 0) continue;
		SubtractMoneyFromCompany(company, CommandCost(revenues[slot % 4], -share));
		remaining -= share;
	}
	return remaining;
}

void CargoPacket::PayDeferredPayments()
{
	if (this->flags & CPF_HAS_DEFERRED_PAYMENT) {
		IterateCargoPacketDeferredPayments(this->index, true, [&](Money &payment, CompanyID cid, VehicleType type) {
			ExpensesType exp;
			switch (type) {
				case VehicleType::Train: exp = ExpensesType::TrainRevenue; break;
				case VehicleType::Road: exp = ExpensesType::RoadVehRevenue; break;
				case VehicleType::Ship: exp = ExpensesType::ShipRevenue; break;
				case VehicleType::Aircraft: exp = ExpensesType::AircraftRevenue; break;
				default: NOT_REACHED();
			}
			SubtractMoneyFromCompany(cid, CommandCost(exp, -payment));
		});
		this->flags &= ~CPF_HAS_DEFERRED_PAYMENT;
	}
}

/**
 * Invalidates (sets source_id to INVALID_SOURCE) all cargo packets from given source.
 * @param src Index of source.
 */
/* static */ void CargoPacket::InvalidateAllFrom(Source src)
{
	for (CargoPacket *cp : CargoPacket::Iterate()) {
		if (cp->source == src) cp->source.MakeInvalid();
	}
}

/**
 * Invalidates (sets source to StationID::Invalid()) all cargo packets from given station.
 * @param sid Station that gets removed.
 */
/* static */ void CargoPacket::InvalidateAllFrom(StationID sid)
{
	for (CargoPacket *cp : CargoPacket::Iterate()) {
		if (cp->ticket.bus_via == sid || cp->ticket.alight == sid || cp->passenger_destination == sid) cp->SetPassengerTicket({});
		for (auto *shares : {&cp->fare_shares, &cp->ticket.quoted_shares}) {
			for (size_t i = 0; i < shares->size(); i += 2) {
				const uint32_t key = (*shares)[i];
				if ((key < FARE_OPERATOR || (key & FARE_LEG_PENDING) != 0) && (key & FARE_STATION_MASK) == sid.base()) {
					(*shares)[i] = StationID::Invalid().base() | (key & FARE_LEG_PENDING);
				}
			}
		}
		if (cp->first_station == sid) cp->first_station = StationID::Invalid();
		if (cp->passenger_alight == sid) cp->passenger_alight = StationID::Invalid();
		if (cp->passenger_destination == sid) {
			cp->passenger_destination = StationID::Invalid();
			cp->through_fare = -1;
			cp->through_distance = 0;
			cp->fare_shares.clear();
			cp->fare_mileage.clear();
			cp->fare_interchange = INVALID_TILE;
			cp->fare_pending = false;
			cp->fare_leg_active = false;
			cp->fare_leg_locked = false;
			cp->fare_leg_locked_price = 0;
			cp->fare_leg_distance = 0;
			cp->fare_leg_start_lateness = 0;
			cp->fare_leg_start_travel_ticks = 0;
			cp->fare_settled.clear();
		}
	}
}

/* static */ bool CargoPacket::ValidateDeferredCargoPayments()
{
	for (auto &it : _cargo_packet_deferred_payments) {
		uint id = it.first >> 32;
		const CargoPacket *cp = CargoPacket::GetIfValid(id);
		if (!cp) return false;
		if (!(cp->flags & CPF_HAS_DEFERRED_PAYMENT)) return false;
	}
	return true;
}

/*
 *
 * Cargo list implementation
 *
 */

/**
 * Destroy the cargolist ("frees" all cargo packets).
 */
template <class Tinst, class Tcont>
CargoList<Tinst, Tcont>::~CargoList()
{
	for (Iterator it(this->packets.begin()); it != this->packets.end(); ++it) {
		delete *it;
	}
}

/**
 * Empty the cargo list, but don't free the cargo packets;
 * the cargo packets are cleaned by CargoPacket's CleanPool.
 */
template <class Tinst, class Tcont>
void CargoList<Tinst, Tcont>::OnCleanPool()
{
	this->packets.clear();
}

/**
 * Update the cached values to reflect the removal of this packet or part of it.
 * Decreases count and periods_in_transit.
 * @param cp Packet to be removed from cache.
 * @param count Amount of cargo from the given packet to be removed.
 */
template <class Tinst, class Tcont>
void CargoList<Tinst, Tcont>::RemoveFromCache(const CargoPacket *cp, uint count)
{
	dbg_assert(count <= cp->count);
	if (count > this->count) {
		/* A negative cache would later overflow the station rating and freeze the game. */
		Debug(misc, 0, "cargo list cache underflow: list {}, cached {}, removing {} from packet {} ({} units, first station {}, next hop {}, destination {}, ticket train {})",
				fmt::ptr(this), this->count, count, cp->index.base(), cp->count, cp->first_station, cp->GetNextHop(), cp->passenger_destination, cp->ticket.train);
		this->count = 0;
		return;
	}
	this->count -= count;
	this->cargo_periods_in_transit -= static_cast<uint64_t>(cp->periods_in_transit) * count;
}

/**
 * Update the cache to reflect adding of this packet.
 * Increases count and periods_in_transit.
 * @param cp New packet to be inserted.
 */
template <class Tinst, class Tcont>
void CargoList<Tinst, Tcont>::AddToCache(const CargoPacket *cp)
{
	this->count += cp->count;
	this->cargo_periods_in_transit += static_cast<uint64_t>(cp->periods_in_transit) * cp->count;
}

/** Invalidates the cached data and rebuilds it. */
template <class Tinst, class Tcont>
void CargoList<Tinst, Tcont>::InvalidateCache()
{
	this->count = 0;
	this->cargo_periods_in_transit = 0;

	for (ConstIterator it(this->packets.begin()); it != this->packets.end(); it++) {
		static_cast<Tinst *>(this)->AddToCache(*it);
	}
}

/**
 * Tries to merge the second packet into the first and return if that was
 * successful.
 * @param icp Packet to be merged into.
 * @param cp Packet to be eliminated.
 * @return If the packets could be merged.
 */
template <class Tinst, class Tcont>
/* static */ bool CargoList<Tinst, Tcont>::TryMerge(CargoPacket *icp, CargoPacket *cp)
{
	if (CargoPacket::AreMergable(icp, cp) &&
			icp->count + cp->count <= CargoPacket::MAX_COUNT) {
		icp->Merge(cp);
		return true;
	} else {
		return false;
	}
}

/*
 *
 * Vehicle cargo list implementation.
 *
 */

/**
 * Appends the given cargo packet. Tries to merge it with another one in the
 * packets list. If no fitting packet is found, appends it. You can only append
 * packets to the ranges of packets designated for keeping or loading.
 * Furthermore if there are already packets reserved for loading you cannot
 * directly add packets to the "keep" list. You first have to load the reserved
 * ones.
 * @warning After appending this packet may not exist anymore!
 * @note Do not use the cargo packet anymore after it has been appended to this CargoList!
 * @param cp Cargo packet to add.
 * @param action Either MoveToAction::Keep if you want to add the packet directly or MoveToAction::Load
 * if you want to reserve it first.
 * @pre cp != nullptr
 * @pre action == MoveToAction::Load || (action == MoveToAction::Keep && this->designation_counts[MoveToAction::Load] == 0)
 */
void VehicleCargoList::Append(CargoPacket *cp, MoveToAction action)
{
	dbg_assert(cp != nullptr);
	dbg_assert(action == MoveToAction::Load ||
			(action == MoveToAction::Keep && this->action_counts[MoveToAction::Load] == 0));
	this->AddToMeta(cp, action);

	if (this->count == cp->count) {
		this->packets.push_back(cp);
		return;
	}

	uint sum = cp->count;
	for (ReverseIterator it(this->packets.rbegin()); it != this->packets.rend(); it++) {
		CargoPacket *icp = *it;
		if (VehicleCargoList::TryMerge(icp, cp)) return;
		sum += icp->count;
		if (sum >= this->action_counts[action]) {
			this->packets.push_back(cp);
			return;
		}
	}

	NOT_REACHED();
}

/**
 * Shifts cargo from the front of the packet list and applies some action to it.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 * @param action Action instance to be applied.
 */
template <class Taction>
void VehicleCargoList::ShiftCargo(Taction action)
{
	Iterator it(this->packets.begin());
	while (it != this->packets.end() && action.MaxMove() > 0) {
		CargoPacket *cp = *it;
		if (action(cp)) {
			it = this->packets.erase(it);
		} else {
			break;
		}
	}
}

/**
 * Shifts cargo from the front of the packet list and applies some action to it.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *, std::vector<CargoPacket*> &)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 *                 The second method parameter can be appended to, to prepend items to the packet list
 * @param action Action instance to be applied.
 * @param filter Cargo packet filter.
 */
template <class Taction, class Tfilter>
void VehicleCargoList::ShiftCargoWithFrontInsert(Taction action, Tfilter filter)
{
	std::vector<CargoPacket *> packets_to_front_insert;

	/* Only the transfer prefix may be rerouted. Skipped sources consume
	 * that prefix too, even though they do not consume the move budget. */
	uint transfers_left = this->ActionCount(MoveToAction::Transfer);
	Iterator it(this->packets.begin());
	while (it != this->packets.end() && action.MaxMove() > 0) {
		CargoPacket *cp = *it;
		if (cp->Count() > transfers_left) break;
		transfers_left -= cp->Count();
		if (!filter(cp)) {
			++it;
			continue;
		}
		if (action(cp, packets_to_front_insert)) {
			it = this->packets.erase(it);
		} else {
			break;
		}
	}

	for (CargoPacket *cp : packets_to_front_insert) {
		this->packets.push_front(cp);
	}
}

/**
 * Pops cargo from the back of the packet list and applies some action to it.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 * @param action Action instance to be applied.
 */
template <class Taction>
void VehicleCargoList::PopCargo(Taction action)
{
	if (this->packets.empty()) return;
	for (auto it = this->packets.end(); it != this->packets.begin();) {
		if (action.MaxMove() <= 0) break;
		--it;
		CargoPacket *cp = *it;
		if (action(cp)) {
			it = this->packets.erase(it);
		} else {
			break;
		}
	}
}

void VehicleCargoList::AssertCountConsistencyError() const
{
	assert_msg(this->action_counts[MoveToAction::Keep] +
			this->action_counts[MoveToAction::Deliver] +
			this->action_counts[MoveToAction::Transfer] +
			this->action_counts[MoveToAction::Load] == this->count,
			"{} + {} + {} + {} != {}, ({} in {} packets)",
			this->action_counts[MoveToAction::Keep],
			this->action_counts[MoveToAction::Deliver],
			this->action_counts[MoveToAction::Transfer],
			this->action_counts[MoveToAction::Load],
			this->count,
			this->RecalculateCargoTotal(),
			this->packets.size());
}

/**
 * Update the cached values to reflect the removal of this packet or part of it.
 * Decreases count, feeder share and periods_in_transit.
 * @param cp Packet to be removed from cache.
 * @param count Amount of cargo from the given packet to be removed.
 */
void VehicleCargoList::RemoveFromCache(const CargoPacket *cp, uint count)
{
	this->feeder_share -= cp->GetFeederShare(count);
	this->Parent::RemoveFromCache(cp, count);
}

/**
 * Update the cache to reflect adding of this packet.
 * Increases count, feeder share and periods_in_transit.
 * @param cp New packet to be inserted.
 */
void VehicleCargoList::AddToCache(const CargoPacket *cp)
{
	this->feeder_share += cp->feeder_share;
	this->Parent::AddToCache(cp);
}

/**
 * Removes a packet or part of it from the metadata.
 * @param cp Packet to be removed.
 * @param action MoveToAction of the packet (for updating the counts).
 * @param count Amount of cargo to be removed.
 */
void VehicleCargoList::RemoveFromMeta(const CargoPacket *cp, MoveToAction action, uint count)
{
	dbg_assert(count <= this->action_counts[action]);
	this->AssertCountConsistency();
	this->RemoveFromCache(cp, count);
	this->action_counts[action] -= count;
	this->AssertCountConsistency();
}

/**
 * Adds a packet to the metadata.
 * @param cp Packet to be added.
 * @param action MoveToAction of the packet.
 */
void VehicleCargoList::AddToMeta(const CargoPacket *cp, MoveToAction action)
{
	this->AssertCountConsistency();
	this->AddToCache(cp);
	this->action_counts[action] += cp->count;
	this->AssertCountConsistency();
}

/**
 * Ages the all cargo in this list.
 */
void VehicleCargoList::AgeCargo()
{
	for (const auto &cp : this->packets) {
		/* If we're at the maximum, then we can't increase no more. */
		if (cp->periods_in_transit == UINT16_MAX) continue;

		cp->periods_in_transit++;
		this->cargo_periods_in_transit += cp->count;
	}
}

/**
 * Choose action to be performed with the given cargo packet.
 * @param cp The packet.
 * @param cargo_next Next hop the cargo wants to pass.
 * @param current_station Current station of the vehicle carrying the cargo.
 * @param accepted If the cargo is accepted at the current station.
 * @param next_station Next station(s) the vehicle may stop at.
 * @return MoveToAction to be performed.
 */
/* static */ VehicleCargoList::MoveToAction VehicleCargoList::ChooseAction(const CargoPacket *cp, StationID cargo_next,
		StationID current_station, bool accepted, std::span<const StationID> next_station)
{
	if (cargo_next == StationID::Invalid()) {
		return (accepted && cp->first_station != current_station) ? MoveToAction::Deliver : MoveToAction::Keep;
	} else if (cargo_next == current_station) {
		return MoveToAction::Deliver;
	} else if (std::ranges::find(next_station, cargo_next) != std::end(next_station)) {
		return MoveToAction::Keep;
	} else {
		return MoveToAction::Transfer;
	}
}

static StationID FindPassengerConnection(const CargoPacket &packet, StationID current, CargoType cargo)
{
	/* Follow unrestricted links for this origin, retaining the first hop of each reachable path. */
	std::vector<std::pair<StationID, StationID>> queue{{current, current}};
	std::set<StationID> seen{current};
	for (size_t i = 0; i < queue.size(); ++i) {
		auto [station, first] = queue[i];
		const auto &flows = Station::Get(station)->goods[cargo].ConstFlows();
		auto flow = flows.find(packet.GetFirstStation());
		if (flow == flows.end()) continue;
		for (const auto &share : *flow) {
			if (share.first > flow->GetUnrestricted()) break;
			StationID via = share.second;
			if (!Station::IsValidID(via) || !seen.insert(via).second) continue;
			StationID hop = i == 0 ? via : first;
			if (via == packet.passenger_destination) return hop;
			queue.emplace_back(via, hop);
		}
	}
	return StationID::Invalid();
}

/**
 * Stages cargo for unloading. The cargo is sorted so that packets to be
 * transferred, delivered or kept are in consecutive chunks in the list. At the
 * same time the designation_counts are updated to reflect the size of those
 * chunks.
 * @param accepted If the cargo will be accepted at the station.
 * @param current_station ID of the station.
 * @param next_station ID of the station the vehicle will go to next.
 * @param unload_type OrderUnloadType that will apply to the unload operation.
 * @param ge GoodsEntry for getting the flows.
 * @param cargo The cargo type of the cargo.
 * @param payment Payment object for registering transfers.
 * @param current_tile Current tile the cargo handling is happening on.
 * @return \c true iff any cargo will be unloaded.
 */
bool VehicleCargoList::Stage(bool accepted, StationID current_station, std::span<const StationID> next_station, OrderUnloadType unload_type, const GoodsEntry *ge, CargoType cargo, CargoPayment *payment, TileIndex current_tile)
{
	this->AssertCountConsistency();
	dbg_assert(this->action_counts[MoveToAction::Load] == 0);
	this->action_counts[MoveToAction::Transfer] = this->action_counts[MoveToAction::Deliver] = this->action_counts[MoveToAction::Keep] = 0;
	Iterator it = this->packets.begin();
	uint sum = 0;
	CargoPacketList transfer_deliver;
	std::vector<CargoPacket *> keep;

	const FlowStatMap &flows = ge->ConstFlows();

	bool force_keep = (unload_type == OrderUnloadType::NoUnload);
	bool force_unload = (unload_type == OrderUnloadType::Unload);
	bool force_transfer = (unload_type == OrderUnloadType::Transfer) || (unload_type == OrderUnloadType::Unload);
	std::map<std::pair<StationID, StationID>, StationID> passenger_connections;
	bool transfer_cargodist_mode = force_transfer && _settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual;
	dbg_assert(this->count > 0 || it == this->packets.end());
	while (sum < this->count) {
		CargoPacket *cp = *it;

		it = this->packets.erase(it);
		StationID cargo_next = StationID::Invalid();
		MoveToAction action = MoveToAction::Load;

		auto handle_forced_transfer = [&]() {
			action = MoveToAction::Transfer;
			/* We cannot send the cargo to any of the possible next hops and
			 * also not to the current station. */
			FlowStatMap::const_iterator flow_it(flows.find(cp->first_station));
			if (flow_it == flows.end()) {
				cargo_next = StationID::Invalid();
			} else {
				FlowStat new_shares = *flow_it;
				new_shares.ChangeShare(current_station, INT_MIN);
				for (StationID st : next_station) {
					if (new_shares.empty()) break;
					new_shares.ChangeShare(st, INT_MIN);
				}
				if (new_shares.empty()) {
					cargo_next = StationID::Invalid();
				} else {
					cargo_next = new_shares.GetVia();
				}
			}
		};

		if (force_keep) {
			action = MoveToAction::Keep;
		} else if (cp->passenger_destination != StationID::Invalid()) {
			if (current_station == cp->passenger_destination && accepted && unload_type != OrderUnloadType::Transfer) {
				action = MoveToAction::Deliver;
			} else if (!force_transfer && cp->passenger_alight != StationID::Invalid() && cp->passenger_alight != current_station &&
					payment->front != nullptr && CanContinuePassengerLeg(*payment->front, cp->passenger_alight, cargo)) {
				action = MoveToAction::Keep;
			} else {
				auto [connection, inserted] = passenger_connections.try_emplace({cp->first_station, cp->passenger_destination}, StationID::Invalid());
				if (inserted) connection->second = FindPassengerConnection(*cp, current_station, cargo);
				cargo_next = connection->second;
				/* If the links have disappeared, wait for a service towards the intended station. */
				if (cargo_next == StationID::Invalid()) cargo_next = cp->passenger_destination;
				bool continues = std::ranges::find(next_station, cargo_next) != next_station.end();
				action = (cp->passenger_alight != current_station && !force_transfer && continues) ? MoveToAction::Keep : MoveToAction::Transfer;
			}
		} else if (force_unload && !transfer_cargodist_mode && accepted && cp->first_station != current_station) {
			action = MoveToAction::Deliver;
		} else if (force_transfer && !transfer_cargodist_mode) {
			handle_forced_transfer();
		} else {
			/* Rewrite an invalid source station to some random other one to
			 * avoid keeping the cargo in the vehicle forever. */
			if (cp->first_station == StationID::Invalid() && !flows.empty()) {
				cp->first_station = flows.FirstStationID();
			}
			bool restricted = false;
			FlowStatMap::const_iterator flow_it(flows.find(cp->first_station));
			if (flow_it == flows.end()) {
				cargo_next = StationID::Invalid();
			} else {
				cargo_next = flow_it->GetViaWithRestricted(restricted);
			}
			action = VehicleCargoList::ChooseAction(cp, cargo_next, current_station, accepted, next_station);
			if (restricted && action == MoveToAction::Transfer) {
				/* If the flow is restricted we can't transfer to it. Choose an
				 * unrestricted one instead. */
				cargo_next = flow_it->GetVia();
				action = VehicleCargoList::ChooseAction(cp, cargo_next, current_station, accepted, next_station);
			}
			if (transfer_cargodist_mode && action == MoveToAction::Keep) {
				handle_forced_transfer();
			}
		}
		Money share;
		switch (action) {
			case MoveToAction::Keep:
				keep.push_back(cp);
				break;
			case MoveToAction::Deliver:
				transfer_deliver.push_back(cp);
				break;
			case MoveToAction::Transfer:
				transfer_deliver.push_front(cp);
				/* Add feeder share here to allow reusing field for next station. */
				share = payment->PayTransfer(cargo, cp, cp->count, current_tile);
				cp->AddFeederShare(share);
				this->feeder_share += share;
				cp->next_hop = cargo_next;
				break;
			default:
				NOT_REACHED();
		}
		this->action_counts[action] += cp->count;
		sum += cp->count;
	}
	dbg_assert(this->packets.empty());
	this->packets = std::move(transfer_deliver);
	this->packets.insert(this->packets.end(), keep.begin(), keep.end());
	this->AssertCountConsistency();
	return this->action_counts[MoveToAction::Deliver] > 0 || this->action_counts[MoveToAction::Transfer] > 0;
}

/** Invalidates the cached data and rebuild it. */
void VehicleCargoList::InvalidateCache()
{
	this->feeder_share = 0;
	this->Parent::InvalidateCache();
}

/**
 * Moves some cargo from one designation to another. You can only move
 * between adjacent designations. E.g. you can keep cargo that was previously
 * reserved (MoveToAction::Load), but you can't reserve cargo that's marked as to be
 * delivered. Furthermore, as this method doesn't change the actual packets,
 * you cannot move cargo from or to MoveToAction::Transfer. You need a specialized
 * template method for that.
 * @tparam from Previous designation of cargo.
 * @tparam to New designation of cargo.
 * @param max_move Maximum amount of cargo to reassign.
 * @return Amount of cargo actually reassigned.
 */
template <VehicleCargoList::MoveToAction Tfrom, VehicleCargoList::MoveToAction Tto>
uint VehicleCargoList::Reassign(uint max_move)
{
	static_assert(Tfrom != MoveToAction::Transfer && Tto != MoveToAction::Transfer);
	static_assert(to_underlying(Tfrom) - to_underlying(Tto) == 1 || to_underlying(Tto) - to_underlying(Tfrom) == 1);
	max_move = std::min(this->action_counts[Tfrom], max_move);
	this->action_counts[Tfrom] -= max_move;
	this->action_counts[Tto] += max_move;
	return max_move;
}

/**
 * Reassign cargo from MoveToAction::Deliver to MoveToAction::Transfer and take care of the next
 * station the cargo wants to visit.
 * @param max_move Maximum amount of cargo to reassign.
 * @return Amount of cargo actually reassigned.
 */
template <>
uint VehicleCargoList::Reassign<VehicleCargoList::MoveToAction::Deliver, VehicleCargoList::MoveToAction::Transfer>(uint max_move)
{
	max_move = std::min(this->action_counts[MoveToAction::Deliver], max_move);

	uint sum = 0;
	for (Iterator it(this->packets.begin()); sum < this->action_counts[MoveToAction::Transfer] + max_move;) {
		CargoPacket *cp = *it++;
		sum += cp->Count();
		if (sum <= this->action_counts[MoveToAction::Transfer]) continue;
		if (sum > this->action_counts[MoveToAction::Transfer] + max_move) {
			CargoPacket *cp_split = cp->Split(sum - this->action_counts[MoveToAction::Transfer] - max_move);
			if (cp_split == nullptr) break;
			sum -= cp_split->Count();
			it = this->packets.insert(it, cp_split);
			/* it points to the inserted value, which is just before the previous value of it.
			 * Increment it so that it points to the same element as it did before the insert.
			 */
			++it;
		}
		cp->next_hop = StationID::Invalid();
	}

	this->action_counts[MoveToAction::Deliver] -= max_move;
	this->action_counts[MoveToAction::Transfer] += max_move;
	return max_move;
}

/**
 * Returns reserved cargo to the station and removes it from the cache.
 * @param max_move Maximum amount of cargo to move.
 * @param dest Station the cargo is returned to.
 * @param next ID of the next station the cargo wants to go to.
 * @param current_tile Current tile the cargo handling is happening on.
 * @return Amount of cargo actually returned.
 */
uint VehicleCargoList::Return(uint max_move, StationCargoList *dest, StationID next, TileIndex current_tile)
{
	max_move = std::min(this->action_counts[MoveToAction::Load], max_move);
	this->PopCargo(CargoReturn(this, dest, max_move, next, current_tile));
	return max_move;
}

/**
 * Shifts cargo between two vehicles.
 * @param dest Other vehicle's cargo list.
 * @param max_move Maximum amount of cargo to be moved.
 * @return Amount of cargo actually moved.
 */
uint VehicleCargoList::Shift(uint max_move, VehicleCargoList *dest)
{
	max_move = std::min(this->count, max_move);
	this->PopCargo(CargoShift(this, dest, max_move));
	return max_move;
}

/**
 * Unloads cargo at the given station. Deliver or transfer, depending on the
 * ranges defined by designation_counts.
 * @param dest StationCargoList to add transferred cargo to.
 * @param max_move Maximum amount of cargo to move.
 * @param cargo The cargo type of the cargo.
 * @param payment Payment object to register payments in.
 * @param current_tile Current tile the cargo handling is happening on.
 * @return Amount of cargo actually unloaded.
 */
uint VehicleCargoList::Unload(uint max_move, StationCargoList *dest, CargoType cargo, CargoPayment *payment, TileIndex current_tile)
{
	uint moved = 0;
	if (this->action_counts[MoveToAction::Transfer] > 0) {
		uint move = std::min(this->action_counts[MoveToAction::Transfer], max_move);
		this->ShiftCargo(CargoTransfer(this, dest, move, current_tile, payment->front, payment->current_station));
		moved += move;
	}
	if (this->action_counts[MoveToAction::Transfer] == 0 && this->action_counts[MoveToAction::Deliver] > 0 && moved < max_move) {
		uint move = std::min(this->action_counts[MoveToAction::Deliver], max_move - moved);
		this->ShiftCargo(CargoDelivery(this, move, cargo, payment, current_tile));
		moved += move;
	}
	return moved;
}

/**
 * Truncates the cargo in this list to the given amount. It leaves the
 * first cargo entities and removes max_move from the back of the list.
 * @param max_move Maximum amount of entities to be removed from the list.
 * @return Amount of entities actually moved.
 */
uint VehicleCargoList::Truncate(uint max_move)
{
	max_move = std::min(this->count, max_move);
	if (max_move > this->ActionCount(MoveToAction::Keep)) this->KeepAll();
	this->PopCargo(CargoRemoval<VehicleCargoList>(this, max_move));
	return max_move;
}

uint VehicleCargoList::DeliverToExternal(uint max_move, CargoType cargo, TileIndex tile, uint16_t city, uint16_t distance, Money &income, StationID destination, const GoodsEntry *goods, const Vehicle *carrier)
{
	if (this->ReservedCount() != 0) return 0;
	this->KeepAll();
	uint delivered = 0;
	for (auto it = this->packets.begin(); it != this->packets.end() && delivered < max_move;) {
		CargoPacket *original = *it;
		if (original->external_source_city == city) { ++it; continue; }
		const bool fixed = original->HasThroughFare() || (cargo == GetCargoTypeByLabel(CT_PASSENGERS) && original->passenger_destination != StationID::Invalid() && _settings_game.linkgraph.AssignPassengerDestinations());
		if (original->HasThroughFare() && carrier == nullptr) { ++it; continue; }
		if (fixed && original->passenger_destination != destination) { ++it; continue; }
		if (!fixed && goods != nullptr && _settings_game.linkgraph.GetDistributionType(cargo) != DistributionType::Manual) {
			const auto &flows = goods->ConstFlows();
			auto flow = flows.find(original->GetFirstStation());
			if (flow != flows.end()) {
				const StationID via = flow->GetVia();
				if (via != StationID::Invalid() && via != destination) { ++it; continue; }
			}
		}
		const uint amount = std::min<uint>(original->Count(), max_move - delivered);
		const bool whole = amount == original->Count();
		CargoPacket *piece = whole ? original : original->Split(amount);
		if (piece == nullptr) { ++it; continue; }
		if (piece->HasThroughFare()) {
			income += piece->SettleThroughFare(amount, *carrier, tile, distance);
		} else {
			income += GetTransportedGoodsIncome(amount, piece->GetDistance(tile) + distance, piece->GetPeriodsInTransit(), cargo) - piece->GetFeederShare();
			piece->PayDeferredPayments();
		}
		this->RemoveFromMeta(piece, MoveToAction::Keep, amount);
		delete piece;
		if (whole) it = this->packets.erase(it); else ++it;
		delivered += amount;
	}
	return delivered;
}

/**
 * Routes packets with station "avoid" as next hop to a different place.
 * @param max_move Maximum amount of cargo to move.
 * @param dest List to prepend the cargo to.
 * @param avoid Station to exclude from routing and current next hop of packets to reroute.
 * @param avoid2 Additional station to exclude from routing.
 * @param ge GoodsEntry to get the routing info from.
 * @return The number of elements that got rerouted.
 */
uint VehicleCargoList::Reroute(uint max_move, VehicleCargoList *dest, StationID avoid, StationID avoid2, const GoodsEntry *ge)
{
	max_move = std::min(this->action_counts[MoveToAction::Transfer], max_move);
	this->ShiftCargoWithFrontInsert(VehicleCargoReroute(this, dest, max_move, avoid, avoid2, ge), [](CargoPacket *cp) { return true; });
	return max_move;
}

/**
 * Routes packets with station "avoid" as next hop to a different place, for a specific source station.
 * @param max_move Maximum amount of cargo to move.
 * @param dest List to prepend the cargo to.
 * @param source Source station.
 * @param avoid Station to exclude from routing and current next hop of packets to reroute.
 * @param avoid2 Additional station to exclude from routing.
 * @param ge GoodsEntry to get the routing info from.
 */
uint VehicleCargoList::RerouteFromSource(uint max_move, VehicleCargoList *dest, StationID source, StationID avoid, StationID avoid2, const GoodsEntry *ge)
{
	max_move = std::min(this->action_counts[MoveToAction::Transfer], max_move);
	this->ShiftCargoWithFrontInsert(VehicleCargoReroute(this, dest, max_move, avoid, avoid2, ge), [source](CargoPacket *cp) { return cp->GetFirstStation() == source; });
	return max_move;
}

/*
 *
 * Station cargo list implementation.
 *
 */

/**
 * Appends the given cargo packet to the range of packets with the same next station
 * @warning After appending this packet may not exist anymore!
 * @note Do not use the cargo packet anymore after it has been appended to this CargoList!
 * @param next the next hop
 * @param cp the cargo packet to add
 * @pre cp != nullptr
 */
void StationCargoList::Append(CargoPacket *cp, StationID next)
{
	dbg_assert(cp != nullptr);
	this->AddToCache(cp);

	StationCargoPacketMap::List &list = this->packets[next];
	for (StationCargoPacketMap::List::reverse_iterator it(list.rbegin());
			it != list.rend(); it++) {
		if (StationCargoList::TryMerge(*it, cp)) return;
	}

	/* The packet could not be merged with another one */
	list.push_back(cp);
}

/** Follow native, origin-specific unrestricted shares to local consumption. */
static StationID TraceWaitingPassenger(StationID source, StationID station, StationID next, CargoType cargo, Randomizer &random)
{
	std::set<StationID> visited{source, station};
	while (Station::IsValidID(next) && visited.insert(next).second) {
		const auto &flows = Station::Get(next)->goods[cargo].ConstFlows();
		const auto flow = flows.find(source);
		if (flow == flows.end() || flow->IsInvalid() || flow->GetUnrestricted() == 0) break;
		const StationID following = flow->upper_bound(random.Next(flow->GetUnrestricted()))->second;
		if (following == next) return next;
		next = following;
	}
	return StationID::Invalid();
}

/** Assign a destination only after the whole path is known. Return the next hop for the native loading queue. */
static StationID RetryWaitingPassenger(CargoPacket &packet, const Station &station, CargoType cargo, StationID via, uint64_t round)
{
	if (packet.passenger_destination != StationID::Invalid() || packet.ticket.train != VehicleID::Invalid()) return via;
	const StationID source = packet.GetFirstStation();
	if (!Station::IsValidID(source)) return via;
	const auto &flows = station.goods[cargo].ConstFlows();
	const auto flow = flows.find(source);
	if (flow == flows.end() || flow->IsInvalid() || flow->GetUnrestricted() == 0) return via;
	Randomizer random;
	random.SetSeed(SimpleHash32(packet.index.base() ^ SimpleHash32(static_cast<uint32_t>(round))));
	StationID next = via;
	StationID dest = StationID::Invalid();
	if (std::ranges::any_of(*flow, [&](const auto &share) { return share.second == via && share.first <= flow->GetUnrestricted(); })) {
		dest = TraceWaitingPassenger(source, station.index, via, cargo, random);
	}
	if (dest == StationID::Invalid()) {
		next = flow->upper_bound(random.Next(flow->GetUnrestricted()))->second;
		if (next == via) return via;
		dest = TraceWaitingPassenger(source, station.index, next, cargo, random);
	}
	if (dest == StationID::Invalid()) return via;
	packet.passenger_destination = dest;
	return next;
}

/** Rotate through actual waiting packets, regardless of empty via buckets. The saved clock
 * selects the batch, so no cursor needs saving or rebuilding when a client joins. */
void StationCargoList::RetryPassengerDestinations(const Station &station, CargoType cargo, uint64_t round)
{
	if (this->AvailableCount() == 0 || station.goods[cargo].ConstFlows().empty()) return;
	constexpr size_t batch = 32;
	const size_t total = this->packets.size();
	if (total == 0) return;
	size_t skip = (round % CeilDiv(total, batch)) * batch;
	size_t left = batch;
	std::vector<std::pair<StationID, CargoPacket *>> moved;
	for (auto it = this->packets.begin(); it != this->packets.end() && left != 0;) {
		auto &[via, list] = *it;
		if (skip >= list.size()) {
			skip -= list.size();
			++it;
			continue;
		}
		const size_t take = std::min(left, list.size() - skip);
		size_t index = skip;
		for (size_t i = 0; i < take; ++i) {
			CargoPacket *packet = list[index];
			const StationID next = RetryWaitingPassenger(*packet, station, cargo, via, round);
			if (next == via) {
				++index;
			} else {
				moved.emplace_back(next, packet);
				list.erase(list.begin() + index);
			}
		}
		if (list.empty()) it = this->packets.Map::erase(it);
		else ++it;
		left -= take;
		skip = 0;
	}
	/* Only the via key changes. Counts, packet identities and transit ages stay intact. */
	for (const auto &[next, packet] : moved) this->packets.Insert(next, packet);
}

/**
 * Shifts cargo from the front of the packet list for a specific station and
 * applies some action to it.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 * @param action Action instance to be applied.
 * @param next Next hop the cargo wants to visit.
 * @return True if all packets with the given next hop have been removed,
 *         False otherwise.
 */
template <class Taction>
bool StationCargoList::ShiftCargo(Taction &action, StationID next)
{
	if constexpr (std::is_base_of_v<CargoLoad, Taction>) action.fare_hop = next;
	for (Iterator it = this->packets.lower_bound(next); it != this->packets.end() && it.GetKey() == next;) {
		if (action.MaxMove() == 0) return false;
		CargoPacket *cp = *it;
		if (action(cp)) {
			it = this->packets.erase(it);
		} else {
			return false;
		}
	}
	return true;
}

/**
 * Shifts cargo from the front of the packet list for a specific station and
 * and optional also from the list for "any station", then applies some action
 * to it.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 * @param action Action instance to be applied.
 * @param next Next hop the cargo wants to visit.
 * @param include_invalid If cargo from the StationID::Invalid() list should be
 *                        used if necessary.
 * @return Amount of cargo actually moved.
 */
template <class Taction>
uint StationCargoList::ShiftCargo(Taction action, std::span<const StationID> next, bool include_invalid)
{
	uint max_move = action.MaxMove();
	for (StationID st : next) {
		this->ShiftCargo(action, st);
		if (action.MaxMove() == 0) break;
	}
	if (include_invalid && action.MaxMove() > 0) {
		this->ShiftCargo(action, StationID::Invalid());
	}
	return max_move - action.MaxMove();
}

/**
 * Shifts cargo from the front of the packet list for a specific station
 * from a specific source station and applies some action to it.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 * @param action Action instance to be applied.
 * @param source Source station.
 * @param next Next hop the cargo wants to visit.
 * @return True if all packets with the given next hop have been removed,
 *         False otherwise.
 */
template <class Taction>
bool StationCargoList::ShiftCargoFromSource(Taction &action, StationID source, StationID next)
{
	for (Iterator it = this->packets.lower_bound(next); it != this->packets.end() && it.GetKey() == next;) {
		if (action.MaxMove() == 0) return false;
		CargoPacket *cp = *it;
		if (cp->GetFirstStation() != source) {
			++it;
			continue;
		}
		if (action(cp)) {
			it = this->packets.erase(it);
		} else {
			return false;
		}
	}
	return true;
}

/**
 * Shifts cargo from the front of the packet list for a specific station
 * and optional also from the list for "any station", then applies some action
 * to it, for a specific source station.
 * @tparam Taction Action class or function to be used. It should define
 *                 "bool operator()(CargoPacket *)". If true is returned the
 *                 cargo packet will be removed from the list. Otherwise it
 *                 will be kept and the loop will be aborted.
 * @param action Action instance to be applied.
 * @param source Source station.
 * @param next Next hop the cargo wants to visit.
 * @param include_invalid If cargo from the StationID::Invalid() list should be
 *                        used if necessary.
 * @return Amount of cargo actually moved.
 */
template <class Taction>
uint StationCargoList::ShiftCargoFromSource(Taction action, StationID source, std::span<const StationID> next, bool include_invalid)
{
	uint max_move = action.MaxMove();
	for (StationID st : next) {
		this->ShiftCargoFromSource(action, source, st);
		if (action.MaxMove() == 0) break;
	}
	if (include_invalid && action.MaxMove() > 0) {
		this->ShiftCargoFromSource(action, source, StationID::Invalid());
	}
	return max_move - action.MaxMove();
}

uint StationCargoList::AvailableViaCount(StationID next) const
{
	uint count = 0;
	for (ConstIterator it = this->packets.lower_bound(next); it != this->packets.end() && it.GetKey() == next; ++it) {
		count += (*it)->count;
	}
	return count;
}

/** A through journey remains valid between alighting and booking the next train. */
static bool HasProtectedJourney(const CargoPacket &packet)
{
	return packet.ticket.train != VehicleID::Invalid() || packet.HasThroughFare();
}

/**
 * Truncates where each destination loses roughly the same percentage of its
 * cargo. This is done by randomizing the selection of packets to be removed.
 * Optionally count the cargo by origin station.
 * @param max_move Maximum amount of cargo to remove.
 * @param cargo_per_source Container for counting the cargo by origin.
 * @return Amount of cargo actually moved.
 */
uint StationCargoList::Truncate(uint max_move, StationCargoAmountMap *cargo_per_source)
{
	max_move = std::min(max_move, this->count);
	/* Normalize the packet layout first. CompactPackets only merges packets
	 * that are actually mergable, so equal cargo with different boundaries
	 * reaches the random selection in the same form. */
	this->CompactPackets();
	uint prev_count = this->count;
	uint moved = 0;
	uint loop = 0;
	bool do_count = cargo_per_source != nullptr;
	/* Station rating updates request per-source counts. Unlike clearing a
	 * station, they must not remove passengers with a booking or a through fare.
	 * Bound the random draw and the removal budget to eligible cargo. */
	if (do_count && max_move != 0) {
		uint eligible = 0;
		for (const auto &[via, list] : this->packets) {
			for (const CargoPacket *cp : list) {
				if (!HasProtectedJourney(*cp)) {
					eligible += cp->Count();
				} else {
					(*cargo_per_source)[cp->first_station] += cp->Count();
				}
			}
		}
		/* A stale total can otherwise leave only protected packets in the loop. */
		prev_count = eligible;
		max_move = std::min(max_move, eligible);
	}
	/* Consume a fixed amount of the global RNG stream (one draw) and make all
	 * per-packet choices with a local randomizer; together with CompactPackets
	 * this keeps both the global RNG state and retained cargo identical for
	 * peers with equivalent cargo but different packet layouts. */
	const bool randomised = max_move > 0 && prev_count > max_move;
	Randomizer local_random;
	if (randomised) {
		local_random.SetSeed(SimpleHash32(Random() ^ SimpleHash32(prev_count) ^ SimpleHash32(max_move)));
	}
	/* The cache may have drifted from the list; never loop on an empty list. */
	while (max_move > moved && !this->packets.empty()) {
		for (Iterator it(this->packets.begin()); it != this->packets.end();) {
			CargoPacket *cp = *it;
			if (do_count && HasProtectedJourney(*cp)) {
				++it;
				continue;
			}
			if (randomised && local_random.Next(prev_count) < prev_count - max_move) {
				if (do_count && loop == 0) {
					(*cargo_per_source)[cp->first_station] += cp->count;
				}
				++it;
				continue;
			}
			uint diff = max_move - moved;
			if (cp->count > diff) {
				if (diff > 0) {
					this->RemoveFromCache(cp, diff);
					cp->Reduce(diff);
					moved += diff;
				}
				if (loop > 0) {
					if (do_count) (*cargo_per_source)[cp->first_station] -= diff;
					return moved;
				} else {
					if (do_count) (*cargo_per_source)[cp->first_station] += cp->count;
					++it;
				}
			} else {
				it = this->packets.erase(it);
				if (do_count && loop > 0) {
					(*cargo_per_source)[cp->first_station] -= cp->count;
				}
				moved += cp->count;
				this->RemoveFromCache(cp, cp->count);
				delete cp;
			}
		}
		loop++;
	}
	if (max_move > moved && this->count != 0) {
		Debug(misc, 0, "station cargo list is out of sync: list {}, cached {}, truncation stopped early after {}", fmt::ptr(this), this->count, moved);
	}
	return moved;
}

uint StationCargoList::Abandon(uint max_move, bool only_unticketed)
{
	/* Leaving follows waiting time (longest periods_in_transit first). The packet id
	 * breaks ties, as memory addresses differ between network peers. */
	struct Candidate {
		uint16_t age;
		uint32_t id;
		CargoPacket *packet;
		bool operator<(const Candidate &other) const
		{
			return this->age != other.age ? this->age > other.age : this->id < other.id;
		}
	};
	std::vector<Candidate> candidates;
	for (auto &[via, list] : this->packets) {
		for (CargoPacket *cp : list) {
			if (!only_unticketed || !HasProtectedJourney(*cp)) candidates.push_back({cp->periods_in_transit, cp->index.base(), cp});
		}
	}
	uint available = 0;
	for (const Candidate &c : candidates) available += c.packet->count;
	if (available == 0) return 0;

	uint leave = std::min(max_move, available);
	const uint planned = leave;

	/* Ticket sales append the unsold remainder of a split packet to the end of
	 * its bucket, so the list order is not the waiting order. Pick the packets
	 * by waiting time first, then look them up wherever they sit. The last one
	 * picked may be left partly in place. */
	std::sort(candidates.begin(), candidates.end());
	/* Packets are freed while scanning buckets. Keep the search keys alive. */
	std::vector<uint32_t> chosen;
	CargoPacket *partial = nullptr;
	uint partial_count = 0;
	for (const Candidate &c : candidates) {
		if (leave == 0) break;
		chosen.push_back(c.id);
		if (c.packet->count > leave) {
			partial = c.packet;
			partial_count = leave;
			leave = 0;
		} else {
			leave -= c.packet->count;
		}
	}
	std::sort(chosen.begin(), chosen.end());

	for (auto &[via, list] : this->packets) {
		for (size_t i = 0; i < list.size();) {
			CargoPacket *cp = list[i];
			if (!std::binary_search(chosen.begin(), chosen.end(), cp->index.base())) {
				++i;
				continue;
			}
			const uint diff = cp == partial ? partial_count : cp->count;
			this->RemoveFromCache(cp, diff);
			if (diff == cp->count) {
				list.erase(list.begin() + i);
				/* Only reachable without ticketing; keeps the derived ticket index valid. */
				cp->SetPassengerTicket({});
				delete cp;
				continue;
			}
			cp->Reduce(diff);
			++i;
		}
	}
	/* An emptied bucket must not stay behind; iterating one trips MultiMap. */
	for (auto it = this->packets.Map::begin(); it != this->packets.Map::end();) {
		if (it->second.empty()) it = this->packets.Map::erase(it);
		else ++it;
	}
	return planned - leave;
}

void StationCargoList::CompactBucket(CargoPacketList &bucket)
{
	if (bucket.size() <= 1) return;
	if (bucket.size() <= 8) {
		size_t write = 0;
		for (size_t read = 0; read < bucket.size(); ++read) {
			CargoPacket *cp = bucket[read];
			bool merged = false;
			for (size_t k = write; k-- > 0;) {
				if (StationCargoList::TryMerge(bucket[k], cp)) {
					merged = true;
					break;
				}
			}
			if (!merged) bucket[write++] = cp;
		}
		bucket.resize(write);
		return;
	}
	/* Hash-bucketed compaction: O(N) average instead of O(N^2) on large hub buckets. */
	auto coarse_key = [](const CargoPacket *cp) -> uint64_t {
		uint64_t h = cp->passenger_destination.base();
		h = (h << 16) ^ cp->first_station.base();
		h = (h << 16) ^ cp->periods_in_transit;
		h = (h << 16) ^ (cp->ticket.train.base() & 0xFFFFu);
		h ^= static_cast<uint64_t>(cp->ticket.train.base() >> 16) * 0x9e3779b97f4a7c15ULL;
		h ^= static_cast<uint64_t>(cp->passenger_alight.base()) * 0xbf58476d1ce4e5b9ULL;
		return h;
	};
	robin_hood::unordered_flat_map<uint64_t, size_t> head;
	head.reserve(bucket.size());
	std::vector<size_t> prev_in_group;
	prev_in_group.reserve(bucket.size());
	size_t write = 0;
	for (size_t read = 0; read < bucket.size(); ++read) {
		CargoPacket *cp = bucket[read];
		const uint64_t key = coarse_key(cp);
		auto [it, fresh] = head.try_emplace(key, write);
		bool merged = false;
		if (!fresh) {
			for (size_t idx = it->second; idx != SIZE_MAX; idx = prev_in_group[idx]) {
				if (StationCargoList::TryMerge(bucket[idx], cp)) {
					merged = true;
					break;
				}
			}
			if (!merged) {
				prev_in_group.push_back(it->second);
				it->second = write;
				bucket[write++] = cp;
			}
		} else {
			prev_in_group.push_back(SIZE_MAX);
			bucket[write++] = cp;
		}
	}
	bucket.resize(write);
}

void StationCargoList::CompactPackets()
{
	for (auto &[via, bucket] : this->packets) {
		StationCargoList::CompactBucket(bucket);
	}
}

/** Splitting only changes packet boundaries. The station's cached count and age
 * already include every traveller, so append directly to the same via bucket. */
bool StationCargoList::SellPassengerSeats(PassengerBoarding &sale)
{
	struct Request {
		CargoPacket *packet;
		CargoPacketList *bucket;
		uint64_t priority;
		uint rail_distance = 0;
	};
	std::vector<Request> requests, rebookings;
	std::vector<CargoPacketList *> touched_buckets;
	auto touch_bucket = [&](CargoPacketList *bucket) {
		if (std::ranges::find(touched_buckets, bucket) == touched_buckets.end()) touched_buckets.push_back(bucket);
	};
	const TileIndex from = Station::Get(sale.station)->xy;
	{
	for (auto &[via, bucket] : this->packets) {
		for (size_t i = 0; i < bucket.size(); ++i) {
			CargoPacket *packet = bucket[i];
			const bool had_ticket = packet->ticket.train != VehicleID::Invalid();
			if (had_ticket) {
				if (CargoPacket *rest = sale.CheckTicket(*packet, true); rest != nullptr) {
					bucket.push_back(rest);
					touch_bucket(&bucket);
				}
				if (packet->ticket.train != VehicleID::Invalid()) continue;
				touch_bucket(&bucket);
			}
			const Station *destination = Station::GetIfValid(packet->passenger_destination);
			if (destination == nullptr || destination->index == sale.station) continue;
			/* An earlier sale found nothing to sell here. Leave the group out until
			 * that answer expires, so unsellable groups at the head of a long queue
			 * never use up the budget of every sliced pass. */
			if (!had_ticket && sale.RecentSaleMiss(destination->index, packet->through_fare >= 0)) continue;
			const uint64_t age_priority = static_cast<uint64_t>(UINT16_MAX - packet->periods_in_transit);
			(had_ticket ? rebookings : requests).push_back({packet, &bucket, age_priority});
		}
	}
	/* Release invalid tickets together before comparing itineraries. Otherwise a full
	 * section repeatedly opens and closes while adjacent packets are rebooked. */
	for (const Request &request : rebookings) {
		touch_bucket(request.bucket);
		if (CargoPacket *rest = sale.CheckTicket(*request.packet); rest != nullptr) {
			request.bucket->push_back(rest);
			requests.push_back({rest, request.bucket, request.priority});
		}
	}
	}
	if (requests.size() > 1) {
		/* Preserve the platform queue and the background slice boundary.
		 * The flow hop only seeds the queue. Competing train passengers
		 * are reordered by their selected rail leg below. */
		for (Request &request : requests) {
			const CargoPacket &p = *request.packet;
			const Station *via = Station::GetIfValid(p.GetNextHop());
			request.rail_distance = via != nullptr ? DistanceManhattan(from, via->xy) : 0;
			const uint near = std::min(128U, request.rail_distance);
			const uint bonus = near + std::min(128U, (request.rail_distance - near) / 4);
			request.priority = request.priority * 256 + (256 - bonus);
		}
		std::stable_sort(requests.begin(), requests.end(), [](const Request &a, const Request &b) {
			if (a.priority != b.priority) return a.priority < b.priority;
			if (a.rail_distance != b.rail_distance) return a.rail_distance > b.rail_distance;
			return a.packet->index < b.packet->index;
		});
	}
	/* Background sales visit every platform in rotation, so one pass may price
	 * only part of the queue. Tickets sold by the previous pass are skipped by
	 * the review above, and the route hints it left behind are replayed instead
	 * of searching the network again. An arrival sale is never sliced: the train
	 * is already at the platform and boarding must see a fully priced list. */
	const size_t budget = sale.sliced ? static_cast<size_t>(PASSENGER_SALE_BATCH) : std::numeric_limits<size_t>::max();
	const size_t count = std::min(requests.size(), budget);
	if (count > 1) {
		/* Compare only passengers actually competing for this departure.
		 * NextLeg can reuse a temporary ticket, so keep no references to it.
		 * CheckTicket rechecks the live itinerary after any section sells out. */
		using Departure = std::tuple<VehicleID, VehicleOrderID, uint8_t>;
		struct Ride { size_t slot; uint distance; };
		std::map<Departure, std::vector<Ride>> departures;
		for (size_t pos = 0; pos < count; ++pos) {
			const auto &ticket = sale.NextLeg(*requests[pos].packet);
			if (ticket.train == VehicleID::Invalid()) continue;
			const auto *train = Vehicle::GetIfValid(ticket.train);
			if (train == nullptr || train->type != VehicleType::Train) continue;
			const auto distance = PassengerBookedDistance(*train, ticket.call, sale.station, ticket.alight);
			if (!distance) continue;
			departures[{ticket.train, ticket.call, ticket.visit}].push_back({pos, *distance});
		}

		std::vector<Request> ranked;
		for (const auto &[departure, rides] : departures) {
			if (rides.size() < 2) continue;
			ranked.clear();
			for (const Ride &ride : rides) {
				auto &request = ranked.emplace_back(requests[ride.slot]);
				/* Aging only advances on board. Give a group that missed a
				 * seat an additional turn ahead of new arrivals of equal age.
				 * Distance earns half its maximum at 512 booked tiles and
				 * never outweighs eight aging periods. */
				constexpr uint64_t credit = 8 * 256;
				request.rail_distance = ride.distance;
				request.priority = uint64_t{request.packet->GetPeriodsInTransit()} * 256 +
						(request.packet->ticket.rebooking == PassengerRebooking::Full ? credit : 0) +
						credit * ride.distance / (512ULL + ride.distance);
			}
			std::stable_sort(ranked.begin(), ranked.end(), [](const Request &a, const Request &b) {
				if (a.priority != b.priority) return a.priority > b.priority;
				return a.rail_distance > b.rail_distance;
			});
			for (size_t n = 0; n < rides.size(); ++n) requests[rides[n].slot] = ranked[n];
		}
	}
	size_t i = 0;
	{
	for (; i < requests.size() && i < budget; ++i) {
		const Request request = requests[i];
		touch_bucket(request.bucket);
		if (CargoPacket *rest = sale.CheckTicket(*request.packet); rest != nullptr) {
			request.bucket->push_back(rest);
			requests.push_back({rest, request.bucket, request.priority});
		}
	}
	}
	for (CargoPacketList *bucket : touched_buckets) StationCargoList::CompactBucket(*bucket);
	return i < requests.size();
}

/** Compare services for each fixed destination, including passengers waiting under a different next-hop key. */
template <class Taction>
uint StationCargoList::BoardCargo(Taction action, std::span<const StationID> next, const Vehicle *vehicle, PassengerBoarding *boarding)
{
	const Vehicle *front = vehicle != nullptr ? vehicle->Primary() : nullptr;
	if (front != nullptr && vehicle->cargo_type == GetCargoTypeByLabel(CT_PASSENGERS) &&
			_settings_game.linkgraph.passenger_through_fares &&
			_settings_game.linkgraph.GetDistributionType(vehicle->cargo_type) != DistributionType::Manual) {
		const StationID board_station = boarding != nullptr ? boarding->station : front->last_station_visited;
		if (Station::IsValidID(board_station)) {
			action.board_carrier = front;
			action.board_station = board_station;
		}
	}
	if (boarding == nullptr || vehicle == nullptr || !_settings_game.linkgraph.passenger_ticketing ||
			vehicle->cargo_type != GetCargoTypeByLabel(CT_PASSENGERS) ||
			_settings_game.linkgraph.GetDistributionType(vehicle->cargo_type) == DistributionType::Manual) {
		if (action.board_carrier != nullptr && action.board_station != StationID::Invalid()) {
			action.walkup_carrier = action.board_carrier;
			action.walkup_station = action.board_station;
		}
		return this->ShiftCargo(action, next, true);
	}

	if (front == nullptr) return this->ShiftCargo(action, next, true);
	if (!IsPassengerTerminal(*Station::Get(boarding->station))) {
		/* Standalone docks and airports use the native loading queue. Price only
		 * the group that actually gets space, using its assigned CargoDist hop. */
		if (_settings_game.linkgraph.passenger_through_fares) {
			action.walkup_station = boarding->station;
			action.walkup_carrier = front;
		}
		return this->ShiftCargo(action, next, true);
	}
	const uint initial = action.MaxMove();
	std::vector<std::pair<StationID, CargoPacket *>> splits;
	/* A train's coaches share the static part of the eligibility check. Only
	 * skip a prefix of other services' tickets and incompatible walk-ups.
	 * A failed seat or ticket check must be revisited on the next coach. */
	auto *cursor = boarding->load_cursor;
	Iterator it = cursor != nullptr && cursor->has_value() ? **cursor : this->packets.begin();
	bool can_resume = cursor != nullptr;
	for (; it != this->packets.end() && action.MaxMove() > 0;) {
		CargoPacket *packet = *it;
		action.alight = StationID::Invalid();
		/* A different vehicle cannot honour this ticket. Periodic station sales
		 * and explicit timetable edits revalidate it even if this vehicle leaves. */
		if (packet->ticket.train != VehicleID::Invalid() && packet->ticket.train != front->index) { ++it; continue; }
		bool arrival_offer = false;
		if (front->type == VehicleType::Road) {
			/* Buses can price a new leg on arrival. Direct service to the final
			 * destination is an offer even if the assigned hop differs. A planned
			 * bus leg can also differ from the CargoDist hop. Validate its direction
			 * and transfer stop with CanBoardPassengerBus below. */
			arrival_offer = !packet->ticket.reviewed;
			if (packet->ticket.train == VehicleID::Invalid()) {
				if (std::ranges::find(next, packet->passenger_destination) != next.end()) {
					arrival_offer = true;
				} else if (packet->ticket.rebooking != PassengerRebooking::Bus &&
						it.GetKey() != StationID::Invalid() && std::ranges::find(next, it.GetKey()) == next.end()) {
					++it;
					continue;
				}
			}
		} else if (packet->ticket.train == VehicleID::Invalid()) {
			/* Pending groups need a sale. Other walk-ups need their assigned hop. */
			if (packet->ticket.rebooking != PassengerRebooking::None ||
					(it.GetKey() != StationID::Invalid() && std::ranges::find(next, it.GetKey()) == next.end())) {
				++it;
				continue;
			}
		}
		const bool prefix_only = can_resume;
		can_resume = false;
		/* Several coaches of the same consist run this pass with the same
		 * waiting packet. Reuse a review that changed neither the ticket nor
		 * the seat inventory; any sale or cancellation bumps the revision and
		 * forces a fresh check. */
		if (arrival_offer || packet->ticket.train != VehicleID::Invalid()) {
			const uint64_t noop_key = packet->index.base();
			const uint64_t noop_stamp = (uint64_t{front->index.base()} << 32) | static_cast<uint32_t>(boarding->inventory.Revision());
			const auto noop_found = boarding->checked_noop.find(noop_key);
			if (noop_found == boarding->checked_noop.end() || noop_found->second != noop_stamp) {
				const PassengerTicket before = packet->ticket;
				const uint64_t revision = boarding->inventory.Revision();
				if (CargoPacket *rest = boarding->CheckTicket(*packet); rest != nullptr) {
					splits.emplace_back(it.GetKey(), rest);
				} else if (revision == boarding->inventory.Revision() && before == packet->ticket) {
					boarding->checked_noop[noop_key] = noop_stamp;
				}
			}
		}
		const PassengerTicket &ticket = packet->ticket;
		/* A missed ticket needs a new verified rail leg before boarding another train.
		 * A bus, ship or aircraft can still serve a known CargoDist next hop. */
		if (ticket.rebooking == PassengerRebooking::Bus) {
			if (!CanBoardPassengerBus(*front, ticket, vehicle->cargo_type, ticket.alight == packet->passenger_destination)) { ++it; continue; }
			action.alight = ticket.alight;
			const uint take = std::min<uint>(packet->Count(), action.MaxMove());
			const uint room = boarding->inventory.Room(front->index, front->cur_real_order_index, 0, ticket.alight);
			boarding->inventory.Use(front->index, front->cur_real_order_index, 0, ticket.alight, take);
			if (room <= take) boarding->InvalidateSeatChoices();
		} else if (ticket.train == VehicleID::Invalid() && ticket.rebooking != PassengerRebooking::None) {
			/* A pending group can only use a vehicle going to its assigned next hop.
			 * Check that before looking up seats. A through ticket already has a
			 * locked fare, just as when NextLeg checks the same connection. */
			if (front->type != VehicleType::Road || it.GetKey() == StationID::Invalid() ||
					std::ranges::find(next, it.GetKey()) == next.end() ||
					(front->type == VehicleType::Road && (ticket.rebooking == PassengerRebooking::Full ||
					(Station::IsValidID(packet->passenger_destination) &&
					boarding->TicketFor(packet->passenger_destination, false, packet->through_fare >= 0).rebooking == PassengerRebooking::Full)))) {
				++it;
				continue;
			}
		}
		if (ticket.train != VehicleID::Invalid()) {
			if (ticket.visit != 0 || front->index != ticket.train || front->orders == nullptr || front->orders->index != ticket.schedule ||
					front->cur_real_order_index != ticket.call || !IsPassengerBoardingAt(*front, boarding->station) ||
					!PassengerLoadingOpen(*front) ||
					front->GetActiveServiceNumber() != ticket.number) {
				++it;
				continue;
			}
			action.alight = ticket.alight;
		}
		if (action.alight == StationID::Invalid() && it.GetKey() != StationID::Invalid() && std::ranges::find(next, it.GetKey()) == next.end()) { ++it; continue; }
		if (ticket.train == VehicleID::Invalid() && front->type != VehicleType::Road &&
				front->cur_real_order_index < front->GetNumOrders()) {
			/* A walk-up may use space left after all sold tickets, including downstream boardings. */
			const StationID stop = it.GetKey();
			const auto alight = packet->passenger_destination;
			const uint room = boarding->inventory.Room(front->index, front->cur_real_order_index, 0, alight);
			const uint take = std::min<uint>(packet->Count(), action.MaxMove());
			if (room == 0) { ++it; continue; }
			if (room < take) {
				CargoPacket *rest = packet->Split(packet->Count() - room);
				if (rest == nullptr) { ++it; continue; }
				splits.emplace_back(stop, rest);
			}
			boarding->inventory.Use(front->index, front->cur_real_order_index, 0, alight, std::min(take, room));
		}
		action.walkup_carrier = front;
		action.fare_hop = action.alight != StationID::Invalid() || front->type != VehicleType::Road ? action.alight : it.GetKey();
		action.walkup_station = ticket.train == VehicleID::Invalid() && _settings_game.linkgraph.passenger_through_fares ? boarding->station : StationID::Invalid();
		can_resume = prefix_only;
		if (action(*it)) it = this->packets.erase(it);
		else break;
	}
	if (cursor != nullptr) {
		if (can_resume && splits.empty()) *cursor = it;
		else cursor->reset();
	}
	for (const auto &[via, rest] : splits) this->packets.Insert(via, rest);
	return initial - action.MaxMove();
}

/**
 * Reserves cargo for loading onto the vehicle.
 * @param max_move Maximum amount of cargo to reserve.
 * @param dest VehicleCargoList to reserve for.
 * @param next_station Next station(s) the loading vehicle will visit.
 * @param current_tile Current tile the cargo handling is happening on.
 * @return Amount of cargo actually reserved.
 */
uint StationCargoList::Reserve(uint max_move, VehicleCargoList *dest, std::span<const StationID> next_station, TileIndex current_tile, const Vehicle *vehicle, PassengerBoarding *boarding)
{
	return this->BoardCargo(CargoReservation(this, dest, max_move, current_tile), next_station, vehicle, boarding);
}

/**
 * Loads cargo onto a vehicle. If the vehicle has reserved cargo load that.
 * Otherwise load cargo from the station.
 * @param max_move Amount of cargo to load.
 * @param dest Vehicle cargo list where the cargo resides.
 * @param next_station Next station(s) the loading vehicle will visit.
 * @param current_tile Current tile the cargo handling is happening on.
 * @return Amount of cargo actually loaded.
 * @note Vehicles may or may not reserve, depending on their orders. The two
 *       modes of loading are exclusive, though. If cargo is reserved we don't
 *       need to load unreserved cargo.
 */
uint StationCargoList::Load(uint max_move, VehicleCargoList *dest, std::span<const StationID> next_station, TileIndex current_tile, const Vehicle *vehicle, PassengerBoarding *boarding)
{
	uint move = std::min(dest->ActionCount(VehicleCargoList::MoveToAction::Load), max_move);
	if (move > 0) {
		this->reserved_count -= move;
		dest->Reassign<VehicleCargoList::MoveToAction::Load, VehicleCargoList::MoveToAction::Keep>(move);
		return move;
	} else {
		return this->BoardCargo(CargoLoad{this, dest, max_move, current_tile}, next_station, vehicle, boarding);
	}
}

/**
 * Routes packets with station "avoid" as next hop to a different place.
 * @param max_move Maximum amount of cargo to move.
 * @param dest List to append the cargo to.
 * @param avoid Station to exclude from routing and current next hop of packets to reroute.
 * @param avoid2 Additional station to exclude from routing.
 * @param ge GoodsEntry to get the routing info from.
 * @return The number of elements that got rerouted.
 */
uint StationCargoList::Reroute(uint max_move, StationCargoList *dest, StationID avoid, StationID avoid2, const GoodsEntry *ge)
{
	return this->ShiftCargo(StationCargoReroute(this, dest, max_move, avoid, avoid2, ge), {&avoid, 1}, false);
}

/**
 * Routes packets with station "avoid" as next hop to a different place.
 * @param max_move Maximum amount of cargo to move.
 * @param dest List to append the cargo to.
 * @param avoid Station to exclude from routing and current next hop of packets to reroute.
 * @param avoid2 Additional station to exclude from routing.
 * @param ge GoodsEntry to get the routing info from.
 */
uint StationCargoList::RerouteFromSource(uint max_move, StationCargoList *dest, StationID source, StationID avoid, StationID avoid2, const GoodsEntry *ge)
{
	return this->ShiftCargoFromSource(StationCargoReroute(this, dest, max_move, avoid, avoid2, ge), source, {&avoid, 1}, false);
}

/*
 * We have to instantiate everything we want to be usable.
 */
template class CargoList<VehicleCargoList, CargoPacketList>;
template class CargoList<StationCargoList, StationCargoPacketMap>;

/**
 * Moves some cargo from one designation to another.
 * @return Amount of cargo actually reassigned.
 */
template uint VehicleCargoList::Reassign<VehicleCargoList::MoveToAction::Deliver, VehicleCargoList::MoveToAction::Keep>(uint);
