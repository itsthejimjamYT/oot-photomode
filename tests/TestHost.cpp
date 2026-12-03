// pm_testhost.exe [dx11|dx12] [seconds] [gray]
// A stand-in "game" for testing without a real game. It draws a small 3D scene with a real depth buffer:
// a checkered wall at 30 m, an orange panel at 5 m and a green panel at 1.2 m (near plane 0.1 m).
//  - dx11: standard depth (D24_UNORM_S8_UINT, cleared to 1), like older games
//  - dx12: reversed-Z infinite (D32_FLOAT, cleared to 0), like Unreal; R10G10B10A2 back buffer
//  - gray: no scene, a constant byte-128 grey (exact exposure checks)
// Sets PM_SELFTEST=1 so an injected pm_core runs its self-test.
#include <Windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <gl/GL.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	bool g_gray = false;
	bool g_lens = false;
	bool g_move = false;
	bool g_walk = false;  // walk: the camera moves along a path (depth camera neighbour-fill tests)

	const char kScene[] = R"(
static const float4 kQuad[3] = { float4(0, 0, 1.0, 30.0), float4(0.05, 0.0, 0.35, 5.0), float4(-0.55, -0.25, 0.28, 1.2) };
static const float3 kCol[3] = { float3(0.6, 0.6, 0.65), float3(0.95, 0.5, 0.1), float3(0.2, 0.85, 0.3) };
static const float NEARZ = 0.1, FARZ = 1000.0;
struct V { float4 pos : SV_Position; nointerpolation uint id : ID; };
V VS(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
	float4 q = kQuad[iid];
	float2 corner = float2(vid & 1, vid >> 1) * 2 - 1;
#ifdef REVERSED
	float d = NEARZ / q.w;
#else
	float d = FARZ / (FARZ - NEARZ) * (1 - NEARZ / q.w);
#endif
	V o; o.pos = float4(q.xy + corner * q.z, d, 1); o.id = iid; return o;
}
float4 PS(V i) : SV_Target {
	float2 c = floor(i.pos.xy / 12);
	float k = fmod(c.x + c.y, 2);
	return float4(kCol[i.id] * (0.3 + 0.7 * k), 1);
}
)";

	// ---- "lens" scene: a real 3D scene for checking depth of field against a physically exact reference ----
	// Camera at the origin looking down +Z (Y up), a 50 mm lens on full frame (tan(hfov/2) = 18/50), standard
	// depth with near 0.1 m / far 1000 m. A thin lens is simulated exactly by moving the pinhole across the
	// aperture (ox, oy) and shearing the projection so the focus plane (focusZ) stays fixed.
	const char kLensScene[] = R"(
cbuffer Cam : register(b0) { float ox; float oy; float focusZ; float time; float P00; float P11; float NEARZ; float FARZ; float jx; float jy; float moveAmp; float pad3; float camX; float camY; float camZ; float camYaw; };
static const int QN = 12;
static const float3 QO[QN] = { float3(-30,-1.5,0.3), float3(-60,-1.5,80), float3(-0.35,-1.5,1.2), float3(0.1,-1.5,3), float3(1.2,-1.5,8),
	float3(-5,-1.5,20), float3(-3,1.5,25), float3(-1.5,2.2,25), float3(0,1.8,25), float3(1.5,2.6,25), float3(3,1.4,25), float3(4.5,2.0,25) };
static const float3 QU[QN] = { float3(60,0,0), float3(120,0,0), float3(0.2,0,0), float3(0.6,0,0), float3(1,0,0), float3(2,0,0),
	float3(0.12,0,0), float3(0.12,0,0), float3(0.12,0,0), float3(0.12,0,0), float3(0.12,0,0), float3(0.12,0,0) };
static const float3 QV[QN] = { float3(0,0,79.7), float3(0,45,0), float3(0,1.4,0), float3(0,2,0), float3(0,2.8,0), float3(0,5,0),
	float3(0,0.12,0), float3(0,0.12,0), float3(0,0.12,0), float3(0,0.12,0), float3(0,0.12,0), float3(0,0.12,0) };
static const float3 QC[QN] = { float3(0.55,0.5,0.45), float3(0.45,0.55,0.7), float3(0.25,0.85,0.3), float3(0.95,0.55,0.15),
	float3(0.3,0.5,0.95), float3(0.85,0.3,0.6), float3(1,1,1), float3(1,0.9,0.7), float3(1,1,1), float3(1,0.9,0.7), float3(1,1,1), float3(1,0.9,0.7) };
static const float2 QT[QN] = { float2(120,159), float2(60,22), float2(4,28), float2(6,20), float2(5,14), float2(4,10),
	float2(0,0), float2(0,0), float2(0,0), float2(0,0), float2(0,0), float2(0,0) };
struct V { float4 pos : SV_Position; float2 uv : UV; nointerpolation uint id : ID; };
V VS(uint vid : SV_VertexID, uint iid : SV_InstanceID) {
	float2 c = float2(vid & 1, vid >> 1);
	float3 p = QO[iid] + QU[iid] * c.x + QV[iid] * c.y;
	if (iid == 3) p.x += moveAmp * sin(time * 2.0);   // the 3 m post slides side to side (motion-blur test)
	p -= float3(camX, camY, camZ);                     // walk: the camera moves and turns (yaw + = right)
	p = float3(cos(camYaw) * p.x - sin(camYaw) * p.z, p.y, sin(camYaw) * p.x + cos(camYaw) * p.z);
	V o;
	o.pos.x = P00 * (p.x - ox) + P00 * ox * p.z / focusZ;
	o.pos.y = P11 * (p.y - oy) + P11 * oy * p.z / focusZ;
	o.pos.z = FARZ / (FARZ - NEARZ) * (p.z - NEARZ);
	o.pos.w = p.z;
	o.pos.xy += float2(jx, jy) * p.z;   // sub-pixel jitter (anti-aliasing in the reference)
	o.uv = c * QT[iid]; o.id = iid; return o;
}
float4 PS(V i) : SV_Target {
	if (QT[i.id].x == 0) return float4(QC[i.id], 1);           // lights: flat bright squares
	float k = fmod(floor(i.uv.x) + floor(i.uv.y), 2);
	return float4(QC[i.id] * (0.3 + 0.6 * k), 1);
}
)";

	struct LensCam
	{
		float ox, oy, focusZ, time, p00, p11, nearZ, farZ, jx = 0, jy = 0, moveAmp = 0, pad3 = 0, camX = 0, camY = 0, camZ = 0, camYaw = 0;
	};

	LensCam MakeLensCam(float ox, float oy, float focusZ, float aspect = 640.0F / 360.0F)
	{
		const float p00 = 50.0F / 18.0F;  // 1 / tan(hfov/2) for 50 mm on a 36 mm wide sensor
		return { ox, oy, focusZ, 0, p00, p00 * aspect, 0.1F, 1000.0F, 0, 0, 0, 0, 0, 0, 0, 0 };
	}

	struct LensScene
	{
		ComPtr<ID3D11VertexShader>      vs;
		ComPtr<ID3D11PixelShader>       ps;
		ComPtr<ID3D11Buffer>            cb;
		ComPtr<ID3D11DepthStencilState> dss;
		ComPtr<ID3D11RasterizerState>   rs;

		bool Init(ID3D11Device* dev)
		{
			ComPtr<ID3DBlob> v, p, err;
			if (FAILED(D3DCompile(kLensScene, sizeof(kLensScene) - 1, "lens", nullptr, nullptr, "VS", "vs_5_0", 0, 0, &v, &err)) ||
				FAILED(D3DCompile(kLensScene, sizeof(kLensScene) - 1, "lens", nullptr, nullptr, "PS", "ps_5_0", 0, 0, &p, &err))) {
				std::printf("lens shader error: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
				return false;
			}
			dev->CreateVertexShader(v->GetBufferPointer(), v->GetBufferSize(), nullptr, &vs);
			dev->CreatePixelShader(p->GetBufferPointer(), p->GetBufferSize(), nullptr, &ps);
			D3D11_BUFFER_DESC bd{ sizeof(LensCam), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			dev->CreateBuffer(&bd, nullptr, &cb);
			D3D11_DEPTH_STENCIL_DESC dsd{ TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS };
			dev->CreateDepthStencilState(&dsd, &dss);
			D3D11_RASTERIZER_DESC rsd{ D3D11_FILL_SOLID, D3D11_CULL_NONE };
			rsd.DepthClipEnable = TRUE;
			dev->CreateRasterizerState(&rsd, &rs);
			return true;
		}

		void Draw(ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, ID3D11DepthStencilView* dsv, const LensCam& cam, float w = 640, float h = 360)
		{
			const float sky[4] = { 0.45F, 0.55F, 0.7F, 1.0F };
			ctx->ClearRenderTargetView(rtv, sky);
			ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0F, 0);
			ctx->OMSetRenderTargets(1, &rtv, dsv);
			D3D11_VIEWPORT vp{ 0, 0, w, h, 0, 1 };
			ctx->RSSetViewports(1, &vp);
			ctx->RSSetState(rs.Get());
			ctx->OMSetDepthStencilState(dss.Get(), 0);
			ctx->UpdateSubresource(cb.Get(), 0, nullptr, &cam, 0, 0);
			ctx->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
			ctx->VSSetShader(vs.Get(), nullptr, 0);
			ctx->PSSetShader(ps.Get(), nullptr, 0);
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
			ctx->DrawInstanced(4, 12, 0, 0);
		}
	};

	double SrgbToLin(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
	double LinToSrgb(double v)
	{
		v = std::clamp(v, 0.0, 1.0);
		return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
	}

	// pm_testhost.exe truth <f-number> <focus metres> <out.bmp> [samples]
	// The reference: the scene rendered through a real thin lens (pinhole moved over the aperture disc,
	// focus plane held still), averaged in linear light. f-number 0 = a pinhole (no depth of field).
	int RunTruth(double fNumber, double focusM, const std::wstring& out, int samples, bool aa)
	{
		ComPtr<ID3D11Device>        dev;
		ComPtr<ID3D11DeviceContext> ctx;
		if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return 2;
		LensScene scene;
		if (!scene.Init(dev.Get())) return 3;
		D3D11_TEXTURE2D_DESC td{ 640, 360, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
		ComPtr<ID3D11Texture2D> rt, staging, depthTex;
		dev->CreateTexture2D(&td, nullptr, &rt);
		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		dev->CreateTexture2D(&td, nullptr, &staging);
		D3D11_TEXTURE2D_DESC dd{ 640, 360, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL };
		dev->CreateTexture2D(&dd, nullptr, &depthTex);
		ComPtr<ID3D11RenderTargetView> rtv;
		ComPtr<ID3D11DepthStencilView> dsv;
		dev->CreateRenderTargetView(rt.Get(), nullptr, &rtv);
		dev->CreateDepthStencilView(depthTex.Get(), nullptr, &dsv);

		const double apertureM = fNumber > 0 ? 0.050 / fNumber : 0.0;  // 50 mm / N
		if (apertureM == 0 && !aa) samples = 1;
		std::vector<double> acc(640 * 360 * 3, 0.0);
		for (int k = 0; k < samples; ++k) {
			const double r = std::sqrt((k + 0.5) / samples) * apertureM * 0.5, th = k * 2.39996322972865332;
			LensCam cam = MakeLensCam(static_cast<float>(r * std::cos(th)), static_cast<float>(r * std::sin(th)), static_cast<float>(focusM));
			if (aa) {  // Halton(2,3) sub-pixel offsets, in NDC
				auto halton = [](int i, int b) { double f = 1, v = 0; for (; i > 0; i /= b) { f /= b; v += f * (i % b); } return v; };
				cam.jx = static_cast<float>((halton(k + 1, 2) - 0.5) * 2.0 / 640.0);
				cam.jy = static_cast<float>((halton(k + 1, 3) - 0.5) * 2.0 / 360.0);
			}
			scene.Draw(ctx.Get(), rtv.Get(), dsv.Get(), cam);
			ctx->CopyResource(staging.Get(), rt.Get());
			D3D11_MAPPED_SUBRESOURCE m{};
			ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m);
			for (int y = 0; y < 360; ++y) {
				const auto* row = static_cast<const std::uint8_t*>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch;
				for (int x = 0; x < 640; ++x)
					for (int c = 0; c < 3; ++c) acc[(static_cast<std::size_t>(y) * 640 + x) * 3 + c] += SrgbToLin(row[x * 4 + c] / 255.0);
			}
			ctx->Unmap(staging.Get(), 0);
		}
		// 24-bit BMP, bottom-up
		FILE* f = nullptr;
		if (_wfopen_s(&f, out.c_str(), L"wb") || !f) return 4;
		const std::uint32_t rowBytes = 640 * 3, size = 54 + rowBytes * 360;
		std::uint8_t        hdr[54]{ 'B', 'M' };
		auto                put32 = [&](int o, std::uint32_t v) { std::memcpy(hdr + o, &v, 4); };
		put32(2, size);
		put32(10, 54);
		put32(14, 40);
		put32(18, 640);
		put32(22, 360);
		hdr[26] = 1;
		hdr[28] = 24;
		put32(34, rowBytes * 360);
		std::fwrite(hdr, 1, 54, f);
		for (int y = 359; y >= 0; --y) {
			for (int x = 0; x < 640; ++x) {
				const auto* p = &acc[(static_cast<std::size_t>(y) * 640 + x) * 3];
				const std::uint8_t bgr[3] = { static_cast<std::uint8_t>(std::lround(LinToSrgb(p[2] / samples) * 255)),
					static_cast<std::uint8_t>(std::lround(LinToSrgb(p[1] / samples) * 255)), static_cast<std::uint8_t>(std::lround(LinToSrgb(p[0] / samples) * 255)) };
				std::fwrite(bgr, 1, 3, f);
			}
		}
		std::fclose(f);
		std::printf("reference written (%d lens samples)\n", samples);
		return 0;
	}

	bool Compile(bool reversed, ComPtr<ID3DBlob>& vs, ComPtr<ID3DBlob>& ps)
	{
		D3D_SHADER_MACRO defs[] = { { "REVERSED", "1" }, { nullptr, nullptr } };
		ComPtr<ID3DBlob> err;
		if (FAILED(D3DCompile(kScene, sizeof(kScene) - 1, "scene", reversed ? defs : nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &err)) ||
			FAILED(D3DCompile(kScene, sizeof(kScene) - 1, "scene", reversed ? defs : nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, &err))) {
			std::printf("shader error: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
			return false;
		}
		return true;
	}

	HWND MakeWindow(const wchar_t* title)
	{
		WNDCLASSEXW wc{ sizeof(wc) };
		wc.lpfnWndProc = [](HWND w, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
			if (m == WM_DESTROY) PostQuitMessage(0);
			return DefWindowProcW(w, m, wp, lp);
		};
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		wc.lpszClassName = L"pm_testhost";
		RegisterClassExW(&wc);
		RECT r{ 0, 0, 640, 360 };
		AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
		HWND w = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW, 100, 100, r.right - r.left, r.bottom - r.top,
			nullptr, nullptr, wc.hInstance, nullptr);
		ShowWindow(w, SW_SHOWNOACTIVATE);
		return w;
	}

	bool Pump()
	{
		MSG msg;
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) return false;
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		return true;
	}

	constexpr float kSky[4] = { 0.35F, 0.55F, 0.85F, 1.0F };
	constexpr float kGray[4] = { 128.0F / 255, 128.0F / 255, 128.0F / 255, 1.0F };

	int RunDx11(double seconds)
	{
		HWND                 w = MakeWindow(L"pm_testhost DX11");
		DXGI_SWAP_CHAIN_DESC sd{};
		sd.BufferCount = 2;
		sd.BufferDesc = { 640, 360, { 60, 1 }, DXGI_FORMAT_R8G8B8A8_UNORM };
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.OutputWindow = w;
		sd.SampleDesc = { 1, 0 };
		sd.Windowed = TRUE;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		ComPtr<IDXGISwapChain>      sc;
		ComPtr<ID3D11Device>        dev;
		ComPtr<ID3D11DeviceContext> ctx;
		if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev,
				nullptr, &ctx)))
			return 2;

		// standard depth buffer, typed and without a shader view (like many DX11 games)
		D3D11_TEXTURE2D_DESC dd{ 640, 360, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL };
		ComPtr<ID3D11Texture2D>        depthTex;
		ComPtr<ID3D11DepthStencilView> dsv;
		dev->CreateTexture2D(&dd, nullptr, &depthTex);
		dev->CreateDepthStencilView(depthTex.Get(), nullptr, &dsv);
		D3D11_DEPTH_STENCIL_DESC dsd{ TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS };
		ComPtr<ID3D11DepthStencilState> dss;
		dev->CreateDepthStencilState(&dsd, &dss);
		D3D11_RASTERIZER_DESC rsd{ D3D11_FILL_SOLID, D3D11_CULL_NONE };
		rsd.DepthClipEnable = TRUE;
		ComPtr<ID3D11RasterizerState> rs;
		dev->CreateRasterizerState(&rsd, &rs);
		ComPtr<ID3DBlob> vsb, psb;
		if (!Compile(false, vsb, psb)) return 3;
		ComPtr<ID3D11VertexShader> vs;
		ComPtr<ID3D11PixelShader>  ps;
		dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
		dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
		LensScene lens;
		if (g_lens && !lens.Init(dev.Get())) return 4;

		const DWORD start = GetTickCount();
		UINT        bbW = 640, bbH = 360;
		while (Pump() && (GetTickCount() - start) < seconds * 1000) {
			if (g_lens) {
				// follow the window size like a real game (hotsampling resizes the window)
				RECT rc{};
				GetClientRect(w, &rc);
				if (rc.right > 0 && rc.bottom > 0 && (static_cast<UINT>(rc.right) != bbW || static_cast<UINT>(rc.bottom) != bbH)) {
					bbW = rc.right;
					bbH = rc.bottom;
					ctx->OMSetRenderTargets(0, nullptr, nullptr);
					sc->ResizeBuffers(0, bbW, bbH, DXGI_FORMAT_UNKNOWN, 0);
					dd.Width = bbW;
					dd.Height = bbH;
					depthTex.Reset();
					dsv.Reset();
					dev->CreateTexture2D(&dd, nullptr, &depthTex);
					dev->CreateDepthStencilView(depthTex.Get(), nullptr, &dsv);
					std::printf("resized to %ux%u\n", bbW, bbH);
				}
			}
			ComPtr<ID3D11Texture2D>        bb;
			ComPtr<ID3D11RenderTargetView> rtv;
			sc->GetBuffer(0, IID_PPV_ARGS(&bb));
			dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv);
			if (g_lens) {  // the 3D lens scene through a pinhole, as a game would render it
				LensCam cam = MakeLensCam(0, 0, 3.0F, static_cast<float>(bbW) / bbH);
				cam.time = (GetTickCount() - start) / 1000.0F;
				cam.moveAmp = g_move ? 0.8F : 0.0F;
				if (g_walk) {  // a hand-held walk: sideways +-0.5 m, a little forward and back, turning +-8 deg
					cam.camX = 0.5F * std::sin(cam.time * 0.8F);
					cam.camZ = 0.3F * std::sin(cam.time * 0.35F);
					cam.camY = 0.05F * std::sin(cam.time * 1.3F);
					cam.camYaw = 0.14F * std::sin(cam.time * 0.5F);
				}
				lens.Draw(ctx.Get(), rtv.Get(), dsv.Get(), cam, static_cast<float>(bbW), static_cast<float>(bbH));
				sc->Present(1, 0);
				continue;
			}
			ctx->ClearRenderTargetView(rtv.Get(), g_gray ? kGray : kSky);
			ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0F, 0);
			ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
			if (!g_gray) {
				D3D11_VIEWPORT vp{ 0, 0, 640, 360, 0, 1 };
				ctx->RSSetViewports(1, &vp);
				ctx->OMSetDepthStencilState(dss.Get(), 0);
				ctx->RSSetState(rs.Get());
				ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
				ctx->VSSetShader(vs.Get(), nullptr, 0);
				ctx->PSSetShader(ps.Get(), nullptr, 0);
				ctx->DrawInstanced(4, 3, 0, 0);
			}
			sc->Present(1, 0);
		}
		return 0;
	}

	int RunDx12(double seconds)
	{
		HWND                 w = MakeWindow(L"pm_testhost DX12");
		ComPtr<ID3D12Device> dev;
		if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) return 2;
		D3D12_COMMAND_QUEUE_DESC   qd{ D3D12_COMMAND_LIST_TYPE_DIRECT };
		ComPtr<ID3D12CommandQueue> q;
		dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
		ComPtr<IDXGIFactory4> f;
		CreateDXGIFactory1(IID_PPV_ARGS(&f));
		DXGI_SWAP_CHAIN_DESC1 sd{};
		sd.Width = 640;
		sd.Height = 360;
		sd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;  // like many UE games
		sd.SampleDesc = { 1, 0 };
		sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		sd.BufferCount = 3;
		sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		ComPtr<IDXGISwapChain1> sc1;
		if (FAILED(f->CreateSwapChainForHwnd(q.Get(), w, &sd, nullptr, nullptr, &sc1))) return 3;
		ComPtr<IDXGISwapChain3> sc;
		sc1.As(&sc);
		D3D12_DESCRIPTOR_HEAP_DESC   hd{ D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3 };
		ComPtr<ID3D12DescriptorHeap> heap, dsvHeap;
		dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap));
		D3D12_DESCRIPTOR_HEAP_DESC dhd{ D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1 };
		dev->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&dsvHeap));
		const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

		// reversed-Z depth buffer, like Unreal
		D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
		D3D12_RESOURCE_DESC   rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = 640;
		rd.Height = 360;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.Format = DXGI_FORMAT_D32_FLOAT;
		rd.SampleDesc = { 1, 0 };
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
		D3D12_CLEAR_VALUE      cv{ DXGI_FORMAT_D32_FLOAT };
		ComPtr<ID3D12Resource> depth;
		dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&depth));
		const D3D12_CPU_DESCRIPTOR_HANDLE dsv = dsvHeap->GetCPUDescriptorHandleForHeapStart();
		dev->CreateDepthStencilView(depth.Get(), nullptr, dsv);

		ComPtr<ID3DBlob> vsb, psb, rsBlob, err;
		if (!Compile(true, vsb, psb)) return 4;
		D3D12_ROOT_SIGNATURE_DESC rsd{};
		D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &err);
		ComPtr<ID3D12RootSignature> root;
		dev->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(&root));
		D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
		p.pRootSignature = root.Get();
		p.VS = { vsb->GetBufferPointer(), vsb->GetBufferSize() };
		p.PS = { psb->GetBufferPointer(), psb->GetBufferSize() };
		p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		p.SampleMask = UINT_MAX;
		p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		p.RasterizerState.DepthClipEnable = TRUE;
		p.DepthStencilState.DepthEnable = TRUE;
		p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
		p.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		p.NumRenderTargets = 1;
		p.RTVFormats[0] = DXGI_FORMAT_R10G10B10A2_UNORM;
		p.SampleDesc = { 1, 0 };
		ComPtr<ID3D12PipelineState> pso;
		if (FAILED(dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pso)))) return 5;

		ComPtr<ID3D12CommandAllocator> alloc;
		dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
		ComPtr<ID3D12GraphicsCommandList> list;
		dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
		list->Close();
		ComPtr<ID3D12Fence> fence;
		UINT64              fv = 0;
		dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
		HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

		const DWORD start = GetTickCount();
		bool        depthReadable = false;
		while (Pump() && (GetTickCount() - start) < seconds * 1000) {
			const UINT             i = sc->GetCurrentBackBufferIndex();
			ComPtr<ID3D12Resource> bb;
			sc->GetBuffer(i, IID_PPV_ARGS(&bb));
			D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
			rtv.ptr += static_cast<SIZE_T>(i) * inc;
			dev->CreateRenderTargetView(bb.Get(), nullptr, rtv);
			alloc->Reset();
			list->Reset(alloc.Get(), nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Transition = { bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET };
			list->ResourceBarrier(1, &b);
			list->ClearRenderTargetView(rtv, g_gray ? kGray : kSky, 0, nullptr);
			// like a real engine: depth is read by post-processing at the end of a frame and made writable again here
			constexpr auto kDepthRead = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
			D3D12_RESOURCE_BARRIER db{};
			db.Transition = { depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, kDepthRead, D3D12_RESOURCE_STATE_DEPTH_WRITE };
			if (depthReadable) list->ResourceBarrier(1, &db);
			list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0F, 0, 0, nullptr);
			list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
			if (!g_gray) {
				D3D12_VIEWPORT vp{ 0, 0, 640, 360, 0, 1 };
				D3D12_RECT     sr{ 0, 0, 640, 360 };
				list->RSSetViewports(1, &vp);
				list->RSSetScissorRects(1, &sr);
				list->SetGraphicsRootSignature(root.Get());
				list->SetPipelineState(pso.Get());
				list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
				list->DrawInstanced(4, 3, 0, 0);
			}
			std::swap(db.Transition.StateBefore, db.Transition.StateAfter);
			list->ResourceBarrier(1, &db);
			depthReadable = true;
			std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
			list->ResourceBarrier(1, &b);
			list->Close();
			ID3D12CommandList* l[] = { list.Get() };
			q->ExecuteCommandLists(1, l);
			sc->Present(1, 0);
			q->Signal(fence.Get(), ++fv);
			fence->SetEventOnCompletion(fv, ev);
			WaitForSingleObject(ev, INFINITE);
		}
		return 0;
	}
}

namespace
{
	// The simple scene (wall 30 m, orange panel 5 m, green panel 1.2 m) with standard depth (near 0.1, far 1000), as
	// clip-space quads: corners x0..x1, y0..y1 (top = +1), device depth d.
	struct SimpleQuad { float x, y, half, z; float r, g, b; };
	constexpr SimpleQuad kSimple[3] = { { 0, 0, 1.0F, 30.0F, 0.6F, 0.6F, 0.65F }, { 0.05F, 0.0F, 0.35F, 5.0F, 0.95F, 0.5F, 0.1F },
		{ -0.55F, -0.25F, 0.28F, 1.2F, 0.2F, 0.85F, 0.3F } };
	float SimpleDepth(float z) { return 1000.0F / (1000.0F - 0.1F) * (1.0F - 0.1F / z); }

	// OpenGL (legacy context, fixed function): default framebuffer depth (24-bit), or (fbo) an FBO with a depth
	// renderbuffer blitted to the window, like most GL games. pm_testhost gl <secs> [fbo]
	int RunGl(double seconds, bool fbo)
	{
		HWND w = MakeWindow(fbo ? L"pm_testhost GL (FBO)" : L"pm_testhost GL");
		HDC  dc = GetDC(w);
		PIXELFORMATDESCRIPTOR pfd{ sizeof(pfd), 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
		pfd.cDepthBits = 24;
		pfd.cStencilBits = 8;
		SetPixelFormat(dc, ChoosePixelFormat(dc, &pfd), &pfd);
		HGLRC rc = wglCreateContext(dc);
		if (!rc || !wglMakeCurrent(dc, rc)) return 2;
		using GenFn = void(APIENTRY*)(GLsizei, GLuint*);
		using BindFn = void(APIENTRY*)(GLenum, GLuint);
		using RbStorageFn = void(APIENTRY*)(GLenum, GLenum, GLsizei, GLsizei);
		using FbRbFn = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint);
		using FbTexFn = void(APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
		using BlitFn = void(APIENTRY*)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
		auto genFb = reinterpret_cast<GenFn>(wglGetProcAddress("glGenFramebuffers"));
		auto bindFb = reinterpret_cast<BindFn>(wglGetProcAddress("glBindFramebuffer"));
		auto genRb = reinterpret_cast<GenFn>(wglGetProcAddress("glGenRenderbuffers"));
		auto bindRb = reinterpret_cast<BindFn>(wglGetProcAddress("glBindRenderbuffer"));
		auto rbStorage = reinterpret_cast<RbStorageFn>(wglGetProcAddress("glRenderbufferStorage"));
		auto fbRb = reinterpret_cast<FbRbFn>(wglGetProcAddress("glFramebufferRenderbuffer"));
		auto fbTex = reinterpret_cast<FbTexFn>(wglGetProcAddress("glFramebufferTexture2D"));
		auto blit = reinterpret_cast<BlitFn>(wglGetProcAddress("glBlitFramebuffer"));
		GLuint fb = 0, depthRb = 0, colorTex = 0;
		if (fbo) {
			if (!genFb || !bindFb || !genRb || !bindRb || !rbStorage || !fbRb || !fbTex || !blit) return 3;
			glGenTextures(1, &colorTex);
			glBindTexture(GL_TEXTURE_2D, colorTex);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 640, 360, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			genRb(1, &depthRb);
			bindRb(0x8D41 /*GL_RENDERBUFFER*/, depthRb);
			rbStorage(0x8D41, 0x88F0 /*GL_DEPTH24_STENCIL8*/, 640, 360);
			genFb(1, &fb);
			bindFb(0x8D40 /*GL_FRAMEBUFFER*/, fb);
			fbTex(0x8D40, 0x8CE0 /*COLOR_ATTACHMENT0*/, GL_TEXTURE_2D, colorTex, 0);
			fbRb(0x8D40, 0x821A /*DEPTH_STENCIL_ATTACHMENT*/, 0x8D41, depthRb);
			bindFb(0x8D40, 0);
		}
		const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000);
		while (Pump() && GetTickCount64() < end) {
			if (fbo) bindFb(0x8D40, fb);
			glViewport(0, 0, 640, 360);
			glClearColor(kSky[0], kSky[1], kSky[2], 1.0F);
			glClearDepth(1.0);
			glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
			glEnable(GL_DEPTH_TEST);
			glDepthFunc(GL_LESS);
			glMatrixMode(GL_PROJECTION);
			glLoadIdentity();
			glMatrixMode(GL_MODELVIEW);
			glLoadIdentity();
			glBegin(GL_QUADS);
			for (const auto& q : kSimple) {
				const float z = 2.0F * SimpleDepth(q.z) - 1.0F;  // window depth d -> NDC (glDepthRange 0..1)
				glColor3f(q.r, q.g, q.b);
				glVertex3f(q.x - q.half, q.y - q.half, z);
				glVertex3f(q.x + q.half, q.y - q.half, z);
				glVertex3f(q.x + q.half, q.y + q.half, z);
				glVertex3f(q.x - q.half, q.y + q.half, z);
			}
			glEnd();
			glDisable(GL_DEPTH_TEST);
			if (fbo) {
				bindFb(0x8CA8 /*READ*/, fb);
				bindFb(0x8CA9 /*DRAW*/, 0);
				blit(0, 0, 640, 360, 0, 0, 640, 360, GL_COLOR_BUFFER_BIT, GL_NEAREST);
				bindFb(0x8D40, 0);
			}
			SwapBuffers(dc);
		}
		wglMakeCurrent(nullptr, nullptr);
		wglDeleteContext(rc);
		ReleaseDC(w, dc);
		DestroyWindow(w);
		return 0;
	}

	// D3D9: the simple scene as pre-transformed quads into an auto depth-stencil D24S8 (standard depth), like old games.
	// ownDs: like Unreal Engine 2.5 (Splinter Cell): a device is made and released first, then the real one renders into a
	// depth surface of its own (CreateDepthStencilSurface), released and re-made around a Reset.
	int RunD3d9(double seconds, bool ownDs)
	{
		HWND        w = MakeWindow(L"pm_testhost D3D9");
		IDirect3D9* d3d = Direct3DCreate9(D3D_SDK_VERSION);
		if (!d3d) return 2;
		D3DPRESENT_PARAMETERS pp{};
		pp.BackBufferWidth = 640;
		pp.BackBufferHeight = 360;
		pp.BackBufferFormat = D3DFMT_X8R8G8B8;
		pp.BackBufferCount = 1;
		pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
		pp.hDeviceWindow = w;
		pp.Windowed = TRUE;
		pp.EnableAutoDepthStencil = ownDs ? FALSE : TRUE;
		pp.AutoDepthStencilFormat = D3DFMT_D24S8;
		pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
		IDirect3DDevice9* dev = nullptr;
		IDirect3DSurface9* ds = nullptr;
		auto makeDs = [&] { return SUCCEEDED(dev->CreateDepthStencilSurface(640, 360, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, TRUE, &ds, nullptr)); };
		if (ownDs) {  // a first device with a depth surface, released (the game re-creates its device)
			if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev))) return 3;
			if (!makeDs()) return 4;
			D3DSURFACE_DESC d{};
			ds->GetDesc(&d);
			std::printf("depth surface format %d\n", static_cast<int>(d.Format));
			ds->Release();
			const ULONG left = dev->Release();
			std::printf("first device released: %lu references left\n", left);
			dev = nullptr;
		}
		if (FAILED(d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev))) return 3;
		if (ownDs && !makeDs()) return 4;
		int frame = 0;
		struct Vtx { float x, y, z, rhw; DWORD c; };
		const ULONGLONG end = GetTickCount64() + static_cast<ULONGLONG>(seconds * 1000);
		while (Pump() && GetTickCount64() < end) {
			if (ownDs && ++frame == 120) {  // a Reset, as on a mode change: default-pool surfaces go first
				ds->Release();
				ds = nullptr;
				const HRESULT hr = dev->Reset(&pp);
				std::printf("Reset 0x%08lX\n", static_cast<unsigned long>(hr));
				if (FAILED(hr) || !makeDs()) return 5;
			}
			if (ownDs) dev->SetDepthStencilSurface(ds);
			dev->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_COLORVALUE(kSky[0], kSky[1], kSky[2], 1.0F), 1.0F, 0);
			dev->BeginScene();
			dev->SetRenderState(D3DRS_ZENABLE, D3DZB_TRUE);
			dev->SetRenderState(D3DRS_ZWRITEENABLE, TRUE);
			dev->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESS);
			dev->SetRenderState(D3DRS_LIGHTING, FALSE);
			dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
			dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
			for (const auto& q : kSimple) {
				const float d = SimpleDepth(q.z);
				const DWORD c = D3DCOLOR_COLORVALUE(q.r, q.g, q.b, 1.0F);
				auto px = [](float x) { return (x * 0.5F + 0.5F) * 640.0F; };
				auto py = [](float y) { return (0.5F - y * 0.5F) * 360.0F; };
				const Vtx v[4] = { { px(q.x - q.half), py(q.y + q.half), d, 1, c }, { px(q.x + q.half), py(q.y + q.half), d, 1, c },
					{ px(q.x - q.half), py(q.y - q.half), d, 1, c }, { px(q.x + q.half), py(q.y - q.half), d, 1, c } };
				dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(Vtx));
			}
			dev->EndScene();
			dev->Present(nullptr, nullptr, nullptr, nullptr);
		}
		if (ds) ds->Release();
		dev->Release();
		d3d->Release();
		DestroyWindow(w);
		return 0;
	}
}

int wmain(int argc, wchar_t** argv)
{
	const std::wstring api = argc > 1 ? argv[1] : L"dx11";
	// OpenGL / D3D9 depth checks: no self-test, driven by pm_command.txt
	if (api == L"gl") return RunGl(argc > 2 ? _wtof(argv[2]) : 20.0, argc > 3 && std::wstring(argv[3]) == L"fbo");
	if (api == L"d3d9") return RunD3d9(argc > 2 ? _wtof(argv[2]) : 20.0, argc > 3 && std::wstring(argv[3]) == L"ds");
	if (api == L"truth" && argc >= 5)
		return RunTruth(_wtof(argv[2]), _wtof(argv[3]), argv[4], argc > 5 ? _wtoi(argv[5]) : 256, argc > 6 && std::wstring(argv[6]) == L"aa");

	const double secs = argc > 2 ? _wtof(argv[2]) : 20.0;
	const std::wstring mode = argc > 3 ? argv[3] : L"";
	g_gray = mode == L"gray";
	g_walk = mode == L"walk";
	g_lens = mode == L"lens" || mode == L"lens-still" || mode == L"move" || mode == L"time" || g_walk || mode == L"studio" || mode == L"replay" || mode == L"hotsample";
	g_move = mode == L"move" || mode == L"replay" || mode == L"time" || g_walk;
	// lens mode: pm_core's self-test shoots one depth-of-field photo with the settings given here
	// (pm_testhost dx11 <secs> lens <aperture index> <focus index>), otherwise the general self-test
	std::wstring selftest = L"1";
	if (g_lens) selftest = L"dof:" + std::wstring(argc > 4 ? argv[4] : L"0") + L":" + std::wstring(argc > 5 ? argv[5] : L"6");
	if (g_move) selftest = L"blur";
	if (mode == L"studio") selftest = L"studio";
	if (mode == L"replay") selftest = L"replay";
	if (mode == L"hotsample") selftest = L"hotsample";  // record, replay, photograph, export a clip  // backdrop + lights on the 3 m post  // moving post: pm_core shoots it at 1/1000 and at 1/4 s
	// These modes leave the moving and static scenes under pm_command.txt control.
	if (mode != L"time" && mode != L"still" && mode != L"lens-still" && !g_walk)
		SetEnvironmentVariableW(L"PM_SELFTEST", selftest.c_str());
	return api == L"dx12" ? RunDx12(secs) : RunDx11(secs);
}
