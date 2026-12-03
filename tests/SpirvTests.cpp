// Universal camera SPIR-V patch tests: patches vertex shaders compiled at build time (glslang: gl_PerVertex, an own
// push constant block, early returns; spirv-as: naga's form with Position as its own variable), for SPIR-V 1.0 and
// 1.5, and runs spirv-val (Vulkan rules) on every result. Usage:
//   pm_spirv_tests <dir of test .spv> <spirv-val.exe> <out dir>
//   pm_spirv_tests --dir <dir> <spirv-val.exe>     patch + validate every *.spv in a folder (shaders dumped from a game)
#include "SpirvPatch.h"

#include <Windows.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
	int g_fail = 0, g_pass = 0;
	void Check(bool ok, const std::string& what)
	{
		std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
		std::fflush(stdout);
		ok ? ++g_pass : ++g_fail;
	}

	std::vector<std::uint32_t> Load(const fs::path& p)
	{
		std::ifstream f(p, std::ios::binary);
		std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
		std::vector<std::uint32_t> w(b.size() / 4);
		if (!w.empty()) std::memcpy(w.data(), b.data(), w.size() * 4);
		return w;
	}
	void Save(const fs::path& p, const std::vector<std::uint32_t>& w)
	{
		std::ofstream f(p, std::ios::binary);
		f.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
	}

	int Run(const std::wstring& cmd)
	{
		STARTUPINFOW        si{ sizeof(si) };
		PROCESS_INFORMATION pi{};
		std::wstring        c = cmd;
		if (!CreateProcessW(nullptr, c.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return -1;
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 1;
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		return static_cast<int>(code);
	}
	int Validate(const fs::path& val, const fs::path& spv, const char* env)
	{
		return Run(L"\"" + val.wstring() + L"\" --target-env " + std::wstring(env, env + std::strlen(env)) + L" \"" + spv.wstring() + L"\"");
	}
	const char* EnvFor(std::uint32_t version) { return version >= 0x00010500 ? "vulkan1.2" : version >= 0x00010300 ? "vulkan1.1" : "vulkan1.0"; }
}

int main(int argc, char** argv)
{
	if (argc >= 4 && std::string(argv[1]) == "--dir") {
		const fs::path dir = argv[2], val = argv[3];
		for (const auto& e : fs::directory_iterator(dir)) {
			if (e.path().extension() != ".spv" || e.path().stem().string().ends_with(".patched")) continue;
			const auto w = Load(e.path());
			std::vector<std::uint32_t> out;
			pm::spirv::PatchInfo info;
			std::string why;
			const bool ok = pm::spirv::PatchPositionOutput(w.data(), w.size(), nullptr, 0, out, info, why);
			if (!ok) {
				std::printf("skip %s: %s\n", e.path().filename().string().c_str(), why.c_str());
				continue;
			}
			const fs::path o = dir / (e.path().stem().string() + ".patched.spv");
			Save(o, out);
			Check(Validate(val, o, EnvFor(w[1])) == 0, e.path().filename().string() + " patched validates");
		}
		std::printf("%d passed, %d failed\n", g_pass, g_fail);
		return g_fail ? 1 : 0;
	}
	if (argc < 4) {
		std::printf("usage: pm_spirv_tests <spv dir> <spirv-val> <out dir>\n");
		return 2;
	}
	const fs::path in = argv[1], val = argv[2], outDir = argv[3];
	fs::create_directories(outDir);
	struct Case
	{
		const char* file;
		const char* entry;
		bool        expect, member, appended;
		std::uint32_t offset;
		int         returns;
	};
	const Case cases[] = {
		{ "basic10.spv", "main", true, true, false, 0, 1 },
		{ "basic15.spv", "main", true, true, false, 0, 1 },
		{ "pushret10.spv", "main", true, true, true, 80, 2 },
		{ "pushret15.spv", "main", true, true, true, 80, 2 },
		{ "naga10.spv", "vs_main", true, false, false, 0, 1 },
		{ "naga10.spv", nullptr, true, false, false, 160, 1 },
		{ "naga10.spv", "fs_main", false, false, false, 0, 0 },
		{ "nopos10.spv", "main", false, false, false, 0, 0 },
	};
	for (const Case& k : cases) {
		const auto w = Load(in / k.file);
		const std::string tag = std::string(k.file) + " / " + (k.entry ? k.entry : "(first)") + " @" + std::to_string(k.offset);
		if (w.size() < 5) {
			Check(false, tag + ": input missing");
			continue;
		}
		Check(Validate(val, in / k.file, EnvFor(w[1])) == 0, tag + ": input validates");
		Check(pm::spirv::HasVertexEntry(w.data(), w.size(), k.entry) == (k.expect || std::string(k.file).starts_with("nopos")), tag + ": HasVertexEntry");
		std::vector<std::uint32_t> out;
		pm::spirv::PatchInfo info;
		std::string why;
		const bool ok = pm::spirv::PatchPositionOutput(w.data(), w.size(), k.entry, k.offset, out, info, why);
		Check(ok == k.expect, tag + (ok ? ": patched" : ": refused (" + why + ")"));
		if (!ok || !k.expect) continue;
		Check(info.perVertexBlock == k.member && info.appendedToBlock == k.appended && info.epilogues == k.returns,
			tag + ": form (member " + std::to_string(info.perVertexBlock) + ", appended " + std::to_string(info.appendedToBlock) + ", returns " +
				std::to_string(info.epilogues) + ")");
		Check(out[3] > w[3], tag + ": id bound raised");
		const fs::path o = outDir / (std::string(k.file) + "." + (k.entry ? k.entry : "first") + std::to_string(k.offset) + ".patched.spv");
		Save(o, out);
		Check(Validate(val, o, EnvFor(w[1])) == 0, tag + ": patched validates");
	}
	std::printf("%d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
