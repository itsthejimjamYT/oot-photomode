#pragma once

namespace pm::inputblock
{
	using IsOurKeyFn = bool (*)(unsigned a_vk);

	// Hooks the key-state and raw-input functions. a_isOurKey says which keys are live photomode hotkeys right now:
	// those are hidden from the game at all times.
	void Install(IsOurKeyFn a_isOurKey);
	// Key reads from this module are real (the engine adapter flies the camera with them). nullptr = pm_core itself.
	void AllowModule(void* a_module);

	// Mouse: motion = no movement for the game (panel, pickers, flying cameras that read the mouse themselves);
	// buttons = no clicks / wheel (whenever the camera is up).
	void Set(bool a_motion, bool a_buttons);
	// Keyboard: 0 = only photomode's hotkeys hidden, 1 = everything but movement keys (WASD, arrows, Space, Shift, Ctrl:
	// no free camera here, the player is moved to frame the shot), 2 = everything (panel open or a free camera flying).
	void SetKeys(int a_mode);

	// DirectInput mice: their clicks (0 left, 1 right, 2 middle) and wheel (3, notches) for photomode, which may never
	// see them as window messages. The sink is photomode's.
	using MouseSink = void (*)(int a_what, float a_wheel);
	void SetMouseSink(MouseSink a_sink);
	void PushMouse(int a_what, float a_wheel);

	[[nodiscard]] bool ButtonsBlocked();
	[[nodiscard]] bool Blocked();
	[[nodiscard]] bool KeyBlocked(unsigned a_vk);  // for the game, now

	// Around photomode's own raw-input read: it still gets the real data.
	struct Ours
	{
		Ours();
		~Ours();
	};
}
