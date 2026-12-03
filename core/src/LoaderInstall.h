#pragma once
#include <filesystem>
#include <string>

namespace pm::loader
{
	enum class State { None, Installed, OtherMod };  // OtherMod: someone else's version.dll is in the game's folder
	State GetState();
	bool  NeedsInstall();              // not installed, or installed under a DLL name this game doesn't load
	bool  Install(std::string& a_why);  // false + reason (anti-cheat nearby, other mod, no write access)
	bool  Remove(std::string& a_why);
	void  CleanUp();                    // at start: delete a loader that was moved aside while the game ran
}
