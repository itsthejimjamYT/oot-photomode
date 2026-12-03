#include "Depth.h"
#include "Log.h"
#include "Renderer.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace pm
{
	PixelFormat ToPixelFormat(DXGI_FORMAT f)
	{
		switch (f) {
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return PixelFormat::RGBA8;
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS:
			return PixelFormat::BGRA8;
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			return PixelFormat::RGB10A2;
		default:
			return PixelFormat::Unsupported;  // e.g. R16G16B16A16_FLOAT (HDR scRGB): not yet
		}
	}

	DXGI_FORMAT ToTypeless(DXGI_FORMAT f)
	{
		switch (f) {
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_TYPELESS;
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_TYPELESS;
		case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_TYPELESS;
		case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_TYPELESS;
		default: return f;
		}
	}

	DXGI_FORMAT ToViewFormat(DXGI_FORMAT f)
	{
		switch (ToTypeless(f)) {
		case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
		default: return f;
		}
	}

	bool CompileFilmShaders(void** vsOut, void** psOut, void** psRotOut)
	{
		// Reads the game's display-encoded (sRGB) pixels, works in linear light like a sensor, writes sRGB back.
		static const char kSrc[] = R"(
cbuffer Film : register(b0) {
	float exposure; float grain; float grainPx; float time;
	float3 tint; float enabled;
	float dofOn; float focusU; float focusV; float focusDistM;
	float apertureMm; float focalMm; float sensorMm; float maxRadiusPx;
	float nearM; float farM; float reversed; float depthView;
	float taps; float highlight; float depthUsedW; float depthUsedH;
	float outW; float outH; float depthMode; float tanHalfX;
	float backdropOn; float backdropOffset; float backdropSoft; float backdropStyle;
	float3 backdropColor; float lightsOn;
	float3 light0Pos; float light0Power; float3 light0Color; float light0Radius;
	float3 light1Pos; float light1Power; float3 light1Color; float light1Radius;
	float gradeOn; float clarity; float lutN; float rotate;
	float viewX; float viewY; float viewW; float viewH;
	float zoom;  // the last value sent (D3D12 root constants: 61)
};
Texture2D<float4> src : register(t0);
Texture2D<float>  depthTex : register(t1);
Texture2D<float4> gradeLut : register(t2);   // film recipe: strip LUT, lutN slices of lutN x lutN (blue = slice)
SamplerState      linClamp : register(s0);
static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
float4 VS(uint id : SV_VertexID) : SV_Position {
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
float3 ToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 ToSrgb(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
float Hash(float2 p) { p = frac(p * float2(443.897, 441.423)); p += dot(p, p.yx + 19.19); return frac((p.x + p.y) * p.x); }

// Scene distance in metres at a back-buffer pixel (the depth copy may be smaller: DLSS/FSR render scale).
float SceneDepth(float2 px, float2 size) {
	uint dw, dh; depthTex.GetDimensions(dw, dh);
	float2 used = depthUsedW > 0 ? float2(depthUsedW, depthUsedH) : float2(dw, dh);   // Unreal pads its textures
	// live depth drawn into part of the screen (an emulator's picture): view* is where it lies (film pass only)
	if (viewW > 0 && rotate == 0 && depthMode < 0.5) {
		px -= float2(viewX, viewY); size = float2(viewW, viewH);
		if (any(px < 0) || any(px >= size)) return 1e5;
	}
	int2 p = clamp(int2(px * used / size), int2(0, 0), int2(used) - 1);
	float d = depthTex.Load(int3(p, 0));
	if (depthMode > 0.5) return 0.01 * exp2(d * 23.2534966642);                  // recorded: log2 distance, 1 cm .. 100 km
	if (reversed > 0.5) return d <= 1e-7 ? 1e5 : nearM / d;                     // reversed / infinite far
	return d >= 0.9999999 ? 1e5 : nearM * farM / (farM - d * (farM - nearM));   // standard
}
// Thin-lens circle of confusion, as a signed radius in pixels (negative = in front of the focus plane).
float CocPx(float z, float s, float width) {
	float f = focalMm * 0.001, A = apertureMm * 0.001;
	s = max(s, f * 1.05);
	float c = A * f * (z - s) / (z * (s - f));
	return clamp(c / (sensorMm * 0.001) * width * 0.5, -maxRadiusPx, maxRadiusPx);
}
float FocusDistance(float2 size) {
	if (focusDistM > 0) return focusDistM;
	if (focusDistM == 0) return 1e5;
	float2 c = float2(focusU, focusV) * size; float r = size.x * 0.004;   // autofocus: nearest of a small cross
	return min(SceneDepth(c, size), min(min(SceneDepth(c + float2(r, 0), size), SceneDepth(c - float2(r, 0), size)),
	                                    min(SceneDepth(c + float2(0, r), size), SceneDepth(c - float2(0, r), size))));
}
// The subject's distance for the backdrop and the screen lights: in autofocus the MEDIAN of a 3 x 3 grid round the focus point (the cross above takes
// the nearest sample, which flickers between a leaf and a person), else the focus distance.
float SubjectDistance(float2 size) {
	if (focusDistM >= 0) return FocusDistance(size);
	float2 c = float2(focusU, focusV) * size; float r = size.x * 0.012;
	float v[9];
	[unroll] for (int i = 0; i < 9; ++i) v[i] = SceneDepth(c + float2((i % 3) - 1, (i / 3) - 1) * r, size);
	[unroll] for (int a = 0; a < 5; ++a) [unroll] for (int b = 0; b < 8 - a; ++b) { float lo = min(v[b], v[b + 1]), hi = max(v[b], v[b + 1]); v[b] = lo; v[b + 1] = hi; }
	return v[4];
}
// bilinear, so blur radii under a pixel still soften (as a real lens at f/8 does); px is in output pixels and the
// source may be another size (a recorded frame)
float3 LoadLin(float2 px, float2 size) { return ToLinear(src.SampleLevel(linClamp, px / size, 0).rgb); }

// ---- studio ----
// Backdrop: everything further than the subject + offset becomes a seamless studio backdrop (soft edge).
float3 BackdropColor(float2 px, float2 size) {
	float3 b = backdropColor;
	if (backdropStyle > 0.5) {   // sweep: lit centre, falling off towards the edges and the top, like a paper roll
		float2 d = (px / size - float2(0.5, 0.62)) * float2(1.0, 1.35);
		b *= lerp(1.25, 0.45, saturate(length(d) * 1.4));
	}
	return b;
}
float BackdropMatte(float z, float s) {
	float cut = s + backdropOffset;
	return smoothstep(cut - backdropSoft, cut + backdropSoft, z);
}
float3 Backdrop(float3 c, float z, float s, float2 px, float2 size) {
	if (backdropOn < 0.5) return c;
	return lerp(c, BackdropColor(px, size), BackdropMatte(z, s));
}
// The pixel itself: the matte is averaged over a ring of depth taps (depth-aware feathering), so the depth buffer's aliased,
// stair-stepped edge becomes a smooth one; the ring widens with the Edge setting.
float3 BackdropFeathered(float3 c, float z, float s, float2 px, float2 size) {
	if (backdropOn < 0.5) return c;
	float rad = (1.0 + backdropSoft * 6.0) * size.y / 1080.0;
	float t = BackdropMatte(z, s);
	[unroll] for (int i = 0; i < 8; ++i) {
		float a = i * 0.7853982, r = (i & 1) ? rad : rad * 0.5;
		t += BackdropMatte(SceneDepth(px + float2(cos(a), sin(a)) * r, size), s);
	}
	return lerp(c, BackdropColor(px, size), t / 9.0);
}// View-space position (metres; x right, y up, z forward) of an output pixel at distance z.
float3 ViewPos(float2 px, float z, float2 size) {
	float2 ndc = float2(px.x / size.x * 2 - 1, 1 - px.y / size.y * 2);
	return float3(ndc.x * tanHalfX * z, ndc.y * tanHalfX * size.y / size.x * z, z);
}
float3 OneLight(float3 c, float3 P, float3 N, float3 pos, float power, float3 col, float radius) {
	if (power <= 0) return 0;
	float3 L = pos - P;
	float d2 = dot(L, L);
	float atten = power / (1 + d2 / (radius * radius));
	float diff = saturate(dot(N, L * rsqrt(max(d2, 1e-6))));
	return col * diff * atten * (c * 0.85 + 0.03);   // the light picks up the surface colour
}
)" R"(
// ---- screen-space lights (up to 6): the rig is in the extra rows of the grade LUT (logic/ScreenLights.h), read exactly ----
float LightF(int i) {
	uint4 b = (uint4)(gradeLut.Load(int3(i, (int)lutN, 0)) * 255.0 + 0.5);
	return asfloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));
}
float3 LightF3(int i) { return float3(LightF(i), LightF(i + 1), LightF(i + 2)); }
// Short ray-march in the depth buffer from a surface point towards a light: is something just in front of the ray?
float ContactShadow(float3 P, float3 Ld, float2 px, float2 size) {
	float asp = size.y / size.x, jit = Hash(px), sh = 0;
	[unroll] for (int k = 0; k < 8; ++k) {
		float  t = (k + jit) / 8.0 * 0.16 + 0.02;
		float3 Q = P + Ld * t;
		if (Q.z < 0.05) break;
		float2 q = float2(Q.x / (Q.z * tanHalfX) * 0.5 + 0.5, 0.5 - Q.y / (Q.z * tanHalfX * asp) * 0.5) * size;
		float dz = Q.z - SceneDepth(q, size);   // > 0: a surface is in front of the ray point
		if (dz > 0.015 && dz < 0.12) sh = max(sh, 1.0 - t * 4.0);
	}
	return sh;
}
// The subject when the focus point is far: the nearest surface that several of a 5 x 3 grid of points in the middle of the frame agree on
// (a sizeable one, not a speck), with a mild pull to the centre. Falls back to the focus point.
float3 AutoSubject(float s, float2 size) {
	float z[15]; float2 q[15];
	[unroll] for (int i = 0; i < 15; ++i) {
		q[i] = float2(0.38 + 0.06 * (i % 5), 0.36 + 0.12 * (i / 5));
		z[i] = SceneDepth(q[i] * size, size);
	}
	float best = 1e9; int bi = -1;
	[unroll] for (int a = 0; a < 15; ++a) {
		if (z[a] < 1.0 || z[a] > 2000.0) continue;
		int support = 0;
		[unroll] for (int b = 0; b < 15; ++b) support += (b != a && abs(z[b] - z[a]) < 0.12 * z[a]) ? 1 : 0;
		float score = z[a] * (1.0 + 2.0 * length(q[a] - 0.5));
		if (support >= 2 && score < best) { best = score; bi = a; }
	}
	if (bi < 0) return ViewPos(float2(focusU, focusV) * size, s, size);
	float2 qb = float2(0, 0); float zb = 0;
	[unroll] for (int k = 0; k < 15; ++k) if (k == bi) { qb = q[k]; zb = z[k]; }
	return ViewPos(qb * size, zb, size);
}
float3 ScreenLights(float3 c, float zc, float s, float2 px, float2 size) {
	int   count = (int)(LightF(0) + 0.5);
	float ambient = LightF(1), contact = LightF(2), floorSh = LightF(3), floorY = LightF(4);
	float m = backdropOn > 0.5 ? BackdropMatte(zc, s) : 0.0;   // how much of this pixel is backdrop
	float3 lit = c * ambient;                                    // "ambient down": darken first (low key), then add the lights
	if (zc < 1e4 && m < 0.999) {
		uint dw, dh; depthTex.GetDimensions(dw, dh);
		float2 used = depthUsedW > 0 ? float2(depthUsedW, depthUsedH) : float2(dw, dh);
		float2 st = max(size / used, 1.0);
		float3 P = ViewPos(px, zc, size);
		float3 Pr = ViewPos(px + float2(st.x, 0), SceneDepth(px + float2(st.x, 0), size), size) - P;
		float3 Pl = P - ViewPos(px - float2(st.x, 0), SceneDepth(px - float2(st.x, 0), size), size);
		float3 Pd = ViewPos(px + float2(0, st.y), SceneDepth(px + float2(0, st.y), size), size) - P;
		float3 Pu = P - ViewPos(px - float2(0, st.y), SceneDepth(px - float2(0, st.y), size), size);
		float3 dx = abs(Pr.z) < abs(Pl.z) ? Pr : Pl;
		float3 dy = abs(Pd.z) < abs(Pu.z) ? Pd : Pu;
		float3 N = normalize(cross(dy, dx));
		if (N.z > 0) N = -N;
		float3 V = normalize(-P);
		float3 S = (LightF(5) > 0.5 && s > 15.0) ? AutoSubject(s, size) : ViewPos(float2(focusU, focusV) * size, s, size);
		// silhouette: a vector (x right, y up) pointing to the open, farther side of an edge of the subject (rim lights light these)
		float2 edgeV = 0;
		[unroll] for (int e = 0; e < 2; ++e) {
			float r = (e == 0 ? 2.0 : 5.0) * size.y / 1080.0, w = 0.15 * zc + 0.1;
			edgeV += float2(saturate((SceneDepth(px + float2(r, 0), size) - zc) / w) - saturate((SceneDepth(px - float2(r, 0), size) - zc) / w),
			                saturate((SceneDepth(px - float2(0, r), size) - zc) / w) - saturate((SceneDepth(px + float2(0, r), size) - zc) / w));
		}
		float3 acc = 0;
		for (int i = 0; i < 6; ++i) {
			if (i >= count) break;
			int    o = 8 + i * 17;
			float  power = LightF(o + 6);
			if (power <= 0) continue;
			float3 lp = (LightF(6) > 0.5 ? float3(0.0, 0.0, 0.0) : S) + LightF3(o), col = LightF3(o + 3);
			float  radius = LightF(o + 7), type = LightF(o + 8);
			if (type > 2.5) continue;  // (a REFLECTOR: only the Vulkan film pass bounces light; film.glsl)
			float3 L = lp - P;
			float  d2 = dot(L, L);
			float3 Ld = L * rsqrt(max(d2, 1e-6));
			float  atten = power / (1 + d2 / (radius * radius));
			float  ndl = dot(N, Ld);
			float  diff;
			if (type < 0.5) diff = saturate((ndl + 0.3) / 1.3);                                        // soft: wrapped diffuse
			else if (type < 1.5) diff = saturate(ndl * 0.5 + 0.5) * pow(1 - saturate(dot(N, V)), 2.0) * 1.2 + min(saturate(dot(edgeV, normalize(L.xy + 1e-4))), 1.0) * 2.5;  // rim: grazing edges + the silhouette on the light's side
			else {                                                                                       // spot: a cone aimed at the subject
				float cosA = dot(-Ld, LightF(6) > 0.5 ? LightF3(o + 13) : normalize(S - lp));
				diff = saturate(ndl) * smoothstep(LightF(o + 9), LightF(o + 12), cosA);
			}
			float sp = pow(saturate(dot(N, normalize(Ld + V))), 24.0) * LightF(o + 10) * saturate(ndl * 4);
			float sh = 1;
			if (contact > 0.001 && LightF(o + 11) > 0.5) sh = 1 - 0.6 * contact * ContactShadow(P, Ld, px, size);
			acc += col * atten * (diff * (c * 0.7 + 0.12) + sp) * sh;   // (an albedo floor: dark surfaces light up too)
		}
		lit += acc / (1.0 + 0.4 * dot(acc, kLuma));   // (a soft cap: strong lights roll off instead of clipping)
	}
	if (backdropOn < 0.5) return lit;
	// floor shadow hint: a soft ellipse under the subject on the backdrop
	float2 e = (px - float2(focusU * size.x, floorY * size.y)) / float2(size.y * 0.30, size.y * 0.06);
	float  fs = floorSh > 0.001 ? 1.0 - smoothstep(0.0, 1.0, length(e)) : 0.0;
	return lerp(lit, c * (1 - floorSh * fs * 0.85), m);
}// Studio lights: surface normals rebuilt from depth, lights placed around the subject.
float3 Lights(float3 c, float zc, float s, float2 px, float2 size) {
	if (lightsOn > 1.5) return ScreenLights(c, zc, s, px, size);
	if (lightsOn < 0.5 || zc > 1e4) return c;
	if (backdropOn > 0.5 && zc > s + backdropOffset) return c;   // the backdrop isn't lit by the subject's lights
	// neighbours one DEPTH texel away (the depth may be lower resolution than the image: DLSS/TSR), on whichever side
	// is smoother, so edges don't bend the normal
	uint dw, dh; depthTex.GetDimensions(dw, dh);
	float2 used = depthUsedW > 0 ? float2(depthUsedW, depthUsedH) : float2(dw, dh);
	float2 st = max(size / used, 1.0);
	float3 P = ViewPos(px, zc, size);
	float3 Pr = ViewPos(px + float2(st.x, 0), SceneDepth(px + float2(st.x, 0), size), size) - P;
	float3 Pl = P - ViewPos(px - float2(st.x, 0), SceneDepth(px - float2(st.x, 0), size), size);
	float3 Pd = ViewPos(px + float2(0, st.y), SceneDepth(px + float2(0, st.y), size), size) - P;
	float3 Pu = P - ViewPos(px - float2(0, st.y), SceneDepth(px - float2(0, st.y), size), size);
	float3 dx = abs(Pr.z) < abs(Pl.z) ? Pr : Pl;
	float3 dy = abs(Pd.z) < abs(Pu.z) ? Pd : Pu;
	float3 N = normalize(cross(dy, dx));
	if (N.z > 0) N = -N;                                        // face the camera
	float2 fc = float2(focusU, focusV) * size;
	float3 S = ViewPos(fc, s, size);                            // the subject: the focus point at the focus distance
	return c + OneLight(c, P, N, S + light0Pos, light0Power, light0Color, light0Radius)
	         + OneLight(c, P, N, S + light1Pos, light1Power, light1Color, light1Radius);
}

float MaskByte(float column)
{
	return floor(gradeLut.Load(int3((int)column, 0, 0)).a * 255.0 + 0.5);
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

float4 PS(float4 pos : SV_Position) : SV_Target {
	uint sw, sh; src.GetDimensions(sw, sh);
	float2 size = outW > 0 ? float2(outW, outH) : float2(sw, sh);
	float2 maskUv = pos.xy / size;
	// universal lens zoom: this output pixel shows the source point that far from the centre, divided by the zoom (all
	// later sampling, depth of field included, works in source pixels, so the blur is magnified with the image)
	if (zoom > 1.0001) pos.xy = (pos.xy - size * 0.5) / zoom + size * 0.5;
	float3 c = LoadLin(pos.xy, size);
	if (dofOn > 0.5 || depthView > 0.5 || backdropOn > 0.5 || lightsOn > 0.5) {
		float s = FocusDistance(size);
		float sS = (backdropOn > 0.5 || lightsOn > 1.5) ? SubjectDistance(size) : s;
		float zc = SceneDepth(pos.xy, size);
		c = BackdropFeathered(c, zc, sS, pos.xy, size);
		float cc = CocPx(zc, s, size.x);
		if (depthView > 1.5) {          // focus map: sharp = clear, red = in front of focus, blue = behind
			float t = saturate(abs(cc) / 6);
			float3 tintc = cc < 0 ? float3(1, 0.25, 0.15) : float3(0.2, 0.45, 1);
			return float4(ToSrgb(lerp(c, tintc * (0.25 + dot(c, kLuma)), t * 0.85)), 1);
		}
		if (depthView > 0.5) {          // depth: near white, far black (log scale, 0.3 m to 100 m)
			float v = 1 - saturate(log2(zc / 0.3) / log2(100 / 0.3));
			return float4(v, v, v, 1);
		}
		if (maxRadiusPx >= 0.25) {
			// per-pixel rotation of the sample spiral (interleaved gradient noise): fine grain instead of moire
			float jitter = frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715)))) * 6.2831853;

			// 1. Scout: how far does this pixel need to look? Its own blur disc, or further if a blurred object in
			//    front of it is close enough for its disc to reach here. Sampling only that radius keeps the gather
			//    dense (smooth) instead of spreading the taps over the scene's largest possible blur.
			float R = abs(cc);
			[unroll] for (int j = 0; j < 16; j++) {
				float rr = sqrt((j + 0.5) / 16) * maxRadiusPx, th = j * 2.39996323 + jitter * 0.37;
				float2 sp = pos.xy + float2(cos(th), sin(th)) * rr;
				if (any(sp < 0) || any(sp >= size)) continue;
				float zs = SceneDepth(sp, size), cs = CocPx(zs, s, size.x);
				if (zs < zc && abs(cs) > rr - 1.5) R = max(R, abs(cs));
			}
			R = min(R, maxRadiusPx);

			if (R >= 0.25) {
				// 2. Two layers, like a real lens:
				//  - far / in-focus layer: a sample counts where its blur disc reaches this pixel, but something behind
				//    this pixel can't blur over it (it is hidden), so its reach is limited by this pixel's own blur.
				//  - near layer (in front of the focus plane): each source spreads its light evenly over its disc
				//    (weight 1/coc^2), so its coverage here is an opacity. A blurred foreground edge goes
				//    semi-transparent on both sides of its outline, and the background shows through it.
				int    n = (int)taps;
				float  area = R * R / n;          // disc area each sample stands for (over pi)
				float3 farAcc = 0, nearAcc = 0, fillAcc = 0;
				float  farW = 0, nearW = 0, fillW = 0, alpha = 0;
				float  tc = saturate(-cc - 1);    // this pixel is in the near field
				farAcc += c * (1 - tc); farW += 1 - tc;
				float  wc = tc / max(cc * cc, 1);
				nearAcc += c * wc; nearW += wc;
				[loop] for (int i = 0; i < n; i++) {
					float rr = sqrt((i + 0.5) / n) * R;
					float th = i * 2.39996323 + jitter;
					float2 sp = pos.xy + float2(cos(th), sin(th)) * rr;
					if (any(sp < 0) || any(sp >= size)) continue;   // off-screen: no data
					float zs = SceneDepth(sp, size), cs = CocPx(zs, s, size.x);
					float3 sc = Backdrop(LoadLin(sp, size), zs, sS, sp, size);
					float boost = 1 + highlight * saturate(dot(sc, kLuma) - 0.95) * 20;  // clipped highlights only
					float t = saturate(-cs - 1);
					float reach = zs > zc ? min(abs(cs), abs(cc)) : abs(cs);
					float wf = saturate(reach - rr + 1) * (1 - t) * boost;
					farAcc += sc * wf; farW += wf;
					float wfill = (1 - t) / (1 + rr);  // nearest background, for where the foreground lets it show
					fillAcc += sc * wfill; fillW += wfill;
					float cover = saturate(abs(cs) - rr + 1) * t / max(cs * cs, 1);
					nearAcc += sc * cover * boost; nearW += cover * boost;
					alpha += cover * area;
				}
				float3 farC = (farAcc + fillAcc * 1e-3) / max(farW + fillW * 1e-3, 1e-6);
				float3 nearC = nearW > 0 ? nearAcc / nearW : farC;
				c = lerp(farC, nearC, saturate(alpha));
			}
		}
		c = Lights(c, zc, sS, pos.xy, size);
	}
	c *= exposure * tint;
	// highlights roll off instead of clipping hard
	float3 over = max(c - 0.8, 0);
	c = min(c, 0.8) + 0.2 * (1 - exp(-over / 0.2));
	if (gradeOn > 0.5) {   // film recipe, on display-referred values as in the camera mod
		float3 s = ToSrgb(c);
		if (abs(clarity) > 0.01) {   // midtone local contrast around an 8-tap ring
			float  r = 6.0 * size.y / 1080.0;
			float3 lc = 0;
			[unroll] for (int i = 0; i < 8; ++i) {
				float a = i * 0.7853982;
				lc += ToSrgb(saturate(LoadLin(pos.xy + float2(cos(a), sin(a)) * r, size) * exposure * tint));
			}
			lc *= 0.125;
			float mid = saturate(1 - abs(dot(s, kLuma) - 0.5) * 1.8);
			s = saturate(s + (s - lc) * (clarity * 0.085) * mid);
		}
		float  n = lutN;
		float3 x = saturate(s) * (n - 1);
		float  b0 = floor(x.b), b1 = min(b0 + 1, n - 1), t = x.b - b0;
		float2 uv0 = float2((b0 * n + x.r + 0.5) / (n * n), (x.g + 0.5) / (n + 4.0));
		float2 uv1 = float2((b1 * n + x.r + 0.5) / (n * n), uv0.y);
		s = lerp(gradeLut.SampleLevel(linClamp, uv0, 0).rgb, gradeLut.SampleLevel(linClamp, uv1, 0).rgb, t);
		c = lerp(c, ToLinear(s), SpatialGradeMask(maskUv));
	}
	if (grain > 0) {
		float2 cell = floor(pos.xy / grainPx);
		float  n = Hash(cell + frac(time * 0.618) * 113.0) - 0.5;
		float  l = dot(c, float3(0.2126, 0.7152, 0.0722));
		c *= 1 + n * grain * 0.6 * (1.2 - l);  // grain shows most in shadows/mids
	}
	return float4(ToSrgb(c), 1);
}

// Rotate-back pass: a vertical frame is rendered sideways (rolled 90 degrees) to use the frame's long side; this shows
// it upright, fitted to the screen's height and centred, black either side. (The photo itself is turned on the CPU.)
float4 PSRot(float4 pos : SV_Position) : SV_Target {
	float2 p = (pos.xy - float2(viewX, viewY)) / float2(viewW, viewH);   // 0..1 across the upright image
	if (any(p < 0) || any(p > 1)) return float4(0, 0, 0, 1);
	float2 d = float2(0.25 / viewW, 0.25 / viewH);                       // four taps per screen pixel: a smoother downscale
	float3 c = 0;
	[unroll] for (int i = 0; i < 4; ++i) {
		float2 q = p + float2((i & 1) ? d.x : -d.x, (i & 2) ? d.y : -d.y);
		float2 uv = rotate > 0 ? float2(q.y, 1 - q.x) : float2(1 - q.y, q.x);
		c += src.SampleLevel(linClamp, uv, 0).rgb;
	}
	return float4(c * 0.25, 1);
}
)";
		ID3DBlob* err = nullptr;
		auto      compile = [&](const char* entry, const char* target, void** out) {
            const HRESULT hr = D3DCompile(kSrc, sizeof(kSrc) - 1, "pm_film", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                     reinterpret_cast<ID3DBlob**>(out), &err);
            if (FAILED(hr)) {
                log::Info("film shader {} failed: {}", entry, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
                if (err) err->Release();
                return false;
            }
            return true;
		};
		return compile("VS", "vs_5_0", vsOut) && compile("PS", "ps_5_0", psOut) && (!psRotOut || compile("PSRot", "ps_5_0", psRotOut));
	}

	namespace
	{
		// Everything the film pass touches, so the game never sees a changed pipeline.
		struct StateBackup
		{
			UINT                            vpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			D3D11_VIEWPORT                  vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
			ComPtr<ID3D11RasterizerState>   rs;
			ComPtr<ID3D11BlendState>        blend;
			float                           blendFactor[4]{};
			UINT                            sampleMask = 0;
			ComPtr<ID3D11DepthStencilState> dss;
			UINT                            stencilRef = 0;
			ComPtr<ID3D11RenderTargetView>  rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
			ComPtr<ID3D11DepthStencilView>  dsv;
			ComPtr<ID3D11ShaderResourceView> psSrv, psSrv1, psSrv2;
			ComPtr<ID3D11SamplerState>       psSampler;
			ComPtr<ID3D11Buffer>            psCb;
			ComPtr<ID3D11PixelShader>       ps;
			ComPtr<ID3D11VertexShader>      vs;
			ComPtr<ID3D11GeometryShader>    gs;
			ComPtr<ID3D11HullShader>        hs;
			ComPtr<ID3D11DomainShader>      ds;
			ID3D11ClassInstance*            psInst[256]{};
			ID3D11ClassInstance*            vsInst[256]{};
			ID3D11ClassInstance*            gsInst[256]{};
			UINT                            psInstN = 256, vsInstN = 256, gsInstN = 256;
			D3D11_PRIMITIVE_TOPOLOGY        topo{};
			ComPtr<ID3D11InputLayout>       layout;

			void Save(ID3D11DeviceContext* c)
			{
				c->RSGetViewports(&vpCount, vp);
				c->RSGetState(&rs);
				c->OMGetBlendState(&blend, blendFactor, &sampleMask);
				c->OMGetDepthStencilState(&dss, &stencilRef);
				ID3D11RenderTargetView* r[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				c->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, r, &dsv);
				for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) rtv[i].Attach(r[i]);
				c->PSGetShaderResources(0, 1, &psSrv);
				c->PSGetShaderResources(1, 1, &psSrv1);
				c->PSGetShaderResources(2, 1, &psSrv2);
				c->PSGetSamplers(0, 1, &psSampler);
				c->PSGetConstantBuffers(0, 1, &psCb);
				c->PSGetShader(&ps, psInst, &psInstN);
				c->VSGetShader(&vs, vsInst, &vsInstN);
				c->GSGetShader(&gs, gsInst, &gsInstN);
				c->HSGetShader(&hs, nullptr, nullptr);
				c->DSGetShader(&ds, nullptr, nullptr);
				c->IAGetPrimitiveTopology(&topo);
				c->IAGetInputLayout(&layout);
			}

			void Restore(ID3D11DeviceContext* c)
			{
				c->RSSetViewports(vpCount, vp);
				c->RSSetState(rs.Get());
				c->OMSetBlendState(blend.Get(), blendFactor, sampleMask);
				c->OMSetDepthStencilState(dss.Get(), stencilRef);
				ID3D11RenderTargetView* r[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
				for (int i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) r[i] = rtv[i].Get();
				c->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, r, dsv.Get());
				c->PSSetShaderResources(0, 1, psSrv.GetAddressOf());
				c->PSSetShaderResources(1, 1, psSrv1.GetAddressOf());
				c->PSSetShaderResources(2, 1, psSrv2.GetAddressOf());
				c->PSSetSamplers(0, 1, psSampler.GetAddressOf());
				c->PSSetConstantBuffers(0, 1, psCb.GetAddressOf());
				c->PSSetShader(ps.Get(), psInst, psInstN);
				c->VSSetShader(vs.Get(), vsInst, vsInstN);
				c->GSSetShader(gs.Get(), gsInst, gsInstN);
				c->HSSetShader(hs.Get(), nullptr, 0);
				c->DSSetShader(ds.Get(), nullptr, 0);
				c->IASetPrimitiveTopology(topo);
				c->IASetInputLayout(layout.Get());
				for (UINT i = 0; i < psInstN; ++i) if (psInst[i]) psInst[i]->Release();
				for (UINT i = 0; i < vsInstN; ++i) if (vsInst[i]) vsInst[i]->Release();
				for (UINT i = 0; i < gsInstN; ++i) if (gsInst[i]) gsInst[i]->Release();
			}
		};

		class RendererDx11 final : public IRenderer
		{
		public:
			const char* Api() const override { return "DirectX 11"; }

			bool Init(IDXGISwapChain* sc) override
			{
				if (FAILED(sc->GetDevice(IID_PPV_ARGS(&_dev)))) return false;  // not a D3D11 swap chain
				_dev->GetImmediateContext(&_ctx);
				if (!ImGui_ImplDX11_Init(_dev.Get(), _ctx.Get())) return false;
				_imgui = true;

				ComPtr<ID3DBlob> vs, ps, psRot;
				if (CompileFilmShaders(reinterpret_cast<void**>(vs.GetAddressOf()), reinterpret_cast<void**>(ps.GetAddressOf()), reinterpret_cast<void**>(psRot.GetAddressOf())) &&
					SUCCEEDED(_dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &_vs)) &&
					SUCCEEDED(_dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &_ps))) {
					_dev->CreatePixelShader(psRot->GetBufferPointer(), psRot->GetBufferSize(), nullptr, &_psRot);
					D3D11_BUFFER_DESC bd{ sizeof(FilmParams), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
					_dev->CreateBuffer(&bd, nullptr, &_cb);
					D3D11_SAMPLER_DESC sd{ D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP };
					sd.MaxLOD = D3D11_FLOAT32_MAX;
					_dev->CreateSamplerState(&sd, &_sampler);
				} else {
					log::Info("dx11: film pass unavailable (camera exposure won't show live)");
				}
				return true;
			}

			void NewFrame() override { ImGui_ImplDX11_NewFrame(); }

			bool Submit(IDXGISwapChain* sc, const FilmParams& film, const CaptureRequest& cap, const SourceFrame* source, ImDrawData* draw) override
			{
				const bool              wantColor = cap.color != nullptr;
				ComPtr<ID3D11Texture2D> bb;
				if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) return !wantColor;
				D3D11_TEXTURE2D_DESC desc{};
				bb->GetDesc(&desc);

				ComPtr<ID3D11RenderTargetView> rtv;
				D3D11_RENDER_TARGET_VIEW_DESC  rd{};
				rd.Format = ToViewFormat(desc.Format);
				rd.ViewDimension = desc.SampleDesc.Count > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMS : D3D11_RTV_DIMENSION_TEXTURE2D;
				_dev->CreateRenderTargetView(bb.Get(), &rd, &rtv);

				if (_hold != kHoldNone && desc.SampleDesc.Count == 1) {  // a paused emulator: keep / bring back its clean frame
					if (_held) {
						D3D11_TEXTURE2D_DESC hd{};
						_held->GetDesc(&hd);
						if (hd.Width != desc.Width || hd.Height != desc.Height || hd.Format != desc.Format) _held.Reset();
					}
					if (_hold == kHoldSave) {
						if (!_held) {
							D3D11_TEXTURE2D_DESC hd = desc;
							hd.BindFlags = 0;
							hd.MiscFlags = 0;
							hd.CPUAccessFlags = 0;
							hd.Usage = D3D11_USAGE_DEFAULT;
							_dev->CreateTexture2D(&hd, nullptr, &_held);
						}
						if (_held) _ctx->CopyResource(_held.Get(), bb.Get());
					} else if (_held) {
						_ctx->CopyResource(bb.Get(), _held.Get());
					}
				}
				_hold = kHoldNone;

				const bool useSource = source && source->rgba && source->w && UploadSource(*source);
				bool       ok = true;
				if (wantColor && cap.beforeFilm) ok = Capture(bb.Get(), desc, *cap.color);  // the raw game frame (recording)

				ID3D11ShaderResourceView* liveDepth = nullptr;
				if (!useSource && (NeedsDepth(film) || cap.depth || _probeWant)) liveDepth = depth::Dx11CopyNow(_ctx.Get());
				if (_probeWant && liveDepth) Probe(liveDepth);  // universal autofocus
				_probeWant = false;
				if ((film.enabled > 0.5F || useSource) && rtv) {
					FilmParams                f = film;
					ID3D11ShaderResourceView* depthSrv = liveDepth;
					ID3D11ShaderResourceView* colorSrc = nullptr;
					if (useSource) {
						colorSrc = _srcColorSrv.Get();
						depthSrv = _srcHasDepth ? _srcDepthSrv.Get() : nullptr;
						f.depthMode = 1.0F;
						f.depthUsedW = f.depthUsedH = 0.0F;
					}
					if (!depthSrv) WithoutDepth(f);
					if ((f.gradeOn > 0.5F || f.lightsOn > 1.5F) && !UploadLut()) {  // (the screen lights live in the LUT's extra rows)
						f.gradeOn = 0.0F;
						if (f.lightsOn > 1.5F) f.lightsOn = 1.0F;  // the older two-light path
					}
					Film(bb.Get(), desc, rtv.Get(), f, depthSrv, colorSrc, _ps.Get());
				}
				if (wantColor && !cap.beforeFilm) ok = Capture(bb.Get(), desc, *cap.color);  // the developed photo
				if (film.rotate != 0.0F && rtv && _psRot) Film(bb.Get(), desc, rtv.Get(), film, nullptr, nullptr, _psRot.Get());  // shown upright
				if (cap.depth && liveDepth) CaptureDepth(liveDepth, *cap.depth);

				if (draw && draw->CmdListsCount > 0 && rtv) {
					ComPtr<ID3D11RenderTargetView> oldRtv;
					ComPtr<ID3D11DepthStencilView> oldDsv;
					_ctx->OMGetRenderTargets(1, &oldRtv, &oldDsv);
					_ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
					ImGui_ImplDX11_RenderDrawData(draw);
					_ctx->OMSetRenderTargets(1, oldRtv.GetAddressOf(), oldDsv.Get());
				}
				return ok;
			}

			bool UploadSource(const SourceFrame& s)
			{
				auto ensure = [&](ComPtr<ID3D11Texture2D>& tex, ComPtr<ID3D11ShaderResourceView>& srv, std::uint32_t w, std::uint32_t h, DXGI_FORMAT fmt) {
					if (tex) {
						D3D11_TEXTURE2D_DESC d{};
						tex->GetDesc(&d);
						if (d.Width == w && d.Height == h) return true;
						srv.Reset();
						tex.Reset();
					}
					D3D11_TEXTURE2D_DESC d{ w, h, 1, 1, fmt, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
					_srcVersion = ~0ULL;
					return SUCCEEDED(_dev->CreateTexture2D(&d, nullptr, &tex)) && SUCCEEDED(_dev->CreateShaderResourceView(tex.Get(), nullptr, &srv));
				};
				if (!ensure(_srcColor, _srcColorSrv, s.w, s.h, DXGI_FORMAT_R8G8B8A8_UNORM)) return false;
				_srcHasDepth = s.depth && s.dw && s.dh && ensure(_srcDepth, _srcDepthSrv, s.dw, s.dh, DXGI_FORMAT_R16_UNORM);
				if (s.version != _srcVersion) {
					_ctx->UpdateSubresource(_srcColor.Get(), 0, nullptr, s.rgba, s.w * 4, 0);
					if (_srcHasDepth) _ctx->UpdateSubresource(_srcDepth.Get(), 0, nullptr, s.depth, s.dw * 2, 0);
					_srcVersion = s.version;
				}
				return true;
			}

			void SetGradeLut(const GradeLut& lut) override { _lut = lut; }
			void SetHold(int mode) override { _hold = mode; }
			bool CanHold() const override { return true; }

			void RequestDepthProbe(float u, float v) override
			{
				_probeU = u;
				_probeV = v;
				_probeWant = true;
			}
			bool DepthProbe(float& raw) const override
			{
				raw = _probeVal;
				return _probeHave;
			}
			// One texel of the depth copy into a 1x1 staging texture; the other one (last frame's) is read without waiting.
			void Probe(ID3D11ShaderResourceView* srv)
			{
				ComPtr<ID3D11Resource> res;
				srv->GetResource(&res);
				ComPtr<ID3D11Texture2D> tex;
				if (FAILED(res.As(&tex))) return;
				D3D11_TEXTURE2D_DESC d{};
				tex->GetDesc(&d);
				for (int i = 0; i < 2; ++i) {  // (indices: ComPtr's operator& would release the texture)
					if (_probeStage[i]) {
						D3D11_TEXTURE2D_DESC sd{};
						_probeStage[i]->GetDesc(&sd);
						if (sd.Format != d.Format) _probeStage[i].Reset();
					}
					if (!_probeStage[i]) {
						D3D11_TEXTURE2D_DESC sd{ 1, 1, 1, 1, d.Format, { 1, 0 }, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0 };
						if (const HRESULT hr = _dev->CreateTexture2D(&sd, nullptr, _probeStage[i].ReleaseAndGetAddressOf()); FAILED(hr)) {
							static bool once = false;
							if (!once) once = true, log::Info("depth probe: staging texture (format {}) failed 0x{:08X}", static_cast<int>(d.Format), static_cast<unsigned>(hr));
							return;
						}
						_probePending[i] = false;
					}
				}
				// read any texel the GPU has finished (games run a few frames ahead, so this can take a while), and only
				// copy into a staging texture that isn't still waiting to be read
				const DXGI_FORMAT fam = depth::DepthTypeless(d.Format) != DXGI_FORMAT_UNKNOWN ? depth::DepthTypeless(d.Format) : d.Format;
				for (int i = 0; i < 2; ++i) {
					if (!_probePending[i]) continue;
					D3D11_MAPPED_SUBRESOURCE m{};
					const HRESULT mhr = _ctx->Map(_probeStage[i].Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
					static int fails = 0;
					if (FAILED(mhr) && mhr != DXGI_ERROR_WAS_STILL_DRAWING && fails++ < 3) log::Info("depth probe: map failed 0x{:08X}", static_cast<unsigned>(mhr));
					if (SUCCEEDED(mhr)) {
						_probeVal = DecodeDepthTexel(static_cast<const std::uint8_t*>(m.pData), fam);
						_probeHave = true;
						_ctx->Unmap(_probeStage[i].Get(), 0);
						_probePending[i] = false;
					}
				}
				if (_probePending[_probeSlot]) _probeSlot ^= 1;
				if (_probePending[_probeSlot]) return;  // both still in flight
				const int other = _probeSlot ^ 1;
				const auto st = depth::GetStatus();
				const UINT uw = st.usedW ? st.usedW : d.Width, uh = st.usedH ? st.usedH : d.Height;
				const UINT x = std::min<UINT>(uw - 1, static_cast<UINT>(std::clamp(_probeU, 0.0F, 1.0F) * uw));
				const UINT y = std::min<UINT>(uh - 1, static_cast<UINT>(std::clamp(_probeV, 0.0F, 1.0F) * uh));
				const D3D11_BOX box{ x, y, 0, x + 1, y + 1, 1 };
				_ctx->CopySubresourceRegion(_probeStage[_probeSlot].Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
				_probePending[_probeSlot] = true;
				{
					static bool once = false;
					if (!once) once = true, log::Info("depth probe: first texel copy at {},{} of {}x{} (format {})", x, y, d.Width, d.Height, static_cast<int>(d.Format));
				}
				_probeSlot = other;
			}

			bool UploadLut()
			{
				if (!_lut.rgba || _lut.n < 2 || _lut.rows < _lut.n + kLutExtraRows) return false;
				if (_lutTex && _lutVersion == _lut.version) return true;
				if (!_lutTex || _lutN != _lut.n) {
					_lutSrv.Reset();
					_lutTex.Reset();
					D3D11_TEXTURE2D_DESC d{ _lut.n * _lut.n, _lut.n + kLutExtraRows, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 };
					if (FAILED(_dev->CreateTexture2D(&d, nullptr, &_lutTex)) || FAILED(_dev->CreateShaderResourceView(_lutTex.Get(), nullptr, &_lutSrv))) return false;
					_lutN = _lut.n;
				}
				_ctx->UpdateSubresource(_lutTex.Get(), 0, nullptr, _lut.rgba, _lut.n * _lut.n * 4, 0);
				_lutVersion = _lut.version;
				return true;
			}

			void CaptureDepth(ID3D11ShaderResourceView* srv, const DepthCaptureFn& fn)
			{
				ComPtr<ID3D11Resource> res;
				srv->GetResource(&res);
				ComPtr<ID3D11Texture2D> tex;
				if (FAILED(res.As(&tex))) return;
				D3D11_TEXTURE2D_DESC d{};
				tex->GetDesc(&d);
				if (!Ensure(_depthStaging, d, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ)) return;
				_ctx->CopyResource(_depthStaging.Get(), tex.Get());
				D3D11_MAPPED_SUBRESOURCE m{};
				if (FAILED(_ctx->Map(_depthStaging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
				fn(static_cast<const std::uint8_t*>(m.pData), m.RowPitch, d.Width, d.Height, d.Format);
				_ctx->Unmap(_depthStaging.Get(), 0);
			}

			void BeforeResize() override
			{
				_staging.Reset();
				_resolve.Reset();
				_filmSrv.Reset();
				_filmTex.Reset();
				_depthStaging.Reset();
			}

			void Shutdown() override
			{
				if (_imgui) ImGui_ImplDX11_Shutdown();
				_imgui = false;
				BeforeResize();
				_vs.Reset();
				_ps.Reset();
				_cb.Reset();
				_ctx.Reset();
				_dev.Reset();
			}

		private:
			void Film(ID3D11Texture2D* bb, const D3D11_TEXTURE2D_DESC& desc, ID3D11RenderTargetView* rtv, const FilmParams& film,
				ID3D11ShaderResourceView* depthSrv, ID3D11ShaderResourceView* colorSrc, ID3D11PixelShader* ps)
			{
				if (!ps || desc.SampleDesc.Count > 1 || ToPixelFormat(desc.Format) == PixelFormat::Unsupported) return;
				if (_filmTex) {
					D3D11_TEXTURE2D_DESC d{};
					_filmTex->GetDesc(&d);
					if (d.Width != desc.Width || d.Height != desc.Height || d.Format != ToTypeless(desc.Format)) {
						_filmSrv.Reset();
						_filmTex.Reset();
					}
				}
				if (!_filmTex) {
					D3D11_TEXTURE2D_DESC d = desc;
					d.Format = ToTypeless(desc.Format);
					d.MipLevels = 1;
					d.ArraySize = 1;
					d.Usage = D3D11_USAGE_DEFAULT;
					d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
					d.CPUAccessFlags = 0;
					d.MiscFlags = 0;
					if (FAILED(_dev->CreateTexture2D(&d, nullptr, &_filmTex))) return;
					D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = ToViewFormat(desc.Format);
					sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					sd.Texture2D.MipLevels = 1;
					if (FAILED(_dev->CreateShaderResourceView(_filmTex.Get(), &sd, &_filmSrv))) return;
				}
				if (!colorSrc) _ctx->CopyResource(_filmTex.Get(), bb);  // a recorded frame (replay) is its own source

				D3D11_MAPPED_SUBRESOURCE m{};
				if (FAILED(_ctx->Map(_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
				memcpy(m.pData, &film, sizeof(film));
				_ctx->Unmap(_cb.Get(), 0);

				StateBackup s;
				s.Save(_ctx.Get());
				D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0, 1 };
				_ctx->RSSetViewports(1, &vp);
				_ctx->RSSetState(nullptr);
				_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
				_ctx->OMSetDepthStencilState(nullptr, 0);
				_ctx->OMSetRenderTargets(1, &rtv, nullptr);
				_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				_ctx->IASetInputLayout(nullptr);
				_ctx->VSSetShader(_vs.Get(), nullptr, 0);
				_ctx->GSSetShader(nullptr, nullptr, 0);
				_ctx->HSSetShader(nullptr, nullptr, 0);
				_ctx->DSSetShader(nullptr, nullptr, 0);
				_ctx->PSSetShader(ps, nullptr, 0);
				ID3D11ShaderResourceView* srvs[3] = { colorSrc ? colorSrc : _filmSrv.Get(), depthSrv, _lutSrv.Get() };
				_ctx->PSSetShaderResources(0, 3, srvs);
				_ctx->PSSetConstantBuffers(0, 1, _cb.GetAddressOf());
				_ctx->PSSetSamplers(0, 1, _sampler.GetAddressOf());
				_ctx->Draw(3, 0);
				ID3D11ShaderResourceView* none[3] = {};
				_ctx->PSSetShaderResources(0, 3, none);
				s.Restore(_ctx.Get());
			}

			bool Capture(ID3D11Texture2D* bb, const D3D11_TEXTURE2D_DESC& desc, const CaptureFn& fn)
			{
				const auto fmt = ToPixelFormat(desc.Format);
				if (fmt == PixelFormat::Unsupported) {
					log::Info("capture: back buffer format {} not supported yet", static_cast<int>(desc.Format));
					return false;
				}
				ID3D11Texture2D* src = bb;
				if (desc.SampleDesc.Count > 1) {
					if (!Ensure(_resolve, desc, D3D11_USAGE_DEFAULT, 0)) return false;
					_ctx->ResolveSubresource(_resolve.Get(), 0, bb, 0, ToViewFormat(desc.Format));
					src = _resolve.Get();
				}
				if (!Ensure(_staging, desc, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ)) return false;
				_ctx->CopyResource(_staging.Get(), src);
				D3D11_MAPPED_SUBRESOURCE m{};
				if (FAILED(_ctx->Map(_staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
				fn(static_cast<const std::uint8_t*>(m.pData), m.RowPitch, desc.Width, desc.Height, fmt);
				_ctx->Unmap(_staging.Get(), 0);
				return true;
			}

			bool Ensure(ComPtr<ID3D11Texture2D>& tex, const D3D11_TEXTURE2D_DESC& like, D3D11_USAGE usage, UINT cpu)
			{
				if (tex) {
					D3D11_TEXTURE2D_DESC d{};
					tex->GetDesc(&d);
					if (d.Width == like.Width && d.Height == like.Height && d.Format == like.Format) return true;
					tex.Reset();
				}
				D3D11_TEXTURE2D_DESC d = like;
				d.MipLevels = 1;
				d.ArraySize = 1;
				d.SampleDesc = { 1, 0 };
				d.Usage = usage;
				d.BindFlags = 0;
				d.CPUAccessFlags = cpu;
				d.MiscFlags = 0;
				return SUCCEEDED(_dev->CreateTexture2D(&d, nullptr, &tex));
			}

			ComPtr<ID3D11Device>             _dev;
			ComPtr<ID3D11DeviceContext>      _ctx;
			ComPtr<ID3D11Texture2D>          _staging, _resolve, _filmTex, _depthStaging, _srcColor, _srcDepth, _held;
			int                              _hold = kHoldNone;
			ComPtr<ID3D11ShaderResourceView> _srcColorSrv, _srcDepthSrv;
			std::uint64_t                    _srcVersion = ~0ULL;
			bool                             _srcHasDepth = false;
			ComPtr<ID3D11ShaderResourceView> _filmSrv;
			ComPtr<ID3D11VertexShader>       _vs;
			ComPtr<ID3D11PixelShader>        _ps, _psRot;
			ComPtr<ID3D11Buffer>             _cb;
			ComPtr<ID3D11SamplerState>       _sampler;
			GradeLut                         _lut;
			ComPtr<ID3D11Texture2D>          _lutTex;
			ComPtr<ID3D11ShaderResourceView> _lutSrv;
			std::uint64_t                    _lutVersion = 0;
			std::uint32_t                    _lutN = 0;
			bool                             _imgui = false;
			// depth probe
			ComPtr<ID3D11Texture2D> _probeStage[2];
			bool                    _probePending[2]{};
			int                     _probeSlot = 0;
			float                   _probeU = 0.5F, _probeV = 0.5F, _probeVal = 0.0F;
			bool                    _probeWant = false, _probeHave = false;
		};
	}

	std::unique_ptr<IRenderer> CreateRendererDx11() { return std::make_unique<RendererDx11>(); }
#if !defined(_WIN64)
	std::unique_ptr<IRenderer> CreateRendererDx12() { return nullptr; }  // the 32-bit build has no D3D12 renderer
#endif
}
