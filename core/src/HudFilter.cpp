#include "HudFilter.h"

#include "Log.h"

#include <MinHook.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int D3D11Ctx_Draw();
	int D3D11Ctx_DrawIndexed();
	int D3D11Ctx_DrawInstanced();
	int D3D11Ctx_DrawIndexedInstanced();
	int D3D11Ctx_DrawAuto();
	int D3D11Ctx_DrawInstancedIndirect();
	int D3D11Ctx_DrawIndexedInstancedIndirect();
	int D3D11Ctx_OMSetRenderTargetsAndUAVs();
}

namespace pm::hud
{
	namespace
	{
		using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
		using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
		using DrawInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
		using DrawIndexedInstancedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
		using DrawAutoFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
		using DrawIndirectFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
		using SetRtUavFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT,
			UINT, ID3D11UnorderedAccessView* const*, const UINT*);

		DrawFn                 o_draw = nullptr;
		DrawIndexedFn          o_drawIndexed = nullptr;
		DrawInstancedFn        o_drawInstanced = nullptr;
		DrawIndexedInstancedFn o_drawIndexedInstanced = nullptr;
		DrawAutoFn             o_drawAuto = nullptr;
		DrawIndirectFn         o_drawInstancedIndirect = nullptr;
		DrawIndirectFn         o_drawIndexedInstancedIndirect = nullptr;
		SetRtUavFn             o_setRtUav = nullptr;

		// the D3D11 context functions, read from the dummy device's vtable while it existed (that vtable is freed with it)
		enum Fn { kDraw, kDrawIndexed, kDrawInstanced, kDrawIndexedInstanced, kDrawAuto, kDrawInstancedIndirect, kDrawIndexedInstancedIndirect, kSetRtUav, kFnCount };
		void*             g_fn[kFnCount]{};
		bool              g_haveFns = false, g_failed = false;
		std::atomic<bool> g_hooked{ false }, g_enabled{ false }, g_hidden{ false }, g_trace{ false }, g_tracing{ false };
		std::atomic<int>  g_mode{ 0 };
		std::atomic<bool> g_bypass{ false };
		std::mutex        g_installLock;

		// render state of the game's immediate context (only ever touched from the thread that owns it)
		ID3D11DeviceContext* g_immediate = nullptr;
		ID3D11Resource*      g_backBuffer = nullptr;  // identity only (not referenced)
		bool g_rtIsBackBuffer = false, g_depthBound = false;
		int  g_bbPass = 0;  // back-buffer passes so far this frame (a pass = a bind of the back buffer)
		int  g_skipped = 0, g_lastSkipped = 0, g_kept = 0;
		int  g_framesNothing = 0;
		std::uint32_t g_frame = 0;

		struct Pass
		{
			std::string rt;
			bool        depth;
			int         draws = 0, blended = 0, skipped = 0, tested = 0;
		};
		std::vector<Pass> g_passes;

		bool Blended(ID3D11DeviceContext* ctx)
		{
			ComPtr<ID3D11BlendState> bs;
			FLOAT                    factor[4];
			UINT                     mask = 0;
			ctx->OMGetBlendState(&bs, factor, &mask);
			if (!bs) return false;
			D3D11_BLEND_DESC d{};
			bs->GetDesc(&d);
			return d.RenderTarget[0].BlendEnable != FALSE;
		}

		bool DepthTested(ID3D11DeviceContext* ctx)
		{
			ComPtr<ID3D11DepthStencilState> ds;
			UINT                            ref = 0;
			ctx->OMGetDepthStencilState(&ds, &ref);
			if (!ds) return true;  // the default state tests depth
			D3D11_DEPTH_STENCIL_DESC d{};
			ds->GetDesc(&d);
			return d.DepthEnable != FALSE;
		}

		// true = this draw is UI by the heuristic and the HUD is hidden: don't draw it
		bool Skip(ID3D11DeviceContext* ctx)
		{
			if (ctx != g_immediate || g_bypass.load(std::memory_order_relaxed)) return false;
			const bool hidden = g_hidden.load(std::memory_order_relaxed), tracing = g_tracing.load(std::memory_order_relaxed);
			if (!hidden && !tracing) return false;
			bool ui = false, blended = false, tested = false;
			// a depth buffer may stay bound while the UI draws with the depth test off (Skyrim SE + Prisma UI): that counts as no depth
			if (g_rtIsBackBuffer && g_depthBound) tested = DepthTested(ctx);
			if (g_rtIsBackBuffer && !tested) {
				blended = Blended(ctx);
				switch (g_mode.load(std::memory_order_relaxed)) {
				case 0: ui = blended; break;
				case 1: ui = g_bbPass > 1; break;
				default: ui = true; break;
				}
			}
			const bool skip = hidden && ui;
			if (tracing && !g_passes.empty()) {
				auto& p = g_passes.back();
				++p.draws;
				p.blended += blended;
				p.tested += tested;
				p.skipped += skip;
			}
			if (skip) ++g_skipped;
			else ++g_kept;
			return skip;
		}

		std::string Describe(ID3D11RenderTargetView* rtv)
		{
			if (!rtv) return "none";
			ComPtr<ID3D11Resource> r;
			rtv->GetResource(&r);
			ComPtr<ID3D11Texture2D> t;
			if (r && SUCCEEDED(r.As(&t))) {
				D3D11_TEXTURE2D_DESC d{};
				t->GetDesc(&d);
				return std::format("{}{}x{} fmt{}", r.Get() == g_backBuffer ? "BACKBUFFER " : "", d.Width, d.Height, static_cast<int>(d.Format));
			}
			return "non-2D";
		}

		void Bind(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
		{
			if (ctx != g_immediate || g_bypass.load(std::memory_order_relaxed)) return;
			if (!g_hidden.load(std::memory_order_relaxed) && !g_tracing.load(std::memory_order_relaxed)) return;
			ID3D11RenderTargetView* rtv = n && rtvs ? rtvs[0] : nullptr;
			bool                    bb = false;
			if (rtv && g_backBuffer) {
				ComPtr<ID3D11Resource> r;
				rtv->GetResource(&r);
				bb = r.Get() == g_backBuffer;
			}
			if (bb && !g_rtIsBackBuffer) ++g_bbPass;
			g_rtIsBackBuffer = bb;
			g_depthBound = dsv != nullptr;
			if (g_tracing.load(std::memory_order_relaxed) && g_passes.size() < 400) g_passes.push_back({ Describe(rtv), dsv != nullptr });
		}

		void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext* c, UINT a, UINT b)
		{
			if (!Skip(c)) o_draw(c, a, b);
		}
		void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext* c, UINT a, UINT b, INT d)
		{
			if (!Skip(c)) o_drawIndexed(c, a, b, d);
		}
		void STDMETHODCALLTYPE HookDrawInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, UINT e)
		{
			if (!Skip(c)) o_drawInstanced(c, a, b, d, e);
		}
		void STDMETHODCALLTYPE HookDrawIndexedInstanced(ID3D11DeviceContext* c, UINT a, UINT b, UINT d, INT e, UINT f)
		{
			if (!Skip(c)) o_drawIndexedInstanced(c, a, b, d, e, f);
		}
		void STDMETHODCALLTYPE HookDrawAuto(ID3D11DeviceContext* c)
		{
			if (!Skip(c)) o_drawAuto(c);
		}
		void STDMETHODCALLTYPE HookDrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
		{
			if (!Skip(c)) o_drawInstancedIndirect(c, b, o);
		}
		void STDMETHODCALLTYPE HookDrawIndexedInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT o)
		{
			if (!Skip(c)) o_drawIndexedInstancedIndirect(c, b, o);
		}
		void STDMETHODCALLTYPE HookSetRtUav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv,
			UINT s, UINT nu, ID3D11UnorderedAccessView* const* u, const UINT* ic)
		{
			if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) Bind(c, n, rtvs, dsv);
			o_setRtUav(c, n, rtvs, dsv, s, nu, u, ic);
		}

		bool Hook(Fn which, void* detour, void** orig, const char* name)
		{
			void*     target = g_fn[which];
			MH_STATUS s = MH_CreateHook(target, detour, orig);
			if (s == MH_OK) s = MH_EnableHook(target);
			if (s != MH_OK) log::Info("hud filter: hook {} failed: {}", name, MH_StatusToString(s));
			return s == MH_OK;
		}

		bool CreateHooks()
		{
			if (!g_haveFns) {
				log::Info("hud filter: no D3D11 context vtable (D3D11 unavailable); HUD hiding without an adapter is off");
				return false;
			}
			bool ok = Hook(kDraw, reinterpret_cast<void*>(&HookDraw), reinterpret_cast<void**>(&o_draw), "Draw");
			ok &= Hook(kDrawIndexed, reinterpret_cast<void*>(&HookDrawIndexed), reinterpret_cast<void**>(&o_drawIndexed), "DrawIndexed");
			ok &= Hook(kDrawInstanced, reinterpret_cast<void*>(&HookDrawInstanced), reinterpret_cast<void**>(&o_drawInstanced), "DrawInstanced");
			ok &= Hook(kDrawIndexedInstanced, reinterpret_cast<void*>(&HookDrawIndexedInstanced),
				reinterpret_cast<void**>(&o_drawIndexedInstanced), "DrawIndexedInstanced");
			Hook(kDrawAuto, reinterpret_cast<void*>(&HookDrawAuto), reinterpret_cast<void**>(&o_drawAuto), "DrawAuto");
			Hook(kDrawInstancedIndirect, reinterpret_cast<void*>(&HookDrawInstancedIndirect),
				reinterpret_cast<void**>(&o_drawInstancedIndirect), "DrawInstancedIndirect");
			Hook(kDrawIndexedInstancedIndirect, reinterpret_cast<void*>(&HookDrawIndexedInstancedIndirect),
				reinterpret_cast<void**>(&o_drawIndexedInstancedIndirect), "DrawIndexedInstancedIndirect");
			Hook(kSetRtUav, reinterpret_cast<void*>(&HookSetRtUav), reinterpret_cast<void**>(&o_setRtUav),
				"OMSetRenderTargetsAndUnorderedAccessViews");
			log::Info("hud filter: D3D11 draw hooks {} (slots {}/{}/{}/{})", ok ? "installed" : "PARTLY failed", vt::D3D11Ctx_Draw(),
				vt::D3D11Ctx_DrawIndexed(), vt::D3D11Ctx_DrawInstanced(), vt::D3D11Ctx_DrawIndexedInstanced());
			return ok;
		}
	}

	void InstallHooks(ID3D11DeviceContext* ctx)
	{
		if (!ctx) return;
		void** vtbl = *reinterpret_cast<void***>(ctx);
		const int slots[kFnCount] = { vt::D3D11Ctx_Draw(), vt::D3D11Ctx_DrawIndexed(), vt::D3D11Ctx_DrawInstanced(), vt::D3D11Ctx_DrawIndexedInstanced(),
			vt::D3D11Ctx_DrawAuto(), vt::D3D11Ctx_DrawInstancedIndirect(), vt::D3D11Ctx_DrawIndexedInstancedIndirect(), vt::D3D11Ctx_OMSetRenderTargetsAndUAVs() };
		for (int i = 0; i < kFnCount; ++i) g_fn[i] = vtbl[slots[i]];
		g_haveFns = true;
	}

	bool Enable(bool on)
	{
		if (on && !g_hooked) {
			std::scoped_lock l(g_installLock);
			if (g_failed) return false;  // never retry a failed install
			if (!g_hooked) {
				if (!CreateHooks()) {
					g_failed = true;
					return false;
				}
				g_hooked = true;
			}
		}
		hud12::SetEnabled(on);  // D3D12 games: the same switch
		if (g_enabled.exchange(on) != on) {
			log::Info("hud filter {} (mode {})", on ? "ON: Hide HUD skips UI draws when no adapter can hide the HUD" : "off", g_mode.load());
			if (!on) g_hidden = false;
		}
		return true;
	}
	bool Enabled() { return g_enabled; }

	void SetHidden(bool h)
	{
		if (!g_enabled) h = false;
		hud12::SetHidden(h);
		if (g_hidden.exchange(h) != h) {
			log::Info("hud filter: HUD {}", h ? "hidden (skipping UI draws)" : "shown");
			g_framesNothing = 0;
		}
	}
	bool Hidden() { return g_enabled && g_hidden; }

	void SetMode(int m)
	{
		g_mode = std::clamp(m, 0, 2);
		hud12::SetMode(g_mode);
		log::Info("hud filter: mode {}", g_mode.load());
	}
	int Mode() { return g_mode; }

	void TraceNextFrame()
	{
		hud12::TraceNextFrame();  // D3D12: counts what it sees next frame
		if (!g_hooked && !Enable(g_enabled)) return;
		if (!g_hooked) {
			log::Info("hud filter: switch it on first (trace needs the draw hooks)");
			return;
		}
		g_trace = true;
	}

	void SetBypass(bool b) { g_bypass = b; }
	bool Bypassed() { return g_bypass.load(std::memory_order_relaxed); }

	void OnSetRenderTargets11(ID3D11DeviceContext* ctx, std::uint32_t n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
	{
		if (g_hooked.load(std::memory_order_relaxed)) Bind(ctx, n, rtvs, dsv);
	}

	int SkippedLastFrame() { return g_lastSkipped + hud12::SkippedLastFrame(); }

	void OnPresent11(IDXGISwapChain* sc);
	void OnPresent(IDXGISwapChain* sc)
	{
		hud12::OnPresent(sc);
		OnPresent11(sc);
	}
	void OnPresent11(IDXGISwapChain* sc)
	{
		if (!g_hooked.load(std::memory_order_relaxed)) return;
		++g_frame;
		// the frame that just ended
		if (g_tracing) {
			g_tracing = false;
			log::Info("hud filter trace: {} render-target passes, {} draws ({} skipped), mode {}, HUD {}", g_passes.size(), g_kept + g_skipped, g_skipped, g_mode.load(), g_hidden ? "hidden" : "shown");
			for (std::size_t i = 0; i < g_passes.size(); ++i) {
				const auto& p = g_passes[i];
				if (p.draws == 0 && g_passes.size() > 40) continue;  // long frames: only the passes that drew
				log::Info("  pass {:3}: rt {} {} draws {} (back buffer: depth-tested {}, blended {}) skipped {}", i, p.rt, p.depth ? "+depth" : "no-depth", p.draws, p.tested, p.blended, p.skipped);
			}
			g_passes.clear();
		}
		if (g_hidden) {
			if (g_skipped == 0 && ++g_framesNothing == 120)
				log::Info("hud filter: nothing matched the UI heuristic for 120 frames (mode {}); this game's HUD is drawn some other way", g_mode.load());
			if (g_frame % 600 == 0) log::Info("hud filter: skipping {} of {} draws per frame", g_skipped, g_skipped + g_kept);
		}
		g_lastSkipped = g_skipped;
		g_skipped = g_kept = 0;

		// the frame that starts now: which context and back buffer the game uses, and what is bound (after photomode's
		// own overlay drawing, which restores the game's state)
		ComPtr<ID3D11Device> dev;
		if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) {
			g_immediate = nullptr;  // a D3D12 swap chain: nothing to filter here
			return;
		}
		ComPtr<ID3D11DeviceContext> ctx;
		dev->GetImmediateContext(&ctx);
		g_immediate = ctx.Get();  // the device keeps it alive
		ComPtr<ID3D11Resource> bb;
		g_backBuffer = SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) ? bb.Get() : nullptr;
		ComPtr<ID3D11RenderTargetView> rtv;
		ComPtr<ID3D11DepthStencilView> dsv;
		ctx->OMGetRenderTargets(1, &rtv, &dsv);
		ComPtr<ID3D11Resource> r;
		if (rtv) rtv->GetResource(&r);
		g_rtIsBackBuffer = r && r.Get() == g_backBuffer;
		g_depthBound = dsv != nullptr;
		g_bbPass = g_rtIsBackBuffer ? 1 : 0;
		if (g_trace.exchange(false)) {
			g_passes.clear();
			g_tracing = true;
		}
	}
}
