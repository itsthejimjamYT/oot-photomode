#pragma once
// Universal free camera for Vulkan games (beta): the Vulkan half of UniversalCamera.h (which owns the pose, fly input,
// mouse look and the `ucam` commands).
//
// Every graphics pipeline's vertex stage is patched (SpirvPatch.h) to output pos' = pos + D pos + c, with D, c read
// from six vec4 push constants that photomode adds to every pipeline layout (vkCreatePipelineLayout: a new VERTEX
// range above the game's own ranges, or the game's vertex range extended; skipped when maxPushConstantsSize has no
// room). Shader modules are only remembered at vkCreateShaderModule; the patched copy is made per pipeline (the push
// offset depends on its layout) and destroyed right after vkCreateGraphicsPipelines. Inline modules
// (VkShaderModuleCreateInfo chained to the stage, maintenance5) and pipeline libraries are handled; VK_EXT_shader_object
// isn't (not used by wgpu).
//
// After each vkCmdBindPipeline of a patched pipeline photomode pushes the rows: the camera move while the current render
// pass draws into the scene depth buffer and the camera is floating, zeros (= the original position) otherwise.
// Scene depth (minimal local heuristic, to be merged with VkDepth.*): of the depth attachments with the swapchain's
// aspect and >= 30% of its width, the one with the most pipeline binds last frame. Its depth clear value (0 = reversed-Z)
// and the viewport sign (wgpu flips y with a negative viewport) are picked up on the way.
//
// Like the D3D11 version the game must start with it on (env PM_UCAM=1 or the Rig toggle) and photomode must be in the
// process before the game creates its device (`photomode.exe <exe> --wait`).
#include <string>

namespace pm::ucamvk
{
	void OnDevice(void* a_device, void* a_physicalDevice, void* a_getDeviceProcAddr, void* a_getPhysProps);  // VkHook: vkCreateDevice
	void OnPresent(unsigned a_w, unsigned a_h);  // VkHook: every vkQueuePresentKHR (swapchain extent)
	void OnEnable();                             // ucam::Enable(true): hooks the known device now if not yet
	[[nodiscard]] int         Patched();         // vertex stages patched
	[[nodiscard]] bool        Active();          // device hooks in place
	[[nodiscard]] std::string Status();
	void                      Command(const std::string& a_args);  // `ucam yflip auto|on|off`, `ucam vkdepth`
	void                      FlipVertical(bool a_on);  // this game's up / down came out mirrored: use the other convention
	bool                      VerticalFlipped();
}
