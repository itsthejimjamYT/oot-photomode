#include "Adapter.h"

#include "EmuAdapter.h"
#include "HookshotAdapter.h"
#include "Log.h"

#include <Windows.h>
#include <Psapi.h>

#include <vector>

namespace pm
{
	bool Adapter::Find(bool a_quiet)
	{
		HANDLE                proc = GetCurrentProcess();
		std::vector<HMODULE>  mods(1024);
		DWORD                 needed = 0;
		if (!EnumProcessModules(proc, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed)) return false;
		mods.resize(std::min<std::size_t>(mods.size(), needed / sizeof(HMODULE)));

		for (HMODULE m : mods) {
			auto fn = reinterpret_cast<PmGetAdapterFn>(GetProcAddress(m, "PM_GetAdapter"));
			if (!fn) continue;
			const PmAdapterV1* a = fn();
			char               name[MAX_PATH]{};
			GetModuleBaseNameA(proc, m, name, MAX_PATH);
			if (!a || a->apiVersion != PM_ADAPTER_API_VERSION || a->structSize < sizeof(PmAdapterV1)) {
				log::Info("adapter in {} ignored: API version {} (want {})", name, a ? a->apiVersion : 0u, PM_ADAPTER_API_VERSION);
				continue;
			}
			_a = a;
			_module = name;
			_handle = m;
			log::Info("adapter: {} from {} (caps 0x{:X})", Name(), _module, a->caps);
			return true;
		}
		if (const PmAdapterV1* e = emu::Detect()) {  // an emulator: its own pause and frame advance keys
			_a = e;
			_module = "pm_core.dll (built in)";
			log::Info("adapter: {} (built in, caps 0x{:X})", Name(), e->caps);
			return true;
		}
		if (const PmAdapterV1* h = hookshot::Detect()) {  // Hookshot: the game's own camera and lens, replaced in its memory
			_a = h;
			_module = "pm_core.dll (built in)";
			log::Info("adapter: {} (built in, caps 0x{:X})", Name(), h->caps);
			return true;
		}
		if (!a_quiet) log::Info("no adapter loaded (yet): generic mode (capture, hotsampling, hotkeys)");
		return false;
	}
}
