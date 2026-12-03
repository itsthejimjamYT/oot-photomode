#pragma once
// Vulkan scene depth (live depth of field, autofocus, recordings), the Vulkan twin of Depth.cpp.
//  - Depth images are tracked from vkCreateImage (TRANSFER_SRC is added to their usage so they can be copied), their
//    views, render passes + framebuffers (also imageless ones) and dynamic rendering (vkCmdBeginRendering(KHR)).
//  - Every render pass / dynamic rendering that uses a depth image counts as one bind; at present the busiest one with
//    the swapchain's aspect (>= 30% of its width) becomes the candidate.
//  - The candidate is copied into photomode's own image right after each render pass that stored it ends, inside the
//    game's command buffer (the image is then in the pass's final layout, which is known): the last copy in a frame is
//    the finished depth.
//  - At present (our own command buffer) the copy is turned into an R32_SFLOAT image of device depth (multisampled
//    depth: sample 0) that the film pass samples at binding 1, and that autofocus probes and recordings read back.
//  - The render pass clear value says which way depth runs (cleared to 0 = reversed-Z).
#include "Renderer.h"

#include <vulkan/vulkan.h>

#include <cstdint>

namespace pm::vkdepth
{
	// From vkCreateDevice: hooks this device's image, render pass and dynamic rendering functions.
	void OnDevice(VkDevice a_dev, VkPhysicalDevice a_phys, PFN_vkGetDeviceProcAddr a_gdpa);

	// Frame boundary (vkQueuePresentKHR): picks the candidate for a swapchain of this size.
	void OnPresent(std::uint32_t a_width, std::uint32_t a_height);
	bool HasScene();  // a scene depth image is picked (the game is drawing a 3D scene, not a loading screen)

	// In photomode's present command buffer, before the film pass: the scene depth as an R32_SFLOAT image of device depth,
	// left in SHADER_READ_ONLY_OPTIMAL. False when there is none (yet) or it belongs to another device.
	// a_reversed: the film pass's depth direction, for the blur's nearest-depth image (NearView).
	bool Prepare(VkDevice a_dev, VkCommandBuffer a_cmd, VkImageView* a_view, std::uint32_t* a_w, std::uint32_t* a_h, bool a_reversed = true);
	// The blur's nearest-depth image (RGBA32F, see depth_resolve_vk.frag) made with a_view by the last Prepare, when its
	// direction matches a_reversed; else null.
	VkImageView NearView(VkImageView a_view, bool a_reversed);
	// The resolved R32_SFLOAT VkImage backing a_view from the last Prepare (TRANSFER_SRC, SHADER_READ_ONLY_OPTIMAL); else null.
	VkImage     ResolvedImage(VkImageView a_view);

	// After Prepare, same command buffer: one texel at (u, v) (0..1, top-left) into a small host buffer (autofocus).
	void RecordProbe(VkCommandBuffer a_cmd, float a_u, float a_v);
	void SetHudHidden(bool a_hidden);  // Vulkan HUD filter: skip the draws of the game's full-size UI pass
	void HudDebug(std::uint32_t a_w, std::uint32_t a_h, std::uint32_t a_from, std::uint32_t a_to);
	void DumpPasses();  // logs one frame of render passes (order, size, attachments, draw counts)
	void SetGridWindow(float u0, float v0, float u1, float v1);  // part of the picture the 8x8 grid covers (0 0 1 1 = all)
	int  ProbeGrid(float* a_out, int a_max);  // raw depths of an 8x8 grid over the picture (from the last probe), -1 = none
	bool ProbeValue(float& a_raw);  // the latest probe (device depth), false until one arrived

	// A game colour view: the image behind it and the image's format, size and usage (false when not tracked).
	struct ColorViewInfo
	{
		VkImage           image = VK_NULL_HANDLE;
		VkFormat          format = VK_FORMAT_UNDEFINED;
		std::uint32_t     w = 0, h = 0, mip = 0, layer = 0, mips = 1, layers = 1;
		VkImageUsageFlags usage = 0;
	};
	bool ColorView(VkImageView a_view, ColorViewInfo& a_out);

	// After Prepare, same command buffer: the whole depth into a host buffer (recordings). Call FinishReadback once that
	// command buffer's fence has signalled.
	bool RecordReadback(VkCommandBuffer a_cmd);
	void FinishReadback(const DepthCaptureFn& a_fn);
}
