#pragma once
// Appends one root CBV (vertex shader visibility, at register/space) to a serialized D3D12 root signature, for the
// D3D12 universal camera. Versions 1.0, 1.1 and 1.2 (1.2 differs only in its static sampler struct, which is passed
// through untouched). The game's parameter indices don't change; ours is the last one.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::rootsig
{
	// a_paramIndex = the index of the appended parameter. Fails (with why) when the signature denies vertex-shader
	// root access, is too big for 2 more DWORDs, already binds the register, or doesn't deserialize.
	bool AppendRootCbv(const void* a_blob, std::size_t a_size, std::uint32_t a_register, std::uint32_t a_space, std::vector<std::uint8_t>& a_out,
		std::uint32_t& a_paramIndex, std::string& a_why);
}
