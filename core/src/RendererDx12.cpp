#include "Depth.h"
#include "Hooks.h"
#include "Log.h"
#include "Renderer.h"

#include <d3dcompiler.h>
#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <wrl/client.h>

#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace pm
{
	namespace
	{
		constexpr UINT kSrvCount = 64;

		void Barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = r;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = from;
			b.Transition.StateAfter = to;
			l->ResourceBarrier(1, &b);
		}

		class RendererDx12 final : public IRenderer
		{
		public:
			const char* Api() const override { return "DirectX 12"; }

			bool Init(IDXGISwapChain* sc) override
			{
				if (FAILED(sc->GetDevice(IID_PPV_ARGS(&_dev)))) return false;
				depth::HookDevice12(_dev.Get());  // (late injection into a game with its own Agility SDK runtime)
				_queue = hooks::QueueForSwapChain(sc, _dev.Get());
				if (!_queue) return false;  // present queue not known (yet): never guess, drawing on the wrong queue removes the device

				DXGI_SWAP_CHAIN_DESC sd{};
				sc->GetDesc(&sd);
				_format = sd.BufferDesc.Format;
				if (!BuildFrames(sd.BufferCount)) return false;

				D3D12_DESCRIPTOR_HEAP_DESC srv{ D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCount, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
				if (FAILED(_dev->CreateDescriptorHeap(&srv, IID_PPV_ARGS(&_srvHeap)))) return false;
				_srvInc = _dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				_srvUsed.assign(kSrvCount, false);

				if (FAILED(_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_fence)))) return false;
				_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

				// ImGui uploads its textures (the font atlas, on the first frame and when the UI size changes) on this queue
				// and then waits for them without a timeout. On the game's own queue that wait can never end: with DLSS frame
				// generation the present runs on its own thread while the game's queue waits for that very present (the
				// game froze right after photomode attached). Uploads go on a queue of photomode's own.
				D3D12_COMMAND_QUEUE_DESC uq{ D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
				if (FAILED(_dev->CreateCommandQueue(&uq, IID_PPV_ARGS(&_uploadQueue)))) return false;
				hooks::MarkOwnQueue(_uploadQueue.Get());
				ImGui_ImplDX12_InitInfo info;
				info.Device = _dev.Get();
				info.CommandQueue = _uploadQueue.Get();
				info.NumFramesInFlight = static_cast<int>(sd.BufferCount);
				info.RTVFormat = ToViewFormat(_format);
				info.DSVFormat = DXGI_FORMAT_UNKNOWN;
				info.UserData = this;
				info.SrvDescriptorHeap = _srvHeap.Get();
				info.SrvDescriptorAllocFn = [](ImGui_ImplDX12_InitInfo* i, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu) {
					static_cast<RendererDx12*>(i->UserData)->AllocSrv(cpu, gpu);
				};
				info.SrvDescriptorFreeFn = [](ImGui_ImplDX12_InitInfo* i, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE) {
					static_cast<RendererDx12*>(i->UserData)->FreeSrv(cpu);
				};
				if (!ImGui_ImplDX12_Init(&info)) return false;
				_imgui = true;
				if (!InitFilm()) log::Info("dx12: film pass unavailable (camera exposure won't show live)");
				log::Info("dx12: overlay ready ({} back buffers, format {})", sd.BufferCount, static_cast<int>(_format));
				return true;
			}

			bool InitFilm()
			{
				ComPtr<ID3DBlob> vs, ps, psRot;
				if (!CompileFilmShaders(reinterpret_cast<void**>(vs.GetAddressOf()), reinterpret_cast<void**>(ps.GetAddressOf()), reinterpret_cast<void**>(psRot.GetAddressOf()))) return false;
				_psRotBlob = psRot;
				_vsBlob = vs;
				_psBlob = ps;

				D3D12_DESCRIPTOR_RANGE range0{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
				D3D12_DESCRIPTOR_RANGE range1{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0 };
				D3D12_DESCRIPTOR_RANGE range2{ D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 2, 0, 0 };  // film recipe LUT
				D3D12_ROOT_PARAMETER   params[4]{};
				params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
				params[0].Constants = { 0, 0, kFilmRootDwords };
				params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				params[1].DescriptorTable = { 1, &range0 };
				params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				params[2].DescriptorTable = { 1, &range1 };
				params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				params[3].DescriptorTable = { 1, &range2 };
				params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				D3D12_STATIC_SAMPLER_DESC smp{};
				smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
				smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
				smp.MaxLOD = D3D12_FLOAT32_MAX;
				smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
				D3D12_ROOT_SIGNATURE_DESC rs{ 4, params, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_NONE };
				ComPtr<ID3DBlob>          blob, err;
				if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return false;
				if (FAILED(_dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&_filmRoot)))) return false;
				AllocSrv(&_filmSrvCpu, &_filmSrvGpu);
				// two depth slots, swapped whenever the depth copy is re-created, so an in-flight frame keeps its descriptor
				for (int i = 0; i < 2; ++i) {
					AllocSrv(&_depthSrvCpu[i], &_depthSrvGpu[i]);
					D3D12_SHADER_RESOURCE_VIEW_DESC nd{};
					nd.Format = DXGI_FORMAT_R32_FLOAT;
					nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					nd.Texture2D.MipLevels = 1;
					_dev->CreateShaderResourceView(nullptr, &nd, _depthSrvCpu[i]);  // null descriptor until depth exists
				}
				AllocSrv(&_srcColorCpu, &_srcColorGpu);  // recorded frames (replay)
				AllocSrv(&_srcDepthCpu, &_srcDepthGpu);
				AllocSrv(&_lutCpu, &_lutGpu);  // film recipe LUT: a null descriptor until a recipe is chosen
				{
					D3D12_SHADER_RESOURCE_VIEW_DESC nd{};
					nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
					nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					nd.Texture2D.MipLevels = 1;
					if (_lutCpu.ptr) _dev->CreateShaderResourceView(nullptr, &nd, _lutCpu);
				}
				return _filmSrvCpu.ptr != 0 && _depthSrvCpu[1].ptr != 0 && _srcDepthCpu.ptr != 0 && _lutCpu.ptr != 0;
			}

			// The depth copy's descriptor for this frame, or false if there's no depth yet.
			bool DepthDescriptor(D3D12_GPU_DESCRIPTOR_HANDLE& out)
			{
				std::uint64_t gen = 0;
				DXGI_FORMAT   fmt = DXGI_FORMAT_UNKNOWN;
				ID3D12Resource* tex = depth::Dx12Texture(&gen, &fmt);
				if (!tex) return false;
				if (gen != _depthGen) {
					WaitIdle();  // rare (resize): make sure no frame still reads the slot we're about to rewrite
					_depthSlot ^= 1;
					D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = fmt;
					sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					sd.Texture2D.MipLevels = 1;
					_dev->CreateShaderResourceView(tex, &sd, _depthSrvCpu[_depthSlot]);
					_depthGen = gen;
				}
				out = _depthSrvGpu[_depthSlot];
				return true;
			}

			void SetHold(int mode) override { _hold = mode; }
			bool CanHold() const override { return true; }
			bool EnsureHeld(const D3D12_RESOURCE_DESC& bbDesc)
			{
				if (_hold == kHoldNone) return false;
				if (_held) {
					const auto d = _held->GetDesc();
					if (d.Width != bbDesc.Width || d.Height != bbDesc.Height || d.Format != bbDesc.Format) {
						_held.Reset();
						_heldValid = false;
					}
				}
				if (!_held) {
					D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
					D3D12_RESOURCE_DESC   d = bbDesc;
					d.MipLevels = 1;
					d.DepthOrArraySize = 1;
					d.Flags = D3D12_RESOURCE_FLAG_NONE;
					if (FAILED(_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&_held))))
						return false;
					_heldState = D3D12_RESOURCE_STATE_COPY_DEST;
					_heldValid = false;
				}
				return true;
			}

			bool EnsureFilm(const D3D12_RESOURCE_DESC& bbDesc)
			{
				if (!_filmRoot) return false;
				const DXGI_FORMAT viewFmt = ToViewFormat(bbDesc.Format);
				if (!_filmPso || _filmPsoFormat != viewFmt) {
					_filmPso.Reset();
					_rotPso.Reset();
					D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
					p.pRootSignature = _filmRoot.Get();
					p.VS = { _vsBlob->GetBufferPointer(), _vsBlob->GetBufferSize() };
					p.PS = { _psBlob->GetBufferPointer(), _psBlob->GetBufferSize() };
					p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
					p.SampleMask = UINT_MAX;
					p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
					p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
					p.RasterizerState.DepthClipEnable = TRUE;
					p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
					p.NumRenderTargets = 1;
					p.RTVFormats[0] = viewFmt;
					p.SampleDesc = { 1, 0 };
					if (FAILED(_dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&_filmPso)))) return false;
					_filmPsoFormat = viewFmt;
					_rotPso.Reset();
					if (_psRotBlob) {
						p.PS = { _psRotBlob->GetBufferPointer(), _psRotBlob->GetBufferSize() };
						_dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&_rotPso));
					}
				}
				if (_filmTex) {
					const auto d = _filmTex->GetDesc();
					if (d.Width != bbDesc.Width || d.Height != bbDesc.Height || d.Format != ToTypeless(bbDesc.Format)) _filmTex.Reset();
				}
				if (!_filmTex) {
					D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
					D3D12_RESOURCE_DESC   d = bbDesc;
					d.Format = ToTypeless(bbDesc.Format);
					d.MipLevels = 1;
					d.DepthOrArraySize = 1;
					d.Flags = D3D12_RESOURCE_FLAG_NONE;
					if (FAILED(_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
							IID_PPV_ARGS(&_filmTex))))
						return false;
					_filmState = D3D12_RESOURCE_STATE_COPY_DEST;
					D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = viewFmt;
					sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					sd.Texture2D.MipLevels = 1;
					_dev->CreateShaderResourceView(_filmTex.Get(), &sd, _filmSrvCpu);
				}
				return true;
			}

			void NewFrame() override { ImGui_ImplDX12_NewFrame(); }

			bool Submit(IDXGISwapChain* sc, const FilmParams& film, const CaptureRequest& cap, const SourceFrame* source, ImDrawData* draw) override
			{
				const bool wantColor = cap.color != nullptr;
				if (_dead) return !wantColor;
				if (const HRESULT why = _dev->GetDeviceRemovedReason(); FAILED(why)) {
					_dead = true;  // never touch a removed device again
					log::Info("dx12: the device was removed (0x{:08X}); photomode stops drawing", static_cast<unsigned>(why));
					return !wantColor;
				}
				ComPtr<IDXGISwapChain3> sc3;
				if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return !wantColor;
				DXGI_SWAP_CHAIN_DESC sd{};
				sc->GetDesc(&sd);
				if (sd.BufferCount != _frames.size() && !BuildFrames(sd.BufferCount)) return !wantColor;

				const UINT idx = sc3->GetCurrentBackBufferIndex();
				Frame&     f = _frames[idx];
				WaitFor(f.fenceValue);
				if (f.probePending && f.probe) {  // this slot's depth probe has finished (its fence passed)
					void*       m = nullptr;
					D3D12_RANGE rr{ 0, 16 };
					if (SUCCEEDED(f.probe->Map(0, &rr, &m))) {
						_probeVal = DecodeDepthTexel(static_cast<const std::uint8_t*>(m), f.probeFmt);
						_probeHave = true;
						D3D12_RANGE none{ 0, 0 };
						f.probe->Unmap(0, &none);
					}
					f.probePending = false;
				}
				if (!f.backBuffer && FAILED(sc->GetBuffer(idx, IID_PPV_ARGS(&f.backBuffer)))) return !wantColor;

				const auto rd = f.backBuffer->GetDesc();
				const auto fmt = ToPixelFormat(rd.Format);
				bool       doCapture = wantColor;
				if (doCapture && (fmt == PixelFormat::Unsupported || rd.SampleDesc.Count > 1)) {
					log::Info("capture: back buffer format {} / {} samples not supported yet", static_cast<int>(rd.Format), rd.SampleDesc.Count);
					doCapture = false;
				}
				const bool useSource = source && source->rgba && source->w && fmt != PixelFormat::Unsupported && EnsureSource(*source);
				const bool doDraw = draw && draw->CmdListsCount > 0;
				const bool doFilm = (film.enabled > 0.5F || useSource) && fmt != PixelFormat::Unsupported && rd.SampleDesc.Count == 1 && EnsureFilm(rd);
				std::uint64_t   depthGen = 0;
				DXGI_FORMAT     depthFmt = DXGI_FORMAT_UNKNOWN;
				ID3D12Resource* depthTex = cap.depth && !useSource ? depth::Dx12Texture(&depthGen, &depthFmt) : nullptr;
				const bool doRot = film.rotate != 0.0F && fmt != PixelFormat::Unsupported && rd.SampleDesc.Count == 1 && EnsureFilm(rd) && _rotPso;
				const int  hold = rd.SampleDesc.Count == 1 && EnsureHeld(rd) && (_hold == kHoldSave || _heldValid) ? _hold : kHoldNone;
				_hold = kHoldNone;
				std::uint64_t   probeGen = 0;
				DXGI_FORMAT     probeSrv = DXGI_FORMAT_UNKNOWN;
				ID3D12Resource* probeTex = _probeWant && !useSource ? depth::Dx12Texture(&probeGen, &probeSrv) : nullptr;
				_probeWant = false;
				if (!doCapture && !doDraw && !doFilm && !doRot && !depthTex && !probeTex && hold == kHoldNone) return !wantColor;

				f.allocator->Reset();
				_list->Reset(f.allocator.Get(), nullptr);
				ID3D12Resource* bb = f.backBuffer.Get();

				D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_PRESENT;
				auto to = [&](D3D12_RESOURCE_STATES next) {
					if (state != next) Barrier(_list.Get(), bb, state, next);
					state = next;
				};
				D3D12_CPU_DESCRIPTOR_HANDLE rtv = _rtvHeap->GetCPUDescriptorHandleForHeapStart();
				rtv.ptr += static_cast<SIZE_T>(idx) * _rtvInc;
				D3D12_RENDER_TARGET_VIEW_DESC rtvDesc{};
				rtvDesc.Format = ToViewFormat(rd.Format);
				rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
				_dev->CreateRenderTargetView(bb, &rtvDesc, rtv);

				if (hold == kHoldSave) {  // a paused emulator: keep its clean frame
					to(D3D12_RESOURCE_STATE_COPY_SOURCE);
					if (_heldState != D3D12_RESOURCE_STATE_COPY_DEST) Barrier(_list.Get(), _held.Get(), _heldState, D3D12_RESOURCE_STATE_COPY_DEST);
					_list->CopyResource(_held.Get(), bb);
					Barrier(_list.Get(), _held.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
					_heldState = D3D12_RESOURCE_STATE_COPY_SOURCE;
					_heldValid = true;
				} else if (hold == kHoldRestore) {  // ... and bring it back for a frame photomode presents
					to(D3D12_RESOURCE_STATE_COPY_DEST);
					if (_heldState != D3D12_RESOURCE_STATE_COPY_SOURCE) Barrier(_list.Get(), _held.Get(), _heldState, D3D12_RESOURCE_STATE_COPY_SOURCE);
					_heldState = D3D12_RESOURCE_STATE_COPY_SOURCE;
					_list->CopyResource(bb, _held.Get());
				}

				if (useSource) RecordSourceUpload(*source);

				D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
				UINT64                             total = 0;
				auto captureColor = [&] {
					_dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
					if (!EnsureReadback(total)) {
						doCapture = false;
						return;
					}
					to(D3D12_RESOURCE_STATE_COPY_SOURCE);
					D3D12_TEXTURE_COPY_LOCATION dst{};
					dst.pResource = _readback.Get();
					dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
					dst.PlacedFootprint = fp;
					D3D12_TEXTURE_COPY_LOCATION src{};
					src.pResource = bb;
					src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
				};
				if (doCapture && cap.beforeFilm) captureColor();  // the raw game frame (recording)

				if (doFilm) {
					FilmParams                  fp2 = film;
					if ((fp2.gradeOn > 0.5F || fp2.lightsOn > 1.5F) && !RecordLutUpload()) {  // (the screen lights live in the LUT's extra rows)
						fp2.gradeOn = 0.0F;
						if (fp2.lightsOn > 1.5F) fp2.lightsOn = 1.0F;  // the older two-light path
					}
					D3D12_GPU_DESCRIPTOR_HANDLE colorGpu = _filmSrvGpu;
					D3D12_GPU_DESCRIPTOR_HANDLE depthGpu = _depthSrvGpu[_depthSlot];
					if (useSource) {
						// a recorded frame replaces the game's image; its depth is the recorded log distance
						colorGpu = _srcColorGpu;
						if (_srcHasDepth) {
							depthGpu = _srcDepthGpu;
							fp2.depthMode = 1.0F;
							fp2.depthUsedW = fp2.depthUsedH = 0.0F;
						} else {
							WithoutDepth(fp2);
						}
					} else {
						// back buffer -> our texture, then draw the developed image back over it
						to(D3D12_RESOURCE_STATE_COPY_SOURCE);
						if (_filmState != D3D12_RESOURCE_STATE_COPY_DEST) Barrier(_list.Get(), _filmTex.Get(), _filmState, D3D12_RESOURCE_STATE_COPY_DEST);
						_list->CopyResource(_filmTex.Get(), bb);
						Barrier(_list.Get(), _filmTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
						_filmState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
						if (NeedsDepth(fp2) && !DepthDescriptor(depthGpu)) WithoutDepth(fp2);
					}
					to(D3D12_RESOURCE_STATE_RENDER_TARGET);
					D3D12_VIEWPORT vp{ 0, 0, static_cast<float>(rd.Width), static_cast<float>(rd.Height), 0, 1 };
					D3D12_RECT     sr{ 0, 0, static_cast<LONG>(rd.Width), static_cast<LONG>(rd.Height) };
					_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
					_list->RSSetViewports(1, &vp);
					_list->RSSetScissorRects(1, &sr);
					_list->SetGraphicsRootSignature(_filmRoot.Get());
					_list->SetPipelineState(_filmPso.Get());
					ID3D12DescriptorHeap* heaps[] = { _srvHeap.Get() };
					_list->SetDescriptorHeaps(1, heaps);
					_list->SetGraphicsRoot32BitConstants(0, kFilmRootDwords, &fp2, 0);
					_list->SetGraphicsRootDescriptorTable(1, colorGpu);
					_list->SetGraphicsRootDescriptorTable(2, depthGpu);
					_list->SetGraphicsRootDescriptorTable(3, _lutGpu);
					_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
					_list->DrawInstanced(3, 1, 0, 0);
				}

				if (doCapture && !cap.beforeFilm) captureColor();  // the developed photo
				if (probeTex) RecordProbe(f, probeTex);  // universal autofocus: one depth texel

				if (doRot) {  // a vertical frame rendered sideways: shown upright (after the capture: the photo is turned on the CPU)
					to(D3D12_RESOURCE_STATE_COPY_SOURCE);
					if (_filmState != D3D12_RESOURCE_STATE_COPY_DEST) Barrier(_list.Get(), _filmTex.Get(), _filmState, D3D12_RESOURCE_STATE_COPY_DEST);
					_list->CopyResource(_filmTex.Get(), bb);
					Barrier(_list.Get(), _filmTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
					_filmState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
					to(D3D12_RESOURCE_STATE_RENDER_TARGET);
					D3D12_VIEWPORT vp{ 0, 0, static_cast<float>(rd.Width), static_cast<float>(rd.Height), 0, 1 };
					D3D12_RECT     sr{ 0, 0, static_cast<LONG>(rd.Width), static_cast<LONG>(rd.Height) };
					_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
					_list->RSSetViewports(1, &vp);
					_list->RSSetScissorRects(1, &sr);
					_list->SetGraphicsRootSignature(_filmRoot.Get());
					_list->SetPipelineState(_rotPso.Get());
					ID3D12DescriptorHeap* heaps[] = { _srvHeap.Get() };
					_list->SetDescriptorHeaps(1, heaps);
					_list->SetGraphicsRoot32BitConstants(0, kFilmRootDwords, &film, 0);
					_list->SetGraphicsRootDescriptorTable(1, _filmSrvGpu);
					_list->SetGraphicsRootDescriptorTable(2, _depthSrvGpu[_depthSlot]);
					_list->SetGraphicsRootDescriptorTable(3, _lutGpu);
					_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
					_list->DrawInstanced(3, 1, 0, 0);
				}

				// depth readback (recording): the depth copy sits in PIXEL_SHADER_RESOURCE; plane 0 is the depth
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT dfp{};
				UINT64                             dtotal = 0;
				D3D12_RESOURCE_DESC                ddesc{};
				if (depthTex) {
					ddesc = depthTex->GetDesc();
					_dev->GetCopyableFootprints(&ddesc, 0, 1, 0, &dfp, nullptr, nullptr, &dtotal);
					if (EnsureBuffer(_depthReadback, _depthReadbackSize, dtotal, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST)) {
						Barrier(_list.Get(), depthTex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
						D3D12_TEXTURE_COPY_LOCATION dst{};
						dst.pResource = _depthReadback.Get();
						dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
						dst.PlacedFootprint = dfp;
						D3D12_TEXTURE_COPY_LOCATION src{};
						src.pResource = depthTex;
						src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
						_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
						Barrier(_list.Get(), depthTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
					} else {
						depthTex = nullptr;
					}
				}

				if (doDraw) {
					to(D3D12_RESOURCE_STATE_RENDER_TARGET);
					_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
					ID3D12DescriptorHeap* heaps[] = { _srvHeap.Get() };
					_list->SetDescriptorHeaps(1, heaps);
					ImGui_ImplDX12_RenderDrawData(draw, _list.Get());
				}
				to(D3D12_RESOURCE_STATE_PRESENT);
				_list->Close();

				ID3D12CommandList* lists[] = { _list.Get() };
				_queue->ExecuteCommandLists(1, lists);
				_queue->Signal(_fence.Get(), ++_fenceValue);
				f.fenceValue = _fenceValue;

				if (!doCapture && !depthTex) return !wantColor;
				WaitFor(_fenceValue);  // the pixels are needed now; a one-frame stall is fine for photos and recording
				D3D12_RANGE none{ 0, 0 };
				if (doCapture) {
					void*       mapped = nullptr;
					D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(total) };
					if (SUCCEEDED(_readback->Map(0, &readRange, &mapped))) {
						(*cap.color)(static_cast<const std::uint8_t*>(mapped) + fp.Offset, fp.Footprint.RowPitch, static_cast<std::uint32_t>(rd.Width),
							rd.Height, fmt);
						_readback->Unmap(0, &none);
					} else {
						doCapture = false;
					}
				}
				if (depthTex) {
					void*       mapped = nullptr;
					D3D12_RANGE readRange{ 0, static_cast<SIZE_T>(dtotal) };
					if (SUCCEEDED(_depthReadback->Map(0, &readRange, &mapped))) {
						(*cap.depth)(static_cast<const std::uint8_t*>(mapped) + dfp.Offset, dfp.Footprint.RowPitch, dfp.Footprint.Width,
							dfp.Footprint.Height, dfp.Footprint.Format);
						_depthReadback->Unmap(0, &none);
					}
				}
				return doCapture || !wantColor;
			}

			void SetGradeLut(const GradeLut& lut) override { _lut = lut; }

			void RequestDepthProbe(float u, float v) override
			{
				_probeU = u;
				_probeV = v;
				_probeWant = true;
			}
			bool DepthProbe(float& raw) const override
			{
				raw = _probeVal;
				return _probeHave;
			}
			// One texel of the depth copy (left in PIXEL_SHADER_RESOURCE by depth::) into this frame slot's readback buffer;
			// it's read when the slot comes round again, after its fence.
		private:
			struct Frame;  // (defined below)

		public:
			void RecordProbe(Frame& f, ID3D12Resource* tex)
			{
				const auto d = tex->GetDesc();
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
				_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, nullptr);  // plane 0's format (depth)
				fp.Offset = 0;
				fp.Footprint.Width = 1;
				fp.Footprint.Height = 1;
				fp.Footprint.Depth = 1;
				fp.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
				UINT64 have = f.probe ? f.probe->GetDesc().Width : 0;
				if (!EnsureBuffer(f.probe, have, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST)) return;
				const auto st = depth::GetStatus();
				const UINT uw = st.usedW ? st.usedW : static_cast<UINT>(d.Width), uh = st.usedH ? st.usedH : d.Height;
				const UINT x = std::min<UINT>(uw - 1, static_cast<UINT>(std::clamp(_probeU, 0.0F, 1.0F) * uw));
				const UINT y = std::min<UINT>(uh - 1, static_cast<UINT>(std::clamp(_probeV, 0.0F, 1.0F) * uh));
				Barrier(_list.Get(), tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
				D3D12_TEXTURE_COPY_LOCATION dst{};
				dst.pResource = f.probe.Get();
				dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				dst.PlacedFootprint = fp;
				D3D12_TEXTURE_COPY_LOCATION src{};
				src.pResource = tex;
				src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				src.SubresourceIndex = 0;
				const D3D12_BOX box{ x, y, 0, x + 1, y + 1, 1 };
				_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
				Barrier(_list.Get(), tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
				f.probePending = true;
				f.probeFmt = depth::DepthTypeless(d.Format) != DXGI_FORMAT_UNKNOWN ? depth::DepthTypeless(d.Format) : d.Format;
			}

			// ---- film recipe LUT: created once per size, uploaded when the recipe changes (recorded into _list) ----
			bool RecordLutUpload()
			{
				if (!_lut.rgba || _lut.n < 2 || _lut.rows < _lut.n + kLutExtraRows) return false;
				const UINT w = _lut.n * _lut.n, h = _lut.n + kLutExtraRows;
				if (_lutTex) {
					const auto d = _lutTex->GetDesc();
					if (d.Width != w || d.Height != h) {
						WaitIdle();
						_lutTex.Reset();
					}
				}
				if (!_lutTex) {
					D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
					D3D12_RESOURCE_DESC   d{};
					d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
					d.Width = w;
					d.Height = h;
					d.DepthOrArraySize = 1;
					d.MipLevels = 1;
					d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
					d.SampleDesc = { 1, 0 };
					if (FAILED(_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&_lutTex))))
						return false;
					UINT64 bytes = 0;
					_dev->GetCopyableFootprints(&d, 0, 1, 0, nullptr, nullptr, nullptr, &bytes);
					if (_lutMap && _lutUp) _lutUp->Unmap(0, nullptr);
					_lutMap = nullptr;
					if (!EnsureBuffer(_lutUp, _lutUpSize, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ) || FAILED(_lutUp->Map(0, nullptr, &_lutMap)))
						return false;
					D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
					sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					sd.Texture2D.MipLevels = 1;
					_dev->CreateShaderResourceView(_lutTex.Get(), &sd, _lutCpu);
					_lutVersion = ~0ULL;
				}
				if (_lutVersion == _lut.version) return true;
				WaitIdle();  // the upload buffer may still be read by an earlier frame
				const auto                         d = _lutTex->GetDesc();
				D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
				_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
				for (UINT y = 0; y < h; ++y)
					std::memcpy(static_cast<std::uint8_t*>(_lutMap) + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch, _lut.rgba + static_cast<std::size_t>(y) * w * 4, w * 4);
				Barrier(_list.Get(), _lutTex.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
				D3D12_TEXTURE_COPY_LOCATION dst{};
				dst.pResource = _lutTex.Get();
				dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				D3D12_TEXTURE_COPY_LOCATION src{};
				src.pResource = _lutUp.Get();
				src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				src.PlacedFootprint = fp;
				_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
				Barrier(_list.Get(), _lutTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
				_lutVersion = _lut.version;
				return true;
			}

			// ---- recorded frames (replay) ----
			bool EnsureSource(const SourceFrame& s)
			{
				auto make = [&](ComPtr<ID3D12Resource>& tex, ComPtr<ID3D12Resource>& up, void*& upMap, UINT64& upSize, std::uint32_t w,
								std::uint32_t h, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE srv) {
					if (tex) {
						const auto d = tex->GetDesc();
						if (d.Width == w && d.Height == h) return true;
						WaitIdle();
						tex.Reset();
					}
					D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
					D3D12_RESOURCE_DESC   d{};
					d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
					d.Width = w;
					d.Height = h;
					d.DepthOrArraySize = 1;
					d.MipLevels = 1;
					d.Format = fmt;
					d.SampleDesc = { 1, 0 };
					if (FAILED(_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
							IID_PPV_ARGS(&tex))))
						return false;
					UINT64 bytes = 0;
					_dev->GetCopyableFootprints(&d, 0, 1, 0, nullptr, nullptr, nullptr, &bytes);
					if (upMap && up) up->Unmap(0, nullptr);
					upMap = nullptr;
					if (!EnsureBuffer(up, upSize, bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ) || FAILED(up->Map(0, nullptr, &upMap)))
						return false;
					D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = fmt;
					sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					sd.Texture2D.MipLevels = 1;
					_dev->CreateShaderResourceView(tex.Get(), &sd, srv);
					_srcVersion = ~0ULL;  // force an upload into the new texture
					return true;
				};
				if (!make(_srcColor, _srcColorUp, _srcColorMap, _srcColorUpSize, s.w, s.h, DXGI_FORMAT_R8G8B8A8_UNORM, _srcColorCpu)) return false;
				_srcHasDepth = s.depth && s.dw && s.dh &&
				               make(_srcDepth, _srcDepthUp, _srcDepthMap, _srcDepthUpSize, s.dw, s.dh, DXGI_FORMAT_R16_UNORM, _srcDepthCpu);
				return true;
			}

			void RecordSourceUpload(const SourceFrame& s)
			{
				if (s.version == _srcVersion) return;
				WaitIdle();  // the upload buffers may still be read by the previous frame
				auto upload = [&](ID3D12Resource* tex, ID3D12Resource* up, void* map, const std::uint8_t* data, std::uint32_t rowBytes) {
					const auto                         d = tex->GetDesc();
					D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
					_dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, nullptr);
					for (UINT y = 0; y < d.Height; ++y)
						std::memcpy(static_cast<std::uint8_t*>(map) + fp.Offset + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
							data + static_cast<std::size_t>(y) * rowBytes, rowBytes);
					Barrier(_list.Get(), tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
					D3D12_TEXTURE_COPY_LOCATION dst{};
					dst.pResource = tex;
					dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
					D3D12_TEXTURE_COPY_LOCATION src{};
					src.pResource = up;
					src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
					src.PlacedFootprint = fp;
					_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
					Barrier(_list.Get(), tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
				};
				upload(_srcColor.Get(), _srcColorUp.Get(), _srcColorMap, s.rgba, s.w * 4);
				if (_srcHasDepth) upload(_srcDepth.Get(), _srcDepthUp.Get(), _srcDepthMap, reinterpret_cast<const std::uint8_t*>(s.depth), s.dw * 2);
				_srcVersion = s.version;
			}

			bool EnsureBuffer(ComPtr<ID3D12Resource>& buf, UINT64& have, UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES initial)
			{
				if (buf && have >= size) return true;
				buf.Reset();
				D3D12_HEAP_PROPERTIES hp{ heap };
				D3D12_RESOURCE_DESC   d{};
				d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				d.Width = size;
				d.Height = 1;
				d.DepthOrArraySize = 1;
				d.MipLevels = 1;
				d.SampleDesc = { 1, 0 };
				d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (FAILED(_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, nullptr, IID_PPV_ARGS(&buf)))) return false;
				have = size;
				return true;
			}

			void BeforeResize() override
			{
				WaitIdle();
				for (auto& f : _frames) f.backBuffer.Reset();
				_filmTex.Reset();
			}

			void Shutdown() override
			{
				WaitIdle();
				if (_imgui) ImGui_ImplDX12_Shutdown();
				_imgui = false;
				_uploadQueue.Reset();
				_frames.clear();
				_filmTex.Reset();
				_srcColor.Reset();
				_srcDepth.Reset();
				_srcColorUp.Reset();
				_srcDepthUp.Reset();
				_depthReadback.Reset();
				_filmPso.Reset();
				_filmRoot.Reset();
				_list.Reset();
				_readback.Reset();
				_rtvHeap.Reset();
				_srvHeap.Reset();
				_fence.Reset();
				if (_event) CloseHandle(_event);
				_event = nullptr;
				_dev.Reset();
			}

		private:
			struct Frame
			{
				ComPtr<ID3D12CommandAllocator> allocator;
				ComPtr<ID3D12Resource>         backBuffer;
				UINT64                         fenceValue = 0;
				ComPtr<ID3D12Resource>         probe;          // depth probe readback (universal autofocus)
				bool                           probePending = false;
				DXGI_FORMAT                    probeFmt = DXGI_FORMAT_UNKNOWN;
			};

			bool BuildFrames(UINT count)
			{
				WaitIdle();
				_frames.clear();
				_frames.resize(count);
				for (auto& f : _frames) {
					if (FAILED(_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.allocator)))) return false;
				}
				D3D12_DESCRIPTOR_HEAP_DESC rtv{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, count, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
				_rtvHeap.Reset();
				if (FAILED(_dev->CreateDescriptorHeap(&rtv, IID_PPV_ARGS(&_rtvHeap)))) return false;
				_rtvInc = _dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
				if (!_list) {
					if (FAILED(_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, _frames[0].allocator.Get(), nullptr, IID_PPV_ARGS(&_list))))
						return false;
					_list->Close();
				}
				return true;
			}

			bool EnsureReadback(UINT64 size)
			{
				if (_readback && _readbackSize >= size) return true;
				_readback.Reset();
				D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_READBACK };
				D3D12_RESOURCE_DESC   d{};
				d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				d.Width = size;
				d.Height = 1;
				d.DepthOrArraySize = 1;
				d.MipLevels = 1;
				d.SampleDesc = { 1, 0 };
				d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				if (FAILED(_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
						IID_PPV_ARGS(&_readback))))
					return false;
				_readbackSize = size;
				return true;
			}

			void WaitFor(UINT64 v)
			{
				if (!_fence || v == 0 || _fence->GetCompletedValue() >= v) return;
				_fence->SetEventOnCompletion(v, _event);
				WaitForSingleObject(_event, 2000);
			}

			void WaitIdle()
			{
				if (!_fence || !_queue) return;
				_queue->Signal(_fence.Get(), ++_fenceValue);
				WaitFor(_fenceValue);
			}

			void AllocSrv(D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
			{
				for (UINT i = 0; i < kSrvCount; ++i) {
					if (_srvUsed[i]) continue;
					_srvUsed[i] = true;
					cpu->ptr = _srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + static_cast<SIZE_T>(i) * _srvInc;
					gpu->ptr = _srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + static_cast<UINT64>(i) * _srvInc;
					return;
				}
				log::Info("dx12: out of SRV descriptors");
				cpu->ptr = 0;
				gpu->ptr = 0;
			}

			void FreeSrv(D3D12_CPU_DESCRIPTOR_HANDLE cpu)
			{
				const auto start = _srvHeap->GetCPUDescriptorHandleForHeapStart().ptr;
				if (cpu.ptr < start) return;
				const auto i = static_cast<UINT>((cpu.ptr - start) / _srvInc);
				if (i < kSrvCount) _srvUsed[i] = false;
			}

			ComPtr<ID3D12Device>              _dev;
			ID3D12CommandQueue*               _queue = nullptr;  // the game's, not owned
			ComPtr<ID3D12CommandQueue>        _uploadQueue;      // photomode's: ImGui texture uploads
			DXGI_FORMAT                       _format = DXGI_FORMAT_UNKNOWN;
			std::vector<Frame>                _frames;
			ComPtr<ID3D12GraphicsCommandList> _list;
			ComPtr<ID3D12DescriptorHeap>      _rtvHeap, _srvHeap;
			UINT                              _rtvInc = 0, _srvInc = 0;
			std::vector<bool>                 _srvUsed;
			ComPtr<ID3D12Fence>               _fence;
			HANDLE                            _event = nullptr;
			UINT64                            _fenceValue = 0;
			ComPtr<ID3D12Resource>            _readback;
			UINT64                            _readbackSize = 0;
			bool                              _imgui = false;
			bool                              _dead = false;

			// film pass
			ComPtr<ID3DBlob>             _vsBlob, _psBlob, _psRotBlob;
			ComPtr<ID3D12PipelineState>  _rotPso;  // the rotate-back pass (vertical frames rendered sideways)
			ComPtr<ID3D12RootSignature>  _filmRoot;
			ComPtr<ID3D12PipelineState>  _filmPso;
			DXGI_FORMAT                  _filmPsoFormat = DXGI_FORMAT_UNKNOWN;
			ComPtr<ID3D12Resource>       _filmTex;
			D3D12_RESOURCE_STATES        _filmState = D3D12_RESOURCE_STATE_COPY_DEST;
			ComPtr<ID3D12Resource>       _held;  // a paused emulator's clean frame
			D3D12_RESOURCE_STATES        _heldState = D3D12_RESOURCE_STATE_COPY_DEST;
			bool                         _heldValid = false;
			int                          _hold = kHoldNone;
			D3D12_CPU_DESCRIPTOR_HANDLE  _filmSrvCpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE  _filmSrvGpu{};
			D3D12_CPU_DESCRIPTOR_HANDLE  _depthSrvCpu[2]{};
			D3D12_GPU_DESCRIPTOR_HANDLE  _depthSrvGpu[2]{};
			int                          _depthSlot = 0;
			// replay source frames
			ComPtr<ID3D12Resource>       _srcColor, _srcDepth, _srcColorUp, _srcDepthUp;
			void*                        _srcColorMap = nullptr;
			void*                        _srcDepthMap = nullptr;
			UINT64                       _srcColorUpSize = 0, _srcDepthUpSize = 0;
			std::uint64_t                _srcVersion = ~0ULL;
			bool                         _srcHasDepth = false;
			D3D12_CPU_DESCRIPTOR_HANDLE  _srcColorCpu{}, _srcDepthCpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE  _srcColorGpu{}, _srcDepthGpu{};
			// film recipe LUT
			GradeLut                     _lut;
			ComPtr<ID3D12Resource>       _lutTex, _lutUp;
			void*                        _lutMap = nullptr;
			UINT64                       _lutUpSize = 0;
			std::uint64_t                _lutVersion = ~0ULL;
			D3D12_CPU_DESCRIPTOR_HANDLE  _lutCpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE  _lutGpu{};
			ComPtr<ID3D12Resource>       _depthReadback;
			UINT64                       _depthReadbackSize = 0;
			// depth probe
			float _probeU = 0.5F, _probeV = 0.5F, _probeVal = 0.0F;
			bool  _probeWant = false, _probeHave = false;
			std::uint64_t                _depthGen = 0;
		};
	}

	std::unique_ptr<IRenderer> CreateRendererDx12() { return std::make_unique<RendererDx12>(); }
}
