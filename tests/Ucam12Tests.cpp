// Tests for the D3D12 universal camera's shader + root signature patching (DxilPatch, RootSigPatch), on WARP:
// compile HLSL vertex shaders to DXIL with the loaded DXC, patch + sign them, append our root CBV to a root signature,
// then run original and patched pipelines with stream output and compare the SV_Position values numerically:
// zeros = the original output bit for bit, a transform = exactly p + D*p + c, w == 1 kept by the guard.
// Usage: pm_ucam12_tests [dxc dir]   (default: env PM_DXC_DIR, then <exe dir>\..\..\dist\dxc)
#include "DxilPatch.h"
#include "RootSigPatch.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	int g_pass = 0, g_fail = 0;
	void Check(bool ok, const std::string& what)
	{
		if (ok) ++g_pass;
		else ++g_fail;
		std::printf("%s %s\n", ok ? "  ok  " : "  FAIL", what.c_str());
	}

	constexpr std::uint32_t kReg = 0, kSpace = 0x504D;

	const char* kVsPlain = R"(
cbuffer Cam : register(b0) { row_major float4x4 mvp; };
struct VO { float2 uv : TEXCOORD0; float4 p : SV_Position; };
VO main(float4 p : POSITION) { VO o; o.p = mul(mvp, p); o.uv = p.xy * 0.5; return o; }
)";
	// position computed in branches (stores still sunk into the exit block by DXC)
	const char* kVsBranch = R"(
cbuffer Cam : register(b0) { row_major float4x4 mvp; float4 opt; };
struct VO { float4 p : SV_Position; float4 c : COLOR0; };
VO main(float4 p : POSITION, uint id : SV_VertexID) {
	VO o; o.c = opt;
	if (opt.x > 0.5) o.p = mul(mvp, p); else { o.p = mul(mvp, p + float4(0, 0, 0, 0)); o.c.y += id; }
	return o; }
)";
	const char* kVsMany = R"(
cbuffer Cam : register(b0) { row_major float4x4 mvp; };
cbuffer Obj : register(b1, space3) { float4 ofs; };
struct VO { float4 a : TEXCOORD0; float4 p : SV_Position; float b : TEXCOORD1; };
VO main(float4 p : POSITION) { VO o; o.p = mul(mvp, p + ofs); o.a = p; o.b = p.z; return o; }
)";

	ComPtr<ID3D12Device> g_dev;
	ComPtr<ID3D12CommandQueue> g_q;

	bool InitDevice()
	{
		ComPtr<IDXGIFactory4> f;
		ComPtr<IDXGIAdapter>  warp;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) || FAILED(f->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) return false;
		if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&g_dev)))) return false;
		D3D12_COMMAND_QUEUE_DESC qd{ D3D12_COMMAND_LIST_TYPE_DIRECT };
		return SUCCEEDED(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_q)));
	}

	ComPtr<ID3D12Resource> Buffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES st)
	{
		D3D12_HEAP_PROPERTIES hp{ heap };
		D3D12_RESOURCE_DESC   d{ D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
		ComPtr<ID3D12Resource> r;
		g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r));
		return r;
	}
	ComPtr<ID3D12Resource> Upload(const void* data, UINT64 size)
	{
		auto  r = Buffer((size + 255) & ~255ull, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
		void* p = nullptr;
		r->Map(0, nullptr, &p);
		std::memcpy(p, data, size);
		r->Unmap(0, nullptr);
		return r;
	}

	// root signature: the "game's" CBVs (b0 and b1 space3) as root CBVs
	std::vector<std::uint8_t> GameRootSig()
	{
		D3D12_ROOT_PARAMETER1 p[2]{};
		p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
		p[0].Descriptor = { 0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_NONE };
		p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		p[1] = p[0];
		p[1].Descriptor = { 1, 3, D3D12_ROOT_DESCRIPTOR_FLAG_NONE };
		D3D12_VERSIONED_ROOT_SIGNATURE_DESC d{ D3D_ROOT_SIGNATURE_VERSION_1_1 };
		d.Desc_1_1 = { 2, p, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT };
		ComPtr<ID3DBlob> b, e;
		D3D12SerializeVersionedRootSignature(&d, &b, &e);
		const auto* q = static_cast<const std::uint8_t*>(b->GetBufferPointer());
		return { q, q + b->GetBufferSize() };
	}

	struct Run
	{
		bool               ok = false;
		std::vector<float> pos;  // 4 per vertex
	};

	// draws the points with stream output of SV_Position; ours = our root CBV contents (nullptr = original root sig)
	Run Draw(const std::vector<std::uint8_t>& vs, const std::vector<std::uint8_t>& rs, int ourParam, const float* ours, const std::vector<float>& verts,
		const float* cam, const float* obj)
	{
		Run                         out;
		ComPtr<ID3D12RootSignature> root;
		if (FAILED(g_dev->CreateRootSignature(0, rs.data(), rs.size(), IID_PPV_ARGS(&root)))) return out;
		D3D12_INPUT_ELEMENT_DESC        ie{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
		D3D12_SO_DECLARATION_ENTRY      so{ 0, "SV_Position", 0, 0, 4, 0 };
		UINT                            stride = 16;
		D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
		pd.pRootSignature = root.Get();
		pd.VS = { vs.data(), vs.size() };
		pd.StreamOutput = { &so, 1, &stride, 1, D3D12_SO_NO_RASTERIZED_STREAM };
		pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
		pd.SampleMask = ~0u;
		pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		pd.InputLayout = { &ie, 1 };
		pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
		pd.SampleDesc = { 1, 0 };
		ComPtr<ID3D12PipelineState> pso;
		const HRESULT               hr = g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
		if (FAILED(hr)) {
			std::printf("        CreateGraphicsPipelineState 0x%08X\n", static_cast<unsigned>(hr));
			return out;
		}
		const UINT n = static_cast<UINT>(verts.size() / 4);
		auto vb = Upload(verts.data(), verts.size() * 4);
		auto cb0 = Upload(cam, 80);
		auto cb1 = Upload(obj, 16);
		float zero[24]{};
		auto cbo = Upload(ours ? ours : zero, 96);
		auto sob = Buffer(4096, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_STREAM_OUT);
		auto rb = Buffer(4096, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
		ComPtr<ID3D12CommandAllocator>    a;
		ComPtr<ID3D12GraphicsCommandList> l;
		g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
		g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a.Get(), pso.Get(), IID_PPV_ARGS(&l));
		l->SetGraphicsRootSignature(root.Get());
		l->SetGraphicsRootConstantBufferView(0, cb0->GetGPUVirtualAddress());
		l->SetGraphicsRootConstantBufferView(1, cb1->GetGPUVirtualAddress());
		if (ourParam >= 0) l->SetGraphicsRootConstantBufferView(static_cast<UINT>(ourParam), cbo->GetGPUVirtualAddress());
		D3D12_VERTEX_BUFFER_VIEW vbv{ vb->GetGPUVirtualAddress(), static_cast<UINT>(verts.size() * 4), 16 };
		l->IASetVertexBuffers(0, 1, &vbv);
		l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_POINTLIST);
		D3D12_STREAM_OUTPUT_BUFFER_VIEW sv{ sob->GetGPUVirtualAddress() + 256, 4096 - 256, sob->GetGPUVirtualAddress() };
		l->SOSetTargets(0, 1, &sv);
		l->DrawInstanced(n, 1, 0, 0);
		D3D12_RESOURCE_BARRIER b{};
		b.Transition = { sob.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_STREAM_OUT, D3D12_RESOURCE_STATE_COPY_SOURCE };
		l->ResourceBarrier(1, &b);
		l->CopyResource(rb.Get(), sob.Get());
		l->Close();
		ID3D12CommandList* ls[] = { l.Get() };
		g_q->ExecuteCommandLists(1, ls);
		ComPtr<ID3D12Fence> f;
		g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f));
		HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		g_q->Signal(f.Get(), 1);
		f->SetEventOnCompletion(1, ev);
		WaitForSingleObject(ev, 10000);
		CloseHandle(ev);
		void* p = nullptr;
		rb->Map(0, nullptr, &p);
		std::uint64_t filled = 0;
		std::memcpy(&filled, p, 8);
		out.pos.assign(static_cast<const float*>(p) + 64, static_cast<const float*>(p) + 64 + n * 4);
		rb->Unmap(0, nullptr);
		out.ok = filled == n * 16ull;
		if (!out.ok) std::printf("        stream output wrote %llu bytes, expected %u\n", static_cast<unsigned long long>(filled), n * 16);
		return out;
	}

	// every output stored twice (first a zero) and, if a_split, the real stores moved into a block of their own: the
	// shapes other compilers emit, which take DxilPatch's general (stack slot) path
	std::string Awkward(const std::string& ll, bool split)
	{
		std::string out, line;
		bool        splitDone = false;
		for (std::size_t st = 0; st <= ll.size();) {
			std::size_t e = ll.find('\n', st);
			if (e == std::string::npos) e = ll.size();
			line = ll.substr(st, e - st);
			st = e + 1;
			const auto q = line.find("call void @dx.op.storeOutput.f32(");
			if (q != std::string::npos) {
				const auto v = line.rfind("float ");
				const auto c = line.find(')', v);
				std::string z = line.substr(0, v) + "float 0.000000e+00" + line.substr(c);
				if (split && !splitDone) {
					out += "  br label %pmtest\n\npmtest:\n";
					splitDone = true;
				}
				out += z + "\n";
			}
			out += line + "\n";
		}
		return out;
	}

	void TestShader(const char* name, const char* src, const wchar_t* profile, const std::vector<std::uint8_t>& rsPatched, int ourParam,
		const std::vector<std::uint8_t>& rsOrig, int awkward = 0)
	{
		std::printf("%s (%ls)%s:\n", name, profile, awkward == 2 ? ", stores doubled in a second block" : awkward ? ", stores doubled" : "");
		std::vector<std::uint8_t> vs, pvs;
		std::string               err;
		if (!pm::dxil::Compile(src, profile, vs, err)) {
			Check(false, std::string("compile: ") + err);
			return;
		}
		Check(pm::dxil::Classify(vs.data(), vs.size()) == pm::dxil::Kind::Dxil, "classified as DXIL");
		std::string why;
		if (awkward) {
			std::string ll;
			pm::dxil::Disassemble(vs.data(), vs.size(), ll);
			std::vector<std::uint8_t> re;
			const bool                ok = pm::dxil::Assemble(Awkward(ll, awkward == 2), re, why);
			Check(ok, "awkward variant assembles" + (ok ? std::string() : ": " + why));
			if (!ok) return;
			vs = re;
		}
		const bool  patched = pm::dxil::PatchPositionOutput(vs.data(), vs.size(), kReg, kSpace, pvs, why);
		Check(patched, "patched + signed" + (patched ? std::string() : ": " + why));
		if (!patched) {
			std::string ll, pt, w2;
			pm::dxil::Disassemble(vs.data(), vs.size(), ll);
			if (pm::dxil::PatchText(ll, kReg, kSpace, pt, w2)) {
				std::FILE* f = nullptr;
				fopen_s(&f, "ucam12_failed.ll", "wb");
				if (f) std::fwrite(pt.data(), 1, pt.size(), f), std::fclose(f);
				std::printf("        patched text written to ucam12_failed.ll\n");
			}
			return;
		}
		// view space -> clip: x, y kept, z' = 0.5 z, w = z (perspective-like, so w = view depth)
		const float cam[20] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0.5F, 0, 0, 0, 1, 0, 1, 0, 0, 0 };  // row-major rows of mvp (+ opt.x = 1)
		const float obj[4] = { 0, 0, 0, 0 };
		const std::vector<float> verts = { 1, 2, 5, 1, -3, 1, 10, 1, 0.25F, -0.5F, 2, 1, 0.3F, 0.7F, 1, 1 };  // the last has w == 1
		const Run base = Draw(vs, rsOrig, -1, nullptr, verts, cam, obj);
		Check(base.ok, "original pipeline runs");
		const Run zero = Draw(pvs, rsPatched, ourParam, nullptr, verts, cam, obj);
		Check(zero.ok && zero.pos == base.pos, "patched with zeros = original, bit for bit");
		float rows[24]{};
		const float D[4][4] = { { 0.1F, -0.2F, 0.05F, 0.3F }, { 0.0F, 0.15F, 0.2F, -0.1F }, { 0.02F, 0.0F, -0.3F, 0.4F }, { 0.0F, 0.1F, 0.25F, 0.05F } };
		const float c[4] = { 0.5F, -1.0F, 0.25F, 2.0F };
		for (int r = 0; r < 4; ++r)
			for (int k = 0; k < 4; ++k) rows[r * 4 + k] = D[r][k];
		for (int r = 0; r < 4; ++r) rows[16 + r] = c[r];
		rows[20] = 1;  // guard on
		const Run mv = Draw(pvs, rsPatched, ourParam, rows, verts, cam, obj);
		bool      exact = mv.ok && base.ok;
		double    maxErr = 0;
		for (std::size_t v = 0; exact && v < base.pos.size() / 4; ++v) {
			const float* p = &base.pos[v * 4];
			for (int r = 0; r < 4; ++r) {
				const bool   keep = p[3] == 1.0F;
				const double want = keep ? p[r] : p[r] + D[r][0] * p[0] + D[r][1] * p[1] + D[r][2] * p[2] + D[r][3] * p[3] + c[r];
				maxErr = std::max(maxErr, std::abs(want - mv.pos[v * 4 + r]));
			}
		}
		Check(exact && maxErr < 1e-5, "patched with a transform = p + D*p + c, w == 1 kept (max error " + std::to_string(maxErr) + ")");
		rows[20] = 0;  // guard off: the w == 1 vertex moves too
		const Run ng = Draw(pvs, rsPatched, ourParam, rows, verts, cam, obj);
		const float* p = &base.pos[12];
		Check(ng.ok && std::abs(ng.pos[12] - (p[0] + D[0][0] * p[0] + D[0][1] * p[1] + D[0][2] * p[2] + D[0][3] * p[3] + c[0])) < 1e-5, "guard off moves w == 1 too");
	}
}

int main(int argc, char** argv)
{
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::filesystem::path dir;
	if (argc > 1) dir = argv[1];
	else {
		wchar_t e[MAX_PATH]{};
		if (!GetEnvironmentVariableW(L"PM_DXC_DIR", e, MAX_PATH)) {
			GetModuleFileNameW(nullptr, e, MAX_PATH);
			dir = std::filesystem::path(e).parent_path().parent_path().parent_path() / L"dist";  // Load() adds \dxc
		}
	}
	if (!dir.empty()) SetEnvironmentVariableW(L"PM_DXC_DIR", (dir / L"").wstring().c_str());
	if (!pm::dxil::Load(dir.wstring())) {
		std::printf("DXC (dxcompiler.dll + dxil.dll) not found: skipped\n");
		return 0;
	}
	std::printf("DXC: %s\n", pm::dxil::LoadedFrom().c_str());
	if (!InitDevice()) {
		std::printf("no WARP D3D12 device: skipped\n");
		return 0;
	}
	const auto rsOrig = GameRootSig();
	std::vector<std::uint8_t> rsPatched;
	std::uint32_t             idx = 0;
	std::string               why;
	Check(pm::rootsig::AppendRootCbv(rsOrig.data(), rsOrig.size(), kReg, kSpace, rsPatched, idx, why), "root CBV appended " + why);
	Check(idx == 2, "our root parameter is the last (2)");
	std::vector<std::uint8_t> again;
	std::uint32_t             idx2 = 0;
	Check(!pm::rootsig::AppendRootCbv(rsPatched.data(), rsPatched.size(), kReg, kSpace, again, idx2, why), "a second append is refused (" + why + ")");

	TestShader("plain", kVsPlain, L"vs_6_0", rsPatched, static_cast<int>(idx), rsOrig);
	TestShader("plain", kVsPlain, L"vs_6_6", rsPatched, static_cast<int>(idx), rsOrig);
	TestShader("branches", kVsBranch, L"vs_6_2", rsPatched, static_cast<int>(idx), rsOrig);
	TestShader("two cbuffers", kVsMany, L"vs_6_0", rsPatched, static_cast<int>(idx), rsOrig);
	TestShader("two cbuffers", kVsMany, L"vs_6_7", rsPatched, static_cast<int>(idx), rsOrig);
	TestShader("plain", kVsPlain, L"vs_6_0", rsPatched, static_cast<int>(idx), rsOrig, 1);
	TestShader("two cbuffers", kVsMany, L"vs_6_6", rsPatched, static_cast<int>(idx), rsOrig, 2);
	std::printf("%d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}
