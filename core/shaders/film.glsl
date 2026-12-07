// The film pass for OpenGL and Vulkan: a GLSL port of the HLSL in RendererDx11.cpp (keep the two in step).
//
// One source for every target. The including file (or the OpenGL renderer at run time) puts a #version line and one of
// these defines in front:
//   PM_VULKAN   Vulkan (glslangValidator -V at build time, see CMakeLists.txt): push constants + set 0 bindings 0..2
//   PM_GL3      OpenGL 3.x desktop GLSL (130 / 330): uniforms, texture(), an out variable
//   (neither)   legacy OpenGL 2.x GLSL 120: uniforms, texture2D(), gl_FragColor
//
// P[16] is FilmParams (core/src/Renderer.h) as 16 vec4s. P[15].yzw are renderer-only values:
//   apiFlags  bit 1 = the rotate-back pass (else the film pass), 2 = write linear light (the target view is sRGB and
//             encodes itself), 4 = the source texture is bottom-up (an OpenGL framebuffer copy), 8 = the output is
//             bottom-up (OpenGL's default framebuffer: gl_FragCoord.y runs from the bottom), 16 = the live
//             depth texture is bottom-up (an OpenGL depth copy)
//   depthTexW/H  size of depthTex (0 = no depth texture: the depth effects are off, WithoutDepth())
#ifdef PM_VULKAN
layout(push_constant) uniform PmFilm { vec4 P[16]; } pc;
#define P pc.P
layout(set = 0, binding = 0) uniform sampler2D srcTex;    // the game frame (or a recorded frame), display-encoded
layout(set = 0, binding = 1) uniform sampler2D depthTex;  // device depth, or recorded log distance (depthMode 1)
layout(set = 0, binding = 2) uniform sampler2D gradeLut;  // film recipe: strip LUT, lutN slices of lutN x lutN
layout(set = 0, binding = 3) uniform sampler2D nearTex;   // the blur's nearest depth (apiFlags 65536; depth_resolve_vk.frag)
layout(set = 0, binding = 4) uniform sampler2D halfTex;   // the half-resolution blur (apiFlags 262144): rgb premultiplied, a = how much
layout(location = 0) out vec4 pmOut;
#define TEX(s, uv) textureLod(s, uv, 0.0)
#define FRAG_OUT pmOut
#else
uniform vec4      P[16];
uniform sampler2D srcTex;
uniform sampler2D depthTex;
uniform sampler2D gradeLut;
#ifdef PM_GL3
out vec4 pmOut;
#define TEX(s, uv) texture(s, uv)
#define FRAG_OUT pmOut
#else
#define TEX(s, uv) texture2D(s, uv)
#define FRAG_OUT gl_FragColor
#endif
#endif

#define exposure       P[0].x
#define grain          P[0].y
#define grainPx        P[0].z
#define time           P[0].w
#define tint           P[1].xyz
#define dofOn          P[2].x
#define focusU         P[2].y
#define focusV         P[2].z
#define focusDistM     P[2].w
#define apertureMm     P[3].x
#define focalMm        P[3].y
#define sensorMm       P[3].z
#define maxRadiusPx    P[3].w
#define nearM          P[4].x
#define farM           P[4].y
#define reversed       P[4].z
#define depthView      P[4].w
#define taps           P[5].x
#define highlight      P[5].y
#define depthUsedW     P[5].z
#define depthUsedH     P[5].w
#define outW           P[6].x
#define outH           P[6].y
#define depthMode      P[6].z
#define tanHalfX       P[6].w
#define backdropOn     P[7].x
#define backdropOffset P[7].y
#define backdropSoft   P[7].z
#define backdropStyle  P[7].w
#define backdropColor  P[8].xyz
#define lightsOn       P[8].w
#define light0Pos      P[9].xyz
#define light0Power    P[9].w
#define light0Color    P[10].xyz
#define light0Radius   P[10].w
#define light1Pos      P[11].xyz
#define light1Power    P[11].w
#define light1Color    P[12].xyz
#define light1Radius   P[12].w
#define gradeOn        P[13].x
#define clarity        P[13].y
#define lutN           P[13].z
#define rotate         P[13].w
#define viewX          P[14].x
#define viewY          P[14].y
#define viewW          P[14].z
#define viewH          P[14].w
#define zoom           P[15].x
#define apiFlags       P[15].y
#define depthTexW      P[15].z
#define depthTexH      P[15].w

const vec3 kLuma = vec3(0.2126, 0.7152, 0.0722);
// the grade LUT's height: Vulkan's texture carries 4 extra rows and the masks' LUTs (the screen-light rig, kLutExtraRows); OpenGL's doesn't
#ifdef PM_VULKAN
#define LUT_H (lutN + 4.0 + 4.0 * lutN)  // + 4 x lutN rows: the Editor masks' own LUTs (kLutMaskRows)
#else
#define LUT_H lutN
#endif

bool Flag(float bit) { return mod(floor(apiFlags / bit), 2.0) >= 1.0; }

float MaskByte(float column)
{
	return floor(TEX(gradeLut, vec2((column + 0.5) / (lutN * lutN), 0.5 / LUT_H)).a * 255.0 + 0.5);
}
float MaskValue(float index) { return MaskByte(index * 2.0) + 256.0 * MaskByte(index * 2.0 + 1.0); }
float MaskMatrix(float index) { return (MaskValue(index + 7.0) - 32768.0) / 4096.0; }

vec2 FullFrameMaskUv(vec2 uv)
{
	if (MaskByte(32.0) > 0.5) {
		vec3 p = vec3(uv, 1.0);
		vec3 x = vec3(MaskMatrix(0.0), MaskMatrix(1.0), MaskMatrix(2.0));
		vec3 y = vec3(MaskMatrix(3.0), MaskMatrix(4.0), MaskMatrix(5.0));
		vec3 z = vec3(MaskMatrix(6.0), MaskMatrix(7.0), MaskMatrix(8.0));
		uv = vec2(dot(x, p), dot(y, p)) / max(dot(z, p), 0.0001);
	}
	return uv;
}

float SpatialGradeMask(vec2 uv)
{
	float kind = MaskByte(0.0);
	if (kind != 3.0 && kind != 4.0) return 1.0;
	uv = FullFrameMaskUv(uv);
	vec2 origin = vec2(MaskValue(1.0), MaskValue(2.0)) / 1000.0;
	vec2 edge = vec2(MaskValue(3.0), MaskValue(4.0)) / 1000.0 - origin;
	float feather = MaskValue(5.0) / 100.0;
	float weight;
	if (kind == 3.0) {
		float radius = length((uv - origin) / max(abs(edge), vec2(0.01)));
		weight = 1.0 - smoothstep(1.0 - max(feather, 0.001), 1.0, radius);
	} else {
		float along = clamp(dot(uv - origin, edge) / max(dot(edge, edge), 0.0001), 0.0, 1.0);
		weight = 1.0 - mix(along, smoothstep(0.0, 1.0, along), feather);
	}
	return MaskValue(6.0) > 0.5 ? 1.0 - weight : weight;
}

vec3 ToLinear(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }
vec3 ToSrgb(vec3 c)
{
	c = clamp(c, 0.0, 1.0);
	return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c));
}
#ifdef PM_VULKAN
float AddMaskF(int i)
{
	uvec4 b = uvec4(texelFetch(gradeLut, ivec2(i, int(lutN) + 2), 0) * 255.0 + 0.5);
	return uintBitsToFloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));
}
// ---- Editor masks (up to 4): kind 0 Radial, 1 Linear Gradient, 2 Subject (scene depth round the focus distance) ----
// Each mask carries the whole Editor edit (2026-11-26): its colour part (Basic, Tone Curve, Color Mixer, Color Grading, Camera
// Calibration, imported LUT) is baked on the CPU into its own 33^3 LUT in rows lutN + 4 + 33 m of gradeLut (Photomode.cpp,
// kLutMaskRows); Clarity, Film Grain and Opacity run here. Per mask (16 floats in row lutN + 2): 0 kind, 1 invert, 2..5 points,
// 6 feather, 7 clarity, 8 grain, 9 opacity, 10 has its own LUT, 14 enabled, 15 depth range.
bool AddMasksNeedDepth()
{
	int count = min(int(AddMaskF(0) + 0.5), 4);
	for (int m = 0; m < count; ++m)
		if (AddMaskF(1 + m * 16 + 14) > 0.5 && AddMaskF(1 + m * 16) > 1.5) return true;
	return false;
}
bool AddMasksNeedClarity()
{
	int count = min(int(AddMaskF(0) + 0.5), 4);
	for (int m = 0; m < count; ++m)
		if (AddMaskF(1 + m * 16 + 14) > 0.5 && abs(AddMaskF(1 + m * 16 + 7)) > 0.01) return true;
	return false;
}
vec3 MaskLut(vec3 s, int m)
{
	float n = lutN;
	vec3  x = clamp(s, 0.0, 1.0) * (n - 1.0);
	float b0 = floor(x.b), b1 = min(b0 + 1.0, n - 1.0), t = x.b - b0;
	float row = n + 4.0 + float(m) * n;
	vec2  uv0 = vec2((b0 * n + x.r + 0.5) / (n * n), (row + x.g + 0.5) / LUT_H);
	vec2  uv1 = vec2((b1 * n + x.r + 0.5) / (n * n), uv0.y);
	return mix(TEX(gradeLut, uv0).rgb, TEX(gradeLut, uv1).rgb, t);
}
// c = the full-frame edited colour (linear); z = this pixel's scene distance (m), s = the subject / focus distance (m), both < 0 when
// no depth is known; lcS = the neighbourhood's display colour for Clarity (as the full frame's); grainAdd collects the masks' grain
vec3 ApplyAdditiveMasks(vec3 c, vec2 uv, float z, float s, vec3 lcS, inout float grainAdd)
{
	int count = int(AddMaskF(0) + 0.5);
	if (count <= 0) return c;
	uv = FullFrameMaskUv(uv);
	if (count > 4) count = 4;
	for (int m = 0; m < count; ++m) {
		int base = 1 + m * 16;
		if (AddMaskF(base + 14) < 0.5) continue;
		float kind = AddMaskF(base + 0);
		float inv = AddMaskF(base + 1);
		vec2 origin = vec2(AddMaskF(base + 2), AddMaskF(base + 3));
		vec2 edgePt = vec2(AddMaskF(base + 4), AddMaskF(base + 5));
		float feather = clamp(AddMaskF(base + 6), 0.0, 1.0);
		float w = 0.0;
		if (kind > 1.5) {
			// Subject: full within +-range stops (log2 distance) of the focus distance, fading out over the feather
			// (the range and feather mapping are ESTIMATES, look choices)
			if (z <= 0.0 || s <= 0.0) continue;
			float range = max(AddMaskF(base + 15), 0.05);
			float d = abs(log2(max(z, 0.01) / max(s, 0.01)));
			w = 1.0 - smoothstep(range * (1.0 - 0.9 * feather), range + feather * 0.5, d);
		} else if (kind < 0.5) {
			vec2 rad = max(abs(edgePt - origin), vec2(0.01));
			float d = length((uv - origin) / rad);
			w = 1.0 - smoothstep(1.0 - max(feather, 0.001), 1.0, d);
		} else {
			vec2 edge = edgePt - origin;
			float along = clamp(dot(uv - origin, edge) / max(dot(edge, edge), 0.0001), 0.0, 1.0);
			w = 1.0 - mix(along, smoothstep(0.0, 1.0, along), feather);
		}
		if (inv > 0.5) w = 1.0 - w;
		w *= clamp(AddMaskF(base + 9), 0.0, 1.0);
		if (w <= 0.0001) continue;
		grainAdd += w * AddMaskF(base + 8);
		float mClar = AddMaskF(base + 7);
		bool  ownLut = AddMaskF(base + 10) > 0.5;
		if (!ownLut && abs(mClar) <= 0.01) continue;
		vec3 x = ToSrgb(c);
		if (abs(mClar) > 0.01) {
			float mid = clamp(1.0 - abs(dot(x, kLuma) - 0.5) * 1.8, 0.0, 1.0);
			x = clamp(x + (x - lcS) * (mClar * 0.085) * mid, 0.0, 1.0);
		}
		if (ownLut) x = MaskLut(x, m);
		c = mix(c, ToLinear(x), w);
	}
	return c;
}
#endif
float Hash(vec2 p)
{
	p = fract(p * vec2(443.897, 441.423));
	p += dot(p, p.yx + 19.19);
	return fract((p.x + p.y) * p.x);
}
#ifdef PM_VULKAN
float FxF(int i)
{
	uvec4 b = uvec4(texelFetch(gradeLut, ivec2(i, int(lutN) + 3), 0) * 255.0 + 0.5);
	return uintBitsToFloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));
}
// (an exact integer hash: the float Hash() gives a different value for the same grid point reached from two cells once
// the coordinates are large, because the driver may contract the arithmetic differently: the noise then breaks into shards)
float FxHashI(ivec2 v)
{
	uint x = uint(v.x) * 1664525u + uint(v.y) * 22695477u + 1013904223u;
	x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16;
	return float(x >> 8) * (1.0 / 16777216.0);
}
// (the integer hash here too: with the float one the explosion and smoke broke into square blocks and the lightning
// channel jumped sideways at every noise cell, which showed as wide arcs across the bolt)
float FxNoise(vec2 p)
{
	vec2 fl = floor(p), f = p - fl;
	ivec2 i = ivec2(fl);
	f = f * f * (3.0 - 2.0 * f);
	float a = FxHashI(i);
	float b = FxHashI(i + ivec2(1, 0));
	float c = FxHashI(i + ivec2(0, 1));
	float d = FxHashI(i + ivec2(1, 1));
	return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
// Film grain like Lightroom Classic's (the user 2026-11-29: "the super large grain doesnt look like real camera grain ... lets
// just get the grain to work the same way it does in LR classic"). Smooth value noise on the integer hash (the old grain was one
// flat random value per square cell: blocks at large sizes, and the float hash drew faint lines at low roughness). Two octaves
// at turned angles so no grid shows; Roughness = how uneven the grains are: low = even, fine, round; high = clumped, varied in
// size and contrast. ESTIMATE: the look is matched by eye to LR, not to its (unpublished) maths.
float GrainVN(vec2 p)
{
	vec2 fl = floor(p), f = p - fl;
	ivec2 i = ivec2(fl);
	f = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);  // (quintic: no creases along the cell edges)
	float a = FxHashI(i), b = FxHashI(i + ivec2(1, 0)), c = FxHashI(i + ivec2(0, 1)), d = FxHashI(i + ivec2(1, 1));
	return mix(mix(a, b, f.x), mix(c, d, f.x), f.y) - 0.5;
}
float FilmGrainNoise(vec2 pos, float gs, float rough)
{
	vec2  p  = pos / gs;
	vec2  p2 = mat2(0.80, -0.60, 0.60, 0.80) * p * 2.07 + vec2(31.7, 11.3);
	vec2  p3 = mat2(0.28, 0.96, -0.96, 0.28) * p * 0.43 + vec2(5.1, 71.9);
	float fine = mix(0.30, 0.75, rough);
	float n = (GrainVN(p) + GrainVN(p2) * fine) * (2.6 / (1.0 + fine * 0.6));  // (x2.6: value noise is fainter than a raw hash)
	float clump = 1.0 + GrainVN(p3) * 2.4 * rough;  // uneven: some patches heavier than others
	n *= max(clump, 0.0);
	return sign(n) * pow(abs(n), mix(1.0, 0.75, rough));  // rougher = harder-edged grains
}
// How much light is left under the weather (1 = none taken). Storm clouds take 3.6 stops at 100 %, the same share of
// stops at every step of the slider (it was 2.3 stops and most of it in the last third: the user, "still looks pretty
// bright"); rain by itself up to about half a stop. ESTIMATE, a look choice (nothing is read from the game's weather).
float FxStormDim(float amt)
{
	return exp2(-4.2 * clamp(amt, 0.0, 1.0));  // (4.2 stops at 100 %, was 3.6)
}
float FxWeatherDim()
{
	return FxStormDim(FxF(33)) * (1.0 - 0.30 * clamp(FxF(5), 0.0, 1.0));
}
float FxFbm(vec2 p)
{
	float v = 0.0, amp = 0.5;
	for (int i = 0; i < 4; ++i) {
		v += amp * FxNoise(p);
		p = p * 2.03 + vec2(17.3, 9.2);
		amp *= 0.5;
	}
	return v;
}
vec3 FxHueColor(float deg)
{
	float h = mod(max(deg, 0.0), 360.0) / 60.0;
	float x = 1.0 - abs(mod(h, 2.0) - 1.0);
	vec3 rgb = h < 1.0 ? vec3(1.0, x, 0.0) : h < 2.0 ? vec3(x, 1.0, 0.0) : h < 3.0 ? vec3(0.0, 1.0, x) :
		h < 4.0 ? vec3(0.0, x, 1.0) : h < 5.0 ? vec3(x, 0.0, 1.0) : vec3(1.0, 0.0, x);
	return mix(vec3(0.75), rgb, 0.55);
}
// Rain and snow as things in the world, not a picture over the screen: drops sit on upright cylinders round the camera
// (radius 1 m ... 28 m), so they stay put in the world when the camera turns, fall along the world's down direction
// (streaks lean towards a vanishing point when the camera looks up or down), get smaller and denser with distance and
// are hidden by anything in the depth buffer that is nearer. Pack: 18 clock (s, stands still while time is frozen),
// 19 rain streak length (m), 20-22 world down and 23-25 a world horizontal axis, both in view space (x right, y up,
// z forward), 26 snow, 27 wind (-1 .. 1).
vec3 LoadLinLod(vec2 px, vec2 size, float lod);
float SceneDepth(vec2 px, vec2 size);
void Depth4(vec2 px, vec2 size, out vec4 z, out vec4 wt);
float AtmosFogMask(float z, float fog);
float FogShare(float z, vec2 px, vec2 size);
vec3 AtmosFogColor();
vec3 FxPrecipitation(vec3 c, float z, vec2 px, vec2 size, float rain, float snow, float seed)
{
	vec3 down = vec3(FxF(20), FxF(21), FxF(22));
	vec3 north = vec3(FxF(23), FxF(24), FxF(25));
	if (dot(down, down) < 0.5 || dot(north, north) < 0.5) { down = vec3(0.0, -1.0, 0.0); north = vec3(1.0, 0.0, 0.0); }
	vec3 up = -down, east = cross(north, up);
	float clock = FxF(18), streakM = clamp(FxF(19), 0.03, 1.5), wind = clamp(FxF(27), -1.0, 1.0);
	vec2 uv = px / size;
	vec3 r = vec3((uv.x - 0.5) * 2.0 * tanHalfX, -(uv.y - 0.5) * 2.0 * tanHalfX * size.y / size.x, 1.0);
	vec3 w = vec3(dot(r, north), dot(r, east), dot(r, up));
	float horiz = max(length(w.xy), 1e-4);
	float steep = smoothstep(0.08, 0.30, horiz / length(w));  // (straight up or down the cylinders have no meaning)
	float phi = atan(w.y, w.x);
	float pxAngle = 2.0 * tanHalfX / size.x;  // (one pixel, in metres at 1 m)
	// what the scene looks like on average round here: drops and mist take their light from it
	// (blend toward the already-fogged pixel c by fogA so raw unfogged blue sky never leaks back over Atmos Fog)
	float fogA = FogShare(z, px, size);
	vec3 rawAmb = Flag(128.0) ? LoadLinLod(px, size, 4.0) * FxWeatherDim() : c;
	vec3 amb = mix(rawAmb, c, fogA);
	float ambL = dot(amb, kLuma);
	vec3 dropCol = mix(amb, vec3(ambL), 0.5) * 1.6 + vec3(0.020, 0.024, 0.030);

	float veil = 1.0;  // (how much of the scene still shows through the drops)
	vec3 lit = vec3(0.0);
	for (int k = 0; k < 10; ++k) {
		float d = 1.0 * pow(1.45, float(k));
		float depthAt = d / horiz;  // (view depth of this cylinder along this pixel's ray)
		if (z < depthAt) break;     // (the scene is nearer: this shell and all further ones are hidden)
		float h = d * w.z / horiz;  // (metres above the camera)
		float pxM = depthAt * pxAngle;
		float fk = float(k);
		if (rain > 0.001) {
			float cw = 0.028 * sqrt(d);
			float a = (phi * d + wind * 0.55 * h) / cw + seed * 3.7 + fk * 19.3;
			float col = floor(a), fx = fract(a) - 0.5;
			float r1 = Hash(vec2(col, fk * 17.0 + 1.3));
			float period = mix(1.5, 0.42, rain) * (0.6 + 0.8 * r1);
			float v = (h + clock * 9.0 + r1 * 41.0) / period;  // (9 m/s: a large raindrop's fall speed)
			float row = floor(v), fy = fract(v);
			float r2 = Hash(vec2(col * 1.37 + row * 7.31, fk * 5.0 + 3.1));
			if (r2 < 0.45 + 0.55 * rain) {
				float len = min(streakM / period, 0.92);
				float t = fy / len;
				float xo = (Hash(vec2(col + 11.7, row + fk)) - 0.5) * 0.7;
				float dx = abs(fx - xo) * cw;
				float hw = max(0.0016, 0.75 * pxM);  // (a drop is about 3 mm wide; never thinner than about a pixel and a half)
				float thin = clamp(0.0016 / hw, 0.0, 1.0);
				float shape = smoothstep(hw, hw * 0.25, dx) * smoothstep(0.0, 0.12, t) * smoothstep(1.0, 0.55, t) * step(t, 1.0);
				// (a drop smaller than a pixel keeps most of its strength: at a wide lens the old 0.30 floor left almost no rain.
				// the user 2026-11-27: "fully zoomed out i can barely see any of the rain or snow". 0.65: ESTIMATE, a look choice)
				float al = shape * mix(0.55, 1.0, r2) * (0.65 + 0.35 * thin) * 0.75 * steep;
				lit += veil * al * dropCol * (0.8 + 0.6 * Hash(vec2(row, col)));
				veil *= 1.0 - al;
			}
		}
		if (snow > 0.001) {
			float cw = 0.055 * sqrt(d);
			float sway = sin(h * 2.3 + fk * 1.7 + clock * 0.9) * 0.12;
			float a = (phi * d + wind * 1.6 * h + sway) / cw + seed * 5.1 + fk * 7.9;
			float col = floor(a), fx = fract(a) - 0.5;
			float r1 = Hash(vec2(col, fk * 13.0 + 8.7));
			float period = mix(0.9, 0.26, snow) * (0.7 + 0.6 * r1);
			float v = (h + clock * 1.1 + r1 * 23.0) / period;  // (about 1 m/s: a snowflake's fall speed)
			float row = floor(v), fy = fract(v) - 0.5;
			float r2 = Hash(vec2(col * 2.11 + row * 3.77, fk * 9.0 + 0.7));
			if (r2 < 0.40 + 0.60 * snow) {
				vec2 off = (vec2(Hash(vec2(col + 3.3, row + fk)), Hash(vec2(row + 5.9, col - fk))) - 0.5) * 0.6;
				vec2 dm = vec2((fx - off.x) * cw, (fy - off.y) * period);
				float rad = max(0.004 + 0.006 * r2, 0.9 * pxM);  // (flakes 8 - 20 mm across; never smaller than about two pixels)
				float thin = clamp((0.004 + 0.006 * r2) / rad, 0.0, 1.0);
				float al = smoothstep(rad, rad * 0.35, length(dm)) * (0.60 + 0.40 * thin * thin) * 0.85 * steep;  // (floor was 0.25: see the rain)
				vec3 flake = (vec3(ambL) * 1.2 + amb * 0.6) * 1.5 + vec3(0.05);
				lit += veil * al * flake;
				veil *= 1.0 - al;
			}
		}
	}
	// the air between: rain and snow far away merge into a veil that thickens with distance, and wet surfaces go
	// darker and richer in colour (water fills the surface's roughness)
	float dist = z * length(r);
	float both = clamp(rain + snow, 0.0, 1.0);
	if (rain > 0.001 && z < 5e4) {
		float wet = rain * 0.30 * (1.0 - smoothstep(60.0, 200.0, dist));
		float l = dot(c, kLuma);
		c = mix(c, mix(vec3(l), c, 1.25) * (0.80 + 0.20 * l / max(l + 0.25, 1e-3)), wet);
	}
	// splashes: where a drop lands on ground that faces up, a small ring spreads and fades. They sit on a 22 cm grid in the
	// world (pack 28-30: the camera's world position in metres, wrapped every 64 m), so they keep their spot when the camera
	// moves and stand still while time is frozen. Ring 1 -> 6 cm over 0.22 s: ESTIMATE, a look choice (no game data for it).
	if (rain > 0.001 && z < 45.0) {
		vec3 Pv = r * z;
		vec3 Px = vec3((uv.x + 2.0 / size.x - 0.5) * 2.0 * tanHalfX, r.y, 1.0) * SceneDepth(px + vec2(2.0, 0.0), size);
		vec3 Py = vec3(r.x, -(uv.y + 2.0 / size.y - 0.5) * 2.0 * tanHalfX * size.y / size.x, 1.0) * SceneDepth(px + vec2(0.0, 2.0), size);
		vec3 nrm = cross(Px - Pv, Py - Pv);
		float nl = length(nrm);
		float facesUp = nl > 1e-9 ? smoothstep(0.75, 0.92, abs(dot(nrm / nl, up))) : 0.0;
		if (facesUp > 0.0) {
			vec2 g = vec2(dot(Pv, north) + FxF(28), -dot(Pv, east) + FxF(29));
			g = g - 64.0 * floor(g / 64.0);
			const float cellM = 0.22;
			vec2 cell = floor(g / cellM), f = (fract(g / cellM) - 0.5) * cellM;
			float r1 = Hash(cell + vec2(seed * 1.3, 7.7)), r2 = Hash(cell + vec2(31.1, seed * 2.9));
			float cycle = mix(1.8, 0.40, rain) * (0.7 + 0.6 * r2);
			float age = fract(clock / cycle + r1) * cycle;
			if (age < 0.22) {
				float u = age / 0.22;
				vec2 ctr = (vec2(Hash(cell + 3.3), Hash(cell + 9.1)) - 0.5) * 0.4 * cellM;
				float dd = length(f - ctr);
				float pxM = z * length(r) * pxAngle;
				float th = max(0.007, 0.8 * pxM);
				float ring = smoothstep(th, th * 0.2, abs(dd - (0.010 + 0.050 * u))) * (1.0 - u);
				float crown = exp(-dd * dd / (0.012 * 0.012)) * (1.0 - u) * (1.0 - u);
				float al = (ring * 0.55 + crown * 0.7) * clamp(0.007 / th, 0.0, 1.0) * facesUp * smoothstep(45.0, 25.0, z);
				c += dropCol * al * 1.3;
			}
		}
	}
	float mist = 1.0 - exp(-min(dist, 400.0) * (0.010 * rain * rain + 0.016 * snow * snow + 0.002 * both));
	vec3 mistCol = mix(vec3(ambL), amb, 0.35) * 0.85 + vec3(0.004, 0.005, 0.006);  // (darker than what it hides: rain never lightens the sky)
	// Storm clouds and Atmos Fog stay: precipitation mist fills in only where neither already covers the distance.
	mist *= 1.0 - smoothstep(500.0, 700.0, z) * clamp(FxF(33), 0.0, 1.0) * 0.9;
	mist *= (1.0 - fogA);
	c = mix(c, mistCol, mist * 0.85);
	return c * veil + lit;
}
// Lightning: one bolt in the sky, on an upright cylinder 600 m round the camera (so it stays put in the world when the
// camera turns; anything nearer hides it), with its glow in the clouds and its cold flash on the whole scene. It stands
// where the camera looked when lightning was switched on (pack 32, world azimuth); how it bends and forks comes from the
// weather seed. It is a held moment (a photo of the strike), not a flicker.
// Sizes, colour and flash strength: ESTIMATE, a look choice (the game's own thunder was not measured).
float FxBoltSway(float y, float seed)
{
	return (FxFbm(vec2(y * 0.010, seed * 3.1)) - 0.5) * 190.0 + (FxFbm(vec2(y * 0.060, seed * 7.7)) - 0.5) * 34.0;
}
vec3 FxLightning(vec3 c, float z, vec2 px, vec2 size, float amt, float seed)
{
	vec3 down = vec3(FxF(20), FxF(21), FxF(22));
	vec3 north = vec3(FxF(23), FxF(24), FxF(25));
	if (dot(down, down) < 0.5 || dot(north, north) < 0.5) { down = vec3(0.0, -1.0, 0.0); north = vec3(1.0, 0.0, 0.0); }
	vec3 up = -down, east = cross(north, up);
	vec2 uv = px / size;
	vec3 r = vec3((uv.x - 0.5) * 2.0 * tanHalfX, -(uv.y - 0.5) * 2.0 * tanHalfX * size.y / size.x, 1.0);
	vec3 w = vec3(dot(r, north), dot(r, east), dot(r, up));
	float horiz = max(length(w.xy), 1e-4);
	float az = FxF(32);
	float dphi = atan(w.y, w.x) - az;
	dphi = atan(sin(dphi), cos(dphi));
	vec2 q = vec2(dphi, w.z / horiz) * 600.0;  // (metres across and up on the cylinder)
	float pxM = 600.0 / horiz * length(w) * 2.0 * tanHalfX / size.x;
	const float top = 520.0;
	// the flash shows in the dark and hardly at all in daylight, as it does outdoors (measured against the scene's local
	// average brightness; the 0.05 .. 0.35 range is an ESTIMATE)
	float night = smoothstep(0.35, 0.05, dot((Flag(128.0) ? LoadLinLod(px, size, 4.0) * FxWeatherDim() : c), kLuma));
	float flash = 1.0 + 1.1 * amt * (0.12 + 0.88 * night);
	c *= flash * mix(vec3(1.0), vec3(0.86, 0.93, 1.12), 0.6 * amt * (0.2 + 0.8 * night));
	if (z > 600.0 && abs(dphi) < 1.2 && w.z > 0.0) {
		float sway = FxBoltSway(q.y, seed);
		// the distance to the channel is measured across it, not along the horizon: measured sideways only, every stretch
		// where the channel runs sideways became a wide flat streak (the "slices" in the bolt)
		float lean = (FxBoltSway(q.y + 1.5, seed) - FxBoltSway(q.y - 1.5, seed)) / 3.0;
		float across = inversesqrt(1.0 + lean * lean);
		float dx = abs(q.x - sway) * across;
		float inY = smoothstep(top + 60.0, top - 40.0, q.y);
		float hw = max(1.1, 0.8 * pxM);
		float core = smoothstep(hw, hw * 0.3, dx) * clamp(1.1 / hw, 0.25, 1.0);
		float glow = exp(-dx / 7.0) * 0.30 + exp(-dx / 55.0) * 0.07;
		float bolt = (core + glow) * inY;
		// one fork: leaves the main channel part way up and runs down and away from it
		float hb = top * (0.45 + 0.30 * Hash(vec2(seed, 4.1)));
		float side = Hash(vec2(seed, 9.7)) < 0.5 ? -1.0 : 1.0;
		float below = hb - q.y;
		if (below > 0.0 && below < 230.0) {
			float swayB = FxBoltSway(hb, seed);
			float bx = swayB + side * below * 0.55 + (FxFbm(vec2(q.y * 0.05, seed * 11.3)) - 0.5) * 40.0 * smoothstep(0.0, 40.0, below);
			float bx2 = swayB + side * (below - 1.5) * 0.55 + (FxFbm(vec2((q.y + 1.5) * 0.05, seed * 11.3)) - 0.5) * 40.0 * smoothstep(0.0, 40.0, below - 1.5);
			float leanB = (bx2 - bx) / 1.5;
			float db = abs(q.x - bx) * inversesqrt(1.0 + leanB * leanB);
			float hwb = max(0.6, 0.8 * pxM);
			bolt += (smoothstep(hwb, hwb * 0.3, db) * clamp(0.6 / hwb, 0.2, 1.0) * 0.8 + exp(-db / 5.0) * 0.14) * smoothstep(230.0, 150.0, below) * smoothstep(0.0, 6.0, below);
		}
		float cloud = exp(-abs(dphi) * 2.2) * smoothstep(0.0, 0.5, w.z / horiz) * 0.22;  // (the clouds round the channel light up)
		c += vec3(0.72, 0.82, 1.0) * amt * (bolt * 7.0 + cloud);
	}
	return c;
}
float FxCloudNoise(vec2 p)
{
	vec2 fl = floor(p), f = p - fl;
	ivec2 i = ivec2(fl);
	f = f * f * (3.0 - 2.0 * f);
	return mix(mix(FxHashI(i), FxHashI(i + ivec2(1, 0)), f.x), mix(FxHashI(i + ivec2(0, 1)), FxHashI(i + ivec2(1, 1)), f.x), f.y);
}
float FxCloudFbm(vec2 p)
{
	float v = 0.0, amp = 0.5;
	for (int i = 0; i < 5; ++i) {
		v += amp * FxCloudNoise(p);
		p = mat2(1.616, 1.212, -1.212, 1.616) * p + vec2(17.3, 9.2);  // (turned 36.9 deg, x 2.02)
		amp *= 0.5;
	}
	return v;
}
// Storm clouds: the sky is covered by a layer of cloud (a flat sheet 1500 m up, seen in perspective, drifting slowly),
// and everything under it is dimmed, greyed and cooled, as under an overcast sky. Nothing is read from the game's own
// sky or weather: every number here (height, tones, how much the scene dims) is an ESTIMATE, a look choice.
float AtmosFogMask(float z, float fog);
// How much of the picture's light the fog keeps out: at 100 % fog nothing far shows through (the cap was 0.94 at every amount,
// so tree and house outlines stayed visible: the user 2026-11-28 "seems like 100% fog i shouldnt see the tree and house outlines").
float FogCap(float fog) { return mix(0.94, 1.0, smoothstep(0.85, 1.0, fog)); }
// The fog's share of a pixel, blended over the 4 depth texels round it (as ApplyAtmosFogAt does)
float FogShare(float z, vec2 px, vec2 size)
{
	if (depthTexW <= 0.0) return 0.0;
	float fog = FxF(4);
	if (FxF(0) < 0.5 || fog <= 0.001) return 0.0;
	float m = AtmosFogMask(z, fog);
	if (depthTexW > 0.0 && depthMode < 0.5) {
		vec4 z4, w4;
		Depth4(px, size, z4, w4);
		m = w4.x * AtmosFogMask(z4.x, fog) + w4.y * AtmosFogMask(z4.y, fog) + w4.z * AtmosFogMask(z4.z, fog) + w4.w * AtmosFogMask(z4.w, fog);
	}
	return clamp(m * fog, 0.0, FogCap(fog));
}
vec3 FxStormClouds(vec3 c, float z, vec2 px, vec2 size, float amt, float seed)
{
	// ApplyAtmosFogAt already mixed c = mix(scene, fogCol, fogA) with fogCol already storm-dimmed.
	// Recover the unfogged scene first so overcast dimming & storm clouds act purely on the scene
	// (no sunny blue sky leaking through storm clouds, and no double-darkening of the fog).
	float fogA = FogShare(z, px, size);
	vec3  fogCol = fogA > 0.001 ? AtmosFogColor() : vec3(0.0);
	vec3  scene = fogA > 0.001 ? (fogA >= 0.999 ? vec3(0.0) : max((c - fogA * fogCol) / (1.0 - fogA), vec3(0.0))) : c;
	vec3 down = vec3(FxF(20), FxF(21), FxF(22));
	vec3 north = vec3(FxF(23), FxF(24), FxF(25));
	if (dot(down, down) < 0.5 || dot(north, north) < 0.5) { down = vec3(0.0, -1.0, 0.0); north = vec3(1.0, 0.0, 0.0); }
	vec3 up = -down, east = cross(north, up);
	vec2 uv = px / size;
	vec3 r = normalize(vec3((uv.x - 0.5) * 2.0 * tanHalfX, -(uv.y - 0.5) * 2.0 * tanHalfX * size.y / size.x, 1.0));
	vec3 w = vec3(dot(r, north), dot(r, east), dot(r, up));
	// under the clouds: less light, less colour, cooler (direct sun gone; 1 = 4.2 stops down)
	if (Flag(128.0)) {
		float lLoc = dot(LoadLinLod(px, size, 4.0), kLuma) + 1e-4;
		float lWide = lLoc;
		for (int i = 0; i < 8; ++i) {
			float a = 0.785398 * float(i) + 0.39;
			for (int k = 1; k <= 2; ++k) {
				// Keep sample radius <= 5% of frame width (within the 10% tiled-shot overlap margin) so Storm Clouds never seams across tiles.
				vec2 sp = clamp(px + vec2(cos(a), sin(a)) * size.x * 0.025 * float(k), vec2(1.0), size - 1.0);
				lWide += clamp(dot(LoadLinLod(sp, size, 4.0), kLuma), 0.25 * lLoc, 4.0 * lLoc);
			}
		}
		lWide /= 17.0;
		float even = clamp(pow(lWide / lLoc, 0.85 * amt), 0.3, 1.0);
		scene *= even;
		float l0 = dot(scene, kLuma), knee = 1.15 * lLoc * even;
		if (l0 > knee) scene *= (knee + (l0 - knee) * mix(1.0, 0.25, amt)) / l0;
	}
	float l = dot(scene, kLuma);
	vec3 under = mix(scene, vec3(l) * vec3(0.90, 0.97, 1.08), 0.55 * amt) * FxStormDim(amt);
	// how much of this pixel is sky: from the 4 depth texels round it, blended.
	float sky = smoothstep(500.0, 700.0, z);
	if (depthTexW > 0.0 && depthMode < 0.5) {
		vec4 z4, w4;
		Depth4(px, size, z4, w4);
		sky = dot(w4, smoothstep(vec4(500.0), vec4(700.0), z4));
	}
	if (sky <= 0.0) return fogA > 0.001 ? mix(under, fogCol, fogA) : under;
	// the sheet of cloud: where this pixel's ray meets it (km), flattened towards the horizon
	float elev = max(w.z, 0.0);
	vec2 q = w.xy / (elev + 0.12) * 1.5 + vec2(seed * 3.7, -seed * 2.3) + vec2(0.012, 0.005) * FxF(18);
	q += 0.9 * vec2(FxCloudFbm(q * 0.6 + 3.1), FxCloudFbm(q * 0.6 - 5.2));
	float n = FxCloudFbm(q * 0.9) * 2.0 * 0.7 + FxCloudFbm(q * 3.3 + 7.3) * 2.0 * 0.3;
	n = clamp(n * 0.5, 0.0, 1.0);
	float cover = smoothstep(0.62 - 0.62 * amt, 0.80 - 0.50 * amt, n + 0.25 * (1.0 - smoothstep(0.0, 0.35, elev)));  // (closed at the horizon first)
	// its brightness follows the sky that was there (day: mid grey, night: nearly black); thick parts are darker
	float skyL = dot(Flag(128.0) ? LoadLinLod(px, size, 4.0) : scene, kLuma);
	float body = smoothstep(0.38, 0.62, n);
	vec3 cloud = vec3(0.80, 0.86, 0.96) * (0.020 + mix(0.55, 0.20, amt) * skyL) * mix(1.0, 0.42, body * (0.5 + 0.5 * amt));
	cloud = mix(cloud, vec3(dot(cloud, kLuma)) * vec3(0.92, 0.97, 1.06), 0.5);
	vec3 stormed = mix(under, mix(under, cloud, cover), sky);
	// Let storm clouds remain readable through partial fog while 100% fog still fully blankets the sky.
	float skyFogA = mix(fogA, fogA * mix(0.50, 1.0, smoothstep(0.75, 1.0, FxF(4))), sky * smoothstep(0.0, 0.3, amt));
	return fogA > 0.001 ? mix(stormed, fogCol, skyFogA) : stormed;
}
// Placed effects as separate objects (the user 2026-11-27: "effects should be treated the same as items/characters ... if i wanted a huge
// explosion and tiny sparks i cant do that"). Row 36 texel 128 = how many, then 10 floats each from 129: type, amount, view-space
// x y z (metres), radius (metres), seed, hue, 2 spare. Types: 0 smoke, 1 explosion, 2 sparks, 3 fire, 4 dust, 5 embers, 6 magic
// glow, 7 steam. Every shape and colour number is an ESTIMATE (a look choice: screen-space, no game effect data).
const int kFxObjBase = 128;
vec3 FxObject(vec3 c, float z, vec2 px, vec2 size, int k)
{
	int   b = kFxObjBase + 1 + 10 * k;
	float type = FxF(b), amt = clamp(FxF(b + 1), 0.0, 1.0);
	vec3  fp = vec3(FxF(b + 2), FxF(b + 3), FxF(b + 4));
	if (amt < 0.001 || fp.z < 0.15) return c;
	float rad = max(FxF(b + 5), 0.05), seed = FxF(b + 6), hue = FxF(b + 7), clock = FxF(18);
	vec2  uv = px / size;
	float asp = size.x / max(size.y, 1.0);
	vec2  p = vec2((uv.x - 0.5) * asp, uv.y - 0.5);
	float tanY = tanHalfX / max(asp, 0.1);
	vec2  ndc = vec2(fp.x / (fp.z * tanHalfX), fp.y / (fp.z * tanY));
	vec2  ctr = vec2(ndc.x * 0.5 * asp, -ndc.y * 0.5);
	// (the old single effect clamped its screen size to 0.25 .. 10: a tiny effect could not get smaller than about 5 % of the frame)
	float scale = clamp(0.45 / max(rad / max(fp.z * tanHalfX * 2.0, 0.05), 0.002), 0.02, 200.0);
	vec2  lp = (p - ctr) * scale;
	float r = length(lp);
	if (r > 1.3) return c;  // (outside every shape: cheap)
	vec3  tintCol = ToLinear(FxHueColor(hue));
	float zf = fp.z;
	// in front of what lies behind it, hidden by what stands before it: the depth test spans the effect's own size
	float dMask = smoothstep(zf - 0.6 * rad, zf + 0.3 * rad, z);
	vec2  up = vec2(0.0, -1.0);  // (screen y runs down)
	if (type < 0.5 || (type > 3.5 && type < 4.5) || type > 6.5) {  // smoke, dust, steam
		bool dust = type > 3.5 && type < 4.5, steam = type > 6.5;
		vec2 q = lp;
		if (steam) q.y += clock * 0.25;  // steam rises
		float n1 = FxFbm(q * 3.2 + vec2(seed * 1.7, -seed * 0.9));
		float n2 = FxFbm(q * 6.5 - vec2(seed * 0.8, seed * 1.3));
		float wisp = smoothstep(0.30 - 0.22 * amt, 0.82 - 0.30 * amt, n1 * 0.65 + n2 * 0.35);
		vec2  e = dust ? vec2(lp.x * 0.75, (lp.y - 0.18) * 1.6) : steam ? vec2(lp.x * (1.4 + lp.y), lp.y * 0.8) : lp;
		float env = smoothstep(0.68, 0.10, length(e));
		vec3  col = dust ? vec3(0.42, 0.33, 0.22) * 0.55 : steam ? vec3(0.85, 0.87, 0.90) * 0.75 : mix(vec3(0.18, 0.19, 0.21), tintCol * 0.45, 0.35);
		if (dust || steam) col = mix(col, col * tintCol * 1.6, 0.2);
		float a = clamp(wisp * env * dMask * amt * (steam ? 1.1 : 1.6), 0.0, steam ? 0.8 : 0.96);
		return mix(c, col, a);
	}
	if (type < 1.5) {  // explosion
		float dm = smoothstep(zf - 0.3 * rad, zf + 0.2 * rad, z);
		float turb = FxFbm(lp * 5.2 + vec2(seed * 2.3, seed * 1.1));
		float dr = r - (turb - 0.45) * 0.28;
		float core = exp(-dr * dr / 0.015);
		float fireball = smoothstep(0.51, 0.04, dr);
		float rim = smoothstep(0.68, 0.22, dr) * (1.0 - fireball * 0.75);
		c = mix(c, vec3(0.04, 0.035, 0.03), clamp(rim * dm * amt * 0.85, 0.0, 0.88));
		vec3 fire = mix(vec3(2.8, 0.45, 0.04), vec3(4.5, 2.6, 0.85), clamp(core * 1.4, 0.0, 1.0));
		c += fire * (fireball * 0.75 + core * 0.9) * dm * amt;
		return c + vec3(0.55, 0.16, 0.02) * exp(-r * 2.4) * amt * 0.35 * dm;
	}
	if (type < 2.5 || (type > 4.5 && type < 5.5)) {  // sparks (streaks) / embers (rising round dots)
		bool  embers = type > 4.5;
		float env = smoothstep(0.78, 0.12, r);
		vec3  acc = vec3(0.0);
		for (int layer = 0; layer < 2; ++layer) {
			float sc = (embers ? 14.0 : 28.0) * (layer == 0 ? 1.0 : 1.85);
			vec2  sp = lp * sc + vec2(seed * (3.1 + float(layer) * 2.7), seed * (1.9 - float(layer)));
			if (embers) sp.y += clock * (1.2 + float(layer) * 0.7);  // they drift up
			vec2  cell = floor(sp), local = fract(sp) - 0.5;
			float rnd = Hash(cell + float(layer) * 53.0);
			if (rnd > 1.0 - amt * (embers ? 0.32 : 0.24)) {
				vec2  d = local - vec2(Hash(cell + 11.7) - 0.5, Hash(cell + 29.3) - 0.5) * 0.44;
				float glow;
				if (embers) glow = exp(-dot(d, d) * 260.0) * (0.6 + 0.4 * sin(clock * 9.0 + rnd * 40.0));
				else {
					float ang = (Hash(cell + 41.3) - 0.5) * 0.45 + 0.35, ca = cos(ang), sa = sin(ang);
					vec2  rd = vec2(d.x * ca + d.y * sa, -d.x * sa + d.y * ca);
					float st = length(vec2(rd.x * 2.6, rd.y * 0.72));
					glow = exp(-st * st * (layer == 0 ? 75.0 : 120.0)) * smoothstep(0.5, 0.32, max(abs(local.x), abs(local.y)));
				}
				acc += mix(vec3(3.6, 0.85, 0.10), vec3(4.5, 2.4, 0.65), fract(rnd * 17.3)) * glow;
			}
		}
		float dm = smoothstep(zf - 0.45 * rad, zf + 0.2 * rad, z);
		return c + acc * amt * dm * env;
	}
	if (type < 3.5) {  // fire: flames that narrow as they rise, flickering with the effects clock
		float h = clamp(0.42 - lp.y, 0.0, 1.0) / 0.95;  // 0 at the base, 1 at the tips
		float width = mix(0.36, 0.02, pow(h, 0.8));
		float n = FxFbm(vec2(lp.x * 4.5 + seed, lp.y * 3.0 + clock * 2.2 + seed * 0.7));
		float n2 = FxFbm(vec2(lp.x * 9.0 - seed, lp.y * 6.5 + clock * 3.4));
		float edge = abs(lp.x + (n - 0.5) * 0.22 * h) - width * (0.75 + 0.5 * n2);
		float flame = smoothstep(0.04, -0.05, edge) * smoothstep(-0.05, 0.08, h) * smoothstep(1.05, 0.55, h + (n2 - 0.5) * 0.3);
		float hot = smoothstep(0.75, 0.0, h) * smoothstep(0.02, -0.14, edge);
		vec3  col = mix(vec3(2.6, 0.38, 0.03), vec3(4.2, 2.3, 0.55), hot);
		col = mix(col, col * tintCol * 2.0, 0.15);
		float dm = smoothstep(zf - 0.35 * rad, zf + 0.25 * rad, z);
		c += col * flame * amt * dm;
		return c + vec3(0.45, 0.12, 0.02) * exp(-length(lp - vec2(0.0, 0.25)) * 3.0) * amt * 0.3 * dm;  // the glow it throws round itself
	}
	// magic glow: a soft orb in the chosen colour with twinkles round it
	float dm = smoothstep(zf - 0.4 * rad, zf + 0.25 * rad, z);
	vec3  col = tintCol * 3.0;
	float orb = exp(-r * r * 9.0) * 0.9 + exp(-r * 3.2) * 0.25;
	vec2  sp = lp * 18.0 + seed * 2.1;
	vec2  cell = floor(sp), local = fract(sp) - 0.5;
	float rnd = Hash(cell + 7.1);
	float tw = rnd > 0.86 ? exp(-dot(local, local) * 180.0) * (0.5 + 0.5 * sin(clock * 6.0 + rnd * 50.0)) * smoothstep(0.75, 0.2, r) : 0.0;
	return c + (col * orb + mix(col, vec3(4.0), 0.5) * tw) * amt * dm;
}

vec3 ApplySceneEffects(vec3 c, float z, vec2 px, vec2 size)
{
	if (FxF(0) < 0.5) return c;
	for (int k = 0; k < 12; ++k) {
		if (float(k) >= FxF(kFxObjBase)) break;
		c = FxObject(c, z, px, size, k);
	}
	float smoke = FxF(1);
	float explosion = FxF(2);
	float sparks = FxF(3);
	float rain = FxF(5);
	float fxDepth = max(FxF(6), 0.3);
	float seed = FxF(7);
	float hue = FxF(8);
	vec2 uv = px / size;
	float asp = size.x / max(size.y, 1.0);
	vec2 p = vec2((uv.x - 0.5) * asp, uv.y - 0.5);
	vec3 tintCol = ToLinear(FxHueColor(hue));

	// Placeable 3D world-space FX position (smoke, explosion, sparks) when FxF(11) > 0.5
	bool placed3d = FxF(11) > 0.5 && FxF(14) > 0.15;
	vec2 fxCenter = vec2(0.0, 0.04);
	float fxScale = 1.0;
	float fxZ3d = fxDepth;
	if (placed3d) {
		vec3 fp = vec3(FxF(12), FxF(13), FxF(14));
		float fxRad = max(FxF(15), 0.4);
		float tanY = tanHalfX / max(asp, 0.1);
		vec2 ndc = vec2(fp.x / (fp.z * tanHalfX), fp.y / (fp.z * tanY));
		fxCenter = vec2(ndc.x * 0.5 * asp, -ndc.y * 0.5);
		fxScale = clamp(0.45 / max(fxRad / max(fp.z * tanHalfX * 2.0, 0.05), 0.06), 0.25, 10.0);
		fxZ3d = fp.z;
	}
	vec2 lp = (p - fxCenter) * fxScale;

	if (smoke > 0.001) {
		float dMask = placed3d ? smoothstep(fxZ3d - 1.2, fxZ3d + 0.6, z) : smoothstep(fxDepth * 0.25, fxDepth * 1.4, z);
		float env = placed3d ? smoothstep(0.68, 0.10, length(lp)) : 1.0;
		float n1 = FxFbm(lp * 3.2 + vec2(seed * 1.7, -seed * 0.9));
		float n2 = FxFbm(lp * 6.5 - vec2(seed * 0.8, seed * 1.3));
		float wisp = smoothstep(0.30 - 0.22 * smoke, 0.82 - 0.30 * smoke, n1 * 0.65 + n2 * 0.35);  // (more of the noise becomes smoke as it is turned up)
		float groundBias = placed3d ? 1.0 : smoothstep(-0.35, 0.55, p.y);
		float sAlpha = clamp(wisp * (0.45 + 0.55 * groundBias) * dMask * env * smoke * 1.6, 0.0, 0.96);
		vec3 smokeCol = mix(vec3(0.18, 0.19, 0.21), tintCol * 0.45, 0.35);
		c = mix(c, smokeCol, sAlpha);
	}
	if (explosion > 0.001) {
		float dMask = placed3d ? smoothstep(fxZ3d - 0.6, fxZ3d + 0.35, z) : smoothstep(fxDepth * 0.75, fxDepth * 1.15, z);
		float r = length(lp);
		float turb = FxFbm(lp * 5.2 + vec2(seed * 2.3, seed * 1.1));
		float distortedR = r - (turb - 0.45) * 0.28 * explosion;
		float core = exp(-distortedR * distortedR / max(0.015 * explosion, 0.003));
		float fireball = smoothstep(0.46 * explosion + 0.05, 0.04, distortedR);
		float smokeRim = smoothstep(0.58 * explosion + 0.10, 0.22 * explosion, distortedR) * (1.0 - fireball * 0.75);
		c = mix(c, vec3(0.04, 0.035, 0.03), clamp(smokeRim * dMask * explosion * 0.85, 0.0, 0.88));
		vec3 fireCol = mix(vec3(2.8, 0.45, 0.04), vec3(4.5, 2.6, 0.85), clamp(core * 1.4, 0.0, 1.0));
		c += fireCol * (fireball * 0.75 + core * 0.9) * dMask * explosion;
		c += vec3(0.55, 0.16, 0.02) * exp(-r * 2.4) * explosion * 0.35 * dMask;
	}
	if (sparks > 0.001) {
		float sparkDepth = placed3d ? smoothstep(fxZ3d - 0.9, fxZ3d + 0.4, z) : 1.0;
		float sparkEnv = placed3d ? smoothstep(0.78, 0.12, length(lp)) : 1.0;
		vec3 sparkAcc = vec3(0.0);
		for (int layer = 0; layer < 2; ++layer) {
			float scale = layer == 0 ? 28.0 : 52.0;
			vec2 sp = lp * scale + vec2(seed * (3.1 + float(layer) * 2.7), seed * (1.9 - float(layer)));
			vec2 cell = floor(sp);
			vec2 local = fract(sp) - 0.5;
			float rnd = Hash(cell + float(layer) * 53.0);
			if (rnd > 1.0 - sparks * 0.24) {
				vec2 jitter = vec2(Hash(cell + 11.7) - 0.5, Hash(cell + 29.3) - 0.5) * 0.44;
				vec2 d = local - jitter;
				float ang = (Hash(cell + 41.3) - 0.5) * 0.45 + 0.35;
				float ca = cos(ang), sa = sin(ang);
				vec2 rd = vec2(d.x * ca + d.y * sa, -d.x * sa + d.y * ca);
				float streak = length(vec2(rd.x * 2.6, rd.y * 0.72));
				float cellFade = smoothstep(0.5, 0.32, max(abs(local.x), abs(local.y)));
				float glow = exp(-streak * streak * (layer == 0 ? 75.0 : 120.0)) * cellFade;
				sparkAcc += mix(vec3(3.6, 0.85, 0.10), vec3(4.5, 2.4, 0.65), fract(rnd * 17.3)) * glow;
			}
		}
		c += sparkAcc * sparks * sparkDepth * sparkEnv;
	}
	float snow = FxF(26);
	float lightning = FxF(31);
	float clouds = FxF(33);
	if (clouds > 0.001) c = FxStormClouds(c, z, px, size, clouds, seed);  // (under the bolt and the rain)
	if (lightning > 0.001) c = FxLightning(c, z, px, size, lightning, seed);  // (first: rain falls in front of the bolt)
	if (rain > 0.001) c *= 1.0 - 0.30 * clamp(rain, 0.0, 1.0);
	if (rain > 0.001 || snow > 0.001) c = FxPrecipitation(c, z, px, size, rain, snow, seed);
	return c;
}
#endif
// a top-left texture coordinate (D3D convention) -> this texture's
vec2 SrcUv(vec2 uv) { return Flag(4.0) ? vec2(uv.x, 1.0 - uv.y) : uv; }
vec4 Src(vec2 uv) { return TEX(srcTex, SrcUv(uv)); }

// Scene distance in metres at an output pixel (the depth texture may be smaller: DLSS/FSR render scale).
float SceneDepth(vec2 px, vec2 size)
{
	vec2  dsz = vec2(depthTexW, depthTexH);
	vec2  used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : dsz;  // Unreal pads its textures
	// live depth drawn into part of the screen (an emulator's picture): view* is where it lies (film pass only)
	if (viewW > 0.0 && rotate == 0.0 && depthMode < 0.5) {
		px -= vec2(viewX, viewY);
		size = vec2(viewW, viewH);
		if (px.x < 0.0 || px.y < 0.0 || px.x >= size.x || px.y >= size.y) return 1e5;
	}
	vec2  p = clamp(floor(px * used / size), vec2(0.0), used - 1.0);
	vec2  duv = (p + 0.5) / dsz;
	if (Flag(16.0) && depthMode < 0.5) duv.y = 1.0 - duv.y;  // an OpenGL depth copy runs bottom-up
	float d = TEX(depthTex, duv).r;
	if (depthMode > 0.5) return 0.01 * exp2(d * 23.2534966642);                      // recorded: log2 distance, 1 cm .. 100 km
	if (reversed > 0.5) return d <= 1e-7 ? 1e5 : nearM / d;                         // reversed / infinite far
	return d >= 0.9999999 ? 1e5 : nearM * farM / (farM - d * (farM - nearM));       // standard
}
// Thin-lens circle of confusion, as a signed radius in pixels (negative = in front of the focus plane).
float CocPx(float z, float s, float width)
{
	float f = focalMm * 0.001, A = apertureMm * 0.001;
	s = max(s, f * 1.05);
	float c = A * f * (z - s) / (z * (s - f));
	return clamp(c / (sensorMm * 0.001) * width * 0.5, -maxRadiusPx, maxRadiusPx);
}
float FocusDistance(vec2 size)
{
	if (focusDistM > 0.0) return focusDistM;
	if (focusDistM == 0.0) return 1e5;
	vec2  c = vec2(focusU, focusV) * size;  // autofocus: nearest of a small cross
	float r = size.x * 0.004;
	return min(SceneDepth(c, size), min(min(SceneDepth(c + vec2(r, 0.0), size), SceneDepth(c - vec2(r, 0.0), size)),
	                                    min(SceneDepth(c + vec2(0.0, r), size), SceneDepth(c - vec2(0.0, r), size))));
}
// The subject's distance for the backdrop and the screen lights: the median of a 3 x 3 grid round the focus point in autofocus (see the HLSL)
float SubjectDistance(vec2 size)
{
	if (focusDistM >= 0.0) return FocusDistance(size);
	vec2  c = vec2(focusU, focusV) * size;
	float r = size.x * 0.012;
	float v[9];
	for (int i = 0; i < 9; ++i) v[i] = SceneDepth(c + vec2(float(i - (i / 3) * 3) - 1.0, float(i / 3) - 1.0) * r, size);
	for (int a = 0; a < 5; ++a)
		for (int b = 0; b < 8 - a; ++b) { float lo = min(v[b], v[b + 1]), hi = max(v[b], v[b + 1]); v[b] = lo; v[b + 1] = hi; }
	return v[4];
}
// bilinear, so blur radii under a pixel still soften; px is in output pixels and the source may be another size
#ifdef PM_VULKAN
// (128: the source has mip levels; a blur tap reads the level whose texels are about half the tap spacing)
vec3 LoadLinLod(vec2 px, vec2 size, float lod)
{
	vec3 v = textureLod(srcTex, SrcUv(px / size), lod).rgb;
	return Flag(64.0) || Flag(32768.0) ? v : ToLinear(v);
}
#endif
vec3 LoadLin(vec2 px, vec2 size) { return Flag(64.0) || Flag(32768.0) ? Src(px / size).rgb : ToLinear(Src(px / size).rgb); }  // (64: an accumulated, linear source)

// ---- studio ----
#ifdef PM_VULKAN
float WallF(int i)
{
	uvec4 b = uvec4(texelFetch(gradeLut, ivec2(i, int(lutN) + 1), 0) * 255.0 + 0.5);
	return uintBitsToFloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));
}
vec3 WallF3(int i) { return vec3(WallF(i), WallF(i + 1), WallF(i + 2)); }
#endif
vec3 BackdropColorUv(vec2 uv)
{
	vec3 b = backdropColor;
	if (backdropStyle > 0.5) {
		vec2 d = (uv - vec2(0.5, 0.62)) * vec2(1.0, 1.35);
		b *= mix(1.25, 0.45, clamp(length(d) * 1.4, 0.0, 1.0));
	}
	return b;
}
vec3 BackdropColor(vec2 px, vec2 size) { return BackdropColorUv(px / size); }
float BackdropMatte(float z, float s)
{
	float cut = s + backdropOffset;
	return smoothstep(cut - backdropSoft, cut + backdropSoft, z);
}
float BackdropWallMatte(vec2 px, vec2 size, float z, float s, out vec2 wallUv)
{
	wallUv = px / size;
#ifdef PM_VULKAN
	if (WallF(0) > 0.5) {
		vec3 center = WallF3(1);
		vec3 right = WallF3(4);
		vec3 up = WallF3(7);
		vec3 normal = WallF3(10);
		float halfW = max(WallF(13), 0.1);
		float halfH = max(WallF(14), 0.1);
		vec2 ndc = vec2(px.x / size.x * 2.0 - 1.0, 1.0 - px.y / size.y * 2.0);
		vec3 dir = vec3(ndc.x * tanHalfX, ndc.y * tanHalfX * size.y / size.x, 1.0);
		float denom = dot(dir, normal);
		if (abs(denom) < 1e-5) return 0.0;
		float t = dot(center, normal) / denom;
		if (t <= 0.05) return 0.0;
		vec3 hit = dir * t;
		vec3 rel = hit - center;
		float u = dot(rel, right);
		float v = dot(rel, up);
		if (abs(u) > halfW || abs(v) > halfH) return 0.0;
		wallUv = vec2(u / halfW * 0.5 + 0.5, 0.5 - v / halfH * 0.5);
		return smoothstep(t - backdropSoft, t + backdropSoft, z);
	}
#endif
	return BackdropMatte(z, s);
}
float AtmosFogMask(float z, float fog)
{
	float fxDepth = max(FxF(6), 0.3);
	return 1.0 - exp(-max(z - fxDepth * 0.4, 0.0) * (0.04 + fog * 0.22));
}
vec3 AtmosFogColor()
{
#ifdef PM_VULKAN
	float hue = FxF(8);
	float fogSat = clamp(FxF(16), 0.0, 1.0);
	float fogBright = max(FxF(17), 0.02);
	float h = mod(max(hue, 0.0), 360.0) / 60.0;
	float x = 1.0 - abs(mod(h, 2.0) - 1.0);
	vec3 pureHue = h < 1.0 ? vec3(1.0, x, 0.0) : h < 2.0 ? vec3(x, 1.0, 0.0) : h < 3.0 ? vec3(0.0, 1.0, x) :
		h < 4.0 ? vec3(0.0, x, 1.0) : h < 5.0 ? vec3(x, 0.0, 1.0) : vec3(1.0, 0.0, x);
	return ToLinear(mix(vec3(1.0), pureHue, fogSat) * fogBright) * FxWeatherDim();  // (fog under a storm is as dark as the storm)
#else
	return vec3(0.0);
#endif
}
// px >= 0: the fog amount is blended over the 4 depth texels round the pixel (outlines against far fog / sky stay smooth and
// steady: see FxStormClouds); px < 0: this one depth (the blur's taps, which the blur smooths anyway)
vec3 ApplyAtmosFogAt(vec3 c, float z, vec2 px, vec2 size)
{
#ifdef PM_VULKAN
	if (Flag(64.0) || Flag(32768.0) || gradeOn < 0.5 || FxF(0) < 0.5) return c;  // (32768: the lit source has its fog already)
	float fog = FxF(4);
	if (fog <= 0.001) return c;
	float fMask = AtmosFogMask(z, fog);
	if (px.x >= 0.0 && depthTexW > 0.0 && depthMode < 0.5) {
		vec4 z4, w4;
		Depth4(px, size, z4, w4);
		fMask = w4.x * AtmosFogMask(z4.x, fog) + w4.y * AtmosFogMask(z4.y, fog) + w4.z * AtmosFogMask(z4.z, fog) + w4.w * AtmosFogMask(z4.w, fog);
	}
	vec3 fogCol = AtmosFogColor();
	return mix(c, fogCol, clamp(fMask * fog, 0.0, FogCap(fog)));
#else
	return c;
#endif
}
vec3 ApplyAtmosFog(vec3 c, float z) { return ApplyAtmosFogAt(c, z, vec2(-1.0), vec2(1.0)); }
vec3 Backdrop(vec3 c, float z, float s, vec2 px, vec2 size)
{
	if (Flag(32768.0)) return c;  // (a lit source has its backdrop and fog already)
	if (backdropOn >= 0.5) {
		vec2 wuv;
		float m = BackdropWallMatte(px, size, z, s, wuv);
		c = mix(c, BackdropColorUv(wuv), m);
	}
	return ApplyAtmosFog(c, z);
}
// The backdrop's coverage at an output pixel, blended over the 4 depth texels round it (2026-11-28). One depth read per tap
// followed the coarse depth grid (1280x720 under 1920x1080: steps every 1.5 px), so the outline against the backdrop was
// stair-stepped and flickered as the game's upscaler jittered the depth (the user: "very jagged edges, both frozen and not").
float BackdropMatteSmooth(vec2 px, vec2 size, float s)
{
	vec2 dummyUv;
	if (depthTexW <= 0.0 || depthMode > 0.5) return BackdropWallMatte(px, size, SceneDepth(px, size), s, dummyUv);
	vec4 z4, w4;
	Depth4(px, size, z4, w4);
	return w4.x * BackdropWallMatte(px, size, z4.x, s, dummyUv) + w4.y * BackdropWallMatte(px, size, z4.y, s, dummyUv) +
	       w4.z * BackdropWallMatte(px, size, z4.z, s, dummyUv) + w4.w * BackdropWallMatte(px, size, z4.w, s, dummyUv);
}
// The pixel itself: the matte is averaged over a ring of depth taps (depth-aware feathering): see the HLSL.
vec3 BackdropFeathered(vec3 c, float z, float s, vec2 px, vec2 size)
{
	if (backdropOn >= 0.5) {
		float rad = (1.0 + backdropSoft * 6.0) * size.y / 1080.0;
		// (the depth image is often coarser than the picture, e.g. 854x480 under 1920x1080: the ring must reach past one
		// depth texel or the subject's outline in depth and in colour differ by a band. the user 2026-11-27: "an outer edge around link")
		if (depthTexW > 0.0) rad = max(rad, 1.5 * size.x / depthTexW);
		vec2 wuv;
		BackdropWallMatte(px, size, z, s, wuv);  // (the wall's uv here)
		float t = BackdropMatteSmooth(px, size, s);
		vec3  inside = vec3(0.0), behind = vec3(0.0);
		float insideW = 0.0, behindW = 0.0;
		for (int i = 0; i < 8; ++i) {
			float a = float(i) * 0.7853982, r = mod(float(i), 2.0) >= 1.0 ? rad : rad * 0.5;
			vec2 off = vec2(cos(a), sin(a)) * r;
			vec2 dummyUv;
			float m = BackdropMatteSmooth(px + off, size, s);
			t += m;
			// the subject's own colour: read further in, where the depth says it is clearly the subject (the colour was read
			// half a ring further out than its depth was checked, so it often still held the old background: a light rim
			// stayed round hair and ears on a dark backdrop. the user 2026-11-27: "still getting the outline with the backdrop")
			vec2 inOff = off * 2.0;
			float mIn = BackdropWallMatte(px + inOff, size, SceneDepth(px + inOff, size), s, dummyUv);
			float w = (1.0 - smoothstep(0.02, 0.2, mIn)) * (1.0 - smoothstep(0.02, 0.2, m));  // taps that are clearly the subject
			vec3 tapC = LoadLin(px + inOff, size);
			inside += tapC * w, insideW += w;
			// what stood behind the subject in the game (sky, a wall): taps that are clearly backdrop, both near and further out
			float wb = smoothstep(0.8, 0.98, mIn) * smoothstep(0.8, 0.98, m);
			behind += tapC * wb, behindW += wb;
		}
		// The averaged matte is steepened so the backdrop reaches a little into the subject's outline: the outermost
		// pixels of hair are blended with what was behind them in the game (bright sky showed as a grainy fringe on a
		// dark backdrop), and single hair-depth pixels standing alone in the backdrop go. 0.12 .. 0.62: ESTIMATE, a look choice.
		float edge = smoothstep(0.08, 0.55, t / 9.0);  // (was 0.12 .. 0.62: the outermost rim pixel stayed)
		// On the outline the game's own pixels mix in what stood behind the subject (sky, a wall): there the subject's colour is
		// taken from just inside its outline instead, so no rim of the old background shows against the backdrop.
		float cover = 1.0 - edge;
		// Colour matting on the outline (2026-12-06, the user: "black backdrop, pixelated white outline of our character"): the coarse,
		// jittering depth counts single pixels of the old sky beside hair as subject, so they showed as light specks on a dark
		// backdrop. Where both the subject's colour (inside) and the old background's (behind) are known, each outline pixel's
		// coverage is also limited by how much it looks like the subject rather than the old background (alpha along B -> F).
		if (t > 0.05 && t < 8.95 && insideW > 0.5 && behindW > 0.5) {
			vec3 F = inside / insideW, B = behind / behindW, d = F - B;
			float dd = dot(d, d);
			if (dd > 0.0015) cover = min(cover, smoothstep(0.15, 0.75, clamp(dot(c - B, d) / dd, 0.0, 1.0)));
		}
		if (t > 0.05 && insideW > 0.5) c = mix(c, inside / insideW, smoothstep(0.0, 0.35, t / 9.0));
		c = mix(BackdropColorUv(wuv), c, cover);
	}
	return ApplyAtmosFogAt(c, z, px, size);
}vec3 ViewPos(vec2 px, float z, vec2 size)
{
	vec2 ndc = vec2(px.x / size.x * 2.0 - 1.0, 1.0 - px.y / size.y * 2.0);
	return vec3(ndc.x * tanHalfX * z, ndc.y * tanHalfX * size.y / size.x * z, z);
}
vec3 OneLight(vec3 c, vec3 Pp, vec3 N, vec3 pos, float power, vec3 col, float radius)
{
	if (power <= 0.0) return vec3(0.0);
	vec3  L = pos - Pp;
	float d2 = dot(L, L);
	float atten = power / (1.0 + d2 / (radius * radius));
	float diff = clamp(dot(N, L * inversesqrt(max(d2, 1e-6))), 0.0, 1.0);
	return col * diff * atten * (c * 0.85 + 0.03);
}
#ifdef PM_VULKAN
// ---- screen-space lights (up to 6): the rig is in the extra rows of the grade LUT (logic/ScreenLights.h), read exactly ----
float LightF(int i)
{
	uvec4 b = uvec4(texelFetch(gradeLut, ivec2(i, int(lutN)), 0) * 255.0 + 0.5);
	return uintBitsToFloat(b.x | (b.y << 8) | (b.z << 16) | (b.w << 24));
}
vec3 LightF3(int i) { return vec3(LightF(i), LightF(i + 1), LightF(i + 2)); }
// lab switches for measuring what each part of the world lights costs (`wlight quality 13..16`; 2 is the normal look)
bool LightLab(float v) { return abs(LightF(7) - v) < 0.25; }
float ContactShadow(vec3 Pp, vec3 Ld, vec2 px, vec2 size)
{
	float asp = size.y / size.x, jit = Hash(px), sh = 0.0;
	for (int k = 0; k < 8; ++k) {
		float t = (float(k) + jit) / 8.0 * 0.16 + 0.02;
		vec3  Q = Pp + Ld * t;
		if (Q.z < 0.05) break;
		vec2  q = vec2(Q.x / (Q.z * tanHalfX) * 0.5 + 0.5, 0.5 - Q.y / (Q.z * tanHalfX * asp) * 0.5) * size;
		float dz = Q.z - SceneDepth(q, size);
		if (dz > 0.015 && dz < 0.12) sh = max(sh, 1.0 - t * 4.0);
	}
	return sh;
}
vec3 AutoSubject(float s, vec2 size)
{
	float z[15]; vec2 q[15];
	for (int i = 0; i < 15; ++i) {
		q[i] = vec2(0.38 + 0.06 * float(i - (i / 5) * 5), 0.36 + 0.12 * float(i / 5));
		z[i] = SceneDepth(q[i] * size, size);
	}
	float best = 1e9; int bi = -1;
	for (int a = 0; a < 15; ++a) {
		if (z[a] < 1.0 || z[a] > 2000.0) continue;
		int support = 0;
		for (int b = 0; b < 15; ++b) support += (b != a && abs(z[b] - z[a]) < 0.12 * z[a]) ? 1 : 0;
		float score = z[a] * (1.0 + 2.0 * length(q[a] - 0.5));
		if (support >= 2 && score < best) { best = score; bi = a; }
	}
	if (bi < 0) return ViewPos(vec2(focusU, focusV) * size, s, size);
	return ViewPos(q[bi] * size, z[bi], size);
}
// The surface direction for the world-placed lights, smoothed. The plain estimate takes one depth texel each side: the depth image
// is coarser than the picture and holds the game's flat triangles (the game shades with smooth normals and normal maps), so every
// texel / triangle got its own direction and the light came out as hard orange facets (the user, 2026-11-22). Here 12 estimates on
// three rings about 2.5 cm across in the world are averaged, each weighted down where it crosses a depth edge.
// Round 2: bilinear depth between the 4 nearest depth texels, so a curved surface gives a curved surface instead of flat steps one
// texel wide (the normals came out faceted at depth-texel size: the "painted-on", stepped shading in the user's screenshots). Across a
// real edge (the 4 texels more than 5 % + 2 cm apart, ESTIMATE) it keeps the nearest texel, so outlines do not blur together.
// device depth -> metres, as SceneDepth (live depth)
float DeviceDepthM(float d)
{
	if (reversed > 0.5) return d <= 1e-7 ? 1e5 : nearM / d;
	return d >= 0.9999999 ? 1e5 : nearM * farM / (farM - d * (farM - nearM));
}
float SceneDepthLerp(vec2 px, vec2 size)
{
	if (LightF(7) < 1.5) return SceneDepth(px, size);  // (round 1 look, for A/B)
	vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	vec2 scale = used / size;
	vec2 t = px * scale - 0.5, b = floor(t), f = t - b;
	float z00, z10, z01, z11;
#ifdef PM_VULKAN
	// Round 3 (frame rate): the 4 texels in one gather instead of four reads (live depth only; same texels as below)
	if (!LightLab(21.0) && depthMode < 0.5 && viewW <= 0.0 && !Flag(16.0) && b.x >= 0.0 && b.y >= 0.0 && b.x + 1.0 < used.x && b.y + 1.0 < used.y) {
		vec4 g = textureGather(depthTex, (b + 1.0) / vec2(depthTexW, depthTexH), 0);
		z00 = DeviceDepthM(g.w); z10 = DeviceDepthM(g.z); z01 = DeviceDepthM(g.x); z11 = DeviceDepthM(g.y);
	} else
#endif
	{
		z00 = SceneDepth((b + vec2(0.5, 0.5)) / scale, size); z10 = SceneDepth((b + vec2(1.5, 0.5)) / scale, size);
		z01 = SceneDepth((b + vec2(0.5, 1.5)) / scale, size); z11 = SceneDepth((b + vec2(1.5, 1.5)) / scale, size);
	}
	float lo = min(min(z00, z10), min(z01, z11)), hi = max(max(z00, z10), max(z01, z11));
	if (hi - lo > 0.05 * lo + 0.02) return SceneDepth(px, size);
	return mix(mix(z00, z10, f.x), mix(z01, z11, f.x), f.y);
}
// The 4 depth texels round an output pixel (metres) and their bilinear weights (live depth; outside the texture's used part the
// weights fall on the clamped texels)
void Depth4(vec2 px, vec2 size, out vec4 z, out vec4 wt)
{
	vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	vec2 scale = used / size;
	vec2 t = px * scale - 0.5, b = floor(t), f = t - b;
	z = vec4(SceneDepth((b + vec2(0.5, 0.5)) / scale, size), SceneDepth((b + vec2(1.5, 0.5)) / scale, size),
	         SceneDepth((b + vec2(0.5, 1.5)) / scale, size), SceneDepth((b + vec2(1.5, 1.5)) / scale, size));
	wt = vec4((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);
}
// Round 3 (2026-11-26): the user saw hard dark bands along the jaw and the cheek, doubled; they stayed with the shadows switched off
// (lab), so they came from here. A ring of the estimates below straddles the chin / nose outline, where the depth jumps by
// 5 .. 10 cm, and was only weighted down a little (at 1.3 m the edge tolerance was about 23 cm), so the direction bent into the
// gap on both sides of the outline: a dark band on the jaw and one on the neck. Here each estimate takes the two OPPOSITE samples
// along each of its two directions: on a smooth surface they step by equal and opposite amounts (the central difference is used);
// across an outline one side jumps, and the side that stays on this surface is used instead (the rule the plain estimate uses).
// Estimates whose sides disagree are also weighted down by how much (ESTIMATE: tolerance 1 cm + 20 % of the ring radius).
// Plain depth reads when the ring spans 6 or more depth texels (they are precise enough there; the blended reads cost a third of
// the frame rate close up, lab 2026-11-26), blended reads below that (far away, where single texels made facets).
// (lab 2026-11-26, first try: plain reads at the ring's exact pixel positions striped a floor seen at a slant and dashed the
// neck's outline: a read gives the depth at the nearest depth texel's centre, up to half a texel from where the sample was taken.
// So every sample is now a depth texel's own centre, an exact point on the surface for one read, and the two samples of a pair
// sit symmetrically round the pixel's own texel. "Smooth" is tested on 1 / depth, which is linear across a flat surface in the
// picture (depth itself is not, in perspective: a slanted floor counted as an edge).)
vec3 TexPoint(vec2 t, vec2 scale, vec2 size)
{
	vec2 c = (t + 0.5) / scale;
	return ViewPos(c, SceneDepth(c, size), size);
}
vec3 Normal3(vec3 Pp, vec2 t0, vec2 scale, vec2 size, vec2 off)
{
	vec2  ob = vec2(-off.y, off.x);
	vec3  pa = TexPoint(t0 + off, scale, size), na = TexPoint(t0 - off, scale, size);
	vec3  pb = TexPoint(t0 + ob, scale, size), nb = TexPoint(t0 - ob, scale, size);
	float rm = length(pa - na) * 0.5;
	float tol = (0.01 + 0.2 * min(rm, length(pb - nb) * 0.5)) / (Pp.z * Pp.z);
	float ea = abs(1.0 / pa.z + 1.0 / na.z - 2.0 / Pp.z) / tol, eb = abs(1.0 / pb.z + 1.0 / nb.z - 2.0 / Pp.z) / tol;
	vec3  ta = ea < 1.0 ? 0.5 * (pa - na) : (abs(pa.z - Pp.z) < abs(Pp.z - na.z) ? pa - Pp : Pp - na);
	vec3  tb = eb < 1.0 ? 0.5 * (pb - nb) : (abs(pb.z - Pp.z) < abs(Pp.z - nb.z) ? pb - Pp : Pp - nb);
	vec3  nn = cross(tb, ta);
	float l = length(nn);
	if (l < 1e-9) return vec3(0.0);
	nn /= l;
	if (nn.z > 0.0) nn = -nn;
	return nn / (1.0 + 0.5 * (ea * ea + eb * eb));
}
vec3 SmoothNormal(vec3 Pp, float zc, vec2 px, vec2 size, vec2 st)
{
	float pxPerM = size.x / (2.0 * tanHalfX * max(zc, 0.05));
	float R = clamp((LightLab(10.0) ? 0.15 : 0.05) * pxPerM, 2.0 * st.x, size.y * (LightLab(10.0) ? 0.18 : 0.06));  // (about 5 cm: broad, like the game's own smooth normals; lab view 10: 15 cm)
	vec3  n = vec3(0.0);
	bool  nearestN = LightLab(15.0);
	// Lights round 11 (the user, 2026-11-27: "something going on with her arms" after round 10): thin lengthwise stripes on lit arms.
	// The centre point came from LightDepth, which picks whole depth texels, while the 12 points round it are blended reads, so
	// the direction tilted a little at every depth texel boundary of a slanted surface. The centre is now the blended read too,
	// unless it is far from the pick (an outline pixel, where the pick is what matters). ESTIMATE: the 4 % + 2 cm line. Lab 31: old.
	if (!LightLab(31.0) && !nearestN) {
		float zl = SceneDepthLerp(px, size);
		if (abs(zl - zc) < 0.04 * zc + 0.02) Pp = ViewPos(px, zl, size);
	}  // (lab: plain depth reads, to measure what the blended reads cost)
	// Round 3 final (lab 2026-11-26): the texel-centre estimates below lit the ear behind the keeper's hair and her chin in
	// blocks (each picture pixel took its depth texel's direction, and the one-sided choice flipped from texel to texel where thin
	// strands alias in the depth); round 2's 12 blended estimates further down were clean in the same view, and with the
	// gathered reads in SceneDepthLerp they now cost far less. The texel-centre version stays as lab view 20.
	if (LightLab(20.0)) {
		vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
		vec2 scale = min(used / size, vec2(1.0));  // depth texels per picture pixel
		vec2 t0 = floor(px * scale);
		vec3 P0 = TexPoint(t0, scale, size);  // (the pixel's own texel: the pairs are symmetric round it)
		for (int k = 0; k < 6; ++k) {
			float t = 0.7853982 * float(k & 1) + 0.3926991 * float(k / 2);
			vec2  off = floor(vec2(cos(t), sin(t)) * R * (0.4 + 0.3 * float(k / 2)) * scale + 0.5);
			if (dot(off, off) < 0.5) off = vec2(1.0, 0.0);
			n += Normal3(P0, t0, scale, size, off);
		}
		return length(n) > 1e-5 ? normalize(n) : vec3(0.0, 0.0, -1.0);
	}
	for (int k = 0; k < 12; ++k) {
		float rr = R * (0.35 + 0.325 * float(k / 4));
		float t = 1.5707963 * float(k) + 0.5235988 * float(k / 4);
		vec2  a = vec2(cos(t), sin(t)), b = vec2(-a.y, a.x);
		vec3  da = ViewPos(px + a * rr, nearestN ? SceneDepth(px + a * rr, size) : SceneDepthLerp(px + a * rr, size), size) - Pp;
		vec3  db = ViewPos(px + b * rr, nearestN ? SceneDepth(px + b * rr, size) : SceneDepthLerp(px + b * rr, size), size) - Pp;
		float e = (abs(da.z) + abs(db.z)) / (0.08 * zc + 0.03 + 2.0 * rr / pxPerM);
		vec3  nn = cross(db, da);
		float l = length(nn);
		if (l < 1e-9) continue;
		nn /= l;
		if (nn.z > 0.0) nn = -nn;
		n += nn / (1.0 + e * e * 4.0);
	}
	return length(n) > 1e-5 ? normalize(n) : vec3(0.0, 0.0, -1.0);
}
// ---- lights pass (2026-11-26): the character mask for a light's LIGHTS mode (logic/ScreenLights.h kExtra) ----
// 1 where this pixel's depth-buffer position lies inside one of the character capsules (Studio characters' joints, Link),
// fading to 0 over a few centimetres outside them. ESTIMATE: the 4 cm fade, a look choice (hides the capsule's shape).
// Capsules with two radii (a round cone: a dress) leave out flat ground facing up, so the floor round the feet stays scenery
// (ESTIMATE: "facing up" = within ~35 degrees of the world's up).
float CharacterMask(vec3 Pp, vec3 N)
{
	int   n = int(LightF(120 + 6) + 0.5);
	float upness = dot(N, LightF3(120 + 8));
	float m = 0.0;
	for (int k = 0; k < 64; ++k) {
		if (k >= n) break;
		int   o = 132 + k * 8;
		vec3  a = LightF3(o), b = LightF3(o + 3);
		vec3  ab = b - a;
		float ra = LightF(o + 6), rb = LightF(o + 7);
		ra -= 2.0 * floor(ra * 0.5);  // (lights round 10: the character group packed into it)
		float t = clamp(dot(Pp - a, ab) / max(dot(ab, ab), 1e-6), 0.0, 1.0);
		float d = length(Pp - (a + ab * t)) - mix(ra, rb, t);
		float mk = 1.0 - smoothstep(0.0, 0.04, d);
		if (rb > ra + 0.01) mk *= 1.0 - smoothstep(0.72, 0.85, upness);
		m = max(m, mk);
		if (m > 0.999) break;
	}
	return m;
}
// Round 3 (2026-11-26): the characters' cast shadows from their capsules (the Studio characters' own skeleton joints and Link,
// the same capsules as the LIGHTS mode, Photomode::CharacterCapsules), the way games make soft character shadows. The march
// through the depth buffer could not do it cleanly: the depth image is coarse and holds only the front of things, so a dress or a
// strand of hair cast a dotted (round 2) or combed (round 3's first try) shadow, and the user saw "a really strange doubling shadow".
// Per capsule: the closest approach of the line from the pixel to the light, minus the capsule's radius, against a penumbra that
// widens with the distance from the capsule (a light source about 15 cm across, ESTIMATE). Capsules the pixel lies in or right at
// (within 3 cm, ESTIMATE) are its own body part and are skipped: the shape of a body comes from its shading, not from shadows.
// Radii at 80 % of the mask's roomy capsules (ESTIMATE: the mask leaves room for clothes and hair). Returns 0 lit .. 1 blocked.
// Limits: characters the game placed itself (townspeople) and the scenery cast no shadow from a placed light.
// Round 7 (2026-11-27): the light source's width in metres, from the light's Softness (set per light before RayShadow): a bare bulb
// casts crisp shadows, a large soft source soft ones (penumbra = width x distance to the blocker / distance from it). ESTIMATE:
// 8 cm at Softness 0 to 58 cm at 100 % (a small lamp to a softbox).
float gSrcSize = 0.15;
// (lights round 16: the light the Characters Only lights deliver at this pixel, luminance before the surface colour: the night
// lift on characters follows it, see Film. Set by ScreenLights.)
float gCharE = 0.0;
// Lights round 11 (the user, 2026-11-27: "something going on with her arms"): an arm is thinner than SmoothNormal's 5 cm ring, so
// on a lit arm the ring's points crossed the arm's outline one by one and the direction changed in steps: stripes running
// along the arm. On arms and legs (the thin capsules: radius up to 10.5 cm, not a dress cone) the direction now leans to the
// limb's own round shape, the direction from the capsule's axis to the pixel, which is smooth by construction. ESTIMATES: the
// 70 % lean, fading out over 2 cm outside the capsule. The capsule follows the joints, not the skin, so the round shape can sit a
// little off the real arm. Lab 32: off.
vec3 LimbNormal(vec3 Pp, vec3 N)
{
	int   n = int(LightF(120 + 6) + 0.5);
	float best = 0.0;
	vec3  Nc = vec3(0.0);
	for (int k = 0; k < 64; ++k) {
		if (k >= n) break;
		int   o = 132 + k * 8;
		vec3  a = LightF3(o), ab = LightF3(o + 3) - a;
		float ra = LightF(o + 6);
		ra -= 2.0 * floor(ra * 0.5);
		float rb = LightF(o + 7);
		if (ra > 0.105 || abs(rb - ra) > 0.005) continue;  // (torso, head, dress: not a limb)
		float tp = clamp(dot(Pp - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);
		vec3  r = Pp - (a + ab * tp);
		float d = length(r);
		float w = 1.0 - smoothstep(ra * 0.5, ra + 0.02, d);  // (blended by closeness, so the elbow and knee have no seam)
		if (w > 0.0 && d > 1e-4) { best = max(best, w); Nc += r / d * w; }
	}
	if (best <= 0.0 || dot(Nc, Nc) < 1e-6) return N;
	vec3 m = normalize(mix(N, normalize(Nc), (LightLab(33.0) ? 0.7 : 1.0) * min(best * 2.0, 1.0)));  // (round 12: 100 %, lab 33: 70 %)
	return m.z > 0.0 ? normalize(m - vec3(0.0, 0.0, m.z + 0.05)) : m;  // (keep it facing the camera)
}
float CapsuleShadow(vec3 Pq, vec3 lp, vec3 Nq)
{
	int   n = int(LightF(120 + 6) + 0.5);
	vec3  L = lp - Pq;
	float dist = length(L);
	if (n <= 0 || dist < 0.05) return 0.0;
	// Lights round 10 (the user, 2026-11-27: "weird shadows on her arms"): a character's capsules are rough, roomy stand-ins, so
	// on that same character they cast hard arcs and straight edges (the shoulder capsule onto a puffed sleeve, the torso onto the
	// forearm) where the real body casts little or nothing. A pixel on a character (within 4 cm of one of its capsules, not a
	// surface facing up like the floor under its feet) now takes no shadow from that character's own capsules: its shape comes
	// from the shading. Other characters still shadow it, and it still shadows the floor and walls. ESTIMATES: 4 cm, the 0.8 up
	// line. Cost: an arm held across the body no longer shadows the body. Lab 30: the round 9 behaviour.
	float own = -1.0;
	if (!LightLab(30.0) && dot(Nq, LightF3(120 + 8)) < 0.8)
		for (int k = 0; k < 64; ++k) {
			if (k >= n) break;
			int   o = 132 + k * 8;
			vec3  a = LightF3(o), ab = LightF3(o + 3) - a;
			float ra = LightF(o + 6), g = floor(ra * 0.5);
			ra -= 2.0 * g;
			float tp = clamp(dot(Pq - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);
			if (g > 0.5 && length(Pq - (a + ab * tp)) - mix(ra, LightF(o + 7), tp) < 0.04) { own = g; break; }
		}
	float occ = 0.0;
	for (int k = 0; k < 64; ++k) {
		if (k >= n) break;
		int   o = 132 + k * 8;
		vec3  a = LightF3(o), b = LightF3(o + 3), ab = b - a;
		float ra = LightF(o + 6), rb = LightF(o + 7);
		float grp = floor(ra * 0.5);
		ra -= 2.0 * grp;
		if (grp == own) continue;  // (round 10: this character's own capsules)
		float E = max(dot(ab, ab), 1e-8);
		float tp = clamp(dot(Pq - a, ab) / E, 0.0, 1.0);
		if (length(Pq - (a + ab * tp)) - mix(ra, rb, tp) < 0.03) continue;  // (the pixel's own body part)
		// closest points of the segments Pq .. lp and a .. b
		vec3  r = Pq - a;
		float A = dot(L, L), Bb = dot(L, ab), C = dot(L, r), F = dot(ab, r);
		float den = A * E - Bb * Bb;
		float s = den > 1e-8 ? clamp((Bb * F - C * E) / den, 0.0, 1.0) : 0.0;
		float t = clamp((Bb * s + F) / E, 0.0, 1.0);
		s = clamp((Bb * t - C) / A, 0.0, 1.0);
		float gap = length(Pq + L * s - (a + ab * t)) - 0.8 * mix(ra, rb, t);
		float along = s * dist;
		float pen = 0.01 + gSrcSize * along / max(dist - along, 0.1);
		occ = max(occ, 1.0 - smoothstep(-pen, pen, gap));
		if (occ > 0.99) break;
	}
	return occ;
}
// Shadow from a world light: a march through the depth buffer from the pixel towards the light. Anything in the picture that
// stands between them (a character in front of a wall, an arm across the chest) blocks it. Only what the camera sees can cast
// a shadow, and every surface is taken to be about 30 cm thick behind its front (ESTIMATES: 0.30 m + 6 % of the depth, the
// 4 m reach, 14 steps; look choices). Returns 0 lit .. 1 blocked.
float RayShadowMarch(vec3 start, vec3 Ld, float reach, float jit, vec2 size, float minT, int steps)
{
	float occ = 0.0, asp = size.y / size.x;
	vec2  usedR = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	float texK = LightF(7) > 1.5 ? 2.0 * tanHalfX / max(usedR.x, 1.0) : 0.0;  // (one depth texel's width per metre of depth)
	for (int k = 0; k < 14; ++k) {
		if (k >= steps) break;
		float t = minT + (reach - minT) * pow((float(k) + jit) / float(steps), 1.5);  // (more steps near the pixel, where contact shadows are)
		vec3  Q = start + Ld * t;
		if (Q.z < 0.05) break;
		vec2  q = vec2(Q.x / (Q.z * tanHalfX) * 0.5 + 0.5, 0.5 - Q.y / (Q.z * tanHalfX * asp) * 0.5);
		if (q.x < 0.0 || q.y < 0.0 || q.x > 1.0 || q.y > 1.0) break;
		float dz = Q.z - SceneDepthLerp(q * size, size);  // (round 2: between texels, so a floor seen at a slant is a slope, not rows of steps)
		float thick = 0.30 + 0.06 * Q.z;
		// Round 2: something counts as in front only by more than 2.5 depth texel widths there (ESTIMATE). Below that it is
		// the surface's own curve seen through the coarse depth image (a cheek under the nose and fringe): it flipped pixel by
		// pixel between lit and blocked, the dashed pattern on Link's face (lab view of the shadow term, 2026-11-26).
		float dzLo = max(0.008 + 0.004 * Q.z, 2.5 * texK * Q.z);
		occ = max(occ, smoothstep(dzLo, dzLo + 0.022 + 0.004 * Q.z, dz) * (1.0 - smoothstep(thick * 0.7, thick, dz)));
		if (occ > 0.99) break;
	}
	return occ;
}
// Round 6 (2026-11-27, the user: shadows from the scenery): the depth march again, but a hit whose surface lies inside a character's
// capsules (CharacterMask, the Studio characters and Link) is ignored: those cast their shadow from the capsules, and their coarse
// depth outline (hair, a dress) gave the doubled, dotted shadows of round 2. So walls, pillars, props and the game's townspeople
// block a placed light; the characters do not shadow twice. 12 steps at fixed places (no grain). Every number as in
// RayShadowMarch (ESTIMATES). Limits: only what the camera sees casts a shadow, everything is taken as 30 cm + 6 % thick.
float SceneryShadow(vec3 start, vec3 Ld, float reach, vec2 size, float minT, float jit)
{
	float occ = 0.0, asp = size.y / size.x;
	vec2  usedR = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	float texK = 2.0 * tanHalfX / max(usedR.x, 1.0);
	bool  chars = LightF(120 + 6) > 0.5;
	for (int k = 0; k < 12; ++k) {
		float t = minT + (reach - minT) * pow((float(k) + jit) / 12.0, 1.5);
		vec3  Q = start + Ld * t;
		if (Q.z < 0.05) break;
		vec2  q = vec2(Q.x / (Q.z * tanHalfX) * 0.5 + 0.5, 0.5 - Q.y / (Q.z * tanHalfX * asp) * 0.5);
		if (q.x < 0.0 || q.y < 0.0 || q.x > 1.0 || q.y > 1.0) break;
		float zs = SceneDepthLerp(q * size, size);
		float dz = Q.z - zs;
		float thick = 0.30 + 0.06 * Q.z;
		float dzLo = max(0.008 + 0.004 * Q.z, 2.5 * texK * Q.z);
		float o = smoothstep(dzLo, dzLo + 0.022 + 0.004 * Q.z + gSrcSize * t / max(reach - t, 0.1), dz) * (1.0 - smoothstep(thick * 0.7, thick, dz));  // (penumbra widens 10 cm per metre to the blocker, ESTIMATE)
		if (o > 0.01 && chars && CharacterMask(ViewPos(q * size, zs, size), vec3(0.0)) > 0.5) continue;
		occ = max(occ, o);
		if (occ > 0.99) break;
	}
	return occ;
}
float RayShadow(vec3 Pp, vec3 N, vec3 lp, vec2 px, vec2 size)
{
	vec3  L = lp - Pp;
	float dist = length(L);
	if (dist < 0.08) return 0.0;
	vec3  Ld = L / dist;
	// Round 2: the march used to start 1.5 cm out, i.e. still inside the coarse depth texel the pixel sits in and the ones beside
	// it; their blocky steps shadowed the surface itself in a pattern (grain and stair steps on clothes and faces). It now starts
	// one and a half depth texels out (the texel's width in metres at this depth).
	vec2  used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	float texelM = 2.0 * tanHalfX * Pp.z / max(used.x, 1.0);
	bool  r2 = LightF(7) > 1.5;
	float bias = r2 ? 0.01 + 1.5 * texelM : 0.015 + 0.006 * Pp.z;
	float reach = min(dist - 0.05, 4.0);
	if (reach <= bias) return 0.0;
	vec3  start = Pp + Ld * bias;
	// Round 2: also lift the start off the surface along its own direction. A floor seen at a slant steps in depth by much more
	// than a texel's width from one depth row to the next, so a march leaving it at a low angle dipped under the next row and the
	// floor shadowed itself in stripes (lab, dusk Spot). ESTIMATE: 2 texel widths divided by how much the surface faces the camera.
	if (r2) start = Pp + Ld * bias + N * (2.0 * texelM / max(abs(N.z), 0.25));
	float jit = fract(52.9829189 * fract(dot(px, vec2(0.06711056, 0.00583715))));
	if (!r2) return RayShadowMarch(start, Ld, reach, jit, size, 0.0, 14);
	// Round 3 (the user's game, 2026-11-26: "a really strange doubling shadow effect", hard dark bands across the keeper's face and
	// neck, and the frame rate fell from 155 to 47): the depth image is too coarse to hold a nose, a fringe or a chin (one depth
	// texel is about 3 mm wide per metre of distance, and those shapes are only a few texels deep), so a march starting at a face
	// met the face's own bumps and drew hard bands where the real shadow would be small and soft. The march now ignores everything
	// within the first 10 cm + 4 depth texels of the way to the light (ESTIMATE): a face, a neck or a fold of cloth no longer
	// shadows itself (its shape comes from the shading), while a character still shadows the wall or floor behind it and an arm
	// held away from the body still shadows it. One march, 10 steps at fixed places (no per-pixel offset, so no grain), instead
	// of the 4 marches of round 2.
	if (!LightLab(17.0)) {
		if (!LightLab(19.0)) {  // (round 3: the characters' capsules; lab 19: the single march below)
			float oc = CapsuleShadow(Pp, lp, N);
			// Round 6: scenery and the game's own people shadow too (lab 25: capsules only).
			if (!LightLab(25.0) && oc < 0.99) {
				float minS = 0.05 + 3.0 * texelM;
				if (reach - bias > minS) {
					// Round 8: two rays to the two sides of the light (its width, gSrcSize), at different step places, averaged: an
					// area light. The shadow edge then fades over the penumbra instead of following the depth image's texel steps.
					// Lab 27: one ray (round 7).
					if (LightLab(27.0)) oc = max(oc, SceneryShadow(start, Ld, reach - bias, size, minS, 0.5));
					else {
						vec3 side = cross(Ld, LightF3(120 + 8));
						side = dot(side, side) > 1e-6 ? normalize(side) : vec3(1.0, 0.0, 0.0);
						vec3 la = normalize(lp + side * 0.5 * gSrcSize - start), lb = normalize(lp - side * 0.5 * gSrcSize - start);
						oc = max(oc, 0.5 * (SceneryShadow(start, la, reach - bias, size, minS, 0.3) + SceneryShadow(start, lb, reach - bias, size, minS, 0.7)));
					}
				}
			}
			return oc;
		}
		float minT = 0.10 + 4.0 * texelM;
		if (reach - bias <= minT) return 0.0;
		return RayShadowMarch(start, Ld, reach - bias, 0.5, size, minT, 10);
	}
	// Round 2: march from the 4 depth texel centres round the pixel (each with its own step offset, 1/8 .. 7/8) and blend
	// the 4 results by where the pixel sits between them. A partial shadow then changes smoothly across the picture instead of
	// as per-pixel noise. Across an outline (the 4 texels more than 5 % + 2 cm apart) it falls back to two marches at the pixel.
	vec2  scale = used / size;
	vec2  tt = px * scale - 0.5, b = floor(tt), f = tt - b;
	vec2  q00 = (b + vec2(0.5, 0.5)) / scale, q10 = (b + vec2(1.5, 0.5)) / scale, q01 = (b + vec2(0.5, 1.5)) / scale, q11 = (b + vec2(1.5, 1.5)) / scale;
	float z00 = SceneDepth(q00, size), z10 = SceneDepth(q10, size), z01 = SceneDepth(q01, size), z11 = SceneDepth(q11, size);
	float lo = min(min(z00, z10), min(z01, z11)), hi = max(max(z00, z10), max(z01, z11));
	if (hi - lo > 0.05 * lo + 0.02 || (scale.x >= 0.999 && scale.y >= 0.999))
		return 0.5 * (RayShadowMarch(start, Ld, reach - bias, jit, size, 0.0, 14) + RayShadowMarch(start, Ld, reach - bias, fract(jit + 0.5), size, 0.0, 14));
	vec3  lift = start - Pp;  // (the same push off the surface for every corner)
	// (each texel's offset depends on the texel alone, a 2x2 pattern, so neighbouring pixels agree about it)
	vec2  par = mod(b, 2.0);
	float j00 = (par.x + 2.0 * par.y) * 0.25 + 0.125, j10 = (1.0 - par.x + 2.0 * par.y) * 0.25 + 0.125;
	float j01 = (par.x + 2.0 * (1.0 - par.y)) * 0.25 + 0.125, j11 = (1.0 - par.x + 2.0 * (1.0 - par.y)) * 0.25 + 0.125;
	float s00 = RayShadowMarch(ViewPos(q00, z00, size) + lift, Ld, reach - bias, j00, size, 0.0, 14);
	float s10 = RayShadowMarch(ViewPos(q10, z10, size) + lift, Ld, reach - bias, j10, size, 0.0, 14);
	float s01 = RayShadowMarch(ViewPos(q01, z01, size) + lift, Ld, reach - bias, j01, size, 0.0, 14);
	float s11 = RayShadowMarch(ViewPos(q11, z11, size) + lift, Ld, reach - bias, j11, size, 0.0, 14);
	return mix(mix(s00, s10, f.x), mix(s01, s11, f.x), f.y);
}
// The surface colour a world light shines on. The picture only holds the colour as the game already lit it, so at night every
// surface reads near black and a placed light added almost nothing (lab, 2026-11-26: power 12 barely showed at 21:00). Here
// the pixel is taken relative to its neighbourhood's brightness (mip 4 of the picture copy): texture detail and hue stay, and a
// dark neighbourhood is assumed to be an ordinary surface that is merely unlit. ESTIMATES (look choices): neighbourhood taken
// as 25 % grey, at most x12, no lift at all where the neighbourhood is 25 % or brighter (daylight looks as before).
// Round 2 (the user's screenshots, 2026-11-26): one blurred tap took in the sky behind a head, so the hair's outline got a different
// boost from its middle (a cut-out halo). The neighbourhood is now 8 taps round the pixel (mip 2, about 6 px out at 1080p),
// each counted only where its depth matches this pixel's surface (ESTIMATE: within 6 % + 3 cm), plus the pixel's own mip-2.
vec3 LightAlbedo(vec3 c, vec2 px, vec2 size, float zc, float trust)
{
	if (LightF(7) < 1.5 || LightLab(16.0)) {  // (round 1 look, for A/B; lab 16: to measure the cost of the taps below)
		vec3 a1 = c * clamp(0.25 / max(dot(LoadLinLod(px, size, 4.0), kLuma), 0.002), 1.0, 12.0);
		return a1 / max(1.0, dot(a1, kLuma) / 0.9);
	}
	float r = 6.0 * size.y / 1080.0, tol = 0.06 * zc + 0.03;
	vec3  sum = LoadLinLod(px, size, 2.0);
	float wsum = 1.0;
	for (int k = 0; k < 8; ++k) {
		float t = 0.7853982 * float(k);
		vec2  q = px + vec2(cos(t), sin(t)) * r * (1.0 + float(k & 1));
		float dz = (SceneDepth(q, size) - zc) / tol;
		float w = exp(-dz * dz);
		sum += LoadLinLod(q, size, 2.0) * w;
		wsum += w;
	}
	float la = dot(sum / wsum, kLuma);
	// Round 9 (2026-11-27, default settings, no grade): a dark material in a lit scene (a dark brown skirt in the gate passage at
	// dusk) has a dark neighbourhood too, so it was taken as an unlit 25 % grey and a placed light turned it pale pink. The scene's
	// own light level is judged from the whole picture (9 taps of mip 4 over the frame): only what is darker than the scene as a
	// whole is still taken as unlit. At night the whole frame is dark and nothing changes. Lab 29: round 8 (local only).
	if (!LightLab(29.0)) {
		float gl = 0.0;
		for (int k = 0; k < 9; ++k) gl += dot(LoadLinLod(vec2(float(k % 3) + 0.5, float(k / 3) + 0.5) / 3.0 * size, size, 4.0), kLuma);
		la = max(la, gl / 9.0);
	}
	vec3  a = c * clamp(0.25 / max(la, 0.002), 1.0, 12.0);
	// Round 7 (2026-11-27): a pixel on an outline is part strand, part background (anti-aliasing), so its colour is the hair's mixed
	// with the dark wall behind: brightened, that read as grey specks along the hair fringe. There the hue comes from the
	// surface round it (the same-depth taps above), the brightness stays the pixel's own. Lab 26: the round 6 look.
	if (!LightLab(26.0) && trust < 0.999) {
		vec3 nb = sum / wsum;
		a = mix(a, dot(a, kLuma) * nb / max(dot(nb, kLuma), 1e-4), clamp((1.0 - trust) * 2.5, 0.0, 1.0));
	}
	return a / max(1.0, dot(a, kLuma) / 0.9);
}
// Depth for the world lights at picture resolution. The depth image is coarser than the picture (DLSS renders it at the input
// size) and SceneDepth reads the nearest depth texel, so at every outline whole blocks of picture pixels took the depth of the
// thing beside them: sky pixels next to a head were lit as head and their colour boosted, giving the stair-stepped halos and
// blocky lit edges in the user's screenshots. Joint (colour-guided) upsampling: of the 3x3 depth texels round the pixel, take the
// one whose own picture colour is closest to this pixel's colour (relative difference), with a small penalty for distance.
// ESTIMATE: the distance penalty (below; a look choice, 0 = colour only).
float LightDepth(vec2 px, vec2 size)
{
	vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	vec2 scale = used / size;  // depth texels per picture pixel
	if (scale.x >= 0.999 && scale.y >= 0.999) return SceneDepth(px, size);
	// Away from outlines (the 3x3 texels within 5 % + 2 cm of each other, the same rule as SceneDepthLerp) the depth between the
	// texels is used: picking a whole texel's depth there made a floor into irregular steps (lab depth view, 2026-11-26).
	vec2  cell = floor(px * scale);
	float zNear = 1e9;  // (round 4: the nearest of the 3 x 3)
	{
		float lo = 1e9, hi = 0.0;
		for (int dy = -1; dy <= 1; ++dy)
			for (int dx = -1; dx <= 1; ++dx) {
				float zq = SceneDepth((cell + vec2(float(dx), float(dy)) + 0.5) / scale, size);
				lo = min(lo, zq); hi = max(hi, zq);
			}
		zNear = lo;
		if (hi - lo <= 0.05 * lo + 0.02) return SceneDepthLerp(px, size);
	}
	vec3  c0 = LoadLin(px, size);
	float best = 1e9, z = SceneDepth(px, size);
	for (int dy = -1; dy <= 1; ++dy)
		for (int dx = -1; dx <= 1; ++dx) {
			vec2  q = (cell + vec2(float(dx), float(dy)) + 0.5) / scale;  // the texel's centre, in picture pixels
			vec3  cq = LoadLin(q, size);
			float dc = dot(abs(cq - c0), vec3(1.0)) / (0.5 * dot(cq + c0, vec3(1.0)) + 0.02);
			// (0.6 per texel of distance, ESTIMATE: a far texel must match clearly better in colour before it wins, else textured
			// cloth at an outline flickers between two depths pixel by pixel: dotted hems in the lab)
			float score = dc + 0.6 * length((q - px) * scale);
			// Round 4 (2026-11-27): a fringe pixel (hair against a far wall) mixes both colours and matched neither texel well, so it
			// flipped between the hair's depth and the background's (unlit, far beyond the light) from pixel to pixel: a dotted dark
			// fringe round Zelda's hair. The farther texels pay a penalty, so a mixed pixel is lit as the nearer surface, in proportion
			// to its own colour (the light multiplies it); a pixel that clearly is background (colour match) still takes the background.
			// ESTIMATE: 0.35 (a look choice).
			if (LightF(7) > 1.5 && !LightLab(22.0) && SceneDepth(q, size) > zNear * 1.05 + 0.02) score += 0.35;
			if (score < best) { best = score; z = SceneDepth(q, size); }
		}
	return z;
}
// Adds the lights' sum to the base picture with a highlight shoulder: added light fills the room left below white and rolls off
// as it gets there, instead of clipping skin, white cloth and blond hair to flat white (lab, noon). Unlit pixels are unchanged.
// ESTIMATE: the shoulder starts at 60 % (a look choice).
float LightShoulder(float x) { return x < 0.6 ? x : 0.6 + 0.4 * (1.0 - exp(-(x - 0.6) / 0.4)); }
vec3 LightCompose(vec3 base, vec3 add)
{
	float b = dot(base, kLuma), t = dot(base + add, kLuma);
	if (t <= b + 1e-6) return base + add;
	float k = (LightShoulder(t) - LightShoulder(b)) / (t - b);  // how much of the added light still fits
	return base + add * k;
}
// ---- end lights pass block ----
// ---- REFLECTOR (2026-11-26) ----
// The scene's light arriving at a reflector, as a picture brightness: the panel's place on screen (when it is in front of the
// camera and inside the frame), else the focus point; of five taps of the 16x-down picture there (centre and 6 % of the height
// round it), the brightest that is not sky (deeper than 300 m) stands for the lit surfaces, i.e. the light level there.
// Five taps, 6 % and 300 m: ESTIMATES. The sun's direction is not known here: the panel is taken to catch the scene's key light,
// as a photographer turns a reflector to catch it.
vec3 ReflectorKey(vec3 lp, vec2 size)
{
	vec2 q = vec2(focusU, focusV) * size;
	if (lp.z > 0.2) {
		vec2 ndc = vec2(lp.x / (tanHalfX * lp.z), lp.y / (tanHalfX * size.y / size.x * lp.z));
		vec2 p = vec2((ndc.x + 1.0) * 0.5 * size.x, (1.0 - ndc.y) * 0.5 * size.y);
		if (p.x > 0.02 * size.x && p.x < 0.98 * size.x && p.y > 0.02 * size.y && p.y < 0.98 * size.y) q = p;
	}
	vec3  best = LoadLinLod(q, size, 4.0);
	float bestL = -1.0;
	for (int k = 0; k < 5; ++k) {
		vec2 t = q + (k == 0 ? vec2(0.0) : vec2(k == 1 ? 1.0 : k == 2 ? -1.0 : 0.0, k == 3 ? 1.0 : k == 4 ? -1.0 : 0.0) * 0.06 * size.y);
		t = clamp(t, vec2(1.0), size - 1.0);
		if (k > 0 && SceneDepth(t, size) > 300.0) continue;
		vec3  v = LoadLinLod(t, size, 4.0);
		float l = dot(v, kLuma);
		if (l > bestL) { bestL = l; best = v; }
	}
	return best;
}
// Round 5 (2026-11-27, the user: "i like ReLight because it uses path tracing ... just want it to look realistic"): one bounce of
// the placed lights' light off what the camera sees (screen-space global illumination, the core of what a path tracer adds
// over plain lights). Light falling on a wall, a floor or a sweater is sent on as that surface's colour, so a lit floor fills a
// chin from below, a red cloth tints the skin beside it and a corner lit on one side glows on the other.
// DirectAt: what the world lights (Point and Spot, Lights mode Both) put on a surface at Q facing Nq, before its colour; no
// shadows (ESTIMATE / limit: a floor in a character's shadow still bounces).
vec3 DirectAt(vec3 Q, vec3 Nq)
{
	int  count = int(LightF(0) + 0.5);
	vec3 e = vec3(0.0);
	for (int i = 0; i < 6; ++i) {
		if (i >= count) break;
		int   o = 8 + i * 17;
		float power = LightF(o + 6), type = LightF(o + 8);
		if (power <= 0.0 || (type > 0.5 && type < 1.5) || type > 2.5 || LightF(120 + i) > 0.5) continue;
		vec3  L = LightF3(o) - Q;
		float d2 = dot(L, L), radius = LightF(o + 7);
		float q = d2 / (9.0 * radius * radius);
		if (q >= 1.0) continue;
		vec3  Ld = L * inversesqrt(max(d2, 1e-6));
		float wrapW = 0.2 + 0.35 * clamp(LightF(o + 16), 0.0, 1.0);  // (round 7: 0.5 made 100 % look flat)
		float diff = pow(clamp((dot(Nq, Ld) + wrapW) / (1.0 + wrapW), 0.0, 1.0), 1.5);
		if (type > 1.5) diff *= smoothstep(LightF(o + 9), LightF(o + 12), dot(-Ld, LightF3(o + 13)));
		e += LightF3(o + 3) * power / (1.0 + d2 / (radius * radius)) * (1.0 - q * q) * diff;
	}
	return e;
}
// The gather: 16 points on a fixed spiral round the pixel out to 1.2 m in the world (ESTIMATE: room-scale bounce reach, a look
// choice), clamped to a quarter of the picture height. Each is a small patch of surface (area = the disc / 16) that sends its
// received light x its colour; the receiver takes it by the point-to-patch form factor cos x cos x A / (pi d^2 + A) (physics,
// the radiosity kernel; + A keeps a touching patch finite). Patches facing away or behind are skipped by the cosines, so a flat
// floor does not light itself. No visibility test between the two (screen-space limit). A fixed pattern: no grain in a photo.
vec3 BounceGather(vec3 Pp, vec3 N, vec2 px, vec2 size)
{
	float pxPerM = size.x / (2.0 * tanHalfX * max(Pp.z, 0.05));
	float R = 1.2, rPx = min(R * pxPerM, 0.25 * size.y);
	R = rPx / pxPerM;
	if (rPx < 3.0) return vec3(0.0);
	float A = 3.14159265 * R * R / 16.0;
	vec2  used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	vec2  st = max(size / used, 1.0) * 1.5;
	vec3  sum = vec3(0.0);
	for (int k = 0; k < 16; ++k) {
		float f = (float(k) + 0.5) / 16.0;
		float a = 2.3999632 * float(k);  // (golden angle)
		vec2  q = px + vec2(cos(a), sin(a)) * rPx * sqrt(f);
		if (q.x < 1.0 || q.y < 1.0 || q.x > size.x - 2.0 || q.y > size.y - 2.0) continue;
		float zq = SceneDepth(q, size);
		if (zq > 300.0) continue;  // (sky)
		vec3  Q = ViewPos(q, zq, size);
		vec3  w = Q - Pp;
		float d2 = dot(w, w);
		if (d2 < 1e-4) continue;
		w *= inversesqrt(d2);
		float cr = dot(N, w);
		if (cr <= 0.0) continue;
		vec3  Qx = ViewPos(q + vec2(st.x, 0.0), SceneDepth(q + vec2(st.x, 0.0), size), size) - Q;
		vec3  Qy = ViewPos(q + vec2(0.0, st.y), SceneDepth(q + vec2(0.0, st.y), size), size) - Q;
		vec3  Nq = normalize(cross(Qy, Qx));
		if (Nq.z > 0.0) Nq = -Nq;
		float cs = dot(Nq, -w);
		if (cs <= 0.0) continue;
		vec3  e = DirectAt(Q, Nq);
		if (dot(e, vec3(1.0)) < 1e-5) continue;
		vec3  aq = LoadLinLod(q, size, 1.0) * clamp(0.25 / max(dot(LoadLinLod(q, size, 4.0), kLuma), 0.002), 1.0, 12.0);
		aq /= max(1.0, dot(aq, kLuma) / 0.9);
		sum += e * aq * (cr * cs * A / (3.14159265 * d2 + A));
	}
	return sum;
}
vec3 ScreenLights(vec3 c, float zc, float s, vec2 px, vec2 size)
{
	gCharE = 0.0;
	if (LightF(7) > 2.5 && LightF(7) < 4.5) {  // lab depth views (`wlight quality 3` raw depth image, `4` the depth the lights use): stripes every 1/6 of a doubling
		float zd = LightF(7) > 3.5 ? LightDepth(px, size) : SceneDepth(px, size);
		return vec3(fract(zd * 25.0) * 0.8 + 0.05);  // (4 cm stripes)
	}
	int   count = int(LightF(0) + 0.5);
	// Round 3 (frame rate): a world light ends at 3 x its reach and a spot at its cone, so most of a wide picture gets nothing from
	// the lights; the surface direction, depth pick and colour taps below were still worked out for every pixel. Skip them where no
	// light can reach (checked on the plain depth, with a margin: 3.2 x the reach, 0.03 outside the cone's cosine).
	bool reached = true;
	if (LightF(6) > 0.5 && LightF(7) > 1.5 && zc < 1e4 && !LightLab(18.0)) {
		reached = false;
		vec3 P0 = ViewPos(px, zc, size);
		for (int i = 0; i < 6; ++i) {
			if (i >= count) break;
			int o = 8 + i * 17;
			if (LightF(o + 6) <= 0.0) continue;
			float type = LightF(o + 8);
			if (type > 2.5) { reached = true; break; }  // (REFLECTOR: its bounce has no hard end)
			vec3  L = LightF3(o) - P0;
			float d2 = dot(L, L), r = LightF(o + 7);
			if (d2 > 10.24 * r * r) continue;
			if (type > 1.5 && dot(-L * inversesqrt(max(d2, 1e-8)), LightF3(o + 13)) < LightF(o + 9) - (LightLab(22.0) ? 0.03 : 0.16)) continue;  // (round 4: 0.16 = the bounce's spread below + a margin)
			reached = true;
			break;
		}
	}
	if (reached && LightF(6) > 0.5 && LightF(7) > 1.5 && zc < 1e4 && !LightLab(14.0)) zc = LightDepth(px, size);  // lights pass round 2: edge-aware depth
	float ambient = LightF(1), contact = LightF(2), floorSh = LightF(3), floorY = LightF(4);
	float m = backdropOn > 0.5 ? BackdropMatte(zc, s) : 0.0;
	vec3  lit = c * ambient;
	if (zc < 1e4 && m < 0.999 && reached) {
		vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
		vec2 st = max(size / used, 1.0);
		vec3 Pp = ViewPos(px, zc, size);
		if (LightLab(34.0)) { float zl = SceneDepthLerp(px, size); if (abs(zl - zc) < 0.04 * zc + 0.02) Pp = ViewPos(px, zl, size); }  // (lab 34: blended depth for the light's distance too)
		vec3 Pr = ViewPos(px + vec2(st.x, 0.0), SceneDepth(px + vec2(st.x, 0.0), size), size) - Pp;
		vec3 Pl = Pp - ViewPos(px - vec2(st.x, 0.0), SceneDepth(px - vec2(st.x, 0.0), size), size);
		vec3 Pd = ViewPos(px + vec2(0.0, st.y), SceneDepth(px + vec2(0.0, st.y), size), size) - Pp;
		vec3 Pu = Pp - ViewPos(px - vec2(0.0, st.y), SceneDepth(px - vec2(0.0, st.y), size), size);
		vec3 dx = abs(Pr.z) < abs(Pl.z) ? Pr : Pl;
		vec3 dy = abs(Pd.z) < abs(Pu.z) ? Pd : Pu;
		vec3 N = normalize(cross(dy, dx));
		if (N.z > 0.0) N = -N;
		bool absL = LightF(6) > 0.5;  // world-placed lights (the Lights tab): smoothed directions, light falls to nothing past its reach
		if (absL) N = SmoothNormal(Pp, zc, px, size, st);
		if (absL && LightF(7) > 1.5 && !LightLab(32.0)) N = LimbNormal(Pp, N);  // (round 11: smooth arms and legs)
		bool lp2 = absL && LightF(7) > 0.5;  // lights pass (2026-11-26) improvements on; `wlight quality 0` shows the earlier look
		// World lights: how much this pixel's colour can be trusted to belong to the depth under it. On a silhouette (hair
		// fringe, an ear against the wall) the depth image is coarser than the picture, so a strand's pixel often carries the
		// depth of what is behind it and was lit as that surface: a grey, ragged rim (the user, 2026-11-22). Fade the light there.
		float trust = 1.0;
		if (absL) {
			vec2  o = st * 1.5;
			float a0 = SceneDepth(px + vec2(o.x, 0.0), size), a1 = SceneDepth(px - vec2(o.x, 0.0), size);
			float a2 = SceneDepth(px + vec2(0.0, o.y), size), a3 = SceneDepth(px - vec2(0.0, o.y), size);
			float spread = (max(max(a0, a1), max(a2, a3)) - min(min(a0, a1), min(a2, a3))) / max(zc, 0.05);
			trust = 1.0 - (LightF(7) > 1.5 && !LightLab(22.0) ? 0.5 : 0.85) * smoothstep(0.04, 0.2, spread);  // (round 4: the outline pick above is steadier, so fade less; ESTIMATE)
		}
		// Highlights take the surface's brightness into account: a dark, thin thing (lashes, brows, hair strands) has no
		// usable surface direction in the depth image, and a white sheen there turned it grey.
		float specK = absL ? 0.35 * smoothstep(0.03, 0.3, dot(c, kLuma)) * trust : 1.0;
		vec3 V = normalize(-Pp);
		vec3 S = (LightF(5) > 0.5 && s > 15.0) ? AutoSubject(s, size) : ViewPos(vec2(focusU, focusV) * size, s, size);
		vec2 edgeV = vec2(0.0);  // silhouette: points to the open, farther side of an edge of the subject (see the HLSL)
		for (int e = 0; e < 2; ++e) {
			float r = (e == 0 ? 2.0 : 5.0) * size.y / 1080.0, w = 0.15 * zc + 0.1;
			edgeV += vec2(clamp((SceneDepth(px + vec2(r, 0.0), size) - zc) / w, 0.0, 1.0) - clamp((SceneDepth(px - vec2(r, 0.0), size) - zc) / w, 0.0, 1.0),
			              clamp((SceneDepth(px - vec2(0.0, r), size) - zc) / w, 0.0, 1.0) - clamp((SceneDepth(px + vec2(0.0, r), size) - zc) / w, 0.0, 1.0));
		}
		vec3 acc = vec3(0.0);
		vec3 alb = lp2 ? LightAlbedo(c, px, size, zc, trust) : c;
		if (LightF(7) > 4.5 && LightF(7) < 7.5) {  // lab views: `wlight quality 5` direction, 6 trust, 7 surface colour
			if (LightF(7) < 5.5) return N * 0.5 + 0.5;
			if (LightF(7) < 6.5) return vec3(trust);
			return alb;
		}
		// lights pass: the character mask, only worked out when a light is set to Characters Only or Scene Only
		float charM = -1.0;
		vec3  dbgD = vec3(0.0);  // (lab views 9 / 10)
		for (int i = 0; i < 6; ++i) {
			if (i >= count) break;
			int   o = 8 + i * 17;
			float power = LightF(o + 6);
			if (power <= 0.0) continue;
			float affect = LightF(120 + i);
			float affectK = 1.0;
			if (affect > 0.5) {
				if (charM < 0.0) charM = CharacterMask(Pp, N);
				affectK = affect < 1.5 ? charM : 1.0 - charM;
				if (affectK <= 0.0) continue;
			}
			vec3  lp = (LightF(6) > 0.5 ? vec3(0.0) : S) + LightF3(o), col = LightF3(o + 3);  // (header 6: positions are absolute, in view space: world-placed lights)
			float radius = LightF(o + 7), type = LightF(o + 8);
			if (type > 2.5) {  // ---- REFLECTOR: bounce what falls on the panel (logic/ScreenLights.h Pack has the layout) ----
				if (!absL) continue;
				// A round panel of diameter pm, facing its aim, sends what it gets on as a cos^n lobe normalised to keep the
				// energy ((n + 1) / 2: n = 1 is a matte Lambertian panel). Light on the surface from it: reflectance x panel area x
				// lobe x cos(surface) / (pi d^2) of what falls on the panel (the inverse-square law, physics; d^2 + (pm / 2)^2 keeps
				// a surface right at the panel finite). What falls on it: the other lights (CPU, o + 3) plus the scene's light,
				// measured from the picture as (brightness at the panel) / (blurred brightness here): the shader's light is a
				// multiple of the surface's colour c, so that ratio is the scene's key light in the same units; capped at 8 (ESTIMATE).
				float pm = radius, n = LightF(o + 10);
				vec3  Dp = Pp - lp;
				float dd = dot(Dp, Dp);
				Dp *= inversesqrt(max(dd, 1e-6));
				float cosOut = dot(LightF3(o + 13), Dp);
				if (cosOut <= 0.0) continue;  // (behind the panel)
				float ndlR = dot(N, -Dp);
				float diffR = clamp((ndlR + 0.1) / 1.1, 0.0, 1.0) * smoothstep(-0.20, 0.22, ndlR);
				float geom = 0.7853982 * pm * pm * 0.5 * (n + 1.0) * pow(cosOut, n) / (3.14159265 * (dd + 0.25 * pm * pm));
				float here = max(dot(LoadLinLod(px, size, 4.0), kLuma), 0.02);
				vec3  sceneIn = min(ReflectorKey(lp, size) / here, vec3(8.0));
				vec3  bounce = (sceneIn * vec3(LightF(o + 9), LightF(o + 11), LightF(o + 12)) + col) * geom * power;
				acc += trust * bounce * diffR * (c * 0.9 + 0.01);
				continue;
			}
			float softness = absL && (type < 0.5 || type > 1.5) ? clamp(LightF(o + 16), 0.0, 1.0) : 0.0;
			vec3  L = lp - Pp;
			float d2 = dot(L, L);
			vec3  Ld = L * inversesqrt(max(d2, 1e-6));
			float atten = power / (1.0 + d2 / (radius * radius));
			if (absL) { float q = d2 / (9.0 * radius * radius); atten *= clamp(1.0 - q * q, 0.0, 1.0); }  // gone at 3 x the reach
			float ndl = dot(N, Ld);
			float diff, bounceK = 1.0;
			// A broader source is less sensitive to hard facets, but still respects back-facing surfaces so lights behind a character do not bleed onto their front.
			float frontGate = smoothstep(-0.20, 0.22, ndl);
			float broadDiffuse = mix(0.42, 0.22 + 0.48 * smoothstep(-0.45, 1.0, ndl), trust) * frontGate;
			// Round 4 (2026-11-27): the turn from lit to unlit was a pow() times a front gate, so on a face it fell from bright to nothing
			// within a few degrees: under the user's grade a hard band down the cheek. A wrapped Lambert fading smoothly to 0 at ndl = -w,
			// w from Softness (0.2 .. 0.7), toe x^1.5; it already ends behind the surface, so no gate. ESTIMATES (look choices). Lab 22: the old curves.
			float wrapW = 0.2 + 0.35 * softness;  // (round 7: 0.5 made 100 % look flat)
			float wrapD = pow(clamp((ndl + wrapW) / (1.0 + wrapW), 0.0, 1.0), 1.5);
			bool  r4 = lp2 && LightF(7) > 1.5 && !LightLab(22.0) && !LightLab(17.0);
			if (type < 0.5) diff = r4 ? wrapD : absL ? mix(pow(clamp((ndl + 0.25) / 1.25, 0.0, 1.0), 1.6) * frontGate, broadDiffuse, softness) : clamp((ndl + 0.3) / 1.3, 0.0, 1.0);
			else if (type < 1.5 && absL) {
				// World rim light: directional Fresnel rim controlled by the light's Turn / Tilt aim direction.
				// Round 8: at an outline the true surface turns away from the camera, towards the open side, but the smoothed
				// normals stay facing the camera, so a back light barely rimmed the hair and shoulders (lab, night). There the
				// normal is bent towards the open side (edgeV: points to the farther side, 2 and 5 px out). Lab 28: unbent.
				// ESTIMATE: bend 1.2.
				vec3  Nr = (lp2 && !LightLab(28.0)) ? normalize(N + vec3(clamp(edgeV, -1.0, 1.0) * 1.2, 0.0)) : N;
				float facing = 1.0 - clamp(dot(Nr, V), 0.0, 1.0);
				float aimMask = smoothstep(-0.15, 0.55, dot(-Ld, LightF3(o + 13)));
				// lights pass: the smoothed normals rarely turn fully sideways at an outline, so the rim barely showed (lab, night):
				// a broader edge falloff and more strength. ESTIMATES (look choices): power 1.5 instead of 2.5, x3.2 instead of x1.8.
				diff = pow(facing, lp2 ? 1.5 : 2.5) * smoothstep(-0.2, 0.5, dot(Nr, Ld)) * smoothstep(-0.3, 0.4, -dot(V, Ld)) * aimMask * (lp2 ? 3.2 : 1.8);
			}
			else if (type < 1.5) diff = clamp(ndl * 0.5 + 0.5, 0.0, 1.0) * pow(1.0 - clamp(dot(N, V), 0.0, 1.0), 2.0) * 1.2 + min(clamp(dot(edgeV, normalize(L.xy + 1e-4)), 0.0, 1.0), 1.0) * 2.5;
			else {
				float cosA = dot(-Ld, LightF(6) > 0.5 ? LightF3(o + 13) : normalize(S - lp));  // (world-placed: the spot's own aim)
				diff = (r4 ? wrapD : (absL ? mix(pow(clamp((ndl + 0.15) / 1.15, 0.0, 1.0), 1.3), broadDiffuse, softness) : clamp(ndl, 0.0, 1.0)) * frontGate) * smoothstep(LightF(o + 9), LightF(o + 12), cosA);
				if (r4) bounceK = smoothstep(LightF(o + 9) - 0.15, LightF(o + 12), cosA);  // (a spot's bounce: round where its beam lands)
			}
			float sp = pow(clamp(dot(N, normalize(Ld + V)), 0.0, 1.0), mix(24.0, 10.0, softness)) * LightF(o + 10) * clamp(ndl * 4.0, 0.0, 1.0) * specK * mix(1.0, 0.25, softness);
			float sh = 1.0;
			gSrcSize = 0.08 + 0.5 * softness;  // (round 7: the source's width for its shadows, see gSrcSize)
			if (lp2 && LightF(o + 11) > 0.5) sh =(LightLab(13.0) || atten * (diff + sp) < 1e-4) ? 1.0 : 1.0 - 0.9 * RayShadow(Pp, N, lp, px, size);  // lights pass: a real cast shadow (ESTIMATE: 10 % left for bounce)
			else if (contact > 0.001 && LightF(o + 11) > 0.5) sh = 1.0 - 0.6 * contact * ContactShadow(Pp, Ld, px, size);
			float tr = (absL && type > 0.5 && type < 1.5) ? mix(trust, 1.0, 0.5) : trust;  // (a rim lives near the outline: fade it less)
			dbgD += vec3(atten * diff * 0.25, sh * 0.5, atten * 0.25);
			if (affect > 0.5 && affect < 1.5) gCharE += affectK * tr * dot(col, kLuma) * atten * diff * sh;
			acc += affectK * tr * col * atten * (diff * (lp2 ? alb * 0.9 + 0.01 : absL ? c * 0.9 + 0.01 : c * 0.7 + 0.12) + sp) * sh;  // (world lights: the surface's own colour, no flat floor)
			// Round 4: the room's bounce. A lamp in a room lights the walls and floor, and they light everything back softly from all
			// sides; without it a face's far side went pure black under Scene Darken. 5 % of the light, any direction, never shadowed
			// (ESTIMATE: 5 %, a look choice; the game has no data for it). Point and Spot world lights only.
			if (r4 && type < 2.5 && (type < 0.5 || type > 1.5) && !(affect > 0.5 && affect < 1.5)) acc += affectK * tr * col * atten * bounceK * 0.05 * (0.6 + 0.4 * clamp(ndl * 0.5 + 0.5, 0.0, 1.0)) * (alb * 0.9 + 0.01);
		}
		// Round 5: the one-bounce gather (BounceGather above). Lab 23: without it; lab 24: the bounce alone, x4.
		if (lp2 && LightF(7) > 1.5 && !LightLab(22.0) && !LightLab(17.0) && !LightLab(23.0)) {
			vec3 gi = BounceGather(Pp, N, px, size) * trust * (alb * 0.9 + 0.01) * LightF(120 + 7);  // (BOUNCE LIGHT slider, 0 .. 2)
			if (LightLab(24.0)) return gi * 4.0;
			acc += gi;
		}
		if (LightF(7) > 7.5 && LightF(7) < 9.5) {  // lab views: `wlight quality 8` the lights' sum, 9 (red diffuse, green shadow, blue fall-off)
			if (LightF(7) < 8.5) return acc;
			return dbgD;
		}
		if (lp2) lit = LightCompose(lit, acc);
		else lit += acc / (1.0 + 0.4 * dot(acc, kLuma));
	}
	if (backdropOn < 0.5) return lit;
	vec2  e = (px - vec2(focusU * size.x, floorY * size.y)) / vec2(size.y * 0.30, size.y * 0.06);
	float fs = floorSh > 0.001 ? 1.0 - smoothstep(0.0, 1.0, length(e)) : 0.0;
	return mix(lit, c * (1.0 - floorSh * fs * 0.85), m);
}
// Night lift (2026-11-27, the user: "darken unlit parts only"): 0..1, how much this pixel is reached by the game lights photomode placed
// (ScreenLights.h kLift). Realistic Exposure's night darkening is taken off by that share, so lit surfaces keep their brightness and
// what the lights miss stays dark. Cone and reach (the game's own); the fall-off shape inside the reach, (1 - (d/R)^2)^2, is an
// ESTIMATE (a look choice). No game shadow is known here: a shadow inside the beam
// is lifted with it (it stays darker than the lit floor round it).
float NightLift(float zc, vec2 px, vec2 size)
{
	int n = int(LightF(660) + 0.5);
	if (n == 0 || LightF(661) < 0.01 || zc > 1e4) return 0.0;
	vec3 Pp = ViewPos(px, zc, size);
	// (no surface direction: from the coarse depth it drew a stair-stepped line across a face (lab k50), smoothed a blotchy one
	// (k51). The game's own shading already draws where the light turns away; the lift only follows the cone and the reach.)
	float w = 0.0;
	for (int k = 0; k < 8; ++k) {
		if (k >= n) break;
		int   o = 664 + 10 * k;
		vec3  L = LightF3(o) - Pp;
		float d = max(length(L), 1e-4), R = max(LightF(o + 8), 0.1);
		if (d >= R) continue;
		vec3  Ld = L / d;
		float cone = smoothstep(LightF(o + 6), max(LightF(o + 7), LightF(o + 6) + 1e-3), dot(-Ld, LightF3(o + 3)));
		float q = 1.0 - (d / R) * (d / R);
		w = max(w, cone * q * q);
	}
	return w;
}
#endif
vec3 Lights(vec3 c, float zc, float s, vec2 px, vec2 size)
{
#ifdef PM_VULKAN
	if (lightsOn > 1.5) return ScreenLights(c, zc, s, px, size);
#endif
	if (lightsOn < 0.5 || zc > 1e4) return c;
	if (backdropOn > 0.5 && zc > s + backdropOffset) return c;
	vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : vec2(depthTexW, depthTexH);
	vec2 st = max(size / used, 1.0);
	vec3 Pp = ViewPos(px, zc, size);
	vec3 Pr = ViewPos(px + vec2(st.x, 0.0), SceneDepth(px + vec2(st.x, 0.0), size), size) - Pp;
	vec3 Pl = Pp - ViewPos(px - vec2(st.x, 0.0), SceneDepth(px - vec2(st.x, 0.0), size), size);
	vec3 Pd = ViewPos(px + vec2(0.0, st.y), SceneDepth(px + vec2(0.0, st.y), size), size) - Pp;
	vec3 Pu = Pp - ViewPos(px - vec2(0.0, st.y), SceneDepth(px - vec2(0.0, st.y), size), size);
	vec3 dx = abs(Pr.z) < abs(Pl.z) ? Pr : Pl;
	vec3 dy = abs(Pd.z) < abs(Pu.z) ? Pd : Pu;
	vec3 N = normalize(cross(dy, dx));
	if (N.z > 0.0) N = -N;
	vec2 fc = vec2(focusU, focusV) * size;
	vec3 S = ViewPos(fc, s, size);
	return c + OneLight(c, Pp, N, S + light0Pos, light0Power, light0Color, light0Radius)
	         + OneLight(c, Pp, N, S + light1Pos, light1Power, light1Color, light1Radius);
}

// Depth for the blur: the nearest of a small neighbourhood. A subject's outermost pixels (anti-aliased and upscaled a
// little past its silhouette in the depth buffer) then count as the subject and stay sharp, instead of being smeared
// into the blurred background as a halo of its colours.
bool BlurLab(float v);
float BlurDepth(vec2 px, vec2 size)
{
	float texel = max(1.0, size.x / max(depthTexW, 1.0));
	float o = 1.5 * texel;
#ifdef PM_VULKAN
	// One read instead of five: VkDepth's resolve pass stored, per depth texel, the nearest of the same five texels for each
	// of the four places a pixel can lie in it (depth_resolve_vk.frag). Used only where the five texels below are exactly
	// the ones that image assumed (c, c+1 or c+2 one way, c-2 or c-1 the other); anything else (padded or placed depth,
	// a flipped copy, a depth image finer than the screen) takes the five reads. `blurlab 48` = always the five reads.
	if (Flag(65536.0) && depthMode < 0.5 && !Flag(16.0) && !(viewW > 0.0 && rotate == 0.0) && !BlurLab(48.0)) {
		vec2 dsz = vec2(depthTexW, depthTexH);
		vec2 used = depthUsedW > 0.0 ? vec2(depthUsedW, depthUsedH) : dsz;
		if (used == dsz) {
			vec2 r = dsz / size;
			vec2 c = floor(px * r), hi = floor((px + o) * r) - c, lo = floor((px - o) * r) - c;
			if (all(greaterThanEqual(c, vec2(0.0))) && all(lessThan(c, dsz)) && all(greaterThanEqual(hi, vec2(1.0))) && all(lessThanEqual(hi, vec2(2.0))) &&
			    all(equal(lo, hi - 3.0))) {
				vec4  n = texelFetch(nearTex, ivec2(c), 0);
				float d = hi.y > 1.5 ? (hi.x > 1.5 ? n.w : n.z) : (hi.x > 1.5 ? n.y : n.x);
				if (reversed > 0.5) return d <= 1e-7 ? 1e5 : nearM / d;
				return d >= 0.9999999 ? 1e5 : nearM * farM / (farM - d * (farM - nearM));
			}
		}
	}
#endif
	float d = SceneDepth(px, size);
	d = min(d, SceneDepth(px + vec2(o, o), size));
	d = min(d, SceneDepth(px + vec2(-o, o), size));
	d = min(d, SceneDepth(px + vec2(o, -o), size));
	d = min(d, SceneDepth(px + vec2(-o, -o), size));
	return d;
}

// This pixel's own distance for the blur: 1 / distance blended between the four depth texels around it (the circle of
// confusion is linear in 1 / distance), and the nearest of that over a small neighbourhood. The depth image is coarser
// than the picture (1280 wide under 1920) and has no anti-aliasing: with each pixel's blur taken from its one depth
// texel, a sharp thing's outline against a blurred background was drawn as stair steps. Blended, the blur ramps across
// one texel. "Nearest nearby" as in BlurDepth: a sharp subject's anti-aliased rim counts as the subject.
float InvDepthBilinear(vec2 px, vec2 size)
{
	float T = max(1.0, size.x / max(depthUsedW > 0.0 ? depthUsedW : depthTexW, 1.0));
	vec2  q = px / T - 0.5, i = floor(q), f = q - i;
	vec2  p0 = (i + 0.5) * T, p1 = p0 + T;
	float a = 1.0 / SceneDepth(p0, size), b = 1.0 / SceneDepth(vec2(p1.x, p0.y), size);
	float c = 1.0 / SceneDepth(vec2(p0.x, p1.y), size), d = 1.0 / SceneDepth(p1, size);
	return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
float OwnDepth(vec2 px, vec2 size)
{
	float o = max(1.0, size.x / max(depthTexW, 1.0));
	float w = InvDepthBilinear(px, size);
	w = max(w, InvDepthBilinear(px + vec2(o, 0.0), size));
	w = max(w, InvDepthBilinear(px + vec2(-o, 0.0), size));
	w = max(w, InvDepthBilinear(px + vec2(0.0, o), size));
	w = max(w, InvDepthBilinear(px + vec2(0.0, -o), size));
	return 1.0 / max(w, 1e-5);
}

// The live blur of the Realistic Digital Camera mod (its shaders/include/dof.glsl, "the approved baseline"), with this
// program's thin-lens circle of confusion in place of the mod's tuned one so the preview matches the photo's real lens blur:
// every pixel gathers a disc of its OWN blur radius (R2 sequence, turned per pixel); a tap that is clearly nearer than
// this pixel counts only as much as it is blurred itself (a sharp thing in front is held back), taps on the same plane
// or behind count fully; a bright tap far behind a foreground pixel barely counts (no sky glow on a blurred foreground);
// highlights weigh a little more; the blur fades in over its first pixels. A blurred thing does not spread over a sharp
// background: its edge softens inwards. Not ported: the mod's Gaussian pre-blur of the source (two more passes).
bool Outside(vec2 sp, vec2 size);
// lab switches for timing the blur's parts (`blurlab 40..47`, 2026-11-29; measuring only)
bool BlurLab(float v) { return abs(P[1].w - 1.0 - v) < 0.25; }  // (`blurlab N`: P[1].w is 1 + the code while the camera is on)
vec3 ModBlur(vec3 sharp, float here, float rPx, float s, float sS, vec2 pos, vec2 size)
{
	float rRef = rPx * (1440.0 / size.y);
	float onset = smoothstep(0.5, 5.5, rRef);  // (OnsetMaxPx 5.5)
	if (onset <= 0.0) return sharp;
	int   n = int(clamp(rPx * 3.5, 180.0, 400.0));  // (MIN_TAPS, MAX_TAPS)
	vec2  cp = vec2(Hash(pos + 0.5), Hash(pos + 19.7)) + fract(time * vec2(7.618, 3.137));
	vec3  sum = sharp;
	float wsum = 1.0;
	float isForeground = 1.0 - smoothstep(0.9, 1.2, here / s);
	for (int i = 0; i < 400; i++) {
		if (i >= n) break;
		vec2  u = fract(cp + vec2(0.75487766624669, 0.56984029099805) * float(i + 1));
		float r = sqrt(u.x) * rPx, a = u.y * 6.28318530718;
		vec2  sp = pos + vec2(cos(a), sin(a)) * r;
		if (Outside(sp, size)) continue;
		float sd = SceneDepth(sp, size);
		float sCoc = min(abs(CocPx(sd, s, size.x)) / maxRadiusPx, 0.99);
		float behind = smoothstep(here * 0.85, here * 1.05, sd);
		float w = mix(sCoc, 1.0, behind);
		vec3  tap = Backdrop(LoadLin(sp, size), sd, sS, sp, size);
		float l = dot(ToSrgb(clamp(tap, 0.0, 1.0)), kLuma);  // (the mod's thresholds are on display values)
		float farBright = smoothstep(3.0, 8.0, sd / max(here, 0.1)) * smoothstep(0.50, 0.80, l);
		w *= 1.0 - 0.95 * farBright * isForeground;
		w *= 1.0 + 0.25 * smoothstep(0.80, 1.0, l);  // (HlBoost 0.25, HlThreshold 0.80)
		sum += tap * w;
		wsum += w;
	}
	return mix(sharp, sum / max(wsum, 1e-4), onset);
}

bool Outside(vec2 sp, vec2 size)
 { return sp.x < 0.0 || sp.y < 0.0 || sp.x >= size.x || sp.y >= size.y; }

// ==== LENS EFFECTS: bloom + chromatic aberration (lens-effects session, 2026-11-26) ==== (Vulkan only)
// Their numbers come from the grade LUT's effects row (row lutN + 3), texels 96.. (Photomode.cpp, "lensPack"):
//   0 bloom amount (0 = off), 1 bloom radius as a share of the frame's longer side, 2 bloom threshold (exposed linear light),
//   3 chromatic aberration (0 = off): R / B shift at the frame's corner as a share of the frame width,
//   4..12 this pass's uv -> the whole photo's uv (3x3, as MaskProjection; a tile of a tiled photo is mapped into the whole
//   frame), 13 how much a tile is magnified (1 = no tiles).
// Every look number in here (threshold knee, kernel shape and weights) is an ESTIMATE, a look choice: no lens data.
#ifdef PM_VULKAN
float LensF(int i) { return FxF(96 + i); }
vec2 LensFullUv(vec2 uv)
{
	vec3 p = vec3(uv, 1.0);
	vec3 x = vec3(LensF(4), LensF(5), LensF(6)), y = vec3(LensF(7), LensF(8), LensF(9)), z = vec3(LensF(10), LensF(11), LensF(12));
	return vec2(dot(x, p), dot(y, p)) / max(dot(z, p), 1e-4);
}
// the light that spills: a soft threshold on the exposed brightness, returned unexposed (the caller's exposure scales it)
vec3 LensBright(vec3 v)
{
	float l = dot(v, kLuma) * exposure;
	float t = LensF(2), k = t * 0.5;
	float soft = clamp(l - t + k, 0.0, 2.0 * k);
	soft = soft * soft / (4.0 * k + 1e-4);
	return v * (max(soft, l - t) / max(l, 1e-4));
}
// A bloom tap: the picture copy with the backdrop laid over it. The copy is the game's own picture, so the bright sky
// behind a black backdrop glowed through it as a soft patch (lab 2026-11-29; the user: "i seem to be able to see behind the
// black backdrop"). A lit source (32768) has its backdrop already.
vec3 BloomTap(vec2 sp, vec2 size, float lod, float subj)
{
	vec3 v = LoadLinLod(sp, size, lod);
	if (backdropOn >= 0.5 && !Flag(32768.0) && depthTexW > 0.0) {
		vec2 wuv;
		float m = BackdropWallMatte(sp, size, SceneDepth(sp, size), subj, wuv);
		v = mix(v, BackdropColorUv(wuv), m);
	}
	return LensBright(v);
}
// bloom: a tight core (a quarter of the radius) and a wide halo, read from the picture copy's mip levels
vec3 LensBloom(vec2 pos, vec2 size)
{
	float amt = LensF(0);
	if (amt <= 0.0 || !Flag(128.0)) return vec3(0.0);
	float R = max(LensF(1) * max(size.x, size.y) * max(LensF(13), 1.0) / max(zoom, 1.0), 2.0);
	float subj = backdropOn >= 0.5 ? SubjectDistance(size) : 0.0;
	vec3  acc = BloomTap(pos, size, 1.0, subj) * 0.6;
	float wsum = 0.6;
	for (int ring = 0; ring < 2; ++ring) {
		int   n = ring == 0 ? 16 : 40;
		float rr = ring == 0 ? R * 0.25 : R;
		// (taps about sqrt(pi r^2 / n) apart: each reads a texel about half that wide, so the disc is covered, not dotted)
		float lod = clamp(log2(max(rr * sqrt(3.14159 / float(n)) * 0.6, 1.0)), 0.0, 4.0);
		for (int i = 0; i < 40; ++i) {
			if (i >= n) break;
			float f = sqrt((float(i) + 0.5) / float(n));
			float th = float(i) * 2.39996323 + float(ring) * 1.1;
			vec2  sp = clamp(pos + vec2(cos(th), sin(th)) * f * rr, vec2(0.5), size - 0.5);
			float w = exp(-2.0 * f * f) * (ring == 0 ? 1.4 : 1.0);
			acc += BloomTap(sp, size, lod, subj) * w;
			wsum += w;
		}
	}
	return acc / wsum * amt;
}
// lateral chromatic aberration: red is drawn a little larger than green and blue a little smaller, about the WHOLE
// photo's centre (in a tile too). blurPx = how blurred this pixel already is (screen blur), so the shifted reads match it.
vec3 LensChroma(vec3 c, vec2 pos, vec2 outUv, vec2 size, float blurPx)
{
	float s = LensF(3);
	if (s <= 0.0) return c;
	// the whole photo's uv here and the way it changes per output pixel (so a full-photo shift can be turned into pixels here)
	vec2 q = LensFullUv(outUv);
	vec2 qx = LensFullUv(outUv + vec2(1.0 / size.x, 0.0)) - q, qy = LensFullUv(outUv + vec2(0.0, 1.0 / size.y)) - q;
	float det = qx.x * qy.y - qx.y * qy.x;
	if (abs(det) < 1e-12) return c;
	vec2 dq = (q - 0.5) * 2.0 * s;  // full-photo uv shift: s of the width at the corners
	vec2 dPx = vec2(dq.x * qy.y - dq.y * qy.x, qx.x * dq.y - qx.y * dq.x) / det / max(zoom, 1.0);  // in source pixels
	float lod = Flag(128.0) ? clamp(log2(max(blurPx, 1.0)), 0.0, 4.0) : 0.0;
	vec3 here = LoadLinLod(pos, size, lod);
	// (red magnified about the centre = red read from nearer the centre; blue the other way)
	vec3 redSrc = LoadLinLod(clamp(pos - dPx, vec2(0.5), size - 0.5), size, lod);
	vec3 blueSrc = LoadLinLod(clamp(pos + dPx, vec2(0.5), size - 0.5), size, lod);
	return max(c + vec3(redSrc.r - here.r, 0.0, blueSrc.b - here.b), vec3(0.0));
}
#endif
// ==== end LENS EFFECTS ====

#ifdef PM_VULKAN
// The sum of a value over this pixel's 2x2 block (fine derivatives give the neighbour across x, then across y). Call in
// uniform control flow only.
float QuadSum(float v)
{
	float dx = dFdxFine(v), sx = v + ((int(gl_FragCoord.x) & 1) != 0 ? v - dx : v + dx);
	float dy = dFdyFine(sx);
	return sx + ((int(gl_FragCoord.y) & 1) != 0 ? sx - dy : sx + dy);
}
vec3 QuadSum(vec3 v)
{
	vec3 dx = dFdxFine(v), sx = v + ((int(gl_FragCoord.x) & 1) != 0 ? v - dx : v + dx);
	vec3 dy = dFdyFine(sx);
	return sx + ((int(gl_FragCoord.y) & 1) != 0 ? sx - dy : sx + dy);
}
float QuadMin(float v)
{
	float dx = dFdxFine(v), m = min(v, (int(gl_FragCoord.x) & 1) != 0 ? v - dx : v + dx);
	float dy = dFdyFine(m);
	return min(m, (int(gl_FragCoord.y) & 1) != 0 ? m - dy : m + dy);
}
#endif

vec3 NightLiftApply(vec3 c, float nightLift, float liftChar, vec2 pos, vec2 size)
{
#ifdef PM_VULKAN
	if (nightLift <= 0.0) return c;
		// (2026-11-28: the neighbourhood was one read of mip 3, an 8 x 8 block: next to an outline it took in the brighter
		// background, so dark hair / an arm edge got the lift in square patches (the user's tiled photo "pixelated spots"). Now the
		// pixel's own mip 1 and 4 taps about 6 px out (mip 1), each counted only where its depth matches this surface, as in
		// LightAlbedo. ESTIMATES: 6 px at 1080p, depth within 6 % + 3 cm. NOT checked in game.)
		float zOwn = SceneDepth(pos, size), tolL = 0.06 * zOwn + 0.03, rN = 6.0 * size.y / 1080.0;
		float nbL = dot(LoadLinLod(pos, size, 1.0), kLuma), nbW = 1.0;
		for (int k = 0; k < 4; ++k) {
			vec2  q = pos + vec2(k == 0 ? rN : k == 1 ? -rN : 0.0, k == 2 ? rN : k == 3 ? -rN : 0.0);
			float dz = (SceneDepth(q, size) - zOwn) / tolL, w = exp(-dz * dz);
			nbL += dot(LoadLinLod(q, size, 1.0), kLuma) * w;
			nbW += w;
		}
		float gEnv = smoothstep(0.04, 0.45, max(dot(c, kLuma), 0.85 * nbL / nbW));
		if (liftChar > 0.0 && gCharE > 0.0) {
			vec3 base = LoadLin(pos, size);
			vec3 charC = base + max(c - base, vec3(0.0)) / max(exposure, 1e-6);
			c = mix(c * exp2(nightLift * gEnv), charC, liftChar);
			nightLift = 0.0;
		}
		else nightLift *= mix(gEnv, 1.0, liftChar);
		if (LightLab(35.0)) { vec3 b0 = LoadLin(pos, size); c = vec3(liftChar, dot(max(c - b0, vec3(0.0)), kLuma) * exp2(LightF(661)) * 0.25, dot(b0, kLuma) * exp2(LightF(661)) * 0.25) / max(exposure, 1e-6); nightLift = 0.0; }  // lab view: R mask, G added light lifted x1/4, B base lifted x1/4
	return c * exp2(nightLift);
#else
	return c;
#endif
}
float g_halfA = 0.0;  // (the half-resolution blur pass: how much of this pixel is the blur, 0 = keep the full-resolution pixel)

vec3 Film(vec2 pos)
{
	vec2 size = vec2(outW, outH);
	vec2 maskUv = pos / size;
	if (zoom > 1.0001) pos = (pos - size * 0.5) / zoom + size * 0.5;  // universal lens zoom
	vec3 c = LoadLin(pos, size);
#ifdef PM_VULKAN
	bool atmosFogOn = !Flag(64.0) && gradeOn > 0.5 && FxF(0) > 0.5 && FxF(4) > 0.001;
#else
	bool atmosFogOn = false;
#endif
	bool depthFx = depthTexW > 0.0 && (dofOn > 0.5 || depthView > 0.5 || backdropOn > 0.5 || lightsOn > 0.5 || atmosFogOn);
	float lensBlurPx = 0.0;  // (LENS EFFECTS: this pixel's screen blur, for the chromatic aberration's reads)
	float nightLift = 0.0;   // (night lift: stops of night darkening this pixel gets back, see NightLift)
	float liftChar = 0.0;    // (night lift: 1 on a character, who keeps the lift by beam)
	if (depthFx) {
		float s = FocusDistance(size);
		float sS = (backdropOn > 0.5 || lightsOn > 1.5) ? SubjectDistance(size) : s;
		float zc = SceneDepth(pos, size);
#ifdef PM_VULKAN
		if (lightsOn > 1.5 && !Flag(32768.0)) nightLift = LightF(661) * NightLift(zc, pos, size);
		if (nightLift > 0.0) liftChar = CharacterMask(ViewPos(pos, zc, size), vec3(0.0));
#endif
		if (!Flag(32768.0)) c = BackdropFeathered(c, zc, sS, pos, size);
		// 16384: the light pass (2026-11-28). The backdrop, the lights and the night lift are worked out here at the sharp depth
		// and written to a linear image; the blur pass then blurs that lit picture (32768). Lit after the blur, a blurred subject
		// kept a hard, stair-stepped outline where its light stopped (the user: "very jagged edges"; lab: gone with the lights at 0).
		float cc = CocPx(zc, s, size.x);
		const float dofHere = Flag(16384.0) ? 0.0 : dofOn;  // (the light pass doesn't blur)
		if (dofHere > 0.5) lensBlurPx = abs(cc);  // (LENS EFFECTS)
		// (262144 = kFilmFlagHalfBlur: the half-res pass already computed the blur, so the final full-res pass never needs
		// OwnDepth's 20 depth reads per pixel — skipping it saves ~166M depth reads/frame at 4K with zero visual change.)
		if (dofHere > 0.5 && depthView < 0.5 && !Flag(262144.0)) {
			if (viewW > 0.0) {  // (depth drawn into part of the screen: the plain way)
				zc = BlurDepth(pos, size);
				cc = CocPx(zc, s, size.x);
			} else {
				zc = BlurLab(45.0) ? SceneDepth(pos, size) : OwnDepth(pos, size);
				cc = CocPx(zc, s, size.x);
			}
		}
		if (depthView > 1.5) {  // focus map: sharp = clear, red = in front of focus, blue = behind
			float t = clamp(abs(cc) / 6.0, 0.0, 1.0);
			vec3  tintc = cc < 0.0 ? vec3(1.0, 0.25, 0.15) : vec3(0.2, 0.45, 1.0);
			return mix(c, tintc * (0.25 + dot(c, kLuma)), t * 0.85);
		}
		if (depthView > 0.5) {  // depth: near white, far black (log scale, 0.3 m to 100 m)
			float v = 1.0 - clamp(log2(zc / 0.3) / log2(100.0 / 0.3), 0.0, 1.0);
			return ToLinear(vec3(v));
		}
		if (dofHere > 1.5 && maxRadiusPx >= 0.25) {
			c = ModBlur(c, zc, abs(cc), s, sS, pos, size);
		} else if (dofHere > 0.5 && maxRadiusPx >= 0.25 && !BlurLab(47.0) && Flag(262144.0)) {
#ifdef PM_VULKAN
			// (2026-11-30, the user at 4K: "the blur is super FPS dropping". Above 1440p the gather below runs in its own pass at half
			// resolution (a quarter of the pixels); here it is laid over this full-resolution pixel only as far as the pixel is
			// blurred, so what is sharp keeps its full detail. Premultiplied, so a sharp half-resolution neighbour adds nothing.)
			vec4 hb = TEX(halfTex, maskUv);
			c = c * (1.0 - clamp(hb.a, 0.0, 1.0)) + hb.rgb;
#endif
		} else if (dofHere > 0.5 && maxRadiusPx >= 0.25 && !BlurLab(47.0)) {
			// (the per-pixel turn of the tap spiral changes every frame: a fixed pattern showed as brush strokes in the blur;
			// changing, the eye and photo sub-frames average it into a smooth disc)
			float jitter = fract(52.9829189 * fract(dot(pos, vec2(0.06711056, 0.00583715))) + fract(time * 7.618)) * 6.2831853;
			// 1. scout: this pixel's search radius (its own blur, or a blurred foreground whose disc reaches it)
			// (half-res live preview and frozen LiveDof fill-blur use 24 scout taps instead of 64: photos keep all 64)
			float R = abs(cc);
			int   scoutN = BlurLab(41.0) ? 0 : ((Flag(131072.0) || Flag(32.0)) ? 24 : 64);
			for (int j = 0; j < scoutN; j++) {  // (16 missed thin things in front, a sword or an ear tip: the background beside them stayed sharp, a hard line)
				float rr = (float(j) + 0.5) / float(scoutN) * maxRadiusPx, th = float(j) * 2.39996323 + jitter * 0.37;
				vec2  sp = pos + vec2(cos(th), sin(th)) * rr;
				if (Outside(sp, size)) continue;
				float zs = SceneDepth(sp, size), cs = CocPx(zs, s, size.x);
				if (zs < zc && abs(cs) > rr - 1.5) {
					R = max(R, abs(cs));
				}
			}
			R = min(R, maxRadiusPx);
			if (BlurLab(46.0)) R = 0.0;
			// (half-resolution pass: a pixel blurred by less than about a pixel keeps the sharp full-resolution one; ESTIMATE 1 .. 3 px)
			g_halfA = smoothstep(1.0, 3.0, R);
			if (R >= 0.25) {
				// 2. two layers, like a real lens (see the HLSL for the reasoning)
				// (as many taps as the disc needs, about one per 3 px of area, up to the setting: the full count on every
				// slightly soft pixel cost a lot of frame rate)
				// (the half-resolution pass: 48-64 taps + slightly softer mip bias keeps bokeh creamy with zero stippling while still
				// running at 1/4 the pixels of 4K. Photos keep full resolution and full taps.)
				float maxTaps = Flag(131072.0) ? max(taps * 0.5, 48.0) : (BlurLab(42.0) ? min(taps, 64.0) : taps);
				int   n = int(clamp(R * R * (Flag(131072.0) ? 0.5 : 1.05), 16.0, maxTaps));
				float area = R * R / float(n);
#ifdef PM_VULKAN
				// (tap spacing is about sqrt(pi * area) px: with mip levels each tap reads a texel about half that wide, so the
				// whole disc is covered instead of one pixel in dozens)
				float lod = Flag(128.0) ? clamp(log2(sqrt(3.14159 * area)) - (Flag(131072.0) ? 0.5 : 1.0), 0.0, 4.0) : 0.0;
#endif
				// Two groups, split PER PIXEL (not at the focus plane): what lies in front of this pixel, and what lies at its
				// depth or behind. Splitting at the focus plane put a close blurred thing and a less blurred thing behind it
				// (both in front of focus) in one group, where by area the small discs outweighed the big ones: the close
				// thing's blur stopped dead at its outline (grass crest against the ground beyond, a head against the lawn).
				//  - behind / level: an ordinary gather over this pixel's own disc. A blurred pixel near its object's outline
				//    takes in what is behind it there, as the lens sees past the edge.
				//  - in front: each sample's light spread over its own disc; how much of this pixel those discs cover is an
				//    opacity, and the group is laid over the other one.
				vec3  bgAcc = c, fgAcc = vec3(0.0);
				float bgW = 1.0, fgW = 0.0, alpha = 0.0;
				for (int i = 0; i < 256; i++) {
					if (i >= n) break;
					float rr = sqrt((float(i) + 0.5) / float(n)) * R;
					float th = float(i) * 2.39996323 + jitter;
					vec2  sp = pos + vec2(cos(th), sin(th)) * rr;
					if (Outside(sp, size)) continue;
					float zs = BlurLab(40.0) ? SceneDepth(sp, size) : BlurDepth(sp, size), cs = CocPx(zs, s, size.x);
					// (the weights come from depth and distance alone: a tap that counts for neither layer skips its colour read
					// and backdrop / fog, the dearer half of a tap. Same result. 2026-11-29, for the frame rate)
					float t = smoothstep(0.04, 0.12, (zc - zs) / max(zc, 1e-4)) * clamp(abs(cs) - 1.0, 0.0, 1.0);
					float reach = zs > zc ? abs(cc) : abs(cs);
					float wb0 = clamp(reach - rr + 1.0, 0.0, 1.0) * (1.0 - t);
					float csN = min(abs(cs), maxRadiusPx);  // (a disc bigger than the search radius is drawn at that radius)
					float cover = clamp(csN - rr + 1.0, 0.0, 1.0) * t / max(csN * csN, 1.0);
					if (wb0 <= 0.0 && cover <= 0.0 && !BlurLab(44.0)) continue;
#ifdef PM_VULKAN
					// (a coarse mip texel next to a depth edge mixes the subject with what is behind it: there a tap reads at most mip 1,
					// 2026-11-28, for the blocky patches round an outline in the user's tiled photo. 6 %: ESTIMATE. NOT checked in game.)
					vec3  sc = LoadLinLod(sp, size, abs(zs - zc) > 0.06 * zc ? min(lod, 1.0) : lod);
					if (!BlurLab(43.0)) sc = Backdrop(sc, zs, sS, sp, size);
#else
					vec3  sc = Backdrop(LoadLin(sp, size), zs, sS, sp, size);
#endif
					float boost = 1.0 + highlight * clamp(dot(sc, kLuma) - 0.95, 0.0, 1.0) * 20.0;
					float wb = wb0 * boost;
					bgAcc += sc * wb;
					bgW += wb;
					fgAcc += sc * cover * boost;
					fgW += cover * boost;
					alpha += cover * area;
				}
				vec3 bgC = bgAcc / bgW;
				c = fgW > 0.0 ? mix(bgC, fgAcc / fgW, clamp(alpha, 0.0, 1.0)) : bgC;
			}
		}
		if (Flag(32.0)) return c;  // (the accumulation pass: the blurred frame in linear light, nothing else)
		if (!Flag(32768.0)) c = Lights(c, zc, sS, pos, size);
		if (Flag(16384.0)) return NightLiftApply(c, nightLift, liftChar, pos, size);  // the light pass ends here
	}
#ifdef PM_VULKAN
	// LENS EFFECTS: chromatic aberration on the developed light, bloom added before exposure (an accumulated, linear source
	// already carries each lens position's bloom: the accumulation pass adds it, see main())
	if (gradeOn > 0.5) {
		c = LensChroma(c, pos, maskUv, size, lensBlurPx);
		if (!Flag(64.0)) c += LensBloom(pos, size);
	}
#endif
#ifdef PM_VULKAN
	if (gradeOn > 0.5 && FxF(0) > 0.5) {
		float fxZ = depthTexW > 0.0 ? SceneDepth(pos, size) : 100.0;
		c = ApplySceneEffects(c, fxZ, pos, size);
	}
#endif
	// (2026-11-28, the user: "it still just looks like different brightness". With the lift by cone alone every light became one
	// flat over-bright pool and lifted its own shadows too (lab k61: Spot, Softbox, Favela identical). The lift now follows what
	// the game's light actually brightened: the game frame is lit where the light reaches and stays night-dark in shadows and where
	// a surface turns away, so those keep the night darkening. Linear luma 0.04 .. 0.45: ESTIMATE from lab k59 (unlit floor ~0.05,
	// lit floor and skin ~0.5).)
	// (lab k62: per pixel, dark materials in the light (hair, pupils, a dark skirt, stone gaps) were not lifted and went black.
	// The brighter of the pixel and its neighbourhood (mip 3, 8x down) decides, so small dark things in a lit area are lifted
	// with it and only large dark areas (shadows, what the light misses) stay dark. ESTIMATES: mip 3, the 0.85.)
	// (lab k63: the game's lights hardly brighten characters (body +10 against floor +100 of 255, lab k58), so the brightness test
	// left them night-dark. On a character (its skeleton capsules) the lift stays by beam, as before; the game's own shading on
	// them keeps its ratios.)
	// (lights round 16, lab k68-k84: a screen-space light on characters (WorldLights.cpp "Character fill", now off by default,
	// `wlight charfill 1`) gave shape but stayed blocky: Longshot draws forward into one HDR colour target, so there are no normals
	// to light from. 2026-11-28, the user: one standard game light for the release. On a character the lift is by beam: the game's
	// own look of her inside the light. With the character light on, only the light it added is lifted (lab experiment).)
	if (nightLift > 0.0) c = NightLiftApply(c, nightLift, liftChar, pos, size);
	c *= exposure * tint;
	vec3 over = max(c - 0.8, 0.0);  // highlights roll off instead of clipping hard
	c = min(c, vec3(0.8)) + 0.2 * (1.0 - exp(-over / 0.2));
	vec3 preGradeC = c;
	vec3 lc = vec3(0.0);  // the neighbourhood's display colour, for Clarity (the full frame's and the masks')
	bool needLc = abs(clarity) > 0.01;
#ifdef PM_VULKAN
	needLc = needLc || (gradeOn > 0.5 && AddMasksNeedClarity());
#endif
	if (gradeOn > 0.5) {  // film recipe, on display-referred values as in the camera mod
		vec3 s = ToSrgb(c);
		if (needLc) {
			float r = 6.0 * size.y / 1080.0;
			for (int i = 0; i < 8; ++i) {
				float a = float(i) * 0.7853982;
				lc += ToSrgb(clamp(LoadLin(pos + vec2(cos(a), sin(a)) * r, size) * exposure * tint * exp2(nightLift), 0.0, 1.0));
			}
			lc *= 0.125;
		}
		if (abs(clarity) > 0.01) {
			float mid = clamp(1.0 - abs(dot(s, kLuma) - 0.5) * 1.8, 0.0, 1.0);
			s = clamp(s + (s - lc) * (clarity * 0.085) * mid, 0.0, 1.0);
		}
		float n = lutN;
		vec3  x = clamp(s, 0.0, 1.0) * (n - 1.0);
		float b0 = floor(x.b), b1 = min(b0 + 1.0, n - 1.0), t = x.b - b0;
		vec2  uv0 = vec2((b0 * n + x.r + 0.5) / (n * n), (x.g + 0.5) / LUT_H);
		vec2  uv1 = vec2((b1 * n + x.r + 0.5) / (n * n), uv0.y);
		s = mix(TEX(gradeLut, uv0).rgb, TEX(gradeLut, uv1).rgb, t);
		c = mix(c, ToLinear(s), SpatialGradeMask(maskUv));
	}
	float grainAdd = 0.0;
#ifdef PM_VULKAN
	if (gradeOn > 0.5) {
		float mz = -1.0, ms = -1.0;
		if (depthTexW > 0.0 && AddMasksNeedDepth()) { mz = SceneDepth(pos, size); ms = SubjectDistance(size); }
		c = ApplyAdditiveMasks(c, maskUv, mz, ms, lc, grainAdd);
		float editOpacity = FxF(10) > 0.5 ? clamp(FxF(9), 0.0, 1.0) : 1.0;
		c = mix(preGradeC, c, editOpacity);
	}
#endif
	float rough = 0.5, vig = 0.0;
#ifdef PM_VULKAN
	if (gradeOn > 0.5) { rough = clamp(FxF(34), 0.0, 1.0); vig = clamp(FxF(35), -1.0, 1.0); }
#endif
	if (abs(vig) > 0.001) {  // Vignette (Editor > Effects): right darkens the corners, left lightens them
		vec2 c0 = vec2(0.0), cs = vec2(1.0);
#ifdef PM_VULKAN
		if (FxF(38) > 0.01 && FxF(39) > 0.01) { c0 = vec2(FxF(36), FxF(37)); cs = vec2(FxF(38), FxF(39)); }  // the photo's frame
#endif
		vec2  fsz = cs * size;  // (the frame in pixels: corners of the aspect crop, not of the screen: the user 2026-11-29)
		vec2  vuv = pos / size;
#ifdef PM_VULKAN
		if (LensF(13) > 1.0) vuv = LensFullUv(maskUv);  // a tile of a tiled photo: the whole photo's uv, so ONE vignette
#endif
		vec2  q = (vuv - c0 - 0.5 * cs) / cs * vec2(fsz.x / fsz.y, 1.0);
		float r = length(q) / length(vec2(0.5 * fsz.x / fsz.y, 0.5));  // 0 centre .. 1 corner
		float w = smoothstep(0.25, 1.05, r);
		w *= w;
		c = vig > 0.0 ? c * (1.0 - vig * 0.9 * w) : mix(c, vec3(1.0), -vig * 0.85 * w);
	}
	float grainAmt = clamp(grain + grainAdd, 0.0, 1.0);
	if (grainAmt > 0.0) {
		float gs = max(grainPx, 1.0);
#ifdef PM_VULKAN
		{
			float n = FilmGrainNoise(pos, gs, rough);
			// in a gamma-like space (as LR adds it to the picture you see): grain shows in the shadows and midtones, highlights
			// stay a little cleaner, pure black stays black
			vec3  g = sqrt(max(c, vec3(0.0)));
			float l = dot(g, kLuma);
			float w = smoothstep(0.0, 0.06, l) * (1.0 - 0.55 * smoothstep(0.65, 1.0, l));
			g = max(g + n * grainAmt * 0.095 * w, vec3(0.0));
			return g * g;
		}
#endif
		vec2  cell = floor(pos / gs);
		float n = Hash(cell + 17.31) - 0.5;
		if (rough < 0.5) {  // softer: the cells blended smoothly into one another (rounded grains)
			vec2  g = pos / gs - 0.5, i0 = floor(g), t = g - i0;
			t = t * t * (3.0 - 2.0 * t);
			float s = mix(mix(Hash(i0 + 17.31), Hash(i0 + vec2(1.0, 0.0) + 17.31), t.x),
			              mix(Hash(i0 + vec2(0.0, 1.0) + 17.31), Hash(i0 + vec2(1.0) + 17.31), t.x), t.y) - 0.5;
			n = mix(s * 1.6, n, rough * 2.0);  // (x1.6: a blended grain is fainter; keeps its strength about the same)
		} else {  // rougher: a second, coarser clump layer and harder contrast
			float k = (rough - 0.5) * 2.0;
			float clump = Hash(floor(pos / (gs * 2.7)) + 41.7) - 0.5;
			n = mix(n, sign(n) * pow(abs(n) * 2.0, 0.6) * 0.5 + clump * 0.55, k) * (1.0 + 0.35 * k);
		}
		float l = dot(c, kLuma);
		// Fine organic film grain weighted in midtones so highlights & crisp edges stay clean
		float midWeight = smoothstep(0.02, 0.25, l) * (1.0 - smoothstep(0.75, 1.15, l) * 0.65);
		c *= 1.0 + n * grainAmt * 0.28 * midWeight;
	}
	return c;  // linear
}

// Rotate-back pass: a vertical frame rendered sideways, shown upright (display-encoded in, display-encoded out).
vec3 Rotated(vec2 pos)
{
	vec2 p = (pos - vec2(viewX, viewY)) / vec2(viewW, viewH);
	if (p.x < 0.0 || p.y < 0.0 || p.x > 1.0 || p.y > 1.0) return vec3(0.0);
	vec2 d = vec2(0.25 / viewW, 0.25 / viewH);
	vec3 c = vec3(0.0);
	for (int i = 0; i < 4; ++i) {
		vec2 q = p + vec2(mod(float(i), 2.0) >= 1.0 ? d.x : -d.x, i >= 2 ? d.y : -d.y);
		vec2 uv = rotate > 0.0 ? vec2(q.y, 1.0 - q.x) : vec2(1.0 - q.y, q.x);
		c += Src(uv).rgb;
	}
	return c * 0.25;
}

void main()
{
	vec2 pos = gl_FragCoord.xy;  // pixel centres, top-left origin like SV_Position
	const bool halfPass = Flag(131072.0);  // (the half-resolution blur pass: each pixel stands for a 2 x 2 block of the picture)
	if (halfPass) pos = gl_FragCoord.xy * 2.0;
	if (Flag(8.0)) pos.y = outH - pos.y;
	// ONE Film() call site for every pass (light pass, accumulation pass, final pass): each extra call site inlines the whole
	// film pass again, and the driver's compile grew from ~56 s to over 3 minutes (blur never became ready: the user 2026-11-28)
	const bool lightPass = Flag(16384.0);
	const bool linPass = lightPass || Flag(32.0);  // (the accumulation pass: this frame in linear light, blended in by the pipeline)
	vec3 c;
	if (Flag(1.0) && !linPass) {
		c = Rotated(pos);
		if (Flag(2.0)) c = ToLinear(c);
	} else {
		// (accumulation with the fill blur: each lens position's frame is blurred by the small share of the opening it stands
		// for, so the positions join into one smooth disc instead of showing as so many copies of the picture)
		const bool plain = linPass && !lightPass && !(dofOn > 0.5 && depthTexW > 0.0);
		c = plain ? LoadLin(pos, vec2(outW, outH)) : Film(pos);
		if (linPass) {
#ifdef PM_VULKAN
			if (!lightPass && !halfPass && gradeOn > 0.5) c += LensBloom(pos, vec2(outW, outH));  // (LENS EFFECTS: each lens position's own bloom)
#endif
		} else {
			c = Flag(2.0) ? clamp(c, 0.0, 1.0) : ToSrgb(c);
		}
	}
	FRAG_OUT = halfPass ? vec4(c * g_halfA, g_halfA) : vec4(c, 1.0);
}
