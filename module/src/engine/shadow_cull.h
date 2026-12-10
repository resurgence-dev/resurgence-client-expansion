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

	shadow_props (rcx 0.88), a second engine feature here with its own convar (rcx_shadow_props) and latch: static
	props left out of every orthographic lamp's lighting. IStaticPropMgrClient::AddShadowToStaticProp (engine.dll,
	slot 7) is where the client hands the engine each static prop a flashlight lights; the hook drops the call when the
	shadow is a flashlight whose state is orthographic (RealCSM's lamps), so those props get no flashlight pass from
	it. By default only props with the map's baked vertex lighting are left out (their model instance's
	MODEL_INSTANCE_HAS_DISKCOMPILED_COLOR, set when the prop's .vhv matched): props without it are lit at run time and need the
	lamps' sun. They still draw into its depth pass, so they keep casting. Nothing is patched until
	rcx.shadow.SetPropsUnlit(true).
*/
namespace rcx::shadow
{
	void RegisterFeature();
	void PushTable(GarrysMod::Lua::ILuaBase* lua);
	void OnLuaClose();
}
