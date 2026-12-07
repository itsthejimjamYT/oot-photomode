#include "HookshotAdapter.h"

#include "Log.h"
#include "VkDepth.h"
#include "VkHook.h"
#include "logic/ScreenLights.h"

#include <Windows.h>
#include <shellapi.h>
#include <TlHelp32.h>
#include <intrin.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <initializer_list>
#include <optional>
#include <string>
#include <thread>
#include <map>
#include <mutex>
#include <vector>

// How it works. Hookshot keeps the game's memory ("guest" addresses) in one huge reservation; the game's code is
// compiled to native code that reads and writes it directly. The gameplay camera is found the way Hookshot's own free
// camera cheat finds it (host/hos_main.c, oot_gameplay_view):
//     singleton = [0x84ca6bc0]; manager = [singleton]; cameras = [manager + 40]; camera = [cameras]
//     view = [camera + 120]        (vtable 0x84c18a88: 3x4 float view matrix at +8, eye doubles at +96, target at +120)
//     lens = [camera + 0x80]       (vtable 0x84c18c70: fovy at +0xA0, sin / cos / tan of half of it at +0xA4 / A8 / AC,
//                                   aspect at +0xB0, dirty bytes at +8 and +9)
// The game rewrites both every frame, so writing them from outside loses the race. Instead the CPU's data breakpoints
// (debug registers) watch the matrix and the lens: right after the game's own write, our handler puts our values there,
// on the game's thread, before anything reads them.
#ifdef _WIN64
namespace pm::hookshot
{
	namespace
	{
		constexpr std::uint64_t kSingleton = 0x84ca6bc0ULL, kViewVtable = 0x84c18a88ULL, kLensVtable = 0x84c18c70ULL;
		constexpr std::uint64_t kGuestSize = 0x8000000000ULL;  // 512 GB
		constexpr double        kPi = 3.14159265358979323846, kDeg = kPi / 180.0;

		PmAdapterV1 g_adapter{};
		bool        g_is = false;
		std::uint8_t* g_base = nullptr;  // host address of guest 0

		std::atomic<std::uint64_t> g_view{ 0 }, g_lens{ 0 };  // guest addresses, 0 = not in gameplay
		std::atomic<bool>          g_free{ false }, g_fovOn{ false };
		std::atomic<float>         g_tan{ 0 };       // our lens: tan(half the vertical field of view)
		std::atomic<float>         g_gameTan{ 0 };   // the game's own, as it last wrote it
		std::atomic<std::uint64_t> g_hits{ 0 };
		// Tiles and sub-pixel offsets through the lens: the projection's offset (two floats after the aspect, in units of the
		// frame: 1 = one whole frame sideways) with the field of view divided by n shows tile (ix, iy) of an n x n grid.
		std::atomic<int>   g_tileN{ 1 }, g_tileX{ 0 }, g_tileY{ 0 };
		std::atomic<float> g_jitX{ 0 }, g_jitY{ 0 };  // clip units (2 = the whole frame)
		std::atomic<float> g_tileSignY{ -1.0F };       // which way iy runs in the game's projection (test knob: hk tiley)
		std::atomic<bool>  g_cullFovFix{ false };      // diagnostic A/B (`hk cullfov 0|1`): decouple lens+0xA0 from projection below ~6.3 deg V-FOV (restores spots but shifts shadow cascades)
		bool TileOn() { return g_tileN.load() > 1 || g_jitX.load() != 0 || g_jitY.load() != 0; }
		bool LensOn() { return g_fovOn.load() || g_tileN.load() > 1 || g_jitX.load() != 0 || g_jitY.load() != 0; }

		// Freeze. Hookshot measures each frame's real time and hands it to the game as its time step (host/nn_vi.c
		// realtime_step -> hos_frame_seconds_bits, a float in hookshot.exe's data, used with a frame rate cap above 60).
		// Stopping the clock only stalls Hookshot's frame pacing; instead that float is found (it is the one value in the
		// exe's data that follows the frame time, changing every frame) and replaced with almost nothing while frozen.
		std::atomic<float*> g_step{ nullptr };
		// The game's own copy of the step (60 x seconds, a float in its data, written by f_83b6ea90 and read by the rest of
		// the engine). Mode 1 freezes by replacing that one only; the frame clock (the other user of the host value) runs on.
		std::atomic<float*> g_guestStep{ nullptr };
		std::atomic<int>    g_stepMode{ 0 };
		std::atomic<float>  g_stepDrift{ 1e-4F };          // net seconds forwards per pair of frames while frozen
		std::atomic<std::uint64_t> g_freezeHits{ 0 };      // steps replaced since this freeze began
		std::atomic<int>    g_stepAlt{ 0 };
		std::atomic<int>    g_pulse{ 0 };
		// The game's own pause (f_80706be0): it ORs the 128-bit masks of its active pause requests into owner+1152 every frame
		// and hands that to the update functions, which skip what is paused. Ours is ORed in right after the game writes it.
		std::atomic<std::uint64_t> g_pauseOwner{ 0 };
		std::atomic<std::uint32_t> g_pauseBits[4]{};
		std::atomic<bool>          g_pauseOn{ false };
		std::atomic<ULONGLONG>     g_frozenUpdateUntil{ 0 };
		std::atomic<bool>          g_noWindowsEarly{ false };

		std::atomic<std::uint64_t> g_pauseHits{ 0 };
		std::atomic<int>           g_pauseOffIn{ 0 };  // presents until the pause bits come off after a freeze
		std::atomic<bool>          g_pauseAll{ false };
		std::atomic<bool>          g_noPutBack{ false };
		std::atomic<int>           g_gameBind{ 1 };  // held items bound to the hand bone the game's own way (ModelBind); hk gamebind 0 = wrist-follow only
		std::atomic<int>           g_strapFix{ 2 };  // test: hk strapfix 0 = off, 1 = solve ArmStrap world matrix, 2 = collapse strap to parent (default: removes spawn posts & raised pole)
		std::atomic<bool>          g_allowBossMusic{ false };  // test: hk bossmusic 1 = allow BattlePresentationParam (boss music) on spawned monsters
		std::atomic<int>           g_pendingMonsterSpawns{ 0 };  // count of photomode-spawned monsters currently initializing
		std::atomic<bool>          g_monsterMoveWakes{ true };  // test: hk monstermove 0 = a move keeps the hold (lab combo1: then the move never shows)
		// a spawned monster's AI (it walks, attacks Link, starts its battle music): the game's pause category word 1 bit 14 stops it
		// and leaves it drawn (found 2026-11-29 in the lab: DungeonBoss_Ganon's joints moved 0.24-0.85 m in 4 s with no mask or the
		// other candidate bits, 0.000 with this one alone). Held while a spawned monster is in the scene. It is a category of the
		// game's, so the level's own enemies stop too. NOT verified: whether the boss music still starts, every monster.
		std::atomic<std::uint64_t> g_monsterSeen{ 0 };
		std::atomic<bool>          g_monsterHoldOff{ false };  // test: hk monsterhold 0
		constexpr std::uint32_t    kMonsterBit1 = 0x4000;
		// set once a spawned monster is in the world, cleared when no monster is requested any more: the hold then stays on (it lapsed
		// every 1.5 s while the paused monster stopped the scene update that refreshed it)
		std::atomic<bool>          g_monsterInWorld{ false };
		// a pose, stance or head turn on a held monster needs its skeleton to update: the hold is lifted this long for it (lab fixes2:
		// Look at Camera did nothing on a held ReDead). The monster's AI runs in that time (it is put back where it was placed).
		std::atomic<ULONGLONG>     g_monsterLiftUntil{ 0 };
		bool MonsterHold()
		{
			const auto now = GetTickCount64();
			return !g_monsterHoldOff.load() && now >= g_monsterLiftUntil.load(std::memory_order_relaxed) &&
				now - g_monsterSeen.load(std::memory_order_relaxed) < 1500;
		}
		bool PauseMaskActive() { return g_pauseOn.load() || MonsterHold(); }  // test: spawned monsters are not put back when they drift
		std::atomic<bool>          g_hidePlayer{ false };
		static constexpr std::size_t kMaxPlayerSkeletons = 16;
		std::array<std::atomic<std::uint64_t>, kMaxPlayerSkeletons> g_playerSkeletons{};
		std::atomic<std::size_t>   g_playerSkeletonCount{ 0 };
		std::atomic<std::uint32_t> g_pauseSkip[4]{};  // test: bits taken out of the freeze mask (hk skip w0 w1 w2 w3)
		// The game breaks (later, on resume) when its camera moves while the clock is held under 1/8 frame. So while frozen the
		// clock is held completely still only while the camera is still; in frames where it moves, it gets the smallest safe
		// step (the world creeps only while flying).
		std::atomic<std::uint64_t> g_lastMove{ 0 };
		std::atomic<bool>          g_photoCapture{ false };  // a photo's frames are being captured (SetPhotoCapture)
		std::atomic<bool>          g_lensSampling{ false };  // photomode is moving the camera over the lens opening
		std::atomic<double>        g_moveEps{ 0.05 };  // metres (aperture blur moves the camera by less)
		std::atomic<bool>          g_stillHold{ true };
		std::atomic<int>           g_easeIn{ 30 };  // frozen frames at the safe step before the clock is held still (hk ease <n>)
		std::atomic<float>         g_stillStep{ 1e-5F };  // the held clock while the camera is still (hk stillstep <s>)
		std::atomic<float>         g_lastWritten{ 0 };  // (diagnostic: the last frozen step written)
		std::atomic<std::uint64_t> g_moveFrames{ 0 }, g_stillFrames{ 0 };  // test: the player's bit too (hides Link)
		std::atomic<std::uint64_t> g_watch{ 0 };  // test: a guest word whose readers / writers are recorded (hk watch)
		DWORD64                    g_watchRip[32]{};
		std::atomic<int>           g_watchN{ 0 };
		std::atomic<float>  g_tiny{ 1e-5F };   // test: the frozen step alternates forwards / backwards (no net time)
		float* StepTarget() { return g_stepMode.load() == 1 ? g_guestStep.load() : g_step.load(); }
		// Longshot hands the game no frame time: f_80706be0's step is then (byte [gfx+591] & 1 ? 30 : 60) / u32 [gfx+712]
		// frames, gfx = [[frame object+168]+32] (the divisor is 60 at a 60 fps cap; the game rewrites it every frame). The
		// freeze holds that divisor instead of a float: N = numerator / (60 x seconds).
		std::atomic<std::uint32_t*> g_div{ nullptr };
		bool g_longshot = false;  // (Longshot-only paths are kept away from Hookshot, whose build is verified as it is)
		std::atomic<std::uint32_t>  g_gameDiv{ 60 };  // the game's own value, put back when the freeze ends
		std::atomic<bool>           g_divRamp{ false };
		bool HasStep() { return StepTarget() || g_div.load(); }
		float  StepScale() { return g_stepMode.load() == 1 ? 60.0F : 1.0F; }
		std::atomic<bool>   g_frozen{ false };
		// wakeMonsters: the window also lifts the spawned-monster hold (only for an edit of a monster itself). Any other window
		// (a person's pose or face, a camera stop for look-at, lights, the hide scan) keeps monsters held: their AI ran in
		// those windows and they turned on Link (the user 2026-11-29: "moving and panning around causing monsters to unfreeze and
		// attack").
		void AllowFrozenUpdates(ULONGLONG milliseconds, bool wakeMonsters = false)
		{
			if (g_noWindowsEarly.load(std::memory_order_relaxed)) return;  // test: hk nowin 1
			if (!g_longshot) return;
			// not while a photo's frames are captured: a window lets the world run a little (a character's own blink, cloth), so
			// tiles shot either side of it don't match (the user 2026-11-29: Nabooru's eyelids "pop open and close a little",
			// lines across her face in an 8x8 tiled photo). The hide scan asked for one every few seconds.
			if (g_photoCapture.load(std::memory_order_relaxed)) return;
			if (wakeMonsters && g_frozen.load()) {
				const auto until = GetTickCount64() + milliseconds;
				auto previous = g_monsterLiftUntil.load();
				while (previous < until && !g_monsterLiftUntil.compare_exchange_weak(previous, until)) {}
			}
			if (!g_frozen.load()) {  // time runs: only a held monster needs the window (its skeleton is paused)
				if (!wakeMonsters) return;
				const auto until = GetTickCount64() + std::min<ULONGLONG>(milliseconds, 800);
				auto previous = g_monsterLiftUntil.load();
				while (previous < until && !g_monsterLiftUntil.compare_exchange_weak(previous, until)) {}
				return;
			}
			const auto until = GetTickCount64() + milliseconds;
			auto previous = g_frozenUpdateUntil.load();
			while (previous < until && !g_frozenUpdateUntil.compare_exchange_weak(previous, until)) {}
		}
		std::atomic<float>  g_frameDt{ 0 };  // seconds between presents, smoothed
		std::atomic<std::uint64_t> g_stepHits{ 0 };
		// Frozen = the step alternates +2.5 ms / -2.5 ms: no time passes on average. A step under about 1/480 s (1/8 of a 60th)
		// puts the game in a state that crashes it (a null list walk) as soon as the step is normal again, however gently it
		// comes back; 2.2 ms and up is safe, and the game takes steps backwards without complaint (tested 2026-11-11).
		std::atomic<float>  g_frozenStep{ 0.0022F };  // just above 1/8 of a 60th (0.002083 s), the smallest step the game survives
		std::atomic<float>  g_rampRate{ 1.5F };     // growth a frame when the freeze ends
		// After a freeze the step grows back over about 17 frames instead of jumping 800x in one (the game crashed on a
		// null pointer a frame after an instant unfreeze). 0 = no ramp running.
		std::atomic<float>  g_ramp{ 0 };

		SRWLOCK g_lock = SRWLOCK_INIT;
		double  g_pos[3]{};  // pm world: x, y, z (z up) = the game's x, z, y
		double  g_yaw = 0, g_pitch = 0, g_roll = 0;  // degrees
		float   g_matrix[12]{};
		float   g_lookAt[9]{};  // eye, target, up in the game's axes (view +56)
		double  g_eyeD[3]{}, g_atD[3]{};  // (view +96, +120)
		bool    g_matrixValid = false;

		bool SafeCopy(void* dst, const void* src, std::size_t n)
		{
			__try {
				std::memcpy(dst, src, n);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
		template <class T>
		T Rd(std::uint64_t guest)
		{
			T v{};
			if (g_base && guest && guest < kGuestSize - sizeof(T)) SafeCopy(&v, g_base + guest, sizeof(T));
			return v;
		}
		template <class T>
		void Wr(std::uint64_t guest, const T& v)
		{
			if (g_base && guest && guest < kGuestSize - sizeof(T)) SafeCopy(g_base + guest, &v, sizeof(T));
		}

		// the biggest reservation in the process is the guest address space
		void FindBase()
		{
			MEMORY_BASIC_INFORMATION m{};
			std::uintptr_t           addr = 0x10000, best = 0, cur = 0;
			std::uint64_t            bestSize = 0, curSize = 0;
			while (addr < 0x7FFFFFFF0000ULL && VirtualQuery(reinterpret_cast<void*>(addr), &m, sizeof m)) {
				const auto ab = reinterpret_cast<std::uintptr_t>(m.AllocationBase);
				if (m.State != MEM_FREE && ab) {
					if (ab == cur) curSize += m.RegionSize;
					else cur = ab, curSize = m.RegionSize;
					if (curSize > bestSize) bestSize = curSize, best = cur;
				}
				addr = reinterpret_cast<std::uintptr_t>(m.BaseAddress) + m.RegionSize;
			}
			if (bestSize < kGuestSize / 2) return;  // (not reserved yet: photomode loads before Hookshot sets its memory up)
			g_base = reinterpret_cast<std::uint8_t*>(best);
			log::Info("hookshot: guest memory at {:#x} ({:.0f} GB)", best, bestSize / 1073741824.0);
		}

		void Resolve()
		{
			std::uint64_t view = 0, lens = 0;
			if (const auto single = Rd<std::uint64_t>(kSingleton)) {
				const auto manager = Rd<std::uint64_t>(single);
				const auto cameras = Rd<std::uint64_t>(manager + 40);
				const auto camera = Rd<std::uint64_t>(cameras);
				// (no camera yet, at the title screen: reading guest address 0x78 / 0x80 faulted, which the crash log wrote up
				// as "CRASH?" with a minidump at every start, though the read is caught)
				view = camera ? Rd<std::uint64_t>(camera + 120) : 0;
				lens = camera ? Rd<std::uint64_t>(camera + 0x80) : 0;
				if (Rd<std::uint64_t>(view) != kViewVtable) view = 0;
				if (Rd<std::uint64_t>(lens) != kLensVtable) lens = 0;
				if (!view) lens = 0;
			}
			if (view != g_view.load() || lens != g_lens.load()) log::Info("hookshot: gameplay camera view {:#x} lens {:#x}", view, lens);
			g_view = view;
			g_lens = lens;
		}

		// ---- our values -----------------------------------------------------------------------------------------------
		void BuildMatrix()  // (g_lock held)
		{
			{
				static double lp[3]{}, ly = 1e9, lpi = 1e9;
				const double  d = std::abs(g_pos[0] - lp[0]) + std::abs(g_pos[1] - lp[1]) + std::abs(g_pos[2] - lp[2]);
				// (photomode's own lens sampling is not the user flying: it moves the camera a little every frame around one place)
				if (!g_lensSampling.load() && (d > g_moveEps.load() || std::abs(g_yaw - ly) > 0.05 || std::abs(g_pitch - lpi) > 0.05)) {
					g_lastMove = GetTickCount64();
					lp[0] = g_pos[0], lp[1] = g_pos[1], lp[2] = g_pos[2], ly = g_yaw, lpi = g_pitch;
				}
			}
			const double cp = std::cos(g_pitch * kDeg), sp = std::sin(g_pitch * kDeg), cy = std::cos(g_yaw * kDeg), sy = std::sin(g_yaw * kDeg);
			const double cr = std::cos(g_roll * kDeg), sr = std::sin(g_roll * kDeg);
			const double eye[3] = { g_pos[0], g_pos[2], g_pos[1] };  // the game's x, y (up), z
			const double fwd[3] = { cp * cy, sp, cp * sy }, right0[3] = { -sy, 0, cy }, up0[3] = { -sp * cy, cp, -sp * sy };
			double       axes[3][3];
			for (int i = 0; i < 3; ++i) {
				axes[0][i] = right0[i] * cr + up0[i] * sr;
				axes[1][i] = up0[i] * cr - right0[i] * sr;
				axes[2][i] = -fwd[i];
			}
			for (int r = 0; r < 3; ++r) {
				for (int c = 0; c < 3; ++c) g_matrix[r * 4 + c] = static_cast<float>(axes[r][c]);
				g_matrix[r * 4 + 3] = static_cast<float>(-(axes[r][0] * eye[0] + axes[r][1] * eye[1] + axes[r][2] * eye[2]));
			}
			for (int i = 0; g_longshot && i < 3; ++i) {  // the look-at form too (Longshot builds its view from these, not from the matrix)
				g_eyeD[i] = eye[i];
				g_atD[i] = eye[i] + fwd[i] * 4.0;
				g_lookAt[i] = static_cast<float>(eye[i]);
				g_lookAt[3 + i] = static_cast<float>(g_atD[i]);
				g_lookAt[6 + i] = static_cast<float>(axes[1][i]);
			}
			g_matrixValid = true;
		}

		void WriteLens(std::uint64_t lens)
		{
			const int   n = std::max(1, g_tileN.load());
			const float base = g_fovOn.load() ? g_tan.load() : g_gameTan.load();
			if (base <= 0) return;
			const float t = base / static_cast<float>(n);
			// Longshot's spotlight culling drops all spotlights when lens+0xA0's vertical FOV falls below ~5 deg (lab 2026-12-01:
			// 200mm / 5.8 deg V-FOV kept spots; 300mm / 3.9 deg V-FOV and 100mm 5x5 tiles dropped them). Keep lens+0xA0 at >= 0.055
			// (~6.3 deg V-FOV) for culling and write the exact narrow projection into lens+0xC / +0x4C with dirty=0.
			constexpr float kMinCullTan = 0.055F;
			if (g_cullFovFix.load(std::memory_order_relaxed) && t < kMinCullTan) {
				const float a = Rd<float>(lens + 0xB0);
				float       m[16], md[16];
				if (a > 0 && g_base && SafeCopy(m, g_base + lens + 0xC, sizeof m) && SafeCopy(md, g_base + lens + 0x4C, sizeof md) && std::abs(m[10]) > 1e-6F) {
					const double half = std::atan(static_cast<double>(kMinCullTan));
					const float  v[4] = { static_cast<float>(2 * half), static_cast<float>(std::sin(half)), static_cast<float>(std::cos(half)), kMinCullTan };
					Wr(lens + 0xA0, v);
					const float mid = (n - 1) * 0.5F;
					const float sx = 1.0F / (a * t), sy = 1.0F / t;
					m[0] = m[0] < 0 ? -sx : sx;
					m[5] = m[5] < 0 ? -sy : sy;
					md[0] = md[0] < 0 ? -sx : sx;
					md[5] = md[5] < 0 ? -sy : sy;
					if (TileOn()) {
						const float ox = 2.0F * (g_tileX.load() - mid) - g_jitX.load();
						const float oy = g_tileSignY.load() * 2.0F * (g_tileY.load() - mid) - g_jitY.load();
						m[2] = md[2] = ox;
						m[6] = md[6] = oy;
					}
					Wr(lens + 0xC, m);
					Wr(lens + 0x4C, md);
					Wr<std::uint16_t>(lens + 8, 0);
					return;
				}
			}
			const double half = std::atan(static_cast<double>(t));
			const float  v[4] = { static_cast<float>(2 * half), static_cast<float>(std::sin(half)), static_cast<float>(std::cos(half)), t };
			Wr(lens + 0xA0, v);
			Wr<std::uint16_t>(lens + 8, 0x0101);  // dirty: the projection matrix is rebuilt from these
		}
		// Tiles / sub-pixel offsets: the game's projection ignores its offset field, so the shift goes into the finished
		// matrices (4x4 floats, row-major, at +0xC and the device copy at +0x4C): [0][2] and [1][2] move the picture in clip
		// space. Done whenever the game touches the dirty flags (it has just set them, or just rebuilt the matrices), and the
		// flags are left clear so our matrices are the ones used.
		void WriteProj(std::uint64_t lens)
		{
			const int   n = std::max(1, g_tileN.load());
			const float base = g_fovOn.load() ? g_tan.load() : g_gameTan.load();
			const float t = (g_cullFovFix.load(std::memory_order_relaxed) && base > 0) ? (base / static_cast<float>(n)) : Rd<float>(lens + 0xAC);
			const float a = Rd<float>(lens + 0xB0);
			if (!(t > 0) || !(a > 0)) return;
			float m[16], md[16];
			if (!g_base || !SafeCopy(m, g_base + lens + 0xC, sizeof m) || !SafeCopy(md, g_base + lens + 0x4C, sizeof md)) return;
			const float mid = (n - 1) * 0.5F;
			const float sx = 1.0F / (a * t), sy = 1.0F / t;
			m[0] = m[0] < 0 ? -sx : sx;
			m[5] = m[5] < 0 ? -sy : sy;
			md[0] = md[0] < 0 ? -sx : sx;
			md[5] = md[5] < 0 ? -sy : sy;
			m[2] = md[2] = 2.0F * (g_tileX.load() - mid) - g_jitX.load();
			m[6] = md[6] = g_tileSignY.load() * 2.0F * (g_tileY.load() - mid) - g_jitY.load();
			Wr(lens + 0xC, m);
			Wr(lens + 0x4C, md);
			Wr<std::uint16_t>(lens + 8, 0);
		}
		void WriteMatrix(std::uint64_t view)
		{
			float  m[12], la[9];
			double ed[3], ad[3];
			bool   ok;
			AcquireSRWLockShared(&g_lock);
			ok = g_matrixValid;
			std::memcpy(m, g_matrix, sizeof m);
			std::memcpy(la, g_lookAt, sizeof la);
			std::memcpy(ed, g_eyeD, sizeof ed);
			std::memcpy(ad, g_atD, sizeof ad);
			ReleaseSRWLockShared(&g_lock);
			if (!ok) return;
			Wr(view + 8, m);
			if (!g_longshot) return;
			Wr(view + 56, la);  // eye, target, up (floats)
			Wr(view + 96, ed);  // eye, target (doubles)
			Wr(view + 120, ad);
		}

		// ---- data breakpoints -----------------------------------------------------------------------------------------
		// DR0, DR2: the first and the last 8 bytes of the view matrix; DR1: the time step (freeze); DR3: the lens's tan
		void WantedDebug(CONTEXT& c)
		{
			const std::uint64_t view = g_view.load(), lens = g_lens.load();
			const bool          matrix = view && g_free.load(), fov = lens && (LensOn() || g_free.load());
			const auto          host = [](std::uint64_t g) { return reinterpret_cast<DWORD64>(g_base + g); };
			DWORD64             dr7 = 0;
			c.Dr0 = c.Dr1 = c.Dr2 = c.Dr3 = 0;
			if (matrix) {
				c.Dr2 = host(view + 8 + 40);
				dr7 |= 0x10ULL | (0x9ULL << 24);  // write, 8 bytes
				if (!(lens && TileOn()) && !(g_pauseOwner.load() && PauseMaskActive())) {  // (DR0 may be needed for tiles or the pause mask; DR2, the last word, is enough)
					c.Dr0 = host(view + 8);
					dr7 |= 0x1ULL | (0x9ULL << 16);
				}
			}
			if (const std::uint64_t ow = g_pauseOwner.load(); ow && PauseMaskActive()) {  // the game's own pause: our bits in its mask
				c.Dr0 = host(ow + 1164);
				dr7 = (dr7 & ~0x3ULL & ~(0xFULL << 16)) | 0x1ULL | (0xDULL << 16);  // write, 4 bytes (the last word of the mask the frame step writes)
			} else if (lens && TileOn()) {
				c.Dr0 = host(lens + 8);
				dr7 |= 0x1ULL | (0xDULL << 16);  // write, 4 bytes
			}
			if (float* step = StepTarget(); step && (g_frozen.load() || g_ramp.load() > 0)) {
				c.Dr1 = reinterpret_cast<DWORD64>(step);
				dr7 |= 0x4ULL | (0xDULL << 20);  // write, 4 bytes
			} else if (std::uint32_t* d = g_div.load(); !step && d && (g_frozen.load() || g_divRamp.load())) {
				c.Dr1 = reinterpret_cast<DWORD64>(d);
				dr7 |= 0x4ULL | (0xDULL << 20);  // write, 4 bytes
			}
			if (fov) {
				c.Dr3 = host(lens + 0xAC);
				dr7 |= 0x40ULL | (0xDULL << 28);  // write, 4 bytes
			} else if (const std::uint64_t wa = g_watch.load(); wa && g_base) {  // test: who reads / writes this guest word
				c.Dr3 = host(wa);
				dr7 |= 0x40ULL | (0xFULL << 28);  // read or write, 4 bytes
			}
			c.Dr7 = dr7;
		}

		std::atomic<bool> g_armed{ false };  // breakpoints have been set on the game's threads at some point
		thread_local bool t_inside = false;

		LONG CALLBACK OnException(EXCEPTION_POINTERS* e)
		{
			if (e->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
			CONTEXT& c = *e->ContextRecord;
			auto hit = c.Dr6 & 0xF;
			if (!hit) {
				// No breakpoint named: a real single step (trap flag) is someone else's; anything else can only be one of
				// our data breakpoints reported without its Dr6 bits. Leaving it unhandled kills the game.
				if ((c.EFlags & 0x100) || !g_armed.load(std::memory_order_relaxed)) return EXCEPTION_CONTINUE_SEARCH;
				hit = 0x7;  // (matrix and time step are simply put again; the lens is left: its game value isn't known here)
			}
			c.Dr6 = 0;
			if (t_inside) return EXCEPTION_CONTINUE_EXECUTION;  // our own write below
			t_inside = true;
			const std::uint64_t view = g_view.load(), lens = g_lens.load();
			if ((hit & 8) && g_watch.load() && c.Dr3 == reinterpret_cast<DWORD64>(g_base + g_watch.load())) {
				const auto rip = c.Rip - reinterpret_cast<DWORD64>(GetModuleHandleW(nullptr));
				const int  n = g_watchN.load();
				bool       seen = false;
				for (int i = 0; i < n && !seen; ++i) seen = g_watchRip[i] == rip;
				if (!seen && n < 32) g_watchRip[n] = rip, g_watchN = n + 1;
			}
			if ((hit & 8) && lens && c.Dr3 == reinterpret_cast<DWORD64>(g_base + lens + 0xAC)) {
				g_gameTan = Rd<float>(lens + 0xAC);  // what the game just set
				if (LensOn()) WriteLens(lens);
			}
			const bool pauseHit = (hit & 1) && PauseMaskActive() && g_pauseOwner.load() && c.Dr0 == reinterpret_cast<DWORD64>(g_base + g_pauseOwner.load() + 1164);
			const bool frozenUpdate = pauseHit && GetTickCount64() < g_frozenUpdateUntil.load(std::memory_order_relaxed);
			if (pauseHit && (!frozenUpdate || MonsterHold())) {  // (in a frozen-update window only the monster hold stays)
				std::uint32_t m[4];
				const auto    at = g_pauseOwner.load() + 1152;
				if (SafeCopy(m, g_base + at, sizeof m)) {
					for (int i = 0; i < 4; ++i) m[i] |= g_pauseOn.load() && !frozenUpdate ? g_pauseBits[i].load(std::memory_order_relaxed) : 0;
					if (MonsterHold()) m[1] |= kMonsterBit1;
					SafeCopy(g_base + at, m, sizeof m);
					g_pauseHits.fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (hit & 2) {
				float*      step = StepTarget();
				const float k = StepScale();
				if (step && c.Dr1 == reinterpret_cast<DWORD64>(step)) {
					if (g_frozen.load()) {
						// forwards first, then back by a little less: game time never dips below where the freeze began
						const auto  hitNo = g_freezeHits.fetch_add(1, std::memory_order_relaxed);
						const float fs = g_frozenStep.load();
						const int   pulse = g_pulse.load();  // test: every pulse-th step is fs, the others g_tiny
						if (pulse > 1) *step = k * (hitNo % static_cast<std::uint64_t>(pulse) == 0 ? fs : g_tiny.load());
						else if (GetTickCount64() < g_frozenUpdateUntil.load(std::memory_order_relaxed)) *step = k * 0.0022F;
						else if (g_pauseOn.load() && g_stillHold.load())
							{
							// (the first frames of a freeze keep the safe step: the clouds disappear when the clock drops to almost nothing at once)
							const bool mv = GetTickCount64() - g_lastMove.load() < 250 || hitNo < static_cast<std::uint64_t>(g_easeIn.load());
							(mv ? g_moveFrames : g_stillFrames).fetch_add(1, std::memory_order_relaxed);
							*step = k * (mv ? 0.0022F : g_stillStep.load());  // still camera: a still clock
						}
						else *step = k * (g_stepAlt.load() && (hitNo & 1) ? -(fs - g_stepDrift.load()) : fs);
						g_lastWritten = *step;
						g_ramp = g_frozenStep.load();
						g_stepHits.fetch_add(1, std::memory_order_relaxed);
					} else if (float r = g_ramp.load(); r > 0) {
						r *= g_rampRate.load();
						if (r * k >= *step) g_ramp = 0;  // back at the game's own step
						else *step = r * k, g_ramp = r;
					}
				}
				if (std::uint32_t* d = g_div.load(); d && !step && c.Dr1 == reinterpret_cast<DWORD64>(d)) {
					const std::uint32_t game = *d;
					if (game >= 1 && game <= 240) g_gameDiv = game;  // (ours are far bigger)
					const auto   flags = *(reinterpret_cast<const std::uint8_t*>(d) - 712 + 591);
					const double num = (flags & 1) ? 30.0 : 60.0;
					const auto   divFor = [&](double secs) { return static_cast<std::uint32_t>(std::clamp(num / (60.0 * secs), 1.0, 4.0e9)); };
					if (g_frozen.load()) {
						const auto hitNo = g_freezeHits.fetch_add(1, std::memory_order_relaxed);
						float      s = g_frozenStep.load();
						if (g_pauseOn.load() && g_stillHold.load()) {
							const bool mv = GetTickCount64() - g_lastMove.load() < 250 || hitNo < static_cast<std::uint64_t>(g_easeIn.load());
							(mv ? g_moveFrames : g_stillFrames).fetch_add(1, std::memory_order_relaxed);
							s = mv ? 0.0022F : g_stillStep.load();
						}
						*d = divFor(s);
						g_lastWritten = s;
						g_ramp = g_frozenStep.load();
						g_divRamp = true;
						g_stepHits.fetch_add(1, std::memory_order_relaxed);
					} else if (g_divRamp.load()) {
						const float r = g_ramp.load() * g_rampRate.load();
						const auto  n = divFor(r);
						if (n <= g_gameDiv.load()) *d = g_gameDiv.load(), g_ramp = 0, g_divRamp = false;  // back at the game's own step
						else *d = n, g_ramp = r;
					}
				}
			}
			if (!pauseHit && (hit & 1) && lens && TileOn() && c.Dr0 == reinterpret_cast<DWORD64>(g_base + lens + 8)) WriteProj(lens);
			if ((hit & (pauseHit ? 4 : 5)) && view && g_free.load() && (c.Dr0 == reinterpret_cast<DWORD64>(g_base + view + 8) || c.Dr2 == reinterpret_cast<DWORD64>(g_base + view + 48)))
				WriteMatrix(view);
			g_hits.fetch_add(1, std::memory_order_relaxed);
			WantedDebug(c);  // (keeps this thread's breakpoints current: new addresses, or off)
			t_inside = false;
			return EXCEPTION_CONTINUE_EXECUTION;
		}

		// Every thread gets the breakpoints (the game's threads aren't known); run from our own helper thread.
		// onlyNew: just the threads not set since the last full pass. Setting one stops it for a moment, and doing all of them every
		// second while the camera was up stopped the music thread too (the user 2026-11-29: "stuttering in the music"). Threads keep
		// their breakpoints, and a thread that is hit corrects its own (WantedDebug in the handler).
		void ArmAll(bool onlyNew = false)
		{
			static std::unordered_map<DWORD, bool> done;
			if (!onlyNew) done.clear();
			g_armed = true;
			std::vector<DWORD> ids;
			const DWORD        pid = GetCurrentProcessId(), self = GetCurrentThreadId();
			HANDLE             snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
			if (snap == INVALID_HANDLE_VALUE) return;
			THREADENTRY32 te{ sizeof te };
			for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
				if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && !(onlyNew && done.contains(te.th32ThreadID))) ids.push_back(te.th32ThreadID);
			CloseHandle(snap);
			for (DWORD id : ids) done[id] = true;
			for (DWORD id : ids) {
				HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, id);
				if (!t) continue;
				if (SuspendThread(t) != static_cast<DWORD>(-1)) {
					CONTEXT c{};
					c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
					if (GetThreadContext(t, &c)) {
						WantedDebug(c);
						c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
						SetThreadContext(t, &c);
					}
					ResumeThread(t);
				}
				CloseHandle(t);
			}
		}

		// Floats in a range of memory within [lo, hi] (page by page through SafeCopy: Hookshot changes page protections)
		struct Cand { float* at; float last; int changes; };
		void ScanRange(const std::uint8_t* from, std::size_t size, float lo, float hi, std::vector<Cand>& out)
		{
			static float page[1024];
			for (std::size_t o = 0; o + sizeof page <= size; o += sizeof page) {
				MEMORY_BASIC_INFORMATION m{};
				if (!VirtualQuery(from + o, &m, sizeof m)) break;
				if (m.State != MEM_COMMIT || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {  // skip the whole region
					const std::size_t end = static_cast<std::size_t>(static_cast<const std::uint8_t*>(m.BaseAddress) + m.RegionSize - from);
					o = ((end + sizeof page - 1) & ~(sizeof page - 1)) - sizeof page;
					continue;
				}
				if (!SafeCopy(page, from + o, sizeof page)) continue;
				for (std::size_t i = 0; i < 1024; ++i)
					if (page[i] >= lo && page[i] <= hi) out.push_back({ const_cast<float*>(reinterpret_cast<const float*>(from + o + i * 4)), page[i], 0 });
			}
		}
		// keeps the ones that stay within [lo, hi] and change on at least half of the passes
		void KeepChanging(std::vector<Cand>& c, float lo, float hi, int passes)
		{
			for (int p = 0; p < passes && !c.empty(); ++p) {
				Sleep(25);
				std::erase_if(c, [&](Cand& x) {
					float v = 0;
					if (!SafeCopy(&v, x.at, 4) || !(v >= lo && v <= hi)) return true;
					if (v != x.last) ++x.changes, x.last = v;
					return false;
				});
			}
			std::erase_if(c, [&](const Cand& x) { return x.changes < passes / 2; });
		}

		// The frame object of f_80706be0: its pause requests (count u32 at +1104, 32-byte records at [+1112]: +4 = 0x7F,
		// +12..+24 a 128-bit mask, +28 on) are ORed into +1152 every frame. Hookshot keeps the object's address in its own
		// data (hos_step_probe), so the exe's writable data is searched for a guest address with that shape.
		bool LooksLikeOwner(std::uint64_t v)
		{
			if (v < 0x100000000ULL || v >= kGuestSize - 4096 || (v & 7)) return false;
			const auto n = Rd<std::uint32_t>(v + 1104);
			const auto arr = Rd<std::uint64_t>(v + 1112);
			if (n < 4 || n > 64 || arr < 0x100000000ULL || arr >= kGuestSize - 4096) return false;
			for (std::uint32_t i = 0; i < n; ++i)
				if (Rd<std::uint32_t>(arr + 32 * i + 4) != 0x7F || Rd<std::uint32_t>(arr + 32 * i + 28) > 1) return false;
			return true;
		}
		void FindPauseOwner()
		{
			const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
			const auto* sec = IMAGE_FIRST_SECTION(nt);
			for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
				if (!(sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) || (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
				const auto* p = base + sec[i].VirtualAddress;
				for (std::size_t o = 0; o + 8 <= sec[i].Misc.VirtualSize; o += 8) {
					std::uint64_t v = 0;
					if (!SafeCopy(&v, p + o, 8) || !LooksLikeOwner(v)) continue;
					g_pauseOwner = v;
					log::Info("hookshot: the game's pause requests found ({} of them, frame object {:#x}): true freeze ready", Rd<std::uint32_t>(v + 1104), v);
					return;
				}
			}
		}
		// every pause the game knows, except the bit that hides the player (the pause menu shows Link in its own viewer)
		void FreezeMask(std::uint32_t m[4])
		{
			m[0] = m[1] = m[2] = m[3] = 0;
			const auto ow = g_pauseOwner.load();
			const auto n = Rd<std::uint32_t>(ow + 1104);
			const auto arr = Rd<std::uint64_t>(ow + 1112);
			for (std::uint32_t i = 0; i < n && i < 64; ++i)
				for (int k = 0; k < 4; ++k) m[k] |= Rd<std::uint32_t>(arr + 32 * i + 12 + 4 * k);
			if (!g_pauseAll.load()) m[2] &= ~0x10u;
			m[2] &= ~0x400u;  // word 2 bit 10 hides the clouds (found 2026-11-13 by tools/hk_bitsearch.ps1)
			for (int k = 0; k < 4; ++k) m[k] &= ~g_pauseSkip[k].load();  // (bits left running on purpose)
		}

		void FindStep()
		{
			const float dt = g_frameDt.load();
			if (dt < 0.001F || dt > 0.07F) return;
			const auto* base = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			const auto* sec = IMAGE_FIRST_SECTION(nt);
			std::vector<Cand> cands;
			for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
				if (!(sec[i].Characteristics & IMAGE_SCN_MEM_WRITE) || (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
				ScanRange(base + sec[i].VirtualAddress, sec[i].Misc.VirtualSize, dt * 0.3F, dt * 6.0F, cands);  // (frame generation: a game frame is several presents)
			}
			const std::size_t first = cands.size();
			KeepChanging(cands, 0.0009F, 0.0668F, 40);
			if (cands.empty() || cands.size() > 64) {
				log::Info("hookshot: time step search: {} floats near the frame time ({:.4f} s), {} follow it: no freeze yet", first, dt, cands.size());
				return;
			}
			// Which one is it? The game keeps its own copy: its global step, 60 x the frame's seconds, a float in its data
			// (nx2/oot_patches.py, f_83b6ea90). The candidate that some changing float in the game's data keeps equal to
			// 60 x itself is the one the game is fed.
			std::vector<Cand> guest;
			ScanRange(g_base + 0x84000000ULL, 0x2000000, 0.05F, 4.1F, guest);
			const std::size_t guestFirst = guest.size();
			KeepChanging(guest, 0.05F, 4.1F, 30);
			std::vector<int>    match(cands.size(), 0);
			std::vector<float*> mate(cands.size(), nullptr);
			for (int p = 0; p < 40; ++p) {
				Sleep(20);
				for (std::size_t i = 0; i < cands.size(); ++i) {
					float c = 0;
					if (!SafeCopy(&c, cands[i].at, 4)) continue;
					for (const auto& g : guest) {
						float v = 0;
						if (SafeCopy(&v, g.at, 4) && std::abs(v - 60.0F * c) <= 0.002F * v) {
							++match[i];
							mate[i] = g.at;
							break;
						}
					}
				}
			}
			std::size_t best = 0;
			std::string list;
			for (std::size_t i = 0; i < cands.size(); ++i) {
				if (match[i] > match[best]) best = i;
				if (i < 12) list += std::format(" exe+{:#x} ({:.5f}, {} matches)", reinterpret_cast<const std::uint8_t*>(cands[i].at) - base, cands[i].last, match[i]);
			}
			log::Info("hookshot: time step search: {} floats near the frame time ({:.4f} s), {} follow it; game data: {} floats, {} change every frame:{}", first, dt,
				cands.size(), guestFirst, guest.size(), list);
			if (match[best] < 12) {
				log::Info("hookshot: none of them is mirrored in the game's data: no freeze yet");
				return;
			}
			g_step = cands[best].at;
			g_guestStep = mate[best];
			log::Info("hookshot: the game's time step is exe+{:#x}: freeze ready", reinterpret_cast<const std::uint8_t*>(cands[best].at) - base);
		}

		void Worker()
		{
			std::uint64_t view = 0, lens = 0;
			bool          freeOn = false, fovOn = false, frozeOn = false, tileOn = false;
			int           age = 0, offPasses = 0, findWait = 20;
			for (;;) {
				Sleep(100);
				const std::uint64_t v = g_view.load(), l = g_lens.load();
				{
					static int ownerWait = 20;
					if (!g_pauseOwner.load() && v && --ownerWait <= 0) FindPauseOwner(), ownerWait = 20;  // (every 2 s until found)
				}
				if (const auto ow = g_pauseOwner.load(); g_longshot && ow && !g_step.load()) {  // the frame-rate divisor (Longshot), followed if it moves
					const auto     gfx = Rd<std::uint64_t>(Rd<std::uint64_t>(ow + 168) + 32);
					const auto     n = Rd<std::uint32_t>(gfx + 712);
					std::uint32_t* d = gfx > 0x100000000ULL && gfx < kGuestSize - 4096 && ((n >= 1 && n <= 240) || g_frozen.load() || g_divRamp.load())
						? reinterpret_cast<std::uint32_t*>(g_base + gfx + 712) : nullptr;
					if (d != g_div.load()) {
						if (!d && (g_frozen.load() || g_divRamp.load())) d = g_div.load();  // (keep it while in use)
						else {
							g_div = d;
							if (d) log::Info("hookshot: the game's frame-rate divisor is at {:#x} ({}): freeze ready", gfx + 712, n);
						}
					}
				}
				// The search takes about 10 s: on its own thread, or the breakpoints below aren't set meanwhile (camera on did
				// nothing until it ended; attached at the title screen it repeats, so the camera was dead most of the time).
				static std::atomic<bool> finding{ false };
				if (!g_step.load() && !g_div.load() && v && !finding.load() && --findWait <= 0) {
					finding = true;
					std::thread([] {
						FindStep();
						finding = false;
					}).detach();
					findWait = 50;  // (again 5 s after it ended, if it wasn't found)
				}
				const bool          fz = ((g_frozen.load() || g_ramp.load() > 0) && HasStep()) || PauseMaskActive();
				const bool          fr = g_free.load(), fo = LensOn(), active = ((fr || fo) && v) || fz || g_watch.load() != 0;
				const bool          ti = TileOn();
				static std::uint64_t watchWas = 0;
				const bool          wch = g_watch.load() != watchWas;
				watchWas = g_watch.load();
				const bool          changed = v != view || l != lens || fr != freeOn || fo != fovOn || fz != frozeOn || ti != tileOn || wch;
				if (changed) offPasses = 3;
				// again every second while on (new threads), and a few times after switching off
				if (changed || (active && ++age >= 10) || (!active && offPasses > 0)) {
					ArmAll(!changed && active);
					view = v, lens = l, freeOn = fr, fovOn = fo, frozeOn = fz, tileOn = ti, age = 0;
					if (!active && offPasses > 0) --offPasses;
				}
			}
		}

		std::atomic<double> g_flyScale{ 1.0 }, g_lookScale{ 1.0 };  // the user's flight speed and look sensitivity (Alt+wheel, Ctrl+wheel)
		std::atomic<bool>   g_floorOn{ false };
		std::atomic<double> g_floorZ{ -1e9 };
		std::atomic<bool>   g_camPathActive{ false };
		std::atomic<bool>   g_flyPaused{ false };
		double              g_flyVel[3]{};  // metres a second, eased (cleared on SetCamera / camera path playback)

		// ---- flying ---------------------------------------------------------------------------------------------------
		bool Focused()
		{
			DWORD pid = 0;
			GetWindowThreadProcessId(GetForegroundWindow(), &pid);
			return pid == GetCurrentProcessId();
		}

		void Fly(double dt)
		{
			if (!Focused() || g_camPathActive.load(std::memory_order_relaxed) || g_flyPaused.load(std::memory_order_relaxed)) {
				g_flyVel[0] = g_flyVel[1] = g_flyVel[2] = 0;
				return;
			}
			auto         down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
			const double f = down('W') - down('S'), r = down('D') - down('A');
			const bool lmbHeld = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
			const double up = (down('E') || down(VK_SPACE)) - (down('Q') || (!lmbHeld && down(VK_SHIFT)));  // E / Space up, Q / Shift down (not while LMB-dragging a gizmo)
			const double roll = down(VK_CONTROL) ? 0.0 : (down('C') - down('Z'));  // Ctrl+Z is Studio Undo, never camera roll
			double       mult = 1;
			if (down(VK_CONTROL)) mult *= 4;  // Ctrl fast, Alt slow
			if (down(VK_MENU)) mult *= 0.2;
			AcquireSRWLockExclusive(&g_lock);
			if (down('V')) g_roll = 0;  // V levels the camera (X is the freeze key)
			g_roll = std::clamp(g_roll + roll * 30.0 * dt, -90.0, 90.0);
			const double cp = std::cos(g_pitch * kDeg), sp = std::sin(g_pitch * kDeg), cy = std::cos(g_yaw * kDeg), sy = std::sin(g_yaw * kDeg);
			const double s = 4.0 * mult * g_flyScale.load();  // 4 m/s (the game's unit is a metre) x the user's flight speed (Alt+wheel)
			const double want[3] = { (cp * cy * f - sy * r) * s, (cp * sy * f + cy * r) * s, (sp * f + up) * s };
			const double k = 1.0 - std::exp(-dt / 0.08);
			for (int i = 0; i < 3; ++i) {
				g_flyVel[i] += (want[i] - g_flyVel[i]) * k;
				if (std::abs(g_flyVel[i]) < 1e-3 && want[i] == 0) g_flyVel[i] = 0;  // (at rest: no endless tiny moves, the freeze counts moves)
				g_pos[i] += g_flyVel[i] * dt;
			}
			if (g_floorOn.load(std::memory_order_relaxed)) {
				const double fz = g_floorZ.load(std::memory_order_relaxed);
				if (g_pos[2] < fz) {
					g_pos[2] = fz;
					if (g_flyVel[2] < 0) g_flyVel[2] = 0;  // stop cleanly at ground level without bouncing or breaking through
				}
			}
			BuildMatrix();
			ReleaseSRWLockExclusive(&g_lock);
		}

		// ---- the game's own distance blur ----------------------------------------------------------------------------
		// Some areas (Hyrule Field: WorldMgr/PrequelDofMgrParam "MainField" = DefaultBlur 0.75, DefaultDist 6.76,
		// DefaultF 7.99) blur everything past a few metres. The area's parameter object is
		// [[world + 1416] + 336], world = [[0x84c9e898]] (lifted f_803ce120): Blur at +56, Dist at +60, F at +64, and one
		// "set here" byte each at +71, +69, +70 (unset = the value comes from a parent object). The world manager blends
		// towards those every frame and hands the result to the view's blur slots (f_803da7d0 -> f_8034c1b0:
		// [[[[0x84C9E740]] + 488] + 2872] = views, 0x2e0 bytes each at [views + 16], five 0x24-byte slots {F, Dist, Blur},
		// the slot in use = the byte at +184). Writing the parameter object is enough while time runs (verified in the
		// lab: far shore sharpness 16.3 -> 18.1). While frozen that blend doesn't run, so the slot is written too
		// (16.2 -> 17.3). "Off" is the game's own default entry of that file: Blur 0, Dist 3000, F 22.
		std::atomic<bool> g_farBlurOff{ false };
		constexpr std::array<float, 3> kNoBlur{ 0.0F, 3000.0F, 22.0F };  // Blur, Dist, F (PrequelDofMgrParam "000")
		struct FarBlurSaved
		{
			std::uint64_t               area = 0;
			std::array<float, 3>        values{};
			std::array<std::uint8_t, 3> set{};
		} g_farBlur;  // (the present thread only)

		void UpdateFarBlur()
		{
			const bool want = g_farBlurOff.load();
			if (!want && !g_farBlur.area) return;
			const auto single = Rd<std::uint64_t>(0x84c9e898ULL);
			const auto world = single ? Rd<std::uint64_t>(single) : 0;
			const auto holder = world ? Rd<std::uint64_t>(world + 1416) : 0;
			auto       area = holder ? Rd<std::uint64_t>(holder + 336) : 0;
			if (area && Rd<std::uint64_t>(area) != 0x84c12b30ULL) area = 0;  // (the parameter object's class)
			const std::array<float, 3> slotOff{ kNoBlur[2], kNoBlur[1], kNoBlur[0] };  // (slots hold F, Dist, Blur)
			const auto                 slots = [&](const std::array<float, 3>& from, const std::array<float, 3>& to) {
				const auto top = Rd<std::uint64_t>(Rd<std::uint64_t>(0x84c9e740ULL));
				const auto owner = top ? Rd<std::uint64_t>(top + 488) : 0;
				const auto views = owner ? Rd<std::uint64_t>(owner + 2872) : 0;
				if (!views || Rd<std::uint64_t>(views) != 0x84baa0c8ULL) return;
				const auto n = Rd<std::uint32_t>(views + 8);
				const auto base = Rd<std::uint64_t>(views + 16);
				for (std::uint32_t i = 0; base && i < n && i < 8; ++i) {
					const auto view = base + i * 0x2e0ULL;
					const auto used = Rd<std::uint8_t>(view + 184);
					if (used < 5 && Rd<std::array<float, 3>>(view + used * 0x24ULL) == from) Wr(view + used * 0x24ULL, to);
				}
			};
			if (g_farBlur.area && (!want || area != g_farBlur.area)) {  // give the game its own values back
				const std::array<float, 3> own{ g_farBlur.values[2], g_farBlur.values[1], g_farBlur.values[0] };
				if (Rd<std::uint64_t>(g_farBlur.area) == 0x84c12b30ULL && Rd<std::array<float, 3>>(g_farBlur.area + 56) == kNoBlur) {
					Wr(g_farBlur.area + 56, g_farBlur.values);
					Wr(g_farBlur.area + 69, g_farBlur.set);
				}
				slots(slotOff, own);  // (frozen: the game won't blend back by itself)
				log::Info("hookshot: the game's distance blur is back ({:.2f}, {:.2f}, {:.2f})", g_farBlur.values[0], g_farBlur.values[1], g_farBlur.values[2]);
				g_farBlur = {};
			}
			if (!want || !area) return;
			if (!g_farBlur.area) {
				const auto now = Rd<std::array<float, 3>>(area + 56);
				const bool sane = now[0] >= 0 && now[0] <= 100 && now[1] >= 0 && now[1] <= 1e6F && now[2] >= 0 && now[2] <= 1000;
				if (!sane || now == kNoBlur) return;
				g_farBlur.area = area, g_farBlur.values = now, g_farBlur.set = Rd<std::array<std::uint8_t, 3>>(area + 69);
				Wr(area + 56, kNoBlur);
				Wr(area + 69, std::array<std::uint8_t, 3>{ 1, 1, 1 });
				log::Info("hookshot: the game's distance blur off while the camera is up (it was blur {:.2f}, distance {:.2f}, f {:.2f})", now[0], now[1], now[2]);
			}
			slots({ g_farBlur.values[2], g_farBlur.values[1], g_farBlur.values[0] }, slotOff);
		}

		// ---- the adapter ----------------------------------------------------------------------------------------------
		void HoldDaytimeTick();  // (Hold Daytime on Longshot 4.0, defined further down)
		void OnPresent()
		{
			HoldDaytimeTick();
			if (g_monsterInWorld.load(std::memory_order_relaxed)) g_monsterSeen = GetTickCount64();  // the hold stays on while one is in the world
			static LARGE_INTEGER freq{}, last{};
			LARGE_INTEGER        now;
			if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
			QueryPerformanceCounter(&now);
			const double dt = last.QuadPart ? std::min(0.1, static_cast<double>(now.QuadPart - last.QuadPart) / static_cast<double>(freq.QuadPart)) : 0;
			last = now;
			if (dt > 0 && dt < 0.1) g_frameDt = g_frameDt.load() > 0 ? g_frameDt.load() * 0.9F + static_cast<float>(dt) * 0.1F : static_cast<float>(dt);
			if (!g_base) {  // look once a second until Hookshot has reserved the game's memory
				static double wait = 1;
				if ((wait += dt) < 1) return;
				wait = 0;
				FindBase();
				if (!g_base) return;
			}
			Resolve();
			UpdateFarBlur();
			if (!g_view.load()) return;
			if (int k = g_pauseOffIn.load(); k > 0 && --k == 0 && !g_frozen.load()) {
				g_pauseOn = false;
				g_pauseOffIn = 0;
				for (auto& b : g_pauseBits) b = 0;
				log::Info("hookshot: the game's pause released ({} frames)", g_pauseHits.load());
			} else if (k > 0) g_pauseOffIn = k;
			if (g_free.load()) Fly(dt);
			if (g_pauseOn.load()) {  // (paused, the game may not write its camera: ours goes in directly, nothing races it)
				if (g_free.load()) WriteMatrix(g_view.load());
				if (LensOn()) WriteLens(g_lens.load());
			}
			static std::uint64_t lastHits = 0;
			static double        quiet = 0;
			if (g_free.load() || g_fovOn.load()) {  // say so once if the game never trips the breakpoints
				const auto h = g_hits.load();
				quiet = h != lastHits ? 0 : quiet + dt;
				lastHits = h;
				if (quiet > 3) {
					log::Info("hookshot: the game hasn't written its camera for 3 s ({} writes seen so far)", h);
					quiet = -1e9;
				}
			}
		}

		void SetFrozen(int on)
		{
			if (!!on == g_frozen.load()) return;
			g_frozenUpdateUntil = 0;
			if (on) g_freezeHits = 0;
			if (on && g_pauseOwner.load()) {  // a true freeze: the game's own pause stops the world, the held clock the rest (wind, sky)
				std::uint32_t m[4];
				FreezeMask(m);
				for (int k = 0; k < 4; ++k) g_pauseBits[k] = m[k];
				g_pauseOffIn = 0;
				g_pauseOn = true;
				g_frozenStep = 0.0022F;  // (not less: the player, left unpaused so he stays drawn, breaks on steps under 1/8 frame)
			} else if (on) g_frozenStep = 0.0022F;  // (no pause requests found: the near-freeze, see the 1/8-frame rule)
			if (!on && g_pauseOn.load()) g_pauseOffIn = 30;  // (the pause ends 30 frames after the clock is back)
			g_frozen = on != 0;
			if (on) log::Info("hookshot: freeze on ({})", g_pauseOn.load() ? "the game's own pause + a held clock: a true freeze" : HasStep() ? "the game's time step is held near 1/8 frame: a near-freeze" : "the time step has NOT been found: nothing will freeze");
			else log::Info("hookshot: freeze off ({} time steps replaced so far)", g_stepHits.load());
		}
		int IsFrozen() { return g_frozen.load() ? 1 : 0; }

		void SetFreeCamera(int on)
		{
			if (!!on == g_free.load()) return;
			const auto view = g_view.load();
			if (on) {
				if (!view) return;
				double eye[3]{}, target[3]{};
				for (int i = 0; i < 3; ++i) eye[i] = Rd<double>(view + 96 + 8 * i), target[i] = Rd<double>(view + 120 + 8 * i);
				double d[3] = { target[0] - eye[0], target[1] - eye[1], target[2] - eye[2] };
				const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
				AcquireSRWLockExclusive(&g_lock);
				g_pos[0] = eye[0], g_pos[1] = eye[2], g_pos[2] = eye[1];
				g_yaw = len > 1e-6 ? std::atan2(d[2], d[0]) / kDeg : 0;
				g_pitch = len > 1e-6 ? std::asin(std::clamp(d[1] / len, -1.0, 1.0)) / kDeg : 0;
				g_roll = 0;
				BuildMatrix();
				ReleaseSRWLockExclusive(&g_lock);
				log::Info("hookshot: free camera on at {:.2f} {:.2f} {:.2f} (game x y z), yaw {:.1f} pitch {:.1f}", eye[0], eye[1], eye[2], g_yaw, g_pitch);
			} else log::Info("hookshot: free camera off ({} camera writes replaced so far)", g_hits.load());
			g_free = on != 0;
		}
		int IsFreeCamera() { return g_free.load() ? 1 : 0; }

		float Aspect()
		{
			const float a = Rd<float>(g_lens.load() + 0xB0);
			return a > 0.2F && a < 10 ? a : 16.0F / 9.0F;
		}
		float GameTan()
		{
			float t = g_gameTan.load();
			if (t <= 0 && !g_fovOn.load()) t = Rd<float>(g_lens.load() + 0xAC);
			return t > 0 ? t : 0.4663F;  // (50 degrees: the game's usual)
		}

		void SetHorizontalFov(float degrees)
		{
			if (degrees <= 0 || !g_lens.load()) {
				if (g_fovOn.exchange(false)) log::Info("hookshot: the game's own lens again");
				return;
			}
			if (g_gameTan.load() <= 0) g_gameTan = Rd<float>(g_lens.load() + 0xAC);  // (before ours replaces it)
			g_tan = static_cast<float>(std::tan(std::clamp(static_cast<double>(degrees), 0.5, 170.0) * kDeg / 2) / Aspect());
			if (!g_fovOn.exchange(true)) log::Info("hookshot: lens override on ({:.1f} degrees across)", degrees);
		}

		int GetCamera(PmCameraPose* out)
		{
			const auto view = g_view.load();
			if (!out || !view) return 0;
			if (g_free.load()) {
				AcquireSRWLockShared(&g_lock);
				for (int i = 0; i < 3; ++i) out->position[i] = static_cast<float>(g_pos[i]);
				out->yaw = static_cast<float>(g_yaw), out->pitch = static_cast<float>(g_pitch), out->roll = static_cast<float>(g_roll);
				ReleaseSRWLockShared(&g_lock);
			} else {
				double eye[3]{}, target[3]{};
				for (int i = 0; i < 3; ++i) eye[i] = Rd<double>(view + 96 + 8 * i), target[i] = Rd<double>(view + 120 + 8 * i);
				const double d[3] = { target[0] - eye[0], target[1] - eye[1], target[2] - eye[2] };
				const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
				out->position[0] = static_cast<float>(eye[0]), out->position[1] = static_cast<float>(eye[2]), out->position[2] = static_cast<float>(eye[1]);
				out->yaw = len > 1e-6 ? static_cast<float>(std::atan2(d[2], d[0]) / kDeg) : 0;
				out->pitch = len > 1e-6 ? static_cast<float>(std::asin(std::clamp(d[1] / len, -1.0, 1.0)) / kDeg) : 0;
				out->roll = 0;
			}
			const float t = g_fovOn.load() ? g_tan.load() : GameTan();
			out->hfovDeg = static_cast<float>(2 * std::atan(static_cast<double>(t) * Aspect()) / kDeg);
			out->unitsPerMeter = 1.0F;
			return 1;
		}

		void SetCamera(const PmCameraPose* p)
		{
			if (!p || !g_free.load()) return;
			AcquireSRWLockExclusive(&g_lock);
			for (int i = 0; i < 3; ++i) g_pos[i] = p->position[i], g_flyVel[i] = 0;
			g_yaw = p->yaw, g_pitch = std::clamp(static_cast<double>(p->pitch), -89.9, 89.9), g_roll = p->roll;
			BuildMatrix();
			ReleaseSRWLockExclusive(&g_lock);
		}
	}

	const PmAdapterV1* Detect()
	{
		static bool checked = false;
		if (checked) return g_is ? &g_adapter : nullptr;
		checked = true;
		wchar_t path[MAX_PATH]{};
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		auto name = std::filesystem::path(path).filename().wstring();
		std::transform(name.begin(), name.end(), name.begin(), ::towlower);
		// Longshot is a newer recompilation of the same game build (same image at 0x80000000, same guest addresses)
		const bool longshot = name == L"longshot.exe" || name == L"longshot-game.exe";  // (4.0: longshot-game.exe)
		if (name != L"hookshot.exe" && !longshot) return nullptr;
		g_longshot = longshot;
		g_is = true;
		AddVectoredExceptionHandler(1, &OnException);
		std::thread(Worker).detach();
		g_adapter.structSize = sizeof(PmAdapterV1);
		g_adapter.apiVersion = PM_ADAPTER_API_VERSION;
		g_adapter.name = longshot ? "Longshot (Ocarina of Time)" : "Hookshot (Ocarina of Time)";
		g_adapter.caps = PM_CAP_FREEZE | PM_CAP_FREECAM | PM_CAP_FOV | PM_CAP_CAMERA_READ | PM_CAP_CAMERA_WRITE;
		g_adapter.SetFrozen = &SetFrozen;
		g_adapter.IsFrozen = &IsFrozen;
		g_adapter.OnPresent = &OnPresent;
		g_adapter.SetFreeCamera = &SetFreeCamera;
		g_adapter.IsFreeCamera = &IsFreeCamera;
		g_adapter.SetHorizontalFov = &SetHorizontalFov;
		g_adapter.GetCamera = &GetCamera;
		g_adapter.SetCamera = &SetCamera;
		log::Info("hookshot: built-in adapter: the game's own camera and lens are replaced in its memory (free camera, zoom)");
		return &g_adapter;
	}

	bool Floating() { return g_free.load(); }
	bool MovedWithin(unsigned ms) { return g_free.load() && GetTickCount64() - g_lastMove.load() < ms; }
	// The world's clock: seconds since midnight in the active time block of [world + 0x510], world = [[0x84c9e898]]
	// (the object Hookshot's own "set time" cheat sends its request to, host/hos_main.c oot_set_time). Read in game:
	// 68322 (18:58) under a sunset sky, about 69 game seconds a second.
	namespace
	{
		std::uint64_t WorldClock()
		{
			if (!g_is || !g_base) return 0;
			const auto single = Rd<std::uint64_t>(0x84c9e898ULL);
			const auto world = single ? Rd<std::uint64_t>(single) : 0;
			return world ? Rd<std::uint64_t>(world + 0x510) : 0;
		}
	}

	bool FrameClock(double& frames)  // the game's frame clock (frame object +3416, 60 a second while running)
	{
		const auto ow = g_pauseOwner.load();
		return ow && ow < kGuestSize - 3424 && SafeCopy(&frames, g_base + ow + 3416, sizeof frames);
	}
	bool ClockSeconds(double& s)
	{
		const auto clock = WorldClock();
		if (!clock || clock >= kGuestSize - 0x60) return false;
		// Longshot's guest clock getter selects the alternate block when flag 0x200 is set.
		const auto flags = g_longshot ? Rd<std::uint32_t>(clock + 8) : 0;
		std::uint32_t v = 0;
		if (!SafeCopy(&v, g_base + clock + ((flags & 0x200) ? 0x58 : 0x28), sizeof v) || v >= 86400) return false;
		s = v;
		return true;
	}

	namespace
	{
		// The host functions photomode calls or hooks, by their names in the exe's COFF symbol table (Longshot keeps its 557k
		// symbols in the file). Longshot v3.2.0 (2026-11-29) moved nearly all of them; the guest code itself (f_<guest address>)
		// is the same, so the names still fit. The fallback is the v3.1.1 address; every caller still checks the first bytes.
		constexpr const char* kHostNames[]{
			"f_827062b0", "f_82706400", "f_82706480", "f_8015d130", "f_8002c660", "f_80c8fd60", "f_826403b0", "f_801d3620",
			"f_81501180", "f_81500a80", "f_81500d00", "f_81500ff0", "f_81501400", "f_8012ba70", "hos_oot_lift_player",
			"f_831ea5d0", "f_80af1050", "f_831e9f30", "f_80af0f10", "f_803edf70", "f_82dec550",
			"f_808b01e0", "f_80980340", "f_802dc440"
		};
		std::array<std::atomic<std::size_t>, std::size(kHostNames)> g_symbolStarts{};  // (filled by HostRva as names are asked for)
		std::size_t HostRva(const char* a_name, std::size_t a_fallback)
		{
			static const auto table = [] {
				std::array<std::uint32_t, std::size(kHostNames)> rva{};
				wchar_t path[MAX_PATH]{};
				if (!GetModuleFileNameW(nullptr, path, MAX_PATH)) return rva;
				HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
				if (h == INVALID_HANDLE_VALUE) return rva;
				const auto read = [&](std::uint64_t at, void* to, DWORD n) {
					LARGE_INTEGER q;
					q.QuadPart = static_cast<LONGLONG>(at);
					DWORD got = 0;
					return SetFilePointerEx(h, q, nullptr, FILE_BEGIN) && ReadFile(h, to, n, &got, nullptr) && got == n;
				};
				std::uint32_t pe = 0, symPtr = 0, nsym = 0, strSize = 0;
				std::uint16_t nsec = 0, optSz = 0;
				if (read(0x3C, &pe, 4) && read(pe + 6, &nsec, 2) && read(pe + 12, &symPtr, 4) && read(pe + 16, &nsym, 4) && read(pe + 20, &optSz, 2) &&
					symPtr && nsym && nsym < 4'000'000 && nsec && nsec < 256 && read(symPtr + static_cast<std::uint64_t>(nsym) * 18, &strSize, 4) && strSize > 4 &&
					strSize < 64u * 1024 * 1024) {
					std::vector<std::uint8_t> syms(static_cast<std::size_t>(nsym) * 18), sections(static_cast<std::size_t>(nsec) * 40);
					std::vector<char> strs(strSize + 1, 0);
					if (read(symPtr, syms.data(), static_cast<DWORD>(syms.size())) && read(symPtr + static_cast<std::uint64_t>(nsym) * 18, strs.data(), strSize) &&
						read(pe + 24ULL + optSz, sections.data(), static_cast<DWORD>(sections.size()))) {
						int left = static_cast<int>(rva.size());
						for (std::uint32_t i = 0; i < nsym && left; ++i) {
							const std::uint8_t* e = syms.data() + static_cast<std::size_t>(i) * 18;
							std::uint32_t zero, off, value, va;
							std::int16_t sec;
							std::memcpy(&zero, e, 4), std::memcpy(&off, e + 4, 4), std::memcpy(&value, e + 8, 4), std::memcpy(&sec, e + 12, 2);
							const char* name = nullptr;
							char shortName[9]{};
							if (zero) std::memcpy(shortName, e, 8), name = shortName;
							else if (off < strSize) name = strs.data() + off;
							if (name && sec > 0 && sec <= nsec)
								for (std::size_t k = 0; k < rva.size(); ++k)
									if (!rva[k] && std::strcmp(name, kHostNames[k]) == 0) {
										std::memcpy(&va, sections.data() + static_cast<std::size_t>(sec - 1) * 40 + 12, 4);
										rva[k] = va + value;
										--left;
										break;
									}
							i += e[17];  // (auxiliary records)
						}
					}
				}
				CloseHandle(h);
				return rva;
			}();
			for (std::size_t k = 0; k < table.size(); ++k)
				if (std::strcmp(a_name, kHostNames[k]) == 0) {
					if (table[k]) g_symbolStarts[k].store(table[k], std::memory_order_relaxed);
					return table[k] ? table[k] : a_fallback;
				}
			return a_fallback;
		}

		// Whether a_rva lies in the first 16 bytes of a function found by its exact name in the exe's symbol table.
		// Longshot's launcher builds longshot.exe on each player's own PC for that PC's CPU (its tools\nx2\build.py: -march=native,
		// found 2026-12-04 after a player's report of a missing Studio tab), so the same function can start with other bytes on
		// another CPU (frame size, register choice). The first-bytes checks below were taken from one PC's build: where the
		// symbol names the function they only stand guard for the fallback addresses, not for a function found by name.
		bool InFoundSymbol(std::size_t a_rva)
		{
			for (const auto& start : g_symbolStarts) {
				const std::size_t s = start.load(std::memory_order_relaxed);
				if (s && a_rva >= s && a_rva < s + 16) return true;
			}
			return false;
		}

		// The first place in [a_rva, a_rva + a_size) of the image's code where a_pattern matches (0x100 = any byte), or 0.
		std::size_t FindHostCode(const std::uint8_t* image, std::size_t a_rva, std::size_t a_size, std::initializer_list<int> a_pattern)
		{
			if (!image) return 0;
			MEMORY_BASIC_INFORMATION region{};
			constexpr DWORD executable = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
			const auto* from = image + a_rva;
			if (!VirtualQuery(from, &region, sizeof region) || region.AllocationBase != image || region.State != MEM_COMMIT ||
				!(region.Protect & executable) || (region.Protect & PAGE_GUARD)) return 0;
			const auto* end = std::min(from + a_size, static_cast<const std::uint8_t*>(region.BaseAddress) + region.RegionSize);
			const std::size_t n = a_pattern.size();
			for (const auto* at = from; at + n <= end; ++at) {
				std::size_t j = 0;
				for (const int b : a_pattern) {
					if (b != 0x100 && at[j] != static_cast<std::uint8_t>(b)) break;
					++j;
				}
				if (j == n) return static_cast<std::size_t>(at - image);
			}
			return 0;
		}

		template <std::size_t N>
		bool HostCodeMatches(const std::uint8_t* image, std::size_t rva, const std::uint8_t (&signature)[N])
		{
			if (!image) return false;
			const auto* address = image + rva;
			MEMORY_BASIC_INFORMATION region{};
			constexpr DWORD executable = PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
			if (!(VirtualQuery(address, &region, sizeof region) && region.AllocationBase == image &&
				region.State == MEM_COMMIT && (region.Protect & executable) && !(region.Protect & PAGE_GUARD) &&
				address + N <= static_cast<const std::uint8_t*>(region.BaseAddress) + region.RegionSize)) return false;
			static const bool testDiffer = [] {  // test: PM_TEST_CODE_DIFFERS=1 acts as if every first-bytes check failed (another CPU's build)
				wchar_t v[8]{};
				return GetEnvironmentVariableW(L"PM_TEST_CODE_DIFFERS", v, 8) && v[0] == L'1';
			}();
			if (!testDiffer && std::memcmp(address, signature, N) == 0) return true;
			static std::atomic<int> logged{ 0 };
			const bool trusted = InFoundSymbol(rva);
			if (logged.fetch_add(1) < 40)
				log::Info("Longshot: code at rva 0x{:x} starts differently from the build photomode was made on: {}", rva,
					trusted ? "found by its symbol name, used (this PC's own build of the game)" : "not used");
			return trusted;
		}

		std::uint8_t* ModuleSymbol(HMODULE m, const char* a_name, bool a_prefix);  // (defined further down)
		volatile LONG* DayActionSlot()
		{
			if (!g_longshot) return nullptr;
			static auto* const slot = []() -> volatile LONG* {
				// Longshot's game-thread action exchange (xchg [rip+x], ebx in hos_oot_lift_player) and its 100..123 hour dispatch.
				// Searched for in the function (xor ebx, ebx; xchg [rip+x], ebx / ... -100; cmp ebx, 23; ja / imul eax, ebx, 3600):
				// v3.1.1 had them at +0x4f7 / +0x1cde / +0x240b, v3.2.0 at +0x53d / +0x1d0d / +0x2466 (lea ebx, [rdi-100] became
				// add ebx, -100, and a xor edi, edi now follows the xchg).
				const auto* image = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
				// Longshot 4.0: the exchange moved into the Rust game side. game_live_cheat(id) is `mov [rip+x], ecx; ret`, the
				// main thread's phase xchg's that int and hands it to longshot_game::cheats::run, whose decoder
				// (sysmod_cheats::command::run) still takes 100..123 as "set the hour" (lea ebx, [rdx-100]; cmp ebx, 24).
				if (auto* live = ModuleSymbol(GetModuleHandleW(nullptr), "game_live_cheat", false); live && live[0] == 0x89 && live[1] == 0x0d && live[6] == 0xc3) {
					std::int32_t disp = 0;
					std::memcpy(&disp, live + 2, 4);
					auto* action = live + 6 + disp;
					MEMORY_BASIC_INFORMATION region{};
					if (!VirtualQuery(action, &region, sizeof region) || region.AllocationBase != image || region.State != MEM_COMMIT ||
						!(region.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) || (region.Protect & PAGE_GUARD)) return nullptr;
					log::Info("Longshot 4: day hour requests go through game_live_cheat's slot");
					return reinterpret_cast<volatile LONG*>(action);
				}
				const std::size_t lift = HostRva("hos_oot_lift_player", 0x205f5630);
				constexpr int any = 0x100;
				const std::size_t exchange = FindHostCode(image, lift, 0x1000, { 0x31, 0xdb, 0x87, 0x1d, any, any, any, any });
				if (!exchange || !FindHostCode(image, lift, 0x3000, { 0x9c, 0x83, 0xfb, 0x17, 0x0f, 0x87 }) ||
					!FindHostCode(image, lift, 0x3000, { 0x69, 0xc3, 0x10, 0x0e, 0x00, 0x00, 0x48, 0x89, 0x47, 0x08 })) return nullptr;
				std::int32_t disp = 0;
				std::memcpy(&disp, image + exchange + 4, 4);
				MEMORY_BASIC_INFORMATION region{};
				auto* action = const_cast<std::uint8_t*>(image) + exchange + 8 + disp;
				if (!VirtualQuery(action, &region, sizeof region) || region.AllocationBase != image ||
					region.State != MEM_COMMIT || !(region.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) ||
					(region.Protect & PAGE_GUARD)) return nullptr;
				return reinterpret_cast<volatile LONG*>(action);
			}();
			return slot;
		}
	}

	bool CanSetDayHour()
	{
		if (!DayActionSlot() || Rd<std::uint64_t>(WorldClock()) != 0x84c12af0) return false;
		double seconds = 0;
		return ClockSeconds(seconds);
	}

	namespace
	{
		std::atomic<std::int32_t> g_holdWriteSecs{ -1 };  // (Hold Daytime on Longshot 4.0: see HoldDaytimeTick)
		volatile char* DayIncrementOpcode();
		bool HoldByWriting();
	}

	bool RequestDayHour(int hour)
	{
		if (hour < 0 || hour >= 24 || !CanSetDayHour()) return false;
		// Longshot 4.0 takes the request (the cheat decoder reads 100 + hour) but the clock did not move in the lab (runs b3,
		// 2026-12-06: asked for 21:00 and 13:00, the clock stayed at 16:30 / 16:45). There the clock is written directly, as a
		// typed time is.
		if (!DayIncrementOpcode() && HoldByWriting()) return RequestDayTime(hour, 0);
		if (InterlockedCompareExchange(DayActionSlot(), 100 + hour, 0) != 0) return false;
		if (g_holdWriteSecs.load() >= 0) g_holdWriteSecs = hour * 3600;  // (held: the new hour is the one held)
		AllowFrozenUpdates(750);
		return true;
	}

	bool RequestDayTime(int hour, int minute)
	{
		if (hour < 0 || hour >= 24 || minute < 0 || minute >= 60 || !CanSetDayHour()) return false;
		const auto clock = WorldClock();
		if (!clock || clock >= kGuestSize - 0x60) return false;
		const auto flags = g_longshot ? Rd<std::uint32_t>(clock + 8) : 0;
		const std::uint32_t secs = static_cast<std::uint32_t>(hour * 3600 + minute * 60);
		// Write exact HH:MM directly into Longshot's active world clock block (and shadow block)
		Wr(clock + ((flags & 0x200) ? 0x58ULL : 0x28ULL), secs);
		if (g_holdWriteSecs.load() >= 0) g_holdWriteSecs = static_cast<std::int32_t>(secs);
		AllowFrozenUpdates(250);
		return true;
	}

	namespace
	{
		bool g_daytimeHeld = false;
		volatile char* DayIncrementOpcode()
		{
			if (!DayActionSlot()) return nullptr;  // validates the v3.1.1 host image
			static auto* const opcode = []() -> volatile char* {
				auto* image = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
				constexpr std::uint8_t clockAdvance[] = {
					0x8b, 0x54, 0x07, 0x3c, 0x48, 0x89, 0x56, 0x40, 0x44, 0x8b, 0x44, 0x07,
					0x28, 0x8b, 0x4c, 0x07, 0x2c, 0x49, 0x01, 0xd0, 0x45, 0x89, 0xc1
				};
				const std::size_t at = HostRva("f_803edf70", 0x0fabdb50) + 0xe51;
				if (!HostCodeMatches(image, at, clockAdvance)) return nullptr;
				return reinterpret_cast<char*>(image + at + 18);
			}();
			return opcode;
		}
		// Longshot 4.0's rebuilt clock code no longer has 3.x's ADD to patch. There the hold writes the held seconds back into
		// the world clock every present instead (as typing a time does); the clock may tick for a frame in between.
		bool HoldByWriting() { return !DayIncrementOpcode() && DayActionSlot() && g_longshot; }
	}
	namespace
	{
		void HoldDaytimeTick()
		{
			const auto secs = g_holdWriteSecs.load(std::memory_order_relaxed);
			if (secs < 0 || !g_base) return;
			const auto clock = WorldClock();
			if (!clock || clock >= kGuestSize - 0x60 || Rd<std::uint64_t>(clock) != 0x84c12af0 || (Rd<std::uint32_t>(clock + 8) & 0x200)) {
				g_holdWriteSecs = -1, g_daytimeHeld = false;  // (left normal gameplay: let go)
				return;
			}
			if (Rd<std::uint32_t>(clock + 0x28) != static_cast<std::uint32_t>(secs)) Wr(clock + 0x28ULL, static_cast<std::uint32_t>(secs));
		}
	}

	bool CanHoldDaytime()
	{
		const auto clock = WorldClock();
		return clock && Rd<std::uint64_t>(clock) == 0x84c12af0 &&
		       !(Rd<std::uint32_t>(clock + 8) & 0x200) && (DayIncrementOpcode() || HoldByWriting());
	}

	bool DaytimeHeld() { return g_daytimeHeld; }

	bool SetDaytimeHeld(bool hold)
	{
		if (hold == g_daytimeHeld) return true;
		if (hold && !CanHoldDaytime()) return false;
		if (!DayIncrementOpcode() && HoldByWriting()) {
			double s = 0;
			if (hold && !ClockSeconds(s)) return false;
			g_holdWriteSecs = hold ? static_cast<std::int32_t>(s) : -1;
			g_daytimeHeld = hold;
			return true;
		}
		auto* opcode = DayIncrementOpcode();
		if (!opcode) return false;
		auto* address = const_cast<char*>(opcode);
		DWORD access = 0;
		if (!VirtualProtect(address, 1, PAGE_EXECUTE_READWRITE, &access)) return false;
		// ADD r8, rdx -> CMP r8, rdx. The following shift replaces the flags before use.
		// Both instructions are the same length and a single opcode byte changes atomically.
		const char expected = hold ? 0x01 : 0x39;
		const char desired = hold ? 0x39 : 0x01;
		const char previous = _InterlockedCompareExchange8(opcode, desired, expected);
		FlushInstructionCache(GetCurrentProcess(), address, 1);
		DWORD unused = 0;
		VirtualProtect(address, 1, access, &unused);
		if (previous != expected && (hold || previous != desired)) return false;
		g_daytimeHeld = hold;
		return true;
	}

	namespace
	{
		using GuestAddress = std::uint64_t;
		using GuestFunction = void (*)(void*);
		using PlayerUpdate = void (*)(void*, GuestAddress);
		constexpr GuestAddress kNativeSpotType = 0x84bab3e8;
		constexpr GuestAddress kNativeSpotPoolType = 0x84baa980;
		constexpr std::size_t kGuestContextSize = 0x360;
		constexpr int kSpotSlots = 600;
		constexpr int kSpotSize = 392;

		struct SpotPool
		{
			GuestAddress manager = 0;
			GuestAddress address = 0;
			GuestAddress first = 0;
		};

		struct OwnedSpot
		{
			GuestAddress address = 0;
			GuestAddress attachment = 0;
			NativeSpot applied;
		};

		SRWLOCK g_spotLock = SRWLOCK_INIT;
		std::array<NativeSpot, kMaxNativeSpots> g_requestedSpots{};
		std::array<OwnedSpot, kMaxNativeSpots> g_ownedSpots{};
		std::size_t g_requestedSpotCount = 0;
		GuestAddress g_ownedPool = 0;
		PlayerUpdate g_playerUpdate = nullptr;
		GuestFunction g_acquireSpot = nullptr, g_returnSpot = nullptr;

		SpotPool FindSpotPool()
		{
			if (!g_base) return {};
			const auto system = Rd<GuestAddress>(Rd<GuestAddress>(0x84c9e740));
			const auto graphics = system ? Rd<GuestAddress>(system + 0x1e8) : 0;
			const auto manager = graphics ? Rd<GuestAddress>(graphics + 0xba0) : 0;
			const auto pool = manager ? Rd<GuestAddress>(manager + 96) : 0;
			if (!pool || Rd<GuestAddress>(pool) != kNativeSpotPoolType ||
				Rd<std::uint32_t>(pool + 60) != kSpotSlots || Rd<GuestAddress>(pool + 48) != pool + 120) return {};
			return { manager, pool, pool + 120 };
		}

		bool IsActiveSpot(const SpotPool& pool, GuestAddress spot)
		{
			if (spot < pool.first || spot >= pool.first + kSpotSlots * kSpotSize ||
				(spot - pool.first) % kSpotSize != 0 || Rd<GuestAddress>(spot) != kNativeSpotType ||
				Rd<GuestAddress>(spot + 240) != pool.manager) return false;
			const auto list = Rd<GuestAddress>(pool.address + 80);
			const auto count = Rd<std::uint32_t>(pool.address + 72);
			if (!list || count > kSpotSlots) return false;
			for (std::uint32_t i = 0; i < count; ++i)
				if (Rd<GuestAddress>(list + i * sizeof(GuestAddress)) == spot) return true;
			return false;
		}

		bool IsOwnedSpot(const SpotPool& pool, const OwnedSpot& spot)
		{
			if (!spot.address || !IsActiveSpot(pool, spot.address) ||
				Rd<GuestAddress>(spot.address + 248) || Rd<GuestAddress>(spot.address + 256) != spot.attachment) return false;
			return Rd<std::array<float, 3>>(spot.address + 332) == spot.applied.position;
		}

		std::atomic<float> g_nativeGain{ 1.0F };   // lab: native spot intensity x (hk nativegain)
		std::atomic<float> g_nativeSrc{ 0.05F };   // lab: native spot source radius in m (hk nativesrc)
		std::atomic<float> g_nativeRange{ 1.0F };  // lab: native spot range x (hk nativerange)
		std::atomic<bool>  g_nativeFog{ false };   // lab: hk nativefog 1 = let our spots light the game's volumetric fog (spot +307 bit 0)
		std::atomic<int>   g_nativeOr{ 0 }, g_nativeClear{ 0 };  // lab: flag bits set / cleared at +306 (hk nativebits <set> <clear>)
		std::array<std::atomic<int>, 8> g_nativePokeOff{};  // lab: float fields forced at these offsets (hk nativepoke <off> <value>; 0 = slot unused)
		std::array<std::atomic<float>, 8> g_nativePokeVal{};
		std::array<std::atomic<int>, 8> g_nativeByteOff{}, g_nativeByteVal{};
		// ---- lab: native POINT probe (go native, 2026-11-27). Point pool = light manager +88 (type 0x84baa8e0, 400 slots of 392 bytes,
		// element type 0x84baadb0); acquire = its vtable +16 (guest 0x831e9f30, host RVA 0x1690ddf0), return = +24 (guest 0x80af0f10,
		// host RVA 0x113186a0). Field layout NOT known: the probe writes the spot's offsets and dumps the slot.
		std::atomic<int>   g_pointProbe{ 0 };     // 1 = acquire one and write, 2 = return it
		std::atomic<GuestAddress> g_pointSlot{ 0 };
		std::array<float, 8> g_pointArgs{};      // x y z (game axes) intensity range r g b
		void ApplyProbePoint(GuestAddress p)
		{
			const std::array<float, 3> pos{ g_pointArgs[0], g_pointArgs[1], g_pointArgs[2] }, col{ g_pointArgs[5], g_pointArgs[6], g_pointArgs[7] };
			Wr(p + 24, col);
			Wr(p + 40, g_pointArgs[3]);
			Wr(p + 44, 0.05F);
			Wr(p + 264, std::uint32_t{ 1 });
			Wr(p + 332, pos);
			Wr(p + 364, g_pointArgs[4]);
			Wr(p + 306, static_cast<std::uint8_t>((Rd<std::uint8_t>(p + 306) | 1) & ~0x20));
		}
		void DumpGuest(const char* what, GuestAddress a)
		{
			std::string s;
			for (GuestAddress off = 0; off < 392; off += 4) {
				const auto u = Rd<std::uint32_t>(a + off); float f; std::memcpy(&f, &u, 4);
				if (u) s += std::format(" {}:{:08x}/{:.4g}", off, u, f);
			}
			log::Info("hookshot: {} at 0x{:x}:{}", what, a, s);
		}
		void ApplyNativeSpot(GuestAddress spot, const NativeSpot& light)
		{
			Wr(spot + 24, light.color);
			Wr(spot + 40, light.intensity * g_nativeGain.load());
			Wr(spot + 44, light.source * g_nativeSrc.load() / 0.05F);  // (hk nativesrc scales it: 0.05 = as asked)
			Wr(spot + 264, std::uint32_t{ 1 });
			Wr(spot + 332, light.position);
			Wr(spot + 344, light.direction);
			Wr(spot + 356, light.inner);
			Wr(spot + 360, light.outer);
			if (g_nativeRange.load() > 0) Wr(spot + 364, light.range * g_nativeRange.load());  // (lab: hk nativerange 0 = leave +364 to the game)
			// Use the renderer channel seen on Castle Town's placed spotlights. Bit 5 selects a different light path.
			Wr(spot + 306, static_cast<std::uint8_t>((((Rd<std::uint8_t>(spot + 306) | 1) & ~0x20) | g_nativeOr.load()) & ~g_nativeClear.load()));
			// (lights round 14: +307 bit 0 = this light also lights the game's volumetric fog. Lab k36 / k37: with it set, a bright front
			// light veils the frame in grey haze (background 24.9 vs 5.8 with it clear); the other 7 bits changed nothing. Cleared by default.)
			Wr(spot + 307, static_cast<std::uint8_t>((Rd<std::uint8_t>(spot + 307) & ~1) | (g_nativeFog.load() ? 1 : 0)));
			for (std::size_t k = 0; k < g_nativePokeOff.size(); ++k)
				if (const int off = g_nativePokeOff[k].load(); off > 0 && off < 392) Wr(spot + static_cast<GuestAddress>(off), g_nativePokeVal[k].load());
			for (std::size_t k = 0; k < g_nativeByteOff.size(); ++k)  // (lab: hk nativebyte <off> <0..255>, hk nativebyte clear)
				if (const int off = g_nativeByteOff[k].load(); off > 0 && off < 392) Wr(spot + static_cast<GuestAddress>(off), static_cast<std::uint8_t>(g_nativeByteVal[k].load()));
		}

		void MuteNativeSpot(GuestAddress spot)
		{
			Wr(spot + 306, static_cast<std::uint8_t>(Rd<std::uint8_t>(spot + 306) & ~1));
			Wr(spot + 307, static_cast<std::uint8_t>(Rd<std::uint8_t>(spot + 307) | 1));  // (the pool's slots come with the fog bit set: put it back)
		}

		GuestAddress CallGuestFunction(void* context, GuestFunction function, GuestAddress first,
			GuestAddress second = 0, GuestAddress resultAddress = 0)
		{
			std::array<std::uint8_t, kGuestContextSize> saved;
			std::memcpy(saved.data(), context, saved.size());
			auto* arguments = static_cast<GuestAddress*>(context);
			arguments[0] = first;
			arguments[1] = second;
			arguments[2] = 0;
			arguments[8] = resultAddress;
			function(context);
			const auto result = arguments[0];
			std::memcpy(context, saved.data(), saved.size());
			return result;
		}

		constexpr GuestAddress kSceneScratch = 0x7000000000ULL;
		constexpr std::size_t kSceneEventSize = 0x400;
		constexpr std::size_t kSceneScratchBytes = kMaxSceneActors * kSceneEventSize;  // spawn events; the pose workspace follows, the same size
		static_assert(kSceneScratchBytes % 4096 == 0);
		std::size_t kSceneBeginRva() { return HostRva("f_827062b0", 0x14c84ad0); }
		std::size_t kScenePollRva() { return HostRva("f_82706400", 0x14c84f60); }
		std::size_t kSceneLeaveRva() { return HostRva("f_82706480", 0x14c85460); }
		std::size_t kSceneGetRefRva() { return HostRva("f_8015d130", 0xebe54c0); }
		std::size_t kSceneDropRefRva() { return HostRva("f_8002c660", 0xe8d4080); }
		std::size_t kSceneTransformRva() { return HostRva("f_80c8fd60", 0x155835f0); }
		std::size_t kScenePoseRva() { return HostRva("f_826403b0", 0x1485b930); }
		constexpr ScenePose kGuardPoses[]{
			{ "Default", "Wait", 0 }, { "Salute", "Greeting", 25 }, { "Standing Sleep", "Act_StandSleep", 25 }
		};
		// Use states and monster stances: command names from each actor's own AS file (romfs AS/<pack>.root.asb.zs, the user
		// 2026-11-29: "no way to cycle the item states, bow drawn, slingshot pulled", "redeads only spawn sitting"). Which ones
		// hold as a still pose under the monster's own AI is checked in the lab (CLAUDE.md), not guessed. Entry 0 is never sent
		// at spawn (SceneAnimationPlayback starts at 0), so it names what the actor does by itself: a Redead sits.
		constexpr ScenePose kBowPoses[]{
			{ "Default", "Equiped", 0 }, { "Drawn", "Draw", 20 }, { "Shot", "Shoot", 6 }
		};
		// Shields (Weapon_Shield / Weapon_Shield_Hylian graphs): Carry / Grab. Without one the ArmStrap joint sits in its rest
		// pose and draws as two poles under the shield (the user 2026-11-29: "visual bug with the shields, all shields").
		constexpr ScenePose kShieldPoses[]{
			{ "Carried", "Carry", -20 }, { "In Hand", "Grab", 20 }
		};
		constexpr ScenePose kSlingshotPoses[]{
			{ "Default", "Equiped", 0 }, { "Pulled", "Draw", 20 }, { "Shot", "Shoot", 6 }
		};
		constexpr ScenePose kReDeadPoses[]{
			{ "Sitting", "SitDown", 30 }, { "Standing", "Standing", 40 }, { "Shout", "Shout", 20 }, { "Crying", "CryStanding", 20 },
			{ "Walk", "Walk_A", 15 }, { "Attack", "Attack_Loop", 10 }, { "Tired", "Tired_Loop", 10 }, { "Stunned", "Stun_Lp", 10 }
		};
		constexpr ScenePose kDodongoPoses[]{
			{ "Idle", "Wait_Lower", 0 }, { "Walk", "Walk_L30", 15 }, { "Inhale", "Inhale_Loop", 10 }, { "Breathe Fire", "Fire_St", 20 },
			{ "Spot You", "Discover", 20 }, { "Stunned", "Stun_Loop", 10 }
		};
		struct NamedMonsterPoses { std::string_view pack; std::span<const ScenePose> poses; };
		constexpr NamedMonsterPoses kMonsterPoses[]{
			{ "Enemy_ReDead", kReDeadPoses }, { "Enemy_ReDead_AlwaysRespawn", kReDeadPoses }, { "Enemy_ReDead_ClimaxOnly", kReDeadPoses },
			{ "Enemy_Dodongo", kDodongoPoses }
		};
		constexpr ScenePose kChildZeldaPoses[]{
			{ "Default", "Wait", 0 }, { "Hands Clasped", "Greeting", 25 }
		};
		constexpr ScenePose kAdultZeldaPoses[]{
			{ "Default", "Wait", 0 }, { "Prayer", "Act_Pray", 40 },
			{ "Cast Magic", "Act_Magic_Loop", 30 }, { "Hands Outstretched", "Act_Hold", 27 }
		};
		constexpr ScenePose kSheikPoses[]{
			{ "Default", "Wait", 0 }, { "Arms Folded", "Act_FoldArm_Wait", 25 }
		};
		constexpr ScenePose kSariaPoses[]{
			{ "Default", "Wait", 0 }, { "Play Ocarina", "Act_Playing_Ocarina", 36 },
			{ "Wave", "Act_Call_Hello", 20 }, { "Curious", "Act_Interest", 28 }
		};
		constexpr ScenePose kAdultMalonPoses[]{
			{ "Default", "Wait", 0 }, { "Sing", "Act_Song_Wait", 32 },
			{ "Cheer", "Act_Cheer_Wait", 30 }, { "Starting Signal", "Act_StartingSignal", 36 }
		};
		constexpr ScenePose kChildMalonPoses[]{
			{ "Default", "Wait", 0 }, { "Sing", "Act_Song_Wait", 32 },
			{ "Dozing", "Act_Malon_Sleep", 30 }, { "Wave", "Greeting", 25 }
		};
		constexpr ScenePose kImpaPoses[]{
			{ "Default", "Wait", 0 }, { "Open Palms", "Greeting", 25 }
		};
		constexpr ScenePose kDaruniaPoses[]{
			{ "Default", "Wait", 0 }, { "Raised Fist", "Act_Joy_Wait", 30 }
		};
		// Link's fighting poses (the user 2026-11-30: "links weapon holding, aiming, attacking ... jumping attacks, as well as dodging").
		// A spawned Link plays almost none of his own commands (the player graph waits for the player's code), so these are
		// still poses from the pose bank (poses.pmbank, sections Player_Child / Player_Adult): recorded from the live child Link
		// doing each move in the lab (bankcap), the adult's entries are the child's joint rotations on the adult's bones.
		// Ready Stance and the child's Shield Up also play as clips. Aiming: the child's Fairy Slingshot (ZR held; Slingshot Shot =
		// the moment ZR is let go); the adult's Bow Aim / Bow Shot are that slingshot recording moved onto his bones (ESTIMATE: the
		// lab save has no bow, hookshot or boomerang). The slingshot / bow prop goes in the right hand.
		constexpr ScenePose kAdultLinkPoses[]{
			{"Default", "Wait", 0}, {"Ready Stance", "LockOnWait", 10},
		};
		constexpr ScenePose kChildLinkPoses[]{
			{"Default", "Wait", 0}, {"Ready Stance", "LockOnWait", 10}, {"Shield Up", "CrouchGuard", 10},
		};
		constexpr ScenePose kNabooruPoses[]{
			{ "Default", "Wait", 0 }, { "Arms Folded", "Act_FoldArm_Wait", 25 }
		};
		constexpr ScenePose kMidoPoses[]{
			{ "Default", "Wait", 0 }, { "Hands on Hips", "Act_Arrogant", 30 },
			{ "Arms Folded", "Act_Talk_Sulk", 32 }, { "Defiant Crouch", "Act_Talk_Regrettable", 28 }
		};
		constexpr ScenePose kTalonPoses[]{
			{ "Default", "Wait", 0 }, { "Sleep on Side", "Act_Sleep_R", 35 },
			{ "Raise Hand", "Act_Cuccogame_Start", 30 }, { "Celebrate", "Act_Cuccogame_Success", 30 }
		};
		constexpr ScenePose kChildRutoPoses[]{
			{ "Default", "Wait", 0 }, { "Sulk", "Act_Sulk_Wait", 28 },
			{ "Seated Look", "Act_LiftRest_LookAround", 24 }, { "Cheeks in Hands", "Act_Talk_Love", 30 }
		};
		constexpr ScenePose kAdultRutoPoses[]{
			{ "Default", "Wait", 0 }, { "Dive", "Act_Dive", 32 }
		};
		constexpr ScenePose kAdultZeldaExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Surprised", "Face_Surprise_Default", 25 },
			{ "Stern", "Face_Zelda_Panic", 25 }, { "Eyes Closed", "Face_Def_Pray_Loop", 25 },
			{ "Sad", "Face_Listless_Default", 27 }, { "Determined", "Face_Desperate_Default", 18 }
		};
		constexpr ScenePose kChildZeldaExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Concerned", "Face_Damage", 18 }
		};
		constexpr ScenePose kSariaExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Smile", "Face_Act_Call_Hello_Wait", 32 },
			{ "Ocarina Focus", "Face_Act_Playing_Ocarina_Wait", 25 }
		};
		constexpr ScenePose kChildRutoExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Wince", "Face_Damage", 18 },
			{ "Grumpy", "Face_Act_Grumpy", 27 }, { "Bashful", "Face_Act_Talk_Love", 18 }
		};
		constexpr ScenePose kDaruniaExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Frown", "Face_Act_Badmood_Wait", 30 },
			{ "Grin", "Face_Act_Ocarina_Applause", 26 }, { "Grimace", "Face_Damage", 18 }
		};
		constexpr ScenePose kAdultMalonExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Worried", "Face_Damage", 18 }
		};
		constexpr ScenePose kChildMalonExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Sad", "Face_Damage", 18 }
		};
		constexpr ScenePose kTalonExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Happy", "Face_Act_Ranch_Wait", 27 },
			{ "Wince", "Face_Damage", 18 }
		};
		constexpr ScenePose kMidoExpressions[]{
			{ "Default", "Face_Default", 0 }, { "Angry", "Face_Act_Talk_Blowup_Wait", 27 },
			{ "Gasp", "Face_Damage", 18 }
		};
		constexpr ScenePose kGoron001Expressions[]{
			{ "Default", "Face_Default", 0 }, { "Happy", "Face_Act_Dance", 27 },
			{ "Sad", "Face_Act_Cry_Default", 27 }
		};
		struct NamedSceneCharacter
		{
			std::string_view pack, label;
			std::span<const ScenePose> poses{};
			std::span<const ScenePose> expressions{};
		};
		constexpr NamedSceneCharacter kNamedSceneCharacters[]{
			{ "Npc_Hylia_Zelda_Adult", "Zelda (Adult)", kAdultZeldaPoses, kAdultZeldaExpressions },
			{ "Npc_Hylia_Zelda_Child", "Zelda (Child)", kChildZeldaPoses, kChildZeldaExpressions },
			{ "Npc_Hylia_Sheik_Adult", "Sheik", kSheikPoses },
			{ "Npc_Kokiri_Saria_Child", "Saria (Child)", kSariaPoses, kSariaExpressions },
			{ "Npc_Kokiri_Saria_Adult", "Saria (Adult era)" },
			{ "Npc_Hylia_Malon_Adult", "Malon (Adult)", kAdultMalonPoses, kAdultMalonExpressions },
			{ "Npc_Hylia_Malon_Child", "Malon (Child)", kChildMalonPoses, kChildMalonExpressions },
			{ "Npc_Hylia_Impa_Child", "Impa (Child era)", kImpaPoses },
			{ "Dm_Npc_Hylia_Impa_Adult", "Impa (Cutscene)" },
			{ "Dm_Npc_Gerudo_Ganondorf", "Ganondorf (Cutscene)" },
			{ "Dm_Npc_Hylia_Rauru", "Rauru (Cutscene)" },
			{ "Npc_Goron_Darunia_Adult", "Darunia (Adult era)", kDaruniaPoses, kDaruniaExpressions },
			{ "Npc_Goron_001_Child", "Goron 001 Child", {}, kGoron001Expressions },
			{ "Npc_Gerudo_Nabooru_Adult", "Nabooru (Adult)", kNabooruPoses },
			{ "Npc_Kokiri_Mido_Child", "Mido (Child era)", kMidoPoses, kMidoExpressions },
			{ "Npc_Hylia_Talon_Child", "Talon (Child era)", kTalonPoses, kTalonExpressions },
			{ "Npc_Zora_Ruto_Child_001", "Ruto (Child)", kChildRutoPoses, kChildRutoExpressions },
			{ "Npc_Zora_Ruto_Adult_001", "Ruto (Adult)", kAdultRutoPoses },
			{ "Npc_Zora_KingZora_child", "King Zora (Child era)" },
			{ "Npc_Zora_KingZora_adult", "King Zora (Adult era)" },
			{ "Npc_Goron_Darunia_Child", "Darunia (Child era)" },
			{ "Dm_Npc_Goron_Darunia_Adult", "Darunia (Cutscene)" },
			{ "Npc_Goron_DaruniaJr_Adult", "Darunia's Son" },
			{ "Npc_Goron_Biggoron_Adult", "Biggoron" },
			{ "Npc_Goron_Medigoron_Child", "Medigoron (Child era)" },
			{ "Npc_Goron_Medigoron_Adult", "Medigoron (Adult era)" },
			{ "Npc_Hylia_Dampe_001", "Dampe (Graveyard)" },
			{ "Npc_Hylia_Dampe_002", "Dampe (Race)" },
			{ "Npc_Hylia_Ingo_001_Child", "Ingo (Child era)" },
			{ "Npc_Hylia_Ingo_001_Adult", "Ingo (Adult era)" },
			{ "Npc_Hylia_Ingo_002_Adult", "Ingo (Ranch)" },
			{ "Npc_Hylia_Ingo_003_Adult", "Ingo (Horse race)" },
			{ "Npc_Hylia_RunningMan_Child", "Running Man (Child era)" },
			{ "Npc_Hylia_RunningMan_Adult", "Running Man (Adult era)" },
			{ "Npc_Kokiri_Fado_Child", "Fado (Child era)" },
			{ "Npc_Kokiri_Fado_Adult", "Fado (Adult era)" },
			{ "Npc_Kaepora", "Kaepora Gaebora" },
			{ "Npc_Kaepora_DeathMountainTrail", "Kaepora Gaebora (Death Mountain Trail)" },
			{ "Npc_Kaepora_LakeHylia", "Kaepora Gaebora (Lake Hylia)" },
			{ "Npc_DekuTreeChild", "Deku Tree Sprout" },
			{ "Npc_DekuTreeChild_DefaultActor", "Deku Tree Sprout (Default)" },
			{ "Npc_SkullKid_Child", "Skull Kid (Lost Woods)" },
			{ "Npc_SkullKid_Child_02", "Skull Kid (Ocarina session 1)" },
			{ "Npc_SkullKid_Child_03", "Skull Kid (Ocarina session 2)" },
			{ "Npc_Gerudo_FortressGuard", "Gerudo Fortress Guard" },
			{ "Npc_Gerudo_Nabooru_Child", "Nabooru (Child era)" },
			{ "Dm_Npc_Gerudo_Nabooru_Adult", "Nabooru (Cutscene)" },
			{ "Dm_Npc_Kotake", "Kotake (Cutscene)" },
			{ "Dm_Npc_Koume", "Koume (Cutscene)" },
			// Shop and game keepers (the Shopkeepers list). What each one runs is from the game's own files: the scene file
			// that places it (Banc) and the event files that name it (scratch/lod/shops.py, shops2.py): 067 is only in
			// MiniGame_BombchuBowling, 019 in MiniGame_HitTarget, 022 in MiniGame_SequentialChoiceTreasure, 023 with
			// Market_HappyMaskShop_Talking, 048 with GhostShop_CouponNum. 018, 020, 021 and 046 are shops whose goods the
			// files do not name plainly, so they carry their place and number only.
			{ "Npc_Hylia_067_Shop_Child", "Bombchu Bowling Keeper (Market)" },
			{ "Npc_Hylia_019_Shop_Child", "Shooting Gallery Keeper (Market)" },
			{ "Npc_Hylia_019_Shop_Adult", "Shooting Gallery Keeper (Kakariko)" },
			{ "Npc_Hylia_022_Shop_Child", "Treasure Chest Game Keeper (Market)" },
			{ "Npc_Hylia_023_Shop_Child", "Happy Mask Shop Keeper (Market)" },
			{ "Npc_Hylia_048_BottleShop", "Ghost Shop Keeper (Market, Adult era)" },
			{ "Npc_Hylia_046_BottleShop_Child", "Bottle Shop Keeper 046" },
			{ "Npc_Hylia_018_Shop_Child", "Market Shopkeeper 018" },
			{ "Npc_Hylia_018_Shop_Adult", "Kakariko Shopkeeper 018" },
			{ "Npc_Hylia_020_Shop_Child", "Market Shopkeeper 020" },
			{ "Npc_Hylia_020_Shop_Adult", "Kakariko Shopkeeper 020" },
			{ "Npc_Hylia_021_Shop_Child", "Market Shopkeeper 021" },
			{ "Npc_Goron_011_Shop_Child", "Goron Shopkeeper (Child era)" },
			{ "Npc_Goron_011_Shop_Adult", "Goron Shopkeeper (Adult era)" },
			{ "Npc_Zora_011_Shop_Child", "Zora Shopkeeper (Child era)" },
			{ "Npc_Zora_011_Shop_Adult", "Zora Shopkeeper (Adult era)" },
			{ "Npc_Kokiri_001_Shop_Child", "Kokiri Shopkeeper (Child era)" },
			{ "Npc_Kokiri_001_Shop_Adult", "Kokiri Shopkeeper (Adult era)" },
			{ "Npc_Kokiri_001_Shop_Child_ShortStock", "Kokiri Shopkeeper (Short stock)" }
		};
		std::size_t kFindSceneJointRva() { return HostRva("f_801d3620", 0xea87cf0); }
		std::size_t kCalculateSceneJointsRva() { return HostRva("f_81501180", 0x2328f00); }
		constexpr int kLocalJointStride = 96, kLocalJointMatrix = 32;
		using JointMatrix = std::array<float, 16>;
		struct PoseAngle { std::string_view joint; std::array<float, 3> degrees; };
		constexpr SceneSharedPose SharedPose(std::string_view key, std::string_view label, std::initializer_list<PoseAngle> angles)
		{
			SceneSharedPose pose{ key, label };
			for (const auto& angle : angles) {
				const auto joint = std::ranges::find(kSceneJoints, angle.joint, &SceneJoint::bone);
				pose.rotation[joint - kSceneJoints.begin()] = angle.degrees;
			}
			return pose;
		}
		// shared poses written from the bind pose's arms (model poses "m-...", T-Pose, A-Pose), not from the character's idle
		constexpr bool FromBind(std::string_view key) { return key.starts_with("m-") || key == "t-pose" || key == "a-pose"; }
		constexpr SceneSharedPose kSharedPoses[]{
			SharedPose("none", "Off", {}),
			// T / A-Pose start from the bind pose like the model poses (FromBind): from the idle, Nabooru's hands-on-hips idle kept
			// her elbows bent (the user 2026-11-29: "t-pose and a pose broke for nabooru again"). Zelda's bind IS a T-pose.
			SharedPose("t-pose", "T-Pose", { { "Arm_1_L", { 0, 0, 0 } }, { "Arm_2_L", { 0, 0, 0 } }, { "Arm_1_R", { 0, 0, 0 } }, { "Arm_2_R", { 0, 0, 0 } } }),
			SharedPose("a-pose", "A-Pose", { { "Arm_1_L", { 0, -40, 0 } }, { "Arm_2_L", { 0, 0, -6 } }, { "Arm_1_R", { 0, -40, 0 } }, { "Arm_2_R", { 0, 0, -6 } } }),
			SharedPose("bow-respect", "Respectful Bow", { { "Spine_1", { 0, 0, 22 } }, { "Spine_2", { 0, 0, 20 } }, { "Neck", { 0, 0, 12 } }, { "Head", { 0, 0, 14 } } }),
			SharedPose("over-shoulder", "Over the Shoulder", { { "Spine_1", { 20, 0, 0 } }, { "Spine_2", { 24, 0, 0 } }, { "Neck", { 14, 0, 0 } }, { "Head", { 28, 6, -4 } } }),
			SharedPose("head-turn-left", "Look Left", { { "Head", { 28, 0, 0 } } }),
			SharedPose("head-turn-right", "Look Right", { { "Head", { -28, 0, 0 } } }),
			SharedPose("head-tilt", "Head Tilt", { { "Head", { 0, 22, 0 } } }),
			// the poses from before 2026-11-24, kept so older Save States and custom poses that name them still load
			SharedPose("head-raise", "Chin Up", { { "Head", { 0, 0, -19 } } }),
			SharedPose("head-lower", "Chin Down", { { "Head", { 0, 0, 19 } } }),
			SharedPose("upper-body-angle", "Angle Torso", { { "Spine_2", { 0, 28, 0 } }, { "Head", { 0, -15, 0 } } }),
			SharedPose("left-elbow-out", "Left Elbow Out", { { "Arm_1_L", { 45, 35, -45 } }, { "Arm_2_L", { 0, 0, 110 } } }),
			SharedPose("right-elbow-out", "Right Elbow Out", { { "Arm_1_R", { 45, 35, -45 } }, { "Arm_2_R", { 0, 0, 110 } } }),
			SharedPose("shoulders-out", "Shoulders Out", { { "Arm_1_L", { 0, 20, 0 } }, { "Arm_1_R", { 0, 20, 0 } } }),
			SharedPose("turn-torso-left", "Turn Torso Left", { { "Spine_1", { 14, 0, 0 } }, { "Spine_2", { 20, 0, 0 } } }),
			SharedPose("turn-torso-right", "Turn Torso Right", { { "Spine_1", { -14, 0, 0 } }, { "Spine_2", { -20, 0, 0 } } }),
			SharedPose("lean-forward", "Lean Forward", { { "Spine_1", { 0, 0, 13 } }, { "Spine_2", { 0, 0, 10 } } }),
			SharedPose("lean-back", "Lean Back", { { "Spine_1", { 0, 0, -12 } }, { "Spine_2", { 0, 0, -9 } } }),
			// Model and action poses (2026-11-26). AUTHORED by us, not game data: angles found by eye on adult Zelda in the lab.
			// Keys start with "m-": the arms start from the skeleton's bind pose (a T-pose on every rig measured), so the
			// same angles give the same arms on every character. From the bind pose: Arm_1 Y + up / - down, Z + forward,
			// X turns the elbow's bend (90 = inwards with the arm down); Arm_2 Z bends the elbow.
			SharedPose("m-stand", "Model: Relaxed Stand", { { "Arm_1_L", { 79, -40, 70 } }, { "Arm_2_L", { 0, 0, 59 } }, { "Arm_1_R", { 79, -40, 70 } }, { "Arm_2_R", { 0, 0, 59 } }, { "Head", { 0, 6, 0 } }, { "Waist", { 0, 4, 0 } } }),
			SharedPose("m-hip-left", "Model: Left Hand on Hip", { { "Arm_1_L", { 75, -27, 33 } }, { "Arm_2_L", { 0, 0, 85 } }, { "Wrist_L", { 0, 0, 25 } }, { "Arm_1_R", { 0, -72, 0 } }, { "Arm_2_R", { 0, 0, 8 } }, { "Waist", { 0, 5, 0 } } }),
			SharedPose("m-hip-right", "Model: Right Hand on Hip", { { "Arm_1_R", { 75, -27, 33 } }, { "Arm_2_R", { 0, 0, 85 } }, { "Wrist_R", { 0, 0, 25 } }, { "Arm_1_L", { 0, -72, 0 } }, { "Arm_2_L", { 0, 0, 8 } }, { "Waist", { 0, -5, 0 } } }),
			SharedPose("m-hips", "Model: Hands on Hips", { { "Arm_1_L", { 75, -27, 33 } }, { "Arm_2_L", { 0, 0, 85 } }, { "Wrist_L", { 0, 0, 25 } }, { "Arm_1_R", { 75, -27, 33 } }, { "Arm_2_R", { 0, 0, 85 } }, { "Wrist_R", { 0, 0, 25 } } }),
			SharedPose("m-lean", "Model: Hip Lean", { { "Arm_1_L", { 75, -27, 33 } }, { "Arm_2_L", { 0, 0, 85 } }, { "Wrist_L", { 0, 0, 25 } }, { "Arm_1_R", { 0, -72, 0 } }, { "Arm_2_R", { 0, 0, 8 } }, { "Waist", { 0, 6, 0 } }, { "Spine_1", { 0, -6, 0 } }, { "Head", { -10, 6, 0 } } }),
			SharedPose("m-behind-head", "Model: Hand Behind Head", { { "Arm_1_L", { -90, -70, 0 } }, { "Arm_2_L", { 0, 0, 140 } }, { "Arm_1_R", { 0, -72, 0 } }, { "Arm_2_R", { 0, 0, 8 } }, { "Head", { 0, 8, 0 } } }),
			SharedPose("m-hair", "Model: Hands in Hair", { { "Arm_1_L", { -90, -70, 0 } }, { "Arm_2_L", { 0, 0, 140 } }, { "Arm_1_R", { -90, -70, 0 } }, { "Arm_2_R", { 0, 0, 140 } } }),
			SharedPose("m-head-hip", "Model: Head and Hip", { { "Arm_1_L", { -90, -70, 0 } }, { "Arm_2_L", { 0, 0, 140 } }, { "Arm_1_R", { 75, -27, 33 } }, { "Arm_2_R", { 0, 0, 85 } }, { "Wrist_R", { 0, 0, 25 } } }),
			SharedPose("m-chest", "Model: Hand to Shoulder", { { "Arm_1_R", { 40, -64, 18 } }, { "Arm_2_R", { 0, 0, 150 } }, { "Wrist_R", { 0, 0, 20 } }, { "Arm_1_L", { 0, -72, 0 } }, { "Arm_2_L", { 0, 0, 8 } } }),
			SharedPose("m-think", "Model: Thinker", { { "Arm_1_R", { 59, -49, 73 } }, { "Arm_2_R", { 0, 0, 145 } }, { "Arm_1_L", { 0, -72, 0 } }, { "Arm_2_L", { 0, 0, 8 } }, { "Head", { 0, 10, 6 } } }),
			SharedPose("m-chin", "Model: Hand on Chin", { { "Arm_1_L", { 82, -50, 58 } }, { "Arm_2_L", { 0, 0, 138 } }, { "Wrist_L", { 0, 10, 12 } }, { "Arm_1_R", { 88, -56, 36 } }, { "Arm_2_R", { 0, 0, 95 } }, { "Wrist_R", { 0, 0, 10 } }, { "Neck", { 0, -4, 4 } }, { "Head", { 6, -8, 8 } } }),
			SharedPose("m-shoulder-look", "Model: Over the Shoulder, Hand on Hip", { { "Arm_1_R", { 75, -27, 33 } }, { "Arm_2_R", { 0, 0, 85 } }, { "Wrist_R", { 0, 0, 25 } }, { "Arm_1_L", { 0, -72, 0 } }, { "Arm_2_L", { 0, 0, 8 } }, { "Spine_1", { 20, 0, 0 } }, { "Spine_2", { 24, 0, 0 } }, { "Neck", { 14, 0, 0 } }, { "Head", { 28, 6, -4 } } }),
			SharedPose("m-victory", "Action: Victory", { { "Arm_1_L", { 0, 50, 0 } }, { "Arm_2_L", { -100, 0, 0 } }, { "Wrist_L", { -60, 0, 0 } }, { "Arm_1_R", { 0, 50, 0 } }, { "Arm_2_R", { -100, 0, 0 } }, { "Wrist_R", { -60, 0, 0 } }, { "Spine_1", { 0, 0, -8 } } }),
			SharedPose("m-cheer", "Action: Cheer", { { "Arm_1_R", { 0, 70, 0 } }, { "Arm_2_R", { -100, 0, 0 } }, { "Wrist_R", { -60, 0, 0 } }, { "Arm_1_L", { 75, -27, 33 } }, { "Arm_2_L", { 0, 0, 85 } }, { "Wrist_L", { 0, 0, 25 } }, { "Waist", { 0, 6, 0 } } }),
			SharedPose("m-guard", "Action: Fighting Guard", { { "Arm_1_L", { 0, -45, 45 } }, { "Arm_2_L", { 0, 0, 110 } }, { "Arm_1_R", { 0, -45, 45 } }, { "Arm_2_R", { 0, 0, 110 } }, { "Spine_2", { 15, 0, 0 } } }),
			SharedPose("m-point", "Action: Point Ahead", { { "Arm_1_R", { 0, 0, 80 } }, { "Arm_1_L", { 0, -72, 0 } }, { "Arm_2_L", { 0, 0, 8 } } }),
			SharedPose("m-flex", "Action: Flex", { { "Arm_1_L", { -90, 0, 0 } }, { "Arm_2_L", { 0, 0, 110 } }, { "Arm_1_R", { -90, 0, 0 } }, { "Arm_2_R", { 0, 0, 110 } } }),
			SharedPose("m-wave", "Action: Wave", { { "Arm_1_R", { -90, -70, 0 } }, { "Arm_2_R", { 0, 0, 90 } }, { "Arm_1_L", { 0, -72, 0 } }, { "Arm_2_L", { 0, 0, 8 } } }),
			SharedPose("m-sit", "Model: Sitting", { { "Spine_1", { 0, 0, 4 } }, { "Head", { 0, 0, -4 } }, { "Leg_1_L", { 0, 0, 86 } }, { "Leg_2_L", { 0, 0, -86 } }, { "Ankle_L", { 0, 0, 6 } }, { "Leg_1_R", { 0, 0, 86 } }, { "Leg_2_R", { 0, 0, -86 } }, { "Ankle_R", { 0, 0, 6 } }, { "Arm_1_L", { 52, -48, 48 } }, { "Arm_2_L", { 0, 0, 56 } }, { "Arm_1_R", { 52, -48, 48 } }, { "Arm_2_R", { 0, 0, 56 } } }),
			SharedPose("m-sit-relaxed", "Model: Sitting Relaxed", { { "Spine_1", { 0, 0, -14 } }, { "Spine_2", { 0, 0, -6 } }, { "Leg_1_L", { 0, 0, 78 } }, { "Leg_2_L", { 0, 0, -58 } }, { "Ankle_L", { 0, 0, 10 } }, { "Leg_1_R", { 0, 0, 72 } }, { "Leg_2_R", { 0, 0, -50 } }, { "Ankle_R", { 0, 0, 10 } }, { "Arm_1_L", { 45, -52, 42 } }, { "Arm_2_L", { 0, 0, 52 } }, { "Arm_1_R", { 15, -58, -18 } }, { "Arm_2_R", { 0, 0, 22 } }, { "Head", { 0, 6, 12 } } }),
			SharedPose("m-lay-back", "Model: Laying Down (Back)", { { "Arm_1_L", { 0, -68, 0 } }, { "Arm_2_L", { 0, 0, 12 } }, { "Arm_1_R", { 0, -68, 0 } }, { "Arm_2_R", { 0, 0, 12 } }, { "Head", { 0, 0, 10 } } }),
			SharedPose("m-lay-side", "Model: Laying Down (Side)", { { "Leg_1_L", { 0, 0, 28 } }, { "Leg_2_L", { 0, 0, -38 } }, { "Leg_1_R", { 0, 0, 14 } }, { "Leg_2_R", { 0, 0, -18 } }, { "Arm_1_L", { -75, -35, 25 } }, { "Arm_2_L", { 0, 0, 105 } }, { "Arm_1_R", { 35, -55, 30 } }, { "Arm_2_R", { 0, 0, 45 } }, { "Head", { 0, -25, 0 } } })
		};
		static_assert(std::size(kSharedPoses) <= 64);

		// (Mouth and Cheek are moved by the face sliders only: the shared expressions' table has no column for them)
		enum class FaceRegion { InnerBrow, MiddleBrow, OuterBrow, UpperLid, LowerLid, LipCorner, Chin, Mouth, Cheek };
		struct FaceBone { const char* name; FaceRegion region; };
		constexpr FaceBone kSceneFaceBones[]{
			{ "Eyebrow_In_L", FaceRegion::InnerBrow }, { "Eyebrow_In_R", FaceRegion::InnerBrow },
			{ "Eyebrow_Mid_L", FaceRegion::MiddleBrow }, { "Eyebrow_Mid_R", FaceRegion::MiddleBrow },
			{ "Eyebrow_Out_L", FaceRegion::OuterBrow }, { "Eyebrow_Out_R", FaceRegion::OuterBrow },
			{ "Eyelid_Up_Mid_L", FaceRegion::UpperLid }, { "Eyelid_Up_Mid_R", FaceRegion::UpperLid },
			{ "Eyelid_Down_Mid_L", FaceRegion::LowerLid }, { "Eyelid_Down_Mid_R", FaceRegion::LowerLid },
			{ "Lip_Up_3_L", FaceRegion::LipCorner }, { "Lip_Up_3_R", FaceRegion::LipCorner },
			{ "Lip_Down_2_L", FaceRegion::LipCorner }, { "Lip_Down_2_R", FaceRegion::LipCorner },
			{ "Chin", FaceRegion::Chin },
			// Link's mouth rig (all children of Mouth_Root, so moving Chin alone never opened the lips; lab 2026-11-27)
			{ "Chin_Point", FaceRegion::Chin },
			{ "Lip_Down", FaceRegion::Mouth }, { "Lip_Down_1_L", FaceRegion::Mouth }, { "Lip_Down_1_R", FaceRegion::Mouth },
			{ "Lip_Sticky_Down_L", FaceRegion::Mouth }, { "Lip_Sticky_Down_R", FaceRegion::Mouth },
			{ "Lip_Sticky_Up_L", FaceRegion::Mouth }, { "Lip_Sticky_Up_R", FaceRegion::Mouth },
			{ "Lip_Up", FaceRegion::Mouth }, { "Teeth_Down", FaceRegion::Mouth }, { "Tongue_A", FaceRegion::Mouth },
			{ "Lip_Up_1_L", FaceRegion::Mouth }, { "Lip_Up_1_R", FaceRegion::Mouth },
			{ "Lip_Up_2_L", FaceRegion::Mouth }, { "Lip_Up_2_R", FaceRegion::Mouth },
			{ "Cheek_Up_1_L", FaceRegion::Cheek }, { "Cheek_Up_1_R", FaceRegion::Cheek },
			{ "Cheek_Up_2_L", FaceRegion::Cheek }, { "Cheek_Up_2_R", FaceRegion::Cheek },
			// (the user 2026-11-27: Smile "only seems to adjust the edges of his mouth": the folds beside the mouth follow it now)
			{ "SmileLine_1_L", FaceRegion::Cheek }, { "SmileLine_1_R", FaceRegion::Cheek },
			{ "SmileLine_2_L", FaceRegion::Cheek }, { "SmileLine_2_R", FaceRegion::Cheek },
			{ "SmileLine_3_L", FaceRegion::Cheek }, { "SmileLine_3_R", FaceRegion::Cheek },
			{ "SmileLine_4_L", FaceRegion::Cheek }, { "SmileLine_4_R", FaceRegion::Cheek }
		};
		constexpr std::size_t kLeftMiddleBrow = 2, kRightMiddleBrow = 3;
		constexpr auto kRequiredFaceBones = [] {
			std::array<bool, std::size(kSceneFaceBones)> required{};
			for (std::size_t i = 0; i < required.size(); ++i) {
				const auto& bone = kSceneFaceBones[i];
				required[i] = bone.region == FaceRegion::InnerBrow || bone.region == FaceRegion::MiddleBrow ||
					std::string_view(bone.name) == "Chin" || std::string_view(bone.name).starts_with("Lip_Down_2");
			}
			return required;
		}();
		// Vertical offsets as fractions of the distance between the two middle brows.
		constexpr SceneSharedExpression kSharedExpressions[]{
			{ "none", "Off" }, { "happy", "Happy" }, { "sad", "Sad" }, { "angry", "Angry" },
			{ "surprised", "Surprised" }, { "worried", "Worried" }, { "determined", "Determined" },
			{ "relaxed", "Relaxed" }, { "smirk", "Smirk" }, { "skeptical", "Skeptical" },
			{ "joyful", "Joyful" }, { "shocked", "Shocked" }, { "fierce", "Fierce" },
			{ "sleepy", "Sleepy" }, { "confused", "Confused" }, { "serene", "Serene" }
		};
		constexpr float kFaceOffsets[][7]{
			{},
			{ 0.045F, 0.072F, 0.055F, 0.010F, 0.028F, 0.145F, 0.0F },   // Happy (no eyelid clipping)
			{ 0.130F, 0.048F, -0.065F, -0.032F, 0.012F, -0.082F, 0.0F },// Sad (natural, not exaggerated)
			{ -0.125F, -0.072F, 0.055F, -0.048F, 0.025F, -0.048F, 0.0F },// Angry (clean furrowed brow)
			{ 0.145F, 0.165F, 0.125F, 0.065F, -0.035F, -0.012F, 0.0F }, // Surprised
			{ 0.135F, 0.082F, -0.048F, 0.035F, -0.015F, -0.062F, 0.0F },// Worried
			{ -0.095F, -0.068F, -0.015F, -0.045F, 0.022F, 0.025F, 0.0F },// Determined
			{ 0.035F, 0.042F, 0.035F, -0.042F, 0.010F, 0.068F, 0.0F },  // Relaxed (soft lifted brows, calm smile)
			{ -0.025F, 0.032F, 0.055F, -0.032F, 0.018F, 0.115F, 0.0F }, // Smirk (asymmetric in hook)
			{ 0.025F, 0.095F, 0.078F, -0.035F, 0.015F, -0.035F, 0.0F }, // Skeptical (asymmetric in hook)
			{ 0.068F, 0.105F, 0.080F, 0.018F, 0.032F, 0.178F, 0.0F },   // Joyful (wide smile, no eyelid clipping)
			{ 0.175F, 0.195F, 0.150F, 0.078F, -0.040F, -0.022F, 0.0F }, // Shocked
			{ -0.148F, -0.092F, 0.065F, -0.055F, 0.030F, -0.052F, 0.0F },// Fierce (sharp, controlled)
			{ 0.025F, 0.030F, 0.020F, -0.078F, 0.015F, 0.015F, 0.0F },  // Sleepy (droopy lids, neutral/soft brows)
			{ 0.105F, 0.035F, -0.068F, 0.022F, 0.0F, -0.052F, 0.0F },   // Confused
			{ 0.045F, 0.055F, 0.040F, -0.062F, 0.018F, 0.088F, 0.0F }   // Serene (peaceful eyes, gentle smile)
		};
		static_assert(std::size(kFaceOffsets) == std::size(kSharedExpressions));

		// Bodies no pose or face of the bank fits: the owl and other animals, the twin witches (the user, 2026-11-26: "just
		// joints for them"). They keep their own animations and the joint editor.
		bool JointsOnlyPack(std::string_view pack)
		{
			return pack.find("Kaepora") != std::string_view::npos || pack.find("Koume") != std::string_view::npos ||
				pack.find("Kotake") != std::string_view::npos || pack.find("DekuTree") != std::string_view::npos;
		}
		bool JointsOnlyAsset(int asset);

		std::uint64_t SharedPoseMask(const std::array<int, kSceneJointSlots>& indices)
		{
			std::uint64_t mask = 0;
			for (std::size_t pose = 1; pose < std::size(kSharedPoses); ++pose) {
				bool anyPresent = FromBind(kSharedPoses[pose].key) && (indices[5] >= 0 || indices[8] >= 0);
				for (std::size_t i = 0; !anyPresent && i < kSceneJoints.size(); ++i)
					if (indices[i] >= 0 && kSharedPoses[pose].rotation[i] != std::array<float, 3>{}) anyPresent = true;
				if (anyPresent) mask |= std::uint64_t{ 1 } << pose;
			}
			return mask;
		}

		constexpr const char* kSceneFingerSubBones[]{
			"Finger_A_2_L", "Finger_A_3_L", "Finger_B_2_L", "Finger_B_3_L", "Finger_C_2_L", "Finger_C_3_L",
			"Finger_D_2_L", "Finger_D_3_L", "Finger_E_2_L", "Finger_E_3_L",
			"Finger_A_2_R", "Finger_A_3_R", "Finger_B_2_R", "Finger_B_3_R", "Finger_C_2_R", "Finger_C_3_R",
			"Finger_D_2_R", "Finger_D_3_R", "Finger_E_2_R", "Finger_E_3_R"
		};
		constexpr const char* kSceneEyeBones[]{ "Eyeball_L", "Eyeball_R" };
		// Finger curl angles (degrees around local Z) for hand presets: Default, Relaxed, Fist, Point, Peace, Open.
		// They are laid on the skeleton's bind pose fingers (straight: Finger_*_2 and _3 have no turn there), not on the idle hand.
		// ESTIMATE: the angles are made up (Link's idle hand measured 15 / 24 / 35 degrees for comparison).
		// Indexed by [preset][finger 0..4 (Thumb..Pinky)][segment 0..2 (_1, _2, _3)].
		constexpr float kHandPresetCurl[6][5][3]{
			{}, // 0 Default
			{ { 15, 12, 8 }, { 22, 28, 18 }, { 26, 32, 20 }, { 30, 36, 22 }, { 34, 38, 24 } }, // 1 Relaxed
			{ { 42, 40, 30 }, { 78, 88, 65 }, { 82, 92, 68 }, { 84, 92, 68 }, { 86, 92, 68 } }, // 2 Fist
			{ { 36, 32, 22 }, { 0, 0, 0 }, { 80, 90, 65 }, { 82, 90, 65 }, { 84, 90, 65 } }, // 3 Point
			{ { 40, 35, 25 }, { 0, 0, 0 }, { 0, 0, 0 }, { 82, 90, 65 }, { 84, 90, 65 } }, // 4 Peace
			{ { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } } // 5 Open: the bind pose's straight fingers
		};

		// ---- pose bank: the game's own poses and faces as still joint values (dist\\poses.pmbank, captured from the game's
		// clips in the lab copy), so any of them can be laid on any character with the same joint names, with time frozen ----
		using Joint34 = std::array<float, 12>;  // three rotation columns, then the translation
		struct BankSource { std::string pack, label; std::unordered_map<std::string, Joint34> rest; float eyeOpening = 0, eyeDistance = 0;
			std::unordered_map<std::string, Joint34> blink; };  // the eyelid joints at the character's own most closed blink
		struct BankEntry { int source = 0; bool face = false; bool own = false; std::string command, label; std::unordered_map<std::string, Joint34> bones;
			std::unordered_map<std::string, float> turns;   // faces: how far each joint is turned from the source's default (degrees)
			std::unordered_map<std::string, float> moves, stretch;  // faces: how far it is moved (eye distances) and stretched (|scale - 1|)
			bool propped = false; };  // bodies: the root moves far sideways (the source lies or sits on something)
		template <class Find> float EyeOpening(Find&& find);
		template <class Find> float EyeDistance(Find&& find);
		struct PoseBank { std::vector<BankSource> sources; std::vector<BankEntry> entries; std::vector<SceneBankPose> listing; };
		// The bank is read once; after the in-game builder writes a new file it is read again (ReloadPoseBank). An old bank
		// is never freed on purpose: another thread may still be reading it.
		std::atomic<const PoseBank*> g_bank{ nullptr };
		std::atomic<bool> g_bankBuilding{ false };  // the pose bank builder is recording: clips play as clips, nothing is held
		// Counts every change of what Bank() returns (reload, builder on / off): SetSceneActors maps poses to bank entries
		// again when it differs from the count it last saw (its unchanged-list fast path would keep the old mapping).
		std::atomic<unsigned> g_bankGeneration{ 0 };
		// test: hk rootrestore 1 = the whole-body rotation written to a world root (root joint below the solved range) is put back
		// after the solve. Default 0 = it stays, the behaviour seen in the lab; 1 is NOT checked in game
		std::atomic<bool> g_rootRestore{ false };
		std::atomic<bool> g_itemRotOnce{ true };  // test: hk itemrot 0 = a tilted item is not placed again after its spawn
		PoseBank LoadBank()
		{
			{
				PoseBank b;
				static const int anchor = 0;
				HMODULE self = nullptr;
				wchar_t path[MAX_PATH]{};
				GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&anchor), &self);
				GetModuleFileNameW(self, path, MAX_PATH);
				std::ifstream in(std::filesystem::path(path).parent_path() / L"poses.pmbank");
				const auto parts = [](std::string_view text) {
					std::vector<std::string> out;
					for (std::size_t from = 0;;) {
						const auto to = text.find(" | ", from);
						out.emplace_back(text.substr(from, to == std::string_view::npos ? to : to - from));
						if (to == std::string_view::npos) break;
						from = to + 3;
					}
					return out;
				};
				std::string line;
				int into = 0;  // 1 = the last source's rest, 2 = the last entry's bones, 3 = the last source's blink
				while (std::getline(in, line)) {
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (line.starts_with("source ")) {
						const auto f = parts(std::string_view(line).substr(7));
						into = f.size() >= 2 ? 1 : 0;
						if (into) b.sources.push_back({ f[0], f[1], {} });
					} else if (line.starts_with("pose ")) {
						const auto f = parts(std::string_view(line).substr(5));
						into = f.size() >= 3 && !b.sources.empty() ? 2 : 0;
						if (into && f[2] == "blink") into = 3;
						else if (into) {
							BankEntry e;
							e.source = static_cast<int>(b.sources.size()) - 1;
							e.command = f[0], e.label = f[1], e.own = f[2] == "own", e.face = e.own || f[2] == "face";
							b.entries.push_back(std::move(e));
						}
					} else if (line.starts_with("b ") && into) {
						std::istringstream fields(line.substr(2));
						std::string name;
						Joint34 m{};
						fields >> name;
						bool ok = !name.empty();
						for (auto& v : m) ok = ok && static_cast<bool>(fields >> v);
						if (ok) (into == 1 ? b.sources.back().rest : into == 3 ? b.sources.back().blink : b.entries.back().bones)[name] = m;
					}
				}
				for (auto& source : b.sources) {
					const auto joint = [&](const std::string& name) -> const Joint34* { const auto f = source.rest.find(name); return f != source.rest.end() ? &f->second : nullptr; };
					source.eyeOpening = EyeOpening(joint), source.eyeDistance = EyeDistance(joint);
				}
				for (auto& e : b.entries) {
					if (!e.face) continue;
					const auto& rest = b.sources[static_cast<std::size_t>(e.source)].rest;
					for (const auto& [name, P] : e.bones) {
						const auto d = rest.find(name);
						if (d == rest.end()) continue;
						float trace = 0, stretched = 0;
						bool sound = true;
						for (int c = 0; c < 3 && sound; ++c) {
							const float lp = std::hypot(P[3 * c], P[3 * c + 1], P[3 * c + 2]);
							const float ld = std::hypot(d->second[3 * c], d->second[3 * c + 1], d->second[3 * c + 2]);
							sound = lp > 1e-5F && ld > 1e-5F;
							if (sound) for (int r = 0; r < 3; ++r) trace += P[3 * c + r] * d->second[3 * c + r] / (lp * ld);
							if (sound) stretched = std::max(stretched, std::abs(lp / ld - 1));
						}
						if (sound) e.turns[name] = static_cast<float>(std::acos(std::clamp((trace - 1) * 0.5F, -1.0F, 1.0F)) / kDeg), e.stretch[name] = stretched;
						if (const float eyes = b.sources[static_cast<std::size_t>(e.source)].eyeDistance; eyes > 0.005F)
							e.moves[name] = std::hypot(P[9] - d->second[9], P[10] - d->second[10], P[11] - d->second[11]) / eyes;
					}
				}
				// A body pose whose root moves sideways by more than half the source's standing root height is one where the
				// source lies or sits on something (measured: Malon's Dozing 0.76 m of 0.60 m; every other pose 0.23 m at most).
				// ESTIMATE: the half. Such a pose is only offered to its own character.
				for (auto& e : b.entries) {
					if (e.face) continue;
					const auto& rest = b.sources[static_cast<std::size_t>(e.source)].rest;
					float side = 0, height = 0;
					for (const char* name : { "Root", "Skl_Root" }) {
						const auto P = e.bones.find(name);
						const auto d = rest.find(name);
						if (P == e.bones.end() || d == rest.end()) continue;
						side += std::hypot(P->second[9] - d->second[9], P->second[11] - d->second[11]);
						height = std::max(height, d->second[10]);
					}
					e.propped = height > 0.05F && side > 0.5F * height;
					if (e.propped) log::Info("Longshot: pose '{}' of {} moves its root {:.2f} m sideways (root height {:.2f} m): kept to its own character",
						e.label, b.sources[static_cast<std::size_t>(e.source)].pack, side, height);
				}
				for (const auto& e : b.entries) {
					const auto& source = b.sources[static_cast<std::size_t>(e.source)];
					b.listing.push_back({ source.pack + "/" + e.command, e.label, source.pack, source.label, e.face, e.own, e.propped });
				}
				log::Info("Longshot: pose bank has {} poses and faces from {} characters", b.entries.size(), b.sources.size());
				return b;
			}
		}
		const PoseBank& Bank()
		{
			static const PoseBank empty;
			if (g_bankBuilding.load(std::memory_order_relaxed)) return empty;  // recording a new bank: the old one must not take the clips' place
			if (const auto* b = g_bank.load(std::memory_order_acquire)) return *b;
			static std::mutex once;
			std::scoped_lock lock(once);
			if (!g_bank.load()) g_bank.store(new PoseBank(LoadBank()), std::memory_order_release);
			return *g_bank.load();
		}
		int BankFind(std::string_view pack, std::string_view command, bool face)  // index + 1, or 0
		{
			const auto& bank = Bank();
			for (std::size_t i = 0; i < bank.entries.size(); ++i)
				if (bank.entries[i].face == face && bank.entries[i].command == command && bank.sources[static_cast<std::size_t>(bank.entries[i].source)].pack == pack)
					return static_cast<int>(i) + 1;
			return 0;
		}
		const std::unordered_map<std::string, Joint34>* BankBlink(std::string_view pack)
		{
			for (const auto& source : Bank().sources)
				if (source.pack == pack && !source.blink.empty()) return &source.blink;
			return nullptr;
		}
		// The common expressions. Labels are ours; the commands are the game's (most animation graphs have them: scratch/face/asbstr.py).
		constexpr std::pair<const char*, const char*> kCommonFaces[kCommonFaceCount]{
			{ "Happy", "Face_Def_Joy_Wait" }, { "Sad", "Face_Def_Sad_Wait" }, { "Angry", "Face_Def_Angry_Wait" },
			{ "Surprised", "Face_Def_Surprise_Wait" }, { "Thinking", "Face_Def_Think_Wait" }, { "Hurt", "Face_Damage" }
		};
		// Link's animation graph (romfs AS/Player_Child.root.asb, Player_Adult) has none of the shared Face_Def_* faces: his are
		// Face_Talk_Joy / Sad / Angry / Surprise / Think and Face_Damage_L, and his blink is Face_Blink (read from the graph with
		// scratch/face/asbstr.py's reader, 2026-11-26). Asking for Face_Def_Joy_Wait changed nothing (0.000), so Saria's face
		// was borrowed, which does not fit his head: the "flat Happy".
		// Picked by eye from every face of his graph (scratch/lod/linktry.sh, 2026-11-26): Face_Talk_Angry is barely a frown
		// and Face_Talk_Surprise changes nothing, so Angry is Face_Grab (furrowed brows, gritted teeth), Surprised is
		// Face_Damage_L (wide eyes) and Hurt is Face_Danger (worried brows, gritted teeth). Grab, Damage_L and Danger stay on;
		// Joy is steady but small; Sad and Think are one-shots (see linkPeak).
		constexpr const char* kLinkFaces[kCommonFaceCount]{ "Face_Talk_Joy", "Face_Talk_Sad", "Face_Grab", "Face_Damage_L", "Face_Talk_Think", "Face_Danger" };
		// The window (ms after the ask) in which his face's most-moved moment is kept, per expression. 0 = the default 600..1800.
		// (test: hk linkwin <1..6> <from> <to>; hk linkwin log 1 logs every moment's movement)
		std::array<std::atomic<int>, kCommonFaceCount> g_linkWinFrom{}, g_linkWinTo{};
		std::atomic<bool> g_linkWinLog{ false };
		// (test: hk linkface <1..6> <command> tries another of Link's own faces for an expression; no command = the table)
		std::mutex g_linkFaceLock;
		std::array<std::string, kCommonFaceCount> g_linkFaceTest;
		const char* FaceCommandFor(std::string_view pack, int which)
		{
			if (which < 0 || which >= kCommonFaceCount) return "";
			if (!pack.starts_with("Player_")) return kCommonFaces[which].second;
			std::scoped_lock lock(g_linkFaceLock);
			return g_linkFaceTest[which].empty() ? kLinkFaces[which] : g_linkFaceTest[which].c_str();
		}
		const char* BlinkCommandFor(std::string_view pack) { return pack.starts_with("Player_") ? "Face_Blink" : "Face_Eye_Blink"; }
		// How unlike two default faces are. ESTIMATE of a measure (used only to pick whose face to borrow): over the face
		// joints both have, the squared difference of their places (in eye distances) plus of their turns (radians).
		float FaceDifference(const BankSource& a, const BankSource& b)
		{
			if (!(a.eyeDistance > 1e-5F) || !(b.eyeDistance > 1e-5F)) return 1e9F;
			float sum = 0; int n = 0;
			for (const auto& [name, A] : a.rest) {
				if (name.starts_with("Ph_") || !(name.starts_with("Eye") || name.starts_with("Lip") || name.starts_with("Mouth") || name.starts_with("Cheek") ||
					name.starts_with("Jaw") || name.starts_with("Chin") || name.starts_with("Nose"))) continue;
				const auto f = b.rest.find(name);
				if (f == b.rest.end()) continue;
				const auto& B = f->second;
				for (std::size_t k = 9; k < 12; ++k) { const float d = A[k] / a.eyeDistance - B[k] / b.eyeDistance; sum += d * d; }
				float trace = 0;
				for (std::size_t c = 0; c < 3; ++c) {
					const float la = std::hypot(A[3 * c], A[3 * c + 1], A[3 * c + 2]), lb = std::hypot(B[3 * c], B[3 * c + 1], B[3 * c + 2]);
					if (la > 1e-5F && lb > 1e-5F) for (std::size_t r = 0; r < 3; ++r) trace += A[3 * c + r] * B[3 * c + r] / (la * lb);
				}
				const float turn = std::acos(std::clamp((trace - 1) * 0.5F, -1.0F, 1.0F));
				sum += turn * turn, ++n;
			}
			return n >= 8 ? sum / static_cast<float>(n) : 1e9F;
		}
		int CommonFaceFor(std::string_view pack, int which, bool& borrowed, const BankSource* measured = nullptr)
		{
			borrowed = false;
			if (which < 0 || which >= kCommonFaceCount) return 0;
			static std::mutex lock;
			static std::unordered_map<std::string, std::array<int, kCommonFaceCount>> cache;  // 0 = not looked up, -1 = none, else +-(2 + index): minus = borrowed
			std::scoped_lock hold(lock);
			auto& slot = cache[std::string(pack)][static_cast<std::size_t>(which)];
			if (slot == 0) {
				const auto& bank = Bank();
				const std::string_view command = kCommonFaces[which].second;
				slot = -1;
				// How much of a face it is: the largest turn of any joint but the eyeballs. Under kWeakFace it reads as
				// no expression (measured, scratch/lod/facemag.py: child Zelda's Sad and Angry are one face at 11.1
				// degrees; the weakest face that reads is 17.5). ESTIMATE of where the line is.
				constexpr float kWeakFace = 17.0F;
				const auto strength = [](const BankEntry& e) {
					float most = 0;
					for (const auto& [name, turn] : e.turns) if (!name.starts_with("Eyeball")) most = std::max(most, turn);
					return most;
				};
				int own = -1;
				for (std::size_t i = 0; i < bank.entries.size() && own < 0; ++i) {
					const auto& e = bank.entries[i];
					if (e.face && e.command == command && bank.sources[static_cast<std::size_t>(e.source)].pack == pack) own = static_cast<int>(i);
				}
				if (own >= 0 && strength(bank.entries[static_cast<std::size_t>(own)]) >= kWeakFace) slot = own + 2;
				if (slot == -1) {
					const BankSource* self = nullptr;
					for (const auto& source : bank.sources) if (source.pack == pack && source.eyeDistance > 1e-5F) { self = &source; break; }
					// a character the bank does not know (Link): its head as measured in the scene
					if (!self && measured && measured->eyeDistance > 1e-5F) self = measured;
					if (!self) { slot = 0; return 0; }  // (not remembered: a later call may bring the measure)
					float best = 1e8F;
					// first a face that reads from a head of about the same size, then (only with none of its own) any
					for (int pass = 0; pass < 2 && slot == -1 && self; ++pass) {
						if (pass == 1 && own >= 0) break;
						for (std::size_t i = 0; i < bank.entries.size(); ++i) {
							const auto& e = bank.entries[i];
							const auto& from = bank.sources[static_cast<std::size_t>(e.source)];
							if (!e.own || e.command != command || from.pack == pack) continue;
							if (pass == 0) {
								const float ratio = from.eyeDistance > 1e-5F ? self->eyeDistance / from.eyeDistance : 0;
								if (strength(e) < kWeakFace || ratio > 1.5F || ratio < 1 / 1.5F) continue;
							}
							const float d = FaceDifference(*self, from);
							if (d < best) best = d, slot = -(static_cast<int>(i) + 2);
						}
					}
					if (slot == -1 && own >= 0) slot = own + 2;  // weak, but all there is
					if (slot < -1) log::Info("Longshot: {} has no '{}' of its own: borrowed from {} (difference {:.3f})", pack, command,
						bank.sources[static_cast<std::size_t>(bank.entries[static_cast<std::size_t>(-slot - 2)].source)].pack, best);
				}
			}
			if (slot == -1) return 0;
			borrowed = slot < 0;
			return std::abs(slot) - 1;
		}
		enum : std::uint8_t { kBoneBody, kBoneFace, kBonePhysics };
		std::atomic<int> g_fingerMode{ 0 };    // another character's fingers: 0 copied, 1 by turn from the default, 2 left alone (hk fingers)
		// (0 since the bind poses were measured (scratch/lod/bindcmp.py): the rigs' fingers differ by 6 degrees at most in the bind pose, while
		// the idle hands differ by 20 to 133 degrees, so a turn from the source's idle laid on another idle bent fingers backwards)
		std::atomic<bool> g_armBind{ false };  // test: arms from the bind pose whatever the pose (hk armbind)
		std::atomic<int> g_playerSnapCalls{ 150 };  // updates before the player model's idle snapshot (hk psnap). ESTIMATE, see where it is used
		std::atomic<ULONGLONG> g_playerSpawnMs{ 4000 };  // frozen world: updates allowed after Link is added (hk pspawn). ESTIMATE
		std::atomic<bool> g_shopStand{ true };  // hk shopstand 0 = shopkeepers keep their leaning idle when held
		std::atomic<int> g_shopFloor{ 0 };  // shopkeepers' feet put on the floor (hk shopfloor 0 off, 1 on, 2 report every character)
		std::atomic<int> g_foreignLegs{ 1 };  // hk foreignlegs 0: another character's pose leaves every character's legs alone (test)
		std::atomic<float> g_nabooruArms{ 18.0F };       // degrees her upper arms are raised in borrowed poses (hk nabooruarms)
		std::atomic<float> g_nabooruStand{ 24.0F };      // degrees her upper arms swing forward in Relaxed Stand (hk naboorustand)
		std::atomic<float> g_nabooruStandY{ 20.0F };     // degrees her upper arms lift outward in Relaxed Stand (hk naboorustandy)
		std::atomic<float> g_nabooruStandElbow{ -18.0F }; // degrees her elbows unfold in Relaxed Stand so hands clear her sash (hk nabooruelbow)
		std::atomic<int>   g_lookHeadIdle{ 1 };          // Look at Camera accounts for idle Neck+Head yaw relative to chest (hk lookhead 0|1)
		std::atomic<float> g_shopFloorY{ 0.0F };  // where their lowest ankle / toe goes, model y (hk shopfloory)
		std::atomic<float> g_faceSliderScale{ 1.0F };
		std::atomic<float> g_faceChin{ 0.0F };  // how far the chin follows Mouth Open (0..1 of the lower lip)  // all face sliders' full range x this (hk faceslider)
		std::atomic<float> g_linkJoyGain{ 1.6F };  // Link's own Happy at 100 % = this much of his Face_Talk_Joy (hk linkjoy)
		std::atomic<float> g_joyLimit{ 1.3F };  // how far past this head size's own limits a Joy face may go (hk joylimit)
		std::atomic<float> g_lookPitch{ 1.0F };  // share of the posed chest's lean taken off the head's pitch (hk lookpitch <x>; 0 = none)
		std::atomic<int> g_lookEyes{ 1 };  // Look at Camera aims from the eyeballs' solved positions (hk lookeyes 0 = 1.45 m above the actor)
		// A face asked straight after another one (or after a blink) often never plays: the graph stays where it was (seen in
		// the user's game: Link's Face_Talk_Joy after a blink, Face_Damage_L after Face_Grab, both 0.000). So the graph is sent
		// back to its default face for this long first (hk facereset <ms>, 0 = off). ESTIMATE of how long the way back takes.
		std::atomic<int> g_faceReset{ 300 };
		std::atomic<int> g_faceLids{ 0 };  // 1 = the old behaviour: a face's own lids, capped, handed to the eye sliders (hk facelids 1)
		// Look at Camera turns the neck and head about the room's vertical and the character's side, put into each joint's own
		// axes, instead of about their local X (yaw) and Z (pitch): those differ per skeleton (the user 2026-11-29: "gerudo looks to
		// the side", "biggoron set to both is more broken"). hk lookworld 0 = the old local axes.
		std::atomic<int> g_lookWorld{ 1 };
		std::atomic<int> g_lookChest{ 1 };  // Look at Camera measured from the posed chest (hk lookchest 0 = from the actor's facing, 2 = log)
		std::atomic<int> g_faceCap{ 3 };  // borrowed faces (hk facecap): 1 = lids held to this head's own faces, 2 = mouth and brows of a same-size head held to what other heads show
		std::atomic<bool> g_skirtLegs{ true }; // a skirted character keeps its own legs under another character's pose (hk skirtlegs)
		struct SlotBone { std::string name; int parent = -1; std::uint8_t kind = kBoneBody; bool lid = false; };

		struct SceneAnimationPlayback { int applied = 0; ULONGLONG nextUpdate = 0; bool spawnSent = false; };
		struct SceneRequest
		{
			SceneActor applied;
			bool ready = false;
			bool failed = false;
			GuestAddress actorSeen = 0;  // test: `hk scene` logs it
			std::optional<std::array<float, 3>> position;
			// Look at Camera: the chest's up (game axes) in the character's own stance, seen while no pose bends the body;
			// only the tilt a pose adds to that is taken back on the neck (written by the joint solver thread only)
			std::optional<std::array<float, 3>> chestRestUp;
			SceneAnimationPlayback body, face;
			GuestAddress skeleton = 0;
			std::uint64_t sharedPoseMask = 0;
			bool sharedFaceCompatible = false;
			std::array<int, kSceneJointSlots> jointIndices = [] { std::array<int, kSceneJointSlots> none; none.fill(-1); return none; }();
			std::vector<SceneJointInfo> ownJoints;  // slot kSceneJoints.size() + i: the character's own joints (names, labels, parent slots)
			std::array<int, std::size(kSceneFaceBones)> faceIndices{};
			std::array<int, std::size(kSceneFingerSubBones)> fingerSubIndices{};
			std::array<int, 2> eyeIndices{ -1, -1 };
			SceneJointPoints jointPoints{};
			bool holdsItem = false;                       // another scene actor is held in one of its hands: its wrists are read every update
			std::array<std::array<float, 16>, 3> hand{};  // right, left wrist, upper spine (On Back): world matrix (guest axes, column-major, floating origin added)
			std::array<bool, 3> handValid{};
			bool holdLogged = false;
			bool heldLast = false;  // was held in a hand at the last update (let go = put back where it stood)
			bool rootPlaced = false;  // no transform part (a bed): moved / turned through its models' root joints, kept there every update
			bool useRoots = false;    // has a transform part the game ignores (the bed, the quiver: lab 2026-11-29): moved by its roots instead
			int  moveCheck = 0;       // updates left to see whether the last transform call moved it
			// held through the game's ModelBind (GameBindItem): 1 bound, -1 refused (the wrist-follow is used), 0 not tried
			int bindState = 0, bindChecks = 0, bindKey = 0;
			std::uint32_t bindParentId = 0;
			GuestAddress bindParentHandle = 0;
			std::array<float, 6> bindGrip{};
			std::array<float, 3> moveWanted{};  // where it should be after that call (guest axes, y up)
			std::vector<SlotBone> boneTable;        // the skeleton's joints by name (from the game's FSKL data)
			bool bankBodyOk = false, bankFaceOk = false;
			bool playerModel = false;
			bool landed = false;                     // the player model's first snapshot is taken (it has landed)
			bool holdShow = false;                   // a new snapshot is pending: the old held pose stays on screen meanwhile
			bool skirtSpine = false;                 // the skirt joints hang from Spine_1
			bool tookWhole = false;                  // the held pose lies down: legs and all were taken
			std::array<int, 2> effHand{};             // the hands shown: chosen, or what the pose needs
			std::array<bool, 2> bankHand{};          // their fingers are in the held pose already (the game's own fist)
			bool skirt = false;                      // has skirt joints: its legs keep their own pose under another character's pose
			std::vector<std::array<float, 9>> bind;  // each joint's turn in the skeleton's bind pose (three columns); empty when unknown
			bool maskedMouth = false;                // Sheik: no face may move the mouth (it showed through the mask)
			float eyeDist = 0;                       // between the eyeball roots in the idle snapshot (head size)
			// What the chosen face does to each eye (0 open .. 1 as closed as the blink), for the face choice in eyeSuggestFor
			// (bankFace, liveFace, the Eyes part): the eye sliders take it over (SceneActorEyeSuggestion)
			std::array<float, 2> eyeSuggest{};
			std::array<int, 3> eyeSuggestFor{ -1, -1, -1 };
			bool eyeSuggestValid = false;
			bool heldArmBind = false;
			std::vector<JointMatrix> snap, held, prevLocal;  // idle snapshot; snapshot + chosen bank pose / face; last update's values
			int snapCalls = 0, lidStable = 0;
			bool shopStand = false;  // a shopkeeper held without a bank pose: the body from the bind pose (BuildHeld), arms hung in the joint hook
			bool afterExpr = false;  // the snapshot being waited for follows an expression: the animation is still leaving it
			bool afterPose = false;  // the snapshot being waited for follows a clip pose: the animation is still leaving it
			int clipPoseTag = -1, clipExprTag = -1;
			SceneActor heldFor{};  // what the held pose was built for
			// The character's own blink, per side (0 its left, 1 its right): the eyelid joints at the most closed moment seen
			// in the game's animation under the held pose, and how open the eye was then (degrees; huge = none seen yet).
			std::array<std::vector<std::pair<std::uint32_t, JointMatrix>>, 2> blink;
			std::array<float, 2> blinkOpen{ 1e9F, 1e9F };
			std::array<std::array<int, 4>, 2> lidJoints{ { { -1, -1, -1, -1 }, { -1, -1, -1, -1 } } };  // Up, Up_Mid, Down, Down_Mid
			float restOpen = 0;       // the eye opening in the idle snapshot
			bool blinkChanged = false, blinkSeeded = false;
			int blinkSkip = 0;  // joint updates since the blink was last watched (once both eyes have one: every 8th)
			bool rotPending = false;  // a tilted item: place it once more with its whole rotation after the spawn
			// Common faces played live (SceneActor::liveFace): the snapshot taken with no face command playing, the body of the
			// snapshot before the face changed (so only the face joints are taken anew), when the face was asked for, and the
			// face whose command changed nothing (the animation graph lacks it).
			std::vector<JointMatrix> restFace, restBody, bodyKeep;
			ULONGLONG liveSince = 0;
			int liveMissing = 0;
			// Link's live faces: the moment his face moved most so far after the ask (his own faces are mostly one-shots)
			std::vector<JointMatrix> linkBest;
			float linkBestMoved = -1;
			bool blinkAsked = false;       // Face_Eye_Blink was sent once because an eye slider had no blink to go to
			ULONGLONG blinkAskUntil = 0;
			ULONGLONG faceResetUntil = 0;  // the face goes back to default until then (g_faceReset)
			// the game's own Link (SceneActor::livePlayer): where he stood when editing began (x, y, z photomode axes, yaw), put
			// back when the slot ends (photomode closed or he is taken off the list); and the place last written
			std::optional<std::array<float, 4>> liveOrigin;
			std::array<float, 4> liveApplied{};
			// A raised character (holdHeight): the game's gravity keeps it on the ground, so its models are DRAWN that much
			// higher instead (model flag 0x100 + the offset at +720, as Hide Link). The models' own offsets are kept and put back.
			struct LiftModel { GuestAddress model = 0; std::uint16_t flags = 0; std::array<float, 3> base{}, written{}; };
			// An item held in a hand, moved through its models' root joints (items have no transform part): per model, the root
			// joint's local matrix as the game left it and the model's base (world root = base * local root), taken once when the
			// hold starts. Put back when the hold ends.
			struct HeldRoot { GuestAddress model = 0, joint = 0; std::uint32_t flags = 0; std::array<float, 16> local{}, base{}, rel{}; bool hasRel = false; };
			std::vector<HeldRoot> heldRoots;
			int heldRootLogs = 0;
			int strapLogs = 0;
			int handFarLogs = 0;
			int heldMoveFails = 0;
			std::vector<LiftModel> lift;
			std::array<float, 3> liftDelta{};  // game axes (x, y=up, z) visual model offset (height lift + noclip 3D offset)
			bool liftLogged = false;
			std::vector<GuestAddress> liftItems;  // its sword, shield ...: models of their own near it (FindItemModels)
			ULONGLONG liftScanAt = 0;
		};
		// test: how much a character's pose moves from one joint update to the next (hk posewatch 1)
		struct PoseWatch
		{
			int calls = 0, held = 0;
			float world = 0;
			std::vector<JointMatrix> prevWorld;
			ULONGLONG next = 0;
		};
		std::array<PoseWatch, kMaxSceneActors> g_poseWatchStats;
		std::atomic<bool> g_poseWatch{ false }, g_directCalc{ false }, g_holdEnabled{ true };
		// Test (hk facecmd <command> [frame]): a face command of the game's animation graph sent to every scene character.
		std::mutex g_testFaceLock;
		std::string g_testFace;
		float g_testFaceFrame = 0;
		std::atomic<int> g_testFaceTag{ 0 };
		std::atomic<ULONGLONG> g_settleMs{ 1000 };  // measured on adult Zelda: 220 ms leaves the hair squashed, 1000 ms hangs like the running game  // frozen: how long the world may update after a still pose changed (hk settle <ms>)
		SRWLOCK g_sceneLock = SRWLOCK_INIT;
		std::array<SceneActor, kMaxSceneActors> g_requestedActors{};
		std::array<SceneRequest, kMaxSceneActors> g_sceneRequests{};
		bool PlacedByUs(GuestAddress skel)  // a character or prop photomode placed (Hide Monsters / NPCs / Animals leave those)
		{
			if (!TryAcquireSRWLockShared(&g_sceneLock)) return true;
			const bool ours = std::ranges::find(g_sceneRequests, skel, &SceneRequest::skeleton) != g_sceneRequests.end();
			ReleaseSRWLockShared(&g_sceneLock);
			return ours;
		}
		std::unordered_set<GuestAddress> StandInActors()  // the actors of the replay's stand-ins (items have no slot skeleton)
		{
			std::unordered_set<GuestAddress> out;
			AcquireSRWLockShared(&g_sceneLock);
			for (const auto& r : g_sceneRequests)
				if (r.applied.id && r.applied.replayStandIn && r.actorSeen) out.insert(r.actorSeen);
			ReleaseSRWLockShared(&g_sceneLock);
			return out;
		}
		bool IsReplayStandIn(GuestAddress skel)  // a stand-in the world replay spawned for a recorded character
		{
			if (!TryAcquireSRWLockShared(&g_sceneLock)) return false;
			const auto it = std::ranges::find(g_sceneRequests, skel, &SceneRequest::skeleton);
			const bool si = it != g_sceneRequests.end() && it->applied.replayStandIn;
			ReleaseSRWLockShared(&g_sceneLock);
			return si;
		}
		std::size_t g_requestedActorCount = 0;
		std::array<std::atomic<float>, 3> g_sceneCameraPosition{};
		std::atomic<bool> g_sceneCameraValid{ false };
		std::array<std::atomic<float>, 3> g_playerPosition{};
		std::atomic<bool> g_playerPositionValid{ false };
		// The game's own Link, for editing him like a scene character (SceneActor::livePlayer): his actor, which model
		// he wears (0 child, 1 adult, -1 unknown) and his facing (degrees, photomode's yaw), from his update.
		std::atomic<GuestAddress> g_livePlayerActor{ 0 };
		std::atomic<int> g_livePlayerAdult{ -1 };
		std::atomic<float> g_livePlayerYaw{ 0 };
		std::uint64_t g_sceneSerial = 0;
		bool g_scenePageReady = false, g_scenePageTried = false;
		bool g_scenePoseReady = false, g_scenePoseTried = false;
		bool g_sampleSceneJoints = false;
		std::atomic<bool> g_sceneJointEdits{ false };
		GuestFunction g_calculateJoints = nullptr;

		GuestFunction SceneFunction(std::size_t rva)
		{
			return reinterpret_cast<GuestFunction>(reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr)) + rva);
		}

		// A quaternion with a real tilt (x or z part): a turn about the vertical alone is a plain yaw, not a joint edit
		// (a character with Idle on froze into a held pose after being turned).
		bool RotTilted(const SceneActor& actor)
		{
			return actor.hasRotQuat && (std::abs(actor.rotQuat[0]) > 1e-4F || std::abs(actor.rotQuat[2]) > 1e-4F);
		}

		bool HasJointEdits(const SceneActor& actor)
		{
			return !actor.idleAnim || RotTilted(actor) || actor.pitch != 0.0F || actor.roll != 0.0F || actor.sharedPose != 0 || actor.sharedExpression != 0 || actor.lookAtCamera != 0 ||
				actor.pose != 0 || actor.expression != 0 || actor.bankPose != 0 || actor.bankFace != 0 || actor.liveFace != 0 || actor.partFace != std::array<int, 3>{} || actor.eyeClose != std::array<float, 2>{} || actor.eyeAim != std::array<float, 2>{} ||
				actor.leftHand != 0 || actor.rightHand != 0 ||
				std::ranges::any_of(actor.fingerCurl, [](float v) { return std::abs(v) > 0.001F; }) ||
				std::ranges::any_of(actor.faceSlider, [](float v) { return std::abs(v) > 0.001F; }) ||
				std::ranges::any_of(actor.joints, [](const SceneJointEdit& edit) { return edit != SceneJointEdit{}; });
		}

		// Anything chosen for the character's pose or face (Look at Camera alone is not): then idle must not show.
		// The hand a shared pose needs to read, where the user chose none (Default).
		void AutoHands(int sharedPose, int& leftHand, int& rightHand)
		{
			if (sharedPose <= 0 || static_cast<std::size_t>(sharedPose) >= std::size(kSharedPoses)) return;
			const std::string_view key = kSharedPoses[sharedPose].key;
			if (rightHand == 0 && key == "victory-fist") rightHand = 2;
			if (rightHand == 0 && key == "casual-wave") rightHand = 5;
			if (rightHand == 0 && key == "m-point") rightHand = 3;
			if (rightHand == 0 && (key == "m-flex" || key == "m-victory" || key == "m-cheer" || key == "m-guard")) rightHand = 2;
			if (leftHand == 0 && (key == "m-flex" || key == "m-victory" || key == "m-guard")) leftHand = 2;
			if (rightHand == 0 && key == "m-wave") rightHand = 5;
		}

		bool WantsHold(const SceneActor& actor)
		{
			auto plain = actor;
			plain.lookAtCamera = 0;
			plain.idleAnim = true;
			return !actor.idleAnim || RotTilted(actor) || actor.pitch != 0.0F || actor.roll != 0.0F || HasJointEdits(plain);
		}

		// The still pose shown while held: the idle snapshot with the chosen bank pose and face laid in by joint name.
		// Body: the pose's own joint rotations (the rigs share joint names and axes), the character's own joint lengths,
		// and the pose's movement of each joint scaled by body height. Face: the pose's change from its own character's
		// default face, applied to this character's face, movements scaled by the distance between the eyes.
		// ---- laying a face on another head ----
		int FacePart(std::string_view name)  // 0 brows, 1 eyes, 2 mouth and the rest of the face
		{
			if (name.starts_with("Ph_")) name.remove_prefix(3);
			if (name.starts_with("Eyebrow")) return 0;
			if (name.starts_with("Eyelid") || name.starts_with("Eyeball")) return 1;
			return 2;
		}
		// The angle (degrees) and axis of a turn matrix (3x3, column-major). False when it has no usable axis.
		bool TurnAxis(const float turn[9], float& degrees, float axis[3])
		{
			const float trace = turn[0] + turn[4] + turn[8];
			const float angle = std::acos(std::clamp((trace - 1) * 0.5F, -1.0F, 1.0F));
			degrees = angle / static_cast<float>(kDeg);
			axis[0] = turn[5] - turn[7], axis[1] = turn[6] - turn[2], axis[2] = turn[1] - turn[3];  // (m21-m12, m02-m20, m10-m01)
			const float length = std::hypot(axis[0], axis[1], axis[2]);
			if (!(length > 1e-4F)) return false;
			for (int i = 0; i < 3; ++i) axis[i] /= length;
			return true;
		}
		void TurnFrom(const float axis[3], float degrees, float turn[9])
		{
			const float a = degrees * static_cast<float>(kDeg), c = std::cos(a), s = std::sin(a), t = 1 - c;
			const float x = axis[0], y = axis[1], z = axis[2];
			turn[0] = t * x * x + c, turn[1] = t * x * y + s * z, turn[2] = t * x * z - s * y;
			turn[3] = t * x * y - s * z, turn[4] = t * y * y + c, turn[5] = t * y * z + s * x;
			turn[6] = t * x * z + s * y, turn[7] = t * y * z - s * x, turn[8] = t * z * z + c;
		}
		// How wide an eye is open: the angle between the upper and the lower lid, each taken as its lid joint turning its
		// "Mid" child joint (measured in the bank: 42-55 degrees at rest for Hylians and Kokiri, 91-103 for Gorons, 6-8 with
		// the eyes shut). 0 when the joints are not there.
		template <class Find>
		float EyeOpening(Find&& find)
		{
			float sum = 0;
			int sides = 0;
			for (const char* side : { "L", "R" }) {
				const Joint34 *up = find(std::string("Eyelid_Up_") + side), *upMid = find(std::string("Eyelid_Up_Mid_") + side);
				const Joint34 *down = find(std::string("Eyelid_Down_") + side), *downMid = find(std::string("Eyelid_Down_Mid_") + side);
				if (!up || !upMid || !down || !downMid) continue;
				const auto lid = [](const Joint34& joint, const Joint34& child) {
					std::array<float, 3> v{};
					for (int r = 0; r < 3; ++r) v[r] = joint[r] * child[9] + joint[3 + r] * child[10] + joint[6 + r] * child[11];
					return v;
				};
				const auto a = lid(*up, *upMid), b = lid(*down, *downMid);
				const float la = std::hypot(a[0], a[1], a[2]), lb = std::hypot(b[0], b[1], b[2]);
				if (!(la > 1e-6F) || !(lb > 1e-6F)) continue;
				sum += std::acos(std::clamp((a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / (la * lb), -1.0F, 1.0F)) / static_cast<float>(kDeg);
				++sides;
			}
			return sides ? sum / static_cast<float>(sides) : 0;
		}
		template <class Find>
		float EyeDistance(Find&& find)
		{
			const Joint34 *l = find(std::string("Eyeball_Root_L")), *r = find(std::string("Eyeball_Root_R"));
			return l && r ? std::hypot((*l)[9] - (*r)[9], (*l)[10] - (*r)[10], (*l)[11] - (*r)[11]) : 0;
		}

		// How open one eye is in a set of local joint matrices (4x4, column-major), by the four lid joints; -1 when unknown.
		template <class Local>
		float LidOpening(const std::array<int, 4>& lids, Local&& localOf)
		{
			if (std::ranges::any_of(lids, [](int i) { return i < 0; })) return -1;
			const auto lid = [&](int joint, int child) {
				const JointMatrix j = localOf(joint), c = localOf(child);
				std::array<float, 3> v{};
				for (int r = 0; r < 3; ++r) v[static_cast<std::size_t>(r)] = j[r] * c[12] + j[4 + r] * c[13] + j[8 + r] * c[14];
				return v;
			};
			const auto a = lid(lids[0], lids[1]), b = lid(lids[2], lids[3]);
			const float la = std::hypot(a[0], a[1], a[2]), lb = std::hypot(b[0], b[1], b[2]);
			if (!(la > 1e-6F) || !(lb > 1e-6F)) return -1;
			return std::acos(std::clamp((a[0] * b[0] + a[1] * b[1] + a[2] * b[2]) / (la * lb), -1.0F, 1.0F)) / static_cast<float>(kDeg);
		}
		// The distance between the upper and the lower lid's tips (the Mid joints' ends), in the lids' shared parent's space:
		// a face may close an eye by moving the lid joints rather than turning them (seen: Malon's borrowed Hurt shut her eyes
		// while LidOpening's angle read 40 of 50 degrees open).
		template <class Local>
		float LidGap(const std::array<int, 4>& lids, Local&& localOf)
		{
			if (std::ranges::any_of(lids, [](int i) { return i < 0; })) return -1;
			const auto tip = [&](int joint, int child) {
				const JointMatrix j = localOf(joint), c = localOf(child);
				std::array<float, 3> v{};
				for (int r = 0; r < 3; ++r) v[static_cast<std::size_t>(r)] = j[12 + r] + j[r] * c[12] + j[4 + r] * c[13] + j[8 + r] * c[14];
				return v;
			};
			const auto a = tip(lids[0], lids[1]), b = tip(lids[2], lids[3]);
			return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
		}
		// How far one joint's rotation turned between two local matrices (degrees; scale ignored).
		float JointTurn(const JointMatrix& a, const JointMatrix& b)
		{
			float tr = 0;
			for (int c = 0; c < 3; ++c) {
				const float na = std::max(1e-6F, std::hypot(a[4 * c], a[4 * c + 1], a[4 * c + 2]));
				const float nb = std::max(1e-6F, std::hypot(b[4 * c], b[4 * c + 1], b[4 * c + 2]));
				tr += (a[4 * c] * b[4 * c] + a[4 * c + 1] * b[4 * c + 1] + a[4 * c + 2] * b[4 * c + 2]) / (na * nb);
			}
			return std::acos(std::clamp((tr - 1) / 2, -1.0F, 1.0F)) / static_cast<float>(kDeg);
		}
		// Called on every joint update while held, before the held pose is written: the game's own animation is in the
		// local joints now. Keeps the eyelid joints of each side at the most closed moment seen (the character's blink).
		void WatchBlink(SceneRequest& slot, GuestAddress local, std::uint32_t boneCount)
		{
			slot.blinkChanged = false;
			if (!(slot.restOpen > 0)) {
				float sum = 0; int n = 0;
				for (const auto& lids : slot.lidJoints)
					if (const float o = LidOpening(lids, [&](int i) { return slot.snap[static_cast<std::size_t>(i)]; }); o > 0) sum += o, ++n;
				slot.restOpen = n ? sum / static_cast<float>(n) : -1;
			}
			if (!(slot.restOpen > 0)) return;
			if (!slot.blinkSeeded) {  // the blink captured for this character in the pose bank: closed eyes without waiting for a blink
				slot.blinkSeeded = true;
				const auto& assets = SceneAssets();
				const auto* stored = slot.applied.asset < assets.size() ? BankBlink(assets[slot.applied.asset].pack) : nullptr;
				for (std::size_t side = 0; stored && side < 2; ++side) {
					const char tail = side == 0 ? 'L' : 'R';
					std::vector<std::pair<std::uint32_t, JointMatrix>> kept;
					for (std::uint32_t b = 0; b < boneCount && b < slot.boneTable.size(); ++b) {
						const auto& bone = slot.boneTable[b];
						if (!bone.lid || bone.name.back() != tail) continue;
						const auto f = stored->find(bone.name);
						if (f == stored->end()) continue;
						JointMatrix m = slot.snap[b];
						for (std::size_t c = 0; c < 4; ++c) for (std::size_t r = 0; r < 3; ++r) m[4 * c + r] = f->second[3 * c + r];
						kept.emplace_back(b, m);
					}
					const float open = LidOpening(slot.lidJoints[side], [&](int i) {
						for (const auto& [b, m] : kept) if (static_cast<int>(b) == i) return m;
						return slot.snap[static_cast<std::size_t>(i)];
					});
					if (kept.empty() || open < 0 || open > slot.blinkOpen[side]) continue;
					slot.blink[side] = std::move(kept), slot.blinkOpen[side] = open, slot.blinkChanged = true;
					log::Info("hookshot: {} eye of a scene character: blink from the pose bank, {:.1f} degrees (open {:.1f}), {} lid joints", side == 0 ? "left" : "right", open, slot.restOpen, slot.blink[side].size());
				}
			}
			// a live face may squint: lids only count as a blink while none plays, or while the blink asked for runs
			if (slot.applied.liveFace > 0 && GetTickCount64() >= slot.blinkAskUntil) return;
			for (std::size_t side = 0; side < 2; ++side) {
				const float open = LidOpening(slot.lidJoints[side], [&](int i) { return Rd<JointMatrix>(local + kLocalJointStride * static_cast<std::uint32_t>(i) + kLocalJointMatrix); });
				if (open < 0 || open > slot.blinkOpen[side] - 0.25F) continue;
				const bool first = slot.blinkOpen[side] > 1e8F;
				slot.blinkOpen[side] = open;
				auto& kept = slot.blink[side];
				kept.clear();
				const char tail = side == 0 ? 'L' : 'R';
				for (std::uint32_t b = 0; b < boneCount; ++b) {
					const auto& bone = slot.boneTable[b];
					if (!bone.lid || bone.name.back() != tail) continue;  // Ph_ lid joints are physics: left alone
					kept.emplace_back(b, Rd<JointMatrix>(local + kLocalJointStride * b + kLocalJointMatrix));
				}
				slot.blinkChanged = true;
				if (first || open < slot.restOpen * 0.5F)
					log::Info("hookshot: {} eye of a scene character: most closed so far {:.1f} degrees (open {:.1f}), {} lid joints", side == 0 ? "left" : "right", open, slot.restOpen, kept.size());
			}
		}

		// A joint part of the way from one local matrix to another: the turn by its angle, lengths and place straight.
		// Expression Strength goes to 200 %: the game's faces are subtle (the user: "his expressions are a little weak"). Past 100 % the
		// face's own change from the default is carried further. A look choice, not game data.
		constexpr float kMaxFaceStrength = 2.0F;
		JointMatrix BlendJoint(const JointMatrix& from, const JointMatrix& to, float t)
		{
			if (!(t > 0)) return from;
			if (t >= 0.999F && t <= 1.001F) return to;  // (above 1 the turn, stretch and move go on past 'to': Expression Strength over 100 %)
			float rf[9]{}, rc[9]{}, lf[3]{}, lc[3]{};
			for (int c = 0; c < 3; ++c) {
				lf[c] = std::hypot(from[4 * c], from[4 * c + 1], from[4 * c + 2]), lc[c] = std::hypot(to[4 * c], to[4 * c + 1], to[4 * c + 2]);
				if (!(lf[c] > 1e-5F) || !(lc[c] > 1e-5F)) return to;
				for (int r = 0; r < 3; ++r) rf[3 * c + r] = from[4 * c + r] / lf[c], rc[3 * c + r] = to[4 * c + r] / lc[c];
			}
			float turn[9]{};  // Rto * Rfrom^T, column-major
			for (int k = 0; k < 3; ++k)
				for (int r = 0; r < 3; ++r)
					for (int c = 0; c < 3; ++c) turn[3 * k + r] += rc[3 * c + r] * rf[3 * c + k];
			float degrees = 0, axis[3]{};
			if (TurnAxis(turn, degrees, axis)) TurnFrom(axis, degrees * t, turn);
			else turn[0] = turn[4] = turn[8] = 1, turn[1] = turn[2] = turn[3] = turn[5] = turn[6] = turn[7] = 0;
			JointMatrix out = from;
			for (int c = 0; c < 3; ++c) {
				const float length = lf[c] + (lc[c] - lf[c]) * t;
				for (int r = 0; r < 3; ++r) out[4 * c + r] = (turn[r] * rf[3 * c] + turn[3 + r] * rf[3 * c + 1] + turn[6 + r] * rf[3 * c + 2]) * length;
			}
			for (int r = 0; r < 3; ++r) out[12 + r] = from[12 + r] + (to[12 + r] - from[12 + r]) * t;
			return out;
		}

		void BuildHeld(SceneRequest& slot)
		{
			// A live common face is in the snapshot itself. With the default face known (restFace), the face starts from the
			// default and goes to the live face by Expression Strength, part by part; a face the graph lacks is borrowed.
			const bool liveMissing = slot.applied.liveFace > 0 && slot.liveMissing == slot.applied.liveFace;
			const bool live = slot.applied.liveFace > 0 && !liveMissing && slot.restFace.size() == slot.snap.size();
			std::vector<JointMatrix> baseStore;
			if (live) {
				baseStore = slot.snap;
				for (std::size_t b = 0; b < baseStore.size() && b < slot.boneTable.size(); ++b)
					if (slot.boneTable[b].kind == kBoneFace) baseStore[b] = slot.restFace[b];
			}
			const std::vector<JointMatrix>& base = live ? baseStore : slot.snap;
			int bankFace = slot.applied.bankFace;
			if (liveMissing) {
				bool borrowed = false;
				const auto& assets = SceneAssets();
				if (slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < assets.size())
				{
					BankSource measured;
					const auto& from = slot.restFace.size() == slot.snap.size() ? slot.restFace : slot.snap;
					for (std::size_t b = 0; b < from.size() && b < slot.boneTable.size(); ++b) {
						if (slot.boneTable[b].kind != kBoneFace) continue;
						Joint34 joint{};
						for (int c = 0; c < 4; ++c)
							for (int r = 0; r < 3; ++r) joint[static_cast<std::size_t>(3 * c + r)] = from[b][static_cast<std::size_t>(4 * c + r)];
						measured.rest.emplace(slot.boneTable[b].name, joint);
					}
					measured.eyeDistance = EyeDistance([&](const std::string& name) -> const Joint34* {
						const auto found = measured.rest.find(name);
						return found != measured.rest.end() ? &found->second : nullptr;
					});
					bankFace = CommonFaceFor(assets[static_cast<std::size_t>(slot.applied.asset)].pack, slot.applied.liveFace - 1, borrowed, &measured);
				}
			}
			slot.held = base;
			slot.heldFor = slot.applied;
			slot.heldArmBind = g_armBind.load(std::memory_order_relaxed);
			const auto& bank = Bank();
			const auto count = slot.boneTable.size();
			const auto find = [&](std::string_view name) {
				for (std::size_t i = 0; i < count; ++i) if (slot.boneTable[i].name == name) return static_cast<int>(i);
				return -1;
			};
			// the character's own joints in the bank's form (three rotation columns, then the translation)
			std::vector<Joint34> own(count);
			for (std::size_t b = 0; b < count && b < slot.snap.size(); ++b)
				for (int c = 0; c < 4; ++c)
					for (int r = 0; r < 3; ++r) own[b][static_cast<std::size_t>(3 * c + r)] = base[b][static_cast<std::size_t>(4 * c + r)];
			const auto ownJoint = [&](const std::string& name) -> const Joint34* { const int i = find(name); return i >= 0 ? &own[static_cast<std::size_t>(i)] : nullptr; };
			const float ownEyeOpen = EyeOpening(ownJoint), ownEyeDist = EyeDistance(ownJoint);
			// The largest turn each face joint shows in faces captured from heads about this size (eye distance within x1.5):
			// a borrowed face may not turn a joint further (a Goron's lips turn up to 160 degrees, a Hylian's 45 at most).
			// ESTIMATE: the x1.5 line.
			// (kept per joint: the largest and which character showed it, and the largest from any other character. A face
			// borrowed from that character is held to what the OTHERS show: Ruto's Grumpy turns her lip joints up to 164
			// degrees, which crumpled Zelda's mouth, the two heads being the same size.)
			struct Most {
				float top = 0, next = 0;
				int source = -1;
				void Add(float v, int from) { if (from == source) top = std::max(top, v); else if (v > top) next = top, top = v, source = from; else next = std::max(next, v); }
				float Allowed(int from) const { return from == source ? next : top; }
			};
			std::unordered_map<std::string_view, Most> limit, limitMove, limitStretch;
			std::unordered_map<std::string_view, float> ownMove, ownStretch;
			bool limits = false, ownLids = false;
			const auto& ownAssets = SceneAssets();
			const std::string_view ownPack = slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < ownAssets.size()
				? std::string_view(ownAssets[static_cast<std::size_t>(slot.applied.asset)].pack) : std::string_view{};
			const int fingerMode = g_fingerMode.load(std::memory_order_relaxed);
			if (ownPack.find("Sheik") != std::string_view::npos) slot.maskedMouth = true;  // (by the pack too: the model's name is cut to 8 letters)
			if (ownEyeDist > 0.005F)
				for (const auto& entry : bank.entries) {
					const auto& source = bank.sources[static_cast<std::size_t>(entry.source)];
					if (!entry.face || !(source.eyeDistance > 0.005F)) continue;
					const float ratio = source.eyeDistance / ownEyeDist;
					if (ratio > 1.5F || ratio < 1 / 1.5F) continue;
					limits = true;
					for (const auto& [name, degrees] : entry.turns) limit[name].Add(degrees, entry.source);
					for (const auto& [name, moved] : entry.moves) limitMove[name].Add(moved, entry.source);
					if (source.pack == ownPack) {  // (this head's own faces: the range of its lids and lashes)
						ownLids = true;
						for (const auto& [name, moved] : entry.moves) { auto& most = ownMove[name]; most = std::max(most, moved); }
						for (const auto& [name, much] : entry.stretch) { auto& most = ownStretch[name]; most = std::max(most, much); }
					}
					for (const auto& [name, much] : entry.stretch) limitStretch[name].Add(much, entry.source);
				}
			std::array<bool, 2> poseFist{};  // the chosen pose clenches that hand, on fingers that were not copied
			slot.tookWhole = false;
			const auto lay = [&](int choice, bool face, int part, float strength) {
				if (choice <= 0 || static_cast<std::size_t>(choice) > bank.entries.size() || !(strength > 0)) return;
				const auto& entry = bank.entries[static_cast<std::size_t>(choice) - 1];
				if (entry.face != face) return;
				const auto& source = bank.sources[static_cast<std::size_t>(entry.source)];
				const auto& rest = source.rest;
				const bool foreign = source.pack != ownPack;
				float ratio = 1, lidFit = 1;
				bool sameSize = true;
				if (!face) {
					const int ownRoot = find("Skl_Root");
					const auto theirs = rest.find("Skl_Root");
					if (ownRoot >= 0 && theirs != rest.end() && theirs->second[10] > 0.05F && slot.snap[ownRoot][13] > 0.05F)
						ratio = slot.snap[ownRoot][13] / theirs->second[10];
				} else {
					if (source.eyeDistance > 0.005F && ownEyeDist > 0.005F) ratio = ownEyeDist / source.eyeDistance;
					sameSize = ratio <= 1.5F && ratio >= 1 / 1.5F;
					// eyelids turn by the same share of the eye's opening as on the source
					if (source.eyeOpening > 1 && ownEyeOpen > 1) lidFit = std::clamp(ownEyeOpen / source.eyeOpening, 0.25F, 4.0F);
				}
				ratio = std::clamp(ratio, 0.2F, 5.0F);
				// A face from a head of another size is not laid at all (seen: Hylian faces bent a Goron's mouth, whose joints
				// sit and turn differently). ESTIMATE: the x1.5 line.
				// (Up to x2 a face is laid, held to what the faces of this head's size do: Link has no faces of his own and no
				// adult head shows a strong Joy, so his Happy is Saria's; refused for her smaller head, his mouth stayed flat.
				// the user: "idk why were struggling to get link smiling". ESTIMATE: the x2 line; Gorons are further apart.)
				if (face && !sameSize && (ratio > 2.0F || ratio < 0.5F)) {
					static std::atomic<int> told{ 0 };
					if (told.fetch_add(1) < 8) log::Info("Longshot: a face from {} not laid: its head is x{:.2f} this one's", source.pack, 1 / ratio);
					return;
				}
				// A pose that lies down or leans far (its root or waist turned more than 35 degrees from the source's default,
				// ESTIMATE of a line) is taken whole even by a character in a skirt: with the legs kept upright the body stood
				// while only the head lay down (seen: child Zelda with Talon's sleeping pose).
				// A Goron's fingers are not laid on another kind of character (seen: Darunia's Raised Fist left Zelda's
				// thumbs sticking out; his thumb joints turn 51 / 13 / 48 degrees from the bind, a Hylian fist's 25 / 47 / 60).
				// Where his hand is clenched (its middle joints turned 60 degrees or more on average: ESTIMATE of a line; his
				// fist measures 79 to 82, an open hand under 45) the character gets the Fist hand instead.
				const bool otherHands = !face && foreign && source.pack.find("Goron") != std::string::npos && ownPack.find("Goron") == std::string_view::npos;
				if (otherHands)
					for (std::size_t side = 0; side < 2; ++side) {
						float sum = 0; int n = 0;
						for (const char finger : { 'B', 'C', 'D', 'E' }) {
							const auto p = entry.bones.find(std::string("Finger_") + finger + "_2_" + (side == 0 ? 'L' : 'R'));
							if (p == entry.bones.end()) continue;
							float trace = 0; bool sound = true;
							for (int c = 0; c < 3 && sound; ++c) {
								const float length = std::hypot(p->second[3 * c], p->second[3 * c + 1], p->second[3 * c + 2]);
								if (!(length > 1e-5F)) sound = false; else trace += p->second[3 * c + c] / length;  // (the bind pose turn of these joints is none)
							}
							if (sound) sum += std::acos(std::clamp((trace - 1) * 0.5F, -1.0F, 1.0F)) / static_cast<float>(kDeg), ++n;
						}
						poseFist[side] = n >= 3 && sum / static_cast<float>(n) >= 60.0F;
					}
				bool lying = entry.propped;
				if (!face) {
					const auto jointTurnDeg = [&](const char* name) {
						const auto p = entry.bones.find(name);
						const auto d = rest.find(name);
						if (p == entry.bones.end() || d == rest.end()) return 0.0F;
						float trace = 0;
						for (int c = 0; c < 3; ++c) {
							const float lp = std::hypot(p->second[3 * c], p->second[3 * c + 1], p->second[3 * c + 2]);
							const float ld = std::hypot(d->second[3 * c], d->second[3 * c + 1], d->second[3 * c + 2]);
							if (!(lp > 1e-5F) || !(ld > 1e-5F)) return 0.0F;
							for (int r = 0; r < 3; ++r) trace += p->second[3 * c + r] * d->second[3 * c + r] / (lp * ld);
						}
						return std::acos(std::clamp((trace - 1) * 0.5F, -1.0F, 1.0F)) / static_cast<float>(kDeg);
					};
					// Keep full-length skirted characters' (Zelda, Malon, etc.) legs cleanly inside their dresses on borrowed
					// foreign poses (e.g. Link's Side Jump / Slash) while keeping their full upper-body action pose.
					// (Model: Sitting and manual Joint Editor leg bends still bend their legs with the Skirt-Follow solver.)
					if (!slot.skirt) {
						for (const char* name : { "Skl_Root", "Root", "Waist" })
							if (jointTurnDeg(name) > 35.0F) lying = true;
						for (const char* name : { "Leg_1_L", "Leg_1_R" })
							if (jointTurnDeg(name) > 50.0F) lying = true;
					}
				}
				if (!face && lying) slot.tookWhole = true;
				for (std::size_t b = 0; b < count; ++b) {
					const auto& bone = slot.boneTable[b];
					if (bone.kind != (face ? kBoneFace : kBoneBody)) continue;
					if (face && part >= 0 && FacePart(bone.name) != part) continue;
					if (face && slot.maskedMouth && FacePart(bone.name) == 2) continue;
					// A Zora's mouth is not laid on another kind of head: Ruto's Grumpy tore Zelda's mouth open at one corner
					// with every limit tried (her lip joints turn up to 164 degrees). Brows and eyes are still taken.
					if (face && foreign && FacePart(bone.name) == 2 && source.pack.find("Zora") != std::string::npos && ownPack.find("Zora") == std::string_view::npos) continue;
					// Look at Camera (head) overrides a pose's head turn: the pose's neck and head are not laid
					if (!face && (slot.applied.lookAtCamera == 1 || slot.applied.lookAtCamera == 3) && (bone.name == "Neck" || bone.name == "Head")) continue;
					// another character's face never turns the eyeballs (seen: Sheik's and child Zelda's faces left adult
					// Zelda looking sideways)
					if (foreign && face && bone.name.starts_with("Eyeball")) continue;
					const bool finger = !face && (bone.name.starts_with("Finger_") || bone.name.starts_with("Wrist_Finger_"));
					if (foreign && finger && (fingerMode == 2 || otherHands)) continue;
					// Skirted characters (Zelda, Malon, etc.) and Nabooru keep their idle legs on borrowed foreign poses
					// so wide combat/jump stances never poke legs through full-length dresses.
					if (foreign && !face && (slot.skirt || ownPack.find("Nabooru") != std::string_view::npos || g_foreignLegs.load(std::memory_order_relaxed) == 0) && !lying && g_skirtLegs.load(std::memory_order_relaxed) &&
						(bone.name == "Root" || bone.name == "Skl_Root" || bone.name == "Waist" || bone.name.starts_with("Leg_") ||
							bone.name.starts_with("Ankle_") || bone.name.starts_with("Toe_"))) continue;
					const auto p = entry.bones.find(bone.name);
					if (p == entry.bones.end()) continue;
					const auto d = rest.find(bone.name);
					const Joint34& P = p->second;
					const Joint34& D = d != rest.end() ? d->second : P;
					const auto& snap = base[b];
					auto& out = slot.held[b];
					float rp[9]{}, rd[9]{}, scale[3]{ 1, 1, 1 };
					bool sound = true;
					for (int c = 0; c < 3; ++c) {
						const float lp = std::hypot(P[3 * c], P[3 * c + 1], P[3 * c + 2]), ld = std::hypot(D[3 * c], D[3 * c + 1], D[3 * c + 2]);
						if (!(lp > 1e-5F) || !(ld > 1e-5F)) { sound = false; break; }
						for (int r = 0; r < 3; ++r) rp[3 * c + r] = P[3 * c + r] / lp, rd[3 * c + r] = D[3 * c + r] / ld;
						scale[c] = lp / ld;
					}
					if (!sound) continue;
					// A joint whose default points another way in the two skeletons (measured: Hair_Root is turned 180 degrees
					// between Saria and Zelda, every other shared body joint differs by 50 degrees or less) takes the pose as a
					// turn from the source's default laid on its own default, like the face. ESTIMATE: the 90 degree line.
					bool byTurn = face;
					if (!face) {
						float trace = 0;
						for (int c = 0; c < 3; ++c) {
							const float length = std::hypot(snap[4 * c], snap[4 * c + 1], snap[4 * c + 2]);
							if (!(length > 1e-5F)) { sound = false; break; }
							for (int r = 0; r < 3; ++r) trace += rd[3 * c + r] * snap[4 * c + r] / length;
						}
						if (!sound) continue;
						// (not the fingers: their bind poses agree within 6 degrees between rigs while the idle hands differ by up
						// to 133, so the turn rule splayed them. Seen: the guard's Salute on Zelda, three joints of her left hand.)
						// (nor the arms and legs: the test compares the source's default with this character's IDLE, and an idle
						// with folded arms (Impa) or clasped hands (adult Zelda) is more than 90 degrees from any default. The turn
						// was then laid on the folded arms: seen as Impa's arms staying crossed in every borrowed pose.)
						const bool limb = bone.name.starts_with("Arm_") || bone.name.starts_with("Wrist_") || bone.name.starts_with("Clavicle_") ||
							bone.name.starts_with("Leg_") || bone.name.starts_with("Ankle_") || bone.name.starts_with("Toe_");
						byTurn = trace < 1.0F && !finger && !limb;  // more than 90 degrees apart
						// Fingers of another character: the default hands differ by 20 to 88 degrees between skeletons while
						// poses turn the fingers little (measured: scratch/lod/bankcmp.py), so copying them gave the source's
						// default hand. They go by the turn from the source's default laid on the character's own.
						if (foreign && finger && fingerMode == 1) byTurn = true;
					}
					float share = 1;  // how much of this joint's move is laid on
					float moveShare = -1, stretchShare = -1;  // faces from a head of another size: the move and the stretch have their own limits
					if (!byTurn) {
						for (int c = 0; c < 3; ++c) {
							const float length = std::hypot(snap[4 * c], snap[4 * c + 1], snap[4 * c + 2]);
							for (int r = 0; r < 3; ++r) out[4 * c + r] = rp[3 * c + r] * length;
						}
					} else {
						float turn[9]{};  // Rp * Rd^T, column-major
						for (int k = 0; k < 3; ++k)
							for (int r = 0; r < 3; ++r)
								for (int c = 0; c < 3; ++c) turn[3 * k + r] += rp[3 * c + r] * rd[3 * c + k];
						if (face) {
							float degrees = 0, axis[3]{};
							const bool turned = TurnAxis(turn, degrees, axis);
							std::string_view plain = bone.name;
							if (plain.starts_with("Ph_")) plain.remove_prefix(3);
							share = strength;
							if (plain.starts_with("Eyelid")) {
								share *= lidFit;
								// (the lids and lashes of another head's face went by its own distances: seen as Zelda's and
								// Sheik's lower lashes out on the cheek under Ruto's Wince. They move and stretch no further
								// than this head's own faces move them.)
								if (foreign && limits && (!sameSize || (g_faceCap.load(std::memory_order_relaxed) & 1))) {
									moveShare = stretchShare = share;
									float allowedMove = 0, allowedStretch = 0;
									if (ownLids) {
										if (const auto f = ownMove.find(bone.name); f != ownMove.end()) allowedMove = f->second;
										if (const auto f = ownStretch.find(bone.name); f != ownStretch.end()) allowedStretch = f->second;
									} else {
										if (const auto f = limitMove.find(bone.name); f != limitMove.end()) allowedMove = f->second.Allowed(entry.source);
										if (const auto f = limitStretch.find(bone.name); f != limitStretch.end()) allowedStretch = f->second.Allowed(entry.source);
									}
									const float moved = source.eyeDistance > 0.005F ? std::hypot(P[9] - D[9], P[10] - D[10], P[11] - D[11]) / source.eyeDistance : 0;
									if (moved * moveShare > allowedMove) moveShare = moved > 1e-5F ? allowedMove / moved : 0;
									const float stretched = std::max({ std::abs(scale[0] - 1), std::abs(scale[1] - 1), std::abs(scale[2] - 1) });
									if (stretched * stretchShare > allowedStretch) stretchShare = stretched > 1e-5F ? allowedStretch / stretched : 0;
								}
							} else if (foreign && limits && (!sameSize || (g_faceCap.load(std::memory_order_relaxed) & 2))) {
								// a Joy face may go a little past what faces of this head's size do (the user: "happy link could look a
								// bit happier"; his Happy is Saria's, held to those limits). ESTIMATE: x1.3 (hk joylimit)
								const float joy = entry.command.find("Joy") != std::string::npos ? g_joyLimit.load(std::memory_order_relaxed) : 1.0F;
								const auto most = limit.find(bone.name);
								const float allowed = (most != limit.end() ? most->second.Allowed(entry.source) : 0) * joy;
								moveShare = stretchShare = share;
								if (degrees * share > allowed) share = degrees > 1e-3F ? allowed / degrees : 0;
								// the same for how far the joint is moved (in eye distances) and stretched: a Goron's mouth
								// joints move and grow far more than any face of this size does
								const auto farthest = limitMove.find(bone.name);
								const float allowedMove = (farthest != limitMove.end() ? farthest->second.Allowed(entry.source) : 0) * joy;
								const float moved = source.eyeDistance > 0.005F ? std::hypot(P[9] - D[9], P[10] - D[10], P[11] - D[11]) / source.eyeDistance : 0;
								if (moved * moveShare > allowedMove) moveShare = moved > 1e-5F ? allowedMove / moved : 0;
								const auto widest = limitStretch.find(bone.name);
								const float allowedStretch = widest != limitStretch.end() ? widest->second.Allowed(entry.source) : 0;
								const float stretched = std::max({ std::abs(scale[0] - 1), std::abs(scale[1] - 1), std::abs(scale[2] - 1) });
								if (stretched * stretchShare > allowedStretch) stretchShare = stretched > 1e-5F ? allowedStretch / stretched : 0;
							}
							if (turned) TurnFrom(axis, degrees * share, turn);
							else if (share < 0.5F) turn[0] = turn[4] = turn[8] = 1, turn[1] = turn[2] = turn[3] = turn[5] = turn[6] = turn[7] = 0;
						}
						for (int c = 0; c < 3; ++c)
							for (int r = 0; r < 3; ++r)
								out[4 * c + r] = (turn[r] * snap[4 * c] + turn[3 + r] * snap[4 * c + 1] + turn[6 + r] * snap[4 * c + 2]) *
									(face ? 1 + (scale[c] - 1) * std::min(stretchShare >= 0 ? stretchShare : share, 1.0F) : 1.0F);
					}
					for (int r = 0; r < 3; ++r) out[12 + r] = snap[12 + r] + (P[9 + r] - D[9 + r]) * ratio * (moveShare >= 0 ? moveShare : share);
				}
			};
			// Shopkeepers idle leaning on their counter, arms out on it (seen: the Bombchu Bowling keeper anywhere else).
			// Held, they stand: spine, neck, head, shoulders, arms and legs at the skeleton's bind pose turn (a straight
			// T-pose in every rig measured, scratch/lod/bank/bind), the arms then hung at the sides in the joint hook.
			// The hang angles are the model poses' own (Arm_1 0 -72 0, Arm_2 0 0 8): AUTHORED, not game data.
			{
				const auto& packs = SceneAssets();
				const bool shop = slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < packs.size() &&
					packs[static_cast<std::size_t>(slot.applied.asset)].pack.find("_Shop_") != std::string::npos;
				const bool stand = shop && !(slot.bankBodyOk && slot.applied.bankPose > 0) && slot.bind.size() >= count && g_shopStand.load(std::memory_order_relaxed);
				if (shop && stand != slot.shopStand)
					log::Info("Longshot: shopkeeper stands {} (bank pose {}, bind {} of {})", stand, slot.applied.bankPose, slot.bind.size(), count);
				slot.shopStand = stand;
				if (slot.shopStand)
					for (std::size_t b = 0; b < count && b < slot.held.size(); ++b) {
						const auto& bone = slot.boneTable[b];
						if (bone.kind != kBoneBody) continue;
						const std::string_view n = bone.name;
						if (!(n == "Waist" || n.starts_with("Spine_") || n == "Neck" || n == "Head" || n.starts_with("Clavicle_") || n.starts_with("Arm_") ||
							n.starts_with("Wrist_") || n.starts_with("Leg_") || n.starts_with("Ankle_") || n.starts_with("Toe_"))) continue;
						auto& out = slot.held[b];
						for (int c = 0; c < 3; ++c) {
							const float length = std::hypot(out[4 * c], out[4 * c + 1], out[4 * c + 2]);
							for (int r = 0; r < 3; ++r) out[4 * c + r] = slot.bind[b][static_cast<std::size_t>(3 * c + r)] * length;
						}
					}
			}
			if (slot.bankBodyOk) lay(slot.applied.bankPose, false, -1, 1);
			// Feet on the floor: the lowest toe of the held pose, in the model's own space (y up), against the lowest toe of
			// the same character's held pose at its own default. Shopkeepers' idles stand them on their shop's raised floor
			// (seen: the Bombchu keeper floating in the market, the user: "shop keepers spawn floating").
			{
				const auto lowestToe = [&](const std::vector<JointMatrix>& L) {
					float lowest = 1e9F;
					const auto at = [&](std::size_t b) {  // the joint in model space: its chain of parents multiplied out
						JointMatrix m = L[b];
						int p = slot.boneTable[b].parent, guard = 0;
						while (p >= 0 && static_cast<std::size_t>(p) < count && guard++ < 64) {
							const JointMatrix& P = L[static_cast<std::size_t>(p)];
							JointMatrix o{};
							for (int c = 0; c < 4; ++c)
								for (int r = 0; r < 4; ++r) {
									float s = 0;
									for (int k = 0; k < 4; ++k) s += P[4 * k + r] * m[4 * c + k];
									o[4 * c + r] = s;
								}
							m = o;
							p = slot.boneTable[static_cast<std::size_t>(p)].parent;
						}
						return m;
					};
					for (std::size_t b = 0; b < count && b < L.size(); ++b)
						if (slot.boneTable[b].name.starts_with("Toe_") || slot.boneTable[b].name.starts_with("Ankle_")) lowest = std::min(lowest, at(b)[13]);
					return lowest;
				};
				const auto& packs = SceneAssets();
				const bool shop = slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < packs.size() &&
					packs[static_cast<std::size_t>(slot.applied.asset)].pack.find("_Shop_") != std::string::npos;
				const int floorMode = g_shopFloor.load(std::memory_order_relaxed);
				if (floorMode == 2 && slot.held.size() >= count) {  // (hk shopfloor 2: only report, for any character)
					std::vector<JointMatrix> heldCopy(slot.held.begin(), slot.held.begin() + static_cast<std::ptrdiff_t>(count));
					for (auto& m : heldCopy) m[15] = 1, m[3] = m[7] = m[11] = 0;
					const int root = find("Skl_Root");
					log::Info("Longshot: feet at {:.3f} (model y), Skl_Root y {:.3f}, shop {}", lowestToe(heldCopy), root >= 0 ? slot.held[static_cast<std::size_t>(root)][13] : -1.0F, shop);
				}
				if (shop && slot.held.size() >= count && floorMode == 1) {
					std::vector<JointMatrix> heldCopy(slot.held.begin(), slot.held.begin() + static_cast<std::ptrdiff_t>(count));
					for (auto& m : heldCopy) m[15] = 1, m[3] = m[7] = m[11] = 0;
					const float now = lowestToe(heldCopy);
					const int root = find("Skl_Root");
					if (now < 1e8F && root >= 0) {
						const float target = g_shopFloorY.load(std::memory_order_relaxed);
						const float lift = target - now;
						static std::atomic<int> told{ 0 };
						if (told.fetch_add(1) < 20) log::Info("Longshot: shopkeeper feet at {:.3f} (model y), Skl_Root y {:.3f}: moved {:.3f}", now, slot.held[static_cast<std::size_t>(root)][13], lift);
						slot.held[static_cast<std::size_t>(root)][13] += lift;
					}
				}
			}
			if (slot.bankFaceOk)
				for (int part = 0; part < 3; ++part) {
					const int chosen = slot.applied.partFace[static_cast<std::size_t>(part)];
					const float partStrength = std::clamp(slot.applied.partStrength[static_cast<std::size_t>(part)], 0.0F, 1.0F);
					if (chosen == 0) lay(bankFace, true, part, std::clamp(slot.applied.faceStrength, 0.0F, kMaxFaceStrength) * partStrength);
					else if (chosen > 0) lay(chosen, true, part, partStrength);
				}
			if (live) {
				// Link's own Happy (Face_Talk_Joy) is his smallest face (about 1.3 against Angry's 2.8, lab 2026-11-26): at 100 %
				// it reads as neutral (the user: "happy could look happier"). His Happy alone is pushed further by default; 180 %
				// was seen to look right in the lab without breaking the mouth. ESTIMATE of taste (hk linkjoy).
				const float gain = slot.playerModel && slot.applied.liveFace == 1 ? g_linkJoyGain.load(std::memory_order_relaxed) : 1.0F;
				for (std::size_t b = 0; b < count && b < slot.held.size(); ++b) {
					const auto& bone = slot.boneTable[b];
					if (bone.kind != kBoneFace) continue;
					const auto part = static_cast<std::size_t>(FacePart(bone.name));
					if (slot.applied.partFace[part] != 0) continue;  // that part shows another face, or the default
					if (slot.maskedMouth && part == 2) continue;
					slot.held[b] = BlendJoint(base[b], slot.snap[b], std::clamp(gain * std::clamp(slot.applied.faceStrength, 0.0F, kMaxFaceStrength) * std::clamp(slot.applied.partStrength[part], 0.0F, kMaxFaceStrength), 0.0F, 2.5F));
				}
			}
			slot.eyeDist = ownEyeDist;
			std::array<bool, 2> faceLids{};
			// What the chosen face does to each eye: how far its lids are from the default towards the blink. Past 15 %
			// (ESTIMATE of a line: a squint stays part of the face) the eye sliders take it over: with eyeManual set, the lid
			// joints of that eye go back to the default face and only the slider closes them, so 0 is the same face with the
			// eyes open. Needs a blink to go to (else the face keeps its own lids and nothing is handed over yet).
			{
				const bool faceChosen = bankFace > 0 || slot.applied.liveFace > 0 || slot.applied.partFace[1] > 0;
				faceLids = { false, false };
				slot.eyeSuggest = {};
				slot.eyeSuggestFor = { slot.applied.bankFace, slot.applied.liveFace, slot.applied.partFace[1] };
				slot.eyeSuggestValid = !faceChosen;
				if (g_lookChest.load(std::memory_order_relaxed) > 1)  // (debug: hk lookchest 2)
					log::Info("hookshot: held face: bank {} live {} part {} chosen {} rest open {:.1f} live? {} missing {} lids L {} R {}", bankFace, slot.applied.liveFace, slot.applied.partFace[1], faceChosen, slot.restOpen, live, liveMissing,
						LidOpening(slot.lidJoints[0], [&](int i) { return slot.held[static_cast<std::size_t>(i)]; }), LidOpening(slot.lidJoints[1], [&](int i) { return slot.held[static_cast<std::size_t>(i)]; }));
				if (g_lookChest.load(std::memory_order_relaxed) > 1) {  // (debug: face joints the face scales or moves most)
					std::string list;
					for (std::size_t b = 0; b < count && b < slot.held.size() && b < base.size(); ++b) {
						if (slot.boneTable[b].kind != kBoneFace) continue;
						float sb = 0, sh = 0, mv = 0;
						for (int c = 0; c < 3; ++c) sb += std::hypot(base[b][4 * c], base[b][4 * c + 1], base[b][4 * c + 2]), sh += std::hypot(slot.held[b][4 * c], slot.held[b][4 * c + 1], slot.held[b][4 * c + 2]);
						for (int r = 0; r < 3; ++r) mv += std::abs(slot.held[b][12 + r] - base[b][12 + r]);
						float tr = 0;  // trace of base^T * held (rotation parts, normalised): the turn between them
						for (int c = 0; c < 3; ++c) {
							const float nb = std::max(1e-6F, std::hypot(base[b][4 * c], base[b][4 * c + 1], base[b][4 * c + 2]));
							const float nh = std::max(1e-6F, std::hypot(slot.held[b][4 * c], slot.held[b][4 * c + 1], slot.held[b][4 * c + 2]));
							tr += (base[b][4 * c] * slot.held[b][4 * c] + base[b][4 * c + 1] * slot.held[b][4 * c + 1] + base[b][4 * c + 2] * slot.held[b][4 * c + 2]) / (nb * nh);
						}
						const float turn = std::acos(std::clamp((tr - 1) / 2, -1.0F, 1.0F)) / static_cast<float>(kDeg);
						if (std::abs(sh - sb) > 0.15F * std::max(sb, 0.01F) || mv > 0.01F || (slot.boneTable[b].lid && turn > 3) || turn > 15)
							list += std::format(" {} (scale {:.2f}->{:.2f}, moved {:.3f}, turned {:.0f})", slot.boneTable[b].name, sb / 3, sh / 3, mv, turn);
					}
					log::Info("hookshot: held face changes:{}", list);
				}
				if (faceChosen && slot.restOpen > 0 && (live || slot.applied.liveFace == 0 || liveMissing)) {
					slot.eyeSuggestValid = true;
					for (std::size_t side = 0; side < 2; ++side) {
						const float open = LidOpening(slot.lidJoints[side], [&](int i) { return slot.held[static_cast<std::size_t>(i)]; });
						if (open < 0) continue;
						const bool blinkKnown = slot.blinkOpen[side] < slot.restOpen * 0.5F;
						// (shut is 7 degrees for both eyes, 6 to 8 measured: by each eye's own most closed moment seen, the same
						// face read 40 % on one eye and 30 % on the other)
						const float shut = 7.0F;
						float closure = slot.restOpen - shut > 1 ? std::clamp((slot.restOpen - open) / (slot.restOpen - shut), 0.0F, 1.0F) : 0.0F;
						// ...or by the gap between the lid tips, default face against the blink (a face that moves the lids
						// instead of turning them; the larger of the two counts)
						if (blinkKnown) {
							const auto blinkOf = [&](int i) {
								for (const auto& [b, closedLid] : slot.blink[side]) if (static_cast<int>(b) == i) return closedLid;
								return base[static_cast<std::size_t>(i)];
							};
							const float gapRest = LidGap(slot.lidJoints[side], [&](int i) { return base[static_cast<std::size_t>(i)]; });
							const float gapShut = LidGap(slot.lidJoints[side], blinkOf);
							const float gapNow = LidGap(slot.lidJoints[side], [&](int i) { return slot.held[static_cast<std::size_t>(i)]; });
							if (g_lookChest.load(std::memory_order_relaxed) > 1)
								log::Info("hookshot: held face side {}: lid angle {:.1f} (closure {:.2f}), gap rest {:.4f} blink {:.4f} now {:.4f}", side, open, closure, gapRest, gapShut, gapNow);
							if (gapRest > 0 && gapShut >= 0 && gapRest - gapShut > gapRest * 0.2F)
								closure = std::max(closure, std::clamp((gapRest - gapNow) / (gapRest - gapShut), 0.0F, 1.0F));
							// ...or by the upper lid's own turn from the default, against its turn in the blink (Malon's borrowed
							// Hurt turned Eyelid_Up 41 degrees, shut, while both measures above read about a quarter closed)
							const int up = slot.lidJoints[side][0];
							const float blinkTurn = up >= 0 ? JointTurn(base[static_cast<std::size_t>(up)], blinkOf(up)) : 0.0F;
							const float nowTurn = up >= 0 ? JointTurn(base[static_cast<std::size_t>(up)], slot.held[static_cast<std::size_t>(up)]) : 0.0F;
							if (g_lookChest.load(std::memory_order_relaxed) > 1)
								log::Info("hookshot: held face side {}: upper lid turned {:.1f} (blink {:.1f})", side, nowTurn, blinkTurn);
							// (measured as how much nearer the blink the lid is: a wide-eyed face turns it the other way)
							if (blinkTurn > 5 && up >= 0)  // ESTIMATE: a blink that turns the upper lid under 5 degrees closes by other joints
								closure = std::max(closure, std::clamp((blinkTurn - JointTurn(slot.held[static_cast<std::size_t>(up)], blinkOf(up))) / blinkTurn, 0.0F, 1.0F));
						}
						const char tail = side == 0 ? 'L' : 'R';
						// Expressions never move the lower lids (the user: "adding the lower eye lids is making the happy face look
						// really weird"; the lower lashes also came off the eye under Hurt), and close the upper lids at most
						// kFaceLidCap of the way (the user: "some expressions are still closing the eyes almost entirely"): the
						// face's own upper lids, scaled back towards the default. ESTIMATE: the 30 %.
						constexpr float kFaceLidCap = 0.30F;
						for (std::size_t b = 0; b < count && b < slot.held.size(); ++b) {
							const auto& bone = slot.boneTable[b];
							if (!bone.lid || bone.name.back() != tail) continue;
							if (bone.name.find("Down") != std::string::npos) slot.held[b] = base[b];
							else if (closure > kFaceLidCap) slot.held[b] = BlendJoint(base[b], slot.held[b], kFaceLidCap / closure);
						}
						const float kept = std::min(closure, kFaceLidCap);
						if (kept <= 0.15F) continue;
						if (!blinkKnown) { slot.eyeSuggestValid = false; continue; }
						slot.eyeSuggest[side] = kept;
						if (!slot.applied.eyeManual) continue;
						// The slider still at the face's own value: the face's own (capped) lids stay. 0.05: the menu rounds to 0.1 steps.
						if (std::abs(std::clamp(slot.applied.eyeClose[side], 0.0F, 1.0F) - std::round(kept * 10) / 10) < 0.06F) { faceLids[side] = true; continue; }
						for (std::size_t b = 0; b < count && b < slot.held.size(); ++b)
							if (slot.boneTable[b].lid && slot.boneTable[b].name.back() == tail) slot.held[b] = base[b];
					}
				}
				// Expressions and their strength never open or close the eyes (the user 2026-11-26: "expression strength shouldnt
				// open/close the eyes. we have the eye sliders for that"): every lid joint stays at the default face, and only the
				// eye sliders below move it. The measuring above stays for the debug log.
				if (faceChosen && g_faceLids.load(std::memory_order_relaxed) == 0) {
					faceLids = { false, false };
					slot.eyeSuggestValid = false;
					for (std::size_t b = 0; b < count && b < slot.held.size() && b < base.size(); ++b)
						if (slot.boneTable[b].lid) slot.held[b] = base[b];
				}
			}
			// Eye sliders: each lid joint goes from where it is now towards the character's own blink. A blink only counts
			// once the eye was seen at most half as open as at rest (ESTIMATE: the half).
			for (std::size_t side = 0; side < 2; ++side) {
				if (faceLids[side]) continue;  // the face's own lids, as they are
				float t = std::clamp(slot.applied.eyeClose[side], 0.0F, 1.0F);
				if (!(t > 0) || !(slot.restOpen > 0) || !(slot.blinkOpen[side] < slot.restOpen * 0.5F)) continue;
				// The blink seen may stop short of shut (e.g. Nabooru, Biggoron whose blink stops at ~42 deg of 91.6 deg):
				// continue ONLY the rotation past the observed blink until the lids meet cleanly (translation & scale are clamped
				// at tm = min(tb, 1.0) below so the lids never push through the eyeball). When a blink stops far short (> 20 deg
				// still open, e.g. Biggoron), balance the remaining closure across upper (54%) and lower (46%) lids so neither
				// rotates past its linear-blend skinning limit (~50 deg) and causes the eyeball to poke through.
				const float need = std::clamp((slot.restOpen - 7.0F) / (slot.restOpen - slot.blinkOpen[side]), 0.6F, slot.blinkOpen[side] > 20.0F ? 1.85F : 1.4F);
				float tUp = t * need, tDown = t * need;
				if (slot.blinkOpen[side] > 20.0F) {
					float upDeg = 0.0F, downDeg = 0.0F;
					const int upIdx = slot.lidJoints[side][0], downIdx = slot.lidJoints[side][2];
					for (const auto& [b, closed] : slot.blink[side]) {
						if (b >= slot.snap.size()) continue;
						if (static_cast<int>(b) == upIdx) upDeg = JointTurn(slot.snap[b], closed);
						else if (static_cast<int>(b) == downIdx) downDeg = JointTurn(slot.snap[b], closed);
					}
					if (upDeg > 5.0F && downDeg > 5.0F) {
						const float totalNeed = slot.restOpen + 6.0F;
						tUp = t * std::clamp(0.54F * totalNeed / upDeg, 0.6F, 1.48F);
						tDown = t * std::clamp(0.46F * totalNeed / downDeg, 0.6F, 1.95F);
					}
				}
				for (const auto& [b, closed] : slot.blink[side]) {
					if (b >= slot.held.size()) continue;
					const bool isDown = b < slot.boneTable.size() && slot.boneTable[b].name.find("Down") != std::string::npos;
					const float tb = isDown ? tDown : tUp;
					auto& out = slot.held[b];
					const JointMatrix from = out;
					float rf[9]{}, rc[9]{}, lf[3]{}, lc[3]{};
					bool sound = true;
					for (int c = 0; c < 3; ++c) {
						lf[c] = std::hypot(from[4 * c], from[4 * c + 1], from[4 * c + 2]), lc[c] = std::hypot(closed[4 * c], closed[4 * c + 1], closed[4 * c + 2]);
						if (!(lf[c] > 1e-5F) || !(lc[c] > 1e-5F)) { sound = false; break; }
						for (int r = 0; r < 3; ++r) rf[3 * c + r] = from[4 * c + r] / lf[c], rc[3 * c + r] = closed[4 * c + r] / lc[c];
					}
					if (!sound) continue;
					float turn[9]{};  // Rclosed * Rfrom^T, column-major
					for (int k = 0; k < 3; ++k)
						for (int r = 0; r < 3; ++r)
							for (int c = 0; c < 3; ++c) turn[3 * k + r] += rc[3 * c + r] * rf[3 * c + k];
					float degrees = 0, axis[3]{};
					if (TurnAxis(turn, degrees, axis)) TurnFrom(axis, degrees * tb, turn);
					else turn[0] = turn[4] = turn[8] = 1, turn[1] = turn[2] = turn[3] = turn[5] = turn[6] = turn[7] = 0;
					// past the blink only the turn goes on: a lid joint that also slides or scales in the blink was pushed through the
					// eye (the user 2026-11-29: "big goron eyes break when closing")
					const float tm = std::min(tb, 1.0F);
					for (int c = 0; c < 3; ++c) {
						const float length = lf[c] + (lc[c] - lf[c]) * tm;
						for (int r = 0; r < 3; ++r) out[4 * c + r] = (turn[r] * rf[3 * c] + turn[3 + r] * rf[3 * c + 1] + turn[6 + r] * rf[3 * c + 2]) * length;
					}
					for (int r = 0; r < 3; ++r) out[12 + r] = from[12 + r] + (closed[12 + r] - from[12 + r]) * tm;
				}
			}
			// Look at Camera turns the head from the character's own idle head, whatever the pose does with it.
			if (slot.applied.lookAtCamera == 1 || slot.applied.lookAtCamera == 3)
				for (const std::size_t joint : { std::size_t{ 3 }, std::size_t{ 4 } })  // Neck, Head
					if (const int b = slot.jointIndices[joint]; b >= 0 && static_cast<std::size_t>(b) < slot.held.size()) slot.held[static_cast<std::size_t>(b)] = slot.snap[static_cast<std::size_t>(b)];
			// ...and the eyes from the character's own idle eyes: a pose's eyeballs looked their own way and the camera turn
			// was added on top (the user, the keeper in Arms Folded (Nabooru): "poses are still breaking the look at camera").
			if (slot.applied.lookAtCamera == 2 || slot.applied.lookAtCamera == 3 || slot.applied.eyeAim != std::array<float, 2>{})
				for (const int b : slot.eyeIndices)
					if (b >= 0 && static_cast<std::size_t>(b) < slot.held.size() && static_cast<std::size_t>(b) < slot.snap.size()) slot.held[static_cast<std::size_t>(b)] = slot.snap[static_cast<std::size_t>(b)];
			// A skirt that hangs from Spine_1 tilts with it while the legs stay (seen: Talon's Raise Hand, Saria's Curious and
			// Ruto's poses leaned Zelda's Spine_1, her dress swung back and her legs came through its front, black where she
			// has no thigh to show). Spine_1 keeps its own turn and Spine_2 takes the lean, so the upper body faces the same way.
			if (slot.skirt && slot.skirtSpine && !slot.tookWhole && g_skirtLegs.load(std::memory_order_relaxed)) {
				const int s1 = find("Spine_1"), s2 = find("Spine_2");
				if (s1 >= 0 && s2 >= 0 && static_cast<std::size_t>(std::max(s1, s2)) < slot.held.size()) {
					const auto& posed = slot.held[static_cast<std::size_t>(s1)];
					const auto& kept = slot.snap[static_cast<std::size_t>(s1)];
					float a[9]{}, a0[9]{};
					bool sound = true;
					for (int c = 0; c < 3 && sound; ++c) {
						const float lp = std::hypot(posed[4 * c], posed[4 * c + 1], posed[4 * c + 2]), lk = std::hypot(kept[4 * c], kept[4 * c + 1], kept[4 * c + 2]);
						if (!(lp > 1e-5F) || !(lk > 1e-5F)) { sound = false; break; }
						for (int r = 0; r < 3; ++r) a[3 * c + r] = posed[4 * c + r] / lp, a0[3 * c + r] = kept[4 * c + r] / lk;
					}
					if (sound) {
						float m[9]{};  // inverse(kept) x posed, column-major
						for (int c = 0; c < 3; ++c)
							for (int r = 0; r < 3; ++r)
								for (int k = 0; k < 3; ++k) m[3 * c + r] += a0[3 * r + k] * a[3 * c + k];
						auto& upper = slot.held[static_cast<std::size_t>(s2)];
						for (int c = 0; c < 3; ++c) {
							const float x = upper[4 * c], y = upper[4 * c + 1], z = upper[4 * c + 2];
							for (int r = 0; r < 3; ++r) upper[4 * c + r] = m[r] * x + m[3 + r] * y + m[6 + r] * z;
						}
						slot.held[static_cast<std::size_t>(s1)] = kept;
					}
				}
			}
			// A joint at its bind pose turn (its own lengths and place kept).
			const auto toBind = [&](std::size_t b) {
				if (b >= slot.bind.size() || b >= slot.held.size()) return;
				auto& out = slot.held[b];
				for (int c = 0; c < 3; ++c) {
					const float length = std::hypot(out[4 * c], out[4 * c + 1], out[4 * c + 2]);
					for (int r = 0; r < 3; ++r) out[4 * c + r] = slot.bind[b][static_cast<std::size_t>(3 * c + r)] * length;
				}
			};
			// Hand presets start from the bind pose's fingers: on the idle hand a fist came out deformed wherever the idle
			// grips something (seen: Nabooru, whose idle hands sit on her hips).
			int autoLeft = slot.applied.leftHand, autoRight = slot.applied.rightHand;
			AutoHands(slot.applied.sharedPose, autoLeft, autoRight);
			if (autoLeft == 0 && poseFist[0]) autoLeft = 2;
			if (autoRight == 0 && poseFist[1]) autoRight = 2;
			// Nabooru's Arms Folded on anyone else: fists (her open hands tucked under the arms came through the other
			// character's sleeves. the user: "Make her hands fists for that pose. it should solve it.")
			if (slot.bankBodyOk && slot.applied.bankPose > 0 && static_cast<std::size_t>(slot.applied.bankPose) <= bank.entries.size()) {
				const auto& e = bank.entries[static_cast<std::size_t>(slot.applied.bankPose) - 1];
				const auto& from = bank.sources[static_cast<std::size_t>(e.source)].pack;
				if (!e.face && e.command == "Act_FoldArm_Wait" && from.find("Nabooru") != std::string::npos && from != ownPack) {
					if (autoLeft == 0) autoLeft = 2;
					if (autoRight == 0) autoRight = 2;
				}
			}
			// Nabooru's own hands come out broken at Default: Relaxed unless a hand is chosen (the user 2026-11-27: "nabooru should
			// have her hands default to relaxed cuz her hands look buggy at the current default")
			if (ownPack.find("Nabooru") != std::string::npos) {
				if (autoLeft == 0) autoLeft = 1;
				if (autoRight == 0) autoRight = 1;
			}
			slot.effHand = { autoLeft, autoRight }, slot.bankHand = {};
			// The clenched fingers of Fist, Point and Peace are a fist from the game: Sheik's left hand in Arms Folded
			// (scratch/lod/fists.py: fingers turned 74 / 79 / 79 degrees from the bind, thumb 25 / 47 / 60 across them).
			// The rigs' finger bind poses agree within 6 degrees, so the joints are copied as they are, mirrored by name.
			const BankEntry* fist = nullptr;
			for (const auto& entry : bank.entries)
				if (!entry.face && entry.command == "Act_FoldArm_Wait" && bank.sources[static_cast<std::size_t>(entry.source)].pack == "Npc_Hylia_Sheik_Adult") { fist = &entry; break; }
			for (int side = 0; side < 2; ++side) {
				const int hand = side == 0 ? autoLeft : autoRight;
				if (hand <= 0) continue;
				const char tail = side == 0 ? 'L' : 'R';
				int copied = 0;
				for (std::size_t b = 0; b < count; ++b) {
					const auto& name = slot.boneTable[b].name;
					if (slot.boneTable[b].kind != kBoneBody || name.back() != tail || !name.starts_with("Finger_") || name.size() < 12) continue;
					toBind(b);
					const char finger = name[7];
					const bool straight = hand == 1 || hand == 5 || (hand == 3 && finger == 'B') || (hand == 4 && (finger == 'B' || finger == 'C'));
					if (!fist || straight || b >= slot.held.size()) continue;
					std::string from = name;
					from.back() = 'L';
					const auto p = fist->bones.find(from);
					if (p == fist->bones.end()) continue;
					auto& out = slot.held[b];
					bool sound = true;
					float turned[9]{};
					for (int c = 0; c < 3 && sound; ++c) {
						const float theirs = std::hypot(p->second[3 * c], p->second[3 * c + 1], p->second[3 * c + 2]);
						const float own = std::hypot(out[4 * c], out[4 * c + 1], out[4 * c + 2]);
						if (!(theirs > 1e-5F)) { sound = false; break; }
						for (int r = 0; r < 3; ++r) turned[3 * c + r] = p->second[3 * c + r] / theirs * own;
					}
					if (!sound) continue;
					for (int c = 0; c < 3; ++c)
						for (int r = 0; r < 3; ++r) out[4 * c + r] = turned[3 * c + r];
					++copied;
				}
				slot.bankHand[static_cast<std::size_t>(side)] = (hand >= 2 && hand <= 4) && copied >= 9;
			}
			// Model and action poses (keys "m-...") are written from the bind pose's arms, so they come out the same on every
			// character whatever its idle does with its arms.
			const std::string_view spKey = slot.applied.sharedPose > 0 && static_cast<std::size_t>(slot.applied.sharedPose) < std::size(kSharedPoses) ?
				kSharedPoses[slot.applied.sharedPose].key : std::string_view{};
			const bool modelPose = !spKey.empty() && FromBind(spKey);
			const bool legBind = spKey == "m-sit" || spKey == "m-sit-relaxed" || spKey == "m-lay-side";
			if (modelPose || g_armBind.load(std::memory_order_relaxed))
				for (std::size_t b = 0; b < count; ++b) {
					const auto& name = slot.boneTable[b].name;
					if (name.starts_with("Arm_1_") || name.starts_with("Arm_2_") || name == "Wrist_L" || name == "Wrist_R") toBind(b);
					if (legBind && (name.starts_with("Leg_1_") || name.starts_with("Leg_2_") || name == "Ankle_L" || name == "Ankle_R")) toBind(b);
					// The angles were found on adult Zelda, whose bind pose is a T-pose. Link's is not (measured in the lab,
					// scratch/lod/bindprobe.py: his collar bone is turned 10 degrees and his upper arm 35 more), so the same
					// angles put his arms behind his back. The upper arm therefore starts from Zelda's bind frame as seen from
					// the rig's own collar bone: inverse(own collar bind) x Zelda's collar bind (game data, her Clavicle_L / _R
					// records; her Arm_1 bind is the identity). On Zelda and every T-pose rig this changes nothing.
					if (!name.starts_with("Arm_1_")) continue;
					const int parent = slot.boneTable[b].parent;
					if (parent < 0 || static_cast<std::size_t>(parent) >= slot.bind.size() || b >= slot.held.size() ||
						!slot.boneTable[static_cast<std::size_t>(parent)].name.starts_with("Clavicle_")) continue;
					static constexpr float kZeldaCollar[2][9]{ { 0, 0, 1, 0, 1, 0, -1, 0, 0 }, { 0, 0, 1, 0, -1, 0, 1, 0, 0 } };
					const auto& own = slot.bind[static_cast<std::size_t>(parent)];
					const auto& ref = kZeldaCollar[name.ends_with("_R") ? 1 : 0];
					auto& out = slot.held[b];
					for (int c = 0; c < 3; ++c) {
						const float length = std::hypot(out[4 * c], out[4 * c + 1], out[4 * c + 2]);
						float column[3]{};
						for (int r = 0; r < 3; ++r)
							for (int k = 0; k < 3; ++k) column[r] += own[static_cast<std::size_t>(3 * r + k)] * ref[3 * c + k];
						for (int r = 0; r < 3; ++r) out[4 * c + r] = column[r] * length;
					}
				}
		}

		// ---- Hand targets (2026-11-28) ----
		// A shared pose is one set of joint angles. On characters with other arm lengths and body widths the same angles put the
		// hands elsewhere (Nabooru's hands in her hips, Mido's hovering off them). So where a hand TOUCHES the body in a pose, the
		// place it touches is kept instead: measured on adult Zelda (the rig the angles were found on) as an offset from the
		// nearest body landmark in units of her own body, and on every other character a two-joint solve of shoulder and elbow
		// brings the wrist to the same spot of THAT body. The bend's plane stays as the angles have it.
		struct Frame3 { std::array<float, 9> r{}; std::array<float, 3> p{}; };  // r: three columns
		Frame3 FrameOf(const JointMatrix& m)
		{
			return { { m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10] }, { m[12], m[13], m[14] } };
		}
		std::array<float, 9> Mul3(const std::array<float, 9>& a, const std::array<float, 9>& b)
		{
			std::array<float, 9> o{};
			for (int c = 0; c < 3; ++c)
				for (int i = 0; i < 3; ++i)
					for (int k = 0; k < 3; ++k) o[3 * c + i] += a[3 * k + i] * b[3 * c + k];
			return o;
		}
		std::array<float, 3> Mul3v(const std::array<float, 9>& a, const std::array<float, 3>& v)
		{
			return { a[0] * v[0] + a[3] * v[1] + a[6] * v[2], a[1] * v[0] + a[4] * v[1] + a[7] * v[2], a[2] * v[0] + a[5] * v[1] + a[8] * v[2] };
		}
		std::optional<std::array<float, 9>> Inv3(const std::array<float, 9>& m)
		{
			// m[3c+i] = row i, column c
			const auto e = [&](int i, int c) { return m[static_cast<std::size_t>(3 * c + i)]; };
			const float det = e(0, 0) * (e(1, 1) * e(2, 2) - e(1, 2) * e(2, 1)) - e(0, 1) * (e(1, 0) * e(2, 2) - e(1, 2) * e(2, 0)) +
				e(0, 2) * (e(1, 0) * e(2, 1) - e(1, 1) * e(2, 0));
			if (!(std::abs(det) > 1e-12F)) return std::nullopt;
			std::array<float, 9> o{};
			const auto set = [&](int i, int c, float v) { o[static_cast<std::size_t>(3 * c + i)] = v / det; };
			set(0, 0, e(1, 1) * e(2, 2) - e(1, 2) * e(2, 1)); set(0, 1, e(0, 2) * e(2, 1) - e(0, 1) * e(2, 2)); set(0, 2, e(0, 1) * e(1, 2) - e(0, 2) * e(1, 1));
			set(1, 0, e(1, 2) * e(2, 0) - e(1, 0) * e(2, 2)); set(1, 1, e(0, 0) * e(2, 2) - e(0, 2) * e(2, 0)); set(1, 2, e(0, 2) * e(1, 0) - e(0, 0) * e(1, 2));
			set(2, 0, e(1, 0) * e(2, 1) - e(1, 1) * e(2, 0)); set(2, 1, e(0, 1) * e(2, 0) - e(0, 0) * e(2, 1)); set(2, 2, e(0, 0) * e(1, 1) - e(0, 1) * e(1, 0));
			return o;
		}
		using V3 = std::array<float, 3>;
		V3 Sub(const V3& a, const V3& b) { return { a[0] - b[0], a[1] - b[1], a[2] - b[2] }; }
		float Dot(const V3& a, const V3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
		V3 Cross(const V3& a, const V3& b) { return { a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] }; }
		float Len(const V3& a) { return std::sqrt(Dot(a, a)); }
		V3 Scale(const V3& a, float s) { return { a[0] * s, a[1] * s, a[2] * s }; }
		V3 Add(const V3& a, const V3& b) { return { a[0] + b[0], a[1] + b[1], a[2] + b[2] }; }
		std::array<float, 9> AxisAngle(V3 axis, float angle)
		{
			const float l = Len(axis);
			if (!(l > 1e-9F)) return { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
			axis = Scale(axis, 1.0F / l);
			const float c = std::cos(angle), s = std::sin(angle), t = 1 - c;
			const float x = axis[0], y = axis[1], z = axis[2];
			// columns
			return { t * x * x + c, t * x * y + s * z, t * x * z - s * y,
				t * x * y - s * z, t * y * y + c, t * y * z + s * x,
				t * x * z + s * y, t * y * z - s * x, t * z * z + c };
		}
		// Body landmarks, by their place in kSceneJoints. (A hand's own shoulder and elbow are never its landmark.)
		enum HandLandmark : int { kLmWaist, kLmChest, kLmNeck, kLmHead, kLmShoulderL, kLmElbowL, kLmShoulderR, kLmElbowR, kLmHipL, kLmHipR, kLmCount };
		constexpr int kLandmarkJoint[kLmCount]{ 0, 2, 3, 4, 5, 6, 8, 9, 11, 14 };
		constexpr const char* kLandmarkName[kLmCount]{ "waist", "chest", "neck", "head", "shoulderL", "elbowL", "shoulderR", "elbowR", "hipL", "hipR" };
		struct HandTarget { std::string_view pose; int hand; int landmark; V3 offset; };  // hand 0 = left, 1 = right; offset: left / up / forward in body units
		// MEASURED on adult Zelda in the lab (hk handlog, Castle Town 2026-11-28; her shoulder width 0.298, torso 0.339 model
		// units): the hands that touch her body in each pose. Hanging and raised arms (no contact) keep the angles alone.
		constexpr HandTarget kHandTargets[]{
			{ "m-stand", 0, kLmHipL, { -0.035F, 0.042F, 0.514F } }, { "m-stand", 1, kLmHipR, { -0.036F, 0.090F, 0.561F } },
			{ "m-hip-left", 0, kLmHipL, { 0.359F, 0.147F, 0.167F } },
			{ "m-hip-right", 1, kLmHipR, { -0.363F, 0.151F, 0.197F } },
			{ "m-hips", 0, kLmHipL, { 0.396F, 0.169F, 0.170F } }, { "m-hips", 1, kLmHipR, { -0.400F, 0.174F, 0.202F } },
			{ "m-lean", 0, kLmHipL, { 0.269F, 0.099F, 0.170F } },
			{ "m-behind-head", 0, kLmHead, { 0.661F, -0.092F, 0.001F } },
			{ "m-hair", 0, kLmHead, { 0.661F, -0.092F, 0.001F } }, { "m-hair", 1, kLmHead, { -0.666F, -0.085F, -0.021F } },
			{ "m-head-hip", 0, kLmHead, { 0.661F, -0.092F, 0.001F } }, { "m-head-hip", 1, kLmHipR, { -0.400F, 0.174F, 0.202F } },
			{ "m-chest", 1, kLmChest, { -0.526F, 0.212F, 0.228F } },
			{ "m-think", 1, kLmNeck, { -0.301F, -0.214F, 0.367F } },
			{ "m-chin", 0, kLmHead, { -0.05F, -0.58F, 0.56F } },
			{ "m-chin", 1, kLmElbowL, { -0.14F, -0.08F, 0.08F } },
			{ "m-sit", 0, kLmHipL, { 0.08F, 0.08F, 0.72F } },
			{ "m-sit", 1, kLmHipR, { -0.08F, 0.08F, 0.72F } },
			{ "m-sit-relaxed", 0, kLmHipL, { 0.08F, 0.06F, 0.68F } },
			{ "m-shoulder-look", 1, kLmHipR, { -0.563F, 0.192F, 0.370F } },
			{ "m-cheer", 0, kLmHipL, { 0.352F, 0.142F, 0.167F } },
		};
		std::atomic<int> g_handTargets{ 1 };  // hk handtargets 0 = off (the angles alone, as before)
		std::atomic<int> g_handLog{ 0 };      // hk handlog: the next joint update of each character logs where its hands are

		struct BodyFrame { V3 left{}, up{}, fwd{}; float width = 0, torso = 0; bool ok = false; };
		BodyFrame MakeBodyFrame(const std::array<V3, kLmCount>& lm)
		{
			BodyFrame f;
			V3 up = Sub(lm[kLmNeck], lm[kLmWaist]);
			f.torso = Len(up);
			V3 left = Sub(lm[kLmShoulderL], lm[kLmShoulderR]);
			f.width = Len(left);
			if (!(f.torso > 1e-5F) || !(f.width > 1e-5F)) return f;
			up = Scale(up, 1.0F / f.torso);
			left = Sub(left, Scale(up, Dot(left, up)));
			const float ll = Len(left);
			if (!(ll > 1e-5F)) return f;
			f.left = Scale(left, 1.0F / ll), f.up = up, f.fwd = Cross(f.left, f.up), f.ok = true;
			return f;
		}

		SceneJointEdit EffectiveJointEdit(const SceneRequest& slot, std::size_t index)
		{
			auto edit = slot.applied.joints[index];
			if (index < kSceneJoints.size() && ((slot.sharedPoseMask >> slot.applied.sharedPose) & 1)) {
				const auto& rotation = kSharedPoses[slot.applied.sharedPose].rotation[index];
				// (a skirt hanging from Spine_1: the shared pose's lower-spine turn goes to the upper spine, as in BuildHeld)
				const bool fold = slot.skirt && slot.skirtSpine && g_skirtLegs.load(std::memory_order_relaxed);
				if (!(fold && std::string_view(kSceneJoints[index].bone) == "Spine_1"))
					for (int axis = 0; axis < 3; ++axis) edit.rotation[axis] += rotation[axis];
				if (fold && std::string_view(kSceneJoints[index].bone) == "Spine_2" && index > 0 && std::string_view(kSceneJoints[index - 1].bone) == "Spine_1")
					for (int axis = 0; axis < 3; ++axis) edit.rotation[axis] += kSharedPoses[slot.applied.sharedPose].rotation[index - 1][axis];
			}
			return edit;
		}

		void RotateJointMatrix(JointMatrix& matrix, int axis, float degrees)
		{
			if (degrees == 0) return;
			const float c = static_cast<float>(std::cos(degrees * kDeg));
			const float s = static_cast<float>(std::sin(degrees * kDeg));
			const int u = 4 * ((axis + 1) % 3), v = 4 * ((axis + 2) % 3);
			for (int row = 0; row < 3; ++row) {
				const float a = matrix[u + row], b = matrix[v + row];
				matrix[u + row] = a * c + b * s;
				matrix[v + row] = b * c - a * s;
			}
		}

		std::atomic<unsigned> g_holdMiss{ 0 };  // joint updates that could not take the scene lock
		// What the last joint update wrote for each skeleton. When an update cannot take the scene lock (measured: about once
		// in 10 s with time running, while the scene is being updated) the same values are written again, so the frame does
		// not show the game's own animation (that was the pose "trying to go back to idle" for one frame).
		struct LastWrite { GuestAddress address{}; std::uint32_t flags{}; JointMatrix matrix{}; };
		// (worldRoot: the whole-body rotation written straight to a root joint's WORLD matrix, when the root is below `first`
		// and so never solved; -1 = none. Only its three turned columns are written again, the place stays the game's.)
		struct LastWrites { GuestAddress skeleton{}, local{}; std::uint32_t first{}, last{}; ULONGLONG tick{}; std::vector<LastWrite> joints; int worldRootIdx = -1; JointMatrix worldRoot{}; };
		std::mutex g_lastWriteLock;
		std::array<LastWrites, 2 * kMaxSceneActors> g_lastWrites;
		// The game has several joint solvers; which one runs depends on the model (a spawned Link uses another than the townsfolk).
		// All of them take the skeleton in x0; `first`..`last` is the range of joints the call solves.
		std::array<std::atomic<int>, 5> g_solverSeen{};
		struct ShieldStrapEntry { GuestAddress skeleton{}; std::uint32_t bone{}; std::uint32_t parent{}; ULONGLONG tick{}; };
		std::mutex g_shieldStrapLock;
		std::array<ShieldStrapEntry, 16> g_shieldStraps{};
		void RegisterShieldStrap(GuestAddress skeleton, std::uint32_t bone, std::uint32_t parent)
		{
			std::scoped_lock lock(g_shieldStrapLock);
			ShieldStrapEntry* dst = &g_shieldStraps[0];
			const auto now = GetTickCount64();
			for (auto& e : g_shieldStraps) {
				if (e.skeleton == skeleton && e.bone == bone) { e.parent = parent, e.tick = now; return; }
				if (e.tick < dst->tick) dst = &e;
			}
			*dst = { skeleton, bone, parent, now };
		}
		void ApplyShieldStrapForSkeleton(GuestAddress skeleton, int solver)
		{
			const int mode = g_strapFix.load(std::memory_order_relaxed);
			if (!mode || !skeleton) return;
			std::uint32_t bone = 0, parent = 0;
			bool found = false;
			{
				std::scoped_lock lock(g_shieldStrapLock);
				const auto now = GetTickCount64();
				for (const auto& e : g_shieldStraps)
					if (e.skeleton == skeleton && now - e.tick < 2000) { bone = e.bone, parent = e.parent, found = true; break; }
			}
			if (!found) return;
			const auto local = Rd<GuestAddress>(skeleton + 24);
			const auto world = Rd<GuestAddress>(skeleton + 32);
			if (!local || !world) return;
			const auto pw = Rd<JointMatrix>(world + 64ULL * parent);
			JointMatrix w{};
			if (mode == 2) {
				w[12] = pw[12], w[13] = pw[13], w[14] = pw[14], w[15] = 1.0F;
			} else {
				const auto l = Rd<JointMatrix>(local + kLocalJointStride * bone + kLocalJointMatrix);
				for (int c = 0; c < 3; ++c)
					for (int r = 0; r < 3; ++r)
						w[4 * c + r] = pw[r] * l[4 * c] + pw[4 + r] * l[4 * c + 1] + pw[8 + r] * l[4 * c + 2];
				for (int r = 0; r < 3; ++r)
					w[12 + r] = pw[r] * l[12] + pw[4 + r] * l[13] + pw[8 + r] * l[14] + pw[12 + r];
				w[15] = 1.0F;
			}
			if (std::ranges::all_of(w, [](float v) { return std::isfinite(v); })) {
				static std::atomic<int> solverLogs{ 0 };
				if (solverLogs.fetch_add(1, std::memory_order_relaxed) < 5) {
					const auto old = Rd<JointMatrix>(world + 64ULL * bone);
					log::Info("Longshot: shield strap solved in joint solver {} (mode {}): world was {:.2f} {:.2f} {:.2f}, wrote {:.2f} {:.2f} {:.2f}, parent {:.2f} {:.2f} {:.2f}",
						solver, mode, old[12], old[13], old[14], w[12], w[13], w[14], pw[12], pw[13], pw[14]);
				}
				Wr(world + 64ULL * bone, w);
			}
		}
		void SolveSceneJoints(void* context, GuestFunction original, std::uint32_t first, std::uint32_t last, int solver)
		{
			const bool jointEdits = g_sceneJointEdits.load(std::memory_order_relaxed);
			if (!jointEdits) {
				original(context);
				ApplyShieldStrapForSkeleton(static_cast<const GuestAddress*>(context)[0], solver);
				return;
			}
			const auto* args = static_cast<const GuestAddress*>(context);
			const auto skeleton = args[0];
			if (!TryAcquireSRWLockShared(&g_sceneLock)) {
				g_holdMiss.fetch_add(1, std::memory_order_relaxed);
				thread_local std::vector<LastWrite> again, before;
				again.clear(), before.clear();
				int rootIdx = -1;
				JointMatrix rootTurned{};
				{
					std::scoped_lock hold(g_lastWriteLock);
					for (const auto& entry : g_lastWrites)
						if (entry.skeleton == skeleton && skeleton && entry.local == Rd<GuestAddress>(skeleton + 24) &&
							entry.first == first && entry.last == last &&
							GetTickCount64() - entry.tick < 500) { again = entry.joints, rootIdx = entry.worldRootIdx, rootTurned = entry.worldRoot; break; }
				}
				for (const auto& joint : again) {
					before.push_back({ joint.address, Rd<std::uint32_t>(joint.address), Rd<JointMatrix>(joint.address + kLocalJointMatrix) });
					Wr(joint.address, joint.flags);
					Wr(joint.address + kLocalJointMatrix, joint.matrix);
				}
				// the whole-body rotation on a world root (see the solve below): the last turned columns again, the place as it is now
				GuestAddress rootAt = 0;
				JointMatrix rootBefore{};
				if (rootIdx >= 0 && static_cast<std::uint32_t>(rootIdx) < first)
					if (const auto world = Rd<GuestAddress>(skeleton + 32)) {
						rootAt = world + 64ULL * static_cast<std::uint32_t>(rootIdx);
						rootBefore = Rd<JointMatrix>(rootAt);
						auto turned = rootBefore;
						for (int c = 0; c < 3; ++c)
							for (int r = 0; r < 3; ++r) turned[static_cast<std::size_t>(4 * c + r)] = rootTurned[static_cast<std::size_t>(4 * c + r)];
						Wr(rootAt, turned);
					}
				original(context);
				if (rootAt && g_rootRestore.load(std::memory_order_relaxed)) Wr(rootAt, rootBefore);
				for (const auto& joint : before) {
					Wr(joint.address, joint.flags);
					Wr(joint.address + kLocalJointMatrix, joint.matrix);
				}
				ApplyShieldStrapForSkeleton(skeleton, solver);
				return;
			}
			const auto slot = std::ranges::find(g_sceneRequests, skeleton, &SceneRequest::skeleton);
			if (!skeleton || slot == g_sceneRequests.end()) {
				ReleaseSRWLockShared(&g_sceneLock);
				original(context);
				ApplyShieldStrapForSkeleton(skeleton, solver);
				return;
			}
			auto edits = slot->applied.joints;
			if (slot->applied.sharedPose)
				for (std::size_t i = 0; i < edits.size(); ++i) edits[i] = EffectiveJointEdit(*slot, i);
			// a standing shopkeeper's arms hang (the model poses place the arms themselves)
			if (slot->shopStand && !(slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) &&
				FromBind(kSharedPoses[slot->applied.sharedPose].key)))
				for (const std::size_t arm : { std::size_t{ 5 }, std::size_t{ 8 } }) edits[arm].rotation[1] -= 72.0F, edits[arm + 1].rotation[2] += 8.0F;
			// a character in a wide skirt or apron: Relaxed Stand's clasped hands sank into it (the user: Malon's "arms going
			// through clothing"). Shoulders -12 on Y bring them forward onto it, still together (seen in the lab). AUTHORED.
			if (slot->skirt && slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) &&
				kSharedPoses[slot->applied.sharedPose].key == "m-stand")
				for (const std::size_t arm : { std::size_t{ 5 }, std::size_t{ 8 } }) edits[arm].rotation[1] -= 12.0F;
			// Nabooru is broader than Zelda or the bomb girl, whose poses these are: borrowed poses put her arms and hands into
			// her body and clothes (the user 2026-11-27). Her upper arms are raised away from the body (Arm_1 Y + = up). Her own
			// poses (Default, Arms Folded) are left alone. ESTIMATE: 12 degrees, not measured on her mesh.
			if (const auto& pack = SceneAssets()[slot->applied.asset].pack;
				pack.find("Nabooru") != std::string::npos && (slot->applied.sharedPose > 0 || slot->applied.bankPose > 0) &&
				!(slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) &&
					(kSharedPoses[slot->applied.sharedPose].key == "t-pose" || kSharedPoses[slot->applied.sharedPose].key == "a-pose")) &&
				g_nabooruArms.load(std::memory_order_relaxed) != 0.0F &&
				// (not for Relaxed Stand, Hand to Shoulder, Thinker: raised, her clasped hands sank into the sash and the hand
				// stopped at her own side instead of the shoulder / chin; without it all three sit right. Lab 2026-11-27, the user:
				// "nabooru relaxed arm poses still broken, hand to shoulder and thinker also broken")
				!(slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) &&
					(kSharedPoses[slot->applied.sharedPose].key == "m-stand" || kSharedPoses[slot->applied.sharedPose].key == "m-chest" ||
						kSharedPoses[slot->applied.sharedPose].key == "m-think")))
				for (const std::size_t arm : { std::size_t{ 5 }, std::size_t{ 8 } }) edits[arm].rotation[1] += g_nabooruArms.load(std::memory_order_relaxed);
			// her Relaxed Stand put her hands into her sides (the user 2026-11-27 / 11-29): lift upper arms outward (Y), swing forward (Z), and unfold elbows slightly
			if (const auto& pack = SceneAssets()[slot->applied.asset].pack;
				pack.find("Nabooru") != std::string::npos && slot->applied.sharedPose > 0 &&
				static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) && kSharedPoses[slot->applied.sharedPose].key == "m-stand")
				for (const std::size_t arm : { std::size_t{ 5 }, std::size_t{ 8 } }) {
					edits[arm].rotation[1] += g_nabooruStandY.load(std::memory_order_relaxed);
					edits[arm].rotation[2] += g_nabooruStand.load(std::memory_order_relaxed);
					edits[arm + 1].rotation[2] += g_nabooruStandElbow.load(std::memory_order_relaxed);
				}
			// her Thinker hand stopped at her collarbone (taller than Zelda): the right upper arm swings 20 degrees further forward,
			// which brings the hand to her chin (lab 2026-11-27, `nth3.jpg`; ESTIMATE picked by eye from 0 / 10 / 20)
			if (const auto& pack = SceneAssets()[slot->applied.asset].pack;
				pack.find("Nabooru") != std::string::npos && slot->applied.sharedPose > 0 &&
				static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) && kSharedPoses[slot->applied.sharedPose].key == "m-think")
				edits[8].rotation[2] += 20.0F;
			const auto indices = slot->jointIndices;
			const auto faceIndices = slot->faceIndices;
			const auto fingerSubIndices = slot->fingerSubIndices;
			const auto eyeIndices = slot->eyeIndices;
			// the eyeballs' straight-ahead turn (the skeleton's bind pose): Look at Camera turns the eyes from there, not from
			// the idle's (the keeper's idle eyes rest looking up: with the camera at her eye height she looked over it)
			std::array<std::optional<std::array<float, 9>>, 2> eyeBind{};
			for (std::size_t e = 0; e < 2; ++e)
				if (const int b = eyeIndices[e]; b >= 0 && static_cast<std::size_t>(b) < slot->bind.size() && g_lookEyes.load(std::memory_order_relaxed))
					eyeBind[e] = slot->bind[static_cast<std::size_t>(b)];
			const int expression = slot->sharedFaceCompatible ? slot->applied.sharedExpression : 0;
			auto faceSlider = slot->applied.faceSlider;
			for (auto& v : faceSlider) v = std::isfinite(v) ? std::clamp(v, -1.0F, 1.0F) : 0.0F;
			faceSlider[4] = std::max(faceSlider[4], 0.0F);
			const bool sliders = slot->sharedFaceCompatible && std::ranges::any_of(faceSlider, [](float v) { return std::abs(v) > 0.001F; });
			const bool maskedMouth = slot->maskedMouth;
			const int lookAtCamera = std::clamp(slot->applied.lookAtCamera, 0, 3);
			// Look at Camera with the eyes overrides the Eyes Left / Right and Up / Down sliders (the user 2026-11-29: "look at camera
			// should override the custom face eye movements we made"); they come back when the look is off or head only.
			const bool eyesLook = lookAtCamera == 2 || lookAtCamera == 3;
			const float aimYaw = !eyesLook && std::isfinite(slot->applied.eyeAim[0]) ? std::clamp(slot->applied.eyeAim[0], -45.0F, 45.0F) : 0.0F;
			const float aimPitch = !eyesLook && std::isfinite(slot->applied.eyeAim[1]) ? std::clamp(slot->applied.eyeAim[1], -20.0F, 20.0F) : 0.0F;
			int leftHand = std::clamp(slot->applied.leftHand, 0, 5);
			int rightHand = std::clamp(slot->applied.rightHand, 0, 5);
			const auto fingerCurl = slot->applied.fingerCurl;
			const bool idleAnim = slot->applied.idleAnim;
			const int poseTag = slot->applied.pose;
			const int liveFace = std::clamp(slot->applied.liveFace, 0, kCommonFaceCount);
			const int exprTag = slot->applied.expression + 1000 * liveFace;
			AutoHands(slot->applied.sharedPose, leftHand, rightHand);
			const auto actorPos = slot->position.value_or(slot->applied.position);
			const float actorYaw = slot->applied.yaw;
			const auto local = Rd<GuestAddress>(skeleton + 24);
			const auto slotIndex = static_cast<std::size_t>(slot - g_sceneRequests.begin());
			if (!g_solverSeen[static_cast<std::size_t>(solver)].exchange(1))
				log::Info("Longshot: scene character {} is solved by joint solver {} (joints {}..{})", slotIndex, solver, first, last);
			PoseWatch* watch = g_poseWatch.load(std::memory_order_relaxed) ? &g_poseWatchStats[slotIndex] : nullptr;
			// Hold: while Idle is Off, or any pose / face / joint edit is chosen, the pose under the edits is a still one:
			// a snapshot of the character's idle (taken with the eyelids at rest), with the chosen bank pose / face laid in.
			// The game's animation keeps running underneath (its values are put back after the update) but is never shown.
			// The game updates joints 1..count (never 0), so nothing here may depend on the range starting at 0.
			thread_local std::vector<JointMatrix> holdLocal;
			thread_local std::vector<std::uint8_t> kinds;
			holdLocal.clear();
			const auto boneCount = static_cast<std::uint32_t>(slot->boneTable.size());
			kinds.resize(boneCount);
			for (std::uint32_t b = 0; b < boneCount; ++b) kinds[b] = slot->boneTable[b].kind;
			if (g_lookChest.load(std::memory_order_relaxed) > 1) {  // (debug: hk lookchest 2)
				static ULONGLONG lastHoldLog = 0;
				if (GetTickCount64() - lastHoldLog > 2000)
					lastHoldLog = GetTickCount64(), log::Info("hookshot: hold check: enabled {} wants {} local {} bones {} joints {}..{} snap {} held {} bank face {} live face {} idle {}",
						g_holdEnabled.load(), WantsHold(slot->applied), local != 0, boneCount, first, last, slot->snap.size(), slot->held.size(), slot->applied.bankFace, slot->applied.liveFace, slot->applied.idleAnim);
			}
			if (!g_holdEnabled.load(std::memory_order_relaxed) || !WantsHold(slot->applied) || !local || !boneCount) {
				slot->snap.clear(), slot->held.clear(), slot->prevLocal.clear(), slot->holdShow = false;
				slot->snapCalls = slot->lidStable = 0;
				// the hold has ended: the next one takes the default stance the character has then, not the first one ever
				// seen (restBody), and does not wait for a clip that was left long ago (the default FACE, restFace, is kept:
				// borrowed faces are laid on it and it does not change with the stance)
				slot->restBody.clear(), slot->bodyKeep.clear();
				slot->afterPose = slot->afterExpr = false;
			} else if (first < last && last <= boneCount) {
				if (slot->clipPoseTag != poseTag || slot->clipExprTag != exprTag) {  // only without a bank entry: a game clip plays
					// only a live face changed: the old still pose stays on screen and its body is kept; the face is taken anew
					// (also when the last face's snapshot is still pending: its kept body stays. Before, a second face chosen
					// before the first was taken, or while frozen windows ran out, dropped the body and showed the game's idle
					// until a snapshot came: the user, the Bombchu keeper: "she kept breaking out of her expressions and resetting
					// to her idle stance")
					const bool pendingBody = slot->snap.empty() && slot->bodyKeep.size() == boneCount;
					const bool faceOnly = slot->clipPoseTag == poseTag && (slot->snap.size() == boneCount || pendingBody) && !slot->held.empty() &&
						(exprTag >= 1000 || slot->clipExprTag >= 1000);
					slot->afterExpr = slot->clipExprTag > 0;
					// (only when the clip pose itself was left: a face change under the same clip pose is no way back from a pose)
					slot->afterPose = slot->clipPoseTag > 0 && slot->clipPoseTag != poseTag;
					slot->clipPoseTag = poseTag, slot->clipExprTag = exprTag;
					slot->liveSince = GetTickCount64(), slot->liveMissing = 0;
					if (faceOnly) { if (!pendingBody) slot->bodyKeep = std::move(slot->snap); }
					// a new clip: the body is taken anew, but the old still pose stays on screen until it is (holdShow)
					else slot->bodyKeep.clear(), slot->holdShow = !slot->held.empty();
					slot->snap.clear(), slot->prevLocal.clear();
					slot->snapCalls = slot->lidStable = 0;
					slot->linkBest.clear(), slot->linkBestMoved = -1;
				}
				if (slot->snap.empty()) {
					std::vector<JointMatrix> now(boneCount);
					for (std::uint32_t b = 0; b < boneCount; ++b) now[b] = Rd<JointMatrix>(local + kLocalJointStride * b + kLocalJointMatrix);
					bool still = slot->prevLocal.size() == boneCount, lids = false;
					for (std::uint32_t b = 0; b < boneCount; ++b) {
						if (!slot->boneTable[b].lid) continue;
						lids = true;
						for (int k = 0; still && k < 16; ++k) still = std::abs(now[b][k] - slot->prevLocal[b][k]) < 5e-4F;
					}
					slot->lidStable = still ? slot->lidStable + 1 : 0;
					slot->prevLocal = std::move(now);
					++slot->snapCalls;
					// (the player model arrives in the air and lands: a snapshot after 8 updates held Link floating with his
					// legs mid-stride. It waits g_playerSnapCalls updates instead. ESTIMATE of how long the landing takes.)
					const int need = slot->playerModel && !slot->landed ? std::max(8, g_playerSnapCalls.load(std::memory_order_relaxed)) : poseTag || exprTag ? 30 : 8;  // a game clip needs about half a second to arrive
					// a face asked of the animation graph is steady 0.8 s after the command (measured: scratch/lod/ownface.py)
					// (so is the way back from one: with time running, a default taken 8 updates after an own expression still
					// had its wide eyes and open mouth in it, and every borrowed face was laid on that. Seen: Zelda's Happy.)
					const bool hasRestBody = poseTag == 0 && slot->restBody.size() == boneCount;
					const bool waited = exprTag < 1000 && slot->bodyKeep.empty() && !slot->afterExpr && (!slot->afterPose || hasRestBody) ? true :
						// (a blink asked of the animation runs before the face: the wait starts when it ends. Seen: the Bombchu
						// keeper's faces taken 0.2 s after her blink, one eye shut.)
						GetTickCount64() >= std::max({ slot->liveSince, slot->blinkAskUntil, slot->faceResetUntil }) + 900;
					if (g_lookChest.load(std::memory_order_relaxed) > 1) {  // (debug: hk lookchest 2)
						static ULONGLONG lastSnapLog = 0;
						if (GetTickCount64() - lastSnapLog > 1000)
							lastSnapLog = GetTickCount64(), log::Info("hookshot: waiting for a snapshot: calls {} need {} lids stable {} waited {} expr {} pose {}", slot->snapCalls, need, slot->lidStable, waited, exprTag, poseTag);
					}
					// Link's own faces (Face_Talk_Sad / Think) are one-shots: they peak 1.03-1.16 s after the command and go back to
					// his default face (measured: ownface.py --survey on Player_Adult, 2026-11-26), and the moment varies from run to
					// run (Face_Talk_Angry taken at 1.1 s moved 1.64 in one run and 0.03 in the next). Waiting for his lids to settle
					// took the default and borrowed another character's face. His live face is the moment it moved most between 0.6
					// and 1.8 s after the ask (the face joints, not the lids: the same measure as below).
					const bool linkPeak = slot->playerModel && slot->landed && liveFace > 0;  // (exprTag is expression + 1000 x live face)
					const ULONGLONG linkAsked = std::max({ slot->liveSince, slot->blinkAskUntil, slot->faceResetUntil });
					const int linkWhich = std::clamp(liveFace - 1, 0, kCommonFaceCount - 1);
					const int winFrom = g_linkWinFrom[static_cast<std::size_t>(linkWhich)].load() > 0 ? g_linkWinFrom[static_cast<std::size_t>(linkWhich)].load() : 600;
					const int winTo = g_linkWinTo[static_cast<std::size_t>(linkWhich)].load() > 0 ? g_linkWinTo[static_cast<std::size_t>(linkWhich)].load() : 1800;
					if (linkPeak && slot->restFace.size() == boneCount && GetTickCount64() >= linkAsked + static_cast<ULONGLONG>(winFrom) &&
						GetTickCount64() <= linkAsked + static_cast<ULONGLONG>(winTo)) {
						float moved = 0;
						for (std::uint32_t b = 0; b < boneCount; ++b)
							if (slot->boneTable[b].kind == kBoneFace && !slot->boneTable[b].lid)
								for (std::size_t k = 0; k < 16; ++k) { const float d = slot->prevLocal[b][k] - slot->restFace[b][k]; moved += d * d; }
						if (g_linkWinLog.load(std::memory_order_relaxed)) log::Info("hookshot: link face {} at {} ms: moved {:.3f}", liveFace, GetTickCount64() - linkAsked, moved);
						if (moved > slot->linkBestMoved) slot->linkBestMoved = moved, slot->linkBest = slot->prevLocal;
					}
					const bool isMonster = slot->applied.asset >= 0 && static_cast<std::size_t>(slot->applied.asset) < SceneAssets().size() &&
						SceneAssets()[static_cast<std::size_t>(slot->applied.asset)].category == SceneCategory::Monster;
					const bool monsterSnapReady = isMonster && poseTag == 0 && exprTag == 0 && slot->snapCalls >= 1;
					const bool linkReady = linkPeak && slot->snapCalls >= 2 &&
						GetTickCount64() >= linkAsked + static_cast<ULONGLONG>(slot->restFace.size() == boneCount ? winTo : 1100);
					if (monsterSnapReady || linkReady || (!linkPeak && waited && ((slot->snapCalls >= need && (!lids || slot->lidStable >= 12)) || slot->snapCalls >= need + 90))) {
						slot->snap = linkReady && slot->linkBest.size() == boneCount ? slot->linkBest : slot->prevLocal;
						slot->linkBest.clear(), slot->linkBestMoved = -1;
						slot->landed = true;  // (later snapshots, for a face or a clip, wait like any character's: a frozen window is too short for 150 updates)
						if (slot->bodyKeep.size() == boneCount)
							for (std::uint32_t b = 0; b < boneCount; ++b)
								if (slot->boneTable[b].kind != kBoneFace) slot->snap[b] = slot->bodyKeep[b];
						slot->bodyKeep.clear();
						slot->held.clear(), slot->holdShow = false;
						if (poseTag == 0) {
							// Keep the initial Default stand body so returning from a clip (e.g. Malon Starting Signal)
							// never freezes mid-transition with an arm still raised.
							if (slot->restBody.size() == boneCount) {
								for (std::uint32_t b = 0; b < boneCount; ++b)
									if (slot->boneTable[b].kind != kBoneFace) slot->snap[b] = slot->restBody[b];
							} else if (!slot->afterPose) {
								slot->restBody = slot->snap;
							}
						}
						slot->afterPose = false;  // the snapshot it waited for is taken
						if (exprTag == 0) {
							// the default face is the first one taken; later defaults keep it (the body is taken anew)
							if (slot->restFace.size() == boneCount) {
								for (std::uint32_t b = 0; b < boneCount; ++b)
									if (slot->boneTable[b].kind == kBoneFace) slot->snap[b] = slot->restFace[b];
							} else slot->restFace = slot->snap;
						}
						else if (liveFace && slot->restFace.size() == boneCount) {
							// the same measure and line as ownface.py (ESTIMATE of a line: noise is about 0.05, the weakest real face seen 2.0)
							float moved = 0;
							for (std::uint32_t b = 0; b < boneCount; ++b)
								if (slot->boneTable[b].kind == kBoneFace && !slot->boneTable[b].lid)  // (not the lids: a blink is not a face)
									for (std::size_t k = 0; k < 16; ++k) { const float d = slot->snap[b][k] - slot->restFace[b][k]; moved += d * d; }
							// (Link's own faces are small: Thinking 0.40 and Happy 0.52 at their peaks, against noise of about 0.05. His
							// line is 0.15 so his own face is kept rather than another character's. ESTIMATE of a line.)
							const char* faceName = slot->playerModel ? FaceCommandFor("Player_", liveFace - 1) : kCommonFaces[liveFace - 1].second;
							if (moved < (slot->playerModel ? 0.15F : 0.5F)) {
								slot->liveMissing = liveFace;
								log::Info("Longshot: a scene character's own '{}' did not change its face ({:.3f}): borrowed instead where the pose bank has a match", faceName, moved);
							} else log::Info("Longshot: a scene character's own '{}' is held (face moved {:.3f})", faceName, moved);
						}
					} else if (!slot->held.empty() && (!slot->bodyKeep.empty() || slot->holdShow)) holdLocal = slot->held;
				}
				if (!slot->snap.empty()) {
					const auto& now = slot->applied;
					const auto& was = slot->heldFor;
					// Avoid running WatchBlink on every solve once both eyes have already been sampled (cuts multi-character lock time)
					// (once both have one it is still watched every 8th update, ESTIMATE, so a blink caught half-way can still get
					// better; on the updates in between the flag is cleared here, as WatchBlink does at its start: left set, the
					// held pose was rebuilt on every update)
					if (!(slot->blinkOpen[0] < slot->restOpen * 0.5F && slot->blinkOpen[1] < slot->restOpen * 0.5F) || ++slot->blinkSkip >= 8)
						slot->blinkSkip = 0, WatchBlink(*slot, local, boneCount);
					else slot->blinkChanged = false;
					if (slot->held.empty() || was.bankPose != now.bankPose || was.bankFace != now.bankFace || was.faceStrength != now.faceStrength ||
						was.partFace != now.partFace || was.partStrength != now.partStrength || was.eyeClose != now.eyeClose || was.liveFace != now.liveFace ||
						was.leftHand != now.leftHand || was.rightHand != now.rightHand || was.lookAtCamera != now.lookAtCamera || was.sharedPose != now.sharedPose ||
						(was.eyeAim != std::array<float, 2>{}) != (now.eyeAim != std::array<float, 2>{}) ||
						was.eyeManual != now.eyeManual || slot->heldArmBind != g_armBind.load(std::memory_order_relaxed) ||
						(slot->blinkChanged && (now.eyeClose != std::array<float, 2>{} || now.bankFace != 0 || now.liveFace != 0 || now.partFace[1] > 0)))
						BuildHeld(*slot);
					holdLocal = slot->held;
					// the hands as the held pose has them (a pose may ask for one); a fist from the game's data needs no curl
					leftHand = slot->bankHand[0] ? 0 : std::clamp(slot->effHand[0], 0, 5);
					rightHand = slot->bankHand[1] ? 0 : std::clamp(slot->effHand[1], 0, 5);
				}
			}
			ReleaseSRWLockShared(&g_sceneLock);

			struct LiveBackup { std::uint32_t flags{}; JointMatrix matrix{}; };
			thread_local std::vector<LiveBackup> liveBackup;
			liveBackup.clear();
			if (!holdLocal.empty()) {
				liveBackup.resize(last - first);
				for (std::uint32_t b = first; b < last; ++b) {
					if (kinds[b] == kBonePhysics) continue;
					const auto addr = local + kLocalJointStride * b;
					auto& save = liveBackup[b - first];
					save.flags = Rd<std::uint32_t>(addr);
					save.matrix = Rd<JointMatrix>(addr + kLocalJointMatrix);
					Wr(addr, save.flags & 0xf0ffffffU);
					Wr(addr + kLocalJointMatrix, holdLocal[b]);
				}
			}


			// Apply hand preset curl + per-finger Open->Fist curl to root finger joints (indices 17..21 left, 22..26 right).
			if (slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) &&
				kSharedPoses[slot->applied.sharedPose].key == "m-chin") {
				if (leftHand == 0) leftHand = 1;   // softly curled fingers touching chin
				if (rightHand == 0) rightHand = 1; // softly curled hand cradling left elbow
			}
			static constexpr float kFingerMax[5][3]{
				{ 42, 40, 30 }, { 78, 88, 65 }, { 82, 92, 68 }, { 84, 92, 68 }, { 86, 92, 68 }
			};
			if (leftHand > 0) {
				for (int f = 0; f < 5; ++f) edits[17 + f].rotation[2] += kHandPresetCurl[leftHand][f][0];
			}
			if (rightHand > 0) {
				for (int f = 0; f < 5; ++f) edits[22 + f].rotation[2] += kHandPresetCurl[rightHand][f][0];
			}
			for (int f = 0; f < 5; ++f) {
				if (std::abs(fingerCurl[f]) > 0.001F) edits[17 + f].rotation[2] += fingerCurl[f] * kFingerMax[f][0];
				if (std::abs(fingerCurl[5 + f]) > 0.001F) edits[22 + f].rotation[2] += fingerCurl[5 + f] * kFingerMax[f][0];
			}

			// Compute Look at Camera head/eye rotations.
			float eyeYaw = 0.0F, eyePitch = 0.0F;
			std::optional<std::array<float, 9>> neckFix;  // a turn put before the neck's own, so the head stands upright in the room
			std::optional<std::array<float, 2>> worldTurn;  // head yaw (+ = towards S), pitch (+ = up), degrees, in the room
			std::array<float, 3> lookF{}, lookS{}, lookU{};
			if (lookAtCamera > 0 && g_sceneCameraValid.load(std::memory_order_acquire)) {
				const float camX = g_sceneCameraPosition[0].load(std::memory_order_relaxed);
				const float camY = g_sceneCameraPosition[1].load(std::memory_order_relaxed);
				const float camZ = g_sceneCameraPosition[2].load(std::memory_order_relaxed);
				// From the eyes themselves (the eyeballs' solved positions, last update), not a head 1.45 m up: the keeper is
				// shorter, and with the camera at her eyes she looked over it (the user: "she should be looking straight at me").
				// Taken only if it sits where a head can be (within 1 m of the actor across, 0.2..2.5 m up); else the old guess.
				std::array<float, 3> eyeFrom{ actorPos[0], actorPos[1], actorPos[2] + 1.45F };
				if (const auto world = Rd<GuestAddress>(skeleton + 32); world && eyeIndices[0] >= 0 && eyeIndices[1] >= 0) {
					const auto l = Rd<JointMatrix>(world + 64 * static_cast<std::uint32_t>(eyeIndices[0]));
					const auto r = Rd<JointMatrix>(world + 64 * static_cast<std::uint32_t>(eyeIndices[1]));
					// (these matrices are not in the actor's coordinates: seen eyes at -0.77 3.55 3.92 for an actor at -0.80 64.21
					// 102.12. So the eyes are taken against joint 0, the character's root, in the same space; that offset is
					// added to the actor's position. Their axes match the world's: the chest read the actor's facing exactly.)
					const auto root = Rd<JointMatrix>(world);
					// (the game's axes, y up: seen the keeper's eyes 0.025 1.432 -0.291 from her root; ours are x, z, y)
					const std::array<float, 3> rel{ (l[12] + r[12]) / 2 - root[12], (l[14] + r[14]) / 2 - root[14], (l[13] + r[13]) / 2 - root[13] };
					const bool fits = std::isfinite(rel[0]) && std::isfinite(rel[1]) && std::isfinite(rel[2]) &&
						std::hypot(rel[0], rel[1]) < 1.0F && rel[2] > 0.2F && rel[2] < 2.5F;
					if (g_lookChest.load(std::memory_order_relaxed) > 1) {
						static ULONGLONG lastEyeLog = 0;
						if (GetTickCount64() - lastEyeLog > 1000)
							lastEyeLog = GetTickCount64(), log::Info("hookshot: look at camera: eyes {:.3f} {:.3f} {:.3f} from the root (root at {:.3f} {:.3f} {:.3f}, actor {:.3f} {:.3f} {:.3f}) used {}",
								rel[0], rel[1], rel[2], root[12], root[13], root[14], actorPos[0], actorPos[1], actorPos[2], fits);
					}
					if (fits && g_lookEyes.load(std::memory_order_relaxed)) eyeFrom = { actorPos[0] + rel[0], actorPos[1] + rel[1], actorPos[2] + rel[2] };
				}
				const float dx = camX - eyeFrom[0];
				const float dy = camY - eyeFrom[1];
				const float dz = camZ - eyeFrom[2];
				const float c = static_cast<float>(std::cos(actorYaw * kDeg));
				const float s = static_cast<float>(std::sin(actorYaw * kDeg));
				// The camera as the chest sees it. A pose or a joint edit that turns or leans the body turned the head away
				// with it (the user: "its the joint editing that breaks it"): the directions are those of the neck's parent
				// joint as solved last update, against where the skeleton's bind pose has it.
				std::array<float, 3> F{ s, c, 0 }, S{ c, -s, 0 }, U{ 0, 0, 1 };
				float chestUpDeg = 0;  // how far the posed chest's forward points up (degrees)
				{
					const auto world = Rd<GuestAddress>(skeleton + 32);
					const int neck = indices[3];
					const int parent = neck >= 0 && static_cast<std::size_t>(neck) < slot->boneTable.size() ? slot->boneTable[static_cast<std::size_t>(neck)].parent : -1;
					if (g_lookChest.load(std::memory_order_relaxed) && world && parent > 0 && static_cast<std::size_t>(parent) < slot->bind.size()) {
						using M3 = std::array<float, 9>;  // column-major
						const auto mul = [](const M3& a, const M3& b) { M3 o{}; for (int cc = 0; cc < 3; ++cc) for (int r = 0; r < 3; ++r) for (int k = 0; k < 3; ++k) o[3 * cc + r] += a[3 * k + r] * b[3 * cc + k]; return o; };
						const auto tr = [](const M3& a) { M3 o{}; for (int cc = 0; cc < 3; ++cc) for (int r = 0; r < 3; ++r) o[3 * cc + r] = a[3 * r + cc]; return o; };
						const auto rot = [&](int bone, bool& ok) {
							const auto m = Rd<JointMatrix>(world + 64 * static_cast<std::uint32_t>(bone));
							M3 o{};
							for (int cc = 0; cc < 3; ++cc) {
								const float length = std::hypot(m[4 * cc], m[4 * cc + 1], m[4 * cc + 2]);
								if (!(length > 1e-5F) || !std::isfinite(length)) { ok = false; return o; }
								for (int r = 0; r < 3; ++r) o[3 * cc + r] = m[4 * cc + r] / length;
							}
							return o;
						};
						const auto bindOf = [&](int bone) { M3 o{}; for (std::size_t k = 0; k < 9; ++k) o[k] = slot->bind[static_cast<std::size_t>(bone)][k]; return o; };
						// bind pose in model space: the chain from the root's child down to the neck's parent
						M3 chain{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
						int guard = 0, rootChild = parent;
						for (int b2 = parent; b2 > 0 && guard < 64; b2 = slot->boneTable[static_cast<std::size_t>(b2)].parent, ++guard) chain = mul(bindOf(b2), chain), rootChild = b2;
						bool ok = guard < 64;
						const int base = ok ? slot->boneTable[static_cast<std::size_t>(rootChild)].parent : -1;  // joint 0: never animated
						if (ok && base == 0) {
							const M3 now = rot(parent, ok), root = rot(0, ok);
							if (ok) {
								const M3 dev = mul(now, mul(tr(chain), tr(root)));  // the chest now, against the chest in the bind pose
								const auto turn = [&](const std::array<float, 3>& v) { return std::array<float, 3>{ dev[0] * v[0] + dev[3] * v[1] + dev[6] * v[2], dev[1] * v[0] + dev[4] * v[1] + dev[7] * v[2], dev[2] * v[0] + dev[5] * v[1] + dev[8] * v[2] }; };
								const auto f2 = turn(F), s2 = turn(S), u2 = turn(U);
								if (g_lookChest.load(std::memory_order_relaxed) > 1) {
									static ULONGLONG last = 0;
									if (GetTickCount64() - last > 1000) last = GetTickCount64(), log::Info("hookshot: look at camera: chest forward {:.2f} {:.2f} {:.2f} (actor {:.2f} {:.2f} 0), up {:.2f} {:.2f} {:.2f}", f2[0], f2[1], f2[2], F[0], F[1], u2[0], u2[1], u2[2]);
								}
								// (a chest that reads more than 100 degrees off the actor is a skeleton this does not understand)
								// Only the chest's turn about the vertical is taken: its lean and tilt made the head look up and
								// away (the user, Zelda in Turn Torso Left: "look at camera is breaking with poses now").
								(void)s2, (void)u2;
								// ...but the chest's lean up or down is taken off the head's pitch: an Upper spine bent back
								// made the head look above the camera (the user, the keeper in Hip Lean, Upper spine X -38).
								chestUpDeg = static_cast<float>(std::asin(std::clamp(f2[2], -1.0F, 1.0F)) / kDeg) * g_lookPitch.load(std::memory_order_relaxed);
								const float along = f2[0] * F[0] + f2[1] * F[1], across = f2[0] * S[0] + f2[1] * S[1];
								// (hk lookchest 4: the chest's whole turn, lean and tilt too, as the frame the head turns in)
								if (g_lookChest.load(std::memory_order_relaxed) == 1 || g_lookChest.load(std::memory_order_relaxed) == 2) {
									// Against the room (the default since 2026-11-26): these matrices are in the game's axes, y up (the
									// keeper's eyes read 1.43 up y from her root), while F, S, U are ours (z up), so the chest's lean and
									// roll could not be read off F and S as above. Here the chest's deviation is split in the game's own
									// axes: its tilt away from upright is taken back on the neck, so a pose that leans or rolls the upper
									// body leaves the head upright (the user, the keeper in Arms Folded: "poses are still breaking the look
									// at camera"), and its turn about the vertical turns the frame the head aims in.
									const auto norm = [](std::array<float, 3> v) { const float n = std::hypot(v[0], v[1], v[2]); if (n > 1e-6F) for (auto& x : v) x /= n; return v; };
									const auto app = [](const M3& m, const std::array<float, 3>& v) { return std::array<float, 3>{ m[0] * v[0] + m[3] * v[1] + m[6] * v[2], m[1] * v[0] + m[4] * v[1] + m[7] * v[2], m[2] * v[0] + m[5] * v[1] + m[8] * v[2] }; };
									const auto upG = norm({ root[3], root[4], root[5] });   // the model's up (y) in the room
									const auto fwdG = norm({ root[6], root[7], root[8] });  // the model's forward (z)
									const auto d = norm(app(dev, upG));
									// The chest's own stance is not taken back: Nabooru's idle leans her chest back 13 degrees and her
									// neck already holds her head level, so taking that back tipped her head down at a camera level with
									// her eyes (lab 2026-11-27; the user: "look at camera is making her drop her head downwards slightly").
									// Only what a pose adds to that stance is: the chest seen while nothing bends the body is the target.
									const bool bodyFree = slot->applied.bankPose == 0 &&
										std::ranges::all_of(std::span(edits).first(3), [](const SceneJointEdit& e) { return e.rotation == std::array<float, 3>{}; });
									if (bodyFree) slot->chestRestUp = d;
									const auto target = slot->chestRestUp.value_or(upG);
									// C: the turn taking the chest's up back to that (Rodrigues about d x target)
									std::array<float, 3> k{ d[1] * target[2] - d[2] * target[1], d[2] * target[0] - d[0] * target[2], d[0] * target[1] - d[1] * target[0] };
									const float sn = std::hypot(k[0], k[1], k[2]), cs = std::clamp(d[0] * target[0] + d[1] * target[1] + d[2] * target[2], -1.0F, 1.0F);
									M3 C{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
									if (sn > 1e-5F) {
										for (auto& x : k) x /= sn;
										for (int cc = 0; cc < 3; ++cc)
											for (int r = 0; r < 3; ++r) C[3 * cc + r] = (r == cc ? cs : 0.0F) + (1 - cs) * k[r] * k[cc];
										// the [k]x part, column-major (row r, column c at 3c + r)
										C[3 * 1 + 0] += -k[2] * sn, C[3 * 2 + 0] += k[1] * sn;
										C[3 * 0 + 1] += k[2] * sn, C[3 * 2 + 1] += -k[0] * sn;
										C[3 * 0 + 2] += -k[1] * sn, C[3 * 1 + 2] += k[0] * sn;
									}
									neckFix = mul(tr(now), mul(C, now));  // the neck's local turn, put before its own (L' = P^T C P L)
									// the chest's (and idle neck+head's) turn about the vertical, read in our axes (game x, z, y = our x, y, z)
									M3 headDev = mul(C, dev);
									const int head = indices[4];
									if (g_lookHeadIdle.load(std::memory_order_relaxed) && local && neck >= 0 && head >= 0 &&
										static_cast<std::size_t>(neck) < slot->bind.size() && static_cast<std::size_t>(head) < slot->bind.size()) {
										const auto localRot = [&](int bone, bool& okL) {
											const auto m = Rd<JointMatrix>(local + kLocalJointStride * static_cast<std::uint32_t>(bone) + kLocalJointMatrix);
											M3 o{};
											for (int cc = 0; cc < 3; ++cc) {
												const float length = std::hypot(m[4 * cc], m[4 * cc + 1], m[4 * cc + 2]);
												if (!(length > 1e-5F) || !std::isfinite(length)) { okL = false; return o; }
												for (int r = 0; r < 3; ++r) o[3 * cc + r] = m[4 * cc + r] / length;
											}
											return o;
										};
										bool okL = true;
										const M3 ln = localRot(neck, okL), lh = localRot(head, okL);
										if (okL) {
											const M3 hNow = mul(mul(C, now), mul(ln, lh));
											const M3 hChain = mul(chain, mul(bindOf(neck), bindOf(head)));
											headDev = mul(hNow, mul(tr(hChain), tr(root)));
										}
									}
									const auto yf = app(headDev, fwdG);
									const std::array<float, 3> yo{ yf[0], yf[2], yf[1] }, fo{ fwdG[0], fwdG[2], fwdG[1] };
									const float a = std::atan2(yo[0] * S[0] + yo[1] * S[1], yo[0] * F[0] + yo[1] * F[1]) - std::atan2(fo[0] * S[0] + fo[1] * S[1], fo[0] * F[0] + fo[1] * F[1]);
									if (g_lookChest.load(std::memory_order_relaxed) > 1) {
										static ULONGLONG lastRoom = 0;
										if (GetTickCount64() - lastRoom > 1000)
											lastRoom = GetTickCount64(), log::Info("hookshot: look at camera (room): up {:.2f} {:.2f} {:.2f}, chest up {:.2f} {:.2f} {:.2f} (tilt {:.1f} deg), root forward ours {:.2f} {:.2f} vs F {:.2f} {:.2f}, chest turn {:.1f} deg",
												upG[0], upG[1], upG[2], d[0], d[1], d[2], std::acos(cs) / kDeg, fo[0], fo[1], F[0], F[1], a / kDeg);
									}
									if (std::abs(a) < 1.75F) {
										const float ca = std::cos(a), sa = std::sin(a);
										const std::array<float, 3> F0 = F, S0 = S;
										F = { F0[0] * ca + S0[0] * sa, F0[1] * ca + S0[1] * sa, 0 };
										S = { S0[0] * ca - F0[0] * sa, S0[1] * ca - F0[1] * sa, 0 };
									}
									chestUpDeg = 0;
								}
								else if (g_lookChest.load(std::memory_order_relaxed) == 4 && along > -0.17F) F = f2, S = s2, U = u2, chestUpDeg = 0;
								else if (along > -0.17F && std::hypot(along, across) > 0.3F) {
									const float a = std::atan2(across, along) * (g_lookChest.load(std::memory_order_relaxed) == 3 ? -1.0F : 1.0F);
									const float ca = std::cos(a), sa = std::sin(a);
									const std::array<float, 3> F0 = F, S0 = S;
									F = { F0[0] * ca + S0[0] * sa, F0[1] * ca + S0[1] * sa, 0 };
									S = { S0[0] * ca - F0[0] * sa, S0[1] * ca - F0[1] * sa, 0 };
								}
							}
						}
					}
				}
				lookF = F, lookS = S, lookU = U;
				const float fwd = dx * F[0] + dy * F[1] + dz * F[2];
				const float side = dx * S[0] + dy * S[1] + dz * S[2];
				const float rise = dx * U[0] + dy * U[1] + dz * U[2];
				const float horiz = std::hypot(fwd, side);
				if (horiz > 0.05F) {
					const float rawYaw = static_cast<float>(std::atan2(side, fwd) / kDeg);
					const float rawPitch = static_cast<float>(std::atan2(rise, horiz) / kDeg) - chestUpDeg;
					if (lookAtCamera == 1 || lookAtCamera == 3) {
						const float headYaw = std::clamp(rawYaw, -65.0F, 65.0F);
						const float headPitch = std::clamp(-rawPitch, -35.0F, 35.0F);
						// Override any pose head turn (e.g. Look Left / Look Right) so Look at Camera always faces the lens
						if (g_lookWorld.load(std::memory_order_relaxed)) worldTurn = std::array<float, 2>{ headYaw, -headPitch }, edits[3].rotation = {}, edits[4].rotation = {};
						else {
							edits[3].rotation = { headYaw * 0.30F, 0.0F, headPitch * 0.25F };   // Neck
							edits[4].rotation = { headYaw * 0.70F, 0.0F, headPitch * 0.75F };   // Head
						}
						if (lookAtCamera == 3) {
							eyeYaw = std::clamp(rawYaw - headYaw, -40.0F, 40.0F);
							eyePitch = std::clamp(-rawPitch - headPitch, -18.0F, 18.0F);
						}
					} else {
						eyeYaw = std::clamp(rawYaw, -40.0F, 40.0F);
						eyePitch = std::clamp(-rawPitch, -18.0F, 18.0F);
					}
				}
			}

			struct JointBackup { GuestAddress address{}; JointMatrix matrix{}; std::uint32_t flags{}; };
			std::array<JointBackup, kSceneJointSlots + std::size(kSceneFaceBones) + std::size(kSceneFingerSubBones) + 5 + 4 + 2 + 160 + 1> backups;  // (+4: hand targets, +160: skirt-follow bones, +1: whole-body root)
			std::size_t backupCount = 0;
			const auto apply = [&](int index, const SceneJointEdit& edit) {
				if (!local || index < 0 || static_cast<unsigned>(index) < first ||
					static_cast<unsigned>(index) >= last || edit == SceneJointEdit{}) return;
				auto& backup = backups[backupCount++];
				backup.address = local + kLocalJointStride * index;
				backup.flags = Rd<std::uint32_t>(backup.address);
				backup.matrix = Rd<JointMatrix>(backup.address + kLocalJointMatrix);
				auto matrix = backup.matrix;
				for (int axis = 0; axis < 3; ++axis) RotateJointMatrix(matrix, axis, edit.rotation[axis]);
				for (int row = 0; row < 3; ++row)
					for (int axis = 0; axis < 3; ++axis) matrix[12 + row] += backup.matrix[4 * axis + row] * edit.translation[axis];
				Wr(backup.address, backup.flags & 0xf0ffffffU);
				Wr(backup.address + kLocalJointMatrix, matrix);
			};
			// the neck first stood upright in the room (lean and roll of a posed upper body taken back), then turned to the camera
			if (neckFix && (lookAtCamera == 1 || lookAtCamera == 3)) {
				const int index = indices[3];
				if (local && index >= 0 && static_cast<unsigned>(index) >= first && static_cast<unsigned>(index) < last) {
					const auto address = local + kLocalJointStride * index;
					auto m = Rd<JointMatrix>(address + kLocalJointMatrix);
					const auto& fix = *neckFix;
					JointMatrix out = m;
					for (int c = 0; c < 3; ++c)
						for (int r = 0; r < 3; ++r) out[4 * c + r] = fix[r] * m[4 * c] + fix[3 + r] * m[4 * c + 1] + fix[6 + r] * m[4 * c + 2];
					auto& backup = backups[backupCount++];
					backup.address = address;
					backup.flags = Rd<std::uint32_t>(address);
					backup.matrix = m;
					Wr(address, backup.flags & 0xf0ffffffU);
					Wr(address + kLocalJointMatrix, out);
				}
			}
			if (worldTurn && local && (lookAtCamera == 1 || lookAtCamera == 3))
				if (const auto world = Rd<GuestAddress>(skeleton + 32)) {
					using M3 = std::array<float, 9>;  // column-major, the game's axes (y up)
					const auto mul = [](const M3& a, const M3& b) { M3 o{}; for (int cc = 0; cc < 3; ++cc) for (int rr = 0; rr < 3; ++rr) for (int k = 0; k < 3; ++k) o[3 * cc + rr] += a[3 * k + rr] * b[3 * cc + k]; return o; };
					const auto tr = [](const M3& a) { M3 o{}; for (int cc = 0; cc < 3; ++cc) for (int rr = 0; rr < 3; ++rr) o[3 * cc + rr] = a[3 * rr + cc]; return o; };
					const auto game = [](const std::array<float, 3>& v) { return std::array<float, 3>{ v[0], v[2], v[1] }; };  // ours (z up) -> the game's
					const auto cross = [](const std::array<float, 3>& a, const std::array<float, 3>& b) { return std::array<float, 3>{ a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0] }; };
					const auto turnAbout = [](std::array<float, 3> k, float deg) {  // Rodrigues, column-major
						M3 R{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
						const float n = std::hypot(k[0], k[1], k[2]);
						if (n < 1e-6F || deg == 0) return R;
						for (auto& x : k) x /= n;
						const float a = deg * static_cast<float>(kDeg), cs = std::cos(a), sn = std::sin(a);
						for (int cc = 0; cc < 3; ++cc)
							for (int rr = 0; rr < 3; ++rr) R[3 * cc + rr] = (rr == cc ? cs : 0.0F) + (1 - cs) * k[rr] * k[cc];
						R[3 * 1 + 0] += -k[2] * sn, R[3 * 2 + 0] += k[1] * sn;
						R[3 * 0 + 1] += k[2] * sn, R[3 * 2 + 1] += -k[0] * sn;
						R[3 * 0 + 2] += -k[1] * sn, R[3 * 1 + 2] += k[0] * sn;
						return R;
					};
					// in the game's axes: forward towards the side about F x S, forward up about F x U (both checked: (F x S) x F = S)
					const auto Fg = game(lookF), Sg = game(lookS), Ug = game(lookU);
					const auto yawAxis = cross(Fg, Sg), pitchAxis = cross(Fg, Ug);
					for (const auto& [j, share] : { std::pair{ 3, 0.30F }, std::pair{ 4, 0.70F } }) {
						const int index = indices[static_cast<std::size_t>(j)];
						if (index < 0 || static_cast<unsigned>(index) < first || static_cast<unsigned>(index) >= last ||
							static_cast<std::size_t>(index) >= slot->boneTable.size()) continue;
						const int parent = slot->boneTable[static_cast<std::size_t>(index)].parent;
						if (parent < 0) continue;
						const auto pm = Rd<JointMatrix>(world + 64 * static_cast<std::uint32_t>(parent));
						M3 P{};
						bool ok = true;
						for (int cc = 0; cc < 3 && ok; ++cc) {
							const float length = std::hypot(pm[4 * cc], pm[4 * cc + 1], pm[4 * cc + 2]);
							if (!(length > 1e-5F) || !std::isfinite(length)) ok = false;
							else for (int rr = 0; rr < 3; ++rr) P[3 * cc + rr] = pm[4 * cc + rr] / length;
						}
						if (!ok) continue;
						const M3 C = mul(turnAbout(yawAxis, (*worldTurn)[0] * share), turnAbout(pitchAxis, (*worldTurn)[1] * share));
						const M3 fix = mul(tr(P), mul(C, P));  // L' = P^T C P L
						const auto address = local + kLocalJointStride * index;
						const auto m = Rd<JointMatrix>(address + kLocalJointMatrix);
						JointMatrix out = m;
						for (int cc = 0; cc < 3; ++cc)
							for (int rr = 0; rr < 3; ++rr) out[4 * cc + rr] = fix[rr] * m[4 * cc] + fix[3 + rr] * m[4 * cc + 1] + fix[6 + rr] * m[4 * cc + 2];
						auto& backup = backups[backupCount++];
						backup.address = address;
						backup.flags = Rd<std::uint32_t>(address);
						backup.matrix = m;
						Wr(address, backup.flags & 0xf0ffffffU);
						Wr(address + kLocalJointMatrix, out);
					}
				}
			for (std::size_t i = 0; i < edits.size(); ++i) apply(indices[i], edits[i]);
			// Whole-body Rotate X / Rotate Y / Rotate Z, plus Laying Down poses: rotate Skl_Root / Root so
			// the ENTIRE character (torso, head, arms, AND legs together) rotates cleanly as one rigid body.
			// When hasRotQuat is set, apply the fixed-spawn-axis unit quaternion (zero gimbal lock at any orientation).
			// (The root's old values are kept like a joint edit's: a local root goes into `backups`; a world root, which this
			// solve never recomputes, is put back after the solve so a second solve of the same frame can't turn it twice.)
			GuestAddress worldRootAt = 0;
			int worldRootIdx = -1;
			JointMatrix worldRootBefore{}, worldRootTurned{};
			{
				const bool useQuat = slot->applied.hasRotQuat;
				const float userPitch = slot->applied.pitch;
				const float userRoll = slot->applied.roll;
				float posePitch = 0.0F, poseRoll = 0.0F;
				if (slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses)) {
					const auto spk = kSharedPoses[slot->applied.sharedPose].key;
					if (spk == "m-lay-back") posePitch = -90.0F;
					else if (spk == "m-lay-side") poseRoll = 90.0F;
				}
				const bool anyRot = useQuat || std::abs(userPitch) > 0.01F || std::abs(userRoll) > 0.01F || std::abs(posePitch) > 0.01F || std::abs(poseRoll) > 0.01F;
				if (anyRot) {
					int rootIdx = -1;
					for (std::size_t b = 0; b < slot->boneTable.size(); ++b) {
						if (slot->boneTable[b].name == "Skl_Root") { rootIdx = static_cast<int>(b); break; }
						if (slot->boneTable[b].name == "Root" && rootIdx < 0) rootIdx = static_cast<int>(b);
					}
					auto applyWholeBodyRot = [&](JointMatrix& m) {
						if (useQuat) {
							auto q = slot->applied.rotQuat;
							if (std::abs(posePitch) > 0.01F) q = QuatMul(q, QuatAxisAngle(1.0F, 0.0F, 0.0F, posePitch));
							if (std::abs(poseRoll) > 0.01F) q = QuatMul(q, QuatAxisAngle(0.0F, 0.0F, 1.0F, poseRoll));
							const auto R = QuatToMat3(QuatNorm(q));
							for (int c = 0; c < 3; ++c) {
								const float x = m[4 * c], y = m[4 * c + 1], z = m[4 * c + 2];
								m[4 * c + 0] = R[0][0] * x + R[1][0] * y + R[2][0] * z;
								m[4 * c + 1] = R[0][1] * x + R[1][1] * y + R[2][1] * z;
								m[4 * c + 2] = R[0][2] * x + R[1][2] * y + R[2][2] * z;
							}
						} else if (std::abs(poseRoll) > 0.01F) {
							RotateJointMatrix(m, 0, userPitch);
							RotateJointMatrix(m, 2, userRoll + poseRoll);
						} else {
							RotateJointMatrix(m, 2, userRoll);
							RotateJointMatrix(m, 0, userPitch + posePitch);
						}
					};
					if (rootIdx >= static_cast<int>(first) && static_cast<unsigned>(rootIdx) < last && local) {
						const auto addr = local + kLocalJointStride * static_cast<std::uint32_t>(rootIdx);
						const auto fl = Rd<std::uint32_t>(addr);
						auto lm = Rd<JointMatrix>(addr + kLocalJointMatrix);
						if (backupCount < backups.size()) {
							auto& backup = backups[backupCount++];
							backup.address = addr, backup.flags = fl, backup.matrix = lm;
							applyWholeBodyRot(lm);
							Wr(addr, fl & 0xf0ffffffU);
							Wr(addr + kLocalJointMatrix, lm);
						}
					} else if (rootIdx >= 0 && static_cast<unsigned>(rootIdx) < first) {
						if (const auto world = Rd<GuestAddress>(skeleton + 32)) {
							worldRootAt = world + 64ULL * static_cast<std::uint32_t>(rootIdx), worldRootIdx = rootIdx;
							worldRootBefore = Rd<JointMatrix>(worldRootAt);
							worldRootTurned = worldRootBefore;
							applyWholeBodyRot(worldRootTurned);
							Wr(worldRootAt, worldRootTurned);
						}
					}
				}
			}
			// Hand targets: with the pose's angles written, where do this character's wrists end up, and where should they?
			const bool sharedOn = slot->applied.sharedPose > 0 && static_cast<std::size_t>(slot->applied.sharedPose) < std::size(kSharedPoses) &&
				((slot->sharedPoseMask >> slot->applied.sharedPose) & 1);
			// (a bank pose: the game's own pose of another character, measured on that character; on its own character it is
			// already right. Nabooru keeps her hand-tuned arms: on her the targets put the hands on the front of her sash, lab
			// 2026-11-28: her trousers and sash sit higher than her skeleton says.)
			const auto& ownPackName = SceneAssets()[slot->applied.asset].pack;
			const auto bankPoses = SceneBankPoses();
			const SceneBankPose* bankEntry = !sharedOn && slot->applied.bankPose > 0 && static_cast<std::size_t>(slot->applied.bankPose) <= bankPoses.size() ?
				&bankPoses[static_cast<std::size_t>(slot->applied.bankPose - 1)] : nullptr;
			const std::string_view poseKey = sharedOn ? kSharedPoses[slot->applied.sharedPose].key :
				bankEntry && !bankEntry->face ? std::string_view(bankEntry->key) : std::string_view{};
			const bool ownBank = bankEntry && bankEntry->pack == ownPackName;
			const bool wantLog = g_handLog.load(std::memory_order_relaxed) > 0;
			const bool isNabooru = ownPackName.find("Nabooru") != std::string::npos;
			const bool anyTarget = !poseKey.empty() && !ownBank && g_handTargets.load(std::memory_order_relaxed) &&
				std::ranges::any_of(kHandTargets, [&](const HandTarget& t) { return t.pose == poseKey; });
			if (local && boneCount && (wantLog || anyTarget || slot->skirt)) {
				thread_local std::vector<Frame3> model;
				thread_local std::vector<std::uint8_t> done;
				model.resize(boneCount);
				done.assign(boneCount, 0);
				const auto frameOf = [&](auto&& self, int b) -> const Frame3& {
					auto& f = model[static_cast<std::size_t>(b)];
					if (done[static_cast<std::size_t>(b)]) return f;
					done[static_cast<std::size_t>(b)] = 1;  // (set first: a broken parent loop ends here)
					const auto l = FrameOf(Rd<JointMatrix>(local + kLocalJointStride * b + kLocalJointMatrix));
					const int parent = slot->boneTable[static_cast<std::size_t>(b)].parent;
					if (parent < 0 || static_cast<std::uint32_t>(parent) >= boneCount) f = l;
					else {
						const auto& pf = self(self, parent);
						f.r = Mul3(pf.r, l.r), f.p = Add(Mul3v(pf.r, l.p), pf.p);
					}
					return f;
				};
				const auto writeRot = [&](int b, const std::array<float, 9>& rot) {
					const auto address = local + kLocalJointStride * b;
					bool backedUp = false;
					for (std::size_t bi = 0; bi < backupCount; ++bi)
						if (backups[bi].address == address) { backedUp = true; break; }
					std::uint32_t fl = Rd<std::uint32_t>(address);
					auto m = Rd<JointMatrix>(address + kLocalJointMatrix);
					if (!backedUp) {
						if (backupCount >= backups.size()) return;
						auto& backup = backups[backupCount++];
						backup.address = address;
						backup.flags = fl;
						backup.matrix = m;
					}
					for (int c = 0; c < 3; ++c) {
						const float sc = std::hypot(m[4 * c], m[4 * c + 1], m[4 * c + 2]);
						const float k = (sc > 1e-4F && std::isfinite(sc)) ? sc : 1.0F;
						for (int r = 0; r < 3; ++r) m[static_cast<std::size_t>(4 * c + r)] = rot[static_cast<std::size_t>(3 * c + r)] * k;
					}
					Wr(address, fl & 0xf0ffffffU);
					Wr(address + kLocalJointMatrix, m);
				};
				std::array<V3, kLmCount> lm{};
				bool lmOk = true;
				for (int k = 0; k < kLmCount; ++k) {
					const int b = indices[static_cast<std::size_t>(kLandmarkJoint[k])];
					if (b < 0 || static_cast<std::uint32_t>(b) >= boneCount) { lmOk = false; break; }
					lm[static_cast<std::size_t>(k)] = frameOf(frameOf, b).p;
				}
				const BodyFrame body = lmOk ? MakeBodyFrame(lm) : BodyFrame{};
				const auto toBody = [&](const V3& d) { return V3{ Dot(d, body.left) / body.width, Dot(d, body.up) / body.torso, Dot(d, body.fwd) / body.width }; };
				for (int hand = 0; hand < 2 && body.ok && (wantLog || anyTarget); ++hand) {
					const int a1 = indices[hand == 0 ? 5 : 8], a2 = indices[hand == 0 ? 6 : 9], wr = indices[hand == 0 ? 7 : 10];
					if (a1 < 0 || a2 < 0 || wr < 0 || static_cast<std::uint32_t>(std::max({ a1, a2, wr })) >= boneCount) continue;
					const V3 S = frameOf(frameOf, a1).p, E = frameOf(frameOf, a2).p, W = frameOf(frameOf, wr).p;
					if (wantLog) {
						int best = -1; float bestD = 1e9F; V3 bestOff{};
						for (int k = 0; k < kLmCount; ++k) {
							if (hand == 0 ? (k == kLmShoulderL || k == kLmElbowL) : (k == kLmShoulderR || k == kLmElbowR)) continue;
							const V3 off = toBody(Sub(W, lm[static_cast<std::size_t>(k)]));
							const float d = Len(off);
							if (d < bestD) bestD = d, best = k, bestOff = off;
						}
						log::Info("hookshot: handlog {} {} {} nearest {} offset {:.3f} {:.3f} {:.3f} dist {:.3f} (width {:.4f} torso {:.4f} hips {:.4f} depth {:.4f})",
							SceneAssets()[slot->applied.asset].pack, poseKey.empty() ? "-" : poseKey, hand == 0 ? "L" : "R",
							best >= 0 ? kLandmarkName[best] : "-", bestOff[0], bestOff[1], bestOff[2], bestD, body.width, body.torso,
							Len(Sub(lm[kLmHipL], lm[kLmHipR])), Dot(Sub(lm[kLmChest], lm[kLmWaist]), body.fwd));
						const V3 fromChest = toBody(Sub(W, lm[kLmChest]));
						log::Info("hookshot: handlog {} chest offset {:.3f} {:.3f} {:.3f}", hand == 0 ? "L" : "R", fromChest[0], fromChest[1], fromChest[2]);
					}
					if (!anyTarget) continue;
					const auto target = std::ranges::find_if(kHandTargets, [&](const HandTarget& t) { return t.pose == poseKey && t.hand == hand; });
					if (target == std::end(kHandTargets)) continue;
					// the user's own turns of the upper arm or elbow win: the arm is left as they set it. A wrist edit keeps the fit
					// (turning the wrist doesn't move where it sits; with the wrist in this list the first wrist slider click made the
					// whole arm jump off its target to the raw pose angles: the user 2026-12-06, Nabooru with a sword on her shoulder)
					const auto& userJoints = slot->applied.joints;
					if (std::ranges::any_of(std::array{ 5, 6 }, [&](int j) { return userJoints[static_cast<std::size_t>(j + (hand == 0 ? 0 : 3))] != SceneJointEdit{}; })) continue;
					if (userJoints[static_cast<std::size_t>(hand == 0 ? 7 : 10)].translation != std::array<float, 3>{}) continue;  // (a moved wrist is left where it was moved)
					if (static_cast<unsigned>(a1) < first || static_cast<unsigned>(a1) >= last || static_cast<unsigned>(a2) < first || static_cast<unsigned>(a2) >= last) continue;
					V3 off = target->offset;
					if (isNabooru) {
						if (poseKey == "m-stand") {
							// Keep hands clasped together like Zelda, with forward clearance in front of Nabooru's sash
							off[1] += 0.04F;
							off[2] += 0.26F;
						} else if (target->landmark == kLmChest || target->landmark == kLmNeck || target->landmark == kLmHipL || target->landmark == kLmHipR) {
							// Extra forward clearance on chest/neck/hip poses (e.g. Thinker, Hand on Hip) so gauntlets/hands don't clip her bust or sash
							off[2] += 0.18F;
						}
					}
					const V3 T = Add(lm[static_cast<std::size_t>(target->landmark)], Add(Add(Scale(body.left, off[0] * body.width),
						Scale(body.up, off[1] * body.torso)), Scale(body.fwd, off[2] * body.width)));
					const V3 u = Sub(E, S), v = Sub(W, E);
					const float la = Len(u), lb = Len(v);
					if (!(la > 1e-5F) || !(lb > 1e-5F)) continue;
					const float d = std::clamp(Len(Sub(T, S)), std::abs(la - lb) * 1.02F + 1e-5F, (la + lb) * 0.999F);
					// elbow: the inside angle that gives the shoulder-wrist distance d, turned in the plane the pose bends in
					const V3 n = Cross(u, v);
					std::array<float, 9> Re{ 1, 0, 0, 0, 1, 0, 0, 0, 1 };
					if (Len(n) > 1e-6F * la * lb) {
						const float cosNow = std::clamp(Dot(Scale(u, -1), v) / (la * lb), -1.0F, 1.0F);
						const float cosWant = std::clamp((la * la + lb * lb - d * d) / (2 * la * lb), -1.0F, 1.0F);
						Re = AxisAngle(n, std::acos(cosNow) - std::acos(cosWant));  // (+ about u x v bends more)
					}
					const V3 W2 = Add(E, Mul3v(Re, v));
					// shoulder: the shortest turn that takes the wrist onto the target
					const V3 from = Sub(W2, S), to = Sub(T, S);
					const float cosS = std::clamp(Dot(from, to) / std::max(Len(from) * Len(to), 1e-12F), -1.0F, 1.0F);
					auto Rs = AxisAngle(Cross(from, to), std::acos(cosS));
					if (poseKey == "m-chin") {
						// Align elbow swivel around shoulder->wrist axis so left elbow rests down-and-forward in front of waist
						// and right elbow stays cleanly out to the right side and forward (never behind the ribs or cutting through torso).
						const V3 axis = Scale(to, 1.0F / std::max(Len(to), 1e-6F));
						const V3 curE = Mul3v(Rs, u);
						const V3 curPerp = Sub(curE, Scale(axis, Dot(curE, axis)));
						const V3 wantPole = hand == 0
							? Add(Add(Scale(body.left, 0.35F), Scale(body.up, -0.80F)), Scale(body.fwd, 0.48F))
							: Add(Add(Scale(body.left, -0.78F), Scale(body.up, -0.55F)), Scale(body.fwd, 0.42F));
						const V3 wantPerp = Sub(wantPole, Scale(axis, Dot(wantPole, axis)));
						const float lc = Len(curPerp), lw = Len(wantPerp);
						if (lc > 1e-5F && lw > 1e-5F) {
							const V3 cN = Scale(curPerp, 1.0F / lc), wN = Scale(wantPerp, 1.0F / lw);
							const float ang = std::atan2(Dot(axis, Cross(cN, wN)), std::clamp(Dot(cN, wN), -1.0F, 1.0F));
							Rs = Mul3(AxisAngle(axis, ang), Rs);
						}
					}
					const int p1 = slot->boneTable[static_cast<std::size_t>(a1)].parent;
					const Frame3 F1 = frameOf(frameOf, a1), F2 = frameOf(frameOf, a2);
					const auto inv1 = Inv3(F1.r);
					const auto invP = p1 >= 0 && static_cast<std::uint32_t>(p1) < boneCount ? Inv3(frameOf(frameOf, p1).r) : std::optional<std::array<float, 9>>{ std::array<float, 9>{ 1, 0, 0, 0, 1, 0, 0, 0, 1 } };
					if (!inv1 || !invP) continue;
					// local turns: elbow = inverse(upper arm) x Re x elbow (in the model); upper arm = inverse(its parent) x Rs x upper arm
					writeRot(a2, Mul3(*inv1, Mul3(Re, F2.r)));
					writeRot(a1, Mul3(*invP, Mul3(Rs, F1.r)));
					done.assign(boneCount, 0);  // (the next hand reads the turned arm's children afresh)
					if (hand == 0 && indices[6] >= 0 && static_cast<std::uint32_t>(indices[6]) < boneCount)
						lm[kLmElbowL] = frameOf(frameOf, indices[6]).p;  // update left elbow landmark so right hand (e.g. m-chin) cups the solved elbow
					if (wantLog) {
						const V3 got = frameOf(frameOf, wr).p;
						log::Info("hookshot: handsolve {} {}: wrist {:.4f} from the target (moved {:.4f}; arm {:.4f})", poseKey, hand == 0 ? "L" : "R",
							Len(Sub(got, T)), Len(Sub(got, W)), la + lb);
					}
				}
				if (wantLog) g_handLog.fetch_sub(1, std::memory_order_relaxed);
				// Dynamic skirt-follow + leg-capsule pushout for dress/skirt characters (e.g. Zelda, Malon, Saria):
				// whenever legs bend (Sitting, Action poses, or manual Joint Editor leg rotations), drape every Ph_Skirt_*
				// and front Ph_BeltAcce_* chain smoothly over the thighs/knees and push skirt joints outside leg capsules
				// so the dress moves realistically with the legs with zero leg pokethrough.
				if (slot->skirt && body.ok) {
					const int iHipL = indices[11], iKneeL = indices[12], iAnkL = indices[13];
					const int iHipR = indices[14], iKneeR = indices[15], iAnkR = indices[16];
					if (iHipL >= 0 && iKneeL >= 0 && iAnkL >= 0 && iHipR >= 0 && iKneeR >= 0 && iAnkR >= 0 &&
						static_cast<std::uint32_t>(std::max({ iHipL, iKneeL, iAnkL, iHipR, iKneeR, iAnkR })) < boneCount) {
						const V3 pHipL = frameOf(frameOf, iHipL).p, pKneeL = frameOf(frameOf, iKneeL).p, pAnkL = frameOf(frameOf, iAnkL).p;
						const V3 pHipR = frameOf(frameOf, iHipR).p, pKneeR = frameOf(frameOf, iKneeR).p, pAnkR = frameOf(frameOf, iAnkR).p;
						const auto norm = [](const V3& v, const V3& fb) { const float l = Len(v); return l > 1e-5F ? Scale(v, 1.0F / l) : fb; };
						const V3 down = Scale(body.up, -1.0F);
						const V3 thighL = norm(Sub(pKneeL, pHipL), down), shinL = norm(Sub(pAnkL, pKneeL), down);
						const V3 thighR = norm(Sub(pKneeR, pHipR), down), shinR = norm(Sub(pAnkR, pKneeR), down);
						const float thighLen = 0.5F * (Len(Sub(pKneeL, pHipL)) + Len(Sub(pKneeR, pHipR)));
						const float maxDev = std::max({ 1.0F - Dot(thighL, down), 1.0F - Dot(thighR, down),
							1.0F - Dot(shinL, down), 1.0F - Dot(shinR, down) });
						// Only activate when a thigh/shin bends meaningfully (> ~35 deg, e.g. Sitting or Joint Editor);
						// normal standing idles leave every character's dress 100% untouched.
						if (thighLen > 1e-4F && maxDev > 0.18F) {
							const float fwdL = std::max(0.0F, Dot(thighL, body.fwd)), fwdR = std::max(0.0F, Dot(thighR, body.fwd));
							const float backL = std::max(0.0F, -Dot(thighL, body.fwd)), backR = std::max(0.0F, -Dot(thighR, body.fwd));
							const float outL = std::max(0.0F, Dot(thighL, body.left)), outR = std::max(0.0F, -Dot(thighR, body.left));
							auto segNumberOf = [](const std::string& nm) {
								for (std::size_t pos = 0; pos + 1 < nm.size(); ++pos)
									if (nm[pos] == '_' && nm[pos + 1] >= '1' && nm[pos + 1] <= '9') return nm[pos + 1] - '0';
								return 0;
							};
							// Only drive numbered skirt/belt-accessory chain bones (Skirt_1..9, BeltAcce_1..9):
							// NEVER rotate unnumbered container root bones like Malon's Ph_Skirt!
							auto isSkirtBone = [&](const std::string& nm) {
								return segNumberOf(nm) >= 1 && (nm.find("Skirt") != std::string::npos || nm.find("BeltAcce") != std::string::npos);
							};
							thread_local std::vector<int> skirtChild;
							thread_local std::vector<int> skirtBones;
							skirtChild.assign(boneCount, -1);
							skirtBones.clear();
							for (std::uint32_t b = 0; b < boneCount; ++b) {
								const auto& bn = slot->boneTable[b];
								if (!isSkirtBone(bn.name)) continue;
								if (bn.parent >= 0 && static_cast<std::uint32_t>(bn.parent) < boneCount &&
									isSkirtBone(slot->boneTable[static_cast<std::size_t>(bn.parent)].name) &&
									skirtChild[static_cast<std::size_t>(bn.parent)] < 0)
									skirtChild[static_cast<std::size_t>(bn.parent)] = static_cast<int>(b);
								if (b >= first && b < last) skirtBones.push_back(static_cast<int>(b));
							}
							auto segNumber = [&](int b) {
								const int n = segNumberOf(slot->boneTable[static_cast<std::size_t>(b)].name);
								return n > 0 ? n : 1;
							};
							// Sort by segment number so every parent skirt segment is oriented before its child
							std::ranges::stable_sort(skirtBones, [&](int a, int b) { return segNumber(a) < segNumber(b); });
							struct Capsule { V3 a, b; float r; };
							const Capsule caps[4]{
								{ pHipL, pKneeL, thighLen * 0.43F },
								{ pKneeL, pAnkL, thighLen * 0.33F },
								{ pHipR, pKneeR, thighLen * 0.43F },
								{ pKneeR, pAnkR, thighLen * 0.33F }
							};
							for (int b : skirtBones) {
								const auto& nm = slot->boneTable[static_cast<std::size_t>(b)].name;
								const int seg = segNumber(b);
								int chainTail = seg;
								for (int c = skirtChild[static_cast<std::size_t>(b)], g = 0; c >= 0 && g < 16; c = skirtChild[static_cast<std::size_t>(c)], ++g)
									chainTail = std::max(chainTail, segNumber(c));
								const float t = static_cast<float>(seg - 1) / static_cast<float>(std::max(chainTail - 1, 1));
								const bool isBelt = nm.find("BeltAcce") != std::string::npos;
								const bool isBack = !isBelt && nm.find("Back") != std::string::npos;
								const bool isFront = isBelt || nm.find("Front") != std::string::npos;
								const bool isL = nm.ends_with("_L") || nm.find("_L_") != std::string::npos;
								const bool isR = nm.ends_with("_R") || nm.find("_R_") != std::string::npos;
								const int child = skirtChild[static_cast<std::size_t>(b)];
								const int par = slot->boneTable[static_cast<std::size_t>(b)].parent;
								if (par < 0 || static_cast<std::uint32_t>(par) >= boneCount) continue;
								const Frame3 Fb = frameOf(frameOf, b);
								const V3 P = Fb.p;
								V3 curVec{};
								if (child >= 0) curVec = Sub(frameOf(frameOf, child).p, P);
								else curVec = Sub(P, frameOf(frameOf, par).p);
								const float segLen = Len(curVec);
								if (!(segLen > 1e-5F)) continue;
								const V3 curDir = Scale(curVec, 1.0F / segLen);
								// Outward panel bias (used both for cloth loft and capsule pushout tie-breaking)
								V3 panelOut = down;
								if (isFront) panelOut = body.fwd;
								else if (isBack) panelOut = Scale(body.fwd, -1.0F);
								if (isL) panelOut = Add(isFront || isBack ? panelOut : V3{}, body.left);
								else if (isR) panelOut = Add(isFront || isBack ? panelOut : V3{}, Scale(body.left, -1.0F));
								panelOut = norm(panelOut, body.fwd);
								// Step A: compute natural cloth drape direction for this panel + chain depth
								V3 wantDir = down;
								if (!isBack) {
									V3 legThigh = down, legShin = down;
									float legFwd = 0.0F, legOut = 0.0F;
									if (isL) legThigh = thighL, legShin = shinL, legFwd = fwdL, legOut = outL;
									else if (isR) legThigh = thighR, legShin = shinR, legFwd = fwdR, legOut = outR;
									else {
										const float sw = fwdL + fwdR + outL + outR;
										if (sw > 1e-4F) {
											const float wL = (fwdL + outL) / sw, wR = (fwdR + outR) / sw;
											legThigh = norm(Add(Scale(thighL, wL), Scale(thighR, wR)), down);
											legShin = norm(Add(Scale(shinL, wL), Scale(shinR, wR)), down);
										}
										legFwd = std::max(fwdL, fwdR), legOut = 0.0F;
									}
									const float active = std::clamp(legFwd + legOut, 0.0F, 1.0F);
									const float upperW = (isFront ? 1.0F : 0.72F) * active;
									// Loft slightly upward/outward over thigh so cloth rests ON TOP of thigh
									const V3 thighDrape = norm(Add(Add(Scale(down, 1.0F - upperW), Scale(legThigh, upperW)),
										Add(Scale(body.up, 0.16F * legFwd), Scale(panelOut, 0.14F * active))), down);
									// Lower half (knee -> hem) drapes over the knee along the shin / gravity
									const V3 shinSafe = Dot(legShin, body.fwd) < -0.15F ? down : legShin;
									const V3 lowerDrape = norm(Add(Scale(down, 0.35F), Add(Scale(shinSafe, 0.65F), Scale(panelOut, 0.08F * active))), down);
									const float kneeBlend = std::clamp((t - 0.42F) / 0.24F, 0.0F, 1.0F);
									wantDir = norm(Add(Scale(thighDrape, 1.0F - kneeBlend), Scale(lowerDrape, kneeBlend)), down);
								} else {
									const float legBack = isL ? backL : isR ? backR : std::max(backL, backR);
									const V3 legThigh = isL ? thighL : isR ? thighR : (backL >= backR ? thighL : thighR);
									const float sitBoth = std::min(fwdL, fwdR);
									if (legBack > 0.05F && t < 0.65F) {
										const float bw = std::clamp(legBack * 0.90F, 0.0F, 0.95F);
										wantDir = norm(Add(Scale(down, 1.0F - bw), Add(Scale(legThigh, bw), Scale(panelOut, 0.12F * bw))), down);
									} else if (sitBoth > 0.35F && t < 0.35F) {
										wantDir = norm(Add(down, Scale(body.fwd, 0.18F * sitBoth)), down);
									}
								}
								auto orientBone = [&](const V3& fromD, const V3& toD) {
									const float cs = std::clamp(Dot(fromD, toD), -1.0F, 1.0F);
									if (cs > 0.9998F) return;
									V3 ax = Cross(fromD, toD);
									if (Len(ax) < 1e-5F) ax = body.left;
									const auto Rdlt = AxisAngle(ax, std::acos(cs));
									const auto invP = Inv3(frameOf(frameOf, par).r);
									if (!invP) return;
									writeRot(b, Mul3(*invP, Mul3(Rdlt, frameOf(frameOf, b).r)));
									done.assign(boneCount, 0);
								};
								orientBone(curDir, wantDir);
								// Step B: exact leg-capsule pushout so NO pose or manual Joint Editor hip rotation can poke through the dress
								const V3 P2 = frameOf(frameOf, b).p;
								V3 C2 = child >= 0 ? frameOf(frameOf, child).p : Add(P2, Scale(wantDir, segLen));
								const V3 C2orig = C2;
								bool pushed = false;
								for (int pass = 0; pass < 2; ++pass) {
									for (const auto& cap : caps) {
										const V3 ab = Sub(cap.b, cap.a);
										const float ab2 = Dot(ab, ab);
										if (!(ab2 > 1e-8F)) continue;
										const float u = std::clamp(Dot(Sub(C2, cap.a), ab) / ab2, 0.0F, 1.0F);
										const V3 Q = Add(cap.a, Scale(ab, u));
										const V3 diff = Sub(C2, Q);
										const float dist = Len(diff);
										if (dist < cap.r) {
											const V3 pushN = dist > 1e-4F ? norm(Add(Scale(diff, 1.0F / dist), Scale(panelOut, 0.35F)), panelOut) : panelOut;
											C2 = Add(Q, Scale(pushN, cap.r));
											pushed = true;
										}
									}
								}
								if (pushed) {
									const V3 fromD = norm(Sub(C2orig, P2), wantDir);
									const V3 toD = norm(Sub(C2, P2), wantDir);
									orientBone(fromD, toD);
								}
							}
						}
					}
				}
			}
			for (int f = 0; f < 5; ++f) {
				const float lc2 = (leftHand > 0 ? kHandPresetCurl[leftHand][f][1] : 0.0F) + fingerCurl[f] * kFingerMax[f][1];
				const float lc3 = (leftHand > 0 ? kHandPresetCurl[leftHand][f][2] : 0.0F) + fingerCurl[f] * kFingerMax[f][2];
				if (std::abs(lc2) > 0.01F) { SceneJointEdit s2{}; s2.rotation[2] = lc2; apply(fingerSubIndices[f * 2], s2); }
				if (std::abs(lc3) > 0.01F) { SceneJointEdit s3{}; s3.rotation[2] = lc3; apply(fingerSubIndices[f * 2 + 1], s3); }
				const float rc2 = (rightHand > 0 ? kHandPresetCurl[rightHand][f][1] : 0.0F) + fingerCurl[5 + f] * kFingerMax[f][1];
				const float rc3 = (rightHand > 0 ? kHandPresetCurl[rightHand][f][2] : 0.0F) + fingerCurl[5 + f] * kFingerMax[f][2];
				if (std::abs(rc2) > 0.01F) { SceneJointEdit s2{}; s2.rotation[2] = rc2; apply(fingerSubIndices[10 + f * 2], s2); }
				if (std::abs(rc3) > 0.01F) { SceneJointEdit s3{}; s3.rotation[2] = rc3; apply(fingerSubIndices[10 + f * 2 + 1], s3); }
			}
			const bool lookEyes = (lookAtCamera == 2 || lookAtCamera == 3) && (eyeYaw != 0.0F || eyePitch != 0.0F);
			if (lookEyes || aimYaw != 0.0F || aimPitch != 0.0F) {
				// Eyeball_L and Eyeball_R are mirrored on Z (horizontal yaw), while X is vertical pitch (+ = down)
				// (up to 30 degrees across: at 18 the eyes stopped short of a camera at her side, the user: "her eyes arent following
				// me over far enough". ESTIMATE: 30, about where the iris reaches the corner of these eyes. 10 up / down.)
				// The Eyes Left / Right and Up / Down cells are added on top of the camera turn (alone when the look leaves the eyes).
				const float ep = std::clamp((lookEyes ? eyePitch * 0.55F : 0.0F) - aimPitch, -20.0F, 20.0F);  // (the cells: + = down, + = the character's right; the joint turns the other way, lab 2026-11-28)
				const float ey = std::clamp((lookEyes ? eyeYaw * 0.80F : 0.0F) - aimYaw, -45.0F, 45.0F);
				SceneJointEdit eyeL{}, eyeR{};
				eyeL.rotation = { ep, 0.0F, -ey };
				eyeR.rotation = { ep, 0.0F, ey };
				// each eye first set to its straight-ahead turn (lengths and place kept), then turned
				for (std::size_t e = 0; e < 2; ++e) {
					const int index = eyeIndices[e];
					if (!eyeBind[e] || !local || index < 0 || static_cast<unsigned>(index) < first || static_cast<unsigned>(index) >= last) continue;
					const auto address = local + kLocalJointStride * index;
					auto m = Rd<JointMatrix>(address + kLocalJointMatrix);
					for (int c = 0; c < 3; ++c) {
						const float length = std::hypot(m[4 * c], m[4 * c + 1], m[4 * c + 2]);
						for (int r = 0; r < 3; ++r) m[4 * c + r] = (*eyeBind[e])[static_cast<std::size_t>(3 * c + r)] * length;
					}
					auto& backup = backups[backupCount++];
					backup.address = address;
					backup.flags = Rd<std::uint32_t>(address);
					backup.matrix = Rd<JointMatrix>(address + kLocalJointMatrix);
					Wr(address, backup.flags & 0xf0ffffffU);
					Wr(address + kLocalJointMatrix, m);
				}
				apply(eyeIndices[0], eyeL);
				apply(eyeIndices[1], eyeR);
			}
			if (const auto world = expression || sliders ? Rd<GuestAddress>(skeleton + 32) : 0) {
				const auto left = Rd<JointMatrix>(world + 64 * faceIndices[kLeftMiddleBrow]);
				const auto right = Rd<JointMatrix>(world + 64 * faceIndices[kRightMiddleBrow]);
				const std::array across{ right[12] - left[12], right[13] - left[13], right[14] - left[14] };
				const float width = std::hypot(across[0], across[1], across[2]);
				// The solved world matrices from the previous evaluation map game vertical into each bone's local basis.
				// Upper bound 20.0 m accommodates giant characters like Biggoron (whose brow-to-brow width exceeds 1.0 m).
				if (width > 0.015F && width < 20.0F) {
					const auto exprKey = kSharedExpressions[expression].key;
					const bool smile = exprKey == "happy" || exprKey == "joyful" || exprKey == "smirk";
					const bool asymSmirk = exprKey == "smirk";
					const bool asymSkeptical = exprKey == "skeptical";
					for (std::size_t i = 0; i < faceIndices.size(); ++i) {
						if (faceIndices[i] < 0) continue;
						const auto& bone = kSceneFaceBones[i];
						if (maskedMouth && (bone.region == FaceRegion::LipCorner || bone.region == FaceRegion::Chin || bone.region == FaceRegion::Mouth ||
							bone.region == FaceRegion::Cheek)) continue;
						const auto region = static_cast<std::size_t>(bone.region);
						const bool isRight = std::string_view(bone.name).ends_with("_R");
						const bool sliderOnly = region >= std::size(kFaceOffsets[0]) || std::string_view(bone.name) == "Chin_Point";
						if (sliderOnly && !sliders) continue;
						const auto basis = Rd<JointMatrix>(world + 64 * faceIndices[i]);
						float vertical = sliderOnly ? 0.0F : kFaceOffsets[expression][region];
						if (asymSmirk && bone.region == FaceRegion::LipCorner) vertical *= isRight ? 1.45F : 0.15F;
						if (asymSkeptical && (bone.region == FaceRegion::InnerBrow || bone.region == FaceRegion::MiddleBrow || bone.region == FaceRegion::OuterBrow))
							vertical *= isRight ? 1.35F : -0.55F;
						// Face sliders on top (same units: fractions of the brow-to-brow width). Their full ranges are
						// ESTIMATES set by eye in the lab; g_faceSliderScale scales them all (hk faceslider <x>).
						float outwardSlider = 0;
						if (sliders) {
							const float k = g_faceSliderScale.load(std::memory_order_relaxed);
							const bool brow = bone.region == FaceRegion::InnerBrow || bone.region == FaceRegion::MiddleBrow || bone.region == FaceRegion::OuterBrow;
							if (brow) {
								vertical += k * 0.14F * faceSlider[0];
								vertical += k * faceSlider[1] * (bone.region == FaceRegion::InnerBrow ? 0.15F : bone.region == FaceRegion::MiddleBrow ? 0.05F : -0.07F);
								vertical += k * 0.12F * faceSlider[2] * (isRight ? 1.0F : -1.0F);
							}
							const std::string_view name(bone.name);
							// Smile lifts the corners more than Frown drops them (at the same numbers the frown read much stronger)
							const float smile = faceSlider[3] * (faceSlider[3] > 0 ? 0.40F : 0.13F);
							const float open = faceSlider[4];
							if (bone.region == FaceRegion::LipCorner) {
								vertical += k * smile;
								if (faceSlider[3] > 0) outwardSlider = k * 0.12F * faceSlider[3];
								if (name.starts_with("Lip_Down")) vertical -= k * 0.08F * open;
								else vertical += k * 0.02F * open;
							}
							if (bone.region == FaceRegion::Mouth) {
								// (lifting Lip_Sticky_* or Lip_Down_1 with the smile made a pout in the lab: the smile moves the corners only)
								const float s = std::max(faceSlider[3], 0.0F);
								if (name.starts_with("Lip_Sticky_Down")) vertical -= k * 0.08F * open;
								else if (name.starts_with("Lip_Sticky_Up")) vertical += k * 0.04F * open;
								else if (name == "Lip_Up") vertical += k * 0.06F * open;
								else if (name.starts_with("Lip_Up_1") || name.starts_with("Lip_Up_2")) {  // the upper lip's sides follow the lifted corners
									vertical += k * ((name.starts_with("Lip_Up_2") ? 0.09F : 0.05F) * s + 0.05F * open);
									outwardSlider = k * (name.starts_with("Lip_Up_2") ? 0.06F : 0.03F) * s;
								}
								else if (name == "Lip_Down") vertical -= k * 0.24F * open;
								else if (name.starts_with("Lip_Down_1")) {
									vertical -= k * 0.20F * open;
									outwardSlider = k * 0.04F * s;  // (a smile stretches the lower lip sideways; lifting it made a pout)
								}
								// (lower teeth and tongue a little less than the lip: at 0.22 / 0.12 with the chin held still they showed
								// through the chin's skin as small dark spots, worse when the head turned. the user 2026-11-27. ESTIMATE)
								else if (name == "Teeth_Down") vertical -= k * 0.15F * open;
								else if (name == "Tongue_A") vertical -= k * 0.08F * open;
							}
							// (moving the chin down stretched the jaw line wide and square: Link looked like someone else; the lips, teeth
							// and tongue open the mouth on their own. hk facechin <x> = how far the chin follows, x Lip_Down)
							if (bone.region == FaceRegion::Chin) vertical -= k * 0.24F * g_faceChin.load(std::memory_order_relaxed) * open;
							if (bone.region == FaceRegion::Cheek && faceSlider[3] > 0) {
								const bool fold = name.starts_with("SmileLine");
								// (half of the first values: at Smile +100 % the cheeks rose far too high, the user 2026-11-27. ESTIMATE)
								vertical += k * (fold ? 0.035F : 0.045F) * faceSlider[3];
								outwardSlider = k * (fold ? 0.03F : 0.015F) * faceSlider[3];
							}
						}
						std::array displacement{ 0.0F, width * vertical, 0.0F };
						// Widen the smile as the corners lift. The brow pair supplies the face's sideways axis.
						if (smile && bone.region == FaceRegion::LipCorner) {
							const float mag = asymSmirk ? (isRight ? 0.055F : 0.015F) : 0.055F;
							const float outward = isRight ? mag : -mag;
							for (int axis = 0; axis < 3; ++axis) displacement[axis] += across[axis] * outward;
						}
						if (outwardSlider != 0)
							for (int axis = 0; axis < 3; ++axis) displacement[axis] += across[axis] * (isRight ? outwardSlider : -outwardSlider);
						if (!expression && vertical == 0 && outwardSlider == 0) continue;  // sliders alone leave the lids to the eye sliders
						SceneJointEdit edit;
						for (int axis = 0; axis < 3; ++axis) {
							const int col = axis * 4;
							const float scale = std::hypot(basis[col], basis[col + 1], basis[col + 2]);
							if (std::isfinite(scale) && scale > 0.001F && scale < 100.0F)
								edit.translation[axis] = (basis[col] * displacement[0] + basis[col + 1] * displacement[1] +
									basis[col + 2] * displacement[2]) / (scale * scale);
						}
						apply(faceIndices[i], edit);
					}
				}
			}
			{
				thread_local std::vector<LastWrite> wrote;
				wrote.clear();
				const auto note = [&](GuestAddress address) { wrote.push_back({ address, Rd<std::uint32_t>(address), Rd<JointMatrix>(address + kLocalJointMatrix) }); };
				if (!liveBackup.empty()) {
					for (std::uint32_t b = first; b < last; ++b)
						if (kinds[b] != kBonePhysics) note(local + kLocalJointStride * b);
					// Include any skirt-follow physics bones modified via backups so lock-miss frames keep the draped skirt too
					for (std::size_t i = 0; i < backupCount; ++i) {
						const auto b = static_cast<std::uint32_t>((backups[i].address - local) / kLocalJointStride);
						if (b < kinds.size() && kinds[b] == kBonePhysics) note(backups[i].address);
					}
				} else for (std::size_t i = 0; i < backupCount; ++i) note(backups[i].address);
				std::scoped_lock hold(g_lastWriteLock);
				LastWrites* into = &g_lastWrites[0];
				for (auto& entry : g_lastWrites) {
					if (entry.skeleton == skeleton && entry.first == first) { into = &entry; break; }
					if (entry.tick < into->tick) into = &entry;
				}
				into->skeleton = skeleton, into->local = local, into->first = first, into->last = last, into->tick = GetTickCount64();
				into->joints.assign(wrote.begin(), wrote.end());
				into->worldRootIdx = worldRootAt ? worldRootIdx : -1, into->worldRoot = worldRootTurned;
			}
			original(context);
			if (worldRootAt && g_rootRestore.load(std::memory_order_relaxed)) Wr(worldRootAt, worldRootBefore);
			while (backupCount) {
				const auto& backup = backups[--backupCount];
				Wr(backup.address, backup.flags);
				Wr(backup.address + kLocalJointMatrix, backup.matrix);
			}
			if (!liveBackup.empty())
				for (std::uint32_t b = first; b < last; ++b) {
					if (kinds[b] == kBonePhysics) continue;
					const auto addr = local + kLocalJointStride * b;
					Wr(addr, liveBackup[b - first].flags);
					Wr(addr + kLocalJointMatrix, liveBackup[b - first].matrix);
				}
			if (watch && first < last && last <= 512) {
				++watch->calls;
				if (!liveBackup.empty()) ++watch->held;
				if (const auto world = Rd<GuestAddress>(skeleton + 32)) {
					std::vector<JointMatrix> now(last);
					float d = 0;
					for (std::uint32_t b = first; b < last; ++b) {
						now[b] = Rd<JointMatrix>(world + 64 * b);
						if (b < kinds.size() && kinds[b] == kBonePhysics) continue;
						if (watch->prevWorld.size() == last)
							for (int k = 0; k < 12; ++k) d = std::max(d, std::abs(now[b][k] - watch->prevWorld[b][k]));
					}
					watch->prevWorld = std::move(now);
					watch->world = std::max(watch->world, d);
				}
				if (const auto t = GetTickCount64(); t >= watch->next) {
					log::Info("posewatch {}: {} joint updates ({}..{}), {} held, {} lock misses in all, shown pose (without hair and cloth) turned by at most {:.5f}",
						slotIndex, watch->calls, first, last, watch->held, g_holdMiss.load(), watch->world);
					watch->calls = watch->held = 0;
					watch->world = 0;
					watch->next = t + 1000;
				}
			}
		}

		std::string ModelName(GuestAddress m);
		// ---- World replay (Motion > Replay, 2026-12-04) -----------------------------------------------------------------
		// A take = every skeleton the game solves, as timed samples: the world matrices of all its joints (what the game draws
		// from), its model's world matrix (+0x40, absolute metres: culling) and the model's floating origin (+0x2D0: the joint
		// matrices are relative to it, and it moves in 10 m steps in Hyrule Field). Samples go straight to a file while the
		// take records (only a little stays in memory), and the file is mapped to play it.
		// Playing: each live skeleton the game solves is matched to a recorded one (the same skeleton, else the same model
		// with the same joint count, nearest), and right after the game's own solve its world matrices are overwritten with
		// the recorded ones at the replay time, moved from the recorded floating origin to today's: the game draws the
		// recording. Live characters with nothing recorded, or outside their recorded lifetime, are folded away (every joint
		// matrix 0). Proven in the lab 2026-12-03 (runs wr5, wr9: an idle Link drawn slashing and running as recorded).
		struct WrTrack
		{
			GuestAddress               skel = 0, model = 0;
			std::string                name, actor;  // model pack ("Enemy_Peahat"), actor pack when known
			std::uint32_t              count = 0;
			float                      lastSeen = 0;  // last solve seen (an unchanged sample is not stored again)
			std::vector<float>         t;             // sample times, seconds from the take's start
			std::vector<std::uint64_t> at;            // where each sample's floats are in the file
			std::vector<float>         last;          // recording: the sample stored last
			bool                       skipped = false;  // recording: unchanged solves since the last stored sample
			std::array<float, 3>       off0{ NAN, NAN, NAN };  // the first floating origin known (for samples taken before the model was)
			// where its actor stood and faced, sampled 20 times a second whether the game animated it or not (the game only solves the
			// skeletons its camera sees: a character off screen during the take has no joints recorded then, only this path)
			std::vector<float>                pt;  // times
			std::vector<std::array<float, 4>> pp;  // absolute x y z (game axes) and yaw (radians, atan2 of the actor's +816 / +840)
			// playing: when it is there in the take (set by WrLife when a take is loaded): from its first placed pose or path sample
			// to its last, or to its death (the game keeps a killed enemy's actor standing where it fell for a few seconds: its path
			// went on, and the replay drew it there, the user 2026-12-04 "when the monsters died they just remained in place")
			float                             begin = 0, end = 0;
			float                             died = -1;  // its death in the take (Death_Disappear / Death_Start), < 0: none
			// playing (set by WrFindLoops when a take is loaded): a stretch of its own recorded joints that repeats cleanly, one while
			// it walks and one while it stands, played where the game did not animate it in the take (off its camera); a, b = sample
			// indices (b > a), speed = metres a second over the stretch. pd = its path's distance walked up to each path sample.
			struct Loop { std::size_t a = 0, b = 0; float speed = 0; };
			Loop                              loopMove, loopStill;
			std::vector<float>                pd;
			[[nodiscard]] std::uint32_t Floats() const { return count * 16 + 16; }  // joints, then 13 model matrix + 3 origin
		};
		struct WrBound { int track = -1; GuestAddress model = 0, actor = 0; };
		SRWLOCK                                    g_wrLock = SRWLOCK_INIT;  // guards everything below
		std::vector<WrTrack>                       g_wrTracks;
		std::unordered_map<GuestAddress, int>      g_wrRecIndex;  // recording: live skeleton -> track
		std::unordered_map<GuestAddress, WrBound>  g_wrBind;
		std::string g_wrWatch;                       // lab: hk wr watch <prefix> <presents> logs the bound live skeleton each present
		std::atomic<int> g_wrWatchLeft{ 0 };
		std::atomic<bool> g_wrMoveActors{ false };     // playing (off: no measured gain in the market, lab wr93): a character drawn from its path only has its live actor put on the path (hk wr moveactors 0|1)
		std::atomic<int> g_wrForceVis{ 0 };            // lab: hk wr forcevis <0|1|2|3> (1 actor+0x2c = 4, 2 clear bit 0x80 at actor+0x31, 3 both)
		std::atomic<bool> g_wrSphere{ true };        // playing: the culling sphere follows the drawn place (hk wr sphere 0|1)
		std::atomic<bool> g_wrDriveItems{ true };      // playing: live skeleton -> track (-1 = folded away)
		std::atomic<int>                           g_wrState{ 0 };   // 0 off, 1 recording, 2 playing
		std::atomic<double>                        g_wrPlayT{ 0 };   // playing: the take's time drawn
		double                                     g_wrT0 = 0;       // recording: when it started
		float                                      g_wrDuration = 0;
		std::filesystem::path                      g_wrPath;
		HANDLE                                     g_wrFile = INVALID_HANDLE_VALUE;  // recording
		std::vector<std::uint8_t>                  g_wrBuf;          // recording: appended, not written yet
		std::uint64_t                              g_wrSize = 0;     // recording: bytes in the file + buffer
		bool                                       g_wrFull = false;
		HANDLE                                     g_wrMapFile = INVALID_HANDLE_VALUE, g_wrMap = nullptr;  // playing
		const std::uint8_t*                        g_wrView = nullptr;
		std::uint64_t                              g_wrViewSize = 0;
		std::atomic<std::uint64_t>                 g_wrWrites{ 0 }, g_wrSolves{ 0 }, g_wrFolds{ 0 }, g_wrPathWrites{ 0 };
		std::atomic<int>                           g_wrBoundCount{ 0 }, g_wrFoldCount{ 0 };
		std::atomic<bool>                          g_wrFoldUnbound{ true };  // hk wr fold 0: leave live characters with no recording alone
		std::atomic<bool>                          g_wrItemModel{ true };  // hk wr itemmodel 0|1: held items get their recorded model matrix
		std::atomic<bool>                          g_wrWriteModel{ false };  // hk wr model 1: also write the model matrices (OFF: +0x40 starts 8 bytes before the matrix, and writing it into another model crashed the game, lab run wr16; the game derives it from the root joint anyway)
		constexpr std::uint64_t                    kWrMaxBytes = std::uint64_t(24) << 30;  // ESTIMATE: a take stops at 24 GB of file (about an hour)
		constexpr std::uint32_t                    kWrMagic = 0x52574D50;  // "PMWR"
		constexpr std::uint32_t                    kWrVersion = 2;  // 2: + the actors' paths (version 1 takes still load)
		// skeleton -> its model: the model is a little below its skeleton in memory (seen 0xae8..0x14a78 below in 49 of 49,
		// lab wf1), so the 128 KB below it are searched for the model class whose +248 is this skeleton
		std::mutex                                     g_wrModelMutex;
		std::unordered_map<GuestAddress, GuestAddress> g_wrModelOf;  // also filled by the background scan (playing)
		std::unordered_map<GuestAddress, std::string>  g_wrActorOf;  // model -> its actor's pack (characters' actors: 0x84b45e18), from the scan
		std::unordered_map<GuestAddress, GuestAddress> g_wrActorAt;  // model -> its actor (the same scan)
		// held items (the sword in Link's hand) are placed by the game's ModelBind, never by a hooked joint solve: the bind object
		// (the child actor's components +0x18, Longshot mod-api attach.rs) -> the child's model, so the bind calc can be recorded
		std::unordered_map<GuestAddress, GuestAddress> g_wrBindModel;
		std::atomic<bool>                              g_wrBindItems{ true };  // test: hk wr binditems 0|1
		std::atomic<bool>                              g_wrScanBusy{ false };
		std::atomic<int>                               g_wrScanGen{ 0 };  // scans finished
		std::atomic<ULONGLONG>                         g_wrScanAt{ 0 };
		// playing: when each live skeleton was last solved (the game animates only what it shows: pooled bombs and arrows waiting out
		// of sight are never solved, so a recorded bomb drawn by one of them stayed invisible, the user 2026-12-04)
		std::mutex                                     g_wrSolvedMutex;
		std::unordered_map<GuestAddress, ULONGLONG>    g_wrSolvedAt;
		// loot (a rupee or heart an enemy drops) is never animated, so never recorded by a solve: its actor's place gives its
		// lifetime, and live loot outside that lifetime is hidden while a take plays (the user 2026-12-04: "if i kill an enemy and it
		// drops a rupee that rupee stays in the entire scene")
		// (not a Heart Piece: it is placed, not dropped, and a stand-in is a real pickup Link could collect in a replay, lab wr112)
		bool WrIsLoot(const std::string& n) { return (n.starts_with("Obj_Rupee") || n.starts_with("Obj_Heart")) && !n.starts_with("Obj_Heart_Piece") && !n.starts_with("Obj_HeartPiece"); }
		std::mutex                                     g_wrLootMutex;
		std::unordered_set<GuestAddress>               g_wrLootHide;  // models to hide now (written by the matcher)
		std::vector<GuestAddress>                      g_wrGearFold;  // of those, the live game's own held things (sword, bomb, arrow): folded every frame
		// The live Link's own sword is placed in world space by the game (ModelBind calc, or the skeleton update while he is off the
		// game's camera), so the hide offset does not move it, and the fold after the bind calc alone missed every frame that calc
		// did not run: it stood in the grass at the live Link's spot while the replayed Link walked off (the user 2026-12-07, same
		// session as the recording). Folded from every solve and every present: every joint shrunk to 1/10000 at its root.
		void WrFoldGear()
		{
			std::vector<GuestAddress> gear;
			{
				std::unique_lock l(g_wrLootMutex, std::try_to_lock);
				if (!l.owns_lock() || g_wrGearFold.empty()) return;
				gear = g_wrGearFold;
			}
			for (const auto hm : gear) {
				if (Rd<GuestAddress>(hm) != 0x84c28cc8) continue;
				const auto skel = Rd<GuestAddress>(hm + 248);
				const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
				const std::uint32_t count = skel ? Rd<std::uint16_t>(skel + 0x48) : 0;
				std::array<float, 3> root{};
				if (!world || !count || count > 64 || !SafeCopy(root.data(), g_base + world + 48, 12)) continue;
				std::array<float, 16> o{};
				o[0] = o[5] = o[10] = 1e-4F, o[15] = 1.0F;
				o[12] = root[0], o[13] = root[1], o[14] = root[2];
				for (std::uint32_t j = 0; j < count; ++j) SafeCopy(g_base + world + 64ULL * j, o.data(), 64);
			}
		}
		struct WrLootHidden { GuestAddress model = 0; std::uint16_t flags = 0; std::array<float, 3> offset{}; };
		std::vector<WrLootHidden>                      g_wrLootHidden;  // hidden, with what to put back (game thread)
		void ApplyReplayLootHide()  // from Link's update, as Hide Monsters
		{
			constexpr std::uint16_t kUseOffset = 0x100;
			std::unique_lock l(g_wrLootMutex, std::try_to_lock);
			if (!l.owns_lock() || (g_wrLootHide.empty() && g_wrLootHidden.empty())) return;
			for (const auto m : g_wrLootHide) {
				if (Rd<GuestAddress>(m) != 0x84c28cc8 || std::ranges::find(g_wrLootHidden, m, &WrLootHidden::model) != g_wrLootHidden.end()) continue;
				const auto flags = Rd<std::uint16_t>(m + 764);
				g_wrLootHidden.push_back({ m, flags, Rd<std::array<float, 3>>(m + 720) });
				static int logged = 0;
				if (logged < 6) ++logged, log::Info("world replay: loot model 0x{:x} hidden (not there at this point of the take)", m);
			}
			for (auto it = g_wrLootHidden.begin(); it != g_wrLootHidden.end();) {
				const auto m = it->model;
				if (Rd<GuestAddress>(m) != 0x84c28cc8) { it = g_wrLootHidden.erase(it); continue; }  // (freed)
				if (g_wrLootHide.contains(m)) {
					Wr(m + 720, std::array{ it->offset[0], it->offset[1] - 600.0F, it->offset[2] });
					Wr(m + 764, static_cast<std::uint16_t>(Rd<std::uint16_t>(m + 764) | kUseOffset));
					++it;
				} else {
					Wr(m + 720, it->offset);
					if (!(it->flags & kUseOffset)) Wr(m + 764, static_cast<std::uint16_t>(Rd<std::uint16_t>(m + 764) & ~kUseOffset));
					it = g_wrLootHidden.erase(it);
				}
			}
		}
		// enemies, thrown / dropped things and loot: drawn by their own recorded skeleton or by our stand-ins only (the game's own
		// copies come and go with its AI and pools; matching them made the stand-ins be removed and spawned again over and over, lab wr62)
		void WrWriteItemModel(GuestAddress model, const float* m12);  // (defined further down)
		bool WrStandInOnly(const std::string& n) { return n.starts_with("Enemy_") || n.starts_with("Obj_") || n.starts_with("Weapon_Sword") || n.find("Arrow") != std::string::npos; }
		// thrown / held things: always drawn by our own stand-in, also in the session that recorded them. Matched to their own recorded
		// skeleton there, the bomb went to the one waiting unseen in the game's bomb pool and the sword to the live Link's sheathed one:
		// both invisible in a same-session replay (the user 2026-12-06). A new session always used stand-ins, which showed.
		// (monsters too: a larva killed in the take kept its dead skeleton, which the replay took, so it never showed, the user 2026-12-06.
		// Same rule as a new session, where every monster is a stand-in)
		bool WrNeverLive(const std::string& n) { return n.starts_with("Enemy_") || n.starts_with("Obj_") || n.starts_with("Weapon_Sword") || n.find("Arrow") != std::string::npos; }
		bool WrIsItem(const std::string& n) { return n.starts_with("Obj_") || n.starts_with("Item_") || n.starts_with("Weapon_") || n.find("Arrow") != std::string::npos; }
		std::atomic<ULONGLONG> g_wrLastSolveTick{ 0 };
		// is the game drawing this skeleton now? A dead or pooled monster the game keeps but no longer solves is not (the user
		// 2026-12-04: such skeletons took the match, so monsters vanished after scrubbing back). With time frozen nothing is
		// solved: then every skeleton counts.
		bool WrSolvedLately(GuestAddress skel, ULONGLONG now);
		bool WrDrawnNow(GuestAddress skel, ULONGLONG now) { return now - g_wrLastSolveTick.load(std::memory_order_relaxed) > 1000 || WrSolvedLately(skel, now); }
		bool WrSolvedLately(GuestAddress skel, ULONGLONG now)
		{
			std::scoped_lock l(g_wrSolvedMutex);
			const auto it = g_wrSolvedAt.find(skel);
			return it != g_wrSolvedAt.end() && now - it->second < 2000;
		}
		GuestAddress WrFindModel(GuestAddress skeleton)
		{
			{
				std::scoped_lock l(g_wrModelMutex);
				if (const auto it = g_wrModelOf.find(skeleton); it != g_wrModelOf.end()) return it->second;
			}
			constexpr std::uint64_t kSpan = 0x20000;
			thread_local std::vector<std::uint64_t> buf(kSpan / 8);
			const GuestAddress from = (skeleton > kSpan ? skeleton - kSpan : 0) & ~7ULL;
			if (!SafeCopy(buf.data(), g_base + from, kSpan)) return 0;
			for (std::size_t k = buf.size(); k-- > 0;) {
				if (buf[k] != 0x84c28cc8) continue;  // (the model class; kWorldModelClass is declared further down)
				const GuestAddress m = from + k * 8;
				if (Rd<GuestAddress>(m + 248) != skeleton) continue;
				std::scoped_lock l(g_wrModelMutex);
				g_wrModelOf[skeleton] = m;
				return m;
			}
			return 0;
		}
		void WrScanModels()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			const auto t0 = GetTickCount64();
			std::unordered_map<GuestAddress, GuestAddress> found;
			std::unordered_map<GuestAddress, std::string> packs;
			std::unordered_map<GuestAddress, GuestAddress> actors;
			std::unordered_map<GuestAddress, GuestAddress> binds;
			std::vector<std::uint64_t> buf(8192);
			int chunks = 0;
			for (std::uint64_t at = 0x1000000000ULL; at < kGuestSize;) {
				MEMORY_BASIC_INFORMATION mbi{};
				if (!VirtualQuery(g_base + at, &mbi, sizeof(mbi))) break;
				const auto regionEnd = static_cast<std::uint64_t>(static_cast<std::uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - g_base);
				if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
					for (std::uint64_t p = at & ~0xFFFFULL; p < regionEnd; p += 65536) {
						const std::size_t len = static_cast<std::size_t>(std::min<std::uint64_t>(65536, regionEnd - p));
						if (p < at || !SafeCopy(buf.data(), g_base + p, len)) continue;
						if (++chunks % 512 == 0) SwitchToThread();  // (Sleep(1) every 2 MB waited on the 15 ms timer: 5.7 s a scan, lab run wr17)
						for (std::size_t k = 0; k < len / 8; ++k) {
							if (buf[k] == 0x84b45e18) {  // a character's actor: its first model and its pack name (+0x20)
								const auto actor = p + k * 8ULL;
								const auto comps = Rd<GuestAddress>(actor + 624);
								const auto mc = comps ? Rd<GuestAddress>(comps + 8) : 0;
								const auto ms = mc ? Rd<GuestAddress>(mc + 24) : 0;
								const auto ml = ms ? Rd<GuestAddress>(ms + 40) : 0;
								const auto w0 = ml ? Rd<GuestAddress>(ml) : 0;
								const auto m0 = w0 ? Rd<GuestAddress>(w0) : 0;
								const auto name = Rd<GuestAddress>(actor + 0x20);
								if (m0 && name && Rd<GuestAddress>(m0) == 0x84c28cc8) {
									const auto raw = Rd<std::array<char, 64>>(name);
									const std::size_t n = strnlen(raw.data(), raw.size());
									if (n > 4 && n < raw.size() && std::all_of(raw.data(), raw.data() + n, [](char ch) { return ch > 0x20 && ch < 0x7f; })) packs[m0].assign(raw.data(), n), actors[m0] = actor;
									if (const auto bind = Rd<GuestAddress>(comps + 0x18)) binds[bind] = m0;
								}
								continue;
							}
							if (buf[k] != 0x84c28cc8) continue;
							const auto m = p + k * 8ULL;
							if (const auto skel = Rd<GuestAddress>(m + 248)) found[skel] = m;
						}
					}
				at = regionEnd > at ? regionEnd : at + 65536;
			}
			{
				std::scoped_lock l(g_wrModelMutex);
				for (const auto& [skel, m] : found) g_wrModelOf[skel] = m;  // (a skeleton's model found by the recorder stays)
				for (auto it = g_wrModelOf.begin(); it != g_wrModelOf.end();)
					it = found.contains(it->first) ? std::next(it) : g_wrModelOf.erase(it);
				for (auto& [m, pack] : packs) g_wrActorOf[m] = std::move(pack);
				g_wrActorAt = std::move(actors);
				g_wrBindModel = std::move(binds);
			}
			if (g_wrScanGen.load() < 3) log::Info("world replay: scan of today's models: {} skeletons, {} actors, {} ms", found.size(), packs.size(), GetTickCount64() - t0);
			++g_wrScanGen;
			g_wrScanBusy = false;
		}
		void WrMaybeScan(ULONGLONG every)
		{
			const auto now = GetTickCount64();
			if (now < g_wrScanAt.load() || g_wrScanBusy.exchange(true)) return;
			g_wrScanAt = now + every;
			std::thread(WrScanModels).detach();
		}
		double WrNow()
		{
			static LARGE_INTEGER f{};
			if (!f.QuadPart) QueryPerformanceFrequency(&f);
			LARGE_INTEGER c{};
			QueryPerformanceCounter(&c);
			return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
		}
		const float* WrData(const WrTrack& tr, std::size_t i)
		{
			const auto at = tr.at[i];
			if (!g_wrView || at + tr.Floats() * 4ULL > g_wrViewSize) return nullptr;
			return reinterpret_cast<const float*>(g_wrView + at);
		}
		// the recorded floating origin of a sample (the first known one when the model was not known yet)
		std::array<float, 3> WrOrigin(const WrTrack& tr, const float* s)
		{
			const float* o = s + tr.count * 16 + 13;
			if (std::isfinite(o[0])) return { o[0], o[1], o[2] };
			return tr.off0;
		}
		// the absolute place of a track's root at time a_t (false when the track is not there then)
		bool WrTrackPlace(const WrTrack& tr, double a_t, std::array<float, 4>& out);
		bool WrTrackRoot(const WrTrack& tr, double a_t, std::array<float, 3>& out)
		{
			if (tr.t.empty() || a_t < tr.t.front() - 0.05 || a_t > tr.lastSeen + 0.25) {
				std::array<float, 4> pl{};
				if (!WrTrackPlace(tr, a_t, pl)) return false;
				out = { pl[0], pl[1], pl[2] };
				return true;
			}
			auto it = std::upper_bound(tr.t.begin(), tr.t.end(), static_cast<float>(a_t));
			const std::size_t i = it == tr.t.begin() ? 0 : static_cast<std::size_t>(it - tr.t.begin()) - 1;
			const float* s = WrData(tr, i);
			if (!s) return false;
			const auto o = WrOrigin(tr, s);
			out = { s[12] + (std::isfinite(o[0]) ? o[0] : 0.0F), s[13] + (std::isfinite(o[1]) ? o[1] : 0.0F), s[14] + (std::isfinite(o[2]) ? o[2] : 0.0F) };
			return true;
		}

		// an actor's place and facing (false when it does not read as one)
		bool WrActorPlace(GuestAddress actor, std::array<float, 4>& out)
		{
			if (!actor) return false;
			const auto p = Rd<std::array<float, 3>>(actor + 796);
			const float fx = Rd<float>(actor + 816), fz = Rd<float>(actor + 840);
			if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || std::abs(p[0]) > 1e5F || std::abs(p[1]) > 1e5F || std::abs(p[2]) > 1e5F) return false;
			const float n = fx * fx + fz * fz;
			out = { p[0], p[1], p[2], n > 0.25F && n < 4.0F ? std::atan2(fx, fz) : NAN };
			return true;
		}
		// a track's recorded actor place at a_t (lerped; false outside its path)
		bool WrTrackPlace(const WrTrack& tr, double a_t, std::array<float, 4>& out)
		{
			if (tr.pt.empty() || a_t < tr.pt.front() - 0.05 || a_t > tr.pt.back() + 0.1) return false;
			auto it = std::upper_bound(tr.pt.begin(), tr.pt.end(), static_cast<float>(a_t));
			const std::size_t i = it == tr.pt.begin() ? 0 : static_cast<std::size_t>(it - tr.pt.begin()) - 1;
			out = tr.pp[i];
			if (i + 1 < tr.pt.size() && tr.pt[i + 1] - tr.pt[i] < 0.5F && a_t > tr.pt[i]) {
				const float w = std::clamp(static_cast<float>((a_t - tr.pt[i]) / (tr.pt[i + 1] - tr.pt[i])), 0.0F, 1.0F);
				const auto& b = tr.pp[i + 1];
				for (int k = 0; k < 3; ++k) out[k] += (b[k] - out[k]) * w;
				if (std::isfinite(out[3]) && std::isfinite(b[3])) out[3] += std::remainder(b[3] - out[3], 6.2831853F) * w;
			}
			return true;
		}
		// recording, 20 times a second: every known character actor's place, also for skeletons the game is not animating now
		void WrSamplePlaces()
		{
			std::vector<std::pair<GuestAddress, GuestAddress>> list;  // model, actor
			{
				std::scoped_lock l(g_wrModelMutex);
				list.assign(g_wrActorAt.begin(), g_wrActorAt.end());
			}
			const float now = static_cast<float>(WrNow() - g_wrT0);
			bool areaUsesOffset = false;  // (an area without the floating origin may never set 0x100: then nothing is filtered on it)
			for (const auto& [m, actor] : list) if (Rd<std::uint16_t>(m + 764) & 0x100) { areaUsesOffset = true; break; }
			struct One { GuestAddress model, skel; std::uint32_t count; std::array<float, 4> place; };
			std::vector<One> got;
			got.reserve(list.size());
			for (const auto& [m, actor] : list) {
				if (Rd<GuestAddress>(m) != 0x84c28cc8 || Rd<GuestAddress>(actor) != 0x84b45e18) continue;
				const auto skel = Rd<GuestAddress>(m + 248);
				const auto count = skel ? Rd<std::uint16_t>(skel + 0x48) : 0;
				One o{ m, skel, count, {} };
				if (!count || count > 1024 || !WrActorPlace(actor, o.place)) continue;
				// (characters only: items, bombs and seeds have the same actor class, and pooled ones wait somewhere out of sight)
				const auto name = ModelName(m);
				if (!(name.starts_with("Npc_") || name.starts_with("Enemy_") || name.starts_with("Animal_") || name.starts_with("Horse_") || name.starts_with("Player_") || name.starts_with("Dm_Npc") || WrIsLoot(name))) continue;
				// (loot waits in a pool until dropped: model flags 0x80 there, 0x180 once in the world, lab wr31; only the latter counts)
				// (the same for characters: pooled Stalchilds, Skulltulas and fish waiting out of the world gave the user's take dozens
				// of ghost tracks with a path but no pose, 2026-12-04)
				if (areaUsesOffset && !(Rd<std::uint16_t>(m + 764) & 0x100)) continue;
				got.push_back(o);
			}
			AcquireSRWLockExclusive(&g_wrLock);
			if (g_wrState.load(std::memory_order_relaxed) == 1)
				for (const auto& o : got) {
					int idx = -1;
					if (const auto it = g_wrRecIndex.find(o.skel); it != g_wrRecIndex.end() && g_wrTracks[it->second].count == o.count) idx = it->second;
					if (idx < 0) {
						idx = static_cast<int>(g_wrTracks.size());
						g_wrRecIndex[o.skel] = idx;
						auto& n = g_wrTracks.emplace_back();
						n.skel = o.skel, n.count = o.count;
					}
					auto& tr = g_wrTracks[static_cast<std::size_t>(idx)];
					if (!tr.model) tr.model = o.model, tr.name = ModelName(o.model);
					if (!tr.pp.empty() && now - tr.pt.back() < 1.0F) {  // (unchanged: not stored again, except once a second)
						const auto& l = tr.pp.back();
						if (std::abs(l[0] - o.place[0]) + std::abs(l[1] - o.place[1]) + std::abs(l[2] - o.place[2]) < 0.002F &&
							(std::isfinite(l[3]) == std::isfinite(o.place[3])) && (!std::isfinite(l[3]) || std::abs(std::remainder(l[3] - o.place[3], 6.2831853F)) < 0.002F)) continue;
					}
					tr.pt.push_back(now), tr.pp.push_back(o.place);
				}
			ReleaseSRWLockExclusive(&g_wrLock);
		}

		// recording, after the game's solve of one skeleton (a game thread)
		void WrRecord(GuestAddress skeleton, GuestAddress world, std::uint32_t count)
		{
			const float now = static_cast<float>(WrNow() - g_wrT0);
			const GuestAddress model = WrFindModel(skeleton);
			thread_local std::vector<float> s;
			s.resize(count * 16ULL + 16);
			if (!SafeCopy(s.data(), g_base + world, 64ULL * count)) return;
			if (model) {
				const auto mm = Rd<std::array<float, 13>>(model + 0x40);
				const auto off = Rd<std::array<float, 3>>(model + 0x2D0);
				std::copy(mm.begin(), mm.end(), s.begin() + count * 16);
				std::copy(off.begin(), off.end(), s.begin() + count * 16 + 13);
			} else std::fill(s.begin() + count * 16, s.end(), NAN);
			AcquireSRWLockExclusive(&g_wrLock);
			if (g_wrState.load(std::memory_order_relaxed) != 1 || g_wrFull) { ReleaseSRWLockExclusive(&g_wrLock); return; }
			int idx = -1;
			if (const auto it = g_wrRecIndex.find(skeleton); it != g_wrRecIndex.end() && g_wrTracks[it->second].count == count) idx = it->second;
			if (idx < 0) {  // first sight (or the memory was taken by another skeleton): a new track
				idx = static_cast<int>(g_wrTracks.size());
				g_wrRecIndex[skeleton] = idx;
				auto& tr = g_wrTracks.emplace_back();
				tr.skel = skeleton, tr.count = count;
			}
			auto& tr = g_wrTracks[static_cast<std::size_t>(idx)];
			if (!tr.model && model) {
				tr.model = model;
				tr.name = ModelName(model);
			}
			if (model && !std::isfinite(tr.off0[0])) tr.off0 = { s[count * 16 + 13], s[count * 16 + 14], s[count * 16 + 15] };
			const auto store = [&](const float* data, float at) {
				const std::size_t bytes = (count * 16ULL + 16) * 4;
				const std::size_t was = g_wrBuf.size();
				g_wrBuf.resize(was + bytes);
				std::memcpy(g_wrBuf.data() + was, data, bytes);
				tr.t.push_back(at);
				tr.at.push_back(g_wrSize);
				g_wrSize += bytes;
			};
			if (!tr.t.empty() && now - tr.t.back() < 0.004F) {  // (solved twice in one game update: the later one counts)
				tr.lastSeen = now;
			} else if (!tr.last.empty() && std::memcmp(tr.last.data(), s.data(), s.size() * 4) == 0) {
				tr.skipped = true;  // unchanged (a tree, a door)
				tr.lastSeen = now;
			} else {
				if (tr.skipped && !tr.last.empty()) store(tr.last.data(), tr.lastSeen);  // (still until then: no slide from the old sample)
				store(s.data(), now);
				tr.last.assign(s.begin(), s.end());
				tr.skipped = false;
				tr.lastSeen = now;
			}
			if (g_wrSize > kWrMaxBytes) g_wrFull = true;
			ReleaseSRWLockExclusive(&g_wrLock);
		}
		// playing, after the game's solve of one skeleton (a game thread)
		bool WrItemJump(const WrTrack& tr, const float* a, const float* c);
		// a character recorded only as a path (off the game's camera all through the take, a villager walking behind Link): its own live
		// pose, last solved by the game, turned and moved onto the path. Kept here so it can be drawn every frame from that pose, not only
		// on the rare frames the game solves it (the per-frame driver folded such characters away, so they vanished).
		struct WrLiveBase { std::vector<float> j; std::array<float, 4> have{}; std::array<float, 3> sphere{}; };
		std::mutex g_wrBaseMutex;
		std::unordered_map<GuestAddress, WrLiveBase> g_wrBase;
		void WrPathPose(float* m, std::uint32_t count, const std::array<float, 4>& have, const std::array<float, 4>& want, const std::array<float, 3>& o)
		{
			const float px = have[0] - o[0], pz = have[2] - o[2];  // pivot: the live actor, in joint space
			const float ang = std::isfinite(want[3]) && std::isfinite(have[3]) ? want[3] - have[3] : 0.0F;
			const float cs = std::cos(ang), sn = std::sin(ang);
			for (std::uint32_t j = 0; j < count; ++j, m += 16) {
				for (int c = 0; c < 3; ++c) {
					const float x = m[c * 4], z = m[c * 4 + 2];
					m[c * 4] = x * cs + z * sn, m[c * 4 + 2] = -x * sn + z * cs;
				}
				const float x = m[12] - px, z = m[14] - pz;
				m[12] = px + x * cs + z * sn + (want[0] - have[0]);
				m[13] += want[1] - have[1];
				m[14] = pz - x * sn + z * cs + (want[2] - have[2]);
			}
		}
		// distance walked along a track's path up to a_t (metres)
		float WrPathDist(const WrTrack& tr, double a_t)
		{
			if (tr.pd.empty()) return 0.0F;
			auto it = std::upper_bound(tr.pt.begin(), tr.pt.end(), static_cast<float>(a_t));
			if (it == tr.pt.begin()) return 0.0F;
			const std::size_t i = static_cast<std::size_t>(it - tr.pt.begin()) - 1;
			if (i + 1 >= tr.pt.size()) return tr.pd.back();
			const float w = std::clamp(static_cast<float>((a_t - tr.pt[i]) / std::max(1e-4F, tr.pt[i + 1] - tr.pt[i])), 0.0F, 1.0F);
			return tr.pd[i] + (tr.pd[i + 1] - tr.pd[i]) * w;
		}
		std::atomic<bool> g_wrLoops{ true };  // hk wr loops 0|1
		// A character the game did not animate during part of the take (off its camera) slid along its path frozen in one pose (the user
		// 2026-12-04: Cucco wings not flapping, the village man). Its own recorded joints from the moments it WAS animated are searched for a
		// stretch whose last pose matches its first (root-relative, turned to its facing): played over and over there, it walks / idles with
		// its own animation. A guess at what it did off camera, built only from its own recording (ESTIMATE: thresholds below).
		void WrFindLoops(WrTrack& tr)
		{
			tr.loopMove = tr.loopStill = {};
			tr.pd.assign(tr.pt.size(), 0.0F);
			for (std::size_t i = 1; i < tr.pt.size(); ++i) {
				const auto& a = tr.pp[i - 1];
				const auto& b = tr.pp[i];
				tr.pd[i] = tr.pd[i - 1] + std::hypot(b[0] - a[0], b[2] - a[2]);
			}
			if (tr.pt.size() < 4 || tr.t.size() < 12 || tr.count < 2 || WrIsItem(tr.name)) return;
			// features: up to 20 joints, root-relative, turned by the path's facing at that moment
			const std::uint32_t nj = std::min<std::uint32_t>(20, tr.count - 1);
			const std::size_t n = tr.t.size();
			std::vector<float> f(n * nj * 3ULL, NAN);
			std::vector<char> ok(n, 0);
			for (std::size_t i = 0; i < n; ++i) {
				const float* d = WrData(tr, i);
				std::array<float, 4> pl{};
				if (!d || !WrTrackPlace(tr, tr.t[i], pl)) continue;
				const float yaw = std::isfinite(pl[3]) ? pl[3] : 0.0F, cs = std::cos(-yaw), sn = std::sin(-yaw);
				for (std::uint32_t k = 0; k < nj; ++k) {
					const std::uint32_t j = 1 + k * (tr.count - 1) / nj;
					const float x = d[j * 16 + 12] - d[12], y = d[j * 16 + 13] - d[13], z = d[j * 16 + 14] - d[14];
					float* o = f.data() + (i * nj + k) * 3ULL;
					o[0] = x * cs + z * sn, o[1] = y, o[2] = -x * sn + z * cs;
				}
				ok[i] = 1;
			}
			const auto dist = [&](std::size_t i, std::size_t j) {
				float sum = 0;
				for (std::size_t k = 0; k < nj * 3ULL; ++k) { const float e = f[i * nj * 3ULL + k] - f[j * nj * 3ULL + k]; sum += e * e; }
				return std::sqrt(sum / static_cast<float>(nj));
			};
			// (ESTIMATES: walking above 0.4 m/s, standing under 0.15; a stretch of 0.5-2.5 s walking, 1-4 s standing; joints within 4 cm rms)
			float bestMove = 0.04F, bestStill = 0.04F;
			std::size_t runStart = 0;
			for (std::size_t i = 0; i < n; ++i) {
				if (!ok[i] || (i > 0 && (tr.t[i] - tr.t[i - 1] >= 0.25F || !ok[i - 1]))) runStart = i;
				if (!ok[i]) continue;
				for (std::size_t a = runStart; a + 3 < i; ++a) {
					const float len = tr.t[i] - tr.t[a];
					if (len < 0.5F) break;
					if (len > 4.0F) continue;
					const float sp = (WrPathDist(tr, tr.t[i]) - WrPathDist(tr, tr.t[a])) / len;
					const bool move = sp > 0.4F && len <= 2.5F, still = sp < 0.15F && len >= 1.0F;
					if (!move && !still) continue;
					const float e = dist(a, i);
					if (move && e < bestMove) bestMove = e, tr.loopMove = { a, i, sp };
					if (still && e < bestStill) {
						// (a stretch in which it hardly moved at all is no idle: it was standing still, already held right)
						float spread = 0;
						for (std::size_t k = a + 1; k <= i; ++k) spread = std::max(spread, dist(a, k));
						if (spread > 0.01F) bestStill = e, tr.loopStill = { a, i, sp };
					}
				}
			}
		}
		// the pose for a_T from one of the track's loops, turned and moved onto the path place a_want; joints relative to the live model's
		// origin a_nowOff. a_centre: the model's culling-sphere centre moved the same way. False when the track has no fitting loop.
		bool WrLoopPose(const WrTrack& tr, double a_T, const std::array<float, 4>& a_want, const std::array<float, 3>& a_nowOff, std::vector<float>& a_out, std::array<float, 3>& a_centre)
		{
			if (!g_wrLoops.load(std::memory_order_relaxed) || tr.pd.empty()) return false;
			const float sp = (WrPathDist(tr, a_T + 0.25) - WrPathDist(tr, a_T - 0.25)) / 0.5F;
			const auto& L = sp >= 0.25F ? tr.loopMove : tr.loopStill;
			if (L.b <= L.a || L.b >= tr.t.size()) return false;
			const float len = tr.t[L.b] - tr.t[L.a];
			// walking: the phase follows the distance walked (feet keep pace with the path); standing: the clock
			const double run = sp >= 0.25F && L.speed > 0.05F ? WrPathDist(tr, a_T) / L.speed : a_T;
			const float ph = tr.t[L.a] + static_cast<float>(std::fmod(std::max(0.0, run), static_cast<double>(len)));
			auto it = std::upper_bound(tr.t.begin() + static_cast<std::ptrdiff_t>(L.a), tr.t.begin() + static_cast<std::ptrdiff_t>(L.b) + 1, ph);
			std::size_t i = static_cast<std::size_t>(it - tr.t.begin());
			i = i > L.a ? i - 1 : L.a;
			if (i >= L.b) i = L.b - 1;
			const float* a = WrData(tr, i);
			const float* c = WrData(tr, i + 1);
			if (!a || !c) return false;
			const float w = std::clamp((ph - tr.t[i]) / std::max(1e-4F, tr.t[i + 1] - tr.t[i]), 0.0F, 1.0F);
			std::array<float, 4> have{}, have2{};
			if (!WrTrackPlace(tr, tr.t[i], have) || !WrTrackPlace(tr, tr.t[i + 1], have2)) return false;
			for (int k = 0; k < 3; ++k) have[k] += (have2[k] - have[k]) * w;
			if (std::isfinite(have[3]) && std::isfinite(have2[3])) have[3] += std::remainder(have2[3] - have[3], 6.2831853F) * w;
			const auto ra = WrOrigin(tr, a), rc = WrOrigin(tr, c);
			a_out.assign(tr.count * 16ULL, 0.0F);
			for (std::uint32_t j = 0; j < tr.count; ++j) {
				float* o = a_out.data() + j * 16ULL;
				for (int k = 0; k < 16; ++k) o[k] = a[j * 16 + k] + (c[j * 16 + k] - a[j * 16 + k]) * w;
				for (int k = 0; k < 3; ++k) {
					const float da = std::isfinite(ra[k]) ? ra[k] - a_nowOff[k] : 0.0F, dc = std::isfinite(rc[k]) ? rc[k] - a_nowOff[k] : da;
					o[12 + k] += da + (dc - da) * w;
				}
			}
			// the sphere centre (world units) as a one-joint pose through the same move
			std::array<float, 16> ctr{};
			const float* am = a + tr.count * 16ULL;
			const float* cm = c + tr.count * 16ULL;
			const bool hasC = std::isfinite(am[10]) && std::isfinite(cm[10]);
			if (hasC) for (int k = 0; k < 3; ++k) ctr[12 + k] = am[10 + k] + (cm[10 + k] - am[10 + k]) * w - a_nowOff[k];
			WrPathPose(a_out.data(), tr.count, have, a_want, a_nowOff);
			if (hasC) {
				WrPathPose(ctr.data(), 1, have, a_want, a_nowOff);
				for (int k = 0; k < 3; ++k) a_centre[k] = ctr[12 + k] + a_nowOff[k];
			} else a_centre = { NAN, NAN, NAN };
			return true;
		}
		std::atomic<std::uint64_t> g_wrLoopWrites{ 0 };
		void WrPlayOne(GuestAddress skeleton, GuestAddress world, std::uint32_t count)
		{
			AcquireSRWLockShared(&g_wrLock);
			const auto it = g_wrBind.find(skeleton);
			if (it == g_wrBind.end()) { ReleaseSRWLockShared(&g_wrLock); return; }
			const WrBound b = it->second;
			const WrTrack* tr = b.track >= 0 && static_cast<std::size_t>(b.track) < g_wrTracks.size() ? &g_wrTracks[static_cast<std::size_t>(b.track)] : nullptr;
			const double T = g_wrPlayT.load(std::memory_order_relaxed);
			thread_local std::vector<float> out;
			out.assign(count * 16ULL, 0.0F);
			bool shown = false;
			std::array<float, 13> mm{};
			bool hasMm = false;
			// a gap: the game did not animate it then (off its camera), unless the two samples are the same (it stood still)
			const auto inGap = [&](std::size_t i) {
				if (!tr || tr->pt.empty() || i + 1 >= tr->t.size() || tr->t[i + 1] - tr->t[i] < 0.5F || T - tr->t[i] < 0.25) return false;
				const float* x = WrData(*tr, i);
				const float* y = WrData(*tr, i + 1);
				return !x || !y || std::memcmp(x, y, 64ULL * tr->count) != 0;
			};
			std::size_t pi = 0;
			bool poseOk = false;
			if (tr && tr->count == count && !tr->t.empty() && T >= std::max(tr->t.front(), tr->begin) - 0.05 && T <= std::min(tr->lastSeen, tr->end) + 0.25) {
				auto ti = std::upper_bound(tr->t.begin(), tr->t.end(), static_cast<float>(T));
				pi = ti == tr->t.begin() ? 0 : static_cast<std::size_t>(ti - tr->t.begin()) - 1;
				poseOk = !inGap(pi);
			}
			if (poseOk) {
				const std::size_t i = pi;
				const float* a = WrData(*tr, i);
				const float* c = nullptr;
				float w = 0;
				if (i + 1 < tr->t.size() && tr->t[i + 1] - tr->t[i] < 0.25F && T > tr->t[i]) {
					c = WrData(*tr, i + 1);
					if (WrItemJump(*tr, a, c)) c = nullptr;
					w = std::clamp(static_cast<float>((T - tr->t[i]) / (tr->t[i + 1] - tr->t[i])), 0.0F, 1.0F);
				}
				if (a) {
					std::array<float, 3> d{};
					const auto ro = WrOrigin(*tr, a);
					if (b.model && std::isfinite(ro[0])) {
						const auto nowOff = Rd<std::array<float, 3>>(b.model + 0x2D0);
						for (int k = 0; k < 3; ++k) d[k] = ro[k] - nowOff[k];
					}
					std::array<float, 3> dc = d;
					if (c && b.model) {  // (the next sample may be past a 10 m origin step)
						const auto rc = WrOrigin(*tr, c);
						const auto nowOff = Rd<std::array<float, 3>>(b.model + 0x2D0);
						if (std::isfinite(rc[0])) for (int k = 0; k < 3; ++k) dc[k] = rc[k] - nowOff[k];
					}
					for (std::uint32_t j = 0; j < count; ++j) {
						float* o = out.data() + j * 16ULL;
						const float* x = a + j * 16ULL;
						if (c) {
							const float* y = c + j * 16ULL;
							for (int k = 0; k < 16; ++k) o[k] = x[k] + (y[k] - x[k]) * w;
							for (int k = 0; k < 3; ++k) o[12 + k] += d[k] + (dc[k] - d[k]) * w;
						} else {
							std::memcpy(o, x, 64);
							for (int k = 0; k < 3; ++k) o[12 + k] += d[k];
						}
					}
					const float* am = a + count * 16ULL;
					if (std::isfinite(am[0])) {
						for (int k = 0; k < 13; ++k) mm[k] = c && std::isfinite(c[count * 16ULL]) ? am[k] + (c[count * 16ULL + k] - am[k]) * w : am[k];
						hasMm = true;
					}
					shown = true;
				}
			}
			// no joints recorded now (off the game's camera in the take): its own recorded loop if it has one, on the recorded path
			std::array<float, 4> want{}, have{};
			std::array<float, 3> loopCtr{ NAN, NAN, NAN };
			if (!shown && tr && tr->count == count && b.model && T >= tr->begin - 0.05 && T <= tr->end + 0.1 && WrTrackPlace(*tr, T, want)) {
				std::array<float, 3> ctr{};
				if (WrLoopPose(*tr, T, want, Rd<std::array<float, 3>>(b.model + 0x2D0), out, ctr)) {
					shown = true;
					loopCtr = ctr;
					g_wrLoopWrites.fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (!shown && tr && tr->count == count && b.actor && b.model && T >= tr->begin - 0.05 && T <= tr->end + 0.1 && WrTrackPlace(*tr, T, want) && WrActorPlace(b.actor, have) && SafeCopy(out.data(), g_base + world, 64ULL * count)) {
				const auto o = Rd<std::array<float, 3>>(b.model + 0x2D0);
				{
					std::scoped_lock bl(g_wrBaseMutex);
					auto& base = g_wrBase[skeleton];
					base.j.assign(out.begin(), out.end()), base.have = have;
					SafeCopy(base.sphere.data(), g_base + b.model + 0x68, 12);
				}
				WrPathPose(out.data(), count, have, want, o);
				shown = true;
				g_wrPathWrites.fetch_add(1, std::memory_order_relaxed);
			}
			ReleaseSRWLockShared(&g_wrLock);
			if (!shown) {
				// folded away: every joint shrunk to 1/10000 at the skeleton's own root (the game's matrices stay invertible:
				// all-zero ones were followed by a crash in the game's skeleton update, lab run wr13)
				std::array<float, 3> root{};
				if (!SafeCopy(root.data(), g_base + world + 48, 12)) return;
				for (std::uint32_t j = 0; j < count; ++j) {
					float* o = out.data() + j * 16ULL;
					std::fill(o, o + 16, 0.0F);
					o[0] = o[5] = o[10] = 1e-4F, o[15] = 1.0F;
					o[12] = root[0], o[13] = root[1], o[14] = root[2];
				}
			}
			std::array<float, 3> oldRoot{}, sphere{};
			const bool haveOld = SafeCopy(oldRoot.data(), g_base + world + 48, 12) && b.model && SafeCopy(sphere.data(), g_base + b.model + 0x68, 12);
			SafeCopy(g_base + world, out.data(), 64ULL * count);
			// the model's culling sphere (+0x68 centre, world units; +0x74 radius) is worked out in the game's solve, before these joints
			// are written: it stayed where the live character really stands, and the game left the replayed one out whenever that spot
			// was off screen (Link vanished and came back while the camera followed him, lab wr76). Put on the drawn place: the recorded
			// centre for the same model, else moved by as much as the root joint moved.
			if (shown && b.model && Rd<GuestAddress>(b.model) == 0x84c28cc8 && g_wrSphere.load(std::memory_order_relaxed)) {
				std::array<float, 3> centre{ NAN, NAN, NAN };
				if (std::isfinite(loopCtr[0]) && tr && ModelName(b.model) == tr->name) centre = loopCtr;
					else if (hasMm && std::isfinite(mm[10]) && tr && ModelName(b.model) == tr->name) centre = { mm[10], mm[11], mm[12] };
				else if (haveOld) for (int k = 0; k < 3; ++k) centre[k] = sphere[k] + out[12 + k] - oldRoot[k];
				if (std::isfinite(centre[0]) && std::isfinite(centre[1]) && std::isfinite(centre[2])) Wr(b.model + 0x68, centre);
			}
			if (shown) {
				if (hasMm && b.model && g_wrWriteModel.load(std::memory_order_relaxed)) Wr(b.model + 0x40, mm);
				// a held item is drawn from its model matrix (12 floats at +0x44, translation +0x68, world units), which the game's
				// ModelBind calc writes: its joints alone left the replayed hand empty (lab wr39). Only into a model of the same name.
				else if (hasMm && b.model && tr && WrIsItem(tr->name) && g_wrItemModel.load(std::memory_order_relaxed) && Rd<GuestAddress>(b.model) == 0x84c28cc8 && ModelName(b.model) == tr->name)
					WrWriteItemModel(b.model, mm.data() + 1);
				g_wrWrites.fetch_add(1, std::memory_order_relaxed);
			} else g_wrFolds.fetch_add(1, std::memory_order_relaxed);
		}
		void WrDriveItems(int a_caller = 0);
		void WrPost(GuestAddress skeleton, std::uint32_t, std::uint32_t)
		{
			const int state = g_wrState.load(std::memory_order_relaxed);
			if (!state || !skeleton) return;
			const auto world = Rd<GuestAddress>(skeleton + 32);
			const auto count = Rd<std::uint16_t>(skeleton + 0x48);
			if (!world || !count || count > 1024) return;
			g_wrSolves.fetch_add(1, std::memory_order_relaxed);
			{
				std::scoped_lock l(g_wrSolvedMutex);
				g_wrSolvedAt[skeleton] = GetTickCount64();
				g_wrLastSolveTick.store(GetTickCount64(), std::memory_order_relaxed);
			}
			if (state == 1) WrRecord(skeleton, world, count);
			else {
				WrPlayOne(skeleton, world, count);
				// (once a frame from any solve as well: the held-item calc that drove it stops when the live Link is off the game's
				// camera, and his replayed pose then stood still while the recorded one ran on, lab wr79)
				WrDriveItems(1);
			}
		}
		// The game's ModelBind per-frame calc (guest f_83b3dea0, x0 = the bind) places a held item (Link's sword) on its holder's bone.
		// It is never one of the hooked joint solves, so the sword was missing from takes (the user 2026-12-04, lab wr33: the drawn
		// sword's world joints change every frame, "solved lately" false). After the calc its model's skeleton is treated as solved.
		std::uint8_t* ModuleSymbol(HMODULE m, const char* a_name, bool a_prefix);  // (defined further down)
		// Lab probe (test only): hook any lifted guest function by its COFF name and log its first calls: x0..x5, the guest return
		// address (x30) and a C string at each argument if one is there. hk wr probe <f_xxxxxxxx> [calls]. Four slots.
		struct WrProbe { GuestFunction orig = nullptr; std::string name, filter; std::atomic<int> left{ 0 }; std::atomic<std::uint64_t> calls{ 0 }; };
		WrProbe g_wrProbe[4];
		std::string WrProbeStr(GuestAddress a)
		{
			if (a < 0x80000000ULL || a >= kGuestSize) return {};
			char buf[48]{};
			if (!SafeCopy(buf, g_base + a, sizeof buf - 1)) return {};
			const std::size_t n = strnlen(buf, sizeof buf);
			if (n < 3 || !std::all_of(buf, buf + n, [](char ch) { return ch >= 0x20 && ch < 0x7f; })) return {};
			return std::string(buf, n);
		}
		template <int I> void HkProbe(void* context)
		{
			auto& P = g_wrProbe[I];
			const auto* x = static_cast<const GuestAddress*>(context);
			P.calls.fetch_add(1, std::memory_order_relaxed);
			if (P.left.load(std::memory_order_relaxed) > 0) {
				std::string strs;
				for (int k = 0; k < 6; ++k) {
					if (auto t = WrProbeStr(x[k]); !t.empty()) strs += std::format(" x{}=\"{}\"", k, t);
					else if (auto u = x[k] >= 0x80000000ULL && x[k] < kGuestSize ? WrProbeStr(Rd<GuestAddress>(x[k])) : std::string(); !u.empty()) strs += std::format(" [x{}]=\"{}\"", k, u);
				}
				if ((!P.filter.empty() && strs.find(P.filter) == std::string::npos) || P.left.fetch_sub(1) <= 0) { P.orig(context); return; }
				std::string stack;  // the guest frame chain: [fp] = caller fp, [fp + 8] = its return address
				for (GuestAddress fp = x[29], k = 0; k < 8 && fp > 0x1000 && fp < kGuestSize; ++k) {
					const auto ret = Rd<GuestAddress>(fp + 8);
					if (!ret) break;
					stack += std::format(" 0x{:x}", ret);
					fp = Rd<GuestAddress>(fp);
				}
				log::Info("probe {}: x0 0x{:x} x1 0x{:x} x2 0x{:x} x3 0x{:x} x4 0x{:x} x5 0x{:x} lr 0x{:x} stack{}{}", P.name, x[0], x[1], x[2], x[3], x[4], x[5], x[30], stack, strs);
			}
			P.orig(context);
		}
		constexpr void (*kProbeHooks[4])(void*) = { &HkProbe<0>, &HkProbe<1>, &HkProbe<2>, &HkProbe<3> };
		void WrProbeStart(const std::string& name, int n, const std::string& filter = {})
		{
			for (auto& P : g_wrProbe) if (P.name == name) { P.filter = filter; P.left = n; log::Info("probe {}: {} more calls logged ({} so far)", name, n, P.calls.load()); return; }
			for (int i = 0; i < 4; ++i) {
				auto& P = g_wrProbe[i];
				if (!P.name.empty()) continue;
				auto* fn = ModuleSymbol(GetModuleHandleW(nullptr), name.c_str(), false);
				if (!fn) { log::Info("probe {}: no such symbol", name); return; }
				P.name = name, P.filter = filter, P.left = n;
				if (MH_CreateHook(fn, reinterpret_cast<void*>(kProbeHooks[i]), reinterpret_cast<void**>(&P.orig)) != MH_OK || MH_EnableHook(fn) != MH_OK) { P.name.clear(); log::Info("probe {}: hook failed", name); return; }
				log::Info("probe {}: hooked at {}", name, static_cast<void*>(fn));
				return;
			}
			log::Info("probe: all four slots in use");
		}
		// Effects in takes (2026-12-04, lab wr42-wr44). Every effect an actor fires goes through the xlink emit f_8045fd50
		// (x0 = the actor's xlink instance, x1 -> the asset name, e.g. "Blur_Default" = the sword trail; called from the per-frame
		// xlink update f_804da430), which calls game::effect::EffectCallbackProcessSet::eventCreate (f_8012dae0) for an effect.
		// The same emit also fires sounds ("AttackSwing"): only emits that reached eventCreate are recorded (the take's WAV
		// already has the sounds). In playback each is fired again through the same function at its time, from Link's update.
		// Its pointers belong to the game session that recorded it: kept in <take>.emits with a session token, used only then.
		// a[1] / a[2] point into per-frame xlink memory that is reused at once (lab wr50: the re-fire never reached the by-name
		// emit with its name): the name pointer [a1] (a resource string, stable in the session) and 64 bytes at a2 are kept.
		struct WrEmitV1 { float t = 0; GuestAddress a[4]{}; char name[40]{}; GuestAddress namePtr = 0; std::uint8_t blob[64]{}; GuestAddress v0 = 0, v1 = 0; std::uint32_t kind = 0; std::uint32_t flags = 0; GuestAddress ownerSkel = 0; };  // flags 1: the copied block points into the recording thread's stack (never played again)  // ownerSkel: the skeleton of the actor that holds the user (lab wr56)  // kind 0: emit f_8045fd50 (x1 -> name), 1: keyword emit f_80460170 (x1 = name)  // v0 / v1: the instance's and its effect user's vtables when recorded
		// Effects in another game session (2026-12-05). The 64-byte block of an emit holds pointers: into the game image and boot-time
		// heap (the same in every session: e.g. 0x84994a90, 0x100a3a9710 seen in both the user's take and a lab take) and into this
		// session's heap, which belong to the emitting actor. For each session pointer the place it was found is kept: inside the
		// effect user, the actor or its components, or inside an object one of those points at (base, o1 = where that pointer is
		// stored, delta = offset into the object). In another session (or after a map load) the same path from the live actor that
		// draws the track gives the pointer again. flags 2: every session pointer was found (the emit can be translated).
		struct WrPath { std::uint8_t base = 0; std::uint8_t deep = 0; std::uint16_t o1 = 0xFFFF; std::uint16_t o2 = 0; std::uint16_t pad = 0; std::int32_t delta = 0; };  // base 0: kept, 1 user, 2 actor, 3 components, 0xFF not found; deep 1: [[base + o1] + o2] + delta (a resource the sword trail reads, lab wr145)
		struct WrEmit : WrEmitV1 { WrPath path[9]{}; std::uint64_t deref[9]{}; };  // [0..7] the block's 8-byte slots, [8] namePtr; deref: the 8 bytes each pointed at when recorded
		void WrLogOwner(GuestAddress user, const char* name);
		std::atomic<int> g_wrOwnerLogs{ 0 };
		std::mutex             g_wrEmitMutex;
		std::vector<WrEmit>    g_wrEmits;      // recording: appended; playing: the open take's (same session only)
		// the copied argument block of an emit can hold addresses on the emitting thread's stack, gone by the time it is played:
		// the game then called through stale stack data and crashed ("Equip", lab wr118). ESTIMATE of the stack's span round sp.
		bool WrBlobOnStack(const std::uint8_t* blob, std::size_t n, GuestAddress sp)
		{
			for (std::size_t k = 0; k + 8 <= n; k += 8) {
				GuestAddress v;
				std::memcpy(&v, blob + k, 8);
				if (v + 0x10000 >= sp && v < sp + 0x100000) return true;
			}
			return false;
		}
		std::size_t            g_wrEmitNext = 0;
		double                 g_wrEmitLastT = -1;
		std::atomic<bool>      g_wrEffects{ true };  // hk wr effects 0|1
		std::atomic<std::uint64_t> g_wrEmitFired{ 0 }, g_wrEmitSkipped{ 0 }, g_wrEmitMoved{ 0 };
		thread_local int       t_effectCreates = 0;
		thread_local bool      t_replayEmit = false;
		GuestFunction          g_xEmit = nullptr, g_effCreate = nullptr, g_kEmit = nullptr, g_cEmit = nullptr;
		thread_local int       t_inXEmit = 0, t_inKEmit = 0;
		std::atomic<int>       g_effHookState{ 0 };
		// (with the process's start time: Windows reuses process ids, and a take from the user's own game once matched a lab game's
		// session by its id alone, lab wr59)
		// map loads seen this session (the map's name changed or went unknown): a load frees every actor, so effects recorded before
		// it point at freed memory even in the same session (the game read a freed effect handle and crashed, lab wr111)
		std::atomic<int> g_wrMapGen{ 0 };
		int              g_wrRecGen = 0, g_wrEmitsGen = -1;
		std::uint64_t WrSessionToken(int a_gen)
		{
			FILETIME created{}, exited{}, kernel{}, user{};
			GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
			const std::uint64_t start = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
			return ((static_cast<std::uint64_t>(GetCurrentProcessId()) << 32) ^ reinterpret_cast<std::uint64_t>(g_base)) ^ (start * 0x9E3779B97F4A7C15ULL) ^
				(static_cast<std::uint64_t>(a_gen + 1) * 0xC2B2AE3D27D4EB4FULL);
		}
		// An emit's user lives at a fixed place in its actor (lab wr56): through f_8045fd50 [[components +0x58] +0x380],
		// keyword emits [[components +0x50] +0x3c8]. Returns the owner model's skeleton (0 = not found).
		GuestAddress WrUserOf(GuestAddress actor, std::uint32_t kind)
		{
			const auto comps = actor ? Rd<GuestAddress>(actor + 624) : 0;
			const auto part = comps ? Rd<GuestAddress>(comps + (kind == 1 ? 0x50 : 0x58)) : 0;
			return part ? Rd<GuestAddress>(part + (kind == 1 ? 0x3c8 : 0x380)) : 0;
		}
		GuestAddress WrEmitOwner(GuestAddress user, std::uint32_t kind, GuestAddress* a_actor = nullptr)
		{
			std::scoped_lock l(g_wrModelMutex);
			for (const auto& [m, actor] : g_wrActorAt) if (WrUserOf(actor, kind) == user) { if (a_actor) *a_actor = actor; return Rd<GuestAddress>(m + 248); }
			return 0;
		}
		// a pointer into this session's heap (ESTIMATE of the range, from the values seen: actors and effect users at 0x104..-0x105..;
		// boot-time objects at 0x100a.. were the same in two sessions; thread stacks at 0x118.. and up)
		bool WrSessionHeap(GuestAddress v) { return v >= 0x1010000000ULL && v < 0x1100000000ULL; }
		bool WrImageLike(std::uint64_t v) { return v >= 0x80000000ULL && v < 0x90000000ULL; }
		GuestAddress WrEmitSlot(const WrEmit& e, int i)
		{
			if (i == 8) return e.namePtr;
			GuestAddress v;
			std::memcpy(&v, e.blob + i * 8, 8);
			return v;
		}
		void WrSetEmitSlot(WrEmit& e, int i, GuestAddress v)
		{
			if (i == 8) e.namePtr = v;
			else std::memcpy(e.blob + i * 8, &v, 8);
		}
		// recording: where each session pointer of the block was found (see WrPath)
		void WrFindPaths(WrEmit& e, GuestAddress user, GuestAddress actor)
		{
			const GuestAddress comps = actor ? Rd<GuestAddress>(actor + 624) : 0;
			struct Obj { GuestAddress at; std::uint8_t base; std::uint16_t o1; std::uint32_t size; };
			std::vector<Obj> objs;
			const GuestAddress roots[3] = { user, actor, comps };
			const std::uint32_t sizes[3] = { 0x800, 0x1000, 0x400 };
			for (int b = 0; b < 3; ++b) if (roots[b]) objs.push_back({ roots[b], static_cast<std::uint8_t>(b + 1), 0xFFFF, sizes[b] });
			std::vector<GuestAddress> q(0x200);
			for (int b = 0; b < 3; ++b) {
				if (!roots[b] || !SafeCopy(q.data(), g_base + roots[b], sizes[b])) continue;
				for (std::uint32_t k = 0; k < sizes[b] / 8; ++k) if (WrSessionHeap(q[k])) objs.push_back({ q[k], static_cast<std::uint8_t>(b + 1), static_cast<std::uint16_t>(k * 8), 0x4000 });  // (ESTIMATE: objects up to 16 KB; the nearest start wins below)
			}
			bool all = true;
			for (int i = 0; i < 9; ++i) {
				const auto v = WrEmitSlot(e, i);
				e.deref[i] = v > 0x1000 ? Rd<std::uint64_t>(v) : 0;
				e.path[i] = {};
				if (!WrSessionHeap(v)) continue;
				e.path[i].base = 0xFF;
				GuestAddress best = ~0ULL;
				for (const auto& o : objs)
					if (v >= o.at && v < o.at + o.size && v - o.at < best) { best = v - o.at; e.path[i].base = o.base, e.path[i].o1 = o.o1, e.path[i].delta = static_cast<std::int32_t>(v - o.at); }
				if (e.path[i].base == 0xFF) {
					// two pointers deep (ESTIMATE: an object up to 256 KB, nearest start): the sword trail's [[user + 0x298] + 0x128] + 0x15ce8
					GuestAddress bestD = ~0ULL;
					std::vector<GuestAddress> r(0x80);
					for (const auto& o : objs) {
						if (o.o1 == 0xFFFF || !SafeCopy(r.data(), g_base + o.at, 0x400)) continue;
						for (std::size_t j = 0; j < 0x80; ++j)
							if (WrSessionHeap(r[j]) && v >= r[j] && v - r[j] < 0x40000 && v - r[j] < bestD) {
								bestD = v - r[j];
								e.path[i].base = o.base, e.path[i].deep = 1, e.path[i].o1 = o.o1, e.path[i].o2 = static_cast<std::uint16_t>(j * 8), e.path[i].delta = static_cast<std::int32_t>(bestD);
							}
					}
				}
				if (e.path[i].base == 0xFF) {
				all = false;
					// lab: the nearest object start two pointers deep from the user, the actor or its components (to learn where it lives)
					static std::atomic<int> logs{ 0 };
					if (logs.fetch_add(1) < 8) {
						GuestAddress bestD = ~0ULL; std::string where;
						std::vector<GuestAddress> r(0x80);
						for (const auto& o : objs) {
							if (o.o1 == 0xFFFF || !SafeCopy(r.data(), g_base + o.at, 0x400)) continue;
							for (std::size_t j = 0; j < 0x80; ++j)
								if (WrSessionHeap(r[j]) && v >= r[j] && v - r[j] < bestD) bestD = v - r[j], where = std::format("[[base {} + 0x{:x}] + 0x{:x}] + 0x{:x}", o.base, o.o1, j * 8, bestD);
						}
						log::Info("world replay: emit '{}' slot {} = 0x{:x} not found on its actor; nearest two deep: {}", WrProbeStr(e.namePtr), i, v, where.empty() ? "none" : where);
					}
				}
			}
			if (all) e.flags |= 2;
		}
		// playing: the block's session pointers again from the live actor that draws the owner's track; false if a path cannot be followed
		// or what it leads to is not the same kind of object (the 8 bytes it pointed at were an image address, e.g. a vtable: they must match)
		thread_local int t_trFail = -1;  // the slot a translation failed on (lab log)
		// a_alts: other live actors of the same model (user, actor): a stand-in sword lacks the resource its trail reads
		// ([[user + 0x298] + 0x128], lab wr148), which every copy of that model shares
		bool WrTranslate(WrEmit& e, GuestAddress user, GuestAddress actor, const std::vector<std::pair<GuestAddress, GuestAddress>>& a_alts = {})
		{
			t_trFail = -1;
			auto follow = [](const WrPath& p, GuestAddress u, GuestAddress a) -> GuestAddress {
				const GuestAddress roots[4] = { 0, u, a, a ? Rd<GuestAddress>(a + 624) : 0 };
				if (p.base > 3 || !roots[p.base]) return 0;
				auto obj = roots[p.base];
				if (p.o1 != 0xFFFF) obj = Rd<GuestAddress>(obj + p.o1);
				if (p.deep) obj = WrSessionHeap(obj) ? Rd<GuestAddress>(obj + p.o2) : 0;
				return WrSessionHeap(obj) ? obj : 0;
			};
			for (int i = 0; i < 9; ++i) {
				const auto& p = e.path[i];
				auto v = WrEmitSlot(e, i);
				if (p.base != 0) {
					auto obj = follow(p, user, actor);
					if (!obj && p.deep) for (const auto& [u, a] : a_alts) if ((obj = follow(p, u, a)) != 0) break;
					if (!obj) return t_trFail = 100 + i, false;
					v = obj + p.delta;
					WrSetEmitSlot(e, i, v);
				}
				else if (!(v >= 0x1000000000ULL && v < 0x1010000000ULL)) continue;  // (image, numbers: nothing to check)
				if (WrImageLike(e.deref[i]) && Rd<std::uint64_t>(v) != e.deref[i]) return t_trFail = 200 + i, false;
			}
			return true;
		}
		std::atomic<int> g_effLog{ 0 };  // lab: hk wr efflog <n>: every effect the game creates, with its name and caller chain
		void HkEffCreate(void* context)
		{
			++t_effectCreates;
			if (g_effLog.load(std::memory_order_relaxed) > 0 && g_effLog.fetch_sub(1) > 0) {
				const auto* x = static_cast<const GuestAddress*>(context);
				std::string stack;
				for (GuestAddress fp = x[29], k = 0; k < 8 && fp > 0x1000 && fp < kGuestSize; ++k) {
					const auto ret = Rd<GuestAddress>(fp + 8);
					if (!ret) break;
					stack += std::format(" 0x{:x}", ret);
					fp = Rd<GuestAddress>(fp);
				}
				log::Info("effect create '{}' x0 0x{:x} x1 0x{:x} lr 0x{:x} in emit {} {} stack{}", WrProbeStr(Rd<GuestAddress>(x[1])), x[0], x[1], x[30], t_inXEmit, t_inKEmit, stack);
			}
			g_effCreate(context);
		}
		// effects that belong to the game's interface, not the world (the lock-on cursor): never in a take (the user 2026-12-05)
		bool WrUiEffect(std::string_view a_name)
		{
			return a_name.starts_with("Cursor") || a_name.find("LockOn") != std::string_view::npos;
		}
		void HkXEmit(void* context)
		{
			const auto* x = static_cast<const GuestAddress*>(context);
			WrEmit e;
			for (int k = 0; k < 4; ++k) e.a[k] = x[k];
			const bool rec = g_wrState.load(std::memory_order_relaxed) == 1 && !t_replayEmit;
			if (rec) {
				e.namePtr = Rd<GuestAddress>(e.a[1]);
				e.v0 = Rd<GuestAddress>(e.a[0]);
				if (const auto u = Rd<GuestAddress>(e.a[0] + 112)) e.v1 = Rd<GuestAddress>(u);
				if (e.a[2]) SafeCopy(e.blob, g_base + e.a[2], sizeof e.blob);
				if (WrBlobOnStack(e.blob, sizeof e.blob, x[31])) e.flags |= 1;
			}
			const int before = t_effectCreates;
			++t_inXEmit;
			g_xEmit(context);
			--t_inXEmit;
			if (t_replayEmit || t_effectCreates == before || g_wrState.load(std::memory_order_relaxed) != 1) return;
			e.t = static_cast<float>(WrNow() - g_wrT0);
			const auto n = WrProbeStr(Rd<GuestAddress>(e.a[1]));
			GuestAddress ownerActor = 0;
			e.ownerSkel = WrEmitOwner(e.a[0], e.kind, &ownerActor);
			if (e.ownerSkel && !(e.flags & 1)) WrFindPaths(e, e.a[0], ownerActor);
			std::memcpy(e.name, n.data(), std::min(n.size(), sizeof e.name - 1));
			if (WrUiEffect(e.name)) return;
			std::scoped_lock l(g_wrEmitMutex);
			if (g_wrEmits.size() < 200000) g_wrEmits.push_back(e);
		}
		// keyword emits called directly (not through f_8045fd50): e.g. an enemy's death burst. x1 = the name string itself.
		// lab: which actor holds an emit's user object, and where (actor +a, components +a, or [components +a] +b)
		void WrLogOwner(GuestAddress user, const char* name)
		{
			if (g_wrOwnerLogs.fetch_add(1) >= 30) return;
			std::vector<std::pair<GuestAddress, GuestAddress>> actors;
			{
				std::scoped_lock l(g_wrModelMutex);
				actors.assign(g_wrActorAt.begin(), g_wrActorAt.end());
			}
			std::vector<GuestAddress> q(0x200);
			for (const auto& [m, actor] : actors) {
				if (SafeCopy(q.data(), g_base + actor, 0x1000))
					for (std::size_t k = 0; k < 0x200; ++k) if (q[k] == user) { log::Info("world replay: '{}' user 0x{:x} = [actor + 0x{:x}] of {}", name, user, k * 8, ModelName(m)); return; }
				const auto comps = Rd<GuestAddress>(actor + 624);
				if (!comps || !SafeCopy(q.data(), g_base + comps, 0x400)) continue;
				std::array<GuestAddress, 0x80> c{};
				std::copy_n(q.begin(), 0x80, c.begin());
				for (std::size_t k = 0; k < 0x80; ++k) {
					if (c[k] == user) { log::Info("world replay: '{}' user 0x{:x} = [comps + 0x{:x}] of {}", name, user, k * 8, ModelName(m)); return; }
					if (c[k] < 0x100000000ULL || c[k] >= kGuestSize || !SafeCopy(q.data(), g_base + c[k], 0x400)) continue;
					for (std::size_t j = 0; j < 0x80; ++j) if (q[j] == user) { log::Info("world replay: '{}' user 0x{:x} = [[comps + 0x{:x}] + 0x{:x}] of {}", name, user, k * 8, j * 8, ModelName(m)); return; }
				}
			}
			log::Info("world replay: '{}' user 0x{:x}: no owner found in {} actors", name, user, actors.size());
		}
		void HkKeyEmit(void* context)
		{
			const auto* x = static_cast<const GuestAddress*>(context);
			WrEmit e;
			for (int k = 0; k < 4; ++k) e.a[k] = x[k];
			const bool rec = !t_inXEmit && !t_replayEmit && g_wrState.load(std::memory_order_relaxed) == 1;
			if (rec) {
				e.kind = 1, e.namePtr = e.a[1], e.v0 = Rd<GuestAddress>(e.a[0]);
				if (e.a[2]) SafeCopy(e.blob, g_base + e.a[2], sizeof e.blob);
				if (WrBlobOnStack(e.blob, sizeof e.blob, x[31])) e.flags |= 1;
			}
			const int before = t_effectCreates;
			++t_inKEmit;
			g_kEmit(context);
			--t_inKEmit;
			if (!rec || t_effectCreates == before) return;
			e.t = static_cast<float>(WrNow() - g_wrT0);
			const auto n = WrProbeStr(e.namePtr);
			GuestAddress ownerActor = 0;
			e.ownerSkel = WrEmitOwner(e.a[0], e.kind, &ownerActor);
			if (e.ownerSkel && !(e.flags & 1)) WrFindPaths(e, e.a[0], ownerActor);
			std::memcpy(e.name, n.data(), std::min(n.size(), sizeof e.name - 1));
			if (WrUiEffect(e.name)) return;
			std::scoped_lock l(g_wrEmitMutex);
			if (g_wrEmits.size() < 200000) g_wrEmits.push_back(e);
		}
		// the common create below both emits (guest f_80460630: x0 user, x1 event handle, x2 optional out handle, x3 optional callback),
		// also called directly by actors' own code: a Deku Nut's flash (Flash_00), cut grass (Foliage_AdditionalBreak), most likely a
		// bomb's explosion (lab wr86 / wr96). Kept when it made an effect and was not inside one of the two emits above. kind 2.
		void HkCEmit(void* context)
		{
			const auto* x = static_cast<const GuestAddress*>(context);
			WrEmit e;
			for (int k = 0; k < 4; ++k) e.a[k] = x[k];
			const bool rec = !t_inXEmit && !t_inKEmit && !t_replayEmit && g_wrState.load(std::memory_order_relaxed) == 1;
			if (rec) {
				e.kind = 2, e.v0 = Rd<GuestAddress>(e.a[0]);
				if (e.a[1] < 0x80000000ULL || e.a[1] + sizeof e.blob > kGuestSize) e.a[1] = 0;  // (not always a pointer: 0x24f once)
				if (e.a[1]) SafeCopy(e.blob, g_base + e.a[1], sizeof e.blob);
				if (WrBlobOnStack(e.blob, sizeof e.blob, x[31])) e.flags |= 1;
				e.namePtr = e.a[1] ? Rd<GuestAddress>(e.a[1]) : 0;
			}
			const int before = t_effectCreates;
			g_cEmit(context);
			if (!rec || t_effectCreates == before || !e.a[1] || !e.namePtr) return;
			e.t = static_cast<float>(WrNow() - g_wrT0);
			GuestAddress ownerActor = 0;
			e.ownerSkel = WrEmitOwner(e.a[0], 1, &ownerActor);
			if (!e.ownerSkel) e.ownerSkel = WrEmitOwner(e.a[0], 0, &ownerActor);
			if (e.ownerSkel && !(e.flags & 1)) WrFindPaths(e, e.a[0], ownerActor);
			std::snprintf(e.name, sizeof e.name, "create 0x%llx", static_cast<unsigned long long>(e.namePtr));
			if (WrUiEffect(e.name)) return;
			std::scoped_lock l(g_wrEmitMutex);
			if (g_wrEmits.size() < 200000) g_wrEmits.push_back(e);
		}
		void WrInstallEffectHooks()
		{
			int expected = 0;
			if (!g_effHookState.compare_exchange_strong(expected, 1)) return;
			auto* exe = GetModuleHandleW(nullptr);
			auto* create = ModuleSymbol(exe, "f_8012dae0", false);
			auto* emit = ModuleSymbol(exe, "f_8045fd50", false);
			const bool ok = create && emit && MH_CreateHook(create, reinterpret_cast<void*>(&HkEffCreate), reinterpret_cast<void**>(&g_effCreate)) == MH_OK
				&& MH_CreateHook(emit, reinterpret_cast<void*>(&HkXEmit), reinterpret_cast<void**>(&g_xEmit)) == MH_OK && MH_EnableHook(create) == MH_OK && MH_EnableHook(emit) == MH_OK;
			if (ok) log::Info("world replay: effect emits hooked (effects are recorded)");
			else log::Info("world replay: no effect emit functions in this build: effects are not recorded");
			if (!ok) g_xEmit = nullptr;
			else if (auto* key = ModuleSymbol(exe, "f_80460170", false); key && MH_CreateHook(key, reinterpret_cast<void*>(&HkKeyEmit), reinterpret_cast<void**>(&g_kEmit)) == MH_OK && MH_EnableHook(key) == MH_OK)
				log::Info("world replay: keyword effect emits hooked too");
			if (g_xEmit) if (auto* ce = ModuleSymbol(exe, "f_80460630", false); ce && MH_CreateHook(ce, reinterpret_cast<void*>(&HkCEmit), reinterpret_cast<void**>(&g_cEmit)) == MH_OK && MH_EnableHook(ce) == MH_OK)
				log::Info("world replay: direct effect creates hooked too");
			g_effHookState = 2;
		}
		void WrSaveEmits(const std::filesystem::path& take)
		{
			std::vector<WrEmit> list;
			{
				std::scoped_lock l(g_wrEmitMutex);
				list = g_wrEmits;
			}
			auto f = take;
			f.replace_extension(L".emits");
			std::error_code ec;
			if (list.empty()) { std::filesystem::remove(f, ec); return; }
			std::ofstream o(f, std::ios::binary);
			const std::uint32_t magic = 0x374d4550, count = static_cast<std::uint32_t>(list.size());  // "PEM7": WrEmit with paths (0x354d4550: WrEmitV1)
			const std::uint64_t token = WrSessionToken(g_wrRecGen);
			o.write(reinterpret_cast<const char*>(&magic), 4), o.write(reinterpret_cast<const char*>(&count), 4), o.write(reinterpret_cast<const char*>(&token), 8);
			o.write(reinterpret_cast<const char*>(list.data()), static_cast<std::streamsize>(list.size() * sizeof(WrEmit)));
			std::map<std::string, int> names;
			std::size_t movable = 0;
			for (const auto& e : list) ++names[e.name], movable += (e.flags & 2) ? 1 : 0;
			std::string sum;
			for (const auto& [n, k] : names) sum += std::format(" {} x{}", n.empty() ? "?" : n, k);
			log::Info("world replay: {} effect emits saved ({} can play in another session):{}", list.size(), movable, sum);
		}
		// a take's .emits: both layouts (0x354d4550 = WrEmitV1, without paths: those never play in another session)
		bool WrReadEmits(const std::filesystem::path& take, std::vector<WrEmit>& a_list, std::uint64_t& a_token)
		{
			auto f = take;
			f.replace_extension(L".emits");
			std::ifstream in(f, std::ios::binary);
			std::uint32_t magic = 0, count = 0;
			if (!in || !in.read(reinterpret_cast<char*>(&magic), 4) || !in.read(reinterpret_cast<char*>(&count), 4) || !in.read(reinterpret_cast<char*>(&a_token), 8) || count >= 200000) return false;
			if (magic == 0x374d4550) {
				a_list.resize(count);
				if (!in.read(reinterpret_cast<char*>(a_list.data()), static_cast<std::streamsize>(count * sizeof(WrEmit)))) { a_list.clear(); return false; }
				return true;
			}
			if (magic != 0x354d4550) return false;
			std::vector<WrEmitV1> old(count);
			if (!in.read(reinterpret_cast<char*>(old.data()), static_cast<std::streamsize>(count * sizeof(WrEmitV1)))) return false;
			a_list.resize(count);
			for (std::size_t i = 0; i < count; ++i) static_cast<WrEmitV1&>(a_list[i]) = old[i], a_list[i].flags &= ~2U;
			return true;
		}
		bool g_wrEmitsSame = true;  // the open take's effects were recorded in this session and map visit (else only translated ones play)
		// keep only the emits that can be translated (another session, a map load, a reload): call with g_wrEmitMutex held
		void WrEmitsToTranslated(const char* a_why)
		{
			const auto had = g_wrEmits.size();
			std::erase_if(g_wrEmits, [](const WrEmit& e) { return !(e.flags & 2) || !e.ownerSkel; });
			if (had) log::Info("world replay: {}: {} of the take's {} effects can still play (found again on the live actors)", a_why, g_wrEmits.size(), had);
			g_wrEmitsSame = false, g_wrEmitNext = 0, g_wrEmitLastT = -1;
		}
		void WrLoadEmits(const std::filesystem::path& take)
		{
			std::vector<WrEmit> list;
			std::uint64_t token = 0;
			WrReadEmits(take, list, token);
			std::scoped_lock l(g_wrEmitMutex);
			g_wrEmits = std::move(list);
			g_wrEmitNext = 0, g_wrEmitLastT = -1, g_wrEmitsSame = true;
			g_wrEmitsGen = g_wrMapGen.load();
			if (!g_wrEmits.empty() && token != WrSessionToken(g_wrMapGen.load())) WrEmitsToTranslated("recorded in another game session or before a map load");
		}
		// from Link's update (a live guest context): fire the take's effects whose time came since the last update
		constexpr GuestAddress kEmitScratch = 0x7000000000ULL + 0x80000ULL;  // one page past the scene / bind workspaces
		int g_emitPage = 0;
		bool WrEmitScratchReady()
		{
			if (g_emitPage) return g_emitPage > 0;
			auto* page = g_base + kEmitScratch;
			MEMORY_BASIC_INFORMATION region{};
			g_emitPage = -1;
			if (VirtualQuery(page, &region, sizeof region) && region.AllocationBase == g_base && (region.State == MEM_RESERVE || (region.State == MEM_COMMIT && (region.Protect & PAGE_READWRITE))))
				g_emitPage = VirtualAlloc(page, 4096, MEM_COMMIT, PAGE_READWRITE) == page ? 1 : -1;
			if (g_emitPage < 0) log::Info("world replay: no scratch page for effects (state {:#x})", region.State);
			return g_emitPage > 0;
		}
		std::atomic<std::uint64_t> g_wrEmitCalls{ 0 };
		void WrPlayEmits(void* context)
		{
			g_wrEmitCalls.fetch_add(1, std::memory_order_relaxed);
			if (g_wrState.load(std::memory_order_relaxed) != 2 || !g_xEmit || !g_wrEffects.load(std::memory_order_relaxed)) { g_wrEmitLastT = -1; return; }
			const double T = g_wrPlayT.load(std::memory_order_relaxed);
			std::vector<WrEmit> fire;
			{
				std::scoped_lock l(g_wrEmitMutex);
				if (g_wrEmits.empty()) return;
				if (g_wrEmitLastT < 0 || T < g_wrEmitLastT - 1e-4 || T > g_wrEmitLastT + 0.5) {  // start, loop, seek: from here on
					static std::atomic<int> jumps{ 0 };
					if (g_wrEmitLastT >= 0 && jumps.fetch_add(1) < 12) log::Info("world replay: effects pick up again at {:.2f} s (last at {:.2f} s)", T, g_wrEmitLastT);
					g_wrEmitNext = static_cast<std::size_t>(std::lower_bound(g_wrEmits.begin(), g_wrEmits.end(), T, [](const WrEmit& e, double t) { return e.t < t; }) - g_wrEmits.begin());
					g_wrEmitLastT = T;
					return;
				}
				while (g_wrEmitNext < g_wrEmits.size() && g_wrEmits[g_wrEmitNext].t <= T && fire.size() < 32) fire.push_back(g_wrEmits[g_wrEmitNext++]);
				g_wrEmitLastT = T;
			}
			static std::mutex fireLock;  // (one scratch page: one firing thread at a time)
			std::scoped_lock fl(fireLock);
			for (const auto& ev : fire) {
				if (!WrEmitScratchReady() || WrUiEffect(ev.name)) continue;  // (also takes recorded before the UI filter)
				if (ev.flags & 1) {
					if (g_wrEmitSkipped.fetch_add(1) < 12) log::Info("world replay: effect '{}' at {:.2f} s skipped: its arguments were on the recording thread's stack", ev.name, ev.t);
					continue;
				}
				// a direct create (kind 2) only in the session that recorded it: its block was not made by the emit calls the pointer search
				// understands, and one fired in a new game session crashed the user's game (2026-12-06, 'create 0x7fd2b6cd70' at 7.39 s
				// of his take: read of guest address 0 in longshot-game.exe+0x904895B)
				if (ev.kind == 2 && !g_wrEmitsSame) {
					if (g_wrEmitSkipped.fetch_add(1) < 12) log::Info("world replay: effect '{}' at {:.2f} s skipped: a direct create from another game session", ev.name, ev.t);
					continue;
				}
				// the owner's track drawn by a live actor (also a stand-in for a killed enemy): its user now
				WrEmit e = ev;
				bool translated = false;
				static std::atomic<int> seen{ 0 };
				if (seen.fetch_add(1) < 24) log::Info("world replay: effect '{}' at {:.2f} s is due (flags {}, same session {})", e.name, e.t, e.flags, g_wrEmitsSame);
				if (e.flags & 2) {
					// the block's pointers found again from that actor (works in any session)
					GuestAddress actor = 0;
					AcquireSRWLockShared(&g_wrLock);
					int track = -1;
					for (std::size_t i = 0; i < g_wrTracks.size(); ++i) if (g_wrTracks[i].skel == e.ownerSkel) { track = static_cast<int>(i); break; }
					if (track >= 0) for (const auto& [skel, b] : g_wrBind) if (b.track == track && b.actor) { actor = b.actor; break; }
					ReleaseSRWLockShared(&g_wrLock);
					GuestAddress user = WrUserOf(actor, e.kind == 2 ? 1 : e.kind);
					if (e.kind == 2 && (!user || Rd<GuestAddress>(user) != e.v0)) user = WrUserOf(actor, 0);
					std::vector<std::pair<GuestAddress, GuestAddress>> alts;
					if (track >= 0 && user) {
						std::string name;
						AcquireSRWLockShared(&g_wrLock);
						if (track < static_cast<int>(g_wrTracks.size())) name = g_wrTracks[track].name;
						ReleaseSRWLockShared(&g_wrLock);
						std::scoped_lock ml(g_wrModelMutex);
						for (const auto& [m, a] : g_wrActorAt)
							if (a != actor && alts.size() < 8 && ModelName(m) == name) if (const auto u = WrUserOf(a, e.kind == 2 ? 1 : e.kind); u && Rd<GuestAddress>(u) == e.v0) alts.emplace_back(u, a);
					}
					if (user && Rd<GuestAddress>(user) == e.v0 && WrTranslate(e, user, actor, alts)) {
						if (user != e.a[0] && g_wrEmitMoved.fetch_add(1) < 12) log::Info("world replay: effect '{}' at {:.2f} s goes to the actor drawing it now (pointers found again)", e.name, e.t);
						e.a[0] = user, translated = true;
					}
					else {
						if (!g_wrEmitsSame && g_wrEmitSkipped.fetch_add(1) < 12) log::Info("world replay: effect '{}' at {:.2f} s skipped: {} (user {}, slot {})", e.name, e.t, actor ? "its pointers were not found on the actor drawing it" : "no live actor draws its owner now", user ? (Rd<GuestAddress>(user) == e.v0 ? "ok" : "other kind") : "none", t_trFail);
						e = ev;  // (same session: as recorded, below)
					}
					}
					if (!translated && !g_wrEmitsSame) continue;
					if (!translated && e.ownerSkel) {
					GuestAddress actor = 0;
					AcquireSRWLockShared(&g_wrLock);
					int track = -1;
					for (std::size_t i = 0; i < g_wrTracks.size(); ++i) if (g_wrTracks[i].skel == e.ownerSkel) { track = static_cast<int>(i); break; }
					if (track >= 0) for (const auto& [skel, b] : g_wrBind) if (b.track == track && b.actor) { actor = b.actor; break; }
					ReleaseSRWLockShared(&g_wrLock);
					GuestAddress user = WrUserOf(actor, e.kind == 2 ? 1 : e.kind);
					if (e.kind == 2 && (!user || Rd<GuestAddress>(user) != e.v0)) user = WrUserOf(actor, 0);
					if (user && user != e.a[0] && Rd<GuestAddress>(user) == e.v0) {
						e.a[0] = user;
						if (g_wrEmitMoved.fetch_add(1) < 12) log::Info("world replay: effect '{}' at {:.2f} s goes to the actor drawing it now", e.name, e.t);
					}
				}
				// the actor may be gone (a killed enemy): fire only while the same kind of object is still there
				const auto u = e.kind == 0 ? Rd<GuestAddress>(e.a[0] + 112) : 0;
				if (!e.v0 || Rd<GuestAddress>(e.a[0]) != e.v0 || (e.kind == 0 && e.v1 && (!u || Rd<GuestAddress>(u) != e.v1)) || (e.kind == 1 && !g_kEmit) || (e.kind == 2 && !g_cEmit)) {
					if (g_wrEmitSkipped.fetch_add(1) < 12) log::Info("world replay: effect '{}' at {:.2f} s skipped: its actor is gone", e.name, e.t);
					continue;
				}
				std::array<std::uint8_t, kGuestContextSize> saved;
				std::memcpy(saved.data(), context, saved.size());
				auto* r = static_cast<GuestAddress*>(context);
				for (int k = 0; k < 4; ++k) r[k] = e.a[k];
				Wr(kEmitScratch, e.namePtr);
				SafeCopy(g_base + kEmitScratch + 16, e.blob, sizeof e.blob);
				r[1] = e.kind == 1 ? e.namePtr : kEmitScratch;
				r[2] = e.a[2] ? kEmitScratch + 16 : 0;
				if (e.kind == 2) r[1] = kEmitScratch + 16, r[2] = 0, r[3] = 0;  // (the event handle copied; no out handle, no callback)
				t_replayEmit = true;
				const int before = t_effectCreates;
				(e.kind == 1 ? g_kEmit : e.kind == 2 ? g_cEmit : g_xEmit)(context);
				const int made = t_effectCreates - before;
				t_replayEmit = false;
				std::memcpy(context, saved.data(), saved.size());
				if (g_wrEmitFired.fetch_add(1) < 12) log::Info("world replay: effect '{}' fired again at {:.2f} s ({} effect created by the game)", e.name, e.t, made);
			}
		}
		GuestFunction            g_bindCalc = nullptr;
		std::atomic<int>         g_bindCalcState{ 0 };
		std::atomic<std::uint64_t> g_bindCalls{ 0 }, g_bindHits{ 0 };
		// an item's recorded model matrix into a live model (12 floats at +0x44, translation at +0x68). Only a sword-like item keeps a
		// rotation there: for a bomb the first 9 are zeros and other values (lab wr67), and writing them made it vanish. Then only the
		// translation is written.
		// an item that jumps between two samples (the sword from the sheath to the hand in one frame) is not blended: halfway it hung in
		// the air beside Link, lab wr83. More than 30 cm between samples under 0.25 s apart (ESTIMATE; Link running moves 5 cm a sample).
		bool WrItemJump(const WrTrack& tr, const float* a, const float* c)
		{
			if (!a || !c || !WrIsItem(tr.name)) return false;
			const auto oa = WrOrigin(tr, a), oc = WrOrigin(tr, c);
			float d = 0;
			for (int k = 0; k < 3; ++k) {
				const float x = a[12 + k] + (std::isfinite(oa[k]) ? oa[k] : 0.0F), y = c[12 + k] + (std::isfinite(oc[k]) ? oc[k] : 0.0F);
				d += (x - y) * (x - y);
			}
			return d > 0.09F;
		}
		void WrWriteItemModel(GuestAddress model, const float* m12)
		{
			bool rot = true;
			for (int c = 0; c < 3 && rot; ++c) {
				const float l = m12[c * 3] * m12[c * 3] + m12[c * 3 + 1] * m12[c * 3 + 1] + m12[c * 3 + 2] * m12[c * 3 + 2];
				rot = std::isfinite(l) && l > 0.25F && l < 4.0F;
			}
			if (rot) SafeCopy(g_base + model + 0x44, m12, 48);
			else if (std::isfinite(m12[9]) && std::isfinite(m12[10]) && std::isfinite(m12[11])) SafeCopy(g_base + model + 0x68, m12 + 9, 12);
		}
		// playing, once a frame on the game thread: every item drawn from the take (a thrown bomb, a dropped arrow) gets its recorded
		// model matrix, also in frames the game does not solve it (an item is drawn from its model matrix, lab wr39; a bomb stand-in
		// the game was not animating stayed where it was spawned, the user 2026-12-04 "bomb just spawns on the ground")
		std::atomic<std::uint64_t> g_wrItemDrives{ 0 };

		std::atomic<bool>          g_wrDriveJoints{ true };
		// playing, once a frame on the game thread (from the bind-calc hook): every enemy and every thrown / held item drawn from the take
		// gets its recorded world joints (and an item its model data), also in frames the game does not solve it. Stand-in monsters are
		// held still by the monster hold (their AI killed them, fought and died while the replay was paused, the user 2026-12-04), so
		// they are never solved: this is what draws them. Before / after their moment they are folded (an item: 600 m down).
		void WrDriveItems(int a_caller)
		{
			// (two callers, each once a frame: any solve, and the held-item calc, which runs late in the frame but only now and then while
			// the live Link is off the game's camera: the carried bomb then stayed where its stand-in was spawned, lab wr81)
			static std::atomic<std::uint64_t> lastAt[3]{};
			auto& last = lastAt[std::clamp(a_caller, 0, 2)];
			const auto now = static_cast<std::uint64_t>(WrNow() * 1000.0);
			WrFoldGear();  // (every call: the game may have solved the live sword again since)
			if (!g_wrDriveItems.load(std::memory_order_relaxed) || now - last.load(std::memory_order_relaxed) < 4) return;  // (about once a frame)
			last = now;
			if (!TryAcquireSRWLockShared(&g_wrLock)) return;
			const double T = g_wrPlayT.load(std::memory_order_relaxed);
			thread_local std::vector<float> jo;
			for (const auto& [skel, b] : g_wrBind) {
				if (b.track < 0 || !b.model || static_cast<std::size_t>(b.track) >= g_wrTracks.size()) continue;
				const auto& tr = g_wrTracks[static_cast<std::size_t>(b.track)];
				// (every character too, Link included: the game only solves what its camera sees, judged from where the character
				// really is; the live Link stood 130 m away in the lab and was solved now and then, so the replayed one froze and
				// vanished between, lab wr77)
				const bool item = WrIsItem(tr.name), enemy = !item;
				if (WrIsLoot(tr.name) || tr.count == 0 || tr.count > 1024) continue;
				if (Rd<GuestAddress>(b.model) != 0x84c28cc8 || Rd<GuestAddress>(b.model + 248) != skel || Rd<std::uint16_t>(skel + 0x48) != tr.count) continue;
				const auto world = Rd<GuestAddress>(skel + 32);
				if (!world) continue;
				const bool before = tr.t.empty() || T < std::max(tr.t.front(), tr.begin) - 0.05;
				const bool after = !tr.t.empty() && T > std::min(tr.lastSeen, tr.end) + 0.25;
				// (a character there now on its recorded path but with no joints recorded at this moment: drawn on the path, not folded)
				std::array<float, 4> pathAt{};
				const bool pathNow = enemy && !tr.pt.empty() && T >= tr.begin - 0.05 && T <= tr.end + 0.1 && WrTrackPlace(tr, T, pathAt);
				if (pathNow && tr.t.empty()) {
					// (the live actor itself on the path: the game then sees it where it is drawn, solves it and plays its own walk; drawn
					// from one held pose it slid along frozen, and off the camera it was never solved at all)
					if (g_wrMoveActors.load(std::memory_order_relaxed) && b.actor && Rd<GuestAddress>(b.actor) == 0x84b45e18) Wr(b.actor + 796, std::array<float, 3>{ pathAt[0], pathAt[1], pathAt[2] });
					std::array<float, 4> have{};
					std::scoped_lock bl(g_wrBaseMutex);
					auto it = g_wrBase.find(skel);
					if (it == g_wrBase.end() && b.actor && WrActorPlace(b.actor, have)) {
						WrLiveBase nb;
						nb.j.resize(tr.count * 16ULL), nb.have = have;
						if (SafeCopy(nb.j.data(), g_base + world, 64ULL * tr.count) && SafeCopy(nb.sphere.data(), g_base + b.model + 0x68, 12)) it = g_wrBase.emplace(skel, std::move(nb)).first;
					}
					if (it != g_wrBase.end() && it->second.j.size() == tr.count * 16ULL) {
						jo = it->second.j;
						WrPathPose(jo.data(), tr.count, it->second.have, pathAt, Rd<std::array<float, 3>>(b.model + 0x2D0));
						SafeCopy(g_base + world, jo.data(), 64ULL * tr.count);
						if (g_wrSphere.load(std::memory_order_relaxed)) {
							std::array<float, 3> c{};
							for (int k = 0; k < 3; ++k) c[k] = it->second.sphere[k] + jo[12 + k] - it->second.j[12 + k];
							Wr(b.model + 0x68, c);
						}
						g_wrItemDrives.fetch_add(1, std::memory_order_relaxed);
					}
					continue;
				}
				if (enemy && (before || after) && !pathNow) {  // not there now: folded, every joint shrunk to 1/10000 at its root (as WrPlayOne folds)
					std::array<float, 3> root{};
					if (!SafeCopy(root.data(), g_base + world + 48, 12)) continue;
					jo.assign(tr.count * 16ULL, 0.0F);
					for (std::uint32_t j = 0; j < tr.count; ++j) {
						float* o = jo.data() + j * 16ULL;
						o[0] = o[5] = o[10] = 1e-4F, o[15] = 1.0F;
						o[12] = root[0], o[13] = root[1], o[14] = root[2];
					}
					SafeCopy(g_base + world, jo.data(), 64ULL * tr.count);
					continue;
				}
				if ((after && !pathNow) || tr.t.empty()) continue;
				auto ti = std::upper_bound(tr.t.begin(), tr.t.end(), static_cast<float>(T));
				const std::size_t i = after ? tr.t.size() - 1 : ti == tr.t.begin() ? 0 : static_cast<std::size_t>(ti - tr.t.begin()) - 1;
				const bool offPose = pathNow && (before || after);  // (before its first or after its last joints: that pose, moved along the path)
				const float* a = WrData(tr, i);
				if (!a) continue;
				const float* c = !offPose && i + 1 < tr.t.size() && tr.t[i + 1] - tr.t[i] < 0.25F && T > tr.t[i] ? WrData(tr, i + 1) : nullptr;
				if (WrItemJump(tr, a, c)) c = nullptr;
				const float w = c ? std::clamp(static_cast<float>((T - tr.t[i]) / (tr.t[i + 1] - tr.t[i])), 0.0F, 1.0F) : 0.0F;
				// a gap (off the game's camera in the take): its own recorded loop on the path, if it has one
				if (enemy && pathNow && !c && (offPose || (i + 1 < tr.t.size() && tr.t[i + 1] - tr.t[i] >= 0.5F && T - tr.t[i] >= 0.25 && WrData(tr, i + 1) && std::memcmp(a, WrData(tr, i + 1), 64ULL * tr.count) != 0))) {
					std::array<float, 3> ctr{};
					if (WrLoopPose(tr, T, pathAt, Rd<std::array<float, 3>>(b.model + 0x2D0), jo, ctr)) {
						SafeCopy(g_base + world, jo.data(), 64ULL * tr.count);
						if (g_wrSphere.load(std::memory_order_relaxed) && std::isfinite(ctr[0]) && ModelName(b.model) == tr.name) Wr(b.model + 0x68, ctr);
						g_wrLoopWrites.fetch_add(1, std::memory_order_relaxed);
						continue;
					}
				}
				// otherwise the last pose, moved along the recorded path
				std::array<float, 3> shift{};
				if (!c && (offPose || (i + 1 < tr.t.size() && tr.t[i + 1] - tr.t[i] >= 0.5F))) {
					std::array<float, 4> p0{}, p1{};
					if (WrTrackPlace(tr, tr.t[i], p0) && WrTrackPlace(tr, T, p1)) for (int k = 0; k < 3; ++k) shift[k] = p1[k] - p0[k];
				}
				if (item && std::isfinite(a[tr.count * 16ULL])) {
					std::array<float, 12> mm{};
					const float* am = a + tr.count * 16ULL + 1;
					const float* cm = c && std::isfinite(c[tr.count * 16ULL]) ? c + tr.count * 16ULL + 1 : nullptr;
					for (int k = 0; k < 12; ++k) mm[k] = cm ? am[k] + (cm[k] - am[k]) * w : am[k];
					// (a stand-in spawned ahead of its moment waits out of sight: 600 m down, as Hide Link; a bomb lay on the ground by
					// Link before he pulled it, the user 2026-12-04)
					if (before) mm[10] -= 600.0F;
					if (ModelName(b.model) == tr.name) {
						WrWriteItemModel(b.model, mm.data());
						// (the culling radius at +0x74 is not in the take; a driven bomb stand-in read 0 there and was never drawn, lab wr82:
						// the last good one is kept, else 1 m, ESTIMATE)
						static std::mutex rm;
						static std::unordered_map<GuestAddress, float> radius;
						const float r = Rd<float>(b.model + 0x74);
						std::scoped_lock rl(rm);
						if (std::isfinite(r) && r > 0.05F && r < 50.0F) radius[b.model] = r;
						else Wr(b.model + 0x74, radius.contains(b.model) ? radius[b.model] : 1.0F);
					}
				}
				// the joints: a bomb's mesh follows its world joints, which its physics sets again after each solve (lab wr69)
				if (!g_wrDriveJoints.load(std::memory_order_relaxed)) continue;
				jo.assign(tr.count * 16ULL, 0.0F);
				std::array<float, 3> d{};
				const auto ro = WrOrigin(tr, a);
				const auto nowOff = Rd<std::array<float, 3>>(b.model + 0x2D0);
				if (std::isfinite(ro[0])) for (int k = 0; k < 3; ++k) d[k] = ro[k] - nowOff[k];
				for (std::uint32_t j = 0; j < tr.count; ++j) {
					float* o = jo.data() + j * 16ULL;
					const float* x = a + j * 16ULL;
					const float* y = c ? c + j * 16ULL : nullptr;
					for (int k = 0; k < 16; ++k) o[k] = y ? x[k] + (y[k] - x[k]) * w : x[k];
					for (int k = 0; k < 3; ++k) o[12 + k] += d[k] + shift[k] - (before && item && k == 1 ? 600.0F : 0.0F);
				}
				SafeCopy(g_base + world, jo.data(), 64ULL * tr.count);
				// (a held enemy is never solved: its culling sphere stays where it was spawned unless put on the drawn place, lab wr76)
				if (enemy && g_wrSphere.load(std::memory_order_relaxed) && std::isfinite(a[tr.count * 16ULL]) && ModelName(b.model) == tr.name) {
					const float* am = a + tr.count * 16ULL + 10;
					const float* cm = c && std::isfinite(c[tr.count * 16ULL]) ? c + tr.count * 16ULL + 10 : nullptr;
					std::array<float, 3> centre{};
					for (int k = 0; k < 3; ++k) centre[k] = (cm ? am[k] + (cm[k] - am[k]) * w : am[k]) + shift[k];
					if (std::isfinite(centre[0]) && std::isfinite(centre[1]) && std::isfinite(centre[2])) Wr(b.model + 0x68, centre);
				}
				g_wrItemDrives.fetch_add(1, std::memory_order_relaxed);
			}
			ReleaseSRWLockShared(&g_wrLock);
		}
		void HkBindCalc(void* context)
		{
			const auto bind = static_cast<const GuestAddress*>(context)[0];
			g_bindCalc(context);
			if (g_wrState.load(std::memory_order_relaxed) == 2) WrPlayEmits(context), WrDriveItems();  // (runs every frame on the game thread with a live context: Link's own update is skipped while the free camera is up)
			// a held thing the take draws with its own copy (the live Link's own sword): this calc puts it in his hand in world space, so the
			// hide offset does not move it (it hung beside the replayed Link, lab wr138 / wr139). Folded right after it: every joint
			// shrunk to 1/10000 at its root
			if (g_wrState.load(std::memory_order_relaxed) == 2) {
				GuestAddress hm = 0;
				{
					std::scoped_lock l(g_wrModelMutex);
					if (const auto it = g_wrBindModel.find(bind); it != g_wrBindModel.end()) hm = it->second;
				}
				bool hide = false;
				if (hm) {
					std::unique_lock l(g_wrLootMutex, std::try_to_lock);
					hide = l.owns_lock() && g_wrLootHide.contains(hm);
				}
				if (hide && Rd<GuestAddress>(hm) == 0x84c28cc8) {
					const auto skel = Rd<GuestAddress>(hm + 248);
					const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
					const std::uint32_t count = skel ? Rd<std::uint16_t>(skel + 0x48) : 0;
					std::array<float, 3> root{};
					if (world && count && count <= 64 && SafeCopy(root.data(), g_base + world + 48, 12)) {
						std::array<float, 16> o{};
						o[0] = o[5] = o[10] = 1e-4F, o[15] = 1.0F;
						o[12] = root[0], o[13] = root[1], o[14] = root[2];
						for (std::uint32_t j = 0; j < count; ++j) SafeCopy(g_base + world + 64ULL * j, o.data(), 64);
					}
				}
			}
			if (!g_wrState.load(std::memory_order_relaxed) || !g_wrBindItems.load(std::memory_order_relaxed)) return;
			g_bindCalls.fetch_add(1, std::memory_order_relaxed);
			GuestAddress model = 0;
			{
				std::scoped_lock l(g_wrModelMutex);
				if (const auto it = g_wrBindModel.find(bind); it != g_wrBindModel.end()) model = it->second;
			}
			if (!model || Rd<GuestAddress>(model) != 0x84c28cc8) return;
			const auto skel = Rd<GuestAddress>(model + 248);
			if (!skel) return;
			g_bindHits.fetch_add(1, std::memory_order_relaxed);
			WrPost(skel, 0, 0);
		}
		void WrInstallBindHook()
		{
			int expected = 0;
			if (!g_bindCalcState.compare_exchange_strong(expected, 1)) return;
			if (auto* fn = ModuleSymbol(GetModuleHandleW(nullptr), "f_83b3dea0", false);
				fn && MH_CreateHook(fn, reinterpret_cast<void*>(&HkBindCalc), reinterpret_cast<void**>(&g_bindCalc)) == MH_OK && MH_EnableHook(fn) == MH_OK)
				log::Info("world replay: model bind calc hooked at {} (held items are recorded)", static_cast<void*>(fn));
			else
				g_bindCalc = nullptr, log::Info("world replay: no model bind calc in this build: held items are not recorded");
			g_bindCalcState = 2;
		}
		struct WrScope
		{
			GuestAddress  skeleton;
			std::uint32_t first, last;
			WrScope(GuestAddress s, std::uint32_t f, std::uint32_t l) : skeleton(s), first(f), last(l) {}
			void After() { WrPost(skeleton, first, last); }
		};

		// lab: who calls the solvers (hk wr solvechain <n>): the guest frame chain, to find where off-camera characters are skipped
		std::atomic<int> g_solveChain{ 0 };
		void WrLogSolveChain(int which, const GuestAddress* x)
		{
			if (g_solveChain.load(std::memory_order_relaxed) <= 0 || g_solveChain.fetch_sub(1) <= 0) return;
			std::string stack;
			for (GuestAddress fp = x[29], k = 0; k < 10 && fp > 0x1000 && fp < kGuestSize; ++k) {
				const auto ret = Rd<GuestAddress>(fp + 8);
				if (!ret) break;
				stack += std::format(" 0x{:x}", ret);
				fp = Rd<GuestAddress>(fp);
			}
			const auto m = WrFindModel(x[0]);
			log::Info("solvechain {}: skel 0x{:x} '{}' lr 0x{:x} stack{}", which, x[0], m ? ModelName(m) : std::string(), x[30], stack);
		}
		void CalculateSceneJoints(void* context)
		{
			const auto* args = static_cast<const GuestAddress*>(context);
			WrLogSolveChain(0, args);
			WrScope wr(args[0], static_cast<std::uint32_t>(args[1]), static_cast<std::uint32_t>(args[2]));
			SolveSceneJoints(context, g_calculateJoints, static_cast<std::uint32_t>(args[1]), static_cast<std::uint32_t>(args[2]), 0);
			wr.After();
			// the take's effects also from here: the held-item calc that fires them runs only while the live Link's actor is on the game's
			// camera, and the follow camera looks at the replayed Link (lab wr147: gaps of 2-6 s, the effects in them lost)
			if (g_wrState.load(std::memory_order_relaxed) == 2) WrPlayEmits(context);
			}
		// The other solvers. Three take (skeleton, parent matrix) and solve every joint; the fourth takes a range like the
		// first one and is also called by the third, so a call from inside another hooked solver is passed through.
		std::array<GuestFunction, 4> g_otherSolvers{};
		thread_local int t_inSolver = 0;
		template <std::size_t Which> void OtherSolver(void* context)
		{
			const auto original = g_otherSolvers[Which];
			if (!t_inSolver) WrLogSolveChain(static_cast<int>(Which) + 1, static_cast<const GuestAddress*>(context));
			if (t_inSolver || (!g_sceneJointEdits.load(std::memory_order_relaxed) && !g_wrState.load(std::memory_order_relaxed))) { original(context); return; }
			const auto* args = static_cast<const GuestAddress*>(context);
			std::uint32_t first = 1, last = 0;
			if (Which == 3) first = static_cast<std::uint32_t>(args[1]), last = static_cast<std::uint32_t>(args[2]);
			else if (const auto resource = args[0] ? Rd<GuestAddress>(args[0]) : 0) last = Rd<std::uint16_t>(resource + 0x38);
			++t_inSolver;
			WrScope wr(args[0], first, last);
			SolveSceneJoints(context, original, first, last, static_cast<int>(Which) + 1);
			wr.After();
			--t_inSolver;
			if (g_wrState.load(std::memory_order_relaxed) == 2) WrPlayEmits(context);
		}

		// A detour for a function that starts with `sub rsp, imm32` (48 81 EC xx xx xx xx). MinHook decodes one instruction past
		// the 5 bytes it overwrites and refuses AVX code there (its decoder has no VEX): Longshot 4.0's f_81500a80 is
		// `sub rsp, 0x3c8; vmovaps ...`. The 7-byte instruction is copied into a trampoline that jumps back to target + 7; the
		// target's first 8 bytes are replaced in one aligned store by a jmp to a relay (jmp [rip] hook) plus two nops.
		bool HookSubRspEntry(void* a_target, void* a_hook, void** a_original)
		{
			auto* t = static_cast<std::uint8_t*>(a_target);
			if (t[0] != 0x48 || t[1] != 0x81 || t[2] != 0xec || (reinterpret_cast<std::uintptr_t>(t) & 7) != 0) return false;
			std::uint8_t* mem = nullptr;
			const auto base = reinterpret_cast<std::uintptr_t>(t) & ~static_cast<std::uintptr_t>(0xffff);
			for (std::uintptr_t d = 0x10000; d < 0x70000000 && !mem; d += 0x10000) {
				if (base > d) mem = static_cast<std::uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(base - d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
				if (!mem) mem = static_cast<std::uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(base + d), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
			}
			if (!mem) return false;
			const auto put64 = [](std::uint8_t* at, std::uint64_t v) { std::memcpy(at, &v, 8); };
			std::memcpy(mem, t, 7);  // sub rsp, imm32
			mem[7] = 0xff, mem[8] = 0x25, mem[9] = mem[10] = mem[11] = mem[12] = 0;  // jmp [rip+0]
			put64(mem + 13, reinterpret_cast<std::uint64_t>(t + 7));
			std::uint8_t* relay = mem + 32;
			relay[0] = 0xff, relay[1] = 0x25, relay[2] = relay[3] = relay[4] = relay[5] = 0;
			put64(relay + 6, reinterpret_cast<std::uint64_t>(a_hook));
			FlushInstructionCache(GetCurrentProcess(), mem, 64);
			const std::int64_t rel = relay - (t + 5);
			if (rel < INT32_MIN || rel > INT32_MAX) return false;
			*a_original = mem;
			std::uint8_t patch[8];
			std::memcpy(patch, t, 8);
			patch[0] = 0xe9;
			const auto r32 = static_cast<std::int32_t>(rel);
			std::memcpy(patch + 1, &r32, 4);
			patch[5] = patch[6] = 0x90;  // (byte 7 is the next instruction's first byte, unchanged)
			DWORD old = 0;
			if (!VirtualProtect(t, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
			std::uint64_t word = 0;
			std::memcpy(&word, patch, 8);
			InterlockedExchange64(reinterpret_cast<volatile LONG64*>(t), static_cast<LONG64>(word));
			VirtualProtect(t, 8, old, &old);
			FlushInstructionCache(GetCurrentProcess(), t, 8);
			return true;
		}

		bool InstallSceneJointHook()
		{
			if (!CanEditSceneJoints()) return false;
			// All five hooks are switched on in one MH_ApplyQueued: each MH_EnableHook stops every thread of the game, and five of
			// them one after another were most of the 0.4 s the first Hide froze the game (lab run stutter2, 2026-11-29).
			// guests f_81500a80, f_81500d00, f_81500ff0, f_81501400 (Longshot v3.1.1; each checked by its first bytes)
			static const bool installed = [] {
				auto* target = reinterpret_cast<void*>(SceneFunction(kCalculateSceneJointsRva()));
				if (MH_CreateHook(target, reinterpret_cast<void*>(&CalculateSceneJoints), reinterpret_cast<void**>(&g_calculateJoints)) != MH_OK) {
					log::Info("Longshot: could not install scene joint updates");
					return false;
				}
				MH_QueueEnableHook(target);
				struct Other { std::size_t rva; std::uint8_t frame; void (*hook)(void*); };
				static const Other list[]{ { HostRva("f_81500a80", 0x9593620), 0xb8, &OtherSolver<0> }, { HostRva("f_81500d00", 0x9598070), 0xc8, &OtherSolver<1> },
					{ HostRva("f_81500ff0", 0x959da30), 0xa8, &OtherSolver<2> }, { HostRva("f_81501400", 0x136b990), 0x78, &OtherSolver<3> } };
				const auto* image = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
				std::vector<void*> others;
				for (std::size_t i = 0; i < std::size(list); ++i) {
					const std::uint8_t entry[]{ 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xec, list[i].frame };
					if (!HostCodeMatches(image, list[i].rva, entry)) {
						log::Info("Longshot: joint solver {} (rva 0x{:x}) not hooked: its code is not the expected one", i, list[i].rva);
						continue;
					}
					auto* other = reinterpret_cast<void*>(SceneFunction(list[i].rva));
					if (const auto st = MH_CreateHook(other, reinterpret_cast<void*>(list[i].hook), reinterpret_cast<void**>(&g_otherSolvers[i])); st != MH_OK) {
						if (st == MH_ERROR_UNSUPPORTED_FUNCTION && HookSubRspEntry(other, reinterpret_cast<void*>(list[i].hook), reinterpret_cast<void**>(&g_otherSolvers[i]))) {
							log::Info("Longshot: joint solver {} (rva 0x{:x}) hooked by photomode's own detour (its entry is followed by AVX code MinHook cannot copy)", i, list[i].rva);
							continue;
						}
						log::Info("Longshot: joint solver {} (rva 0x{:x}) not hooked: MinHook {}", i, list[i].rva, static_cast<int>(st));
						continue;
					}
					MH_QueueEnableHook(other);
					others.push_back(other);
				}
				if (MH_ApplyQueued() != MH_OK) {
					MH_RemoveHook(target);
					for (void* o : others) MH_RemoveHook(o);
					log::Info("Longshot: could not install scene joint updates");
					return false;
				}
				log::Info("Longshot: {} of 4 further joint solvers hooked", others.size());
				return true;
			}();
			return installed;
		}

		// Skeletons of the characters photomode spawned. A spawned Link is a whole player actor (same class, own movement), so
		// its update ran UpdatePlayerSpots too and took over the player's position, skeletons, facing and actor: the Player
		// entry then edited the spawned Link and both slots fought over one skeleton (seen in the lab: three Links all marked
		// "THE PLAYER'S"; the user: "link tends to just break a lot").
		std::array<std::atomic<GuestAddress>, 32> g_spawnedSkeletons{};
		std::atomic<unsigned> g_spawnedNext{ 0 };
		void NoteSpawnedSkeleton(GuestAddress skeleton)
		{
			if (!skeleton) return;
			for (const auto& s : g_spawnedSkeletons) if (s.load(std::memory_order_relaxed) == skeleton) return;
			g_spawnedSkeletons[g_spawnedNext.fetch_add(1) % g_spawnedSkeletons.size()].store(skeleton, std::memory_order_release);
		}
		bool IsSpawnedSkeleton(GuestAddress skeleton)
		{
			if (!skeleton) return false;
			for (const auto& s : g_spawnedSkeletons) if (s.load(std::memory_order_acquire) == skeleton) return true;
			return false;
		}
		// which way a character faces: its first model's joint 0 third column (as Link's, UpdatePlayerSpots), the adapter's yaw convention
		std::optional<float> ActorYaw(GuestAddress actor)
		{
			const auto comps = Rd<GuestAddress>(actor + 624);
			const auto mc = comps ? Rd<GuestAddress>(comps + 8) : 0;
			const auto ms = mc ? Rd<GuestAddress>(mc + 24) : 0;
			const auto ml = ms ? Rd<GuestAddress>(ms + 40) : 0;
			const auto w0 = ml ? Rd<GuestAddress>(ml) : 0;
			const auto m0 = w0 ? Rd<GuestAddress>(w0) : 0;
			const auto skel = m0 ? Rd<GuestAddress>(m0 + 248) : 0;
			const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
			if (!world) return std::nullopt;
			const auto m = Rd<JointMatrix>(world);
			const float fx = m[8], fy = m[10];
			if (!std::isfinite(fx) || !std::isfinite(fy) || std::hypot(fx, fy) < 1e-4F) return std::nullopt;
			return static_cast<float>(std::atan2(fx, fy) / kDeg);
		}
		// ---- pose bank builder: the joints of one scene character, recorded on each of its updates (about 30 a second,
		// as the lab script read them) while it plays one of the game's clips ----
		struct BankCapture
		{
			std::mutex lock;
			std::uint64_t id = 0;
			std::vector<BankBone> bones;
			std::vector<BankFrame> frames;
			ULONGLONG start = 0, last = 0;
		};
		BankCapture g_bankCap;
		std::atomic<std::uint64_t> g_bankCapId{ 0 };
		void BankCaptureTick(const SceneRequest& slot, GuestAddress skeleton)
		{
			if (!slot.applied.id || slot.applied.id != g_bankCapId.load(std::memory_order_relaxed) || slot.boneTable.empty()) return;
			const auto local = Rd<GuestAddress>(skeleton + 24);
			if (!local) return;
			const auto now = GetTickCount64();
			std::scoped_lock lock(g_bankCap.lock);
			if (g_bankCap.id != slot.applied.id || (g_bankCap.last && now - g_bankCap.last < 30) || g_bankCap.frames.size() >= 900) return;
			const auto n = slot.boneTable.size();
			if (g_bankCap.bones.size() != n) {
				g_bankCap.bones.clear();
				for (const auto& bone : slot.boneTable) g_bankCap.bones.push_back({ bone.name, bone.parent });
				g_bankCap.frames.clear();
			}
			BankFrame frame;
			frame.t = static_cast<double>(now - g_bankCap.start) / 1000.0;
			frame.m.resize(n);
			for (std::size_t i = 0; i < n; ++i) {
				const auto m = Rd<std::array<float, 16>>(local + 96 * i + 32);  // the joint's matrix in its record (lab: bank.py)
				frame.m[i] = { m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], m[12], m[13], m[14] };
			}
			g_bankCap.frames.push_back(std::move(frame));
			g_bankCap.last = now;
		}

		void SampleSceneJoints(void* context, GuestAddress event, GuestAddress actor, SceneRequest& slot)
		{
			if (!CanEditSceneJoints()) return;
			const auto component = Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 8);
			const auto models = Rd<GuestAddress>(component + 24);
			const auto list = Rd<GuestAddress>(models + 40);
			const auto model = Rd<GuestAddress>(Rd<GuestAddress>(list));
			const auto skeleton = Rd<GuestAddress>(model + 248);
			const auto vtable = Rd<GuestAddress>(model);
			// This model implementation uses the same name and local matrix layout as the verified guard.
			if (Rd<GuestAddress>(vtable + 64) != 0x80755430 || Rd<GuestAddress>(vtable + 104) != 0x80923230 ||
				!skeleton || !Rd<GuestAddress>(skeleton + 24)) {
				slot.skeleton = 0;
				slot.sharedPoseMask = 0;
				slot.sharedFaceCompatible = false;
				slot.jointPoints = {};
				return;
			}
			if (slot.skeleton == skeleton && !g_sampleSceneJoints && !slot.holdsItem && slot.applied.id != g_bankCapId.load(std::memory_order_relaxed))
				return;
			if (slot.skeleton != skeleton) {
				{  // which of the actor's models this is (a character can have several; Link's copy answered on the wrong one)
					const auto count = Rd<std::uint32_t>(models + 32);
					std::string text;
					for (std::uint32_t m = 0; m < std::min<std::uint32_t>(count ? count : 1, 12); ++m) {
						const auto wrapper = Rd<GuestAddress>(list + m * 8);
						const auto mdl = wrapper ? Rd<GuestAddress>(wrapper) : 0;
						if (!mdl) continue;
						const auto raw = Rd<std::array<char, 40>>(mdl - 0x204);
						const auto skl = Rd<GuestAddress>(mdl + 248);
						const auto res = skl ? Rd<GuestAddress>(skl) : 0;
						bool player = false;
						for (std::size_t k = 0; k < g_playerSkeletonCount.load(); ++k) player = player || g_playerSkeletons[k].load() == skl;
						text += std::format(" [{} {} skeleton 0x{:x} joints {}{}]", m, std::string(raw.data(), strnlen(raw.data(), raw.size())), skl,
							res ? Rd<std::uint16_t>(res + 0x38) : 0, player ? " = THE PLAYER'S" : "");
					}
					log::Info("Longshot: scene actor 0x{:x} (class 0x{:x}) has {} models:{}", actor, Rd<GuestAddress>(actor), count, text);
				}
				slot.skeleton = skeleton;
				if (!slot.applied.livePlayer && !slot.applied.liveActor) NoteSpawnedSkeleton(skeleton);
				const auto modelName = Rd<std::array<char, 8>>(model - 0x204);
				const bool playerModel = std::string_view(modelName.data(), 7) == "Player_";
				slot.boneTable.clear(), slot.snap.clear(), slot.held.clear(), slot.prevLocal.clear(), slot.bind.clear(), slot.restFace.clear(), slot.restBody.clear();
				slot.afterExpr = slot.afterPose = false;
				slot.playerModel = playerModel;
				slot.landed = slot.applied.livePlayer || slot.applied.liveActor != 0;  // the game's own Link stands where he is: no landing to wait for
				slot.eyeDist = 0, slot.eyeSuggest = {}, slot.eyeSuggestFor = { -1, -1, -1 }, slot.eyeSuggestValid = false;
				slot.maskedMouth = std::string_view(modelName.data()).find("Sheik") != std::string_view::npos;
				slot.snapCalls = slot.lidStable = 0;
				slot.bankBodyOk = slot.bankFaceOk = false;
				slot.blink = {}, slot.blinkOpen = { 1e9F, 1e9F }, slot.restOpen = 0, slot.blinkChanged = false, slot.blinkSeeded = false;
				slot.lidJoints = { { { -1, -1, -1, -1 }, { -1, -1, -1, -1 } } };
				if (const auto resource = Rd<GuestAddress>(skeleton); resource && Rd<std::uint32_t>(resource) == 0x4C4B5346U) {  // "FSKL"
					const auto count = Rd<std::uint16_t>(resource + 0x38);
					const auto records = Rd<GuestAddress>(resource + 0x10);
					if (records && count && count <= 512) {
						slot.boneTable.resize(count);
						// each joint's bind pose turn: Euler XYZ (R = Rz Ry Rx) at +0x3C of its record when the skeleton's flags say
						// Euler (bits 12-13 = 1; measured on every character tried: scratch/lod/bindprobe.py)
						const bool euler = ((Rd<std::uint32_t>(resource + 4) >> 12) & 3) == 1;
						if (euler) slot.bind.resize(count);
						int need = 0;
						bool lids = false, faceRoot = false;
						for (std::uint32_t b = 0; b < count; ++b) {
							auto& bone = slot.boneTable[b];
							const auto record = records + 0x58 * b;
							if (const auto text = Rd<GuestAddress>(record)) {
								const auto raw = Rd<std::array<char, 66>>(text);
								const auto length = std::min<std::size_t>(static_cast<std::uint8_t>(raw[0]) | (static_cast<std::uint8_t>(raw[1]) << 8), 63);
								bone.name.assign(raw.data() + 2, length);
							}
							bone.parent = Rd<std::int16_t>(record + 0x22);
							if (euler) {
								const auto e = Rd<std::array<float, 3>>(record + 0x3C);
								const float cx = std::cos(e[0]), sx = std::sin(e[0]), cy = std::cos(e[1]), sy = std::sin(e[1]), cz = std::cos(e[2]), sz = std::sin(e[2]);
								slot.bind[b] = { cy * cz, cy * sz, -sy,
									sx * sy * cz - cx * sz, sx * sy * sz + cx * cz, sx * cy,
									cx * sy * cz + sx * sz, cx * sy * sz - sx * cz, cx * cy };
							}
							bone.lid = bone.name.starts_with("Eyelid");
							for (int side = 0; side < 2; ++side) {
								static constexpr const char* kLid[2][4]{ { "Eyelid_Up_L", "Eyelid_Up_Mid_L", "Eyelid_Down_L", "Eyelid_Down_Mid_L" },
									{ "Eyelid_Up_R", "Eyelid_Up_Mid_R", "Eyelid_Down_R", "Eyelid_Down_Mid_R" } };
								for (int k = 0; k < 4; ++k) if (bone.name == kLid[side][k]) slot.lidJoints[static_cast<std::size_t>(side)][static_cast<std::size_t>(k)] = static_cast<int>(b);
							}
							lids = lids || bone.lid;
							if (bone.name.starts_with("Ph_")) bone.kind = kBonePhysics;
							else if (bone.name == "Face_Root") bone.kind = kBoneFace, faceRoot = true;
							for (const char* required : { "Waist", "Spine_1", "Arm_1_L", "Leg_1_L" }) need += bone.name == required;
						}
						for (int pass = 0; pass < 4; ++pass)
							for (auto& bone : slot.boneTable)
								if (bone.kind == kBoneBody && bone.parent >= 0 && bone.parent < count && slot.boneTable[static_cast<std::size_t>(bone.parent)].kind == kBoneFace)
									bone.kind = kBoneFace;
						slot.bankBodyOk = need == 4;
						slot.bankFaceOk = faceRoot && lids;
						slot.skirt = false;
						std::string physics;
						for (const auto& bone : slot.boneTable) {
							if (!playerModel && bone.name.find("Skirt") != std::string::npos) slot.skirt = true;  // (Link's tunic has "Skirt" joints: no skirt)
							if (bone.kind == kBonePhysics && bone.name.find("Eye") == std::string::npos) physics += bone.name + ' ';
						}
						slot.skirtSpine = false;
						for (const auto& bone : slot.boneTable)
							if (bone.name.find("Skirt_1") != std::string::npos) {
								// (adult Zelda: Ph_Skirt_1_* hang from Ph_Belt, which hangs from Spine_1)
								int up = bone.parent;
								for (int guard = 0; guard < 8 && up >= 0 && static_cast<std::size_t>(up) < slot.boneTable.size() && slot.boneTable[static_cast<std::size_t>(up)].name.starts_with("Ph_"); ++guard)
									up = slot.boneTable[static_cast<std::size_t>(up)].parent;
								if (up >= 0 && static_cast<std::size_t>(up) < slot.boneTable.size() && slot.boneTable[static_cast<std::size_t>(up)].name == "Spine_1") slot.skirtSpine = true;
							}
						log::Info("Longshot: scene character joints: {} in all, skirt {} (from Spine_1 {}), cloth and hair joints: {}", count, slot.skirt, slot.skirtSpine, physics);
						std::string faceNames;
						for (const auto& bone : slot.boneTable)
							if (bone.kind == kBoneFace) faceNames += bone.name + '(' + (bone.parent >= 0 && bone.parent < count ? slot.boneTable[static_cast<std::size_t>(bone.parent)].name : std::string("-")) + ") ";
						log::Info("Longshot: scene character face joints (parent): {}", faceNames);
					}
				}
				const auto findBone = [&](const char* bone) {
					const auto name = event + 0x1c0, string = event + 0x200, result = event + 0x208;
					std::array<char, 32> buffer{};
					std::snprintf(buffer.data(), buffer.size(), "%s", bone);
					Wr(name, buffer);
					Wr(string, name);
					Wr(result, UINT32_MAX);
					CallGuestFunction(context, SceneFunction(kFindSceneJointRva()), models, string, result);
					const auto indexes = Rd<std::array<std::int16_t, 2>>(result);
					return indexes[0] == 0 && indexes[1] >= 0 && indexes[1] < 4096 ? static_cast<int>(indexes[1]) : -1;
				};
				slot.jointIndices.fill(-1);
				for (std::size_t i = 0; i < kSceneJoints.size(); ++i) slot.jointIndices[i] = findBone(kSceneJoints[i].bone);
				// the character's own joints: body joints of its skeleton that no fixed slot, finger or eye list covers (not the
				// root, cloth and hair joints the game simulates, or the face)
				slot.ownJoints.clear();
				{
					const auto count = slot.boneTable.size();
					std::vector<int> slotOf(count, -1);
					for (std::size_t i = 0; i < kSceneJoints.size(); ++i)
						if (const int b = slot.jointIndices[i]; b >= 0 && static_cast<std::size_t>(b) < count) slotOf[static_cast<std::size_t>(b)] = static_cast<int>(i);
					std::string names;
					for (std::size_t b = 0; b < count && slot.ownJoints.size() < kSceneOwnJoints; ++b) {
						const auto& bone = slot.boneTable[b];
						if (slotOf[b] >= 0 || bone.kind != kBoneBody || bone.parent < 0 || bone.name.empty() || bone.name.starts_with("Finger_") ||
							bone.name.find("Eye") != std::string::npos || bone.name == "Root" || bone.name == "Face_Root" ||
							// (not the skeleton root (it sits at the waist), held-item points or the hand's finger roots: clutter round the wrist)
							bone.name == "Skl_Root" || bone.name.starts_with("Weapon") || bone.name.starts_with("Wrist_Finger") ||
							bone.name.starts_with("Toe")) continue;  // (no toe joints: the user 2026-11-29 "thats a bit excessive")
						{  // body parts only, not machinery or gear (the user 2026-11-29: "dont need joints for gears, just real body part joints"; the
						   // Beamos listed Gear Top Back ...). Names, so an ESTIMATE: the lab sweep's own-joint log lines show what is left.
							std::string lower = bone.name;
							for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
							static constexpr std::string_view kGear[]{ "gear", "armor", "armour", "belt", "bag", "pouch", "sheath", "scabbard", "sword", "shield",
								"wep", "attach", "locator", "effect", "eff_", "light", "collision", "col_", "dummy", "null", "target", "chain", "rope", "strap",
								"lid", "screw", "bolt", "pipe", "cog", "wheel", "spring", "lens", "socket", "point", "_pos", "camera", "item", "toe" };
							if (std::ranges::any_of(kGear, [&](std::string_view k) { return lower.find(k) != std::string::npos; })) continue;
						}
						// parent: the nearest joint up the chain that has a slot
						int up = bone.parent, parentSlot = -1;
						for (int guard = 0; guard < 64 && up >= 0 && static_cast<std::size_t>(up) < count && parentSlot < 0; ++guard) {
							parentSlot = slotOf[static_cast<std::size_t>(up)];
							up = slot.boneTable[static_cast<std::size_t>(up)].parent;
						}
						std::string label = bone.name;
						std::ranges::replace(label, '_', ' ');
						const auto own = kSceneJoints.size() + slot.ownJoints.size();
						slot.ownJoints.push_back({ bone.name, std::move(label), parentSlot });
						slot.jointIndices[own] = static_cast<int>(b);
						slotOf[b] = static_cast<int>(own);
						names += bone.name + ' ';
					}
					log::Info("Longshot: scene character own joints ({}): {}", slot.ownJoints.size(), names);
				}
				for (std::size_t i = 0; i < slot.faceIndices.size(); ++i) slot.faceIndices[i] = findBone(kSceneFaceBones[i].name);
				for (std::size_t i = 0; i < slot.fingerSubIndices.size(); ++i) slot.fingerSubIndices[i] = findBone(kSceneFingerSubBones[i]);
				for (std::size_t i = 0; i < slot.eyeIndices.size(); ++i) slot.eyeIndices[i] = findBone(kSceneEyeBones[i]);
				slot.sharedPoseMask = SharedPoseMask(slot.jointIndices);
				slot.sharedFaceCompatible = true;
				for (std::size_t i = 0; slot.sharedFaceCompatible && i < kRequiredFaceBones.size(); ++i)
					if (kRequiredFaceBones[i] && slot.faceIndices[i] < 0) slot.sharedFaceCompatible = false;
			}
			if (slot.holdsItem) {  // the wrists, for an item held in a hand (as drawn: the world matrices the skeleton last finished)
				slot.handValid = {};
				if (const auto hw = Rd<GuestAddress>(skeleton + 32)) {
					const auto ho = (Rd<std::uint16_t>(model + 764) & 0x100) ? Rd<std::array<float, 3>>(model + 720) : std::array<float, 3>{};
					for (int h = 0; h < 3; ++h) {
						const int index = slot.jointIndices[h == 0 ? 10 : h == 1 ? 7 : 2];  // Wrist_R, Wrist_L, Spine_2 (kSceneJoints)
						if (index < 0) continue;
						auto m = Rd<JointMatrix>(hw + 64 * index);
						// held at the palm, not the wrist joint (the user 2026-11-29: "the item now does go to hand, but isnt held properly,
						// just floats by the hand"): 60 % of the way from the wrist to the middle of the fingers' second joints
						// (Finger_*_2; ESTIMATE, where a closed hand's grip sits). Skeletons without fingers keep the wrist.
						if (h < 2) {
							double sx = 0, sy = 0, sz = 0;
							int found = 0;
							for (int f = 0; f < 5; ++f) {
								const int fi = slot.fingerSubIndices[static_cast<std::size_t>((h == 0 ? 10 : 0) + 2 * f)];
								if (fi < 0) continue;
								const auto fm = Rd<JointMatrix>(hw + 64 * fi);
								if (!std::isfinite(fm[12]) || !std::isfinite(fm[13]) || !std::isfinite(fm[14])) continue;
								sx += fm[12], sy += fm[13], sz += fm[14], ++found;
							}
							if (found > 0) {
								const double k = 0.6;
								const double px = sx / found, py = sy / found, pz = sz / found;
								// (only if the fingers are where a hand's are: within 25 cm of the wrist)
								if (std::hypot(px - m[12], py - m[13], pz - m[14]) < 0.25) {
									m[12] = static_cast<float>(m[12] + (px - m[12]) * k);
									m[13] = static_cast<float>(m[13] + (py - m[13]) * k);
									m[14] = static_cast<float>(m[14] + (pz - m[14]) * k);
								}
							}
						}
						m[12] += ho[0] + slot.liftDelta[0], m[13] += ho[1] + slot.liftDelta[1], m[14] += ho[2] + slot.liftDelta[2];  // (a raised / noclipped character: its models' offset holds the shift taken off)
						slot.hand[static_cast<std::size_t>(h)] = m;
						bool valid = std::ranges::all_of(m, [](float v) { return std::isfinite(v); });
						// (a skeleton just spawned, e.g. after a Save State load, has its world joints at the origin / unsolved for a
						// frame or two: an item placed there was taken for one that ignores its transform and never shown again
						// (lab combo1 2026-11-29: Nabooru's sword missing after a load). Only a wrist within 3 m of the character.)
						const auto& at = slot.applied.position;
						if (valid && std::isfinite(at[0]) && std::hypot(m[12] - at[0], m[13] - at[2], m[14] - at[1]) > 3.0F) {
							valid = false;
							if (slot.handFarLogs < 3 && ++slot.handFarLogs)
								log::Info("Longshot: wrist {} read at {:.2f} {:.2f} {:.2f}, {:.1f} m from the character: not used yet", h, m[12], m[13], m[14],
									std::hypot(m[12] - at[0], m[13] - at[2], m[14] - at[1]));
						}
						slot.handValid[static_cast<std::size_t>(h)] = valid;
					}
				}
			}
			BankCaptureTick(slot, skeleton);
			if (!g_sampleSceneJoints) return;
			const auto world = Rd<GuestAddress>(skeleton + 32);
			if (!world) return;
			auto offset = (Rd<std::uint16_t>(model + 764) & 0x100) ? Rd<std::array<float, 3>>(model + 720) : std::array<float, 3>{};
			offset[0] += slot.liftDelta[0], offset[1] += slot.liftDelta[1], offset[2] += slot.liftDelta[2];  // a raised / noclipped character: joints = world - offset, and its offset holds the shift taken off
			for (std::size_t i = 0; i < kSceneJointSlots; ++i) {
				const int index = slot.jointIndices[i];
				auto& point = slot.jointPoints[i];
				point = {};
				if (index < 0) continue;
				auto matrix = Rd<JointMatrix>(world + 64 * index);
				point.position = { matrix[12] + offset[0], matrix[14] + offset[2], matrix[13] + offset[1] };
				point.valid = std::ranges::all_of(point.position, [](float v) { return std::isfinite(v); });
				// Translation is measured along the joint's animated axes before its own rotation edit.
				const auto edit = EffectiveJointEdit(slot, i);
				for (int axis = 2; axis >= 0; --axis) RotateJointMatrix(matrix, axis, -edit.rotation[axis]);
				for (int axis = 0; axis < 3; ++axis) {
					const int column = 4 * axis;
					const float len = std::hypot(matrix[column], matrix[column + 1], matrix[column + 2]);
					if (len > 0.0001F && std::isfinite(len))
						point.axes[axis] = { matrix[column] / len, matrix[column + 2] / len, matrix[column + 1] / len };
				}
			}
		}

		bool PrepareSceneMemory()
		{
			if (!g_base) return false;
			if (!g_scenePageTried) {
				g_scenePageTried = true;
				auto* page = g_base + kSceneScratch;
				MEMORY_BASIC_INFORMATION region{};
				// One page in the verified build's guest reservation. Leave any existing mapping alone.
				if (VirtualQuery(page, &region, sizeof region) && region.AllocationBase == g_base) {
					// (committing again what an earlier attach committed changes nothing)
					if (region.State == MEM_RESERVE || (region.State == MEM_COMMIT && (region.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))))
						g_scenePageReady = VirtualAlloc(page, kSceneScratchBytes, MEM_COMMIT, PAGE_READWRITE) == page;
				}
				if (!g_scenePageReady) log::Info("Longshot: scene actor workspace unavailable (state={:#x}, err={})", region.State, GetLastError());
			}
			return g_scenePageReady;
		}

		std::array<std::array<float, 3>, 3> MakeActorWorldRot3x3(const SceneActor& a);

		void SubmitSceneActor(void* context, GuestAddress event, const SceneActor& actor)
		{
			Wr(event, std::array<std::uint8_t, kSceneEventSize>{});
			// ExecuteGenericRequestCreateActor's event parameters and storage for its owned request/reference.
			Wr(event + 64, event + 0x100);  // IsDeleteWhenLeave
			Wr(event + 72, event + 0x110);  // ActorName
			Wr(event + 88, event + 0x120);  // InstanceName
			Wr(event + 104, event + 0x160); // Pos
			Wr(event + 112, event + 0x170); // Rot
			Wr(event + 0x100, std::uint8_t{ 1 });
			Wr(event + 0x110, event + 0x300);
			Wr(event + 0x120, event + 0x240);
			Wr(event + 0x170, event + 0x180);
			std::array<char, 128> name{};
			std::array<char, 48> instance{};
			std::snprintf(name.data(), name.size(), "%s", SceneAssets()[static_cast<std::size_t>(actor.asset)].pack.c_str());
			std::snprintf(instance.data(), instance.size(), "PmScene_%llu", static_cast<unsigned long long>(++g_sceneSerial));
			Wr(event + 0x300, name);
			Wr(event + 0x240, instance);
			Wr(event + 0x160, std::array{ actor.position[0], actor.position[2], actor.position[1] });
			// The game's own facing only: with a Rotate X / Y / Z quaternion the rest of the turn is put on the root joint by the
			// solver (characters), so the visual yaw here would turn the body twice. An item has no solver and is spawned at its
			// plain yaw, as it always was; its tilt is written after it appears (rotPending, or its model roots). Spawning it
			// with the whole rotation was tried in the lab 2026-12-02: a loaded shield then stood at another angle than the saved one.
			const bool isItem = SceneAssets()[static_cast<std::size_t>(actor.asset)].category == SceneCategory::Item;
			const float gameYaw = isItem ? actor.yaw : ActorGameYaw(actor);
			const float c = static_cast<float>(std::cos(gameYaw * kDeg)), s = static_cast<float>(std::sin(gameYaw * kDeg));
			Wr(event + 0x180, std::array{ c, 0.0F, s, 0.0F, 1.0F, 0.0F, -s, 0.0F, c });
			CallGuestFunction(context, SceneFunction(kSceneBeginRva()), event);
		}

		void UpdateSceneAnimation(void* context, std::size_t index, GuestAddress actor, const ScenePose& clip,
			int selected, SceneAnimationPlayback& playback, bool face)
		{
			if (selected == playback.applied || !CanUseScenePresets() ||
				!Rd<GuestAddress>(Rd<GuestAddress>(Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 64) + 24) + 24)) return;
			constexpr GuestAddress workspace = kSceneScratch + kSceneScratchBytes;
			if (!g_scenePoseTried) {
				g_scenePoseTried = true;
				auto* page = g_base + workspace;
				MEMORY_BASIC_INFORMATION region{};
				if (VirtualQuery(page, &region, sizeof region) && region.AllocationBase == g_base) {
					if (region.State == MEM_RESERVE || (region.State == MEM_COMMIT && (region.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))))
						g_scenePoseReady = VirtualAlloc(page, kSceneScratchBytes, MEM_COMMIT, PAGE_READWRITE) == page;
				}
				if (!g_scenePoseReady) log::Info("Longshot: scene pose workspace unavailable");
			}
			if (!g_scenePoseReady) return;
			const auto action = workspace + index * kSceneEventSize;
			// The named AS event follows its actor context and reads the command, optional slot name and frame.
			Wr(action + 8, action + 0x60);
			Wr(action + 0x68, action + 0x70);
			Wr(action + 0x260, actor);
			Wr(action + 32, action + 0x300);
			Wr(action + 48, action + 0x308);
			Wr(action + 64, action + 0x310);
			Wr(action + 0x300, action + 0x320);
			Wr(action + 0x308, action + 0x318);
			Wr(action + 0x310, std::abs(clip.frame));
			Wr(action + 0x318, face ? std::array<char, 5>{ 'F', 'a', 'c', 'e', '\0' } : std::array<char, 5>{});
			std::array<char, 32> command{};
			std::snprintf(command.data(), command.size(), "%s", clip.command);
			Wr(action + 0x320, command);
			CallGuestFunction(context, SceneFunction(kScenePoseRva()), action);
			playback.applied = selected;
		}

		// The actor's models drawn dy higher than the game has them (game axes, y up); 0 = put their own offsets back.
		// 4x4 column-major affine helpers (m[4c + r]) for held items and shield strap solving.
		// Game JointMatrix buffers are 3x4 affine matrices padded to 16 floats (row 3 is [0, 0, 0, 0], not [0, 0, 0, 1]),
		// so treat both operands as affine with implicit bottom row [0, 0, 0, 1].
		JointMatrix AffMul(const JointMatrix& a, const JointMatrix& b)
		{
			JointMatrix o{};
			for (int c = 0; c < 3; ++c)
				for (int r = 0; r < 3; ++r)
					o[4 * c + r] = a[r] * b[4 * c] + a[4 + r] * b[4 * c + 1] + a[8 + r] * b[4 * c + 2];
			for (int r = 0; r < 3; ++r)
				o[12 + r] = a[r] * b[12] + a[4 + r] * b[13] + a[8 + r] * b[14] + a[12 + r];
			o[15] = 1.0F;
			return o;
		}
		std::optional<JointMatrix> AffInv(const JointMatrix& m)
		{
			const double a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], i = m[10];
			const double det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
			if (!std::isfinite(det) || std::abs(det) < 1e-12) return std::nullopt;
			const double R[9]{ (e * i - f * h) / det, (c * h - b * i) / det, (b * f - c * e) / det, (f * g - d * i) / det, (a * i - c * g) / det,
				(c * d - a * f) / det, (d * h - e * g) / det, (b * g - a * h) / det, (a * e - b * d) / det };  // row-major inverse
			JointMatrix o{};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c) o[4 * c + r] = static_cast<float>(R[3 * r + c]);
			for (int r = 0; r < 3; ++r) o[12 + r] = static_cast<float>(-(R[3 * r] * m[12] + R[3 * r + 1] * m[13] + R[3 * r + 2] * m[14]));
			o[15] = 1;
			return o;
		}
		// An item with no transform part held in a hand: each of its models' root joint gets the local matrix that puts the
		// model's root at want (world, guest axes, offsets included). The game never updates joint 0 itself (see the hold code),
		// so world root = base * local root, with base measured once from the game's own world / local root when the hold starts.
		// NOT verified in game (2026-11-28): if the game doesn't redraw items from their root joint, the item stays put.
		// Held items bound the game's own way (the user 2026-11-30: "the way link/adult link equip their items... use that for our
		// other characters"): the item's ModelBind component is bound to the holder's Weapon_R / Weapon_L bone, as Link's sword
		// is, so it sits where the game puts held things, with no frame of lag. Layout and calls as Longshot's mod API attach()
		// (branch mod-api, game-core/src/attach.rs + layout/attach.rs): components +0x18 = ModelBind (vtable 0x84c81350), +0x38
		// resolved bone (0xffff = not found), +0x78 parent handle, +0x80 parent id (u32 max = unbound); a 0x90-byte request to
		// f_808b01e0, a link set by f_802dc440, cleared by f_80980340. Anything off: the wrist-follow is used instead.
		constexpr GuestAddress kModelBindVtable = 0x84c81350, kLinkClassAt = 0x84c9e270;
		constexpr GuestAddress kBindScratch = kSceneScratch + 2 * kSceneScratchBytes;  // a 0x100 block per scene slot
		bool g_bindPageTried = false, g_bindPageReady = false;
		GuestAddress ModelBindOf(GuestAddress actor)
		{
			const auto comps = actor ? Rd<GuestAddress>(actor + 0x270) : 0;
			const auto mb = comps ? Rd<GuestAddress>(comps + 0x18) : 0;
			return mb && Rd<GuestAddress>(mb) == kModelBindVtable ? mb : 0;
		}
		bool GameBindReady()
		{
			if (!g_base || !HostRva("f_808b01e0", 0) || !HostRva("f_80980340", 0) || !HostRva("f_802dc440", 0)) return false;
			if (!g_bindPageTried) {
				g_bindPageTried = true;
				auto* page = g_base + kBindScratch;
				MEMORY_BASIC_INFORMATION region{};
				if (VirtualQuery(page, &region, sizeof region) && region.AllocationBase == g_base &&
					(region.State == MEM_RESERVE || (region.State == MEM_COMMIT && (region.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)))))
					g_bindPageReady = VirtualAlloc(page, 0x1000 * ((kMaxSceneActors * 0x100 + 0xfff) / 0x1000), MEM_COMMIT, PAGE_READWRITE) == page;
				if (!g_bindPageReady) log::Info("Longshot: item bind workspace unavailable: held items follow the wrist");
			}
			return g_bindPageReady;
		}
		void GameUnbindItem(void* context, GuestAddress child, SceneRequest& slot)
		{
			if (slot.bindState == 1)
				if (const auto mb = ModelBindOf(child); mb && Rd<std::uint32_t>(mb + 0x80) == slot.bindParentId && Rd<GuestAddress>(mb + 0x78) == slot.bindParentHandle) {
					CallGuestFunction(context, SceneFunction(HostRva("f_80980340", 0)), mb);
					log::Info("Longshot: {} let go of (game bind cleared)", SceneAssets()[slot.applied.asset].pack);
				}
			slot.bindState = 0, slot.bindChecks = 0, slot.bindKey = 0;
		}
		// true = bound (now or before); false = use the wrist-follow
		bool GameBindItem(void* context, std::size_t index, GuestAddress child, GuestAddress parent, const SceneRequest& holder, int hand,
			const SceneActor& target, SceneRequest& slot)
		{
			const std::array<float, 6> grip{ target.holdOffset[0], target.holdOffset[1], target.holdOffset[2], target.holdTurn[0], target.holdTurn[1], target.holdTurn[2] };
			const int key = static_cast<int>(target.heldBy) * 4 + hand;
			if (slot.bindState == 1 && (slot.bindKey != key || slot.bindGrip != grip)) GameUnbindItem(context, child, slot);  // other hand / holder / grip: bound again
			if (slot.bindState == -1 && slot.bindKey != key) slot.bindState = 0;
			if (slot.bindState == -1) return false;
			const char* bone = hand ? "Weapon_L" : "Weapon_R";
			if (slot.bindState == 1) {
				const auto mb = ModelBindOf(child);
				if (!mb || Rd<std::uint32_t>(mb + 0x80) != slot.bindParentId) { slot.bindState = 0; return false; }  // the game dropped it
				if (slot.bindChecks == 1 || slot.bindChecks == 15) {
					const auto at = Rd<std::array<float, 3>>(child + 796);
					const auto& m = holder.hand[static_cast<std::size_t>(hand)];
					log::Info("Longshot: {} bind check: bone index {}, item at {:.2f} {:.2f} {:.2f}, holder's wrist at {:.2f} {:.2f} {:.2f} (valid {})",
						SceneAssets()[slot.applied.asset].pack, Rd<std::uint16_t>(mb + 0x38), at[0], at[1], at[2], m[12], m[13], m[14], holder.handValid[static_cast<std::size_t>(hand)]);
				}
				if (slot.bindChecks > 0 && --slot.bindChecks == 0 && Rd<std::uint16_t>(mb + 0x38) == 0xffff) {
					log::Info("Longshot: {}: the holder has no {} bone the game can find: follows the wrist", SceneAssets()[slot.applied.asset].pack, bone);
					GameUnbindItem(context, child, slot);
					slot.bindState = -1, slot.bindKey = key;
					return false;
				}
				return true;
			}
			const auto refuse = [&](const char* why) {
				log::Info("Longshot: {} can't be bound to the hand the game's way ({}): follows the wrist", SceneAssets()[slot.applied.asset].pack, why);
				slot.bindState = -1, slot.bindKey = key;
				return false;
			};
			if (!g_gameBind.load(std::memory_order_relaxed) || hand == 2) return false;
			if (!GameBindReady()) return refuse("no workspace or game functions");
			if (!holder.boneTable.empty() && std::ranges::none_of(holder.boneTable, [bone](const SlotBone& b) { return b.name == bone; }))
				return refuse(hand ? "no Weapon_L bone" : "no Weapon_R bone");
			const auto mb = ModelBindOf(child);
			if (!mb) return refuse("no ModelBind component");
			if (!parent) return false;  // holder is still spawning (e.g. Save State load): retry on the next tick without giving up on game bind
			if (Rd<GuestAddress>(parent) != 0x84b45e18) return refuse("holder not found");
			const auto parentId = Rd<std::uint32_t>(parent + 0x18);
			const auto parentHandle = Rd<GuestAddress>(parent + 0x1b0);
			const auto linkClass = Rd<GuestAddress>(kLinkClassAt);
			if (!linkClass || !parentHandle) return refuse("no link class / holder handle");
			if (Rd<std::uint32_t>(mb + 0x80) != 0xffffffffU) CallGuestFunction(context, SceneFunction(HostRva("f_80980340", 0)), mb);  // bound elsewhere: clear first
			const GuestAddress b = kBindScratch + index * 0x100, link = b + 0xa0;
			Wr(b, std::array<std::uint8_t, 0x100>{});
			Wr(link, linkClass + 0x10);
			Wr(link + 0x10, 0xffffffffU);
			std::array<char, 16> name{};
			std::snprintf(name.data(), name.size(), "%s", bone);
			Wr(b + 0xc0, name);
			const auto set = CallGuestFunction(context, SceneFunction(HostRva("f_802dc440", 0)), link, parent);
			if (!(set & 1) || Rd<std::uint32_t>(link + 0x10) != parentId) return refuse("the game refused the holder link");
			// the grip: GRIP TURN about the bone's own x, y, z, then GRIP SHIFT (cm) in the bone's axes (3x4, rows)
			std::array<std::array<double, 3>, 3> r{ { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } } };  // r[c] = column c
			for (int axis = 0; axis < 3; ++axis) {
				const double deg = grip[3 + axis];
				if (std::abs(deg) < 1e-6) continue;
				const double co = std::cos(deg * kDeg), si = std::sin(deg * kDeg);
				const int a = (axis + 1) % 3, c2 = (axis + 2) % 3;
				const auto ca = r[a], cb = r[c2];
				for (int k = 0; k < 3; ++k) r[a][k] = ca[k] * co + cb[k] * si, r[c2][k] = cb[k] * co - ca[k] * si;
			}
			std::array<float, 12> offset{};
			for (int row = 0; row < 3; ++row) {
				for (int c = 0; c < 3; ++c) offset[row * 4 + c] = static_cast<float>(r[c][row]);
				offset[row * 4 + 3] = grip[row] * 0.01F;
			}
			const float nan = std::numeric_limits<float>::quiet_NaN();
			Wr(b + 0x08, link);
			Wr(b + 0x10, linkClass + 0x10);
			Wr(b + 0x20, 0xffffffffU);
			Wr(b + 0x24, 1U);
			Wr(b + 0x28, b + 0xc0);
			Wr(b + 0x30, std::uint8_t{ 1 });
			Wr(b + 0x38, 0U);  // Follow: the bone's position and turn
			Wr(b + 0x3c, std::uint8_t{ 1 });
			Wr(b + 0x3d, std::uint8_t{ 1 });
			Wr(b + 0x40, offset);
			Wr(b + 0x70, nan);
			Wr(b + 0x7c, nan);
			Wr(b + 0x88, std::uint8_t{ 1 });
			Wr(b + 0x8c, nan);
			CallGuestFunction(context, SceneFunction(HostRva("f_808b01e0", 0)), mb, b);
			if (Rd<std::uint32_t>(mb + 0x80) != parentId || Rd<GuestAddress>(mb + 0x78) != parentHandle) return refuse("the game refused the bind");
			slot.bindState = 1, slot.bindChecks = 20, slot.bindKey = key, slot.bindGrip = grip;
			slot.bindParentId = parentId, slot.bindParentHandle = parentHandle;
			if (g_frozen.load()) AllowFrozenUpdates(400);
			log::Info("Longshot: {} bound to the {} bone of scene id {} the game's way", SceneAssets()[slot.applied.asset].pack, bone, target.heldBy);
			return true;
		}

		// Full 3x3 rotation matrix in game axes (X right, Y up, Z forward): R_y(yaw) * R_z(roll) * R_x(pitch),
		// stored as 3 column vectors r[0], r[1], r[2]. At pitch=roll=0, matches the existing yaw matrix {c,0,-s / 0,1,0 / s,0,c}.
		std::array<std::array<float, 3>, 3> MakeWorldRot3x3(float yawDeg, float pitchDeg, float rollDeg)
		{
			const double cy = std::cos(yawDeg * kDeg), sy = std::sin(yawDeg * kDeg);
			std::array<std::array<double, 3>, 3> r{ { { cy, 0.0, -sy }, { 0.0, 1.0, 0.0 }, { sy, 0.0, cy } } };
			auto turn = [&r](int axis, double deg) {
				if (std::abs(deg) < 1e-6) return;
				const double co = std::cos(deg * kDeg), si = std::sin(deg * kDeg);
				const int a = (axis + 1) % 3, b = (axis + 2) % 3;
				const auto ca = r[a], cb = r[b];
				for (int k = 0; k < 3; ++k) r[a][k] = ca[k] * co + cb[k] * si, r[b][k] = cb[k] * co - ca[k] * si;
			};
			turn(2, rollDeg);
			turn(0, pitchDeg);
			std::array<std::array<float, 3>, 3> out{};
			for (int c = 0; c < 3; ++c)
				for (int k = 0; k < 3; ++k) out[c][k] = static_cast<float>(r[c][k]);
			return out;
		}

		std::array<std::array<float, 3>, 3> MakeActorWorldRot3x3(const SceneActor& a)
		{
			if (a.hasRotQuat) {
				const auto q = QuatNorm(QuatMul(QuatAxisAngle(0.0F, 1.0F, 0.0F, a.rotBaseYaw), a.rotQuat));
				return QuatToMat3(q);
			}
			return MakeWorldRot3x3(a.yaw, a.pitch, a.roll);
		}

		void HoldItemRoots(GuestAddress actor, SceneRequest& slot, const JointMatrix& want)
		{
			constexpr GuestAddress kModelClass = 0x84c28cc8;
			const auto comps = Rd<GuestAddress>(actor + 624);
			const auto modelComp = comps ? Rd<GuestAddress>(comps + 8) : 0;
			const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
			const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
			if (!list) return;
			const auto count = Rd<std::uint32_t>(models + 32);
			const std::uint32_t n = (count > 0 && count <= 64) ? count : 1u;
			std::optional<JointMatrix> invW0;
			for (std::uint32_t mi = 0; mi < n; ++mi) {
				const auto wrapper = Rd<GuestAddress>(list + mi * 8ULL);
				const auto m = wrapper ? Rd<GuestAddress>(wrapper) : 0;
				if (!m || Rd<GuestAddress>(m) != kModelClass) continue;
				const auto skel = Rd<GuestAddress>(m + 248);
				const auto local = skel ? Rd<GuestAddress>(skel + 24) : 0;
				const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
				if (!local || !world) continue;
				auto it = std::ranges::find(slot.heldRoots, m, &SceneRequest::HeldRoot::model);
				if (it == slot.heldRoots.end()) {
					SceneRequest::HeldRoot root{ m, local, Rd<std::uint32_t>(local), Rd<JointMatrix>(local + kLocalJointMatrix), {}, {}, false };
					const auto w = Rd<JointMatrix>(world);
					const auto inv = AffInv(root.local);
					if (!inv || !std::ranges::all_of(w, [](float v) { return std::isfinite(v); })) continue;
					root.base = AffMul(w, *inv);
					if (slot.heldRoots.empty()) {
						invW0 = AffInv(w);
					} else {
						if (!invW0) {
							// Recover model 0's rest world transform = base * local
							invW0 = AffInv(AffMul(slot.heldRoots.front().base, slot.heldRoots.front().local));
						}
						if (invW0) {
							const auto rel = AffMul(*invW0, w);
							if (std::ranges::all_of(rel, [](float v) { return std::isfinite(v); })) root.rel = rel, root.hasRel = true;
						}
					}
					slot.heldRoots.push_back(root), it = slot.heldRoots.end() - 1;
					const auto name = Rd<std::array<char, 24>>(m - 0x204);
					log::Info("Longshot: held item model {} 0x{:x}: root world {:.2f} {:.2f} {:.2f}, local {:.2f} {:.2f} {:.2f}{}", std::string_view(name.data(), strnlen(name.data(), name.size())),
						m, w[12], w[13], w[14], root.local[12], root.local[13], root.local[14], root.hasRel ? " (relative to part 0)" : "");
				}
				// Preserve multi-part relative transform (e.g., Treasure Chest lid relative to chest base) so parts never detach
				auto target = it->hasRel ? AffMul(want, it->rel) : want;
				if (Rd<std::uint16_t>(m + 764) & 0x100) {
					const auto o = Rd<std::array<float, 3>>(m + 720);
					target[12] -= o[0], target[13] -= o[1], target[14] -= o[2];
				}
				const auto binv = AffInv(it->base);
				if (!binv) continue;
				const auto l = AffMul(*binv, target);
				if (!std::ranges::all_of(l, [](float v) { return std::isfinite(v); })) continue;
				Wr(local, it->flags & 0xf0ffffffU);
				Wr(local + kLocalJointMatrix, l);
				// a static or root-moved model: write world[0] AND propagate FK to child bones (e.g. chest lid bone 1) so
				// multi-bone props stay rigidly attached with zero detaching or stuttering
				if (slot.rootPlaced || slot.useRoots) {
					Wr(world, target);
					const auto resource = Rd<GuestAddress>(skel);
					if (resource && Rd<std::uint32_t>(resource) == 0x4C4B5346U) {
						const auto bones = Rd<std::uint16_t>(resource + 0x38);
						const auto records = Rd<GuestAddress>(resource + 0x10);
						if (records && bones > 1 && bones <= 64) {
							for (std::uint32_t b = 1; b < bones; ++b) {
								const auto parent = Rd<std::int16_t>(records + 0x58 * b + 0x22);
								if (parent < 0 || static_cast<std::uint32_t>(parent) >= b) continue;
								const auto pw = Rd<JointMatrix>(world + 64ULL * static_cast<std::uint32_t>(parent));
								const auto bl = Rd<JointMatrix>(local + kLocalJointStride * b + kLocalJointMatrix);
								const auto bw = AffMul(pw, bl);
								if (std::ranges::all_of(bw, [](float v) { return std::isfinite(v); })) Wr(world + 64ULL * b, bw);
							}
						}
					}
				}
				if (slot.heldRootLogs < 4 && ++slot.heldRootLogs) {  // did the game draw it there? (world root a frame later)
					const auto w = Rd<JointMatrix>(world);
					log::Info("Longshot: held item root: wanted {:.2f} {:.2f} {:.2f}, the game's world root {:.2f} {:.2f} {:.2f}", target[12], target[13], target[14], w[12], w[13], w[14]);
				}
			}
		}
		// shields: the arm strap joint (ArmStrap) is never solved after the spawn, so its world matrix stays where the shield
		// spawned and the strap's vertices stretch from there into one or two long poles (lab shield1 2026-11-29; the user "shields
		// still broken: two poles under it, one long pole when raised"). Solved here every update: world = parent world * local.
		void FixShieldStrap(GuestAddress actor, SceneRequest& slot)
		{
			constexpr GuestAddress kModelClass = 0x84c28cc8;
			const auto comps = Rd<GuestAddress>(actor + 624);
			const auto modelComp = comps ? Rd<GuestAddress>(comps + 8) : 0;
			const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
			const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
			if (!list) return;
			const auto count = Rd<std::uint32_t>(models + 32);
			const std::uint32_t n = (count > 0 && count <= 64) ? count : 1u;
			for (std::uint32_t mi = 0; mi < n; ++mi) {
				const auto wrapper = Rd<GuestAddress>(list + mi * 8ULL);
				const auto m = wrapper ? Rd<GuestAddress>(wrapper) : 0;
				if (!m || Rd<GuestAddress>(m) != kModelClass) continue;
				const auto skel = Rd<GuestAddress>(m + 248);
				const auto resource = skel ? Rd<GuestAddress>(skel) : 0;
				const auto local = skel ? Rd<GuestAddress>(skel + 24) : 0;
				const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
				if (!resource || !local || !world || Rd<std::uint32_t>(resource) != 0x4C4B5346U) continue;
				const auto bones = Rd<std::uint16_t>(resource + 0x38);
				const auto records = Rd<GuestAddress>(resource + 0x10);
				if (!records || !bones || bones > 64) continue;
				for (std::uint32_t b = 1; b < bones; ++b) {
					const auto record = records + 0x58 * b;
					const auto text = Rd<GuestAddress>(record);
					if (!text) continue;
					const auto raw = Rd<std::array<char, 12>>(text);
					if (static_cast<std::uint8_t>(raw[0]) < 8 || std::string_view(raw.data() + 2, 8) != "ArmStrap") continue;
					const auto parent = Rd<std::int16_t>(record + 0x22);
					if (parent < 0 || static_cast<std::uint32_t>(parent) >= bones) continue;
					const auto pw = Rd<JointMatrix>(world + 64ULL * static_cast<std::uint32_t>(parent));
					const auto l = Rd<JointMatrix>(local + kLocalJointStride * b + kLocalJointMatrix);
					const int mode = g_strapFix.load(std::memory_order_relaxed);
					JointMatrix w = AffMul(pw, l);
					if (mode == 2) {
						w = {};
						w[12] = pw[12], w[13] = pw[13], w[14] = pw[14], w[15] = 1.0F;
					}
					if (!std::ranges::all_of(w, [](float v) { return std::isfinite(v); })) continue;
					RegisterShieldStrap(skel, b, static_cast<std::uint32_t>(parent));
					if (slot.strapLogs < 3 && ++slot.strapLogs) {
						const auto old = Rd<JointMatrix>(world + 64ULL * b);
						log::Info("Longshot: shield strap joint {} (parent {}): world was {:.2f} {:.2f} {:.2f}, solved {:.2f} {:.2f} {:.2f}, parent {:.2f} {:.2f} {:.2f}",
							b, parent, old[12], old[13], old[14], w[12], w[13], w[14], pw[12], pw[13], pw[14]);
					}
					if (mode > 0) Wr(world + 64ULL * b, w);
				}
			}
		}
		void ReleaseItemRoots(SceneRequest& slot)
		{
			for (const auto& r : slot.heldRoots) {
				if (Rd<GuestAddress>(r.model) != 0x84c28cc8) continue;
				Wr(r.joint, r.flags);
				Wr(r.joint + kLocalJointMatrix, r.local);
			}
			slot.heldRoots.clear(), slot.heldRootLogs = 0;
		}

		void LiftActorModels3D(GuestAddress actor, SceneRequest& slot, std::array<float, 3> delta)
		{
			constexpr GuestAddress kModelClass = 0x84c28cc8;
			constexpr std::uint16_t kUseOffset = 0x100;
			if ((delta[0] == 0.0F && delta[1] == 0.0F && delta[2] == 0.0F) || !actor) {
				for (const auto& e : slot.lift) {
					if (!actor || Rd<GuestAddress>(e.model) != kModelClass) continue;
					Wr(e.model + 720, e.base);
					const auto f = Rd<std::uint16_t>(e.model + 764);
					Wr(e.model + 764, static_cast<std::uint16_t>((e.flags & kUseOffset) ? (f | kUseOffset) : (f & ~kUseOffset)));
				}
				slot.lift.clear(), slot.liftItems.clear(), slot.liftDelta = {}, slot.liftScanAt = 0;
				return;
			}
			const auto comps = Rd<GuestAddress>(actor + 624);
			const auto modelComp = comps ? Rd<GuestAddress>(comps + 8) : 0;
			const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
			const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
			if (!list) return;
			const auto count = Rd<std::uint32_t>(models + 32);
			const std::uint32_t n = (count > 0 && count <= 64) ? count : 1u;
			for (std::uint32_t mi = 0; mi < n + slot.liftItems.size(); ++mi) {
				const auto wrapper = mi < n ? Rd<GuestAddress>(list + mi * 8ULL) : 0;
				const auto m = mi < n ? (wrapper ? Rd<GuestAddress>(wrapper) : 0) : slot.liftItems[mi - n];
				if (!m || Rd<GuestAddress>(m) != kModelClass) continue;
				const auto flags = Rd<std::uint16_t>(m + 764);
				const auto now = (flags & kUseOffset) ? Rd<std::array<float, 3>>(m + 720) : std::array<float, 3>{};
				auto it = std::ranges::find(slot.lift, m, &SceneRequest::LiftModel::model);
				if (it == slot.lift.end()) {
					slot.lift.push_back({ m, flags, now, {} }), it = slot.lift.end() - 1;
					const auto name = Rd<std::array<char, 24>>(m - 0x204);
					log::Info("Longshot: lift model {} 0x{:x} flags 0x{:x} offset {:.2f} {:.2f} {:.2f}", std::string_view(name.data(), strnlen(name.data(), name.size())), m, flags, now[0], now[1], now[2]);
				}
				else if (!(flags & kUseOffset) || now != it->written) {
					// Preserve base across Hyrule Field's 10 m world-origin steps per axis
					for (int a = 0; a < 3; ++a) {
						const bool keptOurs = (it->flags & kUseOffset) && (flags & kUseOffset) && std::abs(now[a] - it->written[a]) < 1e-3F;
						if (!keptOurs) it->base[a] = now[a];
					}
					it->flags = flags;
				}
				it->written = { it->base[0] - delta[0], it->base[1] - delta[1], it->base[2] - delta[2] };
				Wr(m + 720, it->written);
				Wr(m + 764, static_cast<std::uint16_t>(flags | kUseOffset));
			}
			slot.liftDelta = delta;
		}
		void LiftActorModels(GuestAddress actor, SceneRequest& slot, float dy)
		{
			LiftActorModels3D(actor, slot, { 0.0F, dy, 0.0F });
		}

		// Where the game DRAWS the actor's feet without our offset (game axes: x, y=up, z).
		std::array<float, 3> DrawnPos(GuestAddress actor)
		{
			constexpr GuestAddress kModelClass = 0x84c28cc8;
			const auto comps = Rd<GuestAddress>(actor + 624);
			const auto modelComp = comps ? Rd<GuestAddress>(comps + 8) : 0;
			const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
			const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
			const auto wrapper = list ? Rd<GuestAddress>(list) : 0;
			const auto m = wrapper ? Rd<GuestAddress>(wrapper) : 0;
			const auto skel = (m && Rd<GuestAddress>(m) == kModelClass) ? Rd<GuestAddress>(m + 248) : 0;
			const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
			if (world) {
				const auto joint = Rd<std::array<float, 3>>(world + 48);
				const auto offset = (Rd<std::uint16_t>(m + 764) & 0x100) ? Rd<std::array<float, 3>>(m + 720) : std::array<float, 3>{};
				if (std::ranges::all_of(joint, [](float v) { return std::isfinite(v); }) &&
					std::ranges::all_of(offset, [](float v) { return std::isfinite(v); }))
					return { joint[0] + offset[0], joint[1] + offset[1], joint[2] + offset[2] };
			}
			return Rd<std::array<float, 3>>(actor + 796);
		}
		float DrawnHeight(GuestAddress actor) { return DrawnPos(actor)[1]; }

		extern GuestAddress g_naviModel;
		// A character's sword, shield and other items are models of their own outside its list: small models (up to 16 joints)
		// whose first joints are within 1.5 m of its body, as Hide Link finds them (ESTIMATE: 64 MB of guest memory either side
		// of the body model, about 9 ms). Models of other scene characters and Navi are left out. The caller holds g_sceneLock.
		void FindItemModels(GuestAddress actor, SceneRequest& slot)
		{
			constexpr GuestAddress kModelClass = 0x84c28cc8;
			const auto comps = Rd<GuestAddress>(actor + 624);
			const auto modelComp = comps ? Rd<GuestAddress>(comps + 8) : 0;
			const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
			const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
			const auto wrapper = list ? Rd<GuestAddress>(list) : 0;
			const auto bodyModel = wrapper ? Rd<GuestAddress>(wrapper) : 0;
			const auto bodySkel = bodyModel ? Rd<GuestAddress>(bodyModel + 248) : 0;
			const auto bodyWorld = bodySkel ? Rd<GuestAddress>(bodySkel + 32) : 0;
			if (!bodyWorld) return;
			const auto shiftOf = [](GuestAddress m) { return (Rd<std::uint16_t>(m + 764) & 0x100) ? Rd<std::array<float, 3>>(m + 720) : std::array<float, 3>{}; };
			auto body = Rd<JointMatrix>(bodyWorld + 64);
			auto bs = shiftOf(bodyModel);
			// (a later scan, while the body is lifted: its offset without our lift, so gear drawn since then is still "near")
			if (const auto it = std::ranges::find(slot.lift, bodyModel, &SceneRequest::LiftModel::model); it != slot.lift.end()) bs = it->base;
			const std::size_t hadItems = slot.liftItems.size();
			for (int a = 0; a < 3; ++a) body[12 + a] += bs[a];
			std::vector<std::uint64_t> buf(8192);
			const std::uint64_t lo = (bodyModel > (64ULL << 20) ? bodyModel - (64ULL << 20) : 0) & ~0xFFFFULL;
			for (std::uint64_t at = lo; at < lo + (128ULL << 20); at += 65536) {
				if (!SafeCopy(buf.data(), g_base + at, 65536)) continue;
				for (int k = 0; k < 8192; ++k) {
					if (buf[k] != kModelClass) continue;
					const auto m = at + k * 8ULL;
					if (m == g_naviModel || std::ranges::find(slot.liftItems, m) != slot.liftItems.end()) continue;
					if (std::ranges::any_of(slot.lift, [m](const SceneRequest::LiftModel& e) { return e.model == m; })) continue;
					const auto skel = Rd<GuestAddress>(m + 248);
					const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
					if (!world || std::ranges::find(g_sceneRequests, skel, &SceneRequest::skeleton) != g_sceneRequests.end()) continue;
					const auto joints = Rd<std::uint16_t>(skel + 72);
					if (joints == 0 || joints > 16) continue;
					const auto shift = shiftOf(m);
					bool close = false;
					for (int j = 0; j < 2 && j < joints && !close; ++j) {
						const auto mat = Rd<JointMatrix>(world + 64ULL * j);
						close = std::hypot(mat[12] + shift[0] - body[12], mat[13] + shift[1] - body[13], mat[14] + shift[2] - body[14]) < 1.5F;
					}
					if (close) slot.liftItems.push_back(m);
				}
			}
			// (a sword, shield, quiver and a few more: far more than this is not a character's gear but a pile of the game's spare
			// models; ESTIMATE 32)
			if (slot.liftItems.size() > 32) {
				log::Info("Longshot: {} item models near the body: not its gear (models parked by the game?), none lifted", slot.liftItems.size());
				slot.liftItems.resize(hadItems <= 32 ? hadItems : 0);  // (a later scan keeps the gear it already lifts)
			}
		}

		// A raised or noclipped character: drawn at the exact 3D position it was given, regardless of gravity or collision.
		void HoldDrawnPos(GuestAddress actor, SceneRequest& slot, std::array<float, 3> wantGame, bool full3D, std::string_view name)
		{
			const auto drawn = DrawnPos(actor);
			if (!std::ranges::all_of(drawn, [](float v) { return std::isfinite(v); }) ||
				!std::ranges::all_of(wantGame, [](float v) { return std::isfinite(v); })) return;
			const std::array<float, 3> d{ full3D ? wantGame[0] - drawn[0] : 0.0F, wantGame[1] - drawn[1], full3D ? wantGame[2] - drawn[2] : 0.0F };
			const float dist = std::hypot(d[0], d[1], d[2]);
			if (slot.lift.empty() && (dist > 25.0F || std::abs(drawn[1]) < 1e-4F)) return;
			if (slot.lift.empty() && !full3D && std::abs(d[1]) < 0.03F) return;
			if (slot.lift.empty() && full3D && dist < 0.002F) return;
			if (!slot.liftLogged) slot.liftLogged = true, log::Info("Longshot: {} visual offset ({:.2f}, {:.2f}, {:.2f}) m (game {:.2f} {:.2f} {:.2f}, wanted {:.2f} {:.2f} {:.2f})",
				name, d[0], d[1], d[2], drawn[0], drawn[1], drawn[2], wantGame[0], wantGame[1], wantGame[2]);
			const bool isItem = slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < SceneAssets().size() &&
				SceneAssets()[static_cast<std::size_t>(slot.applied.asset)].category == SceneCategory::Item;
			// (again every 10 s while the lift lasts: gear drawn or equipped later is lifted too. ESTIMATE; the scan reads 128 MB
			// of guest memory, about 9-16 ms, so not more often)
			if (const ULONGLONG scanTick = GetTickCount64(); !isItem && (slot.liftScanAt == 0 || scanTick - slot.liftScanAt > 10000)) {
				const std::size_t had = slot.liftItems.size();
				const bool firstScan = slot.liftScanAt == 0;
				slot.liftScanAt = scanTick ? scanTick : 1;
				FindItemModels(actor, slot);
				if (slot.liftItems.size() != had || (firstScan && !slot.liftItems.empty()))
					log::Info("Longshot: {} carries {} item models (lifted with it)", name, slot.liftItems.size());
			}
			LiftActorModels3D(actor, slot, (d[0] == 0.0F && d[1] == 0.0F && d[2] == 0.0F) ? std::array<float, 3>{ 0.0F, 1e-6F, 0.0F } : d);
		}
		void HoldDrawnHeight(GuestAddress actor, SceneRequest& slot, float want, std::string_view name)
		{
			HoldDrawnPos(actor, slot, { 0.0F, want, 0.0F }, false, name);
		}

		// Items the game never moves after they spawn (Item_Quiver_Large: lab runs qfind3-5, 2026-11-29: its transform call, its model
		// roots and its own position at +796 are all ignored; the copies it is drawn from are set once at spawn). They are respawned
		// at the new place instead: held ones when the hand has moved 4 cm or turned 5 degrees, at most every 0.4 s.
		struct RespawnPlace { std::array<float, 3> position{}; float yaw = 0; };
		std::unordered_map<std::uint64_t, RespawnPlace> g_respawnAt;  // scene id -> where its next spawn goes (photomode axes, Z up)
		std::unordered_map<std::uint64_t, bool> g_respawnToMove;        // scene id -> moved by respawning (kept across the respawns)
		std::unordered_map<std::uint64_t, ULONGLONG> g_respawnTime;
		std::unordered_map<std::uint64_t, RespawnPlace> g_respawnLast;  // where a held one was last spawned

		void UpdateSceneActors(void* context)
		{
			if (!TryAcquireSRWLockExclusive(&g_sceneLock)) return;
			if ((g_requestedActorCount || g_scenePageReady) && PrepareSceneMemory()) {
				const auto requested = std::span(g_requestedActors).first(g_requestedActorCount);
				bool retired = false;
				for (auto& s : g_sceneRequests)
					s.holdsItem = s.applied.id && std::ranges::any_of(requested, [&](const SceneActor& a) { return a.heldBy == s.applied.id && a.id != s.applied.id; });
				for (std::size_t i = 0; i < g_sceneRequests.size(); ++i) {
					auto& slot = g_sceneRequests[i];
					if (!slot.applied.id) continue;
					const auto event = kSceneScratch + i * kSceneEventSize;
					const auto target = std::find_if(requested.begin(), requested.end(), [&](const SceneActor& a) { return a.id == slot.applied.id; });
					if (slot.applied.livePlayer || slot.applied.liveActor) {
						// The game's own Link: nothing was spawned, so nothing is polled or removed; his pose and face go through
						// the same animation, hold and joint path as a spawned character's. Moving and turning him uses the same
						// placement call as a spawned character; where he stood is put back when the slot ends.
						// (a character the game placed, clicked in the Studio: SceneActor::liveActor, the same path)
						const auto actor = slot.applied.livePlayer ? g_livePlayerActor.load(std::memory_order_acquire) : static_cast<GuestAddress>(slot.applied.liveActor);
						const bool alive = actor && Rd<GuestAddress>(actor) == 0x84b45e18;
						const auto place = [&](const std::array<float, 4>& at) {
							if (!alive || !Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 80)) {
								static bool told = false;
								if (!told) told = true, log::Info("Longshot: the player can't be placed (no placement component)");
								return;
							}
							const float c = static_cast<float>(std::cos(at[3] * kDeg)), s = static_cast<float>(std::sin(at[3] * kDeg));
							const auto matrix = event + 0x2b0;
							Wr(matrix, std::array{ c, 0.0F, s, at[0], 0.0F, 1.0F, 0.0F, at[2], -s, 0.0F, c, at[1] });
							CallGuestFunction(context, SceneFunction(kSceneTransformRva()), actor, matrix);
						};
						if (target == requested.end() || target->livePlayer != slot.applied.livePlayer || target->liveActor != slot.applied.liveActor || !alive) {
							LiftActorModels(alive ? actor : 0, slot, 0);
							if (slot.liveOrigin && slot.liveApplied != *slot.liveOrigin) {
								place(*slot.liveOrigin);
								log::Info("Longshot: {} is put back where it stood ({:.2f} {:.2f} {:.2f}, {:.0f} degrees)", slot.applied.livePlayer ? "the player" : "the character",
									(*slot.liveOrigin)[0], (*slot.liveOrigin)[1], (*slot.liveOrigin)[2], (*slot.liveOrigin)[3]);
								if (g_frozen.load()) AllowFrozenUpdates(120);
							}
							slot = {};
							retired = true;
							continue;
						}
						// (the game's own facing: the rest of a Rotate X / Y / Z quaternion goes on the root joint in the solver)
						const std::array<float, 4> want{ target->position[0], target->position[1], target->position[2], ActorGameYaw(*target) };
						if (!slot.liveOrigin) {
							// the first update: he stands where the menu says (the menu took his place and facing from the game)
							slot.liveOrigin = want;
							slot.liveApplied = want;
						} else if (want != slot.liveApplied || target->noclip != slot.applied.noclip) {
							if (target->noclip && alive) {
								// Noclip: keep the physics capsule stationary (only turn yaw in-place if needed) and shift models in 3D
								if (want[3] != slot.liveApplied[3]) {
									const auto cur = DrawnPos(actor);
									place({ cur[0], cur[2], cur[1], want[3] });
								}
								HoldDrawnPos(actor, slot, { want[0], want[2], want[1] }, true, slot.applied.livePlayer ? "the player" : "the character");
							} else if (!slot.lift.empty() && alive) {
								const float ground = slot.liveApplied[2] - slot.liftDelta[1];
								place({ want[0], want[1], ground, want[3] });
								LiftActorModels(actor, slot, want[2] - ground == 0 ? 1e-6F : want[2] - ground);
							} else
								place(want);
							slot.liveApplied = want;
						}
						const auto origin = slot.liveOrigin;
						const auto applied = slot.liveApplied;
						slot.applied = *target;
						slot.ready = true;
						slot.liveOrigin = origin, slot.liveApplied = applied;
						if (slot.applied.livePlayer) slot.applied.yaw = g_livePlayerYaw.load(std::memory_order_relaxed);
						else if (const auto y = ActorYaw(actor)) slot.applied.yaw = *y;
						const auto& asset = SceneAssets()[slot.applied.asset];
						const int liveFace = std::clamp(slot.applied.liveFace, 0, kCommonFaceCount);
						const ULONGLONG tick = GetTickCount64();
						if (!slot.blinkAsked && slot.restOpen > 0 && !slot.snap.empty() &&
							(slot.applied.eyeClose[0] > 0 || slot.applied.eyeClose[1] > 0 || slot.applied.bankFace != 0 || slot.applied.liveFace != 0 || slot.applied.partFace[1] > 0) &&
							!(slot.blinkOpen[0] < slot.restOpen * 0.5F && slot.blinkOpen[1] < slot.restOpen * 0.5F)) {
							slot.blinkAsked = true, slot.blinkAskUntil = tick + 700;
							AllowFrozenUpdates(slot.applied.liveFace != 0 ? 2200 : 700);
							log::Info("Longshot: the player has shown no blink yet: asking his animation for one ({})", BlinkCommandFor(asset.pack));
						}
						if (liveFace && tick >= slot.blinkAskUntil && slot.face.applied > 0 && slot.face.applied != 200000 + liveFace && tick >= slot.faceResetUntil && g_faceReset.load() > 0) {
							slot.faceResetUntil = tick + static_cast<ULONGLONG>(g_faceReset.load());
							AllowFrozenUpdates(g_faceReset.load() + 2000);
						}
						if (tick < slot.blinkAskUntil)
							UpdateSceneAnimation(context, i, actor, ScenePose{ "Blink", BlinkCommandFor(asset.pack), 0 }, 300000, slot.face, true);
						else if (liveFace && tick < slot.faceResetUntil)
							UpdateSceneAnimation(context, i, actor, ScenePose{ "Default", "Face_Default", 0 }, 0, slot.face, true);
						else if (liveFace)
							UpdateSceneAnimation(context, i, actor, ScenePose{ kCommonFaces[liveFace - 1].first, FaceCommandFor(asset.pack, liveFace - 1), 0 }, 200000 + liveFace, slot.face, true);
						else if (slot.face.applied >= 200000)
							UpdateSceneAnimation(context, i, actor, ScenePose{ "Default", "Face_Default", 0 }, 0, slot.face, true);
						if (asset.jointEdits && (g_sampleSceneJoints || HasJointEdits(slot.applied) || slot.holdsItem || slot.applied.id == g_bankCapId.load(std::memory_order_relaxed)))
							SampleSceneJoints(context, event, actor, slot);
						const auto pos = Rd<std::array<float, 3>>(actor + 796);
						if (std::ranges::all_of(pos, [](float v) { return std::isfinite(v); }))
							slot.position = std::array{ pos[0] + slot.liftDelta[0], pos[2] + slot.liftDelta[2], pos[1] + slot.liftDelta[1] };
						// the game's gravity pulls a raised character back down while time runs (the user 2026-11-27: "raising link up
						// keeps dropping him back to the ground"): it is DRAWN where it was put, his sword and shield with him.
						const bool raised = slot.applied.holdHeight || (slot.liveOrigin && slot.liveApplied[2] != (*slot.liveOrigin)[2]);
						if (slot.applied.noclip) {
							HoldDrawnPos(actor, slot, { slot.liveApplied[0], slot.liveApplied[2], slot.liveApplied[1] }, true, slot.applied.livePlayer ? "the player" : "the character");
						} else if (raised) {
							HoldDrawnHeight(actor, slot, slot.liveApplied[2], slot.applied.livePlayer ? "the player" : "the character");
						} else if (!slot.lift.empty())
							LiftActorModels(actor, slot, 0);
						continue;
					}
					const bool sameAsset = target != requested.end() && target->asset == slot.applied.asset;
					// held in a hand: placed from that hand below, every update; its own position / facing don't move it
					const SceneRequest* holder = nullptr;
					if (sameAsset && target->heldBy && target->heldBy != target->id)
						for (const auto& s : g_sceneRequests)
							if (s.applied.id == target->heldBy) { holder = &s; break; }
					const bool held = holder != nullptr;
					// let go of (HELD BY back to Nobody): placed again where it stood (the user 2026-11-29: "changing the item held back to
					// nobody causes it to stay held by the character, should just reset to the previous position")
					const bool transformChanged = sameAsset && !held && (target->position != slot.applied.position || target->yaw != slot.applied.yaw ||
						target->pitch != slot.applied.pitch || target->roll != slot.applied.roll ||
						target->hasRotQuat != slot.applied.hasRotQuat || target->rotQuat != slot.applied.rotQuat || target->rotBaseYaw != slot.applied.rotBaseYaw ||
						target->noclip != slot.applied.noclip || slot.heldLast);
					if (sameAsset) slot.heldLast = held;
					const bool rotOnce = sameAsset && !held && slot.rotPending && slot.ready;  // (only the transform call below; never a respawn)
					if (rotOnce || held || !sameAsset) slot.rotPending = false;
				const bool frozenPlayerMove = transformChanged && g_frozen.load() &&
					SceneAssets()[slot.applied.asset].pack.starts_with("Player_");
				if (!slot.ready && !slot.failed) {
					if (Rd<GuestAddress>(event + 32)) CallGuestFunction(context, SceneFunction(kScenePollRva()), event);
					const auto status = Rd<std::uint32_t>(event + 24) >> 30;
					slot.ready = status == 2;
					slot.failed = status == 3 || (!slot.ready && !Rd<GuestAddress>(event + 32));
					if (slot.failed) log::Info("Longshot: could not spawn scene actor {}", SceneAssets()[slot.applied.asset].pack);
				}
					const bool canMove = transformChanged && slot.ready;
					if (!sameAsset || (transformChanged && !canMove)) {
					// Keep the visible Link actor in place while its replacement is waiting for normal time.
					if (frozenPlayerMove) continue;
					// Pending create requests have no initialized actor reference for Leave yet.
					if (!slot.ready && !slot.failed) continue;
					if (slot.ready) CallGuestFunction(context, SceneFunction(kSceneLeaveRva()), event);
						slot = {};
						retired = true;
						continue;
					}
					if (!transformChanged) slot.applied = *target;
					if (slot.ready) {
						const auto ref = event + 0x280;
						CallGuestFunction(context, SceneFunction(kSceneGetRefRva()), event + 40, 0, ref);
						const auto actor = Rd<GuestAddress>(ref);
						slot.position.reset(), slot.actorSeen = actor;
						// shields: the arm strap's joints stay where the shield spawned and stretch into two long poles when it is moved
						// (lab shield1, 2026-11-29: short posts at spawn, a pole from the spawn spot after a lift / shift; the user "shields
						// still broken"). It is spawned again wherever it goes, like the items that ignore their transform.
						// (tried 2026-11-29, lab combo1: respawning it at the raised spot left the pole all the same: the shield's actor
						// stays on the ground under gravity and only its models are lifted, so the strap hangs from there. Not done.)
						if (actor && slot.moveCheck > 0 && --slot.moveCheck == 0) {
							// did the game put it where the transform call asked? Some objects take the call and stay put (the user 2026-11-29:
							// "the bed cant be moved or rotated"; the quiver stayed on the ground On Back). Those are moved by their roots.
							const auto now = Rd<std::array<float, 3>>(actor + 796);
							const auto& w = slot.moveWanted;
							if (std::isfinite(now[0]) && std::hypot(now[0] - w[0], now[1] - w[1], now[2] - w[2]) > 0.25F && held && slot.heldMoveFails++ < 1) {
								// held: one miss is not enough (the first placement after a spawn can land before the actor takes it): check again
								log::Info("Longshot: {} held: at {:.2f} {:.2f} {:.2f}, wanted {:.2f} {:.2f} {:.2f}: checking again", SceneAssets()[slot.applied.asset].pack, now[0], now[1], now[2], w[0], w[1], w[2]);
								slot.moveCheck = 0;
							} else if (std::isfinite(now[0]) && std::hypot(now[0] - w[0], now[1] - w[1], now[2] - w[2]) > 0.25F) {
								slot.useRoots = true;
								LiftActorModels(actor, slot, 0);  // clear any stale lift offset so model roots don't double-offset
								if (SceneAssets()[slot.applied.asset].pack.starts_with("Item_")) g_respawnToMove[slot.applied.id] = true;
								log::Info("Longshot: {} ignores its transform (at {:.2f} {:.2f} {:.2f}, wanted {:.2f} {:.2f} {:.2f}): moved by its model roots from now on",
									SceneAssets()[slot.applied.asset].pack, now[0], now[1], now[2], w[0], w[1], w[2]);
								slot.applied.position[0] = std::numeric_limits<float>::quiet_NaN();  // place it again, by the roots
							}
						}
						if (actor) {
							const bool isItemAsset = SceneAssets()[slot.applied.asset].category == SceneCategory::Item;
							if ((transformChanged || rotOnce) && !slot.useRoots && !slot.rootPlaced && Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 80)) {
								const auto& p = target->position;
								const auto matrix = event + 0x2b0;
								if (target->noclip && !isItemAsset) {
									// Noclip: leave the physics capsule on open ground (only rotate yaw in-place if changed) and move visuals in 3D via m+720
									const float actorYaw = target->hasRotQuat ? target->rotBaseYaw : target->yaw;
									const float prevYaw = slot.applied.hasRotQuat ? slot.applied.rotBaseYaw : slot.applied.yaw;
									if (actorYaw != prevYaw) {
										const auto cur = DrawnPos(actor);
										const float c = static_cast<float>(std::cos(actorYaw * kDeg));
										const float s = static_cast<float>(std::sin(actorYaw * kDeg));
										Wr(matrix, std::array{ c, 0.0F, s, cur[0], 0.0F, 1.0F, 0.0F, cur[1], -s, 0.0F, c, cur[2] });
										CallGuestFunction(context, SceneFunction(kSceneTransformRva()), actor, matrix);
									}
									HoldDrawnPos(actor, slot, { p[0], p[2], p[1] }, true, SceneAssets()[slot.applied.asset].pack);
								} else {
									// a raised character is placed at the height the game holds it at and DRAWN at the new height straight away
									// (items keep their direct height p[2] and full 3-axis gimbal-lock-free rotation via MakeActorWorldRot3x3)
									float placeZ = p[2];
									if (target->holdHeight && !isItemAsset) {
										const float ground = !slot.lift.empty() ? slot.applied.position[2] - slot.liftDelta[1] : Rd<std::array<float, 3>>(actor + 796)[1];
										if (std::isfinite(ground) && std::abs(p[2] - ground) < 20.0F) placeZ = ground;
									}
									if (isItemAsset) {
										const auto r = MakeActorWorldRot3x3(*target);
										Wr(matrix, std::array{ r[0][0], r[1][0], r[2][0], p[0], r[0][1], r[1][1], r[2][1], placeZ, r[0][2], r[1][2], r[2][2], p[1] });
									} else {
										const float actorYaw = target->hasRotQuat ? target->rotBaseYaw : target->yaw;
										const float c = static_cast<float>(std::cos(actorYaw * kDeg));
										const float s = static_cast<float>(std::sin(actorYaw * kDeg));
										Wr(matrix, std::array{ c, 0.0F, s, p[0], 0.0F, 1.0F, 0.0F, placeZ, -s, 0.0F, c, p[1] });
									}
									CallGuestFunction(context, SceneFunction(kSceneTransformRva()), actor, matrix);
									if (target->holdHeight && !isItemAsset && placeZ != p[2]) LiftActorModels(actor, slot, p[2] - placeZ);
									else if (!target->holdHeight && !target->noclip && !slot.lift.empty()) LiftActorModels(actor, slot, 0);
									if (isItemAsset) slot.moveWanted = { p[0], placeZ, p[1] }, slot.moveCheck = 3;
								}
								slot.applied = *target;
							} else if (held && [&] {
								const GuestAddress parent = holder->applied.livePlayer ? g_livePlayerActor.load(std::memory_order_acquire)
									: holder->applied.liveActor ? static_cast<GuestAddress>(holder->applied.liveActor) : holder->actorSeen;
								return GameBindItem(context, i, actor, parent, *holder, std::clamp(target->holdHand, 0, 2), *target, slot);
							}()) {
								slot.holdLogged = true;
							} else if (held) {
								const int h = std::clamp(target->holdHand, 0, 2);
								if (!holder->handValid[static_cast<std::size_t>(h)] && !slot.holdLogged && (slot.heldRootLogs++ % 120) == 0)
									log::Info("Longshot: {} waits for the hand of scene id {} (no wrist read yet: is that character's skeleton editable?)",
										SceneAssets()[slot.applied.asset].pack, target->heldBy);
								if (holder->handValid[static_cast<std::size_t>(h)]) {
									const auto& m = holder->hand[static_cast<std::size_t>(h)];
									// the wrist's axes (columns, scale taken out), then the item's own turn in those axes
									std::array<std::array<double, 3>, 3> r{};  // r[c] = column c
									for (int c = 0; c < 3; ++c) {
										const double len = std::hypot(m[4 * c], m[4 * c + 1], m[4 * c + 2]);
										for (int k = 0; k < 3; ++k) r[c][k] = len > 1e-6 ? m[4 * c + k] / len : (c == k ? 1.0 : 0.0);
									}
									const auto turn = [&r](int axis, double deg) {  // r = r * R_axis(deg)
										if (std::abs(deg) < 1e-6) return;
										const double co = std::cos(deg * kDeg), si = std::sin(deg * kDeg);
										const int a = (axis + 1) % 3, b = (axis + 2) % 3;
										const auto ca = r[a], cb = r[b];
										for (int k = 0; k < 3; ++k) r[a][k] = ca[k] * co + cb[k] * si, r[b][k] = cb[k] * co - ca[k] * si;
									};
									std::array<double, 3> t{ m[12], m[13], m[14] };
									if (h == 2) {
										// On Back: the spine joint's axes differ per skeleton, so the item takes the character's facing and sits
										// behind the spine (lab 2026-11-29: at the joint itself the quiver was inside Zelda). Forward = the
										// character's +z (the yaw matrix photomode writes). 27 cm back (clears a slim body plus long hair: at 15 cm it was hidden in Zelda) is an ESTIMATE; GRIP SHIFT adjusts it.
										const double yaw = holder->applied.yaw * kDeg, co = std::cos(yaw), si = std::sin(yaw);
										r = { { { co, 0.0, -si }, { 0.0, 1.0, 0.0 }, { si, 0.0, co } } };
										t[0] -= si * 0.27, t[2] -= co * 0.27;
									}
									for (int c = 0; c < 3; ++c)
										for (int k = 0; k < 3; ++k) t[k] += r[c][k] * target->holdOffset[c] * 0.01;
									for (int axis = 0; axis < 3; ++axis) turn(axis, target->holdTurn[axis]);
									const auto f = [](double v) { return static_cast<float>(v); };
									// a shield: respawned at the hand when it moves (its strap stays where it spawned), turned by its transform
									const bool strap = SceneAssets()[slot.applied.asset].pack.starts_with("Weapon_Shield_");
									if (g_respawnToMove.contains(slot.applied.id)) {
										// photomode axes: x, z (horizontal), height; yaw from the item's own x axis (its tilt is lost)
										const RespawnPlace want{ { f(t[0]), f(t[2]), f(t[1]) }, f(std::atan2(-r[0][2], r[0][0]) / kDeg) };
										const auto& now = g_respawnLast[slot.applied.id];
										const bool moved = std::hypot(want.position[0] - now.position[0], want.position[1] - now.position[1], want.position[2] - now.position[2]) > 0.04F ||
											(!strap && std::abs(std::remainder(want.yaw - now.yaw, 360.0F)) > 5.0F);
										const auto tick = GetTickCount64();
										if (moved && tick - g_respawnTime[slot.applied.id] > 400) {
											g_respawnTime[slot.applied.id] = tick;
											g_respawnAt[slot.applied.id] = want;
											g_respawnLast[slot.applied.id] = want;
											if (!slot.holdLogged) slot.holdLogged = true, log::Info("Longshot: {} is held in a hand of scene id {} (respawned at the hand)", SceneAssets()[slot.applied.asset].pack, target->heldBy);
											if (g_frozen.load()) AllowFrozenUpdates(300);
											CallGuestFunction(context, SceneFunction(kSceneLeaveRva()), event);
											CallGuestFunction(context, SceneFunction(kSceneDropRefRva()), ref);
											slot = {};
											retired = true;
											continue;
										}
									}
									if (g_respawnToMove.contains(slot.applied.id) && !strap) {
									} else if (!slot.useRoots && Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 80)) {
										const auto matrix = event + 0x2b0;
										Wr(matrix, std::array{ f(r[0][0]), f(r[1][0]), f(r[2][0]), f(t[0]), f(r[0][1]), f(r[1][1]), f(r[2][1]), f(t[1]),
											f(r[0][2]), f(r[1][2]), f(r[2][2]), f(t[2]) });
										CallGuestFunction(context, SceneFunction(kSceneTransformRva()), actor, matrix);
										if (!slot.moveCheck && !slot.holdLogged) slot.moveWanted = { f(t[0]), f(t[1]), f(t[2]) }, slot.moveCheck = 3;
									} else {
										// No transform part (every Npc_Equipment item: the user 2026-11-28 "the item isnt going into her hands";
										// the hand path skipped them silently): its models' root joints are moved instead.
										const JointMatrix want{ f(r[0][0]), f(r[0][1]), f(r[0][2]), 0, f(r[1][0]), f(r[1][1]), f(r[1][2]), 0,
											f(r[2][0]), f(r[2][1]), f(r[2][2]), 0, f(t[0]), f(t[1]), f(t[2]), 1 };
										HoldItemRoots(actor, slot, want);
									}
									if (!slot.holdLogged) slot.holdLogged = true, log::Info("Longshot: {} is held in a hand of scene id {} ({})", SceneAssets()[slot.applied.asset].pack, target->heldBy,
										!slot.useRoots && Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 80) ? "transform part" : "root joints");
								}
							} else if (transformChanged || (slot.rootPlaced && !held)) {
								// No transform part (or root-moved prop): place its model roots with full 3-axis gimbal-lock-free rotation
								const auto& srcActor = transformChanged ? *target : slot.applied;
								const auto& p = srcActor.position;
								const auto r = MakeActorWorldRot3x3(srcActor);
								if (transformChanged && slot.heldRoots.empty() && !slot.rootPlaced) slot.heldRootLogs = 0;
								HoldItemRoots(actor, slot, JointMatrix{ r[0][0], r[0][1], r[0][2], 0.0F, r[1][0], r[1][1], r[1][2], 0.0F, r[2][0], r[2][1], r[2][2], 0.0F, p[0], p[2], p[1], 1.0F });
								if (!slot.heldRoots.empty()) {
									if (!slot.rootPlaced) log::Info("Longshot: {} (actor 0x{:x}) has no transform part: moved by its model roots", SceneAssets()[slot.applied.asset].pack, actor);
									slot.rootPlaced = true;
									if (transformChanged) slot.applied = *target;
								}
							}
							if (transformChanged && !held && g_respawnToMove.contains(slot.applied.id)) {
								g_respawnAt[slot.applied.id] = { target->position, target->yaw };
								if (g_frozen.load()) AllowFrozenUpdates(300);
								CallGuestFunction(context, SceneFunction(kSceneLeaveRva()), event);
								CallGuestFunction(context, SceneFunction(kSceneDropRefRva()), ref);
								slot = {};
								retired = true;
								continue;
							}
							if (transformChanged && !held && !slot.rootPlaced && !Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 80)) {
									ReleaseItemRoots(slot);
									log::Info("Longshot: {} (actor 0x{:x}) has no transform part: respawned to move it", SceneAssets()[slot.applied.asset].pack, actor);
								CallGuestFunction(context, SceneFunction(kSceneLeaveRva()), event);
								CallGuestFunction(context, SceneFunction(kSceneDropRefRva()), ref);
								slot = {};
								retired = true;
								continue;
							}
							if (!held && slot.bindState != 0) GameUnbindItem(context, actor, slot), slot.holdLogged = false;
							if (!held && !slot.rootPlaced && !slot.heldRoots.empty()) ReleaseItemRoots(slot), slot.holdLogged = false;
							const auto& asset = SceneAssets()[slot.applied.asset];
							if (asset.pack.starts_with("Weapon_Shield_")) FixShieldStrap(actor, slot);
							// a character put up in the air falls back with the game's gravity while time runs: it is DRAWN where it was
							// put (HoldDrawnHeight), with its items. A spawned Link not raised by hand is still put back. Before:
							// (the user 2026-11-27: "raising link up keeps dropping him back to the ground"). ESTIMATE: 3 cm slack
							// (every character, not only Link, and also in the short updates frozen time allows for a pose change:
							// the user 2026-11-27 "characters still drop when i try raising them up")
							if (!slot.applied.holdHeight && !slot.applied.noclip && !slot.lift.empty()) LiftActorModels(actor, slot, 0);
							// a spawned monster runs its own AI and walks off (the user 2026-11-29: "some enemies move around, bari being one of
							// them ... dodongo spawns and moves but slides around ... enemies shouldnt move around"): put back where it was
							// placed whenever it has moved 3 cm (as Link's height is). NOT verified in game.
							const bool monster = asset.category == SceneCategory::Monster && !slot.applied.replayStandIn;
							// (a replay stand-in monster IS held: its AI fought and died while the replay was paused; the replay draws it
							// every frame, WrDriveItems, so the hold no longer freezes it)
							const bool holdIt = asset.category == SceneCategory::Monster;  // (a replay stand-in is drawn by the take: no hold, no put-back; the hold froze the whole replay in the user's Hyrule Field take, 2026-12-04)
							// the monster hold starts once the monster is in the world, not at the request: held from the request, some
							// never appeared (lab mon1 / fixes1: Dodongo only showed with the hold off; after a Ganon added while frozen
							// nothing appeared at all)
							if (holdIt && !g_monsterInWorld.exchange(true) && !g_monsterHoldOff.load())
								log::Info("hookshot: a spawned monster is in the world: monster AI held (pause bit w1 0x4000)"), g_monsterSeen = GetTickCount64();
							// an item held in a hand is placed by the hand, never raised like a character: on a Save State load a held sword
							// (saved with holdHeight from a drag) took Link's gear models as its own and lifted them all; it vanished (the user
							// 2026-11-29: "items need to be included in the save states, she should be holding the sword here")
							if (!transformChanged && !held && !isItemAsset && (slot.applied.noclip || slot.applied.holdHeight || monster || asset.pack.starts_with("Player_")) && Rd<GuestAddress>(Rd<GuestAddress>(actor + 624) + 80)) {
								const auto now = Rd<std::array<float, 3>>(actor + 796);
								const auto& p = slot.applied.position;
								if (slot.applied.noclip) HoldDrawnPos(actor, slot, { p[0], p[2], p[1] }, true, asset.pack);
								else if (slot.applied.holdHeight) HoldDrawnHeight(actor, slot, p[2], asset.pack);
								const bool drifted = monster && !g_noPutBack.load() && std::isfinite(now[0]) && std::isfinite(now[2]) && std::hypot(now[0] - p[0], now[2] - p[1]) > 0.03F;
								if (!slot.applied.noclip && !slot.applied.holdHeight && (asset.pack.starts_with("Player_") || monster) && std::isfinite(now[1]) && (std::abs(now[1] - p[2]) > 0.03F || drifted)) {
									const float gameYaw = ActorGameYaw(slot.applied);  // not the visual yaw: the quaternion's turn is the solver's
									const float c = static_cast<float>(std::cos(gameYaw * kDeg)), s = static_cast<float>(std::sin(gameYaw * kDeg));
									const auto matrix = event + 0x2b0;
									Wr(matrix, std::array{ c, 0.0F, s, p[0], 0.0F, 1.0F, 0.0F, p[2], -s, 0.0F, c, p[1] });
									CallGuestFunction(context, SceneFunction(kSceneTransformRva()), actor, matrix);
								}
							}
							if (!asset.poses.empty()) {
								// A negative frame on entry 0 = send it at spawn too (shields: the arm strap sticks out until a state is played)
								if (asset.poses[0].frame < 0 && !slot.body.spawnSent) { slot.body.spawnSent = true; slot.body.applied = -1; }
								const bool poseChanged = slot.applied.pose != slot.body.applied;
								UpdateSceneAnimation(context, i, actor, asset.poses[slot.applied.pose], slot.applied.pose, slot.body, false);
								// Re-apply the chosen Face expression (including Default) so body poses never hijack the face
								if (poseChanged && !asset.expressions.empty()) slot.face.applied = -1;
							}
							const int liveFace = std::clamp(slot.applied.liveFace, 0, kCommonFaceCount);
							const ULONGLONG tick = GetTickCount64();
							// an eye slider with no blink to go to (this character has none in the pose bank and has not blinked yet):
							// ask its animation for one blink, once
							if (!slot.blinkAsked && slot.restOpen > 0 && !slot.snap.empty() && (
								((slot.applied.eyeClose[0] > 0 || slot.applied.bankFace != 0 || slot.applied.liveFace != 0 || slot.applied.partFace[1] > 0) && !(slot.blinkOpen[0] < slot.restOpen * 0.5F)) ||
								((slot.applied.eyeClose[1] > 0 || slot.applied.bankFace != 0 || slot.applied.liveFace != 0 || slot.applied.partFace[1] > 0) && !(slot.blinkOpen[1] < slot.restOpen * 0.5F)))) {
								slot.blinkAsked = true, slot.blinkAskUntil = tick + 700;
								AllowFrozenUpdates(slot.applied.liveFace != 0 ? 2200 : 700);
								log::Info("Longshot: {} has shown no blink yet: asking its animation for one ({})", asset.pack, BlinkCommandFor(asset.pack));
							}
							if (const int tag = g_testFaceTag.load()) {
								std::string cmd; float frame = 0;
								{ std::scoped_lock lock(g_testFaceLock); cmd = g_testFace; frame = g_testFaceFrame; }
								UpdateSceneAnimation(context, i, actor, ScenePose{ "test", cmd.c_str(), frame }, 100000 + tag, slot.face, true);
							} else {
								if (liveFace && tick >= slot.blinkAskUntil && slot.face.applied > 0 && slot.face.applied != 200000 + liveFace && tick >= slot.faceResetUntil && g_faceReset.load() > 0) {
									slot.faceResetUntil = tick + static_cast<ULONGLONG>(g_faceReset.load());
									AllowFrozenUpdates(g_faceReset.load() + 2000);
								}
							}
							if (g_testFaceTag.load()) {
							} else if (tick < slot.blinkAskUntil)
								UpdateSceneAnimation(context, i, actor, ScenePose{ "Blink", BlinkCommandFor(asset.pack), 0 }, 300000, slot.face, true);
							else if (liveFace && tick < slot.faceResetUntil)
								UpdateSceneAnimation(context, i, actor, ScenePose{ "Default", "Face_Default", 0 }, 0, slot.face, true);
							else if (liveFace)
								UpdateSceneAnimation(context, i, actor, ScenePose{ kCommonFaces[liveFace - 1].first, FaceCommandFor(asset.pack, liveFace - 1), 0 }, 200000 + liveFace, slot.face, true);
							else if (!asset.expressions.empty())
								UpdateSceneAnimation(context, i, actor, asset.expressions[slot.applied.expression], slot.applied.expression, slot.face, true);
							else if (slot.face.applied >= 200000)  // no expression table: back to the graph's default face
								UpdateSceneAnimation(context, i, actor, ScenePose{ "Default", "Face_Default", 0 }, 0, slot.face, true);
							if (asset.jointEdits && (g_sampleSceneJoints || HasJointEdits(slot.applied) || slot.holdsItem || slot.applied.id == g_bankCapId.load(std::memory_order_relaxed)))
								SampleSceneJoints(context, event, actor, slot);
							const auto pos = Rd<std::array<float, 3>>(actor + 796);
							if (std::ranges::all_of(pos, [](float v) { return std::isfinite(v); }))
								slot.position = std::array{ pos[0] + slot.liftDelta[0], pos[2] + slot.liftDelta[2], pos[1] + slot.liftDelta[1] };
						} else {
							slot.skeleton = 0;
							slot.sharedPoseMask = 0;
							slot.sharedFaceCompatible = false;
							slot.jointPoints = {};
						}
						CallGuestFunction(context, SceneFunction(kSceneDropRefRva()), ref);
						if (canMove && slot.applied != *target) {
							CallGuestFunction(context, SceneFunction(kSceneLeaveRva()), event);
							slot = {};
							retired = true;
						}
					}
				}
				// Keep an actor's event storage stable until its removal has run.
				if (!retired && Rd<GuestAddress>(Rd<GuestAddress>(0x84c9f3e0))) {
					for (const auto& actor : requested) {
					if (!actor.livePlayer && g_frozen.load() && SceneAssets()[actor.asset].pack.starts_with("Player_")) continue;
						if (std::any_of(g_sceneRequests.begin(), g_sceneRequests.end(), [&](const SceneRequest& s) { return s.applied.id == actor.id; })) continue;
						const auto slot = std::find_if(g_sceneRequests.begin(), g_sceneRequests.end(), [](const SceneRequest& s) { return !s.applied.id; });
						if (slot == g_sceneRequests.end()) break;
						if (actor.livePlayer || actor.liveActor) {  // the game's own Link / a world character: bound in the slot loop above, nothing to spawn
							slot->applied = actor;
							slot->ready = true;
							continue;
						}
						if (SceneAssets()[actor.asset].category == SceneCategory::Monster)
							g_pendingMonsterSpawns.fetch_add(1, std::memory_order_relaxed);
						if (const auto at = g_respawnAt.find(actor.id); at != g_respawnAt.end()) {  // an item moved by respawning
							auto moved = actor;
							moved.position = at->second.position, moved.yaw = at->second.yaw;
							if (actor.heldBy) moved.hasRotQuat = false, moved.pitch = moved.roll = 0;  // at a hand: the hand's facing only, as before
							log::Info("Longshot: {} respawned at {:.2f} {:.2f} {:.2f} yaw {:.0f}", SceneAssets()[actor.asset].pack, moved.position[0], moved.position[1], moved.position[2], moved.yaw);
							SubmitSceneActor(context, kSceneScratch + (slot - g_sceneRequests.begin()) * kSceneEventSize, moved);
							slot->applied = actor;
							g_respawnAt.erase(at);
						} else {
							SubmitSceneActor(context, kSceneScratch + (slot - g_sceneRequests.begin()) * kSceneEventSize, actor);
							slot->applied = actor;
						}
						// a tilted free-standing item: its whole rotation is written once more when it has appeared (a Save State load
						// brought it back upright: the spawn was yaw only and `applied` already said the tilt was there)
						slot->rotPending = g_itemRotOnce.load(std::memory_order_relaxed) && SceneAssets()[actor.asset].category == SceneCategory::Item && !actor.heldBy &&
							(actor.hasRotQuat || actor.pitch != 0 || actor.roll != 0);
					}
				}
			}
			{
				int pendingMonsters = 0;
				const auto& assets = SceneAssets();
				for (const auto& slot : g_sceneRequests)
					if (slot.applied.id && !slot.ready && !slot.failed && !slot.applied.livePlayer && !slot.applied.liveActor &&
						slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < assets.size() &&
						assets[static_cast<std::size_t>(slot.applied.asset)].category == SceneCategory::Monster)
						++pendingMonsters;
				g_pendingMonsterSpawns.store(pendingMonsters, std::memory_order_relaxed);
			}
			// Re-solve held monsters' skeletons directly while kMonsterBit1 pauses their AI, so joint edits
			// apply immediately without ever waking the boss AI (and also support hk calc 1 while frozen).
			std::array<std::pair<GuestAddress, std::uint32_t>, kMaxSceneActors> direct{};
			std::size_t directCount = 0;
			const bool frozenDirect = g_directCalc.load(std::memory_order_relaxed) && g_frozen.load() && GetTickCount64() >= g_frozenUpdateUntil.load();
			const bool monsterDirect = MonsterHold();
			if (frozenDirect || monsterDirect) {
				const auto& assets = SceneAssets();
				for (const auto& slot : g_sceneRequests) {
					if (!slot.applied.id || !slot.ready || !slot.skeleton || slot.boneTable.empty()) continue;
					const bool isMon = slot.applied.asset >= 0 && static_cast<std::size_t>(slot.applied.asset) < assets.size() &&
						assets[static_cast<std::size_t>(slot.applied.asset)].category == SceneCategory::Monster;
					if (frozenDirect || (monsterDirect && isMon))
						direct[directCount++] = { slot.skeleton, static_cast<std::uint32_t>(slot.boneTable.size()) };
				}
			}
			ReleaseSRWLockExclusive(&g_sceneLock);
			for (std::size_t i = 0; i < directCount; ++i) {
				std::array<std::uint8_t, kGuestContextSize> saved;
				std::memcpy(saved.data(), context, saved.size());
				auto* arguments = static_cast<GuestAddress*>(context);
				arguments[0] = direct[i].first;
				arguments[1] = 1;  // as the game calls it: joints 1..count
				arguments[2] = direct[i].second;
				SceneFunction(kCalculateSceneJointsRva())(context);
				std::memcpy(context, saved.data(), saved.size());
			}
		}

		struct HiddenModelSave { GuestAddress model = 0; std::uint16_t flags = 0; std::array<float, 3> offset{}; };
		std::array<HiddenModelSave, 32> g_hiddenPlayerModels{};
		ULONGLONG g_hideScanAt = 0;

		// Studio > Hide Monsters / NPCs / Animals (the user 2026-11-28). The world's models are found by their class (as Hide Link's
		// sword search) and sorted by the model's own name at model-0x204: Enemy_* = monsters, Npc_* / Dm_Npc_* = NPCs,
		// Animal_* / Horse_* = animals (the ROMFS Model folder's prefixes). Navi, Link and anything photomode placed are left alone.
		// Hidden = drawn 600 m below, the Hide Link trick. A background thread scans the guest heap every 3 s while a switch is on;
		// the drop is written from Link's update.
		constexpr GuestAddress kWorldModelClass = 0x84c28cc8;
		std::atomic<int> g_hideWorld{ 0 };  // bits: 1 monsters, 2 NPCs, 4 animals
		struct WorldHidden { GuestAddress model = 0; std::uint32_t nameHash = 0; std::uint16_t flags = 0; std::array<float, 3> offset{}; int kind = 0; };
		std::mutex g_worldHideMutex;
		std::vector<WorldHidden> g_worldHidden;          // saved before the first drop (guarded by g_worldHideMutex)
		std::vector<std::pair<GuestAddress, int>> g_worldFound;  // last scan: model, kind
		std::atomic<bool> g_worldScanBusy{ false };
		// the world's characters for click-to-edit (Studio): actors of the game's character class (Link's, Navi's and every NPC seen
		// so far share 0x84b45e18) whose first model is a monster, NPC or animal (guarded by g_worldHideMutex)
		struct WorldActorSeen { GuestAddress actor = 0; std::string name; int kind = 0; };
		std::vector<WorldActorSeen> g_worldActors;
		std::atomic<int> g_worldLastCount{ -1 };
		std::uint32_t NameHash(std::string_view t)
		{
			std::uint32_t h = 2166136261u;
			for (const char c : t) h = (h ^ static_cast<std::uint8_t>(c)) * 16777619u;
			return h;
		}
		std::string ModelName(GuestAddress m)
		{
			const auto raw = Rd<std::array<char, 48>>(m - 0x204);
			const std::size_t n = strnlen(raw.data(), raw.size());
			for (std::size_t i = 0; i < n; ++i)
				if (raw[i] < 0x21 || raw[i] > 0x7e) return {};
			// "Pack.Model" (seen: Npc_Hylia_MN_007.Npc_Hylia_MN_007): the pack part
			const std::string_view t(raw.data(), n);
			return std::string(t.substr(0, t.find('.')));
		}
		int WorldKind(std::string_view n)
		{
			if (n.starts_with("Enemy_")) return 1;
			if (n.starts_with("Npc_Navi") || n.starts_with("Npc_Equipment")) return 0;  // Navi; items (sword, shield... on stands)
			if (n.starts_with("Npc_") || n.starts_with("Dm_Npc_")) return 2;
			if (n.starts_with("Animal_") || n.starts_with("Horse_")) return 4;
			return 0;
		}
		void ScanWorldModels()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
			int chunks = 0;
			const auto t0 = GetTickCount64();
			std::vector<std::pair<GuestAddress, int>> found;
			std::vector<WorldActorSeen> actors;
			std::vector<std::uint64_t> buf(8192);
			std::size_t seen = 0;
			for (std::uint64_t at = 0x1000000000ULL; at < kGuestSize;) {
				MEMORY_BASIC_INFORMATION mbi{};
				if (!VirtualQuery(g_base + at, &mbi, sizeof(mbi))) break;
				const auto regionEnd = static_cast<std::uint64_t>(static_cast<std::uint8_t*>(mbi.BaseAddress) + mbi.RegionSize - g_base);
				if (mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
					for (std::uint64_t p = at & ~0xFFFFULL; p < regionEnd; p += 65536) {
						const std::size_t len = static_cast<std::size_t>(std::min<std::uint64_t>(65536, regionEnd - p));
						if (p < at || !SafeCopy(buf.data(), g_base + p, len)) continue;
						if (++chunks % 32 == 0) Sleep(1);  // (2 MB at a time: the game keeps its memory bandwidth)
						for (std::size_t k = 0; k < len / 8; ++k) {
							if (buf[k] == 0x84b45e18) {  // a character's actor
								const auto actor = p + k * 8ULL;
								const auto comps = Rd<GuestAddress>(actor + 624);
								const auto mc = comps ? Rd<GuestAddress>(comps + 8) : 0;
								const auto ms = mc ? Rd<GuestAddress>(mc + 24) : 0;
								const auto ml = ms ? Rd<GuestAddress>(ms + 40) : 0;
								const auto w0 = ml ? Rd<GuestAddress>(ml) : 0;
								const auto m0 = w0 ? Rd<GuestAddress>(w0) : 0;
								if (m0 && Rd<GuestAddress>(m0) == kWorldModelClass && actor != g_livePlayerActor.load(std::memory_order_relaxed)) {
									// the actor's own pack name at [actor+0x20] (seen: Npc_Hylia_Soldier_029_Child, whose model is
									// Npc_Hylia_MS_001): the Studio catalog is by pack
									auto name = ModelName(m0);
									const int kind = WorldKind(name);
									if (const auto packName = Rd<GuestAddress>(actor + 0x20)) {
										const auto raw = Rd<std::array<char, 64>>(packName);
										const std::size_t n = strnlen(raw.data(), raw.size());
										if (n > 4 && n < raw.size() && std::all_of(raw.data(), raw.data() + n, [](char ch) { return ch > 0x20 && ch < 0x7f; }))
											name.assign(raw.data(), n);
									}
									const auto skel = Rd<GuestAddress>(m0 + 248);
									if (kind && !PlacedByUs(skel) && !IsSpawnedSkeleton(skel)) actors.push_back({ actor, std::move(name), kind });
								}
								continue;
							}
							if (buf[k] != kWorldModelClass) continue;
							const auto m = p + k * 8ULL;
							const auto skel = Rd<GuestAddress>(m + 248);
							if (!skel || !Rd<GuestAddress>(skel + 32)) continue;
							++seen;
							const int kind = WorldKind(ModelName(m));
							if (kind && !PlacedByUs(skel)) found.emplace_back(m, kind);
						}
					}
				}
				at = regionEnd > at ? regionEnd : at + 65536;
			}
			bool changed = false;
			{
				std::lock_guard l(g_worldHideMutex);
				g_worldFound = std::move(found);
				g_worldActors = std::move(actors);
				changed = g_worldLastCount.exchange(static_cast<int>(g_worldFound.size())) != static_cast<int>(g_worldFound.size());
				if (changed)
					log::Info("hookshot: world hide scan: {} models, {} monsters / NPCs / animals, {} ms", seen, g_worldFound.size(), GetTickCount64() - t0);
			}
			// only when the scan found a different set: a window every scan (every few seconds while frozen) let the world run a
			// little each time (a character's blink: the user 2026-11-29 "eyelids seem to randomly pop open and close a little")
			if (changed && g_frozen.load()) AllowFrozenUpdates(150);
			g_worldScanBusy = false;
		}
		std::atomic<ULONGLONG> g_worldScanNext{ 0 };
		std::atomic<int> g_worldScans{ 0 };  // scans since the hide was switched on
		void MaybeScanWorld()
		{
			// The scan reads all of the game's memory (about 7 GB, 1.2 s in the user's session 2026-11-29, every 3 s): that came
			// with stutter in the game and its music. Now 3 quick scans after a hide is switched on (things that load in after
			// it), then one every 20 s, read at low priority with pauses (ScanWorldModels).
			const auto now = GetTickCount64();
			if (now < g_worldScanNext.load(std::memory_order_relaxed) || g_worldScanBusy.exchange(true)) return;
			const int n = g_worldScans.fetch_add(1);
			g_worldScanNext = now + (n < 3 ? 3000 : 20000);
			std::thread(ScanWorldModels).detach();
		}
		// From Link's update: drop the wanted kinds, put back the others (and everything once the camera is off).
		void ApplyWorldHide()
		{
			constexpr std::uint16_t kUseOffset = 0x100;
			constexpr float kDrop = 600.0F;
			const int want = g_free.load(std::memory_order_relaxed) ? g_hideWorld.load(std::memory_order_relaxed) : 0;
			static int lastWant = 0;
			if (want != lastWant) lastWant = want, g_worldScans = 0, g_worldScanNext = 0;
			if (want) MaybeScanWorld();
			std::unique_lock l(g_worldHideMutex, std::try_to_lock);
			if (!l.owns_lock()) return;
			if (want)
				for (const auto& [m, kind] : g_worldFound) {
					if (!(want & kind) || Rd<GuestAddress>(m) != kWorldModelClass) continue;
					if (std::ranges::find(g_worldHidden, m, &WorldHidden::model) != g_worldHidden.end()) continue;
					const auto flags = Rd<std::uint16_t>(m + 764);
					g_worldHidden.push_back({ m, NameHash(ModelName(m)), flags, (flags & kUseOffset) ? Rd<std::array<float, 3>>(m + 720) : std::array<float, 3>{}, kind });
				}
			for (auto it = g_worldHidden.begin(); it != g_worldHidden.end();) {
				const auto m = it->model;
				const bool same = Rd<GuestAddress>(m) == kWorldModelClass && NameHash(ModelName(m)) == it->nameHash;
				if (!same) { it = g_worldHidden.erase(it); continue; }  // freed (scene change): nothing to put back
				if (want & it->kind) {
					Wr(m + 720, std::array{ it->offset[0], it->offset[1] - kDrop, it->offset[2] });
					Wr(m + 764, static_cast<std::uint16_t>(Rd<std::uint16_t>(m + 764) | kUseOffset));
					++it;
				} else {
					Wr(m + 720, it->offset);
					if (!(it->flags & kUseOffset)) Wr(m + 764, static_cast<std::uint16_t>(Rd<std::uint16_t>(m + 764) & ~kUseOffset));
					it = g_worldHidden.erase(it);
				}
			}
		}
		std::size_t g_hiddenPlayerModelCount = 0;

		// Navi hides with Link. Measured in Longshot v3.1.1 (Hyrule Field, 2026-11-25): her actor has the same class as
		// Link's (0x84b45e18); actor + 624 = components; components + 8 -> + 24 -> + 40 -> [0] -> [0] = her model, whose
		// name sits 0x204 bytes before it ("Npc_Navi"). With time frozen, every copy of her position in memory was lowered
		// in turn: two of them are what is drawn. (1) Her model: body and wings, hidden like Link's models (offset + flag).
		// (2) An effect record: her glow and her light, a matrix whose position is at record + 0x2a0, written every frame
		// by f_8012ba70(record, matrix). So that function is hooked and a record that lands on her is lowered.
		// No use (all tried in the lab): her transform (components + 104) and her own position (actor + 796), lowered
		// before, inside or after her actor's calc: she is drawn all the same.
		std::atomic<float> g_naviDrop{ 600.0F };  // metres below her place while hidden (test knob: hk navidrop)
		GuestAddress g_naviActor = 0, g_naviModel = 0;
		std::array<std::atomic<GuestAddress>, 4> g_naviGlow{};  // effect records seen on her
		[[nodiscard]] GuestAddress NaviModel(GuestAddress components)
		{
			const auto modelComp = components ? Rd<GuestAddress>(components + 8) : 0;
			const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
			const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
			const auto wrapper = list ? Rd<GuestAddress>(list) : 0;
			const auto model = wrapper ? Rd<GuestAddress>(wrapper) : 0;
			if (!model || Rd<GuestAddress>(model) != 0x84c28cc8) return 0;
			return Rd<std::array<char, 8>>(model - 0x204) == std::array<char, 8>{ 'N', 'p', 'c', '_', 'N', 'a', 'v', 'i' } ? model : 0;
		}
		void FoundNavi(GuestAddress actor, GuestAddress model)
		{
			g_naviModel = model;
			if (g_naviActor == actor) return;
			g_naviActor = actor;
			for (auto& g : g_naviGlow) g.store(0, std::memory_order_relaxed);
			log::Info("hookshot: Navi's actor is at 0x{:x} (model 0x{:x})", actor, model);
		}
		[[nodiscard]] bool WantHidePlayer()
		{
			return g_hidePlayer.load(std::memory_order_relaxed) && g_free.load(std::memory_order_relaxed);
		}
		// A glow record's height against hers: lowered when she is to be hidden, put back when not. Also run every frame
		// from Link's update, so the switch works with time frozen (nothing writes the record then).
		void PlaceNaviGlow(GuestAddress record, bool hide)
		{
			const auto actor = g_naviActor;
			if (!actor || Rd<GuestAddress>(actor) != 0x84b45e18) return;
			const auto her = Rd<std::array<float, 3>>(actor + 796);
			const auto at = Rd<std::array<float, 3>>(record + 0x2a0);
			const float drop = g_naviDrop.load(std::memory_order_relaxed);
			if (!std::isfinite(at[1]) || std::fabs(at[0] - her[0]) > 0.5F || std::fabs(at[2] - her[2]) > 0.5F) return;
			if (hide && std::fabs(at[1] - her[1]) < 0.5F) Wr(record + 0x2a4, at[1] - drop);
			else if (!hide && std::fabs(at[1] + drop - her[1]) < 0.5F) Wr(record + 0x2a4, at[1] + drop);
		}
		// While a take plays, the live Navi's glow is an effect record placed at her LIVE place every frame: it stayed glowing at the
		// live Link's spot while the replayed Navi flew off with him (the user 2026-12-07). Moved to the recorded Navi's place, or
		// 600 m down when the take has no Navi there now.
		void WrPlaceNaviGlow(GuestAddress record)
		{
			std::array<float, 3> at{};
			bool ok = false;
			if (TryAcquireSRWLockShared(&g_wrLock)) {
				const double T = g_wrPlayT.load(std::memory_order_relaxed);
				std::size_t most = 0;
				for (const auto& tr : g_wrTracks) {
					std::array<float, 3> p{};
					if (tr.name.starts_with("Npc_Navi") && T >= tr.begin && T <= tr.end && tr.t.size() >= most && WrTrackRoot(tr, T, p)) ok = true, most = tr.t.size(), at = p;
				}
				ReleaseSRWLockShared(&g_wrLock);
			} else return;
			if (!ok) {  // (from her live place, not from where the record is: this runs every frame)
				const auto actor = g_naviActor;
				if (!actor || Rd<GuestAddress>(actor) != 0x84b45e18) return;
				at = Rd<std::array<float, 3>>(actor + 796);
				at[1] -= g_naviDrop.load(std::memory_order_relaxed);
			}
			Wr(record + 0x2a0, at);
		}
		// once a present while a take plays: the game does not rewrite her glow then (her actor is not updated), so it stayed lit at
		// the live Link's spot. A known record is moved only while it is still at her live place or where this put it last.
		std::array<std::array<float, 3>, 4> g_wrNaviGlowAt{};
		int g_wrGlowLog = 0;  // (test: hk wr glowlog <n>)
		std::array<float, 3> g_wrGlowPt{};  // (test: hk wr glowat x y z: log effect records near that point instead)
		void WrNaviGlowTick()
		{
			const auto actor = g_naviActor;
			if (!actor || Rd<GuestAddress>(actor) != 0x84b45e18 || WantHidePlayer()) return;
			const auto her = Rd<std::array<float, 3>>(actor + 796);
			for (std::size_t i = 0; i < g_naviGlow.size(); ++i) {
				const auto record = g_naviGlow[i].load(std::memory_order_relaxed);
				if (!record) continue;
				const auto at = Rd<std::array<float, 3>>(record + 0x2a0);
				const auto& was = g_wrNaviGlowAt[i];
				// (5 m, ESTIMATE: the game writes the glow at her body, which was up to 3.4 m from her actor's place while she flew
				// round Link, lab 2026-12-07; farther than that the record is taken to be another effect's now)
				const bool atHer = std::fabs(at[0] - her[0]) < 5.0F && std::fabs(at[1] - her[1]) < 5.0F && std::fabs(at[2] - her[2]) < 5.0F;
				const bool ours = std::fabs(at[0] - was[0]) < 0.01F && std::fabs(at[1] - was[1]) < 0.01F && std::fabs(at[2] - was[2]) < 0.01F;
				if (!atHer && !ours) { if (g_wrGlowLog > 0) --g_wrGlowLog, log::Info("replay: glow 0x{:x} at {:.2f} {:.2f} {:.2f} left (hers {:.2f} {:.2f} {:.2f}, ours {:.2f} {:.2f} {:.2f}) T {:.2f}", record, at[0], at[1], at[2], her[0], her[1], her[2], was[0], was[1], was[2], g_wrPlayT.load()); continue; }
				WrPlaceNaviGlow(record);
				g_wrNaviGlowAt[i] = Rd<std::array<float, 3>>(record + 0x2a0);
				if (g_wrGlowLog > 0) --g_wrGlowLog, log::Info("replay: glow 0x{:x} from {:.2f} {:.2f} {:.2f} to {:.2f} {:.2f} {:.2f} T {:.2f} ({})", record, at[0], at[1], at[2], g_wrNaviGlowAt[i][0], g_wrNaviGlowAt[i][1], g_wrNaviGlowAt[i][2], g_wrPlayT.load(), atHer ? "at her" : "ours");
			}
		}
		GuestFunction g_setEffectMatrix = nullptr;
		void SetEffectMatrixHook(void* context)
		{
			const auto record = *static_cast<const GuestAddress*>(context);
			const auto srcMatrix = static_cast<const GuestAddress*>(context)[1];
			g_setEffectMatrix(context);
			if (g_wrGlowLog > 0 && g_naviModel) {
				bool known = false;
				for (auto& g : g_naviGlow) known = known || g.load(std::memory_order_relaxed) == record;
				const auto sk = Rd<GuestAddress>(g_naviModel + 248);
				const auto wl = sk ? Rd<GuestAddress>(sk + 32) : 0;
				const auto at = Rd<std::array<float, 3>>(record + 0x2a0);
				const auto her = Rd<std::array<float, 3>>(g_naviActor + 796);
				const bool nearPoint = std::fabs(at[0] - g_wrGlowPt[0]) < 1.5F && std::fabs(at[1] - g_wrGlowPt[1]) < 1.5F && std::fabs(at[2] - g_wrGlowPt[2]) < 1.5F;
				if (g_wrGlowPt[0] != 0.0F ? nearPoint : (std::fabs(at[0] - her[0]) < 5.0F && std::fabs(at[2] - her[2]) < 5.0F))
					--g_wrGlowLog, log::Info("glowsrc: record 0x{:x} known {} src 0x{:x} (navi model 0x{:x}, skel world 0x{:x}..+0x{:x}) at {:.2f} {:.2f} {:.2f}", record, known, srcMatrix, g_naviModel, wl, 64 * 22, at[0], at[1], at[2]);
			}
			const auto actor = g_naviActor;
			if (!actor || !record || Rd<GuestAddress>(actor) != 0x84b45e18) return;
			const auto her = Rd<std::array<float, 3>>(actor + 796);
			const auto at = Rd<std::array<float, 3>>(record + 0x2a0);
			if (g_wrState.load(std::memory_order_relaxed) == 2 && !WantHidePlayer() && std::fabs(at[0] - her[0]) < 5.0F && std::fabs(at[1] - her[1]) < 5.0F && std::fabs(at[2] - her[2]) < 5.0F) {
				for (auto& g : g_naviGlow)
					if (g.load(std::memory_order_relaxed) == record) { WrPlaceNaviGlow(record); return; }  // (a known glow of hers: to the recorded Navi)
			}
			// ESTIMATE: 0.5 m. Measured: the record was 0.02 m from her position.
			if (!(std::fabs(at[0] - her[0]) < 0.5F && std::fabs(at[1] - her[1]) < 0.5F && std::fabs(at[2] - her[2]) < 0.5F)) return;
			bool known = false;
			for (auto& g : g_naviGlow) known = known || g.load(std::memory_order_relaxed) == record;
			if (!known)
				for (auto& g : g_naviGlow) {
					GuestAddress empty = 0;
					if (g.compare_exchange_strong(empty, record)) {
						log::Info("hookshot: Navi's glow is effect record 0x{:x}", record);
						break;
					}
				}
			if (WantHidePlayer()) Wr(record + 0x2a4, at[1] - g_naviDrop.load(std::memory_order_relaxed));
			else if (g_wrState.load(std::memory_order_relaxed) == 2) WrPlaceNaviGlow(record);
		}

		// Longshot 4.0 (2026-12-06) has no hos_oot_lift_player. The player's update (f_82c415e0) instead calls the mod API's
		// hook site "player_update": it tests the byte hos_site_on_player_update and, if set, calls the function pointer
		// hos_site_fn_player_update with the guest context alone (code at f_82c415e0 + 0x566 in 4.0.0: x19 = the actor,
		// x23 = actor + 0x328, x28 = 0xc4, the same registers 3.2 handed hos_oot_lift_player). Photomode puts its own function
		// there and calls whatever was there before when the site was already on.
		void (*g_sitePlayerPrev)(void*) = nullptr;
		void PlayerSiteChain(void* context, GuestAddress)
		{
			if (g_sitePlayerPrev) g_sitePlayerPrev(context);
		}
		void UpdatePlayerSpots(void* context, GuestAddress actor);
		std::atomic<GuestAddress> g_lifeActor{ 0 };  // the player's actor as the update last saw it (test command hk life)
		void PlayerSite(void* context)
		{
			UpdatePlayerSpots(context, static_cast<const GuestAddress*>(context)[19]);
		}
		// The site's function pointer and on byte through the .refptr cells the game's own code reads; nullptr when this build
		// has no such site (Longshot 3.x).
		bool PlayerSiteCells(void (**&fn)(void*), volatile std::uint8_t*& on)
		{
			const HMODULE exe = GetModuleHandleW(nullptr);
			auto* fnRef = reinterpret_cast<void (***)(void*)>(ModuleSymbol(exe, ".refptr.hos_site_fn_player_update", false));
			auto* onRef = reinterpret_cast<volatile std::uint8_t**>(ModuleSymbol(exe, ".refptr.hos_site_on_player_update", false));
			if (!fnRef || !onRef || !*fnRef || !*onRef) return false;
			fn = *fnRef;
			on = *onRef;
			return true;
		}

		std::atomic<int> g_spotDiag[4]{};  // test (hk spotstat): player updates, as Link, past the hide / Navi code, spots acquired
		void UpdatePlayerSpots(void* context, GuestAddress actor)
		{
			++g_spotDiag[0];
			g_playerUpdate(context, actor);
			if (Rd<GuestAddress>(actor) != 0x84b45e18) return;
			const auto components = Rd<GuestAddress>(actor + 624);
			if (const auto naviModel = NaviModel(components)) {
				FoundNavi(actor, naviModel);
				return;
			}
			if (actor == g_naviActor) g_naviActor = 0, g_naviModel = 0;
			const auto movement = components ? Rd<GuestAddress>(components + 800) : 0;
			if (movement < 0x1d50 || Rd<GuestAddress>(movement + 24) != actor ||
				Rd<GuestAddress>(movement - 0x1d50) != 0x84b6c460) return;
			g_lifeActor.store(actor, std::memory_order_relaxed);
			++g_spotDiag[1];
			{  // a Link photomode spawned is not the player (see g_spawnedSkeletons)
				const auto mc = components ? Rd<GuestAddress>(components + 8) : 0;
				const auto ms = mc ? Rd<GuestAddress>(mc + 24) : 0;
				const auto ml = ms ? Rd<GuestAddress>(ms + 40) : 0;
				const auto w0 = ml ? Rd<GuestAddress>(ml) : 0;
				const auto m0 = w0 ? Rd<GuestAddress>(w0) : 0;
				if (m0 && IsSpawnedSkeleton(Rd<GuestAddress>(m0 + 248))) return;
			}
			const auto ppos = Rd<std::array<float, 3>>(actor + 796);
			if (std::ranges::all_of(ppos, [](float v) { return std::isfinite(v); })) {
				g_playerPosition[0].store(ppos[0], std::memory_order_relaxed);
				g_playerPosition[1].store(ppos[2], std::memory_order_relaxed);
				g_playerPosition[2].store(ppos[1], std::memory_order_relaxed);
				g_playerPositionValid.store(true, std::memory_order_release);
			}
			const bool wantHide = WantHidePlayer();
			for (auto& g : g_naviGlow)
				if (const auto record = g.load(std::memory_order_relaxed)) PlaceNaviGlow(record, wantHide);
			if (const auto modelComp = Rd<GuestAddress>(components + 8)) {
				if (const auto models = Rd<GuestAddress>(modelComp + 24)) {
					const auto count = Rd<std::uint32_t>(models + 32);
					const auto list = Rd<GuestAddress>(models + 40);
					const std::uint32_t n = (count > 0 && count <= 64) ? count : 1u;
					if (list) {
						std::size_t found = 0;
						std::array<GuestAddress, 16> curModels{};
						std::size_t curCount = 0;
						for (std::uint32_t mi = 0; mi < n && found < kMaxPlayerSkeletons; ++mi) {
							const auto wrapper = Rd<GuestAddress>(list + mi * 8);
							const auto model = wrapper ? Rd<GuestAddress>(wrapper) : 0;
							if (!model) continue;
							if (curCount < curModels.size()) curModels[curCount++] = model;
							if (const auto skel = Rd<GuestAddress>(model + 248)) {
								g_playerSkeletons[found++].store(skel, std::memory_order_relaxed);
							}
						}
						g_playerSkeletonCount.store(found, std::memory_order_release);
						// his body model (the first one, as SampleSceneJoints takes it): which Link, and which way his root faces
						if (curCount) {
							const auto name = Rd<std::array<char, 13>>(curModels[0] - 0x204);
							const std::string_view text(name.data(), strnlen(name.data(), name.size()));
							const int adult = text.starts_with("Player_Adult") ? 1 : text.starts_with("Player_Child") ? 0 : -1;
							if (adult >= 0) {
								if (const auto skel = Rd<GuestAddress>(curModels[0] + 248))
									if (const auto world = Rd<GuestAddress>(skel + 32)) {
										// joint 0's third column = the model's forward, game axes (y up); ours = (x, z, y), yaw from +Y towards +X
										const auto m = Rd<JointMatrix>(world);
										const float fx = m[8], fy = m[10];
										if (std::isfinite(fx) && std::isfinite(fy) && std::hypot(fx, fy) > 1e-4F)
											g_livePlayerYaw.store(static_cast<float>(std::atan2(fx, fy) / kDeg), std::memory_order_relaxed);
									}
								g_livePlayerAdult.store(adult, std::memory_order_relaxed);
								g_livePlayerActor.store(actor, std::memory_order_release);
							}
						}
						// Hide Link = his models drawn 600 m below where they are (model flag 0x100 = "use the offset at +720").
						// His sword, sheath and shield are models of their own that are not in his list: they are found by looking
						// for small models (up to 16 joints) within 1.5 m of his body. Only memory that still is a model is written to.
						// (Flag 0x200 was tried as "not drawn": it hides nothing.)
						constexpr GuestAddress kModelClass = 0x84c28cc8;
						constexpr std::uint16_t kUseOffset = 0x100;
						constexpr float kHideDrop = 600.0F;
						const auto known = [&](GuestAddress m) {
							return std::any_of(g_hiddenPlayerModels.begin(), g_hiddenPlayerModels.begin() + g_hiddenPlayerModelCount,
								[m](const HiddenModelSave& h) { return h.model == m; });
						};
						const auto add = [&](GuestAddress m) {
							if (known(m) || g_hiddenPlayerModelCount >= g_hiddenPlayerModels.size()) return;
							const auto flags = Rd<std::uint16_t>(m + 764);
							g_hiddenPlayerModels[g_hiddenPlayerModelCount++] = { m, flags, (flags & kUseOffset) ? Rd<std::array<float, 3>>(m + 720) : std::array<float, 3>{} };
						};
						if (wantHide) {
							for (std::size_t c = 0; c < curCount; ++c) add(curModels[c]);
							if (const auto navi = g_naviModel; navi && Rd<GuestAddress>(navi) == kModelClass) add(navi);
							const auto now = GetTickCount64();
							const auto bodyWorld = curCount ? Rd<GuestAddress>(Rd<GuestAddress>(curModels[0] + 248) + 32) : 0;
							if (bodyWorld && now >= g_hideScanAt) {
								// every 2 s for the first 10 s (his gear is found in the first one or two), then every 30 s: each scan
								// reads 128 MB on the game's thread (16 ms, a dropped frame each time; the user 2026-11-29 stutter)
								static int scans = 0;
								if (g_hideScanAt == 0) scans = 0;
								g_hideScanAt = now + (++scans < 5 ? 2000 : 30000);
								// Where a model is drawn = its joint + its offset when flag 0x100 is set. Hyrule Field sets that flag itself
								// (offsets in steps of 10 m; his body and his items can have different ones: measured -230 120 410 against
								// -230 130 410), so joints alone put his sword 10 m from his body there. His body's own offset is the one
								// saved before it was moved down.
								auto body = Rd<JointMatrix>(bodyWorld + 64);
								for (std::size_t k = 0; k < g_hiddenPlayerModelCount; ++k)
									if (g_hiddenPlayerModels[k].model == curModels[0])
										for (int a = 0; a < 3; ++a) body[12 + a] += g_hiddenPlayerModels[k].offset[a];
								std::vector<std::uint64_t> buf(8192);
								int seen = 0, taken = 0;
								// ESTIMATE: 64 MB either side of his body model. Measured in Castle Town: his items sat within 45 MB of it;
								// 128 MB takes about 9 ms to read, every 2 s while he is hidden.
								const std::uint64_t lo = (curModels[0] > (64ULL << 20) ? curModels[0] - (64ULL << 20) : 0) & ~0xFFFFULL;
								for (std::uint64_t at = lo; at < lo + (128ULL << 20); at += 65536) {
									if (!SafeCopy(buf.data(), g_base + at, 65536)) continue;
									for (int k = 0; k < 8192; ++k) {
										if (buf[k] != kModelClass) continue;
										const auto m = at + k * 8ULL;
										const auto skel = Rd<GuestAddress>(m + 248);
										const auto world = skel ? Rd<GuestAddress>(skel + 32) : 0;
										if (!world) continue;
										++seen;
										const auto joints = Rd<std::uint16_t>(skel + 72);
										if (joints == 0 || joints > 16 || known(m)) continue;
										bool close = false;
										const auto shift = (Rd<std::uint16_t>(m + 764) & kUseOffset) ? Rd<std::array<float, 3>>(m + 720) : std::array<float, 3>{};
										for (int j = 0; j < 2 && j < joints && !close; ++j) {
											const auto mat = Rd<JointMatrix>(world + 64ULL * j);
											close = std::hypot(mat[12] + shift[0] - body[12], mat[13] + shift[1] - body[13], mat[14] + shift[2] - body[14]) < 1.5F;
										}
										if (!close) continue;
										if (TryAcquireSRWLockShared(&g_sceneLock)) {  // not a character or prop photomode placed
											const bool ours = std::ranges::find(g_sceneRequests, skel, &SceneRequest::skeleton) != g_sceneRequests.end();
											ReleaseSRWLockShared(&g_sceneLock);
											if (ours) continue;
										}
										add(m);
										++taken;
									}
								}
								log::Info("hookshot: hide Link: {} models looked at in {} ms, {} near him added ({} hidden in all)", seen, GetTickCount64() - now, taken, g_hiddenPlayerModelCount);
							}
							for (std::size_t k = 0; k < g_hiddenPlayerModelCount; ++k) {
								const auto m = g_hiddenPlayerModels[k].model;
								if (Rd<GuestAddress>(m) != kModelClass) continue;
								const auto& o = g_hiddenPlayerModels[k].offset;
								Wr(m + 720, std::array{ o[0], o[1] - kHideDrop, o[2] });
								Wr(m + 764, static_cast<std::uint16_t>(Rd<std::uint16_t>(m + 764) | kUseOffset));
							}
						} else if (g_hiddenPlayerModelCount > 0) {
							for (std::size_t k = 0; k < g_hiddenPlayerModelCount; ++k) {
								const auto m = g_hiddenPlayerModels[k].model;
								if (Rd<GuestAddress>(m) != kModelClass) continue;
								Wr(m + 720, g_hiddenPlayerModels[k].offset);
								if (!(g_hiddenPlayerModels[k].flags & kUseOffset)) Wr(m + 764, static_cast<std::uint16_t>(Rd<std::uint16_t>(m + 764) & ~kUseOffset));
							}
							g_hiddenPlayerModelCount = 0;
							g_hideScanAt = 0;
						}
					}
				}
			}
			ApplyWorldHide();
			ApplyReplayLootHide();
			UpdateSceneActors(context);
			if (const int pp = g_pointProbe.exchange(0); pp) {  // (lab: native point probe)
				auto* image = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
				const auto sp = FindSpotPool();
				const auto ppool = sp.manager ? Rd<GuestAddress>(sp.manager + 88) : 0;
				if (!ppool || Rd<GuestAddress>(ppool) != 0x84baa8e0 || Rd<std::uint32_t>(ppool + 60) != 400) log::Info("hookshot: point probe: no point pool");
				else if (pp == 1 && !g_pointSlot.load()) {
					const auto before = Rd<std::uint32_t>(ppool + 72);
					const auto p = CallGuestFunction(context, reinterpret_cast<GuestFunction>(image + HostRva("f_831e9f30", 0x1690ddf0)), ppool);
					log::Info("hookshot: point probe: acquired 0x{:x} (type {:x}), active {} -> {}", p, p ? Rd<GuestAddress>(p) : 0, before, Rd<std::uint32_t>(ppool + 72));
					if (p && Rd<GuestAddress>(p) == 0x84baadb0) { DumpGuest("point probe fresh", p); Wr(p + 248, GuestAddress{ 0 }); ApplyProbePoint(p); g_pointSlot = p; }
				} else if (pp == 1) ApplyProbePoint(g_pointSlot.load());
				else if (pp == 2 && g_pointSlot.load()) {
					const auto p = g_pointSlot.exchange(0);
					Wr(p + 306, static_cast<std::uint8_t>(Rd<std::uint8_t>(p + 306) & ~1));
					CallGuestFunction(context, reinterpret_cast<GuestFunction>(image + HostRva("f_80af0f10", 0x113186a0)), ppool, p);
					log::Info("hookshot: point probe: returned 0x{:x}, active {}", p, Rd<std::uint32_t>(ppool + 72));
				}
			}
			++g_spotDiag[2];
			if (!TryAcquireSRWLockExclusive(&g_spotLock)) return;
			if (g_requestedSpotCount || g_ownedPool) {
				const auto pool = FindSpotPool();
				if (pool.address) {
					if (g_ownedPool != pool.address) {
						g_ownedSpots = {};
						g_ownedPool = 0;
					}
					for (std::size_t i = 0; i < g_ownedSpots.size(); ++i) {
						auto& owned = g_ownedSpots[i];
						if (owned.address && !IsOwnedSpot(pool, owned)) owned = {};
						if (i >= g_requestedSpotCount) {
							if (owned.address) {
								MuteNativeSpot(owned.address);
								CallGuestFunction(context, g_returnSpot, pool.address, owned.address);
								owned = {};
							}
							continue;
						}
						bool added = false;
						if (!owned.address) {
							const auto spot = CallGuestFunction(context, g_acquireSpot, pool.address);
							if (!spot || !IsActiveSpot(pool, spot)) continue;
							Wr(spot + 248, GuestAddress{ 0 });
							owned.address = spot;
							owned.attachment = Rd<GuestAddress>(spot + 256);
							g_ownedPool = pool.address;
							++g_spotDiag[3];
							added = true;
						}
						if (added || owned.applied != g_requestedSpots[i] || !(Rd<std::uint8_t>(owned.address + 306) & 1)) {
							owned.applied = g_requestedSpots[i];
							ApplyNativeSpot(owned.address, owned.applied);
						}
					}
					if (!g_requestedSpotCount) g_ownedPool = 0;
				}
			}
			ReleaseSRWLockExclusive(&g_spotLock);
		}

		GuestFunction g_battlePresentationInit = nullptr;
		void BattlePresentationInitHook(void* context)
		{
			auto* args = static_cast<GuestAddress*>(context);
			if (!g_allowBossMusic.load(std::memory_order_relaxed) &&
				g_pendingMonsterSpawns.load(std::memory_order_relaxed) > 0 &&
				static_cast<std::uint32_t>(args[2]) == 0 && args[0] && args[1]) {
				const auto actor = Rd<GuestAddress>(args[1]);
				if (actor) {
					Wr(args[0] + 24, actor);
					args[0] = 1;
					log::Info("Longshot: suppressed BattlePresentationParam (boss music) for spawned monster actor 0x{:x}", actor);
					return;
				}
			}
			g_battlePresentationInit(context);
		}

		bool InstallNativeSpotHook()
		{
			if (!CanUseNativeSpots()) return false;
			static const bool installed = [] {
				auto* image = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
				g_acquireSpot = reinterpret_cast<GuestFunction>(image + HostRva("f_831ea5d0", 0x1690fbc0));
				g_returnSpot = reinterpret_cast<GuestFunction>(image + HostRva("f_80af1050", 0x11319730));
				void (**siteFn)(void*) = nullptr;
				volatile std::uint8_t* siteOn = nullptr;
				const bool site = PlayerSiteCells(siteFn, siteOn);  // (Longshot 4.0)
				auto* target = site ? nullptr : image + HostRva("hos_oot_lift_player", 0x205f5630);
				const auto created = site ? MH_OK : MH_CreateHook(target, reinterpret_cast<void*>(&UpdatePlayerSpots), reinterpret_cast<void**>(&g_playerUpdate));
				if (created == MH_OK) {
					// All scene hooks are switched on together: each MH_EnableHook stops every thread of the game while it patches,
					// and in the lab the first Hide took about 0.4 s with two of them (a 577 ms gap between frames, run stutter1,
					// 2026-11-29: the user hears the music stutter).
					constexpr std::uint8_t effectEntry[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xec, 0x38, 0x01, 0x00, 0x00 };
					auto* effect = image + HostRva("f_8012ba70", 0x15a0790);
					const bool effectHook = HostCodeMatches(image, static_cast<std::size_t>(effect - image), effectEntry) &&
						MH_CreateHook(effect, reinterpret_cast<void*>(&SetEffectMatrixHook), reinterpret_cast<void**>(&g_setEffectMatrix)) == MH_OK;
					constexpr std::uint8_t battleEntry[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x48 };
					const std::size_t battleRva = HostRva("f_82dec550", 0x14F2DE80);
					auto* battle = image + battleRva;
					const bool battleHook = HostCodeMatches(image, battleRva, battleEntry) &&
						MH_CreateHook(battle, reinterpret_cast<void*>(&BattlePresentationInitHook), reinterpret_cast<void**>(&g_battlePresentationInit)) == MH_OK;
					if (target) MH_QueueEnableHook(target);
					if (effectHook) MH_QueueEnableHook(effect);
					if (battleHook) MH_QueueEnableHook(battle);
					const auto enabled = MH_ApplyQueued();
					if (enabled == MH_OK) {
						if (site) {
							g_sitePlayerPrev = *siteOn ? *siteFn : nullptr;
							g_playerUpdate = &PlayerSiteChain;
							*siteFn = &PlayerSite;
							std::atomic_thread_fence(std::memory_order_seq_cst);
							*siteOn = 1;
							log::Info("Longshot 4: the player_update site is photomode's (it was {}, 0x{:x})", g_sitePlayerPrev ? "on" : "off",
								reinterpret_cast<std::uintptr_t>(g_sitePlayerPrev));
						}
						if (effectHook) log::Info("Longshot: effect matrix hook in (Navi's glow hides with Link)");
						else log::Info("Longshot: no effect matrix hook: Navi's glow stays when Link is hidden");
						if (battleHook) log::Info("Longshot: BattlePresentationParam hook in (spawned bosses will not trigger boss music)");
						else log::Info("Longshot: no BattlePresentationParam hook");
						return true;
					}
					if (battleHook) MH_RemoveHook(battle);
					if (effectHook) MH_RemoveHook(effect);
					log::Info("Longshot: could not enable native spotlight updates ({})", static_cast<int>(enabled));
					if (target) MH_RemoveHook(target);
				} else {
					log::Info("Longshot: could not install native spotlight updates ({})", static_cast<int>(created));
				}
				return false;
			}();
			return installed;
		}
	}

	bool CanUseNativeSpots()
	{
		if (!g_longshot) return false;
		static const bool matches = [] {
			const auto* image = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			constexpr std::uint8_t playerEntry[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xec, 0xc8 };
			constexpr std::uint8_t acquireEntry[] = { 0x48, 0x83, 0xec, 0x28, 0x48, 0x89, 0xce, 0x48, 0xbf, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x41, 0xbe, 0xec, 0xa5, 0x1e, 0x83 };
			constexpr std::uint8_t returnEntry[] = { 0x48, 0x83, 0xec, 0x38, 0x48, 0x89, 0xce, 0x49, 0xbf, 0x20, 0x12, 0xca, 0x84, 0x00, 0x10, 0x00, 0x00 };
			void (**siteFn)(void*) = nullptr;
			volatile std::uint8_t* siteOn = nullptr;
			const bool site = PlayerSiteCells(siteFn, siteOn);  // (Longshot 4.0: the player_update site instead of hos_oot_lift_player)
			return (site || HostCodeMatches(image, HostRva("hos_oot_lift_player", 0x205f5630), playerEntry)) &&
				HostCodeMatches(image, HostRva("f_831ea5d0", 0x1690fbc0) + 0xc, acquireEntry) && HostCodeMatches(image, HostRva("f_80af1050", 0x11319730) + 0xc, returnEntry);
		}();
		return matches;
	}

	void SetNativeSpots(std::span<const NativeSpot> lights)
	{
		if (!g_longshot || (!lights.empty() && !InstallNativeSpotHook())) return;
		AcquireSRWLockExclusive(&g_spotLock);
		const auto count = std::min(lights.size(), g_requestedSpots.size());
		const auto staged = lights.first(count);
		// frozen, or monsters held (a take's stand-in monsters hold them too): the player update that creates and moves the spots
		// does not run then (lab lt4 / lt5, 2026-12-07: no player update at all while a take played, so a light added there never came)
		const bool held = g_frozen.load() || MonsterHold();
		if (g_ownedPool && (count < g_requestedSpotCount ||
			(held && !std::ranges::equal(staged, std::span(g_requestedSpots).first(g_requestedSpotCount))))) {
			// The render thread can change fields on our existing spots while the actor update is paused.
			// Pool creation and return stay on the game thread.
			const auto pool = FindSpotPool();
			if (pool.address == g_ownedPool) {
				for (std::size_t i = 0; i < g_ownedSpots.size(); ++i) {
					auto& owned = g_ownedSpots[i];
					if (!IsOwnedSpot(pool, owned)) continue;
					if (i >= count) MuteNativeSpot(owned.address);
					else if (held && (owned.applied != staged[i] || !(Rd<std::uint8_t>(owned.address + 306) & 1))) {
						ApplyNativeSpot(owned.address, staged[i]);
						owned.applied = staged[i];
					}
				}
			}
		}
		const auto previousCount = g_requestedSpotCount;
		std::copy_n(lights.begin(), count, g_requestedSpots.begin());
		g_requestedSpotCount = count;
		if (g_frozen.load() && count != previousCount) {
			AllowFrozenUpdates(750);
		}
		if (MonsterHold() && count != previousCount) {  // (the hold is lifted for a moment so the player update makes / returns the spot)
			const auto until = GetTickCount64() + 400;  // ESTIMATE: a few game updates
			auto previous = g_monsterLiftUntil.load();
			while (previous < until && !g_monsterLiftUntil.compare_exchange_weak(previous, until)) {}
		}
		ReleaseSRWLockExclusive(&g_spotLock);
	}

	bool CanBuildScene()
	{
		if (!CanUseNativeSpots()) return false;
		static const bool verified = [] {
			const auto* image = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			constexpr std::uint8_t eventEntry[] = { 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x89, 0xce, 0x48, 0xbf };
			constexpr std::uint8_t getRef[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x38 };
			constexpr std::uint8_t dropRef[] = { 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x28, 0x48, 0xbf };
			constexpr std::uint8_t transform[] = { 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x28 };
			return HostCodeMatches(image, kSceneBeginRva(), eventEntry) && HostCodeMatches(image, kScenePollRva(), eventEntry) &&
				HostCodeMatches(image, kSceneLeaveRva(), eventEntry) && HostCodeMatches(image, kSceneGetRefRva(), getRef) &&
				HostCodeMatches(image, kSceneDropRefRva(), dropRef) && HostCodeMatches(image, kSceneTransformRva(), transform);
		}();
		return verified;
	}

	bool CanUseScenePresets()
	{
		if (!CanBuildScene()) return false;
		static const bool verified = [] {
			const auto* image = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			constexpr std::uint8_t entry[]{ 0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x89, 0xce, 0x48, 0xbf };
			return HostCodeMatches(image, kScenePoseRva(), entry);
		}();
		return verified;
	}

	bool CanEditSceneJoints()
	{
		if (!CanBuildScene()) return false;
		static const bool verified = [] {
			const auto* image = reinterpret_cast<const std::uint8_t*>(GetModuleHandleW(nullptr));
			constexpr std::uint8_t lookup[]{ 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xec, 0x38 };
			constexpr std::uint8_t calc[]{ 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xec, 0x98, 0x01, 0x00, 0x00 };
			return HostCodeMatches(image, kFindSceneJointRva(), lookup) && HostCodeMatches(image, kCalculateSceneJointsRva(), calc);
		}();
		return verified;
	}

	const std::vector<SceneAsset>& SceneAssets()
	{
		static const auto assets = [] {
			std::vector<SceneAsset> entries{
				{ "Obj_HrlCity_Shop_Bed_A_01", "Castle Town Bed", false, {}, {}, SceneCategory::Item },
				{ "Npc_Hylia_Soldier_001", "Castle Town Guard", true, kGuardPoses, {}, SceneCategory::Npc }
			};
			if (!g_longshot) return entries;
			std::error_code ec;
			std::filesystem::path romfs = L"romfs";
			int count = 0;
			if (auto argv = CommandLineToArgvW(GetCommandLineW(), &count)) {
				for (int i = 1; i < count; ++i) {
					const std::wstring_view arg(argv[i]);
					if (arg == L"--romfs" && i + 1 < count) romfs = argv[++i];
					else if (arg.starts_with(L"--romfs=")) romfs = arg.substr(8);
				}
				LocalFree(argv);
			}
			if (romfs == L"romfs" && !std::filesystem::is_directory(romfs, ec)) {
				wchar_t module[MAX_PATH]{};
				GetModuleFileNameW(nullptr, module, MAX_PATH);
				romfs = std::filesystem::path(module).parent_path().parent_path() / L"romfs";
			}
			ec.clear();
			const auto directory = romfs / L"Pack" / L"Actor";
			// The actor packs' file names. Longshot 3.x keeps the game's files in a romfs folder; Longshot 4.0 reads them straight
			// from the player's .nup and keeps no folder, but its data\longshot_romfs.idx (beside the game exe) holds every
			// file's path as plain text ("Pack/Actor/<name>.pack.zs").
			std::vector<std::wstring> actorFiles;
			for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec))
				actorFiles.push_back(it->path().filename().wstring());
			if (actorFiles.empty()) {
				wchar_t module[MAX_PATH]{};
				GetModuleFileNameW(nullptr, module, MAX_PATH);
				const auto idx = std::filesystem::path(module).parent_path() / L"data" / L"longshot_romfs.idx";
				if (std::ifstream in(idx, std::ios::binary); in) {
					const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
					constexpr std::string_view head = "Pack/Actor/", tail = ".pack.zs";
					// (the paths follow each other with no separator: "...pack.zsPack/Actor/Next.pack.zs")
					for (std::size_t at = data.find(head); at != std::string::npos; at = data.find(head, at + head.size())) {
						const std::size_t from = at + head.size(), end = data.find(tail, from);
						if (end == std::string::npos || end - from > 120) continue;
						const std::string_view name(data.data() + from, end - from + tail.size());
						if (!std::ranges::all_of(name.substr(0, end - from), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; })) continue;
						actorFiles.emplace_back(name.begin(), name.end());
					}
					log::Info("Longshot: {} actor packs listed in {}", actorFiles.size(), idx.string());
				}
			}
			std::ranges::sort(actorFiles);
			actorFiles.erase(std::unique(actorFiles.begin(), actorFiles.end()), actorFiles.end());
			const auto hasPack = [&actorFiles](const std::string& pack) {
				const std::wstring file = std::wstring(pack.begin(), pack.end()) + L".pack.zs";
				return std::ranges::binary_search(actorFiles, file);
			};
			for (const SceneAsset& actor : {
				SceneAsset{ "Animal_Epona_Child", "Epona (Young)", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Epona_Adult", "Epona (Adult)", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Horse_For_Ganondorf", "Ganondorf's Horse", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Horse_For_Ingo", "Ingo's Horse", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Horse_For_Zelda", "Zelda's Horse", true, {}, {}, SceneCategory::Animal },
								SceneAsset{ "Player_Adult", "Link (Adult)", true, kAdultLinkPoses, {}, SceneCategory::Main },
				SceneAsset{ "Player_Child", "Link (Child)", true, kChildLinkPoses, {}, SceneCategory::Main },
				SceneAsset{ "Enemy_Stalfos_Haribote", "Stalfos (Display)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Enemy_Dinolfos_Haribote", "Dinolfos (Display)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Dm_Enemy_MiddleBoss_IronKnuckle_Nabooru", "Nabooru (Iron Knuckle cutscene)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Dm_Poe_Joelle", "Joelle (Cutscene)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Dm_Poe_Amy", "Amy (Cutscene)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Dm_Poe_Beth", "Beth (Cutscene)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Dm_Poe_Meg", "Meg (Cutscene)", true, {}, {}, SceneCategory::Monster },
				SceneAsset{ "Animal_Dog_Richard", "Richard (Dog)", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Dog_Brown", "Brown Dog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Dog_White", "White Dog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Cat", "Cat", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Cow", "Cow", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Cucco", "Cucco", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Cucco_GerudoValley", "Gerudo Valley Cucco", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_SuperCucco", "Super Cucco", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Frog_Blue", "Blue Frog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Frog_Gray", "Gray Frog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Frog_LightBlue", "Light Blue Frog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Frog_Red", "Red Frog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Animal_Frog_Yellow", "Yellow Frog", true, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Obj_Common_Bed_A_01", "Bed (Common)", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_Chair_BombBoringMarket", "Market Bench", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_InsideGanonCastle_IronKnuckle_Chair_A_01", "Stone Throne", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_CandleStick_A_01", "Candlestick", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_InsideGanonCastle_CandleStand_A_01", "Tall Candle Stand", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_HrlCity_Shop_TBox_A_01", "Treasure Chest", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_BrokenBox_A_01", "Wooden Crate", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_HrlCity_SignBoard_A_01", "Castle Town Signboard", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_Gerudo_PotFurnace_A_01", "Gerudo Brazier", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_GoronCity_LargePot_A_01", "Goron Large Pot", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Obj_AmosStatue_A_01", "Armos Statue", false, {}, {}, SceneCategory::Item },
				SceneAsset{ "Animal_Butterfly", "Butterfly", false, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Dm_Animal_Kokiri_Insect_A", "Kokiri Forest Insect (Cutscene)", false, {}, {}, SceneCategory::Animal },
				SceneAsset{ "Dm_Animal_Pigeon", "Pigeon (Cutscene)", true, {}, {}, SceneCategory::Animal }
			}) {
				if (hasPack(actor.pack)) entries.push_back(actor);
			}
			struct NamedEquipment { std::string_view pack, label; };
			constexpr NamedEquipment kNamedEquipment[]{
				{ "Npc_Equipment_001", "Deku Stick (Small)" },
				{ "Npc_Equipment_002", "Wooden Stick" },
				{ "Npc_Equipment_003", "Gerudo Glaive" },
				{ "Npc_Equipment_004", "Royal Guard Halberd" },
				{ "Npc_Equipment_005", "Gerudo Scimitar" },
				{ "Npc_Equipment_006", "Pitchfork" },
				{ "Npc_Equipment_007", "Feed Bucket" },
				{ "Npc_Equipment_008", "Delivery Box" },
				{ "Npc_Equipment_009", "Fairy Ocarina" },
				{ "Npc_Equipment_011", "Dampe's Shovel" },
				{ "Npc_Equipment_012", "Dampe's Lantern" },
				{ "Npc_Equipment_014", "Market Prop" },
				{ "Npc_Equipment_015", "Fishing Pond Owner's Hat" },
				{ "Npc_Equipment_016", "Paper Ledger" },
				{ "Npc_Equipment_017", "Lon Lon Milk Bottle" },
				{ "Npc_Equipment_018", "Poe Lantern" },
				{ "Npc_Equipment_020", "Zora Bottle" },
				{ "Npc_Equipment_021", "Deku Shield" },
				{ "Npc_Equipment_022", "Biggoron's Hammer" },
				{ "Npc_Equipment_023", "Pencil & Chalk" },
				{ "Npc_Equipment_024", "Notebook" },
				{ "Npc_Equipment_025", "Kokiri Clay Tablet" },
				{ "Npc_Equipment_026", "Gerudo Jeweled Blade" },
				{ "Npc_Equipment_027", "Gerudo Bowl" },
				{ "Npc_Equipment_028", "Castle Guard Spear" },
				{ "Npc_Equipment_Mask_Bunny", "Bunny Hood" },
				{ "Npc_Equipment_Mask_Keaton", "Keaton Mask" },
				{ "Npc_Equipment_Mask_Skull", "Skull Mask" },
				{ "Npc_Equipment_Mask_Spooky", "Spooky Mask" }
			};
			for (const auto& file : actorFiles) {
				auto name = file;
				const bool cutscene = name.starts_with(L"Dm_Npc_");
				if ((!cutscene && !name.starts_with(L"Npc_")) || !name.ends_with(L".pack.zs")) continue;
				name.resize(name.size() - 8);
				const std::size_t prefix = cutscene ? 7 : 4;
				if (name.size() <= prefix || name.size() >= 128 || !std::ranges::all_of(name, [](wchar_t c) {
					return c == L'_' || (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
				})) continue;
				std::string pack;
				for (wchar_t c : name) pack.push_back(static_cast<char>(c));
				if (pack == entries[1].pack) continue;
				// Hide abstract base templates and non-visual event triggers.
				if (pack.ends_with("_Base") || pack == "Npc_EventStarter" || pack == "Npc_Dream") continue;
				// A cutscene double of a character that also has a normal version is left out: it glows (its cutscene lighting
				// could not be taken off). Characters that only exist as a cutscene version (Ganondorf, Rauru, ...) stay.
				if (cutscene) {
					if (hasPack(pack.substr(3))) continue;
				}
				std::string label = pack.substr(prefix);
				std::ranges::replace(label, '_', ' ');
				const auto named = std::ranges::find(kNamedSceneCharacters, pack, &NamedSceneCharacter::pack);
				const auto equip = std::ranges::find(kNamedEquipment, pack, &NamedEquipment::pack);
				SceneCategory category = SceneCategory::Npc;
				bool jointEdits = true;
				if (equip != std::end(kNamedEquipment)) {
					label = std::string(equip->label);
					category = SceneCategory::Item;
					jointEdits = false;
				} else if (pack.starts_with("Npc_Equipment_")) {
					category = SceneCategory::Item;
					jointEdits = false;
				} else if (pack.find("Poe") != std::string::npos || pack.find("SkullKid") != std::string::npos) {
					category = SceneCategory::Monster;
				} else if (pack.find("_Shop_") != std::string::npos || pack.find("BottleShop") != std::string::npos) {
					category = SceneCategory::Shop;
					if (named != std::end(kNamedSceneCharacters)) label = named->label;
				} else if (named != std::end(kNamedSceneCharacters)) {
					label = named->label;
					// main characters: the story's own (the user: "I dont really consider Running Man to be a main character")
					static constexpr std::string_view kMain[]{ "Zelda", "Sheik", "Ganondorf", "Impa", "Rauru", "Saria", "Malon", "Talon", "Mido",
						"Goron_Darunia_", "Ruto", "KingZora", "Nabooru", "Kotake", "Koume", "Kaepora" };
					if (std::ranges::any_of(kMain, [&](std::string_view name) { return pack.find(name) != std::string::npos; }))
						category = SceneCategory::Main;
				} else if (cutscene) {
					label += " (Cutscene)";
					if (pack.find("Zelda") != std::string::npos || pack.find("Ganondorf") != std::string::npos ||
						pack.find("Impa") != std::string::npos || pack.find("Rauru") != std::string::npos ||
						pack.find("Nabooru") != std::string::npos || pack.find("Darunia") != std::string::npos ||
						pack.find("Saria") != std::string::npos || pack.find("Ruto") != std::string::npos ||
						pack.find("Kotake") != std::string::npos || pack.find("Koume") != std::string::npos)
						category = SceneCategory::Main;
				}
				const auto poses = named == std::end(kNamedSceneCharacters) ? std::span<const ScenePose>{} : named->poses;
				const auto expressions = named == std::end(kNamedSceneCharacters) ? std::span<const ScenePose>{} : named->expressions;
				entries.push_back({ std::move(pack), std::move(label), jointEdits, poses, expressions, category });
			}
			// Link's own gear (the user 2026-11-28: "we need more of the actual basic items too, swords, shields, pretty much any gear
			// that link uses"): the game's Weapon_ actors (what Link holds) and a few Item_ ones that have no Weapon_ twin, offered
			// in Add Items when the pack is in the game's files. NOT spawned in the lab yet: a Weapon_ actor normally has Link as its
			// owner, so whether each one spawns alone (and stays put) is unchecked.
			static constexpr NamedEquipment kLinkGear[]{
				{ "Weapon_Sword_Kokiri", "Kokiri Sword" }, { "Weapon_Sword_Master", "Master Sword" },
				{ "Weapon_Sword_Biggoron", "Biggoron's Sword" }, { "Weapon_Sword_Giant", "Giant's Knife" },
				{ "Weapon_Sword_BrokenGiant", "Broken Giant's Knife" }, { "Weapon_Sword_DarkLinkSword", "Dark Link's Sword" },
				// Kokiri Sword Sheath left out: Weapon_Sheath_Kokiri (and Weapon_Sheath_070 / Weapon_Lsheath_059) draw nothing when spawned alone (lab 2026-11-29)
				{ "Weapon_Shield_Deku", "Deku Shield (Link's)" }, { "Weapon_Shield_Hylian", "Hylian Shield" },
				{ "Weapon_Shield_Mirror", "Mirror Shield" }, { "Weapon_Shield_DarkLinkShield", "Dark Link's Shield" },
				{ "Weapon_Range_Bow", "Fairy Bow" },
				// Arrows for action shots (the user 2026-11-29): the pause-menu ("Pouch_") models draw alone; Item_Arrow_* and NormalArrow
				// draw nothing, Obj_Arrow_Fire is only the flame (lab arrows1). The nocked bow is its own model (no draw states).
				{ "Pouch_Arrow_Normal", "Arrow" }, { "Pouch_Arrow_Fire", "Fire Arrow" }, { "Pouch_Arrow_Ice", "Ice Arrow" }, { "Pouch_Arrow_Light", "Light Arrow" },
				{ "Pouch_Range_BowAndArrow_Normal", "Bow with Arrow Nocked" }, { "Pouch_Range_BowAndArrow_Fire", "Bow with Fire Arrow" },
				{ "Pouch_Range_BowAndArrow_Ice", "Bow with Ice Arrow" }, { "Pouch_Range_BowAndArrow_Light", "Bow with Light Arrow" },
				{ "Shop_ArrowBundle_01", "Arrow Bundle" },
				// the quiver: Weapon_Quiver_001 (a sheath Link owns) never finishes spawning alone, so the game's pickup model is offered.
				// It stays where it was placed: moving it or holding it (transform part or root joints) does not move it (lab 2026-11-29).
				{ "Item_Quiver_Large", "Quiver" }, { "Weapon_Range_SlingShot", "Fairy Slingshot" },
				{ "Weapon_Range_Hookshot", "Hookshot" }, { "Weapon_Range_Longshot", "Longshot" },
				{ "Weapon_Boomerang", "Boomerang" }, { "Weapon_Hammer", "Megaton Hammer" }, { "Weapon_DekuStick", "Deku Stick (Link's)" },
				{ "Weapon_FishingRod", "Fishing Rod" },
				{ "Weapon_Bottle", "Empty Bottle" }, { "Weapon_Bottle_Fairy", "Bottled Fairy" }, { "Weapon_Bottle_RedPotion", "Red Potion" },
				{ "Weapon_Bottle_GreenPotion", "Green Potion" }, { "Weapon_Bottle_BluePotion", "Blue Potion" },
				{ "Weapon_Bottle_Milk", "Lon Lon Milk" }, { "Weapon_Bottle_Poe", "Bottled Poe" }, { "Weapon_Bottle_BigPoe", "Bottled Big Poe" },
				{ "Weapon_Bottle_Bug", "Bottled Bug" }, { "Weapon_Bottle_Fish", "Bottled Fish" }, { "Weapon_Bottle_BlueFire", "Blue Fire" },
				{ "Weapon_Bottle_Letter", "Ruto's Letter" },
				{ "Item_Ocarina_Time", "Ocarina of Time" }, { "Item_Mask_Truth", "Mask of Truth" }, { "Item_Mask_Goron", "Goron Mask" },
				{ "Item_Mask_Zora", "Zora Mask" }, { "Item_Mask_Gerudo", "Gerudo Mask" },
			};
			for (const auto& gear : kLinkGear) {
				if (!hasPack(std::string(gear.pack))) continue;
				const std::span<const ScenePose> states = gear.pack == "Weapon_Range_Bow" ? std::span<const ScenePose>(kBowPoses)
					: gear.pack == "Weapon_Range_SlingShot" ? std::span<const ScenePose>(kSlingshotPoses)
					: gear.pack.starts_with("Weapon_Shield_") ? std::span<const ScenePose>(kShieldPoses) : std::span<const ScenePose>{};
				entries.push_back({ std::string(gear.pack), std::string(gear.label), false, states, {}, SceneCategory::Item });
			}
			// Monsters the game placed can be clicked and edited like an NPC (the user 2026-11-28), but they are not offered to add:
			// a spawned monster runs its own AI (attacks, flees, despawns). Only the ones listed above can be added.
			const std::size_t editOnlyFrom = entries.size();
			for (const auto& file : actorFiles) {
				auto name = file;
				if (!name.starts_with(L"Enemy_") || !name.ends_with(L".pack.zs")) continue;
				name.resize(name.size() - 8);
				if (name.size() <= 6 || name.size() >= 128 || !std::ranges::all_of(name, [](wchar_t c) {
					return c == L'_' || (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
				})) continue;
				std::string pack;
				for (wchar_t c : name) pack.push_back(static_cast<char>(c));
				if (std::ranges::any_of(std::span(entries).first(editOnlyFrom), [&pack](const SceneAsset& a) { return a.pack == pack; })) continue;
				// plain names (the user 2026-11-30: "rename all the bosses, so they don't have middle boss or dungeon boss but just their
				// names"; Dark Link was "MiddleBoss DarkLink", sorted under M): the DungeonBoss_ / MiddleBoss_ part dropped, words split
				// at capitals (FlareDancer -> Flare Dancer). Two bosses take their names from the game: King Dodongo, Queen Gohma.
				std::string_view rest = std::string_view(pack).substr(6);
				for (const std::string_view prefix : { "DungeonBoss_", "MiddleBoss_" })
					if (rest.starts_with(prefix)) rest.remove_prefix(prefix.size());
				std::string label;
				for (std::size_t c = 0; c < rest.size(); ++c) {
					const char ch = rest[c];
					if (ch == '_') { label.push_back(' '); continue; }
					if (c > 0 && ch >= 'A' && ch <= 'Z' && rest[c - 1] >= 'a' && rest[c - 1] <= 'z') label.push_back(' ');
					label.push_back(ch);
				}
				if (pack == "Enemy_DungeonBoss_Dodongo") label = "King Dodongo";
				else if (pack == "Enemy_DungeonBoss_Gohma") label = "Queen Gohma";
				else if (pack == "Enemy_Guay_Boss") label = "Guay (Boss)";
				else if (pack == "Enemy_MiddleBoss_IronKnuckle_Nabooru") label = "Iron Knuckle (Nabooru)";
				std::span<const ScenePose> stances{};
				for (const auto& m : kMonsterPoses) if (m.pack == pack) stances = m.poses;
				SceneAsset monster{ std::move(pack), std::move(label), true, stances, {}, SceneCategory::Monster };
				monster.editOnly = true;
				entries.push_back(std::move(monster));
			}
			// the game's items and weapons (arrows, bombs, seeds ...) for the world replay's stand-ins only
			for (const auto& file : actorFiles) {
				auto name = file;
				if (!(name.starts_with(L"Item_") || name.starts_with(L"Weapon_") || name.starts_with(L"Obj_Rupee") || name.starts_with(L"Obj_Heart") || name == L"Obj_Bomb.pack.zs" || name == L"Obj_Bombchu.pack.zs" ||
					name.starts_with(L"EnvironmentalAnimal_") || name.starts_with(L"Animal_") || name.starts_with(L"Horse_")) || !name.ends_with(L".pack.zs")) continue;  // (animals not in the Studio list: a wagon horse)  // (bird swarms: their children are recorded as <swarm>_Child<n>)
				name.resize(name.size() - 8);
				if (name.size() >= 128 || !std::ranges::all_of(name, [](wchar_t c) { return c == L'_' || (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z'); })) continue;
				std::string pack;
				for (wchar_t c : name) pack.push_back(static_cast<char>(c));
				if (std::ranges::any_of(entries, [&pack](const SceneAsset& a) { return a.pack == pack; })) continue;
				SceneAsset item{ pack, pack, false, {}, {}, SceneCategory::Item };
				item.replayOnly = true;
				entries.push_back(std::move(item));
			}
			// a boss whose plain name is also a plain monster's (Lizalfos, Meg) says so
			for (std::size_t i = editOnlyFrom; i < entries.size(); ++i) {
				auto& e = entries[i];
				if (e.pack.find("Boss_") == std::string::npos) continue;
				if (std::ranges::any_of(entries, [&e](const SceneAsset& o) { return &o != &e && o.category == SceneCategory::Monster && o.label == e.label; }))
					e.label += " (Boss)";
			}
			std::ranges::sort(std::span(entries).subspan(2), {}, &SceneAsset::label);
			const auto directoryText = directory.u8string();
			log::Info("Longshot: scene catalog contains {} entries ({} monsters to edit only) from {}", entries.size(), entries.size() - editOnlyFrom,
				std::string_view(reinterpret_cast<const char*>(directoryText.data()), directoryText.size()));
			return entries;
		}();
		return assets;
	}

	void SetSceneActors(std::span<const SceneActor> actors, bool sampleJoints)
	{
		if (!g_longshot || (!actors.empty() && (!CanBuildScene() || !InstallNativeSpotHook()))) return;
		// Fast path: when the requested actor list and joint-sampling flag haven't changed since the previous frame,
		// avoid copying all actors, hashing pose bank entries, and taking the exclusive g_sceneLock (which blocks game threads).
		static std::vector<SceneActor> s_lastActors;
		// Not taken while the joint hooks are wanted but could not go in yet (the slow path tries again), after the pose bank
		// changed (the bank choices below are mapped against it), or after the shopkeeper switch changed.
		static bool s_lastSample = false, s_hasLast = false, s_hookPending = false, s_lastShopStand = false;
		static unsigned s_lastBank = 0;
		const unsigned bankNow = g_bankGeneration.load(std::memory_order_relaxed);
		const bool shopStand = g_shopStand.load(std::memory_order_relaxed);
		if (s_hasLast && !s_hookPending && s_lastBank == bankNow && s_lastShopStand == shopStand &&
			s_lastSample == sampleJoints && s_lastActors.size() == actors.size() &&
			std::equal(actors.begin(), actors.end(), s_lastActors.begin())) {
			if (g_monsterInWorld.load(std::memory_order_relaxed)) g_monsterSeen = GetTickCount64();
			return;
		}
		s_lastActors.assign(actors.begin(), actors.end());
		s_lastSample = sampleJoints;
		s_lastBank = bankNow, s_lastShopStand = shopStand;
		s_hasLast = true;
		const auto& assets = SceneAssets();
		// A shopkeeper's idle is leaning on her counter (arms out, palms forward, with no counter there): with Idle on she
		// keeps the held standing pose instead (the user: "switching idle animations on breaks her default pose").
		std::vector<SceneActor> own(actors.begin(), actors.end());
		for (auto& actor : own) {
			if (shopStand && actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size() &&
				assets[actor.asset].pack.find("_Shop_") != std::string::npos)
				actor.idleAnim = false;
			// a Rotate quaternion that is only a turn about the vertical is a plain yaw here: the game's placement turns the
			// character, and it does not count as a joint edit (HasJointEdits / WantsHold: tilt only)
			NormalizeActorRot(actor);
		}
		actors = own;
		const bool edits = std::ranges::any_of(actors, [&assets](const SceneActor& actor) {
			return actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size() &&
				assets[actor.asset].jointEdits && HasJointEdits(actor);
		});
		const bool hasShield = std::ranges::any_of(actors, [&](const SceneActor& actor) {
			return actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size() &&
				assets[actor.asset].pack.starts_with("Weapon_Shield_");
		});
		if (hasShield) InstallSceneJointHook();
		const bool applyJoints = edits && InstallSceneJointHook();
		s_hookPending = (edits || hasShield) && !CanEditSceneJoints();  // not possible yet: ask again next frame
		AcquireSRWLockExclusive(&g_sceneLock);
		const auto previous = g_requestedActors;
		const auto previousCount = g_requestedActorCount;
		g_sampleSceneJoints = sampleJoints;
		g_sceneJointEdits.store(applyJoints, std::memory_order_relaxed);
		g_requestedActorCount = 0;
		{
			const bool anyMonster = std::ranges::any_of(actors, [&assets](const SceneActor& a) {
				return a.id && a.asset >= 0 && static_cast<std::size_t>(a.asset) < assets.size() && assets[a.asset].category == SceneCategory::Monster;
			});
			if (!anyMonster) g_monsterInWorld = false;
			else if (g_monsterInWorld.load()) g_monsterSeen = GetTickCount64();
		}
		for (const auto& actor : actors) {
			if (g_requestedActorCount == g_requestedActors.size()) break;
			if (actor.id && actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size()) {
				auto entry = actor;
				entry.pose = std::clamp(actor.pose, 0, std::max(0, static_cast<int>(assets[actor.asset].poses.size()) - 1));
				entry.expression = std::clamp(actor.expression, 0, std::max(0, static_cast<int>(assets[actor.asset].expressions.size()) - 1));
				// a pose / face the pose bank holds is never played as a game clip: it is laid on as a still pose
				const auto& listing = Bank().listing;
				const auto banked = [&](int choice, bool face) {
					return choice > 0 && static_cast<std::size_t>(choice) <= listing.size() && listing[static_cast<std::size_t>(choice) - 1].face == face ? choice : 0;
				};
				entry.bankPose = banked(actor.bankPose, false);
				entry.bankFace = banked(actor.bankFace, true);
				for (auto& part : entry.partFace) part = part < 0 ? -1 : banked(part, true);
				if (entry.pose > 0)
					if (const int found = BankFind(assets[actor.asset].pack, assets[actor.asset].poses[entry.pose].command, false))
						entry.bankPose = found, entry.pose = 0;
				if (entry.expression > 0)
					if (const int found = BankFind(assets[actor.asset].pack, assets[actor.asset].expressions[entry.expression].command, true))
						entry.bankFace = found, entry.expression = 0;
				// a common face: the character's own captured one where the pose bank has it, else played live by its animation
				entry.liveFace = std::clamp(actor.liveFace, 0, kCommonFaceCount);
				if (entry.liveFace > 0) {
					entry.expression = 0;
					entry.bankFace = BankFind(assets[actor.asset].pack, kCommonFaces[entry.liveFace - 1].second, true);
					// A character whose own faces were captured (the bank has faces marked "own" for it) and that lacks this one
					// is known not to have it (measured on adult Zelda: its Joy / Sad / Angry / Think commands move the face by
					// 0.007 to 0.30, under the 0.5 line): the nearest face's is borrowed at once, with no 0.9 s live try.
					if (!entry.bankFace && std::ranges::any_of(Bank().listing, [&](const SceneBankPose& pose) { return pose.own && pose.pack == assets[actor.asset].pack; })) {
						bool borrowed = false;
						entry.bankFace = CommonFaceFor(assets[actor.asset].pack, entry.liveFace - 1, borrowed);
					}
					if (entry.bankFace) entry.liveFace = 0;
				}
				entry.sharedPose = std::clamp(actor.sharedPose, 0, static_cast<int>(std::size(kSharedPoses)) - 1);
				entry.sharedExpression = std::clamp(actor.sharedExpression, 0, static_cast<int>(std::size(kSharedExpressions)) - 1);
				if (JointsOnlyPack(assets[actor.asset].pack))
					entry.bankPose = entry.bankFace = entry.liveFace = entry.sharedPose = entry.sharedExpression = 0, entry.partFace = {};
				g_requestedActors[g_requestedActorCount++] = entry;
			}
		}
		const auto requested = std::span(g_requestedActors).first(g_requestedActorCount);
		if (!std::ranges::equal(requested, std::span(previous).first(previousCount))) {
			const bool newActor = std::ranges::any_of(requested, [&](const SceneActor& entry) {
				return !assets[entry.asset].pack.starts_with("Player_") &&
					std::ranges::none_of(std::span(previous).first(previousCount), [&](const SceneActor& old) {
						return old.id == entry.id && old.asset == entry.asset;
					});
			});
			const bool editExisting = std::ranges::any_of(g_sceneRequests, [&](const SceneRequest& slot) {
				if (!slot.applied.id) return false;
				const auto old = std::ranges::find(std::span(previous).first(previousCount), slot.applied.id, &SceneActor::id);
				const auto next = std::ranges::find(requested, slot.applied.id, &SceneActor::id);
				if (next == requested.end()) return true;
				if (!assets[next->asset].pack.starts_with("Player_") || next->livePlayer || next->liveActor) return old == std::span(previous).first(previousCount).end() || *old != *next;
				return next->pose != slot.applied.pose || next->expression != slot.applied.expression ||
					next->sharedPose != slot.applied.sharedPose || next->sharedExpression != slot.applied.sharedExpression || next->liveFace != slot.applied.liveFace ||
					next->joints != slot.applied.joints ||
					// (the eyes, strength, face parts, hands and look too: with time frozen a spawned Link's eye sliders did
					// nothing until the next face, which then shut or opened them. the user: "angry link, eyes close and cant be
					// opened", "eyes wont close now")
					next->eyeClose != slot.applied.eyeClose || next->eyeManual != slot.applied.eyeManual || next->faceStrength != slot.applied.faceStrength ||
					next->partFace != slot.applied.partFace || next->partStrength != slot.applied.partStrength || next->bankPose != slot.applied.bankPose ||
					next->bankFace != slot.applied.bankFace || next->leftHand != slot.applied.leftHand || next->rightHand != slot.applied.rightHand ||
					next->lookAtCamera != slot.applied.lookAtCamera || next->faceSlider != slot.applied.faceSlider || next->eyeAim != slot.applied.eyeAim;
			});
			const bool clipChanged = std::ranges::any_of(g_sceneRequests, [&](const SceneRequest& slot) {
				if (!slot.applied.id) return false;
				const auto next = std::ranges::find(requested, slot.applied.id, &SceneActor::id);
				return next != requested.end() && (next->pose != slot.applied.pose || next->expression != slot.applied.expression);
			});
			// a new still pose leaves hair and cloth where the old pose had them: give them time to fall into place
			const bool poseChanged = std::ranges::any_of(g_sceneRequests, [&](const SceneRequest& slot) {
				if (!slot.applied.id) return false;
				const auto next = std::ranges::find(requested, slot.applied.id, &SceneActor::id);
				return next != requested.end() && next->bankPose != slot.applied.bankPose;
			});
			// a live face needs its 0.9 s to arrive in the character's animation before it is held
			const bool liveChanged = std::ranges::any_of(g_sceneRequests, [&](const SceneRequest& slot) {
				if (!slot.applied.id) return false;
				const auto next = std::ranges::find(requested, slot.applied.id, &SceneActor::id);
				return next != requested.end() && next->liveFace != slot.applied.liveFace;
			});
			const bool newPlayer = newActor && std::ranges::any_of(requested, [&](const SceneActor& actor) {
				return actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size() && assets[static_cast<std::size_t>(actor.asset)].pack.starts_with("Player_") &&
					std::ranges::find(std::span(previous).first(previousCount), actor.id, &SceneActor::id) == std::span(previous).first(previousCount).end();
			});
			// Link's own faces are sampled between 0.6 and 1.8 s after they are asked for (linkPeak, hk linkwin): with time
			// frozen a 1.6 s window ended before that, so his Happy showed nothing until the next edit opened another window
			// (seen 2026-11-26 in the lab: frozen Happy flat, then smiling after a strength change).
			const bool linkLive = liveChanged && std::ranges::any_of(g_sceneRequests, [&](const SceneRequest& slot) {
				if (!slot.applied.id) return false;
				const auto next = std::ranges::find(requested, slot.applied.id, &SceneActor::id);
				return next != requested.end() && next->liveFace != slot.applied.liveFace && assets[next->asset].pack.starts_with("Player_");
			});
			const ULONGLONG liveMs = linkLive ? 2600 : 1600;
			// A monster's joint / look / face edits are solved directly without lifting kMonsterBit1 (so the boss stays
			// completely frozen and never attacks while you pose its joints). Only a new monster, move, or live clip wakes it.
			const bool monsterEdit = std::ranges::any_of(requested, [&](const SceneActor& entry) {
				if (assets[entry.asset].category != SceneCategory::Monster) return false;
				const auto old = std::ranges::find(std::span(previous).first(previousCount), entry.id, &SceneActor::id);
				if (old == std::span(previous).first(previousCount).end()) return true;
				if (*old == entry) return false;
				const bool moved = old->position != entry.position || old->yaw != entry.yaw || old->holdHeight != entry.holdHeight;
				if (moved && g_monsterMoveWakes.load()) return true;
				return old->pose != entry.pose || old->expression != entry.expression || old->idleAnim != entry.idleAnim;
			});
			const bool nonMonsterEdit = std::ranges::any_of(requested, [&](const SceneActor& entry) {
				if (assets[entry.asset].category == SceneCategory::Monster) return false;
				const auto old = std::ranges::find(std::span(previous).first(previousCount), entry.id, &SceneActor::id);
				return old == std::span(previous).first(previousCount).end() || *old != entry;
			});
			const bool anyDeleted = std::ranges::any_of(std::span(previous).first(previousCount), [&](const SceneActor& old) {
				return std::ranges::none_of(requested, [&](const SceneActor& entry) { return entry.id == old.id; });
			});
			// While a monster is in the world, kMonsterBit1 (w1 0x4000) stays on even when time is running,
			// which also blocks pose/deletion updates on other spawned actors (Nabooru, items). Briefly lift it
			// for non-monster edits/deletes or monster spawns/moves, but NEVER for monster joint edits.
			const bool wakeForScene = monsterEdit || (g_monsterInWorld.load(std::memory_order_relaxed) && (newActor || anyDeleted || nonMonsterEdit));
			const ULONGLONG winMs = newPlayer ? g_playerSpawnMs.load() : newActor ? 1200 : liveChanged ? liveMs : poseChanged ? g_settleMs.load() : clipChanged ? 220 : anyDeleted ? 250 : 120;
			if (newActor || anyDeleted || nonMonsterEdit || monsterEdit || (g_frozen.load() && editExisting)) AllowFrozenUpdates(winMs, wakeForScene);
		}
		ReleaseSRWLockExclusive(&g_sceneLock);
	}

	void SetSceneCameraPosition(const std::array<float, 3>& position)
	{
		// Measured against where the heads last turned to, not the last frame: a camera flown smoothly moves a few cm a frame,
		// never 15 cm, so while frozen the heads never followed it (the user 2026-11-29: "look at camera broken again")
		// The heads turn once the camera has stopped (still for 0.12 s), or every 1.5 m on a long flight: each turn lets the frozen
		// world run 45 ms, so turning them every frame of a flight would let it creep the whole time.
		static std::array<float, 3> lookedAt{}, last{};
		static ULONGLONG lastMove = 0;
		const auto now = GetTickCount64();
		const auto dist = [](const std::array<float, 3>& p, const std::array<float, 3>& q) { return std::abs(p[0] - q[0]) + std::abs(p[1] - q[1]) + std::abs(p[2] - q[2]); };
		if (dist(position, last) > 0.005F) lastMove = now;
		last = position;
		const float off = dist(position, lookedAt);
		const bool moved = g_sceneCameraValid.load(std::memory_order_acquire) && ((off > 0.02F && now - lastMove > 120) || off > 1.5F);
		if (!g_sceneCameraValid.load(std::memory_order_acquire)) lookedAt = position;
		for (std::size_t i = 0; i < 3; ++i) g_sceneCameraPosition[i].store(position[i], std::memory_order_relaxed);
		g_sceneCameraValid.store(true, std::memory_order_release);
		// NEVER unfreeze during lens sampling (Live DoF / Tiled capture / Clean Shot) or scripted Camera Motion!
		if (moved && (g_frozen.load(std::memory_order_relaxed) || MonsterHold()) && !g_lensSampling.load(std::memory_order_relaxed) && !g_camPathActive.load(std::memory_order_relaxed)) {
			bool anyLook = false, monsterLook = false;
			if (TryAcquireSRWLockShared(&g_sceneLock)) {
				const auto& assets = SceneAssets();
				for (std::size_t i = 0; i < g_requestedActorCount; ++i)
					if (g_requestedActors[i].lookAtCamera > 0) {
						anyLook = true;
						const auto a = g_requestedActors[i].asset;
						if (a >= 0 && static_cast<std::size_t>(a) < assets.size() && assets[static_cast<std::size_t>(a)].category == SceneCategory::Monster) monsterLook = true;
					}
				ReleaseSRWLockShared(&g_sceneLock);
			}
			// (only a monster that looks at the camera wakes the held monsters: panning woke every monster, which then attacked,
			// the user 2026-11-29 "moving and panning around causing monsters to unfreeze and attack")
			if (anyLook) AllowFrozenUpdates(45, monsterLook);
			lookedAt = position;
		}
	}

	void SetPoseBankBuilding(bool on)
	{
		g_bankBuilding = on;
		g_bankGeneration.fetch_add(1, std::memory_order_relaxed);  // Bank() is empty while building: SetSceneActors maps again
		g_holdEnabled = !on;
		if (!on) BankCaptureStart(0);
		log::Info("Longshot: pose bank builder {}", on ? "recording (clips play as clips, nothing held)" : "done");
	}
	void BankCaptureStart(std::uint64_t id)
	{
		std::scoped_lock lock(g_bankCap.lock);
		// (the joint names too: two characters in a row can have the same joint count, Darunia and Impa have 198)
		g_bankCap.id = id, g_bankCap.start = GetTickCount64(), g_bankCap.last = 0, g_bankCap.frames.clear(), g_bankCap.bones.clear();
		g_bankCapId = id;
	}
	std::size_t BankCaptureTake(std::vector<BankBone>& bones, std::vector<BankFrame>& frames)
	{
		std::scoped_lock lock(g_bankCap.lock);
		bones = g_bankCap.bones;
		frames = std::move(g_bankCap.frames);
		g_bankCap.frames.clear();
		g_bankCap.start = GetTickCount64(), g_bankCap.last = 0;
		return frames.size();
	}
	std::size_t BankCaptureCount()
	{
		std::scoped_lock lock(g_bankCap.lock);
		return g_bankCap.frames.size();
	}
	void ReloadPoseBank()
	{
		g_bank.store(new PoseBank(LoadBank()), std::memory_order_release);  // (the old one stays: see g_bank)
		g_bankGeneration.fetch_add(1, std::memory_order_relaxed);           // SetSceneActors' unchanged-frame shortcut maps the bank choices again
	}
	std::filesystem::path PoseBankPath()
	{
		static const int anchor = 0;
		HMODULE self = nullptr;
		wchar_t path[MAX_PATH]{};
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&anchor), &self);
		GetModuleFileNameW(self, path, MAX_PATH);
		return std::filesystem::path(path).parent_path() / L"poses.pmbank";
	}

	bool SceneActorJoints(std::uint64_t id, SceneJointPoints& points)
	{
		AcquireSRWLockShared(&g_sceneLock);
		const auto slot = std::ranges::find(g_sceneRequests, id, [](const SceneRequest& entry) { return entry.applied.id; });
		const bool found = id && slot != g_sceneRequests.end() && slot->skeleton &&
			std::ranges::any_of(slot->jointPoints, &SceneJointPoint::valid);
		if (found) points = slot->jointPoints;
		ReleaseSRWLockShared(&g_sceneLock);
		return found;
	}

	bool SceneActorJointInfo(std::uint64_t id, std::size_t index, SceneJointInfo& out)
	{
		if (index < kSceneJoints.size()) {
			out = { kSceneJoints[index].bone, kSceneJoints[index].label, kSceneJoints[index].parent };
			return true;
		}
		AcquireSRWLockShared(&g_sceneLock);
		const auto slot = std::ranges::find(g_sceneRequests, id, [](const SceneRequest& entry) { return entry.applied.id; });
		const bool found = id && slot != g_sceneRequests.end() && index - kSceneJoints.size() < slot->ownJoints.size();
		if (found) out = slot->ownJoints[index - kSceneJoints.size()];
		ReleaseSRWLockShared(&g_sceneLock);
		return found;
	}

	std::span<const SceneSharedPose> SceneSharedPoses() { return kSharedPoses; }

	namespace {
		bool JointsOnlyAsset(int asset)
		{
			const auto& assets = SceneAssets();
			return asset >= 0 && static_cast<std::size_t>(asset) < assets.size() && JointsOnlyPack(assets[static_cast<std::size_t>(asset)].pack);
		}
	}
	std::span<const SceneBankPose> SceneBankPoses() { return Bank().listing; }
	const char* SceneCommonFaceLabel(int which) { return which >= 0 && which < kCommonFaceCount ? kCommonFaces[which].first : ""; }
	const char* SceneCommonFaceCommand(int which) { return which >= 0 && which < kCommonFaceCount ? kCommonFaces[which].second : ""; }
	int SceneCommonFace(std::string_view pack, int which, bool& borrowed) { return CommonFaceFor(pack, which, borrowed); }

	bool SceneActorSupportsBank(std::uint64_t id, bool face)
	{
		AcquireSRWLockShared(&g_sceneLock);
		const bool found = id && std::ranges::any_of(g_sceneRequests, [id, face](const SceneRequest& slot) {
			return slot.applied.id == id && (face ? slot.bankFaceOk : slot.bankBodyOk) && !JointsOnlyAsset(slot.applied.asset);
		});
		ReleaseSRWLockShared(&g_sceneLock);
		return found;
	}

	bool SceneActorEyeSuggestion(std::uint64_t id, const SceneActor& actor, std::array<float, 2>& out)
	{
		if (!id) return false;
		AcquireSRWLockShared(&g_sceneLock);
		const auto slot = std::ranges::find_if(g_sceneRequests, [id](const SceneRequest& entry) { return entry.applied.id == id; });
		const bool found = slot != g_sceneRequests.end() && slot->eyeSuggestValid && !slot->held.empty() &&
			slot->eyeSuggestFor == std::array<int, 3>{ actor.bankFace, actor.liveFace, actor.partFace[1] } &&
			slot->heldFor.bankFace == actor.bankFace && slot->heldFor.liveFace == actor.liveFace && slot->heldFor.faceStrength == actor.faceStrength;
		if (found) out = slot->eyeSuggest;
		ReleaseSRWLockShared(&g_sceneLock);
		return found;
	}

	bool SceneActorFaceFits(std::uint64_t id, int bankIndex)
	{
		const auto& bank = Bank();
		if (!id || bankIndex < 0 || static_cast<std::size_t>(bankIndex) >= bank.entries.size()) return true;
		const float theirs = bank.sources[static_cast<std::size_t>(bank.entries[static_cast<std::size_t>(bankIndex)].source)].eyeDistance;
		AcquireSRWLockShared(&g_sceneLock);
		const auto slot = std::ranges::find_if(g_sceneRequests, [id](const SceneRequest& entry) { return entry.applied.id == id; });
		float own = slot != g_sceneRequests.end() ? slot->eyeDist : 0;
		const int asset = slot != g_sceneRequests.end() ? slot->applied.asset : -1;
		ReleaseSRWLockShared(&g_sceneLock);
		// A Zora's face goes on Zoras only: its mouth is never laid on another kind of head (BuildHeld), so on the Bombchu
		// keeper Ruto's Wince and Grumpy moved only her brows over her own smile (the user: "she just looks happy").
		if (asset >= 0 && static_cast<std::size_t>(asset) < SceneAssets().size() &&
			bank.sources[static_cast<std::size_t>(bank.entries[static_cast<std::size_t>(bankIndex)].source)].pack.find("Zora") != std::string::npos &&
			SceneAssets()[static_cast<std::size_t>(asset)].pack.find("Zora") == std::string_view::npos)
			return false;
		if (!(own > 0.005F) && asset >= 0 && static_cast<std::size_t>(asset) < SceneAssets().size())  // not held yet: the same character in the bank
			for (const auto& source : bank.sources)
				if (source.pack == SceneAssets()[static_cast<std::size_t>(asset)].pack) { own = source.eyeDistance; break; }
		if (!(own > 0.005F) || !(theirs > 0.005F)) return true;
		const float ratio = own / theirs;
		return ratio <= 1.5F && ratio >= 1 / 1.5F;
	}

	std::uint64_t SceneActorSharedPoseMask(std::uint64_t id)
	{
		if (!id) return 0;
		AcquireSRWLockShared(&g_sceneLock);
		const auto slot = std::ranges::find_if(g_sceneRequests, [id](const SceneRequest& entry) { return entry.applied.id == id; });
		const auto mask = slot == g_sceneRequests.end() || JointsOnlyAsset(slot->applied.asset) ? 0 : slot->sharedPoseMask;
		ReleaseSRWLockShared(&g_sceneLock);
		return mask;
	}

	std::span<const SceneSharedExpression> SceneSharedExpressions() { return kSharedExpressions; }

	bool SceneActorSupportsSharedExpressions(std::uint64_t id)
	{
		AcquireSRWLockShared(&g_sceneLock);
		const bool found = id && std::ranges::any_of(g_sceneRequests, [id](const SceneRequest& slot) {
			return slot.applied.id == id && slot.sharedFaceCompatible && !JointsOnlyAsset(slot.applied.asset);
		});
		ReleaseSRWLockShared(&g_sceneLock);
		return found;
	}

	bool SceneActorPosition(std::uint64_t id, std::array<float, 3>& position)
	{
		AcquireSRWLockShared(&g_sceneLock);
		const auto slot = std::ranges::find_if(g_sceneRequests, [id](const SceneRequest& entry) {
			return entry.applied.id == id && entry.position.has_value();
		});
		const bool found = slot != g_sceneRequests.end();
		if (found) position = *slot->position;
		ReleaseSRWLockShared(&g_sceneLock);
		return found;
	}

	bool SceneActorFailed(std::uint64_t id)
	{
		AcquireSRWLockShared(&g_sceneLock);
		const bool failed = std::ranges::any_of(g_sceneRequests, [id](const SceneRequest& slot) {
			return slot.applied.id == id && slot.failed;
		});
		ReleaseSRWLockShared(&g_sceneLock);
		return failed;
	}

	int LivePlayerAsset()
	{
		// Link is learnt in his update hook, which is otherwise only put in once a character or light is placed.
		// With time frozen nothing updates: one short update window, once, so he is found anyway.
		static std::atomic<bool> hooked{ false };
		if (!hooked.load(std::memory_order_acquire)) {
			if (!CanBuildScene() || !InstallNativeSpotHook()) return -1;
			if (!hooked.exchange(true) && g_frozen.load()) AllowFrozenUpdates(120);
		}
		const int adult = g_livePlayerAdult.load(std::memory_order_relaxed);
		const auto actor = g_livePlayerActor.load(std::memory_order_acquire);
		if (adult < 0 || !actor || Rd<GuestAddress>(actor) != 0x84b45e18) return -1;
		const auto& assets = SceneAssets();
		const auto found = std::ranges::find(assets, adult ? std::string_view("Player_Adult") : std::string_view("Player_Child"), &SceneAsset::pack);
		return found == assets.end() ? -1 : static_cast<int>(found - assets.begin());
	}

	float LivePlayerYaw() { return g_livePlayerYaw.load(std::memory_order_relaxed); }

	bool PlayerPosition(std::array<float, 3>& position)
	{
		if (!g_playerPositionValid.load(std::memory_order_acquire)) return false;
		for (std::size_t i = 0; i < 3; ++i) position[i] = g_playerPosition[i].load(std::memory_order_relaxed);
		return true;
	}

	void SetHidePlayer(bool hide)
	{
		if (hide) {
			InstallNativeSpotHook();
			InstallSceneJointHook();
		}
		if (g_hidePlayer.exchange(hide) != hide && g_frozen.load()) {
			AllowFrozenUpdates(150);
		}
	}

	bool HidePlayer()
	{
		return g_hidePlayer.load();
	}

	void SetHideWorld(int kinds)
	{
		if (kinds) {
			InstallNativeSpotHook();
			InstallSceneJointHook();
		}
		if (g_hideWorld.exchange(kinds) != kinds && g_frozen.load()) AllowFrozenUpdates(150);
	}

	int HideWorld() { return g_hideWorld.load(); }

	void WatchWorld() { if (g_base) MaybeScanWorld(); }

	bool WorldCharacters(std::vector<WorldCharacter>& out)
	{
		out.clear();
		if (!g_base) return false;
		MaybeScanWorld();
		std::vector<WorldActorSeen> seen;
		{
			std::lock_guard l(g_worldHideMutex);
			seen = g_worldActors;
		}
		for (auto& a : seen) {
			if (Rd<GuestAddress>(a.actor) != 0x84b45e18) continue;
			const auto p = Rd<std::array<float, 3>>(a.actor + 796);
			if (!std::ranges::all_of(p, [](float v) { return std::isfinite(v); }) || (p[0] == 0 && p[1] == 0 && p[2] == 0)) continue;  // (not placed: seen at 0 0 0)
			WorldCharacter c;
			c.actor = a.actor;
			c.name = std::move(a.name);
			c.kind = a.kind;
			c.position = { p[0], p[2], p[1] };
			c.yaw = ActorYaw(a.actor).value_or(0.0F);
			out.push_back(std::move(c));
		}
		return true;
	}

	int AssetForModel(std::string_view model)
	{
		const auto& assets = SceneAssets();
		int best = -1;
		std::size_t bestLen = 0;
		for (std::size_t i = 0; i < assets.size(); ++i) {
			const std::string_view pack = assets[i].pack;
			if (pack.empty()) continue;
			if (pack == model) return static_cast<int>(i);
			// a pack's model can carry a suffix (Npc_Hylia_WU_Zelda_Adult) or the pack one (Dm_ copies): the longest shared start
			if ((model.starts_with(pack) || pack.starts_with(model)) && std::min(pack.size(), model.size()) > bestLen)
				best = static_cast<int>(i), bestLen = std::min(pack.size(), model.size());
		}
		return best;
	}

	// Hookshot's frame generation (the Insert menu's option; its gpu/vk/vk_framegen.cpp) shows made frames between the
	// game's from a display thread, about one frame behind the game: the depth photomode has then belongs to another
	// moment than the picture on screen, and whatever moves while out of focus (grass, hair) stutters in the blur. It is
	// switched off while the camera is up, the way the menu does it (the option is read at every present): the first
	// int of mkwvk::opts in the renderer's DLL, found through the symbol table the DLL keeps in its file.
	namespace
	{
		int* g_fgOpt = nullptr;
		int  g_fgSaved = -1;
		bool g_fgLooked = false;
		// A symbol's address in the renderer DLL (hookshot_vk.dll / longshot_vk.dll), from the COFF symbol table the DLL keeps
		// in its file. a_prefix: the first symbol whose name starts with a_name.
		std::uint8_t* ModuleSymbol(HMODULE m, const char* a_name, bool a_prefix);
		std::uint8_t* VkDllSymbol(const char* a_name, bool a_prefix)
		{
			HMODULE m = GetModuleHandleW(L"hookshot_vk.dll");
			if (!m) m = GetModuleHandleW(L"longshot_vk.dll");
			return ModuleSymbol(m, a_name, a_prefix);
		}
		// A symbol's address in a loaded module, from the COFF symbol table the module keeps in its file (Hookshot's and
		// Longshot's exe and renderer DLL keep theirs: 550k+ symbols).
		std::uint8_t* ModuleSymbol(HMODULE m, const char* a_name, bool a_prefix)
		{
			wchar_t path[MAX_PATH]{};
			if (!m || !GetModuleFileNameW(m, path, MAX_PATH)) return nullptr;
			HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
			if (h == INVALID_HANDLE_VALUE) return nullptr;
			const auto read = [&](std::uint64_t at, void* to, DWORD n) {
				LARGE_INTEGER p;
				p.QuadPart = static_cast<LONGLONG>(at);
				DWORD got = 0;
				return SetFilePointerEx(h, p, nullptr, FILE_BEGIN) && ReadFile(h, to, n, &got, nullptr) && got == n;
			};
			std::uint8_t* found = nullptr;
			std::uint32_t pe = 0, symPtr = 0, nsym = 0;
			std::uint16_t nsec = 0, optSz = 0;
			if (read(0x3C, &pe, 4) && read(pe + 6, &nsec, 2) && read(pe + 12, &symPtr, 4) && read(pe + 16, &nsym, 4) && read(pe + 20, &optSz, 2) && symPtr &&
				nsym && nsym < 4'000'000) {
				std::vector<std::uint8_t> syms(static_cast<std::size_t>(nsym) * 18);
				std::uint32_t             strSize = 0;
				if (read(symPtr, syms.data(), static_cast<DWORD>(syms.size())) && read(symPtr + static_cast<std::uint64_t>(nsym) * 18, &strSize, 4) && strSize > 4 &&
					strSize < 64u * 1024 * 1024) {
					std::vector<char> strs(strSize);
					if (read(symPtr + static_cast<std::uint64_t>(nsym) * 18, strs.data(), strSize)) {
						const std::size_t kLen = std::strlen(a_name);
						for (std::uint32_t i = 0; i < nsym; ++i) {
							const std::uint8_t* e = syms.data() + static_cast<std::size_t>(i) * 18;
							std::uint32_t       zero, off, value;
							std::int16_t        sec;
							std::memcpy(&zero, e, 4), std::memcpy(&off, e + 4, 4), std::memcpy(&value, e + 8, 4), std::memcpy(&sec, e + 12, 2);
							if (zero == 0 && off < strSize && sec > 0 && sec <= nsec && (a_prefix ? std::strncmp(strs.data() + off, a_name, std::min<std::size_t>(kLen, strSize - off)) == 0 && strSize - off > kLen
								                          : std::strncmp(strs.data() + off, a_name, strSize - off) == 0)) {
								std::uint32_t va = 0;
								if (read(pe + 24ULL + optSz + static_cast<std::uint64_t>(sec - 1) * 40 + 12, &va, 4))
									found = reinterpret_cast<std::uint8_t*>(m) + va + value;
								break;
							}
							i += e[17];  // (auxiliary records)
						}
					}
				}
			}
			CloseHandle(h);
			return found;
		}
		int* FindFramegenOption()
		{
			int* found = reinterpret_cast<int*>(VkDllSymbol("_ZN5mkwvk4optsE", false));
			MEMORY_BASIC_INFORMATION mbi{};
			if (found && (!VirtualQuery(found, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)))) found = nullptr;
			if (found && (*found < 0 || *found > 8)) found = nullptr;  // (0 off, 1 Auto, 2..8 times)
			return found;
		}
	}
	namespace
	{
		// The renderer's frame generation takes each finished game frame here (mkwvk::framegen_record(cmd, src, w, h, crop[, ..])),
		// in the game's own command buffer, before it makes the frames in between. Probe: logs what it is handed.
		using FramegenRecordFn = bool (*)(VkCommandBuffer, VkImageView, std::uint32_t, std::uint32_t, const int*, std::uintptr_t);
		FramegenRecordFn g_fgRecord = nullptr;
		std::atomic<std::uint64_t> g_fgLastTick{ 0 };  // when the game last handed a frame to its frame generation
		std::atomic<int> g_fgRecordSeen{ 0 };
		bool HkFramegenRecord(VkCommandBuffer cmd, VkImageView src, std::uint32_t w, std::uint32_t h, const int* crop, std::uintptr_t extra)
		{
			g_fgLastTick.store(GetTickCount64(), std::memory_order_relaxed);
			if (const int n = g_fgRecordSeen.fetch_add(1); n < 2) {
				vkdepth::ColorViewInfo ci;
				const bool known = vkdepth::ColorView(src, ci);
				log::Info("hookshot: frame generation input #{}: {}x{} crop {} {} {} {}, view {}: {}", n, w, h, crop ? crop[0] : -1, crop ? crop[1] : -1, crop ? crop[2] : -1,
					crop ? crop[3] : -1, static_cast<void*>(src),
					known ? std::format("image {} format {} {}x{} usage {:#x} mips {} layers {}", static_cast<void*>(ci.image), static_cast<int>(ci.format), ci.w, ci.h, ci.usage, ci.mips, ci.layers)
					      : std::string("not a tracked colour view"));
			}
			// The film pass (blur, look, lights) on this game frame, before frame generation reads it: the made frames between two
			// game frames then come from developed pictures, each blurred with its own depth (the user 2026-11-27: Link and the
			// blurred background stuttered with frame generation off while the camera was up).
			if (void* out = vk::FilmBeforeFramegen(cmd, src, w, h, crop)) src = static_cast<VkImageView>(out);
			return g_fgRecord(cmd, src, w, h, crop, extra);
		}
		void HookFramegenRecord()
		{
			auto* target = VkDllSymbol("_ZN5mkwvk15framegen_recordE", true);
			if (!target) {
				log::Info("hookshot: framegen_record not found in the renderer");
				return;
			}
			if (MH_CreateHook(target, reinterpret_cast<void*>(&HkFramegenRecord), reinterpret_cast<void**>(&g_fgRecord)) == MH_OK && MH_EnableHook(target) == MH_OK)
				log::Info("hookshot: frame generation input hooked at {}", static_cast<void*>(target));
			else
				log::Info("hookshot: frame generation input: hook failed");
		}
	}

	bool FrameGenRunning()
	{
		const auto t = g_fgLastTick.load(std::memory_order_relaxed);
		return t && GetTickCount64() - t < 150;
	}

	void SetFrameGen(bool allow)
	{
		if (!g_is) return;
		if (!g_fgLooked) {
			HookFramegenRecord();
			g_fgLooked = true;
			g_fgOpt = FindFramegenOption();
			if (g_fgOpt) log::Info("hookshot: frame generation option found (now {})", *g_fgOpt);
			else log::Info("hookshot: frame generation option not found: with it on, moving things stutter in the blur");
		}
		if (!g_fgOpt) return;
		if (!allow) {
			if (g_fgSaved < 0 && *g_fgOpt > 0) {
				g_fgSaved = *g_fgOpt;
				*g_fgOpt = 0;
				log::Info("hookshot: frame generation off while the camera is up (it was {})", g_fgSaved);
			}
		} else if (g_fgSaved >= 0) {
			if (*g_fgOpt == 0) *g_fgOpt = g_fgSaved;  // (unless it was changed in Hookshot's menu meanwhile)
			log::Info("hookshot: frame generation back to {}", *g_fgOpt);
			g_fgSaved = -1;
		}
	}
	// No damage while the camera is up (the user 2026-11-27: night in Hyrule Field spawns skeletons that attack while he takes
	// photos). Longshot routes every loss of hearts through its own hos_oot_damage(old, new, amount) (the game's damage
	// sites call it; it returns the new health), which already has a "protect hearts" path that returns old: that function
	// is hooked by name and returns old while this is on. Hookshot has no such function, only the flag
	// hos_oot_protect_hearts, its default for that protection: it is set to 1 while this is on (NOT checked that Hookshot's
	// damage reads it). Falls, drowning and other instant Game Overs that don't go through damage are not covered.
	namespace
	{
		using DamageFn = std::uint32_t (*)(std::uint32_t, std::uint32_t, std::uint32_t);
		DamageFn           g_damage = nullptr;
		std::atomic<bool>  g_god{ false };
		std::atomic<int>   g_godState{ 0 };  // 0 not looked, 1 looking, 2 done
		std::atomic<int*>  g_protectFlag{ nullptr };
		int                g_protectSaved = -1;
		std::atomic<int>   g_godBlocked{ 0 };
		std::uint32_t HkDamage(std::uint32_t oldHealth, std::uint32_t newHealth, std::uint32_t amount)
		{
			if (g_god.load(std::memory_order_relaxed) && newHealth < oldHealth) {
				if (g_godBlocked.fetch_add(1) < 3) log::Info("hookshot: photo mode kept Link's health ({} would have become {})", oldHealth, newHealth);
				return oldHealth;
			}
			return g_damage(oldHealth, newHealth, amount);
		}
		// Longshot 4.0 has no hos_oot_damage, and its cheats mod's Invincible toggle could not be switched from outside (its
		// game_setting_set call did not change the value read back, lab ls40 god1). Instead the mod API sites player_lifeHit and
		// player_lifeWrite are used: the game calls them from f_804bd8c0 (the life update, run every frame for every actor with
		// life) right before its two compare-exchanges of the life value, with x13 = the life's guest address, x11 = the old
		// value, x12 = the new one, x19 = the object Link's movement pointer points 0x1d50 into (vtable 0x84b6c460 at +0, the
		// actor at +24, +7184 = the life holder, life at +8; life counts quarter hearts: 19 = 4 3/4 hearts), and
		// reads x12 back afterwards. It is the place Hookshot's own heart protection patched (hookshot-src nx2/oot_patches.py
		// patch_life, same guard). Lab ls40 god9: lifeHit fires every frame, lifeWrite never did while Link was being hit, so
		// damage goes through the lifeHit one. While the camera is up a loss of life for the player is turned into "no change".
		std::atomic<bool> g_lifeSiteIn{ false };
		void (*g_lifeSitePrev[2])(void*){};
		bool IsPlayerMovement(GuestAddress base)
		{
			// base = the object the movement pointer (components +800) points 0x1d50 into: its vtable 0x84b6c460 is at +0,
			// the actor at +24 (lab ls40 god11)
			if (!base || Rd<GuestAddress>(base) != 0x84b6c460) return false;
			const auto actor = Rd<GuestAddress>(base + 24);
			if (!actor || Rd<GuestAddress>(actor) != 0x84b45e18) return false;
			const auto components = Rd<GuestAddress>(actor + 624);
			return components && Rd<GuestAddress>(components + 800) == base + 0x1d50;
		}
		void ProtectLife(GuestAddress* x)
		{
			const auto oldLife = static_cast<std::uint32_t>(x[11]), newLife = static_cast<std::uint32_t>(x[12]);
			if (newLife >= oldLife || !IsPlayerMovement(x[19]) || x[13] != Rd<GuestAddress>(x[19] + 7184) + 8) return;
			if (!g_god.load(std::memory_order_relaxed)) {
				static std::atomic<int> seen{ 0 };
				if (seen.fetch_add(1) < 3) log::Info("Longshot 4: Link's life {} -> {} (godmode off)", oldLife, newLife);
				return;
			}
			x[12] = (x[12] & ~0xffffffffULL) | oldLife;
			if (g_godBlocked.fetch_add(1) < 3) log::Info("Longshot 4: photo mode kept Link's life ({} would have become {})", oldLife, newLife);
		}
		void LifeHitSite(void* context)
		{
			ProtectLife(static_cast<GuestAddress*>(context));
			if (g_lifeSitePrev[0]) g_lifeSitePrev[0](context);
		}
		void LifeWriteSite(void* context)
		{
			ProtectLife(static_cast<GuestAddress*>(context));
			if (g_lifeSitePrev[1]) g_lifeSitePrev[1](context);
		}
		bool InstallLifeSite()
		{
			const HMODULE exe = GetModuleHandleW(nullptr);
			constexpr const char* kNames[2][2]{
				{ ".refptr.hos_site_fn_player_lifeHit", ".refptr.hos_site_on_player_lifeHit" },
				{ ".refptr.hos_site_fn_player_lifeWrite", ".refptr.hos_site_on_player_lifeWrite" } };
			void (*const mine[2])(void*){ &LifeHitSite, &LifeWriteSite };
			int done = 0;
			for (int i = 0; i < 2; ++i) {
				auto* fnRef = reinterpret_cast<void (***)(void*)>(ModuleSymbol(exe, kNames[i][0], false));
				auto* onRef = reinterpret_cast<volatile std::uint8_t**>(ModuleSymbol(exe, kNames[i][1], false));
				if (!fnRef || !onRef || !*fnRef || !*onRef) continue;
				g_lifeSitePrev[i] = **onRef ? **fnRef : nullptr;
				**fnRef = mine[i];
				**onRef = 1;
				++done;
			}
			if (done != 2) return false;  // (a site already taken over stays in place: only its own guard runs, harmless)
			g_lifeSiteIn = true;
			log::Info("Longshot 4: the player_lifeHit / player_lifeWrite sites are photomode's: no damage while the camera is up");
			return true;
		}
		void ApplyProtectFlag()
		{
			int* flag = g_protectFlag.load();
			if (!flag || g_damage) return;  // (with the damage hook the flag isn't needed)
			if (g_god.load()) {
				if (g_protectSaved < 0) g_protectSaved = *flag, *flag = 1;
			} else if (g_protectSaved >= 0) {
				*flag = g_protectSaved, g_protectSaved = -1;
			}
		}
	}

	void SetGodMode(bool on)
	{
		if (!g_is) return;
		g_god = on;
		int expected = 0;
		if (g_godState.compare_exchange_strong(expected, 1)) {
			// the exe's symbol table is tens of MB: read it off the present thread
			std::thread([] {
				HMODULE exe = GetModuleHandleW(nullptr);
				if (auto* fn = ModuleSymbol(exe, "hos_oot_damage", false)) {
					if (MH_CreateHook(fn, reinterpret_cast<void*>(&HkDamage), reinterpret_cast<void**>(&g_damage)) == MH_OK && MH_EnableHook(fn) == MH_OK)
						log::Info("hookshot: damage hooked at {}: no damage while the camera is up", static_cast<void*>(fn));
					else
						g_damage = nullptr, log::Info("hookshot: damage hook failed");
				}
				if (!g_damage) {
					auto* flag = reinterpret_cast<int*>(ModuleSymbol(exe, "hos_oot_protect_hearts", false));
					MEMORY_BASIC_INFORMATION mbi{};
					if (flag && VirtualQuery(flag, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) && *flag >= 0 && *flag <= 1) {
						g_protectFlag = flag;
						log::Info("hookshot: no damage function, using the protect-hearts flag (now {})", *flag);
					} else if (!InstallLifeSite()) {
						log::Info("hookshot: no way to stop damage found in this build: Link can be hurt in photo mode");
					}
				}
				g_godState = 2;
				ApplyProtectFlag();
			}).detach();
			return;
		}
		if (g_godState.load() == 2) ApplyProtectFlag();
	}

	// Game weather (2026-11-27, lab). f_834378d0(weather manager, request) is the game's per-frame weather update: when the
	// request's weather name (char* at request+920) differs from the active one it loads
	// WorldMgr/ResWeatherInfluenceParam/<name> and blends to it. The request is rebuilt every frame by the environment
	// update (f_803ce120), so the name is swapped in the request just before the update reads it. Names = the loaded
	// ResWeatherInfluenceParam files: Default, Cloudy, Rainy, Thunderstorm, Snowy, Kokiri, ZoraDomain, GanonCloudy,
	// GanonRainy, Cloudy_Ash, Rainy_Graveyard. The hook is found by its symbol in Longshot's exe (Hookshot strips it).
	namespace
	{
		GuestFunction      g_weatherUpdate = nullptr;
		std::atomic<int>   g_weatherState{ 0 };  // 0 not looked, 1 looking, 2 done
		SRWLOCK            g_weatherLock = SRWLOCK_INIT;
		std::string        g_weatherName;        // empty = the game's own weather
		std::atomic<int>   g_weatherLogged{ 0 };
		std::string        g_weatherGame;        // the name the game asked for last
		std::atomic<int>   g_weatherSnap{ 0 };   // updates left in which a weather change is made instant
		void HkWeatherUpdate(void* context)
		{
			const auto request = static_cast<const GuestAddress*>(context)[1];
			const auto name = Rd<GuestAddress>(request + 920);
			char was[64]{};
			if (name) SafeCopy(was, g_base + name, sizeof was - 1);
			std::string force;
			{
				AcquireSRWLockShared(&g_weatherLock);
				force = g_weatherName;
				g_weatherGame = was;
				ReleaseSRWLockShared(&g_weatherLock);
			}
			// The update reads: name char* +920, its buffer size +928, u32 +1192 (0 = no named request: the active channel keeps
			// its own weather), u32 +1200 (kind 0..5), byte +1226, byte +1228. Logged whenever they change (lab diagnosis).
			const auto cap = Rd<std::uint32_t>(request + 928);
			const auto named = Rd<std::uint32_t>(request + 1192);
			const auto kind = Rd<std::uint32_t>(request + 1200);
			const auto b1226 = Rd<std::uint8_t>(request + 1226), b1228 = Rd<std::uint8_t>(request + 1228);
			static std::string lastSig;
			const auto sig = std::format("'{}' cap {} named {} kind {} b1226 {} b1228 {}", was, cap, named, kind, b1226, b1228);
			if (sig != lastSig && g_weatherLogged.fetch_add(1) < 40) {
				lastSig = sig;
				log::Info("hookshot: weather request {}", sig);
			}
			if (!force.empty() && name && cap > force.size() + 1 && cap <= 4096) {
				if (force != was)
					for (std::size_t i = 0; i <= force.size(); ++i) Wr<char>(name + i, i < force.size() ? force[i] : '\0');
				if (!named) Wr<std::uint32_t>(request + 1192, 1);
			}
			const auto manager = static_cast<const GuestAddress*>(context)[0];
			g_weatherUpdate(context);
			// the user: "changing weather works, but its slow". The active channel (M + 1232 + byte[M+0x2B10] * 0x4C8) blends
			// from the old weather to the new one through f32 +1204 (0..1). For a while after a pick, it is set to 1 after
			// each update, so the new weather is there at once.
			if (g_weatherSnap.load() > 0 && manager) {
				g_weatherSnap.fetch_sub(1);
				const auto ch = manager + 1232 + static_cast<GuestAddress>(Rd<std::uint8_t>(manager + 0x2B10)) * 0x4C8;
				const auto blend = Rd<float>(ch + 1204);
				if (g_weatherLogged.load() < 40 && blend < 1.0F) {
					g_weatherLogged.fetch_add(1);
					log::Info("hookshot: weather blend {:.3f} -> 1 (channel 0x{:x}, slot {} prev {})", blend, ch, Rd<std::int32_t>(ch + 1196), Rd<std::int32_t>(ch + 1200));
				}
				if (blend >= 0.0F && blend < 1.0F) Wr<float>(ch + 1204, 1.0F);
			}
		}
	}

	void SetGameWeather(const std::string& name)
	{
		if (!g_is) return;
		AcquireSRWLockExclusive(&g_weatherLock);
		g_weatherName = name;
		ReleaseSRWLockExclusive(&g_weatherLock);
		g_weatherSnap = 240;  // about 4 s of game frames: covers the change (the game blends over ~3 s)
		int expected = 0;
		if (!g_weatherState.compare_exchange_strong(expected, 1)) return;
		std::thread([] {
			if (auto* fn = ModuleSymbol(GetModuleHandleW(nullptr), "f_834378d0", false);
				fn && MH_CreateHook(fn, reinterpret_cast<void*>(&HkWeatherUpdate), reinterpret_cast<void**>(&g_weatherUpdate)) == MH_OK && MH_EnableHook(fn) == MH_OK)
				log::Info("hookshot: weather update hooked at {}", static_cast<void*>(fn));
			else
				g_weatherUpdate = nullptr, log::Info("hookshot: no weather update function in this build: game weather can't be changed");
			g_weatherState = 2;
		}).detach();
	}
	bool WeatherAvailable() { return g_is && (g_weatherState.load() != 2 || g_weatherUpdate); }
	std::string GameWeather()
	{
		AcquireSRWLockShared(&g_weatherLock);
		auto s = g_weatherGame;
		ReleaseSRWLockShared(&g_weatherLock);
		return s;
	}
	void SetFarBlur(bool keep) { g_farBlurOff = !keep; }
	void SetLensSampling(bool on) { g_lensSampling = on; }
	void SetPhotoCapture(bool on) { g_photoCapture = on; }
	bool Active() { return g_is && g_lens.load() != 0; }

	void SetTile(int n, int ix, int iy)
	{
		g_tileX = ix, g_tileY = iy, g_tileN = std::clamp(n, 1, 16);
		if (!LensOn()) {  // back to the game's own lens: the offset is not something the game resets by itself
			Wr<std::uint16_t>(g_lens.load() + 8, 0x0101);  // the game rebuilds its own matrices
		}
	}
	void SetJitter(double x, double y)
	{
		g_jitX = static_cast<float>(x), g_jitY = static_cast<float>(y);
		if (!LensOn()) SetTile(1, 0, 0);
	}

	// Longshot's own input recording (found by COFF symbol name; signatures read from the v3.2.0 exe, 2026-12-03):
	//   int  hos_input_record_start(const char* file /* null or "" = its own name in <user>/recordings */, int)
	//   void hos_input_record_stop()
	//   int  hos_input_play_start(const char* file /* null = the last recording */, int, float /* <= 0 = the game's default */)
	//   void hos_input_play_stop()
	//   void hos_input_movie_status(void* out /* 0x2b0 bytes: +0 state (0 idle, 1 recording, 2 playing), +0x30 file, +0x230 text */)
	// The game's real-time step row: the int at mkwvk::opts + 0x6C in longshot_vk.dll (v3.2.0: the option that
	// HOS_REALTIME_STEP overrides at start; its reader at vk RVA 0x3B44D3). 1 = the step follows the wall clock (normal),
	// 0 = the game's own whole steps (what a replay needs). TEST ONLY: set to 0 while the game runs, a take records
	// "per frame" and replays without leaving its path, but the game then runs at a third of its speed (lab, 2026-12-03);
	// set from the start (HOS_REALTIME_STEP=0) it runs at full speed. a_value < 0 only reads. Returns the value before,
	// -100 when the option block is not found or the value there is not 0 / 1 (another game version).
	int WholeSteps(int a_value)
	{
		if (!g_longshot) return -100;
		static int* opts = nullptr;
		if (!opts) opts = FindFramegenOption();
		if (!opts) return -100;
		int* v = reinterpret_cast<int*>(reinterpret_cast<std::uint8_t*>(opts) + 0x6C);
		const int was = *v;
		if (was != 0 && was != 1) return -100;
		if (a_value == 0 || a_value == 1) *v = a_value;
		return was;
	}
	// ---- World replay: the take's file, the clock, matching live skeletons to recorded ones (present thread) ----
	namespace
	{
		double    g_wrLastPresent = 0;
		bool      g_wrPaused = false;
		float     g_wrSpeed = 1.0F;
		bool      g_wrLoop = true;
		ULONGLONG g_wrBindAt = 0;
		int       g_wrPlayScanFrom = 0;
		void WrUnmap()
		{
			if (g_wrView) UnmapViewOfFile(g_wrView);
			if (g_wrMap) CloseHandle(g_wrMap);
			if (g_wrMapFile != INVALID_HANDLE_VALUE) CloseHandle(g_wrMapFile);
			g_wrView = nullptr, g_wrMap = nullptr, g_wrMapFile = INVALID_HANDLE_VALUE, g_wrViewSize = 0;
		}
		bool WrWriteAll(HANDLE f, const void* data, std::size_t n)
		{
			const auto* p = static_cast<const std::uint8_t*>(data);
			while (n) {
				DWORD done = 0;
				const DWORD part = static_cast<DWORD>(std::min<std::size_t>(n, 1u << 30));
				if (!WriteFile(f, p, part, &done, nullptr) || !done) return false;
				p += done, n -= done;
			}
			return true;
		}
		// recording: what the game threads appended goes to the file
		void WrFlush(bool all)
		{
			if (g_wrFile == INVALID_HANDLE_VALUE) return;
			std::vector<std::uint8_t> out;
			AcquireSRWLockExclusive(&g_wrLock);
			if (all || g_wrBuf.size() >= (4u << 20)) out.swap(g_wrBuf);
			ReleaseSRWLockExclusive(&g_wrLock);
			if (!out.empty() && !WrWriteAll(g_wrFile, out.data(), out.size())) log::Info("world replay: could not write the take ({})", GetLastError());
		}
		template <class T> void Put(std::vector<std::uint8_t>& o, const T& v)
		{
			const auto* p = reinterpret_cast<const std::uint8_t*>(&v);
			o.insert(o.end(), p, p + sizeof(T));
		}
		void PutStr(std::vector<std::uint8_t>& o, const std::string& s)
		{
			Put(o, static_cast<std::uint16_t>(std::min<std::size_t>(s.size(), 65535)));
			o.insert(o.end(), s.begin(), s.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(s.size(), 65535)));
		}
		template <class T> bool Get(const std::uint8_t*& p, const std::uint8_t* end, T& v)
		{
			if (end - p < static_cast<std::ptrdiff_t>(sizeof(T))) return false;
			std::memcpy(&v, p, sizeof(T));
			p += sizeof(T);
			return true;
		}
		bool GetStr(const std::uint8_t*& p, const std::uint8_t* end, std::string& s)
		{
			std::uint16_t n = 0;
			if (!Get(p, end, n) || end - p < n) return false;
			s.assign(reinterpret_cast<const char*>(p), n);
			p += n;
			return true;
		}
		// each skeleton's death in the take: its Death_Disappear (or Death_Start) effect, read from the .emits beside it (names and
		// owners only, so also for a take from another game session)
		std::unordered_map<GuestAddress, float> WrDeaths(const std::filesystem::path& take)
		{
			std::unordered_map<GuestAddress, float> out, start;
			auto f = take;
			f.replace_extension(L".emits");
			std::vector<WrEmit> list;
			std::uint64_t token = 0;
			if (!WrReadEmits(take, list, token)) return out;
			for (const auto& e : list) {
				if (!e.ownerSkel) continue;
				const std::string_view n(e.name, strnlen(e.name, sizeof e.name));
				if (n == "Death_Disappear" && !out.contains(e.ownerSkel)) out[e.ownerSkel] = e.t;
				else if (n == "Death_Start" && !start.contains(e.ownerSkel)) start[e.ownerSkel] = e.t;
			}
			for (const auto& [skel, t] : start) if (!out.contains(skel)) out[skel] = t + 0.5F;  // (ESTIMATE: half a second of dying)
			return out;
		}
		void WrLife(WrTrack& tr, const std::unordered_map<GuestAddress, float>& deaths)
		{
			// begin: the first pose placed in the world (a spawned monster's first solves can be at the world's origin, before its
			// actor was put down: the user's Peahat larvae), or the first path sample
			float b = 1e30F, e = -1e30F;
			for (std::size_t i = 0; i < tr.t.size(); ++i) {
				const float* s = WrData(tr, i);
				if (!s) continue;
				const auto o = WrOrigin(tr, s);
				const float x = s[12] + (std::isfinite(o[0]) ? o[0] : 0.0F), y = s[13] + (std::isfinite(o[1]) ? o[1] : 0.0F), z = s[14] + (std::isfinite(o[2]) ? o[2] : 0.0F);
				if (std::abs(x) + std::abs(y) + std::abs(z) > 1.0F) { b = tr.t[i]; break; }
			}
			if (!tr.t.empty()) e = tr.lastSeen;
			if (!tr.pt.empty()) b = std::min(b, tr.pt.front()), e = std::max(e, tr.pt.back());
			if (b > 1e29F) b = tr.t.empty() ? 0.0F : tr.t.front();
			if (const auto it = deaths.find(tr.skel); it != deaths.end() && it->second > b) e = std::min(e, it->second), tr.died = it->second;
			tr.begin = b, tr.end = std::max(b, e);
		}
		// file: 32-byte header (magic, version, footer place, length in seconds, track count), the samples, the footer (per
		// track: model pack, actor pack, skeleton, joint count, last seen, first origin, then every sample's time and place)
		bool WrLoad(const std::filesystem::path& path)
		{
			WrUnmap();
			AcquireSRWLockExclusive(&g_wrLock);
			g_wrTracks.clear(), g_wrBind.clear(), g_wrDuration = 0;
			ReleaseSRWLockExclusive(&g_wrLock);
			g_wrMapFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (g_wrMapFile == INVALID_HANDLE_VALUE) return false;
			LARGE_INTEGER size{};
			GetFileSizeEx(g_wrMapFile, &size);
			g_wrMap = size.QuadPart > 32 ? CreateFileMappingW(g_wrMapFile, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
			g_wrView = g_wrMap ? static_cast<const std::uint8_t*>(MapViewOfFile(g_wrMap, FILE_MAP_READ, 0, 0, 0)) : nullptr;
			if (!g_wrView) { WrUnmap(); return false; }
			WrLoadEmits(path);
			g_wrViewSize = static_cast<std::uint64_t>(size.QuadPart);
			std::uint32_t magic = 0, version = 0, tracks = 0;
			std::uint64_t footer = 0;
			float duration = 0;
			std::memcpy(&magic, g_wrView, 4), std::memcpy(&version, g_wrView + 4, 4), std::memcpy(&footer, g_wrView + 8, 8);
			std::memcpy(&duration, g_wrView + 16, 4), std::memcpy(&tracks, g_wrView + 20, 4);
			if (magic != kWrMagic || (version != 1 && version != 2) || footer < 32 || footer >= g_wrViewSize) { WrUnmap(); return false; }
			std::vector<WrTrack> list;
			const std::uint8_t* p = g_wrView + footer;
			const std::uint8_t* end = g_wrView + g_wrViewSize;
			for (std::uint32_t i = 0; i < tracks; ++i) {
				WrTrack tr;
				std::uint32_t n = 0;
				if (!GetStr(p, end, tr.name) || !GetStr(p, end, tr.actor) || !Get(p, end, tr.skel) || !Get(p, end, tr.count) || !Get(p, end, tr.lastSeen) ||
					!Get(p, end, tr.off0) || !Get(p, end, n) || end - p < static_cast<std::ptrdiff_t>(n) * 12) { WrUnmap(); return false; }
				tr.t.resize(n), tr.at.resize(n);
				std::memcpy(tr.t.data(), p, n * 4ULL), p += n * 4ULL;
				std::memcpy(tr.at.data(), p, n * 8ULL), p += n * 8ULL;
				if (std::ranges::any_of(tr.at, [&](std::uint64_t a) { return a < 32 || a + tr.Floats() * 4ULL > footer; })) { WrUnmap(); return false; }
				if (version >= 2) {
					std::uint32_t m = 0;
					if (!Get(p, end, m) || end - p < static_cast<std::ptrdiff_t>(m) * 20) { WrUnmap(); return false; }
					tr.pt.resize(m), tr.pp.resize(m);
					std::memcpy(tr.pt.data(), p, m * 4ULL), p += m * 4ULL;
					std::memcpy(tr.pp.data(), p, m * 16ULL), p += m * 16ULL;
				}
				list.push_back(std::move(tr));
			}
			{
				// one bomb skeleton can carry several bombs: the game reuses its pooled bomb, so a second bomb taken out after the first
				// went off is stored on the same track (the user's take 2026-12-06: the first bomb went off in Link's hands when an enemy
				// hit him at 6.79 s, the second came out at 7.88 s, 1.1 m away). Split such a track where it pauses and jumps, so each
				// bomb is its own track: its stand-in goes, and its explosion is drawn, where it went off. ESTIMATES: 0.5 s, 0.3 m.
				std::vector<WrTrack> split;
				for (auto& tr : list) {
					if (!((tr.name.starts_with("Obj_Bomb") && !tr.name.starts_with("Obj_BombFlower")) || tr.name.starts_with("Obj_Bombchu")) || tr.t.size() < 2 || !tr.pt.empty()) {
						split.push_back(std::move(tr));
						continue;
					}
					std::size_t from = 0;
					auto place = [&](std::size_t i) {
						std::array<float, 3> w{};
						if (const float* s = WrData(tr, i)) {
							const auto o = WrOrigin(tr, s);
							for (int q = 0; q < 3; ++q) w[q] = s[12 + q] + (std::isfinite(o[q]) ? o[q] : 0.0F);
						}
						return w;
					};
					auto cut = [&](std::size_t to, bool last) {  // samples [from, to)
						WrTrack part;
						part.skel = tr.skel, part.model = tr.model, part.name = tr.name, part.actor = tr.actor, part.count = tr.count, part.off0 = tr.off0;
						part.t.assign(tr.t.begin() + from, tr.t.begin() + to), part.at.assign(tr.at.begin() + from, tr.at.begin() + to);
						part.lastSeen = last ? tr.lastSeen : part.t.back();
						split.push_back(std::move(part));
					};
					int parts = 1;
					for (std::size_t i = 1; i < tr.t.size(); ++i) {
						const auto a = place(i - 1), b = place(i);
						const float d = std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2]));
						if (tr.t[i] - tr.t[i - 1] > 0.5F && d > 0.3F) {
							log::Info("world replay: {} track split at {:.2f} s ({:.2f} s pause, {:.2f} m jump): one bomb went off, the game reused it for the next", tr.name, tr.t[i - 1], tr.t[i] - tr.t[i - 1], d);
							cut(i, false), from = i, ++parts;
						}
					}
					if (parts == 1) split.push_back(std::move(tr));
					else cut(tr.t.size(), true);
				}
				list = std::move(split);
				const auto deaths = WrDeaths(path);
				int died = 0;
				for (auto& tr : list) WrLife(tr, deaths), WrFindLoops(tr), died += deaths.contains(tr.skel);
				if (died) log::Info("world replay: {} skeletons die in the take (their Death effect ends them there)", died);
				int moves = 0, stills = 0;
				for (const auto& tr : list) {
					if (tr.loopMove.b > tr.loopMove.a) ++moves, log::Info("world replay: {} walks off camera with its own loop {:.2f}-{:.2f} s ({:.2f} m/s)", tr.name, tr.t[tr.loopMove.a], tr.t[tr.loopMove.b], tr.loopMove.speed);
					if (tr.loopStill.b > tr.loopStill.a) ++stills, log::Info("world replay: {} idles off camera with its own loop {:.2f}-{:.2f} s", tr.name, tr.t[tr.loopStill.a], tr.t[tr.loopStill.b]);
				}
				if (moves || stills) log::Info("world replay: own loops for off-camera moments: {} walking, {} standing", moves, stills);
			}
			AcquireSRWLockExclusive(&g_wrLock);
			g_wrTracks = std::move(list);
			g_wrDuration = duration;
			g_wrPath = path;
			ReleaseSRWLockExclusive(&g_wrLock);
			return true;
		}
		bool WrDynamic(std::string_view n)
		{
			if (n.starts_with("Obj_Heart_Piece") || n.starts_with("Obj_HeartPiece")) return false;  // (see WrIsLoot)
			for (const char* p : { "Enemy_", "Npc_", "Dm_", "Player_", "Weapon_", "Item_", "Animal_", "Horse_", "EnvironmentalAnimal_", "Obj_Bomb", "Obj_Rupee", "Obj_Heart", "Arrow" })  // (rupees / hearts an enemy drops: the user 2026-12-04 "ground loot stays in the scene")
				if (n.starts_with(p)) return true;
			return false;
		}
		// which live skeleton draws which recorded track; the rest of the live characters are folded away
		void WrBindUpdate()
		{
			// (time frozen: nothing is solved, so a pooled skeleton cannot be told from a drawn one: the matches stay as they are. A
			// freeze during a replay bound 70 tracks to pooled skeletons, lab wr59)
			if (g_wrBoundCount.load() >= 0 && GetTickCount64() - g_wrLastSolveTick.load() > 1000) return;
			std::unordered_map<GuestAddress, GuestAddress> live, actorOf;
			{
				std::scoped_lock l(g_wrModelMutex);
				live = g_wrModelOf;
				actorOf = g_wrActorAt;
			}
			const auto actorFor = [&](GuestAddress m) { const auto it = actorOf.find(m); return it == actorOf.end() ? GuestAddress(0) : it->second; };
			struct Live { GuestAddress skel = 0, model = 0; std::string name; std::uint32_t count = 0; std::array<float, 3> root{}; };
			std::vector<Live> all;
			all.reserve(live.size());
			for (const auto& [skel, model] : live) {
				if (Rd<GuestAddress>(model) != 0x84c28cc8 || Rd<GuestAddress>(model + 248) != skel) continue;
				const auto count = Rd<std::uint16_t>(skel + 0x48);
				const auto world = Rd<GuestAddress>(skel + 32);
				if (!count || count > 1024 || !world) continue;
				Live L{ skel, model, ModelName(model), count, {} };
				const auto t = Rd<std::array<float, 3>>(world + 48);
				const auto o = Rd<std::array<float, 3>>(model + 0x2D0);
				for (int k = 0; k < 3; ++k) L.root[k] = t[k] + o[k];
				all.push_back(std::move(L));
			}
			const double T = g_wrPlayT.load();
			const ULONGLONG nowTick = GetTickCount64();
			const auto ours = StandInActors();  // (our stand-ins are never pooled: they count as drawn even before their first solve)
			AcquireSRWLockShared(&g_wrLock);
			std::unordered_map<GuestAddress, WrBound> next;
			std::vector<bool> used(g_wrTracks.size(), false);
			std::unordered_map<GuestAddress, const Live*> byskel;
			for (const auto& L : all) byskel[L.skel] = &L;
			const auto fits = [&](const Live& L, std::size_t i) { return g_wrTracks[i].count == L.count && (g_wrTracks[i].name.empty() || g_wrTracks[i].name == L.name); };
			// only tracks there about now are matched (from 1.5 s before they start: ESTIMATE), so one live skeleton can draw
			// one arrow after another
			const auto active = [&](std::size_t i) {
				const auto& tr = g_wrTracks[i];
				return (!tr.t.empty() || !tr.pt.empty()) && T >= tr.begin - 1.5 && T <= tr.end + 0.3;  // (from 1.5 s before: a stand-in spawned 1.2 s ahead is bound and kept out of sight until then)
			};
			// only characters, monsters, Link and items are drawn from the take: scenery (trees, doors, chests) stays the live
			// game's. In a new session a recorded tree matched to the nearest live one moved that tree's skeleton elsewhere, and
			// the game crashed in its skeleton update 17 ms later (lab runs wr13, wr14).
			for (std::size_t i = 0; i < used.size(); ++i) used[i] = !active(i) || !WrDynamic(g_wrTracks[i].name);
			for (const auto& [skel, b] : g_wrBind) {  // matches that still hold stay (no swapping round)
				const auto it = byskel.find(skel);
				if (b.track < 0 || it == byskel.end() || used[static_cast<std::size_t>(b.track)] || !fits(*it->second, static_cast<std::size_t>(b.track))) continue;
				if (const auto& tr = g_wrTracks[static_cast<std::size_t>(b.track)]; WrStandInOnly(tr.name) && (tr.skel != skel || WrNeverLive(tr.name)) && !ours.contains(actorFor(it->second->model))) continue;  // (a stand-in just removed)
				next[skel] = { b.track, it->second->model, actorFor(it->second->model) };
				used[static_cast<std::size_t>(b.track)] = true;
			}
			for (std::size_t i = 0; i < g_wrTracks.size(); ++i) {  // the same skeleton as when recorded
				if (used[i]) continue;
				const auto it = byskel.find(g_wrTracks[i].skel);
				if (it == byskel.end() || next.contains(it->first) || !fits(*it->second, i)) continue;
				// (only while the game draws it: right after recording, a thrown bomb's skeleton waits unseen in the bomb pool and the
				// track went to it, so no stand-in was spawned and the bomb was invisible; Link's sheathed sword the same, the user 2026-12-04)
				if (!WrDrawnNow(it->first, nowTick) && !ours.contains(actorFor(it->second->model))) continue;
				if (WrNeverLive(g_wrTracks[i].name) && !ours.contains(actorFor(it->second->model))) continue;
				next[it->first] = { static_cast<int>(i), it->second->model, actorFor(it->second->model) };
				used[i] = true;
			}
			for (std::size_t i = 0; i < g_wrTracks.size(); ++i) {  // else the nearest live one of the same model
				if (used[i] || g_wrTracks[i].name.empty()) continue;
				std::array<float, 3> want{};
				if (!WrTrackRoot(g_wrTracks[i], T, want) && !WrTrackRoot(g_wrTracks[i], g_wrTracks[i].t.empty() ? 0.0 : g_wrTracks[i].t.front(), want)) continue;
				const Live* best = nullptr;
				float bestD = 1e30F;
				for (const auto& L : all) {
					const bool mine = ours.contains(actorFor(L.model));
					if (next.contains(L.skel) || !fits(L, i) || (!WrDrawnNow(L.skel, nowTick) && !mine)) continue;
					if (!mine && WrStandInOnly(g_wrTracks[i].name)) continue;  // (Link's own gear, Weapon_ / Item_, still goes to the live Link's)
					const float dx = L.root[0] - want[0], dy = L.root[1] - want[1], dz = L.root[2] - want[2];
					const float dd = dx * dx + dy * dy + dz * dz;
					if (dd < bestD) bestD = dd, best = &L;
				}
				if (!best) continue;
				next[best->skel] = { static_cast<int>(i), best->model, actorFor(best->model) };
				used[i] = true;
			}
			std::unordered_set<GuestAddress> lootHide;
			std::vector<GuestAddress> gearFold;
			{
				std::unordered_map<GuestAddress, std::size_t> trackOf;
				for (std::size_t i = 0; i < g_wrTracks.size(); ++i) trackOf[g_wrTracks[i].skel] = i;
				for (const auto& [model, actor] : actorOf) {
					if (Rd<GuestAddress>(model) != 0x84c28cc8 || !WrIsLoot(ModelName(model)) || !(Rd<std::uint16_t>(model + 764) & 0x100)) continue;  // (pooled loot is not drawn: left alone)
					const auto it = trackOf.find(Rd<GuestAddress>(model + 248));
					const WrTrack* tr = it == trackOf.end() ? nullptr : &g_wrTracks[it->second];
					// (a place is stored at least once a second, so it may last up to 1 s after it was picked up: ESTIMATE)
					const bool there = tr && !tr->pt.empty() && T >= tr->begin - 0.05 && T <= tr->end + 1.0;
					if (!there && !ours.contains(actor)) lootHide.insert(model);  // (our stand-in loot is the take's: left alone)
				}
				// the live game's own copy of a thrown / held thing the take draws with a stand-in (a sword, a bomb, an arrow) that no
				// track draws now: hidden while the take has that model there. In a new session the live Link's own Kokiri Sword hung in
				// the air beside the replayed one in his hand (lab wr136)
				std::unordered_set<std::string> activeGear;
				for (const auto& tr : g_wrTracks)
					if ((tr.name.starts_with("Weapon_Sword") || tr.name.starts_with("Obj_Bomb") || tr.name.find("Arrow") != std::string::npos) && T >= tr.begin - 0.3 && T <= tr.end + 0.3) activeGear.insert(tr.name);
				if (!activeGear.empty())
					for (const auto& [model, actor] : actorOf) {
						if (Rd<GuestAddress>(model) != 0x84c28cc8 || ours.contains(actor) || !(Rd<std::uint16_t>(model + 764) & 0x100)) continue;
						if (!activeGear.contains(ModelName(model)) || next.contains(Rd<GuestAddress>(model + 248))) continue;
						lootHide.insert(model);
						gearFold.push_back(model);
					}
			}
			ReleaseSRWLockShared(&g_wrLock);
			{
				std::scoped_lock l(g_wrLootMutex);
				g_wrLootHide = std::move(lootHide);
				g_wrGearFold = std::move(gearFold);
			}
			// (a stand-in whose track has ended, e.g. an enemy killed in the take, is folded too: it would carry on alive)
			// folded away: live extras of a recorded kind (a second copy, a respawned enemy) and every monster the take does not
			// account for; characters of kinds never recorded (off camera during the take) are left to the live game
			// (a take with places (version 2) knows every character that was loaded, on camera or not: then any live character it does not
			// account for is not in the take and is folded too: the user's village take had a man walking about on his own, 2026-12-04)
			std::unordered_set<std::string> recorded;
			bool takeHasPlaces = false;
			AcquireSRWLockShared(&g_wrLock);
			for (const auto& tr : g_wrTracks) recorded.insert(tr.name), takeHasPlaces = takeHasPlaces || !tr.pt.empty();
			ReleaseSRWLockShared(&g_wrLock);
			const auto character = [](const std::string& n) {
				return n.starts_with("Npc_") || n.starts_with("Dm_Npc") || n.starts_with("Animal_") || n.starts_with("Horse_") || n.starts_with("EnvironmentalAnimal_") || n.starts_with("Enemy_");
			};
			int folded = 0;
			if (g_wrFoldUnbound.load())
				for (const auto& L : all)
					if (!next.contains(L.skel) && WrDynamic(L.name) && (IsReplayStandIn(L.skel) || ours.contains(actorFor(L.model)) ||
						(!PlacedByUs(L.skel) && (recorded.contains(L.name) || L.name.starts_with("Enemy_") || (takeHasPlaces && character(L.name))))))
						next[L.skel] = { -1, L.model, 0 }, ++folded;
			int bound = static_cast<int>(next.size()) - folded;
			AcquireSRWLockExclusive(&g_wrLock);
			g_wrBind = std::move(next);
			ReleaseSRWLockExclusive(&g_wrLock);
			if (g_wrScanGen.load() < g_wrPlayScanFrom) bound = -1;  // (not a full picture yet: the clock waits)
			// the first full picture: are the take's skeletons still the live ones? If hardly any recorded character skeleton is alive
			// at its recorded address under its name, the world was loaded again since (a reload of the same map is not seen by the
			// map counter): the take's effects point at freed memory and are dropped (see g_wrMapGen)
			if (bound >= 0 && g_wrBoundCount.load() < 0) {
				std::size_t had = 0, alive = 0;
				{
					AcquireSRWLockShared(&g_wrLock);
					for (const auto& tr : g_wrTracks) {
						if (tr.t.size() < 20 || !(tr.name.starts_with("Npc_") || tr.name.starts_with("Enemy_") || tr.name.starts_with("Player_") || tr.name.starts_with("Animal_"))) continue;
						++had;
						if (const auto it = live.find(tr.skel); it != live.end() && Rd<GuestAddress>(it->second) == 0x84c28cc8 && ModelName(it->second) == tr.name) ++alive;
					}
					ReleaseSRWLockShared(&g_wrLock);
				}
				std::scoped_lock l(g_wrEmitMutex);
				if (had >= 4 && alive * 4 < had && !g_wrEmits.empty() && g_wrEmitsSame) {
					log::Info("world replay: only {} of the take's {} characters are the same live skeletons: the world was loaded since", alive, had);
					WrEmitsToTranslated("the world was loaded since the take");
				}
			}
			if (bound != g_wrBoundCount.load() || folded != g_wrFoldCount.load())
				log::Info("world replay: {} of {} recorded skeletons drawn by live ones, {} live characters folded away ({} live skeletons)", bound, g_wrTracks.size(), folded, all.size());
			g_wrBoundCount = bound, g_wrFoldCount = folded;  // (-1 until the first full scan)
		}
	}

	// the game's current map (Longshot's own hos_oot_current_map: false while it is not known, e.g. during a load)
	std::string WorldReplayCurrentMap()
	{
		using Fn = bool (*)(char*, std::size_t);
		static Fn fn = [] {
			auto* f = ModuleSymbol(GetModuleHandleW(nullptr), "hos_oot_current_map", false);
			if (!f) f = ModuleSymbol(GetModuleHandleW(nullptr), "game_current_map", false);  // (Longshot 4.0's name, same (buffer, size) -> bool)
			return reinterpret_cast<Fn>(f);
		}();
		char buf[128]{};
		if (!fn || !fn(buf, sizeof buf - 1)) return {};
		return std::string(buf, strnlen(buf, sizeof buf - 1));
	}
	namespace { std::string g_wrRecMap, g_wrTakeMap; std::atomic<bool> g_wrMapChanged{ false }; double g_wrRecClock = -1, g_wrTakeClock = -1; }
	bool WorldReplayMapChanged() { return g_wrMapChanged.load(); }
	std::string WorldReplayTakeMap() { return g_wrTakeMap; }
	double WorldReplayTakeClock() { return g_wrTakeClock; }
	bool IsLongshot() { return g_longshot; }
	bool WorldReplayRecord(const std::filesystem::path& a_file)
	{
		if (!g_longshot || !InstallSceneJointHook()) return false;
		WrInstallBindHook();
		WrInstallEffectHooks();
		InstallNativeSpotHook();  // (also the effect matrix hook: Navi's glow records are found while the take records, so a replay can move them)
		{
			std::scoped_lock l(g_wrEmitMutex);
			g_wrEmits.clear();
		}
		if (g_wrState.load() == 2) WorldReplayPlay(false);
		if (g_wrState.load() == 1) WorldReplayStopRecording();
		WrUnmap();
		std::error_code ec;
		std::filesystem::create_directories(a_file.parent_path(), ec);
		const HANDLE f = CreateFileW(a_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;
		const std::uint8_t header[32]{};
		if (!WrWriteAll(f, header, sizeof header)) { CloseHandle(f); return false; }
		AcquireSRWLockExclusive(&g_wrLock);
		g_wrTracks.clear(), g_wrRecIndex.clear(), g_wrBind.clear(), g_wrBuf.clear();
		g_wrBuf.reserve(8u << 20);
		g_wrFile = f, g_wrSize = 32, g_wrFull = false, g_wrPath = a_file, g_wrDuration = 0; g_wrRecMap = WorldReplayCurrentMap(), g_wrMapChanged = false, g_wrRecGen = g_wrMapGen.load(); if (!ClockSeconds(g_wrRecClock)) g_wrRecClock = -1;
		g_wrT0 = WrNow();
		g_wrState = 1;
		ReleaseSRWLockExclusive(&g_wrLock);
		{
			std::scoped_lock l(g_wrModelMutex);
			g_wrModelOf.clear(), g_wrActorOf.clear(), g_wrActorAt.clear();
		}
		g_wrSolves = 0;
		log::Info("world replay: recording '{}'", a_file.string());
		return true;
	}
	void WorldReplayStopRecording()
	{
		if (g_wrState.load() != 1) return;
		AcquireSRWLockExclusive(&g_wrLock);
		g_wrState = 0;
		g_wrDuration = static_cast<float>(WrNow() - g_wrT0);
		ReleaseSRWLockExclusive(&g_wrLock);
		WrFlush(true);
		std::vector<std::uint8_t> foot;
		std::uint64_t samples = 0;
		{
			std::scoped_lock l(g_wrModelMutex);
			for (auto& tr : g_wrTracks)
				if (const auto it = g_wrActorOf.find(tr.model); tr.model && it != g_wrActorOf.end()) tr.actor = it->second;
		}
		for (auto& tr : g_wrTracks) {
			if (tr.skipped && !tr.last.empty() && !tr.t.empty() && tr.lastSeen > tr.t.back()) {  // (still until its end)
				const std::size_t bytes = tr.last.size() * 4;
				if (WrWriteAll(g_wrFile, tr.last.data(), bytes)) tr.t.push_back(tr.lastSeen), tr.at.push_back(g_wrSize), g_wrSize += bytes;
			}
			PutStr(foot, tr.name), PutStr(foot, tr.actor);
			Put(foot, tr.skel), Put(foot, tr.count), Put(foot, tr.lastSeen), Put(foot, tr.off0);
			Put(foot, static_cast<std::uint32_t>(tr.t.size()));
			foot.insert(foot.end(), reinterpret_cast<const std::uint8_t*>(tr.t.data()), reinterpret_cast<const std::uint8_t*>(tr.t.data() + tr.t.size()));
			foot.insert(foot.end(), reinterpret_cast<const std::uint8_t*>(tr.at.data()), reinterpret_cast<const std::uint8_t*>(tr.at.data() + tr.at.size()));
			Put(foot, static_cast<std::uint32_t>(tr.pt.size()));  // (version 2: the actor's path)
			foot.insert(foot.end(), reinterpret_cast<const std::uint8_t*>(tr.pt.data()), reinterpret_cast<const std::uint8_t*>(tr.pt.data() + tr.pt.size()));
			foot.insert(foot.end(), reinterpret_cast<const std::uint8_t*>(tr.pp.data()), reinterpret_cast<const std::uint8_t*>(tr.pp.data() + tr.pp.size()));
			samples += tr.t.size();
		}
		const std::uint64_t footerAt = g_wrSize;
		bool ok = WrWriteAll(g_wrFile, foot.data(), foot.size());
		std::uint8_t header[32]{};
		const std::uint32_t tracks = static_cast<std::uint32_t>(g_wrTracks.size());
		std::memcpy(header, &kWrMagic, 4), std::memcpy(header + 4, &kWrVersion, 4), std::memcpy(header + 8, &footerAt, 8);
		std::memcpy(header + 16, &g_wrDuration, 4), std::memcpy(header + 20, &tracks, 4);
		LARGE_INTEGER zero{};
		ok = ok && SetFilePointerEx(g_wrFile, zero, nullptr, FILE_BEGIN) && WrWriteAll(g_wrFile, header, sizeof header);
		CloseHandle(g_wrFile);
		g_wrFile = INVALID_HANDLE_VALUE;
		log::Info("world replay: take saved '{}' ({}): {:.1f} s, {} skeletons, {} samples, {:.1f} MB{}", g_wrPath.string(), ok ? "ok" : "FAILED", g_wrDuration, tracks, samples,
			static_cast<double>(footerAt + foot.size()) / 1048576.0, g_wrFull ? " (stopped at the size limit)" : "");
		if (ok) WrSaveEmits(g_wrPath);
		if (ok && !g_wrRecMap.empty()) {  // (a take plays only in the map it was recorded in: <take>.map)
			auto f = g_wrPath;
			f.replace_extension(L".map");
			std::ofstream o(f);
			o << g_wrRecMap << "\n";
			if (g_wrRecClock >= 0) o << std::format("clock {:.0f}\n", g_wrRecClock);  // (the time of day when the take began)
		}
		if (ok) WrLoad(g_wrPath);
	}
	void WorldReplayClose()
	{
		if (g_wrState.load() == 2) WorldReplayPlay(false);
		if (g_wrState.load() == 1) return;
		AcquireSRWLockExclusive(&g_wrLock);
		g_wrTracks.clear(), g_wrBind.clear();
		WrUnmap();
		g_wrPath.clear();
		ReleaseSRWLockExclusive(&g_wrLock);
	}
	bool WorldReplayOpen(const std::filesystem::path& a_file)
	{
		if (g_wrState.load() == 1) return false;
		const bool was = g_wrState.load() == 2;
		if (was) WorldReplayPlay(false);
		const bool same = g_wrPath == a_file && g_wrView;
		const bool ok = same || WrLoad(a_file);
		g_wrTakeMap.clear();
		{
			auto f = a_file;
			f.replace_extension(L".map");
			std::ifstream in(f);
			std::getline(in, g_wrTakeMap);
			g_wrTakeClock = -1;
			for (std::string line; std::getline(in, line);)
				if (line.starts_with("clock ")) { double v = -1; if (std::istringstream(line.substr(6)) >> v && v >= 0 && v < 86400) g_wrTakeClock = v; }
		}
		log::Info("world replay: opened '{}' -> {} ({} skeletons, {:.1f} s, map '{}')", a_file.string(), ok, g_wrTracks.size(), g_wrDuration, g_wrTakeMap);
		return ok;
	}
	void WorldReplayPlay(bool a_on)
	{
		if (a_on) {
			if (g_wrState.load() == 1 || !g_wrView || g_wrTracks.empty() || !InstallSceneJointHook()) return;
			WrInstallBindHook();
			WrInstallEffectHooks();
			g_wrEmitLastT = -1, g_wrEmitFired = 0, g_wrEmitSkipped = 0, g_wrEmitMoved = 0;
			g_wrPlayT = 0, g_wrPaused = false, g_wrLastPresent = WrNow(), g_wrBindAt = 0;
			{
				std::scoped_lock l(g_wrSolvedMutex);
				g_wrSolvedAt.clear();
			}
			{
				std::scoped_lock l(g_wrBaseMutex);
				g_wrBase.clear();
			}
			g_wrWrites = 0, g_wrFolds = 0, g_wrPathWrites = 0, g_wrBoundCount = -1, g_wrFoldCount = -1;
			g_wrScanAt = 0;
			g_wrPlayScanFrom = g_wrScanGen.load() + (g_wrScanBusy.load() ? 2 : 1);  // (a scan already running may have started before)
			WrMaybeScan(1500);
			g_wrState = 2;
			log::Info("world replay: playing '{}'", g_wrPath.string());
		} else if (g_wrState.load() == 2) {
			AcquireSRWLockExclusive(&g_wrLock);
			g_wrState = 0;
			g_wrBind.clear();
			ReleaseSRWLockExclusive(&g_wrLock);
			{
				std::scoped_lock l(g_wrLootMutex);
				g_wrLootHide.clear();
				g_wrGearFold.clear();  // (put back from Link's next update)
			}
			log::Info("world replay: stopped at {:.2f} s ({} writes, {} folds)", g_wrPlayT.load(), g_wrWrites.load(), g_wrFolds.load());
		}
	}
	void WorldReplayPause(bool a_paused) { g_wrPaused = a_paused; }
	void WorldReplaySpeed(float a_speed) { g_wrSpeed = std::clamp(a_speed, 0.0F, 4.0F); }
	void WorldReplayLoop(bool a_loop) { g_wrLoop = a_loop; }
	void WorldReplaySeek(double a_t) { g_wrPlayT = std::clamp(a_t, 0.0, static_cast<double>(g_wrDuration)); }
	bool WorldReplayScanned() { return g_wrScanGen.load() >= g_wrPlayScanFrom; }
	std::vector<WorldReplayBurst> WorldReplayBursts(float a_window)
	{
		// (a bomb's explosion is not one of the effects the take can play again: it is not made through the emit calls that are
		// recorded, and recorded effects only play in the session that recorded them. Its track ends where it went off: the user's
		// take test2, Obj_Bomb from 2.80 to 7.82 s of 25.4 s, carried and thrown)
		std::vector<WorldReplayBurst> out;
		if (g_wrState.load() != 2) return out;
		const double T = g_wrPlayT.load();
		std::unordered_set<GuestAddress> deathPlays;  // skeletons whose own death effect is among the effects that play
		{
			std::scoped_lock l(g_wrEmitMutex);
			for (const auto& e : g_wrEmits)
				if (e.ownerSkel && (std::string_view(e.name).starts_with("Death_Start") || std::string_view(e.name).starts_with("Death_Disappear"))) deathPlays.insert(e.ownerSkel);
		}
		AcquireSRWLockShared(&g_wrLock);
		// a lit bomb (the user 2026-12-06: "bomb has no animation, it should have a flame on the top and glow red as it is about to
		// blow up"): its fuse tip (the last of its 4 joints, 0.4 m above its middle) and its middle each frame it is there, and how
		// long until it goes off (-1: it does not go off in the take). Its fuse spark and red flash are the game's own effects and
		// material, made by calls that cannot be played again in another session, so photomode draws its own (Photomode.cpp)
		for (const auto& tr : g_wrTracks) {
			if (!(tr.name.starts_with("Obj_Bomb") && !tr.name.starts_with("Obj_BombFlower")) || tr.t.size() < 2 || T < tr.begin || T > tr.t.back()) continue;
			auto it = std::upper_bound(tr.t.begin(), tr.t.end(), static_cast<float>(T));
			const std::size_t i = it == tr.t.begin() ? 0 : static_cast<std::size_t>(it - tr.t.begin()) - 1;
			const float* s = WrData(tr, i);
			if (!s || tr.count < 2) continue;
			const auto o = WrOrigin(tr, s);
			const auto at = [&](std::uint32_t j) {
				const float* m = s + 16 * std::min(j, tr.count - 1);
				return std::array<float, 3>{ m[12] + (std::isfinite(o[0]) ? o[0] : 0.0F), m[13] + (std::isfinite(o[1]) ? o[1] : 0.0F), m[14] + (std::isfinite(o[2]) ? o[2] : 0.0F) };
			};
			const auto tip = at(tr.count - 1), mid = at(1);
			const double end = tr.t.back();
			const float left = end > g_wrDuration - 0.3 ? -1.0F : static_cast<float>(end - T);
			out.push_back({ { tip[0], tip[2], tip[1] }, left, 2, { mid[0], mid[2], mid[1] } });
		}
		for (const auto& tr : g_wrTracks) {
			if (!(tr.name.starts_with("Obj_Bomb") && !tr.name.starts_with("Obj_BombFlower")) || tr.t.empty()) continue;
			const double end = tr.t.back();
			if (end > g_wrDuration - 0.3 || T < end || T > end + a_window) continue;
			std::array<float, 3> root{};
			if (!WrTrackRoot(tr, end, root)) continue;
			out.push_back({ { root[0], root[2], root[1] }, static_cast<float>(T - end), 0 });
		}
		// an enemy's death, when the take's own effects do not play (another game session or map visit: their recorded arguments
		// point at that session's memory): a puff of smoke where it died, so it does not just vanish
		for (const auto& tr : g_wrTracks) {
			if (deathPlays.contains(tr.skel) || tr.died < 0 || !tr.name.starts_with("Enemy_") || T < tr.died - 0.05 || T > tr.died + a_window) continue;
			std::array<float, 3> root{};
			if (!WrTrackRoot(tr, std::max(static_cast<double>(tr.begin), static_cast<double>(tr.died) - 0.05), root)) continue;
			out.push_back({ { root[0], root[2], root[1] }, static_cast<float>(std::max(0.0, T - tr.died)), 1 });
		}
		ReleaseSRWLockShared(&g_wrLock);
		return out;
	}

	std::vector<WorldReplayStandIn> WorldReplayStandIns(double a_ahead)
	{
		if (g_wrScanGen.load() < g_wrPlayScanFrom) return {};  // (not before a full scan of today's skeletons)
		// (time frozen: nothing is solved, so nothing tells a drawn skeleton from a pooled one: the stand-ins stay as they are)
		if (GetTickCount64() - g_wrLastSolveTick.load() > 1000) return {};
		if (g_wrBoundCount.load() < 0) return {};  // (no matches made yet: every recorded copy would count as missing, lab wr62)
		// per model: how many recorded copies are there now (or start within a_ahead: a stand-in takes about a second to
		// appear), against the live ones that are not our stand-ins. Asked again and again while the take plays, so a stand-in
		// is there only while its recorded character is (the user 2026-12-04: "bomb appears at the very beginning", "killed
		// enemies dont disappear", and the restarts each round of stand-ins caused)
		const double T = g_wrPlayT.load();
		std::map<std::string, WorldReplayStandIn> info;
		std::map<std::string, std::uint32_t>      counts;
		std::map<std::string, float>              firstAt;
		AcquireSRWLockShared(&g_wrLock);
		for (const auto& tr : g_wrTracks) {
			// (a skeleton seen for a moment at the edge of the view, a bird in one frame: no copy spawned for it. ESTIMATE: 0.25 s)
			// (a flock seen for a moment in the distance gave 13 Cucco stand-ins at once, the user's take 2026-12-04: at least 20 samples
			// over half a second, ESTIMATE. Loot is never animated: its place path counts instead)
			const bool loot = WrIsLoot(tr.name) && tr.pt.size() >= 3;
			if (tr.name.empty() || !WrDynamic(tr.name) || tr.name.starts_with("Player_") || (!loot && (tr.t.size() < 20 || tr.lastSeen - tr.t.front() < 0.5F))) continue;
			auto& in = info[tr.name];
			in.model = tr.name;
			// (a bomb: its actor pack Item_Bomb spawns a lit pickup that rolls away downhill; the model's own pack Obj_Bomb is a bomb that
			// stays where it is put, lab wr61)
			if (in.pack.empty()) in.pack = tr.actor.empty() || tr.name.starts_with("Obj_Bomb") ? tr.name : tr.actor;
			counts[tr.name] = tr.count;
			// (looping: the start of the take is ahead too, near its end)
			// (things thrown or dropped, a bomb, a rupee: spawned at their moment, at their recorded place; spawned ahead, a bomb lay on
			// the ground by Link before he pulled it, lab wr71)
			// (now that items are driven every frame a stand-in bomb waits 600 m down until its moment: spawned at the moment, it showed at
			// its spawn place for the half second before it was matched, lab wr83. Loot is not driven: still at its moment)
			const double ahead = loot ? 0.05 : a_ahead;
			const bool wrapAhead = g_wrLoop && T + ahead > g_wrDuration && T + ahead - g_wrDuration >= tr.begin - 0.05 && tr.begin < ahead;
			if ((T < tr.begin - ahead || T > tr.end + 0.3) && !wrapAhead) continue;
			++in.count;
			std::array<float, 3> root{};
			const double at = T > tr.end ? static_cast<double>(tr.begin) : std::clamp(T, static_cast<double>(tr.begin), static_cast<double>(tr.end));
			if ((!firstAt.contains(tr.name) || tr.begin < firstAt[tr.name]) && WrTrackRoot(tr, at, root))
				in.position = { root[0], root[2], root[1] }, firstAt[tr.name] = tr.begin;
		}
		ReleaseSRWLockShared(&g_wrLock);
		const auto ours = StandInActors();
		std::unordered_map<GuestAddress, GuestAddress> actorOf;
		{
			std::scoped_lock l(g_wrModelMutex);
			actorOf = g_wrActorAt;
		}
		// live copies: tracks there now that a live skeleton (not one of ours) draws. Counting every drawn skeleton of the model let the
		// count swing as the game's own copies came and went, and the stand-ins were removed and spawned again over and over (lab wr60)
		std::map<std::string, int> live;
		AcquireSRWLockShared(&g_wrLock);
		for (const auto& [skel, b] : g_wrBind) {
			if (b.track < 0 || static_cast<std::size_t>(b.track) >= g_wrTracks.size()) continue;
			const auto& tr = g_wrTracks[static_cast<std::size_t>(b.track)];
			if (!info.contains(tr.name) || T < tr.begin - a_ahead || T > tr.end + 0.3) continue;
			if (const auto a = actorOf.find(b.model); a != actorOf.end() && ours.contains(a->second)) continue;
			if (WrStandInOnly(tr.name) && (tr.skel != skel || WrNeverLive(tr.name))) continue;  // (a stand-in just removed, still in the world for a moment)
			++live[tr.name];
		}
		ReleaseSRWLockShared(&g_wrLock);
		std::vector<WorldReplayStandIn> out;
		for (auto& [name, in] : info) {
			in.present = in.count;
			in.count -= live[name];  // (0 or less: no stand-in of this model wanted now)
			out.push_back(std::move(in));
		}
		return out;
	}
	void WorldReplayRescan() { g_wrScanAt = 0, WrMaybeScan(0); }
	bool WorldReplayTrackPlace(const std::string& a_prefix, std::array<float, 3>& a_out)
	{
		const double T = g_wrPlayT.load();
		AcquireSRWLockShared(&g_wrLock);
		bool ok = false;
		std::size_t most = 0;  // (the track with the most poses there now: Link has empty copies, a menu Link and such)
		for (const auto& tr : g_wrTracks) {
			std::array<float, 3> at{};
			if (tr.name.starts_with(a_prefix) && T >= tr.begin && T <= tr.end && tr.t.size() >= most && WrTrackRoot(tr, T, at)) ok = true, most = tr.t.size(), a_out = at;
		}
		// (outside every copy's span, e.g. past the take's end or before his first pose: the copy with the most poses, held at its
		// nearest end. Before, focus on Link fell back to the live player there, who stands where the take was started; the user
		// 2026-12-07: "focus on link might be focusing on the live player character and not link in the video")
		if (!ok) {
			const WrTrack* best = nullptr;
			for (const auto& tr : g_wrTracks)
				if (tr.name.starts_with(a_prefix) && !tr.t.empty() && (!best || tr.t.size() > best->t.size())) best = &tr;
			std::array<float, 3> at{};
			if (best) {
				const double lo = std::max(static_cast<double>(best->begin), static_cast<double>(best->t.front()));
				const double hi = std::max(lo, std::min(static_cast<double>(best->end), static_cast<double>(best->t.back())));
				if (WrTrackRoot(*best, std::clamp(T, lo, hi), at)) ok = true, a_out = at;
			}
		}
		ReleaseSRWLockShared(&g_wrLock);
		return ok;
	}
	int WorldReplayNearestTrack(const std::array<float, 3>& a_game, float a_maxH, float a_below, float a_above, std::string& a_name)
	{
		const double T = g_wrPlayT.load();
		AcquireSRWLockShared(&g_wrLock);
		int best = -1;
		float bestD = a_maxH;
		for (std::size_t i = 0; i < g_wrTracks.size(); ++i) {
			const auto& tr = g_wrTracks[i];
			std::array<float, 3> at{};
			if (T < tr.begin - 0.05 || T > tr.end + 0.05 || !WrTrackRoot(tr, T, at)) continue;
			const float dy = a_game[1] - at[1];
			if (dy < -a_below || dy > a_above) continue;
			const float h = std::hypot(a_game[0] - at[0], a_game[2] - at[2]);
			if (h <= bestD) bestD = h, best = static_cast<int>(i), a_name = tr.name;
		}
		ReleaseSRWLockShared(&g_wrLock);
		return best;
	}
	bool WorldReplayTrackIndexPlace(int a_track, std::array<float, 3>& a_out)
	{
		const double T = g_wrPlayT.load();
		AcquireSRWLockShared(&g_wrLock);
		bool ok = false;
		if (a_track >= 0 && static_cast<std::size_t>(a_track) < g_wrTracks.size()) {
			const auto& tr = g_wrTracks[static_cast<std::size_t>(a_track)];
			ok = WrTrackRoot(tr, T, a_out);
			if (!ok && !tr.t.empty()) {  // (outside its span: held at its nearest end)
				const double lo = std::max(static_cast<double>(tr.begin), static_cast<double>(tr.t.front()));
				const double hi = std::max(lo, std::min(static_cast<double>(tr.end), static_cast<double>(tr.t.back())));
				ok = WrTrackRoot(tr, std::clamp(T, lo, hi), a_out);
			}
		}
		ReleaseSRWLockShared(&g_wrLock);
		return ok;
	}
	bool WorldActorPlace(std::uint64_t a_actor, std::array<float, 3>& a_out)
	{
		if (!g_base || !a_actor || Rd<GuestAddress>(a_actor) != 0x84b45e18) return false;
		const auto p = Rd<std::array<float, 3>>(a_actor + 796);
		if (!std::ranges::all_of(p, [](float v) { return std::isfinite(v) && std::abs(v) < 1e5F; })) return false;
		a_out = { p[0], p[2], p[1] };
		return true;
	}
	WorldReplayInfo WorldReplayStatus()
	{
		WorldReplayInfo i;
		i.state = g_wrState.load();
		i.time = i.state == 1 ? WrNow() - g_wrT0 : g_wrPlayT.load();
		i.duration = g_wrDuration;
		i.paused = g_wrPaused, i.speed = g_wrSpeed, i.loop = g_wrLoop;
		i.tracks = static_cast<int>(g_wrTracks.size());
		i.bound = std::max(0, g_wrBoundCount.load()), i.folded = std::max(0, g_wrFoldCount.load());
		i.bytes = i.state == 1 ? g_wrSize : g_wrViewSize;
		i.file = g_wrPath;
		i.loaded = g_wrView != nullptr;
		return i;
	}
	// once a present: the recording's file is written in big pieces; the replay clock moves and the matches are kept fresh
	void WorldReplayPresent()
	{
		{  // map loads (see g_wrMapGen)
			static ULONGLONG genAt = 0;
			static std::string genMap;
			if (const auto tick = GetTickCount64(); tick >= genAt) {
				genAt = tick + 250;
				if (auto map = WorldReplayCurrentMap(); map != genMap) {
					genMap = std::move(map);
					const int gen = ++g_wrMapGen;
					std::scoped_lock l(g_wrEmitMutex);
					if (g_wrEmitsGen >= 0 && g_wrEmitsGen != gen && !g_wrEmits.empty() && g_wrEmitsSame) WrEmitsToTranslated("a map load");
				}
			}
		}
		const int state = g_wrState.load(std::memory_order_relaxed);
		if (state == 1) {
			// (a load: everything after it is another map, drawn in this one as a white void, lab wr97; the take ends there)
			static ULONGLONG mapAt = 0;
			if (const auto tick = GetTickCount64(); tick >= mapAt) {
				mapAt = tick + 250;
				const auto map = WorldReplayCurrentMap();
				if (g_wrRecMap.empty()) g_wrRecMap = map;
				else if (!map.empty() && map != g_wrRecMap && !g_wrMapChanged.exchange(true)) log::Info("world replay: the map changed from '{}' to '{}' during the take", g_wrRecMap, map);
			}
			WrFlush(false);
			WrMaybeScan(3000);  // (the actors' pack names, for stand-ins, and the actors whose paths are kept)
			static ULONGLONG placeAt = 0;
			if (const auto tick = GetTickCount64(); tick >= placeAt) placeAt = tick + 50, WrSamplePlaces();
			if (const int fv = g_wrForceVis.load(); fv) {
				std::vector<std::pair<GuestAddress, GuestAddress>> list;
				{
					std::scoped_lock l(g_wrModelMutex);
					list.assign(g_wrActorAt.begin(), g_wrActorAt.end());
				}
				// 64: model +0x18 looks like a frame stamp that runs only while the model is seen (lab wr105 dumps: 9060 -> 9183 seen,
				// still once unseen): every character model gets the newest stamp of any model
				std::uint32_t stampMax = 0;
				if (fv & 64) for (const auto& [m, a] : list) if (Rd<GuestAddress>(m) == 0x84c28cc8) stampMax = std::max(stampMax, Rd<std::uint32_t>(m + 0x18));
				for (const auto& [m, a] : list) {
					if ((fv & 64) && stampMax && Rd<GuestAddress>(a) == 0x84b45e18 && Rd<GuestAddress>(m) == 0x84c28cc8 && Rd<std::uint32_t>(m + 0x18) + 1000 > stampMax && Rd<std::uint32_t>(m + 0x18) < stampMax)
						Wr<std::uint32_t>(m + 0x18, stampMax);
					// 128: the seen state byte at model +0x19 and actor +0x4b1 (lab wr150: 0x23 seen, 0x25 not seen; bit 1 seen, bit 2 not)
					if ((fv & 128) && Rd<GuestAddress>(a) == 0x84b45e18 && Rd<GuestAddress>(m) == 0x84c28cc8) {
						for (const GuestAddress at : { m + 0x19, a + 0x4b1 }) {
							const auto f = Rd<std::uint8_t>(at);
							if ((f & 0x04) && !(f & 0x02)) Wr<std::uint8_t>(at, static_cast<std::uint8_t>((f & ~0x04) | 0x02));
						}
					}
					if (Rd<GuestAddress>(a) != 0x84b45e18 || Rd<GuestAddress>(m) != 0x84c28cc8 || !(Rd<std::uint16_t>(m + 764) & 0x100)) continue;
					if ((fv & 1) && Rd<std::uint8_t>(a + 0x2c) == 5) Wr<std::uint8_t>(a + 0x2c, 4);
					if (fv & 2) { const auto f = Rd<std::uint8_t>(a + 0x31); if (f & 0x80) Wr<std::uint8_t>(a + 0x31, static_cast<std::uint8_t>(f & 0x7f)); }
					// 16 / 32: the actor bits that differ between seen and unseen NPCs (lab wr105: +0x4b0 bit 6 set when seen, +0x4b1 bit 2 set when not)
					if (fv & 16) { const auto f = Rd<std::uint8_t>(a + 0x4b0); if (!(f & 0x40)) Wr<std::uint8_t>(a + 0x4b0, static_cast<std::uint8_t>(f | 0x40)); }
					if (fv & 32) { const auto f = Rd<std::uint8_t>(a + 0x4b1); if (f & 0x04) Wr<std::uint8_t>(a + 0x4b1, static_cast<std::uint8_t>(f & ~0x04)); }
					// 4: the model unit's "solve every update" bit (unit = model - 0x2a0, the x0 guest f_802cf7f0 gets, lab wr102; byte +576 bit 0,
					// which f_802cf7f0 and its caller f_82c415e0 test beside each model's changed flag)
					if (fv & 4) {
						const GuestAddress unit = m - 0x2a0;
						const auto n = Rd<std::int32_t>(unit + 48);
						const auto list0 = n > 0 && n < 64 ? Rd<GuestAddress>(unit + 56) : 0;
						if (const auto e0 = list0 ? Rd<GuestAddress>(list0) : 0; e0 && Rd<GuestAddress>(e0) == m) {  // ([unit+56] = entries, [entry] = model, as f_802cf7f0 reads them)
						 const auto f = Rd<std::uint8_t>(unit + 576); if (!(f & 1)) Wr<std::uint8_t>(unit + 576, static_cast<std::uint8_t>(f | 1)); }
					}
				}
			}
			if (g_wrForceVis.load() & 8) {  // lab: do characters the game does not solve still get new local joints? (a checksum a second)
				static ULONGLONG at = 0;
				if (const auto tick = GetTickCount64(); tick >= at) {
					at = tick + 1000;
					std::vector<std::pair<GuestAddress, GuestAddress>> list;
					{
						std::scoped_lock l(g_wrModelMutex);
						list.assign(g_wrActorAt.begin(), g_wrActorAt.end());
					}
					std::string out;
					int n = 0;
					for (const auto& [m, a] : list) {
						if (n >= 6 || Rd<GuestAddress>(m) != 0x84c28cc8 || !ModelName(m).starts_with("Npc_Hylia")) continue;
						const auto skel = Rd<GuestAddress>(m + 248);
						const auto count = skel ? Rd<std::uint16_t>(skel + 0x48) : 0;
						const auto locals = skel ? Rd<GuestAddress>(skel + 24) : 0;
						if (!count || !locals) continue;
						std::uint64_t h = 1469598103934665603ULL;
						for (std::uint32_t j = 0; j < std::min<std::uint32_t>(count, 40); ++j)
							for (int k = 0; k < 12; ++k) h = (h ^ Rd<std::uint32_t>(locals + j * 96ULL + 32 + k * 4ULL)) * 1099511628211ULL;
						out += std::format(" a{:x}:{:08x}{}", a, static_cast<std::uint32_t>(h), WrSolvedLately(skel, GetTickCount64()) ? "s" : "-");
						++n;
					}
					log::Info("world replay: locals{}", out);
				}
			}
			if (g_wrFull) WorldReplayStopRecording();
			return;
		}
		if (state != 2) return;
		const double now = WrNow();
		const double dt = std::clamp(now - g_wrLastPresent, 0.0, 0.25);
		g_wrLastPresent = now;
		double T = g_wrPlayT.load();
		if (!g_wrPaused && g_wrBoundCount.load() >= 0 && g_wrScanGen.load() >= g_wrPlayScanFrom) {  // (held at the start until matched)
			T += dt * g_wrSpeed;
			if (T > g_wrDuration) {
				if (g_wrLoop && g_wrDuration > 0.1F) T = std::fmod(T, static_cast<double>(g_wrDuration));
				else T = g_wrDuration, g_wrPaused = true;
			}
			g_wrPlayT = T;
		}
		WrMaybeScan(1500);
		const auto tick = GetTickCount64();
		if (tick >= g_wrBindAt) {
			g_wrBindAt = tick + 400;
			WrBindUpdate();
		}
		WrNaviGlowTick();
		WrDriveItems(2);  // (and once a present: a stand-in sword's own update moved it off the hand after the game-thread writes, lab wr82)
		if (g_wrWatchLeft.load() > 0) {
			--g_wrWatchLeft;
			AcquireSRWLockShared(&g_wrLock);
			int best = -1;
			for (std::size_t i = 0; i < g_wrTracks.size(); ++i) {
				const auto& tr = g_wrTracks[i];
				if (tr.name.starts_with(g_wrWatch) && T >= tr.begin && T <= tr.end && (best < 0 || tr.t.size() > g_wrTracks[static_cast<std::size_t>(best)].t.size())) best = static_cast<int>(i);
			}
			std::string line = std::format("watch T {:.3f} track {}", T, best);
			if (best >= 0) {
				std::array<float, 3> want{};
				WrTrackRoot(g_wrTracks[static_cast<std::size_t>(best)], T, want);
				line += std::format(" want {:.2f} {:.2f} {:.2f}", want[0], want[1], want[2]);
				for (const auto& [skel, b] : g_wrBind) {
					if (b.track != best || !b.model) continue;
					const auto world = Rd<GuestAddress>(skel + 32);
					std::array<float, 3> root{}, sph{};
					if (world) SafeCopy(root.data(), g_base + world + 48, 12);
					SafeCopy(sph.data(), g_base + b.model + 0x68, 12);
					const auto off = Rd<std::array<float, 3>>(b.model + 0x2D0);
					std::array<float, 4> ap{};
					const bool hasAp = b.actor && WrActorPlace(b.actor, ap);
					line += std::format(" | skel 0x{:x} '{}' flags 0x{:x} root+org {:.2f} {:.2f} {:.2f} sphere {:.2f} {:.2f} {:.2f} r {:.2f} actor {} {:.2f} {:.2f} {:.2f} solved {}", skel, ModelName(b.model), Rd<std::uint16_t>(b.model + 764),
						root[0] + off[0], root[1] + off[1], root[2] + off[2], sph[0], sph[1], sph[2], Rd<float>(b.model + 0x74), hasAp, ap[0], ap[1], ap[2], WrSolvedLately(skel, tick));
				}
			}
			ReleaseSRWLockShared(&g_wrLock);
			log::Info("world replay: {}", line);
		}
	}
	int InputMovie(int a_what, const std::string& a_file, std::string* a_status)
	{
		if (!g_longshot) return -100;
		const HMODULE exe = GetModuleHandleW(nullptr);
		const char*   names[] = { "hos_input_record_start", "hos_input_record_stop", "hos_input_play_start", "hos_input_play_stop", "hos_input_movie_status" };
		if (a_what < 0 || a_what > 4) return -100;
		auto* fn = ModuleSymbol(exe, names[a_what], false);
		if (!fn) return -101;
		const char* file = a_file.empty() ? nullptr : a_file.c_str();
		switch (a_what) {
		case 0: return reinterpret_cast<int (*)(const char*, int)>(fn)(file, 0);
		case 1: reinterpret_cast<void (*)()>(fn)(); return 0;
		case 2: return reinterpret_cast<int (*)(const char*, int, float)>(fn)(file, 0, 0.0F);
		case 3: reinterpret_cast<void (*)()>(fn)(); return 0;
		default: {
			alignas(16) static std::uint8_t st[0x400];
			std::memset(st, 0, sizeof st);
			reinterpret_cast<void (*)(void*)>(fn)(st);
			std::int32_t v[12];
			std::memcpy(v, st, sizeof v);
			st[0x30 + 0x1ff] = 0, st[0x230 + 0x7f] = 0;
			if (a_status) {
				*a_status = std::format("state {} | {} {} {} {} | {} {} {} {} | {} {} f {:.3f} | file '{}' | '{}'", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10],
					*reinterpret_cast<float*>(st + 0x2c), reinterpret_cast<const char*>(st + 0x30), reinterpret_cast<const char*>(st + 0x230));
			}
			return v[0];
		}
		}
	}

	// tests: "step <seconds>" the frozen time step, "ramp <factor>" its growth a frame after a freeze
	void Command(const std::string& a)
	{
		const auto sp = a.find(' ');
		const std::string c = a.substr(0, sp);
		const float v = sp == std::string::npos ? 0.0F : static_cast<float>(std::atof(a.c_str() + sp + 1));
		if (c == "wr") {  // hk wr rec <file> | stop | open <file> | play | off | pause 0|1 | speed x | seek s | loop 0|1 | fold 0|1 | model 0|1 | stat | list
			std::istringstream in(sp == std::string::npos ? std::string() : a.substr(sp + 1));
			std::string w, rest;
			in >> w;
			std::getline(in >> std::ws, rest);
			const float x = static_cast<float>(std::atof(rest.c_str()));
			if (w == "rec") log::Info("world replay: record -> {}", WorldReplayRecord(rest));
			else if (w == "stop") WorldReplayStopRecording();
			else if (w == "open") WorldReplayOpen(rest);
			else if (w == "dumpm") {  // lab: hk wr dumpm <prefix> <tag>: raw model / skeleton / actor bytes of those models, to wrdump\<tag>_<model>_<solved>.bin
				std::istringstream di(rest);
				std::string pre, tag;
				di >> pre >> tag;
				std::vector<std::pair<GuestAddress, GuestAddress>> list;
				std::unordered_map<GuestAddress, GuestAddress> actorOf;
				{
					std::scoped_lock l(g_wrModelMutex);
					for (const auto& [skel, m] : g_wrModelOf) list.push_back({ m, skel });
					for (const auto& [m, a] : g_wrActorAt) actorOf[m] = a;
				}
				const auto dir = PoseBankPath().parent_path() / L"wrdump";
				std::filesystem::create_directories(dir);
				int n = 0;
				for (const auto& [m, skel] : list) {
					if (!ModelName(m).starts_with(pre)) continue;
					std::vector<std::uint8_t> buf(0x1000 + 0x200 + 0x1000, 0);
					SafeCopy(buf.data(), g_base + m - 0x400, 0x1000);
					SafeCopy(buf.data() + 0x1000, g_base + skel, 0x200);
					if (const auto it = actorOf.find(m); it != actorOf.end()) SafeCopy(buf.data() + 0x1200, g_base + it->second, 0x1000);
					const auto f = dir / std::format(L"{}_{:x}_{}.bin", std::wstring(tag.begin(), tag.end()), m, WrSolvedLately(skel, GetTickCount64()) ? 1 : 0);
					if (FILE* fp = _wfopen(f.c_str(), L"wb")) { fwrite(buf.data(), 1, buf.size(), fp); fclose(fp); ++n; }
				}
				log::Info("world replay: dumped {} models named {}* as '{}'", n, pre, tag);
			}
			else if (w == "models") {  // test: hk wr models <name prefix>: the scanned models with that name, their skeleton and whether the game solves it
				std::vector<std::pair<GuestAddress, GuestAddress>> list;
				{
					std::scoped_lock l(g_wrModelMutex);
					for (const auto& [skel, m] : g_wrModelOf) list.push_back({ m, skel });
				}
				int n = 0;
				for (const auto& [m, skel] : list) {
					const auto name = ModelName(m);
					if (!name.starts_with(rest) || ++n > 40) continue;
					const auto world = Rd<GuestAddress>(skel + 32);
					const auto root = world ? Rd<std::array<float, 3>>(world + 48) : std::array<float, 3>{};
					const auto off = Rd<std::array<float, 3>>(m + 720);
					const auto mt = Rd<std::array<float, 3>>(m + 0x68);
					const auto local = Rd<GuestAddress>(skel + 24);
					const auto lt = local ? Rd<std::array<float, 3>>(local + 32 + 48) : std::array<float, 3>{};
					if (rest.starts_with("Obj_")) {  // (the model's floats +0x30..+0xB0, to read its layout)
						const auto f = Rd<std::array<float, 32>>(m + 0x30);
						std::string t;
						for (int k = 0; k < 32; ++k) t += std::format(" {:x}:{:.3f}", 0x30 + k * 4, f[k]);
						log::Info("world replay: model 0x{:x} floats{}", m, t);
					}
					log::Info("world replay: model 0x{:x} '{}' skeleton 0x{:x} joints {} flags 0x{:x} root {:.3f} {:.3f} {:.3f} (+origin {:.1f} {:.1f} {:.1f}) model {:.3f} {:.3f} {:.3f} local0 {:.3f} {:.3f} {:.3f} solved lately {}", m, name, skel,
						Rd<std::uint16_t>(skel + 0x48), Rd<std::uint16_t>(m + 764), root[0], root[1], root[2], off[0], off[1], off[2], mt[0], mt[1], mt[2], lt[0], lt[1], lt[2], WrSolvedLately(skel, GetTickCount64()));
				}
				log::Info("world replay: {} models named {}*", n, rest);
			}
			else if (w == "play") WorldReplayPlay(true);
			else if (w == "off") WorldReplayPlay(false);
			else if (w == "pause") WorldReplayPause(x != 0);
			else if (w == "speed") WorldReplaySpeed(x);
			else if (w == "seek") WorldReplaySeek(x);
			else if (w == "loop") WorldReplayLoop(x != 0);
			else if (w == "fold") g_wrFoldUnbound = x != 0;
			else if (w == "glowlog") g_wrGlowLog = static_cast<int>(x);
			else if (w == "glowat") { float px = 0, y = 0, z = 0; in >> px >> y >> z; g_wrGlowPt = { px, y, z }; }
			else if (w == "binditems") g_wrBindItems = x != 0;
			else if (w == "itemmodel") g_wrItemModel = x != 0;
			else if (w == "sphere") g_wrSphere = x != 0;
			else if (w == "moveactors") g_wrMoveActors = x != 0;
			else if (w == "forcevis") g_wrForceVis = static_cast<int>(x);
			else if (w == "watch") { std::istringstream wi(rest); int n = 300; wi >> g_wrWatch >> n; g_wrWatchLeft = n; }
			else if (w == "drivejoints") g_wrDriveJoints = x != 0;
			else if (w == "loops") g_wrLoops = x != 0, log::Info("world replay: off-camera loops {} ({} drawn so far)", x != 0, g_wrLoopWrites.load());
			else if (w == "drive") g_wrDriveItems = x != 0, log::Info("world replay: items driven every frame {} ({} writes so far)", x != 0, g_wrItemDrives.load());
			else if (w == "effects") g_wrEffects = x != 0;
			else if (w == "effstat") { std::scoped_lock l(g_wrEmitMutex); log::Info("world replay: effects {} loaded, next {}, last t {:.2f}, fired {}, update calls {}, emit hook {}", g_wrEmits.size(), g_wrEmitNext, g_wrEmitLastT, g_wrEmitFired.load(), g_wrEmitCalls.load(), static_cast<void*>(g_xEmit)); }
			else if (w == "efflog") { int n = 40; std::istringstream(rest) >> n; g_effLog = n; }
			else if (w == "solvechain") { int n = 20; std::istringstream(rest) >> n; g_solveChain = n; }
			else if (w == "probe") { std::istringstream pi(rest); std::string f, flt; int n = 20; pi >> f >> n >> flt; WrProbeStart(f, n, flt); }
			else if (w == "probestat") for (auto& P : g_wrProbe) if (!P.name.empty()) log::Info("probe {}: {} calls", P.name, P.calls.load());
			else if (w == "bindstat") { std::size_t n = 0; { std::scoped_lock l(g_wrModelMutex); n = g_wrBindModel.size(); } log::Info("world replay: bind calc calls {}, on known held items {}, binds known {}", g_bindCalls.load(), g_bindHits.load(), n); }
			else if (w == "model") g_wrWriteModel = x != 0;
			else if (w == "probe") {  // hk wr probe <track>: its root, model matrix place and floating origin over time
				AcquireSRWLockShared(&g_wrLock);
				const auto i = static_cast<std::size_t>(x);
				if (i < g_wrTracks.size()) {
					const auto& tr = g_wrTracks[i];
					for (float t = 0; t <= tr.lastSeen; t += 0.5F) {
						auto ti = std::upper_bound(tr.t.begin(), tr.t.end(), t);
						const std::size_t k = ti == tr.t.begin() ? 0 : static_cast<std::size_t>(ti - tr.t.begin()) - 1;
						const float* s = k < tr.t.size() ? WrData(tr, k) : nullptr;
						if (!s) continue;
						const float* m = s + tr.count * 16ULL;
						log::Info("world replay: probe '{}' t {:.1f}: root {:.2f} {:.2f} {:.2f} | model {:.2f} {:.2f} {:.2f} | origin {:.2f} {:.2f} {:.2f}", tr.name, t, s[12], s[13], s[14],
							m[10], m[11], m[12], m[13], m[14], m[15]);
					}
				}
				ReleaseSRWLockShared(&g_wrLock);
				for (const auto& [skel, b] : g_wrBind)
					if (b.track == static_cast<int>(x) && b.model) {
						const auto world = Rd<GuestAddress>(skel + 32);
						const auto r = Rd<std::array<float, 3>>(world + 48);
						const auto mm = Rd<std::array<float, 13>>(b.model + 0x40);
						const auto o = Rd<std::array<float, 3>>(b.model + 0x2D0);
						log::Info("world replay: probe live now: root {:.2f} {:.2f} {:.2f} | model {:.2f} {:.2f} {:.2f} | origin {:.2f} {:.2f} {:.2f}", r[0], r[1], r[2], mm[10], mm[11], mm[12], o[0], o[1], o[2]);
					}
			}
			else if (w == "list") {
				AcquireSRWLockShared(&g_wrLock);
				for (std::size_t i = 0; i < g_wrTracks.size(); ++i) {
					const auto& tr = g_wrTracks[i];
					const auto bound = std::ranges::find_if(g_wrBind, [&](const auto& kv) { return kv.second.track == static_cast<int>(i); });
					log::Info("world replay: track {} '{}' joints {} skeleton {:#x} samples {} from {:.2f} to {:.2f} s, drawn by {:#x}", i, tr.name, tr.count, tr.skel, tr.t.size(),
						tr.t.empty() ? 0.0F : tr.t.front(), tr.lastSeen, bound == g_wrBind.end() ? 0 : bound->first);
				}
				ReleaseSRWLockShared(&g_wrLock);
			}
			const auto st = WorldReplayStatus();
			log::Info("world replay: {}: state {}, {:.2f} of {:.2f} s, {} tracks, {} drawn, {} folded, {:.1f} MB; solves {}, writes {} ({} on a path), folds {}", w, st.state, st.time, st.duration, st.tracks,
				st.bound, st.folded, static_cast<double>(st.bytes) / 1048576.0, g_wrSolves.load(), g_wrWrites.load(), g_wrPathWrites.load(), g_wrFolds.load());
			return;
		}
		if (c == "wholesteps") {  // hk wholesteps <0|1|-1>: the game's real-time step row (0 = whole steps, 1 = wall clock; -1 reads)
			const int was = WholeSteps(static_cast<int>(v));
			log::Info("Longshot: real-time step row was {}, now {}", was, WholeSteps(-1));
			return;
		}
		if (c == "opt") {  // hk opt <id> [value]: the game's own option, read (and set) through rx_option_set and its getter
			int id = 0, val = 0;
			const int n = sp == std::string::npos ? 0 : std::sscanf(a.c_str() + sp + 1, "%d %d", &id, &val);
			auto* set = ModuleSymbol(GetModuleHandleW(nullptr), "rx_option_set", false);
			if (!set || n < 1) { log::Info("Longshot: option functions not found"); return; }
			auto* get = reinterpret_cast<int (*)(int, int)>(set - 0x50);  // (the getter sits right before it in v3.2.0; checked by its first bytes)
			const bool getOk = set[-0x50] == 0x56 && set[-0x4f] == 0x57 && set[-0x4e] == 0x48;
			const int  was = getOk ? get(id, -12345) : -1;
			if (n >= 2) reinterpret_cast<void (*)(int, int)>(set)(id, val);
			log::Info("Longshot: option {} was {}{}", id, was, n >= 2 ? std::format(", set to {}, reads {}", val, getOk ? get(id, -12345) : -1) : std::string());
			return;
		}
		if (c == "inrec" || c == "inplay" || c == "instat") {  // hk inrec <file>|stop, hk inplay <file>|stop, hk instat (Longshot's input recording)
			const std::string arg = sp == std::string::npos ? std::string() : a.substr(sp + 1);
			std::string       st;
			if (c == "instat") {
				const int r = InputMovie(4, {}, &st);
				log::Info("Longshot input movie: {} ({})", st, r);
			} else {
				const bool stop = arg == "stop";
				const int  r = InputMovie((c == "inrec" ? 0 : 2) + (stop ? 1 : 0), stop ? std::string() : arg, nullptr);
				InputMovie(4, {}, &st);
				log::Info("Longshot input movie: {} {} -> {}; now {}", c, arg, r, st);
			}
			return;
		}
		if (c == "spotstat") {
			log::Info("spotstat: player updates {}, as Link {}, reached the lights {}, spots acquired {}; requested {}, owned pool {:x}", g_spotDiag[0].exchange(0),
				g_spotDiag[1].exchange(0), g_spotDiag[2].exchange(0), g_spotDiag[3].exchange(0), g_requestedSpotCount, g_ownedPool);
			return;
		}
		if (c == "life") {  // hk life: Link's life value (movement object +7184 -> +8), test
			const auto actor = g_lifeActor.load();
			const auto components = actor ? Rd<GuestAddress>(actor + 624) : 0;
			const auto movement = components ? Rd<GuestAddress>(components + 800) : 0;
			const auto p = movement > 0x1d50 ? Rd<GuestAddress>(movement - 0x1d50 + 7184) : 0;
			log::Info("hookshot: Link actor 0x{:x} life {}", actor, p ? Rd<std::uint32_t>(p + 8) : 0xffffffffu);
			return;
		}
		if (c == "god") {  // hk god 0|1: godmode off / on while the camera is up (test; the camera turns it on again when opened)
			SetGodMode(v > 0.5);
			log::Info("hookshot: godmode {}", v > 0.5 ? "on" : "off");
			return;
		}
		if (c == "setting") {  // hk setting <name> [value]: Longshot 4.0's game_setting_get / game_setting_set (test)
			const std::string arg = sp == std::string::npos ? std::string() : a.substr(sp + 1);
			const auto sp2 = arg.find(' ');
			const std::string name = arg.substr(0, sp2);
			using SettingGet = int (*)(const char*);
			using SettingSet = void (*)(const char*, int);
			auto* get = reinterpret_cast<SettingGet>(ModuleSymbol(GetModuleHandleW(nullptr), "game_setting_get", false));
			auto* set = reinterpret_cast<SettingSet>(ModuleSymbol(GetModuleHandleW(nullptr), "game_setting_set", false));
			if (!get || !set || name.empty()) { log::Info("Longshot 4: game_setting_* not found or no name"); return; }
			const int was = get(name.c_str());
			if (sp2 != std::string::npos) set(name.c_str(), std::atoi(arg.c_str() + sp2 + 1));
			log::Info("Longshot 4: setting '{}' was {}, reads {}", name, was, get(name.c_str()));
			return;
		}
		if (c == "clock") {
			double seconds = 0;
			if (ClockSeconds(seconds)) log::Info("Longshot: clock {:.0f} seconds, freeze {}", seconds, g_frozen.load());
			return;
		}
		if (c == "dayhour") {  // hk dayhour <hour>: the game's own set-hour action (the DAY TIME slider's path)
			const bool ok = RequestDayHour(std::clamp(static_cast<int>(v), 0, 23));
			log::Info("Longshot: day hour {:.0f} {}", v, ok ? "requested" : "not available");
			return;
		}
		if (c == "daytime") {  // hk daytime <hour 0..23>: ask the game for that hour (test runs; the Day Time slider's request)
			const bool ok = RequestDayTime(std::clamp(static_cast<int>(v), 0, 23), 0);
			log::Info("Longshot: day time {:.0f}:00 {}", v, ok ? "requested" : "not available");
			return;
		}
		if (c == "step" && v > 0) g_frozenStep = v;
		if (c == "step0") g_frozenStep = 0.0F;  // test: exactly no time
		if (c == "ramp" && v > 1) g_rampRate = v;
		if (c == "tiley") g_tileSignY = v < 0 ? -1.0F : 1.0F;
		if (c == "tile") {  // hk tile <n><ix><iy> as one number, e.g. 201 = 2x2 tile (0, 1)
			const int k = static_cast<int>(v);
			SetTile(k / 100, (k / 10) % 10, k % 10);
		}
		if (c == "drift") g_stepDrift = v;
		if (c == "weather") {  // hk weather <name>|off: forces the game's weather (lab test)
			auto w = sp == std::string::npos ? std::string{} : a.substr(sp + 1);
			if (w == "off") w.clear();
			SetGameWeather(w);
			log::Info("hookshot: weather override '{}' (the game asked for '{}')", w, GameWeather());
			return;
		}
		if (c == "watch") {  // hk watch <guest address in hex>: records the code that touches it; hk watch 0 logs and stops
			const auto wa = std::strtoull(a.c_str() + (sp == std::string::npos ? a.size() : sp + 1), nullptr, 16);
			if (!wa) {
				for (int i = 0; i < g_watchN.load(); ++i) log::Info("hookshot: watch: touched from hookshot.exe+{:#x}", g_watchRip[i]);
				g_watch = 0;
			} else g_watchN = 0, g_watch = wa;
			log::Info("hookshot: watch {:#x}", wa);
		}
		if (c == "navidrop") g_naviDrop = v, log::Info("hookshot: Navi is put {} m down while hidden (her actor 0x{:x})", v, g_naviActor);  // hk navidrop <m>
		if (c == "farblur") g_farBlurOff = v < 0.5F, log::Info("hookshot: the game's distance blur {}", v < 0.5F ? "off" : "left alone");  // hk farblur 0|1
		if (c == "facechin") g_faceChin = std::clamp(v, 0.0F, 1.0F), log::Info("hookshot: chin follows Mouth Open x{:.2f}", g_faceChin.load());
		if (c == "player") log::Info("hookshot: live player actor 0x{:x}", g_livePlayerActor.load());
		if (c == "scene")
			for (const auto& s : g_sceneRequests)
				if (s.applied.id) log::Info("hookshot: scene id {} {} actor 0x{:x}", s.applied.id, SceneAssets()[s.applied.asset].pack, s.actorSeen);
		if (c == "faceslider") g_faceSliderScale = std::clamp(v, 0.1F, 4.0F), log::Info("hookshot: face sliders' full range x{:.2f}", g_faceSliderScale.load());
		if (c == "linkjoy")g_linkJoyGain = std::clamp(v, 0.5F, 2.5F), log::Info("hookshot: Link's Happy at 100 % = x{:.2f} of his own face (applies at the next face edit)", g_linkJoyGain.load());
		if (c == "linkwin") {  // hk linkwin <1..6> <from ms> <to ms> (0 0 = default 600..1800); hk linkwin log 0|1
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			std::string first; in >> first;
			if (first == "log") { int on = 0; in >> on; g_linkWinLog = on != 0; }
			else if (const int which = std::atoi(first.c_str()); which >= 1 && which <= kCommonFaceCount) {
				int from = 0, to = 0; in >> from >> to;
				g_linkWinFrom[static_cast<std::size_t>(which - 1)] = from, g_linkWinTo[static_cast<std::size_t>(which - 1)] = to;
				log::Info("hookshot: Link's expression {} is taken from {} to {} ms", which, from ? from : 600, to ? to : 1800);
			}
		}
		if (c == "linkface") {  // hk linkface <1..6> <command>; hk linkface <1..6> (back to the table)
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			int which = 0; std::string name; in >> which >> name;
			if (which >= 1 && which <= kCommonFaceCount) { std::scoped_lock lock(g_linkFaceLock); g_linkFaceTest[which - 1] = name; }
			log::Info("hookshot: Link's expression {} uses '{}'", which, FaceCommandFor("Player_", std::clamp(which, 1, kCommonFaceCount) - 1));
		}
		if (c == "facecmd") {  // hk facecmd <command> [frame]; hk facecmd off
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			std::string name; float frame = 0; in >> name >> frame;
			{ std::scoped_lock lock(g_testFaceLock); g_testFace = name == "off" ? "" : name; g_testFaceFrame = frame; }
			if (name.empty() || name == "off") g_testFaceTag = 0; else g_testFaceTag = (g_testFaceTag.load() & 0xffff) + 1;
			log::Info("hookshot: test face command '{}' at frame {}", name, frame);
		}
		if (c == "armbind") g_armBind = v != 0, log::Info("hookshot: arms from the bind pose {}", g_armBind.load());
		if (c == "fingers") g_fingerMode = static_cast<int>(std::clamp(v, 0.0F, 2.0F)), log::Info("hookshot: finger mode {}", g_fingerMode.load());
		if (c == "skirtlegs") g_skirtLegs = v >= 0.5F, log::Info("hookshot: skirt legs kept {}", g_skirtLegs.load());
		if (c == "posewatch") g_poseWatch = v >= 0.5F, log::Info("hookshot: pose watch {}", g_poseWatch.load());
		if (c == "nowin") g_noWindowsEarly = v >= 0.5F, log::Info("hookshot: frozen update windows {}", v >= 0.5F ? "off (test)" : "on");
		if (c == "psnap") g_playerSnapCalls = static_cast<int>(std::clamp(v, 8.0F, 2000.0F)), log::Info("hookshot: player snapshot after {} updates", g_playerSnapCalls.load());
		if (c == "pspawn") g_playerSpawnMs = static_cast<ULONGLONG>(std::clamp(v, 0.0F, 20000.0F)), log::Info("hookshot: {} ms of updates after Link is added", g_playerSpawnMs.load());
		if (c == "shopfloor") g_shopFloor = static_cast<int>(v), log::Info("hookshot: shop floor mode {}", g_shopFloor.load());
		if (c == "naboorustand") g_nabooruStand = v, log::Info("hookshot: Nabooru's Relaxed Stand arms forward {} degrees", v);
		if (c == "naboorustandy") g_nabooruStandY = v, log::Info("hookshot: Nabooru's Relaxed Stand arms lift {} degrees", v);
		if (c == "nabooruelbow") g_nabooruStandElbow = v, log::Info("hookshot: Nabooru's Relaxed Stand elbow unfold {} degrees", v);
		if (c == "lookhead") g_lookHeadIdle = static_cast<int>(v), log::Info("hookshot: look at camera idle head yaw {}", g_lookHeadIdle.load() ? "on" : "off");
		if (c == "foreignlegs") g_foreignLegs = static_cast<int>(v), log::Info("hookshot: borrowed poses lay the legs {}", v);
		if (c == "nabooruarms") g_nabooruArms = v, log::Info("hookshot: Nabooru's arms raised {} degrees in borrowed poses", v);
		if (c == "shopfloory") g_shopFloorY = v, log::Info("hookshot: shop floor at model y {}", v);
		if (c == "shopstand") g_shopStand = v != 0, log::Info("hookshot: shopkeepers stand {}", g_shopStand.load());
		if (c == "nativebits") {
			int set = 0, clear = 0;
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			in >> set >> clear;
			g_nativeOr = set & 0xfe, g_nativeClear = clear & 0xfe;
			log::Info("hookshot: native spot flags +306: set 0x{:02x}, clear 0x{:02x}", g_nativeOr.load(), g_nativeClear.load());
		}
		if (c == "nativepoke") {
			std::string rest; float val = 0;
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			in >> rest;
			if (rest == "clear") { for (auto& o : g_nativePokeOff) o = 0; log::Info("hookshot: native pokes cleared"); }
			else {
				const int off = std::atoi(rest.c_str()); in >> val;
				std::size_t k = 0;
				while (k < g_nativePokeOff.size() && g_nativePokeOff[k].load() != off && g_nativePokeOff[k].load() != 0) ++k;
				if (k < g_nativePokeOff.size()) g_nativePokeOff[k] = off, g_nativePokeVal[k] = val, log::Info("hookshot: native spot +{} forced to {}", off, val);
			}
		}
		if (c == "nativebyte") {
			std::string rest; int val = 0;
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			in >> rest;
			if (rest == "clear") { for (auto& o : g_nativeByteOff) o = 0; log::Info("hookshot: native byte pokes cleared"); }
			else {
				const int off = std::atoi(rest.c_str()); in >> val;
				std::size_t k = 0;
				while (k < g_nativeByteOff.size() && g_nativeByteOff[k].load() != off && g_nativeByteOff[k].load() != 0) ++k;
				if (k < g_nativeByteOff.size()) g_nativeByteOff[k] = off, g_nativeByteVal[k] = val & 255, log::Info("hookshot: native spot byte +{} forced to 0x{:02x}", off, val & 255);
			}
		}
		// hk actorfind <slot>: every float triple (x, y, z) near the scene actor's position in the actor, its components and its
		// models (test runs: which copy does the game draw an object from). hk actorpoke <guest address hex> <dx>: adds dx to a float.
		if (c == "actorfind") {
			const int k = static_cast<int>(v);
			const GuestAddress actor = k >= 0 && k < static_cast<int>(g_sceneRequests.size()) ? g_sceneRequests[static_cast<std::size_t>(k)].actorSeen : 0;
			if (!actor) log::Info("hookshot: actorfind: slot {} has no actor", k);
			else {
				const auto pos = Rd<std::array<float, 3>>(actor + 796);
				std::vector<std::pair<std::string, GuestAddress>> areas{ { "actor", actor } };
				const auto comps = Rd<GuestAddress>(actor + 624);
				if (comps) {
					areas.push_back({ "comps", comps });
					for (GuestAddress o = 0; o < 128; o += 8)
						if (const auto cp = Rd<GuestAddress>(comps + o); cp > 0x1000000000ULL && cp < kGuestSize) areas.push_back({ std::format("comp+{}", o), cp });
					const auto modelComp = Rd<GuestAddress>(comps + 8);
					const auto models = modelComp ? Rd<GuestAddress>(modelComp + 24) : 0;
					const auto list = models ? Rd<GuestAddress>(models + 40) : 0;
					const auto count = models ? Rd<std::uint32_t>(models + 32) : 0;
					log::Info("hookshot: actorfind: models {} count {}", models, count);
					for (std::uint32_t mi = 0; list && mi < std::min<std::uint32_t>(count, 16); ++mi) {
						const auto w = Rd<GuestAddress>(list + mi * 8ULL);
						const auto m = w ? Rd<GuestAddress>(w) : 0;
						if (!m) continue;
						areas.push_back({ std::format("model{}", mi), m });
						if (const auto sk = Rd<GuestAddress>(m + 248)) {
							areas.push_back({ std::format("model{} skel", mi), sk });
							if (const auto wm = Rd<GuestAddress>(sk + 32)) areas.push_back({ std::format("model{} world", mi), wm });
						}
					}
				}
				log::Info("hookshot: actorfind: slot {} actor 0x{:x} at {:.3f} {:.3f} {:.3f}", k, actor, pos[0], pos[1], pos[2]);
				for (const auto& [name, base] : areas) {
					std::string hits;
					for (GuestAddress o = 0; o + 12 <= 0x1200; o += 4) {
						const auto f = Rd<std::array<float, 3>>(base + o);
						if (std::abs(f[0] - pos[0]) < 0.05F && std::abs(f[2] - pos[2]) < 0.05F) hits += std::format(" +{} (0x{:x}) y {:.3f};", o, base + o, f[1]);
						const auto g = Rd<std::array<float, 4>>(base + o);  // column-major matrix translation: x at +0, z at +8 with y between
						(void)g;
					}
					log::Info("hookshot: actorfind: {} 0x{:x}:{}", name, base, hits.empty() ? " none" : hits);
				}
			}
		}
		if (c == "actorpoke") {
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			std::string addr; float dx = 0, expect = 0; in >> addr >> dx >> expect;
			const GuestAddress at = std::strtoull(addr.c_str(), nullptr, 16);
			if (at > 0x1000000000ULL && at < kGuestSize && std::abs(Rd<float>(at) - expect) > 0.1F) log::Info("hookshot: actorpoke 0x{:x}: holds {}, not {}: left alone", at, Rd<float>(at), expect);
			else if (at > 0x1000000000ULL && at < kGuestSize) { const float was = Rd<float>(at); Wr(at, was + dx); log::Info("hookshot: actorpoke 0x{:x}: {} -> {}", at, was, was + dx); }
		}
		if (c == "nativedump") {
			for (const auto& o : g_ownedSpots) {
				if (!o.address) continue;
				std::string s;
				for (GuestAddress off = 0; off < 392; off += 4) {
					const auto u = Rd<std::uint32_t>(o.address + off); float f; std::memcpy(&f, &u, 4);
					s += std::format(" {}:{:08x}/{:.4g}", off, u, f);
				}
				log::Info("hookshot: native spot at 0x{:x}:{}", o.address, s);
			}
		}
		if (c == "pointprobe") {  // pointprobe <x> <y> <z> <intensity> <range> <r> <g> <b> (game axes, Y up) | return | dump
			std::istringstream in(a.substr(sp == std::string::npos ? a.size() : sp + 1));
			std::string first; in >> first;
			if (first == "return") g_pointProbe = 2;
			else if (first == "dump") { if (const auto p = g_pointSlot.load()) DumpGuest("point probe", p); }
			else if (first == "poke") { int off = 0; float val = 0; in >> off >> val; if (const auto p = g_pointSlot.load(); p && off > 0 && off < 392) Wr(p + static_cast<GuestAddress>(off), val), log::Info("hookshot: point +{} = {}", off, val); }
			else {
				g_pointArgs[0] = std::strtof(first.c_str(), nullptr);
				for (int k = 1; k < 8; ++k) in >> g_pointArgs[static_cast<std::size_t>(k)];
				g_pointProbe = 1;
				log::Info("hookshot: point probe asked at ({}, {}, {}) intensity {} range {}", g_pointArgs[0], g_pointArgs[1], g_pointArgs[2], g_pointArgs[3], g_pointArgs[4]);
			}
		}
		if (c == "nativegain") g_nativeGain = static_cast<float>(v), log::Info("hookshot: native spot intensity x{}", v);
		if (c == "nativesrc") g_nativeSrc = static_cast<float>(v), log::Info("hookshot: native spot source radius {} m", v);
		if (c == "nativerange") g_nativeRange = static_cast<float>(v), log::Info("hookshot: native spot range x{}", v);
		if (c == "nativefog") g_nativeFog = v != 0, log::Info("hookshot: native spots light the fog: {}", v != 0);
		if (c == "joylimit") g_joyLimit = static_cast<float>(v), log::Info("hookshot: joy faces up to x{} of the size limits", g_joyLimit.load());
		if (c == "handlog") g_handLog = std::max(1, static_cast<int>(v)), log::Info("hookshot: the next {} joint updates log where the hands are", g_handLog.load());
		if (c == "handtargets") g_handTargets = static_cast<int>(v), log::Info("hookshot: hand targets {}", g_handTargets.load() ? "on" : "off (the pose's angles alone)");
		if (c == "lookpitch") g_lookPitch = static_cast<float>(v), log::Info("hookshot: look pitch from chest x{}", g_lookPitch.load());
		if (c == "lookchest") g_lookChest = static_cast<int>(v), log::Info("hookshot: look from chest {}", g_lookChest.load());
		if (c == "lookeyes") g_lookEyes = static_cast<int>(v), log::Info("hookshot: look from the eyes {}", g_lookEyes.load());
		if (c == "facereset") g_faceReset = static_cast<int>(v), log::Info("hookshot: a new face first goes back to default for {} ms", g_faceReset.load());
		if (c == "facelids")g_faceLids = static_cast<int>(v), log::Info("hookshot: faces move the lids {}", g_faceLids.load());
		if (c == "facecap") g_faceCap = static_cast<int>(v), log::Info("hookshot: face cap {}", g_faceCap.load());
		if (c == "settle") g_settleMs = static_cast<ULONGLONG>(std::clamp(v, 0.0F, 5000.0F)), log::Info("hookshot: {} ms of updates after a frozen pose change", g_settleMs.load());
		if (c == "hold") g_holdEnabled = v >= 0.5F, log::Info("hookshot: held poses {}", g_holdEnabled.load() ? "on" : "off (test: the game's animation shows)");
		if (c == "calc") g_directCalc = v >= 0.5F, log::Info("hookshot: direct joint updates while frozen {}", g_directCalc.load());
		if (c == "stillstep") g_stillStep = v, log::Info("hookshot: still step {} s", v);
		if (c == "ease") g_easeIn = static_cast<int>(v), log::Info("hookshot: ease in {} frames", g_easeIn.load());
		if (c == "still") g_stillHold = v >= 0.5F, log::Info("hookshot: still hold {}", g_stillHold.load());
		if (c == "eps") g_moveEps = v, log::Info("hookshot: move threshold {} m", v);
		if (c == "skip") {
			unsigned long long w[4]{};
			sscanf_s(a.c_str() + sp + 1, "%llx %llx %llx %llx", &w[0], &w[1], &w[2], &w[3]);
			for (int i = 0; i < 4; ++i) g_pauseSkip[i] = static_cast<std::uint32_t>(w[i]);
			log::Info("hookshot: freeze leaves running {:08X} {:08X} {:08X} {:08X}", w[0], w[1], w[2], w[3]);
		}
		if (c == "monsterhold") g_monsterHoldOff = v < 0.5F, log::Info("hookshot: monster hold {}", g_monsterHoldOff.load() ? "off" : "on");
		if (c == "lookworld") g_lookWorld = static_cast<int>(v), log::Info("hookshot: look at camera turns in the {}", g_lookWorld.load() ? "room's axes" : "joints' own X / Z");
		if (c == "gamebind") g_gameBind = std::clamp(static_cast<int>(std::lround(v)), 0, 1), log::Info("hookshot: held items bound the game's way {}", g_gameBind.load());
		if (c == "itemrot") g_itemRotOnce = v > 0.5, log::Info("hookshot: tilted item placed again after its spawn: {}", g_itemRotOnce.load());
		if (c == "rootrestore") g_rootRestore = v > 0.5, log::Info("hookshot: world root put back after a whole-body rotation solve: {}", g_rootRestore.load());
		if (c == "strapfix") g_strapFix = std::clamp(static_cast<int>(std::lround(v)), 0, 2), log::Info("hookshot: shield strap fix mode {}", g_strapFix.load());
		if (c == "bossmusic") g_allowBossMusic = v >= 0.5F, log::Info("hookshot: spawned boss music {}", g_allowBossMusic.load() ? "allowed" : "suppressed");
		if (c == "cullfov") g_cullFovFix = v >= 0.5F, log::Info("hookshot: narrow-FOV light culling fix {}", g_cullFovFix.load() ? "on" : "off");
		if (c == "monstermove") g_monsterMoveWakes = v >= 0.5F, log::Info("hookshot: a monster's move {} the monster hold", v >= 0.5F ? "lifts" : "keeps");
		if (c == "noputback") g_noPutBack = v >= 0.5F, log::Info("hookshot: monster put-back {}", g_noPutBack.load() ? "off" : "on");
		if (c == "pausemasks") {  // the game's pause requests: mask and whether each is on
			const auto ow = g_pauseOwner.load();
			const auto n = ow ? Rd<std::uint32_t>(ow + 1104) : 0;
			const auto arr = ow ? Rd<std::uint64_t>(ow + 1112) : 0;
			for (std::uint32_t i = 0; i < n && i < 64; ++i)
				log::Info("hookshot: pause request {} mask {:08X} {:08X} {:08X} {:08X} on {}", i, Rd<std::uint32_t>(arr + 32 * i + 12), Rd<std::uint32_t>(arr + 32 * i + 16),
					Rd<std::uint32_t>(arr + 32 * i + 20), Rd<std::uint32_t>(arr + 32 * i + 24), Rd<std::uint32_t>(arr + 32 * i + 28));
		}
		if (c == "all") g_pauseAll = v >= 0.5F, log::Info("hookshot: pause all {}", g_pauseAll.load());
		if (c == "owner") g_pauseOwner = std::strtoull(a.c_str() + sp + 1, nullptr, 16), log::Info("hookshot: pause owner {:#x}", g_pauseOwner.load());
		if (c == "mask") {  // hk mask <w0> <w1> <w2> <w3> in hex (all 0: off)
			unsigned long long w[4]{};
			sscanf_s(a.c_str() + sp + 1, "%llx %llx %llx %llx", &w[0], &w[1], &w[2], &w[3]);
			for (int i = 0; i < 4; ++i) g_pauseBits[i] = static_cast<std::uint32_t>(w[i]);
			g_pauseOn = w[0] || w[1] || w[2] || w[3];
			log::Info("hookshot: pause mask {:08X} {:08X} {:08X} {:08X} ({}; {} frames so far)", w[0], w[1], w[2], w[3], g_pauseOn.load() ? "on" : "off", g_pauseHits.load());
		}
		if (c == "count") log::Info("hookshot: {} time steps replaced so far ({} moving, {} still), last written {} (game step now {})", g_stepHits.load(), g_moveFrames.load(), g_stillFrames.load(), g_lastWritten.load(), g_step.load() ? *g_step.load() : -1.0F);
		if (c == "pulse") g_pulse = static_cast<int>(v);
		if (c == "tiny") g_tiny = v;
		if (c == "alt") g_stepAlt = v >= 0.5F ? 1 : 0;
		if (c == "mode") g_stepMode = v >= 0.5F ? 1 : 0;  // 0: the value Hookshot hands the game, 1: the game's own global step only
		log::Info("hookshot: step mode {} (game's own step at {:#x})", g_stepMode.load(), reinterpret_cast<std::uintptr_t>(g_guestStep.load()));
		log::Info("hookshot: frozen step {} s, ramp x{}", g_frozenStep.load(), g_rampRate.load());
	}

	void SetFlyScale(double a_move, double a_look)
	{
		g_flyScale = std::clamp(a_move, 0.02, 50.0);
		g_lookScale = std::clamp(a_look, 0.05, 10.0);
	}
	void SetFloorLimit(bool a_on, double a_floorZ)
	{
		g_floorZ.store(a_floorZ, std::memory_order_relaxed);
		g_floorOn.store(a_on, std::memory_order_relaxed);
	}

	bool CameraPathActive() { return g_camPathActive.load(std::memory_order_relaxed); }
	void SetCameraPathActive(bool a_on)
	{
		g_camPathActive.store(a_on, std::memory_order_relaxed);
		if (a_on) {
			AcquireSRWLockExclusive(&g_lock);
			g_flyVel[0] = g_flyVel[1] = g_flyVel[2] = 0;
			ReleaseSRWLockExclusive(&g_lock);
		}
	}

	void SetFlyPaused(bool a_on)
	{
		g_flyPaused.store(a_on, std::memory_order_relaxed);
		if (a_on) {
			AcquireSRWLockExclusive(&g_lock);
			g_flyVel[0] = g_flyVel[1] = g_flyVel[2] = 0;
			ReleaseSRWLockExclusive(&g_lock);
		}
	}

	void MouseLook(float dx, float dy)
	{
		if (!g_free.load() || g_camPathActive.load(std::memory_order_relaxed) || g_flyPaused.load(std::memory_order_relaxed)) return;
		const double fovScale = g_fovOn.load() ? std::clamp(std::sqrt(std::max(1e-4, static_cast<double>(g_tan.load()) / GameTan())), 0.25, 1.0) : 1.0;
		const double k = 0.1 * fovScale;
		const double kk = k * g_lookScale.load();  // (gentler zoom slowdown) x the user's look sensitivity (Ctrl+wheel)
		AcquireSRWLockExclusive(&g_lock);
		g_yaw += dx * kk;
		g_pitch = std::clamp(g_pitch - dy * kk, -89.9, 89.9);
		BuildMatrix();
		ReleaseSRWLockExclusive(&g_lock);
	}
}
#else
namespace pm::hookshot
{
	const PmAdapterV1* Detect() { return nullptr; }  // (Hookshot is 64-bit only)
	bool Floating() { return false; }
	bool MovedWithin(unsigned) { return false; }
	bool ClockSeconds(double&) { return false; }
	bool FrameClock(double&) { return false; }
	bool CanSetDayHour() { return false; }
	bool RequestDayHour(int) { return false; }
	bool RequestDayTime(int, int) { return false; }
	bool CanHoldDaytime() { return false; }
	bool DaytimeHeld() { return false; }
	bool SetDaytimeHeld(bool) { return false; }
	bool CanUseNativeSpots() { return false; }
	void SetNativeSpots(std::span<const NativeSpot>) {}
	bool CanBuildScene() { return false; }
	bool CanUseScenePresets() { return false; }
	bool CanEditSceneJoints() { return false; }
	const std::vector<SceneAsset>& SceneAssets() { static const std::vector<SceneAsset> empty; return empty; }
	void SetSceneActors(std::span<const SceneActor>, bool) {}
	void SetSceneCameraPosition(const std::array<float, 3>&) {}
	bool SceneActorJoints(std::uint64_t, SceneJointPoints&) { return false; }
	bool SceneActorJointInfo(std::uint64_t, std::size_t index, SceneJointInfo& out)
	{
		if (index >= kSceneJoints.size()) return false;
		out = { kSceneJoints[index].bone, kSceneJoints[index].label, kSceneJoints[index].parent };
		return true;
	}
	std::span<const SceneSharedPose> SceneSharedPoses() { return {}; }
	std::uint64_t SceneActorSharedPoseMask(std::uint64_t) { return 0; }
	bool SceneActorEyeSuggestion(std::uint64_t, const SceneActor&, std::array<float, 2>&) { return false; }
	bool SceneActorFaceFits(std::uint64_t, int) { return true; }
	std::span<const SceneSharedExpression> SceneSharedExpressions() { return {}; }
	bool SceneActorSupportsSharedExpressions(std::uint64_t) { return false; }
	std::span<const SceneBankPose> SceneBankPoses() { return {}; }
	const char* SceneCommonFaceLabel(int) { return ""; }
	const char* SceneCommonFaceCommand(int) { return ""; }
	int SceneCommonFace(std::string_view, int, bool& borrowed) { borrowed = false; return 0; }
	bool SceneActorSupportsBank(std::uint64_t, bool) { return false; }
	bool SceneActorPosition(std::uint64_t, std::array<float, 3>&) { return false; }
	bool SceneActorFailed(std::uint64_t) { return false; }
	bool PlayerPosition(std::array<float, 3>&) { return false; }
	int LivePlayerAsset() { return -1; }
	float LivePlayerYaw() { return 0; }
	void SetHidePlayer(bool) {}
	bool HidePlayer() { return false; }
	void SetHideWorld(int) {}
	int HideWorld() { return 0; }
	bool WorldCharacters(std::vector<WorldCharacter>& out) { out.clear(); return false; }
	int  WorldReplayNearestTrack(const std::array<float, 3>&, float, float, float, std::string&) { return -1; }
	bool WorldReplayTrackIndexPlace(int, std::array<float, 3>&) { return false; }
	bool WorldActorPlace(std::uint64_t, std::array<float, 3>&) { return false; }
	void WatchWorld() {}
	int AssetForModel(std::string_view) { return -1; }
	void Command(const std::string&) {}
	void SetLensSampling(bool) {}
	void SetPhotoCapture(bool) {}
	void SetFrameGen(bool) {}
	bool FrameGenRunning() { return false; }
	void SetGodMode(bool) {}
	void SetGameWeather(const std::string&) {}
	std::string GameWeather() { return {}; }
	bool WeatherAvailable() { return false; }
	void SetFarBlur(bool) {}
	bool Active() { return false; }
	void SetTile(int, int, int) {}
	void SetJitter(double, double) {}
	void SetFloorLimit(bool, double) {}
	void SetCameraPathActive(bool) {}
	bool CameraPathActive() { return false; }
	void SetFlyPaused(bool) {}
	void MouseLook(float, float) {}
	void SetFlyScale(double, double) {}
}
#endif
