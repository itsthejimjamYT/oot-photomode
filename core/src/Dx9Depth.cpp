#include "Dx9Depth.h"

#include "Depth.h"
#include "Log.h"

#include <MinHook.h>
#include <d3d9.h>
#include <wrl/client.h>

#include <atomic>
#include <cmath>
#include <mutex>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int D3D9Dev_CreateDepthStencilSurface();
	int D3D9Dev_SetDepthStencilSurface();
	int D3D9Dev_Clear();
	int D3D9Surf_GetDesc();
}

namespace pm::dx9depth
{
	namespace
	{
		constexpr D3DFORMAT kIntz = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));

		using CreateDS9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**, HANDLE*);
		using SetDS9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*);
		using Clear9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
		CreateDS9Fn o_createDS = nullptr;
		SetDS9Fn    o_setDS = nullptr;
		Clear9Fn    o_clear = nullptr;
		using SurfDesc9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSurface9*, D3DSURFACE_DESC*);
		SurfDesc9Fn o_surfDesc = nullptr;

		struct Surf
		{
			// not owned: the game's surface (level 0) keeps it alive. Holding a reference would keep the game's device alive
			// too, and a game that releases and re-creates its device (Splinter Cell Chaos Theory) then can't make the new one.
			IDirect3DTexture9* tex = nullptr;
			std::uint32_t             w = 0, h = 0;
			D3DFORMAT                 fmt = D3DFMT_D24S8;  // what the game asked for (GetDesc reports it, not INTZ)
			std::uint32_t             binds = 0, lastBinds = 0;
			int                       reversed = -1;
			std::uint64_t             lastUsed = 0;
		};

		std::recursive_mutex                          g_lock;
		std::unordered_map<IDirect3DSurface9*, Surf>  g_surfs;  // INTZ-backed depth surfaces
		IDirect3DSurface9*                            g_cur = nullptr;  // the depth surface set now
		IDirect3DSurface9*                            g_cand = nullptr;
		int                                           g_intz = -1;  // INTZ support: -1 unknown
		ComPtr<IDirect3DSurface9>                     g_autoOrig, g_autoSurf;  // the automatic depth surface and its INTZ twin
		ComPtr<IDirect3DTexture9>                     g_autoTex;
		using SurfRelease9Fn = ULONG(STDMETHODCALLTYPE*)(IDirect3DSurface9*);
		SurfRelease9Fn                                o_surfRelease = nullptr;
		std::atomic<int>                              g_surfCount{ 0 };
		bool                                          g_autoTried = false;
		std::uint64_t                                 g_frame = 0;
		int                                           g_missing = 0;
		std::atomic<bool>                             g_copied{ false };
		thread_local bool                             t_ours = false;

		bool DepthFormat(D3DFORMAT f) { return f == D3DFMT_D24S8 || f == D3DFMT_D24X8 || f == D3DFMT_D16; }

		bool IntzSupported(IDirect3DDevice9* dev)
		{
			if (g_intz >= 0) return g_intz == 1;
			g_intz = 0;
			ComPtr<IDirect3D9>              d3d;
			D3DDEVICE_CREATION_PARAMETERS cp{};
			D3DDISPLAYMODE                dm{};
			if (SUCCEEDED(dev->GetDirect3D(&d3d)) && SUCCEEDED(dev->GetCreationParameters(&cp)) && SUCCEEDED(d3d->GetAdapterDisplayMode(cp.AdapterOrdinal, &dm)) &&
				SUCCEEDED(d3d->CheckDeviceFormat(cp.AdapterOrdinal, cp.DeviceType, dm.Format, D3DUSAGE_DEPTHSTENCIL, D3DRTYPE_TEXTURE, kIntz)))
				g_intz = 1;
			log::Info("d3d9 depth: INTZ {}", g_intz ? "supported: depth surfaces become readable textures" : "not supported: no depth");
			return g_intz == 1;
		}

		// Games read their depth surface's description back (Unreal Engine 2.5 looks its format up: an unknown INTZ crashed
		// Splinter Cell Chaos Theory), so our INTZ surfaces report the format the game asked for.
		HRESULT STDMETHODCALLTYPE HkSurfDesc(IDirect3DSurface9* s, D3DSURFACE_DESC* d)
		{
			const HRESULT hr = o_surfDesc(s, d);
			if (SUCCEEDED(hr) && d && d->Format == kIntz) {
				std::scoped_lock l(g_lock);
				if (auto it = g_surfs.find(s); it != g_surfs.end() && !t_ours) d->Format = it->second.fmt;
			}
			return hr;
		}
		// A depth surface of ours the game lets go of: forget it (its texture is gone with it).
		ULONG STDMETHODCALLTYPE HkSurfRelease(IDirect3DSurface9* s)
		{
			const ULONG r = o_surfRelease(s);
			if (r == 0 && g_surfCount.load(std::memory_order_relaxed) > 0) {
				std::scoped_lock l(g_lock);
				if (g_surfs.erase(s)) {
					if (s == g_cand) g_cand = nullptr;
					if (s == g_cur) g_cur = nullptr;
					g_surfCount = static_cast<int>(g_surfs.size());
				}
			}
			return r;
		}
		void HookSurfaceDesc(IDirect3DSurface9* s)
		{
			void* rel = (*reinterpret_cast<void***>(s))[2];
			if (MH_CreateHook(rel, reinterpret_cast<void*>(&HkSurfRelease), reinterpret_cast<void**>(&o_surfRelease)) != MH_OK || MH_EnableHook(rel) != MH_OK) {
				o_surfRelease = nullptr;
				log::Info("d3d9 depth: couldn't hook IDirect3DSurface9::Release");
			}
			void* target = (*reinterpret_cast<void***>(s))[vt::D3D9Surf_GetDesc()];
			if (MH_CreateHook(target, reinterpret_cast<void*>(&HkSurfDesc), reinterpret_cast<void**>(&o_surfDesc)) == MH_OK && MH_EnableHook(target) == MH_OK) return;
			o_surfDesc = nullptr;
			log::Info("d3d9 depth: couldn't hook IDirect3DSurface9::GetDesc");
		}

		// an INTZ texture of this size, and its level 0 as a depth surface (one reference each to the caller)
		bool MakeIntz(IDirect3DDevice9* dev, UINT w, UINT h, ComPtr<IDirect3DTexture9>& tex, IDirect3DSurface9** surf)
		{
			t_ours = true;
			const bool ok = SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_DEPTHSTENCIL, kIntz, D3DPOOL_DEFAULT, &tex, nullptr)) && SUCCEEDED(tex->GetSurfaceLevel(0, surf));
			t_ours = false;
			if (ok && !o_surfDesc) HookSurfaceDesc(*surf);
			return ok;
		}

		HRESULT STDMETHODCALLTYPE HkCreateDS(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD msq, BOOL discard,
			IDirect3DSurface9** out, HANDLE* shared)
		{
			if (!t_ours && out && !shared && ms == D3DMULTISAMPLE_NONE && DepthFormat(fmt) && depth::Enabled() && IntzSupported(dev)) {
				ComPtr<IDirect3DTexture9> tex;
				if (MakeIntz(dev, w, h, tex, out)) {
					std::scoped_lock l(g_lock);
					Surf& s = g_surfs[*out];
					s = {};
					s.tex = tex.Get();  // (our reference goes with `tex`: the game's surface holds the texture)
					g_surfCount = static_cast<int>(g_surfs.size());
					s.w = w;
					s.h = h;
					s.fmt = fmt;
					s.lastUsed = g_frame;
					return D3D_OK;
				}
			}
			return o_createDS(dev, w, h, fmt, ms, msq, discard, out, shared);
		}

		HRESULT STDMETHODCALLTYPE HkSetDS(IDirect3DDevice9* dev, IDirect3DSurface9* s)
		{
			{
				std::scoped_lock l(g_lock);
				if (s && g_autoOrig && s == g_autoOrig.Get() && g_autoSurf) s = g_autoSurf.Get();  // the automatic one: its twin
				g_cur = s;
				if (auto it = g_surfs.find(s); it != g_surfs.end()) ++it->second.binds;
			}
			return o_setDS(dev, s);
		}

		HRESULT STDMETHODCALLTYPE HkClear(IDirect3DDevice9* dev, DWORD n, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil)
		{
			if ((flags & D3DCLEAR_ZBUFFER) && !t_ours) {
				std::scoped_lock l(g_lock);
				if (auto it = g_surfs.find(g_cur); it != g_surfs.end()) it->second.reversed = z < 0.5F ? 1 : 0;
			}
			return o_clear(dev, n, rects, flags, color, z, stencil);
		}

		depth::Status StatusNow()
		{
			std::scoped_lock l(g_lock);
			depth::Status s;
			auto          it = g_surfs.find(g_cand);
			if (!g_cand || it == g_surfs.end()) return s;
			s.found = true;
			s.width = it->second.w;
			s.height = it->second.h;
			s.format = DXGI_FORMAT_R32_FLOAT;  // readbacks deliver floats (an R32F copy)
			s.reversed = it->second.reversed;
			s.binds = it->second.lastBinds;
			s.copied = g_copied;
			return s;
		}

		void LogNow()
		{
			std::scoped_lock l(g_lock);
			log::Info("d3d9 depth candidates ({} INTZ depth surfaces, INTZ {}, automatic one {}):", g_surfs.size(), g_intz, g_autoSurf ? "replaced" : "not replaced");
			for (const auto& [p, s] : g_surfs)
				log::Info("  {}{}x{} binds {} reversed {} last used {} frames ago{}", p == g_cand ? "* " : "  ", s.w, s.h, s.lastBinds, s.reversed, g_frame - s.lastUsed,
					p == g_autoSurf.Get() ? " (automatic)" : "");
		}

		bool Hook(void* target, void* detour, void** orig, const char* name)
		{
			const auto st = MH_CreateHook(target, detour, orig);
			if (st != MH_OK) log::Info("d3d9 depth hook {} failed: {}", name, MH_StatusToString(st));
			return st == MH_OK;
		}
	}

	void InstallHooks(IDirect3DDevice9* dummy)
	{
		if (!dummy) return;
		void** v = *reinterpret_cast<void***>(dummy);
		Hook(v[vt::D3D9Dev_CreateDepthStencilSurface()], reinterpret_cast<void*>(&HkCreateDS), reinterpret_cast<void**>(&o_createDS), "CreateDepthStencilSurface");
		Hook(v[vt::D3D9Dev_SetDepthStencilSurface()], reinterpret_cast<void*>(&HkSetDS), reinterpret_cast<void**>(&o_setDS), "SetDepthStencilSurface");
		Hook(v[vt::D3D9Dev_Clear()], reinterpret_cast<void*>(&HkClear), reinterpret_cast<void**>(&o_clear), "Clear");
		// (the status source is registered at the first D3D9 Present: every process makes the dummy device)
	}

	void OnPresent(IDirect3DDevice9* dev, std::uint32_t bbW, std::uint32_t bbH)
	{
		if (!o_setDS || !dev) return;
		std::scoped_lock l(g_lock);
		if (g_frame == 0) depth::SetExternalSource(&StatusNow, &LogNow);
		++g_frame;
		// the automatic depth surface (games that never make their own): swapped for an INTZ twin once per device / Reset
		if (!g_autoTried && depth::Enabled()) {
			g_autoTried = true;
			ComPtr<IDirect3DSurface9> cur;
			D3DSURFACE_DESC           d{};
			if (SUCCEEDED(dev->GetDepthStencilSurface(&cur)) && cur && !g_surfs.count(cur.Get()) && SUCCEEDED(cur->GetDesc(&d)) && DepthFormat(d.Format) &&
				d.MultiSampleType == D3DMULTISAMPLE_NONE && IntzSupported(dev)) {
				ComPtr<IDirect3DTexture9> tex;
				ComPtr<IDirect3DSurface9> twin;
				if (MakeIntz(dev, d.Width, d.Height, tex, &twin)) {
					g_autoOrig = cur;
					g_autoSurf = twin;
					Surf& s = g_surfs[twin.Get()];
					s = {};
					g_autoTex = tex;
					s.tex = tex.Get();
					g_surfCount = static_cast<int>(g_surfs.size());
					s.w = d.Width;
					s.h = d.Height;
					s.fmt = d.Format;
					s.lastUsed = g_frame;
					o_setDS(dev, twin.Get());
					g_cur = twin.Get();
					log::Info("d3d9 depth: the automatic depth surface ({}x{}, format {}) now renders into an INTZ texture", d.Width, d.Height, static_cast<int>(d.Format));
				}
			}
		}
		// the depth surface still set at Present counts as used (games that set theirs once)
		if (auto it = g_surfs.find(g_cur); it != g_surfs.end()) ++it->second.binds;
		IDirect3DSurface9* best = nullptr;
		std::uint32_t      bestBinds = 0, bestW = 0;
		const double       bbAspect = bbH ? static_cast<double>(bbW) / bbH : 0.0;
		for (auto& [p, s] : g_surfs) {
			s.lastBinds = s.binds;
			s.binds = 0;
			if (s.lastBinds) s.lastUsed = g_frame;
			if (!s.lastBinds || !s.h) continue;
			if (bbW && (s.w < bbW * 0.3 || std::abs(static_cast<double>(s.w) / s.h - bbAspect) > bbAspect * 0.03)) continue;
			if (s.lastBinds > bestBinds || (s.lastBinds == bestBinds && s.w > bestW)) {
				best = p;
				bestBinds = s.lastBinds;
				bestW = s.w;
			}
		}
		if (best) {
			g_missing = 0;
			if (best != g_cand) log::Info("d3d9 depth: using {}x{} ({} binds/frame)", g_surfs[best].w, g_surfs[best].h, bestBinds);
			g_cand = best;
		} else if (g_cand && ++g_missing > 60) {
			g_cand = nullptr;
		}
	}

	void BeforeReset(IDirect3DDevice9* dev)
	{
		std::scoped_lock l(g_lock);
		if (dev && g_autoSurf && o_setDS) {
			ComPtr<IDirect3DSurface9> cur;
			if (SUCCEEDED(dev->GetDepthStencilSurface(&cur)) && cur.Get() == g_autoSurf.Get()) o_setDS(dev, g_autoOrig.Get());
		}
		if (g_autoSurf) g_surfs.erase(g_autoSurf.Get());
		g_autoSurf.Reset();
		g_autoTex.Reset();
		g_autoOrig.Reset();
		g_surfCount = static_cast<int>(g_surfs.size());  // (the game's own are forgotten as it releases them)
		g_cand = nullptr;
		g_cur = nullptr;
		g_autoTried = false;  // the new automatic surface gets a twin at the next Present
		g_copied = false;
	}

	IDirect3DTexture9* Candidate(std::uint32_t* w, std::uint32_t* h)
	{
		std::scoped_lock l(g_lock);
		auto             it = g_surfs.find(g_cand);
		if (!g_cand || it == g_surfs.end() || !depth::Enabled()) return nullptr;
		if (w) *w = it->second.w;
		if (h) *h = it->second.h;
		return it->second.tex;
	}

	void SetCopied(bool c) { g_copied = c; }
}
