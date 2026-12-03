#pragma once
// Video memory of the game's GPU, as Windows accounts it for THIS process (photomode runs inside the game, so this is
// the game's use). Used to keep hotsampling from running the card out of memory: at 7680x5120 Silent Hill 2 filled the
// RTX 5070's 12 GB and froze the whole PC (2026-11-08).
#include <cstdint>

namespace pm::vram
{
	struct Info
	{
		bool          ok = false;
		std::uint64_t usage = 0;   // bytes this process uses in the GPU's own memory
		std::uint64_t budget = 0;  // what the OS lets it use before paging (less than the card's size)
	};
	// The adapter with the most dedicated memory (the discrete GPU; the game runs there).
	Info Query();
}
