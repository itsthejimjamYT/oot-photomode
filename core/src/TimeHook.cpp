#include "TimeHook.h"

#include "Log.h"

#include <MinHook.h>
#include <Windows.h>
#include <Psapi.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#pragma intrinsic(_ReturnAddress)

namespace pm::timehook
{
	namespace
	{
		using QpcFn = BOOL(WINAPI*)(LARGE_INTEGER*);
		using TickFn = DWORD(WINAPI*)();
		using Tick64Fn = ULONGLONG(WINAPI*)();

		// one hooked export (kernel32 and kernelbase may each have their own copy)
		struct Slot
		{
			void* target = nullptr;
			void* original = nullptr;
		};
		Slot g_qpc[2], g_tick[2], g_tick64[2], g_timeGetTime;

		QpcFn    g_realQpc = nullptr;  // never hooked: resolved before hooking, through the trampoline afterwards
		TickFn   g_realTick = nullptr;
		Tick64Fn g_realTick64 = nullptr;
		TickFn   g_realTimeGetTime = nullptr;
		double   g_freq = 1.0;

		// The mapping real QPC -> game seconds: piecewise linear, one segment per scale change.
		// game(q) = anchorGame + (q - anchorReal)/freq * scale, and after stepEnd (a step) it continues at postScale.
		struct Params
		{
			std::int64_t anchorReal = 0;
			double       anchorGame = 0.0;
			double       scale = 1.0;
			std::int64_t stepEnd = 0;  // 0 = no step running
			double       postScale = 0.0;
		};
		SRWLOCK g_lock = SRWLOCK_INIT;
		Params  g_p;
		// Clock values when the scaled timeline started (it starts equal to real time, so nothing jumps).
		std::int64_t g_baseQpc = 0;
		std::uint64_t g_baseTick = 0;  // GetTickCount64 base; GetTickCount = its low 32 bits
		DWORD         g_baseTimeGetTime = 0;

		std::atomic<bool>   g_installed{ false };
		std::atomic<bool>   g_enabled{ false };
		std::atomic<bool>   g_engaged{ false };  // the timeline has left real time (scale != 1 at least once)
		std::atomic<bool>   g_frozen{ false };
		std::atomic<double> g_userScale{ 1.0 };
		std::atomic<double> g_freezeScale{ 0.0 };
		std::atomic<std::uint64_t> g_calls{ 0 };
		std::atomic<std::int64_t>  g_lastPresent{ 0 };
		std::mutex          g_writeLock;  // serialises scale changes

		std::uintptr_t g_selfBase = 0, g_selfEnd = 0;  // pm_core's own image
		thread_local int t_depth = 0;  // kernel32's export may call kernelbase's: answer the outermost call only

		std::int64_t QpcNow()
		{
			LARGE_INTEGER c;
			(g_realQpc ? g_realQpc : &QueryPerformanceCounter)(&c);
			return c.QuadPart;
		}

		double GameSeconds(const Params& p, std::int64_t q)
		{
			if (p.stepEnd && q >= p.stepEnd) {
				return p.anchorGame + static_cast<double>(p.stepEnd - p.anchorReal) / g_freq * p.scale +
					static_cast<double>(q - p.stepEnd) / g_freq * p.postScale;
			}
			return p.anchorGame + static_cast<double>(q - p.anchorReal) / g_freq * p.scale;
		}

		double GameNow(std::int64_t q)
		{
			AcquireSRWLockShared(&g_lock);
			const double s = GameSeconds(g_p, q);
			ReleaseSRWLockShared(&g_lock);
			return s;
		}

		// Re-anchor at "now" with a new scale (optionally a step: scale for N real ticks, then postScale).
		void Apply(double scale, std::int64_t stepTicks = 0, double postScale = 0.0)
		{
			const std::int64_t q = QpcNow();
			AcquireSRWLockExclusive(&g_lock);
			if (!g_engaged.load()) {
				// leave real time here: every clock starts its scaled run from its own current value
				g_baseQpc = q;
				g_baseTick = g_realTick64 ? g_realTick64() : GetTickCount64();
				g_baseTimeGetTime = g_realTimeGetTime ? g_realTimeGetTime() : 0;
				g_p = Params{ q, 0.0, 1.0, 0, 0.0 };
			}
			const double game = GameSeconds(g_p, q);
			g_p = Params{ q, game, scale, stepTicks > 0 ? q + stepTicks : 0, postScale };
			g_engaged = true;
			ReleaseSRWLockExclusive(&g_lock);
		}

		double CurrentTarget() { return g_frozen ? g_freezeScale.load() : (g_enabled ? g_userScale.load() : 1.0); }

		bool FromSelf(void* ret)
		{
			const auto a = reinterpret_cast<std::uintptr_t>(ret);
			return a >= g_selfBase && a < g_selfEnd;
		}

		struct Guard
		{
			bool outer;
			Guard() : outer(t_depth++ == 0) {}
			~Guard() { --t_depth; }
		};

		template <class F>
		F Orig(const Slot& s) { return reinterpret_cast<F>(s.original); }

		// Who reads the clock. A call site is (return address, its caller): games often read the clock through one tiny
		// wrapper (Skyrim SE: SkyrimSE.exe+0xCE43D0), so the return address alone can't tell the frame timer from a limiter.
		//   scaled  - the game: gets game time
		//   system  - GPU drivers, graphics/audio runtimes, Windows itself (by return address): always real time, their
		//             timeouts and pacing must not stop
		//   pacing  - a spin-wait (hundreds of thousands of reads a second, e.g. a frame limiter busy-waiting for the next
		//             frame): real time too, otherwise a frozen clock never lets the next frame start
		enum Cls : int { kUnknown, kScaled, kSystem, kPacing };
		struct Site
		{
			std::atomic<std::uint64_t> key{ 0 };
			void*                      ret = nullptr;
			void*                      caller = nullptr;  // nullptr: the return-address entry (module classification)
			std::atomic<std::uint64_t> n{ 0 };
			std::atomic<int>           cls{ kUnknown };
			std::uint64_t              watchN = 0, statN = 0;  // owned by the watchdog / LogStatus
		};
		constexpr std::size_t kSites = 2048;
		Site g_sites[kSites];
		void* const kNoCaller = reinterpret_cast<void*>(1);  // the stack walk didn't find the caller

		Site* Find(void* ret, void* caller)
		{
			std::uint64_t key = reinterpret_cast<std::uintptr_t>(ret) * 0x9E3779B97F4A7C15ULL ^ (reinterpret_cast<std::uintptr_t>(caller) + 0x632BE59BD9B4E019ULL) * 0xC2B2AE3D27D4EB4FULL;
			key |= 1;
			const auto h = static_cast<std::size_t>(key >> 53);
			for (std::size_t i = 0; i < 16; ++i) {
				Site&         s = g_sites[(h + i) & (kSites - 1)];
				std::uint64_t cur = s.key.load(std::memory_order_acquire);
				if (!cur) {
					s.ret = ret;  // harmless if another thread wins the slot: these are only read for logging
					s.caller = caller;
					if (s.key.compare_exchange_strong(cur, key)) cur = key;
				}
				if (cur == key) return &s;
			}
			return nullptr;  // table full
		}

		int Classify(void* a)
		{
			HMODULE m = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a), &m))
				return kScaled;  // generated code: the game's
			wchar_t path[MAX_PATH]{};
			GetModuleFileNameW(m, path, MAX_PATH);
			std::wstring p(path);
			for (auto& ch : p) ch = static_cast<wchar_t>(towlower(ch));
			if (p.find(L"\\driverstore\\") != std::wstring::npos) return kSystem;
			const std::wstring base = p.substr(p.find_last_of(L'\\') + 1);
			static constexpr const wchar_t* kSystemDlls[] = { L"d3d11.dll", L"d3d12.dll", L"d3d12core.dll", L"dxgi.dll", L"d3d9.dll", L"dxcore.dll",
				L"d3d10warp.dll", L"nvapi64.dll", L"xaudio2_9.dll", L"xaudio2_8.dll", L"xaudio2_7.dll", L"dsound.dll", L"mmdevapi.dll", L"audioses.dll",
				L"ntdll.dll", L"kernelbase.dll", L"kernel32.dll", L"user32.dll", L"win32u.dll", L"gdi32.dll", L"gdi32full.dll", L"combase.dll",
				L"rpcrt4.dll", L"ws2_32.dll", L"mswsock.dll", L"winhttp.dll", L"wininet.dll", L"dwmapi.dll", L"gameoverlayrenderer64.dll",
				L"steamclient64.dll", L"steam_api64.dll", L"dinput8.dll", L"xinput1_4.dll", L"xinput1_3.dll" };
			for (const wchar_t* s : kSystemDlls)
				if (base == s) return kSystem;
			return kScaled;
		}

		// counts the call; true = answer this caller with real time
		bool RealFor(void* ret)
		{
			g_calls.fetch_add(1, std::memory_order_relaxed);
			if (Site* s = Find(ret, nullptr)) {
				s->n.fetch_add(1, std::memory_order_relaxed);
				int c = s->cls.load(std::memory_order_relaxed);
				if (c == kUnknown) {
					int expected = kUnknown;
					s->cls.compare_exchange_strong(expected, Classify(ret));
					c = s->cls.load();
				}
				if (c == kSystem) return true;
			}
			// the game: which code is asking (one frame above the return address)
			void*        frames[16];
			const USHORT nf = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
			void*        caller = kNoCaller;
			for (USHORT k = 0; k + 1 < nf; ++k)
				if (frames[k] == ret) {
					caller = frames[k + 1];
					break;
				}
			Site* s = Find(ret, caller);
			if (!s) return false;  // table full: scaled
			s->n.fetch_add(1, std::memory_order_relaxed);
			int expected = kUnknown;
			s->cls.compare_exchange_strong(expected, kScaled);
			return s->cls.load(std::memory_order_relaxed) == kPacing;
		}

		std::string Name(void* a)
		{
			if (a == kNoCaller) return "unknown caller";
			HMODULE m = nullptr;
			char    name[MAX_PATH] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCSTR>(a), &m))
				GetModuleBaseNameA(GetCurrentProcess(), m, name, MAX_PATH);
			return std::format("{}+0x{:X}", name, reinterpret_cast<std::uintptr_t>(a) - reinterpret_cast<std::uintptr_t>(m));
		}
		std::string SiteName(const Site& s) { return s.caller ? Name(s.ret) + " called from " + Name(s.caller) : Name(s.ret); }

		// ---- the hooks ----
		BOOL WINAPI HookQpc(int i, LARGE_INTEGER* out, void* ret)
		{
			Guard g;
			const BOOL ok = Orig<QpcFn>(g_qpc[i])(out);
			if (!ok || !out || !g.outer || !g_engaged.load(std::memory_order_relaxed) || FromSelf(ret)) return ok;
			if (RealFor(ret)) return ok;
			out->QuadPart = g_baseQpc + static_cast<std::int64_t>(std::floor(GameNow(out->QuadPart) * g_freq));
			return ok;
		}
		BOOL WINAPI HookQpc0(LARGE_INTEGER* out) { return HookQpc(0, out, _ReturnAddress()); }
		BOOL WINAPI HookQpc1(LARGE_INTEGER* out) { return HookQpc(1, out, _ReturnAddress()); }

		std::uint64_t GameTick64()
		{
			return g_baseTick + static_cast<std::uint64_t>(std::floor(GameNow(QpcNow()) * 1000.0));
		}
		ULONGLONG WINAPI HookTick64(int i, void* ret)
		{
			Guard g;
			if (!g.outer || !g_engaged.load(std::memory_order_relaxed) || FromSelf(ret)) return Orig<Tick64Fn>(g_tick64[i])();
			if (RealFor(ret)) return Orig<Tick64Fn>(g_tick64[i])();
			return GameTick64();
		}
		ULONGLONG WINAPI HookTick64_0() { return HookTick64(0, _ReturnAddress()); }
		ULONGLONG WINAPI HookTick64_1() { return HookTick64(1, _ReturnAddress()); }
		DWORD WINAPI HookTick(int i, void* ret)
		{
			Guard g;
			if (!g.outer || !g_engaged.load(std::memory_order_relaxed) || FromSelf(ret)) return Orig<TickFn>(g_tick[i])();
			if (RealFor(ret)) return Orig<TickFn>(g_tick[i])();
			return static_cast<DWORD>(GameTick64());
		}
		DWORD WINAPI HookTick0() { return HookTick(0, _ReturnAddress()); }
		DWORD WINAPI HookTick1() { return HookTick(1, _ReturnAddress()); }
		DWORD WINAPI HookTimeGetTime()
		{
			void* ret = _ReturnAddress();
			Guard g;
			if (!g.outer || !g_engaged.load(std::memory_order_relaxed) || FromSelf(ret)) return Orig<TickFn>(g_timeGetTime)();
			if (RealFor(ret)) return Orig<TickFn>(g_timeGetTime)();
			return g_baseTimeGetTime + static_cast<DWORD>(static_cast<std::uint64_t>(std::floor(GameNow(QpcNow()) * 1000.0)));
		}

		bool HookOne(Slot& s, void* target, void* detour, const char* name)
		{
			if (!target) return false;
			for (const Slot* other : { &g_qpc[0], &g_qpc[1], &g_tick[0], &g_tick[1], &g_tick64[0], &g_tick64[1], &g_timeGetTime }) {
				if (other != &s && other->target == target) return false;  // forwarder: same function, already hooked
			}
			MH_STATUS st = MH_CreateHook(target, detour, &s.original);
			if (st == MH_OK) st = MH_EnableHook(target);
			if (st != MH_OK) {
				log::Info("universal time: hook {} failed: {}", name, MH_StatusToString(st));
				s.original = nullptr;
				return false;
			}
			s.target = target;
			return true;
		}

		void Watchdog()
		{
			for (;;) {
				Sleep(250);
				// spin-waits: a scaled call site reading the clock more than 500k times a second gets the real clock from now on
				for (auto& s : g_sites) {
					if (!s.key.load() || !s.caller) continue;  // only (return address, caller) sites are judged
					const std::uint64_t n = s.n.load(), d = n - s.watchN;
					s.watchN = n;
					if (d > 125000 && s.cls.load() == kScaled) {  // > 500k reads a second
						s.cls = kPacing;
						log::Info("universal time: {} reads the clock {}k times a second (a spin-wait, e.g. a frame limiter): it gets the real clock so frames keep coming while the game clock is frozen or slowed",
							SiteName(s), d * 4 / 1000);
					}
				}
				if (!g_engaged || CurrentTarget() >= 0.5) continue;
				const std::int64_t last = g_lastPresent.load();
				if (last && static_cast<double>(QpcNow() - last) / g_freq > 3.0) {
					log::Info("universal time: the game stopped presenting frames while time was scaled to {:.4g}; back to real speed. "
							  "This game doesn't tolerate a stopped clock (spin-wait limiter or a loading screen)",
						CurrentTarget());
					if (g_freezeScale.load() < 0.0005) {
						// first try: not a dead stop but 1/500 speed (a 5 s wait in the game = 2.5 ms of game time): most
						// frame pacers keep presenting with that, and the picture is as good as frozen for a photo
						g_freezeScale = 0.002;
						log::Info("universal time: trying a nearly stopped clock (x0.002) for this game instead");
						g_lastPresent = QpcNow();
						std::scoped_lock l(g_writeLock);
						Apply(CurrentTarget());
					} else {
						g_frozen = false;
						g_userScale = 1.0;
						std::scoped_lock l(g_writeLock);
						Apply(1.0);
					}
				}
			}
		}

		bool Install()
		{
			MH_STATUS init = MH_Initialize();
			if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) {
				log::Info("universal time: MinHook init failed");
				return false;
			}
			HMODULE self = nullptr;
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCWSTR>(&Install), &self);
			MODULEINFO mi{};
			if (self && GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof(mi))) {
				g_selfBase = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
				g_selfEnd = g_selfBase + mi.SizeOfImage;
			}
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			g_freq = static_cast<double>(f.QuadPart);

			HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
			HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
			HMODULE wmm = LoadLibraryW(L"winmm.dll");  // stays loaded; games that use timeGetTime get the same module
			auto    proc = [](HMODULE m, const char* n) { return m ? reinterpret_cast<void*>(GetProcAddress(m, n)) : nullptr; };

			int n = 0;
			n += HookOne(g_qpc[0], proc(k32, "QueryPerformanceCounter"), reinterpret_cast<void*>(&HookQpc0), "kernel32 QueryPerformanceCounter");
			n += HookOne(g_qpc[1], proc(kb, "QueryPerformanceCounter"), reinterpret_cast<void*>(&HookQpc1), "kernelbase QueryPerformanceCounter");
			n += HookOne(g_tick[0], proc(k32, "GetTickCount"), reinterpret_cast<void*>(&HookTick0), "kernel32 GetTickCount");
			n += HookOne(g_tick[1], proc(kb, "GetTickCount"), reinterpret_cast<void*>(&HookTick1), "kernelbase GetTickCount");
			n += HookOne(g_tick64[0], proc(k32, "GetTickCount64"), reinterpret_cast<void*>(&HookTick64_0), "kernel32 GetTickCount64");
			n += HookOne(g_tick64[1], proc(kb, "GetTickCount64"), reinterpret_cast<void*>(&HookTick64_1), "kernelbase GetTickCount64");
			n += HookOne(g_timeGetTime, proc(wmm, "timeGetTime"), reinterpret_cast<void*>(&HookTimeGetTime), "winmm timeGetTime");

			// real clocks: the innermost hooked copy's trampoline (kernel32's export just jumps to kernelbase's)
			g_realQpc = Orig<QpcFn>(g_qpc[1].original ? g_qpc[1] : g_qpc[0]);
			g_realTick64 = Orig<Tick64Fn>(g_tick64[1].original ? g_tick64[1] : g_tick64[0]);
			g_realTick = Orig<TickFn>(g_tick[1].original ? g_tick[1] : g_tick[0]);
			g_realTimeGetTime = Orig<TickFn>(g_timeGetTime);
			if (!g_realQpc) {
				log::Info("universal time: QueryPerformanceCounter could not be hooked; universal time is unavailable");
				return false;
			}
			std::thread(Watchdog).detach();
			log::Info("universal time: {} clock hooks installed (QPC{}{}{}{}), freeze scale {}", n, g_qpc[1].original ? " x2" : "",
				g_tick[0].original || g_tick[1].original ? ", GetTickCount" : "", g_tick64[0].original || g_tick64[1].original ? ", GetTickCount64" : "",
				g_timeGetTime.original ? ", timeGetTime" : "", g_freezeScale.load());
			return true;
		}

		void Retarget(const char* why)
		{
			std::scoped_lock l(g_writeLock);
			if (!g_installed) return;
			const double s = CurrentTarget();
			Apply(s);
			g_lastPresent = QpcNow();  // a fresh watchdog window: the game has 3 s to present a frame at this speed
			log::Info("universal time: {} -> game clock x{:.4g}", why, s);
		}
	}

	bool Enable(bool on)
	{
		if (on && !g_installed) {
			static std::mutex m;
			std::scoped_lock  l(m);
			if (!g_installed) {
				if (!Install()) return false;
				g_installed = true;
			}
		}
		if (g_enabled.exchange(on) == on) return true;
		if (!on) {
			g_frozen = false;
			g_userScale = 1.0;
		}
		log::Info("universal time {}", on ? "ENGAGED (scaling the game's clock; no adapter has time control)" : "off (game clock at real speed)");
		if (g_engaged || on) Retarget(on ? "enabled" : "disabled");
		return true;
	}

	bool Enabled() { return g_enabled; }

	void SetScale(double s)
	{
		s = std::max(0.0, s);
		if (g_userScale.exchange(s) == s || !g_enabled) return;
		if (!g_frozen) Retarget("time scale");
	}
	double Scale() { return g_userScale; }

	void SetFrozen(bool f)
	{
		if (!g_enabled || g_frozen.exchange(f) == f) return;
		Retarget(f ? "freeze" : "unfreeze");
	}
	bool Frozen() { return g_enabled && g_frozen; }

	void Step(double seconds)
	{
		if (!g_enabled || !g_installed) return;
		std::scoped_lock l(g_writeLock);
		const auto ticks = static_cast<std::int64_t>(std::llround(std::max(0.0, seconds) * g_freq));
		const double post = CurrentTarget();
		Apply(1.0, std::max<std::int64_t>(1, ticks), post);
		log::Info("universal time: step {:.4f} s at x1, then x{:.4g}", seconds, post);
	}

	bool Stepping()
	{
		if (!g_installed) return false;
		AcquireSRWLockShared(&g_lock);
		const std::int64_t end = g_p.stepEnd;
		ReleaseSRWLockShared(&g_lock);
		return end && QpcNow() < end;
	}

	void SetFreezeScale(double s)
	{
		g_freezeScale = std::clamp(s, 0.0, 0.1);
		if (g_frozen && g_enabled) Retarget("freeze scale");
	}
	double FreezeScale() { return g_freezeScale; }

	void OnPresent()
	{
		if (g_engaged.load(std::memory_order_relaxed)) g_lastPresent = QpcNow();
	}

	std::int64_t RealQpc() { return QpcNow(); }
	double       RealSeconds()
	{
		static const double freq = [] {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return static_cast<double>(f.QuadPart);
		}();
		return static_cast<double>(QpcNow()) / freq;
	}
	std::uint64_t HookedCalls() { return g_calls; }

	double GameSeconds()
	{
		if (!g_engaged) return RealSeconds();
		return static_cast<double>(g_baseQpc) / g_freq + GameNow(QpcNow());
	}

	void LogStatus()
	{
		log::Info("universal time status: {}, installed {}, engaged {}, frozen {}, stepping {}, scale x{:.4g} (freeze x{:.4g}), real {:.3f} s, game {:.3f} s, {} scaled clock calls",
			g_enabled ? "on" : "off", g_installed.load(), g_engaged.load(), g_frozen.load(), Stepping(), CurrentTarget(), g_freezeScale.load(),
			RealSeconds(), GameSeconds(), g_calls.load());
		// busiest clock readers since the last status
		std::vector<std::pair<std::uint64_t, Site*>> top;
		static constexpr const char* kCls[] = { "?", "game", "system", "spin-wait" };
		for (auto& s : g_sites) {
			if (!s.key.load()) continue;
			const std::uint64_t n = s.n.load();
			if (s.caller || s.cls.load() == kSystem) top.emplace_back(n - s.statN, &s);  // game sites by caller, system by module
			s.statN = n;
		}
		std::sort(top.begin(), top.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
		for (std::size_t i = 0; i < std::min<std::size_t>(top.size(), 10); ++i)
			if (top[i].first) log::Info("  clock reader {} ({}): {} calls", SiteName(*top[i].second), kCls[std::clamp(top[i].second->cls.load(), 0, 3)], top[i].first);
	}
}
