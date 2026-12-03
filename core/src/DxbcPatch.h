#pragma once
// Binary patching of compiled D3D11 shaders (DXBC, shader model 4/5), for the universal camera (UniversalCamera.h).
// No disassembler or assembler: the SHEX/SHDR token stream is walked directly (every operand token describes its own
// length), the SV_Position output is redirected into a spare temp register, and before every `ret` a short epilogue
// writes it back transformed:
//     pos' = pos + D * pos + c      (D, c from rows 0..4 of constant buffer `slot`)
//     unless pos.w == 1 and cb[5].x != 0   (screen-space / orthographic draws stay put)
// An unbound constant buffer reads as zeros, so a patched shader without our buffer bound draws exactly as before.
// The container checksum (DXBC's modified MD5) is recomputed; Checksum() is verified against the game's own shaders.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::dxbc
{
	// DXBC container checksum (bytes 4..19 of the blob).
	void               Checksum(const void* a_blob, std::size_t a_size, std::uint32_t a_out[4]);
	[[nodiscard]] bool ChecksumMatches(const void* a_blob, std::size_t a_size);

	struct PatchInfo
	{
		std::uint32_t programType = 0;  // 1 = vertex shader, 4 = domain shader
		int           posReg = -1;      // the SV_Position output register (o#)
		int           firstTemp = -1;   // first of the 3 temps added
		int           rewrites = 0;     // instructions that wrote the position
		int           epilogues = 0;    // ret/retc instructions the transform was inserted before
	};

	// Patches a vertex (or domain) shader. Returns false (and why) when the shader has no SV_Position output, uses
	// constant buffer `a_slot` itself, indexes outputs relatively, uses class linkage, or anything unexpected.
	bool PatchPositionOutput(const void* a_blob, std::size_t a_size, std::uint32_t a_slot, std::vector<std::uint8_t>& a_out, PatchInfo& a_info,
		std::string& a_why);

	constexpr std::uint32_t kConstantRows = 6;  // float4 rows the epilogue reads: D (4), c, (guard, 0, 0, 0)
}
