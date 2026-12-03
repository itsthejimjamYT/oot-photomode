#pragma once
// Patching of compiled shader model 6 vertex shaders (DXIL = LLVM bitcode in a DXBC-style container) for the
// D3D12 universal camera (UniversalCamera12.h). Same transform as DxbcPatch.h:
//     pos' = pos + D * pos + c      (D, c = rows 0..4 of our constant buffer)
//     unless pos.w == 1 and row 5.x != 0   (screen-space draws stay put)
// Route: DXC's own tools, loaded at runtime (dxcompiler.dll + dxil.dll, see Load()):
//   1. IDxcCompiler::Disassemble -> LLVM IR text (round-trips exactly through the assembler),
//   2. a text edit (PatchText, pure and unit-tested): a new cbuffer in the resource metadata at (register, space),
//      the SV_Position stores in the entry's final block replaced by the transform + new stores,
//   3. IDxcAssembler::AssembleToContainer (rebuilds the signature / PSV0 parts from the module),
//   4. IDxcValidator (dxil.dll) validates and signs it (the runtime refuses unsigned DXIL).
// Our buffer is bound through a root CBV appended to the game's root signature, so with zeros in it the shader
// computes exactly the original position.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::dxil
{
	enum class Kind { Unknown, Dxbc, Dxil };
	[[nodiscard]] Kind Classify(const void* a_blob, std::size_t a_size);  // container with SHEX/SHDR = Dxbc, DXIL part = Dxil

	// Finds dxcompiler.dll + dxil.dll: env PM_DXC_DIR, <photomode>\dxc, an already loaded copy (the game's own),
	// the game's folder. Returns false if not found (DXIL shaders are then left alone). Thread-safe, loads once.
	bool                      Load(const std::wstring& a_photomodeDir);
	[[nodiscard]] bool        Loaded();
	[[nodiscard]] std::string LoadedFrom();

	// The text edit alone. a_out = the patched module text.
	bool PatchText(const std::string& a_ll, std::uint32_t a_register, std::uint32_t a_space, std::string& a_out, std::string& a_why);

	// Whole pipeline (thread-safe; needs Load()). a_out = a signed container.
	bool PatchPositionOutput(const void* a_blob, std::size_t a_size, std::uint32_t a_register, std::uint32_t a_space, std::vector<std::uint8_t>& a_out,
		std::string& a_why);

	// For tests: compile HLSL with the loaded dxcompiler (and sign it).
	bool Compile(const std::string& a_hlsl, const wchar_t* a_profile, std::vector<std::uint8_t>& a_out, std::string& a_errors);
	bool Disassemble(const void* a_blob, std::size_t a_size, std::string& a_out);
	bool Assemble(const std::string& a_ll, std::vector<std::uint8_t>& a_out, std::string& a_why);  // LLVM IR text -> signed container

	constexpr std::uint32_t kConstantRows = 6;  // float4 rows: D (4), c, (guard, 0, 0, 0)
}
