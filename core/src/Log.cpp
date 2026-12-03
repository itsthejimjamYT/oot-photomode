#include "Log.h"

#include <Windows.h>

#include <fstream>
#include <mutex>

namespace pm::log
{
	namespace
	{
		std::mutex    g_lock;
		std::ofstream g_file;
	}

	void Init(const std::filesystem::path& a_file)
	{
		std::scoped_lock l(g_lock);
		g_file.open(a_file, std::ios::out | std::ios::trunc);
	}

	void Write(std::string_view a_line)
	{
		std::scoped_lock l(g_lock);
		if (!g_file) return;
		SYSTEMTIME t{};
		GetLocalTime(&t);
		g_file << std::format("[{:02}:{:02}:{:02}.{:03}] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds) << a_line << '\n';
		g_file.flush();
	}
}
