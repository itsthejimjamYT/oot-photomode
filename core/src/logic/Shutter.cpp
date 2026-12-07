#include "Shutter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <istream>
#include <ostream>

namespace pm
{
	void ShutterSequencer::Start(const ShutterPlan& a_plan)
	{
		_plan = a_plan;
		_plan.samples = std::max(1, _plan.samples);
		_plan.settleFrames = std::max(0, _plan.settleFrames);
		_captured = 0;
		_wait = _plan.settleFrames;
		_state = State::Settle;
	}

	ShutterSequencer::FrameCommand ShutterSequencer::OnFrame(bool a_stepping)
	{
		FrameCommand cmd;
		switch (_state) {
		case State::Idle:
			break;
		case State::WaitStep:
			if (a_stepping) break;
			_wait = _plan.settleFrames;
			_state = State::Settle;
			[[fallthrough]];
		case State::Settle:
			if (_wait > 0) {
				--_wait;
				break;
			}
			cmd.capture = true;
			++_captured;
			if (_captured >= _plan.samples) {
				cmd.finished = true;
				_state = State::Idle;
			} else if (_plan.stepTime) {
				cmd.step = true;
				_state = State::WaitStep;
			} else {
				_wait = _plan.settleFrames;  // live mode: next consecutive frame (settle 0 = every frame)
			}
			break;
		}
		return cmd;
	}

	float SrgbToLinear(float v)
	{
		return v <= 0.04045F ? v / 12.92F : std::pow((v + 0.055F) / 1.055F, 2.4F);
	}

	float LinearToSrgb(float v)
	{
		v = std::clamp(v, 0.0F, 1.0F);
		return v <= 0.0031308F ? v * 12.92F : 1.055F * std::pow(v, 1.0F / 2.4F) - 0.055F;
	}

	namespace
	{
		const std::array<float, 256>& Lut8()
		{
			static const auto lut = [] {
				std::array<float, 256> t{};
				for (int i = 0; i < 256; ++i) t[i] = SrgbToLinear(i / 255.0F);
				return t;
			}();
			return lut;
		}

		const std::array<float, 1024>& Lut10()
		{
			static const auto lut = [] {
				std::array<float, 1024> t{};
				for (int i = 0; i < 1024; ++i) t[i] = SrgbToLinear(i / 1023.0F);
				return t;
			}();
			return lut;
		}
	}

	void Accumulator::Reset(std::uint32_t w, std::uint32_t h)
	{
		_w = w;
		_h = h;
		_count = 0;
		_wsum = 0.0;
		_sum.assign(static_cast<std::size_t>(w) * h * 3, 0.0F);
	}

	bool Accumulator::Add(const std::uint8_t* data, std::uint32_t pitch, PixelFormat fmt, float weight)
	{
		if (!data || _sum.empty()) return false;
		const auto& l8 = Lut8();
		const auto& l10 = Lut10();
		for (std::uint32_t y = 0; y < _h; ++y) {
			const std::uint8_t* row = data + static_cast<std::size_t>(y) * pitch;
			float*              out = _sum.data() + static_cast<std::size_t>(y) * _w * 3;
			switch (fmt) {
			case PixelFormat::RGBA8:
				for (std::uint32_t x = 0; x < _w; ++x, row += 4, out += 3) {
					out[0] += l8[row[0]] * weight;
					out[1] += l8[row[1]] * weight;
					out[2] += l8[row[2]] * weight;
				}
				break;
			case PixelFormat::BGRA8:
				for (std::uint32_t x = 0; x < _w; ++x, row += 4, out += 3) {
					out[0] += l8[row[2]] * weight;
					out[1] += l8[row[1]] * weight;
					out[2] += l8[row[0]] * weight;
				}
				break;
			case PixelFormat::RGB10A2:
				for (std::uint32_t x = 0; x < _w; ++x, row += 4, out += 3) {
					const std::uint32_t p = static_cast<std::uint32_t>(row[0]) | (static_cast<std::uint32_t>(row[1]) << 8) |
					                        (static_cast<std::uint32_t>(row[2]) << 16) | (static_cast<std::uint32_t>(row[3]) << 24);
					out[0] += l10[p & 0x3FF] * weight;
					out[1] += l10[(p >> 10) & 0x3FF] * weight;
					out[2] += l10[(p >> 20) & 0x3FF] * weight;
				}
				break;
			default:
				return false;
			}
		}
		++_count;
		_wsum += weight;
		return true;
	}

	bool Accumulator::BlendEqual(const Accumulator& other)
	{
		if (!_count || !other._count || _w != other._w || _h != other._h) return false;
		const float firstWeight = static_cast<float>(0.5 / WeightSum());
		const float secondWeight = static_cast<float>(0.5 / other.WeightSum());
		for (std::size_t i = 0; i < _sum.size(); ++i) _sum[i] = _sum[i] * firstWeight + other._sum[i] * secondWeight;
		_count = 1;
		_wsum = 1.0;
		return true;
	}

	bool Accumulator::Blend(const Accumulator& first, int mode, float second)
	{
		if (!_count || !first._count || _w != first._w || _h != first._h) return false;
		second = std::clamp(second, 0.0F, 1.0F);
		const float invB = static_cast<float>(1.0 / WeightSum());
		const float invA = static_cast<float>(1.0 / first.WeightSum());
		if (mode <= 0) {
			for (std::size_t i = 0; i < _sum.size(); ++i) _sum[i] = first._sum[i] * invA * (1.0F - second) + _sum[i] * invB * second;
		} else {
			const float k = second * 2.0F;
			for (std::size_t i = 0; i < _sum.size(); ++i) {
				const float a = LinearToSrgb(first._sum[i] * invA);
				const float b = LinearToSrgb(_sum[i] * invB);
				float out;
				if (mode == 1) out = 1.0F - (1.0F - a) * (1.0F - std::clamp(b * k, 0.0F, 1.0F));       // Screen
				else if (mode == 2) out = std::max(a, std::clamp(b * k, 0.0F, 1.0F));                    // Lighten
				else out = std::min(a, std::clamp(1.0F - (1.0F - b) * k, 0.0F, 1.0F));                   // Darken
				_sum[i] = SrgbToLinear(std::clamp(out, 0.0F, 1.0F));
			}
		}
		_count = 1;
		_wsum = 1.0;
		return true;
	}

	namespace
	{
		constexpr std::uint32_t kExposureMagic = 0x31455850; // PXE1
		constexpr std::uint64_t kMaxExposurePixels = 32ULL * 1024 * 1024;
	}

	bool Accumulator::SaveExposure(std::ostream& output) const
	{
		if (!_count || !_w || !_h || static_cast<std::uint64_t>(_w) * _h > kMaxExposurePixels) return false;
		const std::array header{ kExposureMagic, _w, _h };
		const double weight = WeightSum();
		output.write(reinterpret_cast<const char*>(header.data()), sizeof header);
		output.write(reinterpret_cast<const char*>(&weight), sizeof weight);
		output.write(reinterpret_cast<const char*>(_sum.data()), static_cast<std::streamsize>(_sum.size() * sizeof(float)));
		return static_cast<bool>(output);
	}

	bool Accumulator::LoadExposure(std::istream& input)
	{
		std::array<std::uint32_t, 3> header{};
		double weight = 0;
		input.read(reinterpret_cast<char*>(header.data()), sizeof header);
		input.read(reinterpret_cast<char*>(&weight), sizeof weight);
		const auto [magic, width, height] = header;
		const auto pixels = static_cast<std::uint64_t>(width) * height;
		if (!input || magic != kExposureMagic || !pixels || pixels > kMaxExposurePixels ||
			!std::isfinite(weight) || weight <= 0) return false;
		std::vector<float> sum(static_cast<std::size_t>(pixels) * 3);
		input.read(reinterpret_cast<char*>(sum.data()), static_cast<std::streamsize>(sum.size() * sizeof(float)));
		if (!input || !std::ranges::all_of(sum, [weight](float value) {
			return std::isfinite(value) && value >= 0 && value <= weight * 1.001;
		})) return false;
		_w = width;
		_h = height;
		_count = 1;
		_wsum = weight;
		_sum = std::move(sum);
		return true;
	}

	std::vector<std::uint8_t> Accumulator::ResolveRgba8() const
	{
		std::vector<std::uint8_t> img(static_cast<std::size_t>(_w) * _h * 4, 255);
		if (_count == 0) return img;
		const float inv = 1.0F / static_cast<float>(_wsum > 0 ? _wsum : _count);
		for (std::size_t i = 0, n = static_cast<std::size_t>(_w) * _h; i < n; ++i) {
			for (int c = 0; c < 3; ++c) {
				img[i * 4 + c] = static_cast<std::uint8_t>(std::lround(LinearToSrgb(_sum[i * 3 + c] * inv) * 255.0F));
			}
		}
		return img;
	}

	std::vector<std::uint16_t> Accumulator::ResolveRgb16() const
	{
		std::vector<std::uint16_t> img(static_cast<std::size_t>(_w) * _h * 3, 0);
		if (_count == 0) return img;
		const float inv = 1.0F / static_cast<float>(_wsum > 0 ? _wsum : _count);
		for (std::size_t i = 0, n = img.size(); i < n; ++i) {
			const float v = std::clamp(LinearToSrgb(_sum[i] * inv), 0.0F, 1.0F);
			img[i] = static_cast<std::uint16_t>(std::lround(v * 65535.0F));
		}
		return img;
	}
}
