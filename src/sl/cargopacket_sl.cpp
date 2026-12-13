/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file cargopacket_sl.cpp Code handling saving and loading of cargo packets */

#include "../stdafx.h"
#include "../debug.h"
#include "../cargopacket_fare.h"
#include "../vehicle_base.h"
#include "../station_base.h"
#include "../scope_info.h"
#include "../scope.h"
#include "../worker_thread.h"
#include <latch>
#include "../3rdparty/cpp-btree/btree_map.h"

#include "saveload.h"
#include "saveload_buffer.h"

#include "../safeguards.h"

extern btree::btree_map<uint64_t, Money> _cargo_packet_deferred_payments;

/**
 * Savegame conversion for cargopackets.
 */
/* static */ void CargoPacket::AfterLoad()
{
	if (IsSavegameVersionBefore(SLV_44)) {
		/* If we remove a station while cargo from it is still en route, payment calculation will assume
		 * 0, 0 to be the first_station of the cargo, resulting in very high payments usually. v->source_xy
		 * stores the coordinates, preserving them even if the station is removed. However, if a game is loaded
		 * where this situation exists, the cargo-first_station information is lost. in this case, we set the first_station
		 * to the current tile of the vehicle to prevent excessive profits
		 */
		for (const Vehicle *v : Vehicle::Iterate()) {
			const CargoPacketList *packets = v->cargo.Packets();
			for (VehicleCargoList::ConstIterator it(packets->begin()); it != packets->end(); it++) {
				CargoPacket *cp = *it;
				cp->source_xy = Station::IsValidID(cp->first_station) ? Station::Get(cp->first_station)->xy : v->tile;
			}
		}

		/* Store position of the station where the goods come from, so there
		 * are no very high payments when stations get removed. However, if the
		 * station where the goods came from is already removed, the first_station
		 * information is lost. In that case we set it to the position of this
		 * station */
		for (Station *st : Station::Iterate()) {
			for (CargoType c{}; c < NUM_CARGO; c++) {
				GoodsEntry *ge = &st->goods[c];

				if (ge->data == nullptr) continue;
				const StationCargoPacketMap *packets = ge->data->cargo.Packets();
				for (StationCargoList::ConstIterator it(packets->begin()); it != packets->end(); it++) {
					CargoPacket *cp = *it;
					cp->source_xy = Station::IsValidID(cp->first_station) ? Station::Get(cp->first_station)->xy : st->xy;
				}
			}
		}
	}

	if (IsSavegameVersionBefore(SLV_120)) {
		/* CargoPacket's first_station should be either StationID::Invalid() or a valid station */
		for (CargoPacket *cp : CargoPacket::Iterate()) {
			if (!Station::IsValidID(cp->first_station)) cp->first_station = StationID::Invalid();
		}
	}

	if (!IsSavegameVersionBefore(SLV_68)) {
		/* Only since version 68 we have cargo packets. Savegames from before used
		 * 'new CargoPacket' + cargolist.Append so their caches are already
		 * correct and do not need rebuilding. */
		for (Vehicle *v : Vehicle::Iterate()) v->cargo.InvalidateCache();

		for (Station *st : Station::Iterate()) {
			for (CargoType c{}; c < NUM_CARGO; c++) {
				if (st->goods[c].data != nullptr) st->goods[c].data->cargo.InvalidateCache();
			}
		}
	}

	if (IsSavegameVersionBefore(SLV_181)) {
		for (Vehicle *v : Vehicle::Iterate()) v->cargo.KeepAll();
	}

	/* Before this version, we didn't track how far cargo actually traveled in vehicles. Make best-effort estimates of this. */
	if (IsSavegameVersionBefore(SLV_CARGO_TRAVELLED) && SlXvIsFeatureMissing(XSLFI_CARGO_TRAVELLED)) {
		/* Update the cargo-traveled in stations as if they arrived from the source tile. */
		for (Station *st : Station::Iterate()) {
			for (size_t i = 0; i < NUM_CARGO; i++) {
				GoodsEntry &ge = st->goods[i];
				if (ge.data == nullptr) continue;
				auto *packets = ge.data->cargo.Packets();
				for (auto it = packets->begin(); it != packets->end(); it++) {
					for (CargoPacket *cp : it->second) {
						if (cp->source_xy != INVALID_TILE && cp->source_xy != st->xy) {
							cp->travelled.x = TileX(cp->source_xy) - TileX(st->xy);
							cp->travelled.y = TileY(cp->source_xy) - TileY(st->xy);
						}
					}
				}
			}
		}

		/* Update the cargo-traveled in vehicles as if they were loaded at the source tile. */
		for (Vehicle *v : Vehicle::Iterate()) {
			auto *packets = v->cargo.Packets();
			for (auto it = packets->begin(); it != packets->end(); it++) {
				if ((*it)->source_xy != INVALID_TILE) {
					(*it)->UpdateLoadingTile((*it)->source_xy);
				}
			}
		}
	}

#ifdef WITH_FULL_ASSERTS
	/* CPF_IN_VEHICLE in flags is a NOSAVE; it tells if cargo is in a vehicle or not. Restore the value in here. */
	for (Vehicle *v : Vehicle::Iterate()) {
		for (auto it = v->cargo.Packets()->begin(); it != v->cargo.Packets()->end(); it++) {
			(*it)->flags |= CPF_IN_VEHICLE;
		}
	}
#endif /* WITH_FULL_ASSERTS */
}

/**
 * Savegame conversion for cargopackets.
 */
/* static */ void CargoPacket::PostVehiclesAfterLoad()
{
	if (SlXvIsFeaturePresent(XSLFI_CHILLPP)) {
		extern std::map<VehicleID, CargoPacketList> _veh_cpp_packets;
		for (auto &iter : _veh_cpp_packets) {
			if (iter.second.empty()) continue;
			Vehicle *v = Vehicle::Get(iter.first);
			Station *st = Station::Get(v->Primary()->last_station_visited);
			assert_msg(st != nullptr, "{}", VehicleInfoDumper(v));
			for (CargoPacket *cp : iter.second) {
				st->goods[v->cargo_type].CreateData().cargo.AfterLoadIncreaseReservationCount(cp->count);
				v->cargo.Append(cp, VehicleCargoList::MoveToAction::Load);
				if (cp->source_xy != INVALID_TILE) {
					cp->UpdateLoadingTile(cp->source_xy);
				}
#ifdef WITH_FULL_ASSERTS
				/* CPF_IN_VEHICLE in flags is a NOSAVE; it tells if cargo is in a vehicle or not. Restore the value in here. */
				cp->flags |= CPF_IN_VEHICLE;
#endif /* WITH_FULL_ASSERTS */
			}
		}
		_veh_cpp_packets.clear();
	}
}

/**
 * Wrapper function to get the CargoPacket's internal structure while
 * some of the variables itself are private.
 * @return the saveload description for CargoPackets.
 */
NamedSaveLoadTable GetCargoPacketDesc()
{
	static const NamedSaveLoad _cargopacket_desc[] = {
		NSL("source",             SLE_VAR(CargoPacket, first_station,            SLE_UINT16)),
		NSL("source_xy",          SLE_VAR(CargoPacket, source_xy,                SLE_UINT32)),
		NSL("loaded_at_xy",       SLE_VAR(CargoPacket, next_hop,                 SLE_FILE_U32 | SLE_VAR_U16)),
		NSL("count",              SLE_VAR(CargoPacket, count,                    SLE_UINT16)),
		NSL("periods_in_transit", SLE_CONDVAR_X(CargoPacket, periods_in_transit, SLE_FILE_U8 | SLE_VAR_U16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_MORE_CARGO_AGE, 0, 0))),
		NSL("periods_in_transit", SLE_CONDVAR_X(CargoPacket, periods_in_transit, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_MORE_CARGO_AGE))),
		NSL("feeder_share",       SLE_VAR(CargoPacket, feeder_share,             SLE_INT64)),
		NSL("passenger_destination", SLE_CONDVAR_X(CargoPacket, passenger_destination, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS))),
		NSL("passenger_alight", SLE_CONDVAR_X(CargoPacket, passenger_alight, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 2))),
		NSL("ticket_train", SLE_CONDVAR_X(CargoPacket, ticket.train, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("ticket_schedule", SLE_CONDVAR_X(CargoPacket, ticket.schedule, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("ticket_call", SLE_CONDVAR_X(CargoPacket, ticket.call, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("bus_via", SLE_CONDVAR_X(CargoPacket, ticket.bus_via, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 6))),
		NSL("ticket_alight", SLE_CONDVAR_X(CargoPacket, ticket.alight, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("ticket_timetable_duration", SLE_CONDVAR_X(CargoPacket, ticket.timetable_duration, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("ticket_untimed", SLE_CONDVAR_X(CargoPacket, ticket.untimed, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("ticket_number", SLE_CONDSSTR_X(CargoPacket, ticket.number, SLE_STR, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 3))),
		NSL("ticket_rebooking", SLE_CONDVAR_X(CargoPacket, ticket.rebooking, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 4))),
		NSL("ticket_visit", SLE_CONDVAR_X(CargoPacket, ticket.visit, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
		NSL("ticket_reviewed", SLE_CONDVAR_X(CargoPacket, ticket.reviewed, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
		NSL("ticket_capacity", SLE_CONDVAR_X(CargoPacket, ticket.capacity, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
		NSL("ticket_issued", SLE_CONDVAR_X(CargoPacket, ticket.issued, SLE_UINT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 5))),
		NSL("passenger_start_tick", SLE_CONDVAR_X(CargoPacket, passenger_start_tick, SLE_UINT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS))),
		NSL("ticket_quoted_fare", SLE_CONDVAR_X(CargoPacket, ticket.quoted_fare, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 9))),
		NSL("ticket_quoted_shares", SLE_CONDVARVEC_X(CargoPacket, ticket.quoted_shares, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 9))),
		NSL("fare_shares", SLE_CONDVARVEC_X(CargoPacket, fare_shares, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 9))),
			NSL("ticket_quoted_distance", SLE_CONDVAR_X(CargoPacket, ticket.quoted_distance, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 13))),
			NSL("ticket_quoted_pending", SLE_CONDVAR_X(CargoPacket, ticket.quoted_pending, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("through_distance", SLE_CONDVAR_X(CargoPacket, through_distance, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 13))),
			NSL("through_fare", SLE_CONDVAR_X(CargoPacket, through_fare, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 8))),
			NSL("fare_interchange", SLE_CONDVAR_X(CargoPacket, fare_interchange, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 8))),
			NSL("fare_mileage", SLE_CONDVARVEC_X(CargoPacket, fare_mileage, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 8))),
			NSL("fare_pending", SLE_CONDVAR_X(CargoPacket, fare_pending, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_leg_active", SLE_CONDVAR_X(CargoPacket, fare_leg_active, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_leg_locked", SLE_CONDVAR_X(CargoPacket, fare_leg_locked, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_leg_locked_price", SLE_CONDVAR_X(CargoPacket, fare_leg_locked_price, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_leg_distance", SLE_CONDVAR_X(CargoPacket, fare_leg_distance, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_leg_start_lateness", SLE_CONDVAR_X(CargoPacket, fare_leg_start_lateness, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_leg_start_travel_ticks", SLE_CONDVAR_X(CargoPacket, fare_leg_start_travel_ticks, SLE_UINT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
			NSL("fare_settled", SLE_CONDVARVEC_X(CargoPacket, fare_settled, SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
		NSL("external_source_city", SLE_CONDVAR_X(CargoPacket, external_source_city, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_distance", SLE_CONDVAR_X(CargoPacket, external_distance, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("source_type",        SLE_CONDVAR(CargoPacket, source.type,          SLE_UINT8,  SLV_125, SL_MAX_VERSION)),
		NSL("source_id",          SLE_CONDVAR(CargoPacket, source.id,            SLE_UINT16, SLV_125, SL_MAX_VERSION)),
		NSL("travelled.x",        SLE_CONDVAR_X(CargoPacket, travelled.x,        SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TRAVELLED))),
		NSL("travelled.y",        SLE_CONDVAR_X(CargoPacket, travelled.y,        SLE_INT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CARGO_TRAVELLED))),

		/* Used to be paid_for, but that got changed. */
		NSL("", SLE_CONDNULL(1, SL_MIN_VERSION, SLV_121)),
	};
	return _cargopacket_desc;
}

/** Compile the filtered CAPA layout once. Unknown fields use the normal table writer. */
struct CargoPacketSaveField {
	size_t offset;
	enum class Kind : uint8_t { Boolean, U8, U16, U32, U64, Widen16, String, UnsignedList, SignedList, Other } kind = Kind::Other;

	explicit CargoPacketSaveField(const SaveLoad &field) : offset(field.global ? 0 : field.offset)
	{
		if (field.global) return;
		const auto type = field.conv;
		if (field.cmd == SL_STDSTR && type == SLE_STR) this->kind = Kind::String;
		else if (field.cmd == SL_VARVEC && type == SLE_UINT32) this->kind = Kind::UnsignedList;
		else if (field.cmd == SL_VARVEC && type == SLE_INT32) this->kind = Kind::SignedList;
		else if (field.cmd != SL_VAR) return;
		else if (type == (SLE_FILE_U32 | SLE_VAR_U16)) this->kind = Kind::Widen16;
		else if (type == SLE_BOOL) this->kind = Kind::Boolean;
		else if (type == SLE_UINT8 || type == SLE_INT8) this->kind = Kind::U8;
		else if (type == SLE_UINT16 || type == SLE_INT16) this->kind = Kind::U16;
		else if (type == SLE_UINT32 || type == SLE_INT32) this->kind = Kind::U32;
		else if (type == SLE_UINT64 || type == SLE_INT64) this->kind = Kind::U64;
	}

	template <typename T>
	T Read(const CargoPacket *packet) const
	{
		T value;
		memcpy(&value, reinterpret_cast<const uint8_t *>(packet) + this->offset, sizeof(value));
		return value;
	}
};

/** Workers only read the frozen packet and write a private row. A zero length
 * requests the standard serializer on the simulation thread, including for
 * unusually long tickets or fare lists. */
struct CargoPacketSaveRow {
	CargoPacket *packet;
	size_t length;
	uint8_t data[512];

	template <typename T>
	bool WriteList(RawMemoryDumper &out, const T &list) const
	{
		const size_t left = std::end(this->data) - out.buf;
		if (left < 5 || list.size() > (left - 5) / sizeof(typename T::value_type)) return false;
		out.RawWriteSimpleGamma(list.size());
		if constexpr (std::is_same_v<T, std::string>) {
			memcpy(out.buf, list.data(), list.size());
			out.buf += list.size();
		} else {
			for (auto value : list) out.RawWriteUint32(static_cast<uint32_t>(value));
		}
		return true;
	}

	void Encode(const std::vector<CargoPacketSaveField> &fields)
	{
		this->length = 0;
		RawMemoryDumper out(this->data);
		const CargoPacket *cp = this->packet;
		for (const auto &field : fields) {
			if (std::end(this->data) - out.buf < 8) return;
			const auto *ptr = reinterpret_cast<const uint8_t *>(cp) + field.offset;
			using Kind = CargoPacketSaveField::Kind;
			switch (field.kind) {
				case Kind::Boolean: out.RawWriteByte(field.Read<bool>(cp) ? 1 : 0); break;
				case Kind::U8: out.RawWriteByte(field.Read<uint8_t>(cp)); break;
				case Kind::U16: out.RawWriteUint16(field.Read<uint16_t>(cp)); break;
				case Kind::U32: out.RawWriteUint32(field.Read<uint32_t>(cp)); break;
				case Kind::U64: out.RawWriteUint64(field.Read<uint64_t>(cp)); break;
				case Kind::Widen16: out.RawWriteUint32(field.Read<uint16_t>(cp)); break;
				case Kind::String:
					if (!this->WriteList(out, *reinterpret_cast<const std::string *>(ptr))) return;
					break;
				case Kind::UnsignedList:
					if (!this->WriteList(out, *reinterpret_cast<const std::vector<uint32_t> *>(ptr))) return;
					break;
				case Kind::SignedList:
					if (!this->WriteList(out, *reinterpret_cast<const std::vector<int32_t> *>(ptr))) return;
					break;
				case Kind::Other: return;
			}
		}
		this->length = out.buf - this->data;
	}
};

static void Save_CAPA()
{
	const SaveLoadTableData slt = SlTableHeader(GetCargoPacketDesc());
	/* Cap scratch space at about 2 MiB regardless of the packet count. */
	constexpr size_t batch = 4096;
	if (CargoPacket::GetNumItems() < batch) {
		for (CargoPacket *cp : CargoPacket::Iterate()) {
			SlSetArrayIndex(cp->index);
			SlObjectSaveFiltered(cp, slt);
		}
		return;
	}

	std::vector<CargoPacketSaveField> fields;
	for (const auto &field : slt) fields.emplace_back(field);
	auto rows = std::make_unique_for_overwrite<CargoPacketSaveRow[]>(batch);
	MemoryDumper *dumper = MemoryDumper::GetCurrent();
	auto flush = [&](size_t count) {
		auto encode = [&](CargoPacketSaveRow *first, size_t n) {
			for (size_t i = 0; i < n; ++i) first[i].Encode(fields);
		};
		constexpr size_t parts = 4;
		const size_t step = count / parts;
		if (count < 1024) {
			encode(rows.get(), count);
		} else {
			std::latch done(parts - 1);
			std::ptrdiff_t remaining = parts - 1;
			struct Job {
				decltype(encode) *run;
				std::latch *done;
				size_t step;
			};
			Job job{&encode, &done, step};
			auto join = scope_guard([&]() {
				if (remaining != 0) done.count_down(remaining);
				done.wait();
			});
			auto work = [](Job *job, CargoPacketSaveRow *first) {
				(*job->run)(first, job->step);
				job->done->count_down();
			};
			for (size_t i = 0; i < parts - 1; ++i) {
				_general_worker_pool.EnqueueJob<work>(&job, rows.get() + i * step);
				--remaining;
			}
			encode(rows.get() + (parts - 1) * step, count - (parts - 1) * step);
		}
		/* Keep array indices, holes and all shared save state on this thread. */
		for (size_t i = 0; i < count; ++i) {
			auto &row = rows[i];
			SlSetArrayIndex(row.packet->index);
			if (row.length == 0) {
				SlObjectSaveFiltered(row.packet, slt);
			} else {
				SlSetLength(row.length);
				dumper->CopyBytes(row.data, row.length);
			}
		}
	};
	size_t count = 0;
	for (CargoPacket *cp : CargoPacket::Iterate()) {
		rows[count++].packet = cp;
		if (count == batch) {
			flush(count);
			count = 0;
		}
	}
	if (count != 0) flush(count);
}

/**
 * Load the cargo packets.
 */
static void Load_CAPA()
{
	SaveLoadTableData slt = SlTableHeaderOrRiff(GetCargoPacketDesc());

	int index;
	while ((index = SlIterateArray()) != -1) {
		CargoPacket *cp = CargoPacket::CreateAtIndex(CargoPacketID(index));
		SlObjectLoadFiltered(cp, slt);
		auto validate = [](std::vector<uint32_t> &shares, int32_t price, bool settled_per_leg) {
			if (shares.empty()) return;
			if (price < 0 || shares.size() % 2 != 0) SlErrorCorrupt("Invalid fare allocation");
			if (settled_per_leg) return; // v17+: completed legs live in fare_settled (signed); fare_shares holds remaining planned legs only.
			uint64_t total = 0;
			for (size_t i = 0; i < shares.size(); i += 2) total += shares[i + 1];
			if (total == static_cast<uint32_t>(price)) return;
			if (SlXvIsFeaturePresent(XSLFI_PASSENGER_DESTINATIONS, 15) &&
					RepairWrappedPassengerFareShares(shares, price)) return;
			SlErrorCorrupt("Inconsistent fare allocation");
		};
		const bool v17 = SlXvIsFeaturePresent(XSLFI_PASSENGER_DESTINATIONS, 17);
		validate(cp->fare_shares, cp->through_fare, v17);
		validate(cp->ticket.quoted_shares, cp->ticket.quoted_fare, v17);
		if (cp->fare_settled.size() % 2 != 0 || cp->fare_settled.size() > MAX_COMPANIES * 8 ||
				cp->fare_mileage.size() > MAX_COMPANIES * 4 || cp->through_fare < -1 ||
				(cp->fare_interchange != INVALID_TILE && cp->fare_interchange.base() >= Map::Size())) SlErrorCorrupt("Invalid passenger fare");
	}
}

/**
 * Save cargo packet deferred payments.
 */
void Save_CPDP()
{
	SlSetLength(16 * _cargo_packet_deferred_payments.size());

	for (auto &it : _cargo_packet_deferred_payments) {
		SlWriteUint64(it.first);
		SlWriteUint64(it.second);
	}
}

/**
 * Load cargo packet deferred payments.
 */
void Load_CPDP()
{
	uint count = static_cast<uint>(SlGetFieldLength() / 16);
	uint last_cargo_packet_id = std::numeric_limits<uint32_t>::max();

	for (uint i = 0; i < count; i++) {
		uint64_t k = SlReadUint64();
		uint64_t v = SlReadUint64();
		_cargo_packet_deferred_payments[k] = v;
		if (k >> 32 != last_cargo_packet_id) {
			last_cargo_packet_id = k >> 32;
			CargoPacket::Get(last_cargo_packet_id)->flags |= CargoPacket::CPF_HAS_DEFERRED_PAYMENT;
		}
	}
}



/** Chunk handlers related to cargo packets. */
static const ChunkHandler cargopacket_chunk_handlers[] = {
	{ 'CAPA', Save_CAPA, Load_CAPA, nullptr, nullptr, ChunkType::Table },
	{ 'CPDP', Save_CPDP, Load_CPDP, nullptr, nullptr, ChunkType::Riff  },
};

extern const ChunkHandlerTable _cargopacket_chunk_handlers(cargopacket_chunk_handlers);
