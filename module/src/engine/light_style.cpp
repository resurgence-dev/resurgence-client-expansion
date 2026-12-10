#include "engine/light_style.h"

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>

#include "core/core.h"
#include "core/lua_util.h"
#include "engine/engine_guard.h"

using namespace GarrysMod::Lua;

namespace rcx
{
	bool IsFeatureOff(ILuaBase* lua, const char* feature, std::string& reason);
}

namespace rcx::light
{
	namespace
	{
		constexpr const char* kFeature = "light_style";
		constexpr int kStyles = 128;
		constexpr size_t kMaxValue = 63;

		// The crash latch is dropped once a held style has lasted this long without a crash.
		constexpr double kDisarmAfterSeconds = 30.0;

		/*
			engine.dll, for the builds kClearances clears light_style on (the 64-bit default branch of 2026-12-03).
			The client's string table container (VEngineClientStringTable001) and its FindTable (slot 3);
			CNetworkStringTable's vtable with GetString (slot 9), SetStringUserData (slot 10), GetStringUserData
			(slot 11) and SetStringChangedCallback (slot 13), which stores the callback at + 0x38 and its object at
			+ 0x40; SetStringUserData (which the server's updates use for an entry the table has) and AddString's
			change step both calling that callback, after the new data is stored, when the data changed; and the
			client state finding its lightstyles table with no callback (the engine reads the table each frame).
		*/
		struct Layout
		{
			uint32_t containerVtable;
			int findTableSlot;
			uint32_t findTable;
			uint32_t tableVtable;
			int numStringsSlot;
			uint32_t numStrings;
			int getStringSlot;
			uint32_t getString;
			int setUserDataSlot;
			uint32_t setUserData;
			int getUserDataSlot;
			uint32_t getUserData;
			int setCallbackSlot;
			uint32_t setCallback;
			uint32_t callbackTest;
			uint32_t callbackObjectRead;
			uint32_t callbackCall;
			uint32_t addCallbackTest;
			uint32_t addCallbackObjectRead;
			uint32_t addCallbackCall;
			uint32_t parseSetUserData;
		};

		constexpr Layout kLayout = {0x3ece90, 3, 0x206ea0, 0x3ece08, 3, 0x2071d0, 9, 0x2071e0, 10, 0x209050, 11, 0x207240, 13, 0x209040, 0x2090c9, 0x2090f2, 0x209104,
			0x2066df, 0x206712, 0x206724, 0x208162};

		constexpr unsigned char kSetCallbackCode[] = {0x4c, 0x89, 0x41, 0x38, 0x48, 0x89, 0x51, 0x40, 0xc3};
		constexpr unsigned char kCallbackTestCode[] = {0x48, 0x83, 0x7f, 0x38, 0x00};
		constexpr unsigned char kCallbackObjectReadCode[] = {0x48, 0x8b, 0x4f, 0x40};
		constexpr unsigned char kCallbackCallCode[] = {0xff, 0x57, 0x38};
		constexpr unsigned char kAddCallbackTestCode[] = {0x48, 0x83, 0x79, 0x38, 0x00};
		constexpr unsigned char kParseSetUserDataCode[] = {0xff, 0x50, 0x50};

		constexpr size_t kTableCallback = 0x38;
		constexpr size_t kTableCallbackObject = 0x40;

		using CreateInterfaceFunction = void* (*)(const char* name, int* code);
		using FindTableFunction = void* (*)(void* container, const char* name);
		using NumStringsFunction = int (*)(void* table);
		using GetStringFunction = const char* (*)(void* table, int index);
		using SetUserDataFunction = void (*)(void* table, int index, int length, const void* data);
		using GetUserDataFunction = const void* (*)(void* table, int index, int* length);
		using SetCallbackFunction = void (*)(void* table, void* object, void* callback);
		using ChangedFunction = void (*)(void* object, void* table, int index, const char* string, const void* data);

		struct Held
		{
			bool held = false;
			std::string value;
			std::string server;
		};

		bool resolved = false;
		std::string resolveFailure;
		void* clientContainer = nullptr;
		void* serverContainer = nullptr;
		FindTableFunction findTable = nullptr;
		NumStringsFunction numStrings = nullptr;
		GetStringFunction getString = nullptr;
		SetUserDataFunction setUserData = nullptr;
		GetUserDataFunction getUserData = nullptr;
		SetCallbackFunction setCallback = nullptr;
		uintptr_t engineBase = 0;

		// The table the callback is on, and the callback the table had before (none on the builds cleared), which it
		// hands every change to. Main thread only.
		void* table = nullptr;
		ChangedFunction originalCallback = nullptr;
		void* originalObject = nullptr;
		Held held[kStyles];
		int heldCount = 0;
		bool writing = false;

		uint64_t substituted = 0;
		uint64_t resets = 0;
		std::string lastReset;
		double lastSwitchMs = 0.0;
		bool armed = false;
		std::chrono::steady_clock::time_point armedAt;

		uintptr_t Base(const wchar_t* name)
		{
			return reinterpret_cast<uintptr_t>(GetModuleHandleW(name));
		}

		bool CodeIs(uintptr_t address, const unsigned char* code, size_t size)
		{
			return std::memcmp(reinterpret_cast<const void*>(address), code, size) == 0;
		}

		void* Slot(void* object, int slot)
		{
			return (*reinterpret_cast<void***>(object))[slot];
		}

		// The table's change callback, run after the table stored new data for an entry. A server update to a held
		// entry is noted and the held value written straight back, so the engine, which reads the table, keeps it.
		void Changed(void* /*object*/, void* changedTable, int index, const char* string, const void* data)
		{
			if (changedTable == table && !writing && index >= 0 && index < kStyles && held[index].held)
			{
				Held& entry = held[index];
				entry.server = data != nullptr ? std::string(static_cast<const char*>(data), strnlen(static_cast<const char*>(data), kMaxValue)) : std::string();

				if (entry.server != entry.value)
				{
					++substituted;
					writing = true;
					setUserData(changedTable, index, static_cast<int>(entry.value.size() + 1), entry.value.c_str());
					writing = false;
				}

				data = entry.value.c_str();
			}

			if (originalCallback != nullptr)
			{
				originalCallback(originalObject, changedTable, index, string, data);
			}
		}

		bool Resolve(std::string& reason)
		{
			if (resolved)
			{
				return true;
			}

			if (!resolveFailure.empty())
			{
				reason = resolveFailure;
				return false;
			}

			uintptr_t engine = Base(L"engine.dll");

			if (engine == 0)
			{
				reason = "engine.dll not loaded";
				return false;
			}

			auto createInterface = reinterpret_cast<CreateInterfaceFunction>(reinterpret_cast<void*>(GetProcAddress(reinterpret_cast<HMODULE>(engine), "CreateInterface")));
			void* client = createInterface != nullptr ? createInterface("VEngineClientStringTable001", nullptr) : nullptr;
			void* server = createInterface != nullptr ? createInterface("VEngineServerStringTable001", nullptr) : nullptr;

			if (client == nullptr || *reinterpret_cast<void**>(client) != reinterpret_cast<void*>(engine + kLayout.containerVtable) ||
				reinterpret_cast<uintptr_t>(Slot(client, kLayout.findTableSlot)) != engine + kLayout.findTable)
			{
				resolveFailure = reason = "layout check failed: the client's string table container";
				return false;
			}

			if (!CodeIs(engine + kLayout.setCallback, kSetCallbackCode, sizeof(kSetCallbackCode)) ||
				!CodeIs(engine + kLayout.callbackTest, kCallbackTestCode, sizeof(kCallbackTestCode)) ||
				!CodeIs(engine + kLayout.callbackObjectRead, kCallbackObjectReadCode, sizeof(kCallbackObjectReadCode)) ||
				!CodeIs(engine + kLayout.callbackCall, kCallbackCallCode, sizeof(kCallbackCallCode)) ||
				!CodeIs(engine + kLayout.addCallbackTest, kAddCallbackTestCode, sizeof(kAddCallbackTestCode)) ||
				!CodeIs(engine + kLayout.addCallbackObjectRead, kCallbackObjectReadCode, sizeof(kCallbackObjectReadCode)) ||
				!CodeIs(engine + kLayout.addCallbackCall, kCallbackCallCode, sizeof(kCallbackCallCode)) ||
				!CodeIs(engine + kLayout.parseSetUserData, kParseSetUserDataCode, sizeof(kParseSetUserDataCode)))
			{
				resolveFailure = reason = "layout check failed: CNetworkStringTable's change callback";
				return false;
			}

			auto* tableVtable = reinterpret_cast<void**>(engine + kLayout.tableVtable);

			if (reinterpret_cast<uintptr_t>(tableVtable[kLayout.numStringsSlot]) != engine + kLayout.numStrings ||
				reinterpret_cast<uintptr_t>(tableVtable[kLayout.getStringSlot]) != engine + kLayout.getString ||
				reinterpret_cast<uintptr_t>(tableVtable[kLayout.setUserDataSlot]) != engine + kLayout.setUserData ||
				reinterpret_cast<uintptr_t>(tableVtable[kLayout.getUserDataSlot]) != engine + kLayout.getUserData ||
				reinterpret_cast<uintptr_t>(tableVtable[kLayout.setCallbackSlot]) != engine + kLayout.setCallback)
			{
				resolveFailure = reason = "layout check failed: CNetworkStringTable's vtable";
				return false;
			}

			engineBase = engine;
			clientContainer = client;
			serverContainer = server;
			findTable = reinterpret_cast<FindTableFunction>(Slot(client, kLayout.findTableSlot));
			numStrings = reinterpret_cast<NumStringsFunction>(tableVtable[kLayout.numStringsSlot]);
			getString = reinterpret_cast<GetStringFunction>(tableVtable[kLayout.getStringSlot]);
			setUserData = reinterpret_cast<SetUserDataFunction>(tableVtable[kLayout.setUserDataSlot]);
			getUserData = reinterpret_cast<GetUserDataFunction>(tableVtable[kLayout.getUserDataSlot]);
			setCallback = reinterpret_cast<SetCallbackFunction>(tableVtable[kLayout.setCallbackSlot]);
			resolved = true;
			return true;
		}

		// Forgets what was held, without touching the old table (the engine has made a new one, or is making it).
		void Drop(const char* why)
		{
			if (heldCount > 0)
			{
				++resets;
				lastReset = why;
			}

			table = nullptr;
			originalCallback = nullptr;
			originalObject = nullptr;
			heldCount = 0;

			for (Held& entry : held)
			{
				entry = Held{};
			}
		}

		// The client's lightstyles table, checked, with what was held dropped when the table isn't the one the
		// wrapper went on; nullptr and a reason when there is none to write.
		void* CurrentTable(std::string& reason)
		{
			void* current = findTable(clientContainer, "lightstyles");

			if (current == nullptr)
			{
				Drop("the lightstyles table went away (disconnected)");
				reason = "no lightstyles table (not in a game)";
				return nullptr;
			}

			if (*reinterpret_cast<void**>(current) != reinterpret_cast<void*>(engineBase + kLayout.tableVtable))
			{
				reason = "layout check failed: the lightstyles table";
				return nullptr;
			}

			if (serverContainer != nullptr && findTable(serverContainer, "lightstyles") == current)
			{
				reason = "the client shares the local server's lightstyles table";
				return nullptr;
			}

			unsigned char* raw = static_cast<unsigned char*>(current);

			if (table != nullptr && (current != table || *reinterpret_cast<void**>(raw + kTableCallback) != reinterpret_cast<void*>(&Changed)))
			{
				Drop("the lightstyles table was made again (a new level or connection)");
			}

			return current;
		}

		bool ValidValue(const std::string& value)
		{
			if (value.empty() || value.size() > kMaxValue)
			{
				return false;
			}

			for (char c : value)
			{
				if (c < 'a' || c > 'z')
				{
					return false;
				}
			}

			return true;
		}

		std::string ReadEntry(void* current, int index)
		{
			int length = 0;
			const void* data = getUserData(current, index, &length);

			if (data == nullptr || length <= 0)
			{
				return std::string();
			}

			return std::string(static_cast<const char*>(data), strnlen(static_cast<const char*>(data), static_cast<size_t>(length)));
		}

		// Writes the entry into the client's table, which the engine reads each frame.
		void Write(void* current, int index, const std::string& value)
		{
			auto started = std::chrono::steady_clock::now();
			writing = true;
			setUserData(current, index, static_cast<int>(value.size() + 1), value.c_str());
			writing = false;
			lastSwitchMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		}

		void CheckDisarm()
		{
			if (armed && std::chrono::duration<double>(std::chrono::steady_clock::now() - armedAt).count() >= kDisarmAfterSeconds)
			{
				armed = false;
				rcx::engine::Disarm(kFeature);
			}
		}

		bool ReadIndex(ILuaBase* lua, int& index)
		{
			double value = 0.0;

			if (!rcx::lua::ReadNumber(lua, 1, 0.0, kStyles - 1, value))
			{
				return false;
			}

			index = static_cast<int>(value);
			return true;
		}

		// rcx.light.SetStyle(index, value): this client's light style `index` (0-127) set to `value` (1-63 letters a-z)
		// and held against the server's updates until ClearStyle or a new level. true, or false and a reason.
		RCX_FUNCTION(SetStyleLua)
		{
			int index = 0;

			if (!ReadIndex(lua, index) || !lua->IsType(2, Type::String))
			{
				return rcx::lua::PushFailure(lua, "expected a style index 0-127 and a value");
			}

			std::string value = lua->GetString(2);

			if (!ValidValue(value))
			{
				return rcx::lua::PushFailure(lua, "a style value is 1-63 letters a-z");
			}

			std::string reason;

			if (rcx::IsFeatureOff(lua, kFeature, reason) || !Resolve(reason))
			{
				return rcx::lua::PushFailure(lua, reason);
			}

			void* current = CurrentTable(reason);

			if (current == nullptr)
			{
				return rcx::lua::PushFailure(lua, reason);
			}

			if (table == nullptr)
			{
				if (!rcx::core::PinModule())
				{
					return rcx::lua::PushFailure(lua, "couldn't pin the module");
				}

				unsigned char* raw = static_cast<unsigned char*>(current);

				if (!armed)
				{
					rcx::engine::Arm(kFeature);
					armed = true;
					armedAt = std::chrono::steady_clock::now();
				}

				originalCallback = reinterpret_cast<ChangedFunction>(*reinterpret_cast<void**>(raw + kTableCallback));
				originalObject = *reinterpret_cast<void**>(raw + kTableCallbackObject);
				table = current;
				setCallback(current, nullptr, reinterpret_cast<void*>(&Changed));
			}

			if (index >= numStrings(current))
			{
				return rcx::lua::PushFailure(lua, "the lightstyles table has no entry " + std::to_string(index));
			}

			Held& entry = held[index];

			if (!entry.held)
			{
				entry.server = ReadEntry(current, index);
				entry.held = true;
				++heldCount;
			}

			entry.value = value;
			Write(current, index, value);
			CheckDisarm();
			lua->PushBool(true);
			return 1;
		}

		// rcx.light.ClearStyle(index): stops holding the style and puts back the server's latest value; with nothing
		// left held, the engine's own callback goes back on the table. true, or false and a reason.
		RCX_FUNCTION(ClearStyleLua)
		{
			int index = 0;

			if (!ReadIndex(lua, index))
			{
				return rcx::lua::PushFailure(lua, "expected a style index 0-127");
			}

			if (!resolved || !held[index].held)
			{
				lua->PushBool(true);
				return 1;
			}

			std::string reason;
			void* current = CurrentTable(reason);

			if (current == nullptr || !held[index].held)
			{
				lua->PushBool(true);
				return 1;
			}

			std::string server = held[index].server.empty() ? "m" : held[index].server;
			held[index] = Held{};
			--heldCount;
			Write(current, index, server);

			if (heldCount == 0)
			{
				setCallback(current, originalObject, reinterpret_cast<void*>(originalCallback));
				table = nullptr;
				originalCallback = nullptr;
				originalObject = nullptr;
			}

			lua->PushBool(true);
			return 1;
		}

		// rcx.light.GetStyles(): `held` ({[index] = {value, server}}), `substituted` (server updates of a held style
		// replaced by the held value), `resets` and `lastReset` (held styles dropped by a new table), `lastSwitchMs`
		// (the last write), `failure`, and `current` ({[index] = value} of every
		// style the client's table holds now, while in a game).
		RCX_FUNCTION(GetStylesLua)
		{
			lua->CreateTable();
			std::string reason;
			void* current = nullptr;

			if (resolved)
			{
				current = CurrentTable(reason);
				CheckDisarm();
			}

			lua->CreateTable();

			for (int index = 0; index < kStyles; ++index)
			{
				if (!held[index].held)
				{
					continue;
				}

				lua->PushNumber(index);
				lua->CreateTable();
				lua->PushString(held[index].value.c_str());
				lua->SetField(-2, "value");
				lua->PushString(held[index].server.c_str());
				lua->SetField(-2, "server");
				lua->SetTable(-3);
			}

			lua->SetField(-2, "held");

			if (current != nullptr)
			{
				lua->CreateTable();

				int count = numStrings(current);

				for (int index = 0; index < kStyles && index < count; ++index)
				{
					std::string value = ReadEntry(current, index);

					if (value.empty())
					{
						continue;
					}

					lua->PushNumber(index);
					lua->PushString(value.c_str());
					lua->SetTable(-3);
				}

				lua->SetField(-2, "current");
			}

			lua->PushNumber(static_cast<double>(substituted));
			lua->SetField(-2, "substituted");
			lua->PushNumber(static_cast<double>(resets));
			lua->SetField(-2, "resets");
			lua->PushString(lastReset.c_str());
			lua->SetField(-2, "lastReset");
			lua->PushNumber(lastSwitchMs);
			lua->SetField(-2, "lastSwitchMs");

			std::string why = !resolveFailure.empty() ? resolveFailure : reason;

			if (!why.empty())
			{
				lua->PushString(why.c_str());
				lua->SetField(-2, "failure");
			}

			return 1;
		}
	}

	void RegisterFeature()
	{
		rcx::engine::RegisterEngineFeature(kFeature, {"engine.dll"});
	}

	void PushTable(ILuaBase* lua)
	{
		lua->CreateTable();
		lua->PushCFunction(SetStyleLua);
		lua->SetField(-2, "SetStyle");
		lua->PushCFunction(ClearStyleLua);
		lua->SetField(-2, "ClearStyle");
		lua->PushCFunction(GetStylesLua);
		lua->SetField(-2, "GetStyles");
	}

	void OnLuaClose()
	{
	}
}
