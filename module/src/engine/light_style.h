#pragma once

#include "GarrysMod/Lua/Interface.h"

/*
	light_style (rcx 0.88): a light style's value on this client only, for RealCSM's sun (gamemode
	docs/realcsm-design.md, Native (rcx)). The server leaves the map's named sun on for everyone; a player who wants
	the real-time sun shadows has rcx switch the sun's style off on their own client, and back on when they stop.
	An engine feature on engine.dll: the policy file, the crash latch, rcx.engine.Disable and the player's
	rcx_light_style convar turn it off, and nothing is touched until Lua calls rcx.light.SetStyle.

	It writes the client's own lightstyles string table (VEngineClientStringTable001) through the table's own
	SetStringUserData; the engine reads the table each frame and rebuilds the lightmaps of a style whose value changed.
	No code is patched. To hold the value, a change callback goes on the table (which has none) through its own
	SetStringChangedCallback: the table runs it after storing a server update, and it writes the held value straight
	back and counts each time it had to. The table is made again for each level and connection, which drops what was
	held; Lua sets it again after each load.
*/
namespace rcx::light
{
	void RegisterFeature();
	void PushTable(GarrysMod::Lua::ILuaBase* lua);
	void OnLuaClose();
}
