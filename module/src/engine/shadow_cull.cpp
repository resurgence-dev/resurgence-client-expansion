#include "engine/shadow_cull.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/core.h"
#include "core/lua_util.h"
#include "engine/engine_guard.h"

using namespace GarrysMod::Lua;

namespace rcx
{
	bool IsFeatureOff(ILuaBase* lua, const char* feature, std::string& reason);
}

namespace rcx::shadow
{
	namespace
	{
		constexpr const char* kFeature = "shadow_cull";
		constexpr int kMaxExtents = 8;

		// The crash latch is dropped once the hooks have culled in this many depth views without a crash (the
		// vr_detours pattern), so a session the harness or the player kills later doesn't keep the feature off.
		constexpr uint64_t kDisarmAfterViews = 600;

		/*
			Where the hooks go, in module offsets, for the builds kClearances clears shadow_cull on (the 64-bit default
			branch of 2026-12-03; the 14:44 rebuild has the same code). A clearance pins each DLL's .text, so these hold
			for every cleared build; Resolve still checks each one against the code it expects before anything is
			patched, and refuses with a reason when one doesn't match.
		*/
		struct Layout
		{
			// client.dll: CShadowDepthView's vtable, slot 3 its Draw, and the lea of the "CShadowDepthView::Draw"
			// VProf name inside it; Draw hands the engine its CViewSetup at this + kViewSetup.
			uint32_t shadowViewVtable;
			int drawSlot;
			uint32_t draw;
			uint32_t drawNameLea;
			uint32_t drawViewSetupLea;
			// engine.dll: IStaticPropMgrClient's DrawStaticProps (StaticPropMgrClient004, slot 13) and the lea of its
			// VProf name; CStaticProp's IClientRenderable vtable with GetRenderOrigin (slot 1) and GetRenderBounds
			// (slot 20).
			int drawStaticPropsSlot;
			uint32_t drawStaticProps;
			uint32_t drawStaticPropsNameLea;
			uint32_t renderableVtable;
			uint32_t renderOrigin;
			uint32_t renderBounds;
		};

		constexpr Layout kLayout = {0x6f4da0, 3, 0x309910, 0x309953, 0x3099e2, 13, 0x2228c0, 0x222910, 0x3ef3b0, 0x223d10, 0x223ca0};

		// CViewSetup, from this + kViewSetup in CShadowDepthView (CClientShadowMgr::ComputeShadowDepthTextures fills it).
		constexpr size_t kViewSetup = 0x10;
		constexpr size_t kViewWidth = 0x10;
		constexpr size_t kViewOrtho = 0x24;
		constexpr size_t kViewOrthoLeft = 0x28;
		constexpr size_t kViewOrthoRight = 0x30;
		constexpr size_t kViewOrigin = 0x40;
		constexpr size_t kViewAngles = 0x4c;

		using DrawFunction = void (*)(void* self);
		using DrawStaticPropsFunction = void (*)(void* self, void** props, int count, bool shadowDepth, bool wireframe);
		using RenderOriginFunction = const float* (*)(void* renderable);
		using RenderBoundsFunction = void (*)(void* renderable, float* mins, float* maxs);
		using CreateInterfaceFunction = void* (*)(const char* name, int* code);

		struct Config
		{
			double minTexels = 0.0;
			double minScreen = 0.0;
			double holeFraction = 0.0;
			double marginTexels = 4.0;
		};

		// The depth view being drawn, set by the Draw hook on the main thread for the length of the call.
		struct View
		{
			bool valid = false;
			DWORD thread = 0;
			float halfExtent = 0.0f;
			float texel = 0.0f;
			bool centered = false;
			float origin[3]{};
			float right[3]{};
			float up[3]{};
		};

		struct ExtentStats
		{
			float halfExtent = 0.0f;
			uint64_t views = 0;
			uint64_t props = 0;
			uint64_t culledSmall = 0;
			uint64_t culledHole = 0;
			uint64_t culledFar = 0;
		};

		std::mutex installMutex;
		bool installed = false;
		std::string installFailure;

		DrawFunction originalDraw = nullptr;
		DrawStaticPropsFunction originalDrawStaticProps = nullptr;
		void* renderableVtable = nullptr;
		RenderOriginFunction renderOrigin = nullptr;
		RenderBoundsFunction renderBounds = nullptr;

		std::atomic<bool> active{false};
		uint64_t cleanViews = 0;
		bool disarmed = false;
		Config config;
		View current;

		// Main thread only (the hooks and Lua); GetCull copies them.
		uint64_t depthViews = 0;
		uint64_t perspectiveViews = 0;
		uint64_t calls = 0;
		uint64_t foreignProps = 0;
		ExtentStats extents[kMaxExtents];
		int extentCount = 0;

		uintptr_t Base(const wchar_t* name)
		{
			return reinterpret_cast<uintptr_t>(GetModuleHandleW(name));
		}

		// The string a `lea reg, [rip + disp32]` at address points at, when it is that lea and the string is `text`.
		bool LeaPointsAt(uintptr_t address, const char* text)
		{
			const auto* code = reinterpret_cast<const unsigned char*>(address);

			if ((code[0] & 0xf8) != 0x48 || code[1] != 0x8d || (code[2] & 0xc7) != 0x05)
			{
				return false;
			}

			int32_t displacement = 0;
			std::memcpy(&displacement, code + 3, sizeof(displacement));
			const char* target = reinterpret_cast<const char*>(address + 7 + displacement);
			return std::strcmp(target, text) == 0;
		}

		bool PatchSlot(void** slot, void* hook, void** original)
		{
			DWORD oldProtection = 0;

			if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtection))
			{
				return false;
			}

			*original = InterlockedExchangePointer(slot, hook);
			DWORD unused = 0;
			VirtualProtect(slot, sizeof(void*), oldProtection, &unused);
			return true;
		}

		bool Finite(float value)
		{
			return std::isfinite(value);
		}

		ExtentStats* StatsFor(float halfExtent)
		{
			for (int i = 0; i < extentCount; ++i)
			{
				if (std::fabs(extents[i].halfExtent - halfExtent) <= 0.5f)
				{
					return &extents[i];
				}
			}

			if (extentCount >= kMaxExtents)
			{
				return nullptr;
			}

			extents[extentCount].halfExtent = halfExtent;
			return &extents[extentCount++];
		}

		void ReadView(void* self, View& view)
		{
			const auto* setup = reinterpret_cast<const unsigned char*>(self) + kViewSetup;
			view = View{};

			if (*reinterpret_cast<const bool*>(setup + kViewOrtho) == false)
			{
				++perspectiveViews;
				return;
			}

			int width = 0;
			float left = 0.0f;
			float right = 0.0f;
			float angles[3]{};
			std::memcpy(&width, setup + kViewWidth, sizeof(width));
			std::memcpy(&left, setup + kViewOrthoLeft, sizeof(left));
			std::memcpy(&right, setup + kViewOrthoRight, sizeof(right));
			std::memcpy(view.origin, setup + kViewOrigin, sizeof(view.origin));
			std::memcpy(angles, setup + kViewAngles, sizeof(angles));

			float span = std::fabs(left) + std::fabs(right);

			if (width <= 0 || width > 16384 || !Finite(left) || !Finite(right) || !(span > 0.0f) || span > 1.0e6f ||
				!Finite(view.origin[0]) || !Finite(view.origin[1]) || !Finite(view.origin[2]) ||
				!Finite(angles[0]) || !Finite(angles[1]) || !Finite(angles[2]))
			{
				return;
			}

			// Source's AngleVectors: pitch, yaw, roll in degrees.
			constexpr float kRadians = 3.14159265358979f / 180.0f;
			float sp = std::sin(angles[0] * kRadians);
			float cp = std::cos(angles[0] * kRadians);
			float sy = std::sin(angles[1] * kRadians);
			float cy = std::cos(angles[1] * kRadians);
			float sr = std::sin(angles[2] * kRadians);
			float cr = std::cos(angles[2] * kRadians);

			view.right[0] = -sr * sp * cy + cr * sy;
			view.right[1] = -sr * sp * sy - cr * cy;
			view.right[2] = -sr * cp;
			view.up[0] = cr * sp * cy + sr * sy;
			view.up[1] = cr * sp * sy - sr * cy;
			view.up[2] = cr * cp;

			view.halfExtent = span * 0.5f;
			view.texel = span / static_cast<float>(width);
			view.centered = std::fabs(std::fabs(left) - std::fabs(right)) <= view.texel;
			view.thread = GetCurrentThreadId();
			view.valid = true;
			++depthViews;

			ExtentStats* stats = StatsFor(view.halfExtent);

			if (stats != nullptr)
			{
				++stats->views;
			}
		}

		void HookedDraw(void* self)
		{
			if (!active.load(std::memory_order_relaxed))
			{
				originalDraw(self);
				return;
			}

			if (rcx::core::IsFeatureDisabled(kFeature))
			{
				active.store(false);
				originalDraw(self);
				return;
			}

			View saved = current;
			ReadView(self, current);
			originalDraw(self);
			current = saved;

			if (!disarmed && ++cleanViews >= kDisarmAfterViews)
			{
				disarmed = true;
				rcx::engine::Disarm(kFeature);
			}
		}

		float Length(const float* vector)
		{
			return std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);
		}

		void HookedDrawStaticProps(void* self, void** props, int count, bool shadowDepth, bool wireframe)
		{
			if (!shadowDepth || !active.load(std::memory_order_relaxed) || !current.valid || props == nullptr || count <= 0 ||
				current.thread != GetCurrentThreadId())
			{
				originalDrawStaticProps(self, props, count, shadowDepth, wireframe);
				return;
			}

			++calls;
			ExtentStats* stats = StatsFor(current.halfExtent);
			const float smallBelow = static_cast<float>(config.minTexels) * current.texel;
			const float minScreen = static_cast<float>(config.minScreen);
			const float holeRadius = current.centered ?
				static_cast<float>(config.holeFraction) * current.halfExtent - static_cast<float>(config.marginTexels) * current.texel : 0.0f;

			static thread_local std::vector<void*> kept;
			kept.clear();
			kept.reserve(static_cast<size_t>(count));

			for (int i = 0; i < count; ++i)
			{
				void* prop = props[i];

				if (prop == nullptr || *reinterpret_cast<void**>(prop) != renderableVtable)
				{
					foreignProps += prop != nullptr ? 1 : 0;
					kept.push_back(prop);
					continue;
				}

				float mins[3]{};
				float maxs[3]{};
				renderBounds(prop, mins, maxs);
				float diagonal[3] = {maxs[0] - mins[0], maxs[1] - mins[1], maxs[2] - mins[2]};

				float size = Length(diagonal);

				if (smallBelow > 0.0f && size < smallBelow)
				{
					if (stats != nullptr)
					{
						++stats->culledSmall;
					}

					continue;
				}

				if (holeRadius > 0.0f || minScreen > 0.0f)
				{
					const float* origin = renderOrigin(prop);
					float offset[3] = {origin[0] - current.origin[0], origin[1] - current.origin[1], origin[2] - current.origin[2]};
					float x = offset[0] * current.right[0] + offset[1] * current.right[1] + offset[2] * current.right[2];
					float y = offset[0] * current.up[0] + offset[1] * current.up[1] + offset[2] * current.up[2];
					float lateral = std::sqrt(x * x + y * y);

					if (holeRadius > 0.0f && lateral + std::fmax(Length(mins), Length(maxs)) < holeRadius)
					{
						if (stats != nullptr)
						{
							++stats->culledHole;
						}

						continue;
					}

					if (minScreen > 0.0f && size < minScreen * lateral)
					{
						if (stats != nullptr)
						{
							++stats->culledFar;
						}

						continue;
					}
				}

				kept.push_back(prop);
			}

			if (stats != nullptr)
			{
				stats->props += static_cast<uint64_t>(count);
			}

			if (kept.empty())
			{
				return;
			}

			originalDrawStaticProps(self, kept.data(), static_cast<int>(kept.size()), shadowDepth, wireframe);
		}

		// Finds and checks every address against kLayout; false and a reason when any is not what it should be.
		bool Resolve(void**& drawSlot, void**& drawStaticPropsSlot, std::string& reason)
		{
			uintptr_t client = Base(L"client.dll");
			uintptr_t engine = Base(L"engine.dll");

			if (client == 0 || engine == 0)
			{
				reason = "client.dll or engine.dll not loaded";
				return false;
			}

			auto* shadowViewVtable = reinterpret_cast<void**>(client + kLayout.shadowViewVtable);

			if (reinterpret_cast<uintptr_t>(shadowViewVtable[kLayout.drawSlot]) != client + kLayout.draw ||
				!LeaPointsAt(client + kLayout.drawNameLea, "CShadowDepthView::Draw"))
			{
				reason = "layout check failed: CShadowDepthView::Draw";
				return false;
			}

			// lea rdx, [r14 + 0x10]: Draw hands Push3DView the CViewSetup at this + kViewSetup.
			const auto* viewSetupLea = reinterpret_cast<const unsigned char*>(client + kLayout.drawViewSetupLea);

			if (viewSetupLea[0] != 0x49 || viewSetupLea[1] != 0x8d || viewSetupLea[2] != 0x56 || viewSetupLea[3] != kViewSetup)
			{
				reason = "layout check failed: CShadowDepthView's CViewSetup";
				return false;
			}

			auto createInterface = reinterpret_cast<CreateInterfaceFunction>(reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(engine), "CreateInterface")));
			void* staticPropMgr = createInterface != nullptr ? createInterface("StaticPropMgrClient004", nullptr) : nullptr;

			if (staticPropMgr == nullptr)
			{
				reason = "engine.dll has no StaticPropMgrClient004";
				return false;
			}

			void** staticPropMgrVtable = *reinterpret_cast<void***>(staticPropMgr);

			if (reinterpret_cast<uintptr_t>(staticPropMgrVtable[kLayout.drawStaticPropsSlot]) != engine + kLayout.drawStaticProps ||
				!LeaPointsAt(engine + kLayout.drawStaticPropsNameLea, "CStaticPropMgr::DrawStaticProps"))
			{
				reason = "layout check failed: IStaticPropMgrClient::DrawStaticProps";
				return false;
			}

			auto* propVtable = reinterpret_cast<void**>(engine + kLayout.renderableVtable);

			if (reinterpret_cast<uintptr_t>(propVtable[1]) != engine + kLayout.renderOrigin ||
				reinterpret_cast<uintptr_t>(propVtable[20]) != engine + kLayout.renderBounds)
			{
				reason = "layout check failed: CStaticProp's IClientRenderable";
				return false;
			}

			renderableVtable = propVtable;
			renderOrigin = reinterpret_cast<RenderOriginFunction>(propVtable[1]);
			renderBounds = reinterpret_cast<RenderBoundsFunction>(propVtable[20]);
			drawSlot = &shadowViewVtable[kLayout.drawSlot];
			drawStaticPropsSlot = &staticPropMgrVtable[kLayout.drawStaticPropsSlot];
			return true;
		}

		bool Install(std::string& reason)
		{
			std::lock_guard<std::mutex> lock(installMutex);

			if (installed)
			{
				return true;
			}

			if (!installFailure.empty())
			{
				reason = installFailure;
				return false;
			}

			void** drawSlot = nullptr;
			void** drawStaticPropsSlot = nullptr;

			if (!Resolve(drawSlot, drawStaticPropsSlot, reason))
			{
				installFailure = reason;
				rcx::core::DisableFeature(kFeature, reason);
				rcx::core::Log("shadow_cull: %s", reason.c_str());
				return false;
			}

			if (!rcx::core::PinModule())
			{
				reason = "couldn't pin the module";
				return false;
			}

			rcx::engine::Arm(kFeature);

			void* original = nullptr;

			if (!PatchSlot(drawStaticPropsSlot, reinterpret_cast<void*>(&HookedDrawStaticProps), &original))
			{
				reason = "couldn't patch DrawStaticProps";
				installFailure = reason;
				return false;
			}

			originalDrawStaticProps = reinterpret_cast<DrawStaticPropsFunction>(original);

			if (!PatchSlot(drawSlot, reinterpret_cast<void*>(&HookedDraw), &original))
			{
				// DrawStaticProps stays hooked; with no view noted it passes every call through.
				reason = "couldn't patch CShadowDepthView::Draw";
				installFailure = reason;
				return false;
			}

			originalDraw = reinterpret_cast<DrawFunction>(original);
			installed = true;
			rcx::core::Log("shadow_cull: hooked CShadowDepthView::Draw and DrawStaticProps");
			return true;
		}

		void ResetStats()
		{
			depthViews = 0;
			perspectiveViews = 0;
			calls = 0;
			foreignProps = 0;
			extentCount = 0;

			for (ExtentStats& stats : extents)
			{
				stats = ExtentStats{};
			}
		}

		bool ReadField(ILuaBase* lua, const char* name, double minimum, double maximum, double& value)
		{
			lua->GetField(1, name);
			bool ok = lua->IsType(-1, Type::Nil) || rcx::lua::ReadNumber(lua, -1, minimum, maximum, value);
			lua->Pop();
			return ok;
		}

		void SetNumber(ILuaBase* lua, const char* name, double value)
		{
			lua->PushNumber(value);
			lua->SetField(-2, name);
		}

		// rcx.shadow.SetCull(false) stops culling (the hooks stay, passing everything through). rcx.shadow.SetCull({
		// minTexels = 0-16, minScreen = 0-0.5, holeFraction = 0-0.5, marginTexels = 0-64 }) starts it, installing the hooks the first time:
		// true, or false and a reason. Fields left out keep their last value (defaults 0, 0, 0 and 4: nothing culled).
		RCX_FUNCTION(SetCullLua)
		{
			if (lua->IsType(1, Type::Bool) && !lua->GetBool(1))
			{
				active.store(false);
				current = View{};
				lua->PushBool(true);
				return 1;
			}

			if (!lua->IsType(1, Type::Table))
			{
				return rcx::lua::PushFailure(lua, "expected false or a config table");
			}

			Config wanted = config;

			if (!ReadField(lua, "minTexels", 0.0, 16.0, wanted.minTexels) || !ReadField(lua, "minScreen", 0.0, 0.5, wanted.minScreen) ||
				!ReadField(lua, "holeFraction", 0.0, 0.5, wanted.holeFraction) ||
				!ReadField(lua, "marginTexels", 0.0, 64.0, wanted.marginTexels))
			{
				return rcx::lua::PushFailure(lua, "minTexels 0-16, minScreen 0-0.5, holeFraction 0-0.5 and marginTexels 0-64 must be numbers in range");
			}

			std::string reason;

			if (rcx::IsFeatureOff(lua, kFeature, reason) || !Install(reason))
			{
				active.store(false);
				return rcx::lua::PushFailure(lua, reason);
			}

			config = wanted;
			active.store(true);
			lua->PushBool(true);
			return 1;
		}

		// rcx.shadow.GetCull(): whether the hooks are in and culling, the config, and the counts since the last
		// ResetCull: depth views (orthographic) and perspective ones, DrawStaticProps calls culled in, props that weren't
		// static props, and per half-extent (one row per cascade size seen): views, props, culled small, culled in the hole.
		RCX_FUNCTION(GetCullLua)
		{
			lua->CreateTable();
			lua->PushBool(installed);
			lua->SetField(-2, "installed");
			lua->PushBool(active.load());
			lua->SetField(-2, "active");
			SetNumber(lua, "minTexels", config.minTexels);
			SetNumber(lua, "minScreen", config.minScreen);
			SetNumber(lua, "holeFraction", config.holeFraction);
			SetNumber(lua, "marginTexels", config.marginTexels);
			SetNumber(lua, "depthViews", static_cast<double>(depthViews));
			SetNumber(lua, "perspectiveViews", static_cast<double>(perspectiveViews));
			SetNumber(lua, "calls", static_cast<double>(calls));
			SetNumber(lua, "foreignProps", static_cast<double>(foreignProps));

			lua->CreateTable();

			for (int i = 0; i < extentCount; ++i)
			{
				lua->PushNumber(i + 1);
				lua->CreateTable();
				SetNumber(lua, "halfExtent", extents[i].halfExtent);
				SetNumber(lua, "views", static_cast<double>(extents[i].views));
				SetNumber(lua, "props", static_cast<double>(extents[i].props));
				SetNumber(lua, "culledSmall", static_cast<double>(extents[i].culledSmall));
				SetNumber(lua, "culledHole", static_cast<double>(extents[i].culledHole));
				SetNumber(lua, "culledFar", static_cast<double>(extents[i].culledFar));
				lua->SetTable(-3);
			}

			lua->SetField(-2, "extents");

			if (!installFailure.empty())
			{
				lua->PushString(installFailure.c_str());
				lua->SetField(-2, "failure");
			}

			return 1;
		}

		RCX_FUNCTION(ResetCullLua)
		{
			ResetStats();
			lua->PushBool(true);
			return 1;
		}
	}

	void RegisterFeature()
	{
		rcx::engine::RegisterEngineFeature(kFeature, {"client.dll", "engine.dll"});
	}

	void PushTable(ILuaBase* lua)
	{
		lua->CreateTable();
		lua->PushCFunction(SetCullLua);
		lua->SetField(-2, "SetCull");
		lua->PushCFunction(GetCullLua);
		lua->SetField(-2, "GetCull");
		lua->PushCFunction(ResetCullLua);
		lua->SetField(-2, "ResetCull");
	}

	void OnLuaClose()
	{
		active.store(false);
		current = View{};
	}
}
