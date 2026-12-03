#pragma once
// Key names <-> Windows virtual-key codes, and "Ctrl+Shift+F8" style combos.
// No <windows.h> here so the logic stays unit-testable; VK values are the documented constants.
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace pm
{
	inline constexpr std::uint16_t kVkShift = 0x10;
	inline constexpr std::uint16_t kVkControl = 0x11;
	inline constexpr std::uint16_t kVkAlt = 0x12;
	inline constexpr std::uint16_t kVkEscape = 0x1B;

	struct KeyCombo
	{
		std::uint16_t vk = 0;  // 0 = unbound
		bool          ctrl = false;
		bool          shift = false;
		bool          alt = false;

		[[nodiscard]] bool empty() const { return vk == 0; }
		bool               operator==(const KeyCombo&) const = default;
	};

	struct KeyName
	{
		std::uint16_t    vk;
		std::string_view name;
	};

	// Every key we can name (and therefore bind), in display order.
	std::span<const KeyName> AllKeys();

	[[nodiscard]] std::string_view           NameOfKey(std::uint16_t a_vk);  // "" if unknown
	[[nodiscard]] std::optional<std::uint16_t> KeyFromName(std::string_view a_name);  // case-insensitive
	[[nodiscard]] bool                         IsModifierKey(std::uint16_t a_vk);
	// Keys that may be the main key of a hotkey (not a modifier, not Escape, which cancels rebinding).
	[[nodiscard]] bool IsBindableKey(std::uint16_t a_vk);

	// "Ctrl+Shift+F8", "F2", "None"/"" (= unbound). Modifier names: Ctrl/Control, Shift, Alt.
	[[nodiscard]] std::optional<KeyCombo> ParseCombo(std::string_view a_text);
	[[nodiscard]] std::string             FormatCombo(const KeyCombo& a_combo);  // "None" when unbound
}
