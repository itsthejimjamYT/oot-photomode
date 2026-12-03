#include "Ini.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <sstream>

namespace pm
{
	namespace
	{
		std::string_view Trim(std::string_view s)
		{
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
			while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
			return s;
		}

		bool IEquals(std::string_view a, std::string_view b)
		{
			return a.size() == b.size() &&
			       std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
					   return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
				   });
		}
	}

	void IniFile::Parse(std::string_view a_text)
	{
		_lines.clear();
		std::string section;
		while (!a_text.empty()) {
			const auto nl = a_text.find('\n');
			std::string_view line = a_text.substr(0, nl);
			a_text = nl == std::string_view::npos ? std::string_view{} : a_text.substr(nl + 1);
			if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

			Line out;
			out.raw = std::string(line);
			const auto t = Trim(line);
			if (!t.empty() && t.front() == '[' && t.back() == ']') {
				section = std::string(Trim(t.substr(1, t.size() - 2)));
				out.section = section;
			} else if (!t.empty() && t.front() != ';' && t.front() != '#' && t.find('=') != std::string_view::npos) {
				const auto eq = t.find('=');
				out.section = section;
				out.key = std::string(Trim(t.substr(0, eq)));
				out.value = std::string(Trim(t.substr(eq + 1)));
			} else {
				out.section = section;
			}
			_lines.push_back(std::move(out));
		}
	}

	std::string IniFile::Serialize() const
	{
		std::string s;
		for (const auto& l : _lines) {
			s += l.key.empty() ? l.raw : l.key + " = " + l.value;
			s += "\r\n";
		}
		return s;
	}

	bool IniFile::Load(const std::filesystem::path& a_path)
	{
		std::ifstream f(a_path, std::ios::binary);
		if (!f) return false;
		std::stringstream ss;
		ss << f.rdbuf();
		Parse(ss.str());
		return true;
	}

	bool IniFile::Save(const std::filesystem::path& a_path) const
	{
		const auto tmp = std::filesystem::path(a_path).concat(L".tmp");
		{
			std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
			if (!f) return false;
			const auto s = Serialize();
			f.write(s.data(), static_cast<std::streamsize>(s.size()));
			if (!f) return false;
		}
		std::error_code ec;
		std::filesystem::rename(tmp, a_path, ec);
		return !ec;
	}

	std::optional<std::string> IniFile::Get(std::string_view a_section, std::string_view a_key) const
	{
		for (const auto& l : _lines) {
			if (!l.key.empty() && IEquals(l.section, a_section) && IEquals(l.key, a_key)) return l.value;
		}
		return std::nullopt;
	}

	void IniFile::Set(std::string_view a_section, std::string_view a_key, std::string_view a_value)
	{
		std::optional<std::size_t> lastInSection;
		bool                       sectionExists = false;
		for (std::size_t i = 0; i < _lines.size(); ++i) {
			auto& l = _lines[i];
			if (!IEquals(l.section, a_section)) continue;
			sectionExists = true;
			if (!l.key.empty() && IEquals(l.key, a_key)) {
				l.value = std::string(a_value);
				return;
			}
			// insert after the last non-blank line of the section
			if (!Trim(l.raw).empty() || !l.key.empty()) lastInSection = i;
		}
		Line nl{ {}, std::string(a_section), std::string(a_key), std::string(a_value) };
		if (!sectionExists) {
			if (!_lines.empty() && !Trim(_lines.back().raw).empty()) _lines.push_back(Line{ "", _lines.back().section, {}, {} });
			_lines.push_back(Line{ "[" + std::string(a_section) + "]", std::string(a_section), {}, {} });
			_lines.push_back(std::move(nl));
		} else {
			_lines.insert(_lines.begin() + static_cast<std::ptrdiff_t>(*lastInSection + 1), std::move(nl));
		}
	}

	std::string IniFile::GetString(std::string_view s, std::string_view k, std::string_view a_default) const
	{
		auto v = Get(s, k);
		return v ? *v : std::string(a_default);
	}

	double IniFile::GetDouble(std::string_view s, std::string_view k, double a_default) const
	{
		const auto v = Get(s, k);
		if (!v) return a_default;
		double     d = 0;
		const auto r = std::from_chars(v->data(), v->data() + v->size(), d);
		return r.ec == std::errc{} ? d : a_default;
	}

	int IniFile::GetInt(std::string_view s, std::string_view k, int a_default) const
	{
		const auto v = Get(s, k);
		if (!v) return a_default;
		int        i = 0;
		const auto r = std::from_chars(v->data(), v->data() + v->size(), i);
		return r.ec == std::errc{} ? i : a_default;
	}

	bool IniFile::GetBool(std::string_view s, std::string_view k, bool a_default) const
	{
		const auto v = Get(s, k);
		if (!v) return a_default;
		if (IEquals(*v, "true") || IEquals(*v, "1") || IEquals(*v, "yes") || IEquals(*v, "on")) return true;
		if (IEquals(*v, "false") || IEquals(*v, "0") || IEquals(*v, "no") || IEquals(*v, "off")) return false;
		return a_default;
	}

	void IniFile::Overlay(const IniFile& a_other)
	{
		for (const auto& l : a_other._lines) {
			if (!l.key.empty()) Set(l.section, l.key, l.value);
		}
	}
}
