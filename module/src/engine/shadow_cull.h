#pragma once

#include "GarrysMod/Lua/Interface.h"

/*
	shadow_cull (rcx 0.87): static props left out of orthographic shadow depth passes, for RealCSM's cascaded sun
	shadows (gamemode docs/realcsm-design.md, Native (rcx)). An engine feature: client.dll and engine.dll must match a
	clearance, and the policy file, the crash latch, rcx.engine.Disable and the player's rcx_shadow_cull convar all
	turn it off. Nothing is patched and nothing culled until Lua calls rcx.shadow.SetCull with a config.

	Two vtable slots are swapped. CShadowDepthView::Draw (client.dll) notes the depth view being drawn: its
	orthographic box, texel size, origin and axes. IStaticPropMgrClient::DrawStaticProps (engine.dll) then drops, when
	it draws for that view's depth pass, every static prop that is
	- small: its bounding box's diagonal under minTexels of the view's texels, a shadow the cascade can't resolve,
	- small for its distance: its diagonal under minScreen times its distance from the box's center across the sun
	  (the box follows the player, so roughly the angle it fills on screen; Unreal's MinScreenRadiusForCSMDepth), or
	- in the hole: its bounding sphere, seen along the sun, wholly inside the circle of holeFraction of the box's
	  half-extent less marginTexels, where the cascade's mask (rsrg_csm/mask_ring) is black. Its shadow falls only
	  there, and the cascade lights nothing there, so leaving it out changes no pixel.
	Perspective depth passes (flashlights) and every other static prop draw are left alone.
*/
namespace rcx::shadow
{
	void RegisterFeature();
	void PushTable(GarrysMod::Lua::ILuaBase* lua);
	void OnLuaClose();
}
