#include "UniversalCamera.h"
#include "HookshotAdapter.h"
#include "DInputHook.h"
#include "UniversalCamera12.h"

#include "Depth.h"
#include "DxbcPatch.h"
#include "Log.h"
#include "TimeHook.h"
#include "UniversalCameraVk.h"
#include "pm/adapter_api.h"

#include <MinHook.h>
#include <Windows.h>
#include <Psapi.h>
#include <Xinput.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <intrin.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace pm::vt
{
	int D3D11Dev_CreateVertexShader();
	int D3D11Ctx_VSSetConstantBuffers();
}

namespace pm::ucam
{
	namespace
	{
		constexpr UINT     kSlot = 13;
		constexpr double   kDeg = 3.14159265358979323846 / 180.0;
		using CreateVsFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
		using SetCbFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, ID3D11Buffer* const*);

		void*      g_createVsTarget = nullptr;
		void*      g_setCbTarget = nullptr;
		CreateVsFn o_createVs = nullptr;
		SetCbFn    o_setCb = nullptr;

		std::mutex        g_lock;  // pose + settings
		std::atomic<bool> g_hooked{ false }, g_enabled{ false }, g_floating{ false }, g_failed{ false };
		std::atomic<bool> g_installed{ false }, g_wantEarly{ false };
		std::atomic<double> g_zoom{ 1.0 };
		std::atomic<double> g_jitX{ 0.0 }, g_jitY{ 0.0 };  // Clean Shot: a sub-pixel offset of the picture, in NDC units (2 * pixels / size)
		std::atomic<bool>   g_menuKeys{ false };  // the lens: the view magnified about its centre (a real zoom: the scene is drawn that way)
		std::atomic<int>  g_tileN{ 1 }, g_tileX{ 0 }, g_tileY{ 0 };  // tiled shots: the view is one tile of an n x n grid, magnified to the full frame
		std::atomic<bool> g_guard{ true }, g_scopeAny{ false };
		std::uintptr_t    g_selfLo = 0, g_selfHi = 0;  // pm_core's own image: its shaders are never patched

		// stats
		std::atomic<int> g_created{ 0 }, g_patched{ 0 }, g_refused{ 0 }, g_badHash{ 0 }, g_createFailed{ 0 }, g_dumped{ 0 };
		std::atomic<int> g_binds{ 0 }, g_moveBinds{ 0 }, g_lastBinds{ 0 }, g_lastMoveBinds{ 0 };
		std::mutex       g_reasonLock;
		std::unordered_map<std::string, int> g_reasons;

		// camera (game view units), settings
		struct Pose { double x = 0, y = 0, z = 0, yaw = 0, pitch = 0, roll = 0; };
		Pose   g_pose;
		double g_upm = 1.0;           // game units per metre
		double g_vfovDeg = 0;         // vertical FOV of the game's projection; 0 = from 90 deg horizontal at the current aspect
		double g_hfovOverride = 0;    // `ucam fov`
		double g_zScale = -1;         // dz_clip / dw: -1 = from the depth direction (standard 1, reversed 0)
		double g_aspect = 16.0 / 9.0;
		std::uint32_t g_bbW = 0, g_bbH = 0;
		double g_lastTick = 0;
		std::wstring g_exe;
		std::filesystem::path g_dir;

		// constant buffer, owned by the game's device
		ComPtr<ID3D11Device> g_dev;
		ComPtr<ID3D11Buffer> g_cb;
		std::atomic<bool>    g_cbLive{ false };  // non-identity contents uploaded

		std::mutex                                  g_ctxLock;
		std::unordered_map<ID3D11DeviceContext*, bool> g_ctxMove;  // last decision per context

		bool InSelf(const void* ra)
		{
			const auto a = reinterpret_cast<std::uintptr_t>(ra);
			return a >= g_selfLo && a < g_selfHi;
		}

		void Reason(const std::string& why)
		{
			std::scoped_lock l(g_reasonLock);
			if (g_reasons[why]++ == 0 && g_reasons.size() < 40) log::Info("ucam: shader not patched: {}", why);
		}

		void Dump(const void* orig, SIZE_T n, const std::vector<std::uint8_t>& patched)
		{
			ComPtr<ID3DBlob> a, b;
			D3DDisassemble(orig, n, 0, nullptr, &a);
			D3DDisassemble(patched.data(), patched.size(), 0, nullptr, &b);
			std::ofstream out(g_dir / L"ucam_dump.txt", std::ios::app);
			out << "==== original\n" << (a ? static_cast<const char*>(a->GetBufferPointer()) : "?") << "\n==== patched\n"
				<< (b ? static_cast<const char*>(b->GetBufferPointer()) : "(does not disassemble)") << "\n";
		}

		HRESULT STDMETHODCALLTYPE HookCreateVs(ID3D11Device* dev, const void* code, SIZE_T n, ID3D11ClassLinkage* link, ID3D11VertexShader** out)
		{
			if (!g_enabled.load(std::memory_order_relaxed) || !code || link || InSelf(_ReturnAddress())) return o_createVs(dev, code, n, link, out);
			g_created.fetch_add(1, std::memory_order_relaxed);
			if (!dxbc::ChecksumMatches(code, n)) {
				if (g_badHash++ == 0) log::Info("ucam: a shader's checksum doesn't match ours (not patching such shaders)");
				return o_createVs(dev, code, n, link, out);
			}
			std::vector<std::uint8_t> p;
			dxbc::PatchInfo           info;
			std::string               why;
			if (!dxbc::PatchPositionOutput(code, n, kSlot, p, info, why)) {
				g_refused.fetch_add(1, std::memory_order_relaxed);
				Reason(why);
				return o_createVs(dev, code, n, link, out);
			}
			if (!out) return o_createVs(dev, p.data(), p.size(), link, out);  // validation call
			const HRESULT hr = o_createVs(dev, p.data(), p.size(), link, out);
			if (SUCCEEDED(hr)) {
				if (g_patched.fetch_add(1, std::memory_order_relaxed) < 3 && g_dumped++ < 3) Dump(code, n, p);
				return hr;
			}
			if (g_createFailed++ < 5) log::Info("ucam: the device refused a patched shader (0x{:08X}); using the original", static_cast<unsigned>(hr));
			return o_createVs(dev, code, n, link, out);
		}

		// the transform is in use: flying, a tiled shot, or the lens zoomed in
		bool Jittering() { return g_jitX.load(std::memory_order_relaxed) != 0.0 || g_jitY.load(std::memory_order_relaxed) != 0.0; }
		bool Transforming() { return g_floating.load(std::memory_order_relaxed) || g_tileN.load(std::memory_order_relaxed) > 1 || g_zoom.load(std::memory_order_relaxed) > 1.0001 || Jittering(); }
		bool Active() { return g_enabled.load(std::memory_order_relaxed) && Transforming() && g_cbLive.load(std::memory_order_relaxed); }

		void Apply(ID3D11DeviceContext* ctx, bool move)
		{
			ID3D11Buffer* b = move && g_cb ? g_cb.Get() : nullptr;
			if (o_setCb) o_setCb(ctx, kSlot, 1, &b);
		}

		void STDMETHODCALLTYPE HookSetCb(ID3D11DeviceContext* ctx, UINT start, UINT num, ID3D11Buffer* const* bufs)
		{
			o_setCb(ctx, start, num, bufs);
			if (start <= kSlot && kSlot < start + num && !InSelf(_ReturnAddress())) {  // the game overwrote our slot: put ours back
				bool move = false;
				{
					std::scoped_lock l(g_ctxLock);
					auto it = g_ctxMove.find(ctx);
					move = it != g_ctxMove.end() && it->second;
				}
				if (move && Active()) Apply(ctx, true);
			}
		}

		bool SceneDepth(ID3D11DepthStencilView* dsv)
		{
			if (!dsv) return false;
			if (g_scopeAny) return true;
			ComPtr<ID3D11Resource> r;
			dsv->GetResource(&r);
			if (!r) return false;
			if (void* cand = depth::CandidateKey(); cand) {
				if (r.Get() == cand) return true;
				// a twin of the candidate (same size and format: ping-ponged depth for temporal upscaling) is the scene too
				ComPtr<ID3D11Texture2D> a, b;
				if (FAILED(r.As(&a)) || FAILED(static_cast<ID3D11Resource*>(cand)->QueryInterface(IID_PPV_ARGS(&b)))) return false;
				D3D11_TEXTURE2D_DESC da{}, db{};
				a->GetDesc(&da);
				b->GetDesc(&db);
				return da.Width == db.Width && da.Height == db.Height && da.Format == db.Format && da.ArraySize == db.ArraySize && da.SampleDesc.Count == db.SampleDesc.Count;
			}
			ComPtr<ID3D11Texture2D> t;  // no candidate yet: a depth buffer with the back buffer's aspect
			if (FAILED(r.As(&t)) || !g_bbW || !g_bbH) return false;
			D3D11_TEXTURE2D_DESC d{};
			t->GetDesc(&d);
			const double a = static_cast<double>(g_bbW) / g_bbH;
			return d.ArraySize == 1 && d.Height && d.Width >= g_bbW * 0.3 && std::abs(static_cast<double>(d.Width) / d.Height - a) < a * 0.03;
		}

		bool CreateHooks()
		{
			if (!g_createVsTarget || !g_setCbTarget) {
				log::Info("ucam: no D3D11 vtable (D3D11 unavailable): D3D12 only");
				return true;
			}
			MH_STATUS s = MH_CreateHook(g_createVsTarget, reinterpret_cast<void*>(&HookCreateVs), reinterpret_cast<void**>(&o_createVs));
			if (s == MH_OK) s = MH_EnableHook(g_createVsTarget);
			MH_STATUS s2 = MH_CreateHook(g_setCbTarget, reinterpret_cast<void*>(&HookSetCb), reinterpret_cast<void**>(&o_setCb));
			if (s2 == MH_OK) s2 = MH_EnableHook(g_setCbTarget);
			log::Info("ucam: hooks CreateVertexShader {} / VSSetConstantBuffers {} (slots {}/{})", MH_StatusToString(s), MH_StatusToString(s2),
				vt::D3D11Dev_CreateVertexShader(), vt::D3D11Ctx_VSSetConstantBuffers());
			return s == MH_OK && s2 == MH_OK;
		}

		std::string Narrow(const std::wstring& w)
		{
			std::string s;
			for (wchar_t c : w) s += c < 128 ? static_cast<char>(c) : '_';
			return s;
		}

		bool OnAtStartup()
		{
			wchar_t env[8]{};
			if (GetEnvironmentVariableW(L"PM_UCAM", env, 8) && env[0] == L'1') return true;
			const std::wstring key = L"universal_camera." + g_exe;
			for (const auto& f : { g_dir / (L"photomode." + g_exe + L".ini"), g_dir / L"photomode.ini" }) {
				wchar_t v[16]{};
				GetPrivateProfileStringW(L"universal", key.c_str(), L"", v, 16, f.c_str());
				if (v[0]) return _wcsicmp(v, L"On") == 0;
			}
			// Hookshot / Longshot have their own camera adapter. With no choice saved (a fresh install) this came on beside
			// it and turned every tiled photo into mis-aimed, zoomed tiles (lab, 2026-12-02; every verified settings file
			// has "Off" here).
			if (_wcsicmp(g_exe.c_str(), L"longshot") == 0 || _wcsicmp(g_exe.c_str(), L"hookshot") == 0) return false;
			// no choice saved: on when photomode came in with the game (Always Ready), so the free camera needs no setup
			return GetEnvironmentVariableW(L"PM_DORMANT", env, 8) && env[0] == L'1';
		}

		void Profile()
		{
			std::wstring e = g_exe;
			for (auto& c : e) c = static_cast<wchar_t>(towlower(c));
			if (e == L"dark-cloud") g_vfovDeg = 45.0;  // Bevy default perspective: 45 deg vertical, metres
			else if (e == L"skyrimse" || e == L"skyrimvr" || e == L"fallout4" || e == L"skyrim" || e == L"fallout4vr") {
				g_upm = 70.0;
				g_vfovDeg = 2.0 * std::atan(std::tan(35.0 * kDeg) * 0.75) / kDeg;  // fov 70 is horizontal at 4:3 (hor+)
			} else if (e.ends_with(L"-shipping") || e.ends_with(L"-win64-shipping")) {
				g_upm = 100.0;
			}
		}

		// sx = P[0][0], sy = P[1][1] of the game's projection estimate
		void Scales(double& sx, double& sy)
		{
			double vf = g_vfovDeg;
			if (g_hfovOverride > 0) vf = 2.0 * std::atan(std::tan(g_hfovOverride * kDeg * 0.5) / g_aspect) / kDeg;
			if (vf <= 0) vf = 2.0 * std::atan(std::tan(45.0 * kDeg) / g_aspect) / kDeg;  // 90 deg horizontal (Photomode's Game FOV Auto)
			sy = 1.0 / std::tan(vf * kDeg * 0.5);
			sx = sy / g_aspect;
		}

		struct V { double x, y, z; };
		V    Add(V a, V b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
		V    Mul(V a, double s) { return { a.x * s, a.y * s, a.z * s }; }
		double Dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

		// clip -> original view (x/sx, y/sy, w) -> world (fwd = +X, right = +Y, up = +Z) -> new view -> clip
		// a_reversed: the depth direction when the caller knows it (-1 = ask Depth.cpp); a_yDown: clip-space y points down
		// (native Vulkan; wgpu flips with a negative viewport, so its shaders write y up like D3D)
		void Build(float rows[dxbc::kConstantRows][4], int a_reversed = -1, bool a_yDown = false)
		{
			Pose   p;
			double sx, sy, zs;
			{
				std::scoped_lock l(g_lock);
				p = g_floating.load() ? g_pose : Pose{};  // not flying: the game's own camera (zoom / tiles only)
				Scales(sx, sy);
				zs = g_zScale >= 0 ? g_zScale : (a_reversed >= 0 ? a_reversed : depth::GuessReversed()) == 1 ? 0.0 : 1.0;
				if (a_yDown) sy = -sy;
			}
			const int    tn = g_tileN.load(), tx = g_tileX.load(), ty = g_tileY.load();
			const double zoom = g_zoom.load();
			const double jx = g_jitX.load(), jy = g_jitY.load();
			const double cp = std::cos(p.pitch * kDeg), spch = std::sin(p.pitch * kDeg), cy = std::cos(p.yaw * kDeg), syw = std::sin(p.yaw * kDeg);
			const V      f{ cp * cy, cp * syw, spch }, r0{ -syw, cy, 0 };
			const V      u0{ f.y * r0.z - f.z * r0.y, f.z * r0.x - f.x * r0.z, f.x * r0.y - f.y * r0.x };
			const double cr = std::cos(p.roll * kDeg), sr = std::sin(p.roll * kDeg);
			const V      r = Add(Mul(r0, cr), Mul(u0, sr)), u = Add(Mul(u0, cr), Mul(r0, -sr));
			auto         map = [&](const double in[4], double o[4]) {
				const V w{ in[3], in[0] / sx, in[1] / sy };
				const V d{ w.x - p.x, w.y - p.y, w.z - p.z };
				const double nx = Dot(d, r), ny = Dot(d, u), nz = Dot(d, f);
				o[0] = sx * nx;
				o[1] = sy * ny;
				o[2] = in[2] + zs * (nz - in[3]);
				o[3] = nz;
				o[0] *= zoom;
				o[1] *= zoom;
				if (tn > 1) {  // tiled shot: this tile of the frame fills the screen (rows from the top; clip y up unless a_yDown)
					const double cxn = 2.0 * tx + 1 - tn, cyn = a_yDown ? 2.0 * ty + 1 - tn : tn - (2.0 * ty + 1);
					o[0] = tn * o[0] - cxn * o[3];
					o[1] = tn * o[1] - cyn * o[3];
				}
				o[0] += jx * o[3];  // Clean Shot's sub-pixel offset (after the tile / zoom: it is in screen pixels)
				o[1] += (a_yDown ? -jy : jy) * o[3];
			};
			const double zero[4]{};
			double       c[4];
			map(zero, c);
			for (int i = 0; i < 4; ++i) {
				double e[4]{}, o[4];
				e[i] = 1;
				map(e, o);
				for (int rI = 0; rI < 4; ++rI) rows[rI][i] = static_cast<float>(o[rI] - c[rI] - (rI == i ? 1.0 : 0.0));
			}
			for (int rI = 0; rI < 4; ++rI) rows[4][rI] = static_cast<float>(c[rI]);
			rows[5][0] = g_guard ? 1.0F : 0.0F;
			rows[5][1] = rows[5][2] = rows[5][3] = 0;
		}

		bool OurWindowFocused()
		{
			DWORD pid = 0;
			GetWindowThreadProcessId(GetForegroundWindow(), &pid);
			return pid == GetCurrentProcessId();
		}

		using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
		XInputGetStateFn XInput()
		{
			static XInputGetStateFn fn = [] {
				HMODULE m = LoadLibraryW(L"xinput1_4.dll");
				if (!m) m = LoadLibraryW(L"xinput9_1_0.dll");
				return m ? reinterpret_cast<XInputGetStateFn>(reinterpret_cast<void*>(GetProcAddress(m, "XInputGetState"))) : nullptr;
			}();
			return fn;
		}
		double Stick(SHORT v)
		{
			const double x = std::clamp(v / 32767.0, -1.0, 1.0), dead = 0.24;
			if (std::abs(x) < dead) return 0;
			const double t = (std::abs(x) - dead) / (1 - dead);
			return std::copysign(t * t, x);
		}

		// keyboard: WASD move, E/Q up/down, arrows look, Z/C roll, X level, Shift x4, Alt x0.2; gamepad like the Unreal adapter
		void Fly(double dt)
		{
			double f = 0, r = 0, up = 0, yaw = 0, pitch = 0, roll = 0, mult = 1;
			bool   level = false;
			auto   down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
			if (OurWindowFocused()) {
				f += down('W') - down('S');
				r += down('D') - down('A');
				up += (down('E') || down(VK_SPACE)) - (down('Q') || down(VK_SHIFT));  // E / Space up, Q / Shift down
				if (!g_menuKeys.load(std::memory_order_relaxed)) {
					yaw += down(VK_RIGHT) - down(VK_LEFT);
					pitch += down(VK_UP) - down(VK_DOWN);
				}
				roll += down('C') - down('Z');
				level = down('X');
				if (down(VK_CONTROL)) mult *= 4;  // Ctrl fast, Alt slow
				if (down(VK_MENU)) mult *= 0.2;
			}
			if (auto get = XInput()) {
				XINPUT_STATE st{};
				if (get(0, &st) == ERROR_SUCCESS) {
					const auto& g = st.Gamepad;
					f += Stick(g.sThumbLY);
					r += Stick(g.sThumbLX);
					up += (g.bRightTrigger - g.bLeftTrigger) / 255.0;
					yaw += Stick(g.sThumbRX);
					pitch += Stick(g.sThumbRY);
					if (g.wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) roll += 1;
					if (g.wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) roll -= 1;
					if (g.wButtons & XINPUT_GAMEPAD_Y) level = true;
					if (g.wButtons & XINPUT_GAMEPAD_A) mult *= 4;
					if (g.wButtons & XINPUT_GAMEPAD_B) mult *= 0.2;
				}
			}
			if (!f && !r && !up && !yaw && !pitch && !roll && !level) return;
			std::scoped_lock l(g_lock);
			g_pose.yaw += yaw * 90.0 * dt;
			g_pose.pitch = std::clamp(g_pose.pitch + pitch * 90.0 * dt, -89.9, 89.9);
			g_pose.roll = level ? 0.0 : std::clamp(g_pose.roll + roll * 30.0 * std::min(mult, 2.0) * dt, -90.0, 90.0);
			const double cp = std::cos(g_pose.pitch * kDeg), spch = std::sin(g_pose.pitch * kDeg), cy = std::cos(g_pose.yaw * kDeg), syw = std::sin(g_pose.yaw * kDeg);
			const double s = 5.0 * g_upm * mult * dt;  // 5 m/s
			g_pose.x += (cp * cy * f - syw * r) * s;
			g_pose.y += (cp * syw * f + cy * r) * s;
			g_pose.z += (spch * f + up) * s;
		}
	}

	bool ScopeAny() { return g_scopeAny; }

	void MouseLook(float dx, float dy)
	{
		if (!g_floating) return;
		std::scoped_lock l(g_lock);
		const double k = 0.1 / g_zoom.load();  // look slower when zoomed in
		g_pose.yaw += dx * k;
		g_pose.pitch = std::clamp(g_pose.pitch - dy * k, -89.9, 89.9);
	}

	namespace
	{
		// pm_core's image, folder, the game's exe name and its profile (once; the Vulkan device can come before Install)
		void Identity()
		{
			static std::once_flag once;
			std::call_once(once, [] {
		HMODULE self = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Install), &self);
		MODULEINFO mi{};
		if (self && GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof(mi))) {
			g_selfLo = reinterpret_cast<std::uintptr_t>(mi.lpBaseOfDll);
			g_selfHi = g_selfLo + mi.SizeOfImage;
			wchar_t buf[MAX_PATH]{};
			GetModuleFileNameW(self, buf, MAX_PATH);
			g_dir = std::filesystem::path(buf).parent_path();
			if (g_dir.filename() == L"x86") g_dir = g_dir.parent_path();
		}
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		g_exe = std::filesystem::path(exe).stem().wstring();
		if (_wcsicmp(g_exe.c_str(), L"longshot-game") == 0) g_exe = L"longshot";  // (Longshot 4.0's exe name)
		Profile();
			});
		}
	}

	bool WantedAtStartup()
	{
		Identity();
		return OnAtStartup();
	}

	bool MovingNow() { return g_enabled.load(std::memory_order_relaxed) && Transforming(); }

	void TickVk(unsigned w, unsigned h)
	{
		if (h) {
			std::scoped_lock l(g_lock);
			g_aspect = static_cast<double>(w) / h;
		}
		const double now = timehook::RealSeconds(), dt = g_lastTick > 0 ? std::clamp(now - g_lastTick, 0.0, 0.1) : 0.0;
		g_lastTick = now;
		if (g_floating) Fly(dt);
	}

	void BuildRows(float a_rows[6][4], int a_reversed, bool a_yDown)
	{
		static_assert(dxbc::kConstantRows == 6);
		Build(a_rows, a_reversed, a_yDown);
	}

	void Install(ID3D11DeviceContext* ctx)
	{
		Identity();
		if (ctx) {
			ComPtr<ID3D11Device> dev;
			ctx->GetDevice(&dev);
			if (dev) g_createVsTarget = (*reinterpret_cast<void***>(dev.Get()))[vt::D3D11Dev_CreateVertexShader()];
			g_setCbTarget = (*reinterpret_cast<void***>(ctx))[vt::D3D11Ctx_VSSetConstantBuffers()];
		}
		g_installed = true;
		if (OnAtStartup() || g_wantEarly) {
			log::Info("ucam: Universal Camera is on for this game at startup: vertex shaders will be patched as they are created");
			Enable(true);
		}
	}

	bool Enable(bool on)
	{
		if (!g_installed) return false;  // before hooks::Install (the settings load): Install() applies the startup switch itself
		if (on && !g_hooked) {
			static std::mutex m;
			std::scoped_lock  l(m);
			if (g_failed) return false;
			if (!g_installed) {  // asked before hooks::Install knew D3D11's functions (the Rig setting at start-up): Install enables it
				g_wantEarly = true;
				return true;
			}
			if (!g_hooked) {
				if (!CreateHooks()) {
					g_failed = true;
					return false;
				}
				g_hooked = true;
				dinput::Install();  // mouse look in DirectInput games (Skyrim...)
			}
		}
		if (on) ucamvk::OnEnable();  // Vulkan: hooks the device if it was made before (only later pipelines get patched)
		if (g_enabled.exchange(on) != on) {
			log::Info("ucam: {} ({}; {} units/m)", on ? "ON" : "off", g_patched.load() ? std::format("{} shaders patched", g_patched.load()) : std::string("no shaders patched yet"), g_upm);
			if (!on) SetFloating(false);
		}
		return true;
	}
	bool Enabled() { return g_enabled; }

	void SetFloating(bool on)
	{
		if (on && !g_enabled) return;
		if (g_floating.exchange(on) != on) {
			std::scoped_lock l(g_lock);
			g_pose = {};
			log::Info("ucam: floating camera {}", on ? "on (starts at the game camera)" : "off");
			if (on && g_patched == 0 && ucamvk::Patched() == 0) log::Info("ucam: WARNING no vertex shader was patched: start the game with Universal Camera on (env PM_UCAM=1 or the Rig toggle, then restart)");
		}
	}
	bool Floating() { return g_floating; }

	bool CanJitter() { return g_enabled && (g_patched.load() > 0 || ucamvk::Patched() > 0 || (ucam12::Installed() && ucam12::Patched())); }
	bool CanTile() { return CanJitter(); }  // (tiles and the Clean Shot offset ride on the same patched shaders)
	void SetZoom(double z) { g_zoom = std::clamp(z, 1.0, 16.0); }
	void SetJitter(double x, double y)
	{
		if (hookshot::Active()) hookshot::SetJitter(x, y);
		g_jitX = x;
		g_jitY = y;
	}
	void SetMenuKeys(bool on) { g_menuKeys = on; }
	void SetTile(int n, int ix, int iy)
	{
		if (hookshot::Active()) hookshot::SetTile(n, ix, iy);
		g_tileX = ix;
		g_tileY = iy;
		g_tileN = std::max(1, n);
	}

	bool GetPose(PmCameraPose& o)
	{
		std::scoped_lock l(g_lock);
		o.position[0] = static_cast<float>(g_pose.x);
		o.position[1] = static_cast<float>(g_pose.y);
		o.position[2] = static_cast<float>(g_pose.z);
		o.pitch = static_cast<float>(g_pose.pitch);
		o.yaw = static_cast<float>(g_pose.yaw);
		o.roll = static_cast<float>(g_pose.roll);
		double sx, sy;
		Scales(sx, sy);
		o.hfovDeg = static_cast<float>(2.0 * std::atan(1.0 / sx) / kDeg);
		o.unitsPerMeter = static_cast<float>(g_upm);
		return g_enabled;
	}

	void SetPose(const PmCameraPose& p)
	{
		if (!g_floating) return;
		std::scoped_lock l(g_lock);
		g_pose = { p.position[0], p.position[1], p.position[2], p.yaw, std::clamp<double>(p.pitch, -89.9, 89.9), p.roll };
	}

	void OnSetRenderTargets11(ID3D11DeviceContext* ctx, unsigned, ID3D11RenderTargetView* const*, ID3D11DepthStencilView* dsv)
	{
		if (!g_hooked.load(std::memory_order_relaxed) || !ctx) return;
		const bool move = Active() && SceneDepth(dsv);
		bool       was = false;
		{
			std::scoped_lock l(g_ctxLock);
			auto& m = g_ctxMove[ctx];
			was = m;
			m = move;
		}
		if (move || was) Apply(ctx, move);
		g_binds.fetch_add(1, std::memory_order_relaxed);
		if (move) g_moveBinds.fetch_add(1, std::memory_order_relaxed);
	}

	void OnPresent(IDXGISwapChain* sc)
	{
		if (!g_hooked.load(std::memory_order_relaxed) || !sc) return;
		ComPtr<ID3D11Device> dev;
		if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) {  // D3D12: same pose and fly input, the buffer lives in UniversalCamera12
			if (!ucam12::Installed()) return;
			DXGI_SWAP_CHAIN_DESC d{};
			if (SUCCEEDED(sc->GetDesc(&d)) && d.BufferDesc.Height) {
				g_bbW = d.BufferDesc.Width;
				g_bbH = d.BufferDesc.Height;
				std::scoped_lock l(g_lock);
				g_aspect = static_cast<double>(g_bbW) / g_bbH;
			}
			const double now = timehook::RealSeconds(), dt = g_lastTick > 0 ? std::clamp(now - g_lastTick, 0.0, 0.1) : 0.0;
			g_lastTick = now;
			if (g_floating) Fly(dt);
			float rows[dxbc::kConstantRows][4];
			Build(rows);
			ucam12::OnPresent(rows, g_enabled && Transforming(), g_bbW, g_bbH);
			return;
		}
		DXGI_SWAP_CHAIN_DESC d{};
		if (SUCCEEDED(sc->GetDesc(&d)) && d.BufferDesc.Height) {
			g_bbW = d.BufferDesc.Width;
			g_bbH = d.BufferDesc.Height;
			std::scoped_lock l(g_lock);
			g_aspect = static_cast<double>(g_bbW) / g_bbH;
		}
		if (dev != g_dev) {
			g_dev = dev;
			g_cb.Reset();
			D3D11_BUFFER_DESC bd{ dxbc::kConstantRows * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER };
			if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_cb))) log::Info("ucam: constant buffer creation failed");
		}
		const double now = timehook::RealSeconds(), dt = g_lastTick > 0 ? std::clamp(now - g_lastTick, 0.0, 0.1) : 0.0;
		g_lastTick = now;
		if (g_floating) Fly(dt);
		if (g_cb) {
			float rows[dxbc::kConstantRows][4];
			Build(rows);
			ComPtr<ID3D11DeviceContext> ctx;
			dev->GetImmediateContext(&ctx);
			ctx->UpdateSubresource(g_cb.Get(), 0, nullptr, rows, 0, 0);
			g_cbLive = true;
		}
		g_lastBinds = g_binds.exchange(0);
		g_lastMoveBinds = g_moveBinds.exchange(0);
		static int frame = 0;
		if (g_floating && ++frame % 600 == 0)
			log::Info("ucam: {} of {} render-target binds moved last frame; {} shaders patched, {} refused", g_lastMoveBinds.load(), g_lastBinds.load(), g_patched.load(), g_refused.load());
	}

	void Command(const std::string& args)
	{
		std::istringstream is(args);
		std::string        c;
		is >> c;
		double a = 0, b = 0, z = 0;
		is >> a >> b >> z;
		const bool on = args.find(" on") != std::string::npos;
		if (c == "on") {
			if (!Enable(true)) log::Info("ucam: could not start");
			SetFloating(true);
		} else if (c == "off") {
			SetFloating(false);
		} else if (c == "move") {  // metres, camera-relative (forward, right, up = world up)
			std::scoped_lock l(g_lock);
			const double cp = std::cos(g_pose.pitch * kDeg), spch = std::sin(g_pose.pitch * kDeg), cy = std::cos(g_pose.yaw * kDeg), syw = std::sin(g_pose.yaw * kDeg);
			g_pose.x += (cp * cy * a - syw * b) * g_upm;
			g_pose.y += (cp * syw * a + cy * b) * g_upm;
			g_pose.z += (spch * a + z) * g_upm;
		} else if (c == "turn") {
			std::scoped_lock l(g_lock);
			g_pose.yaw += a;
			g_pose.pitch = std::clamp(g_pose.pitch + b, -89.9, 89.9);
			g_pose.roll += z;
		} else if (c == "reset") {
			std::scoped_lock l(g_lock);
			g_pose = {};
		} else if (c == "fov") {
			std::scoped_lock l(g_lock);
			g_hfovOverride = a;
		} else if (c == "upm") {
			std::scoped_lock l(g_lock);
			if (a > 0) g_upm = a;
		} else if (c == "zscale") {
			std::scoped_lock l(g_lock);
			g_zScale = a;
		} else if (c == "guard") {
			g_guard = on;
		} else if (c == "scope") {
			g_scopeAny = args.find("any") != std::string::npos;
		} else if (c == "yflip" || c == "vkdepth") {
			ucamvk::Command(args);  // Vulkan: clip-space y direction (auto|on|off), scene depth pick
		}
		Pose   p;
		double sx, sy;
		{
			std::scoped_lock l(g_lock);
			p = g_pose;
			Scales(sx, sy);
		}
		log::Info("ucam: {} floating {} pose ({:.1f}, {:.1f}, {:.1f}) units, yaw {:.1f} pitch {:.1f} roll {:.1f}; hfov {:.1f} (aspect {:.3f}), {} units/m; "
				  "patched {} refused {} created {} bad-hash {} device-refused {}; binds moved {} of {}; guard {} scope {}",
			c, g_floating.load(), p.x, p.y, p.z, p.yaw, p.pitch, p.roll, 2.0 * std::atan(1.0 / sx) / kDeg, g_aspect, g_upm, g_patched.load(), g_refused.load(),
			g_created.load(), g_badHash.load(), g_createFailed.load(), g_lastMoveBinds.load(), g_lastBinds.load(), g_guard.load(), g_scopeAny ? "any" : "depth");
		if (ucam12::Installed()) log::Info("ucam12: {}", ucam12::Status());
		if (ucamvk::Active()) log::Info("ucam vulkan: {}", ucamvk::Status());
	}
}
