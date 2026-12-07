#pragma once

#include "GarrysMod/Lua/Interface.h"

namespace rcx::sys
{
	/*
		Removes the menu state's OnPauseMenuBlockedTooManyTimes / TellAboutShiftEsc hook (lua/menu/errors.lua),
		so GMod stops showing "hold Shift and press Escape" to players of a gamemode that opens its own Escape
		menu. client is the calling client state's interface, which proves ILuaShared's slot layout first. Main
		thread only. False with a reason when any step isn't there; nothing is changed then.
	*/
	bool HideMenuBlockedHint(GarrysMod::Lua::ILuaBase* client, const char*& reason);
}
