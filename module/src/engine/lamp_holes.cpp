#include "engine/lamp_holes.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include "core/core.h"
#include "core/lua_util.h"
#include "engine/engine_guard.h"

using namespace GarrysMod::Lua;

namespace rcx
{
	bool IsFeatureOff(ILuaBase* lua, const char* feature, std::string& reason);
}

namespace rcx::shadow::holes
{
	namespace
	{
		constexpr const char* kFeature = "shadow_holes";
		constexpr int kMaxHoles = 8;

		// The latch drops after this many receivers went through the hook (thousands a projection with the lamps on).
		constexpr uint64_t kDisarmAfterCalls = 200000;

		/*
			Where the hooks go, in module offsets, for the builds kClearances clears shadow_holes on (the 64-bit default
			branch of 2026-12-03). Resolve checks each against the code it expects before anything is patched.
		*/
		struct Layout
		{
			// client.dll: CClientShadowMgr's vtable and its AddShadowToReceiver (slot 25), the global the leaf system
			// reaches it through, and in AddShadowToReceiver the reads that pin m_Shadows (this + 0x38, 0xb0 each, the
			// count at this + 0x40), the engine shadow handle (+ 4) and SHADOW_FLAGS_FLASHLIGHT (+ 8, bit 1).
			uint32_t shadowMgrVtable;
			int addReceiverSlot;
			uint32_t addReceiver;
			uint32_t shadowMgrGlobal;
			uint32_t countTest;
			uint32_t shadowsRead;
			uint32_t engineHandleRead;
			uint32_t flashlightTest;
			// client.dll: CClientLeafSystem::AddShadowToRenderable's call (the receiver type in r9: 0 brush, 1 static
			// prop, 2 studio model, through slot 25), and the leaf system's vtable with ProjectFlashlight (slot 22) and
			// the lea of its VProf name.
			uint32_t leafAddCall;
			uint32_t leafVtable;
			int projectSlot;
			uint32_t project;
			uint32_t projectNameLea;
			// client.dll: the world-to-shadow builder reading FlashlightState_t: the orientation quaternion (+ 0xc, after
			// the origin at + 0), the orthographic flag (+ 0x84) and its left, top, right and bottom (+ 0x74 to + 0x80).
			uint32_t orientationRead;
			uint32_t orthoTest;
			uint32_t orthoRead;
			// client.dll: C_BaseEntity's IClientRenderable vtable, GetRenderOrigin (slot 1) and GetRenderBounds (slot 20).
			uint32_t entityRenderableVtable;
			uint32_t entityRenderOrigin;
			uint32_t entityRenderBounds;
			// engine.dll: CShadowMgr's GetFlashlightState (VEngineShadowMgr002, slot 21), whose code pins the shadow
			// array (this + 0x10, 0x160 a shadow, its flashlight handle at + 0xec) and the flashlight states (this +
			// 0x14240, 0x258 each); CreateShadowEx storing the flags (+ 0x88) and testing SHADOW_FLASHLIGHT (2).
			int flashlightStateSlot;
			uint32_t flashlightState;
			uint32_t flagsStore;
			uint32_t flashlightFlagTest;
		};

		constexpr Layout kLayout = {0x6c7ba8, 25, 0x217d40, 0x881f90, 0x217d5f, 0x217d72, 0x217e95, 0x217f8b, 0x2101d6, 0x6c6ae8, 22,
			0x213c90, 0x213cde, 0x219edd, 0x219fb4, 0x21a014, 0x698c88, 0x1b54c0, 0x1b50a0, 21, 0x14c9b0, 0x14ae72, 0x14ae9c};

		constexpr unsigned char kCountTestCode[] = {0x3b, 0x59, 0x40};
		constexpr unsigned char kShadowsReadCode[] = {0x4c, 0x8b, 0x69, 0x38, 0x4c, 0x69, 0xe3, 0xb0, 0x00, 0x00, 0x00};
		constexpr unsigned char kEngineHandleCode[] = {0x43, 0x0f, 0xb7, 0x54, 0x2c, 0x04};
		constexpr unsigned char kFlashlightTestCode[] = {0x43, 0xf6, 0x44, 0x2c, 0x08, 0x01};
		constexpr unsigned char kLeafAddCallCode[] = {0x48, 0x8b, 0x0d, 0xb3, 0x1d, 0x67, 0x00, 0x48, 0x8b, 0x43, 0x68, 0x4d, 0x8b, 0x00, 0x4c,
			0x8b, 0x11, 0x0f, 0xb7, 0x54, 0xf8, 0x08, 0x41, 0xff, 0x92, 0xc8, 0x00, 0x00, 0x00};
		constexpr unsigned char kOrientationCode[] = {0x48, 0x8d, 0x4b, 0x0c};
		constexpr unsigned char kOrthoTestCode[] = {0x80, 0xbb, 0x84, 0x00, 0x00, 0x00, 0x00};
		constexpr unsigned char kOrthoReadCode[] = {0xf3, 0x0f, 0x10, 0x53, 0x74, 0x0f, 0x28, 0xcf, 0xf3, 0x0f, 0x10, 0x63, 0x78, 0xf3, 0x0f,
			0x58, 0xd2, 0xf3, 0x0f, 0x10, 0x9b, 0x80};
		constexpr unsigned char kFlashlightStateCode[] = {0x0f, 0xb7, 0xc2, 0x48, 0x69, 0xd0, 0x60, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x41,
			0x10, 0x0f, 0xb7, 0x94, 0x02, 0xec, 0x00, 0x00, 0x00, 0x48, 0x69, 0xc2, 0x58, 0x02, 0x00, 0x00, 0x48, 0x03, 0x81, 0x40, 0x42, 0x01,
			0x00, 0xc3};
		constexpr unsigned char kFlagsStoreCode[] = {0x66, 0x41, 0x89, 0x86, 0x88, 0x00, 0x00, 0x00};
		constexpr unsigned char kFlashlightFlagCode[] = {0xa8, 0x02};

		constexpr size_t kClientShadows = 0x38;
		constexpr size_t kClientShadowCount = 0x40;
		constexpr size_t kClientShadowStride = 0xb0;
		constexpr size_t kClientShadowEngine = 4;
		constexpr size_t kClientShadowFlags = 8;
		constexpr unsigned char kClientFlagFlashlight = 1;

		constexpr size_t kMgrShadows = 0x10;
		constexpr size_t kShadowStride = 0x160;
		constexpr size_t kShadowFlags = 0x88;
		constexpr size_t kShadowFlashlight = 0xec;
		constexpr uint16_t kShadowFlagFlashlight = 2;
		constexpr size_t kMgrFlashlights = 0x14240;
		constexpr size_t kFlashlightStride = 0x258;
		constexpr size_t kStateOrigin = 0;
		constexpr size_t kStateOrientation = 0xc;
		constexpr size_t kStateOrthoBounds = 0x74;
		constexpr size_t kStateOrtho = 0x84;

		constexpr int kRenderOriginSlot = 1;
		constexpr int kRenderBoundsSlot = 20;
		constexpr int kReceiverTypes = 3;

		using AddReceiverFunction = void (*)(void* self, unsigned short handle, void* renderable, int type);
		using ProjectFunction = void (*)(void* self, unsigned short handle, int leafCount, const int* leaves);
		using RenderOriginFunction = const float* (*)(void* renderable);
		using RenderBoundsFunction = void (*)(void* renderable, float* mins, float* maxs);
		using CreateInterfaceFunction = void* (*)(const char* name, int* code);

		struct Hole
		{
			float extent = 0.0f;
			float holeU = 0.0f;
			float holeV = 0.0f;
		};

		// Counts per lamp, kept by the lamp's half-extent (a row stays once seen, until a reset).
		struct LampStats
		{
			std::atomic<float> extent{0.0f};
			std::atomic<bool> used{false};
			std::atomic<uint64_t> skipped[kReceiverTypes]{};
			std::atomic<uint64_t> kept{0};
			std::atomic<uint64_t> moved{0};
			std::atomic<uint64_t> projections{0};
			std::atomic<uint64_t> lastSkipped{0};
			std::atomic<uint64_t> lastKept{0};
		};

		// One projection in progress on this thread: which lamp row it counts into, and its counts.
		struct Projection
		{
			bool open = false;
			int lamp = -1;
			uint64_t skipped = 0;
			uint64_t kept = 0;
		};

		std::mutex installMutex;
		bool installed = false;
		std::string installFailure;

		AddReceiverFunction originalAddReceiver = nullptr;
		ProjectFunction originalProject = nullptr;
		const unsigned char* engineShadowMgr = nullptr;

		std::atomic<bool> active{false};
		std::atomic<bool> disarmed{false};

		SRWLOCK holesLock = SRWLOCK_INIT;
		Hole holes[kMaxHoles];
		int holeCount = 0;

		std::atomic<uint64_t> calls{0};
		std::atomic<uint64_t> notFlashlight{0};
		std::atomic<uint64_t> perspective{0};
		std::atomic<uint64_t> notCentered{0};
		std::atomic<uint64_t> unmatched{0};
		std::atomic<uint64_t> badBounds{0};
		LampStats lamps[kMaxHoles];

		thread_local Projection projection;

		uintptr_t Base(const wchar_t* name)
		{
			return reinterpret_cast<uintptr_t>(GetModuleHandleW(name));
		}

		bool CodeIs(uintptr_t address, const unsigned char* code, size_t size)
		{
			return std::memcmp(reinterpret_cast<const void*>(address), code, size) == 0;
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

		float Read(const unsigned char* at)
		{
			float value = 0.0f;
			std::memcpy(&value, at, sizeof(value));
			return value;
		}

		float Length(const float* vector)
		{
			return std::sqrt(vector[0] * vector[0] + vector[1] * vector[1] + vector[2] * vector[2]);
		}

		// The lamp row for a half-extent, made on first sight; -1 when every row is taken.
		int LampFor(float extent)
		{
			for (int i = 0; i < kMaxHoles; ++i)
			{
				if (lamps[i].used.load(std::memory_order_acquire) && std::fabs(lamps[i].extent.load(std::memory_order_relaxed) - extent) <= 0.5f)
				{
					return i;
				}
			}

			for (int i = 0; i < kMaxHoles; ++i)
			{
				bool expected = false;

				if (!lamps[i].used.load(std::memory_order_relaxed))
				{
					lamps[i].extent.store(extent, std::memory_order_relaxed);

					if (lamps[i].used.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
					{
						return i;
					}
				}
			}

			return -1;
		}

		// The flashlight state of a client shadow when it is an orthographic flashlight, else null (counted why).
		const unsigned char* OrthographicState(void* clientShadowMgr, unsigned short handle)
		{
			const auto* self = static_cast<const unsigned char*>(clientShadowMgr);
			const unsigned char* clientShadows = *reinterpret_cast<const unsigned char* const*>(self + kClientShadows);
			uint32_t count = *reinterpret_cast<const uint32_t*>(self + kClientShadowCount);

			if (clientShadows == nullptr || handle >= count)
			{
				return nullptr;
			}

			const unsigned char* clientShadow = clientShadows + static_cast<size_t>(handle) * kClientShadowStride;

			if ((clientShadow[kClientShadowFlags] & kClientFlagFlashlight) == 0)
			{
				notFlashlight.fetch_add(1, std::memory_order_relaxed);
				return nullptr;
			}

			uint16_t engineHandle = *reinterpret_cast<const uint16_t*>(clientShadow + kClientShadowEngine);
			const unsigned char* shadows = *reinterpret_cast<const unsigned char* const*>(engineShadowMgr + kMgrShadows);

			if (shadows == nullptr || engineHandle == 0xffff)
			{
				return nullptr;
			}

			const unsigned char* shadow = shadows + static_cast<size_t>(engineHandle) * kShadowStride;
			uint16_t flags = *reinterpret_cast<const uint16_t*>(shadow + kShadowFlags);
			uint16_t flashlight = *reinterpret_cast<const uint16_t*>(shadow + kShadowFlashlight);

			if ((flags & kShadowFlagFlashlight) == 0 || flashlight == 0xffff)
			{
				notFlashlight.fetch_add(1, std::memory_order_relaxed);
				return nullptr;
			}

			const unsigned char* states = *reinterpret_cast<const unsigned char* const*>(engineShadowMgr + kMgrFlashlights);
			int allocated = *reinterpret_cast<const int*>(engineShadowMgr + kMgrFlashlights + 8);

			if (states == nullptr || flashlight >= allocated)
			{
				return nullptr;
			}

			const unsigned char* state = states + static_cast<size_t>(flashlight) * kFlashlightStride;

			if (state[kStateOrtho] == 0)
			{
				perspective.fetch_add(1, std::memory_order_relaxed);
				return nullptr;
			}

			return state;
		}

		// Whether the renderable lies wholly inside the hole of the lamp whose state this is; counts into its row.
		bool InHole(const unsigned char* state, void* renderable, int type)
		{
			float left = std::fabs(Read(state + kStateOrthoBounds));
			float top = std::fabs(Read(state + kStateOrthoBounds + 4));
			float right = std::fabs(Read(state + kStateOrthoBounds + 8));
			float bottom = std::fabs(Read(state + kStateOrthoBounds + 12));

			if (!std::isfinite(left + top + right + bottom) || std::fabs(left - right) > 1.0f || std::fabs(top - bottom) > 1.0f)
			{
				notCentered.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			float extent = (left + right) * 0.5f;
			Hole hole;
			bool found = false;

			AcquireSRWLockShared(&holesLock);

			for (int i = 0; i < holeCount; ++i)
			{
				if (std::fabs(holes[i].extent - extent) <= 0.5f)
				{
					hole = holes[i];
					found = true;
					break;
				}
			}

			ReleaseSRWLockShared(&holesLock);

			if (!found)
			{
				unmatched.fetch_add(1, std::memory_order_relaxed);
				return false;
			}

			int row = LampFor(extent);

			if (projection.open && projection.lamp < 0)
			{
				projection.lamp = row;
			}

			void** vtable = *reinterpret_cast<void***>(renderable);
			auto renderOrigin = reinterpret_cast<RenderOriginFunction>(vtable[kRenderOriginSlot]);
			auto renderBounds = reinterpret_cast<RenderBoundsFunction>(vtable[kRenderBoundsSlot]);
			const float* origin = renderOrigin(renderable);
			float mins[3]{};
			float maxs[3]{};
			renderBounds(renderable, mins, maxs);

			float radius = std::fmax(Length(mins), Length(maxs));
			bool inside = false;

			if (origin == nullptr || !std::isfinite(origin[0] + origin[1] + origin[2] + radius))
			{
				badBounds.fetch_add(1, std::memory_order_relaxed);
			}
			else
			{
				// Source's QuaternionMatrix: the lamp's left axis is the matrix's second column, its up axis the third.
				const unsigned char* q = state + kStateOrientation;
				float x = Read(q);
				float y = Read(q + 4);
				float z = Read(q + 8);
				float w = Read(q + 12);
				float leftAxis[3] = {2.0f * (x * y - w * z), 1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z + w * x)};
				float upAxis[3] = {2.0f * (x * z + w * y), 2.0f * (y * z - w * x), 1.0f - 2.0f * (x * x + y * y)};
				float offset[3] = {origin[0] - Read(state + kStateOrigin), origin[1] - Read(state + kStateOrigin + 4),
					origin[2] - Read(state + kStateOrigin + 8)};
				float u = offset[0] * leftAxis[0] + offset[1] * leftAxis[1] + offset[2] * leftAxis[2];
				float v = offset[0] * upAxis[0] + offset[1] * upAxis[1] + offset[2] * upAxis[2];

				inside = std::fabs(u) + radius <= hole.holeU && std::fabs(v) + radius <= hole.holeV;
			}

			bool inProjection = projection.open && projection.lamp == row;

			if (inside)
			{
				if (inProjection)
				{
					++projection.skipped;
				}

				if (row >= 0)
				{
					lamps[row].skipped[type].fetch_add(1, std::memory_order_relaxed);

					if (!projection.open)
					{
						lamps[row].moved.fetch_add(1, std::memory_order_relaxed);
					}
				}

				return true;
			}

			if (inProjection)
			{
				++projection.kept;
			}

			if (row >= 0)
			{
				lamps[row].kept.fetch_add(1, std::memory_order_relaxed);
			}

			return false;
		}

		void HookedAddShadowToReceiver(void* self, unsigned short handle, void* renderable, int type)
		{
			if (!active.load(std::memory_order_relaxed) || renderable == nullptr || type < 0 || type >= kReceiverTypes)
			{
				originalAddReceiver(self, handle, renderable, type);
				return;
			}

			if (rcx::core::IsFeatureDisabled(kFeature))
			{
				active.store(false);
				originalAddReceiver(self, handle, renderable, type);
				return;
			}

			if (calls.fetch_add(1, std::memory_order_relaxed) + 1 >= kDisarmAfterCalls && !disarmed.exchange(true))
			{
				rcx::engine::Disarm(kFeature);
			}

			const unsigned char* state = OrthographicState(self, handle);

			if (state != nullptr && InHole(state, renderable, type))
			{
				return;
			}

			originalAddReceiver(self, handle, renderable, type);
		}

		void HookedProjectFlashlight(void* self, unsigned short handle, int leafCount, const int* leaves)
		{
			if (!active.load(std::memory_order_relaxed) || projection.open)
			{
				originalProject(self, handle, leafCount, leaves);
				return;
			}

			projection = Projection{};
			projection.open = true;
			originalProject(self, handle, leafCount, leaves);

			if (projection.lamp >= 0)
			{
				LampStats& stats = lamps[projection.lamp];
				stats.projections.fetch_add(1, std::memory_order_relaxed);
				stats.lastSkipped.store(projection.skipped, std::memory_order_relaxed);
				stats.lastKept.store(projection.kept, std::memory_order_relaxed);
			}

			projection = Projection{};
		}

		// Finds and checks every address against kLayout; false and a reason when any is not what it should be.
		bool Resolve(void**& addReceiverSlot, void**& projectSlot, std::string& reason)
		{
			uintptr_t client = Base(L"client.dll");
			uintptr_t engine = Base(L"engine.dll");

			if (client == 0 || engine == 0)
			{
				reason = "client.dll or engine.dll not loaded";
				return false;
			}

			auto* shadowMgrVtable = reinterpret_cast<void**>(client + kLayout.shadowMgrVtable);
			void* clientShadowMgr = *reinterpret_cast<void**>(client + kLayout.shadowMgrGlobal);

			if (reinterpret_cast<uintptr_t>(shadowMgrVtable[kLayout.addReceiverSlot]) != client + kLayout.addReceiver ||
				clientShadowMgr == nullptr || *reinterpret_cast<void**>(clientShadowMgr) != shadowMgrVtable)
			{
				reason = "layout check failed: CClientShadowMgr::AddShadowToReceiver";
				return false;
			}

			if (!CodeIs(client + kLayout.countTest, kCountTestCode, sizeof(kCountTestCode)) ||
				!CodeIs(client + kLayout.shadowsRead, kShadowsReadCode, sizeof(kShadowsReadCode)) ||
				!CodeIs(client + kLayout.engineHandleRead, kEngineHandleCode, sizeof(kEngineHandleCode)) ||
				!CodeIs(client + kLayout.flashlightTest, kFlashlightTestCode, sizeof(kFlashlightTestCode)))
			{
				reason = "layout check failed: CClientShadowMgr's shadows";
				return false;
			}

			if (!CodeIs(client + kLayout.leafAddCall, kLeafAddCallCode, sizeof(kLeafAddCallCode)))
			{
				reason = "layout check failed: CClientLeafSystem::AddShadowToRenderable";
				return false;
			}

			auto createClient = reinterpret_cast<CreateInterfaceFunction>(reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(client), "CreateInterface")));
			void* leafSystem = createClient != nullptr ? createClient("ClientLeafSystem002", nullptr) : nullptr;
			auto* leafVtable = reinterpret_cast<void**>(client + kLayout.leafVtable);

			if (leafSystem == nullptr || *reinterpret_cast<void**>(leafSystem) != leafVtable ||
				reinterpret_cast<uintptr_t>(leafVtable[kLayout.projectSlot]) != client + kLayout.project ||
				!LeaPointsAt(client + kLayout.projectNameLea, "CClientLeafSystem::ProjectFlashlight"))
			{
				reason = "layout check failed: CClientLeafSystem::ProjectFlashlight";
				return false;
			}

			if (!CodeIs(client + kLayout.orientationRead, kOrientationCode, sizeof(kOrientationCode)) ||
				!CodeIs(client + kLayout.orthoTest, kOrthoTestCode, sizeof(kOrthoTestCode)) ||
				!CodeIs(client + kLayout.orthoRead, kOrthoReadCode, sizeof(kOrthoReadCode)))
			{
				reason = "layout check failed: FlashlightState_t";
				return false;
			}

			auto* entityVtable = reinterpret_cast<void**>(client + kLayout.entityRenderableVtable);

			if (reinterpret_cast<uintptr_t>(entityVtable[kRenderOriginSlot]) != client + kLayout.entityRenderOrigin ||
				reinterpret_cast<uintptr_t>(entityVtable[kRenderBoundsSlot]) != client + kLayout.entityRenderBounds)
			{
				reason = "layout check failed: C_BaseEntity's IClientRenderable";
				return false;
			}

			if (!CodeIs(engine + kLayout.flagsStore, kFlagsStoreCode, sizeof(kFlagsStoreCode)) ||
				!CodeIs(engine + kLayout.flashlightFlagTest, kFlashlightFlagCode, sizeof(kFlashlightFlagCode)))
			{
				reason = "layout check failed: CShadowMgr's shadow flags";
				return false;
			}

			auto createEngine = reinterpret_cast<CreateInterfaceFunction>(reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(engine), "CreateInterface")));
			void* shadows = createEngine != nullptr ? createEngine("VEngineShadowMgr002", nullptr) : nullptr;

			if (shadows == nullptr)
			{
				reason = "engine.dll has no VEngineShadowMgr002";
				return false;
			}

			void** engineShadowVtable = *reinterpret_cast<void***>(shadows);

			if (reinterpret_cast<uintptr_t>(engineShadowVtable[kLayout.flashlightStateSlot]) != engine + kLayout.flashlightState ||
				!CodeIs(engine + kLayout.flashlightState, kFlashlightStateCode, sizeof(kFlashlightStateCode)))
			{
				reason = "layout check failed: CShadowMgr::GetFlashlightState";
				return false;
			}

			engineShadowMgr = static_cast<const unsigned char*>(shadows);
			addReceiverSlot = &shadowMgrVtable[kLayout.addReceiverSlot];
			projectSlot = &leafVtable[kLayout.projectSlot];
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

			void** addReceiverSlot = nullptr;
			void** projectSlot = nullptr;

			if (!Resolve(addReceiverSlot, projectSlot, reason))
			{
				installFailure = reason;
				rcx::core::DisableFeature(kFeature, reason);
				rcx::core::Log("shadow_holes: %s", reason.c_str());
				return false;
			}

			if (!rcx::core::PinModule())
			{
				reason = "couldn't pin the module";
				return false;
			}

			rcx::engine::Arm(kFeature);

			void* original = nullptr;

			// ProjectFlashlight first: with no hook on the receivers yet it only counts nothing.
			if (!PatchSlot(projectSlot, reinterpret_cast<void*>(&HookedProjectFlashlight), &original))
			{
				reason = "couldn't patch ProjectFlashlight";
				installFailure = reason;
				return false;
			}

			originalProject = reinterpret_cast<ProjectFunction>(original);

			if (!PatchSlot(addReceiverSlot, reinterpret_cast<void*>(&HookedAddShadowToReceiver), &original))
			{
				reason = "couldn't patch AddShadowToReceiver";
				installFailure = reason;
				return false;
			}

			originalAddReceiver = reinterpret_cast<AddReceiverFunction>(original);
			installed = true;
			rcx::core::Log("shadow_holes: hooked AddShadowToReceiver and ProjectFlashlight");
			return true;
		}

		void ResetStats()
		{
			calls.store(0);
			notFlashlight.store(0);
			perspective.store(0);
			notCentered.store(0);
			unmatched.store(0);
			badBounds.store(0);

			for (LampStats& stats : lamps)
			{
				for (auto& skipped : stats.skipped)
				{
					skipped.store(0);
				}

				stats.kept.store(0);
				stats.moved.store(0);
				stats.projections.store(0);
			}
		}

		void SetNumber(ILuaBase* lua, const char* name, double value)
		{
			lua->PushNumber(value);
			lua->SetField(-2, name);
		}

		bool ReadField(ILuaBase* lua, int table, const char* name, double minimum, double maximum, double& value)
		{
			lua->GetField(table, name);
			bool ok = rcx::lua::ReadNumber(lua, -1, minimum, maximum, value);
			lua->Pop();
			return ok;
		}

		void ClearHoles()
		{
			AcquireSRWLockExclusive(&holesLock);
			holeCount = 0;
			ReleaseSRWLockExclusive(&holesLock);
		}

		/*
			rcx.shadow.SetLampHoles({{extent = <lamp half-extent>, hole = <half-extent>, holeV = <half-extent>}, ...})
			sets one hole per cascade lamp, up to 8, installing the hooks the first time: a lamp whose orthographic
			half-extent is within half a unit of `extent` leaves out every model wholly inside the square of `hole`
			across (holeV up and down, default `hole`) around its center, from its next projection on. nil, false or an
			empty table clears them all (models left out come back at each lamp's next projection). true, or false and a
			reason.
		*/
		RCX_FUNCTION(SetLampHolesLua)
		{
			if (lua->IsType(1, Type::Nil) || (lua->IsType(1, Type::Bool) && !lua->GetBool(1)))
			{
				ClearHoles();
				active.store(false);
				lua->PushBool(true);
				return 1;
			}

			if (!lua->IsType(1, Type::Table))
			{
				return rcx::lua::PushFailure(lua, "expected a list of holes, nil or false");
			}

			Hole wanted[kMaxHoles];
			int count = 0;

			for (int i = 1;; ++i)
			{
				lua->PushNumber(i);
				lua->GetTable(1);

				if (lua->IsType(-1, Type::Nil))
				{
					lua->Pop();
					break;
				}

				if (!lua->IsType(-1, Type::Table) || count >= kMaxHoles)
				{
					lua->Pop();
					return rcx::lua::PushFailure(lua, "expected at most 8 tables with extent, hole and holeV");
				}

				int entry = lua->Top();
				double extent = 0.0;
				double hole = 0.0;
				double holeV = 0.0;

				if (!ReadField(lua, entry, "extent", 1.0, 1.0e6, extent) || !ReadField(lua, entry, "hole", 0.0, extent, hole))
				{
					lua->Pop();
					return rcx::lua::PushFailure(lua, "extent 1-1000000 and hole 0-extent must be numbers");
				}

				holeV = hole;
				lua->GetField(entry, "holeV");
				bool hasV = !lua->IsType(-1, Type::Nil);
				lua->Pop();

				if (hasV && !ReadField(lua, entry, "holeV", 0.0, extent, holeV))
				{
					lua->Pop();
					return rcx::lua::PushFailure(lua, "holeV must be a number from 0 to extent");
				}

				lua->Pop();
				wanted[count++] = Hole{static_cast<float>(extent), static_cast<float>(hole), static_cast<float>(holeV)};
			}

			if (count == 0)
			{
				ClearHoles();
				active.store(false);
				lua->PushBool(true);
				return 1;
			}

			std::string reason;

			if (rcx::IsFeatureOff(lua, kFeature, reason) || !Install(reason))
			{
				ClearHoles();
				active.store(false);
				return rcx::lua::PushFailure(lua, reason);
			}

			AcquireSRWLockExclusive(&holesLock);

			for (int i = 0; i < count; ++i)
			{
				holes[i] = wanted[i];
			}

			holeCount = count;
			ReleaseSRWLockExclusive(&holesLock);

			active.store(true);
			lua->PushBool(true);
			return 1;
		}

		/*
			rcx.shadow.GetLampHoles(reset): whether the hooks are in and leaving models out, the holes set, and the
			counts since the last reset (reset = true clears them after reading): receivers seen, those that weren't
			flashlights, perspective, not centered, orthographic lamps with no hole, bad bounds; and per lamp seen (by its
			half-extent): models left out by type (studio, props, brushes), kept, left out outside a projection (moved),
			projections, and its last projection's left out and kept, which is what it leaves out now.
		*/
		RCX_FUNCTION(GetLampHolesLua)
		{
			lua->CreateTable();
			lua->PushBool(installed);
			lua->SetField(-2, "installed");
			lua->PushBool(active.load());
			lua->SetField(-2, "active");
			SetNumber(lua, "calls", static_cast<double>(calls.load()));
			SetNumber(lua, "notFlashlight", static_cast<double>(notFlashlight.load()));
			SetNumber(lua, "perspective", static_cast<double>(perspective.load()));
			SetNumber(lua, "notCentered", static_cast<double>(notCentered.load()));
			SetNumber(lua, "unmatched", static_cast<double>(unmatched.load()));
			SetNumber(lua, "badBounds", static_cast<double>(badBounds.load()));

			lua->CreateTable();
			AcquireSRWLockShared(&holesLock);

			for (int i = 0; i < holeCount; ++i)
			{
				lua->PushNumber(i + 1);
				lua->CreateTable();
				SetNumber(lua, "extent", holes[i].extent);
				SetNumber(lua, "hole", holes[i].holeU);
				SetNumber(lua, "holeV", holes[i].holeV);
				lua->SetTable(-3);
			}

			ReleaseSRWLockShared(&holesLock);
			lua->SetField(-2, "holes");

			lua->CreateTable();
			int row = 0;

			for (const LampStats& stats : lamps)
			{
				if (!stats.used.load())
				{
					continue;
				}

				lua->PushNumber(++row);
				lua->CreateTable();
				SetNumber(lua, "extent", stats.extent.load());
				SetNumber(lua, "skippedBrushes", static_cast<double>(stats.skipped[0].load()));
				SetNumber(lua, "skippedProps", static_cast<double>(stats.skipped[1].load()));
				SetNumber(lua, "skippedStudio", static_cast<double>(stats.skipped[2].load()));
				SetNumber(lua, "skipped", static_cast<double>(stats.skipped[0].load() + stats.skipped[1].load() + stats.skipped[2].load()));
				SetNumber(lua, "kept", static_cast<double>(stats.kept.load()));
				SetNumber(lua, "moved", static_cast<double>(stats.moved.load()));
				SetNumber(lua, "projections", static_cast<double>(stats.projections.load()));
				SetNumber(lua, "lastSkipped", static_cast<double>(stats.lastSkipped.load()));
				SetNumber(lua, "lastKept", static_cast<double>(stats.lastKept.load()));
				lua->SetTable(-3);
			}

			lua->SetField(-2, "lamps");

			if (!installFailure.empty())
			{
				lua->PushString(installFailure.c_str());
				lua->SetField(-2, "failure");
			}

			if (lua->IsType(1, Type::Bool) && lua->GetBool(1))
			{
				ResetStats();
			}

			return 1;
		}
	}

	void RegisterFeature()
	{
		rcx::engine::RegisterEngineFeature(kFeature, {"client.dll", "engine.dll"});
	}

	void AddFunctions(ILuaBase* lua)
	{
		lua->PushCFunction(SetLampHolesLua);
		lua->SetField(-2, "SetLampHoles");
		lua->PushCFunction(GetLampHolesLua);
		lua->SetField(-2, "GetLampHoles");
	}

	void OnLuaClose()
	{
		active.store(false);
		ClearHoles();
	}
}
