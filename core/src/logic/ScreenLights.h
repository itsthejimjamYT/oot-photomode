#pragma once
// Screen-space lights (WP-A round 2): the data side. A "rig" is up to 6 lights placed round the subject (the focus point),
// plus an ambient-down factor, contact-shadow and floor-shadow strengths. Pure functions: presets, colour, and packing into
// the bytes the film shader reads from extra rows of the grade LUT texture (see Renderer.h kLutExtraRows, film.glsl, the HLSL).
//
// Packing: floats are stored as raw little-endian bytes in RGBA8 texels of the first extra row (read back with Load / texelFetch,
// which are exact for UNORM8). Header kHeader floats, then kStride floats per light:
//   header: 0 count, 1 ambient, 2 contact shadow, 3 floor shadow, 4 floor Y (0..1 of the image height), 5 auto subject,
//           6 absolute (1: light 0..2 is a position in view space, not an offset from the subject; 13..15 the spot's aim), 7 quality (lights pass shading on)
//   light : 0..2 offset from the subject (view space: x right, y up, z away from the camera, metres), 3..5 linear colour,
//           6 power, 7 radius (falloff), 8 type (0 soft, 1 rim, 2 spot), 9 cos(outer cone), 10 specular, 11 contact shadow 0/1,
//           12 cos(inner cone), 13..15 aim (view space, unit; absolute rigs), 16 diffuse softness
//   lights pass (2026-11-26), from float kExtra on in the same row (the row holds 33 x 33 floats, the rig uses 110):
//           kExtra + i: what light i lights (0 both, 1 characters only, 2 environment only), kExtra + 6: capsule count,
//           kExtra + 8..10: the world's up in view space, kExtra + 12 + 8k: character capsule k (view space metres: end a xyz,
//           end b xyz, radius at a, radius at b; a round cone when they differ). The capsules are the "character" mask the
//           shader tests each pixel's depth-buffer position against.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace pm::sl
{
	inline constexpr int kMaxLights = 6;
	inline constexpr int kHeader = 8;
	inline constexpr int kStride = 17;
	inline constexpr int kExtra = 120;        // start of the per-light lighting mode + character capsules (see above)
	inline constexpr int kMaxCapsules = 64;
	inline constexpr int kCapsules = kExtra + 12, kCapsuleStride = 8;
	// night lift (2026-11-27): the game lights photomode placed, so Realistic Exposure's night darkening leaves what they light alone.
	// kLift: count, kLift + 1: stops the night darkening takes off (Photomode::MakeFilm), entries from kLift + 4, kLiftStride each:
	// view-space position xyz, aim xyz, cos of the half cone outer / inner, reach (m), unused.
	inline constexpr int kLift = 660, kMaxLifts = 8, kLiftStride = 10;
	inline constexpr int kPackFloats = kLift + 4 + kMaxLifts * kLiftStride;  // 744: what Pack writes (fits the 1089-float row)
	struct Lift { float pos[3]{}, dir[3]{ 0, 0, 1 }, cosOuter = 0, cosInner = 1, reach = 1; };
	static_assert(kHeader + kMaxLights * kStride <= kExtra);

	enum class Affect : int { Both = 0, Characters = 1, Environment = 2 };
	struct Capsule { float a[3]{}, b[3]{}, radius = 0.1F, radiusB = -1; int group = 0; };  // radiusB < 0: the same as radius

	enum class Type : int { Soft = 0, Rim = 1, Spot = 2, Reflector = 3 };  // (3: a bounce reflector, film.glsl only: see the REFLECTOR block in Pack)

	// angleDeg: round the subject, 0 = from the camera, + = camera left, +-180 = behind the subject. distM: horizontal distance
	// from the subject. heightM: above the focus point.
	struct Light
	{
		Type  type = Type::Soft;
		float angleDeg = 45, distM = 1.5F, heightM = 0.4F;
		float kelvin = 5600, hue = 0, sat = 0;  // colour: a temperature, tinted towards hue (degrees) by sat (0..1)
		float power = 2.0F, radius = 3.0F;      // power: brightness; radius: where it falls to half (metres from the light)
		float coneDeg = 35, soft = 0.5F;        // spot: outer half-angle, and how soft the rim of the cone is (0..1)
		float diffuseSoftness = 0.65F;          // world lights: spread the normal response and reduce sharp highlights
		float vpos[3]{ 0, 0, 2 }, vdir[3]{ 0, 0, 1 };  // absolute rigs (world-placed lights): view-space position (metres) and aim, filled every frame
		bool  spec = true, shadow = false;      // highlights; contact shadow from the depth buffer
		Affect affect = Affect::Both;           // what it lights: characters (the capsules below), the rest, or both
		// ---- REFLECTOR (2026-11-26) ---- only for Type::Reflector. The reflector makes no light of its own: the film shader
		// works out what falls on it (the scene's light from the picture, plus incident[] = the other lights, filled every frame
		// by Photomode::UpdateWorldLights) and bounces that, tinted by reflect[], from a panel panelM metres across facing vdir.
		float reflect[3]{ 0.972F, 0.960F, 0.915F };  // surface reflectance, linear RGB (silver; see WorldLights.cpp kReflectorSurfaces)
		float lobe = 8.0F;                            // how tightly the bounce is aimed: 1 = matte (Lambertian), higher = shinier
		float panelM = 1.0F;                          // panel diameter (metres)
		float incident[3]{};                          // light from the OTHER lights arriving on the panel's face (shader units)
	};

	struct Rig
	{
		std::array<Light, kMaxLights> lights{};
		int   count = 0;
		float ambient = 1.0F;      // 1 = the scene as it is; < 1 darkens everything that isn't the backdrop first (low key)
		float contact = 0.0F;      // contact shadow strength 0..1 (for lights with shadow on)
		float floorShadow = 0.0F;  // a soft shadow under the subject on the backdrop, 0..1
		float floorY = 0.85F;      // where the floor shadow sits, as a fraction of the image height
		bool  autoSubject = false; // the shader picks the subject itself when the focus point is far (> 15 m): the nearest sizeable surface in the middle of the frame
		bool  absolute = false;    // the lights carry view-space positions (vpos, vdir) instead of offsets round the subject
		std::array<Capsule, kMaxCapsules> capsules{};  // the characters, view space (filled every frame with the lights)
		int   capsuleCount = 0;
		float up[3]{ 0, 1, 0 };    // the world's up in view space (the shader keeps flat ground out of a dress's cone)
		bool  quality = true;      // lights pass (2026-11-26) shading (cast shadows ...); false = the look before it, for A/B photos
		int   debug = 0;           // lab: 1 shows the raw depth image as stripes, 2 the depth the lights use, 3 surface direction, 4 outline trust, 5 surface colour
		bool  round2 = true;       // lights pass round 2 (edge-aware depth, smooth normals, cleaner shadows); false = round 1, for A/B photos
		float bounce = 1.0F;      // round 5 (2026-11-27): one-bounce light strength, 0..2 (1 = physical; kExtra + 7)
		std::array<Lift, kMaxLifts> lifts{};  // night lift: the game lights (view space, filled every frame with the lights)
		int   liftCount = 0;
		float liftStops = 0.0F;  // stops of night darkening (Realistic Exposure, Scene Light) the lit parts get back
		[[nodiscard]] bool Active() const { return count > 0 || ambient < 0.999F || floorShadow > 0.001F || (liftCount > 0 && liftStops > 0.01F); }
		bool Add(const Light& l)
		{
			if (count >= kMaxLights) return false;
			lights[static_cast<std::size_t>(count++)] = l;
			return true;
		}
		void Remove(int i)
		{
			if (i < 0 || i >= count) return;
			for (int k = i; k + 1 < count; ++k) lights[static_cast<std::size_t>(k)] = lights[static_cast<std::size_t>(k + 1)];
			--count;
		}
	};

	// Linear RGB of a light: a colour temperature (Tanner Helland's blackbody fit), tinted by hue/sat, luminance 1.
	inline std::array<float, 3> Color(const Light& l)
	{
		const double t = std::clamp(static_cast<double>(l.kelvin), 1500.0, 12000.0) / 100.0;
		double       r = t <= 66 ? 255 : std::clamp(329.698727446 * std::pow(t - 60, -0.1332047592), 0.0, 255.0);
		double       g = t <= 66 ? std::clamp(99.4708025861 * std::log(t) - 161.1195681661, 0.0, 255.0)
		                         : std::clamp(288.1221695283 * std::pow(t - 60, -0.0755148492), 0.0, 255.0);
		double       b = t >= 66 ? 255 : (t <= 19 ? 0 : std::clamp(138.5177312231 * std::log(t - 10) - 305.0447927307, 0.0, 255.0));
		r = std::pow(r / 255, 2.2);
		g = std::pow(g / 255, 2.2);
		b = std::pow(b / 255, 2.2);
		if (l.sat > 0.001F) {  // hue (HSV, full value) mixed in by sat
			const double h = std::fmod(std::fmod(static_cast<double>(l.hue), 360.0) + 360.0, 360.0) / 60.0;
			const double x = 1 - std::abs(std::fmod(h, 2.0) - 1);
			double       hr = 0, hg = 0, hb = 0;
			if (h < 1) hr = 1, hg = x;
			else if (h < 2) hr = x, hg = 1;
			else if (h < 3) hg = 1, hb = x;
			else if (h < 4) hg = x, hb = 1;
			else if (h < 5) hr = x, hb = 1;
			else hr = 1, hb = x;
			const double s = std::clamp(static_cast<double>(l.sat), 0.0, 1.0);
			r = r * (1 - s) + hr * s;
			g = g * (1 - s) + hg * s;
			b = b * (1 - s) + hb * s;
		}
		const double lum = std::max(0.2126 * r + 0.7152 * g + 0.0722 * b, 1e-4);
		return { static_cast<float>(r / lum), static_cast<float>(g / lum), static_cast<float>(b / lum) };
	}

	// The offset from the subject in view space (x right, y up, z away from the camera).
	inline std::array<float, 3> Offset(const Light& l)
	{
		const double a = static_cast<double>(l.angleDeg) * 3.14159265358979 / 180.0;
		return { static_cast<float>(-std::sin(a) * l.distM), l.heightM, static_cast<float>(-std::cos(a) * l.distM) };
	}

	// ---- presets (same names as the engine-light setups, Photomode::BuiltInSetups) ----
	struct Preset
	{
		std::string_view name;
		float            ambient, contact, floorShadow;
		int              backdrop;  // Photomode's backdrop colour index (0 off ... 7), -1 leave as the user has it
		int              n;
		Light            l[4];
	};

	inline Light L(Type t, float angle, float dist, float height, float power, float kelvin = 5600, float radius = 3.0F)
	{
		Light x;
		x.type = t;
		x.angleDeg = angle;
		x.distM = dist;
		x.heightM = height;
		x.power = power;
		x.kelvin = kelvin;
		x.radius = radius;
		return x;
	}
	inline Light Tint(Light x, float hue, float sat)
	{
		x.hue = hue;
		x.sat = sat;
		return x;
	}
	inline Light Spot(Light x, float cone, float soft)
	{
		x.type = Type::Spot;
		x.coneDeg = cone;
		x.soft = soft;
		return x;
	}
	inline Light Shadowed(Light x)
	{
		x.shadow = true;
		return x;
	}

	inline const std::vector<Preset>& Presets()
	{
		static const std::vector<Preset> k = {
			{ "Rembrandt", 0.55F, 0.0F, 0.0F, -1, 2, { Shadowed(L(Type::Soft, 50, 1.3F, 0.7F, 3.2F)), L(Type::Soft, -60, 1.0F, -0.2F, 0.45F) } },
			{ "Butterfly", 0.65F, 0.0F, 0.0F, -1, 2, { Shadowed(L(Type::Soft, 0, 1.2F, 0.8F, 3.0F)), L(Type::Soft, 0, 0.7F, -0.6F, 0.7F) } },
			{ "Loop", 0.7F, 0.0F, 0.0F, -1, 2, { Shadowed(L(Type::Soft, 35, 1.5F, 0.4F, 3.0F)), L(Type::Soft, -40, 2.2F, 0.0F, 0.7F) } },
			{ "Split", 0.4F, 0.0F, 0.0F, -1, 1, { L(Type::Soft, 90, 1.2F, 0.1F, 3.8F) } },
			{ "Rim", 0.5F, 0.0F, 0.0F, -1, 3, { L(Type::Rim, 135, 2.0F, 0.4F, 2.0F), L(Type::Rim, -135, 2.0F, 0.4F, 2.0F), L(Type::Soft, 0, 2.5F, 0.0F, 0.5F) } },
			{ "Clamshell", 0.75F, 0.0F, 0.0F, -1, 2, { L(Type::Soft, 0, 1.0F, 0.6F, 2.4F), L(Type::Soft, 0, 0.9F, -0.5F, 1.3F) } },
			{ "High Key", 1.0F, 0.0F, 0.25F, 2, 3, { L(Type::Soft, 30, 1.5F, 0.4F, 2.6F), L(Type::Soft, -30, 1.5F, 0.4F, 2.6F), L(Type::Soft, 0, 0.8F, -0.6F, 0.8F) } },
			{ "Low Key", 0.18F, 0.0F, 0.0F, 1, 2, { Shadowed(L(Type::Soft, 80, 1.2F, 0.5F, 3.4F)), L(Type::Rim, -140, 2.0F, 0.5F, 3.0F) } },
			{ "Neon Two-Tone", 0.25F, 0.0F, 0.0F, -1, 3,
				{ Tint(L(Type::Rim, 110, 1.8F, 0.2F, 2.2F, 6500), 300, 1.0F), Tint(L(Type::Rim, -110, 1.8F, 0.2F, 2.2F, 6500), 185, 1.0F), Tint(L(Type::Soft, 0, 2.0F, -0.3F, 0.5F, 6500), 230, 0.8F) } },
			{ "Noir", 0.12F, 0.0F, 0.0F, -1, 1, { Shadowed(Spot(L(Type::Soft, 70, 2.5F, 1.2F, 5.0F, 4300, 4.0F), 20, 0.15F)) } },
		};
		return k;
	}

	// Replaces the rig's lights with the preset's (ambient, contact, floor shadow too). Returns false for a bad index.
	inline bool ApplyPreset(Rig& r, int index)
	{
		const auto& ps = Presets();
		if (index < 0 || index >= static_cast<int>(ps.size())) return false;
		const auto& p = ps[static_cast<std::size_t>(index)];
		r.count = 0;
		for (int i = 0; i < p.n; ++i) r.Add(p.l[i]);
		r.ambient = p.ambient;
		r.contact = p.contact;
		r.floorShadow = p.floorShadow;
		r.autoSubject = true;
		return true;
	}

	// Writes the rig into `texels`: RGBA8 bytes (4 per float), room for at least kPackFloats floats.
	// gain scales every light's power (the scene-relative brightness). rotMap: the frame is rendered sideways (+1 / -1, as Photomode's kRotMap), then offsets are turned into the sideways render's view space.
	inline void Pack(const Rig& r, std::uint8_t* texels, int rotMap = 0, float gain = 1.0F)
	{
		float f[kPackFloats]{};
		f[0] = static_cast<float>(r.count);
		f[1] = std::clamp(r.ambient, 0.0F, 1.0F);
		f[2] = std::clamp(r.contact, 0.0F, 1.0F);
		f[3] = std::clamp(r.floorShadow, 0.0F, 1.0F);
		f[4] = std::clamp(r.floorY, 0.0F, 1.0F);
		f[5] = r.autoSubject ? 1.0F : 0.0F;
		f[6] = r.absolute ? 1.0F : 0.0F;
		f[7] = r.quality ? (r.round2 ? 2.0F + static_cast<float>(r.debug) : 1.0F) : 0.0F;
		for (int i = 0; i < r.count && i < kMaxLights; ++i) {
			const auto& l = r.lights[static_cast<std::size_t>(i)];
			float*      o = f + kHeader + i * kStride;
			auto        off = r.absolute ? std::array<float, 3>{ l.vpos[0], l.vpos[1], l.vpos[2] } : Offset(l);
			std::array<float, 3> dir{ l.vdir[0], l.vdir[1], l.vdir[2] };
			if (rotMap != 0) {
				const float fx = off[0], fy = off[1];
				off[0] = rotMap > 0 ? -fy : fy;
				off[1] = rotMap > 0 ? fx : -fx;
				const float dx = dir[0], dy = dir[1];
				dir[0] = rotMap > 0 ? -dy : dy;
				dir[1] = rotMap > 0 ? dx : -dx;
			}
			const auto  c = Color(l);
			const float rad = std::max(0.05F, l.radius);
			const float outer = std::cos(std::clamp(l.coneDeg, 3.0F, 85.0F) * 0.0174532925F);
			const float inner = std::cos(std::clamp(l.coneDeg * (1.0F - std::clamp(l.soft, 0.0F, 1.0F) * 0.9F), 1.0F, 85.0F) * 0.0174532925F);
			o[0] = off[0], o[1] = off[1], o[2] = off[2];
			o[3] = c[0], o[4] = c[1], o[5] = c[2];
			o[6] = std::max(0.0F, l.power) * gain * (l.type == Type::Rim ? 1.5F : 1.0F);  // (rim lights only touch edges: they need more)  // gain: the scene-brightness scale (Photomode::_rigGain)
			o[7] = rad;
			o[8] = static_cast<float>(static_cast<int>(l.type));
			o[9] = outer;
			o[10] = l.spec ? 0.2F : 0.0F;
			o[11] = l.shadow ? 1.0F : 0.0F;
			o[12] = inner;
			o[13] = dir[0], o[14] = dir[1], o[15] = dir[2];
			o[16] = r.absolute ? std::clamp(l.diffuseSoftness, 0.0F, 1.0F) : 0.0F;
			f[kExtra + i] = static_cast<float>(std::clamp(static_cast<int>(l.affect), 0, 2));
			// ---- REFLECTOR ---- its own layout in the same 17 floats (film.glsl ScreenLights, type 3):
			// 3..5 the other lights' light on the panel x reflectance, 6 strength (no scene gain: the bounce follows the scene
			// by itself), 7 panel diameter (m), 9 / 11 / 12 reflectance RGB (for the scene's light), 10 lobe exponent.
			if (l.type == Type::Reflector) {
				o[3] = std::max(0.0F, l.incident[0]) * l.reflect[0];
				o[4] = std::max(0.0F, l.incident[1]) * l.reflect[1];
				o[5] = std::max(0.0F, l.incident[2]) * l.reflect[2];
				o[6] = std::max(0.0F, l.power);
				o[7] = std::clamp(l.panelM, 0.1F, 4.0F);
				o[9] = l.reflect[0], o[11] = l.reflect[1], o[12] = l.reflect[2];
				o[10] = std::clamp(l.lobe, 1.0F, 64.0F);
			}
		}
		const int nc = std::clamp(r.capsuleCount, 0, kMaxCapsules);
		f[kExtra + 6] = static_cast<float>(nc);
		for (int k = 0; k < nc; ++k) {
			const auto& c = r.capsules[static_cast<std::size_t>(k)];
			float*      o = f + kCapsules + k * kCapsuleStride;
			float       p[6]{ c.a[0], c.a[1], c.a[2], c.b[0], c.b[1], c.b[2] };
			if (rotMap != 0)
				for (int e = 0; e < 6; e += 3) {
					const float x = p[e], y = p[e + 1];
					p[e] = rotMap > 0 ? -y : y;
					p[e + 1] = rotMap > 0 ? x : -x;
				}
			for (int e = 0; e < 6; ++e) o[e] = p[e];
			o[6] = std::max(0.01F, c.radius);
			o[7] = c.radiusB < 0 ? o[6] : std::max(0.01F, c.radiusB);
			// lights round 10: which character the capsule belongs to, packed into the first radius (radius + 2 x group; radii stay
			// under 1 m) so a character's capsules do not shadow that same character's own surface
			o[6] += 2.0F * static_cast<float>(std::clamp(c.group, 0, 64));
		}
		float up[3]{ r.up[0], r.up[1], r.up[2] };
		if (rotMap != 0) {
			const float x = up[0], y = up[1];
			up[0] = rotMap > 0 ? -y : y;
			up[1] = rotMap > 0 ? x : -x;
		}
		f[kExtra + 8] = up[0], f[kExtra + 9] = up[1], f[kExtra + 10] = up[2];
		f[kExtra + 7] = std::clamp(r.bounce, 0.0F, 2.0F);
		const int nl = std::clamp(r.liftCount, 0, kMaxLifts);
		f[kLift] = static_cast<float>(nl);
		f[kLift + 1] = std::max(0.0F, r.liftStops);
		for (int k = 0; k < nl; ++k) {
			const auto& l = r.lifts[static_cast<std::size_t>(k)];
			float*      o = f + kLift + 4 + k * kLiftStride;
			float p[3]{ l.pos[0], l.pos[1], l.pos[2] }, d[3]{ l.dir[0], l.dir[1], l.dir[2] };
			if (rotMap != 0) {
				const float px = p[0], py = p[1], dx = d[0], dy = d[1];
				p[0] = rotMap > 0 ? -py : py, p[1] = rotMap > 0 ? px : -px;
				d[0] = rotMap > 0 ? -dy : dy, d[1] = rotMap > 0 ? dx : -dx;
			}
			for (int e = 0; e < 3; ++e) o[e] = p[e], o[3 + e] = d[e];
			o[6] = l.cosOuter, o[7] = l.cosInner, o[8] = l.reach;
		}
		std::memcpy(texels, f, sizeof(f));  // little-endian, the byte order the shader reassembles
	}
}
