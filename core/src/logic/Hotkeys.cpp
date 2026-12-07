#include "Hotkeys.h"

#include <cctype>

namespace pm
{
	namespace
	{
		// Defaults avoid the common game binds (F5/F9 quicksave/load, F12 Steam screenshot, ~ console).
		constexpr std::array<ActionInfo, kActionCount> kActions{ {
			{ Action::ToggleCamera, "camera", "Camera", "F10", false, false },
			{ Action::TogglePanel, "settings", "Settings", "Tab", false, true },
			{ Action::FocusPick, "focus", "Focus", "F", false, true },
			{ Action::TakePhoto, "shoot", "Shoot", "F8", false, false },
			{ Action::ToggleFreeze, "freeze", "Freeze Time", "X", false, false },
			{ Action::StepFrame, "step_frame", "Step Frame", "F3", true, false },
			{ Action::ToggleFreeCamera, "floating_camera", "Float Cam", "F4", false, false },
			{ Action::ToggleHud, "hide_hud", "Game HUD", "F6", false, false },
			{ Action::ToggleSlowMotion, "slow_motion", "Slow-Mo", "F7", false, false },
			{ Action::TimeSlower, "time_slower", "Time -", "Ctrl+Minus", false, false },
			{ Action::TimeFaster, "time_faster", "Time +", "Ctrl+Equals", false, false },
			{ Action::TimeReset, "time_reset", "Time 1x", "Ctrl+0", false, false },
			{ Action::Hotsample, "hotsample", "Hotsample", "Ctrl+F8", false, false },
			{ Action::ZoomIn, "zoom_in", "Zoom In", "Ctrl+PageUp", true, false },
			{ Action::ZoomOut, "zoom_out", "Zoom Out", "Ctrl+PageDown", true, false },
			{ Action::PoseMode, "pose_mode", "Pose Mode", "Ctrl+P", false, true },
			{ Action::LightMarkers, "light_lines", "Light Lines", "Ctrl+M", false, true },
			{ Action::Help, "help", "Help (Keys)", "Ctrl+H", false, true },
			{ Action::AddLight, "add_light", "+ Light", "L", false, true },
			{ Action::CleanView, "clean_view", "Clean View", "P", false, true },
			{ Action::PreviewBlur, "preview_blur", "Blur While Editing", "B", false, true },
			{ Action::SnapLight, "snap_light", "Snap Light To Camera", "K", false, true },
			{ Action::RecordGameplay, "record_gameplay", "Record Gameplay (Replay)", "F11", false, false },
		} };

		bool IEquals(std::string_view a, std::string_view b)
		{
			if (a.size() != b.size()) return false;
			for (std::size_t i = 0; i < a.size(); ++i) {
				if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
			}
			return true;
		}

		bool AnyBindableOrEscapeDown(const IKeyState& k)
		{
			for (const auto& key : AllKeys()) {
				if ((IsBindableKey(key.vk) || key.vk == kVkEscape) && k.IsDown(key.vk)) return true;
			}
			return false;
		}
	}

	const ActionInfo& GetActionInfo(Action a_action) { return kActions[static_cast<std::size_t>(a_action)]; }

	std::optional<Action> ActionFromId(std::string_view a_id)
	{
		for (const auto& a : kActions) {
			if (IEquals(a.id, a_id)) return a.action;
		}
		return std::nullopt;
	}

	void Hotkeys::ResetToDefaults()
	{
		for (const auto& a : kActions) {
			_bind[Index(a.action)] = ParseCombo(a.defaultCombo).value_or(KeyCombo{});
		}
	}

	void Hotkeys::Load(const IniFile& a_ini, std::vector<std::string>* a_errors)
	{
		for (const auto& a : kActions) {
			const auto text = a_ini.Get("hotkeys", a.id);
			if (!text) continue;
			if (const auto combo = ParseCombo(*text)) {
				_bind[Index(a.action)] = *combo;
			} else if (a_errors) {
				a_errors->push_back("hotkeys." + std::string(a.id) + ": can't read \"" + *text + "\", keeping " +
				                    FormatCombo(_bind[Index(a.action)]));
			}
		}
	}

	void Hotkeys::Save(IniFile& a_ini) const
	{
		for (const auto& a : kActions) {
			a_ini.Set("hotkeys", a.id, FormatCombo(_bind[Index(a.action)]));
		}
	}

	std::vector<std::pair<Action, Action>> Hotkeys::Conflicts() const
	{
		std::vector<std::pair<Action, Action>> out;
		for (int i = 0; i < kActionCount; ++i) {
			for (int j = i + 1; j < kActionCount; ++j) {
				if (!_bind[i].empty() && _bind[i] == _bind[j]) out.emplace_back(static_cast<Action>(i), static_cast<Action>(j));
			}
		}
		return out;
	}

	bool IsComboDown(const KeyCombo& c, const IKeyState& k)
	{
		if (c.empty() || !k.IsDown(c.vk)) return false;
		return k.IsDown(kVkControl) == c.ctrl && k.IsDown(kVkShift) == c.shift && k.IsDown(kVkAlt) == c.alt;
	}

	std::vector<Action> Hotkeys::Poll(const IKeyState& a_keys, double a_now)
	{
		std::vector<Action> fired;
		for (const auto& a : kActions) {
			const auto i = Index(a.action);
			const bool down = IsComboDown(_bind[i], a_keys);
			if (down && !_wasDown[i]) {
				fired.push_back(a.action);
				_nextRepeat[i] = a_now + kRepeatDelay;
			} else if (down && a.repeats && a_now >= _nextRepeat[i]) {
				fired.push_back(a.action);
				_nextRepeat[i] = a_now + kRepeatInterval;
			}
			_wasDown[i] = down;
		}
		return fired;
	}

	ComboCapture::Result ComboCapture::Poll(const IKeyState& a_keys)
	{
		switch (_state) {
		case State::Idle:
			return Result::Cancelled;
		case State::WaitRelease:
			// the key/click that started rebinding must be released first
			if (!AnyBindableOrEscapeDown(a_keys)) _state = State::Listening;
			return Result::Pending;
		case State::Listening:
			if (a_keys.IsDown(kVkEscape)) {
				_state = State::Idle;
				return Result::Cancelled;
			}
			for (const auto& key : AllKeys()) {
				if (IsBindableKey(key.vk) && a_keys.IsDown(key.vk)) {
					_captured = KeyCombo{ key.vk, a_keys.IsDown(kVkControl), a_keys.IsDown(kVkShift), a_keys.IsDown(kVkAlt) };
					_state = State::Idle;
					return Result::Captured;
				}
			}
			return Result::Pending;
		}
		return Result::Pending;
	}
}
