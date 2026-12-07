#pragma once
// One renderer per graphics API. Inside Present, in this order:
//   1. film pass: the camera's exposure / white balance / grain applied to the game image (camera mode only)
//   2. capture: the finished frame copied to the CPU (photo sub-frames, light meter, histogram)
//   3. overlay: the viewfinder and settings panel (never in the photo)
#include "Shutter.h"

#include <d3d12.h>
#include <dxgi1_4.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>

struct ImDrawData;
struct IDirect3DDevice9;  // (d3d9.h is only included by the D3D9 renderer)

namespace pm::rec
{
	class Recorder;
}

namespace pm
{
	using CaptureFn = std::function<void(const std::uint8_t* a_data, std::uint32_t a_rowPitch, std::uint32_t a_w, std::uint32_t a_h,
		PixelFormat a_format)>;
	// raw depth readback: a_format is the copy's format (R32_TYPELESS / R24G8 / R32G8X24 / R16 families)
	using DepthCaptureFn = std::function<void(const std::uint8_t* a_data, std::uint32_t a_rowPitch, std::uint32_t a_w, std::uint32_t a_h,
		DXGI_FORMAT a_format)>;

	struct CaptureRequest
	{
		const CaptureFn*      color = nullptr;  // the frame, after the film pass (photos) or before it (recording)
		bool                  beforeFilm = false;
		bool                  withOverlay = false;
		const DepthCaptureFn* depth = nullptr;   // the game's depth (recording)
	};

	// A recorded frame shown instead of the game's image (replay). Uploaded when `version` changes.
	struct SourceFrame
	{
		const std::uint8_t*  rgba = nullptr;
		std::uint32_t        w = 0, h = 0;
		const std::uint16_t* depth = nullptr;  // log distance (replay::EncodeDistance), or null
		std::uint32_t        dw = 0, dh = 0;
		std::uint64_t        version = 0;
	};

	// Matches the shader's constant buffer (24 floats, 6 x float4).
	struct FilmParams
	{
		float exposure = 1.0F;  // linear-light multiplier
		float grain = 0.0F;     // 0..1
		float grainPx = 1.0F;   // grain cell size in pixels
		float time = 0.0F;      // animates the grain
		float tint[3]{ 1.0F, 1.0F, 1.0F };
		float enabled = 0.0F;   // CPU-side switch, also padding
		// live depth of field from the game's depth buffer
		float dofOn = 0.0F;
		float focusU = 0.5F, focusV = 0.5F;
		float focusDistM = 3.0F;  // > 0 metres, 0 infinity, < 0 autofocus at (focusU, focusV)
		float apertureMm = 17.9F; // focal / f-number
		float focalMm = 50.0F;
		float sensorMm = 36.0F;   // sensor width
		float maxRadiusPx = 0.0F; // blur radius cap (and gather radius)
		float nearM = 0.1F, farM = 1000.0F;
		float reversed = 1.0F;    // reversed-Z (cleared to 0)
		float depthView = 0.0F;   // 1 = depth, 2 = focus map
		float taps = 32.0F;
		float highlight = 0.6F;   // bokeh highlight boost
		float depthUsedW = 0.0F, depthUsedH = 0.0F;  // part of the depth texture the game renders into (0 = all)
		// output / source
		float outW = 0.0F, outH = 0.0F;  // output pixels (the source may be a recorded frame of another size)
		float depthMode = 0.0F;          // 0 the game's device depth, 1 recorded log-distance (replay)
		float tanHalfX = 1.0F;           // tan(hfov/2) of the image, to rebuild view-space positions (studio lights)
		// studio backdrop: replaces everything further than (focus distance + backdropOffset)
		float backdropOn = 0.0F, backdropOffset = 1.0F, backdropSoft = 0.1F, backdropStyle = 0.0F;  // style 0 flat, 1 sweep
		float backdropColor[3]{ 0.5F, 0.5F, 0.5F };
		float lightsOn = 0.0F;
		// two studio lights, positioned around the subject (view space, metres; x right, y up, z away from camera)
		float light0Pos[3]{}, light0Power = 0.0F;
		float light0Color[3]{ 1, 1, 1 }, light0Radius = 1.5F;
		float light1Pos[3]{}, light1Power = 0.0F;
		float light1Color[3]{ 1, 1, 1 }, light1Radius = 1.5F;
		// film recipe: the colour grade comes from GradeLut (t2), clarity is local contrast (-5..5)
		float gradeOn = 0.0F, clarity = 0.0F, lutN = 33.0F;
		float rotate = 0.0F;  // the rotate-back pass (vertical frames rendered sideways): +1 or -1 turns the image upright on screen
		float viewX = 0.0F, viewY = 0.0F, viewW = 0.0F, viewH = 0.0F;  // where the upright frame goes on screen (pixels)
		float zoom = 1.0F;  // universal lens zoom: the image magnified about its centre (a longer lens than the game renders)
		// Renderer-internal (OpenGL / Vulkan / D3D9 film pass, core/shaders/film.glsl; padding in HLSL, not sent as D3D12
		// root constants). Callers leave them 0; the renderer sets them on its own copy.
		float apiFlags = 0.0F;                    // kFilmFlag* bits
		float depthTexW = 0.0F, depthTexH = 0.0F;  // the bound depth texture's size; 0 = no depth (depth effects off)
	};
	static_assert(sizeof(FilmParams) == 64 * 4);  // 16 float4s, as in the shader
	inline constexpr unsigned kFilmRootDwords = 61;  // D3D12 root constants: up to zoom (61 + 3 tables = the 64-DWORD limit)
	// FilmParams::apiFlags (film.glsl / the D3D9 shader)
	inline constexpr float kFilmFlagRotate = 1.0F;      // the rotate-back pass instead of the film pass
	inline constexpr float kFilmFlagOutLinear = 2.0F;   // write linear light (the target view is sRGB and encodes itself)
	inline constexpr float kFilmFlagSrcFlipY = 4.0F;    // the source texture is bottom-up (an OpenGL framebuffer copy)
	inline constexpr float kFilmFlagOutFlipY = 8.0F;    // the output's pixel rows run bottom-up (OpenGL's default framebuffer)
	inline constexpr float kFilmFlagDepthFlipY = 16.0F;
	inline constexpr float kFilmFlagAccumulate = 32.0F;  // the accumulation pass: the source in linear light (blended by the pipeline)
	inline constexpr float kFilmFlagSrcMips = 128.0F;    // the source has smaller copies of itself (mip levels): big blur discs read those
	inline constexpr float kFilmFlagSrcLinear = 64.0F;   // the source is already linear light (the accumulation image)  // the live depth texture's rows run bottom-up (an OpenGL depth copy)
	inline constexpr float kFilmFlagLightPass = 16384.0F;  // the light pass: backdrop, lights and night lift at the sharp depth, written linear (Vulkan)
	inline constexpr float kFilmFlagNearDepth = 65536.0F;  // binding 3 holds the blur's nearest depth (Vulkan; see depth_resolve_vk.frag)
	inline constexpr float kFilmFlagHalfOut = 131072.0F;   // the half-resolution blur pass: writes the blur (premultiplied) and how much of it to use (Vulkan, 4K)
	inline constexpr float kFilmFlagHalfBlur = 262144.0F;  // the final pass takes its blur from that half-resolution image (binding 4) instead of gathering
	inline constexpr float kFilmFlagSrcLit = 32768.0F;     // the source is the light pass's image: linear, lit already (the pass only blurs and develops)

	// The film recipe's colour lookup table (logic/FilmRecipes BakeLut): RGBA8, n*n wide, n high. Uploaded when the
	// version changes.
	struct GradeLut
	{
		const std::uint8_t* rgba = nullptr;
		std::uint32_t       n = 0;
		std::uint64_t       version = 0;
		// DX11 / DX12 / Vulkan: the buffer holds n*n texels x (n + kLutExtraRows) rows, the extra rows carrying the screen-light rig
		// (logic/ScreenLights.h). 0 = just the n rows (OpenGL / D3D9 ignore the extra rows).
		std::uint32_t       rows = 0;
	};
	inline constexpr std::uint32_t kLutExtraRows = 4;  // the shaders' (n + 4) height, see film.glsl / RendererDx11.cpp
	// Vulkan only: after those, 4 x 33 rows with each Editor mask's own colour LUT (film.glsl "MaskLut"). The buffer always holds them;
	// DX11 / DX12 read only the first n + kLutExtraRows rows of it, OpenGL / D3D9 the first n.
	inline constexpr std::uint32_t kLutMaskRows = 4 * 33;

	// One depth texel as read back from a depth copy (typeless family) -> device depth 0..1.
	inline float DecodeDepthTexel(const std::uint8_t* p, DXGI_FORMAT typelessFamily)
	{
		switch (typelessFamily) {
		case DXGI_FORMAT_R16_TYPELESS: return static_cast<float>(p[0] | (p[1] << 8)) / 65535.0F;
		case DXGI_FORMAT_R24G8_TYPELESS: return static_cast<float>((p[0] | (p[1] << 8) | (p[2] << 16)) & 0xFFFFFF) / 16777215.0F;
		default: {  // R32 / R32G8X24: a float first
			float d = 0;
			std::memcpy(&d, p, sizeof(d));
			return d;
		}
		}
	}

	// The depth-based effects can't run without depth (gradeOn carries weather fog/clouds/lightning and subject depth masks).
	inline void WithoutDepth(FilmParams& f) { f.dofOn = f.depthView = f.backdropOn = f.lightsOn = 0.0F; }
	inline bool NeedsDepth(const FilmParams& f) { return f.dofOn > 0.5F || f.depthView > 0.5F || f.backdropOn > 0.5F || f.lightsOn > 0.5F || f.gradeOn > 0.5F; }

	class IRenderer
	{
	public:
		virtual ~IRenderer() = default;
		[[nodiscard]] virtual const char* Api() const = 0;
		virtual bool                      Init(IDXGISwapChain* a_sc) = 0;  // needs the ImGui context + win32 backend
		virtual void                      NewFrame() = 0;
		// Returns false if a requested colour capture failed.
		virtual bool Submit(IDXGISwapChain* a_sc, const FilmParams& a_film, const CaptureRequest& a_capture, const SourceFrame* a_source,
			ImDrawData* a_draw) = 0;
		virtual void SetGradeLut(const GradeLut& a_lut) = 0;
		// Live accumulation (real depth of field in the view): each frame is blended into a running image with weight
		// a_alpha (1 = start again), and the film pass shows that image. a_alpha < 0: off. False if this renderer can't.
		// Hookshot / Longshot frame generation (Vulkan): run the film pass on each game frame before frame generation reads it
		// (vk::FilmBeforeFramegen), and not again at present while it does
		virtual void SetFramegenFilm(bool /*a_on*/) {}
		virtual bool SetAccumulate(float /*a_alpha*/) { return false; }  // the film recipe table (kept by the caller)
		// Depth probe (universal autofocus): the game's depth at (u, v) of the rendered image (0..1, top-left), read back
		// a frame or two later without stalling. Request it every frame it's wanted; DepthProbe gives the latest raw
		// device depth (0..1) and false until one has arrived.
		virtual void RequestDepthProbe(float a_u, float a_v) = 0;
		virtual bool DepthProbe(float& a_rawDepth) const = 0;
		// Raw depths of a coarse grid over the picture (read with the probe); 0 = this renderer has none.
		virtual int DepthGrid(float* /*a_out*/, int /*a_max*/) const { return 0; }
		virtual void BeforeResize() = 0;  // release back-buffer references
		virtual void Shutdown() = 0;
		// Held frame (paused emulators stop presenting; photomode presents for them): for the next Submit,
		// kHoldSave copies the clean game frame aside first, kHoldRestore puts it back into the back buffer first.
		enum : int { kHoldNone = 0, kHoldSave = 1, kHoldRestore = 2 };
		virtual void SetHold(int a_mode) { (void)a_mode; }
		[[nodiscard]] virtual bool CanHold() const { return false; }
		// Video recording (VideoRecorder.h): while set, the renderer copies the finished frame (overlay included) to the recorder
		// whenever it says one is due, without waiting for the GPU. Null = not recording. Set again every frame.
		virtual void SetRecorder(rec::Recorder* /*a_rec*/) {}
		// the part of the picture a video keeps (the framing aspect, no bars); 0 size = the whole picture
		virtual void SetRecordCrop(int /*x*/, int /*y*/, int /*w*/, int /*h*/) {}
		[[nodiscard]] virtual float LastGpuMs() const { return -1.0F; }  // smoothed GPU time of photomode's pass (ms), < 0 if unavailable
	};

	// Vulkan (VkHook.cpp): made inside the game's vkQueuePresentKHR, for the swapchain being presented
	std::unique_ptr<IRenderer> CreateRendererVk();

	PixelFormat ToPixelFormat(DXGI_FORMAT a_format);
	DXGI_FORMAT ToViewFormat(DXGI_FORMAT a_format);  // typeless/sRGB -> UNORM, for views that read/write encoded values
	DXGI_FORMAT ToTypeless(DXGI_FORMAT a_format);

	// HLSL for the film pass, compiled at runtime (d3dcompiler_47 ships with Windows).
	// a_psRotBlob: the rotate-back pass (optional)
	bool CompileFilmShaders(void** a_vsBlob, void** a_psBlob, void** a_psRotBlob = nullptr);  // ID3DBlob**

	std::unique_ptr<IRenderer> CreateRendererDx11();
	std::unique_ptr<IRenderer> CreateRendererDx12();
	std::unique_ptr<IRenderer> CreateRendererDx9(::IDirect3DDevice9* a_dev);  // old PC games: overlay, film pass (no depth yet), photos
	void                       Dx9AfterReset(IRenderer* a_renderer);           // after IDirect3DDevice9::Reset
	std::unique_ptr<IRenderer> CreateRendererGL(HDC a_dc);                       // OpenGL (inside wglSwapBuffers, the game's context current)
}
