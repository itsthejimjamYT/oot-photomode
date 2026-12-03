#version 450
// Vulkan scene depth -> R32_SFLOAT (device depth 0..1), one texel per pixel: photomode's copy of the game's depth
// image (any depth format; MS = multisampled, sample 0) becomes a plain float texture for the film pass and readbacks.
// Second output (RGBA32F, the blur's "nearest depth"): film.glsl's BlurDepth takes the nearest of five depth texels, this
// texel c and the four diagonals at +-1.5 texels. Which texels those are depends on where in c the pixel lies: +1.5 lands
// on c+1 when the pixel is in c's lower half and on c+2 in its upper half (and -1.5 on c-2 / c-1). Each channel holds the
// nearest of those five for one of the four cases (x = left/top, y = right/top, z = left/bottom, w = right/bottom), so the
// blur reads one texel instead of five and gets exactly the same value.
#ifdef MS
layout(set = 0, binding = 0) uniform sampler2DMS depthTex;
#else
layout(set = 0, binding = 0) uniform sampler2D depthTex;
#endif
layout(push_constant) uniform PC { int reversed; } pc;  // nearer = larger device depth (reversed-Z) or smaller (standard)
layout(location = 0) out vec4 outDepth;
layout(location = 1) out vec4 outNear;
ivec2 g_size;
float At(ivec2 p)
{
	p = clamp(p, ivec2(0), g_size - 1);
	return texelFetch(depthTex, p, 0).r;
}
float Nearer(float a, float b) { return pc.reversed != 0 ? max(a, b) : min(a, b); }
float Five(ivec2 c, float d, int hx, int hy)  // hx, hy: 1 = the upper half of the texel along that axis
{
	int px = hx != 0 ? 2 : 1, mx = hx != 0 ? -1 : -2;
	int py = hy != 0 ? 2 : 1, my = hy != 0 ? -1 : -2;
	d = Nearer(d, At(c + ivec2(px, py)));
	d = Nearer(d, At(c + ivec2(mx, py)));
	d = Nearer(d, At(c + ivec2(px, my)));
	d = Nearer(d, At(c + ivec2(mx, my)));
	return d;
}
void main()
{
	ivec2 p = ivec2(gl_FragCoord.xy);
#ifdef MS
	g_size = textureSize(depthTex);
#else
	g_size = textureSize(depthTex, 0);
#endif
	float d = texelFetch(depthTex, p, 0).r;
	outDepth = vec4(d, 0.0, 0.0, 1.0);
	outNear = vec4(Five(p, d, 0, 0), Five(p, d, 1, 0), Five(p, d, 0, 1), Five(p, d, 1, 1));
}
