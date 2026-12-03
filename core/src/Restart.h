#pragma once

namespace pm
{
	// Starts the game again (same exe, command line, folder, environment) with pm_core loaded before its first
	// instruction, then terminates this process. Returns false (and leaves the game running) if that fails.
	bool RestartGameWithPhotomode();
}
