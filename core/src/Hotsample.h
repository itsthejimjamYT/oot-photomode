#pragma once
// Hotsampling: make the game window (and so its swap chain) far bigger than the monitor, take the
// photo at that size, then put the window back. Works in any game that renders at its window size
// in windowed/borderless mode and resizes its swap chain on WM_SIZE.
#include <Windows.h>

namespace pm
{
	class Hotsampler
	{
	public:
		bool Begin(HWND a_wnd, int a_width, int a_height);
		bool Resize(int a_width, int a_height);  // while active: a new size (the hotsample ramp's next step)
		void End();
		[[nodiscard]] bool Active() const { return _active; }

		// Call from the subclassed WndProc. Returns true if the message was handled.
		bool HandleMessage(HWND a_wnd, UINT a_msg, WPARAM a_wp, LPARAM a_lp, LRESULT& a_result) const;

	private:
		HWND     _wnd = nullptr;
		bool     _active = false;
		LONG_PTR _style = 0, _exStyle = 0;
		RECT     _rect{};
		int      _w = 0, _h = 0;
	};
}
