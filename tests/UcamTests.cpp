// Universal camera shader patch tests (no game, no window): compiles vertex shaders with d3dcompiler, checks our DXBC
// checksum against the compiler's, patches them, disassembles the result, and runs the patched shaders on a WARP
// device with stream output to check the transform numerically (pos' = pos + D pos + c, w == 1 kept when guarded).
#include "DxbcPatch.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	int g_fail = 0, g_pass = 0;
	void Check(bool ok, const std::string& what)
	{
		std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
		ok ? ++g_pass : ++g_fail;
	}

	// 1: position in o0, plain. 2: position in o1 behind a texcoord, two returns, partial writes. 3: no temps at all.
	// 4: uses cb13 itself (must be refused). 5: no position (feeds a GS). 6: position from a loop/array.
	const char* kShaders[] = {
		R"(cbuffer C : register(b0) { row_major float4x4 m; };
		   struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
		   O main(float3 v : POSITION, float2 uv : TEXCOORD0) { O o; o.p = mul(m, float4(v, 1)); o.uv = uv; return o; })",
		R"(cbuffer C : register(b0) { row_major float4x4 m; float k; };
		   struct O { float2 uv : TEXCOORD0; float4 p : SV_Position; };
		   O main(float3 v : POSITION, float2 uv : TEXCOORD0) { O o; o.uv = uv; o.p.xy = mul(m, float4(v, 1)).xy; o.p.zw = mul(m, float4(v, 1)).zw;
		     [branch] if (k > 0.5) { o.p.x += 0; return o; } o.p.y += 0; return o; })",
		R"(float4 main(float4 v : POSITION) : SV_Position { return v; })",
		R"(cbuffer C : register(b13) { float4 q; }; float4 main(float4 v : POSITION) : SV_Position { return v * q; })",
		R"(float4 main(float4 v : POSITION) : TEXCOORD0 { return v; })",
		R"(cbuffer C : register(b0) { float4 rows[4]; int n; };
		   float4 main(float4 v : POSITION) : SV_Position { float4 a[4]; for (int i = 0; i < 4; ++i) a[i] = float4(dot(rows[0], v), dot(rows[1], v), dot(rows[2], v), dot(rows[3], v)) * (i + 1); return a[n & 3]; })",
	};
	const bool kExpectPatch[] = { true, true, true, false, false, true };
}

int main()
{
	ComPtr<ID3D11Device>        dev;
	ComPtr<ID3D11DeviceContext> ctx;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
		std::printf("no WARP device\n");
		return 1;
	}
	constexpr UINT kSlot = 13;

	for (int si = 0; si < static_cast<int>(std::size(kShaders)); ++si) {
		ComPtr<ID3DBlob> code, err;
		if (FAILED(D3DCompile(kShaders[si], std::strlen(kShaders[si]), nullptr, nullptr, nullptr, "main", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
			std::printf("compile %d failed: %s\n", si, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
			++g_fail;
			continue;
		}
		Check(pm::dxbc::ChecksumMatches(code->GetBufferPointer(), code->GetBufferSize()), std::format("shader {} checksum matches the compiler's ({} bytes)", si, code->GetBufferSize()));
		std::vector<std::uint8_t> patched;
		pm::dxbc::PatchInfo       info;
		std::string               why;
		const bool ok = pm::dxbc::PatchPositionOutput(code->GetBufferPointer(), code->GetBufferSize(), kSlot, patched, info, why);
		Check(ok == kExpectPatch[si], std::format("shader {} patch {} ({})", si, ok ? "done" : "refused", ok ? std::format("o{} -> r{}, {} writes, {} rets", info.posReg, info.firstTemp, info.rewrites, info.epilogues) : why));
		if (!ok) continue;
		Check(pm::dxbc::ChecksumMatches(patched.data(), patched.size()), std::format("shader {} patched checksum", si));
		ComPtr<ID3DBlob> dis;
		if (SUCCEEDED(D3DDisassemble(patched.data(), patched.size(), 0, nullptr, &dis))) {
			if (si == 1) std::printf("%s\n", static_cast<const char*>(dis->GetBufferPointer()));
			Check(true, std::format("shader {} disassembles", si));
		} else {
			Check(false, std::format("shader {} disassembles", si));
		}
		ComPtr<ID3D11VertexShader> vs;
		Check(SUCCEEDED(dev->CreateVertexShader(patched.data(), patched.size(), nullptr, &vs)), std::format("shader {} CreateVertexShader accepts it", si));

		// stream output: capture SV_Position of 3 points (2 perspective, 1 with w == 1)
		const char* sem = "SV_Position";
		D3D11_SO_DECLARATION_ENTRY so{ 0, sem, 0, 0, 4, 0 };
		UINT                         stride = 16;
		ComPtr<ID3D11GeometryShader> gs;
		if (FAILED(dev->CreateGeometryShaderWithStreamOutput(patched.data(), patched.size(), &so, 1, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &gs))) {
			Check(false, std::format("shader {} stream output", si));
			continue;
		}
		// inputs: POSITION float4 (+ TEXCOORD float2 for 0/1)
		const bool  uv = si <= 1;
		const float verts[3][6] = { { 1, 2, 3, 1, 0, 0 }, { -4, 0.5F, 9, 1, 0, 0 }, { 0.3F, -0.2F, 0.5F, 1, 0, 0 } };
		// shader 0/1 take float3 POSITION and m = rows; shader 2 passes v through; shader 5 uses rows with n=4
		float base[4][4] = { { 1.2F, 0, 0.1F, 0 }, { 0, 2.0F, -0.2F, 0 }, { 0, 0, 1.0F, -0.5F }, { 0, 0, 1, 0 } };  // like a projection: w = z
		if (si == 2) std::memset(base, 0, sizeof(base));
		// verts[2] gets w == 1 for every shader: give it z = 1 (w row picks z) / pass-through w = 1
		D3D11_INPUT_ELEMENT_DESC il[2] = { { "POSITION", 0, uv ? DXGI_FORMAT_R32G32B32_FLOAT : DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
			{ "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
		ComPtr<ID3D11InputLayout> layout;
		if (FAILED(dev->CreateInputLayout(il, uv ? 2 : 1, code->GetBufferPointer(), code->GetBufferSize(), &layout))) {
			Check(false, "input layout");
			continue;
		}
		float v3[3][6];
		std::memcpy(v3, verts, sizeof(v3));
		v3[2][2] = 1.0F;  // z = 1 -> w = 1 through the projection-like matrix (and pass-through: w component is 1)
		D3D11_BUFFER_DESC bd{ sizeof(v3), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER };
		D3D11_SUBRESOURCE_DATA sd{ v3 };
		ComPtr<ID3D11Buffer> vb, soBuf, stage, cb0, cb13;
		dev->CreateBuffer(&bd, &sd, &vb);
		bd = { 3 * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT };
		dev->CreateBuffer(&bd, nullptr, &soBuf);
		bd = { 3 * 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ };
		dev->CreateBuffer(&bd, nullptr, &stage);
		struct { float m[4][4]; float k[4]; } c0{};
		std::memcpy(c0.m, base, sizeof(base));
		if (si == 5) reinterpret_cast<int*>(c0.k)[0] = 4;
		bd = { sizeof(c0), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
		sd = { &c0 };
		dev->CreateBuffer(&bd, &sd, &cb0);
		float cbv[6][4] = { { 0.1F, 0, 0, 0.5F }, { 0, -0.2F, 0, 0 }, { 0, 0, 0.3F, 0.25F }, { 0.05F, 0, 0, 0 }, { 1, 2, 3, 4 }, { 1, 0, 0, 0 } };
		sd = { cbv };
		bd.ByteWidth = sizeof(cbv);
		dev->CreateBuffer(&bd, &sd, &cb13);

		auto run = [&](bool bind, float out[3][4]) {
			const UINT s = uv ? 24 : 24, o = 0;
			ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &s, &o);
			ctx->IASetInputLayout(layout.Get());
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
			ctx->VSSetShader(vs.Get(), nullptr, 0);
			ctx->GSSetShader(gs.Get(), nullptr, 0);
			ctx->VSSetConstantBuffers(0, 1, cb0.GetAddressOf());
			ID3D11Buffer* b13 = bind ? cb13.Get() : nullptr;
			ctx->VSSetConstantBuffers(kSlot, 1, &b13);
			const UINT off = 0;
			ctx->SOSetTargets(1, soBuf.GetAddressOf(), &off);
			ctx->Draw(3, 0);
			ID3D11Buffer* none = nullptr;
			ctx->SOSetTargets(1, &none, &off);
			ctx->CopyResource(stage.Get(), soBuf.Get());
			D3D11_MAPPED_SUBRESOURCE m{};
			ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m);
			std::memcpy(out, m.pData, 48);
			ctx->Unmap(stage.Get(), 0);
		};
		float plain[3][4], moved[3][4];
		run(false, plain);
		run(true, moved);
		// expected: the unpatched result (CPU) for plain; plain + D plain + c for moved; w == 1 vertex unchanged
		double errPlain = 0, errMoved = 0;
		for (int vi = 0; vi < 3; ++vi) {
			double p[4];
			for (int r = 0; r < 4; ++r) {
				const double in[4] = { v3[vi][0], v3[vi][1], v3[vi][2], 1.0 };
				if (si == 2) p[r] = v3[vi][r < 3 ? r : 3] * (r < 3 ? 1 : 1);
				else {
					p[r] = 0;
					for (int k = 0; k < 4; ++k) p[r] += base[r][k] * in[k];
				}
			}
			if (si == 2) p[3] = v3[vi][3];
			for (int r = 0; r < 4; ++r) errPlain = std::max(errPlain, std::abs(plain[vi][r] - p[r]));
			const bool screen = p[3] == 1.0;
			for (int r = 0; r < 4; ++r) {
				double e = p[r];
				if (!screen) {
					e += cbv[4][r];
					for (int k = 0; k < 4; ++k) e += cbv[r][k] * p[k];
				}
				errMoved = std::max(errMoved, std::abs(moved[vi][r] - e));
			}
		}
		Check(errPlain < 1e-4, std::format("shader {} unbound cb = original output (max err {:.2g})", si, errPlain));
		Check(errMoved < 1e-4, std::format("shader {} bound cb = pos + D pos + c, w==1 kept (max err {:.2g})", si, errMoved));
	}
	std::printf("%d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
