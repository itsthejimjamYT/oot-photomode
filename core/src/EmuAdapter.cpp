#include "EmuAdapter.h"

#include "Log.h"

#include <Windows.h>
#include <ShlObj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace pm::emu
{
	namespace
	{
		namespace fs = std::filesystem;

		struct Combo
		{
			UINT vk = 0;
			bool ctrl = false, shift = false, alt = false;
			[[nodiscard]] bool empty() const { return vk == 0; }
		};

		enum class Ini { None, Pcsx2, DuckStation };
		struct Profile
		{
			const wchar_t* exePrefix;  // lower case
			const char*    name;
			const char*    pause;      // default pause combo ("Ctrl+P")
			const char*    step;       // default frame advance ("" = none: step unpauses for a few frames)
			Ini            ini;
		};
		constexpr Profile kProfiles[] = {
			{ L"pcsx2", "PCSX2 (emulator)", "Space", "", Ini::Pcsx2 },
			{ L"duckstation", "DuckStation (emulator)", "Space", "", Ini::DuckStation },
			{ L"mgba", "mGBA (emulator)", "Ctrl+P", "Ctrl+N", Ini::None },
			{ L"rpcs3", "RPCS3 (emulator)", "Ctrl+P", "", Ini::None },
		};

		const Profile*        g_profile = nullptr;
		float                 g_aspect = 0.0F;  // the picture's display aspect (0 = fills the window)
		Combo                 g_pause, g_step;
		std::atomic<bool>     g_frozen{ false }, g_stepping{ false };
		std::atomic<int>      g_stepFrames{ 0 };
		std::atomic<ULONGLONG> g_injectUntil{ 0 };
		IsOurKeyFn            g_isOurs = nullptr;
		std::mutex            g_hookLock;
		std::vector<DWORD>    g_hookedThreads;
		ULONGLONG             g_nextHookScan = 0;
		bool                  g_swallowed[256]{};
		PmAdapterV1           g_adapter{};

		std::wstring Lower(std::wstring s)
		{
			for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
			return s;
		}

		// "Space", "Ctrl+P", or an emulator binding such as "Keyboard/Control & Keyboard/P"
		Combo Parse(std::string s)
		{
			Combo c;
			for (auto& ch : s) {
				if (ch == '&') ch = '+';
			}
			std::size_t start = 0;
			while (start <= s.size()) {
				std::size_t end = s.find('+', start);
				if (end == std::string::npos) end = s.size();
				std::string t = s.substr(start, end - start);
				t.erase(0, t.find_first_not_of(" \t"));
				t.erase(t.find_last_not_of(" \t\r") + 1);
				if (t.rfind("Keyboard/", 0) == 0) t = t.substr(9);
				std::string l = t;
				for (auto& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
				if (l == "ctrl" || l == "control") c.ctrl = true;
				else if (l == "shift") c.shift = true;
				else if (l == "alt") c.alt = true;
				else if (l.size() == 1 && std::isalnum(static_cast<unsigned char>(l[0]))) c.vk = static_cast<UINT>(std::toupper(static_cast<unsigned char>(l[0])));
				else if (l.size() >= 2 && l[0] == 'f' && std::isdigit(static_cast<unsigned char>(l[1]))) c.vk = VK_F1 + static_cast<UINT>(std::stoi(l.substr(1))) - 1;
				else if (l == "space") c.vk = VK_SPACE;
				else if (l == "return" || l == "enter") c.vk = VK_RETURN;
				else if (l == "escape") c.vk = VK_ESCAPE;
				else if (l == "tab") c.vk = VK_TAB;
				else if (l == "backspace") c.vk = VK_BACK;
				else if (l == "pause") c.vk = VK_PAUSE;
				else if (l == "period") c.vk = VK_OEM_PERIOD;
				else if (l == "comma") c.vk = VK_OEM_COMMA;
				else if (l == "minus") c.vk = VK_OEM_MINUS;
				else if (l == "plus" || l == "equal") c.vk = VK_OEM_PLUS;
				else if (l == "insert") c.vk = VK_INSERT;
				else if (l == "delete") c.vk = VK_DELETE;
				else if (l == "home") c.vk = VK_HOME;
				else if (l == "end") c.vk = VK_END;
				else if (l == "pageup") c.vk = VK_PRIOR;
				else if (l == "pagedown") c.vk = VK_NEXT;
				else if (l == "left") c.vk = VK_LEFT;
				else if (l == "right") c.vk = VK_RIGHT;
				else if (l == "up") c.vk = VK_UP;
				else if (l == "down") c.vk = VK_DOWN;
				else if (!l.empty()) return {};  // a mouse / pad binding or a key we don't know
				start = end + 1;
			}
			return c;
		}

		fs::path Documents()
		{
			PWSTR p = nullptr;
			fs::path out;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p))) out = p;
			CoTaskMemFree(p);
			return out;
		}

		// The first keyboard binding of `key` in the [Hotkeys] section.
		std::string IniHotkey(const fs::path& file, const char* key)
		{
			std::ifstream in(file);
			std::string   line;
			bool          section = false;
			while (std::getline(in, line)) {
				if (!line.empty() && line[0] == '[') {
					section = line.rfind("[Hotkeys]", 0) == 0;
					continue;
				}
				if (!section) continue;
				const auto eq = line.find('=');
				if (eq == std::string::npos) continue;
				std::string k = line.substr(0, eq);
				k.erase(k.find_last_not_of(" \t") + 1);
				if (k != key) continue;
				std::string v = line.substr(eq + 1);
				if (v.find("Keyboard/") != std::string::npos && v.find("Pointer") == std::string::npos && v.find("SDL") == std::string::npos)
					return v;
			}
			return {};
		}

		// A plain `key = value` in [section] (empty if absent).
		std::string IniValue(const fs::path& file, const char* section, const char* key)
		{
			std::ifstream in(file);
			std::string   line, want = std::string("[") + section + "]";
			bool          inSection = false;
			while (std::getline(in, line)) {
				if (!line.empty() && line.back() == '') line.pop_back();
				if (!line.empty() && line[0] == '[') {
					inSection = line == want;
					continue;
				}
				const auto eq = line.find('=');
				if (!inSection || eq == std::string::npos) continue;
				std::string k = line.substr(0, eq);
				k.erase(k.find_last_not_of(" 	") + 1);
				if (k != key) continue;
				std::string v = line.substr(eq + 1);
				v.erase(0, v.find_first_not_of(" 	"));
				return v;
			}
			return {};
		}

		// "4:3", "16:9", "Auto 4:3/3:2" (interlaced games: 4:3), "Auto (Game Native)", "Stretch" ... -> width / height (0 = fill)
		float ParseAspect(const std::string& v, float dflt)
		{
			if (v.empty()) return dflt;
			if (v.find("Stretch") != std::string::npos) return 0.0F;
			if (v.rfind("Auto", 0) == 0) return dflt;
			int a = 0, b = 0;
			if (std::sscanf(v.c_str(), "%d:%d", &a, &b) == 2 && a > 0 && b > 0) return static_cast<float>(a) / static_cast<float>(b);
			return dflt;
		}

		void ReadSettings(const fs::path& exeDir)
		{
			std::vector<fs::path> files;
			if (g_profile->ini == Ini::Pcsx2) {
				files = { exeDir / L"inis" / L"PCSX2.ini", Documents() / L"PCSX2" / L"inis" / L"PCSX2.ini" };
			} else if (g_profile->ini == Ini::DuckStation) {
				wchar_t local[MAX_PATH]{};
				GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
				files = { exeDir / L"settings.ini", Documents() / L"DuckStation" / L"settings.ini", fs::path(local) / L"DuckStation" / L"settings.ini" };
			}
			for (const auto& f : files) {
				std::error_code ec;
				if (!fs::exists(f, ec)) continue;
				if (const auto p = Parse(IniHotkey(f, "TogglePause")); !p.empty()) g_pause = p;
				g_aspect = g_profile->ini == Ini::Pcsx2 ? ParseAspect(IniValue(f, "EmuCore/GS", "AspectRatio"), 4.0F / 3.0F)
				                                     : ParseAspect(IniValue(f, "Display", "AspectRatio"), 4.0F / 3.0F);
				const auto s = Parse(IniHotkey(f, g_profile->ini == Ini::Pcsx2 ? "FrameAdvance" : "FrameStep"));
				if (!s.empty()) g_step = s;
				log::Info("emulator: hotkeys from {}", f.string());
				return;
			}
		}

		// Press a combo in the emulator: real input when it has the focus (modifiers work), else a posted key.
		void Press(const Combo& c)
		{
			if (c.empty()) return;
			g_injectUntil = GetTickCount64() + 250;
			DWORD fgPid = 0;
			GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
			if (fgPid == GetCurrentProcessId()) {
				std::vector<INPUT> in;
				auto key = [&](UINT vk, bool up) {
					INPUT i{};
					i.type = INPUT_KEYBOARD;
					i.ki.wVk = static_cast<WORD>(vk);
					i.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
					i.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
					in.push_back(i);
				};
				if (c.ctrl) key(VK_CONTROL, false);
				if (c.shift) key(VK_SHIFT, false);
				if (c.alt) key(VK_MENU, false);
				key(c.vk, false);
				key(c.vk, true);
				if (c.alt) key(VK_MENU, true);
				if (c.shift) key(VK_SHIFT, true);
				if (c.ctrl) key(VK_CONTROL, true);
				SendInput(static_cast<UINT>(in.size()), in.data(), sizeof(INPUT));
				return;
			}
			// not focused (scripted tests): post to the focus window of the emulator's UI thread
			HWND target = nullptr;
			EnumWindows(
				[](HWND w, LPARAM lp) -> BOOL {
					DWORD pid = 0;
					const DWORD tid = GetWindowThreadProcessId(w, &pid);
					if (pid != GetCurrentProcessId() || !IsWindowVisible(w)) return TRUE;
					GUITHREADINFO gi{ sizeof(gi) };
					*reinterpret_cast<HWND*>(lp) = GetGUIThreadInfo(tid, &gi) && gi.hwndFocus ? gi.hwndFocus : w;
					return FALSE;
				},
				reinterpret_cast<LPARAM>(&target));
			if (!target) return;
			const UINT   scan = MapVirtualKeyW(c.vk, MAPVK_VK_TO_VSC);
			const LPARAM down = 1 | (static_cast<LPARAM>(scan) << 16), up = down | (1LL << 30) | (1LL << 31);
			PostMessageW(target, WM_KEYDOWN, c.vk, down);
			PostMessageW(target, WM_KEYUP, c.vk, up);
		}

		// ---- key filter: photomode's hotkeys never reach the emulator ----
		LRESULT CALLBACK GetMsgHook(int code, WPARAM wp, LPARAM lp)
		{
			if (code == HC_ACTION && g_isOurs) {
				MSG* m = reinterpret_cast<MSG*>(lp);
				const bool down = m->message == WM_KEYDOWN || m->message == WM_SYSKEYDOWN;
				const bool up = m->message == WM_KEYUP || m->message == WM_SYSKEYUP;
				if ((down || up) && m->wParam < 256 && GetTickCount64() >= g_injectUntil.load()) {
					const auto vk = static_cast<unsigned>(m->wParam);
					if (down && g_isOurs(vk)) g_swallowed[vk] = true;
					const bool swallow = g_swallowed[vk];
					if (up) g_swallowed[vk] = false;
					if (swallow) m->message = WM_NULL;
				}
			}
			return CallNextHookEx(nullptr, code, wp, lp);
		}

		void HookUiThreads()
		{
			HMODULE self = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&GetMsgHook), &self);
			std::vector<DWORD> tids;
			EnumWindows(
				[](HWND w, LPARAM lp) -> BOOL {
					DWORD pid = 0;
					const DWORD tid = GetWindowThreadProcessId(w, &pid);
					auto& v = *reinterpret_cast<std::vector<DWORD>*>(lp);
					if (pid == GetCurrentProcessId() && std::find(v.begin(), v.end(), tid) == v.end()) v.push_back(tid);
					return TRUE;
				},
				reinterpret_cast<LPARAM>(&tids));
			std::scoped_lock l(g_hookLock);
			for (DWORD t : tids) {
				if (std::find(g_hookedThreads.begin(), g_hookedThreads.end(), t) != g_hookedThreads.end()) continue;
				if (SetWindowsHookExW(WH_GETMESSAGE, &GetMsgHook, self, t)) {
					g_hookedThreads.push_back(t);
					log::Info("emulator: photomode's hotkeys are kept from UI thread {}", t);
				}
			}
		}

		// ---- the adapter ----
		void OnPresent()
		{
			if (g_isOurs && GetTickCount64() >= g_nextHookScan) {
				g_nextHookScan = GetTickCount64() + 3000;
				HookUiThreads();
			}
			if (g_stepping && --g_stepFrames <= 0) {  // a step without frame advance: pause again after its frames
				Press(g_pause);
				g_stepping = false;
			}
		}
		void SetFrozen(int f)
		{
			if (g_stepping) {
				g_stepping = false;
				g_frozen = true;
				Press(g_pause);
			}
			if ((f != 0) == g_frozen.load()) return;
			Press(g_pause);
			g_frozen = f != 0;
			log::Info("emulator: {} with its pause key", f ? "paused" : "resumed");
		}
		int  IsFrozen() { return g_frozen || g_stepping ? 1 : 0; }
		void StepGameTime(float s)
		{
			if (!g_frozen || g_stepping) return;
			if (!g_step.empty()) {
				Press(g_step);
				return;
			}
			g_stepFrames = std::max(1, static_cast<int>(s * 60.0F + 0.5F));
			g_stepping = true;
			Press(g_pause);
		}
		int IsStepping() { return g_stepping ? 1 : 0; }
	}

	const PmAdapterV1* Detect()
	{
		if (g_profile) return &g_adapter;
		wchar_t path[MAX_PATH]{};
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		const fs::path exe(path);
		const auto     name = Lower(exe.filename().wstring());
		for (const auto& p : kProfiles) {
			if (name.rfind(p.exePrefix, 0) == 0) {
				g_profile = &p;
				break;
			}
		}
		if (!g_profile) return nullptr;
		g_aspect = name.rfind(L"mgba", 0) == 0 ? 3.0F / 2.0F : name.rfind(L"rpcs3", 0) == 0 ? 16.0F / 9.0F : 4.0F / 3.0F;  // (until the settings say)
		g_pause = Parse(g_profile->pause);
		g_step = Parse(g_profile->step);
		ReadSettings(exe.parent_path());
		g_adapter.structSize = sizeof(PmAdapterV1);
		g_adapter.apiVersion = PM_ADAPTER_API_VERSION;
		g_adapter.name = g_profile->name;
		g_adapter.caps = PM_CAP_FREEZE | PM_CAP_STEP;
		g_adapter.OnPresent = &OnPresent;
		g_adapter.SetFrozen = &SetFrozen;
		g_adapter.IsFrozen = &IsFrozen;
		g_adapter.StepGameTime = &StepGameTime;
		g_adapter.IsStepping = &IsStepping;
		log::Info("emulator: {} - freeze presses its pause key (vk 0x{:X}{}{}), step {}", g_profile->name, g_pause.vk, g_pause.ctrl ? " +Ctrl" : "",
			g_pause.shift ? " +Shift" : "", g_step.empty() ? "resumes for a few frames" : "presses its frame advance key");
		return &g_adapter;
	}

	void SetCanHold(bool can)
	{
		if (!g_profile) return;
		const std::uint32_t caps = can ? (PM_CAP_FREEZE | PM_CAP_STEP) : 0u;
		if (g_adapter.caps == caps) return;
		if (!can && g_frozen) SetFrozen(0);
		g_adapter.caps = caps;
		if (!can) log::Info("emulator: this renderer can't present for a paused emulator, so photomode leaves pausing to the emulator");
	}

	bool Active() { return g_profile != nullptr; }
	float DisplayAspect() { return g_profile ? g_aspect : 0.0F; }
	bool FrozenByUs() { return g_profile && (g_frozen || g_stepping); }
	bool Injecting() { return GetTickCount64() < g_injectUntil.load(); }
	void FilterKeys(IsOurKeyFn f) { g_isOurs = f; }
}
