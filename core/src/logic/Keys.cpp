#include "Keys.h"

#include <algorithm>
#include <array>
#include <cctype>

namespace pm
{
	namespace
	{
		constexpr auto kKeys = std::to_array<KeyName>({
			{ 0x70, "F1" }, { 0x71, "F2" }, { 0x72, "F3" }, { 0x73, "F4" }, { 0x74, "F5" }, { 0x75, "F6" },
			{ 0x76, "F7" }, { 0x77, "F8" }, { 0x78, "F9" }, { 0x79, "F10" }, { 0x7A, "F11" }, { 0x7B, "F12" },
			{ 0x7C, "F13" }, { 0x7D, "F14" }, { 0x7E, "F15" }, { 0x7F, "F16" }, { 0x80, "F17" }, { 0x81, "F18" },
			{ 0x82, "F19" }, { 0x83, "F20" }, { 0x84, "F21" }, { 0x85, "F22" }, { 0x86, "F23" }, { 0x87, "F24" },
			{ 0x41, "A" }, { 0x42, "B" }, { 0x43, "C" }, { 0x44, "D" }, { 0x45, "E" }, { 0x46, "F" }, { 0x47, "G" },
			{ 0x48, "H" }, { 0x49, "I" }, { 0x4A, "J" }, { 0x4B, "K" }, { 0x4C, "L" }, { 0x4D, "M" }, { 0x4E, "N" },
			{ 0x4F, "O" }, { 0x50, "P" }, { 0x51, "Q" }, { 0x52, "R" }, { 0x53, "S" }, { 0x54, "T" }, { 0x55, "U" },
			{ 0x56, "V" }, { 0x57, "W" }, { 0x58, "X" }, { 0x59, "Y" }, { 0x5A, "Z" },
			{ 0x30, "0" }, { 0x31, "1" }, { 0x32, "2" }, { 0x33, "3" }, { 0x34, "4" },
			{ 0x35, "5" }, { 0x36, "6" }, { 0x37, "7" }, { 0x38, "8" }, { 0x39, "9" },
			{ 0x60, "Numpad0" }, { 0x61, "Numpad1" }, { 0x62, "Numpad2" }, { 0x63, "Numpad3" }, { 0x64, "Numpad4" },
			{ 0x65, "Numpad5" }, { 0x66, "Numpad6" }, { 0x67, "Numpad7" }, { 0x68, "Numpad8" }, { 0x69, "Numpad9" },
			{ 0x6A, "NumpadMultiply" }, { 0x6B, "NumpadAdd" }, { 0x6D, "NumpadSubtract" }, { 0x6E, "NumpadDecimal" },
			{ 0x6F, "NumpadDivide" },
			{ 0x20, "Space" }, { 0x09, "Tab" }, { 0x0D, "Enter" }, { 0x08, "Backspace" },
			{ 0x2D, "Insert" }, { 0x2E, "Delete" }, { 0x24, "Home" }, { 0x23, "End" }, { 0x21, "PageUp" }, { 0x22, "PageDown" },
			{ 0x25, "Left" }, { 0x26, "Up" }, { 0x27, "Right" }, { 0x28, "Down" },
			{ 0x13, "Pause" }, { 0x91, "ScrollLock" }, { 0x14, "CapsLock" }, { 0x2C, "PrintScreen" },
			{ 0xBD, "Minus" }, { 0xBB, "Equals" }, { 0xDB, "LeftBracket" }, { 0xDD, "RightBracket" }, { 0xDC, "Backslash" },
			{ 0xBA, "Semicolon" }, { 0xDE, "Apostrophe" }, { 0xBC, "Comma" }, { 0xBE, "Period" }, { 0xBF, "Slash" },
			{ 0xC0, "Backtick" },
			{ 0x04, "MouseMiddle" }, { 0x05, "Mouse4" }, { 0x06, "Mouse5" },
			{ kVkShift, "Shift" }, { kVkControl, "Ctrl" }, { kVkAlt, "Alt" },
			{ 0xA0, "LeftShift" }, { 0xA1, "RightShift" }, { 0xA2, "LeftCtrl" }, { 0xA3, "RightCtrl" },
			{ 0xA4, "LeftAlt" }, { 0xA5, "RightAlt" },
			{ kVkEscape, "Escape" },
		});

		bool IEquals(std::string_view a, std::string_view b)
		{
			return a.size() == b.size() &&
			       std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
					   return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
				   });
		}

		std::string_view Trim(std::string_view s)
		{
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
			return s;
		}
	}

	std::span<const KeyName> AllKeys() { return kKeys; }

	std::string_view NameOfKey(std::uint16_t a_vk)
	{
		for (const auto& k : kKeys) {
			if (k.vk == a_vk) return k.name;
		}
		return {};
	}

	std::optional<std::uint16_t> KeyFromName(std::string_view a_name)
	{
		a_name = Trim(a_name);
		for (const auto& k : kKeys) {
			if (IEquals(k.name, a_name)) return k.vk;
		}
		if (IEquals(a_name, "Control")) return kVkControl;
		if (IEquals(a_name, "Esc")) return kVkEscape;
		if (IEquals(a_name, "Return")) return std::uint16_t{ 0x0D };
		return std::nullopt;
	}

	bool IsModifierKey(std::uint16_t a_vk)
	{
		return a_vk == kVkShift || a_vk == kVkControl || a_vk == kVkAlt || (a_vk >= 0xA0 && a_vk <= 0xA5);
	}

	bool IsBindableKey(std::uint16_t a_vk)
	{
		return !NameOfKey(a_vk).empty() && !IsModifierKey(a_vk) && a_vk != kVkEscape;
	}

	std::optional<KeyCombo> ParseCombo(std::string_view a_text)
	{
		a_text = Trim(a_text);
		KeyCombo combo;
		if (a_text.empty() || IEquals(a_text, "None")) return combo;

		while (!a_text.empty()) {
			const auto  plus = a_text.find('+');
			const auto  token = Trim(a_text.substr(0, plus));
			a_text = plus == std::string_view::npos ? std::string_view{} : a_text.substr(plus + 1);
			if (token.empty()) return std::nullopt;
			const auto vk = KeyFromName(token);
			if (!vk) return std::nullopt;
			const bool last = a_text.empty();
			if (*vk == kVkControl || *vk == 0xA2 || *vk == 0xA3) {
				if (last) return std::nullopt;  // a combo must end in a real key
				combo.ctrl = true;
			} else if (*vk == kVkShift || *vk == 0xA0 || *vk == 0xA1) {
				if (last) return std::nullopt;
				combo.shift = true;
			} else if (*vk == kVkAlt || *vk == 0xA4 || *vk == 0xA5) {
				if (last) return std::nullopt;
				combo.alt = true;
			} else {
				if (!last || !IsBindableKey(*vk)) return std::nullopt;  // main key must be last
				combo.vk = *vk;
			}
		}
		return combo;
	}

	std::string FormatCombo(const KeyCombo& a_combo)
	{
		if (a_combo.empty()) return "None";
		std::string s;
		if (a_combo.ctrl) s += "Ctrl+";
		if (a_combo.shift) s += "Shift+";
		if (a_combo.alt) s += "Alt+";
		s += NameOfKey(a_combo.vk);
		return s;
	}
}
