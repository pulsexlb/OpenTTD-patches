/* SPDX-License-Identifier: GPL-2.0-or-later */
/** @file extraplanar_rail.cpp Shared extraplanar rail primitives and backend dispatch. */

#include "stdafx.h"
#include "extraplanar_rail.h"

#include <algorithm>
#include <cmath>
#include "company_func.h"
#include "direction_func.h"
#include "extraplanar_infra.h"
#include "infrastructure_func.h"
#include "rail.h"
#include "rail_map.h"
#include "tile_map.h"
#include "track_func.h"
#include "train.h"
#include "tunnel_map.h"
#include "tunnelbridge_map.h"
#include "underground_rail.h"
#include "underground_reservation.h"

#include "safeguards.h"

bool ExtraplanarRouteStep::MatchesPosition(TileIndex physical_tile, int pixel_z) const
{
	const auto [low, high] = std::minmax(this->entry_level, this->exit_level);
	return this->tile == physical_tile && pixel_z >= low * int(TILE_HEIGHT) && pixel_z <= high * int(TILE_HEIGHT);
}

bool ExtraplanarRouteStep::Continues(const ExtraplanarRouteStep &previous) const
{
	const auto exit = TrackdirToExitdir(previous.direction);
	return this->entry_level == previous.exit_level && DistanceManhattan(previous.tile, this->tile) == 1 &&
			TileAddByDiagDir(previous.tile, exit) == this->tile && (DiagdirReachesTrackdirs(exit) & TrackdirToTrackdirBits(this->direction));
}

/** Compare directed route pieces using native PBS overlap rules on the same height. */
bool ExtraplanarRouteStep::ConflictsWith(const ExtraplanarRouteStep &other) const
{
	if (this->tile != other.tile) return false;
	const auto [low, high] = std::minmax(this->entry_level, this->exit_level);
	const auto [other_low, other_high] = std::minmax(other.entry_level, other.exit_level);
	if (high < other_low || other_high < low) return false;
	return TrackOverlapsTracks(TrackToTrackBits(TrackdirToTrack(this->direction)), TrackdirToTrack(other.direction));
}

ExtraplanarRailPiece *FindExtraplanarRailPiece(int level, TileIndex tile)
{
	auto it = FindBuriedTile(level, tile);
	return it == _buried_tracks.end() ? nullptr : &it->second;
}

const ExtraplanarRailPiece *FindExtraplanarRailPieceConst(int level, TileIndex tile)
{
	return FindExtraplanarRailPiece(level, tile);
}

const ExtraplanarRailPiece *FindExtraplanarRailPiece(const ExtraplanarRouteStep &step)
{
	if (const auto *rail = FindExtraplanarRailPieceConst(std::min(step.entry_level, step.exit_level), step.tile); rail != nullptr) return rail;
	if (step.entry_level != step.exit_level) {
		return GetExtraplanarRailPieceExact(std::max(step.entry_level, step.exit_level), step.tile);
	}
	return nullptr;
}

const ExtraplanarRailPiece *FindExtraplanarRailPieceExact(const ExtraplanarRouteStep &step)
{
	if (const auto *rail = GetExtraplanarRailPieceExact(std::min(step.entry_level, step.exit_level), step.tile); rail != nullptr) return rail;
	if (step.entry_level != step.exit_level) {
		return GetExtraplanarRailPieceExact(std::max(step.entry_level, step.exit_level), step.tile);
	}
	return nullptr;
}

ExtraplanarRouteStep MakeExtraplanarPortalStep(const ExtraplanarPortalInfo &info, bool exit)
{
	return ExtraplanarRouteStep{
		info.tile,
		DiagDirToDiagTrackdir(exit ? info.outward_dir : info.inward_dir),
		exit ? info.level : info.surface_level,
		exit ? info.surface_level : info.level,
	};
}

const ExtraplanarRailPiece *GetExtraplanarRailPieceExact(int level, TileIndex tile)
{
	const auto it = _buried_tracks.find({level, tile});
	return it == _buried_tracks.end() ? nullptr : &it->second;
}

bool HasExtraplanarRailPiece(int level, TileIndex tile)
{
	return FindExtraplanarRailPieceConst(level, tile) != nullptr;
}

int ExtraplanarTrackLength(const ExtraplanarRouteStep &step)
{
	return IsDiagonalTrackdir(step.direction) ? TILE_SIZE : TILE_SIZE / 2;
}

std::optional<ExtraplanarRailSpan> GetExtraplanarRailSpan(TileIndex tile)
{
	if (!IsValidTile(tile) || !IsRailTunnelBridgeTile(tile)) return std::nullopt;
	const DiagDirection dir = GetTunnelBridgeDirection(tile);
	return ExtraplanarRailSpan{tile, GetOtherTunnelBridgeEnd(tile), dir, ReverseDiagDir(dir), IsTunnel(tile)};
}

bool IsTrainPartInsideRailSpan(const Train *part)
{
	return !part->IsVirtualOrCarried() && (part->track & TRACK_BIT_WORMHOLE);
}

bool HasExtraplanarRailBeyondPortal(TileIndex entrance)
{
	const auto portal = GetExtraplanarPortalInfo(entrance);
	if (!portal) return false;
	const TileIndex next = AddTileIndexDiffCWrap(entrance, TileIndexDiffCByDiagDir(portal->inward_dir));
	if (!IsValidTile(next)) return false;
	const auto *rail = FindExtraplanarRailPieceConst(portal->level, next);
	if (rail == nullptr) return false;
	for (const Track track : SetTrackBitIterator(static_cast<TrackBits>(rail->bits & DiagdirReachesTracks(portal->inward_dir)))) {
		if (GetExtraplanarRailStep(*rail, portal->level, TrackEnterdirToTrackdir(track, portal->inward_dir))) return true;
	}
	return false;
}

std::optional<ExtraplanarPortalInfo> GetExtraplanarPortalInfo(TileIndex tile)
{
	if (!IsValidTile(tile)) return std::nullopt;
	if (const auto found = _unfinished_portals.find(tile); found != _unfinished_portals.end()) {
		const auto inward = GetInclinedSlopeDirection(GetTileSlope(tile));
		if (inward == DiagDirection::Invalid) return std::nullopt;
		const auto z = static_cast<int16_t>(GetTileZ(tile));
		return ExtraplanarPortalInfo{
			tile,
			z,
			z,
			inward,
			ReverseDiagDir(inward),
			found->second,
			GetTileOwner(tile),
			ExtraplanarPortalKind::UndergroundTunnel,
			true,
			false,
		};
	}
	if (const auto *head = FindExtraplanarBridgeHead(tile); head != nullptr && head->portal_inward != DiagDirection::Invalid) {
		const bool is_ramp = head->kind == ExtraplanarInfraKind::BridgeHeadRamp;
		const auto *rail = GetExtraplanarRailPieceExact(head->level, tile);
		return ExtraplanarPortalInfo{
			tile,
			head->level,
			static_cast<int16_t>(is_ramp ? head->level - 1 : head->level),
			head->portal_inward,
			ReverseDiagDir(head->portal_inward),
			rail != nullptr ? rail->label : 0,
			head->owner,
			is_ramp ? ExtraplanarPortalKind::BridgeHeadRamp : ExtraplanarPortalKind::BridgeHeadFlat,
			false,
			is_ramp,
		};
	}
	return std::nullopt;
}

bool HasExtraplanarPortal(TileIndex tile)
{
	return IsValidTile(tile) && (_unfinished_portals.contains(tile) || FindExtraplanarBridgeHead(tile) != nullptr);
}

bool HasAnyExtraplanarPortals()
{
	return !_unfinished_portals.empty() || HasAnyExtraplanarBridgeHeads();
}

DiagDirection GetExtraplanarPortalInwardDir(TileIndex tile)
{
	const auto info = GetExtraplanarPortalInfo(tile);
	return info.has_value() ? info->inward_dir : DiagDirection::Invalid;
}

DiagDirection GetExtraplanarPortalOutwardDir(TileIndex tile)
{
	const auto info = GetExtraplanarPortalInfo(tile);
	return info.has_value() ? info->outward_dir : DiagDirection::Invalid;
}

TileIndex FindExtraplanarPortalApproach(TileIndex from, Trackdir direction)
{
	if (!HasAnyExtraplanarPortals()) return INVALID_TILE;
	const auto into = TrackdirToExitdir(direction);
	/* A depot is connected only at its door. A reservation ending at
	 * the back wall cannot continue into an adjacent extraplanar portal. */
	if (IsValidTile(from) && IsRailDepotTile(from) && GetRailDepotDirection(from) != into) return INVALID_TILE;
	const TileIndex mouth = AddTileIndexDiffCWrap(from, TileIndexDiffCByDiagDir(into));
	const auto info = GetExtraplanarPortalInfo(mouth);
	return info.has_value() && info->inward_dir == into ? mouth : INVALID_TILE;
}

std::optional<ExtraplanarRouteStep> GetExtraplanarPortalStep(TileIndex tile)
{
	const auto info = GetExtraplanarPortalInfo(tile);
	if (!info.has_value()) return std::nullopt;
	return MakeExtraplanarPortalStep(*info, false);
}

std::optional<ExtraplanarRouteStep> GetExtraplanarRailStep(const ExtraplanarRailPiece &rail, int level, Trackdir direction)
{
	if (!HasBit(rail.bits, TrackdirToTrack(direction))) return std::nullopt;
	const auto travel = TrackdirToExitdir(direction);
	int next_level = level;
	if (rail.uphill != DiagDirection::Invalid) {
		if (travel != rail.uphill && travel != ReverseDiagDir(rail.uphill)) return std::nullopt;
		next_level = rail.level + (travel == rail.uphill);
		if (next_level == level && level != rail.level) return std::nullopt;
		if (next_level != level) {
			const TileIndex next = AddTileIndexDiffCWrap(rail.tile, TileIndexDiffCByDiagDir(travel));
			const auto mouth = GetExtraplanarPortalStep(next);
			/* Preserve a level passage at the low end of older grades, but
			 * keep the high end when it leads to a real surface outlet. */
			if ((!IsValidTile(next) || !HasExtraplanarRailPiece(next_level, next)) &&
					(!mouth || mouth->entry_level != next_level || mouth->direction != ReverseTrackdir(direction))) next_level = level;
		}
	}
	return ExtraplanarRouteStep{rail.tile, direction, static_cast<int16_t>(level), static_cast<int16_t>(next_level)};
}

RailType GetExtraplanarPortalRailType(TileIndex portal)
{
	const auto info = GetExtraplanarPortalInfo(portal);
	if (!info.has_value() || info->rail_label == 0) return INVALID_RAILTYPE;
	return GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(info->rail_label));
}

bool IsExtraplanarPortal(const ExtraplanarRouteStep &step)
{
	const auto info = GetExtraplanarPortalInfo(step.tile);
	if (!info.has_value()) return false;
	if (step.direction == DiagDirToDiagTrackdir(info->inward_dir)) {
		return step.entry_level == info->surface_level && step.exit_level == info->level;
	}
	if (step.direction == DiagDirToDiagTrackdir(info->outward_dir)) {
		return step.entry_level == info->level && step.exit_level == info->surface_level;
	}
	return false;
}

bool IsExtraplanarPortalExit(const ExtraplanarRouteStep &step)
{
	if (!IsExtraplanarPortal(step)) return false;
	const auto info = GetExtraplanarPortalInfo(step.tile);
	return info.has_value() && info->outward_dir == TrackdirToExitdir(step.direction);
}

bool CanUseExtraplanarEntrance(const Train *train, TileIndex entrance)
{
	const auto info = GetExtraplanarPortalInfo(entrance);
	if (!info.has_value() || info->rail_label == 0) return false;
	if (!IsInfraUsageAllowed(VehicleType::Train, train->owner, info->owner)) return false;
	const auto rt = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(info->rail_label));
	return rt != INVALID_RAILTYPE && train->GetIndirectCompatibleRailTypes().Test(rt);
}

bool IsExtraplanarPortalExitMatch(TileIndex tile, int level, DiagDirection travel, Owner owner, const Train *train, const RailTypes *compatible)
{
	const auto info = GetExtraplanarPortalInfo(tile);
	if (!info.has_value() || info->level != level || info->outward_dir != travel || info->rail_label == 0) return false;
	const RailType type = GetRailTypeByLabel(UnflattenNewGRFLabel<RailTypeLabel>(info->rail_label));
	if (type == INVALID_RAILTYPE || (compatible != nullptr && !compatible->Test(type))) return false;
	return train != nullptr ? IsInfraUsageAllowed(VehicleType::Train, train->owner, info->owner) : info->owner == owner;
}

bool ShouldExtraplanarHideVehicle(TileIndex tile, int level)
{
	if (const auto info = GetExtraplanarPortalInfo(tile); info.has_value() && (info->level == level || info->surface_level == level)) {
		return info->hides_vehicle;
	}
	if (const auto *cell = FindExtraplanarInfraCell(level, tile); cell != nullptr && cell->IsBridge()) {
		return false;
	}
	return true;
}

bool IsTrainOnExtraplanarRail(const Train *part)
{
	if (part->IsVirtualOrCarried() || !(part->track & TRACK_BIT_MASK) || (part->track & TRACK_BIT_WORMHOLE)) return false;
	/* Explicit extraplanar flag works for both hidden underground parts and visible aerial parts. */
	if (part->flags.Test(VehicleRailFlag::OnBuriedTrack)) return true;
	/* Legacy savegame fallback: older underground saves predating OnBuriedTrack marked buried parts via Hidden. */
	if (!part->vehstatus.Test(VehState::Hidden)) return false;
	return _unfinished_portals.contains(part->tile) || GetExtraplanarReservations().Claims().contains(part->Primary()->index);
}

bool IsTrainInExtraplanarLayer(const Train *part)
{
	return part->flags.Test(VehicleRailFlag::ShelteredInBuriedDepot) || IsTrainOnExtraplanarRail(part);
}

int GetExtraplanarDisplayLevel(int pixel_height)
{
	return static_cast<int>(std::floor(double(pixel_height) / TILE_HEIGHT + 0.5));
}

/* Legacy underground aliases forwarding to extraplanar primitives for minimal-churn compatibility. */
bool IsBuriedPortal(const UndergroundRouteStep &step) { return IsExtraplanarPortal(step); }
bool IsBuriedPortalExit(const UndergroundRouteStep &step) { return IsExtraplanarPortalExit(step); }
std::optional<UndergroundRouteStep> GetBuriedRailPortal(TileIndex tile) { return GetExtraplanarPortalStep(tile); }
std::optional<UndergroundRouteStep> GetBuriedRailStep(const BuriedTrack &rail, int level, Trackdir direction) { return GetExtraplanarRailStep(rail, level, direction); }
RailType GetBuriedPortalRailType(TileIndex portal) { return GetExtraplanarPortalRailType(portal); }
TileIndex GetUndergroundApproach(TileIndex from, Trackdir direction) { return FindExtraplanarPortalApproach(from, direction); }
bool CanUseUndergroundEntrance(const Train *train, TileIndex entrance) { return CanUseExtraplanarEntrance(train, entrance); }
bool IsTrainOnBuriedRail(const Train *part) { return IsTrainOnExtraplanarRail(part); }
bool IsTrainInUndergroundLayer(const Train *part) { return IsTrainInExtraplanarLayer(part); }
int GetUndergroundDisplayLevel(int pixel_height) { return GetExtraplanarDisplayLevel(pixel_height); }
