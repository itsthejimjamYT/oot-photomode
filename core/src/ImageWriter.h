#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace pm
{
	// "<dir>\<game>_<yyyymmdd_hhmmss>_<tag>.png"
	std::filesystem::path MakeCapturePath(const std::filesystem::path& a_dir, const std::wstring& a_game, const std::wstring& a_tag);

	// Writes on a background thread so the game doesn't hitch; a_done(ok) runs on that thread.
	void SavePngAsync(std::filesystem::path a_path, std::uint32_t a_w, std::uint32_t a_h, std::vector<std::uint8_t> a_rgba,
		std::function<void(bool)> a_done);

	// 48-bit PNG (16 bits per channel RGB) through Windows Imaging Component, adaptive filtering. Background thread too.
	void SavePng16Async(std::filesystem::path a_path, std::uint32_t a_w, std::uint32_t a_h, std::vector<std::uint16_t> a_rgb,
		std::function<void(bool)> a_done);
}
