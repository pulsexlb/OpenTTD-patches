/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <https://www.gnu.org/licenses/old-licenses/gpl-2.0>.
 */

/** @file null_v.cpp The video driver that doesn't blit. */

#include "../stdafx.h"
#include "../bridge_junction_visual.h"
#include "../gfx_func.h"
#include "../blitter/factory.hpp"
#include "../sl/saveload_func.h"
#include "../window_func.h"
#include "../thread.h"
#include "null_v.h"

#include <atomic>
#include <vector>

#include "../safeguards.h"

/** Factory for the null video driver. */
static FVideoDriver_Null iFVideoDriver_Null;
static std::vector<uint8_t> _null_video_buffer;
static std::string _null_visual_test_dir;

extern std::atomic<bool> _exit_game;

const char *VideoDriver_Null::Start(const StringList &parm)
{
#ifdef _MSC_VER
	/* Disable the MSVC assertion message box. */
	_set_error_mode(_OUT_TO_STDERR);
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif

	this->UpdateAutoResolution();

	this->ticks = GetDriverParamInt(parm, "ticks", 1000);
	this->until_exit = GetDriverParamBool(parm, "until_exit");
	_screen.width  = _screen.pitch = _cur_resolution.width;
	_screen.height = _cur_resolution.height;
	_screen.dst_ptr = nullptr;
	ScreenSizeChanged();

	_null_visual_test_dir.clear();
	if (const auto visual_param = GetDriverParam(parm, "visual_test"); visual_param.has_value() && !visual_param->empty()) {
		_null_visual_test_dir.assign(*visual_param);
	}
	if (const auto blitter_param = GetDriverParam(parm, "blitter"); blitter_param.has_value() && !blitter_param->empty()) {
		const std::string blitter_name(*blitter_param);
		Debug(misc, 1, "Null video driver using software blitter '{}'...", blitter_name);
		Blitter *blitter = BlitterFactory::SelectBlitter(blitter_name);
		if (blitter == nullptr) return "Selected blitter is not available";
		const int bpp = blitter->GetScreenDepth() / 8;
		if (bpp > 0) {
			_null_video_buffer.assign(static_cast<size_t>(_screen.width) * static_cast<size_t>(_screen.height) * static_cast<size_t>(bpp), 0);
			_screen.dst_ptr = _null_video_buffer.data();
		}
		return nullptr;
	}

	/* Do not render, nor blit */
	Debug(misc, 1, "Forcing blitter 'null'...");
	BlitterFactory::SelectBlitter("null");
	return nullptr;
}

void VideoDriver_Null::Stop()
{
	_screen.dst_ptr = nullptr;
	_null_video_buffer.clear();
}

void VideoDriver_Null::MakeDirty(int, int, int, int) {}

void VideoDriver_Null::MainLoop()
{
	SetSelfAsGameThread();
	if (this->until_exit) {
		while (!_exit_game) {
			::GameLoop();
			::InputLoop();
			::UpdateWindows();
		}
	} else {
		for (int i = 0; i < this->ticks; i++) {
			::GameLoop();
			::InputLoop();
			::UpdateWindows();
			if (i == 2 && !_null_visual_test_dir.empty()) {
				std::string err;
				if (!RunBridgeJunctionVisualTest(_null_visual_test_dir, err)) {
					fprintf(stderr, "bridge_junction_visual_test failed: %s\n", err.c_str());
				}
				_null_visual_test_dir.clear();
				break;
			}
		}
	}

	/* If requested, make a save just before exit. The normal exit-flow is
	 * not triggered from this driver, so we have to do this manually. */
	if (_settings_client.gui.autosave_on_exit) {
		DoExitSave();
	}
}

bool VideoDriver_Null::ChangeResolution(int, int) { return false; }

bool VideoDriver_Null::ToggleFullscreen(bool) { return false; }
