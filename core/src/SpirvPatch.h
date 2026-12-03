#pragma once
// SPIR-V patching of Vulkan vertex shaders for the universal camera (UniversalCameraVk.cpp), the counterpart of
// DxbcPatch.h. The entry point's clip-space position output (OpDecorate BuiltIn Position on an Output variable, or a
// gl_PerVertex block member) gets, before every OpReturn of the entry function:
//     pos' = pos + D * pos + c       (D rows 0..3, c row 4: six vec4 push constants at `a_pushOffset`)
//     unless pos.w == 1 and row5.x != 0   (screen-space / orthographic draws stay put)
// All-zero push constants give exactly the original position. The push block is new (a Block struct of six vec4s,
// Offset = a_pushOffset + 16 i), or six members appended to the shader's own push constant block (one per entry
// point is allowed). New types are only added when the module doesn't already declare them (no duplicates), the ID
// bound is raised, and SPIR-V >= 1.4 modules get the block in the entry point's interface list.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::spirv
{
	constexpr std::uint32_t kRows = 6;            // vec4 rows: D (4), c, (guard, 0, 0, 0)
	constexpr std::uint32_t kPushBytes = kRows * 16;

	struct PatchInfo
	{
		bool perVertexBlock = false;  // position is a gl_PerVertex member (glslang) rather than its own variable (naga)
		bool appendedToBlock = false; // the shader had its own push constant block
		int  epilogues = 0;           // OpReturns the transform was inserted before
	};

	// True when the module has a Vertex entry point named a_entry (any vertex entry when a_entry is null).
	[[nodiscard]] bool HasVertexEntry(const std::uint32_t* a_code, std::size_t a_words, const char* a_entry = nullptr);

	// Patches the Vertex entry point a_entry ("main" etc.; null = the first vertex entry point). Returns false (and
	// why) when there's no such entry, no Position output, or anything unexpected; a_out is then untouched.
	bool PatchPositionOutput(const std::uint32_t* a_code, std::size_t a_words, const char* a_entry, std::uint32_t a_pushOffset,
		std::vector<std::uint32_t>& a_out, PatchInfo& a_info, std::string& a_why);
}
