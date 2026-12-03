#pragma once
#include <filesystem>
#include <format>
#include <string_view>

namespace pm::log
{
	void Init(const std::filesystem::path& a_file);
	void Write(std::string_view a_line);

	template <class... A>
	void Info(std::format_string<A...> a_fmt, A&&... a_args)
	{
		Write(std::format(a_fmt, std::forward<A>(a_args)...));
	}
}
