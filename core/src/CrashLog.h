#pragma once
#include <Windows.h>

#include <string>

namespace pm::crash
{
	void Install(HMODULE a_self, const std::wstring& a_dumpDir);

	// Faults raised while this is set are expected (guarded memory probes) and are not reported.
	void SetProbing(bool a_probing);

	// Call once per presented frame: if frames then stop for 8 s, every thread's position is logged (hang diagnosis).
	void FrameTick();
}
