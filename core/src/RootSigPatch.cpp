#include "RootSigPatch.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <format>

using Microsoft::WRL::ComPtr;

namespace pm::rootsig
{
	namespace
	{
		template <class P>
		std::uint32_t Cost(const P* p, UINT n)
		{
			std::uint32_t c = 0;
			for (UINT i = 0; i < n; ++i) {
				switch (p[i].ParameterType) {
				case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: c += 1; break;
				case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: c += p[i].Constants.Num32BitValues; break;
				default: c += 2; break;
				}
			}
			return c;
		}
		template <class P>
		bool Uses(const P* p, UINT n, std::uint32_t reg, std::uint32_t space)
		{
			for (UINT i = 0; i < n; ++i)
				if (p[i].ParameterType == D3D12_ROOT_PARAMETER_TYPE_CBV && p[i].Descriptor.ShaderRegister == reg && p[i].Descriptor.RegisterSpace == space) return true;
			return false;
		}
	}

	bool AppendRootCbv(const void* blob, std::size_t n, std::uint32_t reg, std::uint32_t space, std::vector<std::uint8_t>& out, std::uint32_t& index, std::string& why)
	{
		ComPtr<ID3D12VersionedRootSignatureDeserializer> des;
		if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, n, IID_PPV_ARGS(&des)))) return why = "does not deserialize", false;
		const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* d = nullptr;
		d = des->GetUnconvertedRootSignatureDesc();
		if (!d) return why = "no desc", false;
		if ((d->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? d->Desc_1_0.Flags : d->Desc_1_1.Flags) & D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE)
			return why = "local (ray tracing) root signature", false;
		D3D12_VERSIONED_ROOT_SIGNATURE_DESC nd = *d;  // 1.2 has 1.1's layout (only its sampler struct is bigger, passed through)
		std::vector<D3D12_ROOT_PARAMETER>  p0;
		std::vector<D3D12_ROOT_PARAMETER1> p1;
		if (d->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) {
			const auto& s = d->Desc_1_0;
			if (s.Flags & D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS) return why = "denies vertex shader access", false;
			if (Cost(s.pParameters, s.NumParameters) + 2 > 64) return why = "root signature full", false;
			if (Uses(s.pParameters, s.NumParameters, reg, space)) return why = "register in use", false;
			p0.assign(s.pParameters, s.pParameters + s.NumParameters);
			D3D12_ROOT_PARAMETER r{};
			r.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
			r.Descriptor = { reg, space };
			r.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;  // the vertex or (tessellating) domain shader
			p0.push_back(r);
			nd.Desc_1_0.NumParameters = static_cast<UINT>(p0.size());
			nd.Desc_1_0.pParameters = p0.data();
			index = static_cast<std::uint32_t>(p0.size() - 1);
		} else if (d->Version == D3D_ROOT_SIGNATURE_VERSION_1_1 || static_cast<int>(d->Version) == 3) {
			const auto& s = d->Desc_1_1;
			if (s.Flags & D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS) return why = "denies vertex shader access", false;
			if (Cost(s.pParameters, s.NumParameters) + 2 > 64) return why = "root signature full", false;
			if (Uses(s.pParameters, s.NumParameters, reg, space)) return why = "register in use", false;
			p1.assign(s.pParameters, s.pParameters + s.NumParameters);
			D3D12_ROOT_PARAMETER1 r{};
			r.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
			r.Descriptor = { reg, space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE };
			r.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;  // the vertex or (tessellating) domain shader
			p1.push_back(r);
			nd.Desc_1_1.NumParameters = static_cast<UINT>(p1.size());
			nd.Desc_1_1.pParameters = p1.data();
			index = static_cast<std::uint32_t>(p1.size() - 1);
		} else {
			return why = std::format("root signature version {}", static_cast<int>(d->Version)), false;
		}
		ComPtr<ID3DBlob> b, err;
		if (FAILED(D3D12SerializeVersionedRootSignature(&nd, &b, &err)) || !b) {
			why = "serialize: " + (err ? std::string(static_cast<const char*>(err->GetBufferPointer()), err->GetBufferSize()) : std::string("failed"));
			while (!why.empty() && (why.back() == '\0' || why.back() == '\n')) why.pop_back();
			return false;
		}
		const auto* p = static_cast<const std::uint8_t*>(b->GetBufferPointer());
		out.assign(p, p + b->GetBufferSize());
		return true;
	}
}
