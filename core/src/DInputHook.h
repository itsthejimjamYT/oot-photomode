#pragma once
// DirectInput 8 mouse (many older games, Bethesda's among them, read the mouse this way instead of raw input):
// photomode reads the deltas for the universal camera's mouse look and, while it flies, the game gets none.
namespace pm::dinput
{
	void Install();  // hooks IDirectInputDevice8W/A GetDeviceState / GetDeviceData (shared by every DInput device)
}
