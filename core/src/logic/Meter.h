#pragma once
// Light meter + histogram from a captured frame (display-referred, like the mod's Histogram.java).
#include "Shutter.h"

#include <array>
#include <cstdint>

namespace pm
{
	struct FrameStats
	{
		static constexpr int kBins = 64;
		double                    meanLuma = 0.45;  // weighted by the metering mode
		std::array<float, kBins> r{}, g{}, b{}, luma{};  // normalised so the tallest bin is 1
		bool                      valid = false;
	};

	// metering: 0 matrix, 1 centre-weighted, 2 spot at (focusU, focusV). Region = the framed crop.
	FrameStats ComputeStats(const std::uint8_t* a_data, std::uint32_t a_pitch, PixelFormat a_fmt, int a_x0, int a_y0, int a_w, int a_h,
		int a_metering, float a_focusU, float a_focusV);
}
