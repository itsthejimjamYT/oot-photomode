// Legend Of Zelda OOT Remake Photomode: what the exe does when it is double-clicked (no arguments).
// It finds a running Hookshot or Longshot by itself and wakes photomode in it; there is no game list to pick from.
//
// Both games draw with Vulkan, and photomode has to be in the game before it makes its Vulkan device. So photomode comes
// in with the game through the loader (bin\winmm.dll + bin\pm_loader.txt, see loader/proxy.cpp) and sleeps there until
// this exe sets the event Local\pm_attach_<pid>. The first time (no loader in the game's folder yet) the loader is put
// there and the game has to be started once more.
//
// Included by main.cpp after its helpers (fs, Lower).
#pragma once

namespace zelda
{
	// Longshot 4.0 (2026-12-06) renamed its game exe to longshot-game.exe (builds\default under the launcher's version folder)
	inline const wchar_t* const kExes[] = { L"hookshot.exe", L"longshot.exe", L"longshot-game.exe" };
	inline const wchar_t* const kProxy = L"winmm.dll";  // both games' exes import WINMM

	struct Game
	{
		DWORD    pid = 0;
		fs::path exe;   // the game's exe (bin\hookshot.exe / bin\longshot.exe)
		fs::path core;  // the pm_core.dll loaded in it, empty if none
		DWORD    parent = 0;
	};

	inline std::string U8(const fs::path& p)
	{
		const auto u = p.u8string();
		return std::string(u.begin(), u.end());
	}

	inline std::wstring Title(const fs::path& exe) { return Lower(exe.filename().wstring()).starts_with(L"longshot") ? L"Longshot" : L"Hookshot"; }

	// Running games. Longshot's small starter in its root folder has the same exe name as the game: only an exe with the
	// renderer DLL beside it counts.
	inline std::vector<Game> Running()
	{
		std::vector<Game> out;
		HANDLE            snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (snap == INVALID_HANDLE_VALUE) return out;
		PROCESSENTRY32W pe{ sizeof(pe) };
		for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
			const auto name = Lower(pe.szExeFile);
			if (std::ranges::find(kExes, name) == std::end(kExes)) continue;
			HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pe.th32ProcessID);
			if (!h) continue;
			Game    g{ pe.th32ProcessID };
			wchar_t path[MAX_PATH]{};
			DWORD   n = MAX_PATH;
			if (QueryFullProcessImageNameW(h, 0, path, &n)) g.exe = path;
			std::error_code ec;
			const auto      d = g.exe.parent_path();
			if (g.exe.empty() || !(fs::exists(d / L"hookshot_vk.dll", ec) || fs::exists(d / L"longshot_vk.dll", ec))) {
				CloseHandle(h);
				continue;
			}
			HMODULE mods[2048];
			DWORD   need = 0;
			if (EnumProcessModulesEx(h, mods, sizeof(mods), &need, LIST_MODULES_64BIT)) {
				for (DWORD i = 0; i < std::min<DWORD>(need / sizeof(HMODULE), 2048); ++i) {
					wchar_t m[MAX_PATH]{};
					if (GetModuleFileNameExW(h, mods[i], m, MAX_PATH) && Lower(fs::path(m).filename().wstring()) == L"pm_core.dll") g.core = m;
				}
			}
			CloseHandle(h);
			g.parent = pe.th32ParentProcessID;
			out.push_back(std::move(g));
		}
		CloseHandle(snap);
		// Longshot (2026-11-27) starts a helper child with the same exe and no window; the Always Ready loader wakes in it
		// too. Only the parent is the game: drop any game process whose parent is another game process.
		std::erase_if(out, [&](const Game& g) { return std::ranges::any_of(out, [&](const Game& o) { return o.pid == g.parent; }); });
		std::stable_sort(out.begin(), out.end(), [](const Game& a, const Game& b) { return !a.core.empty() && b.core.empty(); });
		return out;
	}

	inline bool SamePath(const fs::path& a, const fs::path& b)
	{
		std::error_code ec;
		if (fs::equivalent(a, b, ec) && !ec) return true;
		return Lower(a.lexically_normal().wstring()) == Lower(b.lexically_normal().wstring());
	}

	enum class Loader { Ready, Changed, OtherMod, Failed };

	// The loader in the game's folder, pointing at THIS folder's pm_core.dll. Only ever touches photomode's own two files.
	inline Loader SetupLoader(const fs::path& exe, const fs::path& dir, std::wstring& why)
	{
		const auto      game = exe.parent_path(), cfg = game / L"pm_loader.txt", dll = game / kProxy, core = dir / L"pm_core.dll";
		std::error_code ec;
		const bool      ours = fs::exists(cfg, ec);
		if (!ours && fs::exists(dll, ec)) {
			why = std::wstring(L"another mod already has a ") + kProxy + L" in " + game.wstring();
			return Loader::OtherMod;
		}
		if (ours && fs::exists(dll, ec)) {
			std::ifstream in(cfg);
			std::string   first;
			std::getline(in, first);
			while (!first.empty() && (first.back() == '\r' || first.back() == ' ')) first.pop_back();
			if (!first.empty() && SamePath(fs::u8path(first), core)) return Loader::Ready;
		}
		const auto src = dir / L"loader" / kProxy;
		if (!fs::exists(src, ec)) {
			why = L"loader\\winmm.dll is missing from this folder";
			return Loader::Failed;
		}
		fs::copy_file(src, dll, fs::copy_options::overwrite_existing, ec);
		if (ec && !fs::exists(dll)) {  // (a running game keeps its loader file locked: the one that is there is fine)
			why = L"couldn't write to " + game.wstring();
			return Loader::Failed;
		}
		std::ofstream o(cfg, std::ios::trunc | std::ios::binary);
		o << U8(core) << "\n" << U8(exe.filename()) << "\n" << U8(fs::path(kProxy)) << "\n";
		o.close();
		if (!o) {
			why = L"couldn't write " + cfg.wstring();
			return Loader::Failed;
		}
		{  // remembered for --uninstall
			const auto    list = dir / L"loader_installs.txt";
			std::ifstream in(list);
			bool          known = false;
			for (std::string l; std::getline(in, l);) {
				while (!l.empty() && l.back() == '\r') l.pop_back();
				known |= !l.empty() && SamePath(fs::u8path(l), game);
			}
			in.close();
			if (!known) std::ofstream(list, std::ios::app | std::ios::binary) << U8(game) << "\n";
		}
		return Loader::Changed;
	}

	inline int Run(const fs::path& dir)
	{
		std::wcout << L"Legend Of Zelda OOT Remake Photomode\n\n";
		auto games = Running();
		bool waited = false;
		if (games.empty()) {
			std::wcout << L"Waiting for Hookshot or Longshot to start... (close this window to cancel)\n" << std::flush;
			while ((games = Running()).empty()) Sleep(500);
			waited = true;
		}
		if (waited || games.front().core.empty()) {  // just started (or just seen): give the loader a moment to bring photomode in
			for (int i = 0; i < (waited ? 40 : 4) && !games.empty() && games.front().core.empty(); ++i) {
				Sleep(500);
				games = Running();
			}
			if (games.empty()) {
				std::wcout << L"The game closed again.\n";
				return 1;
			}
		}
		const Game         g = games.front();
		const std::wstring name = Title(g.exe);
		std::wstring       why;
		const Loader       l = SetupLoader(g.exe, dir, why);
		if (g.core.empty()) {
			if (l == Loader::OtherMod || l == Loader::Failed) {
				std::wcout << name << L" is running, but photomode can't be set up in it: " << why << L"\n";
				return 1;
			}
			std::wcout << name << L" is running without photomode.\n"
					   << (l == Loader::Changed ? L"First-time setup is done: photomode's loader is now in\n  " + g.exe.parent_path().wstring() + L"\n" : std::wstring())
					   << L"Close " << name << L", start it again, then open this again. (Only needed this once.)\n";
			return 2;
		}
		HANDLE ev = nullptr;
		for (int i = 0; i < 40 && !ev; ++i) {
			ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, (L"Local\\pm_attach_" + std::to_wstring(g.pid)).c_str());
			if (!ev) Sleep(250);
		}
		if (ev) {
			SetEvent(ev);
			CloseHandle(ev);
		}
		std::wcout << L"Hooked into " << name << L". Press F10 in the game for the camera.\n";
		if (!SamePath(g.core, dir / L"pm_core.dll"))
			std::wcout << L"(This game session loaded photomode from " << g.core.parent_path().wstring() << L".\n From the next game start it uses this folder.)\n";
		else if (l == Loader::OtherMod || l == Loader::Failed) std::wcout << L"(Note: " << why << L")\n";
		return 0;
	}
}
