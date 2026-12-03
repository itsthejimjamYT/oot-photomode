#include "Meter.h"

#include <algorithm>
#include <cmath>

namespace pm
{
	FrameStats ComputeStats(const std::uint8_t* data, std::uint32_t pitch, PixelFormat fmt, int x0, int y0, int w, int h, int metering,
		float fu, float fv)
	{
		FrameStats st;
		if (!data || w <= 0 || h <= 0 || fmt == PixelFormat::Unsupported) return st;

		const int    step = std::max(1, std::min(w, h) / 180);  // ~180 x 320 samples
		const double cx = x0 + w * 0.5, cy = y0 + h * 0.5;
		const double spotX = x0 + fu * w, spotY = y0 + fv * h;
		const double spotR = std::max(std::min(w, h) * 0.05, step * 1.5);  // never smaller than the sample grid
		std::array<double, FrameStats::kBins> r{}, g{}, b{}, l{};
		double sum = 0, wsum = 0;

		for (int y = y0; y < y0 + h; y += step) {
			const std::uint8_t* row = data + static_cast<std::size_t>(y) * pitch;
			for (int x = x0; x < x0 + w; x += step) {
				const std::uint8_t* p = row + static_cast<std::size_t>(x) * 4;
				double rr, gg, bb;
				if (fmt == PixelFormat::RGB10A2) {
					const std::uint32_t v = p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
					rr = (v & 0x3FF) / 1023.0;
					gg = ((v >> 10) & 0x3FF) / 1023.0;
					bb = ((v >> 20) & 0x3FF) / 1023.0;
				} else if (fmt == PixelFormat::BGRA8) {
					rr = p[2] / 255.0;
					gg = p[1] / 255.0;
					bb = p[0] / 255.0;
				} else {
					rr = p[0] / 255.0;
					gg = p[1] / 255.0;
					bb = p[2] / 255.0;
				}
				const double lum = 0.2126 * rr + 0.7152 * gg + 0.0722 * bb;
				const auto   bin = [](double v) { return std::clamp(static_cast<int>(v * FrameStats::kBins), 0, FrameStats::kBins - 1); };
				r[bin(rr)] += 1;
				g[bin(gg)] += 1;
				b[bin(bb)] += 1;
				l[bin(lum)] += 1;

				double wgt = 1.0;
				if (metering == 1) {
					// centre-weighted: the middle ~40% of the frame counts ~4x the edges
					const double dx = std::abs(x - cx) / (w * 0.5), dy = std::abs(y - cy) / (h * 0.5);
					wgt = (dx < 0.4 && dy < 0.4) ? 4.0 : 1.0;
				} else if (metering == 2) {
					const double dx = x - spotX, dy = y - spotY;
					wgt = dx * dx + dy * dy <= spotR * spotR ? 1.0 : 0.0;
				}
				sum += lum * wgt;
				wsum += wgt;
			}
		}
		st.meanLuma = wsum > 0 ? sum / wsum : 0.45;
		double peak = 1;
		for (int i = 0; i < FrameStats::kBins; ++i) peak = std::max({ peak, r[i], g[i], b[i], l[i] });
		for (int i = 0; i < FrameStats::kBins; ++i) {
			st.r[i] = static_cast<float>(r[i] / peak);
			st.g[i] = static_cast<float>(g[i] / peak);
			st.b[i] = static_cast<float>(b[i] / peak);
			st.luma[i] = static_cast<float>(l[i] / peak);
		}
		st.valid = true;
		return st;
	}
}
