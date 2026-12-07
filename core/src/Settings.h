#pragma once
// photomode.ini (next to pm_core.dll) + optional per-game override photomode.<exe name>.ini.
// When a per-game file exists, changes are saved there; otherwise to photomode.ini.
// Camera settings live in [camera] as "Label = shown value" (e.g. "Aperture = f/2.8"), written by the panel.
#include "Hotkeys.h"
#include "Ini.h"

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace pm
{
	struct Settings
	{
		double      timeScaleStep = 2.0;       // Time -/+ multiply/divide by this
		double      stepSeconds = 1.0 / 60.0;  // game time advanced by Step Frame
		std::string outputDir;                 // empty = <dll folder>\captures
		std::string outputDirTest;             // test command photodir: this game session only, never saved
		Hotkeys     hotkeys;
	};

	class Config
	{
	public:
		void Load(const std::filesystem::path& a_dllDir, const std::wstring& a_exeStem);
		bool Save();

		[[nodiscard]] std::optional<std::string> Value(std::string_view a_section, std::string_view a_key) const;
		void                                     SetValue(std::string_view a_section, std::string_view a_key, std::string_view a_value);

		Settings                 s;
		std::vector<std::string> errors;
		[[nodiscard]] const std::filesystem::path& SavePath() const { return _gameHasFile ? _gamePath : _basePath; }
		[[nodiscard]] std::filesystem::path        OutputDir() const;

	private:
		std::filesystem::path _dllDir, _basePath, _gamePath;
		IniFile               _base, _game, _merged;
		bool                  _gameHasFile = false;
	};
}
