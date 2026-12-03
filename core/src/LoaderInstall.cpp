// Rig > Always Ready: puts photomode's loader (loader\version.dll, see loader/version_proxy.cpp) next to the game's
// exe, or takes it out again. With it the game loads photomode dormant at every start, so attaching later has
// everything that needs to see the game start (universal camera, Vulkan, depth, DX12 shaders).
#include "LoaderInstall.h"

#include "Log.h"

#include <Windows.h>

#include <algorithm>
#include <fstream>
#include <string>

namespace pm::loader
{
	namespace
	{
		namespace fs = std::filesystem;

		fs::path ExePath()
		{
			wchar_t b[MAX_PATH]{};
			GetModuleFileNameW(nullptr, b, MAX_PATH);
			return b;
		}
		fs::path CorePath()
		{
			HMODULE self = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&CorePath), &self);
			wchar_t b[MAX_PATH]{};
			GetModuleFileNameW(self, b, MAX_PATH);
			return b;
		}
		std::string U8(const fs::path& p)
		{
			const auto u = p.u8string();
			return std::string(u.begin(), u.end());
		}

		// Does the game's exe import this DLL by name? (Only then is a same-named file next to the exe sure to be
		// loaded instead of the system's: Skyrim loads version.dll from System32 through other DLLs.)
		bool ExeImports(const char* dll)
		{
			const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
			if (!dir.VirtualAddress) return false;
			for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d)
				if (_stricmp(reinterpret_cast<const char*>(base + d->Name), dll) == 0) return true;
			return false;
		}
		// The proxy this game gets: a name its exe imports, else version.dll if the game has loaded one from somewhere.
		const wchar_t* PickProxy()
		{
			if (ExeImports("version.dll")) return L"version.dll";
			if (ExeImports("winmm.dll")) return L"winmm.dll";
			wchar_t path[MAX_PATH]{}, sys[MAX_PATH]{};
			if (HMODULE v = GetModuleHandleW(L"version.dll"); v && GetModuleFileNameW(v, path, MAX_PATH) && GetSystemDirectoryW(sys, MAX_PATH) && _wcsnicmp(path, sys, wcslen(sys)) != 0)
				return L"version.dll";  // already loaded from outside System32: by-name search works here
			return nullptr;
		}
		// The installed proxy's file name (line 3 of pm_loader.txt; older installs: version.dll)
		std::wstring InstalledName(const fs::path& dir)
		{
			std::ifstream in(dir / L"pm_loader.txt");
			std::string   a, b, c;
			std::getline(in, a);
			std::getline(in, b);
			std::getline(in, c);
			while (!c.empty() && (c.back() == '\r' || c.back() == ' ')) c.pop_back();
			return c.empty() ? L"version.dll" : std::wstring(c.begin(), c.end());
		}

		// Anti-cheat files near the game: never install there (the loader would run with the anti-cheat on).
		std::string AntiCheatNear(const fs::path& exeDir)
		{
			static constexpr const wchar_t* kNames[] = { L"easyanticheat", L"battleye", L"punkbuster", L"pbsvc.exe", L"vanguard", L"xigncode", L"gameguard", L"nprotect" };
			fs::path d = exeDir;
			for (int up = 0; up < 3 && !d.empty(); ++up, d = d.parent_path()) {
				std::error_code ec;
				for (const auto& e : fs::directory_iterator(d, ec)) {
					std::wstring n = e.path().filename().wstring();
					for (auto& c : n) c = static_cast<wchar_t>(::towlower(c));
					for (const wchar_t* k : kNames)
						if (n.find(k) != std::wstring::npos) return U8(e.path());
					if (n == L"pb" && fs::exists(e.path() / L"pbsvc.exe", ec)) return U8(e.path());
				}
			}
			return {};
		}
	}

	State GetState()
	{
		const auto      dir = ExePath().parent_path();
		std::error_code ec;
		if (fs::exists(dir / L"pm_loader.txt", ec)) return fs::exists(dir / InstalledName(dir), ec) ? State::Installed : State::None;
		const wchar_t* pick = PickProxy();
		return pick && fs::exists(dir / pick, ec) ? State::OtherMod : State::None;
	}

	// Not installed yet, or installed under a name this game doesn't load by itself (older installs used version.dll everywhere).
	bool NeedsInstall()
	{
		const auto st = GetState();
		if (st == State::OtherMod) return false;
		if (st == State::None) return true;
		const wchar_t* pick = PickProxy();
		return pick && _wcsicmp(InstalledName(ExePath().parent_path()).c_str(), pick) != 0;
	}

	bool Install(std::string& why)
	{
		const auto exe = ExePath(), dir = exe.parent_path(), core = CorePath();
		std::error_code ec;
		if (const auto ac = AntiCheatNear(dir); !ac.empty()) {
			why = "this game has anti-cheat files (" + ac + "): not installing";
			return false;
		}
		const wchar_t* pick = PickProxy();
		if (!pick) {
			why = "this game imports neither version.dll nor winmm.dll, so the loader wouldn't run here (use Restart Game instead)";
			return false;
		}
		const auto src = core.parent_path() / L"loader" / pick;
		if (!fs::exists(src, ec)) {
			why = "the loader file is missing from photomode's folder";
			return false;
		}
		if (GetState() == State::Installed && _wcsicmp(InstalledName(dir).c_str(), pick) != 0) {
			std::string ignore;
			Remove(ignore);  // an older install under a name this game doesn't load
		}
		const auto st = GetState();
		if (st == State::OtherMod) {
			why = "another mod already uses " + U8(fs::path(pick)) + " in this game's folder";
			return false;
		}
		if (st == State::None) {
			fs::copy_file(src, dir / pick, fs::copy_options::overwrite_existing, ec);
			if (ec) {
				why = "couldn't write to the game's folder (" + ec.message() + ")";
				return false;
			}
		}
		std::ofstream o(dir / L"pm_loader.txt", std::ios::trunc | std::ios::binary);
		o << U8(core) << "\n" << U8(exe.filename()) << "\n" << U8(fs::path(pick)) << "\n";
		if (!o) {
			why = "couldn't write pm_loader.txt";
			return false;
		}
		o.close();
		{  // remembered for `photomode.exe --uninstall` (removes photomode's loader from every game)
			auto list = core.parent_path();
			if (list.filename() == L"x86") list = list.parent_path();
			list /= L"loader_installs.txt";
			std::string   line;
			std::ifstream in(list);
			bool          known = false;
			while (std::getline(in, line)) known |= line == U8(dir);
			if (!known) std::ofstream(list, std::ios::app) << U8(dir) << "\n";
		}
		log::Info("loader: {} installed in {} (loads {} for {})", U8(fs::path(pick)), U8(dir), U8(core), U8(exe.filename()));
		return true;
	}

	bool Remove(std::string& why)
	{
		const auto      dir = ExePath().parent_path();
		std::error_code ec;
		if (!fs::exists(dir / L"pm_loader.txt", ec)) return true;
		const auto name = InstalledName(dir);
		fs::remove(dir / L"pm_loader.txt", ec);  // without it the loader does nothing, even if the file can't go yet
		if (fs::exists(dir / name, ec) && (!fs::remove(dir / name, ec) || ec)) {
			// the running game has it open: move it aside (allowed while loaded); it is deleted at a later start
			ec.clear();
			fs::rename(dir / name, dir / (name + L".pm-old"), ec);
			if (ec) {
				why = "the loader is switched off, but its file couldn't be removed now (" + ec.message() + ")";
				log::Info("loader: {}", why);
				return false;
			}
		}
		log::Info("loader: removed from {}", U8(dir));
		return true;
	}

	void CleanUp()
	{
		std::error_code ec;
		for (const wchar_t* n : { L"version.dll.pm-old", L"winmm.dll.pm-old" }) fs::remove(ExePath().parent_path() / n, ec);
	}
}