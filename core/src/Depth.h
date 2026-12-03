#pragma once
// Finds the game's scene depth buffer and keeps a readable copy of it, for live depth of field.
//  - Every depth buffer the game binds is counted per frame; the busiest one with the back buffer's aspect
//    (any size, so DLSS/FSR internal resolutions work) becomes the candidate.
//  - D3D11: the candidate is copied at Present (the finished frame's depth).
//  - D3D12: the candidate is copied inside the game's own ClearDepthStencilView, where its state is known to
//    be DEPTH_WRITE; the copy is the previous frame's finished depth (one frame behind).
//  - The clear value says which way depth runs: cleared to 0 = reversed-Z (Unreal and most modern engines).
#include <d3d11.h>
#include <d3d12.h>

#include <cstdint>

namespace pm::depth
{
	struct Status
	{
		bool          found = false;
		std::uint32_t width = 0, height = 0;
		DXGI_FORMAT   format = DXGI_FORMAT_UNKNOWN;
		int           reversed = -1;  // -1 unknown, 0 standard (cleared to 1), 1 reversed (cleared to 0)
		std::uint32_t binds = 0;      // times it was bound last frame
		bool          copied = false; // at least one copy exists
		std::uint32_t usedW = 0, usedH = 0;  // area the game actually renders into (0 = whole texture)
		// where that area lies on the screen, in back-buffer pixels (dispW = 0: the whole screen). Set for emulator-style
		// depth whose aspect isn't the screen's: the console picture drawn into a rectangle of the back buffer.
		float dispX = 0, dispY = 0, dispW = 0, dispH = 0;
	};

	// Hook installation, using the dummy objects from hooks::Install (call before MH_EnableHook).
	void InstallHooks(ID3D11DeviceContext* a_ctx11, ID3D12Device* a_dev12, ID3D12GraphicsCommandList* a_list12);

	// The game's own D3D12 device (swap chain creation / renderer init): if it comes from another D3D12 runtime than our
	// dummy device (Agility SDK D3D12Core.dll side by side, e.g. PCSX2), the D3D12 hooks are installed on that one too.
	void HookDevice12(ID3D12Device* a_device);

	void   SetEnabled(bool a_enabled);
	void   OnPresent(std::uint32_t a_bbWidth, std::uint32_t a_bbHeight);  // frame boundary: pick the candidate
	Status GetStatus();
	// Which way depth runs (1 reversed, 0 standard, -1 unknown): the candidate's, else the most recently cleared buffer's.
	int GuessReversed();
	// D3D12: the resource behind a depth-stencil descriptor (nullptr if unknown); for binds made through BeginRenderPass.
	ID3D12Resource* Dsv12Resource(D3D12_CPU_DESCRIPTOR_HANDLE a_dsv, ID3D12GraphicsCommandList* a_list);

	// D3D11: copy the candidate now (call inside Present before the film pass). Returns the copy's SRV or nullptr.
	ID3D11ShaderResourceView* Dx11CopyNow(ID3D11DeviceContext* a_ctx);

	// D3D12: the latest copy (left in PIXEL_SHADER_RESOURCE state), its SRV format, and a generation number that
	// changes when the texture is re-created. nullptr until the first copy has been recorded.
	ID3D12Resource* Dx12Texture(std::uint64_t* a_generation, DXGI_FORMAT* a_srvFormat);

	// Logs every depth buffer seen recently (size, format, binds last frame, clear direction) and the pick.
	void LogCandidates();

	// The current candidate's identity (D3D11: its ID3D11Resource*, D3D12: its ID3D12Resource*), nullptr if none.
	void* CandidateKey();

	// Other graphics APIs (Vulkan: VkDepth.cpp, OpenGL, D3D9) report their own pick: GetStatus returns it whenever no
	// D3D11/D3D12 depth buffer is in use, and LogCandidates also lists theirs. (Status::format is what their readbacks
	// deliver to DepthCaptureFn, e.g. R32_FLOAT.)
	void SetExternalSource(Status (*a_status)(), void (*a_log)());
	bool Enabled();  // the DEPTH tab's switch (SetEnabled)

	DXGI_FORMAT DepthTypeless(DXGI_FORMAT a_format);
	DXGI_FORMAT DepthSrvFormat(DXGI_FORMAT a_format);
}
