#pragma once
// OpenGL scene depth (live depth of field, autofocus, recordings), the GL twin of Depth.cpp.
//  - glClear (opengl32's export, which every GL program calls) is hooked: each depth clear notes the draw framebuffer
//    that was bound (0 = the window's own depth buffer), its viewport (the size) and the clear value (cleared to 0 =
//    reversed-Z). The framebuffer cleared most often per frame with the window's aspect is the scene depth.
//  - RendererGL copies it at SwapBuffers (glCopyTexSubImage2D from that framebuffer's depth into a depth texture), as
//    D3D11 does at Present, and reads single texels / the whole depth back with glReadPixels(GL_DEPTH_COMPONENT).
#include <cstdint>

namespace pm::gldepth
{
	struct Candidate
	{
		bool          found = false;
		unsigned      fbo = 0;          // draw framebuffer name (0 = default framebuffer)
		std::uint32_t w = 0, h = 0;     // its size (the viewport at the clear)
		int           reversed = -1;
	};

	void      Install();                 // once, with the game's context current
	void      SetInternal(bool a_on);    // photomode's own GL calls are running on this thread (not counted)
	void      OnSwap(std::uint32_t a_width, std::uint32_t a_height);  // frame boundary: pick the candidate
	Candidate Current();
	void      SetCopied(bool a_copied);  // RendererGL managed to copy it (status)
}
