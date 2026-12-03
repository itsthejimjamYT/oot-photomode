#include "Depth.h"

#include "EmuAdapter.h"
#include "HudFilter.h"
#include "Log.h"
#include "UniversalCamera.h"
#include "UniversalCamera12.h"

#include <MinHook.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int D3D11Ctx_OMSetRenderTargets();
	int D3D11Ctx_ClearDepthStencilView();
	int D3D12Dev_CreateDepthStencilView();
	int D3D12List_OMSetRenderTargets();
	int D3D12List_ClearDepthStencilView();
	int D3D12List_ResourceBarrier();
	int D3D12List_RSSetViewports();
	int D3D11Ctx_RSSetViewports();
	int D3D12List4_BeginRenderPass();
	int D3D12List_DrawInstanced();
	int D3D12List_DrawIndexedInstanced();
}

namespace pm::depth
{
	namespace
	{
		struct Entry
		{
			ComPtr<ID3D11Resource>     res11;
			ComPtr<ID3D12Resource>     res12;
			std::uint32_t              w = 0, h = 0, samples = 1, arraySize = 1, mips = 1;
			DXGI_FORMAT                format = DXGI_FORMAT_UNKNOWN;
			std::atomic<std::uint32_t> binds{ 0 };
			std::atomic<std::uint32_t> bindsSinceClear{ 0 };  // binds since its last depth clear (D3D12: which clear to copy at)
			std::uint32_t              lastBinds = 0;
			std::atomic<int>           reversed{ -1 };
			std::uint64_t              lastUsed = 0;
			std::atomic<std::uint32_t> vpW{ 0 }, vpH{ 0 };  // largest viewport while bound, this frame
			std::uint32_t              usedW = 0, usedH = 0;  // last frame's

			void* Key() const { return res12 ? static_cast<void*>(res12.Get()) : static_cast<void*>(res11.Get()); }
		};
		using EntryPtr = std::shared_ptr<Entry>;

		std::shared_mutex                                                              g_lock;
		std::unordered_map<void*, EntryPtr>                                            g_byRes;
		std::unordered_map<SIZE_T, EntryPtr>                                           g_handles12;  // DSV descriptor -> entry
		std::unordered_map<ID3D11DepthStencilView*, std::pair<ComPtr<ID3D11DepthStencilView>, EntryPtr>> g_dsv11;
		EntryPtr                                                                       g_candidate;
		bool                                                                           g_fallback = false;  // picked by the emulator rule (placed by the display rectangle)
		std::atomic<void*>                                                             g_candKey{ nullptr };
		std::atomic<bool>                                                              g_copied{ false };
		std::atomic<int>  g_barrierCopies{ 0 }, g_barrierCopiesLast{ 0 };  // copies taken when the candidate left DEPTH_WRITE (this frame / recently: > 0 while one was seen in the last 30 frames)
		// D3D12 copy at a clear: some games clear the scene depth more than once a frame (PCSX2: the 3D scene, then a 2D
		// overlay pass), so the copy is taken before the clear that ends the busiest stretch (most binds since the last clear)
		std::atomic<std::uint32_t> g_maxStretch{ 0 }, g_maxStretchLast{ 0 };
		bool ClearCopyWanted(Entry& e)
		{
			const std::uint32_t since = e.bindsSinceClear.exchange(0);
			for (auto cur = g_maxStretch.load(); since > cur && !g_maxStretch.compare_exchange_weak(cur, since);) {}
			return g_barrierCopiesLast.load() == 0 && since > 0 && since * 10 >= g_maxStretchLast.load() * 6;
		}
		std::uint32_t     g_lastBarrierFrame = 0;
		std::atomic<bool> g_barrierMode{ true };
		std::atomic<bool>                                                              g_enabled{ true };
		std::atomic<Status (*)()>                                                      g_extStatus{ nullptr };
		std::atomic<void (*)()>                                                        g_extLog{ nullptr };
		std::uint64_t                                                                  g_frame = 0;

		// D3D11 copy
		ComPtr<ID3D11Texture2D>          g_tex11;
		ComPtr<ID3D11ShaderResourceView> g_srv11;

		// D3D12 copy
		std::mutex                                                   g_copyLock;
		ComPtr<ID3D12Resource>                                       g_tex12;
		DXGI_FORMAT                                                  g_srvFmt12 = DXGI_FORMAT_UNKNOWN;
		std::atomic<std::uint64_t>                                   g_gen12{ 0 };
		std::atomic<bool>                                            g_has12{ false };
		std::vector<std::pair<ComPtr<ID3D12Resource>, std::uint64_t>> g_graveyard;  // old copies, freed after a few frames

		// Late injection: descriptors created before we were loaded are unknown. The resource the game most recently
		// transitioned to DEPTH_WRITE on this thread is almost always the one it then binds/clears.
		// The resource is held by a real reference: Unreal 5's render graph destroys and recycles transient resources
		// all the time, and a raw pointer remembered from a barrier can point at a dead object (that crashed SH2).
		thread_local ID3D12GraphicsCommandList* t_lastList = nullptr;
		thread_local ComPtr<ID3D12Resource>     t_lastDepthWrite;
		thread_local std::uint64_t              t_lastDepthFrame = 0;
		// viewport bookkeeping: the depth buffer bound last on this thread, and the last viewport set on it
		thread_local void*  t_boundOwner = nullptr;  // command list / context
		thread_local Entry* t_boundDepth = nullptr;
		thread_local float  t_vpW = 0, t_vpH = 0;
		thread_local std::uint64_t t_boundFrame = 0;  // a bound entry is only trusted within its frame
		thread_local void*  t_vpOwner = nullptr;

		void NoteViewport(Entry* e, float w, float h)
		{
			if (!e || w <= 0 || h <= 0) return;
			const auto uw = static_cast<std::uint32_t>(w + 0.5F), uh = static_cast<std::uint32_t>(h + 0.5F);
			for (auto cur = e->vpW.load(); uw > cur && !e->vpW.compare_exchange_weak(cur, uw);) {}
			for (auto cur = e->vpH.load(); uh > cur && !e->vpH.compare_exchange_weak(cur, uh);) {}
		}

		void Bound(void* owner, Entry* e)
		{
			t_boundOwner = owner;
			t_boundDepth = e;
			t_boundFrame = g_frame;
			if (t_vpOwner == owner) NoteViewport(e, t_vpW, t_vpH);  // viewport set before the targets
		}

		std::atomic<std::uint32_t> g_bbW{ 0 }, g_bbH{ 0 };  // the last Present's back buffer (emulator picture placement)

		void Viewport(void* owner, float x, float y, float w, float h)
		{
			t_vpOwner = owner;
			t_vpW = x + w;
			t_vpH = y + h;
			if (t_boundOwner == owner && t_boundFrame == g_frame) NoteViewport(t_boundDepth, x + w, y + h);  // viewport set after the targets
		}

		using OMSetRT11Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
		using ClearDSV11Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
		using CreateDSV12Fn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
		using OMSetRT12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
		using ClearDSV12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
		using Barrier12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
		using Viewports12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
		using Viewports11Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
		using BeginRp12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
			const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
		BeginRp12Fn   o_beginRp12[2]{};

		OMSetRT11Fn   o_omSetRT11 = nullptr;
		ClearDSV11Fn  o_clearDSV11 = nullptr;
		CreateDSV12Fn o_createDSV12[2]{};
		OMSetRT12Fn   o_omSetRT12[2]{};
		ClearDSV12Fn  o_clearDSV12[2]{};
		Barrier12Fn   o_barrier12[2]{};
		Viewports12Fn o_viewports12[2]{};
		Viewports11Fn o_viewports11 = nullptr;

		ULONG Refs(IUnknown* p)
		{
			p->AddRef();
			return p->Release();
		}

		EntryPtr Make12(ID3D12Resource* res)
		{
			const auto d = res->GetDesc();
			if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return nullptr;
			auto e = std::make_shared<Entry>();
			e->res12 = res;
			e->w = static_cast<std::uint32_t>(d.Width);
			e->h = d.Height;
			e->samples = d.SampleDesc.Count;
			e->arraySize = d.DepthOrArraySize;
			e->mips = d.MipLevels;
			e->format = d.Format;
			e->lastUsed = g_frame;
			return e;
		}

		// caller holds g_lock exclusively
		EntryPtr Map12(SIZE_T handle, ID3D12Resource* res)
		{
			auto it = g_byRes.find(res);
			EntryPtr e = it != g_byRes.end() ? it->second : Make12(res);
			if (!e) return nullptr;
			g_byRes[res] = e;
			g_handles12[handle] = e;
			return e;
		}

		EntryPtr Lookup12(SIZE_T handle, ID3D12GraphicsCommandList* list)
		{
			{
				std::shared_lock l(g_lock);
				auto it = g_handles12.find(handle);
				if (it != g_handles12.end()) return it->second;
			}
			if (t_lastList == list && t_lastDepthWrite && t_lastDepthFrame == g_frame) {
				ComPtr<ID3D12Resource> res = t_lastDepthWrite;  // alive: we hold a reference
				std::unique_lock l(g_lock);
				return Map12(handle, res.Get());
			}
			return nullptr;
		}

		// ---- D3D12 hooks -------------------------------------------------------------------------------

		template <int K>
		void STDMETHODCALLTYPE HookCreateDSV12(ID3D12Device* dev, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
		{
			o_createDSV12[K](dev, res, desc, h);
			std::unique_lock l(g_lock);
			if (res) Map12(h.ptr, res);
			else g_handles12.erase(h.ptr);
		}

		void CopyAfterLeavingWrite(ID3D12GraphicsCommandList* list, Entry& e, UINT sub, D3D12_RESOURCE_STATES state);  // below

		// our own barriers go through the list's vtable (whichever D3D12 runtime made it) and straight past our hook
		thread_local bool t_ownBarrier = false;
		void OwnBarrier(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b)
		{
			t_ownBarrier = true;
			list->ResourceBarrier(n, b);
			t_ownBarrier = false;
		}

		template <int K>
		void STDMETHODCALLTYPE HookBarrier12(ID3D12GraphicsCommandList* list, UINT n, const D3D12_RESOURCE_BARRIER* b)
		{
			if (t_ownBarrier) return o_barrier12[K](list, n, b);
			for (UINT i = 0; i < n; ++i) {
				if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && (b[i].Transition.StateAfter & D3D12_RESOURCE_STATE_DEPTH_WRITE) &&
					!(b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) {
					t_lastList = list;
					t_lastDepthWrite = b[i].Transition.pResource;  // AddRef
					t_lastDepthFrame = g_frame;
				}
			}
			o_barrier12[K](list, n, b);
			// the candidate going from DEPTH_WRITE to a read state: copy its finished depth now (see CopyAfterLeavingWrite)
			if (g_enabled.load(std::memory_order_relaxed) && g_barrierMode.load(std::memory_order_relaxed)) {
				for (UINT i = 0; i < n; ++i) {
					if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || (b[i].Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) continue;
					const auto& t = b[i].Transition;
					if (!(t.StateBefore & D3D12_RESOURCE_STATE_DEPTH_WRITE) || (t.StateAfter & D3D12_RESOURCE_STATE_DEPTH_WRITE)) continue;
					EntryPtr e;
					{
						std::shared_lock l(g_lock);
						auto it = g_byRes.find(t.pResource);
						if (it != g_byRes.end()) e = it->second;
					}
					if (e && e->Key() == g_candKey.load() && list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) CopyAfterLeavingWrite(list, *e, t.Subresource, t.StateAfter);
				}
			}
		}

		template <int K>
		void STDMETHODCALLTYPE HookOMSetRT12(ID3D12GraphicsCommandList* list, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single,
			const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
		{
			EntryPtr e;
			if (dsv && (g_enabled.load(std::memory_order_relaxed) || ucam12::WantsDepthLookup())) e = Lookup12(dsv->ptr, list);
			if (dsv && g_enabled.load(std::memory_order_relaxed)) {
				if (e) e->binds.fetch_add(1, std::memory_order_relaxed), e->bindsSinceClear.fetch_add(1, std::memory_order_relaxed);
				Bound(list, e.get());
			} else {
				Bound(list, nullptr);
			}
			ucam12::OnSetRenderTargets(list, dsv != nullptr, e ? e->res12.Get() : nullptr);  // the D3D12 universal camera moves scene-depth draws
			hud12::OnSetRenderTargets(list, n, rtvs, dsv);  // the universal HUD filter (D3D12) tracks the same binds
			o_omSetRT12[K](list, n, rtvs, single, dsv);
		}

		void Copy12(ID3D12GraphicsCommandList* list, Entry& e)
		{
			if (e.samples > 1 || e.arraySize != 1) return;
			std::scoped_lock l(g_copyLock);
			auto desc = e.res12->GetDesc();
			if (g_tex12) {
				const auto d = g_tex12->GetDesc();
				if (d.Width != desc.Width || d.Height != desc.Height || d.Format != DepthTypeless(desc.Format) || d.MipLevels != desc.MipLevels) {
					g_graveyard.emplace_back(std::move(g_tex12), g_frame);
					g_has12 = false;
				}
			}
			if (!g_tex12) {
				ComPtr<ID3D12Device> dev;
				if (FAILED(e.res12->GetDevice(IID_PPV_ARGS(&dev)))) return;
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
				desc.Format = DepthTypeless(desc.Format);
				desc.Flags = D3D12_RESOURCE_FLAG_NONE;
				desc.Alignment = 0;
				if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
						IID_PPV_ARGS(&g_tex12)))) {
					log::Info("depth: couldn't create the copy texture");
					return;
				}
				g_srvFmt12 = DepthSrvFormat(e.format);
				g_gen12.fetch_add(1);
				log::Info("depth: copying {}x{} (format {}) on D3D12", desc.Width, desc.Height, static_cast<int>(e.format));
			}
			D3D12_RESOURCE_BARRIER b[2]{};
			b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b[0].Transition = { e.res12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE };
			b[1].Transition = { g_tex12.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
			OwnBarrier(list, 2, b);
			list->CopyResource(g_tex12.Get(), e.res12.Get());
			std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
			std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
			OwnBarrier(list, 2, b);
			g_has12 = true;
		}

		// The candidate leaves DEPTH_WRITE (the game is done writing it for now): copy its depth plane right there, in the
		// state the game just put it in. Engines alias render targets in transient heaps, so by the next frame's clear
		// the memory can hold something else; this way the copy is this frame's finished depth (and one frame newer).
		// Every such transition re-copies, so the last one in the frame wins.
		void CopyAfterLeavingWrite(ID3D12GraphicsCommandList* list, Entry& e, UINT sub, D3D12_RESOURCE_STATES state)
		{
			if (e.samples > 1 || e.arraySize != 1) return;
			std::scoped_lock l(g_copyLock);
			auto desc = e.res12->GetDesc();
			if (g_tex12) {
				const auto d = g_tex12->GetDesc();
				if (d.Width != desc.Width || d.Height != desc.Height || d.Format != DepthTypeless(desc.Format) || d.MipLevels != desc.MipLevels) {
					g_graveyard.emplace_back(std::move(g_tex12), g_frame);
					g_has12 = false;
				}
			}
			if (!g_tex12) {
				ComPtr<ID3D12Device> dev;
				if (FAILED(e.res12->GetDevice(IID_PPV_ARGS(&dev)))) return;
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
				desc.Format = DepthTypeless(desc.Format);
				desc.Flags = D3D12_RESOURCE_FLAG_NONE;
				desc.Alignment = 0;
				if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&g_tex12)))) return;
				g_srvFmt12 = DepthSrvFormat(e.format);
				g_gen12.fetch_add(1);
				log::Info("depth: copying {}x{} (format {}) on D3D12 when the game finishes writing it", desc.Width, desc.Height, static_cast<int>(e.format));
			}
			const UINT src = sub == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? 0 : sub;
			if (src != 0) return;  // only the depth plane (subresource 0) is wanted
			D3D12_RESOURCE_BARRIER b[2]{};
			b[0].Type = b[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b[0].Transition = { e.res12.Get(), 0, state, D3D12_RESOURCE_STATE_COPY_SOURCE };
			b[1].Transition = { g_tex12.Get(), 0, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST };
			OwnBarrier(list, 2, b);
			D3D12_TEXTURE_COPY_LOCATION dst{ g_tex12.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
			D3D12_TEXTURE_COPY_LOCATION srcLoc{ e.res12.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
			dst.SubresourceIndex = 0;
			srcLoc.SubresourceIndex = 0;
			list->CopyTextureRegion(&dst, 0, 0, 0, &srcLoc, nullptr);
			std::swap(b[0].Transition.StateBefore, b[0].Transition.StateAfter);
			std::swap(b[1].Transition.StateBefore, b[1].Transition.StateAfter);
			OwnBarrier(list, 2, b);
			g_has12 = true;
			g_barrierCopies.fetch_add(1, std::memory_order_relaxed);
		}

		template <int K>
		void STDMETHODCALLTYPE HookClearDSV12(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE h, D3D12_CLEAR_FLAGS flags, FLOAT depth,
			UINT8 stencil, UINT n, const D3D12_RECT* rects)
		{
			if ((g_enabled.load(std::memory_order_relaxed) || ucam12::WantsDepthLookup()) && (flags & D3D12_CLEAR_FLAG_DEPTH)) {  // the universal camera needs the direction too
				if (auto e = Lookup12(h.ptr, list)) {
					if (n == 0) e->reversed = depth < 0.5F ? 1 : 0;
					if (!g_enabled.load(std::memory_order_relaxed)) {
						o_clearDSV12[K](list, h, flags, depth, stencil, n, rects);
						return;
					}
					// first clear after Present: the buffer still holds the finished previous frame, in DEPTH_WRITE
					// (only while the game never hands the finished depth over through a barrier: see CopyAfterLeavingWrite)
					if (e->Key() == g_candKey.load() && ClearCopyWanted(*e)) Copy12(list, *e);
				}
			}
			o_clearDSV12[K](list, h, flags, depth, stencil, n, rects);
		}

		// ---- D3D11 hooks -------------------------------------------------------------------------------

		EntryPtr Lookup11(ID3D11DepthStencilView* dsv)
		{
			{
				std::shared_lock l(g_lock);
				auto it = g_dsv11.find(dsv);
				if (it != g_dsv11.end()) return it->second.second;
			}
			ComPtr<ID3D11Resource> res;
			dsv->GetResource(&res);
			ComPtr<ID3D11Texture2D> tex;
			if (!res || FAILED(res.As(&tex))) return nullptr;
			D3D11_TEXTURE2D_DESC d{};
			tex->GetDesc(&d);
			std::unique_lock l(g_lock);
			auto it = g_byRes.find(res.Get());
			EntryPtr e;
			if (it != g_byRes.end()) {
				e = it->second;
			} else {
				e = std::make_shared<Entry>();
				e->res11 = res;
				e->w = d.Width;
				e->h = d.Height;
				e->samples = d.SampleDesc.Count;
				e->arraySize = d.ArraySize;
				e->mips = d.MipLevels;
				e->format = d.Format;
				e->lastUsed = g_frame;
				g_byRes[res.Get()] = e;
			}
			g_dsv11[dsv] = { ComPtr<ID3D11DepthStencilView>(dsv), e };
			return e;
		}

		void STDMETHODCALLTYPE HookOMSetRT11(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
		{
			if (dsv && g_enabled.load(std::memory_order_relaxed)) {
				auto e = Lookup11(dsv);
				if (e) e->binds.fetch_add(1, std::memory_order_relaxed);
				Bound(ctx, e.get());
			} else {
				Bound(ctx, nullptr);
			}
			hud::OnSetRenderTargets11(ctx, n, rtvs, dsv);  // the universal HUD filter tracks the same binds
			ucam::OnSetRenderTargets11(ctx, n, rtvs, dsv);  // the universal camera moves draws into the scene depth only
			o_omSetRT11(ctx, n, rtvs, dsv);
		}

		// The other way to bind a depth buffer (with unordered-access views): engines that use it for their scene pass
		// were invisible before (Halo MCC showed one unused candidate and no depth).
		using OMSetRTUAV11Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*, UINT, UINT,
			ID3D11UnorderedAccessView* const*, const UINT*);
		OMSetRTUAV11Fn o_omSetRTUAV11 = nullptr, o_omSetRTUAV11Def = nullptr;
		OMSetRT11Fn    o_omSetRT11Def = nullptr;
		ClearDSV11Fn   o_clearDSV11Def = nullptr;

		void TrackBind11(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
		{
			if (dsv && g_enabled.load(std::memory_order_relaxed)) {
				auto e = Lookup11(dsv);
				if (e) e->binds.fetch_add(1, std::memory_order_relaxed);
				Bound(ctx, e.get());
			} else {
				Bound(ctx, nullptr);
			}
			hud::OnSetRenderTargets11(ctx, n, rtvs, dsv);
			ucam::OnSetRenderTargets11(ctx, n, rtvs, dsv);
		}
		void STDMETHODCALLTYPE HookOMSetRTUAV11(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, UINT us, UINT nu,
			ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
		{
			if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) TrackBind11(ctx, n, rtvs, dsv);
			o_omSetRTUAV11(ctx, n, rtvs, dsv, us, nu, uavs, counts);
		}
		// deferred contexts (multithreaded renderers), when their functions differ from the immediate context's
		void STDMETHODCALLTYPE HookOMSetRTUAV11Def(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv, UINT us, UINT nu,
			ID3D11UnorderedAccessView* const* uavs, const UINT* counts)
		{
			if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) TrackBind11(ctx, n, rtvs, dsv);
			o_omSetRTUAV11Def(ctx, n, rtvs, dsv, us, nu, uavs, counts);
		}
		void STDMETHODCALLTYPE HookOMSetRT11Def(ID3D11DeviceContext* ctx, UINT n, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
		{
			TrackBind11(ctx, n, rtvs, dsv);
			o_omSetRT11Def(ctx, n, rtvs, dsv);
		}
		void STDMETHODCALLTYPE HookClearDSV11Def(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil)
		{
			if (dsv && (flags & D3D11_CLEAR_DEPTH) && g_enabled.load(std::memory_order_relaxed)) {
				if (auto e = Lookup11(dsv)) e->reversed = depth < 0.5F ? 1 : 0;
			}
			o_clearDSV11Def(ctx, dsv, flags, depth, stencil);
		}

		void STDMETHODCALLTYPE HookClearDSV11(ID3D11DeviceContext* ctx, ID3D11DepthStencilView* dsv, UINT flags, FLOAT depth, UINT8 stencil)
		{
			if (dsv && (flags & D3D11_CLEAR_DEPTH) && g_enabled.load(std::memory_order_relaxed)) {
				if (auto e = Lookup11(dsv)) e->reversed = depth < 0.5F ? 1 : 0;
			}
			o_clearDSV11(ctx, dsv, flags, depth, stencil);
		}

		// Draws into the bound depth buffer (runtime [1] only: runtime [0]'s draw functions belong to the HUD filter) weigh
		// the stretches between clears, so the copy comes from the stretch that drew the most (the 3D scene)
		using Draw12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
		using DrawIdx12Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
		Draw12Fn    o_draw12 = nullptr;
		DrawIdx12Fn o_drawIdx12 = nullptr;
		void CountDraw(void* list)
		{
			if (t_boundOwner == list && t_boundDepth && t_boundFrame == g_frame) t_boundDepth->bindsSinceClear.fetch_add(1, std::memory_order_relaxed);
		}
		void STDMETHODCALLTYPE HookDraw12(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, UINT d)
		{
			CountDraw(l);
			o_draw12(l, a, b, c, d);
		}
		void STDMETHODCALLTYPE HookDrawIdx12(ID3D12GraphicsCommandList* l, UINT a, UINT b, UINT c, INT d, UINT e)
		{
			CountDraw(l);
			o_drawIdx12(l, a, b, c, d, e);
		}

		// D3D12 render passes (ID3D12GraphicsCommandList4, e.g. PCSX2): bind + clear in one call, no OMSetRenderTargets
		template <int K>
		void STDMETHODCALLTYPE HookBeginRp12(ID3D12GraphicsCommandList4* list4, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
			const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags)
		{
			auto* list = static_cast<ID3D12GraphicsCommandList*>(list4);
			if (g_enabled.load(std::memory_order_relaxed)) {
				EntryPtr e = ds ? Lookup12(ds->cpuDescriptor.ptr, list) : nullptr;
				if (e) {
					e->binds.fetch_add(1, std::memory_order_relaxed);
					if (ds->DepthBeginningAccess.Type == D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR) {
						e->reversed = ds->DepthBeginningAccess.Clear.ClearValue.DepthStencil.Depth < 0.5F ? 1 : 0;
						// (as at ClearDepthStencilView: the finished previous frame, before the pass clears it; copies
						// aren't allowed inside a render pass, so before it begins)
						if (e->Key() == g_candKey.load() && ClearCopyWanted(*e)) Copy12(list, *e);
					}
					e->bindsSinceClear.fetch_add(1, std::memory_order_relaxed);  // (this pass belongs to the new stretch)
				}
				Bound(list, e.get());
			}
			o_beginRp12[K](list4, n, rts, ds, flags);
		}

		template <int K>
		void STDMETHODCALLTYPE HookViewports12(ID3D12GraphicsCommandList* list, UINT n, const D3D12_VIEWPORT* vp)
		{
			if (n && vp) Viewport(list, vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height);
			o_viewports12[K](list, n, vp);
		}

		void STDMETHODCALLTYPE HookViewports11(ID3D11DeviceContext* ctx, UINT n, const D3D11_VIEWPORT* vp)
		{
			if (n && vp) Viewport(ctx, vp[0].TopLeftX, vp[0].TopLeftY, vp[0].Width, vp[0].Height);
			o_viewports11(ctx, n, vp);
		}

		bool Hook(void* target, void* detour, void** orig, const char* name)
		{
			const auto s = MH_CreateHook(target, detour, orig);
			if (s != MH_OK) log::Info("depth hook {} failed: {}", name, MH_StatusToString(s));
			return s == MH_OK;
		}
	}

	namespace
	{
		void* g_hooked12[2]{};  // the CreateDepthStencilView each runtime's hooks went on

		template <int K>
		void Install12(ID3D12Device* dev12, ID3D12GraphicsCommandList* list12)
		{
			void** dv = *reinterpret_cast<void***>(dev12);
			void** lv = *reinterpret_cast<void***>(list12);
			g_hooked12[K] = dv[vt::D3D12Dev_CreateDepthStencilView()];
			Hook(dv[vt::D3D12Dev_CreateDepthStencilView()], reinterpret_cast<void*>(&HookCreateDSV12<K>), reinterpret_cast<void**>(&o_createDSV12[K]), "D3D12 CreateDepthStencilView");
			Hook(lv[vt::D3D12List_OMSetRenderTargets()], reinterpret_cast<void*>(&HookOMSetRT12<K>), reinterpret_cast<void**>(&o_omSetRT12[K]), "D3D12 OMSetRenderTargets");
			Hook(lv[vt::D3D12List_ClearDepthStencilView()], reinterpret_cast<void*>(&HookClearDSV12<K>), reinterpret_cast<void**>(&o_clearDSV12[K]), "D3D12 ClearDepthStencilView");
			Hook(lv[vt::D3D12List_ResourceBarrier()], reinterpret_cast<void*>(&HookBarrier12<K>), reinterpret_cast<void**>(&o_barrier12[K]), "D3D12 ResourceBarrier");
			Hook(lv[vt::D3D12List_RSSetViewports()], reinterpret_cast<void*>(&HookViewports12<K>), reinterpret_cast<void**>(&o_viewports12[K]), "D3D12 RSSetViewports");
			ComPtr<ID3D12GraphicsCommandList4> l4;
			if (SUCCEEDED(list12->QueryInterface(IID_PPV_ARGS(&l4))))
				Hook((*reinterpret_cast<void***>(l4.Get()))[vt::D3D12List4_BeginRenderPass()], reinterpret_cast<void*>(&HookBeginRp12<K>),
					reinterpret_cast<void**>(&o_beginRp12[K]), "D3D12 BeginRenderPass");
			if (K == 1) {  // (runtime [0]'s draws are the HUD filter's hooks)
				Hook(lv[vt::D3D12List_DrawInstanced()], reinterpret_cast<void*>(&HookDraw12), reinterpret_cast<void**>(&o_draw12), "D3D12 DrawInstanced");
				Hook(lv[vt::D3D12List_DrawIndexedInstanced()], reinterpret_cast<void*>(&HookDrawIdx12), reinterpret_cast<void**>(&o_drawIdx12), "D3D12 DrawIndexedInstanced");
			}
		}
	}

	DXGI_FORMAT DepthTypeless(DXGI_FORMAT f)
	{
		switch (f) {
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24G8_TYPELESS;
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_TYPELESS;
		case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
		case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32G8X24_TYPELESS;
		case DXGI_FORMAT_D16_UNORM:
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_TYPELESS;
		default: return DXGI_FORMAT_UNKNOWN;
		}
	}

	DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT f)
	{
		switch (DepthTypeless(f)) {
		case DXGI_FORMAT_R24G8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R32_TYPELESS: return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R32G8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		case DXGI_FORMAT_R16_TYPELESS: return DXGI_FORMAT_R16_UNORM;
		default: return DXGI_FORMAT_UNKNOWN;
		}
	}

	void InstallHooks(ID3D11DeviceContext* ctx11, ID3D12Device* dev12, ID3D12GraphicsCommandList* list12)
	{
		if (ctx11) {
			void** vt = *reinterpret_cast<void***>(ctx11);
			Hook(vt[vt::D3D11Ctx_OMSetRenderTargets()], reinterpret_cast<void*>(&HookOMSetRT11), reinterpret_cast<void**>(&o_omSetRT11), "D3D11 OMSetRenderTargets");
			Hook(vt[vt::D3D11Ctx_ClearDepthStencilView()], reinterpret_cast<void*>(&HookClearDSV11), reinterpret_cast<void**>(&o_clearDSV11), "D3D11 ClearDepthStencilView");
			Hook(vt[vt::D3D11Ctx_RSSetViewports()], reinterpret_cast<void*>(&HookViewports11), reinterpret_cast<void**>(&o_viewports11), "D3D11 RSSetViewports");
			const int uavSlot = vt::D3D11Ctx_OMSetRenderTargets() + 1;  // OMSetRenderTargetsAndUnorderedAccessViews follows it in the vtable
			Hook(vt[uavSlot], reinterpret_cast<void*>(&HookOMSetRTUAV11), reinterpret_cast<void**>(&o_omSetRTUAV11), "D3D11 OMSetRenderTargetsAndUAVs");
			// deferred contexts: hook theirs too where the functions are different ones
			ComPtr<ID3D11Device>        dev;
			ComPtr<ID3D11DeviceContext> def;
			ctx11->GetDevice(&dev);
			if (dev && SUCCEEDED(dev->CreateDeferredContext(0, &def)) && def) {
				void** dv = *reinterpret_cast<void***>(def.Get());
				int    extra = 0;
				if (dv[vt::D3D11Ctx_OMSetRenderTargets()] != vt[vt::D3D11Ctx_OMSetRenderTargets()])
					extra += Hook(dv[vt::D3D11Ctx_OMSetRenderTargets()], reinterpret_cast<void*>(&HookOMSetRT11Def), reinterpret_cast<void**>(&o_omSetRT11Def), "D3D11 deferred OMSetRenderTargets");
				if (dv[uavSlot] != vt[uavSlot])
					extra += Hook(dv[uavSlot], reinterpret_cast<void*>(&HookOMSetRTUAV11Def), reinterpret_cast<void**>(&o_omSetRTUAV11Def), "D3D11 deferred OMSetRenderTargetsAndUAVs");
				if (dv[vt::D3D11Ctx_ClearDepthStencilView()] != vt[vt::D3D11Ctx_ClearDepthStencilView()])
					extra += Hook(dv[vt::D3D11Ctx_ClearDepthStencilView()], reinterpret_cast<void*>(&HookClearDSV11Def), reinterpret_cast<void**>(&o_clearDSV11Def), "D3D11 deferred ClearDepthStencilView");
				log::Info("depth hooks: D3D11 deferred contexts {}", extra ? "have their own functions (hooked)" : "share the immediate context's functions");
			}
		}
		if (dev12 && list12) Install12<0>(dev12, list12);
		log::Info("depth hooks: D3D11 slots {}/{}, D3D12 slots {}/{}/{}", vt::D3D11Ctx_OMSetRenderTargets(), vt::D3D11Ctx_ClearDepthStencilView(),
			vt::D3D12Dev_CreateDepthStencilView(), vt::D3D12List_OMSetRenderTargets(), vt::D3D12List_ClearDepthStencilView());
	}

	void HookDevice12(ID3D12Device* dev)
	{
		// A game can run its own D3D12 runtime (Agility SDK D3D12Core.dll) beside the system one our dummy device came from
		// (PCSX2 does): its objects then have other vtables and code, and the hooks above never see them. Hook that
		// runtime too, once (runtime [1]), from a command list made on the game's own device.
		static std::mutex lock;
		static bool       done = false;
		if (!dev) return;
		std::scoped_lock  l(lock);
		void**            dv = *reinterpret_cast<void***>(dev);
		if (done || dv[vt::D3D12Dev_CreateDepthStencilView()] == g_hooked12[0]) return;
		ComPtr<ID3D12CommandAllocator>    alloc;
		ComPtr<ID3D12GraphicsCommandList> list;
		if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
			FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))))
			return;
		list->Close();
		done = true;
		Install12<1>(dev, list.Get());
		const int enabled = MH_EnableHook(MH_ALL_HOOKS) == MH_OK;
		log::Info("depth: the game's D3D12 runtime isn't the system one (Agility SDK): hooked it too{}", enabled ? "" : " (enable FAILED)");
	}

	void SetEnabled(bool on) { g_enabled = on; }
	bool Enabled() { return g_enabled.load(std::memory_order_relaxed); }
	void SetExternalSource(Status (*status)(), void (*logFn)())
	{
		g_extStatus = status;
		g_extLog = logFn;
	}
	void* CandidateKey() { return g_candKey.load(std::memory_order_relaxed); }

	void OnPresent(std::uint32_t bbW, std::uint32_t bbH)
	{
		std::unique_lock l(g_lock);
		++g_frame;
		EntryPtr      best;
		std::uint32_t bestBinds = 0;
		const double  bbAspect = bbH ? static_cast<double>(bbW) / bbH : 0.0;
		for (auto& [key, e] : g_byRes) {
			const std::uint32_t b = e->binds.exchange(0);
			const std::uint32_t vw = e->vpW.exchange(0), vh = e->vpH.exchange(0);
			if (b && vw && vh) {
				e->usedW = std::min(vw, e->w);
				e->usedH = std::min(vh, e->h);
			}
			e->lastBinds = b;
			if (b) e->lastUsed = g_frame;
			if (!b || e->samples > 1 || e->arraySize != 1 || e->h == 0) continue;
			if (bbW && (e->w < bbW * 0.3 || std::abs(static_cast<double>(e->w) / e->h - bbAspect) > bbAspect * 0.03)) continue;
			if (b > bestBinds || (b == bestBinds && best && e->w > best->w)) {
				best = e;
				bestBinds = b;
			}
		}
		g_bbW = bbW;
		g_bbH = bbH;
		// Emulators: the console's depth target is at its internal resolution with the console's (non-square) pixel
		// aspect, drawn into part of the screen. When nothing matches the screen's aspect, take the busiest
		// screen-like depth buffer (not square like shadow maps, at most 4x the screen) and place it where the picture is.
		bool fallback = false;
		if (!best && bbW && bbH) {
			for (auto& [key, e] : g_byRes) {
				const std::uint32_t b = e->lastBinds;
				if (!b || e->samples > 1 || e->arraySize != 1 || e->h == 0) continue;
				const double a = static_cast<double>(e->w) / e->h;
				if (e->w < bbW * 0.25 || e->w > bbW * 4 || e->h > bbH * 4 || a < 1.05 || a > 3.0) continue;
				if (b > bestBinds || (b == bestBinds && best && e->w > best->w)) {
					best = e;
					bestBinds = b;
				}
			}
			fallback = best != nullptr;
		}
		g_fallback = fallback || (!best && g_fallback);
		// Keep the current buffer through short gaps (loading screens, menus over a paused scene); only switch, and
		// only log, when the choice really changes.
		static int missing = 0;
		if (best) {
			missing = 0;
			if (best != g_candidate) {
				if (!g_candidate || best->w != g_candidate->w || best->h != g_candidate->h || best->format != g_candidate->format)
					log::Info("depth: using {}x{} format {} ({} binds/frame)", best->w, best->h, static_cast<int>(best->format), bestBinds);
				g_candidate = best;
			}
		} else if (g_candidate && ++missing > 60) {
			log::Info("depth: no depth buffer in use for a second; waiting for one");
			g_candidate = nullptr;
		}
		g_candKey = g_candidate ? g_candidate->Key() : nullptr;
		g_copied = false;
		g_maxStretchLast = g_maxStretch.exchange(0);
		{
			// sticky: some engines hand the depth over through a barrier only every other frame
			const int  bc = g_barrierCopies.exchange(0);
			if (bc > 0) g_lastBarrierFrame = g_frame;
			const int  recent = g_lastBarrierFrame && g_frame - g_lastBarrierFrame <= 30 ? 1 : 0;
			if ((recent > 0) != (g_barrierCopiesLast.load() > 0))
				log::Info("depth: {}", recent ? "copied when the game finishes writing it (this frame's depth)" : "copied at the next clear (the previous frame's depth)");
			g_barrierCopiesLast = recent;
		}

		if (g_frame % 120 == 0) {
			// forget depth buffers the game has released (we hold the last reference)
			for (auto it = g_dsv11.begin(); it != g_dsv11.end();) {
				if (Refs(it->second.first.Get()) == 1 && g_frame - it->second.second->lastUsed > 120) it = g_dsv11.erase(it);
				else ++it;
			}
			for (auto it = g_handles12.begin(); it != g_handles12.end();) {
				if (g_frame - it->second->lastUsed > 600) it = g_handles12.erase(it);
				else ++it;
			}
			for (auto it = g_byRes.begin(); it != g_byRes.end();) {
				auto&      e = it->second;
				IUnknown*  res = e->res12 ? static_cast<IUnknown*>(e->res12.Get()) : static_cast<IUnknown*>(e->res11.Get());
				const bool onlyUs = Refs(res) == 1;  // the game (and its views) let go; ours is the last reference
				if (e != g_candidate && g_frame - e->lastUsed > 120 && onlyUs) {
					for (auto h = g_handles12.begin(); h != g_handles12.end();) h = h->second == e ? g_handles12.erase(h) : std::next(h);
					it = g_byRes.erase(it);
				} else {
					++it;
				}
			}
		}
		std::scoped_lock cl(g_copyLock);
		std::erase_if(g_graveyard, [](const auto& g) { return g_frame - g.second > 8; });
	}

	void LogCandidates()
	{
		std::shared_lock l(g_lock);
		std::vector<EntryPtr> all;
		for (auto& [k, e] : g_byRes) all.push_back(e);
		std::sort(all.begin(), all.end(), [](const EntryPtr& a, const EntryPtr& b) { return a->lastBinds > b->lastBinds; });
		log::Info("depth candidates ({} known, {} D3D12 descriptors{}):", all.size(), g_handles12.size(), g_fallback ? "; emulator rule" : "");
		for (std::size_t i = 0; i < all.size() && i < 10; ++i) {
			const auto& e = all[i];
			log::Info("  {}{}x{} (drawn {}x{}) fmt {} samples {} array {} binds {} reversed {} last used {} frames ago", e == g_candidate ? "* " : "  ", e->w,
				e->h, e->usedW, e->usedH, static_cast<int>(e->format), e->samples, e->arraySize, e->lastBinds, e->reversed.load(), g_frame - e->lastUsed);
		}
		l.unlock();
		if (auto ext = g_extLog.load()) ext();
	}

	ID3D12Resource* Dsv12Resource(D3D12_CPU_DESCRIPTOR_HANDLE dsv, ID3D12GraphicsCommandList* list)
	{
		const auto e = Lookup12(dsv.ptr, list);
		return e ? e->res12.Get() : nullptr;  // entries are never destroyed while the game runs
	}

	int GuessReversed()
	{
		std::shared_lock l(g_lock);
		if (g_candidate && g_candidate->reversed >= 0) return g_candidate->reversed;
		int           r = -1;
		std::uint64_t used = 0, area = 0;
		for (const auto& [key, e] : g_byRes) {
			const std::uint64_t a = static_cast<std::uint64_t>(e->w) * e->h;
			if (e->reversed < 0 || e->lastUsed < used || (e->lastUsed == used && a <= area)) continue;
			r = e->reversed, used = e->lastUsed, area = a;
		}
		return r;
	}

	Status GetStatus()
	{
		std::shared_lock l(g_lock);
		Status s;
		if (!g_candidate) {
			l.unlock();
			if (auto ext = g_extStatus.load()) return ext();
			return s;
		}
		s.found = true;
		s.width = g_candidate->w;
		s.height = g_candidate->h;
		s.format = g_candidate->format;
		s.reversed = g_candidate->reversed;
		s.binds = g_candidate->lastBinds;
		s.copied = g_srv11 != nullptr || g_has12;
		s.usedW = g_candidate->usedW;
		s.usedH = g_candidate->usedH;
		if (g_fallback) {  // an emulator's picture: its display aspect, fitted and centred in the back buffer
			const float a = emu::DisplayAspect(), bw = static_cast<float>(g_bbW.load()), bh = static_cast<float>(g_bbH.load());
			if (a > 0 && bw > 0 && bh > 0) {
				s.dispW = std::min(bw, bh * a);
				s.dispH = std::min(bh, bw / a);
				s.dispX = (bw - s.dispW) * 0.5F;
				s.dispY = (bh - s.dispH) * 0.5F;
			}
		}
		return s;
	}

	ID3D11ShaderResourceView* Dx11CopyNow(ID3D11DeviceContext* ctx)
	{
		EntryPtr cand;
		{
			std::shared_lock l(g_lock);
			cand = g_candidate;
		}
		if (!g_enabled || !cand || !cand->res11 || cand->samples > 1) return nullptr;
		if (g_tex11) {
			D3D11_TEXTURE2D_DESC d{};
			g_tex11->GetDesc(&d);
			if (d.Width != cand->w || d.Height != cand->h || d.Format != DepthTypeless(cand->format)) {
				g_srv11.Reset();
				g_tex11.Reset();
			}
		}
		if (!g_tex11) {
			ComPtr<ID3D11Device> dev;
			cand->res11->GetDevice(&dev);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = cand->w;
			d.Height = cand->h;
			d.MipLevels = cand->mips;
			d.ArraySize = 1;
			d.Format = DepthTypeless(cand->format);
			d.SampleDesc = { 1, 0 };
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (d.Format == DXGI_FORMAT_UNKNOWN || FAILED(dev->CreateTexture2D(&d, nullptr, &g_tex11))) return nullptr;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DepthSrvFormat(cand->format);
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sd.Texture2D.MipLevels = 1;
			if (FAILED(dev->CreateShaderResourceView(g_tex11.Get(), &sd, &g_srv11))) {
				g_tex11.Reset();
				return nullptr;
			}
			log::Info("depth: copying {}x{} (format {}) on D3D11", cand->w, cand->h, static_cast<int>(cand->format));
		}
		ctx->CopyResource(g_tex11.Get(), cand->res11.Get());
		g_copied = true;
		return g_srv11.Get();
	}

	ID3D12Resource* Dx12Texture(std::uint64_t* gen, DXGI_FORMAT* fmt)
	{
		std::scoped_lock l(g_copyLock);
		if (!g_has12 || !g_tex12 || !g_enabled) return nullptr;
		if (gen) *gen = g_gen12;
		if (fmt) *fmt = g_srvFmt12;
		return g_tex12.Get();
	}
}
