#include "CameraModel.h"

#include "CameraMath.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>

namespace pm::cam
{
	namespace
	{
		constexpr double kDeg = std::numbers::pi / 180.0;

		// ExposureParams.java
		constexpr double kShutterBaseS = 1.0 / 1000.0;
		constexpr double kEvMin = -8.0, kEvMax = 10.0;
		constexpr double kEvPerShutterStop = 1.0;
		constexpr double kEvPerIsoStop = 1.0;
		constexpr double kEvPerApertureStop = 1.0;
		constexpr double kShoulderKnee = 1.5, kShoulderWidth = 2.0;
		constexpr double kWbStrength = 0.22;
		constexpr double kMeterTarget = 0.45;  // Histogram.java
		constexpr int    kProgramApLo = 6, kProgramApHi = 17;  // P keeps the aperture within f/2.8 .. f/10

		double SoftShoulder(double ev)
		{
			return ev <= kShoulderKnee ? ev : kShoulderKnee + kShoulderWidth * std::log1p((ev - kShoulderKnee) / kShoulderWidth);
		}

		bool Shift(int& idx, int dir, int lo, int hi)
		{
			const int n = std::clamp(idx + dir, lo, hi);
			if (n == idx) return false;
			idx = n;
			return true;
		}

		Vec3 Add(Vec3 a, Vec3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		Vec3 Sub(Vec3 a, Vec3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
		Vec3 Mul(Vec3 a, double s) { return { a.x * s, a.y * s, a.z * s }; }
		double Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
		Vec3 Cross(Vec3 a, Vec3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
	}

	const Lens& LensOf(const State& s) { return kLenses[static_cast<std::size_t>(std::clamp(s.lens, 0, static_cast<int>(kLenses.size()) - 1))]; }

	double WidestApertureAt(const Lens& l, double f)
	{
		if (l.minMm == l.maxMm || l.fLong <= l.fShort + 0.01) return l.fShort;
		const double t = std::clamp((f - l.minMm) / static_cast<double>(l.maxMm - l.minMm), 0.0, 1.0);
		return std::pow(2.0, std::log2(l.fShort) + (std::log2(l.fLong) - std::log2(l.fShort)) * t);  // in stops
	}

	int WidestApertureIndex(const Lens& l, double f)
	{
		const double w = WidestApertureAt(l, f);
		for (int i = 0; i < static_cast<int>(kFStops.size()); ++i) {
			if (kFStops[static_cast<std::size_t>(i)] >= w - 0.05) return i;
		}
		return static_cast<int>(kFStops.size()) - 1;
	}

	std::vector<double> FocalStops(const Lens& l)
	{
		std::vector<double> out{ static_cast<double>(l.minMm) };
		for (double f = l.minMm;;) {
			f = NextFocalLength(f, 1);
			if (f >= l.maxMm - 0.01) break;
			out.push_back(f);
		}
		if (l.maxMm != l.minMm) out.push_back(l.maxMm);
		return out;
	}

	double ClampFocal(const Lens& l, double f) { return std::clamp(f, static_cast<double>(l.minMm), static_cast<double>(l.maxMm)); }

	double FNumber(const State& s)
	{
		const auto& l = LensOf(s);
		return std::max(kFStops[static_cast<std::size_t>(s.aperture)], WidestApertureAt(l, s.focalMm));
	}

	std::string FLabel(double n)
	{
		if (std::abs(n - std::round(n)) < 0.01 && n >= 4.0) return std::format("{}", static_cast<int>(std::round(n)));
		if (std::abs(n - std::round(n)) < 0.01) return std::format("{:.1f}", n);
		return std::format("{:.1f}", n);
	}

	std::string ShutterLabel(double s)
	{
		if (s >= 1.0) return (std::abs(s - std::round(s)) < 1e-6 ? std::format("{}", static_cast<int>(std::round(s))) : std::format("{:.1f}", s)) + "\"";
		if (s >= 0.35) return std::format("{:.1f}\"", s);  // 0.4", 0.5", 0.6", 0.8" like a camera
		return std::format("1/{}", static_cast<long long>(std::llround(1.0 / s)));
	}

	std::string EvLabel(double ev) { return std::abs(ev) < 0.05 ? "0.0 EV" : std::format("{:+.1f} EV", ev); }

	std::string FocusLabel(double m)
	{
		if (m <= 0 || m >= 5e4) return "infinity";  // (5e4 and up: the sky, nothing drawn there)
		return m < 1.0 ? std::format("{:.1f} m", m) : std::format("{:g} m", m < 10 ? std::round(m * 100) / 100 : m < 100 ? std::round(m * 10) / 10 : std::round(m));  // (a probed distance read "7.08973 m")
	}

	double ExposureMultiplier(double n, double t, int iso, double comp, double nd)
	{
		const double apStops = -2.0 * std::log2(std::max(n, 0.5) / 2.8);
		const double shStops = std::log2(std::max(t, 1e-6) / kShutterBaseS);
		const double isoStops = std::log2(std::max(iso, 1) / 100.0);
		const double raw = comp + apStops * kEvPerApertureStop + shStops * kEvPerShutterStop + isoStops * kEvPerIsoStop;
		const double total = std::clamp(SoftShoulder(raw), kEvMin, kEvMax) - nd;
		return std::pow(2.0, total);
	}

	double ExposureMultiplier(const State& s) { return ExposureMultiplier(FNumber(s), ShutterSeconds(s), Iso(s), EvComp(s), NdStops(s)); }

	double GrainAmount(int iso)
	{
		const double over = (std::log2(std::max(iso, 1) / 100.0) - std::log2(1600.0 / 100.0)) / 4.0;
		return std::pow(std::clamp(over, 0.0, 1.0), 1.1);
	}

	double WhiteBalanceShift(int k)
	{
		// warmer for higher K (like the camera dial), log-scaled so both ends feel even
		const double t = k >= 5500 ? std::log(k / 5500.0) / std::log(10000.0 / 5500.0) : -std::log(5500.0 / k) / std::log(5500.0 / 2500.0);
		return std::clamp(t, -1.0, 1.0) * kWbStrength;
	}

	double MeterStops(double luma) { return std::log2(std::max(luma, 1.0e-3) / kMeterTarget); }

	bool AutoExposeStep(State& s, double m)
	{
		if (std::abs(m) <= 1.0 / 3.0) return false;
		const int  brighter = m < 0 ? 1 : -1;  // +1 = let in more light
		const int  apLo = WidestApertureIndex(LensOf(s), s.focalMm);
		const int  apHi = static_cast<int>(kFStops.size()) - 1;
		const int  shHi = static_cast<int>(kShutters.size()) - 1;
		const int  isoHi = static_cast<int>(kIsos.size()) - 1;
		auto       iso = [&] { return s.autoIso && Shift(s.iso, brighter, 0, isoHi); };
		auto       shutter = [&] { return Shift(s.shutter, brighter, 0, shHi); };
		auto       aperture = [&](int lo, int hi) { return Shift(s.aperture, -brighter, std::max(lo, apLo), hi); };

		switch (static_cast<Mode>(s.mode)) {
		case Mode::A:
			return shutter() || iso();
		case Mode::S:
			return aperture(apLo, apHi) || iso();
		case Mode::P:
			return aperture(kProgramApLo, kProgramApHi) || shutter() || iso();
		case Mode::M:
		default:
			return iso();
		}
	}

	int SubframeCount(const State& s, bool canStep, double fps, bool dofActive)
	{
		const int    fixed = kSubframes[static_cast<std::size_t>(s.subframes)];
		const double t = ShutterSeconds(s);
		if (!canStep) {
			// Live: a real-time exposure is literally the frames that happen while the shutter is open.
			if (!s.shutterBlur) return 1;
			const int frames = static_cast<int>(std::lround(t * std::max(fps, 1.0)));
			return std::clamp(fixed > 0 ? std::min(fixed, frames) : frames, 1, 1024);
		}
		int n = 1;
		if (s.shutterBlur) n = fixed > 0 ? fixed : std::clamp(static_cast<int>(std::lround(t * 960.0)), 1, 256);
		if (dofActive) n = std::max(n, kBokehSamples[static_cast<std::size_t>(s.bokeh)]);
		return n;
	}

	Rect CropRect(int w, int h, int idx)
	{
		const auto& a = kAspects[static_cast<std::size_t>(std::clamp(idx, 0, static_cast<int>(kAspects.size()) - 1))];
		if (a.w == 0 || w <= 0 || h <= 0) return { 0, 0, w, h };
		const double want = static_cast<double>(a.w) / a.h;
		if (static_cast<double>(w) / h > want) {
			const int cw = static_cast<int>(std::lround(h * want));
			return { (w - cw) / 2, 0, cw, h };
		}
		const int ch = static_cast<int>(std::lround(w / want));
		return { 0, (h - ch) / 2, w, ch };
	}

	Vec3 Forward(const Pose& p)
	{
		const double cp = std::cos(p.pitch * kDeg), sp = std::sin(p.pitch * kDeg);
		const double cy = std::cos(p.yaw * kDeg), sy = std::sin(p.yaw * kDeg);
		return { cp * cy, cp * sy, sp };
	}

	Vec3 Right(const Pose& p)
	{
		const double cy = std::cos(p.yaw * kDeg), sy = std::sin(p.yaw * kDeg);
		return { -sy, cy, 0.0 };
	}

	Vec3 Up(const Pose& p) { return Cross(Forward(p), Right(p)); }

	double ApertureDiameterUnits(double focalMm, double n, double upm) { return (focalMm / std::max(n, 0.5)) / 1000.0 * upm; }

	Pose ApertureSample(const Pose& base, int k, int n, double diameter, double focusDist)
	{
		if (n <= 1 || diameter <= 0) return base;
		constexpr double kGolden = 2.39996322972865332;  // golden angle
		const double     r = std::sqrt((k + 0.5) / n) * diameter * 0.5;
		const double     th = k * kGolden;
		const Vec3       offset = Add(Mul(Right(base), r * std::cos(th)), Mul(Up(base), r * std::sin(th)));
		Pose             out = base;
		out.pos = Add(base.pos, offset);
		if (focusDist > 0) {  // aim at the focus point; at infinity, parallel rays (pure shift)
			const Vec3   target = Add(base.pos, Mul(Forward(base), focusDist));
			const Vec3   d = Sub(target, out.pos);
			const double len = std::sqrt(Dot(d, d));
			out.pitch = std::asin(d.z / len) / kDeg;
			out.yaw = std::atan2(d.y, d.x) / kDeg;
		}
		return out;
	}

	std::array<double, 2> Project(const Pose& p, const Vec3& point)
	{
		const Vec3   d = Sub(point, p.pos);
		const double z = Dot(d, Forward(p));
		return { Dot(d, Right(p)) / z, Dot(d, Up(p)) / z };
	}
}
