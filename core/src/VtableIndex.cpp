// Vtable slot numbers taken from the SDK's C interface structs, so the hook indices are computed by the
// compiler instead of typed by hand. This file must stay a separate translation unit (CINTERFACE).
#define CINTERFACE
#define D3D11_NO_HELPERS  // the CD3D11_* helper classes need the C++ interfaces
#include <d3d11.h>
#include <d3d12.h>
#include <d3d9.h>
#include <dxgi1_2.h>

#include <cstddef>

namespace pm::vt
{
#define PM_SLOT(Vtbl, Method) static_cast<int>(offsetof(Vtbl, Method) / sizeof(void*))
	int D3D11Ctx_OMSetRenderTargets() { return PM_SLOT(ID3D11DeviceContextVtbl, OMSetRenderTargets); }
	int D3D11Ctx_ClearDepthStencilView() { return PM_SLOT(ID3D11DeviceContextVtbl, ClearDepthStencilView); }
	int D3D12Dev_CreateDepthStencilView() { return PM_SLOT(ID3D12DeviceVtbl, CreateDepthStencilView); }
	int D3D12List_OMSetRenderTargets() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, OMSetRenderTargets); }
	int D3D12List_ClearDepthStencilView() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, ClearDepthStencilView); }
	int D3D12List_ResourceBarrier() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, ResourceBarrier); }
	int D3D12List_RSSetViewports() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, RSSetViewports); }
	int D3D12Dev_CreateGraphicsPipelineState() { return PM_SLOT(ID3D12DeviceVtbl, CreateGraphicsPipelineState); }
	int D3D12Dev_CreateRenderTargetView() { return PM_SLOT(ID3D12DeviceVtbl, CreateRenderTargetView); }
	int D3D12List_DrawInstanced() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, DrawInstanced); }
	int D3D12List_DrawIndexedInstanced() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, DrawIndexedInstanced); }
	int D3D12List_SetPipelineState() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, SetPipelineState); }
	int D3D12List_Reset() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, Reset); }
	int D3D12List_ExecuteIndirect() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, ExecuteIndirect); }
	int D3D12List4_BeginRenderPass() { return PM_SLOT(ID3D12GraphicsCommandList4Vtbl, BeginRenderPass); }
	int D3D12List6_DispatchMesh(){ return PM_SLOT(ID3D12GraphicsCommandList6Vtbl, DispatchMesh); }
	int D3D12Dev2_CreatePipelineState() { return PM_SLOT(ID3D12Device2Vtbl, CreatePipelineState); }
	int D3D11Ctx_RSSetViewports() { return PM_SLOT(ID3D11DeviceContextVtbl, RSSetViewports); }
	int D3D11Ctx_Draw() { return PM_SLOT(ID3D11DeviceContextVtbl, Draw); }
	int D3D11Ctx_DrawIndexed() { return PM_SLOT(ID3D11DeviceContextVtbl, DrawIndexed); }
	int D3D11Ctx_DrawInstanced() { return PM_SLOT(ID3D11DeviceContextVtbl, DrawInstanced); }
	int D3D11Ctx_DrawIndexedInstanced() { return PM_SLOT(ID3D11DeviceContextVtbl, DrawIndexedInstanced); }
	int D3D11Ctx_DrawAuto() { return PM_SLOT(ID3D11DeviceContextVtbl, DrawAuto); }
	int D3D11Ctx_DrawInstancedIndirect() { return PM_SLOT(ID3D11DeviceContextVtbl, DrawInstancedIndirect); }
	int D3D11Ctx_DrawIndexedInstancedIndirect() { return PM_SLOT(ID3D11DeviceContextVtbl, DrawIndexedInstancedIndirect); }
	int D3D11Ctx_OMSetRenderTargetsAndUAVs() { return PM_SLOT(ID3D11DeviceContextVtbl, OMSetRenderTargetsAndUnorderedAccessViews); }
	int D3D12Queue_ExecuteCommandLists() { return PM_SLOT(ID3D12CommandQueueVtbl, ExecuteCommandLists); }
	int Factory_CreateSwapChain() { return PM_SLOT(IDXGIFactoryVtbl, CreateSwapChain); }
	int Factory2_CreateSwapChainForHwnd() { return PM_SLOT(IDXGIFactory2Vtbl, CreateSwapChainForHwnd); }
	int Factory2_CreateSwapChainForCoreWindow() { return PM_SLOT(IDXGIFactory2Vtbl, CreateSwapChainForCoreWindow); }
	int Factory2_CreateSwapChainForComposition() { return PM_SLOT(IDXGIFactory2Vtbl, CreateSwapChainForComposition); }
	int D3D11Dev_CreateVertexShader() { return PM_SLOT(ID3D11DeviceVtbl, CreateVertexShader); }
	int D3D11Ctx_VSSetConstantBuffers() { return PM_SLOT(ID3D11DeviceContextVtbl, VSSetConstantBuffers); }
	int D3D12Dev_CreateRootSignature() { return PM_SLOT(ID3D12DeviceVtbl, CreateRootSignature); }
	int D3D12List_SetGraphicsRootSignature() { return PM_SLOT(ID3D12GraphicsCommandListVtbl, SetGraphicsRootSignature); }
	int D3D12Dev1_CreatePipelineLibrary() { return PM_SLOT(ID3D12Device1Vtbl, CreatePipelineLibrary); }
	int D3D12Lib_LoadGraphicsPipeline() { return PM_SLOT(ID3D12PipelineLibraryVtbl, LoadGraphicsPipeline); }
	int D3D12Lib1_LoadPipeline() { return PM_SLOT(ID3D12PipelineLibrary1Vtbl, LoadPipeline); }
	int D3D9Dev_CreateDepthStencilSurface() { return PM_SLOT(IDirect3DDevice9Vtbl, CreateDepthStencilSurface); }
	int D3D9Dev_SetDepthStencilSurface() { return PM_SLOT(IDirect3DDevice9Vtbl, SetDepthStencilSurface); }
	int D3D9Dev_Clear() { return PM_SLOT(IDirect3DDevice9Vtbl, Clear); }
	int D3D9Surf_GetDesc() { return PM_SLOT(IDirect3DSurface9Vtbl, GetDesc); }
#undef PM_SLOT
}
