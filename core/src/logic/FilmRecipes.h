#pragma once
// Film recipes, ported from the user's Realistic Digital Camera mod (client/FilmParams.java + blit.fsh applyGrade, MIT,
// their own work). A recipe = a film-simulation base (contrast/pivot/saturation + colour cast) plus per-recipe knobs
// (dynamic range, highlight/shadow tone, colour, clarity, colour chrome, FX blue, WB shift, grain, fade, split tone).
// The colour part is a pure function of the pixel's display (sRGB-encoded) colour, so it is baked into a lookup table
// on the CPU; clarity (local contrast) and grain stay in the shader.
#include <array>
#include <cstdint>
#include <istream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pm::film
{
	struct Base
	{
		std::string_view label;
		float            contrast, pivot, sat;
		bool             mono;
		float            tint[3];
	};

	enum class Tri : int { Off, Weak, Strong };
	enum class Dr : int { Standard, Extended, Wide, PrioritySoft, PriorityStrong };
	enum class Split : int { Off, TealOrange, OrangeTeal, CoolWarm, BlueGold, Sepia };
	enum class Mask : int { FullFrame, Luminance, Hue, Radial, LinearGradient };
	constexpr bool SpatialMask(int mask) { return mask == static_cast<int>(Mask::Radial) || mask == static_cast<int>(Mask::LinearGradient); }
	struct CurvePoint { int x, y; bool operator==(const CurvePoint&) const = default; };
	inline constexpr int kCurveUnits = 1000;
	inline constexpr std::size_t kMaxCurvePoints = 32;
	float PointCurve(std::span<const CurvePoint> points, float input);
	std::string EncodePointCurve(std::span<const CurvePoint> points);
	std::optional<std::vector<CurvePoint>> DecodePointCurve(std::string_view text);

	struct Recipe
	{
		std::string_view name;
		int              base;  // index into Bases()
		Dr               dr;
		float            highlight, shadow;
		int              color, clarity;
		Tri              chrome, fxBlue;
		int              wbR, wbB;
		Tri              grain;
		bool             grainLarge;
		float            fade;
		int              monoToneWarm;
		Split            split = Split::Off;
		Tri              splitAmt = Tri::Off;
		float            strength = 1.0F;  // 0 = the clean image (Standard)
	};

	struct Adjustments
	{
		int highlights = 0, shadows = 0, saturation = 0, warmth = 0, clarity = 0;  // -5 .. 5
		int exposure = 0, contrast = 0, whites = 0, blacks = 0, tint = 0, vibrance = 0;
		int basicHighlights = 0, basicShadows = 0, temperature = 0, basicSaturation = 0, basicClarity = 0;
		int calibrationTint = 0;
		std::array<int, 4> curve{};
		std::vector<CurvePoint> pointCurve;
		// Hue, saturation, luminance per HSL range and per RGB primary.
		std::array<std::array<int, 3>, 8> mixer{};
		std::array<std::array<int, 3>, 3> calibration{};
		std::array<int, 3> gradeHue{}, gradeAmount{}, gradeLuminance{};
		int gradeBalance = 0;
		int lutAmount = 100;
		int mask = static_cast<int>(Mask::FullFrame);
		int maskLightness = 50, maskHue = 0, maskWidth = 25, maskFeather = 20, maskInvert = 0;
		int maskStartX = 500, maskStartY = 500, maskEndX = 760, maskEndY = 730;

		[[nodiscard]] bool HasColorAdjustments() const;
		bool operator==(const Adjustments&) const = default;
	};
	inline constexpr float kToneCurveOffset = 0.0025F;
	float ToneCurve(const std::array<int, 4>& points, float input);

	inline constexpr std::array<float, 8> kMixerHues{ 0, 30, 60, 120, 180, 240, 275, 320 };

	struct Lut3D
	{
		int size = 0;
		std::array<float, 3> minimum{}, maximum{ 1, 1, 1 };
		std::vector<std::array<float, 3>> colors;

		std::array<float, 3> Sample(std::array<float, 3> color) const;
	};

	inline constexpr std::uintmax_t kMaxCubeBytes = 16U * 1024U * 1024U;
	std::optional<Lut3D> ReadCube(std::istream& input);
	std::string EncodeCube(const Lut3D& cube);
	std::optional<Lut3D> DecodeCube(std::string_view data);

	const std::vector<Base>&   Bases();
	const std::vector<Recipe>& Recipes();

	// The recipe's colour grade of one display-referred colour (0..1 per channel), at `strength` (0..1+).
	std::array<float, 3> Grade(const Recipe& r, float strength, std::array<float, 3> c);

	// A 2D strip lookup table: n slices of n x n side by side (width n*n, height n), RGBA8. Slice index = blue; within a
	// slice x = red, y = green. The shader samples two slices and blends (manual trilinear).
	std::vector<std::uint8_t> BakeLut(const Recipe& r, float strength, int n = 33, const Adjustments& adjustments = {}, const Lut3D* cube = nullptr);

	// Grain the recipe adds (0..1, used as a floor under the ISO grain) and whether its cells are large.
	float GrainBoost(const Recipe& r);
}
