// The universal HUD filter for D3D12 games (see HudFilter.h for the idea). D3D12 keeps blend and depth state in pipeline
// state objects, so the filter learns every graphics PSO when the game creates it (render target 0 blended? depth
// tested?), tracks per command list which PSO is set and whether render target 0 is a swap-chain buffer, and while the
// HUD is hidden skips the draws that look like UI: blended, into the back buffer, without a depth test.
// The PSO and RTV hooks run from startup (games create their pipelines while loading); the draw hooks only look at an
// atomic flag until the HUD is hidden.
#include "HudFilter.h"
#include "Log.h"
#include "UniversalCamera12.h"

#include <MinHook.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int D3D12Dev_CreateGraphicsPipelineState();
	int D3D12Dev_CreateRenderTargetView();
	int D3D12List_DrawInstanced();
	int D3D12List_DrawIndexedInstanced();
	int D3D12List_SetPipelineState();
	int D3D12List_Reset();
	int D3D12List_ExecuteIndirect();
	int D3D12List6_DispatchMesh();
	int D3D12Dev2_CreatePipelineState();
}

namespace pm::hud12
{
	namespace
	{
		using CreatePsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
		using CreateRtvFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
		using DrawFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
		using DrawIdxFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
		using SetPsoFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
		using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);

		CreatePsoFn o_createPso = nullptr;
		CreateRtvFn o_createRtv = nullptr;
		DrawFn      o_draw = nullptr;
		DrawIdxFn   o_drawIdx = nullptr;
		SetPsoFn    o_setPso = nullptr;
		ResetFn     o_reset = nullptr;
		using ExecIndFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
		using MeshFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList6*, UINT, UINT, UINT);
		using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
		ExecIndFn      o_execInd = nullptr;
		MeshFn         o_mesh = nullptr;
		CreateStreamFn o_createStream = nullptr;
		std::atomic<int> g_execInd{ 0 }, g_meshes{ 0 }, g_streamPsos{ 0 };

		std::atomic<bool> g_installed{ false }, g_enabled{ false }, g_hidden{ false };
		std::atomic<int>  g_skipped{ 0 }, g_kept{ 0 }, g_lastSkipped{ 0 }, g_framesNothing{ 0 };
		std::atomic<int>  g_mode{ 0 };
		// diagnostics (hudtrace): what the filter has learnt, and the last frame's back-buffer traffic
		std::atomic<int> g_psoSeen{ 0 }, g_rtvSeen{ 0 }, g_bbBinds{ 0 }, g_bbDraws{ 0 }, g_bbBlend{ 0 }, g_bbDepth{ 0 }, g_bbUnknown{ 0 }, g_allDraws{ 0 }, g_binds{ 0 };
		std::atomic<bool> g_stat{ false }, g_traceArm{ false };
		struct PassInfo { UINT64 w; UINT h; int fmt; bool found, depth; int draws; std::uint8_t pso; };
		std::mutex            g_passLock;
		std::vector<PassInfo> g_passes;  // the traced frame's binds, in order (all threads interleaved)
		thread_local int      t_pass = -1;

		enum : std::uint8_t { kBlend = 1, kDepth = 2 };
		std::shared_mutex                                   g_psoLock;
		std::unordered_map<ID3D12PipelineState*, std::uint8_t> g_pso;    // graphics PSOs: kBlend | kDepth
		std::shared_mutex                                   g_rtvLock;
		struct Rtv { ID3D12Resource* res; UINT64 w; UINT h; DXGI_FORMAT fmt; };
		std::unordered_map<SIZE_T, Rtv>                     g_rtv;       // RTV descriptor -> resource (identity only) and its size
		std::atomic<UINT64> g_bbW{ 0 };
		std::atomic<UINT>   g_bbH{ 0 };
		std::atomic<int>    g_bbFmt{ 0 };  // the swap chain buffer format (typeless family compared)
		std::shared_mutex                                   g_bbLock;
		std::unordered_set<ID3D12Resource*>                 g_bb;        // the swap chain's buffers

		struct ListState
		{
			std::uint8_t pso = 0;
			bool         rtIsBackBuffer = false, depthBound = false;
		};
		std::mutex                                                 g_listLock;
		std::unordered_map<ID3D12GraphicsCommandList*, ListState> g_lists;  // nodes never erased: pointers stay valid
		thread_local ID3D12GraphicsCommandList*                    t_list = nullptr;
		thread_local ListState*                                    t_state = nullptr;

		// a format's family (UNORM / SRGB / TYPELESS views of the same bits count as one)
		int Family(DXGI_FORMAT f)
		{
			switch (f) {
			case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 1;
			case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 2;
			case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: return 3;
			case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: return 4;
			default: return 1000 + static_cast<int>(f);
			}
		}

		ListState& StateOf(ID3D12GraphicsCommandList* l)
		{
			if (t_list == l && t_state) return *t_state;
			std::scoped_lock lock(g_listLock);
			t_state = &g_lists[l];
			t_list = l;
			return *t_state;
		}

		bool Skip(ID3D12GraphicsCommandList* l)
		{
			const bool stat = g_stat.load(std::memory_order_relaxed);
			if ((!g_hidden.load(std::memory_order_relaxed) && !stat) || hud::Bypassed()) return false;
			const ListState& s = StateOf(l);
			if (stat) {
				if (t_pass >= 0) {
					std::scoped_lock lock(g_passLock);
					if (t_pass < static_cast<int>(g_passes.size())) {
						++g_passes[static_cast<std::size_t>(t_pass)].draws;
						g_passes[static_cast<std::size_t>(t_pass)].pso |= s.pso;
					}
				}
				g_allDraws.fetch_add(1, std::memory_order_relaxed);
				if (s.rtIsBackBuffer) {
					g_bbDraws.fetch_add(1, std::memory_order_relaxed);
					if (s.pso & kBlend) g_bbBlend.fetch_add(1, std::memory_order_relaxed);
					if ((s.pso & kDepth) && s.depthBound) g_bbDepth.fetch_add(1, std::memory_order_relaxed);
					if (!(s.pso & 0x80)) g_bbUnknown.fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (!g_hidden.load(std::memory_order_relaxed)) return false;
			if (!s.rtIsBackBuffer) return false;
			const bool tested = (s.pso & kDepth) && s.depthBound;
			bool       ui = false;
			if (!tested) {
				switch (g_mode.load(std::memory_order_relaxed)) {
				case 0: ui = (s.pso & kBlend) != 0; break;
				default: ui = true; break;
				}
			}
			if (ui) g_skipped.fetch_add(1, std::memory_order_relaxed);
			else g_kept.fetch_add(1, std::memory_order_relaxed);
			return ui;
		}

		HRESULT STDMETHODCALLTYPE HookCreatePso(ID3D12Device* d, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out)
		{
			const HRESULT hr = ucam12::CreateGraphicsPso(o_createPso, d, desc, riid, out);  // the universal camera may patch its vertex shader
			if (SUCCEEDED(hr) && desc && out && *out) {
				std::uint8_t f = 0;
				const auto&  rt = desc->BlendState.RenderTarget[0];  // render target 0 (the back buffer)
				if (rt.BlendEnable) f |= kBlend;
				if (desc->DepthStencilState.DepthEnable) f |= kDepth;
				std::unique_lock lock(g_psoLock);
				g_pso[static_cast<ID3D12PipelineState*>(*out)] = f | 0x80;  // 0x80: known
				g_psoSeen.fetch_add(1, std::memory_order_relaxed);
			}
			return hr;
		}
		void STDMETHODCALLTYPE HookCreateRtv(ID3D12Device* d, ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
		{
			{
				std::unique_lock lock(g_rtvLock);
				Rtv e{ r, 0, 0, DXGI_FORMAT_UNKNOWN };
				if (r) {
					const auto d = r->GetDesc();
					e.w = d.Width, e.h = d.Height, e.fmt = desc ? desc->Format : d.Format;
				}
				g_rtv[h.ptr] = e;
				g_rtvSeen.fetch_add(1, std::memory_order_relaxed);
			}
			o_createRtv(d, r, desc, h);
		}
		std::uint8_t PsoFlags(ID3D12PipelineState* p)
		{
			if (!p) return 0;
			std::shared_lock lock(g_psoLock);
			const auto it = g_pso.find(p);
			return it == g_pso.end() ? 0 : it->second;  // unknown (a stream-created PSO): never treated as UI
		}
		void STDMETHODCALLTYPE HookSetPso(ID3D12GraphicsCommandList* l, ID3D12PipelineState* p)
		{
			StateOf(l).pso = PsoFlags(p);
			ucam12::OnSetPso(l, p);
			o_setPso(l, p);
		}
		HRESULT STDMETHODCALLTYPE HookReset(ID3D12GraphicsCommandList* l, ID3D12CommandAllocator* a, ID3D12PipelineState* p)
		{
			auto& s = StateOf(l);
			s = {};
			s.pso = PsoFlags(p);
			ucam12::OnReset(l);
			ucam12::OnSetPso(l, p);
			return o_reset(l, a, p);
		}
		void STDMETHODCALLTYPE HookDraw(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, UINT d)
		{
			ucam12::OnDraw(l);
			if (!Skip(l)) o_draw(l, a, b, c, d);
		}
		void STDMETHODCALLTYPE HookDrawIdx(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, INT d, UINT e)
		{
			ucam12::OnDraw(l);
			if (!Skip(l)) o_drawIdx(l, a, b, c, d, e);
		}

		// newer paths (counted for the trace; GPU-driven engines draw through these)
		void STDMETHODCALLTYPE HookExecInd(ID3D12GraphicsCommandList* l, ID3D12CommandSignature* s, UINT n, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co)
		{
			if (g_stat.load(std::memory_order_relaxed)) g_execInd.fetch_add(1, std::memory_order_relaxed);
			ucam12::OnDraw(l, true);
			if (!Skip(l)) o_execInd(l, s, n, a, ao, c, co);  // GPU-driven engines draw their UI this way too
		}
		void STDMETHODCALLTYPE HookMesh(ID3D12GraphicsCommandList6* l, UINT x, UINT y, UINT z)
		{
			if (g_stat.load(std::memory_order_relaxed)) g_meshes.fetch_add(1, std::memory_order_relaxed);
			if (!Skip(l)) o_mesh(l, x, y, z);
		}
		// A pipeline state stream's blend and depth: walk its subobjects (each a type tag, then its data, aligned to a
		// pointer; data aligned to its own alignment). Types newer than this SDK are sized by hand; an unknown one ends
		// the walk (what was read so far is kept).
		std::uint8_t StreamFlags(const D3D12_PIPELINE_STATE_STREAM_DESC* desc)
		{
			if (!desc || !desc->pPipelineStateSubobjectStream) return 0;
			const auto* start = static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream);
			const auto* p = start;
			const auto* end = start + desc->SizeInBytes;
			bool        blend = false, depth = true, graphics = false;  // no DEPTH_STENCIL subobject: the default tests depth
			bool        dsvUnknown = true;
			auto        align = [](std::size_t v, std::size_t a) { return (v + a - 1) & ~(a - 1); };
			while (p + sizeof(int) <= end) {
				int type = 0;
				std::memcpy(&type, p, sizeof(int));
				std::size_t size = 0, alignment = 4;
				switch (type) {
				case 0: size = sizeof(void*), alignment = sizeof(void*); break;                                           // root signature
				case 1: case 2: case 3: case 4: case 5: case 6: case 24: case 25: size = sizeof(D3D12_SHADER_BYTECODE), alignment = alignof(D3D12_SHADER_BYTECODE); break;
				case 7: size = sizeof(D3D12_STREAM_OUTPUT_DESC), alignment = alignof(D3D12_STREAM_OUTPUT_DESC); break;
				case 8: size = sizeof(D3D12_BLEND_DESC); break;
				case 9: size = 4; break;                                                                                  // sample mask
				case 10: size = sizeof(D3D12_RASTERIZER_DESC); break;
				case 11: size = sizeof(D3D12_DEPTH_STENCIL_DESC); break;
				case 12: size = sizeof(D3D12_INPUT_LAYOUT_DESC), alignment = alignof(D3D12_INPUT_LAYOUT_DESC); break;
				case 13: case 14: case 16: case 18: case 20: size = 4; break;                                           // strip cut, topology, DSV format, node mask, flags
				case 15: size = sizeof(D3D12_RT_FORMAT_ARRAY); break;
				case 17: size = sizeof(DXGI_SAMPLE_DESC); break;
				case 19: size = sizeof(D3D12_CACHED_PIPELINE_STATE), alignment = alignof(D3D12_CACHED_PIPELINE_STATE); break;
				case 21: size = sizeof(D3D12_DEPTH_STENCIL_DESC1); break;
				case 22: size = sizeof(D3D12_VIEW_INSTANCING_DESC), alignment = alignof(D3D12_VIEW_INSTANCING_DESC); break;
				case 26: size = 60; break;  // DEPTH_STENCIL2 (newer SDKs): DepthEnable first, like the others
				case 27: size = 44; break;  // RASTERIZER1
				case 28: size = 40; break;  // RASTERIZER2
				default: goto done;
				}
				{
					const std::uint8_t* data = p + align(sizeof(int), alignment);
					if (data + size > end) break;
					if (type == 8) blend = reinterpret_cast<const D3D12_BLEND_DESC*>(data)->RenderTarget[0].BlendEnable != FALSE;
					if (type == 11 || type == 21 || type == 26) {
						BOOL de = FALSE;
						std::memcpy(&de, data, sizeof(BOOL));
						depth = de != FALSE;
					}
					if (type == 16) {
						DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN;
						std::memcpy(&f, data, sizeof(f));
						dsvUnknown = f == DXGI_FORMAT_UNKNOWN;
					}
					if (type == 2 || type == 25) graphics = true;  // a pixel or mesh shader: a graphics pipeline
					p = data + align(size, alignment);
					p = start + align(static_cast<std::size_t>(p - start), sizeof(void*));  // the next subobject starts pointer-aligned
				}
			}
		done:
			if (!graphics) return 0;
			std::uint8_t f = 0x80;
			if (blend) f |= kBlend;
			if (depth && !dsvUnknown) f |= kDepth;
			return f;
		}
		HRESULT STDMETHODCALLTYPE HookCreateStream(ID3D12Device2* d, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out)
		{
			const HRESULT hr = ucam12::CreateStreamPso(o_createStream, d, desc, riid, out);
			g_streamPsos.fetch_add(1, std::memory_order_relaxed);
			if (SUCCEEDED(hr) && out && *out) {
				const std::uint8_t f = StreamFlags(desc);
				if (f) {
					std::unique_lock lock(g_psoLock);
					g_pso[static_cast<ID3D12PipelineState*>(*out)] = f;
				}
			}
			return hr;
		}

		bool Hook(void* target, void* detour, void** orig, const char* name)
		{
			const auto s = MH_CreateHook(target, detour, orig);
			if (s != MH_OK && s != MH_ERROR_ALREADY_CREATED) log::Info("hud filter 12: hook {} failed: {}", name, MH_StatusToString(s));
			return s == MH_OK;
		}
	}

	void Install(ID3D12Device* dev, ID3D12GraphicsCommandList* list)
	{
		if (!dev || !list || g_installed) return;
		void** dv = *reinterpret_cast<void***>(dev);
		void** lv = *reinterpret_cast<void***>(list);
		bool   ok = Hook(dv[vt::D3D12Dev_CreateGraphicsPipelineState()], reinterpret_cast<void*>(&HookCreatePso), reinterpret_cast<void**>(&o_createPso), "CreateGraphicsPipelineState");
		ok &= Hook(dv[vt::D3D12Dev_CreateRenderTargetView()], reinterpret_cast<void*>(&HookCreateRtv), reinterpret_cast<void**>(&o_createRtv), "CreateRenderTargetView");
		ok &= Hook(lv[vt::D3D12List_SetPipelineState()], reinterpret_cast<void*>(&HookSetPso), reinterpret_cast<void**>(&o_setPso), "SetPipelineState");
		ok &= Hook(lv[vt::D3D12List_Reset()], reinterpret_cast<void*>(&HookReset), reinterpret_cast<void**>(&o_reset), "Reset");
		ok &= Hook(lv[vt::D3D12List_DrawInstanced()], reinterpret_cast<void*>(&HookDraw), reinterpret_cast<void**>(&o_draw), "DrawInstanced");
		ok &= Hook(lv[vt::D3D12List_DrawIndexedInstanced()], reinterpret_cast<void*>(&HookDrawIdx), reinterpret_cast<void**>(&o_drawIdx), "DrawIndexedInstanced");
		Hook(lv[vt::D3D12List_ExecuteIndirect()], reinterpret_cast<void*>(&HookExecInd), reinterpret_cast<void**>(&o_execInd), "ExecuteIndirect");
		ComPtr<ID3D12GraphicsCommandList6> l6;
		if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l6))))
			Hook((*reinterpret_cast<void***>(l6.Get()))[vt::D3D12List6_DispatchMesh()], reinterpret_cast<void*>(&HookMesh), reinterpret_cast<void**>(&o_mesh), "DispatchMesh");
		ComPtr<ID3D12Device2> d2;
		if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d2))))
			Hook((*reinterpret_cast<void***>(d2.Get()))[vt::D3D12Dev2_CreatePipelineState()], reinterpret_cast<void*>(&HookCreateStream), reinterpret_cast<void**>(&o_createStream), "CreatePipelineState");
		g_installed = ok;
		log::Info("hud filter 12: D3D12 hooks {} (PSO {} / RTV {} / draws {}/{})", ok ? "installed" : "FAILED", vt::D3D12Dev_CreateGraphicsPipelineState(),
			vt::D3D12Dev_CreateRenderTargetView(), vt::D3D12List_DrawInstanced(), vt::D3D12List_DrawIndexedInstanced());
	}

	void SetEnabled(bool on)
	{
		g_enabled = on && g_installed;
		if (!g_enabled) g_hidden = false;
	}
	void SetHidden(bool h) { g_hidden = h && g_enabled; g_framesNothing = 0; }
	void SetMode(int m) { g_mode = m; }
	int  SkippedLastFrame() { return g_lastSkipped; }
	void TraceNextFrame() { g_traceArm = true; }

	void OnSetRenderTargets(ID3D12GraphicsCommandList* l, std::uint32_t n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
	{
		if (!g_installed.load(std::memory_order_relaxed)) return;
		auto& s = StateOf(l);
		if (g_stat.load(std::memory_order_relaxed)) g_binds.fetch_add(1, std::memory_order_relaxed);
		s.depthBound = dsv != nullptr;
		s.rtIsBackBuffer = false;
		if (n && rtvs) {
			Rtv e{ nullptr, 0, 0, DXGI_FORMAT_UNKNOWN };
			bool found = false;
			{
				std::shared_lock lock(g_rtvLock);
				const auto it = g_rtv.find(rtvs[0].ptr);
				if (it != g_rtv.end()) e = it->second, found = true;
			}
			if (found && e.res) {
				{
					std::shared_lock lock(g_bbLock);
					s.rtIsBackBuffer = g_bb.count(e.res) != 0;
				}
				// a swap chain wrapped by a proxy (NVIDIA Streamline, frame generation) hands out other pointers, and some
				// games draw their UI into a same-size layer: the back buffer's exact size and format counts as well
				if (!s.rtIsBackBuffer && e.w == g_bbW.load(std::memory_order_relaxed) && e.h == g_bbH.load(std::memory_order_relaxed))
					s.rtIsBackBuffer = Family(e.fmt) == g_bbFmt.load(std::memory_order_relaxed);
			}
			if (g_stat.load(std::memory_order_relaxed)) {
				std::scoped_lock lock(g_passLock);
				if (g_passes.size() < 300) {
					g_passes.push_back({ e.w, e.h, static_cast<int>(e.fmt), found, dsv != nullptr, 0, 0 });
					t_pass = static_cast<int>(g_passes.size()) - 1;
				}
			}
		} else if (g_stat.load(std::memory_order_relaxed)) t_pass = -1;
	}

	void OnPresent(IDXGISwapChain* sc)
	{
		if (!g_installed.load(std::memory_order_relaxed)) return;
		// the swap chain's buffers (cheap: re-read every frame, it changes on resize)
		ComPtr<IDXGISwapChain3> sc3;
		if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
			DXGI_SWAP_CHAIN_DESC d{};
			sc3->GetDesc(&d);
			g_bbW = d.BufferDesc.Width;
			g_bbH = d.BufferDesc.Height;
			g_bbFmt = Family(d.BufferDesc.Format);
			std::unordered_set<ID3D12Resource*> bb;
			for (UINT i = 0; i < d.BufferCount && i < 8; ++i) {
				ComPtr<ID3D12Resource> r;
				if (SUCCEEDED(sc3->GetBuffer(i, IID_PPV_ARGS(&r)))) bb.insert(r.Get());
			}
			if (!bb.empty()) {
				std::unique_lock lock(g_bbLock);
				g_bb = std::move(bb);
			}
		}
		if (g_stat.exchange(false))
			log::Info("hud filter 12 trace: {} PSOs ({} stream PSOs) and {} RTVs learnt so far; last frame {} binds, {} draws, {} ExecuteIndirect, {} DispatchMesh, back-buffer draws {} (blended {}, depth-tested {}, unknown PSO {}); back buffer {}x{} family {}",
				g_psoSeen.load(), g_streamPsos.load(), g_rtvSeen.load(), g_binds.exchange(0), g_allDraws.exchange(0), g_execInd.exchange(0), g_meshes.exchange(0), g_bbDraws.exchange(0), g_bbBlend.exchange(0), g_bbDepth.exchange(0),
				g_bbUnknown.exchange(0), g_bbW.load(), g_bbH.load(), g_bbFmt.load());
		{
			std::scoped_lock lock(g_passLock);
			if (!g_passes.empty() && !g_stat.load()) {
				for (std::size_t i = 0; i < g_passes.size(); ++i) {
					const auto& p = g_passes[i];
					if (p.draws == 0) continue;
					log::Info("  bind {:3}: rt {}x{} fmt {}{} {} draws {} pso {}", i, p.w, p.h, p.fmt, p.found ? "" : " (unknown RTV)", p.depth ? "+depth" : "no-depth", p.draws,
						(p.pso & 0x80) ? ((p.pso & kBlend) ? ((p.pso & kDepth) ? "blend+depth" : "blend") : ((p.pso & kDepth) ? "depth" : "opaque")) : "unknown");
				}
				g_passes.clear();
			}
		}
		if (g_traceArm.exchange(false)) {
			g_binds = g_allDraws = g_bbDraws = g_bbBlend = g_bbDepth = g_bbUnknown = 0;
			g_stat = true;  // count the next frame
		}
		const int sk = g_skipped.exchange(0), kept = g_kept.exchange(0);
		g_lastSkipped = sk;
		if (g_hidden) {
			if (sk == 0 && ++g_framesNothing == 120) log::Info("hud filter 12: nothing matched the UI heuristic for 120 frames; this game's HUD is drawn some other way");
			static int n = 0;
			if (++n % 600 == 0) log::Info("hud filter 12: skipping {} of {} back-buffer draws per frame", sk, sk + kept);
		}
	}
}
