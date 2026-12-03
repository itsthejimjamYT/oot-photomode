#include "ImageWriter.h"

#include "Log.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WINDOWS_UTF8
#include <stb_image_write.h>

#include <Windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

#include <chrono>
#include <format>
#include <thread>

namespace pm
{
	std::filesystem::path MakeCapturePath(const std::filesystem::path& a_dir, const std::wstring& a_game, const std::wstring& a_tag)
	{
		SYSTEMTIME t{};
		GetLocalTime(&t);
		const auto base = std::format(L"{}_{:04}{:02}{:02}_{:02}{:02}{:02}_{}", a_game, t.wYear, t.wMonth, t.wDay, t.wHour,
			t.wMinute, t.wSecond, a_tag);
		auto path = a_dir / (base + L".png");
		for (int i = 2; std::filesystem::exists(path); ++i) path = a_dir / std::format(L"{}_{}.png", base, i);
		return path;
	}

	void SavePngAsync(std::filesystem::path a_path, std::uint32_t a_w, std::uint32_t a_h, std::vector<std::uint8_t> a_rgba,
		std::function<void(bool)> a_done)
	{
		std::thread([path = std::move(a_path), a_w, a_h, rgba = std::move(a_rgba), done = std::move(a_done)] {
			std::error_code ec;
			std::filesystem::create_directories(path.parent_path(), ec);
			const auto u8 = path.u8string();
			const bool ok = stbi_write_png(reinterpret_cast<const char*>(u8.c_str()), static_cast<int>(a_w), static_cast<int>(a_h), 4,
								rgba.data(), static_cast<int>(a_w * 4)) != 0;
			log::Info("png {} ({}x{}): {}", reinterpret_cast<const char*>(u8.c_str()), a_w, a_h, ok ? "saved" : "FAILED");
			if (done) done(ok);
		}).detach();
	}

	namespace
	{
		bool WritePng16(const std::filesystem::path& path, std::uint32_t w, std::uint32_t h, const std::vector<std::uint16_t>& rgb, std::string& why)
		{
			using Microsoft::WRL::ComPtr;
			ComPtr<IWICImagingFactory> f;
			HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
			ComPtr<IWICStream>          s;
			ComPtr<IWICBitmapEncoder>   enc;
			ComPtr<IWICBitmapFrameEncode> frame;
			ComPtr<IPropertyBag2>       props;
			if (SUCCEEDED(hr)) hr = f->CreateStream(&s);
			if (SUCCEEDED(hr)) hr = s->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
			if (SUCCEEDED(hr)) hr = f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
			if (SUCCEEDED(hr)) hr = enc->Initialize(s.Get(), WICBitmapEncoderNoCache);
			if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, &props);
			if (SUCCEEDED(hr) && props) {  // adaptive row filters: noticeably smaller files, same pixels
				PROPBAG2 opt{};
				opt.pstrName = const_cast<wchar_t*>(L"FilterOption");
				VARIANT v{};
				v.vt = VT_UI1;
				v.bVal = WICPngFilterAdaptive;
				props->Write(1, &opt, &v);
			}
			if (SUCCEEDED(hr)) hr = frame->Initialize(props.Get());
			if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
			WICPixelFormatGUID fmt = GUID_WICPixelFormat48bppRGB;
			if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
			if (SUCCEEDED(hr) && fmt != GUID_WICPixelFormat48bppRGB) hr = E_FAIL;  // the encoder wants another format: don't write garbage
			if (SUCCEEDED(hr)) hr = frame->WritePixels(h, w * 6, static_cast<UINT>(rgb.size() * 2), reinterpret_cast<BYTE*>(const_cast<std::uint16_t*>(rgb.data())));
			if (SUCCEEDED(hr)) hr = frame->Commit();
			if (SUCCEEDED(hr)) hr = enc->Commit();
			if (FAILED(hr)) why = std::format("0x{:08X}", static_cast<unsigned>(hr));
			return SUCCEEDED(hr);
		}
	}

	void SavePng16Async(std::filesystem::path a_path, std::uint32_t a_w, std::uint32_t a_h, std::vector<std::uint16_t> a_rgb, std::function<void(bool)> a_done)
	{
		std::thread([path = std::move(a_path), a_w, a_h, rgb = std::move(a_rgb), done = std::move(a_done)] {
			std::error_code ec;
			std::filesystem::create_directories(path.parent_path(), ec);
			const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			std::string   why;
			const bool    ok = WritePng16(path, a_w, a_h, rgb, why);
			if (SUCCEEDED(co)) CoUninitialize();
			if (!ok) std::filesystem::remove(path, ec);
			const auto u8 = path.u8string();
			log::Info("png16 {} ({}x{}): {}{}", reinterpret_cast<const char*>(u8.c_str()), a_w, a_h, ok ? "saved" : "FAILED ", why);
			if (done) done(ok);
		}).detach();
	}
}
