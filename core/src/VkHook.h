#pragma once
#include <Windows.h>
// Vulkan games and emulators: hooks on the Vulkan loader (device and swapchain creation, present) and the overlay
// renderer (RendererVk, in VkHook.cpp). Photomode must be in the process before the game creates its Vulkan device
// (launch through photomode, or photomode.exe <game> --wait): the device's physical device and queue families are
// only seen at creation.
namespace pm::vk
{
	// Hooks the loader now if vulkan-1.dll is loaded, else as soon as the game loads it.
	void Install();

	// A Vulkan swapchain presents to this window (NVIDIA's "layered on DXGI" present also shows up as a DXGI swap
	// chain on it: photomode must take the Vulkan one and ignore that), or a Vulkan present is running on this thread.
	[[nodiscard]] bool OwnsWindow(HWND a_hwnd);
	[[nodiscard]] bool InPresent();

	// Hookshot / Longshot frame generation takes each finished game frame (the view src, w x h, GENERAL, optional active
	// crop rect { x, y, cropW, cropH }) in cmd. While the renderer's framegen film is on, this records the film pass
	// (blur, look, lights) on the active crop of it in cmd and returns an output view (GENERAL, same w x h) for frame
	// generation to read instead; null = leave src as it is.
	[[nodiscard]] void* FilmBeforeFramegen(void* a_cmd, void* a_src, unsigned a_w, unsigned a_h, const int* a_crop = nullptr);

	// The film shader's warm-up (the driver compiles the blur once after every photomode update), for the on-screen loading
	// indicator (the user 2026-11-28: "a loading icon or something to show how long until blur activates").
	struct BlurLoad
	{
		int    state = 0;      // 0 = nothing to show, 1 = waiting for the game to finish loading, 2 = compiling, 3 = just finished
		double elapsed = 0;    // seconds in this state
		double left = 0;       // seconds left (compiling), from the last real compile on this PC, else an ESTIMATE
		float  fraction = 0;   // 0..1 (compiling)
		int    stage = 0, stages = 0;
		bool   measured = false;  // left comes from an earlier compile on this PC (not the built-in estimate)
	};
	[[nodiscard]] BlurLoad GetBlurLoad();
}
