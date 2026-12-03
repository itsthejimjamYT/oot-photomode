#include "Vram.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#pragma comment(lib, "dxgi.lib")

namespace pm::vram
{
	Info Query()
	{
		static Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter;
		static bool                                  tried = false;
		if (!tried) {
			tried = true;
			Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
			if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
				SIZE_T                                most = 0;
				Microsoft::WRL::ComPtr<IDXGIAdapter1> a;
				for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; ++i, a.Reset()) {
					DXGI_ADAPTER_DESC1 d{};
					if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.DedicatedVideoMemory <= most) continue;
					Microsoft::WRL::ComPtr<IDXGIAdapter3> a3;
					if (SUCCEEDED(a.As(&a3))) {
						most = d.DedicatedVideoMemory;
						adapter = a3;
					}
				}
			}
		}
		Info out;
		DXGI_QUERY_VIDEO_MEMORY_INFO m{};
		if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &m)) && m.Budget > 0) {
			out.ok = true;
			out.usage = m.CurrentUsage;
			out.budget = m.Budget;
		}
		return out;
	}
}
