#pragma once
#include <d3d12.h>
#include <dxgi.h>

#include <mutex>

namespace pm::hooks
{
	// Hooks IDXGISwapChain::Present/Present1/ResizeBuffers and ID3D12CommandQueue::ExecuteCommandLists
	// (vtable addresses taken from throwaway dummy objects). Calls into Photomode from the game's present thread.
	bool Install();

	// The queue that presents this swap chain (recorded at creation, or found inside the swap chain object, or the
	// device's only graphics queue). nullptr when unknown: then photomode must not draw on D3D12 at all.
	ID3D12CommandQueue* QueueForSwapChain(IDXGISwapChain* a_sc, ID3D12Device* a_device);
	// photomode's own queue (the overlay's texture uploads): never taken for one of the game's
	void                MarkOwnQueue(ID3D12CommandQueue* a_queue);

	// Hooks a function that another part of photomode may hook too (the Vulkan camera and Vulkan depth share ten driver
	// functions): the second detour is chained in front of the first (game -> second -> first -> driver). Enabled.
	// Returns MH_OK (as an int) on success.
	int HookShared(void* a_target, void* a_detour, void** a_original);

	// Held for every DXGI present (the game's and photomode's own keep-alive presents), so they never overlap.
	std::recursive_mutex& PresentMutex();
}
