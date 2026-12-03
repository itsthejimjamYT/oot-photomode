// While photomode's camera is up, the game must not react to the keyboard or mouse (a key that opens the inventory,
// a click that fires the gun, the mouse that turns the player). Swallowing the window's messages isn't enough: games
// read raw input on other windows or threads, poll GetAsyncKeyState, or use DirectInput. So input is blanked where
// every game has to fetch it:
//   - user32 GetAsyncKeyState / GetKeyState / GetKeyboardState  (callers inside photomode or its adapter see the truth)
//   - user32 GetRawInputData / GetRawInputBuffer                (mouse and keyboard)
//   - DirectInput 8 mouse and keyboard                          (DInputHook.cpp)
//   - the game window's key messages                            (Photomode::WndProc asks KeyBlocked)
// Photomode's own hotkeys are hidden from the game at all times (F10 must not also open a mod's console).
#include "InputBlock.h"

#include "DInputHook.h"
#include "EmuAdapter.h"
#include "Log.h"

#include <Windows.h>
#include <MinHook.h>
#include <Psapi.h>
#include <intrin.h>

#include <atomic>

#ifndef QWORD
using QWORD = unsigned __int64;  // NEXTRAWINPUTBLOCK needs it
#endif

namespace pm::inputblock
{
	namespace
	{
		std::atomic<bool> g_blocked{ false }, g_buttons{ false }, g_hooked{ false };
		std::atomic<int>  g_keyMode{ 0 };
		IsOurKeyFn        g_isOurs = nullptr;
		thread_local int  t_ours = 0;

		struct Range
		{
			std::uintptr_t lo = 0, hi = 0;
		};
		Range g_allowed[4]{};  // pm_core itself and the adapter module: their key reads are real

		bool Allowed(void* ret)
		{
			const auto a = reinterpret_cast<std::uintptr_t>(ret);
			for (const auto& r : g_allowed)
				if (a >= r.lo && a < r.hi) return true;
			return t_ours > 0;
		}

		bool Movement(unsigned vk)
		{
			switch (vk) {
			case 'W': case 'A': case 'S': case 'D': case VK_SPACE: case 'Q': case 'E': case 'Z': case 'C': case 'X':
			case VK_MENU: case VK_LMENU: case VK_RMENU:
			case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN:
			case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
				return true;
			default:
				return false;
			}
		}

		using AsyncFn = SHORT(WINAPI*)(int);
		using KbStateFn = BOOL(WINAPI*)(PBYTE);
		using GetDataFn = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
		using GetBufferFn = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
		AsyncFn     oAsync = nullptr, oKeyState = nullptr;
		KbStateFn   oKbState = nullptr;
		GetDataFn   oData = nullptr;
		GetBufferFn oBuffer = nullptr;

		SHORT WINAPI HkAsync(int vk)
		{
			if (!Allowed(_ReturnAddress()) && KeyBlocked(static_cast<unsigned>(vk))) return 0;
			return oAsync(vk);
		}
		SHORT WINAPI HkKeyState(int vk)
		{
			if (!Allowed(_ReturnAddress()) && KeyBlocked(static_cast<unsigned>(vk))) return 0;
			return oKeyState(vk);
		}
		BOOL WINAPI HkKbState(PBYTE s)
		{
			const BOOL r = oKbState(s);
			if (r && s && !Allowed(_ReturnAddress()))
				for (unsigned vk = 1; vk < 256; ++vk)
					if ((s[vk] & 0x80) && KeyBlocked(vk)) s[vk] &= 0x01;  // keep the toggle bit
			return r;
		}

		void Blank(RAWINPUT* ri)
		{
			if (ri->header.dwType == RIM_TYPEMOUSE) {
				if (!g_buttons.load(std::memory_order_relaxed)) return;
				if (g_blocked.load(std::memory_order_relaxed)) {
					ri->data.mouse.lLastX = 0;
					ri->data.mouse.lLastY = 0;
				}
				ri->data.mouse.usButtonFlags = 0;
				ri->data.mouse.usButtonData = 0;
				ri->data.mouse.ulRawButtons = 0;
			} else if (ri->header.dwType == RIM_TYPEKEYBOARD) {
				auto& k = ri->data.keyboard;
				if (!(k.Flags & RI_KEY_BREAK) && KeyBlocked(k.VKey)) {  // (key-ups pass: nothing stays stuck down)
					k.VKey = 0xFF;  // "no key"
					k.MakeCode = 0;
					k.Message = WM_NULL;
				}
			}
		}

		UINT WINAPI HkData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT hdr)
		{
			const UINT r = oData(h, cmd, data, size, hdr);
			if (!t_ours && cmd == RID_INPUT && data && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER) && !Allowed(_ReturnAddress()))
				Blank(static_cast<RAWINPUT*>(data));
			return r;
		}
		UINT WINAPI HkBuffer(PRAWINPUT data, PUINT size, UINT hdr)
		{
			const UINT n = oBuffer(data, size, hdr);
			if (!t_ours && data && n != static_cast<UINT>(-1) && !Allowed(_ReturnAddress())) {
				RAWINPUT* ri = data;
				for (UINT i = 0; i < n; ++i) {
					Blank(ri);
					ri = NEXTRAWINPUTBLOCK(ri);
				}
			}
			return n;
		}

		bool HookOne(HMODULE m, const char* name, void* detour, void** orig)
		{
			void* t = m ? reinterpret_cast<void*>(GetProcAddress(m, name)) : nullptr;
			return t && MH_CreateHook(t, detour, orig) == MH_OK && MH_EnableHook(t) == MH_OK;
		}

		void Hook()
		{
			if (g_hooked.exchange(true)) return;
			AllowModule(nullptr);  // pm_core itself
			HMODULE u = GetModuleHandleW(L"user32.dll");
			const bool a = HookOne(u, "GetAsyncKeyState", reinterpret_cast<void*>(&HkAsync), reinterpret_cast<void**>(&oAsync));
			const bool k = HookOne(u, "GetKeyState", reinterpret_cast<void*>(&HkKeyState), reinterpret_cast<void**>(&oKeyState));
			const bool s = HookOne(u, "GetKeyboardState", reinterpret_cast<void*>(&HkKbState), reinterpret_cast<void**>(&oKbState));
			const bool d = HookOne(u, "GetRawInputData", reinterpret_cast<void*>(&HkData), reinterpret_cast<void**>(&oData));
			const bool b = HookOne(u, "GetRawInputBuffer", reinterpret_cast<void*>(&HkBuffer), reinterpret_cast<void**>(&oBuffer));
			log::Info("input block: key state hooks {}/{}/{}, raw input hooks {}/{}", a ? "ok" : "failed", k ? "ok" : "failed", s ? "ok" : "failed", d ? "ok" : "failed",
				b ? "ok" : "failed");
			if (GetModuleHandleW(L"dinput8.dll")) dinput::Install();  // the game uses DirectInput: its devices too
		}
	}

	void AllowModule(void* module)
	{
		HMODULE m = static_cast<HMODULE>(module);
		if (!m) GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&AllowModule), &m);
		MODULEINFO mi{};
		if (!m || !GetModuleInformation(GetCurrentProcess(), m, &mi, sizeof(mi))) return;
		const auto lo = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
		for (auto& r : g_allowed) {
			if (r.lo == lo) return;
			if (!r.lo) {
				r.hi = lo + mi.SizeOfImage;
				r.lo = lo;
				return;
			}
		}
	}

	void Install(IsOurKeyFn isOurs)
	{
		if (isOurs) g_isOurs = isOurs;
		Hook();
	}

	void Set(bool motion, bool buttons)
	{
		buttons |= motion;
		if (buttons && !g_hooked) Hook();
		g_blocked.store(motion, std::memory_order_relaxed);
		g_buttons.store(buttons, std::memory_order_relaxed);
	}
	void SetKeys(int mode) { g_keyMode.store(mode, std::memory_order_relaxed); }

	namespace
	{
		std::atomic<MouseSink> g_sink{ nullptr };
	}
	void SetMouseSink(MouseSink s) { g_sink = s; }
	void PushMouse(int what, float wheel)
	{
		if (auto s = g_sink.load()) s(what, wheel);
	}

	bool ButtonsBlocked() { return g_buttons.load(std::memory_order_relaxed); }
	bool Blocked() { return g_blocked.load(std::memory_order_relaxed); }

	bool KeyBlocked(unsigned vk)
	{
		if (vk == 0 || vk > 255 || emu::Injecting()) return false;
		if (vk <= VK_XBUTTON2 && vk != VK_CANCEL) return g_buttons.load(std::memory_order_relaxed);  // mouse buttons
		const int mode = g_keyMode.load(std::memory_order_relaxed);
		if (mode >= 2) return true;
		if (mode == 1 && !Movement(vk)) return true;
		return g_isOurs && g_isOurs(vk);  // photomode's own live hotkeys, always
	}

	Ours::Ours() { ++t_ours; }
	Ours::~Ours() { --t_ours; }
}
