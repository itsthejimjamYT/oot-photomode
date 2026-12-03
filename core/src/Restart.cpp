// "Restart Game": start the game again with photomode loaded from its very first instruction, then end this one.
// For features that must see the game start (the universal camera patches shaders as they are created; Vulkan
// needs the device creation), after a normal late attach. The new process gets the same exe, command line,
// working folder and environment (Steam's variables included, so Steam games don't bounce through Steam).
#include "Restart.h"

#include "Log.h"

#include <Windows.h>

#include <string>

namespace pm
{
	bool RestartGameWithPhotomode()
	{
		wchar_t exe[MAX_PATH]{}, dll[MAX_PATH]{}, cwd[MAX_PATH]{};
		HMODULE self = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&RestartGameWithPhotomode), &self);
		if (!GetModuleFileNameW(nullptr, exe, MAX_PATH) || !self || !GetModuleFileNameW(self, dll, MAX_PATH)) return false;
		GetCurrentDirectoryW(MAX_PATH, cwd);
		std::wstring cmd = GetCommandLineW();

		STARTUPINFOW        si{ sizeof(si) };
		PROCESS_INFORMATION pi{};
		if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, CREATE_SUSPENDED, nullptr, cwd, &si, &pi)) {
			log::Info("restart: couldn't start {} (error {})", "the game", GetLastError());
			return false;
		}
		// load pm_core in the new process while its main thread is still suspended
		bool         ok = false;
		const SIZE_T bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
		if (void* mem = VirtualAllocEx(pi.hProcess, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {
			if (WriteProcessMemory(pi.hProcess, mem, dll, bytes, nullptr)) {
				auto* load = reinterpret_cast<LPTHREAD_START_ROUTINE>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW")));
				if (HANDLE t = CreateRemoteThread(pi.hProcess, nullptr, 0, load, mem, 0, nullptr)) {
					ok = WaitForSingleObject(t, 15000) == WAIT_OBJECT_0;
					CloseHandle(t);
				}
			}
		}
		if (!ok) {
			log::Info("restart: couldn't load photomode into the new game process; leaving this one running");
			TerminateProcess(pi.hProcess, 1);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			return false;
		}
		log::Info("restart: the game starts again (pid {}) with photomode loaded; this one ends now", pi.dwProcessId);
		ResumeThread(pi.hThread);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		TerminateProcess(GetCurrentProcess(), 0);  // (not ExitProcess: no save-on-exit, no "are you sure" dialogs)
		return true;
	}
}
