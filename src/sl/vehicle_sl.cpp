/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file vehicle_sl.cpp Code handling saving and loading of vehicles */

#include "../stdafx.h"
#include "../debug.h"
#include "../vehicle_func.h"
#include "../train.h"
#include "../buried_rail_depot.h"
#include "../train_cmd.h"
#include "../roadveh.h"
#include "../underground_road.h"
#include "../ship.h"
#include "../aircraft.h"
#include "../station_base.h"
#include "../effectvehicle_base.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../disaster_vehicle.h"
#include "../scope_info.h"
#include "../string_func.h"
#include "../error.h"
#include "../strings_func.h"
#include "../economy_base.h"
#include "../event_logs.h"
#include "../date_func.h"
#include "../3rdparty/cpp-btree/btree_map.h"
#include "../3rdparty/robin_hood/robin_hood.h"
#include "../core/format.hpp"

#include "saveload.h"
#include "saveload_buffer.h"
#include "vehicle_sl.h"

#include "table/strings.h"

#include <map>

#include "../safeguards.h"

bool IsShelteredBuriedRailDepotStateValid(const Train &part);

extern btree::btree_multimap<VehicleID, PendingSpeedRestrictionChange> _pending_speed_restriction_change_map;

extern SaveLoadStructHandlerFactory MakeOrderExtraDataStructHandler();

/* Defined in roadveh_transport.cpp. Declared locally instead of in a public
 * header so touching this never forces a full rebuild. */
void RVTransportRebuildWeightIndex();

namespace {
struct RVTransportLoadWeightIndexScope {
	RVTransportLoadWeightIndexScope() { RVTransportRebuildWeightIndex(); }

	RVTransportLoadWeightIndexScope(const RVTransportLoadWeightIndexScope &) = delete;
	RVTransportLoadWeightIndexScope &operator=(const RVTransportLoadWeightIndexScope &) = delete;
};

}

/**
 * Link front and rear multiheaded engines to each other
 * This is done when loading a savegame
 */
void ConnectMultiheadedTrains()
{
	for (Train *v : Train::Iterate()) {
		v->other_multiheaded_part = nullptr;
	}
	/* Our v2 named refs already identify both halves. Do not let the legacy
	 * matching pass change roles or sprites before those exact refs load. */
	if (_sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN] == 2) {
		for (const Train *v : Train::Iterate()) {
			if (v->saved_train_unit_main != VehicleID::Invalid()) return;
		}
	}

	/* v4 encodes the rear half's exact front main. Do not guess a partner (or
	 * change subtype/sprite) before chain pointers and these refs are restored. */
	if (SlXvIsFeaturePresent(XSLFI_TRAIN_UNIT_MAIN, 4)) return;

	for (Train *v : Train::Iterate()) {
		if (!v->IsFrontEngine() && !v->IsFreeWagon() && !v->IsFrontWagon()) continue;

		bool has_unit_main_flags = false;
		for (Train *u = v; u != nullptr; u = u->Next()) {
			if (u->IsSavedUnitMain()) { has_unit_main_flags = true; break; }
		}

		if (has_unit_main_flags) {
			/* New save format: the front and rear halves may appear in either
			 * order. Pair complementary halves without changing their roles or
			 * sprites. */
			for (Train *u = v; u != nullptr; u = u->Next()) {
				if (!u->IsMultiheaded() || u->other_multiheaded_part != nullptr) continue;
				Train *w = nullptr;
				for (Train *cand = v; cand != nullptr; cand = cand->Next()) {
					if (cand == u || !cand->IsMultiheaded() || cand->other_multiheaded_part != nullptr) continue;
					if (cand->engine_type != u->engine_type) continue;
					if (cand->IsEngine() == u->IsEngine()) continue;
					if (w == nullptr) w = cand;
				}
				if (w != nullptr) {
					u->other_multiheaded_part = w;
					w->other_multiheaded_part = u;
				} else if (u->IsEngine()) {
					u->ClearMultiheaded();
				} else {
					/* Orphan rear half: make it a standalone front engine
					 * instead of leaving a non-engine vehicle behind. */
					u->SetEngine();
					u->spritenum--;
					u->ClearMultiheaded();
				}
			}
			continue;
		}

		if (!v->IsFrontEngine() && !v->IsFreeWagon() && !v->IsFrontWagon()) continue;

		/* Two ways to associate multiheaded parts to each other:
		 * sequential-matching: Trains shall be arranged to look like <..>..<..>..<..>..
		 * bracket-matching:    Free vehicle chains shall be arranged to look like ..<..<..>..<..>..>..
		 *
		 * Note: Old savegames might contain chains which do not comply with these rules, e.g.
		 *   - the front and read parts have invalid orders
		 *   - different engine types might be combined
		 *   - there might be different amounts of front and rear parts.
		 *
		 * Note: The multiheaded parts need to be matched exactly like they are matched on the server, else desyncs will occur.
		 *   This is why two matching strategies are needed.
		 */

		bool sequential_matching = v->IsFrontEngine();

		for (Train *u = v; u != nullptr; u = u->GetNextVehicle()) {
			if (u->other_multiheaded_part != nullptr) continue; // we already linked this one

			if (u->IsMultiheaded()) {
				if (!u->IsEngine()) {
					/* we got a rear car without a front car. We will convert it to a front one */
					u->SetEngine();
					u->spritenum--;
				}

				/* Find a matching back part */
				EngineID eid = u->engine_type;
				Train *w;
				if (sequential_matching) {
					for (w = u->GetNextVehicle(); w != nullptr; w = w->GetNextVehicle()) {
						if (w->engine_type != eid || w->other_multiheaded_part != nullptr || !w->IsMultiheaded()) continue;

						/* we found a car to partner with this engine. Now we will make sure it face the right way */
						if (w->IsEngine()) {
							w->ClearEngine();
							w->spritenum++;
						}
						break;
					}
				} else {
					uint stack_pos = 0;
					for (w = u->GetNextVehicle(); w != nullptr; w = w->GetNextVehicle()) {
						if (w->engine_type != eid || w->other_multiheaded_part != nullptr || !w->IsMultiheaded()) continue;

						if (w->IsEngine()) {
							stack_pos++;
						} else {
							if (stack_pos == 0) break;
							stack_pos--;
						}
					}
				}

				if (w != nullptr) {
					w->other_multiheaded_part = u;
					u->other_multiheaded_part = w;
				} else {
					/* we got a front car and no rear cars. We will fake this one for forget that it should have been multiheaded */
					u->ClearMultiheaded();
				}
			}
		}
	}
}

/** Restore exact v4 refs, or conservatively recover the historical train-unit formats. */
void RebuildTrainUnitMains()
{
	const uint16_t version = _sl_xv_feature_versions[XSLFI_TRAIN_UNIT_MAIN];
	/* Local v2 saves used a separate named 32-bit field. Upstream v2 stores
	 * orientation markers instead, so never reinterpret one format as the other. */
	bool local_exact_refs = false;
	if (version == 2) {
		for (const Train *u : Train::Iterate()) {
			local_exact_refs |= u->saved_train_unit_main != VehicleID::Invalid();
		}
	}
	SlTrainUnitMainLegacyEncoding encoding = SlGetTrainUnitMainLegacyEncoding();
	if (version == 3 && encoding == SlTrainUnitMainLegacyEncoding::Unknown) {
		/* The writer chose one encoding for the whole save, not per consist. */
		bool consistent[2] = {true, true};
		uint exact[2] = {};
		std::map<const Train *, std::array<Train *, 2>> decoded;
		for (Train *p : Train::Iterate()) {
			if (!p->IsArticulatedPart()) continue;
			Train *left = p->Previous(), *right = p->Next();
			while (left != nullptr && left->IsArticulatedPart()) left = left->Previous();
			while (right != nullptr && right->IsArticulatedPart()) right = right->Next();
			Train *candidates[2] = {
				left != nullptr && left->SavedUnitMainPartsFollow() && (!left->IsMultiheaded() || left->IsEngine()) ? left : nullptr,
				right != nullptr && right->SavedUnitMainPartsPrecede() && (!right->IsMultiheaded() || right->IsEngine()) ? right : nullptr,
			};
			Train *mains[2] = {};
			for (uint offset = 0; offset < 2; offset++) {
				uint matches = 0;
				for (Train *cand : candidates) {
					if (cand == nullptr || ((cand->index.base() + offset) & 0xFFFF) != p->GetSavedUnitMainID()) continue;
					mains[offset] = cand;
					matches++;
				}
				if (matches != 1) mains[offset] = nullptr;
				if (mains[offset] != nullptr) exact[offset]++;
				if (matches == 0 && p->GetSavedUnitMainID() != 0) consistent[offset] = false;
			}
			decoded.emplace(p, std::array<Train *, 2>{mains[0], mains[1]});
		}
		for (Train *head : Train::Iterate()) {
			if (head->Previous() != nullptr) continue;
			bool reached_right[2] = {};
			for (Train *p = head; p != nullptr; p = p->Next()) {
				if (!p->IsArticulatedPart()) { reached_right[0] = reached_right[1] = false; continue; }
				Train *right = p->Next();
				while (right != nullptr && right->IsArticulatedPart()) right = right->Next();
				for (uint offset = 0; offset < 2; offset++) {
					Train *main = decoded.at(p)[offset];
					if (main == nullptr) continue;
					if (main == right) reached_right[offset] = true;
					else if (reached_right[offset]) consistent[offset] = false;
				}
			}
		}
		if (consistent[0] != consistent[1]) {
			encoding = consistent[0] ? SlTrainUnitMainLegacyEncoding::Raw : SlTrainUnitMainLegacyEncoding::Offset;
		} else {
			encoding = exact[0] > exact[1] ? SlTrainUnitMainLegacyEncoding::Raw : SlTrainUnitMainLegacyEncoding::Offset;
		}
	}
	for (Train *head : Train::Iterate()) {
		if (head->Previous() != nullptr) continue;
		std::vector<Train *> chain;
		std::vector<Train *> bases;
		for (Train *u = head; u != nullptr; u = u->Next()) {
			u->SetUnitMain(nullptr);
			chain.push_back(u);
			if (!u->IsArticulatedPart()) bases.push_back(u);
		}

		if (local_exact_refs) {
			for (Train *u : chain) u->other_multiheaded_part = nullptr;
			for (Train *u : chain) {
				Train *main = Train::GetIfValid(u->saved_train_unit_main);
				if (main == nullptr || main->First() != head || main->IsArticulatedPart()) continue;
				if (main != u && !u->IsArticulatedPart()) {
					if (!u->IsMultiheaded() || u->IsEngine() || !main->IsMultiheaded() || !main->IsEngine() ||
						u->engine_type != main->engine_type || main->other_multiheaded_part != nullptr) continue;
					u->other_multiheaded_part = main;
					main->other_multiheaded_part = u;
				}
				/* Make the recovered base explicit for the next v4 save. */
				main->SetUnitMain(main);
				u->SetUnitMain(main);
			}
			continue;
		}

		if (version >= 4) {
			/* Some older live consists saved a missing wagon base and assigned
			 * its adjacent articulated run to the next, different engine. Recover
			 * only a uniform run with exactly one adjacent matching null base and
			 * demonstrably incompatible saved refs. Ambiguous/different corruption
			 * still reaches the strict reference/contiguity checks below. */
			for (size_t i = 0; i < chain.size();) {
				if (!chain[i]->IsArticulatedPart()) { ++i; continue; }
				const size_t begin = i;
				while (i < chain.size() && chain[i]->IsArticulatedPart()) ++i;
				Train *candidate = nullptr;
				uint candidates = 0;
				for (Train *base : {begin == 0 ? nullptr : chain[begin - 1], i == chain.size() ? nullptr : chain[i]}) {
					if (base != nullptr && !base->IsMultiheaded() && base->GetSavedUnitMainID() == 0 && base->engine_type == chain[begin]->engine_type) { candidate = base; ++candidates; }
				}
				if (candidates != 1) continue;
				bool incompatible = true;
				for (size_t j = begin; j < i; ++j) {
					const uint32_t encoded = chain[j]->GetSavedUnitMainID();
					const Train *wrong = encoded == 0 ? nullptr : Train::GetIfValid(VehicleID{encoded - 1});
					if (chain[j]->engine_type != candidate->engine_type || wrong == nullptr || wrong->First() != head || wrong->IsArticulatedPart() || wrong->engine_type == candidate->engine_type) incompatible = false;
				}
				if (!incompatible) continue;
				candidate->SetSavedUnitMainID(candidate->index.base() + 1);
				for (size_t j = begin; j < i; ++j) chain[j]->SetSavedUnitMainID(candidate->index.base() + 1);
				Debug(sl, 1, "Recovered missing train unit base {} for {} adjacent articulated parts", candidate->index, i - begin);
			}
			for (Train *u : chain) {
				const uint32_t encoded = u->GetSavedUnitMainID();
				if (encoded == 0) continue; // Null membership is valid, including crashed remnants.
				Train *main = Train::GetIfValid(VehicleID(encoded - 1));
				if (main == nullptr || main->First() != head || main->IsArticulatedPart() ||
						main->GetSavedUnitMainID() != main->index.base() + 1) {
					SlErrorCorrupt("Invalid train unit main reference");
				}
				if (main != u && !u->IsArticulatedPart() && !(u->IsMultiheaded() && !u->IsEngine())) {
					SlErrorCorrupt("Invalid train unit member");
				}
				u->SetUnitMain(main);
				if (!u->IsArticulatedPart() && main != u) {
					if (!main->IsMultiheaded() || !main->IsEngine() || main->engine_type != u->engine_type ||
							main->other_multiheaded_part != nullptr) SlErrorCorrupt("Invalid train dual-headed reference");
					u->other_multiheaded_part = main;
					main->other_multiheaded_part = u;
				}
			}
			/* Every articulated member lies in one consecutive segment next to its
			 * base; cross-unit same-chain refs are not a valid v4 encoding.
			 *
			 * Build a pointer -> chain-index map and group the parts by main once.
			 * The old check walked the whole chain and then the whole segment for
			 * every part, which was O(L^2) per consist. */
			std::map<const Train *, size_t> chain_index;
			for (size_t i = 0; i < chain.size(); i++) chain_index.emplace(chain[i], i);

			std::map<const Train *, std::vector<size_t>> parts_by_main;
			for (size_t i = 0; i < chain.size(); i++) {
				Train *u = chain[i];
				if (!u->IsArticulatedPart() || !u->HasUnitMain()) continue;
				parts_by_main[Train::From(u->GetUnitMain())].push_back(i);
			}

			struct MainCheck {
				size_t main_index;
				size_t left_start;
				size_t right_end;
				std::vector<size_t> indices;
			};
			std::map<const Train *, MainCheck> checks;
			for (const auto &[main, indices] : parts_by_main) {
				auto found = chain_index.find(main);
				if (found == chain_index.end()) continue;
				const size_t m = found->second;
				size_t left_start = m;
				while (left_start > 0 && std::binary_search(indices.begin(), indices.end(), left_start - 1)) --left_start;
				size_t right_end = m;
				while (right_end + 1 < chain.size() && std::binary_search(indices.begin(), indices.end(), right_end + 1)) ++right_end;
				checks.emplace(main, MainCheck{m, left_start, right_end, indices});
			}

			for (size_t i = 0; i < chain.size(); i++) {
				Train *u = chain[i];
				if (u->IsMultiheaded() && u->other_multiheaded_part == nullptr &&
						!u->vehstatus.Test(VehState::Crashed) && !head->Primary()->vehstatus.Test(VehState::Crashed)) {
					SlErrorCorrupt("Unpaired train dual-headed unit");
				}
				if (!u->IsArticulatedPart() || !u->HasUnitMain()) continue;
				Train *main = Train::From(u->GetUnitMain());
				auto check_it = checks.find(main);
				if (check_it == checks.end()) SlErrorCorrupt("Non-contiguous train articulated unit");
				const MainCheck &check = check_it->second;
				/* Keep the original order of checks: contiguity on this part's
				 * side first, then the neighbour on the opposite side. */
				if (i < check.main_index) {
					if (i < check.left_start) SlErrorCorrupt("Non-contiguous train articulated unit");
					const size_t other = check.main_index + 1;
					if (other < chain.size() && std::binary_search(check.indices.begin(), check.indices.end(), other)) {
						SlErrorCorrupt("Train unit base lies inside articulated run");
					}
				} else if (i > check.main_index) {
					if (i > check.right_end) SlErrorCorrupt("Non-contiguous train articulated unit");
					if (check.main_index > 0) {
						const size_t other = check.main_index - 1;
						if (std::binary_search(check.indices.begin(), check.indices.end(), other)) {
							SlErrorCorrupt("Train unit base lies inside articulated run");
						}
					}
				} else {
					SlErrorCorrupt("Non-contiguous train articulated unit");
				}
			}
			continue;
		}

		/* Legacy dual halves have already been connected by the historical loader. */
		for (Train *u : chain) {
			if (u->IsMultiheaded() && u->other_multiheaded_part != nullptr) {
				Train *main = u->IsEngine() ? u : u->other_multiheaded_part;
				u->SetUnitMain(main);
			} else if (version != 0 && u->IsSavedUnitMain() && !u->IsArticulatedPart()) {
				u->SetUnitMain(u);
			}
		}
		/* Before unit-main was stored, articulated vehicles were written base
		 * first, even when the train drove backwards. Pool IDs can be reused;
		 * they are not evidence that the following base owns a preceding part. */
		if (version == 0) {
			Train *main = nullptr;
			for (Train *part : chain) {
				if (!part->IsArticulatedPart()) {
					main = part;
					continue;
				}
				if (main == nullptr || main->IsRearDualheaded()) continue;
				main->SetUnitMain(main);
				part->SetUnitMain(main);
			}
			continue;
		}
		std::sort(bases.begin(), bases.end(), [](const Train *a, const Train *b) { return a->index < b->index; });

		struct PartEvidence {
			Train *part;
			std::vector<Train *> candidates;
			Train *allocation_main;
		};
		std::vector<PartEvidence> parts;
		for (size_t i = 0; i < chain.size();) {
			if (!chain[i]->IsArticulatedPart()) { i++; continue; }
			const size_t start = i;
			while (i < chain.size() && chain[i]->IsArticulatedPart()) i++;
			Train *left = start == 0 ? nullptr : chain[start - 1];
			Train *right = i == chain.size() ? nullptr : chain[i];
			std::vector<Train *> candidates;
			/* Only inward-facing adjacent bases can own this run. Both may own a
			 * subset: [B,b,a,A] is not one unit. Part engine types need not match. */
			if (left != nullptr && (!left->IsMultiheaded() || left->IsEngine()) &&
					(version < 2 || left->SavedUnitMainPartsFollow())) candidates.push_back(left);
			if (right != nullptr && (!right->IsMultiheaded() || right->IsEngine()) &&
					(version < 2 || right->SavedUnitMainPartsPrecede())) candidates.push_back(right);
			for (size_t j = start; j < i; j++) {
				Train *p = chain[j];
				/* Pool allocation is ascending, not necessarily contiguous. The last
				 * base allocated before this part separates merged opposite runs. */
				auto next_base = std::lower_bound(bases.begin(), bases.end(), p,
						[](const Train *a, const Train *b) { return a->index < b->index; });
				Train *allocation_main = next_base == bases.begin() ? nullptr : *std::prev(next_base);
				if (std::find(candidates.begin(), candidates.end(), allocation_main) == candidates.end()) allocation_main = nullptr;
				parts.push_back({p, candidates, allocation_main});
			}
		}

		auto limit_to_valid_partitions = [&]() {
			for (size_t i = 0; i < chain.size();) {
				if (!chain[i]->IsArticulatedPart()) { i++; continue; }
				const size_t start = i;
				while (i < chain.size() && chain[i]->IsArticulatedPart()) i++;
				Train *left = start == 0 ? nullptr : chain[start - 1];
				Train *right = i == chain.size() ? nullptr : chain[i];
				bool reached_right = false;
				for (size_t j = start; j < i; j++) {
					Train *p = chain[j];
					if (!p->HasUnitMain()) continue;
					Train *main = Train::From(p->GetUnitMain());
					if (main == right) reached_right = true;
					else if (main != left || reached_right) {
						/* Reused allocation IDs must not create an L,R,L interleave.
						 * Preserve one deterministic boundary. */
						p->SetUnitMain(reached_right ? right : nullptr);
					}
				}
			}
		};

		if (version == 3) {
			struct Interpretation {
				std::vector<Train *> mains;
			};
			auto interpret = [&](bool offset) {
				Interpretation result;
				for (const PartEvidence &e : parts) {
					const uint32_t saved = e.part->GetSavedUnitMainID();
					std::vector<Train *> matches;
					for (Train *cand : e.candidates) {
						if (((cand->index.base() + (offset ? 1 : 0)) & 0xFFFF) == saved) matches.push_back(cand);
					}
					Train *main = matches.size() == 1 ? matches.front() : nullptr;
					if (matches.size() > 1 && e.allocation_main != nullptr &&
							std::find(matches.begin(), matches.end(), e.allocation_main) != matches.end()) {
						main = e.allocation_main;
					}
					/* Zero was also the missing-main sentinel. Only allocation/topology
					 * evidence can distinguish that from raw #0 or offset overflow. */
					if (saved == 0 && main != e.allocation_main) main = nullptr;
					result.mains.push_back(main);
				}
				return result;
			};
			const Interpretation chosen = interpret(encoding != SlTrainUnitMainLegacyEncoding::Raw);
			for (size_t i = 0; i < parts.size(); i++) {
				Train *main = chosen.mains[i];
				if (main == nullptr) {
					/* Historical data can be irrecoverable. Attempt only a bounded,
					 * deterministic same-run mapping, never an arbitrary pool pointer. */
					main = parts[i].allocation_main;
					if (main == nullptr && !parts[i].candidates.empty()) main = parts[i].candidates.front();
				}
				if (main != nullptr) { main->SetUnitMain(main); parts[i].part->SetUnitMain(main); }
			}
			limit_to_valid_partitions();
			continue;
		}

		for (const PartEvidence &e : parts) {
			Train *main = version >= 2 && e.candidates.size() == 1 ? e.candidates.front() : e.allocation_main;
			if (main == nullptr && !e.candidates.empty()) main = e.candidates.front();
			if (main != nullptr) { main->SetUnitMain(main); e.part->SetUnitMain(main); }
		}
		limit_to_valid_partitions();
	}
}

/**
 *  Converts all trains to the new subtype format introduced in savegame 16.2
 *  It also links multiheaded engines or make them forget they are multiheaded if no suitable partner is found
 */
void ConvertOldMultiheadToNew()
{
	for (Train *t : Train::Iterate()) SetBit(t->subtype, 7); // indicates that it's the old format and needs to be converted in the next loop

	for (Train *t : Train::Iterate()) {
		if (HasBit(t->subtype, 7) && ((t->subtype & ~0x80) == 0 || (t->subtype & ~0x80) == 4)) {
			for (Train *u = t; u != nullptr; u = u->Next()) {
				const RailVehicleInfo *rvi = RailVehInfo(u->engine_type);

				ClrBit(u->subtype, 7);
				switch (u->subtype) {
					case 0: // TS_Front_Engine
						if (rvi->railveh_type == RailVehicleType::Multihead) u->SetMultiheaded();
						u->SetFrontEngine();
						u->SetEngine();
						break;

					case 1: // TS_Artic_Part
						u->subtype = 0;
						u->SetArticulatedPart();
						break;

					case 2: // TS_Not_First
						u->subtype = 0;
						if (rvi->railveh_type == RailVehicleType::Wagon) {
							/* normal wagon */
							u->SetWagon();
							break;
						}
						if (rvi->railveh_type == RailVehicleType::Multihead && rvi->image_index == u->spritenum - 1) {
							/* rear end of a multiheaded engine */
							u->SetMultiheaded();
							break;
						}
						if (rvi->railveh_type == RailVehicleType::Multihead) u->SetMultiheaded();
						u->SetEngine();
						break;

					case 4: // TS_Free_Car
						u->subtype = 0;
						u->SetWagon();
						u->SetFreeWagon();
						break;
					default: SlErrorCorrupt("Invalid train subtype");
				}
			}
		}
	}
}



/**
 * Check all vehicles to ensure their engine type is valid
 * for the currently loaded NewGRFs (that includes none...)
 * This only makes a difference if NewGRFs are missing, otherwise
 * all vehicles will be valid. This does not make such a game
 * playable, it only prevents crash.
 */
static void CheckValidVehicles()
{
	size_t total_engines = Engine::GetPoolSize();
	VehicleTypeIndexArray<EngineID> first_engine = { EngineID::Invalid(), EngineID::Invalid(), EngineID::Invalid(), EngineID::Invalid() };

	for (const Engine *e : Engine::IterateType(VehicleType::Train)) { first_engine[VehicleType::Train] = e->index; break; }
	for (const Engine *e : Engine::IterateType(VehicleType::Road)) { first_engine[VehicleType::Road] = e->index; break; }
	for (const Engine *e : Engine::IterateType(VehicleType::Ship)) { first_engine[VehicleType::Ship] = e->index; break; }
	for (const Engine *e : Engine::IterateType(VehicleType::Aircraft)) { first_engine[VehicleType::Aircraft] = e->index; break; }

	for (Vehicle *v : Vehicle::Iterate()) {
		/* Test if engine types match */
		switch (v->type) {
			case VehicleType::Train:
			case VehicleType::Road:
			case VehicleType::Ship:
			case VehicleType::Aircraft:
				if (v->engine_type >= total_engines || v->type != v->GetEngine()->type) {
					v->engine_type = first_engine[v->type];
				}
				break;

			default:
				break;
		}
	}
}

extern uint8_t _age_cargo_skip_counter; // From misc_sl.cpp

static std::vector<Vehicle *> _load_invalid_vehicles_to_delete;

static std::vector<std::pair<VehicleID, OrderID>> _vehicle_old_order_refs;

void ClearVehicleOldOrderLoadState()
{
	_vehicle_old_order_refs.clear();
}

void RegisterVehicleOldOrderRef(VehicleID id, OrderID order_id)
{
	_vehicle_old_order_refs.emplace_back(id, order_id);
}

/** Called after load for phase 1 of vehicle initialisation */
void AfterLoadVehiclesPhase1(bool part_of_load)
{
	_load_invalid_vehicles_to_delete.clear();

	const Vehicle *si_v = nullptr;
	SCOPE_INFO_FMT([&si_v], "AfterLoadVehiclesPhase1: {}", VehicleInfoDumper(si_v));
	for (Vehicle *v : Vehicle::Iterate()) {
		si_v = v;
		if (part_of_load && v->type == VehicleType::Train) {
			auto *train = Train::From(v);
			if (train->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot)) {
				if (SlXvIsFeatureMissing(XSLFI_BURIED_DEPOT_SHELTER)) {
					SlErrorCorrupt("Invalid sheltered underground depot vehicle");
				} else if (GetShelteredBuriedRailDepot(*train) == nullptr) {
					if (IsShelteredBuriedRailDepotStateValid(*train)) {
						/* The topology is valid; only the current infrastructure-usage policy
						 * disallows this depot. Let the normal invalid-vehicle cleanup handle it. */
						train->flags.Reset(VehicleRailFlag::ShelteredInBuriedDepot);
					} else {
						SlErrorCorrupt("Invalid sheltered underground depot vehicle");
					}
				}
			}
		}
		/* Reinstate the previous pointer */
		if (v->Next() != nullptr) {
			v->Next()->previous = v;
#if OTTD_UPPER_TAGGED_PTR
			VehiclePoolOps::SetIsNonFrontVehiclePtr(_vehicle_pool.GetRawRef(v->Next()->index.base()), true);
#endif
			if (v->type == VehicleType::Train && (HasBit(v->subtype, GVSF_VIRTUAL) != HasBit(v->Next()->subtype, GVSF_VIRTUAL))) {
				SlErrorCorrupt("Mixed virtual/non-virtual train consist");
			}
		}
		if (v->NextShared() != nullptr) v->NextShared()->previous_shared = v;

		if (part_of_load) v->fill_percent_te_id = INVALID_TE_ID;
		/* A NewGRF reload rebuilds caches in the running game. Persist its live
		 * carrier before clearing pointers: consist_primary otherwise still
		 * describes the last save, before any intervening couple or decouple. */
		if (!part_of_load) v->consist_primary = v->Primary() == v;
		v->first = nullptr;
		if (part_of_load) {
			v->primary = nullptr;
			v->unit_main = nullptr;
		}
		v->last = nullptr;
		if (v->IsGroundVehicle()) v->GetGroundVehicleCache()->first_engine = EngineID::Invalid();
	}

	/* AfterLoadVehicles may also be called in case of NewGRF reload, in this
	 * case we may not convert orders again. */
	if (part_of_load) {
		/* Create shared vehicle chain for very old games (pre 5,2) and create
		 * OrderList from shared vehicle chains. For this to work correctly, the
		 * following conditions must be fulfilled:
		 * a) both next_shared and previous_shared are not set for pre 5,2 games
		 * b) both next_shared and previous_shared are set for later games
		 */

		if (IsSavegameVersionBefore(SLV_105)) { // Pre-105 didn't save an OrderList
			robin_hood::unordered_flat_map<OrderPoolItem *, OrderList *> mapping;

			for (const auto &it : _vehicle_old_order_refs) {
				Vehicle *v = Vehicle::GetIfValid(it.first);
				if (v == nullptr) continue;
				si_v = v;

				OrderPoolItem *old_orders = OrderPoolItem::Get(it.second);

				OrderList *&mapping_order_list = mapping[old_orders];
				if (mapping_order_list == nullptr) {
					/* This adds the whole shared vehicle chain for case b */

					/* Creating an OrderList here is safe because the number of vehicles
					 * allowed in these savegames matches the number of OrderLists. As
					 * such each vehicle can get an OrderList and it will (still) fit. */
					assert(OrderList::CanAllocateItem());
					v->orders = mapping_order_list = OrderList::Create(old_orders, v);
				} else {
					v->orders = mapping_order_list;
					/* For old games (case a) we must create the shared vehicle chain */
					if (IsSavegameVersionBefore(SLV_5, 2)) {
						v->AddToShared(v->orders->GetFirstSharedVehicle());
					}
				}
			}

			ClearVehicleOldOrderLoadState();
		} else {
			for (Vehicle *v : Vehicle::Iterate()) {
				si_v = v;
				if (v->orders != nullptr && v->PreviousShared() == nullptr) {
					/* OrderList was saved as such, only recalculate not saved values */
					v->orders->Initialize(v);
				}
			}
		}

		if (!SlXvIsFeaturePresent(XSLFI_VEHICLE_PRIMARY_ORDER)) {
			/* Older savegames do not know about the primary order list: every
			 * vehicle simply belongs to the order list it currently has. */
			for (Vehicle *v : Vehicle::Iterate()) {
				si_v = v;
				if (v->orders != nullptr && v->primary_order == OrderListID::Invalid()) {
					v->primary_order = v->orders->index;
				}
			}
		} else {
			/* Nested schedules no longer keep per-caller return frames: finishing
			 * any executed schedule returns straight to the primary list. Drop
			 * frames saved by builds with the older per-level return semantics,
			 * as leftover frames would wrongly mark jumps as recursive. */
			for (Vehicle *v : Vehicle::Iterate()) {
				si_v = v;
				v->execute_schedule_stack.clear();
			}
		}

		/* Order lists that have no vehicles are never passed to Initialize(); recompute their
		 * derived counters, which are not saved and would otherwise stay zero (or get corrupted
		 * by later edits). This covers player-created order lists as well as the home list of a
		 * vehicle that is away on an execute-schedule detour: a zero #num_manual_orders there
		 * makes #SkipToNextRealOrderIndex fall back to order 0 and lose the resume position. */
		for (OrderList *ol : OrderList::Iterate()) {
			if (ol->GetNumVehicles() != 0) continue;
			ol->RecalculateDerivedCounters();
		}
	}

	for (Vehicle *v : Vehicle::Iterate()) {
		si_v = v;
		/* Fill the first pointers. */
		if (v->Previous() == nullptr) {
			for (Vehicle *u = v; u != nullptr; u = u->Next()) {
				u->first = v;
			}
		}

		/* Fill the last pointers. */
		if (v->Next() == nullptr) {
			for (Vehicle *u = v; u != nullptr; u = u->Previous()) {
				u->last = v;
			}
		}

		/* Saved primary flags are load temporaries, not live state. A NewGRF
		 * reload must preserve the current carrier and unit membership. */
		if (part_of_load && v->Previous() == nullptr) {
			/* Locate the flagged primary carrier first (there is exactly one per
			 * chain; vehicles ahead of it must not receive an intermediate
			 * value), then assign it to every member of the chain. */
			Vehicle *primary = v;
			for (Vehicle *u = v; u != nullptr; u = u->Next()) {
				if (u->consist_primary != 0) {
					primary = u;
					break;
				}
			}
			if (part_of_load && v->type == VehicleType::Train && primary->consist_primary != 0 &&
					!primary->IsPrimaryVehicle() && primary->orders != nullptr && Train::From(primary)->decouple_part == 2) {
				/* Older builds could drop the wagon carrier's flag during a reversal. */
				bool has_other_carrier = false;
				for (Train *t = Train::From(v); t != nullptr; t = t->Next()) {
					/* A physical head flag is not a second logical identity. */
					if (t->IsEngine() || (t != primary && t->IsPrimaryVehicle() && t->consist_primary != 0)) has_other_carrier = true;
				}
				if (!has_other_carrier) Train::From(primary)->SetFrontWagon();
			}
			for (Vehicle *u = v; u != nullptr; u = u->Next()) {
				u->primary = primary;
			}
			if (v->type == VehicleType::Train && v->index.base() <= 40) {
				for (Vehicle *u = v; u != nullptr; u = u->Next()) {
				}
				for (Vehicle *u = v; u != nullptr; u = u->Next()) {
					/* Note: first/last are not necessarily filled yet at this
					 * point in the iteration (tails may come later), so only
					 * next/previous are dumped here. */
				}
			}
		}
	}

	if (part_of_load) {
		if (IsSavegameVersionBefore(SLV_105)) {
			/* Before 105 there was no order for shared orders, thus it messed up horribly */
			for (Vehicle *v : Vehicle::Iterate()) {
				si_v = v;
				if (v->Primary() != v || v->orders != nullptr || v->previous_shared != nullptr || v->next_shared == nullptr) continue;

				/* As above, allocating OrderList here is safe. */
				assert(OrderList::CanAllocateItem());
				v->orders = OrderList::Create(nullptr, v);
				for (Vehicle *u = v; u != nullptr; u = u->next_shared) {
					u->orders = v->orders;
				}
			}
		}

		if (IsSavegameVersionBefore(SLV_157)) {
			/* The road vehicle subtype was converted to a flag. */
			for (RoadVehicle *rv : RoadVehicle::Iterate()) {
				si_v = rv;
				if (rv->subtype == 0) {
					/* The road vehicle is at the front. */
					rv->SetFrontEngine();
				} else if (rv->subtype == 1) {
					/* The road vehicle is an articulated part. */
					rv->subtype = 0;
					rv->SetArticulatedPart();
				} else {
					SlErrorCorrupt("Invalid road vehicle subtype");
				}
			}
		}

		if (IsSavegameVersionBefore(SLV_160)) {
			/* In some old savegames there might be some "crap" stored. */
			for (Vehicle *v : Vehicle::Iterate()) {
				si_v = v;
				if (!v->IsPrimaryVehicle() && v->type != VehicleType::Disaster) {
					v->current_order.Free();
					v->unitnumber = 0;
				}
			}
		}

		if (IsSavegameVersionBefore(SLV_162)) {
			/* Set the vehicle-local cargo age counter from the old global counter. */
			for (Vehicle *v : Vehicle::Iterate()) {
				si_v = v;
				v->cargo_age_counter = _age_cargo_skip_counter;
			}
		}

		if (IsSavegameVersionBefore(SLV_180)) {
			/* Set service interval flags */
			for (Vehicle *v : Vehicle::IterateFrontOnly()) {
				si_v = v;
				if (!v->IsPrimaryVehicle()) continue;

				const Company *c = Company::Get(v->owner);
				int interval = CompanyServiceInterval(c, v->type);

				v->SetServiceIntervalIsCustom(v->GetServiceInterval() != interval);
				v->SetServiceIntervalIsPercent(c->settings.vehicle.servint_ispercent);
			}
		}

		if (IsSavegameVersionBefore(SLV_SHIP_ROTATION)) {
			/* Ship rotation added */
			for (Ship *s : Ship::Iterate()) {
				s->rotation = s->direction;
			}
		} else {
			for (Ship *s : Ship::Iterate()) {
				if (s->rotation == s->direction) continue;
				/* In case we are rotating on gameload, set the rotation position to
				 * the current position, otherwise the applied workaround offset would
				 * be with respect to 0,0.
				 */
				s->rotation_x_pos = s->x_pos;
				s->rotation_y_pos = s->y_pos;
			}
		}

		if (IsSavegameVersionBefore(SLV_VEHICLE_ECONOMY_AGE) && SlXvIsFeatureMissing(XSLFI_VEHICLE_ECONOMY_AGE)) {
			/* Set vehicle economy age based on calendar age. */
			for (Vehicle *v : Vehicle::Iterate()) {
				v->economy_age = ToEconTimeCast(v->age);
			}
		}
	}
	si_v = nullptr;

	CheckValidVehicles();

	_order_pool.CleanPool();
}

/** Called after load for phase 2 of vehicle initialisation */
void AfterLoadVehiclesPhase2(bool part_of_load)
{
	const Vehicle *si_v = nullptr;
	SCOPE_INFO_FMT([&si_v], "AfterLoadVehiclesPhase2: {}", VehicleInfoDumper(si_v));
	/* ConsistChanged() recomputes the carried RoRo weight for every chain.
	 * Build one reverse index up front instead of scanning the whole vehicle
	 * pool once per chain. */
	RVTransportLoadWeightIndexScope carried_weight_index;
	for (Vehicle *v : Vehicle::IterateFrontOnly()) {
		si_v = v;
		assert(v->First() != nullptr);

		v->trip_occupancy = CalcPercentVehicleFilled(v, nullptr);

		switch (v->type) {
			case VehicleType::Train: {
				Train *t = Train::From(v);
				/* Every chain needs its caches recomputed after load. The gate
				 * runs on the primary vehicle (which may sit mid-chain when it
				 * is not the chain head), while the cache recomputation itself
				 * is always anchored on the physical chain head. */
				if (t->Primary()->IsPrimaryVehicle() || t->IsFreeWagon()) {
					t->gcache.last_speed = t->cur_speed; // update displayed train speed
					Train *head = t->First();
					const bool restore_acceleration = part_of_load && _networking && !_network_server && SlXvIsFeaturePresent(XSLFI_VENC_CHUNK);
					std::vector<std::pair<Train *, uint8_t>> saved_accelerations;
					if (restore_acceleration) {
						for (Train *part = head; part != nullptr; part = part->Next()) saved_accelerations.emplace_back(part, part->acceleration);
					}
					ConsistChangeFlags changes = CCF_SAVELOAD;
					/* Older PXP saves can retain a stale articulated capacity
					 * permutation. Never run this migration on a
					 * live GRF reload, a joining client, or a save written after it. */
					if (part_of_load && (!_networking || _network_server) && SlXvIsFeaturePresent(XSLFI_TRAIN_UNIT_MAIN, 1, 4)) {
						changes.Set(ConsistChangeFlag::RecoverLegacyEmptyCapacity);
					}
					head->ConsistChanged(changes);
					/* ConsistChanged broadcasts acceleration to every part, including
					 * a mid-chain controller. VENC does not restore this saved field. */
					for (const auto &[part, acceleration] : saved_accelerations) part->acceleration = acceleration;
				}
				break;
			}

			case VehicleType::Road: {
				RoadVehicle *rv = RoadVehicle::From(v);
				if (rv->IsFrontEngine()) {
					rv->gcache.last_speed = rv->cur_speed; // update displayed road vehicle speed

					rv->roadtype = Engine::Get(rv->engine_type)->VehInfo<RoadVehicleInfo>().roadtype;
					rv->compatible_roadtypes = GetRoadTypeInfo(rv->roadtype)->powered_roadtypes;
					bool is_invalid = false;
					for (RoadVehicle *u = rv; u != nullptr; u = u->Next()) {
						u->roadtype = rv->roadtype;
						u->compatible_roadtypes = rv->compatible_roadtypes;
					if (IsSavegameVersionBefore(SLV_62)) {
						/* Use simplified check before trams were introduced */
						if (!MayTileTypeHaveRoad(GetTileType(u->tile))) is_invalid = true;
					} else {
						/* A buried vehicle drives on _buried_roads, not on the map tile
						 * under it; portal mouths are object tiles with no road either.
						 * The surface road check would delete every such vehicle on load. */
						const bool buried = u->buried_level != INT16_MIN ? IsBuriedRoadTile(u->buried_level, u->tile) :
								_unfinished_road_portals.contains(u->tile);
						if (!buried && (!MayHaveRoad(u->tile) || GetRoadType(u->tile, GetRoadTramType(u->roadtype)) == INVALID_ROADTYPE)) is_invalid = true;
					}
				}

					if (is_invalid && part_of_load) {
						_load_invalid_vehicles_to_delete.push_back(rv);
						break;
					}

					RoadVehUpdateCache(rv);
					if (_settings_game.vehicle.roadveh_acceleration_model != AccelerationModel::Original) {
						rv->CargoChanged();
					}
				}
				break;
			}

			case VehicleType::Ship:
				if (Ship::From(v)->IsPrimaryVehicle()) {
					Ship::From(v)->UpdateCache();
				}
				break;

			default: break;
		}
	}

	if (part_of_load && SlXvIsFeaturePresent(XSLFI_TEMPLATE_REPLACEMENT) && (_network_server || !_networking)) {
		for (Train *t : Train::IterateFrontOnly()) {
			si_v = t;
			if (t->IsVirtual()) {
				t->unitnumber = 0;
				delete t;
			}
		}
	}

	/* Stop non-front engines */
	if (part_of_load && IsSavegameVersionBefore(SLV_112)) {
		for (Vehicle *v : Vehicle::Iterate()) {
			si_v = v;
			if (v->type == VehicleType::Train) {
				Train *t = Train::From(v);
				if (!t->IsFrontEngine()) {
					if (t->IsEngine()) t->vehstatus.Set(VehState::Stopped);
					/* cur_speed is now relevant for non-front parts - nonzero breaks
					 * moving-wagons-inside-depot- and autoreplace- code */
					t->cur_speed = 0;
				}
			}
			/* trains weren't stopping gradually in old OTTD versions (and TTO/TTD)
			 * other vehicle types didn't have zero speed while stopped (even in 'recent' OTTD versions) */
			if (v->vehstatus.Test(VehState::Stopped) && (v->type != VehicleType::Train || IsSavegameVersionBefore(SLV_2, 1))) {
				v->cur_speed = 0;
			}
		}
	}

	ResetDisasterVehicleTargeting();

	for (Vehicle *v : Vehicle::Iterate()) {
		si_v = v;
		switch (v->type) {
			case VehicleType::Road:
			case VehicleType::Train:
			case VehicleType::Ship:
				v->GetImage(v->direction, EngineImageType::OnMap, &v->sprite_seq);
				v->UpdateSpriteSeqBound();
				break;

			case VehicleType::Aircraft:
				if (Aircraft::From(v)->IsNormalAircraft()) {
					v->GetImage(v->direction, EngineImageType::OnMap, &v->sprite_seq);
					v->UpdateSpriteSeqBound();

					/* The aircraft's shadow will have the same image as the aircraft, but no colour */
					Vehicle *shadow = v->Next();
					if (shadow == nullptr) SlErrorCorrupt("Missing shadow for aircraft");
					shadow->sprite_seq.CopyWithoutPalette(v->sprite_seq);
					shadow->sprite_seq_bounds = v->sprite_seq_bounds;

					/* In the case of a helicopter we will update the rotor sprites */
					if (v->subtype == AIR_HELICOPTER) {
						Vehicle *rotor = shadow->Next();
						if (rotor == nullptr) SlErrorCorrupt("Missing rotor for helicopter");
						GetRotorImage(Aircraft::From(v), EngineImageType::OnMap, &rotor->sprite_seq);
						rotor->UpdateSpriteSeqBound();
					}

					Aircraft *aircraft = Aircraft::From(v);
					const AircraftState saved_cache_state = aircraft->last_cached_state;
					UpdateAircraftCache(aircraft, true);
					/* VENC restores the server's cached values later. Preserve when it last
					 * evaluated callbacks, so a joining client refreshes on the same tick. */
					if (SlXvIsFeaturePresent(XSLFI_AIRCRAFT_CACHE_STATE)) aircraft->last_cached_state = saved_cache_state;
				}
				break;

			case VehicleType::Disaster: {
				auto *dv = DisasterVehicle::From(v);
				if (dv->subtype == ST_SMALL_UFO && dv->state != 0) {
					RoadVehicle *u = RoadVehicle::GetIfValid(v->dest_tile.base());
					if (u != nullptr && u->IsFrontEngine()) {
						/* Delete UFO targeting a vehicle which is already a target. */
						if (!SetDisasterVehicleTargetingVehicle(u->index, dv->index)) {
							delete v;
							continue;
						}
					}
				}
				break;
			}

			default: break;
		}

		if (part_of_load && v->unitnumber != 0) {
			if (v->IsPrimaryVehicle()) {
				Company::Get(v->owner)->freeunits[v->type].UseID(v->unitnumber);
			} else {
				v->unitnumber = 0;
			}
		}

		v->UpdateDeltaXY();
		v->coord.left = INVALID_COORD;
		/* Carried vehicles were taken off the vehicle tile hash when they were loaded onto their
		 * carrier (RVTransportAttach), and the hash itself is not part of the savegame. Rebuilding
		 * their entry here would put phantoms back on the tiles they were picked up from - station
		 * platforms, usually - and make the unload platform choice differ from the running game. */
		if ((v->rv_transport_flags & Vehicle::RV_TRANSPORT_CARRIED) == 0) v->UpdatePosition();
		if (v->type != VehicleType::Ship || v->Previous() == nullptr) v->UpdateViewport(false);
		v->cargo.AssertCountConsistency();
	}

	/* Allocate after reserving all unit numbers already present in the save. */
	if (part_of_load) {
		for (Train *t : Train::Iterate()) {
			if (t->Primary() != t || !t->IsFrontWagon() || t->decouple_part != 2 || t->orders == nullptr || t->unitnumber != 0) continue;
			t->unitnumber = Company::Get(t->owner)->freeunits[t->type].UseID(GetFreeUnitNumber(t->type, t->owner));
		}
	}

	/* Recompute the conservative speed-reduction flag on every consist after
	 * the chains, primary carriers and tile hashes are rebuilt. Older saves and
	 * network snapshots can retain a missing primary flag after mid-chain
	 * primary surgery (couple/decouple/depot rebuild). */
	for (Train *t : Train::IterateFrontOnly()) {
		if (t->Primary() != nullptr) t->Primary()->RefreshConsistSpeedReductionFlag();
	}
}

void AfterLoadVehiclesRemoveAnyFoundInvalid()
{
	if (!_load_invalid_vehicles_to_delete.empty()) {
		Debug(sl, 0, "Removing {} vehicles found to be uncorrectably invalid during load", _load_invalid_vehicles_to_delete.size());
		ShowErrorMessage(GetEncodedString(STR_WARNING_LOADGAME_REMOVED_UNCORRECTABLE_VEHICLES, _load_invalid_vehicles_to_delete.size()), {}, WarningLevel::Critical);
		GroupStatistics::UpdateAfterLoad();

		RegisterGameEvents(GEF_RM_INVALID_RV);
	}

	for (Vehicle *v : _load_invalid_vehicles_to_delete) {
		delete v;
	}
	_load_invalid_vehicles_to_delete.clear();
}

bool TrainController(Train *v, Vehicle *nomove, bool reverse = true); // From train_cmd.cpp
void ReverseTrainSwapVehicles(Train *v);

/** Fixup old train spacing. */
void FixupTrainLengths()
{
	/* Vehicle center was moved from 4 units behind the front to half the length
	 * behind the front. Move vehicles so they end up on the same spot. */
	for (Train *v : Train::IterateFrontOnly()) {
		if (v->IsPrimaryVehicle()) {
			/* The vehicle center is now more to the front depending on vehicle length,
			 * so we need to move all vehicles forward to cover the difference to the
			 * old center, otherwise wagon spacing in trains would be broken upon load. */
			for (Train *u = v; u != nullptr; u = u->Next()) {
				if (u->track == TRACK_BIT_DEPOT || u->vehstatus.Test(VehState::Crashed)) continue;

				Train *next = u->Next();

				/* Try to pull the vehicle half its length forward. */
				int diff = (VEHICLE_LENGTH - u->gcache.cached_veh_length) / 2;
				int done;
				for (done = 0; done < diff; done++) {
					if (!TrainController(u, next, false)) break;
				}

				if (next != nullptr && done < diff && u->IsFrontEngine()) {
					/* Pulling the front vehicle forwards failed, we either encountered a dead-end
					 * or a red signal. To fix this, we try to move the whole train the required
					 * space backwards and re-do the fix up of the front vehicle. */

					/* Ignore any signals when backtracking. */
					TrainForceProceeding old_tfp = u->force_proceed;
					u->force_proceed = TFP_SIGNAL;

					/* Swap start<>end, start+1<>end-1, ... */
					ReverseTrainSwapVehicles(u);

					/* We moved the first vehicle which is now the last. Move it back to the
					 * original position as we will fix up the last vehicle later in the loop. */
					for (int i = 0; i < done; i++) TrainController(u->Last(), nullptr);

					/* Move the train backwards to get space for the first vehicle. As the stopping
					 * distance from a line end is rounded up, move the train one unit more to cater
					 * for front vehicles with odd lengths. */
					int moved;
					for (moved = 0; moved < diff + 1; moved++) {
						if (!TrainController(u, nullptr, false)) break;
					}

					/* Swap start<>end, start+1<>end-1, ... again. */
					ReverseTrainSwapVehicles(u);

					u->force_proceed = old_tfp;

					/* Tracks are too short to fix the train length. The player has to fix the
					 * train in a depot. Bail out so we don't damage the vehicle chain any more. */
					if (moved < diff + 1) break;

					/* Re-do the correction for the first vehicle. */
					for (done = 0; done < diff; done++) TrainController(u, next, false);

					/* We moved one unit more backwards than needed for even-length front vehicles,
					 * try to move that unit forward again. We don't care if this step fails. */
					TrainController(u, nullptr, false);
				}

				/* If the next wagon is still in a depot, check if it shouldn't be outside already. */
				if (next != nullptr && next->track == TRACK_BIT_DEPOT) {
					int d = TicksToLeaveDepot(u);
					if (d <= 0) {
						/* Next vehicle should have left the depot already, show it and pull forward. */
						next->vehstatus.Reset(VehState::Hidden);
						next->track = TrackToTrackBits(GetRailDepotTrack(next->tile));
						for (int i = 0; i >= d; i--) TrainController(next, nullptr);
					}
				}
			}

			/* Update all cached properties after moving the vehicle chain around. */
			v->ConsistChanged(CCF_TRACK);
		}
	}
}

/** Value of _pos for savegames which do not store the legacy aircraft position. */
static constexpr uint8_t LEGACY_AIRCRAFT_POS_NONE = 0xFF;

static uint8_t  _cargo_periods;
static uint8_t  _pos;             ///< Current aircraft position (used for old saves), or LEGACY_AIRCRAFT_POS_NONE.
static uint8_t  _old_state;       ///< Old aircraft state (used for old saves).
static uint16_t _cargo_source;
static uint32_t _cargo_source_xy;
static uint16_t _cargo_count;
static uint16_t _cargo_paid_for;
static Money  _cargo_feeder_share;
CargoPacketList _cpp_packets;
std::map<VehicleID, CargoPacketList> _veh_cpp_packets;
static std::vector<Trackdir> _path_td;
static std::vector<TileIndex> _path_tile;
static std::vector<int16_t> _path_level;
static uint32_t _path_layout_ctr;

static uint32_t _old_ahead_separation;
static uint16_t _old_timetable_start_subticks;
static uint32_t _old_order_item_ref;

btree::btree_map<VehicleID, uint16_t> _old_timetable_start_subticks_map;

void IncludeBaseVehicleDescription(std::vector<SaveLoad> &slt)
{
	SlFilterNamedSaveLoadTable(GetVehicleDescription(VehicleType::End), slt);
}

/** Cache the fixed-width fields of a single filtered vehicle subtable.
 * The handler owns this plan only for the duration of the table. References,
 * conversions, nested structures and variable fields stay with the serializer. */
class VehicleSavePlan {
	enum class Kind : uint8_t { Other, Boolean, U8, U16, U32, U64 };
	struct Field {
		size_t offset;
		Kind kind;
	};
	std::vector<Field> fields;

	static Kind Classify(const SaveLoad &sld)
	{
		if (sld.global || sld.cmd != SL_VAR) return Kind::Other;
		const auto type = sld.conv;
		if (type == SLE_BOOL) return Kind::Boolean;
		if (type == SLE_UINT8 || type == SLE_INT8) return Kind::U8;
		if (type == SLE_UINT16 || type == SLE_INT16) return Kind::U16;
		if (type == SLE_UINT32 || type == SLE_INT32) return Kind::U32;
		if (type == SLE_UINT64 || type == SLE_INT64) return Kind::U64;
		return Kind::Other;
	}

	template <typename T>
	static T Read(const uint8_t *ptr)
	{
		T value;
		memcpy(&value, ptr, sizeof(value));
		return value;
	}

public:
	void Save(Vehicle *v, SaveLoadTable table)
	{
		if (this->fields.empty()) {
			this->fields.reserve(table.size());
			for (const auto &sld : table) {
				const Kind kind = Classify(sld);
				this->fields.push_back({kind == Kind::Other ? 0 : sld.offset, kind});
			}
		}

		MemoryDumper *out = MemoryDumper::GetCurrent();
		for (size_t i = 0; i < this->fields.size(); ++i) {
			const Field &field = this->fields[i];
			const auto *ptr = reinterpret_cast<const uint8_t *>(v) + field.offset;
			switch (field.kind) {
				case Kind::Boolean: out->WriteByte(Read<bool>(ptr) ? 1 : 0); break;
				case Kind::U8: out->WriteByte(*ptr); break;
				case Kind::U16: out->RawWriteBytes(2).RawWriteUint16(Read<uint16_t>(ptr)); break;
				case Kind::U32: out->RawWriteBytes(4).RawWriteUint32(Read<uint32_t>(ptr)); break;
				case Kind::U64: out->RawWriteBytes(8).RawWriteUint64(Read<uint64_t>(ptr)); break;
				case Kind::Other: {
					const size_t start = i;
					while (i + 1 < this->fields.size() && this->fields[i + 1].kind == Kind::Other) ++i;
					SlObjectSaveFiltered(v, table.subspan(start, i - start + 1));
					break;
				}
			}
		}
	}
};

struct VehicleCommonStructHandler final : public TypedSaveLoadStructHandler<VehicleCommonStructHandler, Vehicle> {
	mutable VehicleSavePlan plan;

	NamedSaveLoadTable GetDescription() const override
	{
		return GetVehicleDescription(VehicleType::End);
	}

	void Save(Vehicle *v) const override
	{
		v->consist_primary = (v->Primary() == v) ? 1 : 0;
		v->consist_unit_main_id = 0;
			if (v->type == VehicleType::Train) {
				/* v4 persists every explicit membership, including main->self and
				 * dual rear->front. Zero preserves null, not an inferred singleton. */
				if (v->HasUnitMain()) v->consist_unit_main_id = v->unit_main->index.base() + 1;
				if (v->HasUnitMain() && v->unit_main == v) {
					const Vehicle *p = v->Previous();
					v->consist_unit_main = (p != nullptr && p->IsArticulatedPart() && p->GetUnitMain() == v) ? 2 : 1;
				} else {
					v->consist_unit_main = 0;
				}
			} else {
			v->consist_unit_main = (v->GetUnitMain() == v) ? 1 : 0;
		}
		this->plan.Save(v, this->GetLoadDescription());
	}

	void Load(Vehicle *v) const override
	{
		SlObjectLoadFiltered(v, this->GetLoadDescription());
	}

	void FixPointers(Vehicle *v) const override
	{
		SlObjectPtrOrNullFiltered(v, this->GetLoadDescription());
	}
};

struct AircraftRouteStructHandler final : public TypedSaveLoadStructHandler<AircraftRouteStructHandler, Aircraft> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("tile", SLE_VAR(AircraftPlannedNode, tile, SLE_UINT32)),
			NSL("trackdir", SLE_VAR(AircraftPlannedNode, td, SLE_UINT8)),
			NSL("choice", SLE_VAR(AircraftPlannedNode, choice, SLE_BOOL)),
		};
		return desc;
	}
	void Save(Aircraft *v) const override
	{
		SlSetStructListLength(v->planned_path.size());
		for (auto &n : v->planned_path) SlObjectSaveFiltered(&n, this->GetLoadDescription());
	}
	void Load(Aircraft *v) const override
	{
		v->planned_path.resize(SlGetStructListLength(1 << 20));
		for (auto &n : v->planned_path) SlObjectLoadFiltered(&n, this->GetLoadDescription());
	}
};

struct AircraftReservationStructHandler final : public TypedSaveLoadStructHandler<AircraftReservationStructHandler, Aircraft> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("tile", SLE_VAR(AircraftTileReservation, tile, SLE_UINT32)),
			NSL("tracks", SLE_VAR(AircraftTileReservation, tracks, SLE_UINT8)),
		};
		return desc;
	}
	void Save(Aircraft *v) const override
	{
		SlSetStructListLength(v->reserved_path.size());
		for (auto &r : v->reserved_path) SlObjectSaveFiltered(&r, this->GetLoadDescription());
	}
	void Load(Aircraft *v) const override
	{
		v->reserved_path.resize(SlGetStructListLength(2));
		for (auto &r : v->reserved_path) SlObjectLoadFiltered(&r, this->GetLoadDescription());
	}
};

/* Only the v2 loader consumes the obsolete corridor admission fields. */
static TileIndex _old_aircraft_taxi_request_corridor;
static uint8_t _old_aircraft_taxi_request_direction;
static int64_t _old_aircraft_taxi_request_tick;

struct AircraftLegacyPermit {
	TileIndex corridor;
	uint8_t direction;
};

struct AircraftPermitStructHandler final : public TypedSaveLoadStructHandler<AircraftPermitStructHandler, Aircraft> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("corridor", SLE_VAR(AircraftLegacyPermit, corridor, SLE_UINT32)),
			NSL("direction", SLE_VAR(AircraftLegacyPermit, direction, SLE_UINT8)),
		};
		return desc;
	}
	void Save(Aircraft *) const override
	{
		SlSetStructListLength(0);
	}
	void Load(Aircraft *) const override
	{
		size_t count = SlGetStructListLength(8);
		for (size_t i = 0; i < count; ++i) {
			AircraftLegacyPermit permit{};
			SlObjectLoadFiltered(&permit, this->GetLoadDescription());
		}
	}
};

struct AircraftVirtualReservationStructHandler final : public TypedSaveLoadStructHandler<AircraftVirtualReservationStructHandler, Aircraft> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("tile", SLE_VAR(AircraftVirtualReservation, tile, SLE_UINT32)),
			NSL("trackdirs", SLE_VAR(AircraftVirtualReservation, trackdirs, SLE_UINT16)),
		};
		return desc;
	}
	void Save(Aircraft *v) const override
	{
		SlSetStructListLength(v->virtual_path.size());
		for (auto &record : v->virtual_path) SlObjectSaveFiltered(&record, this->GetLoadDescription());
	}
	void Load(Aircraft *v) const override
	{
		v->virtual_path.resize(SlGetStructListLength(1 << 20));
		for (auto &record : v->virtual_path) SlObjectLoadFiltered(&record, this->GetLoadDescription());
	}
};

template <bool Request>
struct AircraftJunctionActionStructHandler final : public TypedSaveLoadStructHandler<AircraftJunctionActionStructHandler<Request>, Aircraft> {
	NamedSaveLoadTable GetDescription() const override
	{
		static const NamedSaveLoad desc[] = {
			NSL("junction", SLE_VAR(AircraftJunctionAction, junction, SLE_UINT32)),
			NSL("entry_tile", SLE_VAR(AircraftJunctionAction, entry_tile, SLE_UINT32)),
			NSL("exit_tile", SLE_VAR(AircraftJunctionAction, exit_tile, SLE_UINT32)),
			NSL("entry_td", SLE_VAR(AircraftJunctionAction, entry_td, SLE_UINT8)),
			NSL("exit_td", SLE_VAR(AircraftJunctionAction, exit_td, SLE_UINT8)),
			NSL("entered", SLE_VAR(AircraftJunctionAction, entered, SLE_BOOL)),
			NSL("tiles", SLE_VARVEC(AircraftJunctionAction, tiles, SLE_UINT32)),
			NSL("tracks", SLE_VARVEC(AircraftJunctionAction, tracks, SLE_UINT8)),
			NSL("swept", SLE_VARVEC(AircraftJunctionAction, swept, SLE_UINT8)),
		};
		return desc;
	}
	void Save(Aircraft *v) const override
	{
		auto &actions = Request ? v->junction_requests : v->junction_actions;
		SlSetStructListLength(actions.size());
		for (auto &action : actions) SlObjectSaveFiltered(&action, this->GetLoadDescription());
	}
	void Load(Aircraft *v) const override
	{
		auto &actions = Request ? v->junction_requests : v->junction_actions;
		actions.resize(SlGetStructListLength(64));
		for (auto &action : actions) SlObjectLoadFiltered(&action, this->GetLoadDescription());
	}
};

struct VehicleTypeStructHandler final : public TypedSaveLoadStructHandler<VehicleTypeStructHandler, Vehicle> {
	mutable VehicleSavePlan plan;

	const VehicleType type;

	VehicleTypeStructHandler(VehicleType type) : type(type) {}

	NamedSaveLoadTable GetDescription() const override
	{
		return GetVehicleDescription(this->type);
	}

	void Save(Vehicle *v) const override
	{
		if (v->type == this->type) this->plan.Save(v, this->GetLoadDescription());
	}

	void Load(Vehicle *v) const override
	{
		if (v->type != this->type) SlErrorCorrupt("Vehicle load type mismatch");
		SlObjectLoadFiltered(v, this->GetLoadDescription());
	}

	void FixPointers(Vehicle *v) const override
	{
		if (v->type == this->type) SlObjectPtrOrNullFiltered(v, this->GetLoadDescription());
	}
};

struct VehicleOrderExtraDataStructHandler final : public TypedSaveLoadStructHandler<VehicleOrderExtraDataStructHandler, Vehicle> {
	NamedSaveLoadTable GetDescription() const override
	{
		extern NamedSaveLoadTable GetOrderExtraInfoDescription();
		return GetOrderExtraInfoDescription();
	}

	void Save(Vehicle *v) const override
	{
		if (!v->current_order.extra) return;

		SlObjectSaveFiltered(v->current_order.extra.get(), this->GetLoadDescription());
	}

	void Load(Vehicle *v) const override
	{
		v->current_order.AllocExtraInfo();
		SlObjectLoadFiltered(v->current_order.extra.get(), this->GetLoadDescription());
	}
};

const NamedSaveLoadTable GetVehicleUnbunchStateDescription()
{
	static const NamedSaveLoad _vehicle_unbunch_state_desc[] = {
		NSL("last_departure",  SLE_VAR(VehicleUnbunchState, depot_unbunching_last_departure,                SLE_INT64)),
		NSL("next_departure",  SLE_VAR(VehicleUnbunchState, depot_unbunching_next_departure,                SLE_INT64)),
		NSL("round_trip_time", SLE_VAR(VehicleUnbunchState, round_trip_time,                                SLE_INT32)),
	};
	return _vehicle_unbunch_state_desc;
}

struct VehicleUnbunchStateStructHandler final : public TypedSaveLoadStructHandler<VehicleUnbunchStateStructHandler, Vehicle> {
	NamedSaveLoadTable GetDescription() const override
	{
		return GetVehicleUnbunchStateDescription();
	}

	void Save(Vehicle *v) const override
	{
		if (v->unbunch_state != nullptr) {
			SlObjectSaveFiltered(v->unbunch_state.get(), this->GetLoadDescription());
		}
	}

	void Load(Vehicle *v) const override
	{
		v->unbunch_state.reset(new VehicleUnbunchState());
		SlObjectLoadFiltered(v->unbunch_state.get(), this->GetLoadDescription());
	}
};

const NamedSaveLoadTable GetVehicleLookAheadItemDescription()
{
	static const NamedSaveLoad _vehicle_look_ahead_item_desc[] = {
		NSL("start",          SLE_VAR(TrainReservationLookAheadItem, start,    SLE_INT32)),
		NSL("end",            SLE_VAR(TrainReservationLookAheadItem, end,      SLE_INT32)),
		NSL("z_pos",          SLE_VAR(TrainReservationLookAheadItem, z_pos,    SLE_INT16)),
		NSL("data_id",  SLE_CONDVAR_X(TrainReservationLookAheadItem, data_id,  SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 0, 9))),
		NSL("data_id",  SLE_CONDVAR_X(TrainReservationLookAheadItem, data_id,  SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 10))),
		NSL("data_aux", SLE_CONDVAR_X(TrainReservationLookAheadItem, data_aux, SLE_UINT16,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 9))),
		NSL("type",           SLE_VAR(TrainReservationLookAheadItem, type,     SLE_UINT8)),
	};

	return _vehicle_look_ahead_item_desc;
}

struct TrainLookaheadItemStructHandler final : public TypedSaveLoadStructHandler<TrainLookaheadItemStructHandler, TrainReservationLookAhead> {
	NamedSaveLoadTable GetDescription() const override
	{
		return GetVehicleLookAheadItemDescription();
	}

	void Save(TrainReservationLookAhead *lookahead) const override
	{
		SlSetStructListLength(lookahead->items.size());
		for (TrainReservationLookAheadItem &item : lookahead->items) {
			SlObjectSaveFiltered(&item, this->GetLoadDescription());
		}
	}

	void Load(TrainReservationLookAhead *lookahead) const override
	{
		lookahead->items.resize(SlGetStructListLength(UINT32_MAX));
		for (TrainReservationLookAheadItem &item : lookahead->items) {
			SlObjectLoadFiltered(&item, this->GetLoadDescription());
		}
	}
};

const NamedSaveLoadTable GetVehicleLookAheadCurveDescription()
{
	static const NamedSaveLoad _vehicle_look_ahead_curve_desc[] = {
		NSL("position",       SLE_VAR(TrainReservationLookAheadCurve, position, SLE_INT32)),
		NSL("dir_diff",       SLE_VAR(TrainReservationLookAheadCurve, dir_diff, SLE_UINT8)),
	};

	return _vehicle_look_ahead_curve_desc;
}

struct TrainLookaheadCurveStructHandler final : public TypedSaveLoadStructHandler<TrainLookaheadCurveStructHandler, TrainReservationLookAhead> {
	NamedSaveLoadTable GetDescription() const override
	{
		return GetVehicleLookAheadCurveDescription();
	}

	void Save(TrainReservationLookAhead *lookahead) const override
	{
		SlSetStructListLength(lookahead->curves.size());
		for (TrainReservationLookAheadCurve &curve : lookahead->curves) {
			SlObjectSaveFiltered(&curve, this->GetLoadDescription());
		}
	}

	void Load(TrainReservationLookAhead *lookahead) const override
	{
		lookahead->curves.resize(SlGetStructListLength(UINT32_MAX));
		for (TrainReservationLookAheadCurve &curve : lookahead->curves) {
			SlObjectLoadFiltered(&curve, this->GetLoadDescription());
		}
	}
};

const NamedSaveLoadTable GetVehicleLookAheadDescription()
{
	static const NamedSaveLoad _vehicle_look_ahead_desc[] = {
		NSL("reservation_end_tile",         SLE_VAR(TrainReservationLookAhead, reservation_end_tile,         SLE_UINT32)),
		NSL("reservation_end_trackdir",     SLE_VAR(TrainReservationLookAhead, reservation_end_trackdir,     SLE_UINT8)),
		NSL("current_position",             SLE_VAR(TrainReservationLookAhead, current_position,             SLE_INT32)),
		NSL("reservation_end_position",     SLE_VAR(TrainReservationLookAhead, reservation_end_position,     SLE_INT32)),
		NSL("lookahead_end_position", SLE_CONDVAR_X(TrainReservationLookAhead, lookahead_end_position,       SLE_INT32,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 9))),
		NSL("reservation_end_z",            SLE_VAR(TrainReservationLookAhead, reservation_end_z,            SLE_INT16)),
		NSL("tunnel_bridge_reserved_tiles", SLE_VAR(TrainReservationLookAhead, tunnel_bridge_reserved_tiles, SLE_INT16)),
		NSL("flags",                        SLE_VAR(TrainReservationLookAhead, flags,                        SLE_UINT16)),
		NSL("speed_restriction",            SLE_VAR(TrainReservationLookAhead, speed_restriction,            SLE_UINT16)),
		NSL("next_extend_position",   SLE_CONDVAR_X(TrainReservationLookAhead, next_extend_position,         SLE_INT32,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 5))),
		NSL("cached_zpos",            SLE_CONDVAR_X(TrainReservationLookAhead, cached_zpos,                  SLE_INT32,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 6))),
		NSL("zpos_refresh_remaining", SLE_CONDVAR_X(TrainReservationLookAhead, zpos_refresh_remaining,       SLE_UINT8,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REALISTIC_TRAIN_BRAKING, 6))),

		NSLT_STRUCTLIST<TrainLookaheadItemStructHandler>("items"),
		NSLT_STRUCTLIST<TrainLookaheadCurveStructHandler>("curves"),
	};

	return _vehicle_look_ahead_desc;
}

struct TrainLookaheadStateStructHandler final : public TypedSaveLoadStructHandler<TrainLookaheadStateStructHandler, Train> {
	NamedSaveLoadTable GetDescription() const override
	{
		return GetVehicleLookAheadDescription();
	}

	void Save(Train *t) const override
	{
		if (t->lookahead != nullptr) {
			SlObjectSaveFiltered(t->lookahead.get(), this->GetLoadDescription());
		}
	}

	void Load(Train *t) const override
	{
		t->lookahead.reset(new TrainReservationLookAhead());
		SlObjectLoadFiltered(t->lookahead.get(), this->GetLoadDescription());
	}
};

NamedSaveLoadTable DispatchRecordsStructHandlerBase::GetDescription() const
{
	static const NamedSaveLoad _record_desc[] = {
		NSL("id",                           SLE_VAR(RecordPair, first,                 SLE_UINT16)),
		NSL("dispatched",                   SLE_VAR(RecordPair, second.dispatched,     SLE_INT64)),
		NSL("offset",                       SLE_VAR(RecordPair, second.offset,         SLE_UINT32)),
		NSL("slot_flags",                   SLE_VAR(RecordPair, second.slot_flags,     SLE_UINT16)),
		NSL("route_id",                     SLE_VAR(RecordPair, second.route_id,       SLE_UINT8)),
		NSL("record_flags",                 SLE_VAR(RecordPair, second.record_flags,   SLE_UINT8)),
	};

	return _record_desc;
}

void DispatchRecordsStructHandlerBase::SaveDispatchRecords(btree::btree_map<uint16_t, LastDispatchRecord> &records) const
{
	SlSetStructListLength(records.size());
	for (RecordPair &it : records) {
		SlObjectSaveFiltered(&it, this->GetLoadDescription());
	}
}

void DispatchRecordsStructHandlerBase::LoadDispatchRecords(btree::btree_map<uint16_t, LastDispatchRecord> &records) const
{
	size_t count = SlGetStructListLength(UINT32_MAX);
	for (size_t i = 0; i < count; i++) {
		RecordPair it{};
		SlObjectLoadFiltered(&it, this->GetLoadDescription());
		records.insert(it);
	}
}

struct VehicleDispatchRecordsStructHandlerBase final : public DispatchRecordsStructHandlerBase {
	void Save(void *object) const override { this->SaveDispatchRecords(static_cast<Vehicle *>(object)->dispatch_records); }

	void Load(void *object) const override { this->LoadDispatchRecords(static_cast<Vehicle *>(object)->dispatch_records); }
};

/**
 * Make it possible to make the saveload tables "friends" of other classes.
 * @param vt the vehicle type. Can be VehicleType::End for the common vehicle description data
 * @return the saveload description
 */
NamedSaveLoadTable GetVehicleDescription(VehicleType vt)
{
	/** Save and load of vehicles */
	static const NamedSaveLoad _common_veh_desc[] = {
		NSL("subtype",                        SLE_VAR(Vehicle, subtype,                   SLE_UINT8)),

		NSL("next",                           SLE_REF(Vehicle, next,                      REF_VEHICLE_OLD)),
		NSL("service_number_suppressed", SLE_CONDVAR_X(Vehicle, service_number_suppressed, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_FIXED_SERVICE_NUMBER, 2))),
		NSL("passenger_tariff", SLE_CONDARR_X(Vehicle, legacy_passenger_tariff, SLE_UINT16, std::tuple_size_v<LegacyPassengerTariff>, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 9, 14))),
		NSL("passenger_tariff", SLE_CONDARR_X(Vehicle, passenger_tariff.values, SLE_UINT16, PassengerTariff::Fields, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 15))),
		NSL("legacy_passenger_tariff", SLE_CONDARR_X(Vehicle, legacy_passenger_tariff, SLE_UINT16, std::tuple_size_v<LegacyPassengerTariff>, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 16))),
			NSL("fare_template_id", SLE_CONDVAR_X(Vehicle, passenger_tariff.template_id, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 12))),
			NSL("travel_ticks", SLE_CONDVAR_X(Vehicle, travel_ticks, SLE_UINT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 17))),
		NSL("fixed_service_number", SLE_CONDSTR_X(Vehicle, fixed_service_number, SLE_STR, 0, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_FIXED_SERVICE_NUMBER))),
		NSL("name",                       SLE_CONDVAR(Vehicle, name,                      SLE_CNAME,                  SL_MIN_VERSION, SLV_84)),
		NSL("name",                       SLE_CONDSTR(Vehicle, name,                      SLE_STR | SLF_ALLOW_CONTROL, 0, SLV_84, SL_MAX_VERSION)),
		NSL("unitnumber",                 SLE_CONDVAR(Vehicle, unitnumber,                SLE_FILE_U8  | SLE_VAR_U16, SL_MIN_VERSION, SLV_8)),
		NSL("unitnumber",                 SLE_CONDVAR(Vehicle, unitnumber,                SLE_UINT16,                 SLV_8, SL_MAX_VERSION)),
		NSL("owner",                          SLE_VAR(Vehicle, owner,                     SLE_UINT8)),
		NSL("rv_transport_flags",        SLE_CONDVAR_X(Vehicle, rv_transport_flags,       SLE_UINT8,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_TRANSPORT))),
		NSL("transported_by",            SLE_CONDVAR_X(Vehicle, transported_by,           SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_TRANSPORT))),
		NSL("transported_host_part",     SLE_CONDVAR_X(Vehicle, transported_host_part,    SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_TRANSPORT))),
		NSL("transported_weight",        SLE_CONDVAR_X(Vehicle, transported_weight,       SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_TRANSPORT))),
		NSL("transported_from",          SLE_CONDVAR_X(Vehicle, transported_from,         SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_TRANSPORT))),
		NSL("transport_wait_tick",       SLE_CONDVAR_X(Vehicle, transport_wait_tick,      SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_TRANSPORT))),
		NSL("tile",                       SLE_CONDVAR(Vehicle, tile,                      SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SLV_6)),
		NSL("tile",                       SLE_CONDVAR(Vehicle, tile,                      SLE_UINT32,                 SLV_6, SL_MAX_VERSION)),
		NSL("dest_tile",                  SLE_CONDVAR(Vehicle, dest_tile,                 SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SLV_6)),
		NSL("dest_tile",                  SLE_CONDVAR(Vehicle, dest_tile,                 SLE_UINT32,                 SLV_6, SL_MAX_VERSION)),

		NSL("x_pos",                      SLE_CONDVAR(Vehicle, x_pos,                     SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SLV_6)),
		NSL("x_pos",                      SLE_CONDVAR(Vehicle, x_pos,                     SLE_UINT32,                 SLV_6, SL_MAX_VERSION)),
		NSL("y_pos",                      SLE_CONDVAR(Vehicle, y_pos,                     SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION,SLV_6)),
		NSL("y_pos",                      SLE_CONDVAR(Vehicle, y_pos,                     SLE_UINT32,                 SLV_6, SL_MAX_VERSION)),
		NSL("z_pos",                    SLE_CONDVAR_X(Vehicle, z_pos,                     SLE_FILE_U8  | SLE_VAR_I32, SL_MIN_VERSION, SLV_164, SlXvFeatureTest(XSLFTO_AND, XSLFI_ZPOS_32_BIT, 0, 0))),
		NSL("z_pos",                    SLE_CONDVAR_X(Vehicle, z_pos,                     SLE_INT32,                  SLV_164, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_ZPOS_32_BIT))),
		NSL("direction",                      SLE_VAR(Vehicle, direction,                 SLE_UINT8)),

		NSL("",                          SLE_CONDNULL(2,                                                              SL_MIN_VERSION, SLV_58)),
		NSL("spritenum",                      SLE_VAR(Vehicle, spritenum,                 SLE_UINT8)),
		NSL("",                          SLE_CONDNULL(5,                                                              SL_MIN_VERSION, SLV_58)),
		NSL("engine_type",                    SLE_VAR(Vehicle, engine_type,               SLE_UINT16)),

		NSL("",                          SLE_CONDNULL(2,                                                              SL_MIN_VERSION, SLV_152)),
		NSL("cur_speed",                      SLE_VAR(Vehicle, cur_speed,                 SLE_UINT16)),
		NSL("subspeed",                       SLE_VAR(Vehicle, subspeed,                  SLE_UINT8)),
		NSL("acceleration",                   SLE_VAR(Vehicle, acceleration,              SLE_UINT8)),
		NSL("motion_counter",             SLE_CONDVAR(Vehicle, motion_counter,            SLE_UINT32,                 SLV_VEH_MOTION_COUNTER, SL_MAX_VERSION)),
		NSL("progress",                       SLE_VAR(Vehicle, progress,                  SLE_UINT8)),

		NSL("vehstatus",                      SLE_VAR(Vehicle, vehstatus,                 SLE_UINT8)),
		NSL("consist_primary",          SLE_CONDVAR_X(Vehicle, consist_primary,           SLE_UINT8,                  SLV_MULTITILE_AIRPORTS, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_TRAIN_PRIMARY))),
		NSL("consist_unit_main",        SLE_CONDVAR_X(Vehicle, consist_unit_main,         SLE_UINT8,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_UNIT_MAIN))),
		NSL("train_unit_main",         SLE_CONDVAR_X(Vehicle, saved_train_unit_main,     SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_UNIT_MAIN, 2, 2))),
		NSL("consist_unit_main_id",     SLE_CONDVAR_X(Vehicle, consist_unit_main_id,      SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_UNIT_MAIN, 3, 3))),
		NSL("consist_unit_main_id",     SLE_CONDVAR_X(Vehicle, consist_unit_main_id,      SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_UNIT_MAIN, 4))),
		NSL("wait_counter",               SLE_CONDVAR(Vehicle, wait_counter,              SLE_UINT16,                 SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("last_station_visited",       SLE_CONDVAR(Vehicle, last_station_visited,      SLE_FILE_U8  | SLE_VAR_U16, SL_MIN_VERSION, SLV_5)),
		NSL("last_station_visited",       SLE_CONDVAR(Vehicle, last_station_visited,      SLE_UINT16,                 SLV_5, SL_MAX_VERSION)),
		NSL("last_loading_station",     SLE_CONDVAR_X(Vehicle, last_loading_station,      SLE_UINT16,                 SLV_182, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_CHILLPP, SL_CHILLPP_232))),

		NSL("cargo_type",                     SLE_VAR(Vehicle, cargo_type,                SLE_UINT8)),
		NSL("cargo_subtype",              SLE_CONDVAR(Vehicle, cargo_subtype,             SLE_UINT8,                  SLV_35, SL_MAX_VERSION)),
		NSL("",                          SLEG_CONDVAR(         _cargo_periods,            SLE_UINT8,                  SL_MIN_VERSION, SLV_68)),
		NSL("",                          SLEG_CONDVAR(         _cargo_source,             SLE_FILE_U8  | SLE_VAR_U16, SL_MIN_VERSION, SLV_7)),
		NSL("",                          SLEG_CONDVAR(         _cargo_source,             SLE_UINT16,                 SLV_7, SLV_68)),
		NSL("",                          SLEG_CONDVAR(         _cargo_source_xy,          SLE_UINT32,                 SLV_44, SLV_68)),
		NSL("cargo_cap",                      SLE_VAR(Vehicle, cargo_cap,                 SLE_UINT16)),
		NSL("refit_cap",                  SLE_CONDVAR(Vehicle, refit_cap,                 SLE_UINT16,                 SLV_182, SL_MAX_VERSION)),
		NSL("",                          SLEG_CONDVAR(_cargo_count,                       SLE_UINT16,                 SL_MIN_VERSION,  SLV_68)),
		NSL("cargo.packets",          SLE_CONDREFRING(Vehicle, cargo.packets,             REF_CARGO_PACKET,           SLV_68, SL_MAX_VERSION)),
		NSL("",                    SLEG_CONDREFRING_X(_cpp_packets,                       REF_CARGO_PACKET,           SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CHILLPP))),
		NSL("cargo.action_counts",        SLE_CONDARR(Vehicle, cargo.action_counts,       SLE_UINT32, to_underlying(VehicleCargoList::MoveToAction::End), SLV_181, SL_MAX_VERSION)),
		NSL("cargo_age_counter",          SLE_CONDVAR(Vehicle, cargo_age_counter,         SLE_UINT16,                 SLV_162, SL_MAX_VERSION)),

		NSL("day_counter",                    SLE_VAR(Vehicle, day_counter,               SLE_UINT8)),
		NSL("tick_counter",                   SLE_VAR(Vehicle, tick_counter,              SLE_UINT8)),
		NSL("running_ticks",            SLE_CONDVAR_X(Vehicle, running_ticks,             SLE_FILE_U8  | SLE_VAR_U16, SLV_88, SL_MAX_VERSION, SlXvFeatureTest([](uint16_t version, bool version_in_range, const std::array<uint16_t, XSLFI_SIZE> &feature_versions) -> bool {
			return version_in_range && !(SlXvIsFeaturePresent(feature_versions, XSLFI_SPRINGPP, 3) || SlXvIsFeaturePresent(feature_versions, XSLFI_JOKERPP) || SlXvIsFeaturePresent(feature_versions, XSLFI_CHILLPP) || SlXvIsFeaturePresent(feature_versions, XSLFI_VARIABLE_DAY_LENGTH, 2));
		}))),
		NSL("running_ticks",            SLE_CONDVAR_X(Vehicle, running_ticks,             SLE_UINT16,                 SLV_88, SL_MAX_VERSION, SlXvFeatureTest([](uint16_t version, bool version_in_range, const std::array<uint16_t, XSLFI_SIZE> &feature_versions) -> bool {
			return version_in_range && (SlXvIsFeaturePresent(feature_versions, XSLFI_SPRINGPP, 2) || SlXvIsFeaturePresent(feature_versions, XSLFI_JOKERPP) || SlXvIsFeaturePresent(feature_versions, XSLFI_CHILLPP) || SlXvIsFeaturePresent(feature_versions, XSLFI_VARIABLE_DAY_LENGTH, 2));
		}))),

		NSL("cur_implicit_order_index",       SLE_VAR(Vehicle, cur_implicit_order_index,   SLE_VEHORDERID)),
		NSL("cur_real_order_index",       SLE_CONDVAR(Vehicle, cur_real_order_index,       SLE_VEHORDERID,            SLV_158, SL_MAX_VERSION)),
		NSL("cur_timetable_order_index", SLE_CONDVAR_X(Vehicle, cur_timetable_order_index, SLE_VEHORDERID,            SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLE_EXTRA))),
		/* num_orders is now part of OrderList and is not saved but counted */
		NSL("",                          SLE_CONDNULL(1,                                                              SL_MIN_VERSION, SLV_105)),

		/* This next line is for version 4 and prior compatibility.. it temporarily reads
		 type and flags (which were both 4 bits) into type. Later on this is
		 converted correctly */
		NSL("current_order.type",         SLE_CONDVAR(Vehicle, current_order.type,        SLE_FILE_U8 | SLE_VAR_U16,   SL_MIN_VERSION, SLV_5)),
		NSL("current_order.dest",         SLE_CONDVAR(Vehicle, current_order.dest,        SLE_FILE_U8  | SLE_VAR_U16, SL_MIN_VERSION, SLV_5)),

		/* Orders for version 5 and on */
		NSL("current_order.type",        SLE_CONDVAR_X(Vehicle, current_order.type,        SLE_FILE_U8 | SLE_VAR_U16,   SLV_5, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ORDER_DECOUPLE, 0, 0))),
		NSL("current_order.type",        SLE_CONDVAR_X(Vehicle, current_order.type,        SLE_UINT16,                  SLV_5, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ORDER_DECOUPLE, 1))),
		NSL("current_order.couple_speed_unit1", SLE_CONDVAR_X(Vehicle, current_order.couple_speed_unit1, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_COUPLE_SPEED_FILTER, 2))),
		NSL("current_order.couple_speed_unit2", SLE_CONDVAR_X(Vehicle, current_order.couple_speed_unit2, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_COUPLE_SPEED_FILTER, 2))),
		NSL("current_order.couple_speed_value1", SLE_CONDVAR_X(Vehicle, current_order.couple_speed_value1, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_COUPLE_SPEED_FILTER, 2))),
		NSL("current_order.couple_speed_value2", SLE_CONDVAR_X(Vehicle, current_order.couple_speed_value2, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_COUPLE_SPEED_FILTER, 2))),
		NSL("current_order.couple_speed_comparator1", SLE_CONDVAR_X(Vehicle, current_order.couple_speed_comparator1, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_COUPLE_SPEED_FILTER, 3))),
		NSL("current_order.couple_speed_comparator2", SLE_CONDVAR_X(Vehicle, current_order.couple_speed_comparator2, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_COUPLE_SPEED_FILTER, 3))),
		NSL("current_order.flags",      SLE_CONDVAR_X(Vehicle, current_order.flags,       SLE_FILE_U8 | SLE_VAR_U16,  SLV_5, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ORDER_FLAGS_EXTRA, 0, 0))),
		NSL("current_order.flags",      SLE_CONDVAR_X(Vehicle, current_order.flags,       SLE_UINT16,                 SLV_5, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ORDER_FLAGS_EXTRA, 1))),
		NSL("current_order.dest",         SLE_CONDVAR(Vehicle, current_order.dest,        SLE_UINT16,                 SLV_5, SL_MAX_VERSION)),

		/* Refit in current order */
		NSL("current_order.refit_cargo",  SLE_CONDVAR(Vehicle, current_order.refit_cargo, SLE_UINT8,                  SLV_36, SL_MAX_VERSION)),
		NSL("", SLE_CONDNULL(1,                                                                                       SLV_36, SLV_182)), // refit_subtype

		/* Timetable in current order */
		NSL("current_order.wait_time",  SLE_CONDVAR_X(Vehicle, current_order.wait_time,   SLE_FILE_U16 | SLE_VAR_U32, SLV_67, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLE_EXTRA, 0, 5))),
		NSL("current_order.wait_time",  SLE_CONDVAR_X(Vehicle, current_order.wait_time,   SLE_UINT32,                 SLV_67, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLE_EXTRA, 6))),
		NSL("current_order.travel_time",SLE_CONDVAR_X(Vehicle, current_order.travel_time, SLE_FILE_U16 | SLE_VAR_U32, SLV_67, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLE_EXTRA, 0, 5))),
		NSL("current_order.travel_time",SLE_CONDVAR_X(Vehicle, current_order.travel_time, SLE_UINT32,                 SLV_67, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLE_EXTRA, 6))),
		NSL("current_order.max_speed",    SLE_CONDVAR(Vehicle, current_order.max_speed,   SLE_UINT16,                 SLV_174, SL_MAX_VERSION)),
		NSL("current_order.decouple_flags", SLE_CONDVAR_X(Vehicle, current_order.decouple_flags, SLE_UINT8,          SLV_MULTITILE_AIRPORTS, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_ORDER_DECOUPLE))),

		NSLT_STRUCT<VehicleOrderExtraDataStructHandler>("current_order.extra"),

		NSL("timetable_start",          SLE_CONDVAR_X(Vehicle, timetable_start,           SLE_FILE_I32 | SLE_VAR_I64, SLV_129, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLES_START_TICKS, 0, 2))),
		NSL("timetable_start",          SLE_CONDVAR_X(Vehicle, timetable_start,           SLE_INT64,                  SLV_129, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLES_START_TICKS, 3))),
		NSL("",                        SLEG_CONDVAR_X(_old_timetable_start_subticks,      SLE_UINT16,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TIMETABLES_START_TICKS, 2, 2))),

		NSL("orders",                    SLEG_CONDVAR(_old_order_item_ref,                SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SLV_69)),
		NSL("orders",                    SLEG_CONDVAR(_old_order_item_ref,                SLE_UINT32,                 SLV_69, SLV_105)),
		NSL("orders",                     SLE_CONDREF(Vehicle, orders,                    REF_ORDERLIST,              SLV_105, SL_MAX_VERSION)),

		NSL("primary_order",            SLE_CONDVAR_X(Vehicle, primary_order,              SLE_UINT16,                 SLV_MULTITILE_AIRPORTS, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_VEHICLE_PRIMARY_ORDER))),
		NSL("primary_order_index",      SLE_CONDVAR_X(Vehicle, primary_order_index,        SLE_UINT16,                 SLV_MULTITILE_AIRPORTS, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_VEHICLE_PRIMARY_ORDER))),
		NSL("execute_schedule_stack", SLE_CONDVARVEC_X(Vehicle, execute_schedule_stack, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_VEHICLE_PRIMARY_ORDER, 2))),

		NSL("age",                        SLE_CONDVAR(Vehicle, age,                       SLE_FILE_U16 | SLE_VAR_I32, SL_MIN_VERSION, SLV_31)),
		NSL("age",                        SLE_CONDVAR(Vehicle, age,                       SLE_INT32,                  SLV_31, SL_MAX_VERSION)),
		NSL("economy_age",              SLE_CONDVAR_X(Vehicle, economy_age,               SLE_INT32,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_VEHICLE_ECONOMY_AGE))),
		NSL("max_age",                    SLE_CONDVAR(Vehicle, max_age,                   SLE_FILE_U16 | SLE_VAR_I32, SL_MIN_VERSION, SLV_31)),
		NSL("max_age",                    SLE_CONDVAR(Vehicle, max_age,                   SLE_INT32,                  SLV_31, SL_MAX_VERSION)),
		NSL("date_of_last_service",       SLE_CONDVAR(Vehicle, date_of_last_service,      SLE_FILE_U16 | SLE_VAR_I32, SL_MIN_VERSION, SLV_31)),
		NSL("date_of_last_service",       SLE_CONDVAR(Vehicle, date_of_last_service,      SLE_INT32,                  SLV_31, SL_MAX_VERSION)),
		NSL("date_of_last_service_newgrf",SLE_CONDVAR_X(Vehicle, date_of_last_service_newgrf, SLE_INT32,              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_NEWGRF_LAST_SERVICE))),
		NSL("service_interval",           SLE_CONDVAR(Vehicle, service_interval,          SLE_UINT16,                 SL_MIN_VERSION, SLV_31)),
		NSL("service_interval",           SLE_CONDVAR(Vehicle, service_interval,          SLE_FILE_U32 | SLE_VAR_U16, SLV_31, SLV_180)),
		NSL("service_interval",           SLE_CONDVAR(Vehicle, service_interval,          SLE_UINT16,                 SLV_180, SL_MAX_VERSION)),
		NSL("reliability",                    SLE_VAR(Vehicle, reliability,               SLE_UINT16)),
		NSL("reliability_spd_dec",            SLE_VAR(Vehicle, reliability_spd_dec,       SLE_UINT16)),
		NSL("breakdown_ctr",                  SLE_VAR(Vehicle, breakdown_ctr,             SLE_UINT8)),
		NSL("breakdown_delay",                SLE_VAR(Vehicle, breakdown_delay,           SLE_UINT8)),
		NSL("breakdowns_since_last_service",  SLE_VAR(Vehicle, breakdowns_since_last_service, SLE_UINT8)),
		NSL("breakdown_chance",               SLE_VAR(Vehicle, breakdown_chance,          SLE_UINT8)),
		NSL("breakdown_chance_factor",  SLE_CONDVAR_X(Vehicle, breakdown_chance_factor,   SLE_UINT8,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_IMPROVED_BREAKDOWNS, 3))),
		NSL("breakdown_type",           SLE_CONDVAR_X(Vehicle, breakdown_type,            SLE_UINT8,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_IMPROVED_BREAKDOWNS))),
		NSL("breakdown_severity",       SLE_CONDVAR_X(Vehicle, breakdown_severity,        SLE_UINT8,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_IMPROVED_BREAKDOWNS))),
		NSL("build_year",                 SLE_CONDVAR(Vehicle, build_year,                SLE_FILE_U8 | SLE_VAR_I32,  SL_MIN_VERSION, SLV_31)),
		NSL("build_year",                 SLE_CONDVAR(Vehicle, build_year,                SLE_INT32,                  SLV_31, SL_MAX_VERSION)),

		NSL("load_unload_ticks",              SLE_VAR(Vehicle, load_unload_ticks,         SLE_UINT16)),
		NSL("cargo_paid_for",            SLEG_CONDVAR(         _cargo_paid_for,           SLE_UINT16,                 SLV_45, SL_MAX_VERSION)),
		NSL("vehicle_flags",              SLE_CONDVAR(Vehicle, vehicle_flags,             SLE_FILE_U8  | SLE_VAR_U32, SLV_40, SLV_180)),
		NSL("vehicle_flags",            SLE_CONDVAR_X(Vehicle, vehicle_flags,             SLE_FILE_U16 | SLE_VAR_U32, SLV_180, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_VEHICLE_FLAGS_EXTRA, 0, 0))),
		NSL("vehicle_flags",            SLE_CONDVAR_X(Vehicle, vehicle_flags,             SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_VEHICLE_FLAGS_EXTRA, 1))),

		NSL("profit_this_year",           SLE_CONDVAR(Vehicle, profit_this_year,          SLE_FILE_I32 | SLE_VAR_I64, SL_MIN_VERSION, SLV_65)),
		NSL("profit_this_year",           SLE_CONDVAR(Vehicle, profit_this_year,          SLE_INT64,                  SLV_65, SL_MAX_VERSION)),
		NSL("profit_last_year",           SLE_CONDVAR(Vehicle, profit_last_year,          SLE_FILE_I32 | SLE_VAR_I64, SL_MIN_VERSION, SLV_65)),
		NSL("profit_last_year",           SLE_CONDVAR(Vehicle, profit_last_year,          SLE_INT64,                  SLV_65, SL_MAX_VERSION)),
		NSL("profit_lifetime",          SLE_CONDVAR_X(Vehicle, profit_lifetime,           SLE_INT64,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_VEH_LIFETIME_PROFIT))),
		NSL("",                          SLEG_CONDVAR(         _cargo_feeder_share,       SLE_FILE_I32 | SLE_VAR_I64, SLV_51, SLV_65)),
		NSL("",                          SLEG_CONDVAR(         _cargo_feeder_share,       SLE_INT64,                  SLV_65, SLV_68)),
		NSL("",                          SLE_CONDNULL(4                                           ,                   SLV_51, SLV_68)), // _cargo_loaded_at_xy
		NSL("value",                      SLE_CONDVAR(Vehicle, value,                     SLE_FILE_I32 | SLE_VAR_I64, SL_MIN_VERSION, SLV_65)),
		NSL("value",                      SLE_CONDVAR(Vehicle, value,                     SLE_INT64,                  SLV_65, SL_MAX_VERSION)),
		NSL("",                        SLE_CONDNULL_X(8,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_VEHICLE_REPAIR_COST, 1, 1))),

		NSL("random_bits",              SLE_CONDVAR_X(Vehicle, random_bits,               SLE_FILE_U8 | SLE_VAR_U16,  SLV_2, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTEND_VEHICLE_RANDOM, 0, 0))),
		NSL("random_bits",              SLE_CONDVAR_X(Vehicle, random_bits,               SLE_UINT16,                 SLV_2, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTEND_VEHICLE_RANDOM, 1))),
		NSL("waiting_triggers",           SLE_CONDVAR(Vehicle, waiting_random_triggers,   SLE_UINT8,                  SLV_2, SL_MAX_VERSION)),

		NSL("",                        SLEG_CONDVAR_X(_old_ahead_separation,              SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AUTO_TIMETABLE, 1, 4))),
		NSL("",                        SLE_CONDNULL_X(4,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AUTO_TIMETABLE, 1, 4))),

		NSL("next_shared",                SLE_CONDREF(Vehicle, next_shared,               REF_VEHICLE,                SLV_2, SL_MAX_VERSION)),
		NSL("",                          SLE_CONDNULL(2,                                                              SLV_2, SLV_69)),
		NSL("",                          SLE_CONDNULL(4,                                                              SLV_69, SLV_101)),

		NSL("group_id",                   SLE_CONDVAR(Vehicle, group_id,                  SLE_UINT16,                 SLV_60, SL_MAX_VERSION)),

		NSL("current_order_time",         SLE_CONDVAR(Vehicle, current_order_time,        SLE_UINT32,                 SLV_67, SL_MAX_VERSION)),
		NSL("external_return_tick", SLE_CONDVAR_X(Vehicle, external_return_tick, SLE_INT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS))),
		NSL("external_arrival_tick", SLE_CONDVAR_X(Vehicle, external_arrival_tick, SLE_INT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_departure_tick", SLE_CONDVAR_X(Vehicle, external_departure_tick, SLE_INT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_cruise_speed", SLE_CONDVAR_X(Vehicle, external_cruise_speed, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_distance_tiles", SLE_CONDVAR_X(Vehicle, external_distance_tiles, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_arrival_handled", SLE_CONDVAR_X(Vehicle, external_arrival_handled, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_departure_handled", SLE_CONDVAR_X(Vehicle, external_departure_handled, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 8))),
		NSL("external_exit_depot", SLE_CONDVAR_X(Vehicle, external_exit_depot, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 5))),
		NSL("external_exit_tile", SLE_CONDVAR_X(Vehicle, external_exit_tile, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 5))),
		NSL("external_entry_tile", SLE_CONDVAR_X(Vehicle, external_entry_tile, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 6))),
		NSL("external_return_pending", SLE_CONDVAR_X(Vehicle, external_return_pending, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 6))),
		NSL("external_trip_city", SLE_CONDVAR_X(Vehicle, external_trip_city, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 3))),
		NSL("current_loading_time",     SLE_CONDVAR_X(Vehicle, current_loading_time,      SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AUTO_TIMETABLE))),
		NSL("current_loading_time",     SLE_CONDVAR_X(Vehicle, current_loading_time,      SLE_UINT32,                 SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_JOKERPP, SL_JOKER_1_23))),
		NSL("last_loading_tick",        SLE_CONDVAR_X(Vehicle, last_loading_tick,         SLE_INT64,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_LAST_LOADING_TICK))),
		NSL("",                        SLE_CONDNULL_X(4,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),
		NSL("lateness_counter",           SLE_CONDVAR(Vehicle, lateness_counter,          SLE_INT32,                  SLV_67, SL_MAX_VERSION)),

		NSL("",                          SLE_CONDNULL(10,                                                             SLV_2, SLV_144)), // old reserved space

		NSL("",                        SLE_CONDNULL_X((8 + 8 + 2 + 2 + 4 + 4 + 1 + 1) * 30,                           SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),
		NSL("",                        SLE_CONDNULL_X((8 + 8 + 2 + 2 + 4 + 4 + 1 + 1) * 70,                           SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP, 4))),
		NSL("",                        SLE_CONDNULL_X(1,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),
		NSL("",                        SLE_CONDNULL_X(1,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),
		NSL("",                        SLE_CONDNULL_X(2,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),

		NSL("",                        SLE_CONDNULL_X(160,                                                            SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_JOKERPP))),

		NSLT_STRUCT<VehicleUnbunchStateStructHandler>("depot_unbunch_state"),
		NSLT_STRUCTLIST<VehicleDispatchRecordsStructHandlerBase>("dispatch_records"),
	};

	static const NamedSaveLoad _train_desc[] = {
		NSL("", SLE_WRITEBYTE(Vehicle, type)),
		NSL("", SLE_INCLUDE(IncludeBaseVehicleDescription)),
		NSLT_STRUCT<VehicleCommonStructHandler>("common"),

		NSL("crash_anim_pos",                 SLE_VAR(Train, crash_anim_pos,            SLE_UINT16)),
		NSL("force_proceed",                  SLE_VAR(Train, force_proceed,             SLE_UINT8)),
		NSL("",                        SLE_CONDNULL_X(1,                                                             SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ENGINE_MULTI_RAILTYPE, 0, 0))),
		NSL("track",                          SLE_VAR(Train, track,                     SLE_UINT8)),

		NSL("flags",                      SLE_CONDVAR(Train, flags,                     SLE_FILE_U8  | SLE_VAR_U32,  SLV_2, SLV_100)),
		NSL("flags",                    SLE_CONDVAR_X(Train, flags,                     SLE_FILE_U16 | SLE_VAR_U32,  SLV_100, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_FLAGS_EXTRA, 0, 0))),
		NSL("flags",                    SLE_CONDVAR_X(Train, flags,                     SLE_UINT32,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_FLAGS_EXTRA, 1))),
		NSL("",                          SLE_CONDNULL(2,                                                             SLV_2, SLV_60)),

		NSL("wait_counter",               SLE_CONDVAR(Train, wait_counter,              SLE_UINT16,                  SLV_136, SL_MAX_VERSION)),
		NSL("tunnel_bridge_signal_num", SLE_CONDVAR_X(Train, tunnel_bridge_signal_num,  SLE_UINT16,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SIG_TUNNEL_BRIDGE, 5))),
		NSL("tunnel_bridge_tile_ctr",   SLE_CONDVAR_X(Train, tunnel_bridge_tile_ctr,    SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SIG_TUNNEL_BRIDGE, 12))),

		NSL("",                          SLE_CONDNULL(2,                                                             SLV_2, SLV_20)),
		NSL("gv_flags",                   SLE_CONDVAR(Train, gv_flags,                  SLE_UINT16,                  SLV_139, SL_MAX_VERSION)),
		NSL("",                        SLE_CONDNULL_X(2,                                                             SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CHILLPP, SL_CHILLPP_232))),
		NSL("",                          SLE_CONDNULL(11,                                                            SLV_2, SLV_144)), // old reserved space
		NSL("fare_origin", SLE_CONDVAR_X(Train, fare_origin, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 13))),
		NSL("fare_last_tile", SLE_CONDVAR_X(Train, fare_last_tile, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 13))),
		NSL("fare_tiles", SLE_CONDVAR_X(Train, fare_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_PASSENGER_DESTINATIONS, 13))),
		NSL("reverse_distance",         SLE_CONDVAR_X(Train, reverse_distance,          SLE_UINT16,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_REVERSE_AT_WAYPOINT))),
		NSL("speed_restriction",        SLE_CONDVAR_X(Train, speed_restriction,         SLE_UINT16,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPEED_RESTRICTION))),
		NSL("signal_speed_restriction", SLE_CONDVAR_X(Train, signal_speed_restriction,  SLE_UINT16,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_SPEED_ADAPTATION))),
		NSL("critical_breakdown_count", SLE_CONDVAR_X(Train, critical_breakdown_count,  SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_IMPROVED_BREAKDOWNS, 2))),

		NSLT_STRUCT<TrainLookaheadStateStructHandler>("lookahead"),
		NSL("early_route", SLE_CONDVARVEC_X(Train, early_route, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AUTO_YIELD_ROUTE_PLAN, 1))),
		NSL("early_route_area", SLE_CONDVAR_X(Train, early_route_area, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AUTO_YIELD_ROUTE_PLAN, 1))),

		/* Which part of a decoupled train this consist is (0/1/2), read by the
		 * DecouplePart order condition. Without this a joining client loses the
		 * marker and may take a different schedule branch than the server. */
		NSL("decouple_part",            SLE_CONDVAR_X(Train, decouple_part,           SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_TRAIN_DECOUPLE_PART))),
	};

	static const NamedSaveLoad _roadveh_desc[] = {
		NSL("", SLE_WRITEBYTE(Vehicle, type)),
		NSL("", SLE_INCLUDE(IncludeBaseVehicleDescription)),
		NSLT_STRUCT<VehicleCommonStructHandler>("common"),

		NSL("state",                          SLE_VAR(RoadVehicle, state,                    SLE_UINT8)),
		NSL("frame",                          SLE_VAR(RoadVehicle, frame,                    SLE_UINT8)),
		NSL("blocked_ctr",                    SLE_VAR(RoadVehicle, blocked_ctr,              SLE_UINT16)),
		NSL("overtaking",                     SLE_VAR(RoadVehicle, overtaking,               SLE_UINT8)),
		NSL("overtaking_ctr",                 SLE_VAR(RoadVehicle, overtaking_ctr,           SLE_UINT8)),
		NSL("crashed_ctr",                    SLE_VAR(RoadVehicle, crashed_ctr,              SLE_UINT16)),
		NSL("reverse_ctr",                    SLE_VAR(RoadVehicle, reverse_ctr,              SLE_UINT8)),
		NSL("path.td",                SLEG_CONDVARVEC(_path_td,                              SLE_UINT8,              SLV_ROADVEH_PATH_CACHE, SL_MAX_VERSION)),
		NSL("path.tile",              SLEG_CONDVARVEC(_path_tile,                            SLE_UINT32,             SLV_ROADVEH_PATH_CACHE, SL_MAX_VERSION)),
		NSL("path.level",             SLEG_CONDVARVEC_X(_path_level,                         SLE_INT16,              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_PATH_LEVELS))),
		NSL("path.layout_ctr",         SLEG_CONDVAR_X(_path_layout_ctr,                      SLE_UINT32,             SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_LAYOUT_CHANGE_CTR))),

		NSL("",                          SLE_CONDNULL(2,                                                             SLV_6,  SLV_69)),
		NSL("gv_flags",                   SLE_CONDVAR(RoadVehicle, gv_flags,                 SLE_UINT16,             SLV_139, SL_MAX_VERSION)),
		NSL("",                          SLE_CONDNULL(4,                                                             SLV_69, SLV_131)),
		NSL("",                          SLE_CONDNULL(2,                                                             SLV_6, SLV_131)),
		NSL("",                          SLE_CONDNULL(16,                                                            SLV_2, SLV_144)), // old reserved space
		NSL("critical_breakdown_count", SLE_CONDVAR_X(RoadVehicle, critical_breakdown_count, SLE_UINT8,              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_IMPROVED_BREAKDOWNS, 6))),
		NSL("rvflags",                  SLE_CONDVAR_X(RoadVehicle, rvflags,                  SLE_UINT8,              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_ROAD_VEH_FLAGS))),
		NSL("buried_level",             SLE_CONDVAR_X(RoadVehicle, buried_level,            SLE_INT16,              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_UNDERGROUND_ROAD, 1))),
	};

	static const NamedSaveLoad _ship_desc[] = {
		NSL("", SLE_WRITEBYTE(Vehicle, type)),
		NSL("", SLE_INCLUDE(IncludeBaseVehicleDescription)),
		NSLT_STRUCT<VehicleCommonStructHandler>("common"),

		NSL("state",                          SLE_VAR(Ship, state,                      SLE_UINT8)),
		NSL("cached_path",               SLE_CONDRING(Ship, cached_path,                SLE_UINT8,                   SLV_SHIP_PATH_CACHE, SL_MAX_VERSION)),
		NSL("rotation",                   SLE_CONDVAR(Ship, rotation,                   SLE_UINT8,                   SLV_SHIP_ROTATION, SL_MAX_VERSION)),
		NSL("lost_count",               SLE_CONDVAR_X(Ship, lost_count,                 SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SHIP_LOST_COUNTER))),
		NSL("critical_breakdown_count", SLE_CONDVAR_X(Ship, critical_breakdown_count,   SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_IMPROVED_BREAKDOWNS, 8))),
		NSLT("flags",                         SLE_VAR(Ship, flags,                      SLE_UINT8)),

		NSL("",                          SLE_CONDNULL(16,                                                            SLV_2, SLV_144)), // old reserved space
	};

	static const NamedSaveLoad _aircraft_desc[] = {
		NSL("", SLE_WRITEBYTE(Vehicle, type)),
		NSL("", SLE_INCLUDE(IncludeBaseVehicleDescription)),
		NSLT_STRUCT<VehicleCommonStructHandler>("common"),

		NSL("allocated_terminal", SLE_CONDVAR_X(Aircraft, allocated_terminal, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("reserved_runway", SLE_CONDVAR_X(Aircraft, reserved_runway, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("taxi_runways", SLE_CONDVARVEC_X(Aircraft, taxi_runways, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 6))),
		NSLT_STRUCTLIST<AircraftJunctionActionStructHandler<false>>("junction_actions", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 9)),
		NSLT_STRUCTLIST<AircraftJunctionActionStructHandler<true>>("junction_requests", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 9)),
		NSL("junction_regions", SLE_CONDVARVEC_X(Aircraft, junction_regions, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 7))),
		NSL("junction_tiles", SLE_CONDVARVEC_X(Aircraft, junction_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 7))),
		NSL("junction_runways", SLE_CONDVARVEC_X(Aircraft, junction_runways, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 8))),
		NSL("junction_entered", SLE_CONDVAR_X(Aircraft, junction_entered, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 7))),
		NSL("junction_request_regions", SLE_CONDVARVEC_X(Aircraft, junction_request_regions, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 7))),
		NSL("junction_request_tiles", SLE_CONDVARVEC_X(Aircraft, junction_request_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 7))),
		NSL("junction_request_tick", SLE_CONDVAR_X(Aircraft, junction_request_tick, SLE_INT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 7))),
		NSL("junction_legacy", SLE_CONDVAR_X(Aircraft, junction_legacy, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 8))),
		NSL("junction_legacy_tiles", SLE_CONDVARVEC_X(Aircraft, junction_legacy_tiles, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 8))),
		NSL("taxi_blocked_ticks", SLE_CONDVAR_X(Aircraft, taxi_blocked_ticks, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("taxi_jam_ticks", SLE_CONDVAR_X(Aircraft, taxi_jam_ticks, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 2))),
		NSL("taxi_block_reason", SLE_CONDVAR_X(Aircraft, taxi_block_reason, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 2))),
		NSL("ignore_airport_reservations", SLE_CONDVAR_X(Aircraft, ignore_airport_reservations, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 4))),
		NSL("taxi_request_corridor", SLEG_CONDVAR_X(_old_aircraft_taxi_request_corridor, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 2, 2))),
		NSL("taxi_request_direction", SLEG_CONDVAR_X(_old_aircraft_taxi_request_direction, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 2, 2))),
		NSL("taxi_request_tick", SLEG_CONDVAR_X(_old_aircraft_taxi_request_tick, SLE_INT64, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 2, 2))),
		NSL("pushback_origin", SLE_CONDVAR_X(Aircraft, pushback_origin, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("pushback_target", SLE_CONDVAR_X(Aircraft, pushback_target, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("pushback_progress", SLE_CONDVAR_X(Aircraft, pushback_progress, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("taxi_progress", SLE_CONDVAR_X(Aircraft, taxi_progress, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION))),
		NSL("landing_brake_speed", SLE_CONDVAR_X(Aircraft, landing_brake_speed, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_LANDING_BRAKE))),
		NSL("landing_brake_distance", SLE_CONDVAR_X(Aircraft, landing_brake_distance, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_LANDING_BRAKE))),
		NSL("landing_roll_start_available", SLE_CONDVAR_X(Aircraft, landing_roll_start_available, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_LANDING_BRAKE))),
		NSLT_STRUCTLIST<AircraftRouteStructHandler>("taxi_route", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION)),
		NSLT_STRUCTLIST<AircraftReservationStructHandler>("taxi_reservations", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION)),
		NSLT_STRUCTLIST<AircraftPermitStructHandler>("taxi_permits", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 2, 2)),
		NSLT_STRUCTLIST<AircraftVirtualReservationStructHandler>("taxi_virtual_reservations", SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_ROLLING_RESERVATION, 3)),
		NSL("trackdir",                  SLE_CONDVAR(Aircraft, trackdir,               SLE_UINT8,                   SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("state",                      SLE_CONDVAR(Aircraft, state,                  SLE_UINT8,                   SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("last_cached_state", SLE_CONDVAR_X(Aircraft, last_cached_state, SLE_UINT8, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_AIRCRAFT_CACHE_STATE))),
		NSL("next_trackdir",              SLE_CONDVAR(Aircraft, next_trackdir,           SLE_UINT8,                   SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("next_pos.x",                 SLE_CONDVAR(Aircraft, next_pos.x,              SLE_UINT32,                  SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("next_pos.y",                 SLE_CONDVAR(Aircraft, next_pos.y,              SLE_UINT32,                  SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("next_pos.pos",               SLE_CONDVAR(Aircraft, next_pos.pos,            SLE_UINT8,                   SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("crashed_counter",           SLE_VAR(Aircraft, crashed_counter,            SLE_UINT16)),
		NSL("pos",                       SLEG_CONDVAR(_pos,                            SLE_UINT8,                   SL_MIN_VERSION, SL_MAX_VERSION)), // legacy aircraft position, LEGACY_AIRCRAFT_POS_NONE for savegames using the new aircraft controller

		NSL("targetairport",             SLE_CONDVAR(Aircraft, targetairport,          SLE_FILE_U8  | SLE_VAR_U16,  SL_MIN_VERSION, SLV_5)),
		NSL("targetairport",             SLE_CONDVAR(Aircraft, targetairport,          SLE_UINT16,                  SLV_5, SL_MAX_VERSION)),
		NSL("external_home_airport", SLE_CONDVAR_X(Aircraft, external_home_airport, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 13))),
		NSL("external_home_tile", SLE_CONDVAR_X(Aircraft, external_home_tile, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 13))),
		NSL("external_return_airport", SLE_CONDVAR_X(Aircraft, external_return_airport, SLE_UINT16, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 13))),
		NSL("external_return_airport_tile", SLE_CONDVAR_X(Aircraft, external_return_airport_tile, SLE_UINT32, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 13))),
		NSL("external_landing", SLE_CONDVAR_X(Aircraft, external_landing, SLE_BOOL, SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_EXTERNAL_CONNECTIONS, 13))),

		NSL("old_state",                 SLEG_CONDVAR(_old_state,                      SLE_UINT8,                   SL_MIN_VERSION, SLV_CUSTOM_SUBSIDY_DURATION)),
		NSL("previous_pos",              SLEG_CONDVAR(_pos,                            SLE_UINT8,                   SLV_2, SLV_CUSTOM_SUBSIDY_DURATION)),
		NSL("last_direction",            SLE_CONDVAR(Aircraft, last_direction,         SLE_UINT8,                   SLV_2, SL_MAX_VERSION)),
		NSL("number_consecutive_turns",  SLE_CONDVAR(Aircraft, number_consecutive_turns, SLE_UINT8,                SLV_2, SL_MAX_VERSION)),
		NSL("",                       SLE_CONDNULL_X(2,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),
		NSL("",                       SLE_CONDNULL_X(2,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CHILLPP))),

		NSL("turn_counter",              SLE_CONDVAR(Aircraft, turn_counter,           SLE_UINT8,                   SLV_136, SL_MAX_VERSION)),
		NSL("flags",                     SLE_CONDVAR(Aircraft, flags,                  SLE_UINT8,                   SLV_167, SL_MAX_VERSION)),
		NSL("path.td",                   SLE_CONDRING(Aircraft, path.td,               SLE_UINT8,                   SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),
		NSL("path.tile",                 SLE_CONDRING(Aircraft, path.tile,             SLE_UINT32,                  SLV_CUSTOM_SUBSIDY_DURATION, SL_MAX_VERSION)),

		NSL("",                         SLE_CONDNULL(13,                                                             SLV_2, SLV_144)), // old reserved space
	};

	static const NamedSaveLoad _special_desc[] = {
		NSL("", SLE_WRITEBYTE(Vehicle, type)),

		NSL("subtype",                       SLE_VAR(Vehicle, subtype,                  SLE_UINT8)),

		NSL("",                       SLE_CONDNULL_X(5,                                                              SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),

		NSL("tile",                      SLE_CONDVAR(Vehicle, tile,                     SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SLV_6)),
		NSL("tile",                      SLE_CONDVAR(Vehicle, tile,                     SLE_UINT32,                  SLV_6, SL_MAX_VERSION)),

		NSL("x_pos",                     SLE_CONDVAR(Vehicle, x_pos,                    SLE_FILE_I16 | SLE_VAR_I32,  SL_MIN_VERSION, SLV_6)),
		NSL("x_pos",                     SLE_CONDVAR(Vehicle, x_pos,                    SLE_INT32,                   SLV_6, SL_MAX_VERSION)),
		NSL("y_pos",                     SLE_CONDVAR(Vehicle, y_pos,                    SLE_FILE_I16 | SLE_VAR_I32,  SL_MIN_VERSION, SLV_6)),
		NSL("y_pos",                     SLE_CONDVAR(Vehicle, y_pos,                    SLE_INT32,                   SLV_6, SL_MAX_VERSION)),
		NSL("z_pos",                   SLE_CONDVAR_X(Vehicle, z_pos,                    SLE_FILE_U8  | SLE_VAR_I32,  SL_MIN_VERSION, SLV_164, SlXvFeatureTest(XSLFTO_AND, XSLFI_ZPOS_32_BIT, 0, 0))),
		NSL("z_pos",                   SLE_CONDVAR_X(Vehicle, z_pos,                    SLE_INT32,                   SLV_164, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_ZPOS_32_BIT))),

		NSL("sprite[0]",                     SLE_VAR(Vehicle, sprite_seq.seq[0].sprite, SLE_FILE_U16 | SLE_VAR_U32)),
		NSL("",                         SLE_CONDNULL(5,                                                              SL_MIN_VERSION, SLV_59)),
		NSL("progress",                      SLE_VAR(Vehicle, progress,                 SLE_UINT8)),
		NSL("vehstatus",                     SLE_VAR(Vehicle, vehstatus,                SLE_UINT8)),

		NSL("animation_state",               SLE_VAR(EffectVehicle, animation_state,    SLE_UINT16)),
		NSL("animation_substate",            SLE_VAR(EffectVehicle, animation_substate, SLE_UINT8)),

		NSL("spritenum",                 SLE_CONDVAR(Vehicle, spritenum,                SLE_UINT8,                   SLV_2, SL_MAX_VERSION)),

		NSL("", SLE_CONDNULL(15,                                                                                     SLV_2, SLV_144)), // old reserved space
	};

	static const NamedSaveLoad _disaster_desc[] = {
		NSL("", SLE_WRITEBYTE(Vehicle, type)),

		NSL("next",                          SLE_REF(Vehicle, next,                     REF_VEHICLE_OLD)),

		NSL("subtype",                       SLE_VAR(Vehicle, subtype,                  SLE_UINT8)),
		NSL("tile",                      SLE_CONDVAR(Vehicle, tile,                     SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SLV_6)),
		NSL("tile",                      SLE_CONDVAR(Vehicle, tile,                     SLE_UINT32,                  SLV_6, SL_MAX_VERSION)),
		NSL("dest_tile",                 SLE_CONDVAR(Vehicle, dest_tile,                SLE_FILE_U16 | SLE_VAR_U32,  SL_MIN_VERSION, SLV_6)),
		NSL("dest_tile",                 SLE_CONDVAR(Vehicle, dest_tile,                SLE_UINT32,                  SLV_6, SL_MAX_VERSION)),

		NSL("x_pos",                     SLE_CONDVAR(Vehicle, x_pos,                    SLE_FILE_I16 | SLE_VAR_I32,  SL_MIN_VERSION, SLV_6)),
		NSL("x_pos",                     SLE_CONDVAR(Vehicle, x_pos,                    SLE_INT32,                   SLV_6, SL_MAX_VERSION)),
		NSL("y_pos",                     SLE_CONDVAR(Vehicle, y_pos,                    SLE_FILE_I16 | SLE_VAR_I32,  SL_MIN_VERSION, SLV_6)),
		NSL("y_pos",                     SLE_CONDVAR(Vehicle, y_pos,                    SLE_INT32,                   SLV_6, SL_MAX_VERSION)),
		NSL("z_pos",                   SLE_CONDVAR_X(Vehicle, z_pos,                    SLE_FILE_U8  | SLE_VAR_I32,  SL_MIN_VERSION, SLV_164, SlXvFeatureTest(XSLFTO_AND, XSLFI_ZPOS_32_BIT, 0, 0))),
		NSL("z_pos",                   SLE_CONDVAR_X(Vehicle, z_pos,                    SLE_INT32,                   SLV_164, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_OR, XSLFI_ZPOS_32_BIT))),
		NSL("direction",                     SLE_VAR(Vehicle, direction,                SLE_UINT8)),

		NSL("",                         SLE_CONDNULL(5,                                                              SL_MIN_VERSION, SLV_58)),
		NSL("owner",                         SLE_VAR(Vehicle, owner,                    SLE_UINT8)),
		NSL("vehstatus",                     SLE_VAR(Vehicle, vehstatus,                SLE_UINT8)),
		NSL("",                        SLE_CONDVAR_X(Vehicle, current_order.dest,       SLE_FILE_U8 | SLE_VAR_U16,   SL_MIN_VERSION, SLV_5, SlXvFeatureTest(XSLFTO_AND, XSLFI_DISASTER_VEH_STATE, 0, 0))),
		NSL("",                        SLE_CONDVAR_X(Vehicle, current_order.dest,       SLE_UINT16,                  SLV_5, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_DISASTER_VEH_STATE, 0, 0))),
		NSL("state",                   SLE_CONDVAR_X(DisasterVehicle, state,            SLE_UINT16,                  SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_DISASTER_VEH_STATE, 1))),

		NSL("sprite[0]",                     SLE_VAR(Vehicle, sprite_seq.seq[0].sprite, SLE_FILE_U16 | SLE_VAR_U32)),
		NSL("age",                       SLE_CONDVAR(Vehicle, age,                      SLE_FILE_U16 | SLE_VAR_I32,  SL_MIN_VERSION, SLV_31)),
		NSL("age",                       SLE_CONDVAR(Vehicle, age,                      SLE_INT32,                   SLV_31, SL_MAX_VERSION)),
		NSL("tick_counter",                  SLE_VAR(Vehicle, tick_counter,             SLE_UINT8)),

		NSL("image_override",            SLE_CONDVAR(DisasterVehicle, image_override,            SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SLV_191)),
		NSL("image_override",            SLE_CONDVAR(DisasterVehicle, image_override,            SLE_UINT32,                 SLV_191, SL_MAX_VERSION)),
		NSL("big_ufo_destroyer_target",  SLE_CONDVAR(DisasterVehicle, big_ufo_destroyer_target,  SLE_FILE_U16 | SLE_VAR_U32, SL_MIN_VERSION, SLV_191)),
		NSL("big_ufo_destroyer_target",  SLE_CONDVAR(DisasterVehicle, big_ufo_destroyer_target,  SLE_UINT32,                 SLV_191, SL_MAX_VERSION)),
		NSL("",                       SLE_CONDNULL_X(2,                                                                      SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_SPRINGPP))),
		NSL("",                       SLE_CONDNULL_X(2,                                                                      SL_MIN_VERSION, SL_MAX_VERSION, SlXvFeatureTest(XSLFTO_AND, XSLFI_CHILLPP))),
		NSL("flags",                     SLE_CONDVAR(DisasterVehicle, flags,                     SLE_UINT8,                  SLV_194, SL_MAX_VERSION)),

		NSL("",                         SLE_CONDNULL(16,                                                                     SLV_2, SLV_144)), // old reserved space
	};


	static const NamedSaveLoadTable _veh_descs[] = {
		_train_desc,
		_roadveh_desc,
		_ship_desc,
		_aircraft_desc,
		_special_desc,
		_disaster_desc,
		_common_veh_desc,
	};

	return _veh_descs[to_underlying(vt)];
}

static const NamedSaveLoad _table_vehicle_desc[] = {
	NSLT("type", SLE_WRITEBYTE(Vehicle, type)),
	NSL_STRUCT("train",    MakeSaveLoadStructHandlerFactory<VehicleTypeStructHandler, VehicleType::Train>()),
	NSL_STRUCT("roadveh",  MakeSaveLoadStructHandlerFactory<VehicleTypeStructHandler, VehicleType::Road>()),
	NSL_STRUCT("ship",     MakeSaveLoadStructHandlerFactory<VehicleTypeStructHandler, VehicleType::Ship>()),
	NSL_STRUCT("aircraft", MakeSaveLoadStructHandlerFactory<VehicleTypeStructHandler, VehicleType::Aircraft>()),
	NSL_STRUCT("effect",   MakeSaveLoadStructHandlerFactory<VehicleTypeStructHandler, VehicleType::Effect>()),
	NSL_STRUCT("disaster", MakeSaveLoadStructHandlerFactory<VehicleTypeStructHandler, VehicleType::Disaster>()),
};

/** Will be called when the vehicles need to be saved. */
static void Save_VEHS()
{
	/* The legacy aircraft position is not stored by the new aircraft controller. */
	_pos = LEGACY_AIRCRAFT_POS_NONE;

	SaveLoadTableData slt = SlTableHeader(_table_vehicle_desc);

	/* Write the vehicles */
	for (Vehicle *v : Vehicle::Iterate()) {
		if (v->type == VehicleType::Road) {
			_path_td.clear();
			_path_tile.clear();
			_path_level.clear();
			_path_layout_ctr = 0;

			RoadVehicle *rv = RoadVehicle::From(v);
			if (rv->cached_path != nullptr && !rv->cached_path->empty()) {
				uint idx = rv->cached_path->start;
				for (uint i = 0; i < rv->cached_path->size(); i++) {
					_path_td.push_back(rv->cached_path->td[idx]);
					_path_tile.push_back(rv->cached_path->tile[idx]);
					_path_level.push_back(rv->cached_path->level[idx]);
					idx = (idx + 1) & RV_PATH_CACHE_SEGMENT_MASK;
				}
				_path_layout_ctr = rv->cached_path->layout_ctr;
			}
		}
		SlSetArrayIndex(v->index);
		SlObjectSaveFiltered(v, slt);
	}
}

/** Will be called when vehicles need to be loaded. */
void Load_VEHS()
{
	_cargo_count = 0;

	/* Assume the savegame uses the new aircraft controller until a legacy aircraft position is read. */
	_pos = LEGACY_AIRCRAFT_POS_NONE;

	_cpp_packets.clear();
	_veh_cpp_packets.clear();

	_path_td.clear();
	_path_tile.clear();
	_path_level.clear();
	_path_layout_ctr = 0;

	_old_timetable_start_subticks = 0;
	_old_timetable_start_subticks_map.clear();

	SaveLoadTableData slt;
	VehicleTypeIndexArray<std::vector<SaveLoad>, VehicleType::End> non_table_descs;

	const bool is_table = SlIsTableChunk();
	if (is_table) {
		slt = SlTableHeaderOrRiff(_table_vehicle_desc);
	} else {
		for (VehicleType vt = VehicleType::Begin; vt < VehicleType::End; vt++) {
			non_table_descs[vt] = SlFilterNamedSaveLoadTable(GetVehicleDescription(vt));
		}
	}

	int idx;
	while ((idx = SlIterateArray()) != -1) {
		_old_order_item_ref = 0;

		Vehicle *v;
		VehicleType vtype = (VehicleType)SlReadByte();
		VehicleID index = static_cast<VehicleID>(idx);

		switch (vtype) {
			case VehicleType::Train:    v = Train::CreateAtIndex(index);           break;
			case VehicleType::Road:     v = RoadVehicle::CreateAtIndex(index);     break;
			case VehicleType::Ship:     v = Ship::CreateAtIndex(index);            break;
			case VehicleType::Aircraft: v = Aircraft::CreateAtIndex(index);        break;
			case VehicleType::Effect:   v = EffectVehicle::CreateAtIndex(index);   break;
			case VehicleType::Disaster: v = DisasterVehicle::CreateAtIndex(index); break;
			case VehicleType::Invalid: // Savegame shouldn't contain invalid vehicles
			default: SlErrorCorrupt("Invalid vehicle type");
		}

		SlObjectLoadFiltered(v, is_table ? slt : non_table_descs[vtype]);

		if (_cargo_count != 0 && IsCompanyBuildableVehicleType(v) && CargoPacket::CanAllocateItem()) {
			/* Don't construct the packet with station here, because that'll fail with old savegames */
			CargoPacket *cp = CargoPacket::Create(_cargo_count, _cargo_periods, StationID(_cargo_source), TileIndex{_cargo_source_xy}, _cargo_feeder_share);
			v->cargo.Append(cp);
		}

		/* Old savegames used 'last_station_visited = 0xFF' */
		if (IsSavegameVersionBefore(SLV_5) && v->last_station_visited == 0xFF) {
			v->last_station_visited = StationID::Invalid();
		}

		if (IsSavegameVersionBefore(SLV_182) && !SlXvIsFeaturePresent(XSLFI_CHILLPP)) v->last_loading_station = StationID::Invalid();

		if (IsSavegameVersionBefore(SLV_5)) {
			/* Convert the current_order.type (which is a mix of type and flags, because
			 *  in those versions, they both were 4 bits big) to type and flags */
			v->current_order.flags = GB(v->current_order.type, 4, 4);
			v->current_order.type &= 0x0F;
		}

		if (!IsSavegameVersionBefore(SLV_5) && SlXvIsFeatureMissing(XSLFI_ORDER_DECOUPLE)) {
			/* Savegames from before the order type field was widened use the old bit layout. */
			v->current_order.ConvertLegacyTypeLayout();
		}

		/* Advanced vehicle lists got added */
		if (IsSavegameVersionBefore(SLV_60)) v->group_id = DEFAULT_GROUP;

		/* Handle pre-OrderList orders */
		if (IsSavegameVersionBefore(SLV_105) && _old_order_item_ref != 0) RegisterVehicleOldOrderRef(index, OrderID(_old_order_item_ref - 1)); // -1 to go from saveload ref to index

		if (SlXvIsFeaturePresent(XSLFI_CHILLPP)) {
			_veh_cpp_packets[index] = std::move(_cpp_packets);
			_cpp_packets.clear();
		}

		if (SlXvIsFeaturePresent(XSLFI_AUTO_TIMETABLE, 1, 4)) {
			v->vehicle_flags.Set(VehicleFlag::SeparationActive, _old_ahead_separation);
		}

		if (SlXvIsFeaturePresent(XSLFI_TIMETABLES_START_TICKS, 2, 2) && v->timetable_start != 0 && _old_timetable_start_subticks != 0) {
			_old_timetable_start_subticks_map[v->index] = _old_timetable_start_subticks;
		}

		if (vtype == VehicleType::Road && !_path_td.empty() && _path_td.size() <= RV_PATH_CACHE_SEGMENTS && _path_td.size() == _path_tile.size()) {
			RoadVehicle *rv = RoadVehicle::From(v);
			rv->cached_path.reset(new RoadVehPathCache());
			rv->cached_path->count = (uint8_t)_path_td.size();
			for (size_t i = 0; i < _path_td.size(); i++) {
				rv->cached_path->td[i] = _path_td[i];
				rv->cached_path->tile[i] = _path_tile[i];
				/* Without its levels a way through a tunnel is another one for a player who joins than for the others. Older games do not tell them. */
				rv->cached_path->level[i] = i < _path_level.size() ? _path_level[i] : INT16_MIN;
			}
			rv->cached_path->layout_ctr = _path_layout_ctr;
		}
	}
}

static void Ptrs_VEHS()
{
	SaveLoadTableData slt = SlPrepareNamedSaveLoadTableForPtrOrNull(_table_vehicle_desc);

	for (Vehicle *v : Vehicle::Iterate()) {
		if (SlXvIsFeaturePresent(XSLFI_CHILLPP)) _cpp_packets = std::move(_veh_cpp_packets[v->index]);
		SlObjectPtrOrNullFiltered(v, slt);
		if (SlXvIsFeaturePresent(XSLFI_CHILLPP)) _veh_cpp_packets[v->index] = std::move(_cpp_packets);
	}
}

void Load_VEOX()
{
	extern NamedSaveLoadTable GetOrderExtraInfoDescription();
	std::vector<SaveLoad> slt = SlFilterNamedSaveLoadTable(GetOrderExtraInfoDescription());

	/* load extended order info for vehicle current order */
	int index;
	while ((index = SlIterateArray()) != -1) {
		Vehicle *v = Vehicle::GetIfValid(index);
		assert(v != nullptr);
		v->current_order.AllocExtraInfo();
		SlObject(v->current_order.extra.get(), slt);
	}
}

const NamedSaveLoadTable GetVehicleSpeedRestrictionDescription()
{
	static const NamedSaveLoad _vehicle_speed_restriction_desc[] = {
		NSL("distance",   SLE_VAR(PendingSpeedRestrictionChange, distance,                 SLE_UINT16)),
		NSL("new_speed",  SLE_VAR(PendingSpeedRestrictionChange, new_speed,                SLE_UINT16)),
		NSL("prev_speed", SLE_VAR(PendingSpeedRestrictionChange, prev_speed,               SLE_UINT16)),
		NSL("flags",      SLE_VAR(PendingSpeedRestrictionChange, flags,                    SLE_UINT16)),
	};

	return _vehicle_speed_restriction_desc;
}

void Save_VESR()
{
	SaveLoadTableData slt = SlTableHeader(GetVehicleSpeedRestrictionDescription());

	for (auto &it : _pending_speed_restriction_change_map) {
		SlSetArrayIndex(it.first);
		PendingSpeedRestrictionChange *ptr = &(it.second);
		SlObjectSaveFiltered(ptr, slt);
	}
}

void Load_VESR()
{
	SaveLoadTableData slt = SlTableHeaderOrRiff(GetVehicleSpeedRestrictionDescription());

	int index;
	while ((index = SlIterateArray()) != -1) {
		auto iter = _pending_speed_restriction_change_map.insert({ static_cast<VehicleID>(index), {} });
		PendingSpeedRestrictionChange *ptr = &(iter->second);
		SlObjectLoadFiltered(ptr, slt);
	}
}

struct vehicle_venc {
	VehicleID id;
	VehicleCache vcache;
};

struct train_venc {
	VehicleID id;
	GroundVehicleCache gvcache;
	uint8_t cached_tflags;
	uint8_t cached_num_engines;
	uint16_t cached_centre_mass;
	uint16_t cached_braking_length;
	uint16_t cached_veh_weight;
	uint16_t cached_uncapped_decel;
	uint8_t cached_deceleration;
	uint8_t user_def_data;
	int16_t cached_curve_speed_mod;
	uint16_t cached_max_curve_speed;
};

struct roadvehicle_venc {
	VehicleID id;
	GroundVehicleCache gvcache;
};

struct aircraft_venc {
	VehicleID id;
	uint16_t cached_max_range;
};

static std::vector<vehicle_venc> _vehicle_vencs;
static std::vector<train_venc> _train_vencs;
static std::vector<roadvehicle_venc> _roadvehicle_vencs;
static std::vector<aircraft_venc> _aircraft_vencs;

void Save_VENC()
{
	assert(_sl_xv_feature_versions[XSLFI_VENC_CHUNK] != 0);

	if (!IsNetworkServerSave()) {
		SlSetLength(0);
		return;
	}

	SlAutolength([]() {
		VehicleTypeIndexArray<int> types{};
		int total = 0;
		for (Vehicle *v : Vehicle::Iterate()) {
			total++;
			if (v->type < VehicleType::CompanyEnd) types[v->type]++;
		}

		/* vehicle cache */
		SlWriteUint32(total);
		for (Vehicle *v : Vehicle::Iterate()) {
			SlWriteUint32(v->index);
			SlWriteUint16(v->vcache.cached_max_speed);
			SlWriteUint16(v->vcache.cached_cargo_age_period);
			SlWriteByte(v->vcache.cached_vis_effect);
			SlWriteByte(v->vcache.cached_veh_flags);
		}

		auto write_gv_cache = [&](const GroundVehicleCache &cache) {
			SlWriteUint32(cache.cached_weight);
			SlWriteUint32(cache.cached_slope_resistance);
			SlWriteUint32(cache.cached_max_te);
			SlWriteUint32(cache.cached_axle_resistance);
			SlWriteUint32(cache.cached_max_track_speed);
			SlWriteUint32(cache.cached_power);
			SlWriteUint32(cache.cached_air_drag);
			SlWriteUint16(cache.cached_total_length);
			SlWriteUint16(cache.first_engine);
			SlWriteByte(cache.cached_veh_length);
		};

		/* train */
		SlWriteUint32(types[VehicleType::Train]);
		for (Train *t : Train::Iterate()) {
			SlWriteUint32(t->index);
			write_gv_cache(t->gcache);
			SlWriteByte(t->tcache.cached_tflags);
			SlWriteByte(t->tcache.cached_num_engines);
			SlWriteUint16(t->tcache.cached_centre_mass);
			SlWriteUint16(t->tcache.cached_braking_length);
			SlWriteUint16(t->tcache.cached_veh_weight);
			SlWriteUint16(t->tcache.cached_uncapped_decel);
			SlWriteByte(t->tcache.cached_deceleration);
			SlWriteByte(t->tcache.user_def_data);
			SlWriteUint16((uint16_t)t->tcache.cached_curve_speed_mod);
			SlWriteUint16(t->tcache.cached_max_curve_speed);
			SlWriteUint16(t->gcache.last_speed);
		}

		/* road vehicle */
		SlWriteUint32(types[VehicleType::Road]);
		for (RoadVehicle *rv : RoadVehicle::Iterate()) {
			SlWriteUint32(rv->index);
			write_gv_cache(rv->gcache);
		}

		/* aircraft */
		SlWriteUint32(types[VehicleType::Aircraft]);
		for (Aircraft *a : Aircraft::Iterate()) {
			SlWriteUint32(a->index);
			SlWriteUint16(a->acache.cached_max_range);
		}
	});
}

void Load_VENC()
{
	if (SlGetFieldLength() == 0) return;

	if (!_networking || _network_server) {
		SlSkipBytes(SlGetFieldLength());
		return;
	}

	_vehicle_vencs.resize(SlReadUint32LengthField());
	for (vehicle_venc &venc : _vehicle_vencs) {
		venc.id = static_cast<VehicleID>(SlReadUint32());
		venc.vcache.cached_max_speed = SlReadUint16();
		venc.vcache.cached_cargo_age_period = SlReadUint16();
		venc.vcache.cached_vis_effect = SlReadByte();
		venc.vcache.cached_veh_flags = SlReadByte();
	}

	auto read_gv_cache = [&](GroundVehicleCache &cache) {
		cache.cached_weight = SlReadUint32();
		cache.cached_slope_resistance = SlReadUint32();
		cache.cached_max_te = SlReadUint32();
		cache.cached_axle_resistance = SlReadUint32();
		cache.cached_max_track_speed = SlReadUint32();
		cache.cached_power = SlReadUint32();
		cache.cached_air_drag = SlReadUint32();
		cache.cached_total_length = SlReadUint16();
		cache.first_engine = static_cast<EngineID>(SlReadUint16());
		cache.cached_veh_length = SlReadByte();
	};

	_train_vencs.resize(SlReadUint32LengthField());
	for (train_venc &venc : _train_vencs) {
		venc.id = static_cast<VehicleID>(SlReadUint32());
		read_gv_cache(venc.gvcache);
		venc.cached_tflags = SlReadByte();
		venc.cached_num_engines = SlReadByte();
		venc.cached_centre_mass = SlReadUint16();
		venc.cached_braking_length = SlReadUint16();
		venc.cached_veh_weight = SlReadUint16();
		venc.cached_uncapped_decel = SlReadUint16();
		venc.cached_deceleration = SlReadByte();
		venc.user_def_data = SlReadByte();
		venc.cached_curve_speed_mod = (int16_t)SlReadUint16();
		venc.cached_max_curve_speed = SlReadUint16();
		if (SlXvIsFeaturePresent(XSLFI_VENC_CHUNK, 2)) venc.gvcache.last_speed = SlReadUint16();
	}

	_roadvehicle_vencs.resize(SlReadUint32LengthField());
	for (roadvehicle_venc &venc : _roadvehicle_vencs) {
		venc.id = static_cast<VehicleID>(SlReadUint32());
		read_gv_cache(venc.gvcache);
	}

	_aircraft_vencs.resize(SlReadUint32LengthField());
	for (aircraft_venc &venc : _aircraft_vencs) {
		venc.id = static_cast<VehicleID>(SlReadUint32());
		venc.cached_max_range = SlReadUint16();
	}
}

void SlResetVENC()
{
	_vehicle_vencs.clear();
	_train_vencs.clear();
	_roadvehicle_vencs.clear();
	_aircraft_vencs.clear();
}

static void LogVehicleVENCMessage(const Vehicle *v, const char *var)
{
	format_buffer buffer;

	buffer.format("[load]: vehicle cache mismatch: {}", var);

	extern void WriteVehicleInfo(format_target &buffer, const Vehicle *u, const Vehicle *v, uint length);
	/* Walk the physical chain, not from Primary(): with p4's mid-chain
	 * primaries (dual-head dragging, reversed units) v may sit before its
	 * primary, so the forward walk from Primary() would fall off the chain
	 * end without ever reaching v. First() always covers v. */
	const Vehicle *first = v->First();
	uint length = 0;
	for (const Vehicle *u = first; u != nullptr && u != v; u = u->Next()) {
		length++;
	}
	if (first == nullptr) first = v;
	WriteVehicleInfo(buffer, v, first, length);
	debug_print(DebugLevelID::desync, 0, buffer);
	LogDesyncMsg(buffer.to_string());
}

template <typename T>
void CheckVehicleVENCProp(T &v_prop, T venc_prop, const Vehicle *v, const char *var)
{
	if (v_prop != venc_prop) {
		std::string data = fmt::format("{} [{:X} != {:X}]", var, v_prop, venc_prop);
		v_prop = venc_prop;
		LogVehicleVENCMessage(v, data.c_str());
	}
}

void SlProcessVENC()
{
	for (const vehicle_venc &venc : _vehicle_vencs) {
		Vehicle *v = Vehicle::GetIfValid(venc.id);
		if (v == nullptr) continue;
		CheckVehicleVENCProp(v->vcache.cached_max_speed, venc.vcache.cached_max_speed, v, "cached_max_speed");
		CheckVehicleVENCProp(v->vcache.cached_cargo_age_period, venc.vcache.cached_cargo_age_period, v, "cached_cargo_age_period");
		CheckVehicleVENCProp(v->vcache.cached_vis_effect, venc.vcache.cached_vis_effect, v, "cached_vis_effect");
		if (HasBit(v->vcache.cached_veh_flags ^ venc.vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT)) {
			AssignBit(v->vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT, HasBit(venc.vcache.cached_veh_flags, VCF_LAST_VISUAL_EFFECT));
			LogVehicleVENCMessage(v, "VCF_LAST_VISUAL_EFFECT");
		}
	}

	auto check_gv_cache = [&](GroundVehicleCache &v_gvcache, const GroundVehicleCache &venc_gvcache, const Vehicle *v) {
		CheckVehicleVENCProp(v_gvcache.cached_weight, venc_gvcache.cached_weight, v, "cached_weight");
		CheckVehicleVENCProp(v_gvcache.cached_slope_resistance, venc_gvcache.cached_slope_resistance, v, "cached_slope_resistance");
		CheckVehicleVENCProp(v_gvcache.cached_max_te, venc_gvcache.cached_max_te, v, "cached_max_te");
		CheckVehicleVENCProp(v_gvcache.cached_axle_resistance, venc_gvcache.cached_axle_resistance, v, "cached_axle_resistance");
		CheckVehicleVENCProp(v_gvcache.cached_max_track_speed, venc_gvcache.cached_max_track_speed, v, "cached_max_track_speed");
		CheckVehicleVENCProp(v_gvcache.cached_power, venc_gvcache.cached_power, v, "cached_power");
		CheckVehicleVENCProp(v_gvcache.cached_air_drag, venc_gvcache.cached_air_drag, v, "cached_air_drag");
		CheckVehicleVENCProp(v_gvcache.cached_total_length, venc_gvcache.cached_total_length, v, "cached_total_length");
		CheckVehicleVENCProp(v_gvcache.first_engine, venc_gvcache.first_engine, v, "first_engine");
		CheckVehicleVENCProp(v_gvcache.cached_veh_length, venc_gvcache.cached_veh_length, v, "cached_veh_length");
	};

	for (const train_venc &venc : _train_vencs) {
		Train *t = Train::GetIfValid(venc.id);
		if (t == nullptr) continue;
		check_gv_cache(t->gcache, venc.gvcache, t);
		/* Displayed speed is sampled independently of both movement steps.
		 * A joining client must start with the same sample as the server. */
		if (SlXvIsFeaturePresent(XSLFI_VENC_CHUNK, 2)) t->gcache.last_speed = venc.gvcache.last_speed;
		CheckVehicleVENCProp(t->tcache.cached_curve_speed_mod, venc.cached_curve_speed_mod, t, "cached_curve_speed_mod");
		CheckVehicleVENCProp(t->tcache.cached_tflags, (TrainCacheFlags)venc.cached_tflags, t, "cached_tflags");
		CheckVehicleVENCProp(t->tcache.cached_num_engines, venc.cached_num_engines, t, "cached_num_engines");
		CheckVehicleVENCProp(t->tcache.cached_centre_mass, venc.cached_centre_mass, t, "cached_centre_mass");
		CheckVehicleVENCProp(t->tcache.cached_braking_length, venc.cached_braking_length, t, "cached_braking_length");
		CheckVehicleVENCProp(t->tcache.cached_veh_weight, venc.cached_veh_weight, t, "cached_veh_weight");
		CheckVehicleVENCProp(t->tcache.cached_uncapped_decel, venc.cached_uncapped_decel, t, "cached_uncapped_decel");
		CheckVehicleVENCProp(t->tcache.cached_deceleration, venc.cached_deceleration, t, "cached_deceleration");
		CheckVehicleVENCProp(t->tcache.user_def_data, venc.user_def_data, t, "user_def_data");
		CheckVehicleVENCProp(t->tcache.cached_max_curve_speed, venc.cached_max_curve_speed, t, "cached_max_curve_speed");
	}

	for (const roadvehicle_venc &venc : _roadvehicle_vencs) {
		RoadVehicle *rv = RoadVehicle::GetIfValid(venc.id);
		if (rv == nullptr) continue;
		check_gv_cache(rv->gcache, venc.gvcache, rv);
	}

	for (const aircraft_venc &venc : _aircraft_vencs) {
		Aircraft *a = Aircraft::GetIfValid(venc.id);
		if (a == nullptr) continue;
		if (a->acache.cached_max_range != venc.cached_max_range) {
			a->acache.cached_max_range = venc.cached_max_range;
			a->acache.cached_max_range_sqr = (uint32_t)venc.cached_max_range * (uint32_t)venc.cached_max_range;
			LogVehicleVENCMessage(a, "cached_max_range");
		}
	}
}

static ChunkSaveLoadSpecialOpResult Special_VENC(uint32_t chunk_id, ChunkSaveLoadSpecialOp op)
{
	switch (op) {
		case CSLSO_SHOULD_SAVE_CHUNK:
			if (_sl_xv_feature_versions[XSLFI_VENC_CHUNK] == 0) return CSLSOR_DONT_SAVE_CHUNK;
			break;

		default:
			break;
	}
	return CSLSOR_NONE;
}

/** Persisted transient couple target/claim state of one train primary. */
struct CoupleClaimSave {
	VehicleID vehicle;
	VehicleID couple_target;
	VehicleID couple_claimant;
	uint32_t couple_claim_cost;
	uint8_t couple_body_hold;
	TraceRestrictSlotID wait_couple_acquired_slot = TraceRestrictSlotID::Invalid();
	VehicleID split_partner = VehicleID::Invalid();
	CoupleSlotWait wait{};
};

static std::vector<CoupleClaimSave> _couple_claims;

void SlResetCoupleClaims()
{
	_couple_claims.clear();
}

void Save_CPLM()
{
	assert(_sl_xv_feature_versions[XSLFI_COUPLE_CLAIM_STATE] != 0);

	SlAutolength([]() {
		std::vector<CoupleClaimSave> claims;
		for (Train *t : Train::Iterate()) {
			const CoupleSlotWait *wait = GetCoupleSlotWait(t->index);
			if (wait == nullptr && t->couple_target == VehicleID::Invalid() && t->couple_claimant == VehicleID::Invalid() && !t->couple_body_hold && t->wait_couple_acquired_slot == TraceRestrictSlotID::Invalid() && t->split_partner == VehicleID::Invalid()) continue;
			claims.push_back({t->index, t->couple_target, t->couple_claimant, t->couple_claim_cost, static_cast<uint8_t>(t->couple_body_hold ? 1 : 0), t->wait_couple_acquired_slot, t->split_partner, wait != nullptr ? *wait : CoupleSlotWait{}});
		}

		SlWriteUint32((uint32_t)claims.size());
		for (const CoupleClaimSave &cs : claims) {
			SlWriteUint32(cs.vehicle.base());
			SlWriteUint32(cs.couple_target.base());
			SlWriteUint32(cs.couple_claimant.base());
			SlWriteUint32(cs.couple_claim_cost);
			SlWriteByte(cs.couple_body_hold);
			SlWriteUint16(cs.wait_couple_acquired_slot.base());
			SlWriteUint32(cs.split_partner.base());
			if (SlXvIsFeaturePresent(XSLFI_COUPLE_CLAIM_STATE, 5)) {
				SlWriteUint16(cs.wait.slot.base());
				SlWriteUint16(cs.wait.checkpoint.base());
				SlWriteUint64(cs.wait.since);
			}
		}
	});
}

void Load_CPLM()
{
	_couple_claims.clear();
	if (SlGetFieldLength() == 0) return;

	uint32_t count = SlReadUint32();
	const bool wide_ids = SlXvIsFeaturePresent(XSLFI_COUPLE_CLAIM_STATE, 2);
	const bool has_wait_slot = SlXvIsFeaturePresent(XSLFI_COUPLE_CLAIM_STATE, 3);
	const bool has_split_partner = SlXvIsFeaturePresent(XSLFI_COUPLE_CLAIM_STATE, 4);
	const bool has_queue = SlXvIsFeaturePresent(XSLFI_COUPLE_CLAIM_STATE, 5);
	const uint32_t record_size = has_queue ? 35 : has_split_partner ? 23 : has_wait_slot ? 19 : wide_ids ? 17 : 13;
	if (count > VehicleID::End().base() || SlGetFieldLength() != 4ULL + uint64_t(count) * record_size) {
		SlErrorCorrupt("Invalid couple claim record count");
	}
	_couple_claims.resize(count);
	for (CoupleClaimSave &cs : _couple_claims) {
		cs.vehicle = static_cast<VehicleID>(SlReadUint32());
		if (wide_ids) {
			cs.couple_target = static_cast<VehicleID>(SlReadUint32());
			cs.couple_claimant = static_cast<VehicleID>(SlReadUint32());
		} else {
			/* Version 1 truncated both IDs, including the invalid sentinel. */
			const uint16_t target = SlReadUint16();
			const uint16_t claimant = SlReadUint16();
			cs.couple_target = target == UINT16_MAX ? VehicleID::Invalid() : VehicleID(target);
			cs.couple_claimant = claimant == UINT16_MAX ? VehicleID::Invalid() : VehicleID(claimant);
		}
		cs.couple_claim_cost = SlReadUint32();
		cs.couple_body_hold = SlReadByte() != 0;
		if (has_wait_slot) cs.wait_couple_acquired_slot = TraceRestrictSlotID{SlReadUint16()};
		if (has_split_partner) cs.split_partner = VehicleID{SlReadUint32()};
		if (has_queue) {
			cs.wait.slot = TraceRestrictSlotID{SlReadUint16()};
			cs.wait.checkpoint = StationID{SlReadUint16()};
			cs.wait.since = SlReadUint64();
		}
	}
}

void SlApplyCoupleClaims()
{
	for (const CoupleClaimSave &cs : _couple_claims) {
		Train *t = Train::GetIfValid(cs.vehicle);
		if (t == nullptr) continue;
		t->couple_target = cs.couple_target;
		t->couple_claimant = cs.couple_claimant;
		t->couple_claim_cost = cs.couple_claim_cost;
		t->couple_body_hold = cs.couple_body_hold != 0;
		t->wait_couple_acquired_slot = cs.wait_couple_acquired_slot;
		t->split_partner = cs.split_partner;
		if (cs.wait.slot != TraceRestrictSlotID::Invalid()) SetCoupleSlotWait(t->index, cs.wait);
	}
	for (const CoupleClaimSave &cs : _couple_claims) {
		if (cs.split_partner == VehicleID::Invalid()) continue;
		Train *t = Train::GetIfValid(cs.vehicle);
		const Train *other = Train::GetIfValid(cs.split_partner);
		if (t != nullptr && (other == nullptr || other == t || other->split_partner != t->index)) t->split_partner = VehicleID::Invalid();
	}
	if (SlXvIsFeatureMissing(XSLFI_COUPLE_CLAIM_STATE, 5)) RestoreLegacyCoupleSlotWaits();
	_couple_claims.clear();
}

static ChunkSaveLoadSpecialOpResult Special_CPLM(uint32_t chunk_id, ChunkSaveLoadSpecialOp op)
{
	switch (op) {
		case CSLSO_SHOULD_SAVE_CHUNK:
			if (_sl_xv_feature_versions[XSLFI_COUPLE_CLAIM_STATE] == 0) return CSLSOR_DONT_SAVE_CHUNK;
			break;

		default:
			break;
	}
	return CSLSOR_NONE;
}

void Save_CSFC()
{
	assert(_sl_xv_feature_versions[XSLFI_COUPLE_SEARCH_FAIL_CACHE] != 0);

	SlAutolength([]() {
		SlWriteUint32((uint32_t)_couple_search_last_fail.size());
		for (const auto &it : _couple_search_last_fail) {
			SlWriteUint32(it.first.base());
			SlWriteUint64(it.second);
		}
	});
}

void Load_CSFC()
{
	_couple_search_last_fail.clear();
	if (SlGetFieldLength() == 0) return;

	uint32_t count = SlReadUint32();
	for (uint32_t i = 0; i < count; i++) {
		VehicleID id = static_cast<VehicleID>(SlReadUint32());
		uint64_t tick = SlReadUint64();
		_couple_search_last_fail[id] = tick;
	}
}

static ChunkSaveLoadSpecialOpResult Special_CSFC(uint32_t chunk_id, ChunkSaveLoadSpecialOp op)
{
	switch (op) {
		case CSLSO_SHOULD_SAVE_CHUNK:
			if (_sl_xv_feature_versions[XSLFI_COUPLE_SEARCH_FAIL_CACHE] == 0) return CSLSOR_DONT_SAVE_CHUNK;
			break;

		default:
			break;
	}
	return CSLSOR_NONE;
}

void Load_VLKA()
{
	std::vector<SaveLoad> lookahead_desc = SlFilterNamedSaveLoadTable(GetVehicleLookAheadDescription());
	std::vector<SaveLoad> item_desc = SlFilterNamedSaveLoadTable(GetVehicleLookAheadItemDescription());
	std::vector<SaveLoad> curve_desc = SlFilterNamedSaveLoadTable(GetVehicleLookAheadCurveDescription());

	int index;
	while ((index = SlIterateArray()) != -1) {
		Train *t = Train::GetIfValid(index);
		assert(t != nullptr);
		t->lookahead.reset(new TrainReservationLookAhead());
		SlObjectLoadFiltered(t->lookahead.get(), lookahead_desc);
		uint32_t items = SlReadUint32();
		t->lookahead->items.resize(items);
		for (uint i = 0; i < items; i++) {
			SlObjectLoadFiltered(&t->lookahead->items[i], item_desc);
		}
		uint32_t curves = SlReadUint32();
		t->lookahead->curves.resize(curves);
		for (uint i = 0; i < curves; i++) {
			SlObjectLoadFiltered(&t->lookahead->curves[i], curve_desc);
		}
	}
}

void Load_VUBS()
{
	std::vector<SaveLoad> unbunch_desc = SlFilterNamedSaveLoadTable(GetVehicleUnbunchStateDescription());

	int index;
	while ((index = SlIterateArray()) != -1) {
		Vehicle *v = Vehicle::GetIfValid(index);
		assert(v != nullptr);
		v->unbunch_state.reset(new VehicleUnbunchState());
		SlObjectLoadFiltered(v->unbunch_state.get(), unbunch_desc);
	}
}

/**
 * Whether the loaded savegame stores the legacy aircraft position, i.e. predates the new aircraft controller.
 * @return true iff the savegame uses the legacy aircraft controller data.
 */
bool DidLoadLegacyAircraftData()
{
	return _pos != LEGACY_AIRCRAFT_POS_NONE;
}

static const ChunkHandler veh_chunk_handlers[] = {
	{ 'VEHS', Save_VEHS, Load_VEHS, Ptrs_VEHS, nullptr, ChunkType::SparseTable },
	{ 'VEOX', nullptr,   Load_VEOX, nullptr,   nullptr, ChunkType::ReadOnly },
	{ 'VESR', Save_VESR, Load_VESR, nullptr,   nullptr, ChunkType::SparseTable },
	{ 'VENC', Save_VENC, Load_VENC, nullptr,   nullptr, ChunkType::Riff,         Special_VENC },
	{ 'CPLM', Save_CPLM, Load_CPLM, nullptr,  nullptr, ChunkType::Riff,         Special_CPLM },
	{ 'CSFC', Save_CSFC, Load_CSFC, nullptr,  nullptr, ChunkType::Riff,         Special_CSFC },
	{ 'VLKA', nullptr,   Load_VLKA, nullptr,   nullptr, ChunkType::ReadOnly },
	{ 'VUBS', nullptr,   Load_VUBS, nullptr,   nullptr, ChunkType::ReadOnly },
};

extern const ChunkHandlerTable _veh_chunk_handlers(veh_chunk_handlers);
