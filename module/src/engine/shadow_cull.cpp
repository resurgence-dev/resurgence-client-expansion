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

		/*
			shadow_props: static props left out of orthographic lamps' lighting. A flashlight's static prop receivers
			reach the engine through IStaticPropMgrClient::AddShadowToStaticProp (CClientShadowMgr::AddShadowToReceiver,
			once per prop each time the lamp is projected); the hook leaves out the props of lamps whose flashlight state
			is orthographic, so studiorender draws no flashlight pass on them. Their depth passes are untouched.
		*/
		constexpr const char* kPropsFeature = "shadow_props";

		// The latch drops after this many receivers went through the hook (thousands a frame with the sun lamps on).
		constexpr uint64_t kPropsDisarmAfterCalls = 200000;

		struct PropsLayout
		{
			// engine.dll: IStaticPropMgrClient's AddShadowToStaticProp (StaticPropMgrClient004, slot 7), and
			// CShadowMgr's GetFlashlightState (VEngineShadowMgr002, slot 21), whose code pins the shadow array
			// (this + 0x10, 0x160 a shadow, its flashlight handle at + 0xec) and the flashlight states (this + 0x14240,
			// 0x258 each).
			int addShadowSlot;
			uint32_t addShadow;
			int flashlightStateSlot;
			uint32_t flashlightState;
			// engine.dll: CShadowMgr::CreateShadowEx storing the shadow's flags at + 0x88 and testing SHADOW_FLASHLIGHT
			// (2) before it gives the shadow a flashlight state.
			uint32_t flagsStore;
			uint32_t flashlightTest;
			// client.dll: the world-to-shadow builder testing FlashlightState_t's orthographic flag at + 0x84.
			uint32_t orthoTest;
			// engine.dll, for baked props: CModelRender's vtable (VEngineModel016); AddShadowToStaticProp asking the
			// prop for its model instance (vtable + 0x108); the static prop lighting update finding the instance
			// (this + 0x18, 0x148 each) and testing its flags (+ 0x12e) for MODEL_INSTANCE_HAS_DISKCOMPILED_COLOR (2);
			// and CModelRender::ValidateStaticPropColorData setting that flag (and clearing the bad flag, 4) only when
			// the prop's .vhv header was read and matched its model.
			uint32_t modelRenderVtable;
			uint32_t instanceCall;
			uint32_t instanceFind;
			uint32_t diskColorTest;
			uint32_t diskColorSet;
		};

		constexpr PropsLayout kPropsLayout = {7, 0x221240, 21, 0x14c9b0, 0x14ae72, 0x14ae9c, 0x219fb4, 0x3cc3b0, 0x221266, 0x10f13e, 0x10f1e7,
			0x110918};

		constexpr unsigned char kFlashlightStateCode[] = {0x0f, 0xb7, 0xc2, 0x48, 0x69, 0xd0, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x41,
			0x10, 0x0f, 0xb7, 0x94, 0x02, 0xec, 0x00, 0x00, 0x00, 0x48, 0x69, 0xc2, 0x58, 0x02, 0x00, 0x00, 0x48, 0x03, 0x81, 0x40, 0x42, 0x01,
			0x00, 0xc3};
		constexpr unsigned char kFlagsStoreCode[] = {0x66, 0x41, 0x89, 0x86, 0x88, 0x00, 0x00, 0x00};
		constexpr unsigned char kFlashlightTestCode[] = {0xa8, 0x02};
		constexpr unsigned char kOrthoTestCode[] = {0x80, 0xbb, 0x84, 0x00, 0x00, 0x00, 0x00};
		constexpr unsigned char kInstanceCallCode[] = {0x49, 0x8b, 0x00, 0xff, 0x90, 0x08, 0x01, 0x00, 0x00};
		constexpr unsigned char kInstanceFindCode[] = {0x4c, 0x69, 0xff, 0x48, 0x01, 0x00, 0x00, 0x4d, 0x03, 0x7e, 0x18};
		constexpr unsigned char kDiskColorTestCode[] = {0x41, 0xf6, 0x87, 0x2e, 0x01, 0x00, 0x00, 0x02};
		constexpr unsigned char kDiskColorSetCode[] = {0xb8, 0xfb, 0xff, 0x00, 0x00, 0x66, 0x41, 0x21, 0x87, 0x2e, 0x01, 0x00, 0x00, 0x66, 0x41,
			0x83, 0x8f, 0x2e, 0x01, 0x00, 0x00, 0x02};

		constexpr size_t kMgrShadows = 0x10;
		constexpr size_t kShadowStride = 0x160;
		constexpr size_t kShadowFlags = 0x88;
		constexpr size_t kShadowFlashlight = 0xec;
		constexpr uint16_t kShadowFlagFlashlight = 2;
		constexpr size_t kMgrFlashlights = 0x14240;
		constexpr size_t kFlashlightStride = 0x258;
		constexpr size_t kStateOrtho = 0x84;
		constexpr size_t kPropInstanceCall = 0x108;
		constexpr size_t kRenderInstances = 0x18;
		constexpr size_t kInstanceStride = 0x148;
		constexpr size_t kInstanceFlags = 0x12e;
		constexpr uint16_t kInstanceDiskColor = 2;

		using DrawFunction = void (*)(void* self);
		using DrawStaticPropsFunction = void (*)(void* self, void** props, int count, bool shadowDepth, bool wireframe);
		using RenderOriginFunction = const float* (*)(void* renderable);
		using RenderBoundsFunction = void (*)(void* renderable, float* mins, float* maxs);
		using CreateInterfaceFunction = void* (*)(const char* name, int* code);
		using AddShadowFunction = void (*)(void* self, unsigned short shadow, void* entity);
		using InstanceFunction = unsigned short (*)(void* prop);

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

		std::mutex propsMutex;
		bool propsInstalled = false;
		std::string propsFailure;
		AddShadowFunction originalAddShadow = nullptr;
		const unsigned char* shadowMgr = nullptr;
		std::atomic<bool> propsActive{false};
		std::atomic<bool> propsBakedOnly{true};
		bool propsDisarmed = false;
		const unsigned char* modelRender = nullptr;

		// Main thread only (the hook and Lua).
		uint64_t propCalls = 0;
		uint64_t propsLeftOut = 0;
		uint64_t propsPerspective = 0;
		uint64_t propsNotFlashlight = 0;
		uint64_t propsUnbaked = 0;
		uint64_t propsNoInstance = 0;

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

		bool CodeIs(uintptr_t address, const unsigned char* code, size_t size)
		{
			return std::memcmp(reinterpret_cast<const void*>(address), code, size) == 0;
		}

		// Whether an engine shadow is a flashlight whose state is orthographic, read the way CShadowMgr reads them.
		bool IsOrthographicFlashlight(unsigned short handle)
		{
			const unsigned char* shadows = *reinterpret_cast<const unsigned char* const*>(shadowMgr + kMgrShadows);

			if (shadows == nullptr || handle == 0xffff)
			{
				return false;
			}

			const unsigned char* shadow = shadows + static_cast<size_t>(handle) * kShadowStride;
			uint16_t flags = *reinterpret_cast<const uint16_t*>(shadow + kShadowFlags);
			uint16_t flashlight = *reinterpret_cast<const uint16_t*>(shadow + kShadowFlashlight);

			if ((flags & kShadowFlagFlashlight) == 0 || flashlight == 0xffff)
			{
				++propsNotFlashlight;
				return false;
			}

			const unsigned char* states = *reinterpret_cast<const unsigned char* const*>(shadowMgr + kMgrFlashlights);
			int allocated = *reinterpret_cast<const int*>(shadowMgr + kMgrFlashlights + 8);

			if (states == nullptr || flashlight >= allocated)
			{
				return false;
			}

			if (states[static_cast<size_t>(flashlight) * kFlashlightStride + kStateOrtho] == 0)
			{
				++propsPerspective;
				return false;
			}

			return true;
		}

		// Whether the prop has the map's baked vertex lighting: its model instance's MODEL_INSTANCE_HAS_DISKCOMPILED_COLOR,
		// which the engine sets only when the prop's .vhv was found and matched its model. A prop without an instance
		// counts as not baked.
		bool HasBakedLighting(void* entity)
		{
			auto instanceOf = reinterpret_cast<InstanceFunction>((*reinterpret_cast<void***>(entity))[kPropInstanceCall / sizeof(void*)]);
			unsigned short handle = instanceOf(entity);
			const unsigned char* instances = *reinterpret_cast<const unsigned char* const*>(modelRender + kRenderInstances);

			if (handle == 0xffff || instances == nullptr)
			{
				++propsNoInstance;
				return false;
			}

			uint16_t flags = *reinterpret_cast<const uint16_t*>(instances + static_cast<size_t>(handle) * kInstanceStride + kInstanceFlags);
			return (flags & kInstanceDiskColor) != 0;
		}

		void HookedAddShadowToStaticProp(void* self, unsigned short shadow, void* entity)
		{
			if (!propsActive.load(std::memory_order_relaxed))
			{
				originalAddShadow(self, shadow, entity);
				return;
			}

			if (rcx::core::IsFeatureDisabled(kPropsFeature))
			{
				propsActive.store(false);
				originalAddShadow(self, shadow, entity);
				return;
			}

			++propCalls;

			if (!propsDisarmed && propCalls >= kPropsDisarmAfterCalls)
			{
				propsDisarmed = true;
				rcx::engine::Disarm(kPropsFeature);
			}

			if (IsOrthographicFlashlight(shadow))
			{
				if (propsBakedOnly.load(std::memory_order_relaxed) && (entity == nullptr || !HasBakedLighting(entity)))
				{
					++propsUnbaked;
					originalAddShadow(self, shadow, entity);
					return;
				}

				++propsLeftOut;
				return;
			}

			originalAddShadow(self, shadow, entity);
		}

		bool ResolveProps(void**& addShadowSlot, std::string& reason)
		{
			uintptr_t client = Base(L"client.dll");
			uintptr_t engine = Base(L"engine.dll");

			if (client == 0 || engine == 0)
			{
				reason = "client.dll or engine.dll not loaded";
				return false;
			}

			if (!CodeIs(client + kPropsLayout.orthoTest, kOrthoTestCode, sizeof(kOrthoTestCode)))
			{
				reason = "layout check failed: FlashlightState_t's orthographic flag";
				return false;
			}

			if (!CodeIs(engine + kPropsLayout.flagsStore, kFlagsStoreCode, sizeof(kFlagsStoreCode)) ||
				!CodeIs(engine + kPropsLayout.flashlightTest, kFlashlightTestCode, sizeof(kFlashlightTestCode)))
			{
				reason = "layout check failed: CShadowMgr's shadow flags";
				return false;
			}

			if (!CodeIs(engine + kPropsLayout.instanceCall, kInstanceCallCode, sizeof(kInstanceCallCode)) ||
				!CodeIs(engine + kPropsLayout.instanceFind, kInstanceFindCode, sizeof(kInstanceFindCode)) ||
				!CodeIs(engine + kPropsLayout.diskColorTest, kDiskColorTestCode, sizeof(kDiskColorTestCode)) ||
				!CodeIs(engine + kPropsLayout.diskColorSet, kDiskColorSetCode, sizeof(kDiskColorSetCode)))
			{
				reason = "layout check failed: CModelRender's instances and their flags";
				return false;
			}

			auto createInterface = reinterpret_cast<CreateInterfaceFunction>(reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(engine), "CreateInterface")));
			void* staticPropMgr = createInterface != nullptr ? createInterface("StaticPropMgrClient004", nullptr) : nullptr;
			void* shadows = createInterface != nullptr ? createInterface("VEngineShadowMgr002", nullptr) : nullptr;
			void* render = createInterface != nullptr ? createInterface("VEngineModel016", nullptr) : nullptr;

			if (render == nullptr || *reinterpret_cast<void**>(render) != reinterpret_cast<void*>(engine + kPropsLayout.modelRenderVtable))
			{
				reason = "layout check failed: CModelRender (VEngineModel016)";
				return false;
			}

			if (staticPropMgr == nullptr || shadows == nullptr)
			{
				reason = "engine.dll has no StaticPropMgrClient004 or VEngineShadowMgr002";
				return false;
			}

			void** staticPropMgrVtable = *reinterpret_cast<void***>(staticPropMgr);
			void** shadowMgrVtable = *reinterpret_cast<void***>(shadows);

			if (reinterpret_cast<uintptr_t>(staticPropMgrVtable[kPropsLayout.addShadowSlot]) != engine + kPropsLayout.addShadow)
			{
				reason = "layout check failed: IStaticPropMgrClient::AddShadowToStaticProp";
				return false;
			}

			if (reinterpret_cast<uintptr_t>(shadowMgrVtable[kPropsLayout.flashlightStateSlot]) != engine + kPropsLayout.flashlightState ||
				!CodeIs(engine + kPropsLayout.flashlightState, kFlashlightStateCode, sizeof(kFlashlightStateCode)))
			{
				reason = "layout check failed: CShadowMgr::GetFlashlightState";
				return false;
			}

			shadowMgr = static_cast<const unsigned char*>(shadows);
			modelRender = static_cast<const unsigned char*>(render);
			addShadowSlot = &staticPropMgrVtable[kPropsLayout.addShadowSlot];
			return true;
		}

		bool InstallProps(std::string& reason)
		{
			std::lock_guard<std::mutex> lock(propsMutex);

			if (propsInstalled)
			{
				return true;
			}

			if (!propsFailure.empty())
			{
				reason = propsFailure;
				return false;
			}

			void** addShadowSlot = nullptr;

			if (!ResolveProps(addShadowSlot, reason))
			{
				propsFailure = reason;
				rcx::core::DisableFeature(kPropsFeature, reason);
				rcx::core::Log("shadow_props: %s", reason.c_str());
				return false;
			}

			if (!rcx::core::PinModule())
			{
				reason = "couldn't pin the module";
				return false;
			}

			rcx::engine::Arm(kPropsFeature);

			void* original = nullptr;

			if (!PatchSlot(addShadowSlot, reinterpret_cast<void*>(&HookedAddShadowToStaticProp), &original))
			{
				reason = "couldn't patch AddShadowToStaticProp";
				propsFailure = reason;
				return false;
			}

			originalAddShadow = reinterpret_cast<AddShadowFunction>(original);
			propsInstalled = true;
			rcx::core::Log("shadow_props: hooked AddShadowToStaticProp");
			return true;
		}

		void ResetStats()
		{
			propCalls = 0;
			propsLeftOut = 0;
			propsPerspective = 0;
			propsNotFlashlight = 0;
			propsUnbaked = 0;
			propsNoInstance = 0;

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

		// rcx.shadow.SetPropsUnlit(on, bakedOnly): true leaves static props out of every orthographic lamp's lighting
		// (they still cast into its depth pass), installing the hook the first time; with bakedOnly (the default) only
		// props whose vertex lighting was read from the map's .vhv, so props without baked lighting keep the lamps' light.
		// false lets them back in at each lamp's next projection. true, or false and a reason.
		RCX_FUNCTION(SetPropsUnlitLua)
		{
			if (!lua->IsType(1, Type::Bool))
			{
				return rcx::lua::PushFailure(lua, "expected true or false");
			}

			if (!lua->GetBool(1))
			{
				propsActive.store(false);
				lua->PushBool(true);
				return 1;
			}

			std::string reason;

			if (rcx::IsFeatureOff(lua, kPropsFeature, reason) || !InstallProps(reason))
			{
				propsActive.store(false);
				return rcx::lua::PushFailure(lua, reason);
			}

			propsBakedOnly.store(!lua->IsType(2, Type::Bool) || lua->GetBool(2));
			propsActive.store(true);
			lua->PushBool(true);
			return 1;
		}

		// rcx.shadow.GetPropsUnlit(): whether the hook is in and leaving props out, and the counts since the last
		// ResetCull: receivers seen, left out (orthographic lamps), passed for perspective lamps, and shadows that
		// weren't flashlights.
		RCX_FUNCTION(GetPropsUnlitLua)
		{
			lua->CreateTable();
			lua->PushBool(propsInstalled);
			lua->SetField(-2, "installed");
			lua->PushBool(propsActive.load());
			lua->SetField(-2, "active");
			SetNumber(lua, "calls", static_cast<double>(propCalls));
			SetNumber(lua, "leftOut", static_cast<double>(propsLeftOut));
			SetNumber(lua, "perspective", static_cast<double>(propsPerspective));
			SetNumber(lua, "notFlashlight", static_cast<double>(propsNotFlashlight));
			SetNumber(lua, "unbaked", static_cast<double>(propsUnbaked));
			SetNumber(lua, "noInstance", static_cast<double>(propsNoInstance));
			lua->PushBool(propsBakedOnly.load());
			lua->SetField(-2, "bakedOnly");

			if (!propsFailure.empty())
			{
				lua->PushString(propsFailure.c_str());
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
		rcx::engine::RegisterEngineFeature(kPropsFeature, {"client.dll", "engine.dll"});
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
		lua->PushCFunction(SetPropsUnlitLua);
		lua->SetField(-2, "SetPropsUnlit");
		lua->PushCFunction(GetPropsUnlitLua);
		lua->SetField(-2, "GetPropsUnlit");
	}

	void OnLuaClose()
	{
		active.store(false);
		propsActive.store(false);
		current = View{};
	}
}
