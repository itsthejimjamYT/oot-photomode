#include "Settings.h"

#include <format>

namespace pm
{
	void Config::Load(const std::filesystem::path& a_dllDir, const std::wstring& a_exeStem)
	{
		_dllDir = a_dllDir;
		_basePath = a_dllDir / L"photomode.ini";
		_gamePath = a_dllDir / (L"photomode." + a_exeStem + L".ini");
		_base.Load(_basePath);
		_gameHasFile = _game.Load(_gamePath);

		_merged = _base;
		if (_gameHasFile) _merged.Overlay(_game);

		s.timeScaleStep = _merged.GetDouble("time", "time_scale_step", s.timeScaleStep);
		s.stepSeconds = _merged.GetDouble("time", "step_seconds", s.stepSeconds);
		s.outputDir = _merged.GetString("capture", "output_dir", s.outputDir);
		s.hotkeys.Load(_merged, &errors);
		if (_wcsicmp(a_exeStem.c_str(), L"longshot") == 0 &&
			s.hotkeys.Get(Action::PoseMode) == s.hotkeys.Get(Action::CleanView)) {
			// Older Longshot settings assigned P to an unsupported pose action as well.
			s.hotkeys.Set(Action::PoseMode, {});
		}
		for (const auto& [a, b] : s.hotkeys.Conflicts()) {
			errors.push_back(std::format("{} and {} use the same key ({})", GetActionInfo(a).id, GetActionInfo(b).id,
				FormatCombo(s.hotkeys.Get(a))));
		}
	}

	std::optional<std::string> Config::Value(std::string_view a_section, std::string_view a_key) const { return _merged.Get(a_section, a_key); }

	void Config::SetValue(std::string_view a_section, std::string_view a_key, std::string_view a_value)
	{
		_merged.Set(a_section, a_key, a_value);
		(_gameHasFile ? _game : _base).Set(a_section, a_key, a_value);
	}

	bool Config::Save()
	{
		IniFile& t = _gameHasFile ? _game : _base;
		t.Set("time", "time_scale_step", std::format("{}", s.timeScaleStep));
		t.Set("time", "step_seconds", std::format("{}", s.stepSeconds));
		t.Set("capture", "output_dir", s.outputDir);
		s.hotkeys.Save(t);
		return t.Save(SavePath());
	}

	std::filesystem::path Config::OutputDir() const
	{
		if (!s.outputDirTest.empty()) return std::filesystem::path(std::u8string(s.outputDirTest.begin(), s.outputDirTest.end()));
		if (s.outputDir.empty()) return _dllDir / L"captures";
		return std::filesystem::path(std::u8string(s.outputDir.begin(), s.outputDir.end()));
	}
}
