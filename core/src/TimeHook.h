#pragma once
// Universal time control for games without an adapter (a "speed hack"): hooks the Windows clock APIs that games
// time their frames with (QueryPerformanceCounter, GetTickCount, GetTickCount64, timeGetTime) and returns scaled
// time. Game time = real time since the scale last changed x scale, accumulated, so it never jumps or runs backwards.
//
// Nothing is hooked until the first Enable(true). pm_core's own timing always uses the real clock (RealSeconds), and
// calls into the clock APIs from pm_core's module are answered with real time too.
#include <cstdint>

namespace pm::timehook
{
	// Installs the hooks on first use. Enable(false) returns to real speed (the hooks stay, running at scale 1).
	bool Enable(bool a_on);
	[[nodiscard]] bool Enabled();

	void               SetScale(double a_scale);  // slow motion / speed-up (1 = normal); kept while frozen
	[[nodiscard]] double Scale();
	void               SetFrozen(bool a_frozen);  // freeze = kFreezeScale
	[[nodiscard]] bool Frozen();
	void               Step(double a_gameSeconds);  // while frozen: run at scale 1 for this long (real time), then freeze again
	[[nodiscard]] bool Stepping();

	// The scale freezing uses: 0, or a tiny value for games that stall at exactly 0 (see Enable's log).
	void               SetFreezeScale(double a_scale);
	[[nodiscard]] double FreezeScale();

	// Call once per presented frame: feeds the stall watchdog (a game that stops presenting while slowed or frozen,
	// e.g. a spin-wait frame limiter, is put back to real speed after 3 s).
	void OnPresent();

	// The real (unhooked) clock, for photomode itself.
	[[nodiscard]] double        RealSeconds();
	[[nodiscard]] std::int64_t  RealQpc();
	[[nodiscard]] std::uint64_t HookedCalls();  // diagnostics: clock calls answered with scaled time
	[[nodiscard]] double        GameSeconds();  // the game's clock (seconds on the scaled timeline; real time before it engaged)
	void                        LogStatus();
}
