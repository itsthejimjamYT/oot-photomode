#include "GlDepth.h"

#include "Depth.h"
#include "Log.h"

#include <MinHook.h>
#include <Windows.h>
#include <gl/GL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>

namespace pm::gldepth
{
	namespace
	{
		constexpr GLenum kDrawFramebufferBinding = 0x8CA6;

		struct Fb
		{
			std::uint32_t clears = 0, lastClears = 0;
			std::uint32_t w = 0, h = 0;
			int           reversed = -1;
			std::uint64_t lastUsed = 0;
		};

		using ClearFn = void(APIENTRY*)(GLbitfield);
		ClearFn                    o_clear = nullptr;
		std::mutex                 g_lock;
		std::map<unsigned, Fb>     g_fbs;
		Candidate                  g_cand;
		std::uint64_t              g_frame = 0;
		int                        g_missing = 0;
		std::atomic<bool>          g_copied{ false };
		std::atomic<bool>          g_installed{ false };
		thread_local bool          t_internal = false;
		bool                       g_gl3 = false;

		void APIENTRY HkClear(GLbitfield mask)
		{
			if ((mask & GL_DEPTH_BUFFER_BIT) && !t_internal && depth::Enabled()) {
				GLint fbo = 0, vp[4]{};
				GLfloat cd = 1.0F;
				if (g_gl3) glGetIntegerv(kDrawFramebufferBinding, &fbo);  // (GL 1.x/2.x: only the window's own depth)
				glGetIntegerv(GL_VIEWPORT, vp);
				glGetFloatv(GL_DEPTH_CLEAR_VALUE, &cd);
				std::scoped_lock l(g_lock);
				Fb& f = g_fbs[static_cast<unsigned>(fbo)];
				++f.clears;
				f.w = static_cast<std::uint32_t>(std::max(0, vp[0] + vp[2]));
				f.h = static_cast<std::uint32_t>(std::max(0, vp[1] + vp[3]));
				f.reversed = cd < 0.5F ? 1 : 0;
				f.lastUsed = g_frame;
			}
			o_clear(mask);
		}

		depth::Status StatusNow()
		{
			std::scoped_lock l(g_lock);
			depth::Status s;
			if (!g_cand.found) return s;
			s.found = true;
			s.width = g_cand.w;
			s.height = g_cand.h;
			s.format = DXGI_FORMAT_R32_FLOAT;  // readbacks deliver floats (GL_DEPTH_COMPONENT, GL_FLOAT)
			s.reversed = g_cand.reversed;
			s.binds = g_fbs.count(g_cand.fbo) ? g_fbs[g_cand.fbo].lastClears : 0;
			s.copied = g_copied;
			return s;
		}

		void LogNow()
		{
			std::scoped_lock l(g_lock);
			log::Info("opengl depth candidates ({} framebuffers with depth clears):", g_fbs.size());
			for (const auto& [name, f] : g_fbs)
				log::Info("  {}framebuffer {} {}x{} clears {} reversed {} last used {} frames ago", g_cand.found && g_cand.fbo == name ? "* " : "  ", name, f.w,
					f.h, f.lastClears, f.reversed, g_frame - f.lastUsed);
		}
	}

	void Install()
	{
		if (g_installed.exchange(true)) return;
		const char* ver = reinterpret_cast<const char*>(glGetString(GL_VERSION));
		g_gl3 = ver && ver[0] >= '3' && ver[0] <= '9';
		HMODULE gl = GetModuleHandleW(L"opengl32.dll");
		void*   target = gl ? reinterpret_cast<void*>(GetProcAddress(gl, "glClear")) : nullptr;
		if (!target || MH_CreateHook(target, reinterpret_cast<void*>(&HkClear), reinterpret_cast<void**>(&o_clear)) != MH_OK || MH_EnableHook(target) != MH_OK) {
			log::Info("opengl depth: couldn't hook glClear; no depth");
			return;
		}
		depth::SetExternalSource(&StatusNow, &LogNow);
		log::Info("opengl depth: watching depth clears");
	}

	void SetInternal(bool on) { t_internal = on; }
	void SetCopied(bool c) { g_copied = c; }

	void OnSwap(std::uint32_t bbW, std::uint32_t bbH)
	{
		std::scoped_lock l(g_lock);
		++g_frame;
		const double bbAspect = bbH ? static_cast<double>(bbW) / bbH : 0.0;
		const Fb*    best = nullptr;
		unsigned     bestName = 0;
		for (auto& [name, f] : g_fbs) {
			f.lastClears = f.clears;
			f.clears = 0;
			if (!f.lastClears || !f.h) continue;
			if (bbW && (f.w < bbW * 0.3 || std::abs(static_cast<double>(f.w) / f.h - bbAspect) > bbAspect * 0.03)) continue;
			if (!best || f.lastClears > best->lastClears || (f.lastClears == best->lastClears && f.w > best->w)) {
				best = &f;
				bestName = name;
			}
		}
		if (best) {
			g_missing = 0;
			if (!g_cand.found || g_cand.fbo != bestName || g_cand.w != best->w || g_cand.h != best->h)
				log::Info("opengl depth: using framebuffer {} ({}x{}, {} clears/frame, {})", bestName, best->w, best->h, best->lastClears,
					best->reversed == 1 ? "reversed-Z" : "standard depth");
			g_cand = { true, bestName, best->w, best->h, best->reversed };
		} else if (g_cand.found && ++g_missing > 60) {
			log::Info("opengl depth: no depth clears for a second; waiting");
			g_cand = {};
		}
		if (g_frame % 600 == 0)
			for (auto it = g_fbs.begin(); it != g_fbs.end();) it = g_frame - it->second.lastUsed > 600 ? g_fbs.erase(it) : std::next(it);
	}

	Candidate Current()
	{
		std::scoped_lock l(g_lock);
		return g_cand;
	}
}
