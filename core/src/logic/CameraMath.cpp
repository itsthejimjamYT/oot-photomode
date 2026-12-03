#include "CameraMath.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <numbers>

namespace pm
{
	namespace
	{
		constexpr auto kSensors = std::to_array<SensorFormat>({
			{ "full_frame", "Full frame (36 x 24)", 36.0, 24.0 },
			{ "apsc", "APS-C Nikon/Sony/Fuji (23.5 x 15.6)", 23.5, 15.6 },
			{ "apsc_canon", "APS-C Canon (22.3 x 14.9)", 22.3, 14.9 },
			{ "mft", "Micro Four Thirds (17.3 x 13)", 17.3, 13.0 },
			{ "super35", "Super 35 (24.89 x 18.66)", 24.89, 18.66 },
			{ "medium_format", "Medium format 44 x 33", 43.8, 32.9 },
			{ "one_inch", "1-inch (13.2 x 8.8)", 13.2, 8.8 },
		});

		constexpr auto kFocals = std::to_array<double>(
			{ 8, 10, 12, 14, 16, 18, 20, 24, 28, 35, 40, 50, 58, 65, 85, 100, 105, 135, 150, 200, 300, 400, 500, 600, 800 });

		constexpr double kDeg = 180.0 / std::numbers::pi;
	}

	std::span<const SensorFormat> SensorFormats() { return kSensors; }

	const SensorFormat* FindSensor(std::string_view a_id)
	{
		for (const auto& s : kSensors) {
			if (s.id.size() != a_id.size()) continue;
			bool eq = true;
			for (std::size_t i = 0; i < a_id.size() && eq; ++i) {
				eq = std::tolower(static_cast<unsigned char>(s.id[i])) == std::tolower(static_cast<unsigned char>(a_id[i]));
			}
			if (eq) return &s;
		}
		return nullptr;
	}

	double HorizontalFovDeg(double w, double f) { return 2.0 * std::atan(w / (2.0 * f)) * kDeg; }
	double FocalForHorizontalFov(double w, double hfov) { return w / (2.0 * std::tan(hfov / kDeg / 2.0)); }

	double VerticalFovFromHorizontal(double hfov, double aspect)
	{
		return 2.0 * std::atan(std::tan(hfov / kDeg / 2.0) / aspect) * kDeg;
	}

	double HorizontalFovFromVertical(double vfov, double aspect)
	{
		return 2.0 * std::atan(std::tan(vfov / kDeg / 2.0) * aspect) * kDeg;
	}

	double CropFactor(const SensorFormat& s) { return kFullFrameDiagonalMm / std::hypot(s.widthMm, s.heightMm); }
	double ApertureDiameterMm(double f, double n) { return f / n; }

	double Ev100(double n, double t, double iso) { return std::log2(n * n / t) - std::log2(iso / 100.0); }

	double NextFocalLength(double cur, int dir)
	{
		constexpr double eps = 0.01;
		if (dir > 0) {
			for (double f : kFocals) {
				if (f > cur + eps) return f;
			}
			return cur * 1.25;
		}
		for (auto it = kFocals.rbegin(); it != kFocals.rend(); ++it) {
			if (*it < cur - eps) return *it;
		}
		return std::max(1.0, cur / 1.25);
	}

	std::optional<double> ParseShutter(std::string_view t)
	{
		while (!t.empty() && std::isspace(static_cast<unsigned char>(t.front()))) t.remove_prefix(1);
		while (!t.empty() && std::isspace(static_cast<unsigned char>(t.back()))) t.remove_suffix(1);
		if (!t.empty() && (t.back() == 's' || t.back() == 'S')) t.remove_suffix(1);
		if (t.empty()) return std::nullopt;

		auto num = [](std::string_view s) -> std::optional<double> {
			double     d = 0;
			const auto r = std::from_chars(s.data(), s.data() + s.size(), d);
			if (r.ec != std::errc{} || r.ptr != s.data() + s.size()) return std::nullopt;
			return d;
		};
		double v = 0;
		if (const auto slash = t.find('/'); slash != std::string_view::npos) {
			const auto a = num(t.substr(0, slash));
			const auto b = num(t.substr(slash + 1));
			if (!a || !b || *b <= 0) return std::nullopt;
			v = *a / *b;
		} else {
			const auto a = num(t);
			if (!a) return std::nullopt;
			v = *a;
		}
		if (!(v > 0) || v > 3600) return std::nullopt;
		return v;
	}

	std::string FormatShutter(double s)
	{
		if (s < 1.0) {
			const double denom = 1.0 / s;
			if (std::abs(denom - std::round(denom)) < 0.01) return std::format("1/{}", static_cast<long long>(std::round(denom)));
			return std::format("1/{:.1f}", denom);
		}
		if (std::abs(s - std::round(s)) < 0.001) return std::format("{}s", static_cast<long long>(std::round(s)));
		return std::format("{:.1f}s", s);
	}
}
