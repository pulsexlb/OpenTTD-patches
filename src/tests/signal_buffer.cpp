/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file signal_buffer.cpp Tests of the signals that wait to be updated until an order is through. */

#include "../stdafx.h"

#include "../3rdparty/catch2/catch.hpp"

#include "../command_func.h"
#include "../company_base.h"
#include "../company_func.h"
#include "../core/backup_type.hpp"
#include "../map_func.h"
#include "../network/network.h"
#include "../newgrf_newsignals.h"
#include "../rail.h"
#include "../rail_cmd.h"
#include "../rail_map.h"
#include "../signal_func.h"

#include "../safeguards.h"

namespace {

/** A flat map with two companies. Each has a line of track with a signal in its middle. */
class TwoRailwaysFixture {
	AutoRestoreBackup<bool> headless{_network_dedicated, true};
	AutoRestoreBackup<CompanyID> current{_current_company, AutoRestoreBackupNoNewValueTag{}};
	AutoRestoreBackup<uint16_t> styles{_enabled_new_signal_styles_mask, 1};

public:
	static constexpr uint MIDDLE = 10; ///< Where the signals are along the X axis.
	std::array<CompanyID, 2> companies{};
	static inline const std::array<uint, 2> lines{10, 20}; ///< Where the tracks of the two are along the Y axis.

	TwoRailwaysFixture()
	{
		AllocateMap(64, 64);
		for (TileIndex tile(0); tile < Map::Size(); ++tile) SetTileHeight(tile, 1);
		if (GetRailTypeInfo(RAILTYPE_RAIL)->label.Empty()) ResetRailTypes();
		for (size_t i = 0; i < 2; i++) {
			Company *company = Company::Create();
			company->money = 100000000;
			company->clear_limit = 10000 << 16;
			company->avail_railtypes.Set(RAILTYPE_RAIL);
			this->companies[i] = _current_company = company->index;
			for (uint x = MIDDLE - 3; x <= MIDDLE + 3; x++) this->Rail(x, lines[i]);
			REQUIRE(CmdBuildSingleSignal(DoCommandFlag::Execute, this->SignalTile(i), TRACK_X, SignalType::Block, SignalVariant::Electric, 0, 1, BuildSignalFlags::None, {}, 0, SignalOnTrack(TRACK_X)).Succeeded());
			UpdateSignalsInBuffer();
		}
	}

	~TwoRailwaysFixture()
	{
		UpdateSignalsInBuffer();
		_company_pool.CleanPool();
		DeallocateMap();
	}

	TileIndex SignalTile(size_t company) const { return TileXY(MIDDLE, lines[company]); }
	bool IsGreen(size_t company) const { return GetSignalStateByTrackdir(this->SignalTile(company), TRACKDIR_X_SW) == SignalState::Green; }
	void MakeRed(size_t company) { SetSignalStates(this->SignalTile(company), 0); }

	static void Rail(uint x, uint y)
	{
		REQUIRE(Command<Commands::BuildRail>::Do(DoCommandFlag::Execute, TileXY(x, y), RAILTYPE_RAIL, TRACK_X, BuildRailTrackFlags::None).Succeeded());
	}
};

} // namespace

TEST_CASE_METHOD(TwoRailwaysFixture, "Signals - those of two companies can wait in one order")
{
	CHECK(this->IsGreen(0));
	CHECK(this->IsGreen(1));
	this->MakeRed(0);
	this->MakeRed(1);

	/* Those of the first company have to give way to those of the second one, and are updated. */
	AddTrackToSignalBuffer(this->SignalTile(0), TRACK_X, this->companies[0]);
	CHECK_FALSE(this->IsGreen(0));
	AddTrackToSignalBuffer(this->SignalTile(1), TRACK_X, this->companies[1]);
	CHECK(this->IsGreen(0));
	CHECK_FALSE(this->IsGreen(1));
	AddSideToSignalBuffer(this->SignalTile(0), DiagDirection::NE, this->companies[0]);
	CHECK(this->IsGreen(1));

	this->MakeRed(0);
	AddTrackToSignalBuffer(this->SignalTile(0), TRACK_X, this->companies[0]);
	CHECK_FALSE(this->IsGreen(0));
	UpdateSignalsInBuffer();
	CHECK(this->IsGreen(0));
}

TEST_CASE_METHOD(TwoRailwaysFixture, "Signals - a depot gives way to plain track before its signals are updated")
{
	const TileIndex tile = TileXY(MIDDLE + 3, lines[0]); // Behind the signal, as IsGreen() looks at it.
	this->MakeRed(0);
	AddSideToSignalBuffer(tile, DiagDirection::Invalid, this->companies[0]);
	UpdateSignalsInBuffer();
	CHECK_FALSE(this->IsGreen(0)); // There is nothing to look at from the inside of a depot any more.
	AddTrackToSignalBuffer(tile, TRACK_X, this->companies[0]);
	UpdateSignalsInBuffer();
	CHECK(this->IsGreen(0));
}

TEST_CASE_METHOD(TwoRailwaysFixture, "Signals - an order builds at the tracks of two companies")
{
	/* As in a pasted area: its parts are built one after the other, and the signals are updated at its end. */
	for (uint x = MIDDLE + 4; x < MIDDLE + 8; x++) {
		for (size_t i : {0, 1}) {
			_current_company = this->companies[i];
			this->Rail(x, lines[i]);
		}
	}
	UpdateSignalsInBuffer();
	CHECK(this->IsGreen(0));
	CHECK(this->IsGreen(1));
}
