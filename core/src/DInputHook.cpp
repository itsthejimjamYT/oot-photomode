#include "DInputHook.h"

#include "InputBlock.h"
#include "Log.h"

#include <atomic>
#include <cstring>
#include "UniversalCamera.h"

#define DIRECTINPUT_VERSION 0x0800
#include <Windows.h>
#include <dinput.h>
#include <MinHook.h>

#pragma comment(lib, "dxguid.lib")  // GUID_SysMouse, IID_IDirectInput8W/A

#include <map>
#include <mutex>

namespace pm::dinput
{
	namespace
	{
		using GetStateFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPVOID);
		using GetDataFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
		GetStateFn oStateW = nullptr, oStateA = nullptr;
		GetDataFn  oDataW = nullptr, oDataA = nullptr;
		std::mutex g_lock;
		enum Kind { Other = 0, Mouse = 1, Keyboard = 2 };
		std::map<void*, Kind> g_kind;  // device -> what it is

		// (the A and W interfaces share these functions and GetCapabilities' struct)
		Kind KindOf(void* dev)
		{
			{
				std::scoped_lock l(g_lock);
				if (auto it = g_kind.find(dev); it != g_kind.end()) return it->second;
			}
			DWORD     type = 0;
			DIDEVCAPS caps{ sizeof(caps) };
			if (SUCCEEDED(static_cast<IDirectInputDevice8W*>(dev)->GetCapabilities(&caps))) type = caps.dwDevType;
			const Kind k = (type & 0xFF) == DI8DEVTYPE_MOUSE ? Mouse : (type & 0xFF) == DI8DEVTYPE_KEYBOARD ? Keyboard : Other;
			log::Info("dinput: the game reads a device (type 0x{:X}{})", type, k == Mouse ? ", the mouse" : k == Keyboard ? ", the keyboard" : "");
			std::scoped_lock l(g_lock);
			g_kind[dev] = k;
			return k;
		}

		// a DirectInput key (scan code; 0x80+ = extended) -> its virtual key, for the camera's key blocking
		unsigned VkOfDik(unsigned dik)
		{
			static unsigned table[256]{};
			static std::once_flag once;
			std::call_once(once, [] {
				for (unsigned d = 1; d < 256; ++d) table[d] = MapVirtualKeyW(d < 0x80 ? d : (0xE000 | (d & 0x7F)), MAPVK_VSC_TO_VK_EX);
			});
			return table[dik & 0xFF];
		}

		// photomode gets the clicks and the wheel of a DirectInput mouse (the window may never see them)
		BYTE g_lastButtons[3]{};
		void ButtonsFromState(const DIMOUSESTATE* s)
		{
			for (int b = 0; b < 3; ++b) {
				const bool down = (s->rgbButtons[b] & 0x80) != 0;
				if (down && !(g_lastButtons[b] & 0x80)) inputblock::PushMouse(b, 0.0F);
				g_lastButtons[b] = s->rgbButtons[b];
			}
			if (s->lZ) inputblock::PushMouse(3, static_cast<float>(s->lZ) / WHEEL_DELTA);
		}

		void FromState(DWORD cb, LPVOID data)
		{
			if (!data || (cb != sizeof(DIMOUSESTATE) && cb != sizeof(DIMOUSESTATE2))) return;
			if (inputblock::ButtonsBlocked()) ButtonsFromState(static_cast<const DIMOUSESTATE*>(data));
			if (inputblock::Blocked() && !ucam::Floating()) {  // photomode's panel has the mouse: nothing for the game
				std::memset(data, 0, cb);
				return;
			}
			if (inputblock::ButtonsBlocked()) {  // the camera is up: clicks and the wheel are photomode's
				auto* b = static_cast<DIMOUSESTATE*>(data);
				b->lZ = 0;
				std::memset(b->rgbButtons, 0, cb - offsetof(DIMOUSESTATE, rgbButtons));
			}
			if (!ucam::Floating()) return;
			auto* s = static_cast<DIMOUSESTATE*>(data);
			ucam::MouseLook(static_cast<float>(s->lX), static_cast<float>(s->lY));
			s->lX = s->lY = 0;  // the game's own camera stays still
		}
		void FromData(LPDIDEVICEOBJECTDATA d, LPDWORD n, DWORD flags)
		{
			if (!d || !n || (flags & DIGDD_PEEK)) return;
			if (inputblock::ButtonsBlocked()) {
				for (DWORD i = 0; i < *n; ++i) {
					const DWORD o = d[i].dwOfs;
					if (o >= DIMOFS_BUTTON0 && o <= DIMOFS_BUTTON2 && (d[i].dwData & 0x80)) inputblock::PushMouse(static_cast<int>(o - DIMOFS_BUTTON0), 0.0F);
					else if (o == DIMOFS_Z && d[i].dwData) inputblock::PushMouse(3, static_cast<float>(static_cast<LONG>(d[i].dwData)) / WHEEL_DELTA);
				}
			}
			if (inputblock::Blocked() && !ucam::Floating()) {
				*n = 0;  // no mouse events at all for the game
				return;
			}
			if (inputblock::ButtonsBlocked()) {  // drop button and wheel events, keep movement
				DWORD keep = 0;
				for (DWORD i = 0; i < *n; ++i)
					if (d[i].dwOfs == DIMOFS_X || d[i].dwOfs == DIMOFS_Y) d[keep++] = d[i];
				*n = keep;
			}
			if (!ucam::Floating()) return;
			float dx = 0, dy = 0;
			for (DWORD i = 0; i < *n; ++i) {
				if (d[i].dwOfs == DIMOFS_X) dx += static_cast<float>(static_cast<LONG>(d[i].dwData)), d[i].dwData = 0;
				else if (d[i].dwOfs == DIMOFS_Y) dy += static_cast<float>(static_cast<LONG>(d[i].dwData)), d[i].dwData = 0;
			}
			if (dx || dy) ucam::MouseLook(dx, dy);
		}

		// keyboards: keys photomode has (the camera's, or all of them while the menu is open) are up for the game
		void KeysFromState(DWORD cb, LPVOID data)
		{
			if (!data || cb < 256) return;
			auto* k = static_cast<BYTE*>(data);
			for (unsigned dik = 1; dik < 256; ++dik)
				if ((k[dik] & 0x80) && inputblock::KeyBlocked(VkOfDik(dik))) k[dik] = 0;
		}
		void KeysFromData(LPDIDEVICEOBJECTDATA d, LPDWORD n, DWORD flags)
		{
			if (!d || !n || (flags & DIGDD_PEEK)) return;
			DWORD keep = 0;
			for (DWORD i = 0; i < *n; ++i)  // (key-ups pass: nothing stays stuck down)
				if (!(d[i].dwData & 0x80) || !inputblock::KeyBlocked(VkOfDik(d[i].dwOfs))) d[keep++] = d[i];
			*n = keep;
		}

		std::atomic<int> g_logged{ 0 };
		void State(void* self, DWORD cb, LPVOID data)
		{
			if (KindOf(self) == Mouse && data && cb >= sizeof(DIMOUSESTATE) && g_logged < 6) {
				const auto* m = static_cast<const DIMOUSESTATE*>(data);
				if (m->lZ || (m->rgbButtons[0] & 0x80) || (m->rgbButtons[1] & 0x80)) {
					++g_logged;
					log::Info("dinput: mouse state z {} buttons {:X} {:X} (camera {})", m->lZ, m->rgbButtons[0], m->rgbButtons[1], inputblock::ButtonsBlocked());
				}
			}
			switch (KindOf(self)) {
			case Mouse: FromState(cb, data); break;
			case Keyboard: KeysFromState(cb, data); break;
			default: break;
			}
		}
		void Data(void* self, LPDIDEVICEOBJECTDATA d, LPDWORD n, DWORD flags)
		{
			if (KindOf(self) == Mouse && d && n && g_logged < 6)
				for (DWORD i = 0; i < *n; ++i)
					if (d[i].dwOfs != DIMOFS_X && d[i].dwOfs != DIMOFS_Y && g_logged < 6) {
						++g_logged;
						log::Info("dinput: mouse event ofs {} data {:X} (camera {})", d[i].dwOfs, d[i].dwData, inputblock::ButtonsBlocked());
					}
			switch (KindOf(self)) {
			case Mouse: FromData(d, n, flags); break;
			case Keyboard: KeysFromData(d, n, flags); break;
			default: break;
			}
		}

		HRESULT STDMETHODCALLTYPE HkStateW(void* self, DWORD cb, LPVOID data)
		{
			const HRESULT hr = oStateW(self, cb, data);
			if (SUCCEEDED(hr)) State(self, cb, data);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HkStateA(void* self, DWORD cb, LPVOID data)
		{
			const HRESULT hr = oStateA(self, cb, data);
			if (SUCCEEDED(hr)) State(self, cb, data);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HkDataW(void* self, DWORD cb, LPDIDEVICEOBJECTDATA d, LPDWORD n, DWORD flags)
		{
			const HRESULT hr = oDataW(self, cb, d, n, flags);
			if (SUCCEEDED(hr)) Data(self, d, n, flags);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HkDataA(void* self, DWORD cb, LPDIDEVICEOBJECTDATA d, LPDWORD n, DWORD flags)
		{
			const HRESULT hr = oDataA(self, cb, d, n, flags);
			if (SUCCEEDED(hr)) Data(self, d, n, flags);
			return hr;
		}

		template <class Di, class Dev>
		bool HookOne(HMODULE m, REFIID iid, void* stateDetour, void** stateOrig, void* dataDetour, void** dataOrig, const char* name)
		{
			using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
			auto create = reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(m, "DirectInput8Create")));
			Di*  di = nullptr;
			if (!create || FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, iid, reinterpret_cast<void**>(&di), nullptr)) || !di) return false;
			Dev* dev = nullptr;
			bool ok = false;
			if (SUCCEEDED(di->CreateDevice(GUID_SysMouse, &dev, nullptr)) && dev) {
				void** vt = *reinterpret_cast<void***>(dev);
				// IDirectInputDevice8: 9 GetDeviceState, 10 GetDeviceData
				ok = MH_CreateHook(vt[9], stateDetour, stateOrig) == MH_OK && MH_EnableHook(vt[9]) == MH_OK &&
				     MH_CreateHook(vt[10], dataDetour, dataOrig) == MH_OK && MH_EnableHook(vt[10]) == MH_OK;
				dev->Release();
			}
			di->Release();
			log::Info("dinput: {} mouse hooks {}", name, ok ? "installed" : "failed");
			return ok;
		}
	}

	void Install()
	{
		static std::atomic<bool> done{ false };
		if (done.exchange(true)) return;
		HMODULE m = LoadLibraryW(L"dinput8.dll");  // (system DLL; harmless in games that don't use it)
		if (!m) return;
		HookOne<IDirectInput8W, IDirectInputDevice8W>(m, IID_IDirectInput8W, reinterpret_cast<void*>(&HkStateW), reinterpret_cast<void**>(&oStateW),
			reinterpret_cast<void*>(&HkDataW), reinterpret_cast<void**>(&oDataW), "W");
		HookOne<IDirectInput8A, IDirectInputDevice8A>(m, IID_IDirectInput8A, reinterpret_cast<void*>(&HkStateA), reinterpret_cast<void**>(&oStateA),
			reinterpret_cast<void*>(&HkDataA), reinterpret_cast<void**>(&oDataA), "A");
	}
}
