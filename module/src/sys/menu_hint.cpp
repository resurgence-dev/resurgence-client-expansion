#include "sys/menu_hint.h"

#include <windows.h>

using namespace GarrysMod::Lua;

/*
	The menu state can run any console command and connect to servers, so this is the module's only way into it
	and it takes nothing from the caller: the hook's event and name are fixed here, and no code or string from
	client Lua ever reaches the menu state. Never add a general "run this in the menu" call: any server could then
	run code with the menu's powers on a player's machine.
*/
namespace rcx::sys
{
	namespace
	{
		// GarrysMod::Lua::State, as lua_shared.dll numbers its states.
		constexpr unsigned char kClientState = 0;
		constexpr unsigned char kMenuState = 2;

		// ILuaShared (LUASHARED003): slot 0 is the destructor, then Init, Shutdown, DumpStats,
		// CreateLuaInterface, CloseLuaInterface and GetLuaInterface.
		constexpr int kGetLuaInterfaceSlot = 6;

		using CreateInterfaceFunction = void* (*)(const char* name, int* returnCode);
		using GetLuaInterfaceFunction = ILuaBase* (*)(void* self, unsigned char state);

		constexpr const char* kEvent = "OnPauseMenuBlockedTooManyTimes";
		constexpr const char* kName = "TellAboutShiftEsc";

		// hook.GetTable()[kEvent][kName] in the menu state; the stack is left as it was.
		bool IsHookPresent(ILuaBase* menu)
		{
			int top = menu->Top();
			menu->PushSpecial(SPECIAL_GLOB);
			menu->GetField(-1, "hook");
			bool present = false;

			if (menu->IsType(-1, Type::Table))
			{
				menu->GetField(-1, "GetTable");

				if (menu->IsType(-1, Type::Function) && menu->PCall(0, 1, 0) == 0 && menu->IsType(-1, Type::Table))
				{
					menu->GetField(-1, kEvent);

					if (menu->IsType(-1, Type::Table))
					{
						menu->GetField(-1, kName);
						present = !menu->IsType(-1, Type::Nil);
					}
				}
			}

			menu->Pop(menu->Top() - top);
			return present;
		}

		void* LuaShared()
		{
			HMODULE module = GetModuleHandleW(L"lua_shared.dll");

			if (module == nullptr)
			{
				return nullptr;
			}

			auto createInterface = reinterpret_cast<CreateInterfaceFunction>(reinterpret_cast<void*>(GetProcAddress(module, "CreateInterface")));

			if (createInterface == nullptr)
			{
				return nullptr;
			}

			return createInterface("LUASHARED003", nullptr);
		}
	}

	bool HideMenuBlockedHint(ILuaBase* client, const char*& reason)
	{
		void* shared = LuaShared();

		if (shared == nullptr)
		{
			reason = "lua_shared.dll has no LUASHARED003 interface";
			return false;
		}

		void** table = *static_cast<void***>(shared);

		if (table == nullptr || table[kGetLuaInterfaceSlot] == nullptr)
		{
			reason = "LUASHARED003 has no GetLuaInterface";
			return false;
		}

		auto getLuaInterface = reinterpret_cast<GetLuaInterfaceFunction>(table[kGetLuaInterfaceSlot]);

		// The slot must give back the very client state calling us before it is trusted with the menu's.
		if (getLuaInterface(shared, kClientState) != client)
		{
			reason = "GetLuaInterface(CLIENT) isn't the calling state, so the interface layout is unknown";
			return false;
		}

		ILuaBase* menu = getLuaInterface(shared, kMenuState);

		if (menu == nullptr)
		{
			reason = "there is no menu state";
			return false;
		}

		int top = menu->Top();
		menu->PushSpecial(SPECIAL_GLOB);
		menu->GetField(-1, "hook");

		if (!menu->IsType(-1, Type::Table))
		{
			menu->Pop(menu->Top() - top);
			reason = "the menu state has no hook library";
			return false;
		}

		menu->GetField(-1, "Remove");

		if (!menu->IsType(-1, Type::Function))
		{
			menu->Pop(menu->Top() - top);
			reason = "the menu state has no hook.Remove";
			return false;
		}

		menu->PushString(kEvent);
		menu->PushString(kName);
		bool removed = menu->PCall(2, 0, 0) == 0;
		menu->Pop(menu->Top() - top);

		if (!removed)
		{
			reason = "hook.Remove failed in the menu state";
			return false;
		}

		if (IsHookPresent(menu))
		{
			reason = "the hook is still in hook.GetTable() after hook.Remove";
			return false;
		}

		return true;
	}
}
