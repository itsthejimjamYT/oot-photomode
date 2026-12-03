// Direct3D 9 renderer (old PC games, BizHawk): the camera's film pass, photo capture and the overlay (ImGui).
//
// Film pass: the back buffer is copied into a render-target texture (StretchRect), then a fullscreen triangle with a
// vs_3_0 / ps_3_0 pair (HLSL below, compiled at run time with d3dcompiler_47 like the DX11 one) draws the camera look
// back, inside a D3DSBT_ALL state block (render targets and the depth surface, which state blocks don't hold, are put
// back by hand). Exposure, white balance, highlight roll-off, film recipe LUT, clarity, grain, lens zoom, the
// rotate-back pass and replay frames (SourceFrame) work. Depth (Dx9Depth: the game's depth surface as an INTZ texture) is
// sampled at s2: live DOF (the GLSL/HLSL two-layer gather), depth view and focus map are ported to shader model 3 (the
// studio backdrop and lights aren't); autofocus and recordings read it through an R32F copy (kDepth9).
#include "Dx9Depth.h"
#include "Log.h"
#include "Renderer.h"

#include <d3d9.h>
#include <d3dcompiler.h>
#include <imgui.h>
#include <imgui_impl_dx9.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm
{
	namespace
	{
		PixelFormat Format9(D3DFORMAT f)
		{
			switch (f) {
			case D3DFMT_A8R8G8B8:
			case D3DFMT_X8R8G8B8: return PixelFormat::BGRA8;  // memory order B, G, R, A
			case D3DFMT_A8B8G8R8:
			case D3DFMT_X8B8G8R8: return PixelFormat::RGBA8;
			default: return PixelFormat::Unsupported;
			}
		}

		// The film pass in shader model 3 (the depth-free part of the HLSL in RendererDx11.cpp; keep them in step).
		// P[16] = FilmParams. Display-encoded in, linear-light work, display-encoded out.
		const char kFilm9[] = R"(
float4 P[16] : register(c0);
#define exposure P[0].x
#define grain    P[0].y
#define grainPx  P[0].z
#define time     P[0].w
#define tint     P[1].xyz
#define dofOn    P[2].x
#define focusU   P[2].y
#define focusV   P[2].z
#define focusDistM P[2].w
#define apertureMm P[3].x
#define focalMm  P[3].y
#define sensorMm P[3].z
#define maxRadiusPx P[3].w
#define nearM    P[4].x
#define farM     P[4].y
#define reversed P[4].z
#define depthView P[4].w
#define taps     P[5].x
#define highlight P[5].y
#define depthUsedW P[5].z
#define depthUsedH P[5].w
#define outW     P[6].x
#define outH     P[6].y
#define depthMode P[6].z
#define gradeOn  P[13].x
#define clarity  P[13].y
#define lutN     P[13].z
#define rotate   P[13].w
#define viewX    P[14].x
#define viewY    P[14].y
#define viewW    P[14].z
#define viewH    P[14].w
#define zoom     P[15].x
#define apiFlags P[15].y
#define depthTexW P[15].z
#define depthTexH P[15].w
sampler2D srcTex : register(s0);
sampler2D gradeLut : register(s1);
sampler2D depthTex : register(s2);  // the game's depth (INTZ), point sampled
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

float4 VS(float3 p : POSITION) : POSITION { return float4(p, 1); }

float3 ToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 ToSrgb(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
float Hash(float2 p) { p = frac(p * float2(443.897, 441.423)); p += dot(p, p.yx + 19.19); return frac((p.x + p.y) * p.x); }
float3 Src(float2 uv) { return tex2Dlod(srcTex, float4(uv, 0, 0)).rgb; }
float3 LoadLin(float2 px, float2 size) { return ToLinear(Src(px / size)); }

// ---- depth (as film.glsl / the HLSL in RendererDx11.cpp; keep them in step) ----
float SceneDepth(float2 px, float2 size) {
	float2 dsz = float2(depthTexW, depthTexH);
	float2 used = depthUsedW > 0 ? float2(depthUsedW, depthUsedH) : dsz;
	if (viewW > 0 && rotate == 0 && depthMode < 0.5) {  // an emulator's picture: where the depth lies on screen
		px -= float2(viewX, viewY); size = float2(viewW, viewH);
		if (px.x < 0 || px.y < 0 || px.x >= size.x || px.y >= size.y) return 1e5;
	}
	float2 p = clamp(floor(px * used / size), 0, used - 1);
	float d = tex2Dlod(depthTex, float4((p + 0.5) / dsz, 0, 0)).r;
	if (depthMode > 0.5) return 0.01 * exp2(d * 23.2534966642);  // recorded: log2 distance, 1 cm .. 100 km
	if (reversed > 0.5) return d <= 1e-7 ? 1e5 : nearM / d;
	return d >= 0.9999999 ? 1e5 : nearM * farM / (farM - d * (farM - nearM));
}
float CocPx(float z, float s, float width) {
	float f = focalMm * 0.001, A = apertureMm * 0.001;
	s = max(s, f * 1.05);
	float c = A * f * (z - s) / (z * (s - f));
	return clamp(c / (sensorMm * 0.001) * width * 0.5, -maxRadiusPx, maxRadiusPx);
}
float FocusDistance(float2 size) {
	if (focusDistM > 0) return focusDistM;
	if (focusDistM == 0) return 1e5;
	float2 c = float2(focusU, focusV) * size;
	float r = size.x * 0.004;
	return min(SceneDepth(c, size), min(min(SceneDepth(c + float2(r, 0), size), SceneDepth(c - float2(r, 0), size)),
	                                    min(SceneDepth(c + float2(0, r), size), SceneDepth(c - float2(0, r), size))));
}
bool Outside(float2 sp, float2 size) { return sp.x < 0 || sp.y < 0 || sp.x >= size.x || sp.y >= size.y; }

float MaskByte(float column)
{
	return floor(tex2Dlod(gradeLut, float4((column + 0.5) / (lutN * lutN), 0.5 / lutN, 0, 0)).a * 255.0 + 0.5);
}
float MaskValue(float index) { return MaskByte(index * 2.0) + 256.0 * MaskByte(index * 2.0 + 1.0); }
float MaskMatrix(float index) { return (MaskValue(index + 7.0) - 32768.0) / 4096.0; }

float SpatialGradeMask(float2 uv)
{
	float kind = MaskByte(0.0);
	if (kind != 3.0 && kind != 4.0) return 1.0;
	if (MaskByte(32.0) > 0.5) {
		float3 p = float3(uv, 1.0);
		float3 x = float3(MaskMatrix(0.0), MaskMatrix(1.0), MaskMatrix(2.0));
		float3 y = float3(MaskMatrix(3.0), MaskMatrix(4.0), MaskMatrix(5.0));
		float3 z = float3(MaskMatrix(6.0), MaskMatrix(7.0), MaskMatrix(8.0));
		uv = float2(dot(x, p), dot(y, p)) / max(dot(z, p), 0.0001);
	}
	float2 origin = float2(MaskValue(1.0), MaskValue(2.0)) / 1000.0;
	float2 edge = float2(MaskValue(3.0), MaskValue(4.0)) / 1000.0 - origin;
	float feather = MaskValue(5.0) / 100.0;
	float weight;
	if (kind == 3.0) {
		float radius = length((uv - origin) / max(abs(edge), float2(0.01)));
		weight = 1.0 - smoothstep(1.0 - max(feather, 0.001), 1.0, radius);
	} else {
		float along = clamp(dot(uv - origin, edge) / max(dot(edge, edge), 0.0001), 0.0, 1.0);
		weight = 1.0 - lerp(along, smoothstep(0.0, 1.0, along), feather);
	}
	return MaskValue(6.0) > 0.5 ? 1.0 - weight : weight;
}

float4 PS(float2 vpos : VPOS) : COLOR {
	float2 pos = vpos + 0.5;   // pixel centres, as SV_Position
	float2 size = float2(outW, outH);
	float2 maskUv = pos / size;
	if (fmod(apiFlags, 2) >= 1) {   // rotate-back pass: a vertical frame rendered sideways, shown upright
		float2 p = (pos - float2(viewX, viewY)) / float2(viewW, viewH);
		if (p.x < 0 || p.y < 0 || p.x > 1 || p.y > 1) return float4(0, 0, 0, 1);
		float2 d = float2(0.25 / viewW, 0.25 / viewH);
		float3 r = 0;
		[unroll] for (int i = 0; i < 4; ++i) {
			float2 q = p + float2((i == 1 || i == 3) ? d.x : -d.x, i >= 2 ? d.y : -d.y);
			float2 uv = rotate > 0 ? float2(q.y, 1 - q.x) : float2(1 - q.y, q.x);
			r += Src(uv);
		}
		return float4(r * 0.25, 1);
	}
	if (zoom > 1.0001) pos = (pos - size * 0.5) / zoom + size * 0.5;
	float3 c = LoadLin(pos, size);
	if (depthTexW > 0 && (dofOn > 0.5 || depthView > 0.5)) {
		float s = FocusDistance(size);
		float zc = SceneDepth(pos, size);
		float cc = CocPx(zc, s, size.x);
		if (depthView > 1.5) {  // focus map: sharp = clear, red = in front of focus, blue = behind
			float t = saturate(abs(cc) / 6.0);
			float3 tc = cc < 0 ? float3(1.0, 0.25, 0.15) : float3(0.2, 0.45, 1.0);
			return float4(ToSrgb(lerp(c, tc * (0.25 + dot(c, kLuma)), t * 0.85)), 1);
		}
		if (depthView > 0.5) {  // depth: near white, far black (log, 0.3 m to 100 m)
			float v = 1.0 - saturate(log2(zc / 0.3) / log2(100.0 / 0.3));
			return float4(v, v, v, 1);
		}
		if (dofOn > 0.5 && maxRadiusPx >= 0.25) {
			float jitter = frac(52.9829189 * frac(dot(pos, float2(0.06711056, 0.00583715)))) * 6.2831853;
			float R = abs(cc);
			[loop] for (int j = 0; j < 16; j++) {  // scout: a blurred foreground whose disc reaches this pixel
				float rr = sqrt((j + 0.5) / 16.0) * maxRadiusPx, th = j * 2.39996323 + jitter * 0.37;
				float2 sp = pos + float2(cos(th), sin(th)) * rr;
				if (Outside(sp, size)) continue;
				float zs = SceneDepth(sp, size), cs = CocPx(zs, s, size.x);
				if (zs < zc && abs(cs) > rr - 1.5) R = max(R, abs(cs));
			}
			R = min(R, maxRadiusPx);
			if (R >= 0.25) {  // two layers, like a real lens
				int n = (int)taps;
				float area = R * R / n;
				float3 farAcc = 0, nearAcc = 0, fillAcc = 0;
				float farW = 0, nearW = 0, fillW = 0, alpha = 0;
				float tcc = saturate(-cc - 1.0);
				farAcc += c * (1.0 - tcc);
				farW += 1.0 - tcc;
				float wc = tcc / max(cc * cc, 1.0);
				nearAcc += c * wc;
				nearW += wc;
				[loop] for (int i = 0; i < 192; i++) {
					if (i >= n) break;
					float rr = sqrt((i + 0.5) / n) * R, th = i * 2.39996323 + jitter;
					float2 sp = pos + float2(cos(th), sin(th)) * rr;
					if (Outside(sp, size)) continue;
					float zs = SceneDepth(sp, size), cs = CocPx(zs, s, size.x);
					float3 sc = LoadLin(sp, size);
					float boost = 1.0 + highlight * saturate(dot(sc, kLuma) - 0.95) * 20.0;
					float t = saturate(-cs - 1.0);
					float reach = zs > zc ? min(abs(cs), abs(cc)) : abs(cs);
					float wf = saturate(reach - rr + 1.0) * (1.0 - t) * boost;
					farAcc += sc * wf;
					farW += wf;
					float wfill = (1.0 - t) / (1.0 + rr);
					fillAcc += sc * wfill;
					fillW += wfill;
					float cover = saturate(abs(cs) - rr + 1.0) * t / max(cs * cs, 1.0);
					nearAcc += sc * cover * boost;
					nearW += cover * boost;
					alpha += cover * area;
				}
				float3 farC = (farAcc + fillAcc * 1e-3) / max(farW + fillW * 1e-3, 1e-6);
				float3 nearC = nearW > 0 ? nearAcc / nearW : farC;
				c = lerp(farC, nearC, saturate(alpha));
			}
		}
	}
	c *= exposure * tint;
	float3 over = max(c - 0.8, 0);
	c = min(c, 0.8) + 0.2 * (1 - exp(-over / 0.2));
	if (gradeOn > 0.5) {
		float3 s = ToSrgb(c);
		if (abs(clarity) > 0.01) {
			float  r = 6.0 * size.y / 1080.0;
			float3 lc = 0;
			[unroll] for (int i = 0; i < 8; ++i) {
				float a = i * 0.7853982;
				lc += ToSrgb(saturate(LoadLin(pos + float2(cos(a), sin(a)) * r, size) * exposure * tint));
			}
			lc *= 0.125;
			float mid = saturate(1 - abs(dot(s, kLuma) - 0.5) * 1.8);
			s = saturate(s + (s - lc) * (clarity * 0.085) * mid);
		}
		float  n = lutN;
		float3 x = saturate(s) * (n - 1);
		float  b0 = floor(x.b), b1 = min(b0 + 1, n - 1), t = x.b - b0;
		float2 uv0 = float2((b0 * n + x.r + 0.5) / (n * n), (x.g + 0.5) / n);
		float2 uv1 = float2((b1 * n + x.r + 0.5) / (n * n), uv0.y);
		s = lerp(tex2Dlod(gradeLut, float4(uv0, 0, 0)).rgb, tex2Dlod(gradeLut, float4(uv1, 0, 0)).rgb, t);
		c = lerp(c, ToLinear(s), SpatialGradeMask(maskUv));
	}
	if (grain > 0) {
		float2 cell = floor(pos / grainPx);
		float  n = Hash(cell + frac(time * 0.618) * 113.0) - 0.5;
		float  l = dot(c, kLuma);
		c *= 1 + n * grain * 0.6 * (1.2 - l);
	}
	return float4(ToSrgb(c), 1);
}
)";

		// The game's depth (INTZ) -> R32F: Q.xy = the uv of output pixel (0, 0)'s centre, Q.zw = uv per output pixel. A whole
		// copy (recordings) or one texel (autofocus).
		const char kDepth9[] = R"(
float4 Q : register(c0);
sampler2D depthTex : register(s0);
float4 VS(float3 p : POSITION) : POSITION { return float4(p, 1); }
float4 PS(float2 vpos : VPOS) : COLOR { return float4(tex2Dlod(depthTex, float4(Q.xy + vpos * Q.zw, 0, 0)).r, 0, 0, 1); }
)";

		class RendererDx9 final : public IRenderer
		{
		public:
			explicit RendererDx9(IDirect3DDevice9* dev) : _dev(dev) {}

			const char* Api() const override { return "Direct3D 9"; }

			bool Init(IDXGISwapChain*) override
			{
				if (!_dev || !ImGui_ImplDX9_Init(_dev.Get())) return false;
				_imgui = true;
				InitFilm();
				return true;
			}

			void NewFrame() override { ImGui_ImplDX9_NewFrame(); }

			bool Submit(IDXGISwapChain*, const FilmParams& film, const CaptureRequest& cap, const SourceFrame* source, ImDrawData* draw) override
			{
				const bool wantColor = cap.color != nullptr;
				ComPtr<IDirect3DSurface9> bb;
				if (FAILED(_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return !wantColor;
				D3DSURFACE_DESC bd{};
				bb->GetDesc(&bd);
				dx9depth::OnPresent(_dev.Get(), bd.Width, bd.Height);
				// the game's scene depth (an INTZ texture, Dx9Depth): autofocus texel and recording readback through R32F
				std::uint32_t      dw = 0, dh = 0;
				IDirect3DTexture9* depthTex = dx9depth::Candidate(&dw, &dh);
				if (depthTex && _psDepth) {
					if (_probeWant && ++_probeTick % 3 == 0 &&
						DepthCopy(depthTex, 1, 1, (std::floor(std::clamp(_probeU, 0.0F, 0.9999F) * dw) + 0.5F) / dw, (std::floor(std::clamp(_probeV, 0.0F, 0.9999F) * dh) + 0.5F) / dh, 0, 0)) {
						_probe = _depthCpu[0];
						_hasProbe = true;
					}
					if (cap.depth && DepthCopy(depthTex, dw, dh, 0.5F / dw, 0.5F / dh, 1.0F / dw, 1.0F / dh))
						(*cap.depth)(reinterpret_cast<const std::uint8_t*>(_depthCpu.data()), dw * 4, dw, dh, DXGI_FORMAT_R32_FLOAT);
				}
				_probeWant = false;
				bool ok = true;
				if (wantColor && cap.beforeFilm) ok = Capture(bb.Get(), *cap.color);  // the raw game frame (recording)
				if (_ps) {
					const bool useSource = source && source->rgba && source->w && UploadSource(*source);
					if (film.enabled > 0.5F || useSource) {
						FilmParams f = film;
						f.apiFlags = 0.0F;
						f.depthTexW = f.depthTexH = 0.0F;
						if (depthTex && !useSource) {  // live DOF, depth view, focus map (SM3); no studio backdrop / lights
							f.depthTexW = static_cast<float>(dw);
							f.depthTexH = static_cast<float>(dh);
							f.backdropOn = f.lightsOn = 0.0F;
						} else if (useSource && _srcHasDepth) {  // a recorded frame's own depth (log distance)
							f.depthMode = 1.0F;
							f.depthUsedW = f.depthUsedH = 0.0F;
							f.depthTexW = static_cast<float>(_srcDw);
							f.depthTexH = static_cast<float>(_srcDh);
							f.backdropOn = f.lightsOn = 0.0F;
						} else {
							WithoutDepth(f);
						}
						if (f.gradeOn > 0.5F && !UploadLut()) f.gradeOn = 0.0F;
						Pass(bb.Get(), bd, f, useSource ? _srcTex.Get() : nullptr, f.depthTexW > 0 ? (useSource ? _srcDepthTex.Get() : depthTex) : nullptr);
					}
				}
				if (wantColor && !cap.beforeFilm) ok = Capture(bb.Get(), *cap.color);  // the developed photo
				if (_ps && film.rotate != 0.0F) {
					FilmParams f = film;
					f.apiFlags = kFilmFlagRotate;
					Pass(bb.Get(), bd, f, nullptr);
				}
				if (draw && draw->CmdListsCount > 0) {
					ComPtr<IDirect3DStateBlock9> sb;
					if (SUCCEEDED(_dev->CreateStateBlock(D3DSBT_ALL, &sb))) sb->Capture();
					ComPtr<IDirect3DSurface9> oldRt;
					_dev->GetRenderTarget(0, &oldRt);
					_dev->SetRenderTarget(0, bb.Get());
					if (SUCCEEDED(_dev->BeginScene())) {
						ImGui_ImplDX9_RenderDrawData(draw);
						_dev->EndScene();
					}
					if (oldRt) _dev->SetRenderTarget(0, oldRt.Get());
					if (sb) sb->Apply();
				}
				return ok;
			}

			void SetGradeLut(const GradeLut& lut) override { _lut = lut; }
			void RequestDepthProbe(float u, float v) override
			{
				_probeU = u;
				_probeV = v;
				_probeWant = true;
			}
			bool DepthProbe(float& raw) const override
			{
				if (!_hasProbe) return false;
				raw = _probe;
				return true;
			}

			void BeforeResize() override  // around IDirect3DDevice9::Reset: default-pool objects must go
			{
				if (_imgui) ImGui_ImplDX9_InvalidateDeviceObjects();
				_resolve.Reset();
				_sys.Reset();
				_filmTex.Reset();
				_srcTex.Reset();
				_srcDepthTex.Reset();
				_srcDepthSys.Reset();
				_srcHasDepth = false;
				_depthRt.Reset();
				_depthSys.Reset();
				_srcSys.Reset();
				_lutTex.Reset();
				_lutSys.Reset();
				_srcVersion = ~0ULL;
				_lutVersion = ~0ULL;
			}
			void AfterReset()
			{
				if (_imgui) ImGui_ImplDX9_CreateDeviceObjects();
			}

			void Shutdown() override
			{
				if (_imgui) ImGui_ImplDX9_Shutdown();
				_imgui = false;
				BeforeResize();
				_vs.Reset();
				_ps.Reset();
				_psDepth.Reset();
				_vsDepth.Reset();
				_dev.Reset();
			}

		private:
			void InitFilm()
			{
				ID3DBlob* vs = nullptr;
				ID3DBlob* ps = nullptr;
				ID3DBlob* err = nullptr;
				auto      compile = [&](const char* entry, const char* target, ID3DBlob** out) {
                    if (SUCCEEDED(D3DCompile(kFilm9, sizeof(kFilm9) - 1, "pm_film9", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &err))) return true;
                    log::Info("d3d9: film shader {} failed: {}", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
                    if (err) err->Release(), err = nullptr;
                    return false;
				};
				D3DCAPS9 caps{};
				_dev->GetDeviceCaps(&caps);
				if (caps.PixelShaderVersion < D3DPS_VERSION(3, 0) || caps.VertexShaderVersion < D3DVS_VERSION(3, 0)) {
					log::Info("d3d9: no shader model 3: film pass unavailable");
					return;
				}
				if (compile("VS", "vs_3_0", &vs) && compile("PS", "ps_3_0", &ps)) {
					_dev->CreateVertexShader(static_cast<const DWORD*>(vs->GetBufferPointer()), &_vs);
					_dev->CreatePixelShader(static_cast<const DWORD*>(ps->GetBufferPointer()), &_ps);
					if (!_vs) _ps.Reset();
				}
				if (vs) vs->Release();
				if (ps) ps->Release();
				{  // the depth copy (autofocus, recordings)
					ID3DBlob* dv = nullptr;
					ID3DBlob* dp = nullptr;
					if (SUCCEEDED(D3DCompile(kDepth9, sizeof(kDepth9) - 1, "pm_depth9", nullptr, nullptr, "VS", "vs_3_0", 0, 0, &dv, nullptr)) &&
						SUCCEEDED(D3DCompile(kDepth9, sizeof(kDepth9) - 1, "pm_depth9", nullptr, nullptr, "PS", "ps_3_0", 0, 0, &dp, nullptr))) {
						_dev->CreateVertexShader(static_cast<const DWORD*>(dv->GetBufferPointer()), &_vsDepth);
						_dev->CreatePixelShader(static_cast<const DWORD*>(dp->GetBufferPointer()), &_psDepth);
						if (!_vsDepth) _psDepth.Reset();
					}
					if (dv) dv->Release();
					if (dp) dp->Release();
				}
				log::Info("d3d9: film pass {}", _ps ? "ready" : "unavailable");
			}

			// The depth texture -> an w x h R32F target (uv0 = output pixel (0,0)'s sample point, duv per output pixel) -> CPU
			// (_depthCpu, top-down rows). A synchronous read: only for photos' autofocus probes and recorded frames.
			bool DepthCopy(IDirect3DTexture9* depth, std::uint32_t w, std::uint32_t h, float u0, float v0, float du, float dv)
			{
				if (_depthRt) {
					D3DSURFACE_DESC d{};
					_depthRt->GetDesc(&d);
					if (d.Width != w || d.Height != h) _depthRt.Reset(), _depthSys.Reset();
				}
				if (!_depthRt && FAILED(_dev->CreateRenderTarget(w, h, D3DFMT_R32F, D3DMULTISAMPLE_NONE, 0, FALSE, &_depthRt, nullptr))) return false;
				if (!_depthSys && FAILED(_dev->CreateOffscreenPlainSurface(w, h, D3DFMT_R32F, D3DPOOL_SYSTEMMEM, &_depthSys, nullptr))) return false;
				ComPtr<IDirect3DStateBlock9> sb;
				if (FAILED(_dev->CreateStateBlock(D3DSBT_ALL, &sb))) return false;
				sb->Capture();
				ComPtr<IDirect3DSurface9> oldRt[4], oldDs;
				for (DWORD i = 0; i < 4; ++i) _dev->GetRenderTarget(i, &oldRt[i]);
				_dev->GetDepthStencilSurface(&oldDs);
				_dev->SetRenderTarget(0, _depthRt.Get());
				for (DWORD i = 1; i < 4; ++i) _dev->SetRenderTarget(i, nullptr);
				_dev->SetDepthStencilSurface(nullptr);  // (the depth texture can't be read while it is the depth target)
				const std::pair<D3DRENDERSTATETYPE, DWORD> rs[] = { { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE },
					{ D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_SCISSORTESTENABLE, FALSE },
					{ D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FILLMODE, D3DFILL_SOLID }, { D3DRS_FOGENABLE, FALSE },
					{ D3DRS_CLIPPLANEENABLE, 0 } };
				for (const auto& [k, v] : rs) _dev->SetRenderState(k, v);
				_dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
				_dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
				_dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
				_dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
				_dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
				_dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
				_dev->SetTexture(0, depth);
				_dev->SetVertexShader(_vsDepth.Get());
				_dev->SetPixelShader(_psDepth.Get());
				const float q[4] = { u0, v0, du, dv };
				_dev->SetPixelShaderConstantF(0, q, 1);
				_dev->SetFVF(D3DFVF_XYZ);
				bool drawn = false;
				if (SUCCEEDED(_dev->BeginScene())) {
					const float tri[] = { -1, -1, 0.5F, -1, 3, 0.5F, 3, -1, 0.5F };
					drawn = SUCCEEDED(_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(float) * 3));
					_dev->EndScene();
				}
				_dev->SetTexture(0, nullptr);
				_dev->SetDepthStencilSurface(oldDs.Get());
				for (DWORD i = 0; i < 4; ++i)
					if (i == 0 || oldRt[i]) _dev->SetRenderTarget(i, oldRt[i].Get());
				sb->Apply();
				if (!drawn || FAILED(_dev->GetRenderTargetData(_depthRt.Get(), _depthSys.Get()))) return false;
				D3DLOCKED_RECT lr{};
				if (FAILED(_depthSys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return false;
				_depthCpu.resize(static_cast<std::size_t>(w) * h);
				for (std::uint32_t y = 0; y < h; ++y)
					std::memcpy(_depthCpu.data() + static_cast<std::size_t>(y) * w, static_cast<const std::uint8_t*>(lr.pBits) + static_cast<std::size_t>(y) * lr.Pitch, w * 4);
				_depthSys->UnlockRect();
				dx9depth::SetCopied(true);
				return true;
			}

			// One fullscreen pass into the back buffer. a_src null = a copy of the back buffer.
			void Pass(IDirect3DSurface9* bb, const D3DSURFACE_DESC& bd, const FilmParams& f, IDirect3DTexture9* a_src, IDirect3DTexture9* a_depth = nullptr)
			{
				IDirect3DTexture9* src = a_src;
				if (!src) {
					if (_filmTex) {
						D3DSURFACE_DESC d{};
						_filmTex->GetLevelDesc(0, &d);
						if (d.Width != bd.Width || d.Height != bd.Height || d.Format != bd.Format) _filmTex.Reset();
					}
					if (!_filmTex && FAILED(_dev->CreateTexture(bd.Width, bd.Height, 1, D3DUSAGE_RENDERTARGET, bd.Format, D3DPOOL_DEFAULT, &_filmTex, nullptr))) {
						if (_errLogs++ < 3) log::Info("d3d9: film texture (format {}) failed", static_cast<int>(bd.Format));
						return;
					}
					ComPtr<IDirect3DSurface9> dst;
					_filmTex->GetSurfaceLevel(0, &dst);
					if (!dst || FAILED(_dev->StretchRect(bb, nullptr, dst.Get(), nullptr, D3DTEXF_NONE))) {
						if (_errLogs++ < 3) log::Info("d3d9: back buffer copy failed");
						return;
					}
					src = _filmTex.Get();
				}

				ComPtr<IDirect3DStateBlock9> sb;
				if (FAILED(_dev->CreateStateBlock(D3DSBT_ALL, &sb))) return;
				sb->Capture();
				ComPtr<IDirect3DSurface9> oldRt[4], oldDs;
				for (DWORD i = 0; i < 4; ++i) _dev->GetRenderTarget(i, &oldRt[i]);  // (fails for unset slots: stays null)
				_dev->GetDepthStencilSurface(&oldDs);

				_dev->SetRenderTarget(0, bb);  // (also resets the viewport to the whole target)
				for (DWORD i = 1; i < 4; ++i) _dev->SetRenderTarget(i, nullptr);
				_dev->SetDepthStencilSurface(nullptr);
				const std::pair<D3DRENDERSTATETYPE, DWORD> rs[] = { { D3DRS_ZENABLE, FALSE }, { D3DRS_ZWRITEENABLE, FALSE }, { D3DRS_ALPHABLENDENABLE, FALSE },
					{ D3DRS_ALPHATESTENABLE, FALSE }, { D3DRS_STENCILENABLE, FALSE }, { D3DRS_CULLMODE, D3DCULL_NONE }, { D3DRS_SCISSORTESTENABLE, FALSE },
					{ D3DRS_COLORWRITEENABLE, 0xF }, { D3DRS_SRGBWRITEENABLE, FALSE }, { D3DRS_FILLMODE, D3DFILL_SOLID }, { D3DRS_FOGENABLE, FALSE },
					{ D3DRS_CLIPPLANEENABLE, 0 }, { D3DRS_SEPARATEALPHABLENDENABLE, FALSE }, { D3DRS_MULTISAMPLEMASK, 0xFFFFFFFF } };
				for (const auto& [k, v] : rs) _dev->SetRenderState(k, v);
				for (DWORD s = 0; s < 2; ++s) {
					_dev->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
					_dev->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
					_dev->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
					_dev->SetSamplerState(s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
					_dev->SetSamplerState(s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
					_dev->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);  // raw display-encoded values, as the DX11 pass reads them
					_dev->SetSamplerState(s, D3DSAMP_MAXMIPLEVEL, 0);
					_dev->SetSamplerState(s, D3DSAMP_MIPMAPLODBIAS, 0);
				}
				_dev->SetTexture(0, src);
				_dev->SetTexture(1, _lutTex ? static_cast<IDirect3DBaseTexture9*>(_lutTex.Get()) : src);
				if (a_depth) {  // s2: the game's depth, unfiltered
					_dev->SetSamplerState(2, D3DSAMP_MINFILTER, D3DTEXF_POINT);
					_dev->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
					_dev->SetSamplerState(2, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
					_dev->SetSamplerState(2, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
					_dev->SetSamplerState(2, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
					_dev->SetSamplerState(2, D3DSAMP_SRGBTEXTURE, FALSE);
					_dev->SetTexture(2, a_depth);
				}
				_dev->SetVertexShader(_vs.Get());
				_dev->SetPixelShader(_ps.Get());
				_dev->SetPixelShaderConstantF(0, &f.exposure, 16);
				_dev->SetFVF(D3DFVF_XYZ);
				if (SUCCEEDED(_dev->BeginScene())) {
					const float tri[] = { -1, -1, 0.5F, -1, 3, 0.5F, 3, -1, 0.5F };
					_dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(float) * 3);
					_dev->EndScene();
				}
				_dev->SetTexture(0, nullptr);
				_dev->SetTexture(1, nullptr);
				if (a_depth) _dev->SetTexture(2, nullptr);
				_dev->SetDepthStencilSurface(oldDs.Get());
				for (DWORD i = 0; i < 4; ++i)
					if (i == 0 || oldRt[i]) _dev->SetRenderTarget(i, oldRt[i].Get());
				sb->Apply();  // (after the render targets: SetRenderTarget resets the viewport, the state block puts it back)
			}

			// RGBA8 rows -> an A8R8G8B8 (BGRA in memory) default-pool texture, through a system-memory copy
			bool Upload(ComPtr<IDirect3DTexture9>& tex, ComPtr<IDirect3DTexture9>& sys, const std::uint8_t* rgba, std::uint32_t w, std::uint32_t h)
			{
				if (tex) {
					D3DSURFACE_DESC d{};
					tex->GetLevelDesc(0, &d);
					if (d.Width != w || d.Height != h) tex.Reset(), sys.Reset();
				}
				if (!tex && FAILED(_dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex, nullptr))) return false;
				if (!sys && FAILED(_dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr))) return false;
				D3DLOCKED_RECT lr{};
				if (FAILED(sys->LockRect(0, &lr, nullptr, 0))) return false;
				for (std::uint32_t y = 0; y < h; ++y) {
					const std::uint8_t* in = rgba + static_cast<std::size_t>(y) * w * 4;
					std::uint8_t*       out = static_cast<std::uint8_t*>(lr.pBits) + static_cast<std::size_t>(y) * lr.Pitch;
					for (std::uint32_t x = 0; x < w; ++x, in += 4, out += 4) {
						out[0] = in[2];
						out[1] = in[1];
						out[2] = in[0];
						out[3] = 255;
					}
				}
				sys->UnlockRect(0);
				return SUCCEEDED(_dev->UpdateTexture(sys.Get(), tex.Get()));
			}

			bool UploadSource(const SourceFrame& s)
			{
				if (_srcTex && s.version == _srcVersion) {
					D3DSURFACE_DESC d{};
					_srcTex->GetLevelDesc(0, &d);
					if (d.Width == s.w && d.Height == s.h) return true;
				}
				if (!Upload(_srcTex, _srcSys, s.rgba, s.w, s.h)) return false;
				_srcHasDepth = false;
				if (s.depth && s.dw && s.dh) {  // 16-bit log distance -> L16 (sampled as .r)
					if (_srcDepthTex) {
						D3DSURFACE_DESC d{};
						_srcDepthTex->GetLevelDesc(0, &d);
						if (d.Width != s.dw || d.Height != s.dh) _srcDepthTex.Reset(), _srcDepthSys.Reset();
					}
					if ((_srcDepthTex || SUCCEEDED(_dev->CreateTexture(s.dw, s.dh, 1, 0, D3DFMT_L16, D3DPOOL_DEFAULT, &_srcDepthTex, nullptr))) &&
						(_srcDepthSys || SUCCEEDED(_dev->CreateTexture(s.dw, s.dh, 1, 0, D3DFMT_L16, D3DPOOL_SYSTEMMEM, &_srcDepthSys, nullptr)))) {
						D3DLOCKED_RECT lr{};
						if (SUCCEEDED(_srcDepthSys->LockRect(0, &lr, nullptr, 0))) {
							for (std::uint32_t y = 0; y < s.dh; ++y)
								std::memcpy(static_cast<std::uint8_t*>(lr.pBits) + static_cast<std::size_t>(y) * lr.Pitch, s.depth + static_cast<std::size_t>(y) * s.dw, s.dw * 2);
							_srcDepthSys->UnlockRect(0);
							_srcHasDepth = SUCCEEDED(_dev->UpdateTexture(_srcDepthSys.Get(), _srcDepthTex.Get()));
							_srcDw = s.dw;
							_srcDh = s.dh;
						}
					}
				}
				_srcVersion = s.version;
				return true;
			}

			bool UploadLut()
			{
				if (!_lut.rgba || _lut.n < 2) return false;
				if (_lutTex && _lutVersion == _lut.version) return true;
				if (!Upload(_lutTex, _lutSys, _lut.rgba, _lut.n * _lut.n, _lut.n)) return false;
				_lutVersion = _lut.version;
				return true;
			}

			bool Capture(IDirect3DSurface9* bb, const CaptureFn& fn)
			{
				D3DSURFACE_DESC d{};
				bb->GetDesc(&d);
				const auto fmt = Format9(d.Format);
				if (fmt == PixelFormat::Unsupported) {
					log::Info("capture: D3D9 back buffer format {} not supported yet", static_cast<int>(d.Format));
					return false;
				}
				IDirect3DSurface9* src = bb;
				if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {  // resolve first
					if (!EnsureSurface(_resolve, d, false)) return false;
					if (FAILED(_dev->StretchRect(bb, nullptr, _resolve.Get(), nullptr, D3DTEXF_NONE))) return false;
					src = _resolve.Get();
				}
				if (!EnsureSurface(_sys, d, true)) return false;
				if (FAILED(_dev->GetRenderTargetData(src, _sys.Get()))) return false;
				D3DLOCKED_RECT lr{};
				if (FAILED(_sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return false;
				fn(static_cast<const std::uint8_t*>(lr.pBits), static_cast<std::uint32_t>(lr.Pitch), d.Width, d.Height, fmt);
				_sys->UnlockRect();
				return true;
			}

			bool EnsureSurface(ComPtr<IDirect3DSurface9>& s, const D3DSURFACE_DESC& like, bool system)
			{
				if (s) {
					D3DSURFACE_DESC d{};
					s->GetDesc(&d);
					if (d.Width == like.Width && d.Height == like.Height && d.Format == like.Format) return true;
					s.Reset();
				}
				return system ? SUCCEEDED(_dev->CreateOffscreenPlainSurface(like.Width, like.Height, like.Format, D3DPOOL_SYSTEMMEM, &s, nullptr))
				              : SUCCEEDED(_dev->CreateRenderTarget(like.Width, like.Height, like.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &s, nullptr));
			}

			ComPtr<IDirect3DDevice9>       _dev;
			ComPtr<IDirect3DSurface9>      _resolve, _sys;
			ComPtr<IDirect3DVertexShader9> _vs;
			ComPtr<IDirect3DPixelShader9>  _ps;
			ComPtr<IDirect3DTexture9>      _filmTex, _srcTex, _srcSys, _lutTex, _lutSys;
			std::uint64_t                  _srcVersion = ~0ULL, _lutVersion = ~0ULL;
			GradeLut                       _lut;
			bool                           _imgui = false;
			int                            _errLogs = 0;
			// depth (Dx9Depth)
			ComPtr<IDirect3DVertexShader9> _vsDepth;
			ComPtr<IDirect3DPixelShader9>  _psDepth;
			ComPtr<IDirect3DSurface9>      _depthRt, _depthSys;
			std::vector<float>             _depthCpu;
			float                          _probeU = 0.5F, _probeV = 0.5F, _probe = 0.0F;
			bool                           _probeWant = false, _hasProbe = false;
			unsigned                       _probeTick = 0;
			ComPtr<IDirect3DTexture9>      _srcDepthTex, _srcDepthSys;  // a recorded frame's depth
			std::uint32_t                  _srcDw = 0, _srcDh = 0;
			bool                           _srcHasDepth = false;
		};
	}

	std::unique_ptr<IRenderer> CreateRendererDx9(IDirect3DDevice9* dev) { return std::make_unique<RendererDx9>(dev); }
	void                       Dx9AfterReset(IRenderer* r)
	{
		if (r && std::string_view(r->Api()) == "Direct3D 9") static_cast<RendererDx9*>(r)->AfterReset();
	}
}
