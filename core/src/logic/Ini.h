#pragma once
// Minimal INI file that keeps comments, blank lines and key order when it is saved again,
// so hand-edited config files survive the overlay rewriting them.
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pm
{
	class IniFile
	{
	public:
		void Parse(std::string_view a_text);
		[[nodiscard]] std::string Serialize() const;

		bool               Load(const std::filesystem::path& a_path);  // false if missing/unreadable
		[[nodiscard]] bool Save(const std::filesystem::path& a_path) const;

		// Section and key names are case-insensitive.
		[[nodiscard]] std::optional<std::string> Get(std::string_view a_section, std::string_view a_key) const;
		void Set(std::string_view a_section, std::string_view a_key, std::string_view a_value);

		[[nodiscard]] std::string GetString(std::string_view s, std::string_view k, std::string_view a_default) const;
		[[nodiscard]] double      GetDouble(std::string_view s, std::string_view k, double a_default) const;
		[[nodiscard]] int         GetInt(std::string_view s, std::string_view k, int a_default) const;
		[[nodiscard]] bool        GetBool(std::string_view s, std::string_view k, bool a_default) const;

		// Copies every key of a_other over this file (used for per-game override files).
		void Overlay(const IniFile& a_other);

	private:
		struct Line
		{
			std::string raw;      // used for comments/blank/section lines
			std::string section;  // section this line belongs to
			std::string key;      // non-empty for key = value lines
			std::string value;
		};
		std::vector<Line> _lines;
	};
}
