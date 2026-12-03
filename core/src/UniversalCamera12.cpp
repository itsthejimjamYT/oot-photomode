#include "UniversalCamera12.h"

#include "Depth.h"
#include "DxbcPatch.h"
#include "DxilPatch.h"
#include "Log.h"
#include "RootSigPatch.h"
#include "UniversalCamera.h"

#include <MinHook.h>
#include <Windows.h>
#include <Psapi.h>
#include <intrin.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int D3D12Dev_CreateRootSignature();
	int D3D12List_SetGraphicsRootSignature();
	int D3D12List_SetPipelineState();
	int D3D12Dev1_CreatePipelineLibrary();
	int D3D12List4_BeginRenderPass();
	int D3D12Lib_LoadGraphicsPipeline();
	int D3D12Lib1_LoadPipeline();
}

namespace pm::ucam12
{
	namespace
	{
		constexpr std::uint32_t kReg = 0, kSpace = 0x504D;  // "PM": a register space no game uses
		constexpr UINT          kSlots = 32, kSlotSize = 256;

		using CreateRsFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
		using SetRsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
		CreateRsFn o_createRs = nullptr;
		SetRsFn    o_setRs = nullptr;
		using CreateLibFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device1*, const void*, SIZE_T, REFIID, void**);
		using LoadGfxFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
		using LoadStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
		CreateLibFn  o_createLib = nullptr;
		LoadGfxFn    o_loadGfx = nullptr;
		LoadStreamFn o_loadStream = nullptr;
		using BeginPassFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS);
		BeginPassFn  o_beginPass = nullptr;
		std::atomic<int> g_passes{ 0 }, g_presents{ 0 }, g_rsSetsPatched{ 0 }, g_bindsDsv{ 0 }, g_bindsKnown{ 0 };

		std::atomic<bool> g_on{ false };
		void*             g_setRsTarget = nullptr;
		std::uintptr_t    g_selfLo = 0, g_selfHi = 0;
		std::wstring      g_dir;

		// stats
		std::atomic<int> g_rsSeen{ 0 }, g_rsPatched{ 0 }, g_psoSeen{ 0 }, g_streamSeen{ 0 }, g_psoPatched{ 0 }, g_psoNoRs{ 0 }, g_psoDxil{ 0 }, g_psoDxbc{ 0 },
			g_psoMesh{ 0 }, g_psoTess{ 0 }, g_psoSo{ 0 }, g_psoFailed{ 0 }, g_psoRefused{ 0 }, g_streamUnparsed{ 0 }, g_vsUnique{ 0 }, g_streamLogged{ 0 };
		std::atomic<long long> g_patchUs{ 0 };
		std::atomic<int>       g_binds{ 0 }, g_moveBinds{ 0 }, g_lastBinds{ 0 }, g_lastMoveBinds{ 0 }, g_rsSets{ 0 }, g_lastRsSets{ 0 };
		std::mutex                 g_reasonLock;
		std::map<std::string, int> g_reasons;

		// patched root signatures -> our parameter index
		std::shared_mutex                         g_rsLock;
		std::unordered_map<void*, std::uint32_t>  g_rs;

		// patched vertex shaders by content (many pipelines share one)
		struct Patched { std::vector<std::uint8_t> code; bool ok = false; };
		std::mutex                                                   g_vsLock;
		std::unordered_map<std::uint64_t, std::shared_ptr<Patched>> g_vs;

		// our constant buffer: slot 0 = zeros, 1..kSlots-1 = a ring of camera transforms (one per frame)
		std::mutex                    g_bufLock;
		ComPtr<ID3D12Resource>        g_buf;
		std::uint8_t*                 g_mapped = nullptr;
		D3D12_GPU_VIRTUAL_ADDRESS     g_zeroVa = 0;
		std::atomic<D3D12_GPU_VIRTUAL_ADDRESS> g_liveVa{ 0 };
		std::atomic<bool>             g_moving{ false };  // floating with a transform uploaded
		UINT                          g_slot = 0;
		std::atomic<std::uint32_t>    g_bbW{ 0 }, g_bbH{ 0 };

		struct ListState
		{
			int  param = -1;  // our root parameter in the bound root signature, -1 = none / not patched
			bool move = false, setMove = false, psoPatched = false;
		};

		// patched pipelines (diagnostics: are the draws that should move using them?)
		std::shared_mutex              g_psoLock;
		std::unordered_set<void*>      g_patchedPsos;
		void NotePso(void* pso, bool patched)
		{
			std::unique_lock l(g_psoLock);
			if (patched) g_patchedPsos.insert(pso);
			else g_patchedPsos.erase(pso);
		}
		std::atomic<int> g_draws{ 0 }, g_drawsParam{ 0 }, g_drawsMove{ 0 }, g_drawsPatched{ 0 }, g_drawsMovePatched{ 0 }, g_drawsIndirect{ 0 };
		std::atomic<int> g_lastDraws{ 0 }, g_lastDrawsParam{ 0 }, g_lastDrawsMove{ 0 }, g_lastDrawsPatched{ 0 }, g_lastDrawsMovePatched{ 0 }, g_lastDrawsIndirect{ 0 };
		std::atomic<int> g_libLoads{ 0 }, g_libRefused{ 0 };
		std::mutex                                                 g_listLock;
		std::unordered_map<ID3D12GraphicsCommandList*, ListState> g_lists;  // nodes never erased: pointers stay valid
		thread_local ID3D12GraphicsCommandList*                    t_list = nullptr;
		thread_local ListState*                                    t_state = nullptr;

		ListState& StateOf(ID3D12GraphicsCommandList* l)
		{
			if (t_list == l && t_state) return *t_state;
			std::scoped_lock lock(g_listLock);
			t_state = &g_lists[l];
			t_list = l;
			return *t_state;
		}

		bool InSelf(const void* ra)
		{
			const auto a = reinterpret_cast<std::uintptr_t>(ra);
			return a >= g_selfLo && a < g_selfHi;
		}
		void Reason(const std::string& why)
		{
			std::scoped_lock l(g_reasonLock);
			if (g_reasons[why]++ == 0 && g_reasons.size() < 60) log::Info("ucam12: not patched: {}", why);
		}

		std::uint64_t Hash(const void* p, std::size_t n)
		{
			std::uint64_t h = 1469598103934665603ull ^ n;
			const auto*   b = static_cast<const std::uint8_t*>(p);
			for (std::size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 1099511628211ull;
			return h;
		}

		bool EnsureBuffer(ID3D12Device* dev)
		{
			if (g_buf) return true;
			std::scoped_lock l(g_bufLock);
			if (g_buf) return true;
			D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
			D3D12_RESOURCE_DESC   d{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, kSlots * kSlotSize, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
			ComPtr<ID3D12Resource> r;
			if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r)))) {
				log::Info("ucam12: constant buffer creation failed");
				return false;
			}
			void* p = nullptr;
			D3D12_RANGE none{ 0, 0 };
			if (FAILED(r->Map(0, &none, &p)) || !p) return false;
			std::memset(p, 0, kSlots * kSlotSize);
			g_mapped = static_cast<std::uint8_t*>(p);
			g_zeroVa = r->GetGPUVirtualAddress();
			g_buf = r;
			return true;
		}

		HRESULT STDMETHODCALLTYPE HookCreateRs(ID3D12Device* dev, UINT mask, const void* blob, SIZE_T n, REFIID riid, void** out)
		{
			if (!g_on.load(std::memory_order_relaxed) || !blob || !out || InSelf(_ReturnAddress())) return o_createRs(dev, mask, blob, n, riid, out);
			g_rsSeen.fetch_add(1, std::memory_order_relaxed);
			std::vector<std::uint8_t> p;
			std::uint32_t             idx = 0;
			std::string               why;
			if (EnsureBuffer(dev) && rootsig::AppendRootCbv(blob, n, kReg, kSpace, p, idx, why)) {
				const HRESULT hr = o_createRs(dev, mask, p.data(), p.size(), riid, out);
				if (SUCCEEDED(hr) && *out) {
					std::unique_lock l(g_rsLock);
					g_rs[*out] = idx;
					g_rsPatched.fetch_add(1, std::memory_order_relaxed);
					return hr;
				}
				why = std::format("device refused the patched root signature (0x{:08X})", static_cast<unsigned>(hr));
			}
			Reason("root signature: " + why);
			const HRESULT hr = o_createRs(dev, mask, blob, n, riid, out);
			if (SUCCEEDED(hr) && *out) {  // an address reused by an unpatched one
				std::unique_lock l(g_rsLock);
				g_rs.erase(*out);
			}
			return hr;
		}

		int ParamOf(void* rs)
		{
			if (!rs) return -1;
			std::shared_lock l(g_rsLock);
			const auto it = g_rs.find(rs);
			return it == g_rs.end() ? -1 : static_cast<int>(it->second);
		}

		void SetOurs(ID3D12GraphicsCommandList* l, ListState& s)
		{
			const D3D12_GPU_VIRTUAL_ADDRESS live = g_liveVa.load(std::memory_order_relaxed);
			const bool                      move = s.move && live && g_moving.load(std::memory_order_relaxed);
			l->SetGraphicsRootConstantBufferView(static_cast<UINT>(s.param), move ? live : g_zeroVa);
			s.setMove = move;
		}

		void AfterSetRs(ID3D12GraphicsCommandList* l, ID3D12RootSignature* rs);
		void STDMETHODCALLTYPE HookSetRs(ID3D12GraphicsCommandList* l, ID3D12RootSignature* rs)
		{
			o_setRs(l, rs);
			AfterSetRs(l, rs);
		}

		// Drivers put their own functions straight into a command list's vtable for the hot calls (NVIDIA: every list has
		// its own vtable whose SetGraphicsRootSignature / SetPipelineState are in nvwgf2umx.dll), so the functions hooked
		// from photomode's own list are never called by the game's. Each new function seen in a game list gets a hook.
		constexpr int kAlt = 4;
		using SetPsoFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
		SetRsFn  g_altRsOrig[kAlt]{};
		SetPsoFn g_altPsoOrig[kAlt]{};
		void*    g_altRsTarget[kAlt]{};
		void*    g_altPsoTarget[kAlt]{};
		void*    g_psoTarget = nullptr;
		template <int N> void STDMETHODCALLTYPE AltSetRs(ID3D12GraphicsCommandList* l, ID3D12RootSignature* rs)
		{
			g_altRsOrig[N](l, rs);
			AfterSetRs(l, rs);
		}
		template <int N> void STDMETHODCALLTYPE AltSetPso(ID3D12GraphicsCommandList* l, ID3D12PipelineState* p)
		{
			g_altPsoOrig[N](l, p);
			OnSetPso(l, p);
		}
		void* const kAltRs[kAlt]{ reinterpret_cast<void*>(&AltSetRs<0>), reinterpret_cast<void*>(&AltSetRs<1>), reinterpret_cast<void*>(&AltSetRs<2>), reinterpret_cast<void*>(&AltSetRs<3>) };
		void* const kAltPso[kAlt]{ reinterpret_cast<void*>(&AltSetPso<0>), reinterpret_cast<void*>(&AltSetPso<1>), reinterpret_cast<void*>(&AltSetPso<2>), reinterpret_cast<void*>(&AltSetPso<3>) };

		void LearnOne(void* fn, void* primary, void** targets, void* const* detours, void** origs, const char* what)
		{
			if (!fn || fn == primary) return;
			for (int i = 0; i < kAlt; ++i) {
				if (targets[i] == fn) return;
				if (targets[i]) continue;
				targets[i] = fn;
				HMODULE mod = nullptr;
				char    name[MAX_PATH]{};
				if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(fn), &mod) && mod)
					GetModuleBaseNameA(GetCurrentProcess(), mod, name, MAX_PATH);
				MH_STATUS st = MH_CreateHook(fn, detours[i], &origs[i]);
				if (st == MH_OK) st = MH_EnableHook(fn);
				log::Info("ucam12: the game's command lists call {} in {} directly: hooked there too ({})", what, name, MH_StatusToString(st));
				return;
			}
		}
		void Learn(ID3D12GraphicsCommandList* l)
		{
			thread_local void** last = nullptr;
			void** v = *reinterpret_cast<void***>(l);
			if (v == last) return;
			last = v;
			static std::mutex                m;
			static std::unordered_set<void*> seen;
			std::scoped_lock                 lk(m);
			if (!seen.insert(v).second) return;
			LearnOne(v[vt::D3D12List_SetGraphicsRootSignature()], g_setRsTarget, g_altRsTarget, kAltRs, reinterpret_cast<void**>(g_altRsOrig), "SetGraphicsRootSignature");
			LearnOne(v[vt::D3D12List_SetPipelineState()], g_psoTarget, g_altPsoTarget, kAltPso, reinterpret_cast<void**>(g_altPsoOrig), "SetPipelineState");
		}

		void AfterSetRs(ID3D12GraphicsCommandList* l, ID3D12RootSignature* rs)
		{
			if (!g_on.load(std::memory_order_relaxed)) return;
			auto& s = StateOf(l);
			s.param = ParamOf(rs);
			g_rsSets.fetch_add(1, std::memory_order_relaxed);
			if (s.param >= 0) {
				g_rsSetsPatched.fetch_add(1, std::memory_order_relaxed);
				SetOurs(l, s);
			}
		}

		// the patched vertex shader for this bytecode (cached), or nullptr
		std::shared_ptr<Patched> PatchVs(const D3D12_SHADER_BYTECODE& vs)
		{
			const std::uint64_t h = Hash(vs.pShaderBytecode, vs.BytecodeLength);
			{
				std::scoped_lock l(g_vsLock);
				if (auto it = g_vs.find(h); it != g_vs.end()) return it->second;
			}
			auto       r = std::make_shared<Patched>();
			const auto t0 = std::chrono::steady_clock::now();
			std::string why;
			switch (dxil::Classify(vs.pShaderBytecode, vs.BytecodeLength)) {
			case dxil::Kind::Dxil:
				r->ok = dxil::PatchPositionOutput(vs.pShaderBytecode, vs.BytecodeLength, kReg, kSpace, r->code, why);
				if (!r->ok) Reason("DXIL: " + why.substr(0, 300));
				break;
			case dxil::Kind::Dxbc: Reason("DXBC vertex shader (SM5.x path not wired for D3D12 yet)"); break;
			default: Reason("unknown bytecode"); break;
			}
			g_patchUs.fetch_add(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count(), std::memory_order_relaxed);
			std::scoped_lock l(g_vsLock);
			auto [it, fresh] = g_vs.emplace(h, r);
			if (fresh) g_vsUnique.fetch_add(1, std::memory_order_relaxed);
			return it->second;
		}

		void CountKind(const D3D12_SHADER_BYTECODE& vs)
		{
			switch (dxil::Classify(vs.pShaderBytecode, vs.BytecodeLength)) {
			case dxil::Kind::Dxil: g_psoDxil.fetch_add(1, std::memory_order_relaxed); break;
			case dxil::Kind::Dxbc: g_psoDxbc.fetch_add(1, std::memory_order_relaxed); break;
			default: break;
			}
		}

		// ---- pipeline state streams ----
		struct Sub { int type; std::size_t data; std::size_t size; };
		bool Walk(const D3D12_PIPELINE_STATE_STREAM_DESC* desc, std::vector<Sub>& subs, int& unknownType)
		{
			const auto* start = static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream);
			std::size_t off = 0;
			const std::size_t end = desc->SizeInBytes;
			auto align = [](std::size_t v, std::size_t a) { return (v + a - 1) & ~(a - 1); };
			while (off + sizeof(int) <= end) {
				int type = 0;
				std::memcpy(&type, start + off, sizeof(int));
				std::size_t size = 0, al = 4;
				switch (type) {
				case 0: size = sizeof(void*), al = sizeof(void*); break;
				case 1: case 2: case 3: case 4: case 5: case 6: case 24: case 25: size = sizeof(D3D12_SHADER_BYTECODE), al = alignof(D3D12_SHADER_BYTECODE); break;
				case 7: size = sizeof(D3D12_STREAM_OUTPUT_DESC), al = alignof(D3D12_STREAM_OUTPUT_DESC); break;
				case 8: size = sizeof(D3D12_BLEND_DESC); break;
				case 9: size = 4; break;
				case 10: size = sizeof(D3D12_RASTERIZER_DESC); break;
				case 11: size = sizeof(D3D12_DEPTH_STENCIL_DESC); break;
				case 12: size = sizeof(D3D12_INPUT_LAYOUT_DESC), al = alignof(D3D12_INPUT_LAYOUT_DESC); break;
				case 13: case 14: case 16: case 18: case 20: size = 4; break;
				case 15: size = sizeof(D3D12_RT_FORMAT_ARRAY); break;
				case 17: size = sizeof(DXGI_SAMPLE_DESC); break;
				case 19: size = sizeof(D3D12_CACHED_PIPELINE_STATE), al = alignof(D3D12_CACHED_PIPELINE_STATE); break;
				case 21: size = sizeof(D3D12_DEPTH_STENCIL_DESC1); break;
				case 22: size = sizeof(D3D12_VIEW_INSTANCING_DESC), al = alignof(D3D12_VIEW_INSTANCING_DESC); break;
				case 26: size = 60; break;  // DEPTH_STENCIL2
				case 27: size = 44; break;  // RASTERIZER1
				case 28: size = 40; break;  // RASTERIZER2
				case 29: size = 2 * sizeof(void*), al = sizeof(void*); break;  // SERIALIZED_ROOT_SIGNATURE (blob, size)
				default: unknownType = type; return false;
				}
				const std::size_t data = align(off + sizeof(int), al);
				if (data + size > end) return false;
				subs.push_back({ type, data, size });
				off = align(data + size, sizeof(void*));
			}
			return true;
		}
	}

	namespace
	{
		// render passes bind targets too (instead of OMSetRenderTargets)
		void STDMETHODCALLTYPE HookBeginPass(ID3D12GraphicsCommandList4* l, UINT n, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts, const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds,
			D3D12_RENDER_PASS_FLAGS flags)
		{
			if (g_on.load(std::memory_order_relaxed)) {
				g_passes.fetch_add(1, std::memory_order_relaxed);
				ID3D12Resource* res = ds && g_moving.load(std::memory_order_relaxed) ? depth::Dsv12Resource(ds->cpuDescriptor, l) : nullptr;
				OnSetRenderTargets(l, ds != nullptr, res);
			}
			o_beginPass(l, n, rts, ds, flags);
		}
		std::atomic<int> g_libsSeen{ 0 };
		HRESULT STDMETHODCALLTYPE HookCreateLib(ID3D12Device1* d, const void* blob, SIZE_T n, REFIID riid, void** out)
		{
			const HRESULT hr = o_createLib(d, blob, n, riid, out);
			if (g_on.load(std::memory_order_relaxed) && !InSelf(_ReturnAddress()) && g_libsSeen.fetch_add(1) == 0)
				log::Info("ucam12: the game uses pipeline libraries ({} bytes): cached pipelines with patchable vertex shaders are refused so the game creates them anew", n);
			return hr;
		}
		// a cached pipeline would carry the original vertex shader: "not found", and the game creates it (patched)
		HRESULT STDMETHODCALLTYPE HookLoadGfx(ID3D12PipelineLibrary* lib, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out)
		{
			if (g_on.load(std::memory_order_relaxed) && desc && desc->VS.pShaderBytecode) {
				g_libLoads.fetch_add(1, std::memory_order_relaxed);
				if (ParamOf(desc->pRootSignature) >= 0) {
					g_libRefused.fetch_add(1, std::memory_order_relaxed);
					return E_INVALIDARG;
				}
			}
			return o_loadGfx(lib, name, desc, riid, out);
		}
		HRESULT STDMETHODCALLTYPE HookLoadStream(ID3D12PipelineLibrary1* lib, LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out)
		{
			if (g_on.load(std::memory_order_relaxed) && desc && desc->pPipelineStateSubobjectStream) {
				std::vector<Sub> subs;
				int              unknown = -1;
				if (Walk(desc, subs, unknown)) {
					const auto* base = static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream);
					void*       rs = nullptr;
					bool        vs = false;
					for (const auto& s : subs) {
						if (s.type == 0) std::memcpy(&rs, base + s.data, sizeof(void*));
						if (s.type == 1) vs = reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + s.data)->pShaderBytecode != nullptr;
					}
					if (vs) {
						g_libLoads.fetch_add(1, std::memory_order_relaxed);
						if (ParamOf(rs) >= 0) {
							g_libRefused.fetch_add(1, std::memory_order_relaxed);
							return E_INVALIDARG;
						}
					}
				}
			}
			return o_loadStream(lib, name, desc, riid, out);
		}
	}

	void Install(ID3D12Device* dev, ID3D12GraphicsCommandList* list)
	{
		if (!dev || !list || !ucam::Enabled()) return;  // like D3D11: only when on at startup
		HMODULE self = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Install), &self);
		MODULEINFO mi{};
		if (self && GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof(mi))) {
			g_selfLo = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
			g_selfHi = g_selfLo + mi.SizeOfImage;
			wchar_t buf[MAX_PATH]{};
			GetModuleFileNameW(self, buf, MAX_PATH);
			g_dir = std::filesystem::path(buf).parent_path().wstring();
		}
		void** dv = *reinterpret_cast<void***>(dev);
		void** lv = *reinterpret_cast<void***>(list);
		MH_STATUS a = MH_CreateHook(dv[vt::D3D12Dev_CreateRootSignature()], reinterpret_cast<void*>(&HookCreateRs), reinterpret_cast<void**>(&o_createRs));
		if (a == MH_OK) a = MH_EnableHook(dv[vt::D3D12Dev_CreateRootSignature()]);
		g_setRsTarget = lv[vt::D3D12List_SetGraphicsRootSignature()];
		g_psoTarget = lv[vt::D3D12List_SetPipelineState()];
		MH_STATUS b = MH_CreateHook(lv[vt::D3D12List_SetGraphicsRootSignature()], reinterpret_cast<void*>(&HookSetRs), reinterpret_cast<void**>(&o_setRs));
		if (b == MH_OK) b = MH_EnableHook(lv[vt::D3D12List_SetGraphicsRootSignature()]);
		ComPtr<ID3D12GraphicsCommandList4> l4;
		if (SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l4)))) {
			void* t = (*reinterpret_cast<void***>(l4.Get()))[vt::D3D12List4_BeginRenderPass()];
			if (MH_CreateHook(t, reinterpret_cast<void*>(&HookBeginPass), reinterpret_cast<void**>(&o_beginPass)) == MH_OK) MH_EnableHook(t);
		}
		ComPtr<ID3D12Device1> d1;
		if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) {
			void** d1v = *reinterpret_cast<void***>(d1.Get());
			if (MH_CreateHook(d1v[vt::D3D12Dev1_CreatePipelineLibrary()], reinterpret_cast<void*>(&HookCreateLib), reinterpret_cast<void**>(&o_createLib)) == MH_OK)
				MH_EnableHook(d1v[vt::D3D12Dev1_CreatePipelineLibrary()]);
			ComPtr<ID3D12PipelineLibrary> lib;
			if (o_createLib && SUCCEEDED(o_createLib(d1.Get(), nullptr, 0, IID_PPV_ARGS(&lib)))) {
				void** lvt = *reinterpret_cast<void***>(lib.Get());
				if (MH_CreateHook(lvt[vt::D3D12Lib_LoadGraphicsPipeline()], reinterpret_cast<void*>(&HookLoadGfx), reinterpret_cast<void**>(&o_loadGfx)) == MH_OK)
					MH_EnableHook(lvt[vt::D3D12Lib_LoadGraphicsPipeline()]);
				ComPtr<ID3D12PipelineLibrary1> lib1;
				if (SUCCEEDED(lib.As(&lib1)) &&
					MH_CreateHook(lvt[vt::D3D12Lib1_LoadPipeline()], reinterpret_cast<void*>(&HookLoadStream), reinterpret_cast<void**>(&o_loadStream)) == MH_OK)
					MH_EnableHook(lvt[vt::D3D12Lib1_LoadPipeline()]);
			}
		}
		const bool dxc = dxil::Load(g_dir);
		g_on = a == MH_OK && b == MH_OK;
		log::Info("ucam12: D3D12 universal camera {} (CreateRootSignature {} / SetGraphicsRootSignature {}); DXC {}", g_on ? "on" : "FAILED", MH_StatusToString(a),
			MH_StatusToString(b), dxil::LoadedFrom());
		if (!dxc) log::Info("ucam12: no dxcompiler.dll + dxil.dll found (put them in {}\\dxc or set PM_DXC_DIR): SM6 shaders will not move", std::filesystem::path(g_dir).string());
	}
	bool Installed() { return g_on; }
	bool Patched()
	{
		std::shared_lock l(g_psoLock);
		return !g_patchedPsos.empty();
	}

	HRESULT CreateGraphicsPso(CreatePsoFn orig, ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc, REFIID riid, void** out)
	{
		if (!g_on.load(std::memory_order_relaxed) || !desc || !out || !desc->VS.pShaderBytecode) return orig(dev, desc, riid, out);
		g_psoSeen.fetch_add(1, std::memory_order_relaxed);
		CountKind(desc->VS);
		const int param = ParamOf(desc->pRootSignature);
		if (param < 0) {
			g_psoNoRs.fetch_add(1, std::memory_order_relaxed);
			return orig(dev, desc, riid, out);
		}
		const bool tess = desc->DS.pShaderBytecode != nullptr;
		if (tess) g_psoTess.fetch_add(1, std::memory_order_relaxed);
		if (desc->GS.pShaderBytecode || (desc->HS.pShaderBytecode && !tess)) return orig(dev, desc, riid, out);
		if (desc->StreamOutput.NumEntries) {
			g_psoSo.fetch_add(1, std::memory_order_relaxed);
			return orig(dev, desc, riid, out);
		}
		// the stage that outputs the clip-space position: the domain shader when the pipeline tessellates
		const auto p = PatchVs(tess ? desc->DS : desc->VS);
		if (!p->ok) {
			g_psoRefused.fetch_add(1, std::memory_order_relaxed);
			return orig(dev, desc, riid, out);
		}
		D3D12_GRAPHICS_PIPELINE_STATE_DESC d = *desc;
		(tess ? d.DS : d.VS) = { p->code.data(), p->code.size() };
		d.CachedPSO = {};  // the cached blob is for the original shaders
		const HRESULT hr = orig(dev, &d, riid, out);
		if (SUCCEEDED(hr)) {
			g_psoPatched.fetch_add(1, std::memory_order_relaxed);
			if (*out) NotePso(*out, true);
			return hr;
		}
		if (g_psoFailed.fetch_add(1) < 5) log::Info("ucam12: the device refused a patched pipeline (0x{:08X}); using the original", static_cast<unsigned>(hr));
		return orig(dev, desc, riid, out);
	}

	HRESULT CreateStreamPso(CreateStreamFn orig, ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* desc, REFIID riid, void** out)
	{
		if (!g_on.load(std::memory_order_relaxed) || !desc || !out || !desc->pPipelineStateSubobjectStream) return orig(dev, desc, riid, out);
		std::vector<Sub> subs;
		int              unknown = -1;
		const bool       parsed = Walk(desc, subs, unknown);
		const auto*      base = static_cast<const std::uint8_t*>(desc->pPipelineStateSubobjectStream);
		if (g_streamLogged.fetch_add(1) < 3) {
			std::string t;
			for (const auto& s : subs) t += std::format("{} ", s.type);
			log::Info("ucam12: stream PSO subobjects: {}{} ({} bytes)", t, parsed ? "" : std::format("+ unknown type {}", unknown), desc->SizeInBytes);
		}
		if (!parsed) {
			if (g_streamUnparsed.fetch_add(1) == 0) log::Info("ucam12: a stream PSO has subobject type {} (unknown): such pipelines are left alone", unknown);
			return orig(dev, desc, riid, out);
		}
		const Sub* vs = nullptr;
		const Sub* ds = nullptr;
		void*      rs = nullptr;
		bool       mesh = false, tess = false, hs = false, gs = false, so = false, cached = false;
		for (const auto& s : subs) {
			switch (s.type) {
			case 0: std::memcpy(&rs, base + s.data, sizeof(void*)); break;
			case 1: vs = &s; break;
			case 3:
				if (reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + s.data)->pShaderBytecode) tess = true, ds = &s;
				break;
			case 4: hs |= reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + s.data)->pShaderBytecode != nullptr; break;
			case 5: gs |= reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + s.data)->pShaderBytecode != nullptr; break;
			case 7: so |= reinterpret_cast<const D3D12_STREAM_OUTPUT_DESC*>(base + s.data)->NumEntries != 0; break;
			case 19: cached |= reinterpret_cast<const D3D12_CACHED_PIPELINE_STATE*>(base + s.data)->CachedBlobSizeInBytes != 0; break;
			case 25: mesh |= reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + s.data)->pShaderBytecode != nullptr; break;
			default: break;
			}
		}
		const D3D12_SHADER_BYTECODE* vsb = vs ? reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + vs->data) : nullptr;
		if (mesh) g_psoMesh.fetch_add(1, std::memory_order_relaxed);
		if (!vsb || !vsb->pShaderBytecode) return orig(dev, desc, riid, out);  // compute or mesh pipelines
		g_streamSeen.fetch_add(1, std::memory_order_relaxed);
		g_psoSeen.fetch_add(1, std::memory_order_relaxed);
		CountKind(*vsb);
		const int param = ParamOf(rs);
		if (param < 0) {
			g_psoNoRs.fetch_add(1, std::memory_order_relaxed);
			return orig(dev, desc, riid, out);
		}
		if (tess) g_psoTess.fetch_add(1, std::memory_order_relaxed);
		if (gs || (hs && !tess)) return orig(dev, desc, riid, out);
		if (so) {
			g_psoSo.fetch_add(1, std::memory_order_relaxed);
			return orig(dev, desc, riid, out);
		}
		const Sub* stage = tess ? ds : vs;  // the stage that outputs the position
		const auto p = PatchVs(*reinterpret_cast<const D3D12_SHADER_BYTECODE*>(base + stage->data));
		if (!p->ok) {
			g_psoRefused.fetch_add(1, std::memory_order_relaxed);
			return orig(dev, desc, riid, out);
		}
		std::vector<std::uint8_t> copy(base, base + desc->SizeInBytes);
		const D3D12_SHADER_BYTECODE nb{ p->code.data(), p->code.size() };
		std::memcpy(copy.data() + stage->data, &nb, sizeof(nb));
		for (const auto& s : subs)
			if (s.type == 19 && cached) std::memset(copy.data() + s.data, 0, sizeof(D3D12_CACHED_PIPELINE_STATE));
		const D3D12_PIPELINE_STATE_STREAM_DESC nd{ desc->SizeInBytes, copy.data() };
		const HRESULT                          hr = orig(dev, &nd, riid, out);
		if (SUCCEEDED(hr)) {
			g_psoPatched.fetch_add(1, std::memory_order_relaxed);
			if (*out) NotePso(*out, true);
			return hr;
		}
		if (g_psoFailed.fetch_add(1) < 5) log::Info("ucam12: the device refused a patched stream pipeline (0x{:08X}); using the original", static_cast<unsigned>(hr));
		return orig(dev, desc, riid, out);
	}

	void OnReset(ID3D12GraphicsCommandList* l)
	{
		if (!g_on.load(std::memory_order_relaxed)) return;
		Learn(l);
		auto& s = StateOf(l);
		s = {};
	}

	void OnSetPso(ID3D12GraphicsCommandList* l, ID3D12PipelineState* p)
	{
		if (!g_on.load(std::memory_order_relaxed) || !g_moving.load(std::memory_order_relaxed)) return;
		std::shared_lock lk(g_psoLock);
		StateOf(l).psoPatched = p && g_patchedPsos.count(p) != 0;
	}

	void OnDraw(ID3D12GraphicsCommandList* l, bool indirect)
	{
		if (!g_on.load(std::memory_order_relaxed) || !g_moving.load(std::memory_order_relaxed)) return;
		const auto& s = StateOf(l);
		g_draws.fetch_add(1, std::memory_order_relaxed);
		if (indirect) g_drawsIndirect.fetch_add(1, std::memory_order_relaxed);
		if (s.param >= 0) g_drawsParam.fetch_add(1, std::memory_order_relaxed);
		if (s.setMove) g_drawsMove.fetch_add(1, std::memory_order_relaxed);
		if (s.psoPatched) g_drawsPatched.fetch_add(1, std::memory_order_relaxed);
		if (s.setMove && s.psoPatched) g_drawsMovePatched.fetch_add(1, std::memory_order_relaxed);
	}

	bool WantsDepthLookup() { return g_on.load(std::memory_order_relaxed) && g_moving.load(std::memory_order_relaxed); }

	namespace
	{
		bool SceneDepth(ID3D12Resource* r)
		{
			if (!r) return false;
			if (ucam::ScopeAny()) return true;
			if (void* cand = depth::CandidateKey(); cand) {
				if (r == cand) return true;
				// Engines with temporal upscaling ping-pong two identical depth buffers (this frame's and last frame's):
				// the candidate is picked from last frame, so its twin (same size and format) is this frame's scene.
				const auto a = r->GetDesc(), b = static_cast<ID3D12Resource*>(cand)->GetDesc();
				return a.Dimension == b.Dimension && a.Width == b.Width && a.Height == b.Height && a.Format == b.Format && a.DepthOrArraySize == b.DepthOrArraySize &&
					   a.SampleDesc.Count == b.SampleDesc.Count && a.MipLevels == b.MipLevels;
			}
			const std::uint32_t w = g_bbW, h = g_bbH;
			if (!w || !h) return false;
			const auto   d = r->GetDesc();
			const double a = static_cast<double>(w) / h;
			return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize == 1 && d.Height && d.Width >= w * 0.3 &&
				   std::abs(static_cast<double>(d.Width) / d.Height - a) < a * 0.03;
		}
	}

	namespace
	{
		std::mutex                     g_boundLock;
		std::map<ID3D12Resource*, int> g_bound;
		std::string Describe(ID3D12Resource* r)
		{
			const auto d = r->GetDesc();
			return std::format("{:p} {}x{} fmt {} arr {} ms {}", static_cast<void*>(r), d.Width, d.Height, static_cast<int>(d.Format), d.DepthOrArraySize, d.SampleDesc.Count);
		}
		std::string BoundReport()
		{
			std::scoped_lock lk(g_boundLock);
			std::string      t = std::format("; candidate {}", depth::CandidateKey() ? Describe(static_cast<ID3D12Resource*>(depth::CandidateKey())) : std::string("none"));
			for (const auto& [r, c] : g_bound) t += std::format("; bound {}x {}", c, Describe(r));
			g_bound.clear();
			return t;
		}
	}

	void OnSetRenderTargets(ID3D12GraphicsCommandList* l, bool hasDsv, ID3D12Resource* depthRes)
	{
		if (!g_on.load(std::memory_order_relaxed)) return;
		Learn(l);
		auto& s = StateOf(l);
		s.move = hasDsv && g_moving.load(std::memory_order_relaxed) && (depthRes ? SceneDepth(depthRes) : ucam::ScopeAny());
		g_binds.fetch_add(1, std::memory_order_relaxed);
		if (hasDsv) g_bindsDsv.fetch_add(1, std::memory_order_relaxed);
		if (depthRes) g_bindsKnown.fetch_add(1, std::memory_order_relaxed);
		if (s.move) g_moveBinds.fetch_add(1, std::memory_order_relaxed);
		if (depthRes && g_moving.load(std::memory_order_relaxed)) {  // diagnostics: which depth buffers the scene binds
			std::scoped_lock lk(g_boundLock);
			if (g_bound.size() < 64) ++g_bound[depthRes];
		}
		if (s.param >= 0 && s.setMove != s.move) SetOurs(l, s);
	}

	void OnPresent(const float rows[6][4], bool floating, std::uint32_t bbW, std::uint32_t bbH)
	{
		if (!g_on.load(std::memory_order_relaxed)) return;
		g_bbW = bbW;
		g_bbH = bbH;
		if (g_mapped) {
			g_slot = g_slot % (kSlots - 1) + 1;
			std::memcpy(g_mapped + g_slot * kSlotSize, rows, dxil::kConstantRows * 16);
			g_liveVa = g_zeroVa + g_slot * kSlotSize;
		}
		g_moving = floating && g_mapped;
		g_presents.fetch_add(1, std::memory_order_relaxed);
		static int frame = 0;
		if (floating && ++frame % 3000 == 0) log::Info("ucam12: {}", Status());
	}

	std::string Status()
	{
		if (!g_on) return "D3D12 universal camera not installed";
		std::string r;
		{
			std::scoped_lock l(g_reasonLock);
			int n = 0;
			for (const auto& [k, v] : g_reasons)
				if (n++ < 8) r += std::format("; {}x {}", v, k.substr(0, 80));
		}
		float rw[6][4]{};
		if (g_mapped) std::memcpy(rw, g_mapped + g_slot * kSlotSize, sizeof(rw));
		r += std::format("; live slot {} va 0x{:X} (zero 0x{:X}) rows D0 ({:.3g} {:.3g} {:.3g} {:.3g}) D2 ({:.3g} {:.3g} {:.3g} {:.3g}) D3 ({:.3g} {:.3g} {:.3g} {:.3g}) c ({:.3g} {:.3g} {:.3g} {:.3g}) g {:.3g}",
			g_slot, g_liveVa.load(), g_zeroVa, rw[0][0], rw[0][1], rw[0][2], rw[0][3], rw[2][0], rw[2][1], rw[2][2], rw[2][3], rw[3][0], rw[3][1], rw[3][2], rw[3][3], rw[4][0], rw[4][1],
			rw[4][2], rw[4][3], rw[5][0]);
		const double n = std::max(1, g_presents.exchange(0));  // (frame generation presents more often than the game renders)
		const auto   per = [&](std::atomic<int>& c) { return c.exchange(0) / n; };
		const double binds = per(g_binds), bindsDsv = per(g_bindsDsv), bindsKnown = per(g_bindsKnown), moved = per(g_moveBinds), passes = per(g_passes), sets = per(g_rsSets),
					 setsP = per(g_rsSetsPatched), draws = per(g_draws), ind = per(g_drawsIndirect), dParam = per(g_drawsParam), dMove = per(g_drawsMove), dPat = per(g_drawsPatched),
					 dBoth = per(g_drawsMovePatched);
		return std::format("D3D12: root signatures {}/{} patched; pipelines with a VS {} ({} stream, DXIL {}, DXBC {}), patched {}, unpatched root sig {}, "
						   "tessellation {}, stream-out {}, shader refused {}, device refused {}, unparsed streams {}, mesh {}; {} unique VS, {:.1f} s patching; "
						   "per present since the last status ({:.0f} presents): target binds {:.1f} (with depth {:.1f}, known {:.1f}, moved {:.1f}; {:.1f} through render passes), "
						   "root signature sets {:.1f} (patched {:.1f}); draws while floating {:.1f} ({:.1f} indirect): our CBV bound {:.1f}, moving {:.1f}, patched PSO {:.1f}, "
						   "moving+patched {:.1f}; pipeline libraries {} (loads {}, refused {}){}",
			g_rsPatched.load(), g_rsSeen.load(), g_psoSeen.load(), g_streamSeen.load(), g_psoDxil.load(), g_psoDxbc.load(), g_psoPatched.load(), g_psoNoRs.load(),
			g_psoTess.load(), g_psoSo.load(), g_psoRefused.load(), g_psoFailed.load(), g_streamUnparsed.load(), g_psoMesh.load(), g_vsUnique.load(), g_patchUs.load() / 1e6, n,
			binds, bindsDsv, bindsKnown, moved, passes, sets, setsP, draws, ind, dParam, dMove, dPat, dBoth, g_libsSeen.load(), g_libLoads.load(), g_libRefused.load(), r) + BoundReport();
	}
}
