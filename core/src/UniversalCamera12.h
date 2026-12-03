#pragma once
// The universal camera for D3D12 games (beta), the D3D12 half of UniversalCamera.h (which keeps the pose, fly input
// and `ucam` commands for both APIs). Same idea as on D3D11: every vertex shader's SV_Position goes through
// p' = p + D*p + c, with D, c in a constant buffer that only holds the camera move while the game draws into its
// scene depth buffer; zeros everywhere else, which gives exactly the original position.
//  - Root signatures are fixed in D3D12, so every root signature the game creates gets one root CBV appended
//    (b0 in register space 0x504D, vertex visibility; RootSigPatch.h). The game's own parameter indices don't move.
//  - Pipeline states (CreateGraphicsPipelineState and stream PSOs) whose root signature was patched get their vertex
//    shader patched: DXIL (SM6) through DxilPatch.h (DXC disassemble, edit, reassemble, sign), DXBC through DxbcPatch.h.
//    If the device refuses a patched pipeline, the original is created.
//  - After every SetGraphicsRootSignature with a patched signature our root CBV is set: the live camera buffer while
//    the list's depth target is the scene depth buffer and the camera floats, else a zero buffer (a root CBV must
//    always be set: unlike D3D11 there is no "unbound reads zero"). OMSetRenderTargets switches between the two.
// Like D3D11 it must be on at startup (env PM_UCAM=1 or the per-game ini switch) and injected early.
#include <d3d12.h>

#include <string>

namespace pm::ucam12
{
	void Install(ID3D12Device* a_dummyDev, ID3D12GraphicsCommandList* a_dummyList);  // from hooks::Install; hooks only if ucam is on at startup
	[[nodiscard]] bool Installed();
	[[nodiscard]] bool Patched();  // at least one pipeline got a patched vertex shader

	// Called by HudFilter12's PSO hooks (they own those detours): creates the pipeline, patched when it can be.
	using CreatePsoFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
	using CreateStreamFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
	HRESULT CreateGraphicsPso(CreatePsoFn a_orig, ID3D12Device* a_dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* a_desc, REFIID a_riid, void** a_out);
	HRESULT CreateStreamPso(CreateStreamFn a_orig, ID3D12Device2* a_dev, const D3D12_PIPELINE_STATE_STREAM_DESC* a_desc, REFIID a_riid, void** a_out);
	void    OnReset(ID3D12GraphicsCommandList* a_list);  // HudFilter12's Reset hook: the root signature is unset
	void    OnSetPso(ID3D12GraphicsCommandList* a_list, ID3D12PipelineState* a_pso);  // diagnostics (draw counts while floating)
	void    OnDraw(ID3D12GraphicsCommandList* a_list, bool a_indirect = false);

	// Depth.cpp's OMSetRenderTargets hook: a_depth = the bound depth buffer's resource (nullptr if none or unknown)
	void               OnSetRenderTargets(ID3D12GraphicsCommandList* a_list, bool a_hasDsv, ID3D12Resource* a_depth);
	[[nodiscard]] bool WantsDepthLookup();

	// once per frame from UniversalCamera.cpp: the transform rows (zeros when not floating)
	void OnPresent(const float a_rows[6][4], bool a_floating, std::uint32_t a_bbW, std::uint32_t a_bbH);

	[[nodiscard]] std::string Status();
}
