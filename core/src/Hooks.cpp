#include <unordered_map>
#include "Hooks.h"
#include "InputBlock.h"
#include "VkHook.h"

#include "CrashLog.h"
#include "Depth.h"
#include "Dx9Depth.h"
#include "HudFilter.h"
#include "Log.h"
#include "Photomode.h"
#include "TimeHook.h"
#include "UniversalCamera.h"
#include "UniversalCamera12.h"

#include <MinHook.h>
#include <d3d11.h>
#include <d3d9.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int Factory_CreateSwapChain();
	int Factory2_CreateSwapChainForHwnd();
	int Factory2_CreateSwapChainForCoreWindow();
	int Factory2_CreateSwapChainForComposition();
}

namespace pm::hooks
{
	namespace
	{
		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
		using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
		using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
		using ExecuteFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);

		PresentFn       g_present = nullptr;
		Present1Fn      g_present1 = nullptr;
		ResizeBuffersFn g_resize = nullptr;
		ExecuteFn       g_execute = nullptr;

		thread_local bool g_inPresent = false;  // Present1 may call Present internally; handle a frame once

		// Which queue presents which swap chain. Drawing on any other queue races the real presenter (e.g. FSR 3
		// frame generation presents from its own queue) and gets the device removed, so this must be exact.
		std::mutex                                                              g_queueLock;
		std::vector<std::pair<void*, ID3D12CommandQueue*>>                      g_swapQueues;   // from swap-chain creation
		std::vector<std::pair<ID3D12Device*, std::vector<ID3D12CommandQueue*>>> g_directQueues; // DIRECT queues seen per device
		std::atomic<ID3D12CommandQueue*>                                        g_lastSeen{ nullptr };
		std::atomic<ID3D12CommandQueue*>                                        g_ownQueue{ nullptr };
		void*                                                                   g_queueVtbl = nullptr;  // command-queue class signature

		using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
		using CreateForHwndFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
		using CreateForCoreWindowFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*,
			IDXGISwapChain1**);
		using CreateForCompositionFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
		CreateSwapChainFn      g_createSwapChain = nullptr;
		CreateForHwndFn        g_createForHwnd = nullptr;
		CreateForCoreWindowFn  g_createForCoreWindow = nullptr;
		CreateForCompositionFn g_createForComposition = nullptr;

		void RecordSwapChain(IUnknown* device, IUnknown* sc)
		{
			if (!device || !sc) return;
			ComPtr<ID3D12CommandQueue> q;
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(&q)))) return;  // a D3D11 swap chain
			ComPtr<ID3D12Device> d12;
			if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&d12)))) depth::HookDevice12(d12.Get());  // (a game's own Agility SDK runtime)
			std::scoped_lock l(g_queueLock);
			g_swapQueues.emplace_back(sc, q.Get());
			log::Info("dx12: swap chain created on its present queue (recorded)");
		}

		HRESULT STDMETHODCALLTYPE HookCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out)
		{
			const HRESULT hr = g_createSwapChain(f, dev, d, out);
			if (SUCCEEDED(hr) && out) RecordSwapChain(dev, *out);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HookCreateForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out)
		{
			const HRESULT hr = g_createForHwnd(f, dev, w, d, fs, o, out);
			if (SUCCEEDED(hr) && out) RecordSwapChain(dev, *out);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HookCreateForCoreWindow(IDXGIFactory2* f, IUnknown* dev, IUnknown* w, const DXGI_SWAP_CHAIN_DESC1* d, IDXGIOutput* o,
			IDXGISwapChain1** out)
		{
			const HRESULT hr = g_createForCoreWindow(f, dev, w, d, o, out);
			if (SUCCEEDED(hr) && out) RecordSwapChain(dev, *out);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HookCreateForComposition(IDXGIFactory2* f, IUnknown* dev, const DXGI_SWAP_CHAIN_DESC1* d, IDXGIOutput* o,
			IDXGISwapChain1** out)
		{
			const HRESULT hr = g_createForComposition(f, dev, d, o, out);
			if (SUCCEEDED(hr) && out) RecordSwapChain(dev, *out);
			return hr;
		}

		// Reads one pointer-sized value without crashing on unmapped memory.
		bool SafeRead(const void* p, void** out)
		{
			crash::SetProbing(true);
			bool ok = true;
			__try {
				*out = *static_cast<void* const*>(p);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				ok = false;
			}
			crash::SetProbing(false);
			return ok;
		}

		// Late injection: the swap chain object keeps a pointer to its queue. Look for a pointer in the first 2 KB of
		// the object whose target has the command-queue class signature (its vtable).
		ID3D12CommandQueue* ScanSwapChainForQueue(IDXGISwapChain* sc, ID3D12Device* dev)
		{
			if (!g_queueVtbl) return nullptr;
			const auto* base = reinterpret_cast<const std::uint8_t*>(sc);
			for (std::size_t off = 0; off < 2048; off += sizeof(void*)) {
				void* p = nullptr;
				void* vt = nullptr;
				if (!SafeRead(base + off, &p) || !p || !SafeRead(p, &vt) || vt != g_queueVtbl) continue;
				auto*                q = static_cast<ID3D12CommandQueue*>(p);
				ComPtr<ID3D12Device> qd;
				if (q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT && SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&qd))) && qd.Get() == dev) {
					log::Info("dx12: present queue found inside the swap chain (offset 0x{:X})", off);
					return q;
				}
			}
			return nullptr;
		}

		void OnFrame(IDXGISwapChain* sc, UINT flags)
		{
			if (g_inPresent || (flags & DXGI_PRESENT_TEST)) return;
			hud::SetBypass(true);  // photomode's own drawing is never filtered
			Photomode::Get().OnPresent(sc);
			hud::SetBypass(false);
			hud::OnPresent(sc);
			ucam::OnPresent(sc);
			timehook::OnPresent();
		}

		// ---- D3D9 ----
		using Present9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
		using Reset9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
		using SwapPresent9Fn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DSwapChain9*, const RECT*, const RECT*, HWND, const RGNDATA*, DWORD);
		Present9Fn     g_present9 = nullptr;
		Reset9Fn       g_reset9 = nullptr;
		SwapPresent9Fn g_swapPresent9 = nullptr;
		bool           g_inPresent9 = false;

		void OnFrame9(IDirect3DDevice9* dev)
		{
			if (g_inPresent9) return;
			g_inPresent9 = true;
			Photomode::Get().OnPresent9(dev);
			timehook::OnPresent();
			g_inPresent9 = false;
		}
		HRESULT STDMETHODCALLTYPE HookPresent9(IDirect3DDevice9* dev, const RECT* s, const RECT* d, HWND w, const RGNDATA* r)
		{
			OnFrame9(dev);
			return g_present9(dev, s, d, w, r);
		}
		HRESULT STDMETHODCALLTYPE HookSwapPresent9(IDirect3DSwapChain9* sc, const RECT* s, const RECT* d, HWND w, const RGNDATA* r, DWORD flags)
		{
			IDirect3DDevice9* dev = nullptr;
			if (SUCCEEDED(sc->GetDevice(&dev)) && dev) {
				OnFrame9(dev);
				dev->Release();
			}
			return g_swapPresent9(sc, s, d, w, r, flags);
		}
		HRESULT STDMETHODCALLTYPE HookReset9(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
		{
			Photomode::Get().OnReset9(true);   // default-pool objects (the overlay's) must be released first
			dx9depth::BeforeReset(dev);        // (and the depth INTZ textures)
			const HRESULT hr = g_reset9(dev, pp);
			static int logged = 0;
			if (FAILED(hr) || logged++ < 4)
				log::Info("d3d9: Reset {}x{} fmt {} depth {} {} -> 0x{:08X}", pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0, pp ? static_cast<int>(pp->BackBufferFormat) : 0,
					pp ? static_cast<int>(pp->AutoDepthStencilFormat) : 0, pp && pp->EnableAutoDepthStencil ? "auto" : "own", static_cast<unsigned>(hr));
			Photomode::Get().OnReset9(false);
			return hr;
		}

		// ---- OpenGL ----
		using SwapBuffersFn = BOOL(WINAPI*)(HDC);
		SwapBuffersFn g_wglSwap = nullptr;
		bool          g_inSwap = false;
		BOOL WINAPI   HookWglSwapBuffers(HDC dc)
		{
			if (!g_inSwap && wglGetCurrentContext()) {
				g_inSwap = true;
				Photomode::Get().OnPresentGL(dc);
				timehook::OnPresent();
				g_inSwap = false;
			}
			return g_wglSwap(dc);
		}

		std::recursive_mutex g_presentLock;

		// NVIDIA can present Vulkan frames through its own DXGI swap chain (possibly from a driver thread): those belong
		// to the Vulkan path, and must not even wait for the present lock (the Vulkan present may be holding it).
		bool VulkanOwned(IDXGISwapChain* sc)
		{
			if (vk::InPresent()) return true;
			DXGI_SWAP_CHAIN_DESC d{};
			return SUCCEEDED(sc->GetDesc(&d)) && vk::OwnsWindow(d.OutputWindow);
		}

		HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			if (!g_inPresent && VulkanOwned(sc)) return g_present(sc, sync, flags);
			std::scoped_lock pl(g_presentLock);
			OnFrame(sc, flags);
			const bool outer = !g_inPresent;
			g_inPresent = true;
			const HRESULT hr = g_present(sc, sync, flags);
			if (outer) g_inPresent = false;
			return hr;
		}

		HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain1* sc, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS* p)
		{
			if (!g_inPresent && VulkanOwned(sc)) return g_present1(sc, sync, flags, p);
			std::scoped_lock pl(g_presentLock);
			OnFrame(sc, flags);
			const bool outer = !g_inPresent;
			g_inPresent = true;
			const HRESULT hr = g_present1(sc, sync, flags, p);
			if (outer) g_inPresent = false;
			return hr;
		}

		HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl)
		{
			Photomode::Get().OnResizeBegin(sc);
			const HRESULT hr = g_resize(sc, n, w, h, f, fl);
			Photomode::Get().OnResizeEnd(sc);
			return hr;
		}

		void STDMETHODCALLTYPE HookExecute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
		{
			if (g_lastSeen.load(std::memory_order_relaxed) != q && q != g_ownQueue.load(std::memory_order_relaxed)) {
				g_lastSeen = q;
				if (q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
					ComPtr<ID3D12Device> dev;
					if (SUCCEEDED(q->GetDevice(IID_PPV_ARGS(&dev)))) {
						std::scoped_lock l(g_queueLock);
						auto it = std::find_if(g_directQueues.begin(), g_directQueues.end(), [&](auto& e) { return e.first == dev.Get(); });
						if (it == g_directQueues.end()) it = g_directQueues.insert(g_directQueues.end(), { dev.Get(), {} });
						if (std::find(it->second.begin(), it->second.end(), q) == it->second.end()) {
							it->second.push_back(q);
							log::Info("dx12: graphics queue #{} seen on this device", it->second.size());
						}
					}
				}
			}
			g_execute(q, n, lists);
		}

		bool Hook(void* target, void* detour, void** original, const char* name)
		{
			const auto c = MH_CreateHook(target, detour, original);
			if (c != MH_OK) {
				log::Info("hook {} failed: {}", name, MH_StatusToString(c));
				return false;
			}
			return true;
		}
	}

	std::recursive_mutex& PresentMutex() { return g_presentLock; }

	void MarkOwnQueue(ID3D12CommandQueue* q) { g_ownQueue = q; }

	int HookShared(void* target, void* detour, void** original)
	{
		static std::mutex                          m;
		static std::unordered_map<void*, void*>    outer;  // target -> the detour the game reaches first now
		std::scoped_lock                           l(m);
		auto        it    = outer.find(target);
		void* const where = it == outer.end() ? target : it->second;  // already hooked: hook that detour (it is ours)
		MH_STATUS   st    = MH_CreateHook(where, detour, original);
		if (st == MH_OK) st = MH_EnableHook(where);
		if (st == MH_OK) outer[target] = detour;
		return static_cast<int>(st);
	}

	ID3D12CommandQueue* QueueForSwapChain(IDXGISwapChain* sc, ID3D12Device* dev)
	{
		{
			std::scoped_lock l(g_queueLock);
			for (auto& [s, q] : g_swapQueues) {
				if (s == sc) return q;
			}
		}
		if (auto* q = ScanSwapChainForQueue(sc, dev)) {
			std::scoped_lock l(g_queueLock);
			g_swapQueues.emplace_back(sc, q);
			return q;
		}
		// Last resort, only when it can't be wrong: the device has exactly one graphics queue.
		std::scoped_lock l(g_queueLock);
		for (auto& [d, qs] : g_directQueues) {
			if (d == dev && qs.size() == 1) return qs[0];
		}
		return nullptr;
	}

	bool Install()
	{
		if (const MH_STATUS mh = MH_Initialize(); mh != MH_OK && mh != MH_ERROR_ALREADY_INITIALIZED) {  // universal time may have started it
			log::Info("MinHook init failed");
			return false;
		}
		// Vulkan first: games create their device within a second of starting, before the D3D setup below finishes
		vk::Install();

		WNDCLASSEXW wc{ sizeof(wc) };
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"pm_dummy_window";
		RegisterClassExW(&wc);
		HWND wnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);

		bool                        ok = false;
		ComPtr<ID3D11DeviceContext> ctx11;  // for the depth hooks
		ComPtr<ID3D12Device>        dev12;
		ComPtr<ID3D12GraphicsCommandList> list12;
		{
			// DXGI swap chain vtable (shared by D3D11 and D3D12 swap chains in dxgi.dll)
			DXGI_SWAP_CHAIN_DESC sd{};
			sd.BufferCount = 1;
			sd.BufferDesc = { 64, 64, { 60, 1 }, DXGI_FORMAT_R8G8B8A8_UNORM };
			sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			sd.OutputWindow = wnd;
			sd.SampleDesc = { 1, 0 };
			sd.Windowed = TRUE;
			sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
			ComPtr<IDXGISwapChain>      sc;
			ComPtr<ID3D11Device>        dev;
			ComPtr<ID3D11DeviceContext> ctx;
			HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc,
				&dev, nullptr, &ctx);
			if (FAILED(hr)) {
				hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev,
					nullptr, &ctx);
			}
			if (SUCCEEDED(hr)) {
				void** vt = *reinterpret_cast<void***>(sc.Get());
				ok = Hook(vt[8], reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&g_present), "Present");
				ok &= Hook(vt[13], reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&g_resize), "ResizeBuffers");
				ComPtr<IDXGISwapChain1> sc1;
				if (SUCCEEDED(sc.As(&sc1))) {
					void** vt1 = *reinterpret_cast<void***>(sc1.Get());
					Hook(vt1[22], reinterpret_cast<void*>(&HookPresent1), reinterpret_cast<void**>(&g_present1), "Present1");
				}
				ctx11 = ctx;
			} else {
				log::Info("dummy D3D11 swap chain failed: 0x{:08X}", static_cast<unsigned>(hr));
			}
		}
		{
			// D3D12 command queue vtable: ExecuteCommandLists is slot 10
			ComPtr<ID3D12Device> dev;
			if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
				D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT };
				ComPtr<ID3D12CommandQueue> q;
				if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) {
					g_queueVtbl = *reinterpret_cast<void**>(q.Get());
					void** vt = *reinterpret_cast<void***>(q.Get());
					Hook(vt[10], reinterpret_cast<void*>(&HookExecute), reinterpret_cast<void**>(&g_execute), "ExecuteCommandLists");
				}
				ComPtr<ID3D12CommandAllocator> alloc;
				if (SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
					SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list12)))) {
					list12->Close();
					dev12 = dev;
				}
			} else {
				log::Info("no D3D12 device available (DX12 games unsupported on this system)");
			}
		}
		{
			// D3D9 (old PC games, some emulators): device Present / Reset and the swap chain's Present, from a dummy device
			HMODULE d9 = LoadLibraryW(L"d3d9.dll");
			using CreateFn = IDirect3D9*(WINAPI*)(UINT);
			auto*       create = d9 ? reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(d9, "Direct3DCreate9"))) : nullptr;
			IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : nullptr;
			if (d3d) {
				D3DPRESENT_PARAMETERS pp{};
				pp.Windowed = TRUE;
				pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
				pp.BackBufferFormat = D3DFMT_UNKNOWN;
				pp.hDeviceWindow = wnd;
				IDirect3DDevice9* dev = nullptr;
				if (SUCCEEDED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, wnd, D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_DISABLE_DRIVER_MANAGEMENT, &pp, &dev)) && dev) {
					void** vt = *reinterpret_cast<void***>(dev);
					Hook(vt[17], reinterpret_cast<void*>(&HookPresent9), reinterpret_cast<void**>(&g_present9), "D3D9 Present");
					Hook(vt[16], reinterpret_cast<void*>(&HookReset9), reinterpret_cast<void**>(&g_reset9), "D3D9 Reset");
					dx9depth::InstallHooks(dev);  // depth through INTZ textures (Dx9Depth.cpp)
					IDirect3DSwapChain9* sc9 = nullptr;
					if (SUCCEEDED(dev->GetSwapChain(0, &sc9)) && sc9) {
						void** sv = *reinterpret_cast<void***>(sc9);
						Hook(sv[3], reinterpret_cast<void*>(&HookSwapPresent9), reinterpret_cast<void**>(&g_swapPresent9), "D3D9 SwapChain Present");
						sc9->Release();
					}
					dev->Release();
					log::Info("D3D9 hooks ready");
				} else {
					log::Info("no D3D9 device for hooking (D3D9 games unsupported)");
				}
				d3d->Release();
			}
		}
		{
			// OpenGL: wglSwapBuffers (gdi32's SwapBuffers ends up there too)
			HMODULE gl = LoadLibraryW(L"opengl32.dll");
			if (void* swap = gl ? reinterpret_cast<void*>(GetProcAddress(gl, "wglSwapBuffers")) : nullptr)
				Hook(swap, reinterpret_cast<void*>(&HookWglSwapBuffers), reinterpret_cast<void**>(&g_wglSwap), "wglSwapBuffers");
		}
		DestroyWindow(wnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);

		{
			// swap-chain creation: tells us exactly which queue presents each D3D12 swap chain
			ComPtr<IDXGIFactory2> f;
			if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
				void** fv = *reinterpret_cast<void***>(f.Get());
				Hook(fv[vt::Factory_CreateSwapChain()], reinterpret_cast<void*>(&HookCreateSwapChain), reinterpret_cast<void**>(&g_createSwapChain), "CreateSwapChain");
				Hook(fv[vt::Factory2_CreateSwapChainForHwnd()], reinterpret_cast<void*>(&HookCreateForHwnd), reinterpret_cast<void**>(&g_createForHwnd), "CreateSwapChainForHwnd");
				Hook(fv[vt::Factory2_CreateSwapChainForCoreWindow()], reinterpret_cast<void*>(&HookCreateForCoreWindow), reinterpret_cast<void**>(&g_createForCoreWindow), "CreateSwapChainForCoreWindow");
				Hook(fv[vt::Factory2_CreateSwapChainForComposition()], reinterpret_cast<void*>(&HookCreateForComposition), reinterpret_cast<void**>(&g_createForComposition), "CreateSwapChainForComposition");
			}
		}
		if (!ok) return false;
		depth::InstallHooks(ctx11.Get(), dev12.Get(), list12.Get());
		hud::InstallHooks(ctx11.Get());  // draw hooks are only created when the HUD filter is switched on
		ucam::Install(ctx11.Get());      // universal camera: shader hooks only when switched on (at startup for the whole scene)
		ucam12::Install(dev12.Get(), list12.Get());  // D3D12 universal camera (only when on at startup)
		hud12::Install(dev12.Get(), list12.Get());  // D3D12: learns PSOs from the start (games create them while loading)
		inputblock::Install(nullptr);  // key and raw-input hooks go in now, while the game is still starting (hooking a busy game later can hang it)
		MH_EnableHook(MH_ALL_HOOKS);
		log::Info("swap chain hooks installed");
		return true;
	}
}
