// Scene presets (.pmscene): the whole photo setup in a plain text file. This is only the file format (no game code), so it is
// unit-tested offline; ScenePreset.cpp fills and applies it.
//   pmscene 1
//   game <name>
//   [cam]    key=option label   (camera cells by their ini key)
//   [item]   key=value ...      (one block per light / backdrop / prop)
//   [pose]   key=value ...
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace pm::scene
{
	using KV = std::vector<std::pair<std::string, std::string>>;

	struct Scene
	{
		std::string     game;
		KV              camera;
		std::vector<KV> items;
		KV              pose;
	};

	std::string Serialize(const Scene& s);
	bool        Parse(std::string_view text, Scene& out);   // false: not a pmscene file
	std::string SafeName(std::string name);                  // a file name from what the user typed ("" -> "scene")
	std::string Get(const KV& kv, std::string_view key, std::string_view def = {});
	double      GetNum(const KV& kv, std::string_view key, double def = 0);
	void        Set(KV& kv, std::string key, std::string value);
	void        SetNum(KV& kv, std::string key, double v);
}
