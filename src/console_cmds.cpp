/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file console_cmds.cpp Implementation of the console hooks. */

#include "stdafx.h"
#include "core/string_consumer.hpp"
#include "console_internal.h"
#include "crashlog.h"
#include "debug.h"
#include "engine_func.h"
#include "landscape.h"
#include "sl/saveload_func.h"
#include "network/core/network_game_info.h"
#include "network/network.h"
#include "network/network_func.h"
#include "network/network_base.h"
#include "network/network_admin.h"
#include "network/network_client.h"
#include "network/network_server.h"
#include "command_func.h"
#include "command_log.h"
#include "settings_func.h"
#include "fios.h"
#include "fileio_func.h"
#include "fontcache.h"
#include "bridge_junction_visual.h"
#include "screenshot.h"
#include "genworld.h"
#include "string_func.h"
#include "strings_func.h"
#include "viewport_func.h"
#include "window_func.h"
#include "date_func.h"
#include "timer/timer.h"
#include "timer/timer_game_calendar.h"
#include "company_func.h"
#include "gamelog.h"
#include "ai/ai.hpp"
#include "ai/ai_config.hpp"
#include "newgrf.h"
#include "newgrf_profiling.h"
#include "console_func.h"
#include "engine_base.h"
#include "engine_override.h"
#include "road.h"
#include "rail.h"
#include "game/game.hpp"
#include "aircraft.h"
#include "airport.h"
#include "station_base.h"
#include "order_cmd.h"
#include "roadveh_transport.h"
#include "train.h"
#include "tracerestrict.h"
#include "tracerestrict_cmd.h"
#include "vehicle_base.h"
#include "waypoint_base.h"
#include "waypoint_func.h"
#include "economy_func.h"
#include "town.h"
#include "industry.h"
#include "string_func_extra.h"
#include "linkgraph/linkgraphjob.h"
#include "base_media_base.h"
#include "base_media_graphics.h"
#include "debug_settings.h"
#include "walltime_func.h"
#include "debug_desync.h"
#include "scope_info.h"
#include "event_logs.h"
#include "tile_cmd.h"
#include "object_base.h"
#include "newgrf_newsignals.h"
#include "roadstop_base.h"
#include "core/backup_type.hpp"
#include "company_cmd.h"
#include "misc_cmd.h"
#include "order_backup.h"
#include "cheat_func.h"
#include "walltime_func.h"
#include <time.h>

#include "3rdparty/cpp-btree/btree_set.h"

#include <sstream>

#if defined(WITH_ZLIB)
#include "network/network_content.h"
#endif /* WITH_ZLIB */

#include "table/strings.h"

#include "safeguards.h"

/* scriptfile handling */
static uint _script_current_depth; ///< Depth of scripts running (used to abort execution when #ConReturn is encountered).

/* Scheduled execution handling. */
static std::string _scheduled_monthly_script; ///< Script scheduled to execute by the 'schedule' console command (empty if no script is scheduled).

/** Timer that runs every month of game time for the 'schedule' console command. */
static const IntervalTimer<TimerGameCalendar> _scheduled_monthly_timer = {{TimerGameCalendar::Trigger::Month, TimerGameCalendar::Priority::None}, [](auto) {
	if (_scheduled_monthly_script.empty()) {
		return;
	}

	/* Clear the schedule before rather than after the script to allow the script to itself call
	 * schedule without it getting immediately cleared. */
	const std::string filename = _scheduled_monthly_script;
	_scheduled_monthly_script.clear();

	IConsolePrint(CC_DEFAULT, "Executing scheduled script file '{}'...", filename);
	IConsoleCmdExec(fmt::format("exec {}", filename));
}};

/**
 * Parse an integer using #ParseInteger and convert it to the requested type.
 * @param arg The string to be converted.
 * @tparam T The type to return.
 * @return The number in the given type, or std::nullopt when it could not be parsed.
 */
template <typename T>
static std::optional<T> ParseType(std::string_view arg)
{
	auto i = ParseInteger(arg);
	if (i.has_value()) return static_cast<T>(*i);
	return std::nullopt;
}

/** File list storage for the console, for caching the last 'ls' command. */
class ConsoleFileList : public FileList {
public:
	ConsoleFileList(AbstractFileType abstract_filetype, bool show_dirs) : FileList(), abstract_filetype(abstract_filetype), show_dirs(show_dirs)
	{
	}

	/** Declare the file storage cache as being invalid, also clears all stored files. */
	void InvalidateFileList()
	{
		this->clear();
		this->file_list_valid = false;
	}

	/**
	 * (Re-)validate the file storage cache. Only makes a change if the storage was invalid, or if \a force_reload.
	 * @param force_reload Always reload the file storage cache.
	 */
	void ValidateFileList(bool force_reload = false)
	{
		if (force_reload || !this->file_list_valid) {
			this->BuildFileList(this->abstract_filetype, SaveLoadOperation::Load, this->show_dirs);
			this->file_list_valid = true;
		}
	}

	AbstractFileType abstract_filetype; ///< The abstract file type to list.
	bool show_dirs; ///< Whether to show directories in the file list.
	bool file_list_valid = false; ///< If set, the file list is valid.
};

static ConsoleFileList _console_file_list_savegame{AbstractFileType::Savegame, true}; ///< File storage cache for savegames.
static ConsoleFileList _console_file_list_scenario{AbstractFileType::Scenario, false}; ///< File storage cache for scenarios.
static ConsoleFileList _console_file_list_heightmap{AbstractFileType::Heightmap, false}; ///< File storage cache for heightmaps.

/****************
 * command hooks
 ****************/

/**
 * Check network availability and inform in console about failure of detection.
 * @param echo Whether to print an error message or not.
 * @return \c true iff the network is available.
 */
static inline bool NetworkAvailable(bool echo)
{
	if (!_network_available) {
		if (echo) IConsolePrint(CC_ERROR, "You cannot use this command because there is no network available.");
		return false;
	}
	return true;
}

/**
 * Check whether we are a server.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookServerOnly(bool echo)
{
	if (!NetworkAvailable(echo)) return ConsoleHookResult::Disallow;

	if (!_network_server) {
		if (echo) IConsolePrint(CC_ERROR, "This command is only available to a network server.");
		return ConsoleHookResult::Disallow;
	}
	return ConsoleHookResult::Allow;
}

/**
 * Check whether we are a client in a network game.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookClientOnly(bool echo)
{
	if (!NetworkAvailable(echo)) return ConsoleHookResult::Disallow;

	if (_network_server) {
		if (echo) IConsolePrint(CC_ERROR, "This command is not available to a network server.");
		return ConsoleHookResult::Disallow;
	}
	return ConsoleHookResult::Allow;
}

/**
 * Check whether we are in a multiplayer game.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookNeedNetwork(bool echo)
{
	if (!NetworkAvailable(echo)) return ConsoleHookResult::Disallow;

	if (!_networking || (!_network_server && !MyClient::IsConnected())) {
		if (echo) IConsolePrint(CC_ERROR, "Not connected. This command is only available in multiplayer.");
		return ConsoleHookResult::Disallow;
	}
	return ConsoleHookResult::Allow;
}

/**
 * Check whether we are in a multiplayer game and are playing, i.e. we are not the dedicated server, or not in a network game.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookNeedNonDedicatedOrNoNetwork(bool echo)
{
	if (!_networking) return ConsoleHookResult::Allow;

	if (!NetworkAvailable(echo)) return ConsoleHookResult::Disallow;

	if (_network_dedicated) {
		if (echo) IConsolePrint(CC_ERROR, "This command is not available to a dedicated network server.");
		return ConsoleHookResult::Disallow;
	}
	return ConsoleHookResult::Allow;
}

/**
 * Check whether we are in singleplayer mode.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookNoNetwork(bool echo)
{
	if (_networking) {
		if (echo) IConsolePrint(CC_ERROR, "This command is forbidden in multiplayer.");
		return ConsoleHookResult::Disallow;
	}
	return ConsoleHookResult::Allow;
}

/**
 * Check if are either in singleplayer or a server.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookServerOrNoNetwork(bool echo)
{
	if (_networking && !_network_server) {
		if (echo) IConsolePrint(CC_ERROR, "This command is only available to a network server, or in single-player.");
		return ConsoleHookResult::Disallow;
	}
	return ConsoleHookResult::Allow;
}

/**
 * Check whether NewGRF developer tools are enabled.
 * @copydoc IConsoleHook
 */
static ConsoleHookResult ConHookNewGRFDeveloperTool(bool echo)
{
	if (_settings_client.gui.newgrf_developer_tools) {
		if (_game_mode == GameMode::Menu) {
			if (echo) IConsolePrint(CC_ERROR, "This command is only available in-game and in the editor.");
			return ConsoleHookResult::Disallow;
		}
		return ConHookNoNetwork(echo);
	}
	return ConsoleHookResult::Hide;
}

static ConsoleHookResult ConHookSpecialCmd(bool echo)
{
	if (HasBit(_misc_debug_flags, MDF_SPECIAL_CMDS)) {
		return ConHookNoNetwork(echo);
	}
	return ConsoleHookResult::Hide;
}

/**
 * Reset status of all engines.
 * @copydoc IConsoleCmdProc
 */
static bool ConResetEngines(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Reset status data of all engines. This might solve some issues with 'lost' engines. Usage: 'resetengines'.");
		return true;
	}

	extern uint32_t _engine_seed;
	_engine_seed = 0; // Reset engine seed to re-randomise engine values.
	StartupEngines();
	return true;
}

/**
 * Reset status of the engine pool.
 * @note Resetting the pool only succeeds when there are no vehicles ingame.
 * @copydoc IConsoleCmdProc
 */
static bool ConResetEnginePool(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Reset NewGRF allocations of engine slots. This will remove invalid engine definitions, and might make default engines available again.");
		return true;
	}

	if (_game_mode == GameMode::Menu) {
		IConsolePrint(CC_ERROR, "This command is only available in-game and in the editor.");
		return true;
	}

	if (!EngineOverrideManager::ResetToCurrentNewGRFConfig()) {
		IConsolePrint(CC_ERROR, "This can only be done when there are no vehicles in the game.");
		return true;
	}

	return true;
}

#ifdef _DEBUG
/**
 * Reset a tile to bare land in debug mode.
 * @copydoc IConsoleCmdProc
 */
static bool ConResetTile(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Reset a tile to bare land. Usage: 'resettile <tile>'.");
		IConsolePrint(CC_HELP, "Tile can be either decimal (34161) or hexadecimal (0x4a5B).");
		return true;
	}

	if (argv.size() == 2) {
		auto result = ParseInteger(argv[1], 0);
		if (result.has_value() && IsValidTile(TileIndex{*result})) {
			DoClearSquare(TileIndex{*result});
			return true;
		}
	}

	return false;
}
#endif /* _DEBUG */

/**
 * Zoom map to given level.
 * @copydoc IConsoleCmdProc
 */
static bool ConZoomToLevel(std::span<std::string_view> argv)
{
	switch (argv.size()) {
		case 0:
			IConsolePrint(CC_HELP, "Set the current zoom level of the main viewport.");
			IConsolePrint(CC_HELP, "Usage: 'zoomto <level>'.");

			if (ZoomLevel::Min < _settings_client.gui.zoom_min) {
				IConsolePrint(CC_HELP, "The lowest zoom-in level allowed by current client settings is {}.", std::max(ZoomLevel::Min, _settings_client.gui.zoom_min));
			} else {
				IConsolePrint(CC_HELP, "The lowest supported zoom-in level is {}.", std::max(ZoomLevel::Min, _settings_client.gui.zoom_min));
			}

			if (_settings_client.gui.zoom_max < ZoomLevel::Max) {
				IConsolePrint(CC_HELP, "The highest zoom-out level allowed by current client settings is {}.", std::min(_settings_client.gui.zoom_max, ZoomLevel::Max));
			} else {
				IConsolePrint(CC_HELP, "The highest supported zoom-out level is {}.", std::min(_settings_client.gui.zoom_max, ZoomLevel::Max));
			}
			return true;

		case 2: {
			auto level = ParseInteger<std::underlying_type_t<ZoomLevel>>(argv[1]);
			if (level.has_value()) {
				auto zoom_lvl = static_cast<ZoomLevel>(*level);
				if (!IsInsideMM(zoom_lvl, ZoomLevel::Begin, ZoomLevel::End)) {
					IConsolePrint(CC_ERROR, "Invalid zoom level. Valid range is {} to {}.", ZoomLevel::Min, ZoomLevel::Max);
				} else if (!IsInsideMM(zoom_lvl, _settings_client.gui.zoom_min, _settings_client.gui.zoom_max + 1)) {
					IConsolePrint(CC_ERROR, "Current client settings limit zoom levels to range {} to {}.", _settings_client.gui.zoom_min, _settings_client.gui.zoom_max);
				} else {
					Window *w = GetMainWindow();
					Viewport *vp = w->viewport;
					while (vp->zoom > zoom_lvl) DoZoomInOutWindow(ZOOM_IN, w);
					while (vp->zoom < zoom_lvl) DoZoomInOutWindow(ZOOM_OUT, w);
				}
				return true;
			}
			break;
		}
	}

	return false;
}

/**
 * Scroll to a tile on the map.
 * @copydoc IConsoleCmdProc
 */
static bool ConScrollToTile(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Center the screen on a given tile.");
		IConsolePrint(CC_HELP, "Usage: 'scrollto [instant] <tile>' or 'scrollto [instant] <x> <y>'.");
		IConsolePrint(CC_HELP, "Numbers can be either decimal (34161) or hexadecimal (0x4a5B).");
		IConsolePrint(CC_HELP, "'instant' will immediately move and redraw viewport without smooth scrolling.");
		return true;
	}
	if (argv.size() < 2) return false;

	uint32_t arg_index = 1;
	bool instant = false;
	if (argv[arg_index] == "instant") {
		++arg_index;
		instant = true;
	}

	switch (argv.size() - arg_index) {
		case 1: {
			auto result = ParseInteger(argv[arg_index], 0);
			if (result.has_value()) {
				if (*result >= Map::Size()) {
					IConsolePrint(CC_ERROR, "Tile does not exist.");
					return true;
				}
				ScrollMainWindowToTile(TileIndex{*result}, instant);
				return true;
			}
			break;
		}

		case 2: {
			auto x = ParseInteger(argv[arg_index], 0);
			auto y = ParseInteger(argv[arg_index + 1], 0);
			if (x.has_value() && y.has_value()) {
				if (*x >= Map::SizeX() || *y >= Map::SizeY()) {
					IConsolePrint(CC_ERROR, "Tile does not exist.");
					return true;
				}
				ScrollMainWindowToTile(TileXY(*x, *y), instant);
				return true;
			}
			break;
		}
	}

	return false;
}

/**
 * Highlight a tile on the map.
 * param x tile number or tile x coordinate.
 * param y optional y coordinate.
 * @note When only one argument is given it is interpreted as the tile number.
 *       When two arguments are given, they are interpreted as the tile's x
 *       and y coordinates.
 * @return True when either console help was shown or a proper amount of parameters given.
 */
static bool ConHighlightTile(std::span<std::string_view> argv)
{
	switch (argv.size()) {
		case 0:
			IConsolePrint(CC_HELP, "Highlight a given tile.");
			IConsolePrint(CC_HELP, "Usage: 'highlight_tile <tile>' or 'highlight_tile <x> <y>'");
			IConsolePrint(CC_HELP, "Numbers can be either decimal (34161) or hexadecimal (0x4a5B).");
			return true;

		case 2: {
			auto result = ParseInteger(argv[1]);
			if (result.has_value()) {
				if (*result >= Map::Size()) {
					IConsolePrint(CC_ERROR, "Tile does not exist.");
					return true;
				}
				SetRedErrorSquare((TileIndex)*result);
				return true;
			}
			break;
		}

		case 3: {
			auto x = ParseInteger(argv[1]);
			auto y = ParseInteger(argv[2]);
			if (x.has_value() && y.has_value()) {
				if (*x >= Map::SizeX() || *y >= Map::SizeY()) {
					IConsolePrint(CC_ERROR, "Tile does not exist.");
					return true;
				}
				SetRedErrorSquare(TileXY(*x, *y));
				return true;
			}
			break;
		}
	}

	return false;
}

/**
 * Save the map to a file.
 * @copydoc IConsoleCmdProc
 */
static bool ConSave(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Save the current game. Usage: 'save <filename>'.");
		return true;
	}

	if (argv.size() == 2) {
		std::string filename = fmt::format("{}.sav", argv[1]);
		IConsolePrint(CC_DEFAULT, "Saving map...");

		if (SaveOrLoad(filename, SaveLoadOperation::Save, DetailedFileType::GameFile, Subdirectory::Save) != SaveLoadResult::Ok) {
			IConsolePrint(CC_ERROR, "Saving map failed.");
		} else {
			IConsolePrint(CC_INFO, "Map successfully saved to '{}'.", filename);
		}
		return true;
	}

	return false;
}

/**
 * Explicitly save the configuration.
 * @copydoc IConsoleCmdProc
 */
static bool ConSaveConfig(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Saves the configuration for new games to the configuration file, typically 'openttd.cfg'.");
		IConsolePrint(CC_HELP, "It does not save the configuration of the current game to the configuration file.");
		return true;
	}

	SaveToConfig(STCF_ALL);
	IConsolePrint(CC_DEFAULT, "Saved config.");
	return true;
}

/** Load a savegame. @copydoc IConsoleCmdProc */
static bool ConLoad(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Load a game by name or index. Usage: 'load <file | number>'.");
		return true;
	}

	if (argv.size() != 2) return false;

	std::string_view file = argv[1];
	_console_file_list_savegame.ValidateFileList();
	const FiosItem *item = _console_file_list_savegame.FindItem(file);
	if (item != nullptr) {
		if (item->type.abstract == AbstractFileType::Savegame) {
			_switch_mode = SwitchMode::LoadGame;
			_file_to_saveload.Set(*item);
		} else {
			IConsolePrint(CC_ERROR, "'{}' is not a savegame.", file);
		}
	} else {
		IConsolePrint(CC_ERROR, "'{}' cannot be found.", file);
	}

	return true;
}

/** Load a scenario. @copydoc IConsoleCmdProc */
static bool ConLoadScenario(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Load a scenario by name or index. Usage: 'load_scenario <file | number>'.");
		return true;
	}

	if (argv.size() != 2) return false;

	std::string_view file = argv[1];
	_console_file_list_scenario.ValidateFileList();
	const FiosItem *item = _console_file_list_scenario.FindItem(file);
	if (item != nullptr) {
		if (item->type.abstract == AbstractFileType::Scenario) {
			_switch_mode = SwitchMode::LoadGame;
			_file_to_saveload.Set(*item);
		} else {
			IConsolePrint(CC_ERROR, "'{}' is not a scenario.", file);
		}
	} else {
		IConsolePrint(CC_ERROR, "'{}' cannot be found.", file);
	}

	return true;
}

/** Load a heightmap. @copydoc IConsoleCmdProc */
static bool ConLoadHeightmap(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Load a heightmap by name or index. Usage: 'load_heightmap <file | number>'.");
		return true;
	}

	if (argv.size() != 2) return false;

	std::string_view file = argv[1];
	_console_file_list_heightmap.ValidateFileList();
	const FiosItem *item = _console_file_list_heightmap.FindItem(file);
	if (item != nullptr) {
		if (item->type.abstract == AbstractFileType::Heightmap) {
			_switch_mode = SwitchMode::StartHeightmap;
			_file_to_saveload.Set(*item);
		} else {
			IConsolePrint(CC_ERROR, "'{}' is not a heightmap.", file);
		}
	} else {
		IConsolePrint(CC_ERROR, "'{}' cannot be found.", file);
	}

	return true;
}

/** Remove a savegame file from disk. @copydoc IConsoleCmdProc */
static bool ConRemove(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Remove a savegame by name or index. Usage: 'rm <file | number>'.");
		return true;
	}

	if (argv.size() != 2) return false;

	std::string_view file = argv[1];
	_console_file_list_savegame.ValidateFileList();
	const FiosItem *item = _console_file_list_savegame.FindItem(file);
	if (item != nullptr) {
		if (item->type.abstract == AbstractFileType::Savegame) {
			if (!FioRemove(item->name)) {
				IConsolePrint(CC_ERROR, "Failed to delete '{}'.", item->name);
			}
		} else {
			IConsolePrint(CC_ERROR, "'{}' is not a savegame.", file);
		}
	} else {
		IConsolePrint(CC_ERROR, "'{}' could not be found.", file);
	}

	_console_file_list_savegame.InvalidateFileList();
	return true;
}


/** List all the files in the current dir via console. @copydoc IConsoleCmdProc */
static bool ConListFiles(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List all loadable savegames and directories in the current dir via console. Usage: 'ls | dir'.");
		return true;
	}

	_console_file_list_savegame.ValidateFileList(true);
	for (uint i = 0; i < _console_file_list_savegame.size(); i++) {
		IConsolePrint(CC_DEFAULT, "{}) {}", i, _console_file_list_savegame[i].title.GetDecodedString());
	}

	return true;
}

/** List all the scenarios. @copydoc IConsoleCmdProc */
static bool ConListScenarios(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List all loadable scenarios. Usage: 'list_scenarios'.");
		return true;
	}

	_console_file_list_scenario.ValidateFileList(true);
	for (uint i = 0; i < _console_file_list_scenario.size(); i++) {
		IConsolePrint(CC_DEFAULT, "{}) {}", i, _console_file_list_scenario[i].title.GetDecodedString());
	}

	return true;
}

/** List all the heightmaps. @copydoc IConsoleCmdProc */
static bool ConListHeightmaps(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List all loadable heightmaps. Usage: 'list_heightmaps'.");
		return true;
	}

	_console_file_list_heightmap.ValidateFileList(true);
	for (uint i = 0; i < _console_file_list_heightmap.size(); i++) {
		IConsolePrint(CC_DEFAULT, "{}) {}", i, _console_file_list_heightmap[i].title.GetDecodedString());
	}

	return true;
}

/** Change the dir via console. @copydoc IConsoleCmdProc */
static bool ConChangeDirectory(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Change the dir via console. Usage: 'cd <directory | number>'.");
		return true;
	}

	if (argv.size() != 2) return false;

	std::string_view file = argv[1];
	_console_file_list_savegame.ValidateFileList(true);
	const FiosItem *item = _console_file_list_savegame.FindItem(file);
	if (item != nullptr) {
		switch (item->type.detailed) {
			case DetailedFileType::FiosDirectory:
			case DetailedFileType::FiosDrive:
			case DetailedFileType::FiosParent:
				FiosBrowseTo(item);
				break;
			default: IConsolePrint(CC_ERROR, "{}: Not a directory.", file);
		}
	} else {
		IConsolePrint(CC_ERROR, "{}: No such file or directory.", file);
	}

	_console_file_list_savegame.InvalidateFileList();
	return true;
}

/** Print the current working directory. @copydoc IConsoleCmdProc */
static bool ConPrintWorkingDirectory(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Print out the current working directory. Usage: 'pwd'.");
		return true;
	}

	/* XXX - Workaround for broken file handling */
	_console_file_list_savegame.ValidateFileList(true);
	_console_file_list_savegame.InvalidateFileList();

	IConsolePrint(CC_DEFAULT, FiosGetCurrentPath());
	return true;
}

/** Clear the console's buffer. @copydoc IConsoleCmdProc */
static bool ConClearBuffer(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Clear the console buffer. Usage: 'clear'.");
		return true;
	}

	IConsoleClearBuffer();
	SetWindowDirty(WindowClass::Console, 0);
	return true;
}


/** Debug credentials are local console input, never RCON or admin commands. */
static bool ConDebugLocalOnly()
{
	if (_redirect_console_to_client == ClientID::Invalid && _redirect_console_to_admin == AdminID::Invalid()) return true;
	IConsolePrint(CC_ERROR, "Use the local console for debug authorization.");
	return false;
}

static bool ConSettingsDebug(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "settings_debug <password|off>  Set the temporary debug password or revoke all access.");
		return true;
	}
	if (argv.size() != 2 || argv[1].empty() || argv[1].size() > 128) return false;
	if (ConDebugLocalOnly()) NetworkDebugConfigure(argv[1] == "off" ? std::string_view{} : argv[1]);
	return true;
}

static bool ConDebugAccess(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "debug_access <password>  Request read-only debug access for this connection.");
		return true;
	}
	if (argv.size() != 2 || argv[1].empty() || argv[1].size() > 128) return false;
	if (ConDebugLocalOnly()) MyClient::RequestDebugAccess(argv[1]);
	return true;
}

static bool ConDebugWindow(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "debug_window  Reopen the panel for this authorized connection.");
		return true;
	}
	if (argv.size() != 1) return false;
	if (ConDebugLocalOnly()) MyClient::ShowDebugWindow();
	return true;
}

static bool ConDebugLogout(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "debug_logout  End this debug session without leaving the game.");
		return true;
	}
	if (argv.size() != 1) return false;
	if (ConDebugLocalOnly()) MyClient::DebugControl(DebugAccessControl::Logout);
	return true;
}

static bool ConDebugStatus(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "debug_status  Check read-only debug authorization.");
		return true;
	}
	if (argv.size() != 1) return false;
	if (!ConDebugLocalOnly()) return true;
	if (_network_server) {
		NetworkDebugServerStatus(false);
	} else {
		MyClient::DebugControl(DebugAccessControl::Status);
	}
	return true;
}

static bool ConDebugClients(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "debug_clients  List authorized debug client IDs.");
		return true;
	}
	if (argv.size() != 1) return false;
	if (ConDebugLocalOnly()) NetworkDebugServerStatus(true);
	return true;
}

static bool ConDebugKick(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "debug_kick <client-id>  Revoke debug access without disconnecting the player.");
		return true;
	}
	if (argv.size() != 2) return false;
	if (!ConDebugLocalOnly()) return true;
	auto id = ParseType<ClientID>(argv[1]);
	if (!id || !NetworkDebugRevoke(*id)) {
		IConsolePrint(CC_ERROR, "No such authorized debug client.");
	} else {
		IConsolePrint(CC_INFO, "Debug access revoked for client #{}.", *id);
	}
	return true;
}

/**********************************
 * Network Core Console Commands
 **********************************/

/**
 * Helper to kick or ban a user.
 * @param arg The client id or IP address.
 * @param ban Whether to ban, when \c false only a kick is performed.
 * @param reason The reason for this action.
 * @return \c true iff the command is handled correctly, i.e. \c false to show a help message.
 */
static bool ConKickOrBan(std::string_view arg, bool ban, std::string_view reason)
{
	uint n;

	if (arg.find_first_of(".:") == std::string::npos) { // banning with ID
		auto client_id = ParseType<ClientID>(arg);
		if (!client_id.has_value()) {
			IConsolePrint(CC_ERROR, "The given client-id is not a valid number.");
			return true;
		}

		/* Don't kill the server, or the client doing the rcon. The latter can't be kicked because
		 * kicking frees closes and subsequently free the connection related instances, which we
		 * would be reading from and writing to after returning. So we would read or write data
		 * from freed memory up till the segfault triggers. */
		if (*client_id == ClientID::Server || *client_id == _redirect_console_to_client) {
			IConsolePrint(CC_ERROR, "You can not {} yourself!", ban ? "ban" : "kick");
			return true;
		}

		NetworkClientInfo *ci = NetworkClientInfo::GetByClientID(*client_id);
		if (ci == nullptr) {
			IConsolePrint(CC_ERROR, "Invalid client-id.");
			return true;
		}

		if (!ban) {
			/* Kick only this client, not all clients with that IP */
			NetworkServerKickClient(*client_id, reason);
			return true;
		}

		/* When banning, kick+ban all clients with that IP */
		n = NetworkServerKickOrBanIP(*client_id, ban, reason);
	} else {
		n = NetworkServerKickOrBanIP(arg, ban, reason);
	}

	if (n == 0) {
		IConsolePrint(CC_DEFAULT, ban ? "Client not online, address added to banlist." : "Client not found.");
	} else {
		IConsolePrint(CC_DEFAULT, "{}ed {} client(s).", ban ? "Bann" : "Kick", n);
	}

	return true;
}

/** Kick a user from a network game. @copydoc IConsoleCmdProc */
static bool ConKick(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Kick a client from a network game. Usage: 'kick <ip | client-id> [<kick-reason>]'.");
		IConsolePrint(CC_HELP, "For client-id's, see the command 'clients'.");
		return true;
	}

	if (argv.size() != 2 && argv.size() != 3) return false;

	/* No reason supplied for kicking */
	if (argv.size() == 2) return ConKickOrBan(argv[1], false, {});

	/* Reason for kicking supplied */
	size_t kick_message_length = argv[2].size();
	if (kick_message_length >= 255) {
		IConsolePrint(CC_ERROR, "Maximum kick message length is 254 characters. You entered {} characters.", kick_message_length);
		return false;
	} else {
		return ConKickOrBan(argv[1], false, argv[2]);
	}
}

/** Ban a user from a network game. @copydoc IConsoleCmdProc */
static bool ConBan(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Ban a client from a network game. Usage: 'ban <ip | client-id> [<ban-reason>]'.");
		IConsolePrint(CC_HELP, "For client-id's, see the command 'clients'.");
		IConsolePrint(CC_HELP, "If the client is no longer online, you can still ban their IP.");
		return true;
	}

	if (argv.size() != 2 && argv.size() != 3) return false;

	/* No reason supplied for kicking */
	if (argv.size() == 2) return ConKickOrBan(argv[1], true, {});

	/* Reason for kicking supplied */
	size_t kick_message_length = argv[2].size();
	if (kick_message_length >= 255) {
		IConsolePrint(CC_ERROR, "Maximum kick message length is 254 characters. You entered {} characters.", kick_message_length);
		return false;
	} else {
		return ConKickOrBan(argv[1], true, argv[2]);
	}
}

/** Unban a user from a network game. @copydoc IConsoleCmdProc */
static bool ConUnBan(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Unban a client from a network game. Usage: 'unban <ip | banlist-index>'.");
		IConsolePrint(CC_HELP, "For a list of banned IP's, see the command 'banlist'.");
		return true;
	}

	if (argv.size() != 2) return false;

	/* Try by IP. */
	uint index;
	for (index = 0; index < _network_ban_list.size(); index++) {
		if (_network_ban_list[index] == argv[1]) break;
	}

	/* Try by index. */
	if (index >= _network_ban_list.size()) {
		index = ParseInteger(argv[1]).value_or(0) - 1U; // let it wrap
	}

	if (index < _network_ban_list.size()) {
		IConsolePrint(CC_DEFAULT, "Unbanned {}.", _network_ban_list[index]);
		_network_ban_list.erase(_network_ban_list.begin() + index);
	} else {
		IConsolePrint(CC_DEFAULT, "Invalid list index or IP not in ban-list.");
		IConsolePrint(CC_DEFAULT, "For a list of banned IP's, see the command 'banlist'.");
	}

	return true;
}

/** Show the list of banned clients. @copydoc IConsoleCmdProc */
static bool ConBanList(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List the IP's of banned clients: Usage 'banlist'.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "Banlist:");

	uint i = 1;
	for (const auto &entry : _network_ban_list) {
		IConsolePrint(CC_DEFAULT, "  {}) {}", i, entry);
		i++;
	}

	return true;
}

/** Manually pause the game. @copydoc IConsoleCmdProc */
static bool ConPauseGame(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Pause a network game. Usage: 'pause'.");
		return true;
	}

	if (_game_mode == GameMode::Menu) {
		IConsolePrint(CC_ERROR, "This command is only available in-game and in the editor.");
		return true;
	}

	if (!_pause_mode.Test(PauseMode::Normal)) {
		Command<Commands::Pause>::Post(PauseMode::Normal, true);
		if (!_networking) IConsolePrint(CC_DEFAULT, "Game paused.");
	} else {
		IConsolePrint(CC_DEFAULT, "Game is already paused.");
	}

	return true;
}

/** Manually unpause the game. @copydoc IConsoleCmdProc */
static bool ConUnpauseGame(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Unpause a network game. Usage: 'unpause'.");
		return true;
	}

	if (_game_mode == GameMode::Menu) {
		IConsolePrint(CC_ERROR, "This command is only available in-game and in the editor.");
		return true;
	}

	if (_pause_mode.Test(PauseMode::Normal)) {
		Command<Commands::Pause>::Post(PauseMode::Normal, false);
		if (!_networking) IConsolePrint(CC_DEFAULT, "Game unpaused.");
	} else if (_pause_mode.Test(PauseMode::Error)) {
		IConsolePrint(CC_DEFAULT, "Game is in error state and cannot be unpaused via console.");
	} else if (_pause_mode.Any()) {
		IConsolePrint(CC_DEFAULT, "Game cannot be unpaused manually; disable pause_on_join/min_active_clients.");
	} else {
		IConsolePrint(CC_DEFAULT, "Game is already unpaused.");
	}

	return true;
}

static bool ConStepGame(std::span<std::string_view> argv)
{
	if (argv.empty() || argv.size() > 2) {
		IConsolePrint(CC_HELP, "Advances the game for a certain amount of ticks (default 1). Usage: 'step [n]'");
		return true;
	}
	uint32_t n = 1;
	if (argv.size() > 1) {
		n = ParseInteger(argv[1]).value_or(0);
	}

	extern void UnpauseStepGame(uint32_t steps);
	UnpauseStepGame(n);

	return true;
}

/** Run a console command on the server. @copydoc IConsoleCmdProc */
static bool ConRcon(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Remote control the server from another client. Usage: 'rcon <password> <command>'.");
		IConsolePrint(CC_HELP, "Remember to enclose the command in quotes, otherwise only the first parameter is sent.");
		IConsolePrint(CC_HELP, "When your client's public key is in the 'authorized keys' for 'rcon', '*' may be used instead of the password.");
		return true;
	}

	if (argv.size() < 3) return false;

	if (_network_server) {
		IConsoleCmdExec(argv[2]);
	} else {
		NetworkClientSendRcon(argv[1], argv[2]);
	}
	return true;
}

static bool ConSettingsAccess(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Enable changing game settings from this client. Usage: 'settings_access <password>'");
		IConsolePrint(CC_HELP, "Send an empty password \"\" to drop access");
		IConsolePrint(CC_HELP, "When your client's public key is in the 'authorized keys' for 'settings', the password is not checked and may be '*'.");
		return true;
	}

	if (argv.size() < 2) return false;

	if (!_network_server) {
		NetworkClientSendSettingsPassword(argv[1]);
	}
	return true;
}

/** Get the status of connected clients. @copydoc IConsoleCmdProc */
static bool ConStatus(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List the status of all clients connected to the server. Usage 'status'.");
		return true;
	}

	NetworkServerShowStatusToConsole();
	return true;
}

/** Get information like client/company count/limits for the server. @copydoc IConsoleCmdProc */
static bool ConServerInfo(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List current and maximum client/company limits. Usage 'server_info'.");
		IConsolePrint(CC_HELP, "You can change these values by modifying settings 'network.max_clients' and 'network.max_companies'.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "Invite code:                {}", _network_server_invite_code);
	IConsolePrint(CC_DEFAULT, "Current/maximum clients:    {:3d}/{:3d}", _network_game_info.clients_on, _settings_client.network.max_clients);
	IConsolePrint(CC_DEFAULT, "Current/maximum companies:  {:3d}/{:3d}", Company::GetNumItems(), _settings_client.network.max_companies);
	IConsolePrint(CC_DEFAULT, "Current spectators:         {:3d}", NetworkSpectatorCount());

	return true;
}

/** Change the name of a client. @copydoc IConsoleCmdProc */
static bool ConClientNickChange(std::span<std::string_view> argv)
{
	if (argv.size() != 3) {
		IConsolePrint(CC_HELP, "Change the nickname of a connected client. Usage: 'client_name <client-id> <new-name>'.");
		IConsolePrint(CC_HELP, "For client-id's, see the command 'clients'.");
		return true;
	}

	auto client_id = ParseType<ClientID>(argv[1]);
	if (!client_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given client-id is not a valid number.");
		return true;
	}

	if (*client_id == ClientID::Server) {
		IConsolePrint(CC_ERROR, "Please use the command 'name' to change your own name!");
		return true;
	}

	if (NetworkClientInfo::GetByClientID(*client_id) == nullptr) {
		IConsolePrint(CC_ERROR, "Invalid client-id.");
		return true;
	}

	std::string client_name{StrTrimView(argv[2], StringConsumer::WHITESPACE_NO_NEWLINE)};
	if (!NetworkIsValidClientName(client_name)) {
		IConsolePrint(CC_ERROR, "Cannot give a client an empty name.");
		return true;
	}

	if (!NetworkServerChangeClientName(*client_id, client_name)) {
		IConsolePrint(CC_ERROR, "Cannot give a client a duplicate name.");
	}

	return true;
}

/**
 * Helper to parse a company ID. Note that 'Company #1' has ID 0.
 * @param arg The string to get the company ID from.
 * @return The company's ID, or std::nullopt when no valid ID was found.
 */
static std::optional<CompanyID> ParseCompanyID(std::string_view arg)
{
	auto company_id = ParseType<CompanyID>(arg);
	if (company_id.has_value() && *company_id <= MAX_COMPANIES) return static_cast<CompanyID>(*company_id - 1);
	return company_id;
}

/** As client, join a company. @copydoc IConsoleCmdProc */
static bool ConJoinCompany(std::span<std::string_view> argv)
{
	if (argv.size() < 2) {
		IConsolePrint(CC_HELP, "Request joining another company. Usage: 'join <company-id> [<password>]'.");
		IConsolePrint(CC_HELP, "For valid company-id see company list, use 255 for spectator.");
		return true;
	}

	auto company_id = ParseCompanyID(argv[1]);
	if (!company_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	if (!_networking) {
		/* Check we have a valid company id! */
		if (!Company::IsValidID(*company_id)) {
			IConsolePrint(CC_ERROR, "Company does not exist. Company-id must be between 1 and {}.", MAX_COMPANIES);
			return true;
		}

		OrderBackup::Reset();
		SetLocalCompany(*company_id);
		_cheats.switch_company.been_used = true;
		return true;
	}

	const NetworkClientInfo *info = NetworkClientInfo::GetByClientID(_network_own_client_id);
	if (info == nullptr) {
		IConsolePrint(CC_ERROR, "You have not joined the game yet!");
		return true;
	}

	/* Check we have a valid company id! */
	if (!Company::IsValidID(*company_id) && *company_id != COMPANY_SPECTATOR) {
		IConsolePrint(CC_ERROR, "Company does not exist. Company-id must be between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	if (info->client_playas == *company_id) {
		IConsolePrint(CC_ERROR, "You are already there!");
		return true;
	}

	if (*company_id != COMPANY_SPECTATOR && !Company::IsHumanID(*company_id)) {
		IConsolePrint(CC_ERROR, "Cannot join AI company.");
		return true;
	}

	/* Check if the company requires a password */
	if (NetworkCompanyIsPassworded(*company_id) && argv.size() < 3) {
		IConsolePrint(CC_ERROR, "Company {} requires a password to join.", *company_id + 1);
		return true;
	}

	/* non-dedicated server may just do the move! */
	if (_network_server) {
		NetworkServerDoMove(ClientID::Server, *company_id);
	} else {
		NetworkClientRequestMove(*company_id, NetworkCompanyIsPassworded(*company_id) ? argv[2] : "");
	}

	return true;
}

/** Move a client to a specific company. @copydoc IConsoleCmdProc */
static bool ConMoveClient(std::span<std::string_view> argv)
{
	if (argv.size() < 3) {
		IConsolePrint(CC_HELP, "Move a client to another company. Usage: 'move <client-id> <company-id>'.");
		IConsolePrint(CC_HELP, "For valid client-id see 'clients', for valid company-id see 'companies', use 255 for moving to spectators.");
		return true;
	}

	auto client_id = ParseType<ClientID>(argv[1]);
	if (!client_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given client-id is not a valid number.");
		return true;
	}
	const NetworkClientInfo *ci = NetworkClientInfo::GetByClientID(*client_id);

	auto company_id = ParseCompanyID(argv[2]);
	if (!company_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	/* check the client exists */
	if (ci == nullptr) {
		IConsolePrint(CC_ERROR, "Invalid client-id, check the command 'clients' for valid client-id's.");
		return true;
	}

	if (!Company::IsValidID(*company_id) && *company_id != COMPANY_SPECTATOR) {
		IConsolePrint(CC_ERROR, "Company does not exist. Company-id must be between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	if (*company_id != COMPANY_SPECTATOR && !Company::IsHumanID(*company_id)) {
		IConsolePrint(CC_ERROR, "You cannot move clients to AI companies.");
		return true;
	}

	if (ci->client_id == ClientID::Server && _network_dedicated) {
		IConsolePrint(CC_ERROR, "You cannot move the server!");
		return true;
	}

	if (ci->client_playas == *company_id) {
		IConsolePrint(CC_ERROR, "You cannot move someone to where they already are!");
		return true;
	}

	/* we are the server, so force the update */
	NetworkServerDoMove(ci->client_id, *company_id);

	return true;
}

/** Remove a company from the game. @copydoc IConsoleCmdProc */
static bool ConResetCompany(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Remove an idle company from the game. Usage: 'reset_company <company-id>'.");
		IConsolePrint(CC_HELP, "For company-id's, see the list of companies from the dropdown menu. Company 1 is 1, etc.");
		return true;
	}

	if (argv.size() != 2) return false;

	auto index = ParseCompanyID(argv[1]);
	if (!index.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	/* Check valid range */
	if (!Company::IsValidID(*index)) {
		IConsolePrint(CC_ERROR, "Company does not exist. company-id must be between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	if (!Company::IsHumanID(*index)) {
		IConsolePrint(CC_ERROR, "Company is owned by an AI.");
		return true;
	}

	if (NetworkCompanyHasClients(*index)) {
		IConsolePrint(CC_ERROR, "Cannot remove company: a client is connected to that company.");
		return false;
	}
	const NetworkClientInfo *ci = NetworkClientInfo::GetByClientID(ClientID::Server);
	assert(ci != nullptr);
	if (ci->client_playas == *index) {
		IConsolePrint(CC_ERROR, "Cannot remove company: the server is connected to that company.");
		return true;
	}

	/* It is safe to remove this company */
	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::Delete, *index, CompanyRemoveReason::Manual, ClientID::Invalid, {});
	IConsolePrint(CC_DEFAULT, "Company deleted.");

	return true;
}

static bool ConOfferCompanySale(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Offer a company for sale. Usage: 'offer_company_sale <company-id>'");
		IConsolePrint(CC_HELP, "For company-id's, see the list of companies from the dropdown menu. Company 1 is 1, etc.");
		return true;
	}

	if (argv.size() != 2) return false;

	auto index = ParseCompanyID(argv[1]);
	if (!index.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	/* Check valid range */
	if (!Company::IsValidID(*index)) {
		IConsolePrint(CC_ERROR, "Company does not exist. Company-id must be between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::Sale, *index, CompanyRemoveReason::None, ClientID::Invalid, {});
	IConsolePrint(CC_DEFAULT, "Company offered for sale.");

	return true;
}

static bool ConMergeCompanies(std::span<std::string_view> argv)
{
	if (argv.size() != 3) {
		IConsolePrint(CC_HELP, "Merge two companies together. Usage: 'merge_companies <main-company-id> <to-merge-company-id>'");
		IConsolePrint(CC_HELP, "The first company ID <main-company-id> will be left with the combined assets of both companies.");
		IConsolePrint(CC_HELP, "The second company ID <to-merge-company-id> will be removed, with all assets transferred to the first company ID.");
		IConsolePrint(CC_HELP, "For company-id's, see the list of companies from the dropdown menu. Company 1 is 1, etc.");
		return true;
	}

	auto main_company = ParseCompanyID(argv[1]);
	auto to_merge_company = ParseCompanyID(argv[2]);
	if (!main_company.has_value() || !to_merge_company.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	/* Check valid range */
	if (!Company::IsValidID(*main_company)) {
		IConsolePrint(CC_ERROR, "Main company does not exist. Company-id must be between 1 and {}.", MAX_COMPANIES);
		return true;
	}
	if (!Company::IsValidID(*to_merge_company)) {
		IConsolePrint(CC_ERROR, "Company to merge does not exist. Company-id must be between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::Merge, *main_company, CompanyRemoveReason::None, ClientID::Invalid, *to_merge_company);
	IConsolePrint(CC_DEFAULT, "Companies merged.");

	return true;
}

/** List the clients. @copydoc IConsoleCmdProc */
static bool ConNetworkClients(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Get a list of connected clients including their ID, name, company-id, and IP. Usage: 'clients'.");
		return true;
	}

	NetworkPrintClients();

	return true;
}

/** Connect to the last client you were connected to. @copydoc IConsoleCmdProc */
static bool ConNetworkReconnect(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Reconnect to server to which you were connected last time. Usage: 'reconnect [<company-id>]'.");
		IConsolePrint(CC_HELP, "Company 255 is spectator (default, if not specified), 254 means creating new company.");
		IConsolePrint(CC_HELP, "All others are a certain company with Company 1 being #1.");
		return true;
	}

	CompanyID playas = COMPANY_SPECTATOR;
	if (argv.size() >= 2) {
		auto company_id = ParseCompanyID(argv[1]);
		if (!company_id.has_value()) {
			IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
			return true;
		}
		if (*company_id >= MAX_COMPANIES && *company_id != COMPANY_NEW_COMPANY && *company_id != COMPANY_SPECTATOR) return false;
		playas = *company_id;
	}

	if (_settings_client.network.last_joined.empty()) {
		IConsolePrint(CC_DEFAULT, "No server for reconnecting.");
		return true;
	}

	/* Don't resolve the address first, just print it directly as it comes from the config file. */
	IConsolePrint(CC_DEFAULT, "Reconnecting to {} ...", _settings_client.network.last_joined);

	return NetworkClientConnectGame(_settings_client.network.last_joined, playas);
}

/** Connect to a specific server. @copydoc IConsoleCmdProc */
static bool ConNetworkConnect(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Connect to a remote OTTD server and join the game. Usage: 'connect <ip>'.");
		IConsolePrint(CC_HELP, "IP can contain port and company: 'IP[:Port][#Company]', eg: 'server.ottd.org:443#2'.");
		IConsolePrint(CC_HELP, "Company #255 is spectator all others are a certain company with Company 1 being #1.");
		return true;
	}

	if (argv.size() < 2) return false;

	return NetworkClientConnectGame(argv[1], COMPANY_NEW_COMPANY);
}

/*********************************
 *  script file console commands
 *********************************/

/** Run a local script file. @copydoc IConsoleCmdProc */
static bool ConExec(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Execute a local script file. Usage: 'exec <script> [0]'.");
		IConsolePrint(CC_HELP, "By passing '0' after the script name, no warning about a missing script file will be shown.");
		return true;
	}

	if (argv.size() < 2) return false;

	auto script_file = FioFOpenFile(argv[1], "r", Subdirectory::Base);

	if (!script_file.has_value()) {
		if (argv.size() == 2 || argv[2] != "0") IConsolePrint(CC_ERROR, "Script file '{}' not found.", argv[1]);
		return true;
	}

	if (_script_current_depth == 11) {
		IConsolePrint(CC_ERROR, "Maximum 'exec' depth reached; script A is calling script B is calling script C ... more than 10 times.");
		return true;
	}

	_script_current_depth++;
	uint script_depth = _script_current_depth;

	char buffer[ICON_CMDLN_SIZE];
	while (fgets(buffer, sizeof(buffer), *script_file) != nullptr) {
		/* Remove newline characters from the executing script */
		std::string_view cmdline{buffer};
		auto last_non_newline = cmdline.find_last_not_of("\r\n");
		if (last_non_newline != std::string_view::npos) cmdline = cmdline.substr(0, last_non_newline + 1);

		IConsoleCmdExec(cmdline);
		/* Ensure that we are still on the same depth or that we returned via 'return'. */
		assert(_script_current_depth == script_depth || _script_current_depth == script_depth - 1);

		/* The 'return' command was executed. */
		if (_script_current_depth == script_depth - 1) break;
	}

	if (ferror(*script_file) != 0) {
		IConsolePrint(CC_ERROR, "Encountered error while trying to read from script file '{}'.", argv[1]);
	}

	if (_script_current_depth == script_depth) _script_current_depth--;
	return true;
}

/** Schedule the execution of a script. @copydoc IConsoleCmdProc */
static bool ConSchedule(std::span<std::string_view> argv)
{
	if (argv.size() < 3 || std::string_view(argv[1]) != "on-next-calendar-month") {
		IConsolePrint(CC_HELP, "Schedule a local script to execute later. Usage: 'schedule on-next-calendar-month <script>'.");
		return true;
	}

	/* Check if the file exists. It might still go away later, but helpful to show an error now. */
	if (!FioCheckFileExists(argv[2], Subdirectory::Base)) {
		IConsolePrint(CC_ERROR, "Script file '{}' not found.", argv[2]);
		return true;
	}

	/* We only support a single script scheduled, so we tell the user what's happening if there was already one. */
	std::string_view filename = std::string_view(argv[2]);
	if (!_scheduled_monthly_script.empty() && filename == _scheduled_monthly_script) {
		IConsolePrint(CC_INFO, "Script file '{}' was already scheduled to execute at the start of next calendar month.", filename);
	} else if (!_scheduled_monthly_script.empty() && filename != _scheduled_monthly_script) {
		IConsolePrint(CC_INFO, "Script file '{}' scheduled to execute at the start of next calendar month, replacing the previously scheduled script file '{}'.", filename, _scheduled_monthly_script);
	} else {
		IConsolePrint(CC_INFO, "Script file '{}' scheduled to execute at the start of next calendar month.", filename);
	}

	/* Store the filename to be used by _schedule_timer on the start of next calendar month. */
	_scheduled_monthly_script = filename;

	return true;
}

/** End the execution of the current script. @copydoc IConsoleCmdProc */
static bool ConReturn(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Stop executing a running script. Usage: 'return'.");
		return true;
	}

	_script_current_depth--;
	return true;
}

/*****************************
 *  default console commands
 ******************************/
extern bool CloseConsoleLogIfActive();
extern std::span<const GRFFile> GetAllGRFFiles();
extern void ConPrintFramerate(); // framerate_gui.cpp
extern void ShowFramerateWindow();

/** Enable or disable logging of console output. @copydoc IConsoleCmdProc */
static bool ConScript(std::span<std::string_view> argv)
{
	extern std::optional<FileHandle> _iconsole_output_file;

	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Start or stop logging console output to a file. Usage: 'script <filename>'.");
		IConsolePrint(CC_HELP, "If filename is omitted, a running log is stopped if it is active.");
		return true;
	}

	if (!CloseConsoleLogIfActive()) {
		if (argv.size() < 2) return false;

		_iconsole_output_file = FileHandle::Open(std::string(argv[1]), "ab");
		if (!_iconsole_output_file.has_value()) {
			IConsolePrint(CC_ERROR, "Could not open console log file '{}'.", argv[1]);
		} else {
			IConsolePrint(CC_INFO, "Console log output started to '{}'.", argv[1]);
		}
	}

	return true;
}

/** Simply print the arguments. @copydoc IConsoleCmdProc */
static bool ConEcho(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Print back the first argument to the console. Usage: 'echo <arg>'.");
		return true;
	}

	if (argv.size() < 2) return false;
	IConsolePrint(CC_DEFAULT, "{}", argv[1]);
	return true;
}

/** Print the arguments in a particular colour. @copydoc IConsoleCmdProc */
static bool ConEchoC(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Print back the first argument to the console in a given colour. Usage: 'echoc <colour> <arg2>'.");
		return true;
	}

	if (argv.size() < 3) return false;

	auto colour = ParseInteger(argv[1]);
	if (!colour.has_value() || !IsInsideMM(*colour, to_underlying(TextColour::Begin), to_underlying(TextColour::End))) {
		IConsolePrint(CC_ERROR, "The colour must be a number between {} and {}.", TextColour::Begin, to_underlying(TextColour::End) - 1);
		return true;
	}

	IConsolePrint(static_cast<TextColour>(*colour), "{}", argv[2]);
	return true;
}

/** Start/create a new game. @copydoc IConsoleCmdProc */
static bool ConNewGame(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Start a new game. Usage: 'newgame [seed]'.");
		IConsolePrint(CC_HELP, "The server can force a new game using 'newgame'; any client joined will rejoin after the server is done generating the new game.");
		return true;
	}

	uint32_t seed = GENERATE_NEW_SEED;
	if (argv.size() >= 2) {
		auto param = ParseInteger(argv[1]);
		if (!param.has_value()) {
			IConsolePrint(CC_ERROR, "The given seed must be a valid number.");
			return true;
		}
		seed = *param;
	}

	StartNewGameWithoutGUI(seed);
	return true;
}

/** Restart the game. @copydoc IConsoleCmdProc */
static bool ConRestart(std::span<std::string_view> argv)
{
	if (argv.empty() || argv.size() > 2) {
		IConsolePrint(CC_HELP, "Restart game. Usage: 'restart [current|newgame]'.");
		IConsolePrint(CC_HELP, "Restarts a game, using either the current or newgame (default) settings.");
		IConsolePrint(CC_HELP, " * if you started from a new game, and your current/newgame settings haven't changed, the game will be identical to when you started it.");
		IConsolePrint(CC_HELP, " * if you started from a savegame / scenario / heightmap, the game might be different, because the current/newgame settings might differ.");
		return true;
	}

	if (argv.size() == 1 || std::string_view(argv[1]) == "newgame") {
		StartNewGameWithoutGUI(_settings_game.game_creation.generation_seed);
	} else {
		_settings_game.game_creation.map_x = Map::LogX();
		_settings_game.game_creation.map_y = Map::LogY();
		_switch_mode = SwitchMode::RestartGame;
	}

	return true;
}

/** Reload a game from the loaded savegame/scenario/heightmap. @copydoc IConsoleCmdProc */
static bool ConReload(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Reload game. Usage: 'reload'.");
		IConsolePrint(CC_HELP, "Reloads a game if loaded via savegame / scenario / heightmap.");
		return true;
	}

	if (_file_to_saveload.ftype.abstract == AbstractFileType::None || _file_to_saveload.ftype.abstract == AbstractFileType::Invalid) {
		IConsolePrint(CC_ERROR, "No game loaded to reload.");
		return true;
	}

	/* Use a switch-mode to prevent copying over newgame settings to active settings. */
	_settings_game.game_creation.map_x = Map::LogX();
	_settings_game.game_creation.map_y = Map::LogY();
	_switch_mode = SwitchMode::ReloadGame;
	return true;
}

/**
 * Print a text buffer line by line to the console. Lines are separated by '\n'.
 * @param full_string The multi-line string to print.
 */
static void PrintLineByLine(std::string_view full_string)
{
	ProcessLineByLine(full_string, [&](std::string_view line) {
		IConsolePrint(CC_DEFAULT, std::string{line});
	});
}

/** List all AI libraries. @copydoc IConsoleCmdProc */
static bool ConListAILibs(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List installed AI libraries. Usage: 'list_ai_libs'.");
		return true;
	}

	PrintLineByLine(AI::GetConsoleLibraryList(true));
	return true;
}

/** List all AI scripts. @copydoc IConsoleCmdProc */
static bool ConListAI(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List installed AIs. Usage: 'list_ai'.");
		return true;
	}

	PrintLineByLine(AI::GetConsoleList(false));
	return true;
}

/** List all game script libraries. @copydoc IConsoleCmdProc */
static bool ConListGameLibs(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List installed Game Script libraries. Usage: 'list_game_libs'.");
		return true;
	}

	PrintLineByLine(Game::GetConsoleLibraryList(true));
	return true;
}

/** List all game scripts. @copydoc IConsoleCmdProc */
static bool ConListGame(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List installed Game Scripts. Usage: 'list_game'.");
		return true;
	}

	PrintLineByLine(Game::GetConsoleList(false));
	return true;
}

/** Start a new AI. @copydoc IConsoleCmdProc */
static bool ConStartAI(std::span<std::string_view> argv)
{
	if (argv.empty() || argv.size() > 3) {
		IConsolePrint(CC_HELP, "Start a new AI. Usage: 'start_ai [<AI>] [<settings>]'.");
		IConsolePrint(CC_HELP, "Start a new AI. If <AI> is given, it starts that specific AI (if found).");
		IConsolePrint(CC_HELP, "If <settings> is given, it is parsed and the AI settings are set to that.");
		return true;
	}

	if (_game_mode != GameMode::Normal) {
		IConsolePrint(CC_ERROR, "AIs can only be managed in a game.");
		return true;
	}

	if (Company::GetNumItems() == CompanyPool::MAX_SIZE) {
		IConsolePrint(CC_ERROR, "Can't start a new AI (no more free slots).");
		return true;
	}
	if (_networking && !_network_server) {
		IConsolePrint(CC_ERROR, "Only the server can start a new AI.");
		return true;
	}
	if (_networking && !_settings_game.ai.ai_in_multiplayer) {
		IConsolePrint(CC_ERROR, "AIs are not allowed in multiplayer by configuration.");
		IConsolePrint(CC_ERROR, "Switch AI -> AI in multiplayer to True.");
		return true;
	}
	if (!AI::CanStartNew()) {
		IConsolePrint(CC_ERROR, "Can't start a new AI.");
		return true;
	}

	int n = 0;
	/* Find the next free slot */
	for (const Company *c : Company::Iterate()) {
		if (c->index != n) break;
		n++;
	}

	AIConfig *config = AIConfig::GetConfig((CompanyID)n);
	if (argv.size() >= 2) {
		config->Change(argv[1], -1, false);

		/* If the name is not found, and there is a dot in the name,
		 * try again with the assumption everything right of the dot is
		 * the version the user wants to load. */
		if (!config->HasScript()) {
			StringConsumer consumer{std::string_view{argv[1]}};
			auto name = consumer.ReadUntilChar('.', StringConsumer::SKIP_ONE_SEPARATOR);
			if (consumer.AnyBytesLeft()) {
				auto version = consumer.TryReadIntegerBase<uint32_t>(10);
				if (!version.has_value()) {
					IConsolePrint(CC_ERROR, "The version is not a valid number.");
					return true;
				}
				config->Change(name, *version, true);
			}
		}

		if (!config->HasScript()) {
			IConsolePrint(CC_ERROR, "Failed to load the specified AI.");
			return true;
		}
		if (argv.size() == 3) {
			config->StringToSettings(argv[2]);
		}
	}

	/* Start a new AI company */
	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::NewAI, CompanyID::Invalid(), CompanyRemoveReason::None, ClientID::Invalid, {});

	return true;
}

/** Reload/restart an AI. @copydoc IConsoleCmdProc */
static bool ConReloadAI(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Reload an AI. Usage: 'reload_ai <company-id>'.");
		IConsolePrint(CC_HELP, "Reload the AI with the given company id. For company-id's, see the list of companies from the dropdown menu. Company 1 is 1, etc.");
		return true;
	}

	if (_game_mode != GameMode::Normal) {
		IConsolePrint(CC_ERROR, "AIs can only be managed in a game.");
		return true;
	}

	if (_networking && !_network_server) {
		IConsolePrint(CC_ERROR, "Only the server can reload an AI.");
		return true;
	}

	auto company_id = ParseCompanyID(argv[1]);
	if (!company_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	if (!Company::IsValidID(*company_id)) {
		IConsolePrint(CC_ERROR, "Unknown company. Company range is between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	/* In singleplayer mode the player can be in an AI company, after cheating or loading network save with an AI in first slot. */
	if (Company::IsHumanID(*company_id) || *company_id == _local_company) {
		IConsolePrint(CC_ERROR, "Company is not controlled by an AI.");
		return true;
	}

	/* First kill the company of the AI, then start a new one. This should start the current AI again */
	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::Delete, *company_id, CompanyRemoveReason::Manual, ClientID::Invalid, {});
	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::NewAI, *company_id, CompanyRemoveReason::None, ClientID::Invalid, {});
	IConsolePrint(CC_DEFAULT, "AI reloaded.");

	return true;
}

/** Stop a currently running AI. @copydoc IConsoleCmdProc */
static bool ConStopAI(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Stop an AI. Usage: 'stop_ai <company-id>'.");
		IConsolePrint(CC_HELP, "Stop the AI with the given company id. For company-id's, see the list of companies from the dropdown menu. Company 1 is 1, etc.");
		return true;
	}

	if (_game_mode != GameMode::Normal) {
		IConsolePrint(CC_ERROR, "AIs can only be managed in a game.");
		return true;
	}

	if (_networking && !_network_server) {
		IConsolePrint(CC_ERROR, "Only the server can stop an AI.");
		return true;
	}

	auto company_id = ParseCompanyID(argv[1]);
	if (!company_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	if (!Company::IsValidID(*company_id)) {
		IConsolePrint(CC_ERROR, "Unknown company. Company range is between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	/* In singleplayer mode the player can be in an AI company, after cheating or loading network save with an AI in first slot. */
	if (Company::IsHumanID(*company_id) || *company_id == _local_company) {
		IConsolePrint(CC_ERROR, "Company is not controlled by an AI.");
		return true;
	}

	/* Now kill the company of the AI. */
	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::Delete, *company_id, CompanyRemoveReason::Manual, ClientID::Invalid, {});
	IConsolePrint(CC_DEFAULT, "AI stopped, company deleted.");

	return true;
}

/** Rescan the folder structure for new/changed AIs and libraries. @copydoc IConsoleCmdProc */
static bool ConRescanAI(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Rescan the AI dir for scripts. Usage: 'rescan_ai'.");
		return true;
	}

	if (_networking && !_network_server) {
		IConsolePrint(CC_ERROR, "Only the server can rescan the AI dir for scripts.");
		return true;
	}

	AI::Rescan();

	return true;
}

/** Rescan the folder structure for new/changed game scripts and libraries. @copydoc IConsoleCmdProc */
static bool ConRescanGame(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Rescan the Game Script dir for scripts. Usage: 'rescan_game'.");
		return true;
	}

	if (_networking && !_network_server) {
		IConsolePrint(CC_ERROR, "Only the server can rescan the Game Script dir for scripts.");
		return true;
	}

	Game::Rescan();

	return true;
}

/** Rescan the folder structure for new/changed NewGRFs. @copydoc IConsoleCmdProc */
static bool ConRescanNewGRF(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Rescan the data dir for NewGRFs. Usage: 'rescan_newgrf'.");
		return true;
	}

	if (!RequestNewGRFScan()) {
		IConsolePrint(CC_ERROR, "NewGRF scanning is already running. Please wait until completed to run again.");
	}

	return true;
}

/** Get the seed that was used to create this game. @copydoc IConsoleCmdProc */
static bool ConGetSeed(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Returns the seed used to create this game. Usage: 'getseed'.");
		IConsolePrint(CC_HELP, "The seed can be used to reproduce the exact same map as the game started with.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "Generation Seed: {}", _settings_game.game_creation.generation_seed);
	return true;
}

/** Get the current game date. @copydoc IConsoleCmdProc */
static bool ConGetDate(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Returns the current date (year-month-day) of the game. Usage: 'getdate'.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "Date: {:04}-{:02}-{:02}", CalTime::CurYear(), CalTime::CurMonth() + 1, CalTime::CurDay());
	return true;
}

/** Get the current system date. @copydoc IConsoleCmdProc */
static bool ConGetSysDate(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Returns the current date (year-month-day) of your system. Usage: 'getsysdate'.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "System Date: {}", LocalTime::FormatArg("%Y-%m-%d %H:%M:%S"));
	return true;
}

/** Create an alias for a command. @copydoc IConsoleCmdProc */
static bool ConAlias(std::span<std::string_view> argv)
{
	IConsoleAlias *alias;

	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Add a new alias, or redefine the behaviour of an existing alias . Usage: 'alias <name> <command>'.");
		return true;
	}

	if (argv.size() < 3) return false;

	alias = IConsole::AliasGet(std::string(argv[1]));
	if (alias == nullptr) {
		IConsole::AliasRegister(std::string(argv[1]), argv[2]);
	} else {
		alias->cmdline = argv[2];
	}
	return true;
}

/** Make a screenshot. @copydoc IConsoleCmdProc */
static bool ConScreenShot(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Create a screenshot of the game. Usage: 'screenshot [viewport | normal | big | giant | world | heightmap | minimap] [no_con] [size <width> <height>] [<filename>]'.");
		IConsolePrint(CC_HELP, "  'viewport' (default) makes a screenshot of the current viewport (including menus, windows).");
		IConsolePrint(CC_HELP, "  'normal' makes a screenshot of the visible area.");
		IConsolePrint(CC_HELP, "  'big' makes a zoomed-in screenshot of the visible area.");
		IConsolePrint(CC_HELP, "  'giant' makes a screenshot of the whole map using the default zoom level.");
		IConsolePrint(CC_HELP, "  'world' makes a screenshot of the whole map using the current zoom level.");
		IConsolePrint(CC_HELP, "  'heightmap' makes a heightmap screenshot of the map that can be loaded in as heightmap.");
		IConsolePrint(CC_HELP, "  'minimap' makes a top-viewed minimap screenshot of the whole world which represents one tile by one pixel.");
		IConsolePrint(CC_HELP, "  'topography' makes a top-viewed topography screenshot of the whole world which represents one tile by one pixel.");
		IConsolePrint(CC_HELP, "  'industry' makes a top-viewed industries screenshot of the whole world which represents one tile by one pixel.");
		IConsolePrint(CC_HELP, "  'no_con' hides the console to create the screenshot (only useful in combination with 'viewport').");
		IConsolePrint(CC_HELP, "  'size' sets the width and height of the viewport to make a screenshot of (only useful in combination with 'normal' or 'big').");
		IConsolePrint(CC_HELP, "  A filename ending in # will prevent overwriting existing files and will number files counting upwards.");
		return true;
	}

	if (argv.size() > 7) return false;

	ScreenshotType type = SC_VIEWPORT;
	uint32_t width = 0;
	uint32_t height = 0;
	std::string name{};
	uint32_t arg_index = 1;

	if (argv.size() > arg_index) {
		if (argv[arg_index] == "viewport") {
			type = SC_VIEWPORT;
			arg_index += 1;
		} else if (argv[arg_index] == "normal") {
			type = SC_DEFAULTZOOM;
			arg_index += 1;
		} else if (argv[arg_index] == "big") {
			type = SC_ZOOMEDIN;
			arg_index += 1;
		} else if (argv[arg_index] == "giant") {
			type = SC_WORLD;
			arg_index += 1;
		} else if (argv[arg_index] == "world") {
			type = SC_WORLD_ZOOM;
			arg_index += 1;
		} else if (argv[arg_index] == "heightmap") {
			type = SC_HEIGHTMAP;
			arg_index += 1;
		} else if (argv[arg_index] == "minimap") {
			type = SC_MINIMAP;
			arg_index += 1;
		} else if (argv[arg_index] == "topography") {
			type = SC_TOPOGRAPHY;
			arg_index += 1;
		} else if (argv[arg_index] == "industry") {
			type = SC_INDUSTRY;
			arg_index += 1;
		}
	}

	if (argv.size() > arg_index && argv[arg_index] == "no_con") {
		if (type != SC_VIEWPORT) {
			IConsolePrint(CC_ERROR, "'no_con' can only be used in combination with 'viewport'.");
			return true;
		}
		IConsoleClose();
		arg_index += 1;
	}

	if (argv.size() > arg_index + 2 && argv[arg_index] == "size") {
		/* size <width> <height> */
		if (type != SC_DEFAULTZOOM && type != SC_ZOOMEDIN) {
			IConsolePrint(CC_ERROR, "'size' can only be used in combination with 'normal' or 'big'.");
			return true;
		}
		auto t = ParseInteger(argv[arg_index + 1]);
		if (!t.has_value()) {
			IConsolePrint(CC_ERROR, "Invalid width '{}'", argv[arg_index + 1]);
			return true;
		}
		width = *t;

		t = ParseInteger(argv[arg_index + 2]);
		if (!t.has_value()) {
			IConsolePrint(CC_ERROR, "Invalid height '{}'", argv[arg_index + 2]);
			return true;
		}
		height = *t;
		arg_index += 3;
	}

	if (argv.size() > arg_index) {
		/* Last parameter that was not one of the keywords must be the filename. */
		name = argv[arg_index];
		arg_index += 1;
	}

	if (argv.size() > arg_index) {
		/* We have parameters we did not process; means we misunderstood any of the above. */
		return false;
	}

	MakeScreenshot(type, name, width, height);
	return true;
}

static bool ConMinimap(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Create a flat image of the game minimap. Usage: 'minimap [owner] [file name]'");
		IConsolePrint(CC_HELP, "'owner' uses the tile owner to colour the minimap image, this is the only mode at present");
		return true;
	}

	std::string_view name = {};
	if (argv.size() > 1) {
		if (argv[1] != "owner") {
			/* invalid mode */
			return false;
		}
	}
	if (argv.size() > 2) {
		name = argv[2];
	}

	MakeMinimapWorldScreenshot(name);
	return true;
}

/** Get debug information about a command. @copydoc IConsoleCmdProc */
static bool ConInfoCmd(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Print out debugging information about a command. Usage: 'info_cmd <cmd>'.");
		return true;
	}

	if (argv.size() < 2) return false;

	const IConsoleCmd *cmd = IConsole::CmdGet(std::string(argv[1]));
	if (cmd == nullptr) {
		IConsolePrint(CC_ERROR, "The given command was not found.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "Command name: '{}'", cmd->name);

	if (cmd->hook != nullptr) IConsolePrint(CC_DEFAULT, "Command is hooked.");

	return true;
}

/** Change the debug levels of the game. @copydoc IConsoleCmdProc */
static bool ConDebugLevel(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Get/set the default debugging level for the game. Usage: 'debug_level [<level>]'.");
		IConsolePrint(CC_HELP, "Level can be any combination of names, levels. Eg 'net=5 ms=4'. Remember to enclose it in \"'\"s.");
		return true;
	}

	if (argv.size() > 2) return false;

	if (argv.size() == 1) {
		IConsolePrint(CC_DEFAULT, "Current debug-level: '{}'", GetDebugString());
	} else {
		SetDebugString(argv[1], [](std::string_view err) { IConsolePrint(CC_ERROR, std::string{err}); });
	}

	return true;
}

/** Exit the game, i.e. exit the complete application. @copydoc IConsoleCmdProc */
static bool ConExit(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Exit the game. Usage: 'exit'.");
		return true;
	}

	if (_game_mode == GameMode::Normal && _settings_client.gui.autosave_on_exit) DoExitSave();

	_exit_game = true;
	return true;
}

/** Part the game, i.e. go back to the main menu. @copydoc IConsoleCmdProc */
static bool ConPart(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Leave the currently joined/running game (only ingame). Usage: 'part'.");
		return true;
	}

	if (_game_mode != GameMode::Normal) return false;

	if (_network_dedicated) {
		IConsolePrint(CC_ERROR, "A dedicated server can not leave the game.");
		return false;
	}

	_switch_mode = SwitchMode::Menu;
	return true;
}

/** Show generic help and specific help for commands. @copydoc IConsoleCmdProc */
static bool ConHelp(std::span<std::string_view> argv)
{
	if (argv.size() == 2) {
		const IConsoleCmd *cmd;
		const IConsoleAlias *alias;

		cmd = IConsole::CmdGet(std::string(argv[1]));
		if (cmd != nullptr) {
			cmd->proc({});
			return true;
		}

		alias = IConsole::AliasGet(std::string(argv[1]));
		if (alias != nullptr) {
			cmd = IConsole::CmdGet(alias->cmdline);
			if (cmd != nullptr) {
				cmd->proc({});
				return true;
			}
			IConsolePrint(CC_ERROR, "Alias is of special type, please see its execution-line: '{}'.", alias->cmdline);
			return true;
		}

		IConsolePrint(CC_ERROR, "Command not found.");
		return true;
	}

	IConsolePrint(TextColour::LightBlue, " ---- OpenTTD Console Help ---- ");
	IConsolePrint(CC_DEFAULT, " - commands: the command to list all commands is 'list_cmds'.");
	IConsolePrint(CC_DEFAULT, " call commands with '<command> <arg2> <arg3>...'");
	IConsolePrint(CC_DEFAULT, " - to assign strings, or use them as arguments, enclose it within quotes.");
	IConsolePrint(CC_DEFAULT, " like this: '<command> \"string argument with spaces\"'.");
	IConsolePrint(CC_DEFAULT, " - use 'help <command>' to get specific information.");
	IConsolePrint(CC_DEFAULT, " - scroll console output with shift + (up | down | pageup | pagedown).");
	IConsolePrint(CC_DEFAULT, " - scroll console input history with the up or down arrows.");
	IConsolePrint(CC_DEFAULT, "");
	return true;
}

/** List all registered commands that are not hidden. @copydoc IConsoleCmdProc */
static bool ConListCommands(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List all registered commands. Usage: 'list_cmds [<pre-filter>]'.");
		return true;
	}

	for (auto &it : IConsole::Commands()) {
		const IConsoleCmd *cmd = &it.second;
		if (argv.size() <= 1 || cmd->name.find(argv[1]) != std::string::npos) {
			if ((_settings_client.gui.console_show_unlisted || !cmd->unlisted) && (cmd->hook == nullptr || cmd->hook(false) != ConsoleHookResult::Hide)) IConsolePrint(CC_DEFAULT, cmd->name);
		}
	}

	return true;
}

/** List all registered aliases. @copydoc IConsoleCmdProc */
static bool ConListAliases(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List all registered aliases. Usage: 'list_aliases [<pre-filter>]'.");
		return true;
	}

	for (auto &it : IConsole::Aliases()) {
		const IConsoleAlias *alias = &it.second;
		if (argv.size() <= 1 || alias->name.find(argv[1]) != std::string::npos) {
			IConsolePrint(CC_DEFAULT, "{} => {}", alias->name, alias->cmdline);
		}
	}

	return true;
}

/** List all companies. @copydoc IConsoleCmdProc */
static bool ConCompanies(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List the details of all companies in the game. Usage 'companies'.");
		return true;
	}

	for (const Company *c : Company::Iterate()) {
		/* Grab the company name */
		std::string company_name = GetString(STR_COMPANY_NAME, c->index);

		const char *password_state = "";
		if (c->is_ai) {
			password_state = "AI";
		} else if (_network_server) {
			password_state = _network_company_states[c->index].password.empty() ? "unprotected" : "protected";
		}

		std::string colour = GetString(STR_COLOUR_DARK_BLUE + to_underlying(_company_colours[c->index]));
		IConsolePrint(CC_INFO, "#:{}({}) Company Name: '{}'  Year Founded: {}  Age: {}  Money: {}  Loan: {}  Value: {}  (T:{}, R:{}, P:{}, S:{}) {}",
			c->index + 1, colour, company_name,
			c->InauguratedDisplayYear(), c->age_years, (int64_t)c->money, (int64_t)c->current_loan, (int64_t)CalculateCompanyValue(c),
			c->group_all[VehicleType::Train].num_vehicle,
			c->group_all[VehicleType::Road].num_vehicle,
			c->group_all[VehicleType::Aircraft].num_vehicle,
			c->group_all[VehicleType::Ship].num_vehicle,
			password_state);
	}

	return true;
}

/** Say something to all clients in a network game. @copydoc IConsoleCmdProc */
static bool ConSay(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Chat to your fellow players in a multiplayer game. Usage: 'say \"<msg>\"'.");
		return true;
	}

	if (argv.size() != 2) return false;

	if (!_network_server) {
		NetworkClientSendChat(NetworkAction::ChatBroadcast, NetworkChatDestinationType::Broadcast, 0 /* param does not matter */, argv[1]);
	} else {
		bool from_admin = (_redirect_console_to_admin < AdminID::Invalid());
		NetworkServerSendChat(NetworkAction::ChatBroadcast, NetworkChatDestinationType::Broadcast, 0, argv[1], ClientID::Server, from_admin);
	}

	return true;
}

/** Say something to all clients in your company in a network game. @copydoc IConsoleCmdProc */
static bool ConSayCompany(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Chat to a certain company in a multiplayer game. Usage: 'say_company <company-no> \"<msg>\"'.");
		IConsolePrint(CC_HELP, "CompanyNo is the company that plays as company <companyno>, 1 through max_companies.");
		return true;
	}

	if (argv.size() != 3) return false;

	auto company_id = ParseCompanyID(argv[1]);
	if (!company_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given company-id is not a valid number.");
		return true;
	}

	if (!Company::IsValidID(*company_id)) {
		IConsolePrint(CC_DEFAULT, "Unknown company. Company range is between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	if (!_network_server) {
		NetworkClientSendChat(NetworkAction::ChatTeam, NetworkChatDestinationType::Team, company_id->base(), argv[2]);
	} else {
		bool from_admin = (_redirect_console_to_admin < AdminID::Invalid());
		NetworkServerSendChat(NetworkAction::ChatTeam, NetworkChatDestinationType::Team, company_id->base(), argv[2], ClientID::Server, from_admin);
	}

	return true;
}

/** Say something to a specific client in a network game. @copydoc IConsoleCmdProc */
static bool ConSayClient(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Chat to a certain client in a multiplayer game. Usage: 'say_client <client-id> \"<msg>\"'.");
		IConsolePrint(CC_HELP, "For client-id's, see the command 'clients'.");
		return true;
	}

	if (argv.size() != 3) return false;

	auto client_id = ParseType<ClientID>(argv[1]);
	if (!client_id.has_value()) {
		IConsolePrint(CC_ERROR, "The given client-id is not a valid number.");
		return true;
	}

	if (!_network_server) {
		NetworkClientSendChat(NetworkAction::ChatClient, NetworkChatDestinationType::Client, to_underlying(*client_id), argv[2]);
	} else {
		bool from_admin = (_redirect_console_to_admin < AdminID::Invalid());
		NetworkServerSendChat(NetworkAction::ChatClient, NetworkChatDestinationType::Client, to_underlying(*client_id), argv[2], ClientID::Server, from_admin);
	}

	return true;
}

static bool ConCompanyPassword(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		if (_network_dedicated) {
			IConsolePrint(CC_HELP, "Change the password of a company. Usage: 'company_pw <company-no> \"<password>\".");
		} else if (_network_server) {
			IConsolePrint(CC_HELP, "Change the password of your or any other company. Usage: 'company_pw [<company-no>] \"<password>\"'.");
		} else {
			IConsolePrint(CC_HELP, "Change the password of your company. Usage: 'company_pw \"<password>\"'.");
		}

		IConsolePrint(CC_HELP, "Use \"*\" to disable the password.");
		return true;
	}

	CompanyID company_id;
	std::string password;
	const char *errormsg;

	if (argv.size() == 2) {
		company_id = _local_company;
		password = argv[1];
		errormsg = "You have to own a company to make use of this command.";
	} else if (argv.size() == 3 && _network_server) {
		company_id = ParseCompanyID(argv[1]).value_or(CompanyID::Invalid());
		password = argv[2];
		errormsg = "You have to specify the ID of a valid human controlled company.";
	} else {
		return false;
	}

	if (!Company::IsValidHumanID(company_id)) {
		IConsolePrint(CC_ERROR, errormsg);
		return false;
	}

	password = NetworkChangeCompanyPassword(company_id, password);

	if (password.empty()) {
		IConsolePrint(CC_INFO, "Company password cleared.");
	} else {
		IConsolePrint(CC_INFO, "Company password changed to '{}'.", password);
	}

	return true;
}

/** All the known authorized keys with their name. */
static const std::initializer_list<std::pair<std::string_view, NetworkAuthorizedKeys *>> _console_cmd_authorized_keys{
	{ "admin", &_settings_client.network.admin_authorized_keys },
	{ "rcon", &_settings_client.network.rcon_authorized_keys },
	{ "server", &_settings_client.network.server_authorized_keys },
	{ "settings", &_settings_client.network.settings_authorized_keys },
};

/** Actions that can be performed on authorized keys from the console. */
enum class ConNetworkAuthorizedKeyAction : uint8_t {
	List, ///< List all authorized keys.
	Add, ///< Add an authorized key.
	Remove, ///< Remove an authorized key.
};

static void PerformNetworkAuthorizedKeyAction(std::string_view name, NetworkAuthorizedKeys *authorized_keys, ConNetworkAuthorizedKeyAction action, const std::string &authorized_key, CompanyID company = CompanyID::Invalid())
{
	switch (action) {
		case ConNetworkAuthorizedKeyAction::List:
			IConsolePrint(CC_WHITE, "The authorized keys for {} are:", name);
			for (auto &ak : *authorized_keys) IConsolePrint(CC_INFO, "  {}", ak);
			return;

		case ConNetworkAuthorizedKeyAction::Add:
			if (authorized_keys->Contains(authorized_key)) {
				IConsolePrint(CC_WARNING, "Not added {} to {} as it already exists.", authorized_key, name);
				return;
			}

			if (company == CompanyID::Invalid()) {
				authorized_keys->Add(authorized_key);
			} else {
				AutoRestoreBackup backup(_current_company, company);
				Command<Commands::CompanyAllowListControl>::Post(CompanyAllowListCtrlAction::AddKey, authorized_key);
			}
			IConsolePrint(CC_INFO, "Added {} to {}.", authorized_key, name);
			return;

		case ConNetworkAuthorizedKeyAction::Remove:
			if (!authorized_keys->Contains(authorized_key)) {
				IConsolePrint(CC_WARNING, "Not removed {} from {} as it does not exist.", authorized_key, name);
				return;
			}

			if (company == CompanyID::Invalid()) {
				authorized_keys->Remove(authorized_key);
			} else {
				AutoRestoreBackup backup(_current_company, company);
				Command<Commands::CompanyAllowListControl>::Post(CompanyAllowListCtrlAction::RemoveKey, authorized_key);
			}
			IConsolePrint(CC_INFO, "Removed {} from {}.", authorized_key, name);
			return;
	}
}

/** Management of authorized keys. @copydoc IConsoleCmdProc */
static bool ConNetworkAuthorizedKey(std::span<std::string_view> argv)
{
	if (argv.size() <= 2) {
		IConsolePrint(CC_HELP, "List and update authorized keys. Usage: 'authorized_key list [type]|add [type] [key]|remove [type] [key]'.");
		IConsolePrint(CC_HELP, "  list: list all the authorized keys of the given type.");
		IConsolePrint(CC_HELP, "  add: add the given key to the authorized keys of the given type.");
		IConsolePrint(CC_HELP, "  remove: remove the given key from the authorized keys of the given type; use 'all' to remove all authorized keys.");
		IConsolePrint(CC_HELP, "Instead of a key, use 'client:<id>' to add/remove the key of that given client.");

		std::string buffer;
		for (auto [name, _] : _console_cmd_authorized_keys) fmt::format_to(std::back_inserter(buffer), ", {}", name);
		IConsolePrint(CC_HELP, "The supported types are: all{} and company:<id>.", buffer);
		return true;
	}

	ConNetworkAuthorizedKeyAction action;
	std::string_view action_string = argv[1];
	if (StrEqualsIgnoreCase(action_string, "list")) {
		action = ConNetworkAuthorizedKeyAction::List;
	} else if (StrEqualsIgnoreCase(action_string, "add")) {
		action = ConNetworkAuthorizedKeyAction::Add;
	} else if (StrEqualsIgnoreCase(action_string, "remove") || StrEqualsIgnoreCase(action_string, "delete")) {
		action = ConNetworkAuthorizedKeyAction::Remove;
	} else {
		IConsolePrint(CC_WARNING, "No valid action was given.");
		return false;
	}

	std::string authorized_key;
	if (action != ConNetworkAuthorizedKeyAction::List) {
		if (argv.size() <= 3) {
			IConsolePrint(CC_ERROR, "You must enter the key.");
			return false;
		}

		authorized_key = argv[3];
		if (StrStartsWithIgnoreCase(authorized_key, "client:")) {
			auto value = ParseInteger<uint32_t>(authorized_key.substr(7));
			if (value.has_value()) authorized_key = NetworkGetPublicKeyOfClient(static_cast<ClientID>(*value));
			if (!value.has_value() || authorized_key.empty()) {
				IConsolePrint(CC_ERROR, "You must enter a valid client id; see 'clients'.");
				return false;
			}
		}

		if (authorized_key.size() != NETWORK_PUBLIC_KEY_LENGTH - 1) {
			IConsolePrint(CC_ERROR, "You must enter a valid authorized key.");
			return false;
		}
	}

	std::string_view type = argv[2];
	if (StrEqualsIgnoreCase(type, "all")) {
		for (auto [name, authorized_keys] : _console_cmd_authorized_keys) PerformNetworkAuthorizedKeyAction(name, authorized_keys, action, authorized_key);
		for (Company *c : Company::Iterate()) PerformNetworkAuthorizedKeyAction(fmt::format("company:{}", c->index + 1), &c->allow_list, action, authorized_key, c->index);
		return true;
	}

	if (StrStartsWithIgnoreCase(type, "company:")) {
		auto value = ParseInteger<uint32_t>(type.substr(8));
		Company *c = value.has_value() ? Company::GetIfValid(*value - 1) : nullptr;
		if (c == nullptr) {
			IConsolePrint(CC_ERROR, "You must enter a valid company id; see 'companies'.");
			return false;
		}

		PerformNetworkAuthorizedKeyAction(type, &c->allow_list, action, authorized_key, c->index);
		return true;
	}

	for (auto [name, authorized_keys] : _console_cmd_authorized_keys) {
		if (!StrEqualsIgnoreCase(type, name)) continue;

		PerformNetworkAuthorizedKeyAction(name, authorized_keys, action, authorized_key);
		return true;
	}

	IConsolePrint(CC_WARNING, "No valid type was given.");
	return false;
}

static bool ConCompanyPasswordHash(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Change the password hash of a company. Usage: 'company_pw_hash <company-no> \"<password_hash>\"");
		IConsolePrint(CC_HELP, "Use \"*\" to disable the password.");
		return true;
	}

	if (argv.size() != 3) return false;

	CompanyID company_id = ParseCompanyID(argv[1]).value_or(CompanyID::Invalid());
	std::string_view password = argv[2];

	if (!Company::IsValidHumanID(company_id)) {
		IConsolePrint(CC_ERROR, "You have to specify the ID of a valid human controlled company.");
		return false;
	}

	if (password == "*") password = {};

	NetworkServerSetCompanyPassword(company_id, password, true);

	if (password.empty()) {
		IConsolePrint(CC_WARNING, "Company password hash cleared");
	} else {
		IConsolePrint(CC_WARNING, "Company password hash changed to: {}", password);
	}

	return true;
}

static bool ConCompanyPasswordHashes(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List the password hashes of all companies in the game. Usage 'company_pw_hashes'");
		return true;
	}

	for (const Company *c : Company::Iterate()) {
		/* Grab the company name */
		std::string company_name = GetString(STR_COMPANY_NAME, c->index);

		IConsolePrint(CC_INFO, "#:{}({}) Company Name: '{}'  Hash: '{}'",
			c->index + 1, GetStringFmtParam(STR_COLOUR_DARK_BLUE + to_underlying(_company_colours[c->index])), company_name.c_str(), _network_company_states[c->index].password);
	}

	return true;
}

/* Content downloading only is available with ZLIB */
#if defined(WITH_ZLIB)

/**
 * Resolve a string to a content type.
 * @param str The string to resolve.
 * @return The content type, or #ContentType::End when the string is not a content type.
 */
static ContentType StringToContentType(std::string_view str)
{
	static const std::initializer_list<std::pair<std::string_view, ContentType>> content_types = {
		{"base",      ContentType::BaseGraphics},
		{"newgrf",    ContentType::NewGRF},
		{"ai",        ContentType::Ai},
		{"ailib",     ContentType::AiLibrary},
		{"scenario",  ContentType::Scenario},
		{"heightmap", ContentType::Heightmap},
	};
	for (const auto &ct : content_types) {
		if (StrEqualsIgnoreCase(str, ct.first)) return ct.second;
	}
	return ContentType::End;
}

/** Asynchronous callback */
struct ConsoleContentCallback : public ContentCallback {
	void OnConnect(bool success) override
	{
		IConsolePrint(CC_DEFAULT, "Content server connection {}.", success ? "established" : "failed");
	}

	void OnDisconnect() override
	{
		IConsolePrint(CC_DEFAULT, "Content server connection closed.");
	}

	void OnDownloadComplete(ContentID cid) override
	{
		IConsolePrint(CC_DEFAULT, "Completed download of {}.", cid);
	}
};

/**
 * Outputs content state information to console
 * @param ci the content info
 */
static void OutputContentState(const ContentInfo &ci)
{
	static constexpr EnumIndexArray<std::string_view, ContentType, ContentType::End> types{
		"", "Base graphics", "NewGRF", "AI", "AI library", "Scenario", "Heightmap", "Base sound", "Base music", "Game script", "GS library"
	};
	static constexpr EnumIndexArray<std::string_view, ContentInfo::State, ContentInfo::State::End> states{
		"Not selected", "Selected", "Dep Selected", "Installed", "Unknown"
	};
	static constexpr EnumIndexArray<TextColour, ContentInfo::State, ContentInfo::State::End> state_to_colour{
		CC_COMMAND, CC_INFO, CC_INFO, CC_WHITE, CC_ERROR
	};

	IConsolePrint(state_to_colour[ci.state], "{}, {}, {}, {}, {:08X}, {}", ci.id, types[ci.type], states[ci.state], ci.name, ci.unique_id, FormatArrayAsHex(ci.md5sum));
}

/** Downloading of content from the server. @copydoc IConsoleCmdProc */
static bool ConContent(std::span<std::string_view> argv)
{
	static ContentCallback *cb = nullptr;
	if (cb == nullptr) {
		cb = new ConsoleContentCallback();
		_network_content_client.AddCallback(cb);
	}

	if (argv.size() <= 1) {
		IConsolePrint(CC_HELP, "Query, select and download content. Usage: 'content update|upgrade|select [id]|unselect [all|id]|state [filter]|download'.");
		IConsolePrint(CC_HELP, "  update: get a new list of downloadable content; must be run first.");
		IConsolePrint(CC_HELP, "  upgrade: select all items that are upgrades.");
		IConsolePrint(CC_HELP, "  select: select a specific item given by its id. If no parameter is given, all selected content will be listed.");
		IConsolePrint(CC_HELP, "  unselect: unselect a specific item given by its id or 'all' to unselect all.");
		IConsolePrint(CC_HELP, "  state: show the download/select state of all downloadable content. Optionally give a filter string.");
		IConsolePrint(CC_HELP, "  download: download all content you've selected.");
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "update")) {
		_network_content_client.RequestContentList((argv.size() > 2) ? StringToContentType(argv[2]) : ContentType::End);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "upgrade")) {
		_network_content_client.SelectUpgrade();
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "select")) {
		if (argv.size() <= 2) {
			/* List selected content */
			IConsolePrint(CC_WHITE, "id, type, state, name");
			for (const ContentInfo &ci : _network_content_client.Info()) {
				if (ci.state != ContentInfo::State::Selected && ci.state != ContentInfo::State::Autoselected) continue;
				OutputContentState(ci);
			}
		} else if (StrEqualsIgnoreCase(argv[2], "all")) {
			/* The intention of this function was that you could download
			 * everything after a filter was applied; but this never really
			 * took off. Instead, a select few people used this functionality
			 * to download every available package on BaNaNaS. This is not in
			 * the spirit of this service. Additionally, these few people were
			 * good for 70% of the consumed bandwidth of BaNaNaS. */
			IConsolePrint(CC_ERROR, "'select all' is no longer supported since 1.11.");
		} else if (auto content_id = ParseType<ContentID>(argv[2]); content_id.has_value()) {
			_network_content_client.Select(*content_id);
		} else {
			IConsolePrint(CC_ERROR, "The given content-id is not a number or 'all'");
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "unselect")) {
		if (argv.size() <= 2) {
			IConsolePrint(CC_ERROR, "You must enter the id.");
			return false;
		}
		if (StrEqualsIgnoreCase(argv[2], "all")) {
			_network_content_client.UnselectAll();
		} else if (auto content_id = ParseType<ContentID>(argv[2]); content_id.has_value()) {
			_network_content_client.Unselect(*content_id);
		} else {
			IConsolePrint(CC_ERROR, "The given content-id is not a number or 'all'");
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "state")) {
		IConsolePrint(CC_WHITE, "id, type, state, name");
		for (const ContentInfo &ci : _network_content_client.Info()) {
			if (argv.size() > 2 && !StrContainsIgnoreCase(ci.name, argv[2])) continue;
			OutputContentState(ci);
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "download")) {
		uint files;
		uint bytes;
		_network_content_client.DownloadSelectedContent(files, bytes);
		IConsolePrint(CC_DEFAULT, "Downloading {} file(s) ({} bytes).", files, bytes);
		return true;
	}

	return false;
}
#endif /* defined(WITH_ZLIB) */

/**
 * Get FontSize by name
 * @param name The name to look up.
 * @return The FontSize matching the given name,
 */
static FontSize GetFontSizeByName(std::string_view name)
{
	for (FontSize fs : EnumRange(FontSize::End)) {
		if (StrEqualsIgnoreCase(name, FontSizeToName(fs))) return fs;
	}
	return FontSize::End;
}

/** Managing the font configuration. @copydoc IConsoleCmdProc */
static bool ConFont(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Manage the fonts configuration.");
		IConsolePrint(CC_HELP, "Usage 'font'.");
		IConsolePrint(CC_HELP, "  Print out the fonts configuration.");
		IConsolePrint(CC_HELP, "  The \"Currently active\" configuration is the one actually in effect (after interface scaling and replacing unavailable fonts).");
		IConsolePrint(CC_HELP, "  The \"Requested\" configuration is the one requested via console command or config file.");
		IConsolePrint(CC_HELP, "Usage 'font [medium|small|large|mono] [<font name>] [<size>]'.");
		IConsolePrint(CC_HELP, "  Change the configuration for a font.");
		IConsolePrint(CC_HELP, "  Omitting an argument will keep the current value.");
		IConsolePrint(CC_HELP, "  Set <font name> to \"\" for the default font. Note that <size> has no effect if the default font is in use, and fixed defaults are used instead.");
		IConsolePrint(CC_HELP, "  If the sprite font is enabled in Game Options, it is used instead of the default font.");
		IConsolePrint(CC_HELP, "  The <size> is automatically multiplied by the current interface scaling.");
		return true;
	}

	if (argv.size() > 2) {
		/* First argument must be a FontSize. */
		FontSize argfs = GetFontSizeByName(argv[1]);
		if (argfs == FontSize::End) return false;

		FontCacheSubSetting *setting = GetFontCacheSubSetting(argfs);
		std::string font = setting->font;
		uint size = setting->size;
		uint8_t arg_index = 2;
		/* For <name> we want a string. */

		if (!ParseInteger(argv[arg_index]).has_value()) {
			font = argv[arg_index++];
		}

		if (argv.size() > arg_index) {
			/* For <size> we want a number. */
			auto v = ParseInteger(argv[arg_index]);
			if (v.has_value()) {
				size = *v;
				arg_index++;
			}
		}

		SetFont(argfs, font, size);
	}

	for (FontSize fs : EnumRange(FontSize::End)) {
		FontCache *fc = FontCache::Get(fs);
		FontCacheSubSetting *setting = GetFontCacheSubSetting(fs);
		/* Make sure all non sprite fonts are loaded. */
		if (!setting->font.empty() && !fc->HasParent()) {
			FontCache::LoadFontCaches(fs);
			fc = FontCache::Get(fs);
		}
		IConsolePrint(CC_DEFAULT, "{} font:", FontSizeToName(fs));
		IConsolePrint(CC_DEFAULT, "Currently active: \"{}\", size {}", fc->GetFontName(), fc->GetFontSize());
		IConsolePrint(CC_DEFAULT, "Requested: \"{}\", size {}", setting->font, setting->size);
	}

	FontChanged();

	return true;
}

/** Change settings of the current game. @copydoc IConsoleCmdProc */
static bool ConSetting(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Change setting for all clients. Usage: 'setting <name> [<value>]'.");
		IConsolePrint(CC_HELP, "Omitting <value> will print out the current value of the setting.");
		return true;
	}

	if (argv.size() == 1 || argv.size() > 3) return false;

	if (argv.size() == 2) {
		IConsoleGetSetting(argv[1]);
	} else {
		IConsoleSetSetting(argv[1], argv[2]);
	}

	return true;
}

/** Change settings of for a new game. @copydoc IConsoleCmdProc */
static bool ConSettingNewgame(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Change setting for the next game. Usage: 'setting_newgame <name> [<value>]'.");
		IConsolePrint(CC_HELP, "Omitting <value> will print out the current value of the setting.");
		return true;
	}

	if (argv.size() == 1 || argv.size() > 3) return false;

	if (argv.size() == 2) {
		IConsoleGetSetting(argv[1], true);
	} else {
		IConsoleSetSetting(argv[1], argv[2], true);
	}

	return true;
}

/** List all settings. @copydoc IConsoleCmdProc */
static bool ConListSettings(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List settings. Usage: 'list_settings [<pre-filter>]'.");
		return true;
	}

	if (argv.size() > 2) return false;

	IConsoleListSettings((argv.size() == 2) ? argv[1] : std::string_view{}, false);
	return true;
}

static bool ConListSettingsDefaults(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "List settings and also show default value. Usage: 'list_settings_def [<pre-filter>]'");
		return true;
	}

	if (argv.size() > 2) return false;

	IConsoleListSettings((argv.size() == 2) ? argv[1] : std::string_view{}, true);
	return true;
}

/** Print the gamelog. @copydoc IConsoleCmdProc */
static bool ConGamelogPrint(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Print logged fundamental changes to the game since the start. Usage: 'gamelog'.");
		return true;
	}

	GamelogPrintConsole();
	return true;
}

/** Reload all active NewGRFs. @copydoc IConsoleCmdProc */
static bool ConNewGRFReload(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Reloads all active NewGRFs from disk. Equivalent to reapplying NewGRFs via the settings, but without asking for confirmation. This might crash OpenTTD!");
		return true;
	}

	ReloadNewGRFData();

	extern void PostCheckNewGRFLoadWarnings();
	PostCheckNewGRFLoadWarnings();
	return true;
}

/** List the locations of all of the game's different sub directories. @copydoc IConsoleCmdProc */
static bool ConListDirs(std::span<std::string_view> argv)
{
	struct SubdirNameMap {
		std::string_view name; ///< UI name for the directory
		Subdirectory subdir; ///< Index of subdirectory type
		bool default_only; ///< Whether only the default (first existing) directory for this is interesting
	};
	static const SubdirNameMap subdir_name_map[] = {
		/* Game data directories */
		{ "baseset", Subdirectory::Baseset, false },
		{ "newgrf", Subdirectory::NewGrf, false },
		{ "ai", Subdirectory::Ai, false },
		{ "ailib", Subdirectory::AiLibrary, false },
		{ "gs", Subdirectory::Gs, false },
		{ "gslib", Subdirectory::GsLibrary, false },
		{ "scenario", Subdirectory::Scenario, false },
		{ "heightmap", Subdirectory::Heightmap, false },
		/* Default save locations for user data */
		{ "save", Subdirectory::Save, true },
		{ "autosave", Subdirectory::Autosave, true },
		{ "screenshot", Subdirectory::Screenshot, true },
		{ "social_integration", Subdirectory::SocialIntegration, true },
	};

	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "List all search paths or default directories for various categories.");
		IConsolePrint(CC_HELP, "Usage: list_dirs <category>");
		std::string cats{subdir_name_map[0].name};
		bool first = true;
		for (const SubdirNameMap &sdn : subdir_name_map) {
			if (!first) {
				cats += ", ";
				cats += sdn.name;
			}
			first = false;
		}
		IConsolePrint(CC_HELP, "Valid categories: {}", cats);
		return true;
	}

	btree::btree_set<std::string> seen_dirs;
	for (const SubdirNameMap &sdn : subdir_name_map) {
		if (!StrEqualsIgnoreCase(argv[1], sdn.name))  continue;
		bool found = false;
		for (Searchpath sp : _valid_searchpaths) {
			/* Get the directory */
			std::string path = FioGetDirectory(sp, sdn.subdir);
			/* Check it hasn't already been listed */
			if (seen_dirs.find(path) != seen_dirs.end()) continue;
			seen_dirs.insert(path);
			/* Check if exists and mark found */
			bool exists = FileExists(path);
			found |= exists;
			/* Print */
			if (!sdn.default_only || exists) {
				IConsolePrint(exists ? CC_DEFAULT : CC_INFO, "{} {}", path, exists ? "[ok]" : "[not found]");
				if (sdn.default_only) break;
			}
		}
		if (!found) {
			IConsolePrint(CC_ERROR, "No directories exist for category {}", argv[1]);
		}
		return true;
	}

	IConsolePrint(CC_ERROR, "Invalid category name: {}", argv[1]);
	return false;
}

static bool ConResetBlockedHeliports(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Resets heliports blocked by the improved breakdowns bug, for single-player use only.");
		return true;
	}

	unsigned int count = 0;
	for (Station *st : Station::Iterate()) {
		if (st->airport.tile == INVALID_TILE) continue;
		if (st->airport.HasHangar()) continue;

		bool occupied = false;
		for (const Aircraft *a : Aircraft::Iterate()) {
			if (a->targetairport == st->index && !a->IsAircraftFlying()) {
				occupied = true;
				break;
			}
		}
		if (!occupied) {
			count++;
			IConsolePrint(CC_DEFAULT, "Unblocked: {}", GetString(STR_STATION_NAME, st->index));
		}
	}

	IConsolePrint(CC_DEFAULT, "Unblocked {} heliports", count);
	return true;
}

static bool ConMergeLinkgraphJobsAsap(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Merge linkgraph jobs asap, for single-player use only.");
		return true;
	}

	for (LinkGraphJob *lgj : LinkGraphJob::Iterate()) {
		lgj->SetJoinTick(_scaled_tick_counter);
	}
	return true;
}

static bool ConUnblockBayRoadStops(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Unblock bay road stops blocked by a bug, for single-player use only.");
		return true;
	}

	for (Station *st : Station::Iterate()) {
		for (RoadStopType rs_type : { RoadStopType::Bus, RoadStopType::Truck }) {
			for (RoadStop *rs = st->GetPrimaryRoadStop(rs_type); rs != nullptr; rs = rs->next) {
				if (!rs->IsDeckStop() && IsBayRoadStopTile(rs->xy)) {
					rs->DebugClearOccupancy();
				}
			}
		}
	}
	for (const RoadVehicle *rv : RoadVehicle::Iterate()) {
		if (IsInsideMM(rv->state, RVSB_IN_ROAD_STOP, RVSB_IN_ROAD_STOP_END)) {
			RoadStop::GetByTile(rv->tile, GetRoadStopType(rv->tile))->DebugReEnter(rv);
		}
	}
	return true;
}

static bool ConDbgSpecial(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Debug special.");
		return true;
	}

	if (argv.size() == 2) {
		if (argv[1] == "error") {
			FatalErrorI("User triggered");
			return true;
		}
	}

	return false;
}

#ifdef _DEBUG
static bool ConDeleteVehicleID(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Delete vehicle ID, for emergency single-player use only.");
		return true;
	}

	if (argv.size() == 2) {
		auto result = ParseInteger(argv[1], 0);
		if (result.has_value()) {
			extern void ConsoleRemoveVehicle(VehicleID id);
			ConsoleRemoveVehicle(VehicleID{*result});
			return true;
		}
	}

	return false;
}

static bool ConRunTileLoopTile(std::span<std::string_view> argv)
{
	if (argv.empty() || argv.size() > 3) {
		IConsolePrint(CC_HELP, "Run tile loop proc on tile.");
		return true;
	}

	if (argv.size() >= 2) {
		auto tile = ParseInteger(argv[1], 0);
		if (!tile.has_value()) return false;

		if (tile >= Map::Size()) {
			IConsolePrint(CC_ERROR, "Tile does not exist.");
			return true;
		}
		uint32_t count = 1;
		if (argv.size() >= 3) {
			auto val = ParseInteger(argv[2], 0);
			if (!val.has_value()) return false;
			count = *val;
		}
		for (uint32_t i = 0; i < count; i++) {
			_tile_type_procs[GetTileType(TileIndex{*tile})]->tile_loop_proc(TileIndex{*tile});
		}
		return true;
	}

	return false;
}
#endif

static bool ConGetFullDate(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Returns the current full date/tick information of the game. Usage: 'getfulldate'");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "Calendar Date: {:04}-{:02}-{:02} ({}), fract: {}, sub_fract: {}", CalTime::CurYear(), CalTime::CurMonth() + 1, CalTime::CurDay(), CalTime::CurDate(), CalTime::CurDateFract(), CalTime::Detail::now.sub_date_fract);
	IConsolePrint(CC_DEFAULT, "Economy Date: {:04}-{:02}-{:02} ({}), fract: {}, tick skip: {}", EconTime::CurYear(), EconTime::CurMonth() + 1, EconTime::CurDay(), EconTime::CurDate(), EconTime::CurDateFract(), TickSkipCounter());
	IConsolePrint(CC_DEFAULT, "Period display offset: {}", EconTime::Detail::period_display_offset);
	IConsolePrint(CC_DEFAULT, "Elapsed years: {}", EconTime::Detail::years_elapsed);
	IConsolePrint(CC_DEFAULT, "Tick counter: {}", _tick_counter);
	IConsolePrint(CC_DEFAULT, "Tick counter (scaled): {}", _scaled_tick_counter);
	IConsolePrint(CC_DEFAULT, "State ticks: {} (offset: {})", _state_ticks, DateDetail::_state_ticks_offset);
	IConsolePrint(CC_DEFAULT, "Effective economy speed reduction factor: {}", DayLengthFactor());
	if (!CalTime::IsCalendarFrozen()) IConsolePrint(CC_DEFAULT, "Ticks per calendar day: {}", TicksPerCalendarDay());
	if (_settings_time.time_in_minutes) {
		Ticks remainder = _settings_time.GetTickMinutesRemainder(_state_ticks);
		ClockFaceMinutes hhmm = _settings_time.ToTickMinutes(_state_ticks).ToClockFaceMinutes();
		IConsolePrint(CC_DEFAULT, "Timetable time: {:02}:{:02} + {} ticks", hhmm.ClockHour(), hhmm.ClockMinute(), remainder);
	}
	return true;
}

static bool ConDumpCommandLog(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump log of recently executed commands.");
		return true;
	}

	format_buffer buffer;
	DumpCommandLog(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConDumpSpecialEventsLog(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump log of special events.");
		return true;
	}

	format_buffer buffer;
	DumpSpecialEventsLog(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConDumpDesyncMsgLog(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump log of desync messages.");
		return true;
	}

	format_buffer buffer;
	DumpDesyncMsgLog(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConDumpInflation(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump inflation data.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "interest_rate: {}", _economy.interest_rate);
	IConsolePrint(CC_DEFAULT, "infl_amount: {}", _economy.infl_amount);
	IConsolePrint(CC_DEFAULT, "infl_amount_pr: {}", _economy.infl_amount_pr);
	IConsolePrint(CC_DEFAULT, "inflation_prices: {}", _economy.inflation_prices / 65536.0);
	IConsolePrint(CC_DEFAULT, "inflation_payment: {}", _economy.inflation_payment / 65536.0);
	IConsolePrint(CC_DEFAULT, "inflation ratio: {}", (double) _economy.inflation_prices / (double) _economy.inflation_payment);
	return true;
}

static bool ConDumpCpdpStats(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump cargo packet deferred payment stats.");
		return true;
	}

	extern std::string DumpCargoPacketDeferredPaymentStats();
	PrintLineByLine(DumpCargoPacketDeferredPaymentStats());
	return true;
}

static bool ConVehicleStats(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump vehicle stats.");
		return true;
	}

	extern void DumpVehicleStats(format_target &buffer);
	format_buffer buffer;
	DumpVehicleStats(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConMapStats(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump map stats.");
		return true;
	}

	extern void DumpMapStats(format_target &buffer);
	format_buffer buffer;
	DumpMapStats(buffer);
	PrintLineByLine(buffer);

	IConsolePrint(CC_DEFAULT, "");
	IConsolePrint(CC_DEFAULT, "towns: {}", Town::GetNumItems());
	IConsolePrint(CC_DEFAULT, "industries: {}", Industry::GetNumItems());
	IConsolePrint(CC_DEFAULT, "objects: {}", Object::GetNumItems());

	if (_settings_game.game_creation.landscape == LandscapeType::Arctic) {
		IConsolePrint(CC_DEFAULT, "");
		IConsolePrint(CC_DEFAULT, "Snow line: {}, lowest: {}, highest: {}, tree placement: {} - {}",
				GetSnowLine(), LowestSnowLine(), HighestSnowLine(), LowestTreePlacementSnowLine(), HighestTreePlacementSnowLine());
	}

	return true;
}

static bool ConStFlowStats(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump station flow stats.");
		return true;
	}

	extern void DumpStationFlowStats(format_target &buffer);
	format_buffer buffer;
	DumpStationFlowStats(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConSlotsStats(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump routing restrictions slots and counter stats.");
		return true;
	}

	extern void DumpTraceRestrictSlotsStats(format_target &buffer);
	format_buffer buffer;
	DumpTraceRestrictSlotsStats(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConDumpGameEvents(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump game events.");
		return true;
	}

	format_buffer buffer;
	DumpGameEventFlags(_game_events_since_load, buffer);
	IConsolePrint(CC_DEFAULT, "Since load: {}", buffer);
	buffer.clear();
	DumpGameEventFlags(_game_events_overall, buffer);
	IConsolePrint(CC_DEFAULT, "Overall: {}", buffer);
	return true;
}

static bool ConDumpLoadDebugLog(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump load debug log.");
		return true;
	}

	std::string dbgl = _loadgame_DBGL_data;
	PrintLineByLine(dbgl.data());
	return true;
}

static bool ConDumpLoadDebugConfig(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump load debug config.");
		return true;
	}

	std::string dbgc = _loadgame_DBGC_data;
	PrintLineByLine(dbgc.data());
	return true;
}


static bool ConDumpLinkgraphJobs(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump link-graph jobs.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "{} link graph jobs", LinkGraphJob::GetNumItems());
	for (const LinkGraphJob *lgj : LinkGraphJob::Iterate()) {
		IConsolePrint(CC_DEFAULT, "  Job: {:5}, nodes: {}, cost: {}, started: {}, ends in: {}, duration: {}",
				lgj->index, lgj->Graph().Size(), lgj->Graph().CalculateCostEstimate(),
				(int64_t)(lgj->StartTick() - _scaled_tick_counter), (int64_t)(lgj->JoinTick() - _scaled_tick_counter), (lgj->JoinTick() - lgj->StartTick()));
	 }
	return true;
}

/** List all road types and their configuration. */
static bool ConDumpRoadTypes(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump road/tram types.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "  Flags:");
	IConsolePrint(CC_DEFAULT, "    c = catenary");
	IConsolePrint(CC_DEFAULT, "    l = no level crossings");
	IConsolePrint(CC_DEFAULT, "    X = no houses");
	IConsolePrint(CC_DEFAULT, "    h = hidden");
	IConsolePrint(CC_DEFAULT, "    T = buildable by towns");
	IConsolePrint(CC_DEFAULT, "  Extra flags:");
	IConsolePrint(CC_DEFAULT, "    s = not available to scripts (AI/GS)");
	IConsolePrint(CC_DEFAULT, "    t = not modifiable by towns");
	IConsolePrint(CC_DEFAULT, "    T = disallow tunnels");
	IConsolePrint(CC_DEFAULT, "    c = disallow collisions with trains for vehicles of this type");

	btree::btree_map<GrfID, const GRFFile *> grfs;
	for (RoadType rt : EnumRange(ROADTYPE_END)) {
		const RoadTypeInfo *rti = GetRoadTypeInfo(rt);
		if (rti->label.Empty()) continue;
		GrfID grfid{};
		const GRFFile *grf = rti->grffile[RoadSpriteType::Ground];
		if (grf == nullptr) {
			GrfID str_grfid = GetStringGRFID(rti->strings.name);
			if (!str_grfid.Empty()) {
				extern GRFFile *GetFileByGRFID(GrfID grfid);
				grf = GetFileByGRFID(str_grfid);
			}
		}
		if (grf != nullptr) {
			grfid = grf->grfid;
			grfs.insert(std::pair<GrfID, const GRFFile *>(grfid, grf));
		}
		IConsolePrint(CC_DEFAULT, "  {:2} {} {}, Flags: {}{}{}{}{}, Extra Flags: {}{}{}{}, GRF: {},{}",
				(uint) rt,
				RoadTypeIsTram(rt) ? "Tram" : "Road",
				rti->label,
				rti->flags.Test(RoadTypeFlag::Catenary)        ? 'c' : '-',
				rti->flags.Test(RoadTypeFlag::NoLevelCrossing) ? 'l' : '-',
				rti->flags.Test(RoadTypeFlag::NoHouses)        ? 'X' : '-',
				rti->flags.Test(RoadTypeFlag::Hidden)          ? 'h' : '-',
				rti->flags.Test(RoadTypeFlag::TownBuild)       ? 'T' : '-',
				rti->extra_flags.Test(RoadTypeExtraFlag::NotAvailableAiGs)   ? 's' : '-',
				rti->extra_flags.Test(RoadTypeExtraFlag::NoTownModification) ? 't' : '-',
				rti->extra_flags.Test(RoadTypeExtraFlag::NoTunnels)          ? 'T' : '-',
				rti->extra_flags.Test(RoadTypeExtraFlag::NoTrainCollision)   ? 'c' : '-',
				grfid,
				GetStringFmtParam(rti->strings.name)
		);
	}
	for (const auto &grf : grfs) {
		IConsolePrint(CC_DEFAULT, "  GRF: {} = {}", grf.first, grf.second->filename);
	}
	return true;
}

static bool ConDumpRailTypes(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump rail types.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "  Flags:");
	IConsolePrint(CC_DEFAULT, "    c = catenary");
	IConsolePrint(CC_DEFAULT, "    l = no level crossings");
	IConsolePrint(CC_DEFAULT, "    h = hidden");
	IConsolePrint(CC_DEFAULT, "    s = no sprite combine");
	IConsolePrint(CC_DEFAULT, "    a = allow 90° turns");
	IConsolePrint(CC_DEFAULT, "    d = disallow 90° turns");
	IConsolePrint(CC_DEFAULT, "  Ctrl flags:");
	IConsolePrint(CC_DEFAULT, "    p = signal graphics callback enabled for programmable pre-signals");
	IConsolePrint(CC_DEFAULT, "    r = signal graphics callback restricted signal flag enabled");

	btree::btree_map<GrfID, const GRFFile *> grfs;
	for (RailType rt : EnumRange(RAILTYPE_END)) {
		const RailTypeInfo *rti = GetRailTypeInfo(rt);
		if (rti->label.Empty()) continue;
		GrfID grfid{};
		const GRFFile *grf = rti->grffile[RailSpriteType::Ground];
		if (grf == nullptr) {
			GrfID str_grfid = GetStringGRFID(rti->strings.name);
			if (!str_grfid.Empty()) {
				extern GRFFile *GetFileByGRFID(GrfID grfid);
				grf = GetFileByGRFID(str_grfid);
			}
		}
		if (grf != nullptr) {
			grfid = grf->grfid;
			grfs.insert(std::pair<GrfID, const GRFFile *>(grfid, grf));
		}
		IConsolePrint(CC_DEFAULT, "  {:2} {}, Flags: {}{}{}{}{}{}, Ctrl Flags: {}{}{}{}{}, GRF: {}, {}",
				(uint) rt,
				rti->label,
				rti->flags.Test(RailTypeFlag::Catenary)        ? 'c' : '-',
				rti->flags.Test(RailTypeFlag::NoLevelCrossing) ? 'l' : '-',
				rti->flags.Test(RailTypeFlag::Hidden)          ? 'h' : '-',
				rti->flags.Test(RailTypeFlag::NoSpriteCombine) ? 's' : '-',
				rti->flags.Test(RailTypeFlag::Allow90Deg)      ? 'a' : '-',
				rti->flags.Test(RailTypeFlag::Disallow90Deg)   ? 'd' : '-',
				rti->ctrl_flags.Test(RailTypeCtrlFlag::SigSpriteProgSig)         ? 'p' : '-',
				rti->ctrl_flags.Test(RailTypeCtrlFlag::SigSpriteRestrictedSig)   ? 'r' : '-',
				rti->ctrl_flags.Test(RailTypeCtrlFlag::NoRealisticBraking)       ? 'b' : '-',
				rti->ctrl_flags.Test(RailTypeCtrlFlag::SigSpriteRecolourEnabled) ? 'c' : '-',
				rti->ctrl_flags.Test(RailTypeCtrlFlag::SigSpriteNoEntry)         ? 'n' : '-',
				grfid,
				GetStringFmtParam(rti->strings.name)
		);
	}
	for (const auto &grf : grfs) {
		IConsolePrint(CC_DEFAULT, "  GRF: {} = {}", grf.first, grf.second->filename);
	}
	return true;
}

static bool ConDumpBridgeTypes(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump bridge types.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "  Ctrl flags:");
	IConsolePrint(CC_DEFAULT, "    c = custom pillar flags");
	IConsolePrint(CC_DEFAULT, "    i = invalid pillar flags");
	IConsolePrint(CC_DEFAULT, "    t = not available to towns");
	IConsolePrint(CC_DEFAULT, "    s = not available to scripts (AI/GS)");

	btree::btree_set<GrfID> grfids;
	for (BridgeType bt = 0; bt < MAX_BRIDGES; bt++) {
		const BridgeSpec *spec = GetBridgeSpec(bt);
		GrfID grfid = GetStringGRFID(spec->material);
		if (!grfid.Empty()) grfids.insert(grfid);
		IConsolePrint(CC_DEFAULT, "  {:2} Year: {:7}, Min: {:3}, Max: {:5}, Flags: {:02X}, Ctrl Flags: {}{}{}{}, Pillars: {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X} {:02X}, GRF: {}, {}",
				(uint) bt,
				spec->avail_year,
				spec->min_length,
				spec->max_length,
				spec->flags,
				HasBit(spec->ctrl_flags, BSCF_CUSTOM_PILLAR_FLAGS) ? 'c' : '-',
				HasBit(spec->ctrl_flags, BSCF_INVALID_PILLAR_FLAGS) ? 'i' : '-',
				HasBit(spec->ctrl_flags, BSCF_NOT_AVAILABLE_TOWN) ? 't' : '-',
				HasBit(spec->ctrl_flags, BSCF_NOT_AVAILABLE_AI_GS) ? 's' : '-',
				spec->pillar_flags[0],
				spec->pillar_flags[1],
				spec->pillar_flags[2],
				spec->pillar_flags[3],
				spec->pillar_flags[4],
				spec->pillar_flags[5],
				spec->pillar_flags[6],
				spec->pillar_flags[7],
				spec->pillar_flags[8],
				spec->pillar_flags[9],
				spec->pillar_flags[10],
				spec->pillar_flags[11],
				grfid,
				GetStringFmtParam(spec->material)
		);
	}
	for (GrfID grfid : grfids) {
		extern GRFFile *GetFileByGRFID(GrfID grfid);
		const GRFFile *grffile = GetFileByGRFID(grfid);
		IConsolePrint(CC_DEFAULT, "  GRF: {} = {}", grfid, grffile ? (std::string_view)grffile->filename : "????");
	}
	return true;
}

static bool ConDumpCargoTypes(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump cargo types.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "  Cargo classes:");
	IConsolePrint(CC_DEFAULT, "    p = passenger");
	IConsolePrint(CC_DEFAULT, "    m = mail");
	IConsolePrint(CC_DEFAULT, "    x = express");
	IConsolePrint(CC_DEFAULT, "    a = armoured");
	IConsolePrint(CC_DEFAULT, "    b = bulk");
	IConsolePrint(CC_DEFAULT, "    g = piece goods");
	IConsolePrint(CC_DEFAULT, "    l = liquid");
	IConsolePrint(CC_DEFAULT, "    r = refrigerated");
	IConsolePrint(CC_DEFAULT, "    h = hazardous");
	IConsolePrint(CC_DEFAULT, "    c = covered/sheltered");
	IConsolePrint(CC_DEFAULT, "    o = oversized");
	IConsolePrint(CC_DEFAULT, "    d = powderized");
	IConsolePrint(CC_DEFAULT, "    n = not pourable");
	IConsolePrint(CC_DEFAULT, "    e = potable");
	IConsolePrint(CC_DEFAULT, "    i = non-potable");
	IConsolePrint(CC_DEFAULT, "    S = special");
	IConsolePrint(CC_DEFAULT, "  Town acceptance effect:");
	IConsolePrint(CC_DEFAULT, "    P = passenger");
	IConsolePrint(CC_DEFAULT, "    M = mail");
	IConsolePrint(CC_DEFAULT, "    G = goods");
	IConsolePrint(CC_DEFAULT, "    W = water");
	IConsolePrint(CC_DEFAULT, "    F = food");

	static constexpr EnumIndexArray<char, TownAcceptanceEffect, TownAcceptanceEffect::End> tae_char{ '-', 'P', 'M', 'G', 'W', 'F' };

	btree::btree_map<GrfID, const GRFFile *> grfs;
	for (CargoType i{}; i < NUM_CARGO; i++) {
		const CargoSpec *spec = CargoSpec::Get(i);
		GrfID grfid{};
		const GRFFile *grf = spec->grffile;
		if (grf == nullptr) {
			GrfID str_grfid = GetStringGRFID(spec->name);
			if (!str_grfid.Empty()) {
				extern GRFFile *GetFileByGRFID(GrfID grfid);
				grf = GetFileByGRFID(str_grfid);
			}
		}
		if (grf != nullptr) {
			grfid = grf->grfid;
			grfs.insert(std::pair<GrfID, const GRFFile *>(grfid, grf));
		}
		IConsolePrint(CC_DEFAULT, "  {:2} Bit: {:2}, Label: {}, Callback mask: 0x{:02X}, Cargo class: {}{}{}{}{}{}{}{}{}{}{}{}{}{}{}{}, Town: {}, GRF: {}, {}",
				(uint) i,
				spec->bitnum,
				spec->label,
				spec->callback_mask,
				spec->classes.Test(CargoClass::Passengers)   ? 'p' : '-',
				spec->classes.Test(CargoClass::Mail)         ? 'm' : '-',
				spec->classes.Test(CargoClass::Express)      ? 'x' : '-',
				spec->classes.Test(CargoClass::Armoured)     ? 'a' : '-',
				spec->classes.Test(CargoClass::Bulk)         ? 'b' : '-',
				spec->classes.Test(CargoClass::PieceGoods)   ? 'g' : '-',
				spec->classes.Test(CargoClass::Liquid)       ? 'l' : '-',
				spec->classes.Test(CargoClass::Refrigerated) ? 'r' : '-',
				spec->classes.Test(CargoClass::Hazardous)    ? 'h' : '-',
				spec->classes.Test(CargoClass::Covered)      ? 'c' : '-',
				spec->classes.Test(CargoClass::Oversized)    ? 'o' : '-',
				spec->classes.Test(CargoClass::Powderized)   ? 'd' : '-',
				spec->classes.Test(CargoClass::NotPourable)  ? 'n' : '-',
				spec->classes.Test(CargoClass::Potable)      ? 'e' : '-',
				spec->classes.Test(CargoClass::NonPotable)   ? 'i' : '-',
				spec->classes.Test(CargoClass::Special)      ? 'S' : '-',
				tae_char[spec->town_acceptance_effect],
				grfid,
				GetStringFmtParam(spec->name)
		);
	}
	for (const auto &grf : grfs) {
		IConsolePrint(CC_DEFAULT, "  GRF: {} = {}", grf.first, grf.second->filename);
	}
	return true;
}

static bool ConDumpVehicle(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Show vehicle information.  Usage: 'dump_vehicle <vehicle-id>'");
		return true;
	}

	const Vehicle *v = Vehicle::GetIfValid(ParseType<VehicleID>(argv[1]).value_or(VehicleID::Invalid()));
	if (v != nullptr) {
		IConsolePrint(CC_DEFAULT, "{}", VehicleInfoDumper(v));
	} else {
		IConsolePrint(CC_DEFAULT, "No such vehicle");
	}

	return true;
}

/**
 * Dump the state of a tile on the map.
 * param x tile number or tile x coordinate.
 * param y optional y coordinate.
 * @note When only one argument is given it is interpreted as the tile number.
 *       When two arguments are given, they are interpreted as the tile's x
 *       and y coordinates.
 * @return True when either console help was shown or a proper amount of parameters given.
 */
static bool ConDumpTile(std::span<std::string_view> argv)
{
	switch (argv.size()) {
		case 0:
			IConsolePrint(CC_HELP, "Dump the map state of a given tile.");
			IConsolePrint(CC_HELP, "Usage: 'dump_tile <tile>' or 'dump_tile <x> <y>'");
			IConsolePrint(CC_HELP, "Numbers can be either decimal (34161) or hexadecimal (0x4a5B).");
			return true;

		case 2: {
			auto result = ParseInteger(argv[1]);
			if (result.has_value()) {
				if (*result >= Map::Size()) {
					IConsolePrint(CC_ERROR, "Tile does not exist.");
					return true;
				}
				format_buffer buffer;
				buffer.append("  ");
				DumpTileInfo(buffer, (TileIndex)*result);
				IConsolePrint(CC_DEFAULT, buffer.to_string());
				return true;
			}
			break;
		}

		case 3: {
			auto x = ParseInteger(argv[1]);
			auto y = ParseInteger(argv[2]);
			if (x.has_value() && y.has_value()) {
				if (*x >= Map::SizeX() || *y >= Map::SizeY()) {
					IConsolePrint(CC_ERROR, "Tile does not exist.");
					return true;
				}
				format_buffer buffer;
				buffer.append("  ");
				DumpTileInfo(buffer, TileXY(*x, *y));
				IConsolePrint(CC_DEFAULT, buffer.to_string());
				return true;
			}
			break;
		}
	}

	return false;
}

static bool ConDumpGrfCargoTables(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump GRF cargo translation tables.");
		return true;
	}

	const std::span<const GRFFile> files = GetAllGRFFiles();

	format_buffer buffer;

	for (const GRFFile &grf : files) {
		if (grf.cargo_list.empty()) continue;

		IConsolePrint(CC_DEFAULT, "[{}] {}: {} cargoes", grf.grfid, grf.filename, grf.cargo_list.size());

		uint i = 0;
		for (const CargoLabel &cl : grf.cargo_list) {
			buffer.clear();
			for (const CargoSpec *cs : CargoSpec::Iterate()) {
				if (grf.cargo_map[cs->Index()] == i) {
					buffer.format("{}{:02}[{}]", buffer.size() == 0 ? ": " : ", ", cs->Index(), cs->label);
				}
			}
			IConsolePrint(CC_DEFAULT, "  {}{}", cl, buffer);
			i++;
		}
	}

	return true;
}

static bool ConDumpSignalStyles(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump custom signal styles.");
		return true;
	}

	IConsolePrint(CC_DEFAULT, "  Flags:");
	IConsolePrint(CC_DEFAULT, "    n = no aspect increment");
	IConsolePrint(CC_DEFAULT, "    a = always reserve through");
	IConsolePrint(CC_DEFAULT, "    l = lookahead aspects set");
	IConsolePrint(CC_DEFAULT, "    o = opposite side");
	IConsolePrint(CC_DEFAULT, "    s = lookahead single signal");
	IConsolePrint(CC_DEFAULT, "    c = combined normal and shunt");
	IConsolePrint(CC_DEFAULT, "    r = realistic braking only");
	IConsolePrint(CC_DEFAULT, "    b = both sides");
	IConsolePrint(CC_DEFAULT, "  Extra aspects: {}", _extra_aspects);
	IConsolePrint(CC_DEFAULT, "  Default style extra aspects: {}", _default_signal_style_lookahead_extra_aspects);

	btree::btree_map<GrfID, const GRFFile *> grfs;
	for (uint8_t i = 0; i < _num_new_signal_styles; i++) {
		const NewSignalStyle &style = _new_signal_styles[i];

		GrfID grfid{};
		if (style.grffile != nullptr) {
			grfid = style.grffile->grfid;
			grfs.insert(std::pair<GrfID, const GRFFile *>(grfid, style.grffile));
		}
		IConsolePrint(CC_DEFAULT, "  {:2}: GRF: {}, Local: {:2}, Extra aspects: {:3}, Flags: {}{}{}{}{}{}{}{}, {}",
				(uint) (i + 1),
				grfid,
				style.grf_local_id,
				style.lookahead_extra_aspects,
				HasBit(style.style_flags, NSSF_NO_ASPECT_INC)           ? 'n' : '-',
				HasBit(style.style_flags, NSSF_ALWAYS_RESERVE_THROUGH)  ? 'a' : '-',
				HasBit(style.style_flags, NSSF_LOOKAHEAD_ASPECTS_SET)   ? 'l' : '-',
				HasBit(style.style_flags, NSSF_OPPOSITE_SIDE)           ? 'o' : '-',
				HasBit(style.style_flags, NSSF_LOOKAHEAD_SINGLE_SIGNAL) ? 's' : '-',
				HasBit(style.style_flags, NSSF_COMBINED_NORMAL_SHUNT)   ? 'c' : '-',
				HasBit(style.style_flags, NSSF_REALISTIC_BRAKING_ONLY)  ? 'r' : '-',
				HasBit(style.style_flags, NSSF_BOTH_SIDES)              ? 'b' : '-',
				GetStringFmtParam(style.name)
		);
	}
	for (const auto &grf : grfs) {
		IConsolePrint(CC_DEFAULT, "  GRF: {} = {}", grf.first, grf.second->filename);
	}

	return true;
}

static bool ConSpriteCacheStats(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump sprite cache stats.");
		return true;
	}

	extern void DumpSpriteCacheStats(format_target &buffer);
	format_buffer buffer;
	DumpSpriteCacheStats(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConDumpVersion(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Dump version info");
		return true;
	}

	format_buffer buffer;
	CrashLog::VersionInfoLog(buffer);
	PrintLineByLine(buffer);
	return true;
}

static bool ConCheckCaches(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Debug: Check caches. Usage: 'check_caches [<broadcast>]'");
		return true;
	}

	if (argv.size() > 2) return false;

	bool broadcast = (argv.size() == 2 && ParseInteger(argv[1]).value_or(0) > 0 && (!_networking || _network_server));
	if (broadcast) {
		Command<Commands::DesyncCheck>::Post();
	} else {
		auto logger = [&](std::string_view str) {
			IConsolePrint(CC_WARNING, std::string{str});
		};
		CheckCaches(true, logger, CHECK_CACHE_ALL | CHECK_CACHE_EMIT_LOG);
	}

	return true;
}

static bool ConShowTownWindow(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Show town window.  Usage: 'show_town_window <town-id>'");
		return true;
	}

	if (_game_mode != GameMode::Normal && _game_mode != GameMode::Editor) {
		return true;
	}

	TownID town_id = ParseType<TownID>(argv[1]).value_or(TownID::Invalid());
	if (!Town::IsValidID(town_id)) {
		return true;
	}

	ShowTownViewWindow(town_id);

	return true;
}

static bool ConShowStationWindow(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Show station window.  Usage: 'show_station_window <station-id>'");
		return true;
	}

	if (_game_mode != GameMode::Normal && _game_mode != GameMode::Editor) {
		return true;
	}

	const BaseStation *bst = BaseStation::GetIfValid(ParseType<StationID>(argv[1]).value_or(StationID::Invalid()));
	if (bst == nullptr) return true;
	if (bst->facilities.Test(StationFacility::Waypoint)) {
		ShowWaypointWindow(Waypoint::From(bst));
	} else {
		ShowStationViewWindow(bst->index);
	}

	return true;
}

static bool ConShowIndustryWindow(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Show industry window.  Usage: 'show_industry_window <industry-id>'");
		return true;
	}

	if (_game_mode != GameMode::Normal && _game_mode != GameMode::Editor) {
		return true;
	}

	IndustryID ind_id = ParseType<IndustryID>(argv[1]).value_or(IndustryID::Invalid());
	if (!Industry::IsValidID(ind_id)) {
		return true;
	}

	extern void ShowIndustryViewWindow(IndustryID industry);
	ShowIndustryViewWindow(ind_id);

	return true;
}

static bool ConViewportDebug(std::span<std::string_view> argv)
{
	if (argv.size() < 1 || argv.size() > 2) {
		IConsolePrint(CC_HELP, "Debug: viewports flags.  Usage: 'viewport_debug [<flags>]'");
		IConsolePrint(CC_HELP, "   1: VDF_DIRTY_BLOCK_PER_DRAW");
		IConsolePrint(CC_HELP, "   2: VDF_DIRTY_WHOLE_VIEWPORT");
		IConsolePrint(CC_HELP, "   4: VDF_DIRTY_BLOCK_PER_SPLIT");
		IConsolePrint(CC_HELP, "   8: VDF_DISABLE_DRAW_SPLIT");
		IConsolePrint(CC_HELP, "  10: VDF_SHOW_NO_LANDSCAPE_MAP_DRAW");
		IConsolePrint(CC_HELP, "  20: VDF_DISABLE_LANDSCAPE_CACHE");
		IConsolePrint(CC_HELP, "  40: VDF_DISABLE_THREAD");
		return true;
	}

	extern uint32_t _viewport_debug_flags;
	if (argv.size() == 1) {
		IConsolePrint(CC_DEFAULT, "Viewport debug flags: {:X}", _viewport_debug_flags);
	} else {
		auto val = ParseInteger(argv[1], 16);
		if (val.has_value()) {
			_viewport_debug_flags = *val;
		} else {
			IConsolePrint(CC_ERROR, "Unable to parse: {}", argv[1]);
		}
	}

	return true;
}

static bool ConViewportMarkDirty(std::span<std::string_view> argv)
{
	if (argv.size() < 3 || argv.size() > 5) {
		IConsolePrint(CC_HELP, "Debug: Mark main viewport dirty.  Usage: 'viewport_mark_dirty <x> <y> [<w> <h>]'");
		return true;
	}

	Viewport *vp = FindWindowByClass(WindowClass::MainWindow)->viewport;
	uint l = ParseInteger(argv[1], 0).value_or(0);
	uint t = ParseInteger(argv[2], 0).value_or(0);
	uint r = std::min<uint>(l + ((argv.size() > 3) ? ParseInteger(argv[3], 0).value_or(0) : 1), vp->dirty_blocks_per_row);
	uint b = std::min<uint>(t + ((argv.size() > 4) ? ParseInteger(argv[4], 0).value_or(0) : 1), vp->dirty_blocks_per_column);
	for (uint x = l; x < r; x++) {
		for (uint y = t; y < b; y++) {
			SetBit(vp->dirty_blocks[(x * vp->dirty_blocks_column_pitch) + (y / VP_BLOCK_BITS)], y % VP_BLOCK_BITS);
		}
	}
	vp->is_dirty = true;

	return true;
}


static bool ConViewportMarkStationOverlayDirty(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Mark main viewport link graph overlay station links.  Usage: 'viewport_mark_dirty_st_overlay <station-id>'");
		return true;
	}

	if (_game_mode != GameMode::Normal && _game_mode != GameMode::Editor) {
		return true;
	}

	const Station *st = Station::GetIfValid(ParseType<StationID>(argv[1]).value_or(StationID::Invalid()));
	if (st == nullptr) return true;
	MarkAllViewportOverlayStationLinksDirty(st);

	return true;
}

static bool ConGfxDebug(std::span<std::string_view> argv)
{
	if (argv.size() < 1 || argv.size() > 2) {
		IConsolePrint(CC_HELP, "Debug: gfx flags.  Usage: 'gfx_debug [<flags>]'");
		IConsolePrint(CC_HELP, "  1: GDF_SHOW_WINDOW_DIRTY");
		IConsolePrint(CC_HELP, "  2: GDF_SHOW_WIDGET_DIRTY");
		IConsolePrint(CC_HELP, "  4: GDF_SHOW_RECT_DIRTY");
		return true;
	}

	extern uint32_t _gfx_debug_flags;
	if (argv.size() == 1) {
		IConsolePrint(CC_DEFAULT, "Gfx debug flags: {:X}", _gfx_debug_flags);
	} else {
		_gfx_debug_flags = ParseInteger(argv[1], 16).value_or(0);
	}

	return true;
}

static bool ConCSleep(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Sleep.  Usage: 'csleep <milliseconds>'");
		return true;
	}

	CSleep(ParseInteger(argv[1]).value_or(0));

	return true;
}

static bool ConRecalculateRoadCachedOneWayStates(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Debug: Recalculate road cached one way states");
		return true;
	}

	extern void RecalculateRoadCachedOneWayStates();
	RecalculateRoadCachedOneWayStates();

	return true;
}

static bool ConMiscDebug(std::span<std::string_view> argv)
{
	if (argv.size() < 1 || argv.size() > 2) {
		IConsolePrint(CC_HELP, "Debug: misc flags.  Usage: 'misc_debug [<flags>]'");
		IConsolePrint(CC_HELP, "  1: MDF_OVERHEAT_BREAKDOWN_OPEN_WIN");
		IConsolePrint(CC_HELP, "  2: MDF_ZONING_DEBUG_MODES");
		IConsolePrint(CC_HELP, "  4: MDF_LANDINFO_TILE_DUMP");
		IConsolePrint(CC_HELP, " 10: MDF_NEWGRF_SG_SAVE_RAW");
		IConsolePrint(CC_HELP, " 20: MDF_SPECIAL_CMDS");
		return true;
	}

	if (argv.size() == 1) {
		IConsolePrint(CC_DEFAULT, "Misc debug flags: {:X}", _misc_debug_flags);
	} else {
		_misc_debug_flags = ParseInteger(argv[1], 16).value_or(0);
	}

	return true;
}

static bool ConSetNewGRFOptimiserFlags(std::span<std::string_view> argv)
{
	if (argv.size() < 1 || argv.size() > 2) {
		IConsolePrint(CC_HELP, "Debug: misc set_newgrf_optimiser_flags.  Usage: 'set_newgrf_optimiser_flags [<flags>]'");
		return true;
	}

	if (argv.size() == 1) {
		IConsolePrint(CC_DEFAULT, "NewGRF optimiser flags: {:X}", _settings_game.debug.newgrf_optimiser_flags);
	} else {
		if (_game_mode == GameMode::Menu || (_networking && !_network_server)) {
			IConsolePrint(CC_ERROR, "This command is only available in-game and in the editor, and not as a network client.");
			return true;
		}
		extern uint NetworkClientCount();
		if (_networking && NetworkClientCount() > 1) {
			IConsolePrint(CC_ERROR, "This command is not available when network clients are connected.");
			return true;
		}

		auto value = ParseInteger(argv[1], 16);
		if (!value.has_value()) {
			IConsolePrint(CC_ERROR, "Failed to parse: {}", argv[1]);
			return true;
		}
		if (_settings_game.debug.newgrf_optimiser_flags == *value) return true;
		_settings_game.debug.newgrf_optimiser_flags = *value;

		ReloadNewGRFData();

		extern void PostCheckNewGRFLoadWarnings();
		PostCheckNewGRFLoadWarnings();
	}

	return true;
}

static bool ConDoDisaster(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Debug: Do disaster");
		return true;
	}

	extern void DoDisaster();
	DoDisaster();

	return true;
}

static bool ConBankruptCompany(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Mark company as bankrupt.  Usage: 'bankrupt_company <company-id>'");
		return true;
	}

	if (_game_mode != GameMode::Normal) {
		IConsolePrint(CC_ERROR, "Companies can only be managed in a game.");
		return true;
	}

	CompanyID company_id = ParseCompanyID(argv[1]).value_or(CompanyID::Invalid());
	if (!Company::IsValidID(company_id)) {
		IConsolePrint(CC_DEFAULT, "Unknown company. Company range is between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	Company *c = Company::Get(company_id);
	c->bankrupt_value = 42;
	c->bankrupt_asked = CompanyMask{}.Set(c->index); // Don't ask the owner
	c->bankrupt_timeout = 0;
	c->money = INT64_MIN / 2;
	IConsolePrint(CC_DEFAULT, "Company marked as bankrupt.");

	return true;
}

static bool ConDeleteCompany(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Delete company.  Usage: 'delete_company <company-id>'");
		return true;
	}

	if (_game_mode != GameMode::Normal) {
		IConsolePrint(CC_ERROR, "Companies can only be managed in a game.");
		return true;
	}

	CompanyID company_id = ParseCompanyID(argv[1]).value_or(CompanyID::Invalid());
	if (!Company::IsValidID(company_id)) {
		IConsolePrint(CC_DEFAULT, "Unknown company. Company range is between 1 and {}.", MAX_COMPANIES);
		return true;
	}

	if (company_id == _local_company) {
		IConsolePrint(CC_ERROR, "Cannot delete current company.");
		return true;
	}

	Command<Commands::CompanyControl>::Post(CompanyCtrlAction::Delete, company_id, CompanyRemoveReason::Manual, ClientID::Invalid, {});
	IConsolePrint(CC_DEFAULT, "Company deleted.");

	return true;
}

/** Management of NewGRF profiling. @copydoc IConsoleCmdProc */
static bool ConNewGRFProfile(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Collect performance data about NewGRF sprite requests and callbacks. Sub-commands can be abbreviated.");
		IConsolePrint(CC_HELP, "Usage: 'newgrf_profile [list]':");
		IConsolePrint(CC_HELP, "  List all NewGRFs that can be profiled, and their status.");
		IConsolePrint(CC_HELP, "Usage: 'newgrf_profile select <grf-num>...':");
		IConsolePrint(CC_HELP, "  Select one or more GRFs for profiling.");
		IConsolePrint(CC_HELP, "Usage: 'newgrf_profile unselect <grf-num>...':");
		IConsolePrint(CC_HELP, "  Unselect one or more GRFs from profiling. Use the keyword \"all\" instead of a GRF number to unselect all. Removing an active profiler aborts data collection.");
		IConsolePrint(CC_HELP, "Usage: 'newgrf_profile start [<num-ticks>]':");
		IConsolePrint(CC_HELP, "  Begin profiling all selected GRFs. If a number of ticks is provided, profiling stops after that many game ticks. There are 74 ticks in a calendar day.");
		IConsolePrint(CC_HELP, "Usage: 'newgrf_profile stop':");
		IConsolePrint(CC_HELP, "  End profiling and write the collected data to CSV files.");
		IConsolePrint(CC_HELP, "Usage: 'newgrf_profile abort':");
		IConsolePrint(CC_HELP, "  End profiling and discard all collected data.");
		return true;
	}

	std::span<const GRFFile> files = GetAllGRFFiles();

	/* "list" sub-command */
	if (argv.size() == 1 || StrStartsWithIgnoreCase(argv[1], "lis")) {
		IConsolePrint(CC_INFO, "Loaded GRF files:");
		int i = 1;
		for (const auto &grf : files) {
			auto profiler = std::ranges::find(_newgrf_profilers, &grf, &NewGRFProfiler::grffile);
			bool selected = profiler != _newgrf_profilers.end();
			bool active = selected && profiler->active;
			TextColour tc = active ? TextColour::LightBlue : selected ? TextColour::Green : CC_INFO;
			std::string_view statustext = active ? " (active)" : selected ? " (selected)" : "";
			IConsolePrint(tc, "{}: [{}] {}{}", i, FormatArrayAsHex(grf.grfid), grf.filename, statustext);
			i++;
		}
		return true;
	}

	/* "select" sub-command */
	if (StrStartsWithIgnoreCase(argv[1], "sel") && argv.size() >= 3) {
		for (size_t argnum = 2; argnum < argv.size(); ++argnum) {
			auto grfnum = ParseInteger(argv[argnum]);
			if (!grfnum.has_value() || *grfnum < 1 || static_cast<size_t>(*grfnum) > files.size()) {
				IConsolePrint(CC_WARNING, "GRF number {} out of range, not added.", *grfnum);
				continue;
			}
			const GRFFile *grf = &files[*grfnum - 1];
			if (std::any_of(_newgrf_profilers.begin(), _newgrf_profilers.end(), [&](NewGRFProfiler &pr) { return pr.grffile == grf; })) {
				IConsolePrint(CC_WARNING, "GRF number {} [{}] is already selected for profiling.", *grfnum, FormatArrayAsHex(grf->grfid));
				continue;
			}
			_newgrf_profilers.emplace_back(grf);
		}
		return true;
	}

	/* "unselect" sub-command */
	if (StrStartsWithIgnoreCase(argv[1], "uns") && argv.size() >= 3) {
		for (size_t argnum = 2; argnum < argv.size(); ++argnum) {
			if (StrEqualsIgnoreCase(argv[argnum], "all")) {
				_newgrf_profilers.clear();
				break;
			}
			auto grfnum = ParseInteger(argv[argnum]);
			if (!grfnum.has_value() || *grfnum < 1 || static_cast<size_t>(*grfnum) > files.size()) {
				IConsolePrint(CC_WARNING, "GRF number {} out of range, not removing.", *grfnum);
				continue;
			}
			const GRFFile *grf = &files[*grfnum - 1];
			_newgrf_profilers.erase(std::ranges::find(_newgrf_profilers, grf, &NewGRFProfiler::grffile));
		}
		return true;
	}

	/* "start" sub-command */
	if (StrStartsWithIgnoreCase(argv[1], "sta")) {
		format_buffer grfids;
		size_t started = 0;
		for (NewGRFProfiler &pr : _newgrf_profilers) {
			if (!pr.active) {
				pr.Start();
				started++;

				if (!grfids.empty()) grfids.append(", ");
				grfids.format("[{}]", pr.grffile->grfid);
			}
		}
		if (started > 0) {
			IConsolePrint(CC_DEBUG, "Started profiling for GRFID{} {}.", (started > 1) ? "s" : "", grfids);

			if (argv.size() >= 3) {
				auto ticks = StringConsumer{argv[2]}.TryReadIntegerBase<uint64_t>(0);
				if (!ticks.has_value()) {
					IConsolePrint(CC_ERROR, "No valid amount of ticks was given, profiling will not stop automatically.");
				} else {
					NewGRFProfiler::StartTimer(*ticks);
					IConsolePrint(CC_DEBUG, "Profiling will automatically stop after {} ticks.", *ticks);
				}
			}
		} else if (_newgrf_profilers.empty()) {
			IConsolePrint(CC_ERROR, "No GRFs selected for profiling, did not start.");
		} else {
			IConsolePrint(CC_ERROR, "Did not start profiling for any GRFs, all selected GRFs are already profiling.");
		}
		return true;
	}

	/* "stop" sub-command */
	if (StrStartsWithIgnoreCase(argv[1], "sto")) {
		NewGRFProfiler::FinishAll();
		return true;
	}

	/* "abort" sub-command */
	if (StrStartsWithIgnoreCase(argv[1], "abo")) {
		for (NewGRFProfiler &pr : _newgrf_profilers) {
			pr.Abort();
		}
		NewGRFProfiler::AbortTimer();
		return true;
	}

	return false;
}

static bool ConRoadTypeFlagCtl(std::span<std::string_view> argv)
{
	if (argv.size() != 3) {
		IConsolePrint(CC_HELP, "Debug: Road/tram type flag control.");
		return true;
	}

	RoadType rt = ParseType<RoadType>(argv[1]).value_or(ROADTYPE_END);
	auto flag = ParseInteger(argv[2]);
	if (!flag.has_value()) {
		IConsolePrint(CC_ERROR, "Failed to parse: {}", argv[2]);
		return true;
	}

	if (rt >= ROADTYPE_END) return true;
	extern RoadTypeInfo _roadtypes[ROADTYPE_END];

	if (*flag >= 100) {
		ToggleBit(_roadtypes[rt].extra_flags.edit_base(), *flag - 100);
	} else {
		ToggleBit(_roadtypes[rt].flags.edit_base(), *flag);
	}

	return true;
}

static bool ConRailTypeMapColourCtl(std::span<std::string_view> argv)
{
	if (argv.size() != 3) {
		IConsolePrint(CC_HELP, "Debug: Rail type map colour control.");
		return true;
	}

	RailType rt = ParseType<RailType>(argv[1]).value_or(RAILTYPE_END);
	auto map_colour = ParseInteger<uint8_t>(argv[2]);
	if (!map_colour.has_value()) {
		IConsolePrint(CC_ERROR, "Failed to parse: {}", argv[2]);
		return true;
	}

	if (rt >= RAILTYPE_END) return true;
	extern RailTypeInfo _railtypes[RAILTYPE_END];

	_railtypes[rt].map_colour = PixelColour{*map_colour};
	MarkAllViewportMapLandscapesDirty();

	return true;
}

static bool ConSwitchBaseset(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Debug: Try to switch baseset and reload NewGRFs. Usage: 'switch_baseset <baseset-name>'");
		return true;
	}

	for (int i = 0; i < BaseGraphics::GetNumSets(); i++) {
		const GraphicsSet *basegfx = BaseGraphics::GetSet(i);
		if (argv[1] == basegfx->name) {
			extern std::string _switch_baseset;
			_switch_baseset = basegfx->name;
			_check_special_modes = true;
			return true;
		}
	}

	IConsolePrint(CC_WARNING, "No such baseset: {}.", argv[1]);
	return 1;
}

static bool ConConditionalCommon(std::span<std::string_view> argv, int value, const char *value_name, const char *name)
{
	if (argv.size() < 4) {
		IConsolePrint(CC_WARNING, "- Execute command if {} is within the specified range. Usage: '{} <minimum> <maximum> <command...>'", value_name, name);
		return true;
	}

	auto min_value = StringConsumer{argv[1]}.TryReadIntegerBase<int>(10);
	auto max_value = StringConsumer{argv[2]}.TryReadIntegerBase<int>(10);
	if (!min_value.has_value() || !max_value.has_value()) {
		IConsolePrint(CC_ERROR, "Failed to parse values.");
		return true;
	}

	if (value >= *min_value && value <= *max_value) IConsoleCmdExecTokens(argv.subspan(3));

	return true;
}

static bool ConIfYear(std::span<std::string_view> argv)
{
	return ConConditionalCommon(argv, CalTime::CurYear().base(), "the current year (in game)", "if_year");
}

static bool ConIfMonth(std::span<std::string_view> argv)
{
	return ConConditionalCommon(argv, CalTime::CurMonth() + 1, "the current month (in game)", "if_month");
}

static bool ConIfDay(std::span<std::string_view> argv)
{
	return ConConditionalCommon(argv, CalTime::CurDay(), "the current day of the month (in game)", "if_day");
}

static bool ConIfHour(std::span<std::string_view> argv)
{
	TickMinutes minutes = _settings_time.NowInTickMinutes();
	return ConConditionalCommon(argv, minutes.ClockHour(), "the current hour (in game, assuming time is in minutes)", "if_hour");
}

static bool ConIfMinute(std::span<std::string_view> argv)
{
	TickMinutes minutes = _settings_time.NowInTickMinutes();
	return ConConditionalCommon(argv, minutes.ClockMinute(), "the current minute (in game, assuming time is in minutes)", "if_minute");
}

static bool ConIfHourMinute(std::span<std::string_view> argv)
{
	TickMinutes minutes = _settings_time.NowInTickMinutes();
	return ConConditionalCommon(argv, minutes.ClockHHMM(), "the current hour and minute 0000 - 2359 (in game, assuming time is in minutes)", "if_hour_minute");
}

#ifdef _DEBUG
/******************
 *  debug commands
 ******************/

static void IConsoleDebugLibRegister()
{
	IConsole::CmdRegister("resettile",        ConResetTile);
	IConsole::AliasRegister("dbg_echo",       "echo %A; echo %B");
	IConsole::AliasRegister("dbg_echo2",      "echo %!");
}
#endif

/** Show the current framerate statistics. @copydoc IConsoleCmdProc */
static bool ConFramerate(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Show frame rate and game speed information.");
		return true;
	}

	ConPrintFramerate();
	return true;
}

/** Show the framerate statistics window. @copydoc IConsoleCmdProc */
static bool ConFramerateWindow(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Open the frame rate window.");
		return true;
	}

	if (_network_dedicated) {
		IConsolePrint(CC_ERROR, "Can not open frame rate window on a dedicated server.");
		return false;
	}

	ShowFramerateWindow();
	return true;
}

static bool ConFindNonRealisticBrakingSignal(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Find the next signal tile which prevents enabling of realistic braking");
		return true;
	}

	for (TileIndex t(0); t < Map::Size(); t++) {
		if (IsTileType(t, TileType::Railway) && GetRailTileType(t) == RailTileType::Signals) {
			uint signals = GetPresentSignals(t);
			if ((signals & 0x3) & ((signals & 0x3) - 1) || (signals & 0xC) & ((signals & 0xC) - 1)) {
				/* Signals in both directions */
				ScrollMainWindowToTile(t);
				SetRedErrorSquare(t);
				return true;
			}
			if (((signals & 0x3) && IsSignalTypeUnsuitableForRealisticBraking(GetSignalType(t, TRACK_LOWER))) ||
					((signals & 0xC) && IsSignalTypeUnsuitableForRealisticBraking(GetSignalType(t, TRACK_UPPER)))) {
				/* Banned signal types present */
				ScrollMainWindowToTile(t);
				SetRedErrorSquare(t);
				return true;
			}
		}
	}

	return true;
}

static bool ConFindMissingObject(std::span<std::string_view> argv)
{
	if (argv.empty()) {
		IConsolePrint(CC_HELP, "Find the next object tile where the spec is missing");
		return true;
	}

	extern TileIndex FindMissingObjectTile();
	TileIndex t = FindMissingObjectTile();
	if (t != INVALID_TILE) {
		ScrollMainWindowToTile(t);
		SetRedErrorSquare(t);
	}

	return true;
}

/** Dump information about some NewGRF types. @copydoc IConsoleCmdProc */
static bool ConDumpInfo(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Dump debugging information.");
		IConsolePrint(CC_HELP, "Usage: 'dump_info roadtypes|railtypes|cargotypes'.");
		IConsolePrint(CC_HELP, "  Show information about road/tram types, rail types or cargo types.");
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "roadtypes")) {
		ConDumpRoadTypes(argv);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "railtypes")) {
		ConDumpRailTypes(argv);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "cargotypes")) {
		ConDumpCargoTypes(argv);
		return true;
	}

	return false;
}

/*
 * Road vehicle transport (RoRo): the 'rvtransport' console command is a debug and self-test tool
 * used by the regression scripts in testrun\, not something a player needs. It is only compiled in
 * when the CMake option RORO_DEBUG_COMMANDS is enabled (off by default), so that a playtest build
 * has no such command at all. Everything it needs - including the debug helpers of
 * roadveh_transport.h - lives behind the same guard.
 */
#ifdef RORO_DEBUG_COMMANDS

/**
 * Debug and self-test command for the road vehicle transport (RoRo) feature.
 */
/**
 * RoRo debug helper: copy the road vehicle transport fields of an order list entry into the
 * vehicle's current order. The loading loop reads the current order copy and a paused vehicle does
 * not re-read its order list, so the debug commands have to keep the two in sync; they are debug
 * commands, so this is done unconditionally.
 */
static void RVTransportDebugSyncCurrentOrder(Vehicle *v, VehicleOrderID order_index)
{
	if (v == nullptr) return;
	const Order *o = v->GetOrder(order_index);
	if (o == nullptr) return;
	v->current_order.GetRVTransportFlagsRef() = o->GetRVTransportFlags();
	v->current_order.GetRVTransportLoadStateRef() = o->GetRVTransportLoadState();
	v->current_order.GetRVTransportCargoModeRef() = o->GetRVTransportCargoMode();
	v->current_order.GetRVTransportCargoRef() = o->GetRVTransportCargo();
	v->current_order.GetRVTransportMinWaitRef() = o->GetRVTransportMinWait();
	v->current_order.GetRVTransportSlotRef() = o->GetRVTransportSlot();
	v->current_order.GetRVTransportMaxRef() = o->GetRVTransportMax();
}

static bool ConRVTransport(std::span<std::string_view> argv)
{
	auto get_veh = [](std::string_view s) -> Vehicle * {
		/* Convenience: 'firstrv' / 'firsttrain' pick the first front vehicle of that type. */
		if (StrEqualsIgnoreCase(s, "firstrv")) {
			for (Vehicle *v : Vehicle::Iterate()) {
				if (v->type == VehicleType::Road && v->IsFrontEngine()) return v;
			}
			return nullptr;
		}
		if (StrEqualsIgnoreCase(s, "firsttrain")) {
			for (Vehicle *v : Vehicle::Iterate()) {
				if (v->type == VehicleType::Train && v->IsFrontEngine()) return v;
			}
			return nullptr;
		}
		return Vehicle::GetIfValid(ParseType<VehicleID>(s).value_or(VehicleID::Invalid()));
	};

	if (argv.size() < 2) {
		IConsolePrint(CC_HELP, "Road vehicle transport (RoRo) debug command. Usage:");
		IConsolePrint(CC_HELP, "  rvtransport list");
		IConsolePrint(CC_HELP, "  rvtransport wait <vehicle_id> on|off");
		IConsolePrint(CC_HELP, "  rvtransport orderflag <vehicle_id> load|unload");
		IConsolePrint(CC_HELP, "  rvtransport modify <vehicle_id> <order_index> load|unload|dest   (uses the real order-modify command)");
		IConsolePrint(CC_HELP, "  rvtransport attach <carrier_id> <rv_id> [force]");
		IConsolePrint(CC_HELP, "  rvtransport toggle <vehicle_id> <order_nr> load|unload|dest|wait");
		IConsolePrint(CC_HELP, "  rvtransport setflags <vehicle_id> <order_nr> <flags>");
		IConsolePrint(CC_HELP, "  rvtransport destroy <vehicle_id>");
		IConsolePrint(CC_HELP, "  rvtransport criteria <vehicle_id> <order_nr> loadstate any|empty|full");
		IConsolePrint(CC_HELP, "  rvtransport criteria <vehicle_id> <order_nr> cargo any|<cargo_id> [carrying]");
		IConsolePrint(CC_HELP, "  rvtransport criteria <vehicle_id> <order_nr> minwait <days>");
		IConsolePrint(CC_HELP, "  rvtransport criteria <vehicle_id> <order_nr> slot any|<slot_id>");
		IConsolePrint(CC_HELP, "  rvtransport criteria <vehicle_id> <order_nr> max <count>   # 0 = no limit");
		IConsolePrint(CC_HELP, "  rvtransport mkslot <name> [max_occupancy]   # create a road vehicle slot");
		IConsolePrint(CC_HELP, "  rvtransport slot <vehicle_id> <slot_id> on|off");
		IConsolePrint(CC_HELP, "  rvtransport carried <carrier_id>");
		IConsolePrint(CC_HELP, "  rvtransport release <rv_id>");
		IConsolePrint(CC_HELP, "  rvtransport detach <carrier_id> <station_id> [force]");
		IConsolePrint(CC_HELP, "  rvtransport selftest");
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "list")) {
		IConsolePrint(CC_DEFAULT, "road vehicles (up to 12):");
		int n = 0;
		for (Vehicle *v : Vehicle::Iterate()) {
			if (v->type != VehicleType::Road || !v->IsFrontEngine()) continue;
			IConsolePrint(CC_DEFAULT, "  rv #{} tile=0x{:X} flags={} stopped={} hidden={} on_board={}",
					v->index.base(), v->tile.base(), v->rv_transport_flags,
					v->vehstatus.Test(VehState::Stopped), v->vehstatus.Test(VehState::Hidden), RVTransportCountOnCarrier(v));
			if (++n >= 12) break;
		}
		IConsolePrint(CC_DEFAULT, "carriers (up to 12 trains/ships/aircraft):");
		n = 0;
		for (Vehicle *v : Vehicle::Iterate()) {
			if (v->type != VehicleType::Train && v->type != VehicleType::Ship && v->type != VehicleType::Aircraft) continue;
			if (!v->IsPrimaryVehicle()) continue;
			IConsolePrint(CC_DEFAULT, "  #{} type={} tile=0x{:X} carrying={}",
					v->index.base(), (int)v->type, v->tile.base(), RVTransportCountOnCarrier(v));
			if (++n >= 12) break;
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "state")) {
		if (argv.size() != 3) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		IConsolePrint(CC_DEFAULT, "vehicle #{}: type={} flags={} tile={} hidden={} stopped={} by={} part={} weight={} waiting_tick={}",
				v->index.base(), (int)v->type, v->rv_transport_flags, v->tile.base(),
				v->vehstatus.Test(VehState::Hidden), v->vehstatus.Test(VehState::Stopped),
				v->transported_by.base(), v->transported_host_part.base(), v->transported_weight, v->transport_wait_tick);
		if (v->type == VehicleType::Road) {
			/* Show every part of an articulated road vehicle: all of them must be carried together. */
			uint parts = 0;
			for (const Vehicle *u = v; u != nullptr; u = u->Next()) {
				IConsolePrint(CC_DEFAULT, "  part {}: #{} flags={} tile=0x{:X} hidden={} stopped={} state={} artic={}",
						parts, u->index.base(), u->rv_transport_flags, u->tile.base(),
						u->vehstatus.Test(VehState::Hidden), u->vehstatus.Test(VehState::Stopped),
						(int)RoadVehicle::From(u)->state, u->IsArticulatedPart());
				IConsolePrint(CC_DEFAULT, "    cargo: type={} cap={} stored={} group={}",
						(int)u->cargo_type, u->cargo_cap, u->cargo.StoredCount(), u->group_id.base());
				parts++;
			}
			IConsolePrint(CC_DEFAULT, "  weights: unladen={}t on_board={} parts={}", RVTransportGetVehicleWeightTonnes(v), RVTransportCountOnCarrier(v), parts);
			IConsolePrint(CC_DEFAULT, "  declared_dest={} (station the road vehicle itself wants to be dropped at)",
					RVTransportGetDeclaredDestination(v).base());
			std::vector<TraceRestrictSlotID> held_slots;
			TraceRestrictGetVehicleSlots(v->index, held_slots);
			for (const TraceRestrictSlotID slot : held_slots) {
				IConsolePrint(CC_DEFAULT, "  slot: {} (name='{}')", slot.base(), TraceRestrictSlot::Get(slot)->name);
			}
		} else if (v->type == VehicleType::Train) {
			/* Show that the carrier is heavier while it carries road vehicles (ConsistChanged()
			 * recomputes the cached weight, which includes them). */
			const uint32_t carried = RVTransportGetCarriedWeightTonnes(v);
			const uint32_t total = Train::From(v)->gcache.cached_weight;
			IConsolePrint(CC_DEFAULT, "  weights: carried={}t total_incl_carried={}t own={}t",
					carried, total, (total >= carried) ? total - carried : 0);
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "wait")) {
		if (argv.size() != 4) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const bool on = StrEqualsIgnoreCase(argv[3], "on");
		RVTransportSetWaiting(v, on);
		IConsolePrint(CC_DEFAULT, "vehicle #{} waiting={} flags={}", v->index.base(), on, v->rv_transport_flags);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "orderflag")) {
		if (argv.size() != 4) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		uint8_t bit = 0;
		if (StrEqualsIgnoreCase(argv[3], "load")) bit = ORVTF_LOAD;
		else if (StrEqualsIgnoreCase(argv[3], "unload")) bit = ORVTF_UNLOAD;
		else if (StrEqualsIgnoreCase(argv[3], "unloadall")) bit = ORVTF_UNLOAD_ALL;
		else { IConsolePrint(CC_ERROR, "flag must be 'load', 'unload' or 'unloadall'"); return true; }
		v->current_order.GetRVTransportFlagsRef() |= bit;
		Order *o = v->GetOrder(v->cur_real_order_index);
		if (o != nullptr) o->GetRVTransportFlagsRef() |= bit;
		IConsolePrint(CC_DEFAULT, "orderflag: vehicle #{} flags={} (order list entry updated={})",
				v->index.base(), v->current_order.GetRVTransportFlags(), o != nullptr);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "modify")) {
		if (argv.size() != 5) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const VehicleOrderID order_index = ParseType<VehicleOrderID>(argv[3]).value_or(INVALID_VEH_ORDER_ID);
		if (order_index == INVALID_VEH_ORDER_ID) { IConsolePrint(CC_ERROR, "invalid order index"); return true; }
		uint8_t bit = 0;
		if (StrEqualsIgnoreCase(argv[4], "load")) bit = ORVTF_LOAD;
		else if (StrEqualsIgnoreCase(argv[4], "unload")) bit = ORVTF_UNLOAD;
		else if (StrEqualsIgnoreCase(argv[4], "dest")) bit = ORVTF_MATCH_DEST;
		else if (StrEqualsIgnoreCase(argv[4], "wait")) bit = ORVTF_WAIT;
		else if (StrEqualsIgnoreCase(argv[4], "unloadall")) bit = ORVTF_UNLOAD_ALL;
		else { IConsolePrint(CC_ERROR, "flag must be 'load', 'unload', 'dest', 'wait' or 'unloadall'"); return true; }
		const Order *o = v->GetOrder(order_index);
		if (o == nullptr) { IConsolePrint(CC_ERROR, "order {} not found (vehicle has {} orders)", order_index, v->GetNumOrders()); return true; }
		uint8_t nflags = o->GetRVTransportFlags();
		nflags = ((nflags & bit) != 0) ? (nflags & ~bit) : (nflags | bit);
		/* Commands check ownership against the company executing them (_current_company); the GUI also uses
		 * _local_company. Set both temporarily so this debug command works on a dedicated server too. */
		const CompanyID old_local_company = _local_company;
		const CompanyID old_current_company = _current_company;
		_local_company = v->owner;
		_current_company = v->owner;
		const CommandCost res = CmdModifyOrder(DoCommandFlags{DoCommandFlag::Execute}, v->index, order_index, MOF_RV_TRANSPORT, nflags, INVALID_CARGO, std::string{});
		_current_company = old_current_company;
		_local_company = old_local_company;
		const bool ok = res.Succeeded();
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "modify: {} (vehicle #{}, order {}, station order {}, flags -> {}), error: {}",
				ok ? "OK" : "FAILED", v->index.base(), order_index, o->IsType(OT_GOTO_STATION), nflags,
				res.GetErrorMessage() != INVALID_STRING_ID ? GetString(res.GetErrorMessage()) : std::string("<none>"));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "toggle")) {
		/* Applies the same flag-consistency rules as the order window's check boxes, so that the
		 * behaviour of the GUI can be exercised on a dedicated server. */
		if (argv.size() != 5) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const VehicleOrderID order_index = ParseType<VehicleOrderID>(argv[3]).value_or(INVALID_VEH_ORDER_ID);
		if (order_index == INVALID_VEH_ORDER_ID) { IConsolePrint(CC_ERROR, "invalid order index"); return true; }
		uint8_t bit = 0;
		if (StrEqualsIgnoreCase(argv[4], "load")) bit = ORVTF_LOAD;
		else if (StrEqualsIgnoreCase(argv[4], "unload")) bit = ORVTF_UNLOAD;
		else if (StrEqualsIgnoreCase(argv[4], "dest")) bit = ORVTF_MATCH_DEST;
		else if (StrEqualsIgnoreCase(argv[4], "wait")) bit = ORVTF_WAIT;
		else if (StrEqualsIgnoreCase(argv[4], "unloadall")) bit = ORVTF_UNLOAD_ALL;
		else { IConsolePrint(CC_ERROR, "flag must be 'load', 'unload', 'dest', 'wait' or 'unloadall'"); return true; }
		const Order *o = v->GetOrder(order_index);
		if (o == nullptr) { IConsolePrint(CC_ERROR, "order {} not found (vehicle has {} orders)", order_index, v->GetNumOrders()); return true; }
		const uint8_t old_flags = o->GetRVTransportFlags();
		const uint8_t nflags = RVTransportToggleOrderFlag(old_flags, bit, v->type == VehicleType::Road);
		const CompanyID old_local_company = _local_company;
		const CompanyID old_current_company = _current_company;
		_local_company = v->owner;
		_current_company = v->owner;
		const CommandCost res = CmdModifyOrder(DoCommandFlags{DoCommandFlag::Execute}, v->index, order_index, MOF_RV_TRANSPORT, nflags, INVALID_CARGO, std::string{});
		_current_company = old_current_company;
		_local_company = old_local_company;
		const bool ok = res.Succeeded();
		if (ok) RVTransportDebugSyncCurrentOrder(v, order_index);
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "toggle: {} (vehicle #{} type={} order {} flags {} -> {}), error: {}",
				ok ? "OK" : "FAILED", v->index.base(), (int)v->type, order_index, old_flags, nflags,
				res.GetErrorMessage() != INVALID_STRING_ID ? GetString(res.GetErrorMessage()) : std::string("<none>"));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "setflags")) {
		/* Raw setter, used to put an order into a known state before testing the toggling rules. */
		if (argv.size() != 5) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const VehicleOrderID order_index = ParseType<VehicleOrderID>(argv[3]).value_or(INVALID_VEH_ORDER_ID);
		if (order_index == INVALID_VEH_ORDER_ID) { IConsolePrint(CC_ERROR, "invalid order index"); return true; }
		const uint8_t nflags = ParseType<uint8_t>(argv[4]).value_or(0);
		const Order *o = v->GetOrder(order_index);
		if (o == nullptr) { IConsolePrint(CC_ERROR, "order {} not found (vehicle has {} orders)", order_index, v->GetNumOrders()); return true; }
		const CompanyID old_local_company = _local_company;
		const CompanyID old_current_company = _current_company;
		_local_company = v->owner;
		_current_company = v->owner;
		const CommandCost res = CmdModifyOrder(DoCommandFlags{DoCommandFlag::Execute}, v->index, order_index, MOF_RV_TRANSPORT, nflags, INVALID_CARGO, std::string{});
		_current_company = old_current_company;
		_local_company = old_local_company;
		const bool ok = res.Succeeded();
		if (ok) RVTransportDebugSyncCurrentOrder(v, order_index);
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "setflags: {} (vehicle #{} order {} -> {}), error: {}",
				ok ? "OK" : "FAILED", v->index.base(), order_index, nflags,
				res.GetErrorMessage() != INVALID_STRING_ID ? GetString(res.GetErrorMessage()) : std::string("<none>"));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "destroy")) {
		/* Destroy a vehicle, to test what happens to the road vehicles it carries. Uses the same
		 * emergency path as the built-in 'delete_vehicle_id' command, which is registered for
		 * non-network (GUI) clients only and therefore unavailable on a dedicated server. */
		if (argv.size() != 3) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const VehicleID id = v->index;
		extern void ConsoleRemoveVehicle(VehicleID id);
		ConsoleRemoveVehicle(id);
		IConsolePrint(CC_DEFAULT, "destroy: vehicle #{} (still present after destroy: {})", id.base(), Vehicle::GetIfValid(id) != nullptr);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "orders")) {
		if (argv.size() != 3) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		IConsolePrint(CC_DEFAULT, "vehicle #{} type={} has {} orders (current index {}):",
				v->index.base(), (int)v->type, v->GetNumOrders(), v->cur_real_order_index);
		for (VehicleOrderID i = 0; i < v->GetNumOrders(); i++) {
			const Order *o = v->GetOrder(i);
			if (o == nullptr) continue;
			const uint8_t rvf = o->GetRVTransportFlags();
			/* The station of a station order is printed by id and name: the game itself only shows the
			 * name, and two stations can share one. */
			std::string dest = "<none>";
			int dest_id = -1;
			if (o->IsType(OT_GOTO_STATION)) {
				const StationID st_id = o->GetDestination().ToStationID();
				dest_id = (int)st_id.base();
				dest = Station::IsValidID(st_id) ? GetString(STR_STATION_NAME, st_id) : std::string("<invalid>");
			}
			IConsolePrint(CC_DEFAULT, "  [{}] station={} depot={} waypoint={} dest={} '{}' load={} unload={} rvflags={}{}{}{}{}",
					i, o->IsType(OT_GOTO_STATION), o->IsType(OT_GOTO_DEPOT), o->IsType(OT_GOTO_WAYPOINT),
					dest_id, dest,
					(int)o->GetLoadType(), (int)o->GetUnloadType(), rvf,
					((rvf & ORVTF_LOAD) != 0) ? " RV_LOAD" : "",
					((rvf & ORVTF_UNLOAD) != 0) ? " RV_UNLOAD" : "",
					((rvf & ORVTF_MATCH_DEST) != 0) ? " RV_MATCH_DEST" : "",
					((rvf & ORVTF_UNLOAD_ALL) != 0) ? " RV_UNLOAD_ALL" : "");
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "sim")) {
		/* Simulate the carrier-side scan: put a road vehicle into the waiting state at the carrier's
		 * current order station, then run exactly the same lookup + attach the load loop uses. */
		if (argv.size() < 4) return false;
		Vehicle *carrier = get_veh(argv[2]);
		Vehicle *rv = get_veh(argv[3]);
		if (carrier == nullptr || rv == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		carrier = carrier->First();
		const StationID st_id = carrier->current_order.GetDestination().ToStationID();
		Station *st = Station::GetIfValid(st_id);
		if (st == nullptr) { IConsolePrint(CC_ERROR, "carrier's current order has no station destination"); return true; }

		rv->last_station_visited = st->index;
		RVTransportSetWaiting(rv, true);
		IConsolePrint(CC_DEFAULT, "sim: rv #{} waiting at station #{} flags={} stopped={}",
				rv->index.base(), st->index.base(), rv->rv_transport_flags, rv->vehstatus.Test(VehState::Stopped));

		const uint8_t rvf = carrier->current_order.GetRVTransportFlags();
		Vehicle *found = RVTransportFindWaitingAtStation(st, carrier); // applies the order's selection criteria
		const bool attached = (found != nullptr) ? RVTransportAttachAuto(carrier, found, false) : false;
		IConsolePrint(attached ? CC_DEFAULT : CC_ERROR, "sim: scan found={} attached={} carrying={} (carrier order rvflags={} declared dest of rv={} criteria={})",
				found != nullptr, attached, RVTransportCountOnCarrier(carrier), rvf, RVTransportGetDeclaredDestination(rv).base(),
				RVTransportOrderHasCriteria(carrier->current_order));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "setwaiting")) {
		/* Debug helper: put a road vehicle into the waiting state at the station of a carrier's current
		 * order, without loading it (the first half of what `sim` does). Lets a script set up the
		 * station state and then trigger the loading code path from a *part* of the carrier. */
		if (argv.size() != 4) return false;
		Vehicle *carrier = get_veh(argv[2]);
		Vehicle *rv = get_veh(argv[3]);
		if (carrier == nullptr || rv == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		if (rv->type != VehicleType::Road) { IConsolePrint(CC_ERROR, "not a road vehicle"); return true; }
		carrier = carrier->First();
		Station *st = Station::GetIfValid(carrier->current_order.GetDestination().ToStationID());
		if (st == nullptr) { IConsolePrint(CC_ERROR, "carrier's current order has no station destination"); return true; }
		rv->last_station_visited = st->index;
		RVTransportSetWaiting(rv, true);
		IConsolePrint(CC_DEFAULT, "setwaiting: rv #{} waiting at station #{} flags={} stopped={}",
				rv->index.base(), st->index.base(), rv->rv_transport_flags, rv->vehstatus.Test(VehState::Stopped));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "loadfrom")) {
		/* Debug helper: run the carrier-side loading code of LoadUnloadVehicle() as if the given
		 * *part* of the carrier had entered the station. A multi-part carrier (a multi-hold ship, for
		 * instance) is processed part by part, while the road vehicles it carries belong to the front
		 * vehicle, so this is the path which has to resolve the part to its carrier. */
		if (argv.size() != 4) return false;
		Vehicle *part = get_veh(argv[2]);
		Vehicle *rv = get_veh(argv[3]);
		if (part == nullptr || rv == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		Vehicle *carrier = part->First();
		Station *st = Station::GetIfValid(carrier->current_order.GetDestination().ToStationID());
		if (st == nullptr) { IConsolePrint(CC_ERROR, "carrier's current order has no station destination"); return true; }

		const uint8_t rvf = carrier->current_order.GetRVTransportFlags();
		Vehicle *found = RVTransportFindWaitingAtStation(st, carrier);
		const bool attached = (found != nullptr) ? RVTransportAttachAuto(carrier, found, false) : false;
		IConsolePrint(CC_DEFAULT, "loadfrom: part #{} -> carrier #{} order rvflags={} found={} attached={} carrying={}",
				part->index.base(), carrier->index.base(), rvf, found != nullptr, attached, RVTransportCountOnCarrier(carrier));
		Vehicle *first = RVTransportFindFirstOnCarrier(carrier);
		if (first != nullptr) {
			IConsolePrint(CC_DEFAULT, "loadfrom: carried rv #{} by={} host_part={}", first->index.base(),
					first->transported_by.base(), first->transported_host_part.base());
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "criteria")) {
		/* Set one selection criterion of a station order, in the same way the order window does (the
		 * debug command exists so that the criteria can be exercised on a dedicated server). */
		if (argv.size() < 6) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const VehicleOrderID order_index = ParseType<VehicleOrderID>(argv[3]).value_or(INVALID_VEH_ORDER_ID);
		if (order_index == INVALID_VEH_ORDER_ID) { IConsolePrint(CC_ERROR, "invalid order index"); return true; }
		const Order *o = v->GetOrder(order_index);
		if (o == nullptr) { IConsolePrint(CC_ERROR, "order {} not found (vehicle has {} orders)", order_index, v->GetNumOrders()); return true; }

		ModifyOrderFlags mof = MOF_END;
		uint16_t data = 0;
		CargoType cargo = INVALID_CARGO;
		const std::string_view key = argv[4];
		const std::string_view value = argv[5];

		if (StrEqualsIgnoreCase(key, "loadstate")) {
			mof = MOF_RV_LOAD_STATE;
			if (StrEqualsIgnoreCase(value, "any")) data = RVTLS_ANY;
			else if (StrEqualsIgnoreCase(value, "empty")) data = RVTLS_EMPTY;
			else if (StrEqualsIgnoreCase(value, "full")) data = RVTLS_FULL;
			else { IConsolePrint(CC_ERROR, "loadstate must be 'any', 'empty' or 'full'"); return true; }
		} else if (StrEqualsIgnoreCase(key, "cargo")) {
			mof = MOF_RV_CARGO_MODE;
			if (StrEqualsIgnoreCase(value, "any") || StrEqualsIgnoreCase(value, "none")) {
				data = RVTC_ANY;
			} else {
				const CargoType c = static_cast<CargoType>(ParseType<uint8_t>(value).value_or(0xFF));
				if (!IsValidCargoType(c)) { IConsolePrint(CC_ERROR, "cargo must be <cargo id>, 'any' or 'none'"); return true; }
				cargo = c;
				data = (argv.size() > 6 && StrEqualsIgnoreCase(argv[6], "carrying")) ? RVTC_IS_CARRYING : RVTC_CAN_CARRY;
			}
		} else if (StrEqualsIgnoreCase(key, "minwait")) {
			mof = MOF_RV_MIN_WAIT;
			data = ParseType<uint16_t>(value).value_or(0);
		} else if (StrEqualsIgnoreCase(key, "slot")) {
			mof = MOF_RV_SLOT;
			if (StrEqualsIgnoreCase(value, "any") || StrEqualsIgnoreCase(value, "none")) {
				data = 0;
			} else {
				const uint16_t slot_raw = ParseType<uint16_t>(value).value_or(0xFFFF);
				const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{slot_raw});
				if (slot == nullptr) { IConsolePrint(CC_ERROR, "slot must be <slot id>, 'any' or 'none'"); return true; }
				data = static_cast<uint16_t>(slot_raw + 1);
			}
		} else if (StrEqualsIgnoreCase(key, "max")) {
			mof = MOF_RV_MAX;
			data = ParseType<uint16_t>(value).value_or(0);
		} else {
			IConsolePrint(CC_ERROR, "criteria key must be 'loadstate', 'cargo', 'minwait', 'slot' or 'max'");
			return true;
		}

		const CompanyID old_local_company = _local_company;
		const CompanyID old_current_company = _current_company;
		_local_company = v->owner;
		_current_company = v->owner;
		const CommandCost res = CmdModifyOrder(DoCommandFlags{DoCommandFlag::Execute}, v->index, order_index, mof, data, cargo, std::string{});
		_current_company = old_current_company;
		_local_company = old_local_company;
		const bool ok = res.Succeeded();
		if (ok) RVTransportDebugSyncCurrentOrder(v, order_index);
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "criteria: {} (vehicle #{} order {} {}={}), load_state={} cargo_mode={} cargo={} min_wait={} slot={} max={}",
				ok ? "OK" : "FAILED", v->index.base(), order_index, key, value,
				o->GetRVTransportLoadState(), o->GetRVTransportCargoMode(), o->GetRVTransportCargo(),
				o->GetRVTransportMinWait(), o->GetRVTransportSlot(), o->GetRVTransportMax());
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "mkslot")) {
		/* Create a road vehicle trace restrict slot, so that the "slot" selection criterion can be
		 * exercised without the GUI. The owner is the first company with a vehicle (a dedicated
		 * server has no local company). */
		if (argv.size() < 3) return false;
		CompanyID owner = _local_company;
		if (!Company::IsValidID(owner)) {
			for (const Vehicle *v : Vehicle::Iterate()) {
				if (v->type < VehicleType::CompanyEnd && Company::IsValidID(v->owner)) { owner = v->owner; break; }
			}
		}
		if (!Company::IsValidID(owner)) { IConsolePrint(CC_ERROR, "no company to own the slot"); return true; }

		TraceRestrictCreateSlotCmdData data;
		data.vehtype = VehicleType::Road;
		data.parent = INVALID_TRACE_RESTRICT_SLOT_GROUP;
		data.name = std::string{argv[2]};
		data.max_occupancy = (argv.size() > 3) ? ParseType<uint32_t>(argv[3]).value_or(TRACE_RESTRICT_SLOT_DEFAULT_MAX_OCCUPANCY) : TRACE_RESTRICT_SLOT_DEFAULT_MAX_OCCUPANCY;

		const CompanyID old_local_company = _local_company;
		const CompanyID old_current_company = _current_company;
		_local_company = owner;
		_current_company = owner;
		const CommandCost res = CmdCreateTraceRestrictSlot(DoCommandFlags{DoCommandFlag::Execute}, data);
		_current_company = old_current_company;
		_local_company = old_local_company;
		const bool ok = res.Succeeded();
		TraceRestrictSlotID created = TraceRestrictSlotID::Invalid();
		if (ok) {
			for (const TraceRestrictSlot *slot : TraceRestrictSlot::Iterate()) {
				if (slot->owner == owner && slot->name == data.name) { created = slot->index; break; }
			}
		}
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "mkslot: {} (name='{}' id={} vehtype=road)", ok ? "OK" : "FAILED", data.name, created.base());
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "slot")) {
		/* Add or remove a vehicle from a trace restrict slot (test helper for the slot criterion). */
		if (argv.size() != 5) return false;
		Vehicle *v = get_veh(argv[2]);
		const uint16_t slot_raw = ParseType<uint16_t>(argv[3]).value_or(0xFFFF);
		const TraceRestrictSlot *slot = TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{slot_raw});
		if (v == nullptr || slot == nullptr) { IConsolePrint(CC_ERROR, "vehicle or slot not found"); return true; }
		const bool on = StrEqualsIgnoreCase(argv[4], "on");

		const CompanyID old_local_company = _local_company;
		const CompanyID old_current_company = _current_company;
		_local_company = slot->owner;
		_current_company = slot->owner;
		const CommandCost res = on
				? CmdAddVehicleTraceRestrictSlot(DoCommandFlags{DoCommandFlag::Execute}, slot->index, v->index)
				: CmdRemoveVehicleTraceRestrictSlot(DoCommandFlags{DoCommandFlag::Execute}, slot->index, v->index);
		_current_company = old_current_company;
		_local_company = old_local_company;
		const bool ok = res.Succeeded();
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "slot: {} (vehicle #{} slot {} occupant={})",
				ok ? "OK" : "FAILED", v->index.base(), slot_raw, TraceRestrictSlot::GetIfValid(TraceRestrictSlotID{slot_raw})->IsOccupant(v->index));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "row")) {
		/* Debug: which road vehicle does line <row> of the train details "carried" tab show? This is the
		 * mapping the window's click handler uses, so a script can check that clicking a line opens the
		 * right vehicle. */
		if (argv.size() != 4) return false;
		Vehicle *carrier = get_veh(argv[2]);
		if (carrier == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const int row = ParseType<int>(argv[3]).value_or(-1);
		extern const Vehicle *GetTrainDetailsCarriedVehicleRow(VehicleID veh_id, int row);
		const Vehicle *rv = GetTrainDetailsCarriedVehicleRow(carrier->First()->index, row);
		if (rv == nullptr) {
			IConsolePrint(CC_ERROR, "row: carrier #{} line {} has no road vehicle", carrier->First()->index.base(), row);
		} else {
			IConsolePrint(CC_DEFAULT, "row: carrier #{} line {} -> rv #{} (unit={}, cargo={}/{}, weight={}t, declared_dest={})",
					carrier->First()->index.base(), row, rv->index.base(), rv->unitnumber, rv->cargo.StoredCount(),
					rv->cargo_cap, rv->transported_weight, RVTransportGetDeclaredDestination(rv).base());
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "carried")) {
		/* List the road vehicles a carrier holds (the same list the train details window shows). */
		if (argv.size() != 3) return false;
		Vehicle *carrier = get_veh(argv[2]);
		if (carrier == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		carrier = carrier->First();
		std::vector<const Vehicle *> carried;
		RVTransportGetCarriedVehicles(carrier, carried);
		IConsolePrint(CC_DEFAULT, "carrier #{} holds {} road vehicle(s):", carrier->index.base(), carried.size());
		for (const Vehicle *rv : carried) {
			IConsolePrint(CC_DEFAULT, "  rv #{} unit={} cargo={} stored={} weight={}t declared_dest={}",
					rv->index.base(), rv->unitnumber, (int)rv->cargo_type, rv->cargo.StoredCount(), rv->transported_weight,
					RVTransportGetDeclaredDestination(rv).base());
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "setcurrent")) {
		/* Debug helper: make one of the vehicle's orders its current order, optionally as if the
		 * vehicle had just arrived at that station (the loading order which Vehicle::BeginLoading()
		 * derives from it). Order-driven behaviour cannot be tested on a dedicated server otherwise,
		 * because no vehicle can be driven around there. */
		if (argv.size() < 4 || argv.size() > 5) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		const VehicleOrderID order_index = ParseType<VehicleOrderID>(argv[3]).value_or(INVALID_VEH_ORDER_ID);
		if (order_index == INVALID_VEH_ORDER_ID) { IConsolePrint(CC_ERROR, "invalid order index"); return true; }
		const Order *o = v->GetOrder(order_index);
		if (o == nullptr) { IConsolePrint(CC_ERROR, "order {} not found (vehicle has {} orders)", order_index, v->GetNumOrders()); return true; }
		v->current_order = *o;
		v->cur_real_order_index = order_index;
		if (argv.size() == 5 && StrEqualsIgnoreCase(argv[4], "loading")) v->current_order.MakeLoading(true);
		IConsolePrint(CC_DEFAULT, "setcurrent: vehicle #{} order {} type={} station={} rvflags={} loading={}",
				v->index.base(), order_index, (int)v->current_order.GetType(), v->current_order.IsType(OT_GOTO_STATION),
				v->current_order.GetRVTransportFlags(), v->current_order.IsType(OT_LOADING));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "dump")) {
		/* Debug: dump everything about the road vehicle transport in this game (road vehicles with their
		 * state and declared destination, carriers with their parts, orders and carried vehicles, and
		 * whether the vehicles on board could be put down at the station the carrier is heading for). */
		RVTransportDebugDump();
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "station")) {
		/* Debug: rvtransport station <station_id> [rv_id] - why can (not) this road vehicle be put
		 * down at this station? */
		if (argv.size() < 3 || argv.size() > 4) return false;
		const StationID st_id = ParseType<StationID>(argv[2]).value_or(StationID::Invalid());
		Station *st = Station::GetIfValid(st_id);
		if (st == nullptr) { IConsolePrint(CC_ERROR, "station not found"); return true; }
		Vehicle *rv = (argv.size() == 4) ? get_veh(argv[3]) : nullptr;
		RVTransportDebugStation(rv, st);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "arrive")) {
		/* Debug helper: run the engine's own station arrival for a vehicle (Vehicle::BeginLoading()),
		 * which is what registers it in the station's list of loading vehicles and gives it a cargo
		 * payment. Refuses when the vehicle still has a cargo payment (that would assert), so that a
		 * script can build the "really arrived and waiting" state the game produces on its own. */
		if (argv.size() != 3) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		if (v->cargo_payment != nullptr) { IConsolePrint(CC_ERROR, "arrive: vehicle #{} still has a cargo payment (already at a station?)", v->index.base()); return true; }
		v->BeginLoading();
		IConsolePrint(CC_DEFAULT, "arrive: vehicle #{} order type={} in a station loading list={} payment={} load_unload_ticks={} state={}",
				v->index.base(), (int)v->current_order.GetType(), RVTransportDebugStationLists(v),
				(v->cargo_payment != nullptr), v->load_unload_ticks, (int)RoadVehicle::From(v)->state);
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "invariants")) {
		/* Debug: the state a carried road vehicle must not have left behind at the station it was
		 * picked up at (see RVTransportLeaveBoardingStation()). */
		if (argv.size() != 3) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		IConsolePrint(CC_DEFAULT, "invariants: vehicle #{} in a station loading list={} cargo_payment={} load_unload_ticks={} loading_finished={} current order type={} carried={}",
				v->index.base(), RVTransportDebugStationLists(v), (v->cargo_payment != nullptr),
				v->load_unload_ticks, v->vehicle_flags.Test(VehicleFlag::LoadingFinished),
				(int)v->current_order.GetType(),
				((v->rv_transport_flags & Vehicle::RV_TRANSPORT_CARRIED) != 0));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "parts")) {
		/* Show every part of a carrier: what cargo it holds, how many tonnes of road vehicles it can
		 * take and whether it currently holds any (this is what decides which part a road vehicle is
		 * loaded onto, and therefore whose sprite changes to the "loaded" one). */
		if (argv.size() != 3) return false;
		Vehicle *carrier = get_veh(argv[2]);
		if (carrier == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		if (carrier->type == VehicleType::Road) { IConsolePrint(CC_ERROR, "a road vehicle is not a carrier"); return true; }

		uint n = 0;
		for (const Vehicle *u = carrier->First(); u != nullptr; u = u->Next(), n++) {
			IConsolePrint(CC_DEFAULT, "  part {}: #{} cargo={} cap={} stored={} rv_capacity={}t rv_used={}t holds_rv={}",
					n, u->index.base(), (int)u->cargo_type, u->cargo_cap, u->cargo.StoredCount(),
					RVTransportGetPartCapacityTonnes(u), RVTransportGetPartUsedTonnes(u),
					RVTransportPartHoldsRoadVehicles(u));
		}
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "vscroll")) {
		/* Verification helper: report the number of lines each tab of the train details window
		 * contains. This is the logic which decides how far the list can be scrolled, so it is what
		 * makes the carried road vehicles (listed at the end of the "vehicles" tab) reachable; it
		 * does not draw anything, so it also works on a dedicated server. */
		if (argv.size() != 3) return false;
		Vehicle *v = get_veh(argv[2]);
		if (v == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		if (v->type != VehicleType::Train) { IConsolePrint(CC_ERROR, "not a train (only trains use the matrix/scrollbar)"); return true; }

		extern int GetTrainDetailsWndVScroll(VehicleID veh_id, TrainDetailsWindowTabs det_tab);
		std::vector<const Vehicle *> carried;
		RVTransportGetCarriedVehicles(v->First(), carried);
		IConsolePrint(CC_DEFAULT, "vscroll: train #{} lines per tab: cargo={} info={} capacity={} totals={} perf={} carried_tab={}, carried={}",
				v->First()->index.base(),
				GetTrainDetailsWndVScroll(v->First()->index, TDW_TAB_CARGO),
				GetTrainDetailsWndVScroll(v->First()->index, TDW_TAB_INFO),
				GetTrainDetailsWndVScroll(v->First()->index, TDW_TAB_CAPACITY),
				GetTrainDetailsWndVScroll(v->First()->index, TDW_TAB_TOTALS),
				GetTrainDetailsWndVScroll(v->First()->index, TDW_TAB_PERF),
				GetTrainDetailsWndVScroll(v->First()->index, TDW_TAB_CARRIED),
				carried.size());
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "release")) {
		/* Emergency release of a carried road vehicle (same code path used when a carrier is destroyed). */
		if (argv.size() != 3) return false;
		Vehicle *rv = get_veh(argv[2]);
		if (rv == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		RVTransportForceRelease(rv);
		IConsolePrint(CC_DEFAULT, "release: vehicle #{} flags={} hidden={} tile={}",
				rv->index.base(), rv->rv_transport_flags, rv->vehstatus.Test(VehState::Hidden), rv->tile.base());
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "attach")) {
		if (argv.size() < 4) return false;
		Vehicle *carrier = get_veh(argv[2]);
		Vehicle *rv = get_veh(argv[3]);
		const bool force = argv.size() > 4 && StrEqualsIgnoreCase(argv[4], "force");
		if (carrier == nullptr || rv == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		carrier = carrier->First();
		const bool ok = RVTransportAttachAuto(carrier, rv, force);
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "attach: {} (on board={}, flags={}, hidden={})",
				ok ? "ok" : "failed", RVTransportCountOnCarrier(carrier), rv->rv_transport_flags, rv->vehstatus.Test(VehState::Hidden));
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "detach")) {
		if (argv.size() < 3) return false;
		Vehicle *carrier = get_veh(argv[2]);
		if (carrier == nullptr) { IConsolePrint(CC_ERROR, "vehicle not found"); return true; }
		carrier = carrier->First();
		/* 'current' (or no station at all) means the station of the carrier's current order. */
		Station *st = nullptr;
		if (argv.size() < 4 || StrEqualsIgnoreCase(argv[3], "current")) {
			st = Station::GetIfValid(carrier->current_order.GetDestination().ToStationID());
		} else {
			st = Station::GetIfValid(ParseType<StationID>(argv[3]).value_or(StationID::Invalid()));
		}
		if (st == nullptr) { IConsolePrint(CC_ERROR, "station not found"); return true; }
		const bool force = argv.size() > 4 && StrEqualsIgnoreCase(argv[4], "force");
		const bool ok = RVTransportDetachAtStation(carrier, st, force);
		IConsolePrint(ok ? CC_DEFAULT : CC_ERROR, "detach: {} (on board={}, force={}, station #{})", ok ? "ok" : "failed", RVTransportCountOnCarrier(carrier), force, st->index.base());
		return true;
	}

	if (StrEqualsIgnoreCase(argv[1], "selftest")) {
		Vehicle *rv = nullptr;
		for (Vehicle *v : Vehicle::Iterate()) {
			if (v->type == VehicleType::Road && v->IsFrontEngine() && v->Next() == nullptr) { rv = v; break; }
		}
		Vehicle *carrier = nullptr;
		for (Vehicle *v : Vehicle::Iterate()) {
			if (v->type == VehicleType::Train && v->IsFrontEngine()) { carrier = v; break; }
		}
		if (rv == nullptr || carrier == nullptr) {
			IConsolePrint(CC_ERROR, "SELFTEST FAIL: map needs at least one road vehicle (found={}) and one train (found={})",
					rv != nullptr, carrier != nullptr);
			return true;
		}
		IConsolePrint(CC_DEFAULT, "selftest: rv #{} weight={}t, carrier #{}", rv->index.base(), RVTransportGetVehicleWeightTonnes(rv), carrier->index.base());

		RVTransportSetWaiting(rv, true);
		if (!RVTransportAttachAuto(carrier, rv, true)) {
			IConsolePrint(CC_ERROR, "SELFTEST FAIL: attach failed");
			return true;
		}
		const bool carried = (rv->rv_transport_flags & RVTF_TRANSPORTED) != 0;
		const bool hidden = rv->vehstatus.Test(VehState::Hidden);
		IConsolePrint(CC_DEFAULT, "selftest: attached: carried={} hidden={} on_board={} part={} weight={}",
				carried, hidden, RVTransportCountOnCarrier(carrier), rv->transported_host_part.base(), rv->transported_weight);

		Station *target = nullptr;
		for (Station *st : Station::Iterate()) {
			if (st->facilities.Test(StationFacility::TruckStop) || st->facilities.Test(StationFacility::BusStop)) { target = st; break; }
		}
		if (target == nullptr) {
			IConsolePrint(CC_ERROR, "SELFTEST FAIL: no station with a road stop on the map");
			return true;
		}
		if (!RVTransportDetachAtStation(carrier, target)) {
			IConsolePrint(CC_ERROR, "SELFTEST FAIL: detach failed at station #{} (no free road stop tile)", target->index.base());
			return true;
		}
		const bool restored = (rv->rv_transport_flags & RVTF_TRANSPORTED) == 0 && !rv->vehstatus.Test(VehState::Hidden) && rv->tile != INVALID_TILE;
		IConsolePrint(CC_DEFAULT, "selftest: detached: flags={} tile={} hidden={} on_board={}",
				rv->rv_transport_flags, rv->tile.base(), rv->vehstatus.Test(VehState::Hidden), RVTransportCountOnCarrier(carrier));
		IConsolePrint(restored ? CC_DEFAULT : CC_ERROR, "SELFTEST: {}", restored ? "PASS" : "FAIL");
		return true;
	}

	return false;
}

#endif /* RORO_DEBUG_COMMANDS */

static bool ConBridgeJunctionVisualTest(std::span<std::string_view> argv)
{
	if (argv.size() != 2) {
		IConsolePrint(CC_HELP, "Usage: bridge_junction_visual_test <output_dir>");
		return true;
	}
	std::string err;
	if (!RunBridgeJunctionVisualTest(argv[1], err)) {
		IConsolePrint(CC_ERROR, "bridge_junction_visual_test failed: {}", err);
		return true;
	}
	IConsolePrint(CC_DEFAULT, "bridge_junction_visual_test completed: {}", argv[1]);
	return true;
}

/** Console command registration. */
void IConsoleStdLibRegister()
{
	IConsole::CmdRegister("bridge_junction_visual_test", ConBridgeJunctionVisualTest);
	IConsole::CmdRegister("debug_level",             ConDebugLevel);
	IConsole::CmdRegister("echo",                    ConEcho);
	IConsole::CmdRegister("echoc",                   ConEchoC);
	IConsole::CmdRegister("exec",                    ConExec);
	IConsole::CmdRegister("schedule",                ConSchedule);
	IConsole::CmdRegister("exit",                    ConExit);
	IConsole::CmdRegister("part",                    ConPart);
	IConsole::CmdRegister("help",                    ConHelp);
	IConsole::CmdRegister("info_cmd",                ConInfoCmd);
	IConsole::CmdRegister("list_cmds",               ConListCommands);
	IConsole::CmdRegister("list_aliases",            ConListAliases);
	IConsole::CmdRegister("newgame",                 ConNewGame);
	IConsole::CmdRegister("restart",                 ConRestart);
	IConsole::CmdRegister("reload",                  ConReload);
	IConsole::CmdRegister("getseed",                 ConGetSeed);
	IConsole::CmdRegister("getdate",                 ConGetDate);
	IConsole::CmdRegister("getsysdate",              ConGetSysDate);
	IConsole::CmdRegister("quit",                    ConExit);
	IConsole::CmdRegister("resetengines",            ConResetEngines,     ConHookNoNetwork);
	IConsole::CmdRegister("reset_enginepool",        ConResetEnginePool,  ConHookNoNetwork);
	IConsole::CmdRegister("return",                  ConReturn);
	IConsole::CmdRegister("screenshot",              ConScreenShot);
	IConsole::CmdRegister("minimap",                 ConMinimap);
	IConsole::CmdRegister("script",                  ConScript);
	IConsole::CmdRegister("zoomto",                  ConZoomToLevel);
	IConsole::CmdRegister("scrollto",                ConScrollToTile);
	IConsole::CmdRegister("highlight_tile",          ConHighlightTile);
	IConsole::AliasRegister("scrollto_highlight",    "scrollto %+; highlight_tile %+");
	IConsole::CmdRegister("alias",                   ConAlias);
	IConsole::CmdRegister("load",                    ConLoad);
	IConsole::CmdRegister("load_save",               ConLoad);
	IConsole::CmdRegister("load_scenario",           ConLoadScenario);
	IConsole::CmdRegister("load_heightmap",          ConLoadHeightmap);
	IConsole::CmdRegister("rm",                      ConRemove);
	IConsole::CmdRegister("save",                    ConSave);
	IConsole::CmdRegister("saveconfig",              ConSaveConfig);
	IConsole::CmdRegister("ls",                      ConListFiles);
	IConsole::CmdRegister("list_saves",              ConListFiles);
	IConsole::CmdRegister("list_scenarios",          ConListScenarios);
	IConsole::CmdRegister("list_heightmaps",         ConListHeightmaps);
	IConsole::CmdRegister("cd",                      ConChangeDirectory);
	IConsole::CmdRegister("pwd",                     ConPrintWorkingDirectory);
	IConsole::CmdRegister("clear",                   ConClearBuffer);
	IConsole::CmdRegister("font",                    ConFont);
	IConsole::CmdRegister("setting",                 ConSetting);
	IConsole::CmdRegister("setting_newgame",         ConSettingNewgame);
	IConsole::CmdRegister("list_settings",           ConListSettings);
	IConsole::CmdRegister("list_settings_def",       ConListSettingsDefaults);
	IConsole::CmdRegister("gamelog",                 ConGamelogPrint);
	IConsole::CmdRegister("rescan_newgrf",           ConRescanNewGRF);
	IConsole::CmdRegister("list_dirs",               ConListDirs);
#ifdef RORO_DEBUG_COMMANDS
	IConsole::CmdRegister("rvtransport",             ConRVTransport);
#endif /* RORO_DEBUG_COMMANDS */

	IConsole::AliasRegister("dir",                   "ls");
	IConsole::AliasRegister("del",                   "rm %+");
	IConsole::AliasRegister("newmap",                "newgame");
	IConsole::AliasRegister("patch",                 "setting %+");
	IConsole::AliasRegister("set",                   "setting %+");
	IConsole::AliasRegister("set_newgame",           "setting_newgame %+");
	IConsole::AliasRegister("list_patches",          "list_settings %+");
	IConsole::AliasRegister("developer",             "setting developer %+");

	IConsole::CmdRegister("list_ai_libs",            ConListAILibs);
	IConsole::CmdRegister("list_ai",                 ConListAI);
	IConsole::CmdRegister("reload_ai",               ConReloadAI);
	IConsole::CmdRegister("rescan_ai",               ConRescanAI);
	IConsole::CmdRegister("start_ai",                ConStartAI);
	IConsole::CmdRegister("stop_ai",                 ConStopAI);

	IConsole::CmdRegister("list_game",               ConListGame);
	IConsole::CmdRegister("list_game_libs",          ConListGameLibs);
	IConsole::CmdRegister("rescan_game",             ConRescanGame);

	IConsole::CmdRegister("companies",               ConCompanies);
	IConsole::AliasRegister("players",               "companies");

	/* networking functions */

/* Content downloading is only available with ZLIB */
#if defined(WITH_ZLIB)
	IConsole::CmdRegister("content",                 ConContent);
#endif /* defined(WITH_ZLIB) */

	/*** Networking commands ***/
	IConsole::CmdRegister("say",                     ConSay,              ConHookNeedNetwork);
	IConsole::CmdRegister("say_company",             ConSayCompany,       ConHookNeedNetwork);
	IConsole::AliasRegister("say_player",            "say_company %+");
	IConsole::CmdRegister("say_client",              ConSayClient,        ConHookNeedNetwork);

	IConsole::CmdRegister("connect",                 ConNetworkConnect,   ConHookClientOnly);
	IConsole::CmdRegister("clients",                 ConNetworkClients,   ConHookNeedNetwork);
	IConsole::CmdRegister("status",                  ConStatus,           ConHookServerOnly);
	IConsole::CmdRegister("server_info",             ConServerInfo,       ConHookServerOnly);
	IConsole::AliasRegister("info",                  "server_info");
	IConsole::CmdRegister("reconnect",               ConNetworkReconnect, ConHookClientOnly);
	IConsole::CmdRegister("settings_debug",          ConSettingsDebug,    ConHookServerOnly);
	IConsole::CmdRegister("debug_window",            ConDebugWindow,        ConHookClientOnly);
	IConsole::CmdRegister("debug_access",            ConDebugAccess,      ConHookClientOnly);
	IConsole::CmdRegister("debug_status",            ConDebugStatus,      ConHookNeedNetwork);
	IConsole::CmdRegister("debug_clients",           ConDebugClients,     ConHookServerOnly);
	IConsole::CmdRegister("debug_kick",              ConDebugKick,        ConHookServerOnly);
	IConsole::CmdRegister("debug_logout",            ConDebugLogout,      ConHookClientOnly);
	IConsole::CmdRegister("rcon",                    ConRcon,             ConHookNeedNetwork);
	IConsole::CmdRegister("settings_access",         ConSettingsAccess,   ConHookNeedNetwork);

	IConsole::CmdRegister("join",                    ConJoinCompany,      ConHookNeedNonDedicatedOrNoNetwork);
	IConsole::AliasRegister("spectate",              "join 255");
	IConsole::CmdRegister("move",                    ConMoveClient,       ConHookServerOnly);
	IConsole::CmdRegister("reset_company",           ConResetCompany,     ConHookServerOnly);
	IConsole::AliasRegister("clean_company",         "reset_company %A");
	IConsole::CmdRegister("offer_company_sale",      ConOfferCompanySale, ConHookServerOrNoNetwork);
	IConsole::CmdRegister("merge_companies",         ConMergeCompanies,   ConHookServerOrNoNetwork);
	IConsole::CmdRegister("client_name",             ConClientNickChange, ConHookServerOnly);
	IConsole::CmdRegister("kick",                    ConKick,             ConHookServerOnly);
	IConsole::CmdRegister("ban",                     ConBan,              ConHookServerOnly);
	IConsole::CmdRegister("unban",                   ConUnBan,            ConHookServerOnly);
	IConsole::CmdRegister("banlist",                 ConBanList,          ConHookServerOnly);

	IConsole::CmdRegister("pause",                   ConPauseGame,        ConHookServerOrNoNetwork);
	IConsole::CmdRegister("unpause",                 ConUnpauseGame,      ConHookServerOrNoNetwork);
	IConsole::CmdRegister("step",                    ConStepGame,         ConHookNoNetwork);

	IConsole::CmdRegister("authorized_key",          ConNetworkAuthorizedKey, ConHookServerOnly);
	IConsole::AliasRegister("ak", "authorized_key %+");

	IConsole::CmdRegister("company_pw",              ConCompanyPassword,  ConHookNeedNetwork);
	IConsole::AliasRegister("company_password",      "company_pw %+");
	IConsole::CmdRegister("company_pw_hash",         ConCompanyPasswordHash, ConHookServerOnly);
	IConsole::AliasRegister("company_password_hash", "company_pw %+");
	IConsole::CmdRegister("company_pw_hashes",       ConCompanyPasswordHashes, ConHookServerOnly);
	IConsole::AliasRegister("company_password_hashes", "company_pw_hashes");

	IConsole::AliasRegister("net_frame_freq",        "setting frame_freq %+");
	IConsole::AliasRegister("net_sync_freq",         "setting sync_freq %+");
	IConsole::AliasRegister("server_pw",             "setting server_password %+");
	IConsole::AliasRegister("server_password",       "setting server_password %+");
	IConsole::AliasRegister("rcon_pw",               "setting rcon_password %+");
	IConsole::AliasRegister("rcon_password",         "setting rcon_password %+");
	IConsole::AliasRegister("settings_pw",           "setting settings_password %+");
	IConsole::AliasRegister("settings_password",     "setting settings_password %+");
	IConsole::AliasRegister("name",                  "setting client_name %+");
	IConsole::AliasRegister("server_name",           "setting server_name %+");
	IConsole::AliasRegister("server_port",           "setting server_port %+");
	IConsole::AliasRegister("max_clients",           "setting max_clients %+");
	IConsole::AliasRegister("max_companies",         "setting max_companies %+");
	IConsole::AliasRegister("max_join_time",         "setting max_join_time %+");
	IConsole::AliasRegister("pause_on_join",         "setting pause_on_join %+");
	IConsole::AliasRegister("autoclean_companies",   "setting autoclean_companies %+");
	IConsole::AliasRegister("autoclean_protected",   "setting autoclean_protected %+");
	IConsole::AliasRegister("autoclean_unprotected", "setting autoclean_unprotected %+");
	IConsole::AliasRegister("restart_game_year",     "setting restart_game_year %+");
	IConsole::AliasRegister("min_players",           "setting min_active_clients %+");
	IConsole::AliasRegister("reload_cfg",            "setting reload_cfg %+");

	/* conditionals */
	IConsole::CmdRegister("if_year",                 ConIfYear);
	IConsole::CmdRegister("if_month",                ConIfMonth);
	IConsole::CmdRegister("if_day",                  ConIfDay);
	IConsole::CmdRegister("if_hour",                 ConIfHour);
	IConsole::CmdRegister("if_minute",               ConIfMinute);
	IConsole::CmdRegister("if_hour_minute",          ConIfHourMinute);

	/* debugging stuff */
#ifdef _DEBUG
	IConsoleDebugLibRegister();
#endif
	IConsole::CmdRegister("fps",                     ConFramerate);
	IConsole::CmdRegister("fps_wnd",                 ConFramerateWindow);

	IConsole::CmdRegister("find_non_realistic_braking_signal", ConFindNonRealisticBrakingSignal);
	IConsole::CmdRegister("find_missing_object",     ConFindMissingObject);

	IConsole::CmdRegister("getfulldate",             ConGetFullDate,      nullptr, true);
	IConsole::CmdRegister("dump_command_log",        ConDumpCommandLog,   nullptr, true);
	IConsole::CmdRegister("dump_special_events_log", ConDumpSpecialEventsLog, nullptr, true);
	IConsole::CmdRegister("dump_desync_msgs",        ConDumpDesyncMsgLog, nullptr, true);
	IConsole::CmdRegister("dump_inflation",          ConDumpInflation,    nullptr, true);
	IConsole::CmdRegister("dump_cpdp_stats",         ConDumpCpdpStats,    nullptr, true);
	IConsole::CmdRegister("dump_veh_stats",          ConVehicleStats,     nullptr, true);
	IConsole::CmdRegister("dump_map_stats",          ConMapStats,         nullptr, true);
	IConsole::CmdRegister("dump_st_flow_stats",      ConStFlowStats,      nullptr, true);
	IConsole::CmdRegister("dump_slot_stats",         ConSlotsStats,       nullptr, true);
	IConsole::CmdRegister("dump_game_events",        ConDumpGameEvents,   nullptr, true);
	IConsole::CmdRegister("dump_load_debug_log",     ConDumpLoadDebugLog, nullptr, true);
	IConsole::CmdRegister("dump_load_debug_config",  ConDumpLoadDebugConfig, nullptr, true);
	IConsole::CmdRegister("dump_linkgraph_jobs",     ConDumpLinkgraphJobs, nullptr, true);
	IConsole::CmdRegister("dump_road_types",         ConDumpRoadTypes,    nullptr, true);
	IConsole::CmdRegister("dump_rail_types",         ConDumpRailTypes,    nullptr, true);
	IConsole::CmdRegister("dump_bridge_types",       ConDumpBridgeTypes,  nullptr, true);
	IConsole::CmdRegister("dump_cargo_types",        ConDumpCargoTypes,   nullptr, true);
	IConsole::CmdRegister("dump_vehicle",            ConDumpVehicle,      nullptr, true);
	IConsole::CmdRegister("dump_tile",               ConDumpTile,         nullptr, true);
	IConsole::CmdRegister("dump_grf_cargo_tables",   ConDumpGrfCargoTables, nullptr, true);
	IConsole::CmdRegister("dump_signal_styles",      ConDumpSignalStyles, nullptr, true);
	IConsole::CmdRegister("dump_sprite_cache_stats", ConSpriteCacheStats, nullptr, true);
	IConsole::CmdRegister("dump_version",            ConDumpVersion,      nullptr, true);
	IConsole::CmdRegister("check_caches",            ConCheckCaches,      nullptr, true);
	IConsole::CmdRegister("show_town_window",        ConShowTownWindow,   nullptr, true);
	IConsole::CmdRegister("show_station_window",     ConShowStationWindow, nullptr, true);
	IConsole::CmdRegister("show_industry_window",    ConShowIndustryWindow, nullptr, true);
	IConsole::CmdRegister("viewport_debug",          ConViewportDebug,    nullptr, true);
	IConsole::CmdRegister("viewport_mark_dirty",     ConViewportMarkDirty, nullptr, true);
	IConsole::CmdRegister("viewport_mark_dirty_st_overlay", ConViewportMarkStationOverlayDirty, nullptr, true);
	IConsole::CmdRegister("gfx_debug",               ConGfxDebug,         nullptr, true);
	IConsole::CmdRegister("csleep",                  ConCSleep,           nullptr, true);
	IConsole::CmdRegister("recalculate_road_cached_one_way_states", ConRecalculateRoadCachedOneWayStates, ConHookNoNetwork, true);
	IConsole::CmdRegister("misc_debug",              ConMiscDebug,        nullptr, true);
	IConsole::CmdRegister("set_newgrf_optimiser_flags", ConSetNewGRFOptimiserFlags, nullptr, true);

	/* NewGRF development stuff */
	IConsole::CmdRegister("reload_newgrfs",          ConNewGRFReload,     ConHookNewGRFDeveloperTool);
	IConsole::CmdRegister("newgrf_profile",          ConNewGRFProfile,    ConHookNewGRFDeveloperTool);
	IConsole::CmdRegister("dump_info",               ConDumpInfo);
	IConsole::CmdRegister("do_disaster",             ConDoDisaster,       ConHookNewGRFDeveloperTool, true);
	IConsole::CmdRegister("bankrupt_company",        ConBankruptCompany,  ConHookNewGRFDeveloperTool, true);
	IConsole::CmdRegister("delete_company",          ConDeleteCompany,    ConHookNewGRFDeveloperTool, true);
	IConsole::CmdRegister("road_type_flag_ctl",      ConRoadTypeFlagCtl,  ConHookNewGRFDeveloperTool, true);
	IConsole::CmdRegister("rail_type_map_colour_ctl", ConRailTypeMapColourCtl, ConHookNewGRFDeveloperTool, true);
	IConsole::CmdRegister("switch_baseset",          ConSwitchBaseset,    ConHookNewGRFDeveloperTool, true);

	/* Bug workarounds */
	IConsole::CmdRegister("jgrpp_bug_workaround_unblock_heliports", ConResetBlockedHeliports, ConHookNoNetwork, true);
	IConsole::CmdRegister("merge_linkgraph_jobs_asap", ConMergeLinkgraphJobsAsap, ConHookNoNetwork, true);
	IConsole::CmdRegister("unblock_bay_road_stops",  ConUnblockBayRoadStops,  ConHookNoNetwork, true);

	IConsole::CmdRegister("dbgspecial",              ConDbgSpecial,       ConHookSpecialCmd, true);

#ifdef _DEBUG
	IConsole::CmdRegister("delete_vehicle_id",       ConDeleteVehicleID,  ConHookNoNetwork, true);
	IConsole::CmdRegister("run_tile_loop_tile",      ConRunTileLoopTile,  ConHookNoNetwork, true);
#endif
}
