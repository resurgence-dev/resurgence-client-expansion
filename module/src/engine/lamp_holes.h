#pragma once

#include "GarrysMod/Lua/Interface.h"

/*
	shadow_holes (rcx 0.90): models left out of a cascade lamp's lighting where a nearer lamp lights them in full, for
	RealCSM's cascaded sun (gamemode docs/realcsm-design.md, Native (rcx)). An engine feature on client.dll and
	engine.dll: the policy file, the crash latch, rcx.engine.Disable and the player's rcx_shadow_holes convar turn it
	off, and nothing is patched until Lua calls rcx.shadow.SetLampHoles with holes.

	The cascade lamps share one center and orientation, and each lamp's mask is black inside the square where the
	nearer lamp's own mask is white (its hole), so a model wholly inside that square gets nothing from the lamp's
	lighting pass but its cost. CClientShadowMgr::AddShadowToReceiver (client.dll, slot 25) is where the client leaf
	system hands each renderable a projected texture reaches (when the lamp is projected, and when the renderable moves
	into new leaves); the hook drops the call when the shadow is an orthographic flashlight whose half-extent matches a
	hole Lua set, and the renderable's bounding sphere, seen along the lamp, lies wholly inside the hole's square.
	The lamp's center and axes are read from its own flashlight state (CShadowMgr's copy), so the hole follows the lamp
	exactly. Brush models, static props and studio models are all covered; the world's surfaces and every depth pass
	are untouched, so the model still casts into the lamp's shadow map. CClientLeafSystem::ProjectFlashlight (slot 22)
	is wrapped only to count: what each lamp's last projection left out and kept.
*/
namespace rcx::shadow::holes
{
	void RegisterFeature();
	// Adds SetLampHoles and GetLampHoles to the table on top of the stack.
	void AddFunctions(GarrysMod::Lua::ILuaBase* lua);
	void OnLuaClose();
}
