#include "SceneFile.h"

#include <charconv>
#include <cstdlib>
#include <format>

namespace pm::scene
{
	namespace
	{
		std::string Clean(std::string s)  // one line only
		{
			for (auto& c : s)
				if (c == '\n' || c == '\r') c = ' ';
			return s;
		}
	}

	void Set(KV& kv, std::string key, std::string value)
	{
		for (auto& p : kv)
			if (p.first == key) {
				p.second = std::move(value);
				return;
			}
		kv.emplace_back(std::move(key), std::move(value));
	}

	void SetNum(KV& kv, std::string key, double v) { Set(kv, std::move(key), std::format("{}", v)); }

	std::string Get(const KV& kv, std::string_view key, std::string_view def)
	{
		for (const auto& p : kv)
			if (p.first == key) return p.second;
		return std::string(def);
	}

	double GetNum(const KV& kv, std::string_view key, double def)
	{
		const auto s = Get(kv, key);
		if (s.empty()) return def;
		char* end = nullptr;
		const double v = std::strtod(s.c_str(), &end);
		return end == s.c_str() ? def : v;
	}

	std::string Serialize(const Scene& s)
	{
		std::string o = "pmscene 1\n";
		o += "game " + Clean(s.game) + "\n";
		auto block = [&o](const char* name, const KV& kv) {
			o += std::string("[") + name + "]\n";
			for (const auto& p : kv) o += Clean(p.first) + "=" + Clean(p.second) + "\n";
		};
		block("cam", s.camera);
		for (const auto& it : s.items) block("item", it);
		if (!s.pose.empty()) block("pose", s.pose);
		return o;
	}

	bool Parse(std::string_view text, Scene& out)
	{
		out = {};
		KV*  cur = nullptr;
		bool first = true;
		while (!text.empty()) {
			const auto nl = text.find('\n');
			std::string_view line = text.substr(0, nl);
			text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.remove_suffix(1);
			if (first) {
				if (line != "pmscene 1") return false;
				first = false;
				continue;
			}
			if (line.empty()) continue;
			if (line.starts_with("game ")) {
				out.game = std::string(line.substr(5));
			} else if (line == "[cam]") {
				cur = &out.camera;
			} else if (line == "[item]") {
				out.items.emplace_back();
				cur = &out.items.back();
			} else if (line == "[pose]") {
				cur = &out.pose;
			} else if (cur) {
				const auto eq = line.find('=');
				if (eq != std::string_view::npos && eq > 0) cur->emplace_back(std::string(line.substr(0, eq)), std::string(line.substr(eq + 1)));
			}
		}
		return !first;
	}

	std::string SafeName(std::string n)
	{
		std::string o;
		for (const char c : n) {
			if (static_cast<unsigned char>(c) < 32 || std::string_view("\/:*?\"<>|").find(c) != std::string_view::npos) continue;
			o += c;
		}
		while (!o.empty() && (o.back() == ' ' || o.back() == '.')) o.pop_back();
		while (!o.empty() && o.front() == ' ') o.erase(o.begin());
		if (o.size() > 60) o.resize(60);
		return o.empty() ? std::string("scene") : o;
	}
}
