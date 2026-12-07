#pragma once
// User-configurable hotkeys: actions, default bindings, polling, conflict checks and "press a key" rebinding.
#include "Ini.h"
#include "Keys.h"

#include <array>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace pm
{
	enum class Action : int
	{
		ToggleCamera,
		TogglePanel,
		FocusPick,
		TakePhoto,
		ToggleFreeze,
		StepFrame,
		ToggleFreeCamera,
		ToggleHud,
		ToggleSlowMotion,
		TimeSlower,
		TimeFaster,
		TimeReset,
		Hotsample,
		ZoomIn,
		ZoomOut,
		PoseMode,
		LightMarkers,
		Help,
		AddLight,
		CleanView,
		PreviewBlur,
		SnapLight,
		RecordGameplay,
		Count
	};
	inline constexpr int kActionCount = static_cast<int>(Action::Count);

	struct ActionInfo
	{
		Action           action;
		std::string_view id;           // key in the [hotkeys] section of photomode.ini
		std::string_view label;        // shown in the overlay
		std::string_view defaultCombo;
		bool             repeats;      // fires repeatedly while held
		bool             cameraOnly;   // only while the camera (viewfinder) is up, so e.g. Tab still works in-game
	};

	const ActionInfo&                   GetActionInfo(Action a_action);
	std::optional<Action>               ActionFromId(std::string_view a_id);

	// Abstracts GetAsyncKeyState so polling can be tested.
	class IKeyState
	{
	public:
		virtual ~IKeyState() = default;
		[[nodiscard]] virtual bool IsDown(std::uint16_t a_vk) const = 0;
	};

	class Hotkeys
	{
	public:
		Hotkeys() { ResetToDefaults(); }

		void                   ResetToDefaults();
		void                   Set(Action a_action, const KeyCombo& a_combo) { _bind[Index(a_action)] = a_combo; }
		[[nodiscard]] KeyCombo Get(Action a_action) const { return _bind[Index(a_action)]; }

		// Reads [hotkeys]; unknown actions and unparsable combos are skipped and reported in a_errors.
		void Load(const IniFile& a_ini, std::vector<std::string>* a_errors = nullptr);
		void Save(IniFile& a_ini) const;

		// Pairs of actions bound to the same combo.
		[[nodiscard]] std::vector<std::pair<Action, Action>> Conflicts() const;

		// Call once per frame. Returns the actions triggered this frame. Modifiers must match exactly,
		// so Ctrl+F8 does not also fire F8.
		std::vector<Action> Poll(const IKeyState& a_keys, double a_nowSeconds);

		static constexpr double kRepeatDelay = 0.40;
		static constexpr double kRepeatInterval = 0.06;

	private:
		static std::size_t Index(Action a) { return static_cast<std::size_t>(a); }

		std::array<KeyCombo, kActionCount> _bind{};
		std::array<bool, kActionCount>     _wasDown{};
		std::array<double, kActionCount>   _nextRepeat{};
	};

	[[nodiscard]] bool IsComboDown(const KeyCombo& a_combo, const IKeyState& a_keys);

	// "Press a key" capture for rebinding in the overlay. Escape cancels.
	class ComboCapture
	{
	public:
		enum class State { Idle, WaitRelease, Listening };
		enum class Result { Pending, Captured, Cancelled };

		void                  Begin() { _state = State::WaitRelease; }
		void                  Cancel() { _state = State::Idle; }
		[[nodiscard]] bool    Active() const { return _state != State::Idle; }
		Result                Poll(const IKeyState& a_keys);
		[[nodiscard]] KeyCombo Captured() const { return _captured; }

	private:
		State    _state = State::Idle;
		KeyCombo _captured{};
	};
}
