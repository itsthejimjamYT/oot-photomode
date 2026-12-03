#pragma once
// Best-effort HUD hiding for games without an adapter (D3D11): the game's UI is usually drawn last, straight into the
// back buffer, alpha-blended and with no depth buffer bound. While "Hide HUD" is on, those draws are skipped.
// Off by default; the draw hooks are only created the first time it's switched on. If a game's frame doesn't look
// like that (UI drawn into its own render target, or with depth bound) it simply skips nothing.
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct IDXGISwapChain;

namespace pm::hud
{
	void InstallHooks(ID3D11DeviceContext* a_ctx);  // remembers the draw functions (from the dummy device); hooks nothing yet

	bool               Enable(bool a_on);  // the universal HUD filter is available (creates the hooks on first use)
	[[nodiscard]] bool Enabled();
	void               SetHidden(bool a_hidden);  // "Hide HUD": skip UI draws now
	[[nodiscard]] bool Hidden();

	// 0 = blended draws into the back buffer with no depth bound (default), 1 = every back-buffer draw without depth
	// except the frame's first back-buffer pass (the game's final composite), 2 = every back-buffer draw without depth.
	void              SetMode(int a_mode);
	[[nodiscard]] int Mode();
	void              TraceNextFrame();  // log the next frame's render-target passes (what the heuristic sees)

	// From the hook layer: photomode's own drawing must never be filtered.
	void SetBypass(bool a_bypass);
	void OnPresent(IDXGISwapChain* a_sc);
	void OnSetRenderTargets11(ID3D11DeviceContext* a_ctx, std::uint32_t a_n, ID3D11RenderTargetView* const* a_rtvs, ID3D11DepthStencilView* a_dsv);

	[[nodiscard]] int SkippedLastFrame();
}

// D3D12 (HudFilter12.cpp): the same heuristic, with blend and depth state learnt from the game's pipeline state objects.
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct D3D12_CPU_DESCRIPTOR_HANDLE;
namespace pm::hud
{
	[[nodiscard]] bool Bypassed();  // photomode is drawing its own overlay right now
}
namespace pm::hud12
{
	void Install(ID3D12Device* a_dev, ID3D12GraphicsCommandList* a_list);  // at startup: PSOs are created while games load
	void SetEnabled(bool a_on);
	void SetHidden(bool a_hidden);
	void SetMode(int a_mode);
	void OnSetRenderTargets(ID3D12GraphicsCommandList* a_list, std::uint32_t a_n, const D3D12_CPU_DESCRIPTOR_HANDLE* a_rtvs, const D3D12_CPU_DESCRIPTOR_HANDLE* a_dsv);
	void OnPresent(IDXGISwapChain* a_sc);
	[[nodiscard]] int SkippedLastFrame();
	void TraceNextFrame();
}
