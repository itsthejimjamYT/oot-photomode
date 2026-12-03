// Crash reporter: logs fatal exceptions anywhere in the game process (module + offset + a rough call chain from
// the stack), and writes a minidump next to pm_core.dll when the fault is inside photomode. Exceptions are passed on
// untouched, so the game's own crash handling still runs.
#include "CrashLog.h"

#include "Log.h"

#include <Windows.h>
#include <DbgHelp.h>
#include <Psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <string>

namespace pm::crash
{
	namespace
	{
		std::wstring      g_dumpDir;
		HMODULE           g_self = nullptr;
		std::atomic<int>  g_logged{ 0 };
		std::atomic<bool> g_dumped{ false };
		thread_local bool t_probing = false;

		std::string Where(DWORD64 addr)
		{
			HMODULE mod = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(addr), &mod) || !mod)
				return std::format("0x{:X}", addr);
			char name[MAX_PATH]{};
			GetModuleBaseNameA(GetCurrentProcess(), mod, name, MAX_PATH);
			return std::format("{}+0x{:X}", name, addr - reinterpret_cast<DWORD64>(mod));
		}

		bool InModule(DWORD64 addr, HMODULE mod)
		{
			HMODULE m = nullptr;
			return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					   reinterpret_cast<LPCWSTR>(addr), &m) && m == mod;
		}

		bool IsFatal(DWORD code)
		{
			switch (code) {
			case EXCEPTION_ACCESS_VIOLATION:
			case EXCEPTION_ILLEGAL_INSTRUCTION:
			case EXCEPTION_STACK_OVERFLOW:
			case EXCEPTION_INT_DIVIDE_BY_ZERO:
			case EXCEPTION_PRIV_INSTRUCTION:
			case EXCEPTION_IN_PAGE_ERROR:
				return true;
			default:
				return false;
			}
		}

		LONG CALLBACK Handler(EXCEPTION_POINTERS* ep)
		{
			const auto* er = ep->ExceptionRecord;
			if (t_probing || !IsFatal(er->ExceptionCode) || g_logged.fetch_add(1) >= 8) return EXCEPTION_CONTINUE_SEARCH;
			const auto pc = reinterpret_cast<DWORD64>(er->ExceptionAddress);
			std::string line = std::format("CRASH? exception 0x{:08X} at {}", er->ExceptionCode, Where(pc));
			if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
				line += std::format(" ({} 0x{:X})", er->ExceptionInformation[0] == 0 ? "reading" : er->ExceptionInformation[0] == 1 ? "writing" : "executing",
					er->ExceptionInformation[1]);
			log::Write(line);
			// rough call chain: code addresses found on the stack (may include stale entries)
#if defined(_WIN64)
			const auto* sp = reinterpret_cast<const DWORD64*>(ep->ContextRecord->Rsp);
#else
			const auto* sp = reinterpret_cast<const DWORD*>(ep->ContextRecord->Esp);  // 32-bit build
#endif
			// Never read past the top of this thread's stack: a shallow thread (XAudio2's worker at start-up) has less than
			// 256 slots above its stack pointer, and faulting in here turned an exception the game handles itself into
			// a fatal one (Skyrim's start-up crash, "executing 0x0" then a fault in pm_core at a page boundary).
			const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
			const auto  base = reinterpret_cast<std::uintptr_t>(tib->StackBase), lim = reinterpret_cast<std::uintptr_t>(tib->StackLimit);
			const auto  at = reinterpret_cast<std::uintptr_t>(sp);
			const int   slots = at >= lim && at < base ? static_cast<int>(std::min<std::uintptr_t>(256, (base - at) / sizeof(*sp))) : 0;
			std::string chain = "  stack:";
			int found = 0;
			for (int i = 0; i < slots && found < 12; ++i) {
				MEMORY_BASIC_INFORMATION mbi{};
				const DWORD64 v = static_cast<DWORD64>(sp[i]);
				if (v < 0x10000 || !VirtualQuery(reinterpret_cast<LPCVOID>(v), &mbi, sizeof(mbi))) continue;
				if (!(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) continue;
				chain += " " + Where(v);
				++found;
			}
			log::Write(chain);

			bool ours = InModule(pc, g_self);
			for (int i = 0; i < std::min(64, slots) && !ours; ++i) ours = InModule(sp[i], g_self);
			if (ours && !g_dumped.exchange(true)) {
				const auto path = g_dumpDir + L"\\pm_core_crash.dmp";
				HANDLE     f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
				if (f != INVALID_HANDLE_VALUE) {
					MINIDUMP_EXCEPTION_INFORMATION mei{ GetCurrentThreadId(), ep, FALSE };
					MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
						static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo), &mei, nullptr, nullptr);
					CloseHandle(f);
					log::Write("  photomode is involved: minidump written to pm_core_crash.dmp");
				}
			}
			return EXCEPTION_CONTINUE_SEARCH;
		}
	}

	void SetProbing(bool a_probing) { t_probing = a_probing; }

	void Install(HMODULE a_self, const std::wstring& a_dumpDir)
	{
		g_self = a_self;
		g_dumpDir = a_dumpDir;
		AddVectoredExceptionHandler(0, &Handler);  // last in line: the game's own handlers see it first
		// a fast-fail (e.g. a CRT security check) skips exception handlers; at least note how the process ended
		std::atexit([] { log::Write("process exiting normally (atexit)"); });
	}
}

// ---- hang watch: when the game stops presenting, log where every thread is (module + offset), once ----
#include <TlHelp32.h>
#include <Psapi.h>
#include <atomic>
#include <format>
#include <thread>
#include "Log.h"

namespace pm::crash
{
	namespace
	{
		std::atomic<ULONGLONG> g_lastFrame{ 0 };
		std::atomic<bool>      g_watching{ false };

		std::string WhereAt(DWORD64 pc)
		{
			HMODULE m = nullptr;
			char    name[MAX_PATH]{};
			if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(pc), &m) && m &&
				GetModuleBaseNameA(GetCurrentProcess(), m, name, MAX_PATH))
				return std::format("{}+0x{:X}", name, pc - reinterpret_cast<DWORD64>(m));
			return std::format("0x{:X}", pc);
		}

		void DumpThreads()
		{
			const DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
			HANDLE      snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snap == INVALID_HANDLE_VALUE) return;
			THREADENTRY32 te{ sizeof(te) };
			int           n = 0;
			for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
				if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
				HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
				if (!t) continue;
				std::string line;
				bool        ours = false;
				if (SuspendThread(t) != static_cast<DWORD>(-1)) {
					CONTEXT c{};
					c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
					if (GetThreadContext(t, &c)) {
#ifndef _WIN64
						// 32-bit: the instruction, then the frame-pointer chain (frames without one are skipped)
						line = WhereAt(c.Eip) + " < ";
						ours = line.starts_with("pm_core");
						for (DWORD ebp = c.Ebp, i = 0; i < 28 && ebp && !IsBadReadPtr(reinterpret_cast<void*>(ebp), 8); ++i) {
							const DWORD ret = reinterpret_cast<DWORD*>(ebp)[1];
							const DWORD next = reinterpret_cast<DWORD*>(ebp)[0];
							if (!ret) break;
							const std::string w = WhereAt(ret);
							ours |= w.starts_with("pm_core");
							line += w + " < ";
							if (next <= ebp) break;
							ebp = next;
						}
#else
						for (int i = 0; i < 28 && c.Rip; ++i) {
							const std::string w = WhereAt(c.Rip);
							ours |= w.starts_with("pm_core");
							line += w + " < ";
							DWORD64 base = 0;
							if (PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(c.Rip, &base, nullptr)) {
								void*   h = nullptr;
								DWORD64 est = 0;
								RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, f, &c, &h, &est, nullptr);
							} else {  // a leaf: the return address is on top of the stack
								if (IsBadReadPtr(reinterpret_cast<void*>(c.Rsp), 8)) break;
								c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
								c.Rsp += 8;
							}
						}
#endif
					}
					ResumeThread(t);
				}
				CloseHandle(t);
				// every thread inside photomode or a graphics module, and the first few others
				const bool gfx = line.find("dxgi") != std::string::npos || line.find("d3d12") != std::string::npos || line.find("D3D12") != std::string::npos ||
								 line.find("nvwgf") != std::string::npos || line.find("sl.") != std::string::npos || line.find("nvngx") != std::string::npos ||
								 line.find("NVNGX") != std::string::npos;
				if (ours || gfx || n++ < 6) log::Info("hang: thread {}{}: {}", te.th32ThreadID, ours ? " [photomode]" : gfx ? " [graphics]" : "", line);
			}
			CloseHandle(snap);
		}
	}

	void FrameTick()
	{
		g_lastFrame = GetTickCount64();
		if (g_watching.exchange(true)) return;
		std::thread([] {
			for (;;) {
				Sleep(1000);
				const ULONGLONG last = g_lastFrame.load();
				if (last && GetTickCount64() - last > 8000) {
					log::Info("hang: no frame for 8 s; where the threads are:");
					DumpThreads();
					g_lastFrame = 0;  // once (until frames come back)
				}
			}
		}).detach();
	}
}
