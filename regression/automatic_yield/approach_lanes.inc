/* Native PBS route choice before a common entrance signal. The temporary gap
 * is used only to stage the first train, and is closed before the test starts. */
void ApproachLanesTick(std::string_view mode)
{
	const bool platforms = mode.find("-platform-") != std::string_view::npos;
	const bool full = mode.ends_with("-full");
	const uint occupied_row = mode.find("-side-") != std::string_view::npos ? 42 : 40;
	const uint free_row = 82 - occupied_row;
	const bool reload = std::getenv("PXP_STRICT_RELOAD") != nullptr;
	static Train *first = nullptr, *second = nullptr, *arrival = nullptr;
	static StationID local = StationID::Invalid();
	static uint tick = 0, phase = 0, waiting = 0;
	static bool booked = false, traversed = false, stop = false;
	const auto toggle = [](Train *v) {
		DemoRequire(CmdStartStopVehicle(DoCommandFlag::Execute, v->index, true), "change train running state");
	};
	const auto nose = [](const Train *v) {
		const Train *front = v->GetMovingFront();
		return TileVirtXY(front->x_pos, front->y_pos);
	};
	const auto stage_outlets = [](bool hold) {
		for (uint row : {40u,42u}) {
			const TileIndex tile = TileXY(76,row);
			auto *program = GetTraceRestrictProgram(MakeTraceRestrictRefId(tile,TRACK_X),true);
			const auto old = program->actions_used_flags;
			program->items.clear();
			if (hold) {
				TraceRestrictInstructionItem wait{};
				wait.SetType(TRIT_WAIT_AT_PBS);
				program->items.push_back(wait.AsProgramItem());
			}
			DemoRequire(program->Validate(),"validate staging signal");
			TraceRestrictCheckRefreshSignals(program,0,old);
		}
	};
	if (first == nullptr && _game_mode == GameMode::Editor) {
		demo_log = std::fopen((std::string(std::getenv("PXP_DEMO_OUTPUT"))+"/run.log").c_str(),"w");
		_current_company = OWNER_DEITY;
		DemoRequire(CmdFoundTown(DoCommandFlag::Execute,TileXY(100,15),TownSize::Small,false,TownLayout::Original,false,0,"Junction"),"found town");
		_game_mode = GameMode::Normal;
		Company *company = DoStartupNewCompany(DSNC_NONE);
		company->money = 10000000;
		_current_company = _local_company;
		SetLocalCompany(company->index);
		_current_company = company->index;
		_settings_game.difficulty.vehicle_breakdowns = static_cast<VehicleBreakdowns>(0);
		_pause_mode = {};
		for (uint x = 6; x <= 245; ++x) if (x != 55 || free_row != 40) DemoRail(x,40,TRACK_X);
		DemoRail(50,40,TRACK_RIGHT); DemoRail(50,41,TRACK_Y); DemoRail(50,42,TRACK_LEFT);
		for (uint x = 51; x < 80; ++x) if (x != 55 || free_row != 42) DemoRail(x,42,TRACK_X);
		DemoRail(80,42,TRACK_UPPER); DemoRail(80,41,TRACK_Y); DemoRail(80,40,TRACK_LOWER);
		DemoSignal(47,40); DemoSignal(76,40); DemoSignal(76,42); DemoSignal(90,40);
		stage_outlets(true);
		DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute,TileXY(5,40),RAILTYPE_RAIL,DiagDirection::SW),"departure depot");
		DemoRequire(CmdBuildTrainDepot(DoCommandFlag::Execute,TileXY(246,40),RAILTYPE_RAIL,DiagDirection::NE),"destination depot");
		const auto platform = [](uint x,uint y, StationID join) {
			DemoRequire(CmdBuildRailStation(DoCommandFlag::Execute,TileXY(x,y),RAILTYPE_RAIL,Axis::X,1,7,StationClassID{0},0,join,false),"build platform");
			return GetStationIndex(TileXY(x,y));
		};
		const StationID end = platform(220,40,StationID::Invalid());
		if (platforms) {
			local = platform(61,40,StationID::Invalid());
			assert(platform(61,42,local) == local);
		}
		EngineID engine = EngineID::Invalid();
		for (const Engine *e : Engine::Iterate()) {
			if (e->type==VehicleType::Train && e->IsEnabled() && RailVehInfo(e->index)->power &&
					RailVehInfo(e->index)->railtypes.Test(RAILTYPE_RAIL) && e->GetDisplayMaxSpeed()>=95 && e->GetDisplayMaxSpeed()<=115) { engine=e->index; break; }
		}
		assert(engine != EngineID::Invalid());
		first=DemoTrain(engine,"First occupant",end);
		second=DemoTrain(engine,"Second occupant",end);
		arrival=DemoTrain(engine,"Arrival",end);
		if (platforms) InsertStationStop(arrival,local,32);
		toggle(first);
		return;
	}
	if (_game_mode != GameMode::Normal) return;
	if (const char *aspect_mode = std::getenv("PXP_EXPECT_ASPECT_LIMITED")) {
		assert(_settings_game.vehicle.train_braking_model == TBM_REALISTIC && _extra_aspects > 0);
		assert(_settings_game.vehicle.realistic_braking_aspect_limited == (*aspect_mode == '1'));
	}
	if (first == nullptr && reload) {
		demo_log=std::fopen((std::string(std::getenv("PXP_DEMO_OUTPUT"))+"/reload-strict.log").c_str(),"w");
		for (Train *v : Train::Iterate()) if (v->IsPrimaryVehicle()) {
			if (v->unitnumber==1) first=v;
			if (v->unitnumber==2) second=v;
			if (v->unitnumber==3) arrival=v;
		}
		assert(first && second && arrival);
		if (platforms) local=GetStationIndex(TileXY(61,40));
		SetLocalCompany(arrival->owner); _current_company=arrival->owner; _pause_mode={};
		phase=4;
	}
	++tick;
	assert(!first->vehstatus.Test(VehState::Crashed) && !second->vehstatus.Test(VehState::Crashed) && !arrival->vehstatus.Test(VehState::Crashed));
	auto park = [&](Train *v, uint row) {
		if (TileY(nose(v)) != row || TileX(nose(v)) < 60) return false;
		if (!v->vehstatus.Test(VehState::Stopped)) toggle(v);
		if (v->cur_speed) return false;
		for (const Train *part=v->First();part;part=part->Next()) assert(TileY(part->tile)==row && TileX(part->tile)>50 && TileX(part->tile)<76);
		return true;
	};
	if (phase==0 && park(first,occupied_row)) {
		DemoRail(55,free_row,TRACK_X);
		if (full) toggle(second);
		phase=full?1:3;
	}
	if (phase==1 && park(second,free_row)) phase=3;
	if (phase==3) {
		stage_outlets(false);
		const std::string file=std::string(std::getenv("PXP_DEMO_OUTPUT"))+"/strict-waiting.sav";
		assert(SaveOrLoad(file,SaveLoadOperation::Save,DetailedFileType::GameFile,Subdirectory::None,false)==SaveLoadResult::Ok);
		phase=4;
	}
	if (phase==4) { toggle(arrival); phase=5; }
	const TileIndex front=nose(arrival);
	const auto start = TileXY(54,free_row);
	if (phase>=5 && TileX(front)>=35 && TileX(front)<=47 && !arrival->IsInDepot()) {
		assert(!TrainReservationPassesThroughTile(arrival,TileXY(54,occupied_row),TRACK_X));
		if (full && phase==5) assert(!TrainReservationPassesThroughTile(arrival,start,TRACK_X));
	}
	if (phase>=5 && TileX(front)>=35 && TileX(front)<=47 && !arrival->IsInDepot() && TrainReservationPassesThroughTile(arrival,start,TRACK_X)) {
		assert(!full || phase==6);
		if (!booked) fprintf(demo_log,"PBS tick=%u nose=%u,%u selected=%u,%u occupied=%u\n",tick,TileX(front),TileY(front),TileX(start),TileY(start),occupied_row);
		booked=true;
	}
	if (phase==5 && full) {
		assert(TileX(front)<50);
		if (TileX(front)>=45 && arrival->cur_speed==0) ++waiting; else waiting=0;
		if (waiting==48) {
			fprintf(demo_log,"WAIT tick=%u nose=%u,%u both occupied, releasing row %u\n",tick,TileX(front),TileY(front),free_row);
			toggle(second); phase=6;
		}
	}
	if (TileX(front)>=55 && TileX(front)<76) {
		assert(TileY(front)==free_row && booked);
		traversed=true;
	}
	if (platforms && arrival->current_order.IsAnyLoadingType() && arrival->last_station_visited==local) stop=true;
	if (traversed && TileX(arrival->GetMovingBack()->tile)>85) {
		assert(!platforms || stop);
		assert(!full || waiting==48);
		assert(first->cur_speed==0 && TileY(nose(first))==occupied_row);
		assert(!HasReservedTracks(start,TRACK_BIT_X));
		fprintf(demo_log,"STRICT PASS occupied=%u selected=%u booked=1 served=%d waited=%u tail_clear=1 tick=%u\n",occupied_row,free_row,stop,waiting,tick);
		fflush(demo_log); _exit_game=true; return;
	}
	if (tick%500==0) { fprintf(demo_log,"T %u phase=%u first=%u,%u second=%u,%u arrival=%u,%u speed=%u\n",tick,phase,TileX(nose(first)),TileY(nose(first)),TileX(nose(second)),TileY(nose(second)),TileX(front),TileY(front),arrival->cur_speed);fflush(demo_log); }
	if (tick>16000) std::exit(92);
}
