// photomode.exe: picks a running game and injects pm_core.dll (plus a matching adapter, if one exists).
//
//   photomode                 list games with a window and pick one
//   photomode <exe|pid>       inject into that process (e.g. photomode SHProto-Win64-Shipping.exe)
//   photomode <exe> --wait    wait for the game to start, then inject
//   --force                   inject even if anti-cheat files were found (only for games you KNOW are offline)
//   photomode --engine-support <exe|folder> [--remove]   install (or remove) the mod loader + our adapter in a game folder
#include <Windows.h>
#include <Psapi.h>
#include <TlHelp32.h>
#include <conio.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
	struct Proc
	{
		DWORD        pid;
		std::wstring exe;
		std::wstring title;
	};

	std::wstring Lower(std::wstring s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
		return s;
	}

	std::vector<Proc> WindowedProcesses()
	{
		std::vector<Proc> out;
		EnumWindows(
			[](HWND w, LPARAM lp) -> BOOL {
				auto& v = *reinterpret_cast<std::vector<Proc>*>(lp);
				if (!IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
				wchar_t title[256]{};
				if (!GetWindowTextW(w, title, 256)) return TRUE;
				DWORD pid = 0;
				GetWindowThreadProcessId(w, &pid);
				if (pid == GetCurrentProcessId()) return TRUE;
				for (const auto& p : v) {
					if (p.pid == pid) return TRUE;
				}
				HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
				if (!h) return TRUE;
				wchar_t path[MAX_PATH]{};
				DWORD   n = MAX_PATH;
				if (QueryFullProcessImageNameW(h, 0, path, &n)) {
					const auto exe = fs::path(path).filename().wstring();
					const auto lower = Lower(exe);
					static const wchar_t* skip[] = { L"explorer.exe", L"claude.exe", L"steamwebhelper.exe", L"applicationframehost.exe",
						L"textinputhost.exe", L"systemsettings.exe", L"windowsterminal.exe", L"code.exe", L"photomode.exe", L"conhost.exe",
						L"openconsole.exe", L"steam.exe", L"nvidia overlay.exe", L"shellexperiencehost.exe", L"startmenuexperiencehost.exe" };
					if (std::none_of(std::begin(skip), std::end(skip), [&](const wchar_t* s) { return lower == s; }))
						v.push_back({ pid, exe, title });
				}
				CloseHandle(h);
				return TRUE;
			},
			reinterpret_cast<LPARAM>(&out));
		return out;
	}

	std::optional<DWORD> FindPid(const std::wstring& exe)
	{
		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		PROCESSENTRY32W pe{ sizeof(pe) };
		std::optional<DWORD> pid;
		for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
			if (Lower(pe.szExeFile) == Lower(exe)) {
				pid = pe.th32ProcessID;
				break;
			}
		}
		CloseHandle(snap);
		return pid;
	}

	fs::path ProcessPath(HANDLE h)
	{
		wchar_t path[MAX_PATH]{};
		DWORD   n = MAX_PATH;
		return QueryFullProcessImageNameW(h, 0, path, &n) ? fs::path(path) : fs::path();
	}

	std::vector<std::wstring> ModuleNames(HANDLE h)
	{
		std::vector<std::wstring> names;
		std::vector<HMODULE>      mods(2048);
		DWORD                     needed = 0;
		if (!EnumProcessModulesEx(h, mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)), &needed, LIST_MODULES_ALL)) return names;
		mods.resize(std::min<std::size_t>(mods.size(), needed / sizeof(HMODULE)));
		for (HMODULE m : mods) {
			wchar_t n[MAX_PATH]{};
			if (GetModuleBaseNameW(h, m, n, MAX_PATH)) names.push_back(Lower(n));
		}
		return names;
	}

	// Anti-cheat evidence: modules in the game, or anti-cheat folders/launchers near its exe.
	std::vector<std::wstring> AntiCheatEvidence(const std::vector<std::wstring>& mods, const fs::path& exe)
	{
		std::vector<std::wstring> found;
		static const wchar_t* modNeedles[] = { L"easyanticheat", L"beclient", L"battleye", L"xigncode", L"x3.xem", L"gameguard", L"npggnt",
			L"vanguard", L"vgk", L"mhyprot", L"ace-base", L"faceit", L"eaanticheat", L"nprotect", L"denuvo_anti" };
		for (const auto& m : mods) {
			for (const auto* n : modNeedles) {
				if (m.find(n) != std::wstring::npos) found.push_back(L"module " + m);
			}
		}
		static const wchar_t* fileNeedles[] = { L"easyanticheat", L"battleye", L"start_protected_game.exe", L"eaanticheat" };
		fs::path dir = exe.parent_path();
		for (int up = 0; up < 4 && !dir.empty(); ++up, dir = dir.parent_path()) {
			std::error_code ec;
			for (const auto& e : fs::directory_iterator(dir, ec)) {
				const auto name = Lower(e.path().filename().wstring());
				for (const auto* n : fileNeedles) {
					if (name.find(n) != std::wstring::npos) found.push_back(L"file " + e.path().wstring());
				}
			}
			if (dir == dir.root_path()) break;
		}
		return found;
	}

	struct EngineGuess
	{
		std::wstring engine;   // "Unreal", "Unity", ""
		std::wstring adapter;  // adapters\<name>.dll to inject if present
	};

	EngineGuess GuessEngine(const fs::path& exe)
	{
		const auto name = Lower(exe.filename().wstring());
		// game-specific adapters win over engine adapters
		struct Known { const wchar_t* exe; const wchar_t* adapter; const wchar_t* engine; };
		static const Known known[] = {
			{ L"skyrimse.exe", L"pm_skyrim.dll", L"Creation Engine" },
			{ L"cyberpunk2077.exe", L"pm_cyberpunk.dll", L"REDengine 4" },
			{ L"crimsondesert.exe", L"pm_crimsondesert.dll", L"BlackSpace" },
		};
		for (const auto& k : known) {
			if (name == k.exe) return { k.engine, k.adapter };
		}
		const auto dir = exe.parent_path();
		std::error_code ec;
		if (name.ends_with(L"-shipping.exe") || Lower(dir.wstring()).find(L"\\binaries\\win64") != std::wstring::npos)
			return { L"Unreal", L"" };  // the Unreal adapter is a UE4SS mod (adapters\unreal\install.ps1), not injected
		// the Unity adapter is a BepInEx 5 plugin (adapters\unity\install.ps1), not injected; Mono builds only so far
		if (fs::exists(dir / L"GameAssembly.dll", ec)) return { L"Unity (IL2CPP)", L"" };
		if (fs::exists(dir / L"UnityPlayer.dll", ec)) return { L"Unity (Mono)", L"" };
		return {};
	}

	bool Inject(HANDLE h, const fs::path& dll)
	{
		const std::wstring path = dll.wstring();
		const SIZE_T       bytes = (path.size() + 1) * sizeof(wchar_t);
		void*              mem = VirtualAllocEx(h, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		if (!mem) return false;
		bool ok = false;
		if (WriteProcessMemory(h, mem, path.c_str(), bytes, nullptr)) {
			auto*  loadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
			HANDLE t = CreateRemoteThread(h, nullptr, 0, loadLib, mem, 0, nullptr);
			if (t) {
				WaitForSingleObject(t, 15000);
				DWORD code = 0;
				GetExitCodeThread(t, &code);  // low 32 bits of the HMODULE; 0 = LoadLibrary failed
				ok = code != 0;
				CloseHandle(t);
			}
		}
		VirtualFreeEx(h, mem, 0, MEM_RELEASE);
		return ok;
	}

	int Fail(const std::wstring& msg)
	{
		std::wcerr << L"error: " << msg << L"\n";
		return 1;
	}
}

#include "engine_support.h"  // --engine-support: UE4SS / BepInEx + our adapters, with a manifest

namespace
{
	// "Early bird": queue LoadLibraryW as an APC on the suspended main thread; it runs right after the loader
	// initialises, before the game's own code, so every device and depth buffer the game creates is seen.
	bool QueueLoad(HANDLE proc, HANDLE thread, const fs::path& dll)
	{
		const std::wstring path = dll.wstring();
		const SIZE_T       bytes = (path.size() + 1) * sizeof(wchar_t);
		void*              mem = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		if (!mem || !WriteProcessMemory(proc, mem, path.c_str(), bytes, nullptr)) return false;
		auto* loadLib = reinterpret_cast<PAPCFUNC>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
		return QueueUserAPC(loadLib, thread, reinterpret_cast<ULONG_PTR>(mem)) != 0;  // the string stays allocated (a few bytes)
	}

	int Launch(const fs::path& exe, const std::wstring& args, const fs::path& dir, bool force)
	{
		if (!fs::exists(exe)) return Fail(exe.wstring() + L" not found");
		const auto evidence = AntiCheatEvidence({}, exe);
		if (!evidence.empty()) {
			std::wcout << L"\nAnti-cheat found:\n";
			for (const auto& e : evidence) std::wcout << L"  " << e << L"\n";
			if (!force) return Fail(L"refusing to launch with photomode: anti-cheat can ban your account (use --force only for offline games)");
		}
		std::wstring        cmd = L"\"" + exe.wstring() + L"\"" + (args.empty() ? L"" : L" " + args);
		STARTUPINFOW        si{ sizeof(si) };
		PROCESS_INFORMATION pi{};
		if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, exe.parent_path().c_str(), &si, &pi))
			return Fail(L"couldn't start " + exe.wstring());
		const auto guess = GuessEngine(exe);
		std::wcout << L"Started " << exe.filename().wstring() << L" (pid " << pi.dwProcessId << L"), engine: "
				   << (guess.engine.empty() ? L"unknown" : guess.engine) << L"\n";
		// Load photomode while the game's main thread is still suspended, then wait until its hooks are in,
		// so it sees every device and depth buffer the game creates.
		HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, (L"Local\\pm_core_ready_" + std::to_wstring(pi.dwProcessId)).c_str());
		if (!guess.adapter.empty() && fs::exists(dir / L"adapters" / guess.adapter)) Inject(pi.hProcess, dir / L"adapters" / guess.adapter);
		bool ok = Inject(pi.hProcess, dir / L"pm_core.dll");
		if (ok && ready && WaitForSingleObject(ready, 15000) != WAIT_OBJECT_0) std::wcout << L"photomode didn't report ready in 15 s; starting anyway\n";
		if (!ok) {
			// fall back to the early-bird APC (runs as the main thread starts)
			ok = QueueLoad(pi.hProcess, pi.hThread, dir / L"pm_core.dll");
		}
		ResumeThread(pi.hThread);
		if (ready) CloseHandle(ready);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		if (!ok) return Fail(L"couldn't load pm_core.dll into the game");
		std::wcout << L"photomode loads with the game. (Steam games that restart themselves through Steam lose it: use --wait then.)\n";
		return 0;
	}
}

#include "zelda.h"

static int Run(int argc, wchar_t** argv);

namespace
{
	// games.txt next to photomode.exe: one "exe name[|force]" per line, every game photomode was put into once.
	// Watch mode waits for any of them to start and injects at once, which the live free camera and Vulkan need.
	struct Known
	{
		std::wstring exe;
		bool         force = false;
	};
	std::vector<Known> ReadKnown(const fs::path& dir)
	{
		std::vector<Known> v;
		std::wifstream     in(dir / L"games.txt");
		for (std::wstring l; std::getline(in, l);) {
			while (!l.empty() && (l.back() == L'\r' || l.back() == L' ')) l.pop_back();
			if (l.empty() || l[0] == L'#') continue;
			Known k;
			const auto bar = l.find(L'|');
			k.exe = l.substr(0, bar);
			k.force = bar != std::wstring::npos && l.substr(bar + 1) == L"force";
			v.push_back(k);
		}
		return v;
	}
	void Remember(const fs::path& dir, const std::wstring& exe, bool force)
	{
		auto v = ReadKnown(dir);
		for (auto& k : v)
			if (Lower(k.exe) == Lower(exe)) {
				if (k.force || !force) return;
				k.force = true;  // rewritten below
			}
		if (std::none_of(v.begin(), v.end(), [&](const Known& k) { return Lower(k.exe) == Lower(exe); })) v.push_back({ exe, force });
		std::wofstream out(dir / L"games.txt", std::ios::trunc);
		out << L"# games photomode has been used in; Watch mode injects into these as they start\n";
		for (const auto& k : v) out << k.exe << (k.force ? L"|force" : L"") << L"\n";
	}

	int Watch(const fs::path& dir, const wchar_t* self)
	{
		std::vector<DWORD> done;
		std::wcout << L"Watching for your games. Start one now; leave this window open. Close it to stop.\n";
		for (const auto& k : ReadKnown(dir)) std::wcout << L"  " << k.exe << L"\n";
		for (;;) {
			for (const auto& k : ReadKnown(dir)) {
				const auto pid = FindPid(k.exe);
				if (!pid || std::find(done.begin(), done.end(), *pid) != done.end()) continue;
				done.push_back(*pid);
				Sleep(50);
				std::wcout << L"\n" << k.exe << L" started:\n" << std::flush;
				// never --force from here: a game with anti-cheat files (Halo MCC) could have been started with it on.
				// Those are injected by hand, after checking.
				std::wstring        cmd = L"\"" + std::wstring(self) + L"\" " + std::to_wstring(*pid);
				STARTUPINFOW        si{ sizeof(si) };
				PROCESS_INFORMATION pi{};
				if (CreateProcessW(self, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) {
					WaitForSingleObject(pi.hProcess, 30000);
					CloseHandle(pi.hThread);
					CloseHandle(pi.hProcess);
				}
			}
			Sleep(40);
		}
	}
}

int wmain(int argc, wchar_t** argv)
{
	const int code = Run(argc, argv);
	if (argc == 1 && code == 0) {  // double-clicked and hooked: nothing to answer, the window goes by itself
		Sleep(4000);
		return 0;
	}
	if (argc == 1) {  // started by double-click / shortcut: keep the window open so the result can be read
		std::wcout << L"\nPress any key to close." << std::flush;
		FlushConsoleInputBuffer(GetStdHandle(STD_INPUT_HANDLE));  // drop the choice prompt's leftover Enter
		(void)_getwch();
	}
	return code;
}

static int Run(int argc, wchar_t** argv)
{
	if (argc == 1) {  // double-clicked: Hookshot / Longshot, found without asking (see zelda.h)
		wchar_t me[MAX_PATH]{};
		GetModuleFileNameW(nullptr, me, MAX_PATH);
		const fs::path here = fs::path(me).parent_path();
		if (!fs::exists(here / L"pm_core.dll")) return Fail(L"pm_core.dll not found next to this exe");
		return zelda::Run(here);
	}
	std::wcout << L"Photomode launcher 1.0.1 (single-player / offline games only)\n\n";
	std::wstring target, launchExe, launchArgs;
	bool         wait = false, force = false, remove = false;
	std::wstring engineSupport;
	for (int i = 1; i < argc; ++i) {
		const std::wstring a = argv[i];
		if (a == L"--wait") wait = true;
		else if (a == L"--force") force = true;
		else if (a == L"--remove") remove = true;
		else if (a == L"--engine-support" && i + 1 < argc) engineSupport = argv[++i];
		else if (a == L"--launch" && i + 1 < argc) {
			launchExe = argv[++i];
			for (++i; i < argc; ++i) launchArgs += (launchArgs.empty() ? L"" : L" ") + std::wstring(argv[i]);  // the rest goes to the game
		} else target = a;
	}

	wchar_t self[MAX_PATH]{};
	GetModuleFileNameW(nullptr, self, MAX_PATH);
	const fs::path dir = fs::path(self).parent_path();
	const fs::path core = dir / L"pm_core.dll";
	if (!engineSupport.empty()) return es::Run(fs::absolute(engineSupport), remove, dir);
	if (!fs::exists(core)) return Fail(L"pm_core.dll not found next to photomode.exe");
	if (!launchExe.empty()) return Launch(fs::absolute(launchExe), launchArgs, dir, force);
	if (target == L"--watch") return Watch(dir, self);
	if (target == L"--uninstall") {  // take photomode's loader out of every game it set itself up in
		std::ifstream in(dir / L"loader_installs.txt");
		int           n = 0;
		for (std::string l; std::getline(in, l);) {
			if (l.empty()) continue;
			const fs::path  g = fs::u8path(l);
			std::error_code ec;
			if (!fs::exists(g / L"pm_loader.txt", ec)) continue;  // only ever our own loader
			std::wstring name = L"version.dll";  // line 3 of pm_loader.txt names the proxy (older installs: version.dll)
			{
				std::wifstream cfg(g / L"pm_loader.txt");
				std::wstring   a, b, c;
				std::getline(cfg, a);
				std::getline(cfg, b);
				std::getline(cfg, c);
				while (!c.empty() && (c.back() == L'\r' || c.back() == L' ')) c.pop_back();
				if (!c.empty()) name = c;
			}
			fs::remove(g / L"pm_loader.txt", ec);
			if (!fs::remove(g / name, ec) || ec) {
				ec.clear();
				fs::rename(g / name, g / (name + L".pm-old"), ec);  // game running: switched off now, file goes later
			}
			std::wcout << L"  removed from " << g.wstring() << L"\n";
			++n;
		}
		in.close();
		std::error_code ec;
		fs::remove(dir / L"loader_installs.txt", ec);
		std::wcout << L"Photomode's loader removed from " << n << L" game folder(s). Deleting this folder now removes photomode completely.\n";
		return 0;
	}

	DWORD      pid = 0;
	const bool picked = target.empty();  // chosen by hand from the list (may be asked to confirm)
	if (target.empty()) {
		const auto procs = WindowedProcesses();
		// Start the game, then run this and pick it. (Watch mode is only `photomode.exe --watch`, never offered here.)
		if (procs.empty()) return Fail(L"no games found; start the game first, then run this again");
		for (std::size_t i = 0; i < procs.size(); ++i)
			std::wcout << L"  [" << i + 1 << L"] " << procs[i].exe << L"  (pid " << procs[i].pid << L")  \"" << procs[i].title << L"\"\n";
		std::wcout << L"\nInject into which one? ";
		std::size_t choice = 0;
		std::wcin >> choice;
		if (choice < 1 || choice > procs.size()) return Fail(L"no such entry");
		pid = procs[choice - 1].pid;
	} else if (std::all_of(target.begin(), target.end(), iswdigit)) {
		pid = static_cast<DWORD>(std::stoul(target));
	} else {
		auto found = FindPid(target);
		if (!found && wait) {
			std::wcout << L"Waiting for " << target << L" to start...\n";
			while (!(found = FindPid(target))) Sleep(10);
			Sleep(50);  // inject as early as possible so photomode sees the game create its depth buffers
			std::wcout << L"Found it.\n";
		}
		if (!found) return Fail(target + L" is not running (add --wait to wait for it)");
		pid = *found;
	}

	HANDLE h = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
	if (!h) return Fail(L"can't open the process (try running as the same user / as administrator if the game runs elevated)");

	BOOL wow64 = FALSE;
	IsWow64Process(h, &wow64);
	if constexpr (sizeof(void*) == 8) {
		if (const auto p = ProcessPath(h); !p.empty()) Remember(dir, p.filename().wstring(), force);  // for Watch mode
		if (wow64) {  // a 32-bit game: the 32-bit build (dist\x86) injects it
			CloseHandle(h);
			const fs::path x86 = dir / L"x86" / L"photomode.exe";
			if (!fs::exists(x86)) return Fail(L"32-bit game: the 32-bit build (x86\\photomode.exe) isn't there");
			std::wcout << L"32-bit game: handing over to x86\\photomode.exe\n";
			std::wstring cmd = L"\"" + x86.wstring() + L"\" " + std::to_wstring(pid) + (force ? L" --force" : L"");
			STARTUPINFOW si{ sizeof(si) };
			PROCESS_INFORMATION pi{};
			if (!CreateProcessW(x86.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return Fail(L"couldn't start x86\\photomode.exe");
			WaitForSingleObject(pi.hProcess, 30000);
			DWORD code = 1;
			GetExitCodeProcess(pi.hProcess, &code);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			return static_cast<int>(code);
		}
	} else {
		if (!wow64) return Fail(L"64-bit game: use the 64-bit photomode.exe (one folder up)");
	}

	const fs::path exe = ProcessPath(h);
	const auto     mods = ModuleNames(h);
	std::wcout << L"Target: " << exe.wstring() << L" (pid " << pid << L")\n";

	if (std::find(mods.begin(), mods.end(), L"pm_core.dll") != mods.end()) {
		// Always Ready: photomode came in with the game and is asleep. Wake it.
		if (HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, (L"Local\\pm_attach_" + std::to_wstring(pid)).c_str())) {
			SetEvent(ev);
			CloseHandle(ev);
			CloseHandle(h);
			std::wcout << L"photomode was already in this game (Always Ready): attached.\nSwitch to the game. Log: "
					   << (dir / (L"pm_core." + exe.stem().wstring() + L".log")).wstring() << L"\n";
			return 0;
		}
		return Fail(L"photomode is already injected into this game");
	}

	const auto evidence = AntiCheatEvidence(mods, exe);
	if (!evidence.empty()) {
		std::wcout << L"\nAnti-cheat found:\n";
		for (const auto& e : evidence) std::wcout << L"  " << e << L"\n";
		if (!force) {
			// Files only (the game ships an anti-cheat it can be started without, like Halo MCC), nothing loaded in the
			// game and no anti-cheat service running: the user picked the game by hand, so let them confirm.
			const bool loaded = std::any_of(evidence.begin(), evidence.end(), [](const std::wstring& e) { return e.rfind(L"module ", 0) == 0; });
			bool       service = false;
			for (const wchar_t* p : { L"EasyAntiCheat.exe", L"EasyAntiCheat_EOS.exe", L"BEService.exe", L"vgc.exe", L"EAAntiCheat.GameService.exe" })
				service |= FindPid(p).has_value();
			bool ok = false;
			if (picked && !loaded && !service) {
				std::wcout << L"\nThe anti-cheat is NOT running in this game right now (only its files are on disk).\n"
				              L"Continue only if you started the game with anti-cheat off and stay offline / in custom games.\n"
				              L"Type y and Enter to continue: ";
				std::wstring a;
				std::wcin >> a;
				ok = !a.empty() && (a[0] == L'y' || a[0] == L'Y');
			}
			if (!ok) {
				return Fail(L"refusing to inject: anti-cheat can ban your account. Only if this game is offline/single-player and the "
				            L"anti-cheat is NOT running, rerun with --force.");
			}
		} else std::wcout << L"--force given: continuing.\n";
	}

	const auto guess = GuessEngine(exe);
	std::wcout << L"Engine: " << (guess.engine.empty() ? L"unknown" : guess.engine) << L"\n";
	if (guess.engine == L"Unreal" || guess.engine.rfind(L"Unity", 0) == 0) {
		const auto sup = es::Detect(exe);
		es::PrintStatus(sup);
		const bool unsupported = guess.engine == L"Unity (IL2CPP)" || !sup.x64;
		if (picked && !unsupported && !(sup.loader && sup.adapter) && !sup.ours) {
			std::wcout << L"\nThis is " << (guess.engine == L"Unreal" ? L"an Unreal" : L"a Unity") << L" game. Install engine support for poses, lights and props? (y/n) ";
			std::wstring a;
			std::wcin >> a;
			if (!a.empty() && (a[0] == L'y' || a[0] == L'Y')) {
				CloseHandle(h);
				const int code = es::Run(exe, false, dir, true);
				if (code == 0) std::wcout << L"Start the game again, then run photomode.exe to attach.\n";
				return code;
			}
		}
	}
	if (!guess.adapter.empty()) {
		const fs::path adapter = dir / L"adapters" / guess.adapter;
		if (fs::exists(adapter)) {
			std::wcout << L"Injecting adapter " << guess.adapter << L"... ";
			std::wcout << (Inject(h, adapter) ? L"ok\n" : L"FAILED\n");
		} else {
			std::wcout << L"No " << guess.adapter << L" yet: generic mode (capture, hotsampling, hotkeys).\n";
		}
	}

	std::wcout << L"Injecting pm_core.dll... ";
	const bool ok = Inject(h, core);
	CloseHandle(h);
	if (!ok) return Fail(L"LoadLibrary failed inside the game (see Windows Event Viewer / antivirus)");
	std::wcout << L"ok\nSwitch to the game. Log: " << (dir / (L"pm_core." + exe.stem().wstring() + L".log")).wstring() << L"\n";
	return 0;
}
