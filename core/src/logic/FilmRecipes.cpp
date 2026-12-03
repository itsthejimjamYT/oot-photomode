#include "FilmRecipes.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace pm::film
{
	namespace
	{
		constexpr float kLuma[3]{ 0.2126F, 0.7152F, 0.0722F };
		float           Dot(const std::array<float, 3>& a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
		float           TriV(Tri t) { return t == Tri::Off ? 0.0F : t == Tri::Weak ? 0.5F : 1.0F; }
		float           DrV(Dr d)
		{
			static constexpr float k[]{ 0.00F, 0.35F, 0.70F, 0.85F, 1.00F };
			return k[static_cast<int>(d)];
		}
		struct SplitTone
		{
			float s[3], h[3];
		};
		const SplitTone& SplitOf(Split s)
		{
			static const SplitTone k[]{
				{ { 0, 0, 0 }, { 0, 0, 0 } },
				{ { -0.076F, 0.012F, 0.074F }, { 0.126F, 0.034F, -0.120F } },
				{ { 0.120F, 0.030F, -0.120F }, { -0.095F, 0.014F, 0.092F } },
				{ { -0.050F, -0.018F, 0.100F }, { 0.090F, 0.034F, -0.066F } },
				{ { -0.078F, -0.034F, 0.122F }, { 0.128F, 0.074F, -0.096F } },
				{ { 0.082F, 0.016F, -0.066F }, { 0.118F, 0.074F, -0.044F } },
			};
			return k[static_cast<int>(s)];
		}
		float Smooth(float e0, float e1, float x)
		{
			const float t = std::clamp((x - e0) / (e1 - e0), 0.0F, 1.0F);
			return t * t * (3 - 2 * t);
		}
		std::array<float, 3> Mix(const std::array<float, 3>& a, const std::array<float, 3>& b, float t)
		{
			return { a[0] + (b[0] - a[0]) * t, a[1] + (b[1] - a[1]) * t, a[2] + (b[2] - a[2]) * t };
		}
		std::array<float, 3> Sat(const std::array<float, 3>& g, float s)
		{
			const float l = Dot(g, kLuma);
			return Mix({ l, l, l }, g, s);
		}
	}

	const std::vector<Base>& Bases()
	{
		static const std::vector<Base> k{
			{ "Standard", 1.00F, 0.50F, 1.00F, false, { 1.000F, 1.000F, 1.000F } },
			{ "Soft", 0.94F, 0.48F, 0.92F, false, { 1.010F, 1.000F, 0.996F } },
			{ "Muted Chrome", 0.90F, 0.44F, 0.74F, false, { 0.990F, 1.000F, 1.030F } },
			{ "Classic Negative", 0.98F, 0.46F, 0.90F, false, { 1.025F, 0.995F, 0.985F } },
			{ "Warm Negative", 0.90F, 0.46F, 0.86F, false, { 1.045F, 1.000F, 0.930F } },
			{ "Natural Negative", 1.03F, 0.50F, 1.02F, false, { 1.000F, 1.000F, 1.000F } },
			{ "Portrait Negative", 0.88F, 0.47F, 0.90F, false, { 1.010F, 1.000F, 1.005F } },
			{ "Cine Flat", 0.82F, 0.46F, 0.72F, false, { 1.010F, 1.000F, 1.012F } },
			{ "Vivid Slide", 1.16F, 0.50F, 1.35F, false, { 1.000F, 1.000F, 1.010F } },
			{ "Fine B&W", 1.08F, 0.50F, 0.00F, true, { 1.000F, 1.000F, 1.000F } },
			{ "Monochrome", 1.00F, 0.50F, 0.00F, true, { 1.000F, 1.000F, 1.000F } },
		};
		return k;
	}

	const std::vector<Recipe>& Recipes()
	{
		using T = Tri;
		using D = Dr;
		enum B { STANDARD, SOFT, MUTED_CHROME, CLASSIC_NEG, WARM_NEG, NATURAL_NEG, PORTRAIT_NEG, CINE_FLAT, VIVID_SLIDE, BW_FINE, MONOCHROME };
		static const std::vector<Recipe> k{
			{ "Standard", STANDARD, D::Standard, 0, 0, 0, 0, T::Off, T::Off, 0, 0, T::Off, false, 0, 0, Split::Off, T::Off, 0.0F },
			// classic photographic looks
			{ "Standard Slide", STANDARD, D::Standard, 0, 0, 1, 0, T::Weak, T::Off, 0, 0, T::Off, false, 0.00F, 0 },
			{ "Muted Chrome", MUTED_CHROME, D::Extended, -1, 1, -1, -1, T::Off, T::Weak, 0, 1, T::Off, false, 0.02F, 0 },
			{ "Portrait Neg 400", WARM_NEG, D::Wide, -1.5F, -0.5F, 1, -2, T::Weak, T::Off, 2, -2, T::Weak, false, 0.015F, 0 },
			{ "Warm Gold", WARM_NEG, D::Extended, -1, 0, 2, -1, T::Weak, T::Off, 4, -4, T::Weak, false, 0.010F, 0 },
			{ "Cool Slide", STANDARD, D::Standard, 0, 0.5F, 2, 0, T::Weak, T::Weak, -1, 1, T::Off, false, 0.00F, 0 },
			{ "Vivid Slide", VIVID_SLIDE, D::Standard, 0.5F, 1, 3, 1, T::Strong, T::Weak, 0, 1, T::Off, false, 0.00F, 0 },
			{ "Tungsten Night", CLASSIC_NEG, D::Wide, -1, -0.5F, 1, -1, T::Weak, T::Strong, -2, 3, T::Weak, false, 0.020F, 0 },
			{ "Teal & Orange", MUTED_CHROME, D::Extended, -1, 1, -1, -1, T::Weak, T::Off, 0, 0, T::Off, false, 0.015F, 0, Split::TealOrange, T::Strong },
			{ "Bleach Bypass", PORTRAIT_NEG, D::Extended, 2, 2, -3, 2, T::Off, T::Off, 0, 0, T::Weak, false, 0.00F, 0 },
			{ "Faded", MUTED_CHROME, D::PrioritySoft, -2, -1, -1, -3, T::Off, T::Off, 1, -1, T::Weak, false, 0.080F, 0 },
			{ "Fine B&W", BW_FINE, D::Extended, 0, 1, 0, 1, T::Off, T::Off, 0, 0, T::Weak, false, 0.020F, 0 },
			{ "Noir B&W", MONOCHROME, D::Standard, 2, 3, 0, 2, T::Off, T::Off, 0, 0, T::Off, false, 0.00F, -2 },
			// extra community-style looks
			{ "Portrait Neg 800", MUTED_CHROME, D::Wide, -2, -0.5F, 3, -3, T::Strong, T::Off, -1, -3, T::Strong, true, 0.03F, 0 },
			{ "Punchy Gold", MUTED_CHROME, D::Wide, -1.5F, 0.5F, 3, -2, T::Weak, T::Off, 4, -5, T::Strong, false, 0.02F, 0 },
			{ "Symmetrical Pastel", MUTED_CHROME, D::PriorityStrong, 0, 0, 4, -3, T::Off, T::Weak, 6, -8, T::Weak, false, 0.02F, 0 },
			{ "1970's Summer", WARM_NEG, D::Wide, -2, -0.5F, -2, -3, T::Strong, T::Strong, -1, -4, T::Off, false, 0.03F, 0 },
			{ "Gentle Natural", NATURAL_NEG, D::Wide, -1, 0, 0, 0, T::Strong, T::Weak, 0, 0, T::Weak, false, 0.01F, 0 },
			{ "Moonlit Blue", CINE_FLAT, D::Wide, -1.5F, 1, -2, 0, T::Off, T::Weak, -3, 5, T::Off, false, 0.02F, 0, Split::BlueGold, T::Weak },
			{ "Autumn Copper", CLASSIC_NEG, D::Extended, -0.5F, 1, 2, 1, T::Strong, T::Off, 4, -3, T::Weak, false, 0.01F, 0, Split::Sepia, T::Weak },
			{ "Soft Daylight", SOFT, D::Wide, -2, -1, 0, -1, T::Off, T::Off, 1, 1, T::Off, false, 0.01F, 0 },
		};
		return k;
	}

	// blit.fsh applyGrade, line for line
	std::array<float, 3> Grade(const Recipe& r, float strengthIn, std::array<float, 3> c)
	{
		const Base& b = Bases()[static_cast<std::size_t>(std::clamp(r.base, 0, static_cast<int>(Bases().size()) - 1))];
		float       strength = r.strength * std::max(0.0F, strengthIn);
		if (b.mono) strength = std::min(strength, 1.0F);
		if (strength <= 0.001F) return c;
		std::array<float, 3> g = c;

		// film-sim base: contrast about a pivot, base saturation, colour cast
		for (auto& v : g) v = std::max((v - b.pivot) * b.contrast + b.pivot, 0.0F);
		g = Sat(g, b.sat);
		for (int i = 0; i < 3; ++i) g[static_cast<std::size_t>(i)] *= b.tint[i];

		// monochrome + warm/cool toning
		if (b.mono) {
			const float y = g[0] * 0.30F + g[1] * 0.59F + g[2] * 0.11F;
			const float warm = static_cast<float>(r.monoToneWarm) * 0.018F;
			g = { y + warm, y + warm * 0.10F, y - warm };
		}

		// highlight / shadow tone
		{
			const float l = Dot(g, kLuma);
			const float wHi = Smooth(0.42F, 0.98F, l), wLo = 1.0F - Smooth(0.04F, 0.55F, l);
			std::array<float, 3> hi{}, lo{};
			for (int i = 0; i < 3; ++i) hi[static_cast<std::size_t>(i)] = std::max((g[static_cast<std::size_t>(i)] - 0.72F) * (1.0F + r.highlight * 0.10F) + 0.72F, 0.0F);
			g = Mix(g, hi, wHi);
			for (int i = 0; i < 3; ++i) lo[static_cast<std::size_t>(i)] = std::max((g[static_cast<std::size_t>(i)] - 0.24F) * (1.0F + r.shadow * 0.10F) + 0.24F, 0.0F);
			g = Mix(g, lo, wLo);
		}

		// colour (saturation offset)
		g = Sat(g, std::max(1.0F + static_cast<float>(r.color) * 0.085F, 0.0F));

		// colour chrome / FX blue
		{
			const float mx = std::max({ g[0], g[1], g[2] }), mn = std::min({ g[0], g[1], g[2] });
			const float hsvS = (mx - mn) / std::max(mx, 1e-4F);
			float       k = TriV(r.chrome) * Smooth(0.30F, 0.90F, hsvS) * 0.28F;
			if (g[2] >= g[0] && g[2] >= g[1]) k += TriV(r.fxBlue) * Smooth(0.20F, 0.85F, hsvS) * 0.34F;
			g = Sat(g, 1.0F + k);
			for (auto& v : g) v *= 1.0F - k * 0.20F;
		}

		// WB shift (red / blue grid)
		{
			const float wr = static_cast<float>(r.wbR), wb = static_cast<float>(r.wbB);
			g[0] *= 1.0F + wr * 0.013F - wb * 0.004F;
			g[1] *= 1.0F - wr * 0.004F - wb * 0.004F;
			g[2] *= 1.0F + wb * 0.013F - wr * 0.004F;
		}

		// dynamic range: pull the highlights down, lift the toe a hair
		{
			const float dr = DrV(r.dr);
			const float knee = 0.84F + (0.58F - 0.84F) * dr;
			for (auto& v : g) {
				const float over = std::max(v - knee, 0.0F);
				v = std::min(v, knee) + over / (1.0F + over / std::max(1.0F - knee, 0.05F));
			}
			const float lift = dr * 0.018F * (1.0F - Smooth(0.0F, 0.35F, Dot(g, kLuma)));
			for (auto& v : g) v += lift;
		}

		// split tone
		{
			const float amt = r.split == Split::Off ? 0.0F : TriV(r.splitAmt);
			if (amt > 0.001F) {
				const auto& st = SplitOf(r.split);
				const float t = std::clamp(Dot(g, kLuma) * 1.35F + 0.04F, 0.0F, 1.0F);
				std::array<float, 3> off{};
				for (int i = 0; i < 3; ++i) off[static_cast<std::size_t>(i)] = (st.s[i] + (st.h[i] - st.s[i]) * t) * amt;
				const float ol = Dot(off, kLuma);
				for (int i = 0; i < 3; ++i) g[static_cast<std::size_t>(i)] = std::max(g[static_cast<std::size_t>(i)] + off[static_cast<std::size_t>(i)] - ol, 0.0F);
			}
		}

		// fade (matte black lift)
		for (auto& v : g) v = v * (1.0F - r.fade) + r.fade;

		for (int i = 0; i < 3; ++i) g[static_cast<std::size_t>(i)] = std::max(g[static_cast<std::size_t>(i)], 0.0F);
		return Mix(c, g, strength);
	}

	bool Adjustments::HasColorAdjustments() const
	{
		const auto nonzero = [](const auto& row) { return std::ranges::any_of(row, [](int v) { return v != 0; }); };
		return highlights || shadows || saturation || warmth || exposure || contrast || whites || blacks ||
			tint || vibrance || basicHighlights || basicShadows || temperature || basicSaturation || calibrationTint ||
			nonzero(curve) || !pointCurve.empty() || nonzero(gradeAmount) || nonzero(gradeLuminance) ||
			std::ranges::any_of(mixer, nonzero) || std::ranges::any_of(calibration, nonzero);
	}

	float ToneCurve(const std::array<int, 4>& points, float input)
	{
		const float t = std::clamp(input, 0.0F, 1.0F) * 3.0F;
		const int index = std::min(static_cast<int>(t), 2);
		return input + std::lerp(float(points[index]), float(points[index + 1]), Smooth(0, 1, t - index)) * kToneCurveOffset;
	}

	float PointCurve(std::span<const CurvePoint> points, float input)
	{
		if (points.empty()) return input;
		const float position = std::clamp(input, 0.0F, 1.0F) * kCurveUnits;
		const auto next = std::ranges::upper_bound(points, position, {}, &CurvePoint::x);
		const CurvePoint left = next == points.begin() ? CurvePoint{ 0, 0 } : *std::prev(next);
		const CurvePoint right = next == points.end() ? CurvePoint{ kCurveUnits, kCurveUnits } : *next;
		if (right.x == left.x) return left.y / static_cast<float>(kCurveUnits);
		const float amount = Smooth(0, 1, (position - left.x) / (right.x - left.x));
		return input + std::lerp(float(left.y - left.x), float(right.y - right.x), amount) / kCurveUnits;
	}

	std::string EncodePointCurve(std::span<const CurvePoint> points)
	{
		if (points.empty()) return "linear";
		std::string text;
		for (const auto& point : points) {
			if (!text.empty()) text += ',';
			text += std::to_string(point.x) + ':' + std::to_string(point.y);
		}
		return text;
	}

	std::optional<std::vector<CurvePoint>> DecodePointCurve(std::string_view text)
	{
		std::vector<CurvePoint> points;
		if (text == "linear") return points;
		const auto parse = [](std::string_view value, int& out) {
			const auto end = value.data() + value.size();
			const auto result = std::from_chars(value.data(), end, out);
			return result.ec == std::errc{} && result.ptr == end && out >= 0 && out <= kCurveUnits;
		};
		while (!text.empty()) {
			const auto comma = text.find(',');
			const auto pair = text.substr(0, comma);
			const auto colon = pair.find(':');
			CurvePoint point{};
			if (colon == std::string_view::npos || !parse(pair.substr(0, colon), point.x) || !parse(pair.substr(colon + 1), point.y) ||
				points.size() >= kMaxCurvePoints || (!points.empty() && point.x <= points.back().x)) return std::nullopt;
			points.push_back(point);
			if (comma == std::string_view::npos) return points;
			text.remove_prefix(comma + 1);
		}
		return std::nullopt;
	}

	std::optional<Lut3D> ReadCube(std::istream& input)
	{
		Lut3D cube;
		std::size_t count = 0;
		bool domainMin = false, domainMax = false;
		const auto triplet = [](std::istream& row, std::array<float, 3>& values) {
			std::string extra;
			return (row >> values[0] >> values[1] >> values[2]) && !(row >> extra) &&
				std::ranges::all_of(values, [](float v) { return std::isfinite(v) && std::abs(v) <= 10000.0F; });
		};
		for (std::string line; std::getline(input, line);) {
			if (line.starts_with("\xEF\xBB\xBF")) line.erase(0, 3);
			if (const auto comment = line.find('#'); comment != std::string::npos) line.resize(comment);
			std::istringstream row(line);
			row.imbue(std::locale::classic());
			std::string key, extra;
			if (!(row >> key)) continue;
			if (key == "TITLE" && cube.colors.empty()) continue;
			if (key == "LUT_3D_SIZE" && !cube.size) {
				if (!(row >> cube.size) || cube.size < 2 || cube.size > 65 || (row >> extra)) return {};
				count = static_cast<std::size_t>(cube.size) * cube.size * cube.size;
				cube.colors.reserve(count);
			} else if (key == "DOMAIN_MIN" && !domainMin && cube.colors.empty()) {
				if (!triplet(row, cube.minimum)) return {};
				domainMin = true;
			} else if (key == "DOMAIN_MAX" && !domainMax && cube.colors.empty()) {
				if (!triplet(row, cube.maximum)) return {};
				domainMax = true;
			} else if (key == "LUT_3D_INPUT_RANGE" && !domainMin && !domainMax && cube.colors.empty()) {
				float low, high;
				if (!(row >> low >> high) || (row >> extra) || !std::isfinite(low) || !std::isfinite(high) ||
					std::abs(low) > 10000.0F || std::abs(high) > 10000.0F) return {};
				cube.minimum.fill(low);
				cube.maximum.fill(high);
				domainMin = domainMax = true;
			} else {
				std::array<float, 3> values;
				row.clear();
				row.seekg(0);
				if (cube.colors.size() >= count || !triplet(row, values)) return {};
				cube.colors.push_back(values);
			}
		}
		if (input.bad() || !count || cube.colors.size() != count) return {};
		for (int i = 0; i < 3; ++i) if (cube.maximum[i] <= cube.minimum[i]) return {};
		return cube;
	}

	std::string EncodeCube(const Lut3D& cube)
	{
		std::ostringstream out;
		out.imbue(std::locale::classic());
		out << std::setprecision(std::numeric_limits<float>::max_digits10);
		const auto write = [&](const auto& rgb) { out << rgb[0] << ' ' << rgb[1] << ' ' << rgb[2] << '|'; };
		out << "LUT_3D_SIZE " << cube.size << "|DOMAIN_MIN ";
		write(cube.minimum);
		out << "DOMAIN_MAX ";
		write(cube.maximum);
		for (const auto& values : cube.colors) write(values);
		return out.str();
	}

	std::optional<Lut3D> DecodeCube(std::string_view data)
	{
		if (data.size() > kMaxCubeBytes) return {};
		std::string lines(data);
		std::ranges::replace(lines, '|', '\n');
		std::istringstream input(std::move(lines));
		return ReadCube(input);
	}

	std::array<float, 3> Lut3D::Sample(std::array<float, 3> color) const
	{
		std::array<int, 3> low, high;
		std::array<float, 3> fraction;
		for (int i = 0; i < 3; ++i) {
			const float coordinate = std::clamp((color[i] - minimum[i]) / (maximum[i] - minimum[i]), 0.0F, 1.0F) * (size - 1);
			low[i] = static_cast<int>(coordinate);
			high[i] = std::min(low[i] + 1, size - 1);
			fraction[i] = coordinate - low[i];
		}
		const auto at = [&](int r, int g, int b) -> const auto& { return colors[(static_cast<std::size_t>(b) * size + g) * size + r]; };
		const auto slice = [&](int b) {
			return Mix(Mix(at(low[0], low[1], b), at(high[0], low[1], b), fraction[0]),
				Mix(at(low[0], high[1], b), at(high[0], high[1], b), fraction[0]), fraction[1]);
		};
		return Mix(slice(low[2]), slice(high[2]), fraction[2]);
	}

	namespace
	{
		using Color = std::array<float, 3>;

		Color HueColor(float degrees, float saturation, float lightness)
		{
			const float hue = degrees / 360.0F;
			const float amplitude = saturation * std::min(lightness, 1.0F - lightness);
			const auto component = [&](float offset) {
				const float k = std::fmod(offset + 12.0F * (hue - std::floor(hue)), 12.0F);
				return lightness - amplitude * std::max(-1.0F, std::min({ k - 3.0F, 9.0F - k, 1.0F }));
			};
			return { component(0), component(8), component(4) };
		}

		float HueOf(const Color& v, float maxChannel, float chroma)
		{
			const float sector = maxChannel == v[0] ? (v[1] - v[2]) / chroma :
				maxChannel == v[1] ? 2.0F + (v[2] - v[0]) / chroma : 4.0F + (v[0] - v[1]) / chroma;
			return std::fmod(sector * 60.0F + 360.0F, 360.0F);
		}

		float MaskWeight(const Color& source, const Adjustments& a)
		{
			float distance, colorWeight = 1.0F;
			if (a.mask == static_cast<int>(Mask::Hue)) {
				const auto [min, max] = std::ranges::minmax_element(source);
				const float chroma = *max - *min;
				colorWeight = Smooth(0.015F, 0.15F, chroma);
				distance = chroma > 0.0001F ? std::abs(std::remainder(HueOf(source, *max, chroma) - a.maskHue, 360.0F)) / 180.0F : 1.0F;
			} else {
				distance = std::abs(Dot(source, kLuma) - a.maskLightness / 100.0F);
			}
			const float edge = a.maskWidth / 100.0F;
			const float weight = (1.0F - Smooth(edge, edge + std::max(0.001F, a.maskFeather / 100.0F), distance)) * colorWeight;
			return a.maskInvert ? 1.0F - weight : weight;
		}

		Color MixHueRanges(Color v, const Adjustments& a)
		{
			const auto [mn, mx] = std::ranges::minmax_element(v);
			const float chroma = *mx - *mn, light = (*mx + *mn) * 0.5F;
			if (chroma < 0.0001F) return v;
			const float hue = HueOf(v, *mx, chroma);
			const auto after = std::ranges::upper_bound(kMixerHues, hue);
			const std::size_t left = static_cast<std::size_t>(after - kMixerHues.begin() - 1);
			const std::size_t right = (left + 1) % kMixerHues.size();
			const float start = kMixerHues[left], end = right ? kMixerHues[right] : 360.0F;
			const float f = Smooth(start, end, hue);
			const auto setting = [&](int slot) { return std::lerp(float(a.mixer[left][slot]), float(a.mixer[right][slot]), f); };
			const float sat = std::min(1.0F, chroma / std::max(0.0001F, 1.0F - std::abs(2.0F * light - 1.0F)));
			return HueColor(hue + setting(0) * 0.6F, std::clamp(sat * (1.0F + setting(1) / 100.0F), 0.0F, 1.0F),
				std::clamp(light + setting(2) * 0.0035F * sat, 0.0F, 1.0F));
		}
	}

	std::vector<std::uint8_t> BakeLut(const Recipe& r, float strength, int n, const Adjustments& a, const Lut3D* cube)
	{
		if (n < 2) return {};
		const float highlights = a.highlights + a.basicHighlights / 20.0F;
		const float shadows = a.shadows + a.basicShadows / 20.0F;
		const float saturation = a.saturation + a.basicSaturation / 20.0F;
		const float warmth = a.warmth + a.temperature / 20.0F;
		const bool legacy = highlights || shadows || saturation || warmth;
		const bool mixing = std::ranges::any_of(a.mixer, [](const auto& row) { return row[0] || row[1] || row[2]; });
		const bool grading = a.gradeAmount[0] || a.gradeAmount[1] || a.gradeAmount[2] ||
			std::ranges::any_of(a.gradeLuminance, [](int value) { return value != 0; });
		const bool calibrated = std::ranges::any_of(a.calibration, [](const auto& row) { return row[0] || row[1] || row[2]; });
		std::array<Color, 3> primaries, tints;
		for (int i = 0; i < 3; ++i) {
			primaries[i] = HueColor(120.0F * i + a.calibration[i][0] * 0.45F, 1.0F, 0.5F);
			primaries[i] = Sat(primaries[i], 1.0F + a.calibration[i][1] / 100.0F);
			for (float& value : primaries[i]) value *= 1.0F + a.calibration[i][2] * 0.005F;
			tints[i] = HueColor(float(a.gradeHue[i]), 1.0F, 0.5F);
			const float neutral = Dot(tints[i], kLuma);
			for (float& value : tints[i]) value = (value - neutral) * (a.gradeAmount[i] * 0.003F);
		}
		const float exposure = std::exp2(a.exposure * 0.025F);
		const auto expose = [exposure](float v) {
			const float magnitude = std::abs(v);
			const float linear = magnitude <= 0.04045F ? magnitude / 12.92F : std::pow((magnitude + 0.055F) / 1.055F, 2.4F);
			const float high = linear * exposure;
			return std::copysign(high <= 0.0031308F ? high * 12.92F : 1.055F * std::pow(high, 1.0F / 2.4F) - 0.055F, v);
		};
		const float contrast = 1.0F + a.contrast * 0.008F;
		const bool tone = a.exposure || a.contrast || a.whites || a.blacks || a.tint || a.calibrationTint || !a.pointCurve.empty() ||
			std::ranges::any_of(a.curve, [](int v) { return v != 0; });
		const float scale = 1.0F / (n - 1);
		std::vector<std::uint8_t> out(static_cast<std::size_t>(n) * n * n * 4);
		for (int bl = 0; bl < n; ++bl)
			for (int gr = 0; gr < n; ++gr)
				for (int rd = 0; rd < n; ++rd) {
					const Color source{ rd * scale, gr * scale, bl * scale };
					const auto base = Grade(r, strength, source);
					auto v = base;
					if (legacy) {
						const float y = Dot(v, kLuma);
						const float lift = 0.04F * (highlights * Smooth(0.4F, 1.0F, y) * (1.0F - std::min(y, 1.0F)) +
							shadows * (1.0F - Smooth(0.0F, 0.65F, y)) * (0.12F + y));
						v = Sat(v, std::max(0.0F, 1.0F + 0.12F * saturation));
						const float warm = 0.055F * warmth;
						v = { v[0] * (1.0F + warm) + lift, v[1] + lift, v[2] * (1.0F - warm) + lift };
					}
					if (calibrated) {
						const float gray = std::ranges::min(v);
						Color mixed{ gray, gray, gray };
						for (int primary = 0; primary < 3; ++primary)
							for (int channel = 0; channel < 3; ++channel)
								mixed[channel] += (v[primary] - gray) * primaries[primary][channel];
						v = mixed;
					}
					if (tone) {
						for (float& value : v) {
							if (a.exposure) value = expose(value);
							value = (value - 0.45F) * contrast + 0.45F;
						}
						const float y = Dot(v, kLuma);
						const float lift = PointCurve(a.pointCurve, ToneCurve(a.curve, y)) - y;
						const float endpoint = (a.whites * Smooth(0.45F, 1.0F, y) + a.blacks * (1.0F - Smooth(0, 0.55F, y))) * 0.0025F;
						const float tint = a.tint * 0.0018F * std::clamp(y, 0.0F, 1.0F) +
							a.calibrationTint * 0.001F * (1.0F - Smooth(0.0F, 0.55F, y)) * std::clamp(y * 4.0F, 0.0F, 1.0F);
						v[0] += lift + endpoint + tint;
						v[1] += lift + endpoint - tint;
						v[2] += lift + endpoint + tint;
					}
					if (a.vibrance) v = Sat(v, 1.0F + a.vibrance * 0.01F *
						(1.0F - std::clamp(std::ranges::max(v) - std::ranges::min(v), 0.0F, 1.0F)));
					if (mixing) {
						for (float& value : v) value = std::clamp(value, 0.0F, 1.0F);
						v = MixHueRanges(v, a);
					}
					if (grading) {
						const float y = Dot(v, kLuma) + a.gradeBalance * 0.003F;
						const float low = 1.0F - Smooth(0.05F, 0.5F, y), high = Smooth(0.5F, 0.95F, y);
						const float mid = 1.0F - low - high;
						const float lift = (a.gradeLuminance[0] * low + a.gradeLuminance[1] * mid + a.gradeLuminance[2] * high) * 0.002F;
						for (int i = 0; i < 3; ++i) v[i] += lift + tints[0][i] * low + tints[1][i] * mid + tints[2][i] * high;
					}
					if (cube && a.lutAmount > 0) v = Mix(v, cube->Sample(v), a.lutAmount / 100.0F);
					if (a.mask == static_cast<int>(Mask::Luminance) || a.mask == static_cast<int>(Mask::Hue))
						v = Mix(base, v, MaskWeight(source, a));
					const std::size_t o = (static_cast<std::size_t>(gr) * n * n + static_cast<std::size_t>(bl) * n + rd) * 4;
					for (int i = 0; i < 3; ++i) out[o + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(std::lround(std::clamp(v[static_cast<std::size_t>(i)], 0.0F, 1.0F) * 255.0F));
					out[o + 3] = 255;
				}
		// The first texels' unused alpha channel carries the spatial grade mask on every renderer.
		if (SpatialMask(a.mask) && n >= 4) {
			const std::array mask{ a.mask, a.maskStartX, a.maskStartY, a.maskEndX, a.maskEndY, a.maskFeather, a.maskInvert };
			for (std::size_t i = 0; i < mask.size(); ++i) {
				const int value = std::clamp(mask[i], 0, kCurveUnits);
				out[i * 8 + 3] = static_cast<std::uint8_t>(value & 255);
				out[i * 8 + 7] = static_cast<std::uint8_t>(value >> 8);
			}
		}
		return out;
	}

	float GrainBoost(const Recipe& r) { return r.grain == Tri::Off ? 0.0F : r.grain == Tri::Weak ? 0.35F : 0.75F; }
}
