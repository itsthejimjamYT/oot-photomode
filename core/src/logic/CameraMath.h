#pragma once
// Real-camera numbers -> game camera numbers.
// Framing rule: the sensor's WIDTH maps to the game frame's width (like shooting video on a stills camera:
// a 3:2 sensor in a 16:9 frame crops top/bottom). Horizontal FOV therefore comes straight from sensor width.
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pm
{
	struct SensorFormat
	{
		std::string_view id;
		std::string_view label;
		double           widthMm;
		double           heightMm;
	};

	std::span<const SensorFormat> SensorFormats();
	const SensorFormat*           FindSensor(std::string_view a_id);  // case-insensitive, nullptr if unknown

	constexpr double kFullFrameDiagonalMm = 43.2666;

	double HorizontalFovDeg(double a_sensorWidthMm, double a_focalMm);
	double FocalForHorizontalFov(double a_sensorWidthMm, double a_hfovDeg);
	double VerticalFovFromHorizontal(double a_hfovDeg, double a_aspect);  // aspect = width / height
	double HorizontalFovFromVertical(double a_vfovDeg, double a_aspect);
	double CropFactor(const SensorFormat& a_sensor);
	double ApertureDiameterMm(double a_focalMm, double a_fNumber);

	// EV100 = log2(N^2 / t) - log2(ISO / 100)
	double Ev100(double a_fNumber, double a_shutterSeconds, double a_iso);

	// Steps through common prime/zoom focal lengths; beyond the list it multiplies by 1.25.
	double NextFocalLength(double a_currentMm, int a_direction);

	// Shutter speed text: "1/50", "0.5", "2s", "1/8000". Returns seconds.
	std::optional<double> ParseShutter(std::string_view a_text);
	std::string           FormatShutter(double a_seconds);  // "1/50" for < 1 s, "2s" otherwise
}
