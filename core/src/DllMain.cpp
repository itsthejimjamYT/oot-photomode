#include "Photomode.h"

#include <Windows.h>

BOOL APIENTRY DllMain(HMODULE a_module, DWORD a_reason, LPVOID)
{
	if (a_reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(a_module);
		// Do the real work outside the loader lock.
		HANDLE t = CreateThread(
			nullptr, 0,
			[](LPVOID p) -> DWORD {
				pm::Photomode::Get().Start(static_cast<HMODULE>(p));
				return 0;
			},
			a_module, 0, nullptr);
		if (t) CloseHandle(t);
	}
	return TRUE;
}
