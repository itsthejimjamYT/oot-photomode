// Photomode's "Always Ready" loader: a version.dll or winmm.dll that sits next to a game's exe (installed by Rig > Always Ready,
// the way ReShade or an ASI loader installs itself). Windows loads it with the game; every real version.dll function
// is forwarded to the system's own version.dll, and pm_core.dll is loaded DORMANT: its hooks see the game start
// (shaders, Vulkan device, depth buffers), nothing is drawn and no key works until photomode.exe attaches.
//
// pm_loader.txt next to this file: line 1 = full path of pm_core.dll, line 2 = the game's exe name (other programs in
// the same folder, crash handlers and launchers, don't get photomode).
#include <Windows.h>

// one source, one DLL per proxied name (PM_PROXY_VERSION / PM_PROXY_WINMM): which one a game gets depends on what its exe imports
#if defined(PM_PROXY_WINMM)
#include "exports_winmm.h"
#else
#include "exports_version.h"
#endif

// how photomode recognises its own loader (it never overwrites or deletes anyone else's version.dll)
extern "C" __declspec(dllexport) int PM_LoaderMarker() { return 1; }

namespace
{
	void Load(HMODULE self)
	{
		wchar_t dir[MAX_PATH]{}, exe[MAX_PATH]{};
		if (!GetModuleFileNameW(self, dir, MAX_PATH) || !GetModuleFileNameW(nullptr, exe, MAX_PATH)) return;
		if (wchar_t* s = wcsrchr(dir, L'\\')) s[1] = 0;
		wchar_t cfg[MAX_PATH]{};
		wcscpy_s(cfg, dir);
		wcscat_s(cfg, L"pm_loader.txt");
		HANDLE f = CreateFileW(cfg, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
		if (f == INVALID_HANDLE_VALUE) return;
		char  raw[1024]{};
		DWORD n = 0;
		ReadFile(f, raw, sizeof(raw) - 1, &n, nullptr);
		CloseHandle(f);
		wchar_t text[1024]{};
		MultiByteToWideChar(CP_UTF8, 0, raw, -1, text, 1023);
		wchar_t* core = text;
		if (core[0] == 0xFEFF) ++core;
		wchar_t* want = wcschr(core, L'\n');
		if (!want) return;
		*want++ = 0;
		if (wchar_t* rest = wcschr(want, L'\n')) *rest = 0;  // (line 3: the proxy's own file name, for the uninstaller)
		wchar_t* both[2] = { core, want };
		for (wchar_t* p : both)
			for (size_t i = wcslen(p); i > 0 && (p[i - 1] == L'\r' || p[i - 1] == L'\n' || p[i - 1] == L' '); --i) p[i - 1] = 0;
		const wchar_t* name = wcsrchr(exe, L'\\');
		name = name ? name + 1 : exe;
		if (_wcsicmp(name, want) != 0) return;            // some other program in the game's folder
		if (GetModuleHandleW(L"pm_core.dll")) return;     // already there (started through photomode)
		if (GetFileAttributesW(core) == INVALID_FILE_ATTRIBUTES) return;  // photomode moved or removed: do nothing
		SetEnvironmentVariableW(L"PM_DORMANT", L"1");
		LoadLibraryW(core);
	}
}

BOOL APIENTRY DllMain(HMODULE self, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(self);
		Load(self);
	}
	return TRUE;
}
