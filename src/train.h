/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file train.h Base for the train class. */

#ifndef TRAIN_H
#define TRAIN_H

#include "core/enum_type.hpp"

#include "newgrf_engine.h"
#include "cargotype.h"
#include "rail.h"
#include "engine_base.h"
#include "rail_map.h"
#include "ground_vehicle.hpp"
#include "pbs.h"

struct Train;
bool IsTrainOnBuriedRail(const Train *part);
enum class ClientID : uint32_t;

/** Rail vehicle flags. */
enum class VehicleRailFlag : uint8_t {
	Reversing                 = 0,  ///< Train is slowing down to reverse.
	WaitingRestriction        = 1,  ///< Train is waiting due to a routing restriction, only valid when VehicleRailFlag::Stuck is also set.
	/* gap, was VRF_HAVE_SLOT */
	PoweredWagon              = 3,  ///< Wagon is powered.
	Flipped                   = 4,  ///< Reverse the visible direction of the vehicle.
	HasHitRoadVehicle         = 5,  ///< Train has hit road vehicle
	AllowedOnNormalRail       = 6,  ///< Electric train engine is allowed to run on normal rail.
	Reversed                  = 7,  ///< Used for vehicle var 0xFE bit 8 (toggled each time the train is reversed, accurate for first vehicle only).
	Stuck                     = 8,  ///< Train can't get a path reservation.
	LeavingStation            = 9,  ///< Train is just leaving a station.
	BreakdownBraking          = 10, ///< Train is braking because it is broken down.
	BreakdownPower            = 11, ///< Train in which the power of one (or more) of the engines is reduced because of a breakdown.
	BreakdownSpeed            = 12, ///< Train has a reduced maximum speed because of a breakdown.
	BreakdownStopped          = 13, ///< Train is stopped because of a breakdown.
	NeedRepair                = 14, ///< Train has a reduced maximum speed because of a critical breakdown.
	JustDecoupled             = 15, ///< Train has just decoupled, reversing is forbidden until it leaves the station.
	BeyondPlatformEnd         = 16,
	NotYetInPlatform          = 17,
	AdvanceInPlatform         = 18,
	ConsistBreakdown          = 19, ///< One or more vehicles in this consist have a breakdown of some sort (breakdown_ctr != 0).
	ConsistSpeedReduction     = 20, ///< One or more vehicles in this consist may be in a depot or on a bridge (may be false positive but not false negative).
	PendingSpeedRestriction   = 21, ///< This vehicle has one or more pending speed restriction changes.
	SpeedAdaptationExempt     = 22, ///< This vehicle is exempt from train speed adaptation.
	SameDirDecouplePending    = 23, ///< Trailing split part waits for the leading part to clear its platform before following.
	CoupleCheckReversePending = 24, ///< Wait for a selected early couple target only after a waypoint reversal completes.
	CoupleCheckReservationReleased = 25, ///< Forward reservation has already been released for an early couple checkpoint.
	CoupleDirectionChecked    = 26, ///< The current partner's direction has been checked after it was claimed.
	OnBuriedTrack             = 27, ///< This part is on layered rail, independent of its consist's route claim.
	ShelteredInBuriedDepot    = 28, ///< Hidden in a buried depot, even without an approach or departure claim.
	CoupleApproachBraking     = 29, ///< Brake on the protected approach after losing permission to make contact.
};
using VehicleRailFlags = EnumBitSet<VehicleRailFlag, uint32_t>;

static constexpr VehicleRailFlags VehicleRailFlagsIsBroken{VehicleRailFlag::BreakdownPower, VehicleRailFlag::BreakdownSpeed, VehicleRailFlag::BreakdownStopped}; ///< Bitmask of all flags that indicate a broken train (braking is not included)

/** Modes for ignoring signals. */
enum TrainForceProceeding : uint8_t {
	TFP_NONE   = 0,    ///< Normal operation.
	TFP_STUCK  = 1,    ///< Proceed till next signal, but ignore being stuck till then. This includes force leaving depots.
	TFP_SIGNAL = 2,    ///< Ignore next signal, after the signal ignore being stuck.
};

/** Flags for Train::ConsistChanged */
enum class ConsistChangeFlag : uint8_t {
	Length, ///< Allow vehicles to change length.
	Capacity, ///< Allow vehicles to change capacity.
	DepotDirection, ///< Normalise depot direction.
	CheckOnly, ///< Only check whether the changes are possible, do not apply them.
	Immutable, ///< Allow changes to immutable properties (e.g. parent properties).
	RecoverLegacyEmptyCapacity, ///< Load-only repair of a known empty articulated capacity permutation.
};
/** Bitset of the %ConsistChangeFlag elements. */
using ConsistChangeFlags = EnumBitSet<ConsistChangeFlag, uint8_t>;

static constexpr ConsistChangeFlags CCF_TRACK{}; ///< Valid changes while vehicle is driving, and possibly changing tracks.
static constexpr ConsistChangeFlags CCF_LOADUNLOAD{}; ///< Valid changes while vehicle is loading/unloading.
static constexpr ConsistChangeFlags CCF_AUTOREFIT{ConsistChangeFlag::Capacity}; ///< Valid changes for autorefitting in stations.
static constexpr ConsistChangeFlags CCF_REFIT{ConsistChangeFlag::Length, ConsistChangeFlag::Capacity}; ///< Valid changes for refitting in a depot.
static constexpr ConsistChangeFlags CCF_ARRANGE{ConsistChangeFlag::Length, ConsistChangeFlag::Capacity, ConsistChangeFlag::DepotDirection}; ///< Valid changes for arranging the consist in a depot.
static constexpr ConsistChangeFlags CCF_SAVELOAD{ConsistChangeFlag::Length}; ///< Valid changes when loading a savegame. (Everything that is not stored in the save.)
static constexpr ConsistChangeFlags CCF_ARRANGE_STATION{ConsistChangeFlag::Capacity}; ///< Valid changes for arranging the consist in a station.
static constexpr ConsistChangeFlags CCF_ARRANGE_CHECK{ConsistChangeFlag::Capacity, ConsistChangeFlag::CheckOnly}; ///< Check whether arranging the consist in a station would be possible.
static constexpr ConsistChangeFlags CCF_COUPLE{ConsistChangeFlag::Length, ConsistChangeFlag::Capacity}; ///< Valid changes when coupling/decoupling trains at a station.

enum RealisticBrakingConstants {
	RBC_BRAKE_FORCE_PER_LENGTH      = 2400,      ///< Additional force-based brake force per unit of train length
	RBC_BRAKE_POWER_PER_LENGTH      = 15000,     ///< Additional power-based brake force per unit of train length (excludes maglevs)
};

uint8_t FreightWagonMult(CargoType cargo);

void CheckTrainsLengths();

void FreeTrainTrackReservation(Train *consist, TileIndex origin = INVALID_TILE, Trackdir orig_td = INVALID_TRACKDIR);
bool TryClearUnsignalledRailTunnelBridgeReservation(TileIndex tile, const Train *leaving = nullptr);

/** Result flags for TryPathReserveWithResultFlags */
enum TryPathReserveResultFlags {
	TPRRF_NONE                  = 0,      ///< No flags
	TPRRF_RESERVATION_OK        = 0x01,   ///< Reservation OK
	TPRRF_REVERSE_AT_SIGNAL     = 0x02,   ///< Reverse at signal
};
DECLARE_ENUM_AS_BIT_SET(TryPathReserveResultFlags)

TryPathReserveResultFlags TryPathReserveWithResultFlags(Train *consist, bool mark_as_stuck = false, bool first_tile_okay = false);

inline bool TryPathReserve(Train *consist, bool mark_as_stuck = false, bool first_tile_okay = false)
{
	return TryPathReserveWithResultFlags(consist, mark_as_stuck, first_tile_okay) & TPRRF_RESERVATION_OK;
}

void DeleteVisibleTrain(Train *v);

void CheckBreakdownFlags(Train *v);
void GetTrainSpriteSize(EngineID engine, uint &width, uint &height, int &xoffs, int &yoffs, EngineImageType image_type);
bool TrainFitStation(const Train *v);
StationID GetTrainCouplingStation(const Train *v);
void TrainMoveToPosition(Train *v, int x, int y);
void TrainMoveToPosition(Train *v, int x, int y, Trackdir facing);
bool IsCoupleArrangementValid(Train *v_phys, Train *u_phys);
bool IsDecoupledPartBehindDeparture(const Train *consist, const Train *part);

/** First rule which rejects a train as a coupling candidate. */
enum class CoupleCandidateResult : uint8_t {
	Valid,
	NotCoupleOrder,
	NotWaiting,
	Claimed,
	Crashed,
	Stopped,
	Owner,
	Load,
	Cargo,
	UnitCount,
	Slot,
	SlotGroup,
	Group,
	Station,
	Platform,
	Slower,
	Faster,
	SpeedRange,
	ServiceNumber,
	Traction,
	WaitPartnerSlot,
	WaitPartnerSlotGroup,
	WaitPartnerGroup,
	WaitPartnerPower,
	WaitSplitPartner,
	WaitingCompany,
	Arrangement,
};

/** Read-only necessary-condition check before an otherwise unbounded couple route query. */
bool HasPotentialCoupleTarget(const Train *moving);

CoupleCandidateResult GetCoupleCandidateResult(const Train *moving, const Order &order,
		Train *waiting_first, TileIndex contact_tile, bool respect_claim = true, uint32_t claim_cost = 0);
uint GetCoupleSpeedPreferencePenalty(const Train *moving, const Train *waiting, const Order *criteria = nullptr);
Train *FindBestCoupleCheckpointTarget(Train *moving, const Order &couple);
Train *ValidateCoupleCandidate(const Train *moving, Train *waiting_first, TileIndex contact_tile,
		bool respect_claim = true, uint32_t claim_cost = 0, const Order *criteria = nullptr);
Train *ResolveCoupleTargetStation(const Train *moving, TileIndex tile, Trackdir td,
		bool respect_claim = true, uint32_t claim_cost = 0, const Order *criteria = nullptr, const Train *only_target = nullptr);
Train *ResolveCoupleTargetBuried(const Train *moving, TileIndex entrance, bool respect_claim = true,
		uint32_t claim_cost = 0, const Order *criteria = nullptr, const Train *only_target = nullptr);
Train *ResolveCoupleTargetBridge(const Train *moving, TileIndex tile, Trackdir td, bool respect_claim = true,
		uint32_t claim_cost = 0, const Order *criteria = nullptr, const Train *only_target = nullptr);
bool IsCoupleTargetBuried(const Train *moving);
void ClaimCoupleTarget(Train *moving, Train *carrier, uint32_t claim_cost);
const Train *GetCoupleClaimant(const Train *carrier);
Train *GetDecoupleVehicleForCount(Train *v, uint num_keep);

/** An order value and its actual physical split boundary (legacy order units). */
struct DecoupleCut {
	uint8_t num_keep;
	const Train *vehicle;
};
std::vector<DecoupleCut> GetDecoupleCuts(Train *v);

bool TrainOnCrossing(TileIndex tile);
void NormalizeTrainVehInDepot(const Train *u);

/** Flags for TrainCache::cached_tflags */
enum TrainCacheFlags : uint8_t {
	TCF_NONE              = 0,     ///< No flags
	TCF_TILT              = 0x01,  ///< Train can tilt; feature provides a bonus in curves.
	TCF_RL_BRAKING        = 0x02,  ///< Train realistic braking (movement physics) in effect for this vehicle
	TCF_SPD_RAILTYPE      = 0x04,  ///< Train speed varies depending on railtype
	TCF_MOVING_UNIT_START = 0x08,  ///< Start of an articulated unit in the movement direction
	TCF_NO_DRIVING_CAB    = 0x10,  ///< No driving cab at the leading end of the consist, restricted speed

	TCF_ACCEL_TYPE_MASK   = 0xC0,  ///< Acceleration type: 0 - 2 for corresponding value, 3 for mixed
};
DECLARE_ENUM_AS_BIT_SET(TrainCacheFlags)

/** Variables that are cached to improve performance and such */
struct TrainCache {
	/** Cached wagon override spritegroup. */
	const struct SpriteGroup *cached_override = nullptr;

	/* cached values, recalculated on load and each time a vehicle is added to/removed from the consist. */
	TrainCacheFlags cached_tflags{};     ///< train cached flags
	uint8_t cached_num_engines = 0;      ///< total number of engines, including rear ends of multiheaded engines
	uint16_t cached_centre_mass = 0;     ///< Cached position of the centre of mass, from the front
	uint16_t cached_braking_length = 0;  ///< Cached effective length used for deceleration force and power purposes
	uint16_t cached_veh_weight = 0;      ///< Cached individual vehicle weight
	uint16_t cached_uncapped_decel = 0;  ///< Uncapped cached deceleration for realistic braking lookahead purposes
	uint8_t cached_deceleration = 0;     ///< Cached deceleration for realistic braking lookahead purposes

	uint8_t user_def_data = 0;           ///< Cached property 0x25. Can be set by Callback 0x36.

	int16_t cached_curve_speed_mod = 0;  ///< curve speed modifier of the entire train
	uint16_t cached_max_curve_speed = 0; ///< max consist speed limited by curves

	bool operator==(const TrainCache &) const = default;

	uint8_t GetCachedAccelType() const { return this->cached_tflags >> 6; }
	void SetCachedAccelType(uint8_t type) { this->cached_tflags |= static_cast<TrainCacheFlags>(type << 6); }
};

/**
 * 'Train' is either a loco or a wagon.
 */
struct Train final : public GroundVehicle<Train, VehicleType::Train> {
	TrackBits track{}; ///< On which track the train currently is.
	VehicleRailFlags flags{};
	std::unique_ptr<TrainReservationLookAhead> lookahead{};
	uint16_t reverse_distance = 0;
	uint16_t speed_restriction = 0;
	uint16_t signal_speed_restriction = 0;
	uint16_t crash_anim_pos = 0; ///< Crash animation counter, also used for realistic braking train brake overheating
	TrainCache tcache{};

	/** Link between the two ends of a multiheaded engine. */
	Train *other_multiheaded_part = nullptr;

	std::vector<uint32_t> early_route; ///< Saved native multi-outlet route decision; never a PBS reservation.
	uint16_t early_route_area = UINT16_MAX; ///< Active detector context survives plan invalidation until actual tail-clear/cancellation.

	/* Coupling-approach state (persisted via XSLFI_COUPLE_CLAIM_STATE): the
	 * physical end vehicle of the consist we are approaching, resolved by the
	 * couple pathfinder. Must be persisted: clients joining while an approach
	 * is in flight otherwise run diverging target selection. Kept on the
	 * consist Primary; validated after load (AfterLoadValidateCoupleClaims). */
	VehicleID couple_target = VehicleID::Invalid();
	/* Couple-claim state (persisted via XSLFI_COUPLE_CLAIM_STATE): which
	 * approaching consist has claimed this (waiting) consist as its couple
	 * target. Only one moving train may home onto a waiting train; a
	 * challenger with a cheaper path takes the claim over. Kept on the
	 * consist Primary; validated after load (AfterLoadValidateCoupleClaims). */
	VehicleID couple_claimant = VehicleID::Invalid();
	VehicleID split_partner = VehicleID::Invalid(); ///< Reciprocal link between two physical vehicles from the same order-driven split (CPLM).
	void ClearSplitPartner();
	uint32_t couple_claim_cost = 0;
	/* Couple state (persisted via XSLFI_COUPLE_CLAIM_STATE): the waiting
	 * consist has released everything beyond its body once, so its partner
	 * can reserve up to the contact point with the regular reservation
	 * machinery. Kept on the consist Primary. */
	bool couple_body_hold = false;
		TraceRestrictSlotID wait_couple_acquired_slot = TraceRestrictSlotID::Invalid(); ///< Only a membership newly acquired by this waiting order; saved in CPLM.

		RailTypes railtypes{}; ///< On which rail types the train can run.
	RailTypes compatible_railtypes{}; ///< With which rail types the train is compatible.

	TrainForceProceeding force_proceed{}; ///< How the train should behave when it encounters next obstacle.
	uint8_t critical_breakdown_count = 0; ///< Counter for the number of critical breakdowns since last service

	/** Ticks waiting in front of a signal, ticks being stuck or a counter for forced proceeding through signals. */
	uint16_t wait_counter = 0;

	TileIndex fare_origin = INVALID_TILE, fare_last_tile = INVALID_TILE;
	uint32_t fare_tiles = 0; ///< Distance since the last scheduled station or waypoint.
	uint16_t tunnel_bridge_signal_num = 0;
	static constexpr uint8_t TBS_INVALID_DISTANCE = 0xFF;
	uint8_t tunnel_bridge_tile_ctr = 0;

	/**
	 * Which part of a decoupled train this vehicle belongs to.
	 * Only meaningful on the front engine of a train.
	 * 0 = not a decoupled part, 1 = first part (stays at the station), 2 = second part (the decoupled tail).
	 */
	uint8_t decouple_part = 0;

	/** Create new Train object. @copydoc GroundVehicle::GroundVehicle */
	Train(VehicleID index) : GroundVehicleBase(index) {}
	/** We want to 'destruct' the right class. */
	~Train() override { this->PreDestructor(); }

	friend struct GroundVehicle<Train, VehicleType::Train>; // GroundVehicle needs to use the acceleration functions defined at Train.

	void MarkDirty() override;
	void UpdateDeltaXY() override;
	ExpensesType GetExpenseType(bool income) const override { return income ? ExpensesType::TrainRevenue : ExpensesType::TrainRun; }
	void PlayLeaveStationSound(bool force = false) const override;
	bool IsPrimaryVehicle() const override { return this->IsFrontEngine() || this->IsFrontWagon(); }
	void GetImage(Direction direction, EngineImageType image_type, VehicleSpriteSeq *result) const override;
	int GetDisplaySpeed() const override { return this->gcache.last_speed; }
	int GetDisplayMaxSpeed() const override { return this->vcache.cached_max_speed; }
	RailType GetRunningRailType() const
	{
		if (this->track == TRACK_BIT_DEPOT || (this->vehstatus.Test(VehState::Hidden) && IsTrainOnBuriedRail(this))) return this->GetUndergroundRunningRailType();
		return GetRailTypeByTrackBit(this->tile, this->track);
	}
	DiagDirection GetDepotFacing() const;
	RailType GetUndergroundRunningRailType() const;

	uint16_t GetDisplayPower() const { return this->GetPower() + this->GetPoweredPartPower(); }
	Money GetRunningCost() const override;
	int GetCursorImageOffset() const;
	int GetDisplayImageWidth(Point *offset = nullptr) const;
	bool IsInDepot() const override { return this->track == TRACK_BIT_DEPOT; }
	bool Tick() override;
	void OnNewDay() override;
	void OnPeriodic() override;
	uint Crash(bool flooded = false) override;
	Money CalculateCurrentOverallValue() const;
	Trackdir GetVehicleTrackdir() const override;
	TileIndex GetCargoTile() const override;
	TileIndex GetOrderStationLocation(StationID station) override;
	ClosestDepot FindClosestDepot() const override;

	void ReserveTrackUnderConsist() const;
	static void ClearReferencesToRemovedPart(Train *head, const Train *removed);

	uint16_t GetCurveSpeedLimit() const;

	void ConsistChanged(ConsistChangeFlags allowed_changes);

	/**
	 * Copy the consist-level caches from this chain head to every other
	 * vehicle of the chain. Must be called whenever the head's copies are
	 * (re)computed outside ConsistChanged, or the per-vehicle copies go stale
	 * and diverge between network peers.
	 */
	void BroadcastConsistCaches();

	/**
	 * Check whether the consist changes described by #allowed_changes would be possible,
	 * without actually applying any of them. Used e.g. to verify a consist can be
	 * (re)arranged before coupling trains.
	 * @param allowed_changes Which changes are allowed; only #ConsistChangeFlag::Length and
	 *                        #ConsistChangeFlag::Capacity are considered.
	 * @return true if none of the not-allowed properties would change.
	 */
	bool CanConsistChange(ConsistChangeFlags allowed_changes) const;

	struct MaxSpeedInfo {
		int strict_max_speed;
		int advisory_max_speed;
	};

	int UpdateSpeed(MaxSpeedInfo max_speed_info);
	bool CanCoastOffCoupleTurnout() const;

	void UpdateAcceleration();

	bool ConsistNeedsRepair() const;
	/** Whether any part of this consist triggers the depot/bridge speed reduction. */
	bool ConsistNeedsSpeedReduction() const;
	/** Refresh the ConsistSpeedReduction flag on this consist's primary. */
	void RefreshConsistSpeedReductionFlag();

private:
	MaxSpeedInfo GetCurrentMaxSpeedInfoInternal(bool update_state) const;

public:
	MaxSpeedInfo GetCurrentMaxSpeedInfo() const
	{
		return this->GetCurrentMaxSpeedInfoInternal(false);
	}

	MaxSpeedInfo GetCurrentMaxSpeedInfoAndUpdate()
	{
		return this->GetCurrentMaxSpeedInfoInternal(true);
	}

	int GetCurrentMaxSpeed() const override;

	uint8_t GetZPosCacheUpdateInterval() const
	{
		return Clamp<uint16_t>(std::min<uint16_t>(this->gcache.cached_total_length / 4, this->tcache.cached_centre_mass / 2), 2, 32);
	}

	uint32_t CalculateOverallZPos() const;

	bool UsingRealisticBraking() const { return this->tcache.cached_tflags & TCF_RL_BRAKING; }

	/**
	 * Get the next real (non-articulated part and non rear part of dualheaded engine) vehicle in the consist.
	 * @return Next vehicle in the consist.
	 */
	inline Train *GetNextUnit() const
	{
		if (this->HasUnitMain() && !this->IsMultiheaded()) {
			Vehicle *v = this->GetNextVehicle();
			return v != nullptr ? Train::From(v) : nullptr;
		}

		if (this->IsArticulatedPart()) {
			/* Defensive fallback for an unresolved articulated group: never
			 * return a vehicle from the same unit. */
			const Train *run_start = this;
			const Train *run_end = this;
			while (run_start->Previous() != nullptr && run_start->Previous()->IsArticulatedPart()) {
				run_start = Train::From(run_start->Previous());
			}
			while (run_end->Next() != nullptr && run_end->Next()->IsArticulatedPart()) {
				run_end = Train::From(run_end->Next());
			}
			uint32_t run_size = 0;
			for (const Train *p = run_start; ; p = p->Next()) {
				run_size++;
				if (p == run_end) break;
			}
			Train *after = run_end->Next() != nullptr ? Train::From(run_end->Next()) : nullptr;
			if (after != nullptr && !after->IsArticulatedPart()) {
				const uint32_t cid = after->index.base();
				bool id_matches = true;
				for (const Train *p = run_start; ; p = p->Next()) {
					const uint32_t pid = p->index.base();
					if (pid <= cid || pid - cid > run_size) {
						id_matches = false;
						break;
					}
					if (p == run_end) break;
				}
				/* A part-first unit stores its base after the parts. */
				if (id_matches) after = after->Next() != nullptr ? Train::From(after->Next()) : nullptr;
			}
			if (after != nullptr && after->IsRearDualheaded()) after = after->GetNextVehicle();
			return after;
		}

		Train *v = this->GetNextVehicle();
		if (v != nullptr && v->IsRearDualheaded()) v = v->GetNextVehicle();

		return v;
	}

	/**
	 * Get the previous real (non-articulated part and non rear part of dualheaded engine) vehicle in the consist.
	 * @return Previous vehicle in the consist.
	 */
	inline Train *GetPrevUnit()
	{
		if (this->HasUnitMain() && !this->IsMultiheaded()) {
			Vehicle *v = this->GetPrevVehicle();
			return v != nullptr ? Train::From(v) : nullptr;
		}

		Train *v = this->GetPrevVehicle();
		if (v != nullptr && v->IsRearDualheaded()) v = v->GetPrevVehicle();

		return v;
	}

	/** Get the last real (non-articulated part and non rear part of dualheaded engine) vehicle in the consist.
	 * @return The last vehicle in a chain
	 */
	inline Train *GetLastUnit()
	{
		Train *tmp = this;
		while (tmp->GetNextUnit() != nullptr) {
			tmp = tmp->GetNextUnit();
		}
		return tmp;
	}

	/** Is this vehicle the start of a unit, in the moving direction. */
	inline bool IsMovingUnitStart() const
	{
		return this->tcache.cached_tflags & TCF_MOVING_UNIT_START;
	}

	/**
	 * Calculate the offset from this vehicle's center to the following center taking the vehicle lengths into account.
	 * @return Offset from center to center.
	 */
	int CalcNextVehicleOffset() const
	{
		/* For vehicles with odd lengths the part before the center will be one unit
		 * longer than the part after the center. This means we have to round up the
		 * length of the next vehicle but may not round the length of the current
		 * vehicle. */
		uint8_t rounding = this->IsDrivingBackwards() ? 1 : 0;
		return (this->gcache.cached_veh_length + rounding) / 2 + (this->GetMovingNext() != nullptr ? this->GetMovingNext()->gcache.cached_veh_length + 1 - rounding : 0) / 2;
	}

	const Train *GetStationLoadingVehicle() const
	{
		const Train *v = this->GetMovingFront();
		while (v != nullptr && v->flags.Test(VehicleRailFlag::BeyondPlatformEnd)) v = v->GetMovingNext();
		return v;
	}

	Train *GetStationLoadingVehicle()
	{
		return const_cast<Train *>(const_cast<const Train *>(this)->GetStationLoadingVehicle());
	}

	uint16_t GetCargoWeight(uint cargo_amount) const
	{
		if (cargo_amount > 0) {
			CargoSpec::Get(this->cargo_type)->WeightOfNUnitsInTrain(cargo_amount);
			return (CargoSpec::Get(this->cargo_type)->weight * cargo_amount * FreightWagonMult(this->cargo_type)) / 16;
		} else {
			return 0;
		}
	}

	/**
	 * Allows to know the weight value that this vehicle will use (excluding cargo).
	 * @return Weight value from the engine in tonnes.
	 */
	uint16_t GetWeightWithoutCargo() const
	{
		uint16_t weight = 0;

		/* Vehicle weight is not added for articulated parts. */
		if (!this->IsArticulatedPart()) {
			weight += GetVehicleProperty(this, PROP_TRAIN_WEIGHT, RailVehInfo(this->engine_type)->weight);
		}

		/* Powered wagons have extra weight added. */
		if (this->flags.Test(VehicleRailFlag::PoweredWagon)) {
			weight += RailVehInfo(this->gcache.first_engine)->pow_wag_weight;
		}

		return weight;
	}

	/**
	 * Allows to know the weight value that this vehicle will use (cargo only).
	 * @return Weight value from the engine in tonnes.
	 */
	uint16_t GetCargoWeight() const
	{
		return this->GetCargoWeight(this->cargo.StoredCount());
	}

	VehicleAccelerationModel GetAccelerationTypeFromTrack() const;

	/**
	 * Allows to know the acceleration type of a vehicle.
	 * @return Acceleration type of the vehicle.
	 */
	inline VehicleAccelerationModel GetAccelerationType() const
	{
		uint8_t accel_type = this->tcache.GetCachedAccelType();
		if (accel_type == 3) return this->GetAccelerationTypeFromTrack();
		return static_cast<VehicleAccelerationModel>(accel_type);
	}

	inline RailTypes GetIndirectCompatibleRailTypes() const
	{
		/* Use first railtype, indirect_compatible_railtypes also includes indirection via engine railtypes. */
		return GetRailTypeInfo(*this->railtypes.begin())->indirect_compatible_railtypes;
	}

protected: // These functions should not be called outside acceleration code.
	/**
	 * Gets the speed a broken down train (low speed breakdown) is limited to.
	 * @note This value is not cached, because changing cached_max_speed would have unwanted consequences (e.g. in the GUI).
	 * @param v The front engine of the vehicle.
	 * @return The speed the train is limited to.
	 */
	inline uint16_t GetBreakdownSpeed() const
	{
		assert(this->IsPrimaryVehicle());
		uint16_t speed = UINT16_MAX;

		for (const Train *w = this->First(); w != nullptr; w = w->Next()) {
			if (w->breakdown_ctr == 1 && w->breakdown_type == BREAKDOWN_LOW_SPEED) {
				speed = std::min<uint16_t>(speed, w->breakdown_severity);
			}
		}
		return speed;
	}

	/**
	 * Allows to know the power value that this vehicle will use.
	 * @return Power value from the engine in HP, or zero if the vehicle is not powered.
	 */
	inline uint16_t GetPower() const
	{
		/* Power is not added for articulated parts */
		if (!this->IsArticulatedPart() && (this->IsVirtual() || HasPowerOnRail(this->railtypes, this->GetRunningRailType()))) {
			uint16_t power = GetVehicleProperty(this, PROP_TRAIN_POWER, RailVehInfo(this->engine_type)->power);
			/* Halve power for multiheaded parts */
			if (this->IsMultiheaded()) power /= 2;
			return power;
		}

		return 0;
	}

	/**
	 * Returns a value if this articulated part is powered.
	 * @return Power value from the articulated part in HP, or zero if it is not powered.
	 */
	inline uint16_t GetPoweredPartPower() const
	{
		/* For powered wagons the engine defines the type of engine (i.e. railtype) */
		if (this->flags.Test(VehicleRailFlag::PoweredWagon) && (this->IsVirtual() || HasPowerOnRail(this->railtypes, this->GetRunningRailType()))) {
			return RailVehInfo(this->gcache.first_engine)->pow_wag_power;
		}

		return 0;
	}

	/**
	 * Allows to know the weight value that this vehicle will use.
	 * @return Weight value from the engine in tonnes.
	 */
	inline uint16_t GetWeight() const
	{
		return this->GetWeightWithoutCargo() + this->GetCargoWeight();
	}

	/**
	 * Calculates the weight value that this vehicle will have when fully loaded with its current cargo.
	 * @return Weight value in tonnes.
	 */
	uint16_t GetMaxWeight() const override;

	/**
	 * Allows to know the tractive effort value that this vehicle will use.
	 * @return Tractive effort value from the engine.
	 */
	inline uint8_t GetTractiveEffort() const
	{
		return GetVehicleProperty(this, PROP_TRAIN_TRACTIVE_EFFORT, RailVehInfo(this->engine_type)->tractive_effort);
	}

	/**
	 * Gets the area used for calculating air drag.
	 * @return Area of the engine in m^2.
	 */
	inline uint8_t GetAirDragArea() const
	{
		/* Air drag is higher in tunnels due to the limited cross-section. */
		return (this->track & TRACK_BIT_WORMHOLE && this->vehstatus.Test(VehState::Hidden)) ? 28 : 14;
	}

	/**
	 * Gets the air drag coefficient of this vehicle.
	 * @return Air drag value from the engine.
	 */
	inline uint8_t GetAirDrag() const
	{
		return RailVehInfo(this->engine_type)->air_drag;
	}

	/**
	 * Checks the current acceleration status of this vehicle.
	 * @return Acceleration status.
	 */
	inline AccelStatus GetAccelerationStatus() const
	{
		return (this->vehstatus.Test(VehState::Stopped) || this->flags.Any({VehicleRailFlag::Reversing, VehicleRailFlag::Stuck, VehicleRailFlag::BreakdownBraking, VehicleRailFlag::CoupleApproachBraking})) ? AS_BRAKE : AS_ACCEL;
	}

	/**
	 * Calculates the current speed of this vehicle.
	 * @return Current speed in km/h-ish.
	 */
	inline uint16_t GetCurrentSpeed() const
	{
		return this->cur_speed;
	}

	/**
	 * Returns the rolling friction coefficient of this vehicle.
	 * @return Rolling friction coefficient in [1e-4].
	 */
	inline uint32_t GetRollingFriction() const
	{
		/* Rolling friction for steel on steel is between 0.1% and 0.2%.
		 * The friction coefficient increases with speed in a way that
		 * it doubles at 512 km/h, triples at 1024 km/h and so on. */
		return 15 * (512 + this->GetCurrentSpeed()) / 512;
	}

	/**
	 * Gets the maximum speed allowed by the track for this vehicle.
	 * @return Maximum speed allowed.
	 */
	inline uint16_t GetMaxTrackSpeed() const
	{
		return GetRailTypeInfo(this->GetRunningRailType())->max_speed;
	}

	/**
	 * Returns the curve speed modifier of this vehicle.
	 * @return Current curve speed modifier, in fixed-point binary representation with 8 fractional bits.
	 */
	inline int16_t GetCurveSpeedModifier() const
	{
		return GetVehicleProperty(this, PROP_TRAIN_CURVE_SPEED_MOD, RailVehInfo(this->engine_type)->curve_speed_mod, true);
	}

	/**
	 * Checks if the vehicle is at a tile that can be sloped.
	 * @return True if the tile can be sloped.
	 */
	inline bool TileMayHaveSlopedTrack() const
	{
		/* Any track that isn't TRACK_BIT_X or TRACK_BIT_Y cannot be sloped. */
		return this->track == TRACK_BIT_X || this->track == TRACK_BIT_Y;
	}

	/**
	 * Trains can always use the faster algorithm because they
	 * have always the same direction as the track under them.
	 * @return false
	 */
	inline bool HasToUseGetSlopePixelZ()
	{
		return false;
	}

private:
	void UpdateTrainSpeedAdaptationLimitInternal(uint16_t speed);

public:
	/** RoRo: weight of this single vehicle including its cargo, for the carriage-by-carriage loading of carriers. */
	inline uint16_t GetSelfWeight() const
	{
		return this->GetWeight();
	}

	/** RoRo: weight of this single vehicle when fully loaded with its current cargo, for the carriage-by-carriage loading of carriers. */
	inline uint16_t GetSelfMaxWeight() const
	{
		return this->GetMaxWeight();
	}

	inline void UpdateTrainSpeedAdaptationLimit(uint16_t speed)
	{
		if (speed != this->signal_speed_restriction) this->UpdateTrainSpeedAdaptationLimitInternal(speed);
	}

	bool StopFoundAtVehiclePosition() const;

	bool CanLeadTrain() const;
	bool NeedsCabFlip() const;
	bool PreserveFacingOnCoupleReverse() const;

	/**
	 * Resolve this vehicle to the first chain member of its multi-part unit.
	 *
	 * Membership comes from unit_main, not from the articulated flag. A reversed
	 * unit stores its base behind its articulated parts, so the run of art == 1
	 * vehicles does not line up with the unit any more: the base sits after the
	 * parts and IsArticulatedPart() therefore reports a unit boundary in the middle
	 * of the unit. unit_main identifies the unit exactly, and its members are always
	 * contiguous in the chain.
	 * @return First chain member of this unit.
	 */
	inline Train *GetUnitChainFront()
	{
		/* Compare GetUnitMain() rather than HasUnitMain(): the base of a unit
		 * may have a null unit_main (GetUnitMain() then returns itself), and
		 * ordinary single wagons have none at all. Requiring HasUnitMain()
		 * would stop at such a base and leave part of the unit outside the
		 * range; the IsArticulatedPart() fallback would swallow the trailing
		 * parts of a base-first unit in front of a plain wagon. */
		/* Dual-headed halves are not articulated parts of one unit; both halves
		 * carry the same unit_main, but vanilla treats each as a single vehicle.
		 * Folding them together would move both when only one half is dragged
		 * and would close every insertion point between the halves. */
		if (this->IsMultiheaded()) {
			Train *first = this;
			while (first->Previous() != nullptr && first->Previous()->IsArticulatedPart()) first = Train::From(first->Previous());
			return first;
		}
		const Vehicle *main = this->GetUnitMain();
		Train *first = this;
		while (first->Previous() != nullptr && first->Previous()->GetUnitMain() == main) {
			first = Train::From(first->Previous());
		}
		return first;
	}

	/** Const overload of GetUnitChainFront(). */
	inline const Train *GetUnitChainFront() const
	{
		return const_cast<Train *>(this)->GetUnitChainFront();
	}

	/**
	 * Resolve this vehicle to the last chain member of its multi-part unit.
	 * @return Last chain member of this unit.
	 */
	inline Train *GetUnitChainLast()
	{
		/* Dual-headed halves keep vanilla one-part semantics here too. */
		if (this->IsMultiheaded()) {
			Train *last = this;
			while (last->Next() != nullptr && last->Next()->IsArticulatedPart()) last = Train::From(last->Next());
			return last;
		}
		const Vehicle *main = this->GetUnitMain();
		Train *last = this;
		while (last->Next() != nullptr && last->Next()->GetUnitMain() == main) {
			last = Train::From(last->Next());
		}
		return last;
	}

	/** Const overload of GetUnitChainLast(). */
	inline const Train *GetUnitChainLast() const
	{
		return const_cast<Train *>(this)->GetUnitChainLast();
	}

	/**
	 * Set the movement direction of this vehicle chain.
	 * @param d The direction to move.
	 */
	inline void SetMovingDirection(Direction d) { this->direction = this->IsDrivingBackwards() ? ReverseDir(d) : d; }
};

struct TrainDecelerationStats {
	int deceleration_x2;
	int uncapped_deceleration_x2;
	int z_pos;
	const Train *t;

	TrainDecelerationStats(const Train *t, int z_pos);
};

Train *BuildVirtualRailVehicle(EngineID, StringID &error, ClientID user, bool no_consist_change);

int GetTileMarginInFrontOfTrain(const Train *v, int x_pos, int y_pos);

inline int GetTileMarginInFrontOfTrain(const Train *v)
{
	return GetTileMarginInFrontOfTrain(v, v->x_pos, v->y_pos);
}

int GetTrainStopLocation(StationID station_id, TileIndex tile, Train *moving_front, bool update_train_state, int *station_ahead, int *station_length, Trackdir td = INVALID_TRACKDIR);
int GetTrainStraightTrackOffset(Direction dir, int x_pos, int y_pos);

int GetTrainRealisticAccelerationAtSpeed(const int speed, const int mass, const uint32_t cached_power, const uint32_t max_te, const uint32_t air_drag, const RailTypes railtypes);
int GetTrainEstimatedMaxAchievableSpeed(const Train *train, int mass, const int speed_cap);
int64_t GetTrainPowerToWeightRatio(const Train *train, int mass);
int64_t GetTrainMaxTractiveEffortToWeightRatio(const Train *train, int mass);

bool HandleRailWaypointEntry(Train *consist, StationID station, uint clearance = 0);

#endif /* TRAIN_H */
