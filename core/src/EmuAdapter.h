#pragma once
// Built-in adapter for emulators (PCSX2, DuckStation, mGBA, RPCS3): freeze and frame-step through the emulator's own
// pause / frame-advance hotkeys (read from its settings where it keeps them), and keep photomode's hotkeys away from
// the emulator (F1-F4 save and load states in several of them).
#include "pm/adapter_api.h"

namespace pm::emu
{
	using IsOurKeyFn = bool (*)(unsigned a_vk);

	// The adapter for this process, or nullptr if it isn't a known emulator.
	const PmAdapterV1* Detect();
	[[nodiscard]] bool Active();
	// The emulated picture's display aspect (width / height) from the emulator's settings, 0 = it fills the window.
	[[nodiscard]] float DisplayAspect();
	// Photomode froze the emulator (with its pause key) and it is still paused.
	[[nodiscard]] bool FrozenByUs();
	// Keys photomode itself is pressing: hotkey polling ignores the keyboard meanwhile.
	[[nodiscard]] bool Injecting();
	// Whether photomode can present for the paused emulator (D3D11/D3D12). If not (OpenGL, D3D9), freezing would stall
	// the overlay too, so the adapter drops freeze and step.
	void SetCanHold(bool a_can);
	// Key messages for which a_isOurs says true never reach the emulator's windows (checked again every few seconds for new UI threads).
	void FilterKeys(IsOurKeyFn a_isOurs);
}
