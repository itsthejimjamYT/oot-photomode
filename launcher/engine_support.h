// One-click engine support for the launcher (WP-A): detect the engine's mod loader (UE4SS / BepInEx) and our adapter in a
// game folder, and install / remove both with a manifest (every file added, a backup of every file replaced).
// Included by main.cpp (after Lower / FindPid / GuessEngine / AntiCheatEvidence), header-only so CMakeLists stays untouched.
//
//   photomode.exe --engine-support <exe|folder> [--remove]
//
// Rules (see CLAUDE.md "WP-A"): single-player only (anti-cheat => refuse, no --force), the game must be closed, downloads are
// pinned official release assets with a SHA-256 checked before anything is extracted, nothing is written to the game folder
// until the adapter that matches the loader is known to exist, and --remove restores the folder from the manifest.
#pragma once
#include <bcrypt.h>
#include <winhttp.h>

#include <cstdlib>
#include <set>
#include <sstream>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace es
{
	// ---- pinned official releases (verified 2026-11-10; see CLAUDE.md "WP-A research") ----
	struct Pin
	{
		const wchar_t* name;
		const wchar_t* url;
		const char*    sha256;
	};
	// UE4SS: MIT. Newest published build (the "experimental2" pre-release); the only official Standard zip that has the ue4ss\ layout.
	inline const Pin kUe4ss = { L"UE4SS_v3.0.1-1218-g560411f1.zip",
		L"https://github.com/UE4SS-RE/RE-UE4SS/releases/download/experimental2/UE4SS_v3.0.1-1218-g560411f1.zip",
		"1a0e35d50b339497f666db1fce308b9cc00b93c6f4d6e2b5a21217b70a58b6ad" };
	// BepInEx 5.4.23.6 (Mono Unity): LGPL-2.1.
	inline const Pin kBepX64 = { L"BepInEx_win_x64_5.4.23.6.zip",
		L"https://github.com/BepInEx/BepInEx/releases/download/v5.4.23.6/BepInEx_win_x64_5.4.23.6.zip",
		"6c57a714a892efb4e9e1fef63d608a3391f30ec984031c465404e4ee381a0755" };
	inline const Pin kBepX86 = { L"BepInEx_win_x86_5.4.23.6.zip",
		L"https://github.com/BepInEx/BepInEx/releases/download/v5.4.23.6/BepInEx_win_x86_5.4.23.6.zip",
		"a4024dafaca5d3784097e34b3c2921415030c0b461e52f30053ed8914be9622d" };

	// The prebuilt Unreal adapter (main.dll) only works with the UE4SS build it was compiled against. Each row: SHA-256 of the
	// UE4SS.dll, and where its adapter build lives (relative to the dist folder or the repo root). More rows can be added without
	// rebuilding the launcher: lines "<sha256> <relative path>" in adapters\unreal\compat.txt or the file named by %PM_ES_COMPAT%.
	struct Compat
	{
		const char*    ue4ssSha;
		const wchar_t* adapter;
	};
	inline const Compat kCompat[] = {
		// arc-rewrite's build of RE-UE4SS 5418fa4e (what Silent Hill 2 runs). NOT an official release asset.
		{ "a79d65db5578e19d4e8a6543cf80b6c40ae313fb86b199740176146ef2f31e1d", L"adapters\\unreal\\build\\Game__Shipping__Win64\\main.dll" },
	};

	inline std::string ReadAll(const fs::path& p)
	{
		std::ifstream in(p, std::ios::binary);
		return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
	}
	inline bool WriteAll(const fs::path& p, const std::string& s)
	{
		std::ofstream out(p, std::ios::binary | std::ios::trunc);
		out.write(s.data(), static_cast<std::streamsize>(s.size()));
		return static_cast<bool>(out);
	}

	inline std::string Sha256File(const fs::path& p)
	{
		std::ifstream in(p, std::ios::binary);
		if (!in) return {};
		BCRYPT_ALG_HANDLE  alg = nullptr;
		BCRYPT_HASH_HANDLE h = nullptr;
		if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return {};
		std::string hex;
		if (BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0) {
			std::vector<char> buf(1 << 20);
			while (in.read(buf.data(), static_cast<std::streamsize>(buf.size())) || in.gcount() > 0)
				BCryptHashData(h, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(in.gcount()), 0);
			UCHAR d[32]{};
			if (BCryptFinishHash(h, d, 32, 0) >= 0) {
				static const char* x = "0123456789abcdef";
				for (UCHAR b : d) hex += { x[b >> 4], x[b & 15] };
			}
			BCryptDestroyHash(h);
		}
		BCryptCloseAlgorithmProvider(alg, 0);
		return hex;
	}

	// HTTPS GET to a file (WinHTTP follows GitHub's redirect to the release CDN). HTTPS only.
	inline bool Download(const wchar_t* url, const fs::path& dst, std::wstring& err)
	{
		wchar_t         host[256]{}, path[2048]{};
		URL_COMPONENTS  uc{ sizeof(uc) };
		uc.lpszHostName = host;
		uc.dwHostNameLength = 256;
		uc.lpszUrlPath = path;
		uc.dwUrlPathLength = 2048;
		if (!WinHttpCrackUrl(url, 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) { err = L"bad or non-HTTPS URL"; return false; }
		HINTERNET s = WinHttpOpen(L"photomode-launcher/0.3", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
		HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : nullptr;
		HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
		bool      ok = false;
		if (r && WinHttpSendRequest(r, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr)) {
			DWORD code = 0, sz = sizeof(code);
			WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &sz, nullptr);
			if (code != 200) err = L"HTTP " + std::to_wstring(code);
			else {
				std::ofstream out(dst, std::ios::binary | std::ios::trunc);
				std::vector<char> buf(1 << 16);
				ok = static_cast<bool>(out);
				for (DWORD n = 0; ok && WinHttpReadData(r, buf.data(), static_cast<DWORD>(buf.size()), &n) && n;)
					ok = static_cast<bool>(out.write(buf.data(), n));
				if (!ok) err = L"write/read failed";
			}
		} else err = L"connection failed (error " + std::to_wstring(GetLastError()) + L")";
		if (r) WinHttpCloseHandle(r);
		if (c) WinHttpCloseHandle(c);
		if (s) WinHttpCloseHandle(s);
		return ok;
	}

	// Download the pinned asset into <dist>\downloads (kept; reused when the hash still matches), verify SHA-256.
	inline bool Fetch(const Pin& pin, const fs::path& dist, fs::path& zip)
	{
		const fs::path dl = dist / L"downloads";
		std::error_code ec;
		fs::create_directories(dl, ec);
		zip = dl / pin.name;
		if (fs::exists(zip, ec) && Sha256File(zip) == pin.sha256) { std::wcout << L"  " << pin.name << L": already downloaded, SHA-256 ok\n"; return true; }
		std::wcout << L"  downloading " << pin.url << L"\n";
		const fs::path part = dl / (std::wstring(pin.name) + L".part");
		std::wstring   err;
		if (!Download(pin.url, part, err)) { fs::remove(part, ec); std::wcout << L"  download failed: " << err << L"\n"; return false; }
		const auto got = Sha256File(part);
		if (got != pin.sha256) {
			fs::remove(part, ec);
			std::wcout << L"  SHA-256 MISMATCH (expected " << pin.sha256 << L", got " << got.c_str() << L"): file deleted, nothing installed\n";
			return false;
		}
		fs::remove(zip, ec);
		fs::rename(part, zip, ec);
		std::wcout << L"  " << pin.name << L": downloaded, SHA-256 verified\n";
		return !ec;
	}

	// Windows 10+ ships bsdtar, which reads zip. Extracts into a fresh folder under <dist>\downloads\extract.
	inline bool Extract(const fs::path& zip, const fs::path& dest)
	{
		std::error_code ec;
		fs::remove_all(dest, ec);
		fs::create_directories(dest, ec);
		wchar_t sys[MAX_PATH]{};
		GetSystemDirectoryW(sys, MAX_PATH);
		const fs::path      tar = fs::path(sys) / L"tar.exe";
		std::wstring        cmd = L"\"" + tar.wstring() + L"\" -xf \"" + zip.wstring() + L"\" -C \"" + dest.wstring() + L"\"";
		STARTUPINFOW        si{ sizeof(si) };
		PROCESS_INFORMATION pi{};
		if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
		WaitForSingleObject(pi.hProcess, 120000);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return code == 0;
	}

	// ---- detection ----
	struct Support
	{
		std::wstring engine;       // "Unreal", "Unity (Mono)", "Unity (IL2CPP)", ""
		fs::path     exe, root;    // root = the folder the loader lives in (Win64 / the Unity exe folder)
		bool         loader = false, adapter = false, ours = false;  // ours: installed by --engine-support (manifest present)
		fs::path     ue4ssDir;     // Unreal: where UE4SS.dll is (root\ue4ss or root)
		std::string  ue4ssSha;     // Unreal: SHA-256 of the installed UE4SS.dll
		bool         x64 = true;
	};

	inline const fs::path kMDir = L"photomode_engine_support";

	inline bool IsX64Pe(const fs::path& exe)
	{
		std::ifstream in(exe, std::ios::binary);
		char          b[2]{};
		in.seekg(0x3c);
		std::int32_t pe = 0;
		in.read(reinterpret_cast<char*>(&pe), 4);
		char sig[4]{};
		in.seekg(pe);
		in.read(sig, 4);
		in.read(b, 2);
		return in && sig[0] == 'P' && sig[1] == 'E' && static_cast<unsigned char>(b[0]) == 0x64 && static_cast<unsigned char>(b[1]) == 0x86;
	}

	inline Support Detect(const fs::path& exe)
	{
		Support s;
		s.exe = exe;
		s.root = exe.parent_path();
		s.engine = GuessEngine(exe).engine;
		std::error_code ec;
		s.ours = fs::exists(s.root / kMDir / L"manifest.txt", ec);
		if (s.engine == L"Unreal") {
			if (fs::exists(s.root / L"ue4ss" / L"UE4SS.dll", ec)) s.ue4ssDir = s.root / L"ue4ss";
			else if (fs::exists(s.root / L"UE4SS.dll", ec)) s.ue4ssDir = s.root;
			s.loader = !s.ue4ssDir.empty();
			if (s.loader) s.ue4ssSha = Sha256File(s.ue4ssDir / L"UE4SS.dll");
			s.adapter = s.loader && fs::exists(s.ue4ssDir / L"Mods" / L"PhotoModeAdapter" / L"dlls" / L"main.dll", ec);
		} else if (s.engine == L"Unity (Mono)" || s.engine == L"Unity (IL2CPP)") {
			s.loader = fs::exists(s.root / L"BepInEx" / L"core" / L"BepInEx.dll", ec) && fs::exists(s.root / L"winhttp.dll", ec);
			const auto plug = s.root / L"BepInEx" / L"plugins" / L"PhotoModeUnity";
			s.adapter = fs::exists(plug / L"PhotoModeUnity.dll", ec) && fs::exists(plug / L"pm_unity.dll", ec);
			s.x64 = IsX64Pe(exe);
		}
		return s;
	}

	// A game exe from a path: the exe itself, or the best candidate inside a folder (Unreal *-Shipping.exe, Unity <Name>.exe + <Name>_Data).
	inline fs::path FindGameExe(const fs::path& p)
	{
		std::error_code ec;
		if (fs::is_regular_file(p, ec)) return p;
		fs::path best;
		for (fs::recursive_directory_iterator it(p, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
			if (it.depth() > 5) { it.disable_recursion_pending(); continue; }
			if (!it->is_regular_file(ec)) continue;
			const auto f = it->path();
			if (Lower(f.extension().wstring()) != L".exe") continue;
			const auto n = Lower(f.filename().wstring());
			if (n.ends_with(L"-shipping.exe")) {
				if (Lower(f.parent_path().wstring()).find(L"\\binaries\\win64") != std::wstring::npos) return f;
				if (best.empty()) best = f;
			} else if (n.find(L"crashhandler") == std::wstring::npos && fs::is_directory(f.parent_path() / (f.stem().wstring() + L"_Data"), ec)) {
				if (best.empty()) best = f;
			}
		}
		return best;
	}

	inline void PrintStatus(const Support& s)
	{
		std::error_code ec;
		if (s.engine == L"Unreal") {
			std::wcout << L"Engine: Unreal\n  mod loader (UE4SS): " << (s.loader ? L"present" : L"not installed") << L"\n";
			if (s.loader) {
				bool match = false;
				for (const auto& c : kCompat) match |= s.ue4ssSha == c.ue4ssSha;
				std::wcout << L"  UE4SS.dll SHA-256 " << s.ue4ssSha.substr(0, 12).c_str() << L"...: "
						   << (match ? L"a PhotoModeAdapter build exists for this exact UE4SS build\n"
									 : L"no prebuilt PhotoModeAdapter matches this UE4SS build (needs a rebuild against it, see adapters\\unreal\\CMakeLists.txt)\n");
			}
			std::wcout << L"  PhotoModeAdapter: " << (s.adapter ? L"installed: time, floating camera, lens FOV and HUD control.\n" : L"not installed: generic mode.\n");
		} else if (s.engine == L"Unity (Mono)") {
			std::wcout << L"Engine: Unity (Mono)\n  mod loader (BepInEx 5): " << (s.loader ? L"present" : L"not installed") << L"\n  PhotoModeUnity plugin: "
					   << (s.adapter ? L"installed: time, floating camera, lens FOV, HUD and autofocus control.\n" : L"not installed: generic mode.\n");
			if (!s.x64) std::wcout << L"  32-bit Unity game: our adapter is 64-bit only, no engine support.\n";
		} else if (s.engine == L"Unity (IL2CPP)") {
			std::wcout << L"Engine: Unity (IL2CPP): UNSUPPORTED by our adapter (it is a BepInEx 5 plugin and needs a Mono build). Generic mode only.\n";
		}
		if (s.ours) std::wcout << L"  (installed by photomode --engine-support; remove with --engine-support <game> --remove)\n";
	}

	// ---- transaction: manifest + backups ----
	struct FileJob
	{
		fs::path src, rel;  // rel: path under root
	};

	// Where adapter files may live: the dist folder itself, or the repo root above it.
	inline fs::path FindAdapterFile(const fs::path& dist, const fs::path& rel)
	{
		std::error_code ec;
		for (const fs::path& base : { dist, dist.parent_path() })
			if (fs::exists(base / rel, ec)) return base / rel;
		return {};
	}

	inline fs::path UnrealAdapterFor(const fs::path& dist, const std::string& ue4ssSha)
	{
		for (const auto& c : kCompat)
			if (ue4ssSha == c.ue4ssSha) { if (auto f = FindAdapterFile(dist, c.adapter); !f.empty()) return f; }
		std::vector<fs::path> extra = { dist / L"adapters" / L"unreal" / L"compat.txt" };
		if (const wchar_t* e = _wgetenv(L"PM_ES_COMPAT")) extra.push_back(e);
		for (const auto& cf : extra) {
			std::ifstream in(cf);
			for (std::string l; std::getline(in, l);) {
				while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
				const auto sp = l.find(' ');
				if (l.empty() || l[0] == '#' || sp == std::string::npos || l.substr(0, sp) != ue4ssSha) continue;
				const fs::path rel = fs::path(l.substr(sp + 1));
				if (rel.is_absolute()) { std::error_code ec; if (fs::exists(rel, ec)) return rel; }
				else if (auto f = FindAdapterFile(dist, rel); !f.empty()) return f;
			}
		}
		return {};
	}

	// Add "PhotoModeAdapter : 1" to a UE4SS mods.txt text, before the built-in Keybinds entry (as install.ps1 does); bytes otherwise kept.
	inline std::string WithModLine(const std::string& text)
	{
		const std::string nl = text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
		std::vector<std::string> lines;
		for (std::size_t i = 0; i < text.size();) {
			auto e = text.find('\n', i);
			std::string l = text.substr(i, e == std::string::npos ? std::string::npos : e - i);
			if (!l.empty() && l.back() == '\r') l.pop_back();
			lines.push_back(l);
			i = e == std::string::npos ? text.size() : e + 1;
		}
		std::vector<std::string> out;
		for (auto& l : lines) {
			std::size_t a = l.find_first_not_of(" \t");
			if (a != std::string::npos && l.compare(a, 16, "PhotoModeAdapter") == 0) continue;
			out.push_back(l);
		}
		std::size_t k = out.size();
		for (std::size_t i = 0; i < out.size(); ++i)
			if (out[i].find("Keybinds") != std::string::npos) { k = (i > 0 && out[i - 1].find_first_not_of(" \t") != std::string::npos && out[i - 1][out[i - 1].find_first_not_of(" \t")] == ';') ? i - 1 : i; break; }
		out.insert(out.begin() + static_cast<std::ptrdiff_t>(k), "PhotoModeAdapter : 1");
		std::string r;
		for (auto& l : out) r += l + nl;
		return r;
	}

	// Writes the manifest first (so an interrupted install can still be removed), then performs it. Returns false on any failure.
	inline bool Commit(const fs::path& root, const std::wstring& engine, const std::vector<FileJob>& jobs, const std::vector<fs::path>& dirs)
	{
		std::error_code ec;
		const fs::path  md = root / kMDir;
		fs::create_directories(md / L"backup", ec);
		std::ostringstream man;
		man << "PMES1\nENGINE\t" << std::string(engine.begin(), engine.end()) << "\n";
		std::set<std::wstring> madeDirs;
		auto needDir = [&](const fs::path& rel) {  // MKDIR for every missing ancestor, top first
			std::vector<fs::path> chain;
			for (fs::path d = rel; !d.empty() && d != d.root_path(); d = d.parent_path()) chain.insert(chain.begin(), d);
			for (const auto& d : chain)
				if (!fs::exists(root / d, ec) && madeDirs.insert(d.wstring()).second) man << "MKDIR\t" << d.string() << "\n";
		};
		for (const auto& d : dirs) needDir(d);
		int                                              n = 0;
		std::vector<std::pair<fs::path, fs::path>>       backups;  // (existing dest, backup file)
		for (const auto& j : jobs) {
			needDir(j.rel.parent_path());
			const fs::path dest = root / j.rel;
			if (fs::exists(dest, ec)) {
				const std::string bn = std::to_string(n++) + ".bak";
				man << "REPLACE\t" << j.rel.string() << "\t" << Sha256File(dest) << "\t" << bn << "\n";
				backups.push_back({ dest, md / L"backup" / bn });
			} else man << "ADD\t" << j.rel.string() << "\t" << Sha256File(j.src) << "\n";
		}
		for (const auto& [d, b] : backups) {
			fs::copy_file(d, b, fs::copy_options::overwrite_existing, ec);
			if (ec) { std::wcout << L"  backup failed for " << d.wstring() << L"; nothing changed\n"; fs::remove_all(md, ec); return false; }
		}
		if (!WriteAll(md / L"manifest.txt", man.str())) { fs::remove_all(md, ec); return false; }
		for (const auto& d : dirs) fs::create_directories(root / d, ec);
		for (const auto& j : jobs) {
			fs::create_directories((root / j.rel).parent_path(), ec);
			fs::copy_file(j.src, root / j.rel, fs::copy_options::overwrite_existing, ec);
			if (ec || Sha256File(root / j.rel) != Sha256File(j.src)) { std::wcout << L"  failed writing " << (root / j.rel).wstring() << L"; use --remove to roll back\n"; return false; }
		}
		return true;
	}

	inline bool IsRegenerable(const fs::path& f)
	{
		const auto e = Lower(f.extension().wstring());
		return e == L".log" || e == L".cfg" || e == L".cache" || e == L".dmp" || e == L".dat";
	}

	inline int RemoveInstall(const fs::path& root)
	{
		std::error_code ec;
		const fs::path  md = root / kMDir;
		std::ifstream   in(md / L"manifest.txt");
		if (!in) { std::wcout << L"No engine-support manifest in " << root.wstring() << L": nothing installed by photomode here (adapters installed by hand: use their install.ps1 -Uninstall).\n"; return 1; }
		struct Op { std::string kind, rel, sha, bak; };
		std::vector<Op> ops;
		std::string     l;
		std::getline(in, l);
		if (l != "PMES1") { std::wcout << L"Unknown manifest format.\n"; return 1; }
		while (std::getline(in, l)) {
			while (!l.empty() && l.back() == '\r') l.pop_back();
			std::vector<std::string> f;
			std::stringstream        ss(l);
			for (std::string x; std::getline(ss, x, '\t');) f.push_back(x);
			if (f.size() >= 2 && f[0] != "ENGINE") ops.push_back({ f[0], f[1], f.size() > 2 ? f[2] : "", f.size() > 3 ? f[3] : "" });
		}
		int  bad = 0, kept = 0;
		for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
			const fs::path p = root / fs::path(it->rel);
			if (it->kind == "ADD") fs::remove(p, ec);
			else if (it->kind == "REPLACE") {
				fs::copy_file(md / L"backup" / it->bak, p, fs::copy_options::overwrite_existing, ec);
				if (ec || Sha256File(p) != it->sha) { std::wcout << L"  RESTORE FAILED for " << p.wstring() << L"\n"; ++bad; }
			} else if (it->kind == "MKDIR") {
				std::vector<fs::path> leftovers;
				for (fs::recursive_directory_iterator d(p, ec), end; !ec && d != end; d.increment(ec))
					if (d->is_regular_file(ec) && !IsRegenerable(d->path())) leftovers.push_back(d->path());
				if (!leftovers.empty()) {
					kept += static_cast<int>(leftovers.size());
					std::wcout << L"  kept " << p.wstring() << L" (" << leftovers.size() << L" file(s) not from the install, e.g. " << leftovers[0].filename().wstring() << L")\n";
					continue;
				}
				fs::remove_all(p, ec);  // only empty dirs and runtime logs/caches are left
			}
		}
		in.close();
		if (bad) { std::wcout << L"Restore incomplete; the manifest and backups were kept in " << md.wstring() << L"\n"; return 1; }
		fs::remove_all(md, ec);
		std::wcout << L"Engine support removed from " << root.wstring() << (kept ? L" (some folders kept, see above)" : L"; the folder is back as it was.") << L"\n";
		return 0;
	}

	inline int Install(const Support& s, const fs::path& dist)
	{
		std::error_code ec;
		std::vector<FileJob>  jobs;
		std::vector<fs::path> dirs;
		const fs::path        stage = dist / L"downloads" / L"extract";
		auto addTree = [&](const fs::path& from, const fs::path& relBase) {  // every file/dir under `from`, mapped below relBase
			for (fs::recursive_directory_iterator d(from, ec), end; !ec && d != end; d.increment(ec)) {
				const fs::path rel = relBase / fs::relative(d->path(), from, ec);
				if (d->is_directory(ec)) dirs.push_back(rel);
				else jobs.push_back({ d->path(), rel });
			}
		};

		if (s.engine == L"Unreal") {
			fs::path       unreal = s.ue4ssDir;
			std::string    sha = s.ue4ssSha;
			fs::path       ue4ssRel = s.ue4ssDir.empty() ? fs::path(L"ue4ss") : fs::relative(s.ue4ssDir, s.root, ec);
			if (ue4ssRel == L".") ue4ssRel = L"";
			const fs::path ex = stage / L"ue4ss";
			if (!s.loader) {
				std::wcout << L"UE4SS is not installed. Installing the pinned official release:\n";
				fs::path zip;
				if (!Fetch(kUe4ss, dist, zip) || !Extract(zip, ex)) return Fail(L"couldn't get UE4SS; nothing changed");
				sha = Sha256File(ex / L"ue4ss" / L"UE4SS.dll");
			}
			const fs::path adapter = UnrealAdapterFor(dist, sha);
			if (adapter.empty()) {
				std::wcout << L"\nNo prebuilt PhotoModeAdapter matches UE4SS.dll " << sha.substr(0, 16).c_str() << L"...\n"
						   << L"The adapter is a C++ UE4SS mod and only works with the exact UE4SS build it was compiled against, so installing UE4SS alone would\n"
						   << L"give no poses/lights/props. To support this build: compile adapters\\unreal against it (header of adapters\\unreal\\CMakeLists.txt), then add\n"
						   << L"a line \"<UE4SS.dll sha256> <path to main.dll>\" to adapters\\unreal\\compat.txt. Nothing was changed in the game.\n";
				return 1;
			}
			if (!s.loader) {
				addTree(ex, L"");
			}
			const fs::path modsRel = (s.loader ? ue4ssRel : fs::path(L"ue4ss")) / L"Mods";
			jobs.push_back({ adapter, modsRel / L"PhotoModeAdapter" / L"dlls" / L"main.dll" });
			// mods.txt: existing one (edited via a temp copy, original backed up) or the fresh one from the zip
			const fs::path listRel = modsRel / L"mods.txt";
			const fs::path listSrc = s.loader ? s.root / listRel : ex / L"ue4ss" / L"Mods" / L"mods.txt";
			fs::create_directories(dist / L"downloads" / L"tmp", ec);
			const fs::path tmpList = dist / L"downloads" / L"tmp" / L"mods.txt";
			if (fs::exists(listSrc, ec)) {
				WriteAll(tmpList, WithModLine(ReadAll(listSrc)));
				jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](const FileJob& j) { return j.rel == listRel; }), jobs.end());
				jobs.push_back({ tmpList, listRel });
			} else {
				WriteAll(dist / L"downloads" / L"tmp" / L"enabled.txt", "");
				jobs.push_back({ dist / L"downloads" / L"tmp" / L"enabled.txt", modsRel / L"PhotoModeAdapter" / L"enabled.txt" });
			}
		} else {  // Unity (Mono), x64
			std::vector<FileJob> plug;
			for (const wchar_t* f : { L"PhotoModeUnity.dll", L"pm_unity.dll" }) {
				fs::path src = FindAdapterFile(dist, fs::path(L"adapters\\unity\\build") / f);
				if (src.empty()) src = FindAdapterFile(dist, fs::path(L"adapters\\unity") / f);
				if (src.empty()) { std::wcout << L"The Unity adapter file " << f << L" isn't built (adapters\\unity\\build.ps1). Nothing was changed in the game.\n"; return 1; }
				plug.push_back({ src, fs::path(L"BepInEx\\plugins\\PhotoModeUnity") / f });
			}
			if (!s.loader) {
				std::wcout << L"BepInEx is not installed. Installing the pinned official release 5.4.23.6:\n";
				fs::path zip;
				const fs::path ex = stage / L"bepinex";
				if (!Fetch(kBepX64, dist, zip) || !Extract(zip, ex)) return Fail(L"couldn't get BepInEx; nothing changed");
				addTree(ex, L"");
			}
			jobs.insert(jobs.end(), plug.begin(), plug.end());
		}

		if (!Commit(s.root, s.engine, jobs, dirs)) return 1;
		std::wcout << L"Engine support installed in " << s.root.wstring() << L" (" << jobs.size() << L" files; manifest in " << kMDir.wstring()
				   << L"). Start the game, then run photomode.exe as usual.\nUndo: photomode.exe --engine-support \"" << s.exe.wstring() << L"\" --remove\n";
		fs::remove_all(stage, ec);
		return 0;
	}

	// Entry point. wait: block until the game is closed (interactive prompt), else refuse when it is running.
	inline int Run(const fs::path& target, bool remove, const fs::path& dist, bool wait = false)
	{
		const fs::path exe = FindGameExe(target);
		if (exe.empty()) return Fail(L"no game exe found in " + target.wstring());
		const Support s = Detect(exe);
		std::wcout << L"Game: " << exe.wstring() << L"\n";
		PrintStatus(s);
		if (s.engine.empty()) return Fail(L"unknown engine: nothing to install");
		if (s.engine == L"Unity (IL2CPP)" && !remove) return Fail(L"IL2CPP Unity games are not supported by our adapter");
		if (!remove && s.engine.rfind(L"Unity", 0) == 0 && !s.x64) return Fail(L"32-bit Unity games are not supported by our adapter");
		if (!remove) {
			if (const auto ev = AntiCheatEvidence({}, exe); !ev.empty()) {
				std::wcout << L"Anti-cheat found:\n";
				for (const auto& e : ev) std::wcout << L"  " << e << L"\n";
				return Fail(L"refusing: engine support is never installed in a game with anti-cheat (it can ban your account)");
			}
			if (s.ours) { std::wcout << L"Already installed by photomode. Nothing to do (use --remove to undo).\n"; return 0; }
			if (s.loader && s.adapter) { std::wcout << L"Loader and adapter are already installed (by hand). Nothing to do.\n"; return 0; }
		}
		if (FindPid(exe.filename().wstring())) {
			if (!wait) return Fail(exe.filename().wstring() + L" is running: close it first (the loader and adapter are read at game start)");
			std::wcout << L"Close the game now; waiting for it to exit...\n";
			while (FindPid(exe.filename().wstring())) Sleep(500);
			Sleep(1000);
		}
		return remove ? RemoveInstall(s.root) : Install(s, dist);
	}
}
