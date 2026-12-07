#pragma once
// Long-exposure capture: N sub-frames spread across the shutter interval, averaged in linear light.
// This is how real motion blur is faked (Forza-style): the game is frozen, stepped forward by
// shutter/N game-seconds per sample, and every sample frame is added to an accumulator.
#include <cstdint>
#include <iosfwd>
#include <vector>

namespace pm
{
	struct ShutterPlan
	{
		int    samples = 32;
		double shutterSeconds = 1.0 / 50.0;  // game-time exposure
		int    settleFrames = 2;             // frames to wait after each step before capturing (render latency)
		bool   stepTime = true;              // false: no adapter, average consecutive live frames instead
	};

	class ShutterSequencer
	{
	public:
		struct FrameCommand
		{
			bool capture = false;   // grab the back buffer this frame (before the overlay is drawn)
			bool step = false;      // ask the adapter to advance StepSeconds() of game time
			bool finished = false;  // last sample captured this frame: resolve and save
		};

		void               Start(const ShutterPlan& a_plan);
		// a live exposure that ends on the clock: change the frame count and the wait between frames while it runs
		void               Retune(int a_samples, int a_settle) { _plan.samples = a_samples, _plan.settleFrames = a_settle; }
		void               Abort() { _state = State::Idle; }
		[[nodiscard]] bool Active() const { return _state != State::Idle; }

		// Call once per presented frame. a_stepping = adapter still busy with the last step.
		FrameCommand OnFrame(bool a_stepping);

		[[nodiscard]] double StepSeconds() const { return _plan.samples > 0 ? _plan.shutterSeconds / _plan.samples : 0.0; }
		[[nodiscard]] int    Captured() const { return _captured; }
		[[nodiscard]] int    Samples() const { return _plan.samples; }

	private:
		enum class State { Idle, Settle, WaitStep };
		ShutterPlan _plan{};
		State       _state = State::Idle;
		int         _wait = 0;
		int         _captured = 0;
	};

	enum class PixelFormat
	{
		RGBA8,     // R8G8B8A8_UNORM(_SRGB): sRGB-encoded bytes
		BGRA8,     // B8G8R8A8_UNORM(_SRGB)
		RGB10A2,   // R10G10B10A2_UNORM: sRGB-encoded 10-bit (SDR swap chains)
		Unsupported
	};

	// Sums frames in linear light (sRGB decoded) and resolves back to sRGB 8-bit RGBA.
	class Accumulator
	{
	public:
		void Reset(std::uint32_t a_width, std::uint32_t a_height);
		bool Add(const std::uint8_t* a_data, std::uint32_t a_rowPitch, PixelFormat a_format, float a_weight = 1.0F);  // false on bad format
		bool BlendEqual(const Accumulator& a_other);  // equal contributions from two completed exposures of the same size
		// Double exposure blends (this = the second exposure, a_first = the first; same size). a_mode: 0 Even (linear light,
		// a_second = the second's share), 1 Screen, 2 Lighten, 3 Darken (in display sRGB like a photo editor, the second scaled
		// by a_second * 2 so 0.5 is the plain blend). Screen with a white backdrop in one shot = the classic silhouette look.
		bool Blend(const Accumulator& a_first, int a_mode, float a_second);
		bool SaveExposure(std::ostream& output) const;
		bool LoadExposure(std::istream& input);
		[[nodiscard]] std::vector<std::uint8_t> ResolveRgba8() const;
		// 16 bits per channel, sRGB-encoded RGB (no alpha): keeps 10-bit sources and the many-sample averages exact
		[[nodiscard]] std::vector<std::uint16_t> ResolveRgb16() const;

		// the linear RGB sum itself (3 floats a pixel; divide by WeightSum() for the average): no conversion
		[[nodiscard]] const std::vector<float>& LinearSum() const { return _sum; }
		[[nodiscard]] double                    WeightSum() const { return _wsum > 0 ? _wsum : _count; }
		[[nodiscard]] int           Count() const { return _count; }
		[[nodiscard]] std::uint32_t Width() const { return _w; }
		[[nodiscard]] std::uint32_t Height() const { return _h; }

	private:
		std::uint32_t      _w = 0, _h = 0;
		int                _count = 0;
		double             _wsum = 0.0;  // sum of the frame weights
		std::vector<float> _sum;  // RGB linear, 3 floats per pixel
	};

	float SrgbToLinear(float a_v);
	float LinearToSrgb(float a_v);
}
