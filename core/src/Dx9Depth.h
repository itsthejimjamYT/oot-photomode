#pragma once
// Direct3D 9 scene depth (live depth of field, autofocus, recordings), the D3D9 twin of Depth.cpp.
// D3D9 depth surfaces can't be read, so depth goes through the INTZ trick (the same one ReShade uses):
//  - CreateDepthStencilSurface for D24S8 / D24X8 / D16 (no MSAA) is answered with level 0 of an INTZ texture, when the
//    driver supports INTZ: the game renders into it exactly as before, and photomode can sample it.
//  - The device's automatic depth-stencil surface (made by CreateDevice / Reset) is swapped for an INTZ twin at the
//    first Present (and after every Reset); SetDepthStencilSurface of the original is redirected to the twin, and the
//    original is put back before Reset (default-pool objects must be gone then).
//  - SetDepthStencilSurface counts binds per surface; the busiest INTZ surface with the back buffer's aspect is the
//    scene depth. Clear's Z value says which way depth runs.
#include <cstdint>

struct IDirect3DDevice9;
struct IDirect3DTexture9;

namespace pm::dx9depth
{
	void               InstallHooks(IDirect3DDevice9* a_dummy);                 // before MH_EnableHook (dummy device's vtable)
	void               OnPresent(IDirect3DDevice9* a_dev, std::uint32_t a_bbW, std::uint32_t a_bbH);  // frame boundary
	void               BeforeReset(IDirect3DDevice9* a_dev);                    // inside the game's Reset, before the real one
	IDirect3DTexture9* Candidate(std::uint32_t* a_w, std::uint32_t* a_h);       // the scene depth (INTZ), or nullptr
	void               SetCopied(bool a_copied);
}
