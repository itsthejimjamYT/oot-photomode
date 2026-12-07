#include "Photomode.h"

#include "CameraMath.h"
#include "FilmRecipes.h"
#include "CrashLog.h"
#include "Depth.h"
#include "EmuAdapter.h"
#include "HookshotAdapter.h"
#include "Hooks.h"
#include "InputBlock.h"
#include "Restart.h"
#include "UniversalCamera.h"
#include "UniversalCameraVk.h"
#include "VkDepth.h"
#include "Vram.h"
#include "ImageWriter.h"
#include "Log.h"
#include "LoaderInstall.h"

#include <ShObjIdl.h>
#include <imgui.h>
#include <imgui_impl_win32.h>
#include <d3d9.h>
#include <windowsx.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cwctype>
#include <cwchar>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <span>
#include <sstream>
#include <thread>

using Microsoft::WRL::ComPtr;

#include <atomic>
extern std::atomic<int> g_pmBlurTest;
extern std::atomic<int> g_pmLightPass;
extern std::atomic<int> g_pmHalfBlur;
static std::array<float, 40> g_fxPackSeen{};
extern std::atomic<int> g_pmLowLatency;
namespace pm
{
	static std::string g_dofWhy;        // why the live blur is on or off (the log command prints it)
	namespace
	{
		struct AsyncKeys final : IKeyState
		{
			bool IsDown(std::uint16_t vk) const override { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
		};

		bool GameHasFocus()
		{
			DWORD pid = 0;
			GetWindowThreadProcessId(GetForegroundWindow(), &pid);
			return pid == GetCurrentProcessId();
		}

		LRESULT CALLBACK HookedWndProc(HWND w, UINT m, WPARAM wp, LPARAM lp) { return Photomode::Get().WndProc(w, m, wp, lp); }

		std::string Narrow(const std::wstring& w)
		{
			if (w.empty()) return {};
			const int   n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
			std::string s(static_cast<std::size_t>(n), '\0');
			WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
			return s;
		}

		std::wstring Widen(const std::string& t)
		{
			return std::wstring(t.begin(), t.end());  // (take names are plain ASCII)
		}

		// pm_autotest.txt containing "adapter" runs the adapter test (stages 100+) instead of the full one
		bool AutotestWantsAdapter(const std::filesystem::path& f)
		{
			std::ifstream in(f);
			std::string   s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			return s.find("adapter") != std::string::npos;
		}

		// the Depth page's Game FOV (horizontal degrees; 0 = Auto)
		constexpr double kGameFovTable[] = { 0, 40, 50, 60, 70, 75, 80, 85, 90, 100, 110 };
		double GameFovDeg(int i) { return kGameFovTable[std::clamp(i, 0, static_cast<int>(std::size(kGameFovTable)) - 1)]; }

		// Pose Mode drag directions, measured in SH2 (Unreal): a world-axis turn of +30 deg about the view axis moved the
		// limb 30 deg COUNTER-clockwise on screen, +25 about camera-up moved the hand LEFT, +25 about camera-right moved
		// the elbow DOWN. So a clockwise sweep / rightward drag need the negative turn, a downward drag the positive.
		constexpr float kPoseSweepSign = -1.0F;
		constexpr float kPoseTrackUpSign = -1.0F;
		constexpr float kPoseTrackRightSign = 1.0F;

		cam::Pose ToPose(const PmCameraPose& p);

		// Rotation gizmo: a point of the ring of radius r around centre c, in the plane perpendicular to `a`.
		// v = a x u, so increasing th is a positive (right-hand) turn about a: the direction RotateBoneWorld turns.
		using D3 = std::array<double, 3>;
		D3 RingPoint(const D3& c, const D3& a, double r, double th)
		{
			const D3     ref = std::abs(a[2]) < 0.9 ? D3{ 0, 0, 1 } : D3{ 1, 0, 0 };
			D3           u{ a[1] * ref[2] - a[2] * ref[1], a[2] * ref[0] - a[0] * ref[2], a[0] * ref[1] - a[1] * ref[0] };
			const double ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
			for (auto& e : u) e /= ul;
			const D3 v{ a[1] * u[2] - a[2] * u[1], a[2] * u[0] - a[0] * u[2], a[0] * u[1] - a[1] * u[0] };
			const double cs = std::cos(th), sn = std::sin(th);
			return { c[0] + r * (cs * u[0] + sn * v[0]), c[1] + r * (cs * u[1] + sn * v[1]), c[2] + r * (cs * u[2] + sn * v[2]) };
		}
		// Vertical frames rendered sideways: the adapter rolls the view +90 degrees, which puts the frame's top at the
		// rendered image's left. kRotMap > 0: frame (u, v) = rendered (v, 1 - u); < 0 the other way round.
		constexpr float kRotMap = 1.0F;
		constexpr float kViewRoll = 90.0F;

		// World point -> render pixels with the camera the frame was rendered with; false behind the camera.
		bool ProjectTo(const PmCameraPose& cp, const D3& p, float w, float h, float& sx, float& sy)
		{
			const auto      pose = ToPose(cp);
			const auto      f = cam::Forward(pose);
			const cam::Vec3 d{ p[0] - cp.position[0], p[1] - cp.position[1], p[2] - cp.position[2] };
			if (d.x * f.x + d.y * f.y + d.z * f.z <= 1.0) return false;
			const double tx = std::tan(cp.hfovDeg * 3.14159265358979 / 360.0), ty = tx * h / w;
			const auto   s = cam::Project(pose, { p[0], p[1], p[2] });
			sx = static_cast<float>(w * 0.5 * (1 + s[0] / tx));
			sy = static_cast<float>(h * 0.5 * (1 - s[1] / ty));
			return true;
		}

		cam::Pose ToPose(const PmCameraPose& p)
		{
			cam::Pose o;
			o.pos = { p.position[0], p.position[1], p.position[2] };
			o.pitch = p.pitch;
			o.yaw = p.yaw;
			o.roll = p.roll;
			return o;
		}

		PmCameraPose FromPose(const cam::Pose& p, const PmCameraPose& like)
		{
			PmCameraPose o = like;
			o.position[0] = static_cast<float>(p.pos.x);
			o.position[1] = static_cast<float>(p.pos.y);
			o.position[2] = static_cast<float>(p.pos.z);
			o.pitch = static_cast<float>(p.pitch);
			o.yaw = static_cast<float>(p.yaw);
			o.roll = static_cast<float>(p.roll);
			return o;
		}
	}

	// Light colour: a colour temperature (Tanner Helland's blackbody fit), or a gel. Normalised to luminance 1.
	std::array<float, 3> LightColor(int index)
	{
		static constexpr double kKelvin[] = { 2700, 3200, 4300, 5600, 6500 };
		double r = 1, g = 1, b = 1;
		if (index == 5) { r = 1.0; g = 0.12; b = 0.08; }        // red gel
		else if (index == 6) { r = 0.10; g = 0.25; b = 1.0; }   // blue gel
		else {
			const double t = kKelvin[std::clamp(index, 0, 4)] / 100.0;
			r = t <= 66 ? 255 : std::clamp(329.698727446 * std::pow(t - 60, -0.1332047592), 0.0, 255.0);
			g = t <= 66 ? std::clamp(99.4708025861 * std::log(t) - 161.1195681661, 0.0, 255.0) : std::clamp(288.1221695283 * std::pow(t - 60, -0.0755148492), 0.0, 255.0);
			b = t >= 66 ? 255 : (t <= 19 ? 0 : std::clamp(138.5177312231 * std::log(t - 10) - 305.0447927307, 0.0, 255.0));
			r = std::pow(r / 255, 2.2);
			g = std::pow(g / 255, 2.2);
			b = std::pow(b / 255, 2.2);
		}
		const double l = 0.2126 * r + 0.7152 * g + 0.0722 * b;
		return { static_cast<float>(r / l), static_cast<float>(g / l), static_cast<float>(b / l) };
	}

	double NowSeconds() { return timehook::RealSeconds(); }  // the real clock, even while universal time scales the game's

	Photomode& Photomode::Get()
	{
		static Photomode instance;
		return instance;
	}

	void Photomode::Start(HMODULE a_self)
	{
		_self = a_self;
		wchar_t buf[MAX_PATH]{};
		GetModuleFileNameW(a_self, buf, MAX_PATH);
		_dllDir = std::filesystem::path(buf).parent_path();
		if (_dllDir.filename() == L"x86") _dllDir = _dllDir.parent_path();  // the 32-bit build shares dist's settings, logs and captures
		GetModuleFileNameW(nullptr, buf, MAX_PATH);
		_exeStem = std::filesystem::path(buf).stem().wstring();
		// Longshot 4.0 renamed its game exe to longshot-game.exe: keep the name "longshot" for the settings keys, the log,
		// Save States and replays, so 3.2's files go on working.
		if (_wcsicmp(_exeStem.c_str(), L"longshot-game") == 0) _exeStem = L"longshot";

		log::Init(_dllDir / (L"pm_core." + _exeStem + L".log"));
		crash::Install(a_self, _dllDir.wstring());
		log::Info("Photomode {} injected into {}", "0.2.0", Narrow(_exeStem));
		rec::LabMuteFromEnv();
		rec::InstallAudioTap();
		loader::CleanUp();
		{  // loaded by the Always Ready loader with the game: hooks only, until photomode.exe attaches
			wchar_t v[4]{};
			_dormant = GetEnvironmentVariableW(L"PM_DORMANT", v, 4) > 0 && v[0] == L'1';
			_attachEvent = CreateEventW(nullptr, TRUE, FALSE, std::format(L"Local\\pm_attach_{}", GetCurrentProcessId()).c_str());
			if (_dormant) log::Info("dormant: loaded with the game (Always Ready); waiting for photomode.exe to attach");
			// Replay (Motion tab): a recorded take only plays back right when the game runs its own whole 60-a-second steps.
			// That is the game's HOS_REALTIME_STEP=0 start switch; set while the game runs it gives slow motion (lab,
			// 2026-12-03), so it can be set here, before the game's renderer reads its options. Only with PM_REPLAY_STEP=1 in the
			// environment: the slow motion turned out to be the lab drawing 20 frames a second (locked screen), so the
			// switch is flipped per take instead (ReplayStep).
			if (_dormant && _wcsicmp(_exeStem.c_str(), L"longshot") == 0) {
				wchar_t have[8]{}, off[4]{};
				const bool userSet = GetEnvironmentVariableW(L"HOS_REALTIME_STEP", have, 8) > 0 || GetLastError() != ERROR_ENVVAR_NOT_FOUND;
				const bool disabled = !(GetEnvironmentVariableW(L"PM_REPLAY_STEP", off, 4) > 0 && off[0] == L'1');  // (opt-in: the switch is flipped while a take runs instead)
				if (!userSet && !disabled) {
					SetEnvironmentVariableW(L"HOS_REALTIME_STEP", L"0");
					int crts = 0;
					for (const wchar_t* crt : { L"ucrtbase.dll", L"msvcrt.dll" })  // (each C runtime keeps its own copy of the environment)
						if (const HMODULE m = GetModuleHandleW(crt))
							if (auto* put = reinterpret_cast<int (*)(const char*, const char*)>(GetProcAddress(m, "_putenv_s")))
								crts += put("HOS_REALTIME_STEP", "0") == 0;
					log::Info("replay: the game's whole-step mode asked for at start (HOS_REALTIME_STEP=0, {} C runtimes told)", crts);
				} else {
					log::Info("replay: the game's step mode left alone ({})", disabled ? "switched per take instead; PM_REPLAY_STEP=1 sets it at start" : "HOS_REALTIME_STEP is already set");
				}
			}
		}

		_cfg.Load(_dllDir, _exeStem);
		_doublePending = _dllDir / L"states" / (_exeStem + L".exposure");
		if (std::ifstream first{ _doublePending, std::ios::binary }; first) {
			_doubleExposure = _doubleFirst.LoadExposure(first);
			if (!_doubleExposure) log::Info("double exposure: could not read the saved first exposure");
		}
		for (const auto& e : _cfg.errors) log::Info("config: {}", e);
		log::Info("settings file: {}", Narrow(_cfg.SavePath().wstring()));
		_imguiIniPath = Narrow((_dllDir / L"photomode_imgui.ini").wstring());

		_adapter.Find();
		const bool zeldaAdapter = hookshot::Detect() != nullptr;
		BuildTabs();
		LoadCellValues();
		LoadSetups();  // saved light setups (dist/setups)
		// Known engines' depth (the settings file is shared by every game): the camera's near plane decides how the
		// depth buffer turns into metres, so a wrong one makes depth of field blur at the wrong distances.
		{
			std::wstring e = _exeStem;
			for (auto& ch : e) ch = static_cast<wchar_t>(::towlower(ch));
			struct Profile { const wchar_t* exe; int proj, nearIdx; const char* why; };
			static constexpr Profile kProfiles[]{
				{ L"skyrimse", 2, 8, "Creation Engine: standard depth, near plane 15 units (21 cm)" },
				{ L"skyrimvr", 2, 8, "Creation Engine: standard depth, near plane 15 units (21 cm)" },
				{ L"fallout4", 2, 8, "Creation Engine: standard depth, near plane about 20 cm" },
				{ L"pcsx2-qt", 0, 1, "PCSX2: PS2 depth is tiny (24-bit GS Z / 2^32, larger = nearer): near plane 0.3 mm puts Jak and Daxter's Daxter at ~1.5 m" },
			};
			for (const auto& p : kProfiles)
				if (e == p.exe && !_cfg.Value("camera", CellKey("near_plane"))) {  // (until the user has set this game's own)
					_depthProj = p.proj;
					_nearIndex = p.nearIdx;
					log::Info("depth profile for {}: {}", Narrow(_exeStem), p.why);
				}
		}

		if (zeldaAdapter && _depthProj == 0) {
			_depthProj = 2;
			log::Info("depth profile for Hookshot: standard depth");
		}
		if (zeldaAdapter && !_cfg.Value("camera", CellKey("far_plane"))) {  // (a fresh install: the far plane every verified run used)
			_farIndex = 4;
			log::Info("depth profile for Hookshot / Longshot: far plane 10 km");
		}
		if (!hooks::Install()) log::Info("could not hook the swap chain; photomode is inactive");

		// photomode.exe --launch holds the game's main thread until this is set, so the hooks see everything
		// the game creates (DX12 depth buffers are often created once at startup)
		HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, std::format(L"Local\\pm_core_ready_{}", GetCurrentProcessId()).c_str());
		if (ready) SetEvent(ready);  // left open for the life of the process
	}

	bool Photomode::InitOverlay(IDXGISwapChain* sc)
	{
		DXGI_SWAP_CHAIN_DESC sd{};
		if (FAILED(sc->GetDesc(&sd)) || !sd.OutputWindow) return false;

		if (!_imguiContext) {
			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			Photomode::LoadOverlayFont();
			auto& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			// ImGui only draws; photomode reads the mouse itself (games capture/recentre the cursor)
			io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
			_imguiContext = true;
		}
		if (_hwnd != sd.OutputWindow) {
			if (_hwnd) ImGui_ImplWin32_Shutdown();
			_hwnd = sd.OutputWindow;
			ImGui_ImplWin32_Init(_hwnd);
			_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc)));
		}

		ComPtr<ID3D12Device>       d12;
		std::unique_ptr<IRenderer> r = SUCCEEDED(sc->GetDevice(IID_PPV_ARGS(&d12))) ? CreateRendererDx12() : CreateRendererDx11();
		if (!r || !r->Init(sc)) {
			if (!r) return false;
			r->Shutdown();
			return false;
		}
		_renderer = std::move(r);
		_sc = sc;
		_presentKey = sc;
		log::Info("overlay ready: {} , window {}x{}", _renderer->Api(), sd.BufferDesc.Width, sd.BufferDesc.Height);
		Notify(std::format("Photomode ready ({}). {} = camera", _renderer->Api(), FormatCombo(_cfg.s.hotkeys.Get(Action::ToggleCamera))));
		if (!_adapter.Loaded()) Notify("No engine/game adapter: floating camera is off. RIG tab: try Universal Time / Universal HUD");
		return true;
	}

	// D3D9: the window comes from the device (its swap chain's device window, else the focus window)
	bool Photomode::InitOverlay9(::IDirect3DDevice9* dev)
	{
		HWND hwnd = nullptr;
		{
			IDirect3DSwapChain9* sc = nullptr;
			D3DPRESENT_PARAMETERS pp{};
			if (SUCCEEDED(dev->GetSwapChain(0, &sc)) && sc) {
				if (SUCCEEDED(sc->GetPresentParameters(&pp))) hwnd = pp.hDeviceWindow;
				sc->Release();
			}
			D3DDEVICE_CREATION_PARAMETERS cp{};
			if (!hwnd && SUCCEEDED(dev->GetCreationParameters(&cp))) hwnd = cp.hFocusWindow;
		}
		if (!hwnd) return false;
		if (!_imguiContext) {
			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			Photomode::LoadOverlayFont();
			auto& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
			_imguiContext = true;
		}
		if (_hwnd != hwnd) {
			if (_hwnd) ImGui_ImplWin32_Shutdown();
			_hwnd = hwnd;
			ImGui_ImplWin32_Init(_hwnd);
			_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc)));
		}
		std::unique_ptr<IRenderer> r = CreateRendererDx9(dev);
		if (!r->Init(nullptr)) {
			r->Shutdown();
			return false;
		}
		_renderer = std::move(r);
		_sc = nullptr;
		_presentKey = dev;
		log::Info("overlay ready: {} , window {}x{}", _renderer->Api(), _bbWidth, _bbHeight);
		Notify(std::format("Photomode ready ({}). {} = camera", _renderer->Api(), FormatCombo(_cfg.s.hotkeys.Get(Action::ToggleCamera))));
		if (!_adapter.Loaded()) Notify("No engine/game adapter: floating camera is off. RIG tab: try Universal Time / Universal HUD");
		return true;
	}

	// OpenGL: the window is the device context's; the game's context is current inside wglSwapBuffers
	bool Photomode::InitOverlayGL(HDC dc)
	{
		HWND hwnd = dc ? WindowFromDC(dc) : nullptr;
		if (!hwnd || !wglGetCurrentContext()) return false;
		if (!_imguiContext) {
			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			Photomode::LoadOverlayFont();
			auto& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
			_imguiContext = true;
		}
		if (_hwnd != hwnd) {
			if (_hwnd) ImGui_ImplWin32_Shutdown();
			_hwnd = hwnd;
			ImGui_ImplWin32_Init(_hwnd);
			_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc)));
		}
		std::unique_ptr<IRenderer> r = CreateRendererGL(dc);
		if (!r->Init(nullptr)) {
			r->Shutdown();
			return false;
		}
		_renderer = std::move(r);
		_sc = nullptr;
		_presentKey = wglGetCurrentContext();
		log::Info("overlay ready: {}", _renderer->Api());
		Notify(std::format("Photomode ready ({}). {} = camera", _renderer->Api(), FormatCombo(_cfg.s.hotkeys.Get(Action::ToggleCamera))));
		return true;
	}

	void Photomode::SendHideWorld() const
	{
		hookshot::SetHideWorld((_hideMonsters ? 1 : 0) | (_hideNpcs ? 2 : 0) | (_hideAnimals ? 4 : 0));
	}

	void Photomode::OnReset9(bool before)
	{
		if (!_renderer || _sc) return;
		if (before) _renderer->BeforeResize();
		else Dx9AfterReset(_renderer.get());
	}

	// Vulkan: the window is the surface's (else the foreground one); RendererVk takes the device from the present
	bool Photomode::InitOverlayVk()
	{
		if (!_vkHwnd) return false;
		if (!_imguiContext) {
			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			Photomode::LoadOverlayFont();
			auto& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_NoMouse | ImGuiConfigFlags_NoMouseCursorChange;
			_imguiContext = true;
		}
		if (_hwnd != _vkHwnd) {
			if (_hwnd) ImGui_ImplWin32_Shutdown();
			_hwnd = _vkHwnd;
			ImGui_ImplWin32_Init(_hwnd);
			_origWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HookedWndProc)));
		}
		std::unique_ptr<IRenderer> r = CreateRendererVk();
		if (!r->Init(nullptr)) {
			r->Shutdown();
			return false;
		}
		_renderer = std::move(r);
		_sc = nullptr;
		_presentKey = _vkKey;
		static bool told = false;  // swapchains are rebuilt on every resize: say it once
		if (!told) {
			told = true;
			log::Info("overlay ready: {} , window {}x{}", _renderer->Api(), _vkW, _vkH);
			Notify(std::format("Photomode ready ({}). {} = camera", _renderer->Api(), FormatCombo(_cfg.s.hotkeys.Get(Action::ToggleCamera))));
		}
		return true;
	}

	void Photomode::OnPresentVk(void* swapchain, HWND hwnd, std::uint32_t w, std::uint32_t h)
	{
		_vkFrame = true;
		_vkSeen = true;
		_vkKey = swapchain;
		_vkHwnd = hwnd;
		_vkW = w;
		_vkH = h;
		const double t0 = NowSeconds();
		if ((_spinDeg != 0.0F || _spinPitch != 0.0F) && _cameraOn) {  // test: `spin <yaw deg> [pitch deg]` turns the camera every present (the cost of a moving view)
			PmCameraPose p{};
			if (_adapter.GetCamera(p)) { p.yaw += _spinDeg; p.pitch += _spinPitch; _adapter.SetCamera(p); }
		}
		Frame(nullptr, nullptr, nullptr);
		_vkFrame = false;
		if (_frameTiming > 0) {  // test: `frametimes <n>` logs present intervals and photomode's own time per present
			const double t1 = NowSeconds();
			static double last = 0;
			static std::vector<std::pair<double, double>> samples;  // (interval, own time) in ms
			static std::vector<double> clockSteps;                  // the game's frame clock advance per present (frames)
			static double lastClock = -1;
			double clock = -1;
			if (!hookshot::FrameClock(clock)) clock = -1;
			if (last > 0) {
				samples.emplace_back((t0 - last) * 1000.0, (t1 - t0) * 1000.0);
				if (clock >= 0 && lastClock >= 0) clockSteps.push_back(clock - lastClock);
			}
			last = t0, lastClock = clock;
			if (static_cast<int>(samples.size()) >= _frameTiming) {
				auto iv = samples;
				std::ranges::sort(iv, {}, &std::pair<double, double>::first);
				const double med = iv[iv.size() / 2].first;
				double sumI = 0, sumO = 0, maxO = 0;
				int spikes = 0;
				std::string spikeAt;
				for (std::size_t i = 0; i < samples.size(); ++i) {
					sumI += samples[i].first, sumO += samples[i].second, maxO = std::max(maxO, samples[i].second);
					if (samples[i].first > med * 1.5) {
						++spikes;
						if (spikeAt.size() < 200) spikeAt += std::format(" #{}:{:.1f}/{:.1f}", i, samples[i].first, samples[i].second);
					}
				}
				const double n = static_cast<double>(samples.size());
				log::Info("frametimes ({} presents, camera {}): interval avg {:.2f} median {:.2f} p95 {:.2f} max {:.2f} ms; photomode avg {:.2f} max {:.2f} ms; {} over 1.5x median:{}",
					samples.size(), _cameraOn ? "on" : "off", sumI / n, med, iv[static_cast<std::size_t>(n * 0.95)].first, iv.back().first, sumO / n, maxO, spikes, spikeAt);
				if (!clockSteps.empty()) {  // how the game's world moves from one shown frame to the next
					std::map<int, int> hist;  // clock step in 1/100 frame
					for (double s : clockSteps) ++hist[static_cast<int>(std::lround(s * 100))];
					std::string h, seq;
					for (auto& [k, cnt] : hist) if (h.size() < 300) h += std::format(" {:.2f}x{}", k / 100.0, cnt);
					for (std::size_t i = 0; i < clockSteps.size() && i < 60; ++i) seq += std::format(" {:.2f}", clockSteps[i]);
					log::Info("frametimes: game clock step per present (frames):{} | first 60:{}", h, seq);
				}
				clockSteps.clear(), lastClock = -1;
				samples.clear();
				last = 0;
				_frameTiming = 0;
			}
		}
	}

	void Photomode::OnVkSwapchainGone(void* swapchain)
	{
		if (!_renderer || _presentKey != swapchain) return;
		_renderer->Shutdown();  // its views and framebuffers on the swapchain's images go before the swapchain does
		_renderer.reset();
		_overlayReady = false;
		_initAttempts = 0;
	}

	// A game that presents through Vulkan keeps photomode on Vulkan: Longshot's frame generation (Streamline) also has a DXGI swap
	// chain, and when frame generation switched off for a photo its present could come before the new Vulkan swapchain's, so
	// photomode built a DirectX 12 overlay on it and the game hung (lab runs lt1 / lt2, 2026-12-07)
	void Photomode::OnPresent(IDXGISwapChain* sc)
	{
		if (_vkSeen) return;
		Frame(sc, nullptr, nullptr);
	}
	void Photomode::OnPresentGL(HDC dc) { Frame(nullptr, nullptr, dc); }
	void Photomode::OnPresent9(::IDirect3DDevice9* dev) { Frame(nullptr, dev, nullptr); }

	// One presented frame, from a DXGI swap chain (D3D11 / D3D12) or a D3D9 device.
	void Photomode::Frame(IDXGISwapChain* sc, ::IDirect3DDevice9* dev9, HDC dcGL)
	{
		if (_dormant) {  // nothing drawn, no keys, until photomode.exe attaches
			if (!_attachEvent || WaitForSingleObject(_attachEvent, 0) != WAIT_OBJECT_0) return;
			_dormant = false;
			log::Info("attached: photomode wakes up");
		}
		crash::FrameTick();
		_now = NowSeconds();
		// First attach to a game: install the Always Ready loader by itself (unless switched off for this game), so from
		// the next start everything works straight after attaching. A few seconds in, when the game has loaded its DLLs.
		if (!_autoLoaderDone && _frameNo > 240) {
			_autoLoaderDone = true;
			if (loader::NeedsInstall() && _cfg.Value("universal", "always_ready." + ExeKey()).value_or("On") != "Off") {
				std::string why;
				if (loader::Install(why)) Notify("Photomode set itself up for this game: from the next start the free camera is ready when you attach (Rig > Always Ready to undo)");
				else log::Info("always ready: not installed by itself: {}", why);
			}
		}
		if (++_frameNo == 1) {
			// read here, not at injection: with --launch we load before the game has set up its environment
			wchar_t buf[64]{};
			_selftest = GetEnvironmentVariableW(L"PM_SELFTEST", buf, 64) > 0;
			if (_selftest && swscanf_s(buf, L"dof:%d:%d", &_selftestAperture, &_selftestFocus) == 2) _selftestDof = true;
			_selftestBlur = _selftest && std::wstring(buf) == L"blur";
			_selftestStudio = _selftest && std::wstring(buf) == L"studio";
			_selftestHotsample = _selftest && std::wstring(buf) == L"hotsample";
			if (_selftest) log::Info("selftest mode{}", _selftestDof ? " (depth of field vs reference)" : "");
			_autotest = std::filesystem::exists(_dllDir / L"pm_autotest.txt");
			if (_autotest) {
				_autoStage = AutotestWantsAdapter(_dllDir / L"pm_autotest.txt") ? 100 : 0;
				log::Info("autotest: pm_autotest.txt found, will run a hands-free {}test once the game has settled", _autoStage ? "adapter " : "");
			}
		}
		if (_lastPresent > 0 && !_seq.Active()) {
			const double dt = std::clamp(_now - _lastPresent, 0.001, 0.25);
			_frameDt = _frameDt * 0.95 + dt * 0.05;
			const double instFps = 1.0 / dt;
			_fpsSmooth = _fpsSmooth > 0.0 ? _fpsSmooth * 0.88 + instFps * 0.12 : instFps;
		}
		_lastPresent = _now;

		void* const key = sc ? static_cast<void*>(sc) : dev9 ? static_cast<void*>(dev9) : _vkFrame ? _vkKey : static_cast<void*>(wglGetCurrentContext());
		if (_renderer && key != _presentKey) {
			log::Info("new swap chain, reinitialising overlay");
			_renderer->Shutdown();
			_renderer.reset();
			_overlayReady = false;
			_initAttempts = 0;
		}
		if (!_renderer && _initAttempts < 600) {
			++_initAttempts;  // DX12 needs to have seen the game's queue first; give it ~10 s of frames
			_overlayReady = sc ? InitOverlay(sc) : dev9 ? InitOverlay9(dev9) : _vkFrame ? InitOverlayVk() : InitOverlayGL(dcGL);
			if (!_overlayReady && _initAttempts == 600) log::Info("overlay init gave up; hotkeys still work");
		}

		DXGI_SWAP_CHAIN_DESC sd{};
		if (_vkFrame) {  // Vulkan: the swapchain's extent
			_bbWidth = _vkW;
			_bbHeight = _vkH;
		} else if (dcGL) {  // OpenGL: the window's client area is the default framebuffer
			RECT rc{};
			if (GetClientRect(WindowFromDC(dcGL), &rc)) {
				_bbWidth = static_cast<std::uint32_t>(rc.right);
				_bbHeight = static_cast<std::uint32_t>(rc.bottom);
			}
		} else if (dev9) {  // D3D9: the back buffer's size
			IDirect3DSurface9* bb = nullptr;
			if (SUCCEEDED(dev9->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
				D3DSURFACE_DESC d{};
				bb->GetDesc(&d);
				_bbWidth = d.Width;
				_bbHeight = d.Height;
				bb->Release();
			}
		} else
		if (SUCCEEDED(sc->GetDesc(&sd))) {
			_bbWidth = sd.BufferDesc.Width;
			_bbHeight = sd.BufferDesc.Height;
		}
		if (_hwnd) {
			RECT rc{};
			GetClientRect(_hwnd, &rc);
			std::scoped_lock l(_mouseLock);
			_clientW = static_cast<float>(std::max<std::uint32_t>(1, _bbWidth));   // display = render size
			_clientH = static_cast<float>(std::max<std::uint32_t>(1, _bbHeight));
			_mouseScaleX = _clientW / static_cast<float>(std::max<LONG>(1, rc.right));
			_mouseScaleY = _clientH / static_cast<float>(std::max<LONG>(1, rc.bottom));
		}

		depth::SetEnabled(_depthEnabled);
		depth::OnPresent(_bbWidth, _bbHeight);
		// engine adapters such as the Unreal one are UE4SS mods that load after we were injected: look again
		if (!_adapter.Loaded() && _now >= _nextAdapterScan) {
			_nextAdapterScan = _now + 2.0;
			if (_adapter.Find(true)) Notify("Connected to the " + _adapter.Name() + " adapter");
		}
		if (!_kaSynthetic) {
			_adapter.OnPresent();
			_lastRealPresent = _now;
			if (sc) _kaSc = sc;
		}
		if (emu::Active()) {
			static bool filterSet = false;
			if (!filterSet) {
				filterSet = true;
				emu::FilterKeys([](unsigned vk) { return Get().IsOurKey(vk); });
			}
			if (_renderer) emu::SetCanHold(sc && _renderer->CanHold());
			// a paused emulator stops presenting: photomode presents its held frame so the camera keeps working
			if (sc && _renderer && _renderer->CanHold() && !_kaStarted) {
				_kaStarted = true;
				std::thread([this] { KeepAlive(); }).detach();  // lives as long as the process
			}
		}
		ApplyFov();  // any change of focal length or sensor (UI, hotkeys, auto modes, tests) reaches the game
		// engine autofocus: the adapter traces on its own thread, so keep asking while AF is on (it answers a frame later)
		if (_cameraOn && _afMode && (_adapter.Has(PM_CAP_TRACE) || (_afNotifyPending && _now >= _afProbeAfter))) {
			const float d = TraceAtFocus();
			if (_afNotifyPending && d > 0) {
				_afNotifyPending = false;
				PmCameraPose p{};
				const float  upm = _adapter.GetCamera(p) && p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0F;
				Notify(std::format("Focus {}", cam::FocusLabel(d / upm)));
				LockFocus(d, p);
			}
			if (_afNotifyPending && _afProbeUntil > 0 && _now >= _afProbeUntil) {
				_afNotifyPending = false;
				Notify("No depth at the focus point. Try again or use manual focus.", true);
			}
		}
		if (_posePickAt > 0 && _now >= _posePickAt) {  // a character clicked on the Pose page
			_posePickAt = -1;
			TraceAtFocus();
			RequestPoses();
		}
		if (_posesPending && _adapter.GetPoseCount() >= 0) {  // the pose list arrived from the game thread
			_posesPending = false;
			_poseNames.clear();
			for (int i = 0, n = _adapter.GetPoseCount(); i < n; ++i) _poseNames.push_back(_adapter.GetPoseName(i));
			_poseTargetName = _adapter.GetPoseTarget();
			log::Info("poses: {} for {} (listed in poses.txt)", _poseNames.size(), _poseTargetName.empty() ? "no character" : _poseTargetName);
			{
				std::ofstream out(_dllDir / L"poses.txt");
				for (std::size_t i = 0; i < _poseNames.size(); ++i) out << i << ' ' << _poseNames[i] << '\n';
			}
			Notify(_poseTargetName.empty() ? std::string("No character found to pose") : std::format("{} poses for {}", _poseNames.size(), _poseTargetName));
			MarkDirty();
		}
		if (const int mc = _adapter.GetMorphCount(); mc >= 0 && mc != static_cast<int>(_morphNames.size())) {  // the face shapes arrived
			_morphNames.clear();
			for (int i = 0; i < mc; ++i) _morphNames.push_back(_adapter.GetMorphName(i));
			_morphSel = std::clamp(_morphSel, 0, std::max(0, mc - 1));
			std::ofstream out(_dllDir / L"morphs.txt");
			for (std::size_t i = 0; i < _morphNames.size(); ++i) out << i << ' ' << _morphNames[i] << '\n';
			log::Info("face: {} shapes (listed in morphs.txt)", _morphNames.size());
			MarkDirty();
		}
		if (_bonesPending && _adapter.GetBoneCount() >= 0) {  // bone editing started: the skeleton's bones
			_bonesPending = false;
			_boneNames.clear();
			_boneKeys.clear();
			for (int i = 0, n = _adapter.GetBoneCount(); i < n; ++i) _boneNames.push_back(_adapter.GetBoneName(i));
			// offer the body's main joints; twist/IK/helper/face/finger bones only by command
			static constexpr const char* kWant[] = { "pelvis", "hips", "spine", "chest", "neck", "head", "clavicle", "shoulder", "upperarm",
				"lowerarm", "forearm", "arm", "hand", "thigh", "upleg", "calf", "shin", "leg", "foot" };
			static constexpr const char* kSkip[] = { "twist", "ik", "roll", "helper", "corr", "end", "jaw", "eye", "brow", "lip", "cheek",
				"nose", "tongue", "teeth", "ear", "lid", "finger", "thumb", "index", "middle", "ring", "pinky", "ball", "toe", "cloth", "attach",
				"socket", "weapon", "prop", "_bn_", "dyn", "_be", "armature" };
			for (std::size_t i = 0; i < _boneNames.size(); ++i) {
				std::string l = _boneNames[i];
				for (auto& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
				bool want = false, skip = false;
				for (const char* w : kWant) want |= l.find(w) != std::string::npos;
				for (const char* s : kSkip) skip |= l.find(s) != std::string::npos;
				if (want && !skip) _boneKeys.push_back(static_cast<int>(i));
			}
			if (_boneKeys.empty())
				for (std::size_t i = 0; i < _boneNames.size(); ++i) _boneKeys.push_back(static_cast<int>(i));  // unknown naming: all
			_jointDetailOf.assign(_boneKeys.size(), -1);
			// detail joints, shown around their hand / the head: finger bones, jaw, eyes
			static constexpr const char* kFinger[] = { "thumb", "index", "middle", "ring", "pinky", "finger" };
			static constexpr const char* kNotDetail[] = { "meta", "_be", "end", "twist", "ik", "corr", "helper", "lid", "brow", "lash", "socket" };
			for (std::size_t i = 0; i < _boneNames.size(); ++i) {
				std::string l = _boneNames[i];
				for (auto& ch : l) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
				bool detail = l.find("jaw") != std::string::npos || l.rfind("eye", 0) == 0;
				for (const char* f : kFinger) detail |= l.find(f) != std::string::npos;
				for (const char* s : kNotDetail) detail &= l.find(s) == std::string::npos;
				if (detail && std::find(_boneKeys.begin(), _boneKeys.end(), static_cast<int>(i)) == _boneKeys.end()) {
					_boneKeys.push_back(static_cast<int>(i));
					_jointDetailOf.push_back(-2);  // owner found when Pose Mode tracks the joints
				}
			}
			_boneSel = std::clamp(_boneSel, 0, static_cast<int>(_boneKeys.size()) - 1);
			_bonesTracked = false;  // Pose Mode re-tracks the new list
			{
				std::ofstream out(_dllDir / L"bones.txt");
				for (std::size_t i = 0; i < _boneNames.size(); ++i) out << i << ' ' << _boneNames[i] << '\n';
			}
			std::string keys;
			for (int k : _boneKeys) keys += _boneNames[static_cast<std::size_t>(k)] + ' ';
			log::Info("bones: {} ({} offered: {})", _boneNames.size(), _boneKeys.size(), keys);
			Notify(std::format("Bone editing: {} joints", _boneKeys.size()));
			MarkDirty();
		}
		HandleKeys(_now);
		// The mouse belongs to photomode while its panel / pickers / flying cameras use it; clicks and the wheel whenever
		// the camera is up (left click shoots a photo, not the game's gun).
		// (Game's camera control: the game keeps its mouse and keys unless photomode's own menu / pickers are open)
		const bool ownsInput = CamOurs() || _panelOpen || _helpOpen || _focusPicking || _poseMode || _openCell >= 0;
		inputblock::Set(_cameraOn && (_panelOpen || _helpOpen || _focusPicking || _poseMode || ucam::Floating() || hookshot::Floating()), _cameraOn && ownsInput);
		{
			// ... and so does the keyboard: nothing pressed in the camera reaches the game (a free camera the game or a
			// managed adapter flies itself still gets the fly keys)
			static bool installed = false;
			if (!installed && !emu::Active()) {
				installed = true;
				inputblock::Install([](unsigned vk) { return Get().IsOurKey(vk); });
				inputblock::SetMouseSink([](int what, float wheel) { Get().OnDinputMouse(what, wheel); });
			}
			if (_adapter.Loaded() && !_adapterAllowed) {
				_adapterAllowed = true;
				if (_adapter.Module()) inputblock::AllowModule(_adapter.Module());
			}
			const bool nativeFly = _adapter.IsFreeCamera() && (ucam::Floating() || hookshot::Floating() || _adapter.Name().starts_with("Unreal"));
			inputblock::SetKeys(!_cameraOn || emu::Active() ? 0 : (!CamOurs() && !(_panelOpen || _helpOpen || _focusPicking || _poseMode || _openCell >= 0)) ? 0 : (_panelOpen || _helpOpen || _focusPicking || _poseMode || _openCell >= 0 || nativeFly) ? 2 : 1);
		}
		// The universal camera re-draws what the game drew, and the game only draws what its own camera sees: turned far
		// from that, distant objects the game culled are missing. Say so once when it happens.
		if (_cameraOn && ucam::Floating() && !_adapter.Native(PM_CAP_FREECAM)) {
			PmCameraPose p{};
			ucam::GetPose(p);
			const double off = std::max(std::abs(std::remainder(static_cast<double>(p.yaw), 360.0)), std::abs(static_cast<double>(p.pitch)));
			if (off > 22.0 && !_cullWarned) {
				_cullWarned = true;
				Notify("Turned away from the game's own view: distant things it didn't draw are missing. Aim the game camera that way first, then F10.");
			} else if (off < 10.0) {
				_cullWarned = false;
			}
		}
		UpdateCameraPath();
		if (!_camPathPlaying) {
			UpdateCameraRange();
			ApplyRecipeImport();
			UpdateCameraCollision();
			UpdateLiveDof();
		} else {
			ApplyRecipeImport();
		}
		UpdateView();
		RunSelfTest();
		RunAutoTest();
		RunCommands();
		UpdatePoseBankBuild();
		UpdateShoot();
		UpdateTiledShot();
		StudioSync();
		UpdateHotsampleRamp();
		_prevPresent = _now;

		ShutterSequencer::FrameCommand cmd;
		if (_seq.Active() && _job.live && _seq.Captured() >= 1) {  // a long exposure: the shutter closes on the clock
			if (_job.liveStart <= 0) _job.liveStart = _now, _seq.Retune(1 << 30, 0);  // (every frame from here on)
			else if (_now - _job.liveStart >= _job.liveSeconds) _seq.Retune(_seq.Captured() + 1, 0);
		}
		if (_seq.Active()) cmd = _seq.OnFrame(TimeStepping());

		CaptureFn photoFn = [this](const std::uint8_t* data, std::uint32_t pitch, std::uint32_t w, std::uint32_t h, PixelFormat fmt) {
			Upright(data, pitch, w, h);  // a vertical frame rendered sideways: turned upright first
			const auto crop = cam::CropRect(static_cast<int>(w), static_cast<int>(h), _cs.aspect);
			if (_seq.Captured() == 1) {
				_job.crop = crop;
				_acc.Reset(static_cast<std::uint32_t>(crop.w), static_cast<std::uint32_t>(crop.h));
			}
			if (crop.w != _job.crop.w || crop.h != _job.crop.h) {
				_job.failed = true;  // resolution changed mid-exposure
				return;
			}
			float weight = 1.0F;
			if (_job.jitter && _jitterTent) {
				double jx, jy;
				HaltonJitter(_seq.Captured() - 1, jx, jy);
				weight = static_cast<float>(JitterWeight(jx * 2 * _jitterRadius, jy * 2 * _jitterRadius, _jitterRadius));
			}
			if (!_acc.Add(data + static_cast<std::size_t>(crop.y) * pitch + static_cast<std::size_t>(crop.x) * 4, pitch, fmt, weight)) _job.failed = true;
		};
		// "is the game paused?": two coarse luma grids a few frames apart (Shoot in Game's mode, before deciding to freeze)
		CaptureFn probeFn = [this](const std::uint8_t* data, std::uint32_t pitch, std::uint32_t w, std::uint32_t h, PixelFormat fmt) {
			unsigned char* grid = _probe.have == 0 ? _probe.a : _probe.b;
			for (int gy = 0; gy < kProbeH; ++gy)
				for (int gx = 0; gx < kProbeW; ++gx) {
					const std::uint32_t x0 = gx * w / kProbeW, x1 = std::max(x0 + 1, (gx + 1) * w / kProbeW), y0 = gy * h / kProbeH, y1 = std::max(y0 + 1, (gy + 1) * h / kProbeH);
					double sum = 0;
					int    cnt = 0;
					for (std::uint32_t y = y0; y < y1; y += 3)
						for (std::uint32_t x = x0; x < x1; x += 3, ++cnt) {
							const std::uint8_t* p = data + static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * 4;
							double r, g, b;
							if (fmt == PixelFormat::RGB10A2) {
								const std::uint32_t v = p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
								r = ((v & 0x3FF) >> 2), g = (((v >> 10) & 0x3FF) >> 2), b = (((v >> 20) & 0x3FF) >> 2);
							} else if (fmt == PixelFormat::BGRA8) {
								r = p[2], g = p[1], b = p[0];
							} else {
								r = p[0], g = p[1], b = p[2];
							}
							sum += 0.2126 * r + 0.7152 * g + 0.0722 * b;
						}
					grid[gy * kProbeW + gx] = static_cast<unsigned char>(cnt ? sum / cnt : 0);
				}
			if (++_probe.have >= 2) {
				_probe.share = ChangedShare(_probe.a, _probe.b, kProbeW * kProbeH, kProbeLevel);
				_probe.share4 = ChangedShare(_probe.a, _probe.b, kProbeW * kProbeH, 4);
				_probe.done = true;
			}
			_probe.t0 = _now;
		};
		CaptureFn meterFn = [this](const std::uint8_t* data, std::uint32_t pitch, std::uint32_t w, std::uint32_t h, PixelFormat fmt) {
			Upright(data, pitch, w, h);
			const auto crop = cam::CropRect(static_cast<int>(w), static_cast<int>(h), _cs.aspect);
			const float fu = (_cs.focusU * w - crop.x) / static_cast<float>(crop.w);
			const float fv = (_cs.focusV * h - crop.y) / static_cast<float>(crop.h);
			_stats = ComputeStats(data, pitch, fmt, crop.x, crop.y, crop.w, crop.h, _cs.metering, std::clamp(fu, 0.0F, 1.0F),
				std::clamp(fv, 0.0F, 1.0F));
			if (_exposureLinked && (cam::ApertureAuto(_cs) || cam::ShutterAuto(_cs) || _cs.autoIso)) {  // (auto modes chase brightness: nothing to chase when it is off)
				if (cam::AutoExposeStep(_cs, cam::MeterStops(_stats.meanLuma))) ApplyFov();
			}
		};

		CaptureFn tileFn = [this](const std::uint8_t* data, std::uint32_t pitch, std::uint32_t w, std::uint32_t h, PixelFormat fmt) { TiledTile(data, pitch, w, h, fmt); };
		const CaptureFn* capture = nullptr;
		if (TiledWantsCapture()) {
			capture = &tileFn;  // a tiled shot: this frame is the current tile
		} else if (cmd.capture) {
			capture = &photoFn;
		} else if (_probe.active && !_probe.done && --_probe.wait <= 0 && (_probe.have == 0 || _now - _probe.t0 >= kProbeSeconds)) {
			capture = &probeFn;
		} else if (_cameraOn && !_seq.Active() && !TiledActive() && (_cs.meter || _scan.active || _cs.histogram > 0 || cam::ApertureAuto(_cs) || cam::ShutterAuto(_cs) || _cs.autoIso) &&
				   --_meterCountdown <= 0) {
			_meterCountdown = 8;  // a readback every 8 frames keeps the meter live without costing much
			capture = &meterFn;
		}

		ImDrawData* draw = nullptr;
		if (_overlayReady) {
			_renderer->NewFrame();
			ImGui_ImplWin32_NewFrame();
			ImGui::GetIO().DisplaySize = ImVec2(static_cast<float>(_bbWidth), static_cast<float>(_bbHeight));  // draw in render pixels
			ImGui::NewFrame();
			DrawUi(_now);
			ImGui::Render();
			draw = ImGui::GetDrawData();
		}

		UpdateDayHour();
		UpdateDoubleExposure();
		if (_cameraOn) {
			PmCameraPose camPose{};
			if (GetViewCamera(camPose))
				hookshot::SetSceneCameraPosition({ static_cast<float>(camPose.position[0]),
					static_cast<float>(camPose.position[1]), static_cast<float>(camPose.position[2]) });
			for (auto pending = _eyePending.begin(); pending != _eyePending.end();) {
				const auto actor = std::ranges::find(_sceneActors, pending->first, &hookshot::SceneActor::id);
				std::array<float, 2> eyes{};
				if (actor == _sceneActors.end() || GetTickCount64() > pending->second) pending = _eyePending.erase(pending);
				else if (hookshot::SceneActorEyeSuggestion(actor->id, *actor, eyes)) {
					// (no averaging of the two eyes: the adapter keeps a face's own lids while each slider shows that eye's own value)
					actor->eyeClose = { std::round(eyes[0] * 10) / 10, std::round(eyes[1] * 10) / 10 }, actor->eyeManual = true;
					_sceneAutoEdit = true;  // (not the user's edit: no undo step of its own)
					log::Info("studio: the face closes the eyes by {:.2f} / {:.2f}: the eye sliders take it over", eyes[0], eyes[1]);
					pending = _eyePending.erase(pending);
				} else ++pending;
			}
			// (lights pass: a light set to Characters Only / Scene Only needs the characters' joints every frame for its mask)
			// (sampled whenever lights are placed, so the joints are already known when a light is switched over with time frozen)
			const bool maskJoints = std::ranges::any_of(_wl, [](const WorldLight& w) { return w.on && !w.native; });
			const bool sampleJoints = (_panelOpen && !_clean && ActiveTabName() == "Studio") || maskJoints || GetTickCount64() < _frameJointsUntil;
			// an item has no transform part in the game: every move respawns it, so while it is dragged it stays where it was and
			// is moved once when the drag ends (the user 2026-11-27: "when i spawn items and move them they disappear as they move")
			{
				// what these two change is not the user's edit (saved joints placed by name, a moved monster's new id): flagged
				// so it makes no undo step of its own. Cheap fingerprint: the ids and the number of joints still waiting.
				const auto print = [this] {
					std::uint64_t v = _sceneActors.size();
					for (const auto& a : _sceneActors) v = v * 1099511628211ULL + a.id + 31ULL * a.pendingJoints.size();
					return v;
				};
				const std::uint64_t before = print();
				ResolvePendingJoints();
				AutoResetMovedMonsters();
				if (print() != before) _sceneAutoEdit = true;
			}
			RecordSceneUndoIfChanged();
			RecordLightUndoIfChanged();
			// Move items live while dragging (HoldItemRoots / transform updates them smoothly in-place without respawning)
			if (_replayStandIns.empty()) hookshot::SetSceneActors(_sceneActors, sampleJoints);
			else {  // (the replay's stand-ins are spawned like Studio characters, but are not in the Studio list or Save States)
				std::vector<hookshot::SceneActor> all(_sceneActors.begin(), _sceneActors.end());
				for (const auto& a : _replayStandIns)
					if (all.size() < hookshot::kMaxSceneActors) all.push_back(a);
				hookshot::SetSceneActors(all, sampleJoints);
			}
		}
		UpdateWorldLights();  // the world-placed lights into the shader's view space (this frame's camera)
		StepLightScan();  // (may move the focus point: before the film parameters and the autofocus probe use it)
		UpdateFocusLock();
		UpdateFocusTrack();
		RecordShownCamera();
		FilmParams film = MakeFilm();
		if (_renderer && _cameraOn && _depthEnabled && !(_camPathPlaying && (!_cs.dof || _camPathFocusM > 0.0F || (_focusTrackDistM > 0.0F)))) {  // universal autofocus
			float pu = film.focusU, pv = film.focusV;
			if (film.rotate == 0.0F && film.viewW > 0 && film.viewH > 0) {  // the depth covers only the emulator's picture
				pu = (pu * static_cast<float>(_bbWidth) - film.viewX) / film.viewW;
				pv = (pv * static_cast<float>(_bbHeight) - film.viewY) / film.viewH;
			}
			if (pu >= 0 && pu <= 1 && pv >= 0 && pv <= 1) _renderer->RequestDepthProbe(pu, pv);
		}
		UpdateRecording();
		UpdateReplay();
		if (_renderer) {
			CaptureRequest req;
			req.color = capture;
			req.withOverlay = capture && _shotWithOverlay;
			if (capture && !_seq.Active()) _shotWithOverlay = false;
			// (a "depth buffer" far bigger than the screen isn't the screen's depth, e.g. an emulator's upscaled VRAM)
			const auto dst = depth::GetStatus();
			const bool depthFits = dst.width <= _bbWidth * 2 + 16 && dst.height <= _bbHeight * 2 + 16;
			DepthCaptureFn statsFn = [](const std::uint8_t* data, std::uint32_t pitch, std::uint32_t w, std::uint32_t h, DXGI_FORMAT fmt) {
				// `depthstats`: the raw device depth over an 8x6 grid plus min / max, for checking a game's depth and projection
				const DXGI_FORMAT tl = depth::DepthTypeless(fmt) != DXGI_FORMAT_UNKNOWN ? depth::DepthTypeless(fmt) : (fmt == DXGI_FORMAT_R16_UNORM ? DXGI_FORMAT_R16_TYPELESS : fmt);
				const std::uint32_t bpp = tl == DXGI_FORMAT_R32G8X24_TYPELESS ? 8 : tl == DXGI_FORMAT_R16_TYPELESS ? 2 : 4;
				float lo = 1e30F, hi = -1e30F;
				for (std::uint32_t y = 0; y < h; y += 2)
					for (std::uint32_t x = 0; x < w; x += 2) {
						const float d = DecodeDepthTexel(data + static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * bpp, tl);
						lo = std::min(lo, d), hi = std::max(hi, d);
					}
				log::Info("depthstats: {}x{} format {} min {:.9g} max {:.9g}", w, h, static_cast<int>(fmt), lo, hi);
				for (int gy = 0; gy < 6; ++gy) {
					std::string row;
					for (int gx = 0; gx < 8; ++gx) {
						const auto x = static_cast<std::uint32_t>((gx + 0.5) * w / 8), y = static_cast<std::uint32_t>((gy + 0.5) * h / 6);
						row += std::format(" {:.6g}", DecodeDepthTexel(data + static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x) * bpp, tl));
					}
					log::Info("depthstats:{}", row);
				}
			};
			if (_depthStatsWanted && depthFits) {
				req.depth = &statsFn;
				_depthStatsWanted = false;
			}
			if (film.gradeOn > 0.5F || film.lightsOn > 1.5F || film.backdropOn > 0.5F) {  // the film recipe's lookup table (+ screen-light rig & 3D wall in its extra rows)
				const int key = _recipe * 1000 + _recipeStrength;
				const int rot = _view.rot ? kRotMap : 0;
				const bool spatialMask = film::SpatialMask(_gradeAdjustments.mask) || !_editorMasks.empty();
				const auto maskProjection = spatialMask ? MaskProjection() : std::array<float, 9>{};
				std::array<float, 16> wallPack{};
				if (film.backdropOn > 0.5F) {
					if (!_backdropWallInit) PlaceBackdropBehindSubject();
					PmCameraPose cam{};
					if (GetViewCamera(cam)) {
						const double upm = cam.unitsPerMeter > 0 ? cam.unitsPerMeter : 100.0;
						const cam::Pose pose{ { cam.position[0], cam.position[1], cam.position[2] }, cam.pitch, cam.yaw, cam.roll };
						const auto fwd = cam::Forward(pose), right = cam::Right(pose), up = cam::Up(pose);
						const auto toViewDir = [&](double wx, double wy, double wz) -> std::array<float, 3> {
							return {
								static_cast<float>(wx * right.x + wy * right.y + wz * right.z),
								static_cast<float>(wx * up.x + wy * up.y + wz * up.z),
								static_cast<float>(wx * fwd.x + wy * fwd.y + wz * fwd.z)
							};
						};
						const double rx = (_backdropPos[0] - cam.position[0]) / upm;
						const double ry = (_backdropPos[1] - cam.position[1]) / upm;
						const double rz = (_backdropPos[2] - cam.position[2]) / upm;
						const auto vc = toViewDir(rx, ry, rz);
						const double yRad = _backdropYaw * (3.14159265358979 / 180.0);
						const double cy = std::cos(yRad), sy = std::sin(yRad);
						// the wall faces along its yaw (cam::Forward's convention: yaw 0 = +x, 90 = +y); seen from a camera
						// looking at it, its right runs along the camera's right (was swapped: edge-on at yaw 0/90/180/270)
						const auto vr = toViewDir(sy, -cy, 0.0);
						const auto vu = toViewDir(0.0, 0.0, 1.0);
						const auto vn = toViewDir(cy, sy, 0.0);
						wallPack[0] = 1.0F;
						wallPack[1] = vc[0]; wallPack[2] = vc[1]; wallPack[3] = vc[2];
						wallPack[4] = vr[0]; wallPack[5] = vr[1]; wallPack[6] = vr[2];
						wallPack[7] = vu[0]; wallPack[8] = vu[1]; wallPack[9] = vu[2];
						wallPack[10] = vn[0]; wallPack[11] = vn[1]; wallPack[12] = vn[2];
						wallPack[13] = _backdropWidth >= kBackdropEndlessW - 0.01F ? 1e5F : std::max(0.25F, _backdropWidth * 0.5F);
						wallPack[14] = _backdropHeight >= kBackdropEndlessH - 0.01F ? 1e5F : std::max(0.25F, _backdropHeight * 0.5F);
						wallPack[15] = film.backdropSoft;
					}
				}
				std::array<float, 65> maskPack{};
				const std::size_t maskCount = std::min(_editorMasks.size(), kMaxEditorMasks);
				maskPack[0] = static_cast<float>(maskCount);
				for (std::size_t m = 0; m < maskCount; ++m) {
					const auto& mk = _editorMasks[m];
					const std::size_t base = 1 + m * 16;
					maskPack[base + 0] = static_cast<float>(mk.type);
					maskPack[base + 1] = mk.invert ? 1.0F : 0.0F;
					maskPack[base + 2] = mk.startX;
					maskPack[base + 3] = mk.startY;
					maskPack[base + 4] = mk.endX;
					maskPack[base + 5] = mk.endY;
					maskPack[base + 6] = mk.feather;
					maskPack[base + 7] = std::clamp(mk.adj.basicClarity / 20.0F, -5.0F, 5.0F);  // Clarity: the shader's local contrast (as the full frame's, f.clarity)
					maskPack[base + 8] = std::clamp(mk.grain / 100.0F, 0.0F, 1.0F) * 0.55F;       // Film Grain (the full frame's scale, f.grain)
					maskPack[base + 9] = std::clamp(mk.opacity, 0.0F, 1.0F);
					maskPack[base + 10] = mk.adj.HasColorAdjustments() || (_importedLut && mk.adj.lutAmount > 0) ? 1.0F : 0.0F;  // its own LUT rows are used
					maskPack[base + 14] = mk.enabled ? 1.0F : 0.0F;
					maskPack[base + 15] = mk.depthRange;
				}
				// each mask's own colour edit, baked like the full frame's (no film recipe: it goes on top of the full-frame edit)
				bool maskLutsChanged = false;
				for (std::size_t m = 0; m < kMaxEditorMasks; ++m) {
					if (m >= maskCount) { _maskLutBaked[m].reset(); continue; }
					const auto& adj = _editorMasks[m].adj;
					const std::uint64_t cubeVersion = _importedLut ? _cubeVersion : 0;
					if (_maskLutBaked[m] && *_maskLutBaked[m] == adj && _maskLutCube[m] == cubeVersion && !_maskLutData[m].empty()) continue;
					_maskLutData[m] = film::BakeLut(film::Recipes().front(), 0.0F, 33, adj, _importedLut ? &*_importedLut : nullptr);
					_maskLutBaked[m] = adj;
					_maskLutCube[m] = cubeVersion;
					maskLutsChanged = true;
				}
				std::array<float, 40> fxPack{};
				const bool fxActive = _cameraOn && (!_sceneFx.empty() || !_replayFx.empty() || _fxFog > 0.001F || _fxRain > 0.001F || _fxSnow > 0.001F || _fxLightning > 0.001F || _fxClouds > 0.001F);
				if (fxActive) {
					fxPack[0] = 1.0F;
					// (1..3 and 11..15 were the one placed smoke / explosion / sparks: now separate objects, FxObjectPack)
					fxPack[4] = _fxFog;
					fxPack[5] = _fxRain;
					fxPack[6] = _fxDepth;
					fxPack[7] = _fxSeed;
					fxPack[8] = _fxHue;
					// rain, snow, flames and embers move only while the game's time runs, so a frozen scene and every frame of a photo agree
					if (!_adapter.IsFrozen() && _fxClockAt > 0.0) _fxClock += std::clamp(_now - _fxClockAt, 0.0, 0.1);
					_fxClockAt = _now;
					fxPack[18] = static_cast<float>(std::fmod(_fxClock, 600.0));
					if (_fxRain > 0.001F || _fxSnow > 0.001F || _fxLightning > 0.001F || _fxClouds > 0.001F) {
						// a streak is as long as a drop falls while the shutter is open (9 m/s: a large raindrop)
						fxPack[19] = static_cast<float>(std::clamp(9.0 * cam::ShutterSeconds(_cs), 0.18, 1.2));  // (never under 18 cm, about 1/50 s: shorter reads as specks, not rain. ESTIMATE, a look choice)
						PmCameraPose wcp{};
						if (GetFxCamera(wcp)) {  // world down/north in view space (un-jittered base/tile pose during LiveDoF / aperture / tiled capture)
							const auto wpose = cam::Pose{ { wcp.position[0], wcp.position[1], wcp.position[2] }, wcp.pitch, wcp.yaw, wcp.roll };
							const auto wf = cam::Forward(wpose), wr = cam::Right(wpose), wu = cam::Up(wpose);
							fxPack[20] = static_cast<float>(-wr.z); fxPack[21] = static_cast<float>(-wu.z); fxPack[22] = static_cast<float>(-wf.z);
							fxPack[23] = static_cast<float>(wr.x);  fxPack[24] = static_cast<float>(wu.x);  fxPack[25] = static_cast<float>(wf.x);
							if (_fxLightning > 0.001F && !_fxLightningPlaced) {  // the bolt appears where the camera looks now (same axes as the shader: north = world X, east = north x up, in view space)
								_fxLightningAz = static_cast<float>(std::atan2(wr.x * wu.z - wu.x * wr.z, wf.x));
								_fxLightningPlaced = true;
							}
							// where the camera is in the world (metres, wrapped every 64 m to keep float precision): rain splashes stay on their spot of ground
							const double upm = wcp.unitsPerMeter > 0 ? wcp.unitsPerMeter : 1.0;
							for (int i = 0; i < 3; ++i) { const double m = wcp.position[i] / upm; fxPack[28 + i] = static_cast<float>(m - 64.0 * std::floor(m / 64.0)); }
						}
						fxPack[26] = _fxSnow;
						fxPack[27] = std::clamp(_fxWind, -1.0F, 1.0F);
						fxPack[31] = std::clamp(_fxLightning, 0.0F, 1.0F);
						fxPack[32] = _fxLightningAz;
						fxPack[33] = std::clamp(_fxClouds, 0.0F, 1.0F);
						g_fxPackSeen = fxPack;
					}
				}
				if (_fxLightning <= 0.001F) _fxLightningPlaced = false;
				fxPack[9] = _editorEnabled ? std::clamp(_editorOpacity, 0.0F, 1.0F) : 0.0F;
				fxPack[34] = std::clamp(_grainRough / 100.0F, 0.0F, 1.0F);
				fxPack[35] = _editorEnabled ? std::clamp(_vignette / 100.0F, -1.0F, 1.0F) * std::clamp(_editorOpacity, 0.0F, 1.0F) : 0.0F;
				if (_bbWidth > 0 && _bbHeight > 0) {  // the photo's frame (aspect crop), so the vignette sits in its corners (the user 2026-11-29)
					const auto crop = cam::CropRect(static_cast<int>(_bbWidth), static_cast<int>(_bbHeight), _cs.aspect);
					fxPack[36] = static_cast<float>(crop.x) / static_cast<float>(_bbWidth);
					fxPack[37] = static_cast<float>(crop.y) / static_cast<float>(_bbHeight);
					fxPack[38] = static_cast<float>(crop.w) / static_cast<float>(_bbWidth);
					fxPack[39] = static_cast<float>(crop.h) / static_cast<float>(_bbHeight);
				}
				fxPack[10] = 1.0F;
				fxPack[16] = std::clamp(_fxFogSat, 0.0F, 1.0F);
				fxPack[17] = std::clamp(_fxFogBright, 0.0F, 1.0F);
				// placed effects (smoke, explosion, sparks, fire ...): each its own object, view-space position + size (row 36 texels 128..)
				std::array<float, 121> fxObjPack{};
				if (fxActive && (!_sceneFx.empty() || !_replayFx.empty())) fxObjPack = FxObjectPack();
				const auto lensPack = LensPack();  // LENS EFFECTS (bloom, chromatic aberration)
				const std::size_t lutBytes = 33U * 33U * (33U + kLutExtraRows + kLutMaskRows) * 4U;
				if (maskLutsChanged || key != _lutKey || _lutData.size() != lutBytes || _lutRigVersion != _rigVersion || _lutRot != rot ||
					_lutMaskProjection != maskProjection || _lutWallPack != wallPack || _lutMaskPack != maskPack || _lutFxPack != fxPack || _lutFxObjPack != fxObjPack || _lutLensPack != lensPack /* LENS EFFECTS */) {
					if (key != _lutKey || _lutData.size() < 33U * 33U * 33U * 4U) {
						const auto& rs = film::Recipes();
						_lutData = film::BakeLut(rs[static_cast<std::size_t>(std::clamp(_recipe, 0, static_cast<int>(rs.size()) - 1))],
							_recipeStrength / 100.0F, 33, _gradeAdjustments, _importedLut ? &*_importedLut : nullptr);
					}
					_lutData.resize(lutBytes, 0);
					if (spatialMask) {
						_lutData[32U * 4U + 3U] = TiledActive() || _view.rot ? 1 : 0;
						for (std::size_t i = 0; i < maskProjection.size(); ++i) {
							const auto value = std::clamp(std::lround(maskProjection[i] * 4096.0F) + 32768L, 0L, 65535L);
							const auto byte = (14U + i * 2U) * 4U + 3U;
							_lutData[byte] = static_cast<std::uint8_t>(value & 255);
							_lutData[byte + 4] = static_cast<std::uint8_t>(value >> 8);
						}
					}
					// (lights pass: with its shading on, the surface colour estimate already makes lights show in dark scenes, so the
					// old scene-brightness boost of up to x3 only blew daylight out: lights get gain 1)
					sl::Pack(_rig, _lutData.data() + 33U * 33U * 33U * 4U, rot, _rig.absolute && _rig.quality ? 1.0F : _rigGain);  // row 33: screen-light rig
					std::memcpy(_lutData.data() + 33U * 33U * 34U * 4U, wallPack.data(), sizeof(wallPack));  // row 34: 3D backdrop wall
					std::memcpy(_lutData.data() + 33U * 33U * 35U * 4U, maskPack.data(), sizeof(maskPack));  // row 35: additive masks
					std::memcpy(_lutData.data() + 33U * 33U * 36U * 4U, fxPack.data(), sizeof(fxPack));      // row 36: action scene effects
					std::memcpy(_lutData.data() + (33U * 33U * 36U + 96U) * 4U, lensPack.data(), sizeof(lensPack));  // row 36 texels 96..: LENS EFFECTS
					std::memcpy(_lutData.data() + (33U * 33U * 36U + 128U) * 4U, fxObjPack.data(), sizeof(fxObjPack));  // row 36 texels 128..248: placed effects
					_lutFxObjPack = fxObjPack;
					for (std::size_t m = 0; m < maskCount && m < kMaxEditorMasks; ++m)  // rows 37 + 33 m ..: mask m's own colour LUT (Vulkan reads them)
						if (_maskLutData[m].size() == 33U * 33U * 33U * 4U)
							std::memcpy(_lutData.data() + 33U * 33U * (37U + 33U * m) * 4U, _maskLutData[m].data(), _maskLutData[m].size());
					_lutLensPack = lensPack;
					_lutKey = key;
					_lutRigVersion = _rigVersion;
					_lutRot = rot;
					_lutMaskProjection = maskProjection;
					_lutWallPack = wallPack;
					_lutMaskPack = maskPack;
					_lutFxPack = fxPack;
					++_lutVersion;
				}
				_renderer->SetGradeLut({ _lutData.data(), 33, _lutVersion, 33 + kLutExtraRows + kLutMaskRows });
			}
			if (_kaSynthetic) _renderer->SetHold(IRenderer::kHoldRestore);
			else if (emu::Active() && (_cameraOn || emu::FrozenByUs())) _renderer->SetHold(IRenderer::kHoldSave);
			// Time running and nothing being shot: the game's frame generation stays on and the film pass runs on each game frame
			// before it (vk::FilmBeforeFramegen), so the screen's refreshes are paced as without photomode. Frozen time, photos,
			// tiles, the lens run and a sideways frame keep it off: their frames must be the game's own, shown as drawn.
			if (hookshot::Active()) {
				// Auto (2, default): frame generation only while the free camera is still. It shows each picture about one game
				// frame late, and with the blur in the game's frame the game runs slower (139 -> 46 fps at f/1.4), so flying felt
				// floaty (the user 2026-11-28: no lag before 2dc740f, when frame generation was off with the camera up). Off from the
				// first move until 0.5 s after the last one.
				const bool flying = _fgFilmOn == 2 && hookshot::MovedWithin(500);
				const bool fgFilm = _cameraOn && _fgFilmOn != 0 && !flying && !_keepFrameGen &&
					(_fgShotTest || (!TimeFrozen() && !_seq.Active() && !_flow.Active() && !TiledActive() && !_ldof.active && !_view.rot && !cmd.capture));
				_renderer->SetFramegenFilm(fgFilm);
				if (_cameraOn) hookshot::SetFrameGen(_keepFrameGen || fgFilm);
				// (the pass now runs inside the game's own frame budget: with frame generation the game frame rate fell from 139
				// to 46 at f/1.4 with 128 taps. The mip levels keep a 64-tap disc smooth. the user 2026-11-27: "frames are dropping
				// quite a lot when blur is on")
				if (fgFilm) film.taps = std::min(film.taps, 64.0f);
				// While the free camera moves, fewer taps (the mip levels keep the disc smooth): with time running the blur runs inside
				// the game's frame, so a heavy blur lowers the game's own frame rate and the camera answers the mouse less often, which
				// frame generation hides as smooth but late motion (the user 2026-11-27: "my mouse feels almost floaty when blur is on").
				// Full taps again 0.3 s after it stops. `movetaps <n>` (0 = off).
				if (_movingTaps > 0 && hookshot::MovedWithin(300)) film.taps = std::min(film.taps, static_cast<float>(_movingTaps));
			}
			if (!_renderer->Submit(sc, film, req, nullptr, draw) && cmd.capture) _job.failed = true;
		} else if (cmd.capture) {
			_job.failed = true;
		}

		if (cmd.capture && !cmd.finished && _job.samples > 1) {
			if (_job.live) NotifyProgress(std::format("Shooting: exposing {:.1f} of {:.1f} s", std::max(0.0, _now - _job.liveStart), _job.liveSeconds));
			else NotifyProgress(std::format("Shooting {}/{}", _seq.Captured(), _job.samples));
			if (_job.jitter) ApplyJitter(_seq.Captured());  // the next frame's sub-pixel offset
		}
		if (cmd.step && !_job.failed) OnCaptureStep();
		if (_seq.Active() && _job.failed) {
			_seq.Abort();
			cmd.finished = true;
		}
		if (cmd.finished) FinishCapture();
		SaveIfDirty(_now);
	}

	void Photomode::OnResizeBegin(IDXGISwapChain* sc)
	{
		if (_renderer && sc == _sc) _renderer->BeforeResize();
	}

	void Photomode::OnResizeEnd(IDXGISwapChain*) {}

	FilmParams Photomode::MakeFilm() const
	{
		FilmParams f;
		f.enabled = (_cameraOn || _seq.Active()) ? 1.0F + static_cast<float>(_blurLab) : 0.0F;  // (+ a lab code, film.glsl BlurLab)

		// lens + depth: real optics from the camera settings (thin-lens circle of confusion in the shader)
		const auto sensors = SensorFormats();
		const auto& sensor = sensors[static_cast<std::size_t>(std::clamp(_cs.sensor, 0, static_cast<int>(sensors.size()) - 1))];
		const double n = cam::FNumber(_cs);
		// While the camera visits lens positions (frozen preview, blur photo) each frame gets only a FILL blur: the share of the
		// opening one position stands for (positions are about 1.9 / sqrt(N) of the radius apart; a disc of 1.1 / sqrt(N) closes
		// the gaps). Without it N positions showed as N copies of anything far out of focus; with the full blur it was doubled.
		double fill = 1.0;
		if (_ldof.active && !_ldof.prior) fill = 1.1 / std::sqrt(64.0);
		else if (_job.dof) fill = 1.1 / std::sqrt(static_cast<double>(std::max(_job.samples, 4)));
		else if (TiledActive() && _tiled.aperture) fill = 1.1 / std::sqrt(static_cast<double>(std::max(_tiled.clean, 4)));
		f.dofOn = (_depthEnabled && _liveDof && _cs.dof && !(EditBlurOff() && !_seq.Active() && !TiledActive())) ? 1.0F : 0.0F;  // (Lights / Time / Studio: no blur in the preview unless asked for; photos keep it)
		if (f.dofOn > 0.5F && _blurStyle == 1) f.dofOn = 2.0F;  // the camera mod's gather (film.glsl)
		g_dofWhy = std::format("depth {} live {} dof {} job {} tiled {}/{} ldof {} mode {}", _depthEnabled, _liveDof, _cs.dof, _job.dof, TiledActive(), _tiled.aperture, _ldof.active, _blurStyle);
		f.depthView = _depthEnabled && _cameraOn ? static_cast<float>(_depthView) : 0.0F;
		ToRender(_cs.focusU, _cs.focusV, f.focusU, f.focusV);  // the shader works on the rendered (maybe sideways) image
		f.rotate = _view.rot ? kRotMap : 0.0F;
		f.viewX = _view.x;
		f.viewY = _view.y;
		f.viewW = _view.w;
		f.viewH = _view.h;
		if (!_view.rot) {  // (not rotating) view* = where the live depth lies on screen: an emulator's picture, else all of it
			const auto ds = depth::GetStatus();
			const bool place = ds.dispW > 0;
			f.viewX = place ? ds.dispX : 0.0F;
			f.viewY = place ? ds.dispY : 0.0F;
			f.viewW = place ? ds.dispW : 0.0F;
			f.viewH = place ? ds.dispH : 0.0F;
		}
		f.focusDistM = _afMode ? (_afLockM > 0 ? _afLockM : -1.0F) : static_cast<float>(cam::kFocusM[static_cast<std::size_t>(_cs.focus)]);  // (-1: the shader autofocuses)
		if (_focusTrackDistM > 0.0F) f.focusDistM = _focusTrackDistM;
		if (_camPathPlaying && _camPathFocusM > 0.0F) f.focusDistM = _camPathFocusM;
		// Blur must match the framing on screen. If photomode drives the game's FOV, that is the lens; otherwise the
		// image is the game's own FOV, so use the focal length that gives that FOV on this sensor.
		double effFocal = _cs.focalMm;
		const bool lensDrivesFov = _adapter.Has(PM_CAP_FOV) && _cameraOn;
		if (_gameFov >= 0 && (!lensDrivesFov || _gameFov > 0)) {  // -1: always the lens (reference self-test)
			const double hfov = _gameFov > 0 ? GameFovDeg(_gameFov) : 90.0;
			effFocal = FocalForHorizontalFov(sensor.widthMm, hfov);
		}
		// The zoom is ALWAYS real, never a crop: the adapter sets the game's FOV, or the universal camera draws the scene
		// magnified (its shader patch, also when it isn't flying). Where neither is possible the lens stays at the game's view.
		double zoom = 1.0;
		if (UniversalZoom()) {
			const double want = _gameFov >= 0 ? std::clamp(_cs.focalMm / effFocal, 1.0, 16.0) : 1.0;
			ucam::SetZoom(want);  // (the blur is NOT scaled with the zoom: Blur stays what the slider says)
		} else {
			ucam::SetZoom(1.0);
		}
		const double lensZoom = zoom;
		if (TiledActive()) zoom = 1.0;  // tiles cover the game's whole frame; the lens crop is cut from the stitched image
		f.zoom = static_cast<float>(zoom);
		if (!TiledActive()) _lastZoom = static_cast<float>(lensZoom);
		if (zoom > 1.0001) {  // the focus point is picked on the magnified image
			f.focusU = static_cast<float>(0.5 + (f.focusU - 0.5) / zoom);
			f.focusV = static_cast<float>(0.5 + (f.focusV - 0.5) / zoom);
		}
		f.focalMm = static_cast<float>(effFocal);
		f.apertureMm = static_cast<float>(effFocal * zoom / n * fill);
		if (_ldof.active && _ldof.focusM > 0) f.focusDistM = static_cast<float>(_ldof.focusM);  // (fixed for the run, as the lens positions use it)
		if (TiledActive()) {
			// each tile is the frame magnified by tileScale: the blur circle grows with it (and when aperture sampling is active, scaled by fill so the 32 lens positions blend smoothly without stippling)
			const double tileScale = _tiled.pan && _tiled.tileTanX > 1e-6 ? (_tiled.tanX / _tiled.tileTanX) : static_cast<double>(_tiled.n);
			f.apertureMm = static_cast<float>(effFocal * lensZoom / n * tileScale * fill);
			if (_tiled.focusM > 0) f.focusDistM = _tiled.focusM;  // fixed before the first tile
			else f.dofOn = 0.0F;                                   // no focus distance known: no blur rather than a wrong one
		}
		f.sensorMm = static_cast<float>(sensor.widthMm);
		{
			// gather radius: the larger of the blur of something very close and of infinity, capped for speed
			const double fm = effFocal * 0.001, A = fm * zoom / n * fill;
			const bool fixedFocus = (_focusTrackDistM > 0.0F) || (_camPathPlaying && _camPathFocusM > 0.0F);
			const double s = std::max((_afMode && !fixedFocus) ? 3.0 : (f.focusDistM > 0 ? f.focusDistM : 1e5), fm * 1.05);
			auto         coc = [&](double z) { return std::abs(A * fm * (z - s) / (z * (s - fm))) / (sensor.widthMm * 0.001) * _bbWidth * 0.5; };
			// (the Vulkan blur reads prefiltered copies of the picture, so its discs can be big: 8% of the width. Elsewhere 3%.)
			const double cap = _renderer && std::string_view(_renderer->Api()).find("ulkan") != std::string_view::npos ? 0.08 : 0.03;
			f.maxRadiusPx = static_cast<float>(std::min(std::max(coc(0.4), coc(1e5)), _bbWidth * cap));
			if (TiledActive()) {
				const double tileScale = _tiled.pan && _tiled.tileTanX > 1e-6 ? (_tiled.tanX / _tiled.tileTanX) : static_cast<double>(_tiled.n);
				f.maxRadiusPx = static_cast<float>(std::min<double>(f.maxRadiusPx * lensZoom * tileScale, _bbWidth * 0.12));  // tiles are magnified
			}
		}
		static constexpr double kNear[] = { 0.0001, 0.0003, 0.001, 0.003, 0.01, 0.03, 0.05, 0.1, 0.2, 0.5, 1.0 };  // (sub-mm: emulated consoles' depth scales)
		static constexpr double kFar[] = { 100, 300, 1000, 3000, 10000 };
		f.nearM = static_cast<float>(kNear[std::clamp(_nearIndex, 0, 10)]);
		f.farM = static_cast<float>(kFar[std::clamp(_farIndex, 0, 4)]);
		const auto dst = depth::GetStatus();
		const int  guess = dst.reversed;
		f.depthUsedW = static_cast<float>(dst.usedW);
		f.depthUsedH = static_cast<float>(dst.usedH);
		f.reversed = _depthProj == 1 || (_depthProj == 0 && guess != 0) ? 1.0F : 0.0F;
		static constexpr int kLiveTaps[] = { 48, 64, 96, 128 };  // (the most; small blur discs use fewer, see film.glsl)
		static constexpr int kPhotoTaps[] = { 64, 96, 128, 192 };
		f.taps = static_cast<float>((_seq.Active() || TiledActive()) ? kPhotoTaps[_cs.bokeh] : kLiveTaps[_cs.bokeh]);
		f.outW = static_cast<float>(_bbWidth);
		f.outH = static_cast<float>(_bbHeight);
		f.tanHalfX = static_cast<float>(sensor.widthMm / (2.0 * effFocal));  // the image's real horizontal half-angle
		if (TiledActive() && _tiled.pan) f.tanHalfX = static_cast<float>(_tiled.tileTanX);  // reconstruct light positions with the tile's projection

		// ---- studio
		static constexpr float kBackdrop[][3] = { { 0, 0, 0 }, { 0.006F, 0.006F, 0.007F }, { 0.80F, 0.80F, 0.78F }, { 0.18F, 0.18F, 0.18F },
			{ 0.05F, 0.11F, 0.30F }, { 0.03F, 0.45F, 0.06F }, { 0.42F, 0.24F, 0.14F }, { 0.03F, 0.24F, 0.26F } };
		static constexpr float kBackdropOffset[] = { 0.3F, 0.5F, 1.0F, 2.0F, 3.0F, 5.0F, 10.0F };
		static constexpr float kEdge[] = { 0.03F, 0.1F, 0.25F, 0.5F };
		if (_backdrop > 0 && _cameraOn) {
			f.backdropOn = 1.0F;
			if (_backdrop == 8) {
				const float h = std::fmod(std::max(0.0F, _backdropHue), 360.0F) / 60.0F;
				const float c = _backdropVal * _backdropSat;
				const float x = c * (1.0F - std::abs(std::fmod(h, 2.0F) - 1.0F));
				const float m = _backdropVal - c;
				float r = 0, g = 0, b = 0;
				if (h < 1) { r = c; g = x; }
				else if (h < 2) { r = x; g = c; }
				else if (h < 3) { g = c; b = x; }
				else if (h < 4) { g = x; b = c; }
				else if (h < 5) { r = x; b = c; }
				else { r = c; b = x; }
				auto toLin = [](float s) { return s <= 0.04045F ? s / 12.92F : std::pow((s + 0.055F) / 1.055F, 2.4F); };
				f.backdropColor[0] = toLin(std::clamp(r + m, 0.0F, 1.0F));
				f.backdropColor[1] = toLin(std::clamp(g + m, 0.0F, 1.0F));
				f.backdropColor[2] = toLin(std::clamp(b + m, 0.0F, 1.0F));
			} else {
				const auto& bc = kBackdrop[std::clamp(_backdrop, 1, 7)];
				f.backdropColor[0] = bc[0];
				f.backdropColor[1] = bc[1];
				f.backdropColor[2] = bc[2];
			}
			f.backdropStyle = static_cast<float>(_backdropStyle);
			f.backdropOffset = kBackdropOffset[std::clamp(_backdropOffset, 0, 6)];
			f.backdropSoft = kEdge[std::clamp(_backdropEdge, 0, 3)];
		}
		// light positions around the subject: x right, y up, z away from the camera (metres)
		static constexpr float kLightPos[][3] = { { 0, 0, 0 }, { -1.2F, 0.9F, -1.2F }, { 1.2F, 0.9F, -1.2F }, { 0, 2.0F, -0.4F }, { 0, 0.4F, -2.0F },
			{ -1.0F, 0.8F, 1.0F }, { 1.0F, 0.8F, 1.0F } };
		static constexpr float kPower[] = { 0.5F, 1.0F, 2.0F, 4.0F, 8.0F };
		float* pos[2] = { f.light0Pos, f.light1Pos };
		float* col[2] = { f.light0Color, f.light1Color };
		float* pow[2] = { &f.light0Power, &f.light1Power };
		for (int i = 0; i < 2; ++i) {
			if (_lightPos[i] <= 0 || !_cameraOn) continue;
			f.lightsOn = 1.0F;
			const auto& lp = kLightPos[std::clamp(_lightPos[i], 1, 6)];
			pos[i][0] = lp[0];
			pos[i][1] = lp[1];
			pos[i][2] = lp[2];
			const auto rgb = LightColor(_lightTemp[i]);
			col[i][0] = rgb[0];
			col[i][1] = rgb[1];
			col[i][2] = rgb[2];
			*pow[i] = kPower[std::clamp(_lightPower[i], 0, 4)];
			if (_view.rot) {  // placed around the upright frame; the shader's view space is the sideways render's
				const float fx = pos[i][0], fy = pos[i][1];
				pos[i][0] = kRotMap > 0 ? -fy : fy;
				pos[i][1] = kRotMap > 0 ? fx : -fx;
			}
		}
		if ((_rig.Active() || _scan.active) && _cameraOn) {  // the screen-light system (WP-A); while scanning for the subject it keeps the depth copy running: 2 = read the rig from the LUT's extra rows
			f.lightsOn = 2.0F;
			// OpenGL / D3D9 know only two lights: give them the first two as the older lights
			float* pos[2] = { f.light0Pos, f.light1Pos };
			float* col[2] = { f.light0Color, f.light1Color };
			float* pw[2] = { &f.light0Power, &f.light1Power };
			float* rd[2] = { &f.light0Radius, &f.light1Radius };
			for (int i = 0; i < 2; ++i) {
				if (i >= _rig.count) {
					*pw[i] = 0.0F;
					continue;
				}
				const auto& l = _rig.lights[static_cast<std::size_t>(i)];
				auto        o = sl::Offset(l);
				if (_view.rot) {
					const float fx = o[0], fy = o[1];
					o[0] = kRotMap > 0 ? -fy : fy;
					o[1] = kRotMap > 0 ? fx : -fx;
				}
				const auto c = sl::Color(l);
				for (int k = 0; k < 3; ++k) pos[i][k] = o[static_cast<std::size_t>(k)], col[i][k] = c[static_cast<std::size_t>(k)];
				*pw[i] = l.power * 0.6F * _rigGain;
				*rd[i] = l.radius;
			}
		}
		static constexpr float kBoost[] = { 0.0F, 0.5F, 1.5F };
		f.highlight = kBoost[std::clamp(_bokehBoost, 0, 2)];
		if (_selftestNeutral) {
			f.exposure = 1.0F;
			f.grain = 0.0F;
			f.tint[0] = f.tint[1] = f.tint[2] = 1.0F;
			return f;
		}
		double sceneStops = cam::SceneStops(_cs), clock = 0;
		if (_cs.sceneLight == 0 && hookshot::ClockSeconds(clock)) sceneStops = cam::AutoSceneStops(clock / 3600.0);  // Auto: the game's time of day
		f.exposure = static_cast<float>(_exposureLinked ? cam::ExposureMultiplier(cam::FNumber(_cs), cam::ShutterSeconds(_cs), cam::Iso(_cs), cam::EvComp(_cs) - sceneStops, cam::NdStops(_cs))
		                                                 : cam::ExposureMultiplier(2.8, 1.0 / 1000.0, 100, cam::EvComp(_cs), cam::NdStops(_cs)));
		f.grain = static_cast<float>(cam::GrainAmount(cam::Iso(_cs)));
		f.grainPx = 1.0F;
		f.time = static_cast<float>(_frameNo % 10000) * 0.016F;
		const double wb = cam::WhiteBalanceShift(cam::WbKelvin(_cs));
		const double r = 1.0 + wb, g = 1.0, b = 1.0 - wb;
		const double norm = 0.2126 * r + 0.7152 * g + 0.0722 * b;
		f.tint[0] = static_cast<float>(r / norm);
		f.tint[1] = static_cast<float>(g / norm);
		f.tint[2] = static_cast<float>(b / norm);
		// film recipe (the camera mod's looks): colour from the LUT, clarity and grain here
		const auto& rs = film::Recipes();
		const auto& rec = rs[static_cast<std::size_t>(std::clamp(_recipe, 0, static_cast<int>(rs.size()) - 1))];
		const float st = _recipeStrength / 100.0F;
		f.clarity = std::clamp(static_cast<float>(rec.clarity) * st + _gradeAdjustments.clarity +
			_gradeAdjustments.basicClarity / 20.0F, -5.0F, 5.0F);
		const bool fxActive = _cameraOn && (!_sceneFx.empty() || !_replayFx.empty() || _fxFog > 0.001F || _fxRain > 0.001F || _fxSnow > 0.001F || _fxLightning > 0.001F || _fxClouds > 0.001F);
		f.gradeOn = (rec.strength > 0 && st > 0) || f.clarity != 0.0F || _gradeAdjustments.HasColorAdjustments() ||
			(_importedLut && _gradeAdjustments.lutAmount > 0) || !_editorMasks.empty() || fxActive || LensFxActive() /* LENS EFFECTS: they read the LUT row */ ? 1.0F : 0.0F;
		f.lutN = 33.0F;
		if (rec.strength > 0 && st > 0) f.grain = std::max(f.grain, film::GrainBoost(rec) * 0.5F * st);
		if (_editorEnabled && _grainAmount > 0)
			f.grain = std::clamp(std::max(f.grain, (_grainAmount / 100.0F) * 0.55F * _editorOpacity), 0.0F, 1.0F);
		f.grainPx *= std::max(rec.grainLarge ? 1.6F : 1.0F, GrainSizes()[static_cast<std::size_t>(std::clamp(_grainSize, 0, 8))]);
		// grain roughness and vignette ride in the LUT's effect row (FxF 34 / 35), which the shader reads only with gradeOn
		if (_editorEnabled && (_vignette != 0 || (_grainRough != 50 && f.grain > 0.0F))) f.gradeOn = 1.0F;
		return f;
	}

	LRESULT Photomode::WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
	{
		LRESULT r = 0;
		if (_hotsample.HandleMessage(w, m, wp, lp, r)) return r;
		// Keys pressed in the camera are not the game's, and photomode's own hotkeys never are (F10 must not also open a
		// mod's console). Alt+F4 and friends still work: Windows handles those.
		if (_cameraOn && _takeNaming.load(std::memory_order_relaxed)) {  // naming a take: every key goes to the name
			if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
				if (wp == VK_ESCAPE) { EndTakeName(false); return 0; }
				if (wp == VK_RETURN) { EndTakeName(true); return 0; }
				if (wp == VK_BACK) {
					std::scoped_lock l(_durTypeLock);
					if (!_takeNameStr.empty()) _takeNameStr.pop_back();
				}
				return 0;
			}
			if (m == WM_CHAR) {
				const auto c = static_cast<wchar_t>(wp);
				std::scoped_lock l(_durTypeLock);
				// (letters, digits, space and - _ ( ) . ' ! only: the name becomes a file name)
				if (c < 128 && (std::iswalnum(c) || std::wcschr(L" -_().'!&", c)) && _takeNameStr.size() < 48) _takeNameStr.push_back(static_cast<char>(c));
				return 0;
			}
			if (m == WM_KEYUP || m == WM_SYSKEYUP) return 0;
		}
		if (_cameraOn && _timeTyping.load(std::memory_order_relaxed)) {
			if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
				std::scoped_lock l(_timeTypeLock);
				if (wp == VK_ESCAPE) {
					_timeTyping.store(false, std::memory_order_relaxed);
					_timeTypeStr.clear();
					return 0;
				}
				if (wp == VK_RETURN) {
					int hh = -1, mm = 0;
					const auto colon = _timeTypeStr.find(':');
					if (colon != std::string::npos) {
						sscanf_s(_timeTypeStr.c_str(), "%d:%d", &hh, &mm);
					} else if (_timeTypeStr.size() == 4) {
						// 4 digits: HHMM (e.g. 0530 -> 05:30, 1234 -> 12:34)
						hh = (_timeTypeStr[0] - '0') * 10 + (_timeTypeStr[1] - '0');
						mm = (_timeTypeStr[2] - '0') * 10 + (_timeTypeStr[3] - '0');
					} else if (_timeTypeStr.size() == 3) {
						// 3 digits: HMM (e.g. 530 -> 05:30)
						hh = (_timeTypeStr[0] - '0');
						mm = (_timeTypeStr[1] - '0') * 10 + (_timeTypeStr[2] - '0');
					} else {
						sscanf_s(_timeTypeStr.c_str(), "%d", &hh);
					}
					if (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
						_dayHour = hh;
						_dayMinute = mm;
						Notify(std::format("Time set to {:02}:{:02}", hh, mm));
					} else {
						Notify("Enter HHMM (e.g. 0530, 1234) or HH:MM", true);
					}
					_timeTyping.store(false, std::memory_order_relaxed);
					_timeTypeStr.clear();
					return 0;
				}
				if (wp == VK_BACK) {
					if (!_timeTypeStr.empty()) _timeTypeStr.pop_back();
					return 0;
				}
				char ch = 0;
				if (wp >= '0' && wp <= '9') ch = static_cast<char>(wp);
				else if (wp >= VK_NUMPAD0 && wp <= VK_NUMPAD9) ch = static_cast<char>('0' + (wp - VK_NUMPAD0));
				else if (wp == VK_OEM_1 && _timeTypeStr.find(':') == std::string::npos) ch = ':';
				if (ch && _timeTypeStr.size() < 5) {
					_timeTypeStr.push_back(ch);
					return 0;
				}
			} else if (m == WM_CHAR) {
				return 0;
			}
		}
		if (_cameraOn && _durTyping.load(std::memory_order_relaxed)) {
			if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
				std::scoped_lock l(_durTypeLock);
				if (wp == VK_ESCAPE) {
					_durTyping.store(false, std::memory_order_relaxed);
					_durTypeStr.clear();
					return 0;
				}
				if (wp == VK_RETURN) {
					char* endp = nullptr;
					const double v = std::strtod(_durTypeStr.c_str(), &endp);
					const bool ok = endp && endp != _durTypeStr.c_str() && std::isfinite(v);
					if (_durTypeTarget == -2) {
						if (ok && v >= 0.0 && v <= 30.0) {
							_camPathDelay = static_cast<float>(v);
							Notify(std::format("Start Delay set to {:.2g} s", _camPathDelay));
						} else Notify("Enter delay in seconds (0 - 30)", true);
					} else if (_durTypeTarget == -1) {
						if (ok && v >= 0.1 && v <= 300.0) {
							_camPathSec = static_cast<float>(v);
							Notify(std::format("Duration set to {:.2g} s", _camPathSec));
						} else Notify("Enter duration in seconds (0.1 - 300)", true);
					} else if (_durTypeTarget >= 0 && _durTypeTarget < kMaxCamPathPoints - 1) {
						if (ok && v >= 0.1 && v <= 300.0) {
							_camPathSegSec[static_cast<std::size_t>(_durTypeTarget)] = static_cast<float>(v);
							Notify(std::format("{} -> {} set to {:.2g} s", static_cast<char>('A' + _durTypeTarget), static_cast<char>('B' + _durTypeTarget), v));
						} else Notify("Enter segment seconds (0.1 - 300)", true);
					} else if (_durTypeTarget >= 10 && _durTypeTarget < 10 + kMaxCamPathPoints - 1) {
						const int si = _durTypeTarget - 10;
						if (ok && v >= 0.1 && v <= 300.0) {
							_zoomPathSegSec[static_cast<std::size_t>(si)] = static_cast<float>(v);
							Notify(std::format("Zoom {} -> {} set to {:.2g} s", static_cast<char>('A' + si), static_cast<char>('B' + si), v));
						} else Notify("Enter segment seconds (0.1 - 300)", true);
					} else if (_durTypeTarget >= 20 && _durTypeTarget < 20 + kMaxCamPathPoints - 1) {
						const int si = _durTypeTarget - 20;
						if (ok && v >= 0.1 && v <= 300.0) {
							_focusPathSegSec[static_cast<std::size_t>(si)] = static_cast<float>(v);
							Notify(std::format("Focus {} -> {} set to {:.2g} s", static_cast<char>('A' + si), static_cast<char>('B' + si), v));
						} else Notify("Enter segment seconds (0.1 - 300)", true);
					}
					_durTyping.store(false, std::memory_order_relaxed);
					_durTypeStr.clear();
					return 0;
				}
				if (wp == VK_BACK) {
					if (!_durTypeStr.empty()) _durTypeStr.pop_back();
					return 0;
				}
				char ch = 0;
				if (wp >= '0' && wp <= '9') ch = static_cast<char>(wp);
				else if (wp >= VK_NUMPAD0 && wp <= VK_NUMPAD9) ch = static_cast<char>('0' + (wp - VK_NUMPAD0));
				else if ((wp == VK_OEM_PERIOD || wp == VK_DECIMAL) && _durTypeStr.find('.') == std::string::npos) ch = '.';
				if (ch && _durTypeStr.size() < 6) {
					_durTypeStr.push_back(ch);
					return 0;
				}
			} else if (m == WM_CHAR) {
				return 0;
			}
		}
		if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
			if (inputblock::KeyBlocked(static_cast<unsigned>(wp))) return DefWindowProcW(w, m, wp, lp);
		} else if ((m == WM_CHAR || m == WM_SYSCHAR) && inputblock::KeyBlocked('F')) return 0;
		if (!_cameraOn) return CallWindowProcW(_origWndProc, w, m, wp, lp);

		// While the panel or the focus picker is up, the mouse is ours (the camera stops turning).
		const bool hideMotionCursor = _camPathPlaying && _camPathHideUi;
		const bool pointer = !hideMotionCursor && (_panelOpen || _helpOpen || _focusPicking || _poseMode);
		const bool ownsButtons = pointer || CamOurs();  // Game's camera control: clicks and the wheel stay the game's
		if (m == WM_SETCURSOR && LOWORD(lp) == HTCLIENT && (hideMotionCursor || (!pointer && (ucam::Floating() || hookshot::Floating())))) {
			SetCursor(nullptr);  // flying with the menu closed, or playing a motion path with UI hidden: no Windows cursor over the picture
			return TRUE;
		}
		switch (m) {
		case WM_INPUT: {
			RAWINPUT ri{};
			UINT     size = sizeof(ri);
			const inputblock::Ours ours;  // photomode itself reads the real mouse; the game gets it blanked
			if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
				ri.header.dwType == RIM_TYPEMOUSE) {
				const auto& mo = ri.data.mouse;
				std::scoped_lock l(_mouseLock);
				_rawMouse = true;
				if (mo.usButtonFlags) _winMouseAt = NowSeconds();
				if (ownsButtons) {  // clicks and the wheel first: they count however the mouse is moving the view
					const USHORT bf = mo.usButtonFlags;
					if (bf & RI_MOUSE_LEFT_BUTTON_DOWN) _mouseEvents.push_back({ MouseEv::LeftDown });
					if (bf & RI_MOUSE_RIGHT_BUTTON_DOWN) _mouseEvents.push_back({ MouseEv::RightDown });
					if (bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) _mouseEvents.push_back({ MouseEv::MiddleDown });
					if (bf & RI_MOUSE_WHEEL) _mouseEvents.push_back({ MouseEv::Wheel, static_cast<SHORT>(mo.usButtonData) / static_cast<float>(WHEEL_DELTA) });
				}
				// the universal camera looks with the mouse: always with the menu closed, and with the RIGHT button held while it is open (never while Keys modal is open)
				if (!_helpOpen && (!pointer || (GetAsyncKeyState(VK_RBUTTON) & 0x8000)) && !(mo.usFlags & MOUSE_MOVE_ABSOLUTE) && (ucam::Floating() || hookshot::Floating())) {  // the universal camera looks with the mouse
					if (hookshot::Floating()) hookshot::MouseLook(static_cast<float>(mo.lLastX), static_cast<float>(mo.lLastY));
					else ucam::MouseLook(static_cast<float>(mo.lLastX), static_cast<float>(mo.lLastY));
					return DefWindowProcW(w, m, wp, lp);  // ... and the game's own camera doesn't
				}
				if (pointer && !(mo.usFlags & MOUSE_MOVE_ABSOLUTE) && !_osCursor) {  // (with Windows' cursor showing, the menu follows it instead)
					// Match Windows' own pointer speed setting (SPI_GETMOUSESPEED, 1..20) so raw input doesn't feel slower than the OS cursor on 4K displays
					static float s_osSpeed = 1.0F;
					static std::uint64_t s_osSpeedAt = 0;
					const auto nowMs = GetTickCount64();
					if (nowMs - s_osSpeedAt > 2000) {
						s_osSpeedAt = nowMs;
						int spd = 10;
						if (SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &spd, 0)) {
							static constexpr float kWinMouseScale[20] = {
								1.0F / 32.0F, 1.0F / 16.0F, 0.125F, 0.25F, 0.375F, 0.5F, 0.625F, 0.75F, 0.875F, 1.0F,
								1.25F, 1.5F, 1.75F, 2.0F, 2.25F, 2.5F, 2.75F, 3.0F, 3.25F, 3.5F
							};
							s_osSpeed = kWinMouseScale[std::clamp(spd, 1, 20) - 1];
						}
					}
					// Scale raw counts for high-DPI / 4K displays (e.g. 2x at 2160p) alongside Windows pointer speed so menu cursor travel matches native OS feel
					const float dpiScale = std::max(1.0F, _clientH / 1080.0F);
					_mouseX = std::clamp(_mouseX + static_cast<float>(mo.lLastX) * _mouseScaleX * s_osSpeed * dpiScale, 0.0F, _clientW - 1);
					_mouseY = std::clamp(_mouseY + static_cast<float>(mo.lLastY) * _mouseScaleY * s_osSpeed * dpiScale, 0.0F, _clientH - 1);
				} else if (pointer && (mo.usFlags & MOUSE_MOVE_ABSOLUTE) && !_osCursor) {  // remote desktop, pen tablets, scripted input: absolute places
					POINT pt{};
					if (GetCursorPos(&pt) && ScreenToClient(w, &pt)) {
						_mouseX = std::clamp(static_cast<float>(pt.x) * _mouseScaleX, 0.0F, _clientW - 1);
						_mouseY = std::clamp(static_cast<float>(pt.y) * _mouseScaleY, 0.0F, _clientH - 1);
					}
				}
				if (pointer || hideMotionCursor) return DefWindowProcW(w, m, wp, lp);
			}
			break;
		}
		case WM_MOUSEMOVE:
			if (hideMotionCursor) {
				SetCursor(nullptr);
				return 0;
			}
			if (pointer) {
				std::scoped_lock l(_mouseLock);
				if (!_rawMouse && !_osCursor) {
					_mouseX = static_cast<float>(GET_X_LPARAM(lp)) * _mouseScaleX;
					_mouseY = static_cast<float>(GET_Y_LPARAM(lp)) * _mouseScaleY;
				}
				return 0;
			}
			break;
		case WM_LBUTTONDOWN:
		case WM_LBUTTONDBLCLK:
		case WM_RBUTTONDOWN:
		case WM_MBUTTONDOWN:
		case WM_MOUSEWHEEL: {
			if (!ownsButtons) break;
			_winMouseAt = NowSeconds();
			std::scoped_lock l(_mouseLock);
			if (!_rawMouse) {
				const auto type = m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK ? MouseEv::LeftDown : m == WM_RBUTTONDOWN ? MouseEv::RightDown : m == WM_MBUTTONDOWN ? MouseEv::MiddleDown : MouseEv::Wheel;
				_mouseEvents.push_back({ type, m == WM_MOUSEWHEEL ? GET_WHEEL_DELTA_WPARAM(wp) / static_cast<float>(WHEEL_DELTA) : 0.0F });
			}
			return 0;  // the camera owns the buttons and wheel
		}
		case WM_LBUTTONUP:
		case WM_RBUTTONUP:
		case WM_MBUTTONUP:
		case WM_RBUTTONDBLCLK:
		case WM_MBUTTONDBLCLK:
			if (!ownsButtons) break;
			return 0;
		default:
			break;
		}
		return CallWindowProcW(_origWndProc, w, m, wp, lp);
	}

	// A DirectInput mouse button / wheel. Used only while the window itself gets no mouse buttons (exclusive DirectInput
	// games such as Skyrim), so nothing counts twice.
	void Photomode::OnDinputMouse(int what, float wheel)
	{
		if (NowSeconds() - _winMouseAt < 2.0) return;
		std::scoped_lock l(_mouseLock);
		_mouseEvents.push_back({ what == 0 ? MouseEv::LeftDown : what == 1 ? MouseEv::RightDown : what == 2 ? MouseEv::MiddleDown : MouseEv::Wheel, what == 3 ? wheel : 0.0F });
	}

	// Emulators: is this key part of a photomode hotkey that's live now (so the emulator must not see it)?
	bool Photomode::IsOurKey(unsigned vk) const
	{
		if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LSHIFT || vk == VK_RSHIFT ||
			vk == VK_LMENU || vk == VK_RMENU)
			return false;
		if (vk == VK_ESCAPE) return _cameraOn && (_panelOpen || _helpOpen || _focusPicking || _poseMode || _openCell >= 0 || _camPathPlaying || _rebindAction.has_value());
		const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0, alt = GetKeyState(VK_MENU) < 0;
		for (int i = 0; i < kActionCount; ++i) {
			const auto a = static_cast<Action>(i);
			const auto c = _cfg.s.hotkeys.Get(a);
			if (c.empty() || c.vk != vk || c.ctrl != ctrl || c.shift != shift || c.alt != alt) continue;
			if (GetActionInfo(a).cameraOnly && !_cameraOn) continue;
			return true;
		}
		return false;
	}

	// Paused emulators stop presenting. While photomode has the camera up there, present the held clean frame
	// ourselves (with the film pass and overlay on top), in groups of the swap chain's buffer count so the
	// emulator's own back-buffer counter stays in step.
	void Photomode::KeepAlive()
	{
		while (!_kaStop) {
			Sleep(33);
			if (!_cameraOn || !emu::FrozenByUs() || !_kaSc || NowSeconds() - _lastRealPresent < 0.2) continue;
			std::scoped_lock pl(hooks::PresentMutex());
			IDXGISwapChain* sc = _kaSc;
			DXGI_SWAP_CHAIN_DESC sd{};
			if (!sc || NowSeconds() - _lastRealPresent < 0.2 || FAILED(sc->GetDesc(&sd)) || !IsWindow(sd.OutputWindow)) continue;
			const UINT n = std::clamp<UINT>(sd.BufferCount, 1, 4);
			if (!_kaLogged) {
				_kaLogged = true;
				log::Info("emulator paused: photomode presents the held frame ({} per refresh)", n);
			}
			for (UINT i = 0; i < n; ++i) {
				_kaSynthetic = true;
				sc->Present(i + 1 == n ? 1 : 0, 0);
				_kaSynthetic = false;
			}
		}
	}

	void Photomode::HandleKeys(double now)
	{
		AsyncKeys keys;
		if (_rebindAction) {
			switch (_rebind.Poll(keys)) {
			case ComboCapture::Result::Captured:
				_cfg.s.hotkeys.Set(*_rebindAction, _rebind.Captured());
				Notify(std::format("{}: {}", GetActionInfo(*_rebindAction).label, FormatCombo(_rebind.Captured())));
				_rebindAction.reset();
				(void)_cfg.s.hotkeys.Poll(keys, now);  // sync held key state so the newly bound key does not fire immediately
				MarkDirty();
				break;
			case ComboCapture::Result::Cancelled:
				_rebindAction.reset();
				_escWasDown = keys.IsDown(kVkEscape);
				(void)_cfg.s.hotkeys.Poll(keys, now);
				break;
			default:
				break;
			}
			return;
		}
		vkdepth::SetHudHidden(hud::Hidden());
		if (_cameraOn && _panelOpen && ActiveTabName() == "Studio") hookshot::WatchWorld();  // the game's characters, ready for a click  // (Vulkan games: the same switch as the D3D HUD filter; also while the game is not focused, or a photo taken then keeps the HUD)
		if (!GameHasFocus()) return;
		// a file picker (LUT / recipe import, photo folder) runs in the game's own process, so the game still reads as in front:
		// nothing typed or clicked in it may reach photomode or the camera (the user 2026-12-07: "the game is taking mouse clicks
		// through the explorer and changing settings")
		if (FileDialogOpen()) {
			(void)_cfg.s.hotkeys.Poll(keys, now);
			hookshot::SetFlyPaused(true);
			return;
		}
		if (emu::Injecting()) return;  // photomode is pressing the emulator's pause key: not the user's keys

		if (_takeNaming.load(std::memory_order_relaxed)) {  // (typed letters are not hotkeys or fly keys meanwhile)
			(void)_cfg.s.hotkeys.Poll(keys, now);
			hookshot::SetFlyPaused(true);
			_escWasDown = keys.IsDown(kVkEscape);
			if (!_cameraOn) EndTakeName(false);
			return;
		}
		const bool bxWas = _bx.mode != 0;
		hookshot::SetFlyPaused(_cameraOn && _helpOpen);
		ucam::SetMenuKeys(_cameraOn && (_panelOpen || _helpOpen));  // the arrows drive the menu, not the universal camera's look
		if (_cameraOn && _panelOpen && !_helpOpen && !_bx.mode && !_seq.Active() && !_flow.Active() && !TiledActive()) MenuKeys();
		if (_cameraOn && _panelOpen && !_helpOpen && (OnStudioPage() || ActiveTabName() == "Studio")) StudioKeys();
		else if (_bx.mode) EndBlenderXform(true);
		const bool esc = keys.IsDown(kVkEscape);
		if (esc && !_escWasDown && !bxWas) {
			if (_camPathPlaying) StopCameraPath(true);
			else if (_helpOpen) { _helpOpen = false; _rebindAction.reset(); _rebind.Cancel(); UpdateInputBlock(); }
			else if (_openCell >= 0) _openCell = -1;
			else if (_focusPicking) SetFocusPicking(false);
			else if (_poseMode) SetPoseMode(false);
			else if (_panelOpen) SetPanelOpen(false);  // back to the viewfinder (its bottom line says which key opens the panel)
		}
		_escWasDown = esc;
		ucamvk::FlipVertical(_flipVertical);

		if (_cameraOn && _panelOpen && !_helpOpen && ActiveTabName() == "Studio" && !_bx.mode) {
			const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
			const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
			const bool zDown = ctrl && !shift && keys.IsDown('Z');
			const bool rDown = ctrl && !shift && keys.IsDown('Y');
			if (zDown && !_undoKeyDown) {
				if (!UndoScene()) Notify("Nothing to undo");
			}
			if (rDown && !_redoKeyDown) {
				if (!RedoScene()) Notify("Nothing to redo");
			}
			_undoKeyDown = zDown;
			_redoKeyDown = rDown;
		} else if (_cameraOn && _panelOpen && !_helpOpen && ActiveTabName() == "Lights" && !_bx.mode && !_durTyping) {
			const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
			const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
			const bool zDown = ctrl && !shift && keys.IsDown('Z');
			const bool rDown = ctrl && !shift && keys.IsDown('Y');
			if (zDown && !_undoKeyDown && !UndoLights()) Notify("Nothing to undo");
			if (rDown && !_redoKeyDown && !RedoLights()) Notify("Nothing to redo");
			_undoKeyDown = zDown;
			_redoKeyDown = rDown;
		} else if (TimelineShown() && !_helpOpen && !_bx.mode && !_durTyping && !_takeNaming.load() && GameHasFocus()) {
			// Replay tab: Ctrl+Z / Ctrl+Y undo, I / O set the In / Out range (Ctrl clears it), Delete removes the selected key
			const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
			const bool now6[8]{ keys.IsDown('I'), keys.IsDown('O'), keys.IsDown(VK_DELETE) || keys.IsDown(VK_BACK), ctrl && keys.IsDown('Z'), ctrl && keys.IsDown('Y'), ctrl,
				keys.IsDown(VK_HOME), keys.IsDown(VK_END) };
			const auto edge = [&](int i) { return now6[i] && !_tlKeyWas[i]; };
			// Home / End: the start / the end of the recording (the take, or the last key); playing on from the start if it was playing
			if (edge(6) || edge(7)) {
				const bool was = _tlPlaying;
				if (was) TlStop(false);
				double end = TlRangeEnd();
				if (_tlUseTake) if (const auto st = hookshot::WorldReplayStatus(); st.loaded && st.duration > 0) end = st.duration;
				TlApplyAt(edge(6) ? 0.0 : end, false);
				if (was && edge(6)) TlPlay();
			}
			if (!_tlPlaying) {
				if (edge(0)) TlSetRange(false, ctrl);
				if (edge(1)) TlSetRange(true, ctrl);
				if (edge(2)) {
					if (TlSelEase()) TlDeleteKey(), Notify("Key deleted");
				}
				if (edge(3)) {
					if (_tlUndo.empty()) Notify("Nothing to undo");
					else _tlRedo.push_back(_tl), _tl = _tlUndo.back(), _tlUndo.pop_back(), _tlKey = -1, Notify("Undone");
				}
				if (edge(4)) {
					if (_tlRedo.empty()) Notify("Nothing to redo");
					else _tlUndo.push_back(_tl), _tl = _tlRedo.back(), _tlRedo.pop_back(), _tlKey = -1, Notify("Redone");
				}
			}
			for (int i = 0; i < 8; ++i) _tlKeyWas[i] = now6[i];
			_undoKeyDown = _redoKeyDown = false;
		} else {
			_undoKeyDown = _redoKeyDown = false;
		}
		for (Action a : _cfg.s.hotkeys.Poll(keys, now)) {
			if (_helpOpen && a != Action::Help && a != Action::ToggleCamera) continue;  // don't fire hotkeys while the Keys window is open
			if (GetActionInfo(a).cameraOnly && !_cameraOn) continue;
			RunAction(a);
		}
	}

	void Photomode::RunAction(Action a)
	{
		const auto needs = [this](std::uint32_t cap, const char* what) {
			if (_adapter.Has(cap)) return true;
			if (emu::Active()) Notify(std::format("{}: use the emulator's own pause here (OpenGL/D3D9 can't present while it's paused)", what), true);
			else Notify(std::format("{} needs an engine/game adapter (none loaded)", what), true);
			return false;
		};
		switch (a) {
		case Action::ToggleCamera:
			SetCameraOn(!_cameraOn);
			break;
		case Action::TogglePanel:  // Tab: the settings panel, open / closed (as in the camera mod)
			SetPanelOpen(!_panelOpen);
			_clean = false;
			_openCell = -1;
			_keyRow = -1;
			break;
		case Action::CleanView:
			if (_adapter.CanPoseOnScreen() && _cfg.s.hotkeys.Get(Action::CleanView) == _cfg.s.hotkeys.Get(Action::PoseMode)) break;
			_clean = !_clean;
			if (!_clean && _cleanPanelWas) SetPanelOpen(true), _cleanPanelWas = false;  // (back as it was)
			if (_clean) {
				_cleanPanelWas = _panelOpen;
				if (_bx.mode) EndBlenderXform(true);
				if (_poseMode) SetPoseMode(false);
				if (_focusPicking) SetFocusPicking(false);
				_helpOpen = false;
				_wlDrag = {};
				_lwDrag = -1;
				SetPanelOpen(false);
			}
			break;
		case Action::PoseMode:
			if (!_adapter.CanPoseOnScreen()) Notify("Pose Mode needs an engine adapter with bone editing", true);
			else SetPoseMode(!_poseMode);
			break;
		case Action::Help:
			_helpOpen = !_helpOpen;
			if (!_helpOpen) { _rebindAction.reset(); _rebind.Cancel(); }
			UpdateInputBlock();
			break;
		case Action::PreviewBlur:
			_otherBlurOff = !_otherBlurOff;
			Notify(_otherBlurOff ? "Blur off in the preview (photos keep it; B turns it back on)" : "Blur shown in the preview");
			break;
		case Action::RecordGameplay:
			ToggleGameplayRecording();
			break;
		case Action::SnapLight: {  // the selected light (else the last one) snaps to / lets go of the camera; with no light, a new one is added snapped
			if (_wl.empty() && !AddWorldLight(_wlAddType)) break;
			if (_wlSel < 0 || _wlSel >= static_cast<int>(_wl.size())) _wlSel = static_cast<int>(_wl.size()) - 1;
			const bool on = !_wl[static_cast<std::size_t>(_wlSel)].follow;
			SetWorldLightFollow(_wlSel, on);
			Notify(std::format("Light {} {}", _wlSel + 1, on ? "snapped to the camera" : "left where it is"));
			break;
		}
		case Action::AddLight:
			if (_adapter.CanStudio()) StudioAdd(std::clamp(_sAddType, 0, 4));
			else AddWorldLight(_wlAddType);  // a screen light placed in the world (the Lights tab edits it)
			break;
		case Action::LightMarkers:
			_sMarkers = !_sMarkers;
			Notify(_sMarkers ? "Light lines shown" : "Light lines hidden");
			MarkDirty();
			break;
		case Action::FocusPick:
			_clean = false;
			if (_panelOpen) {
				// with the menu open (Lights, Studio and the other pages where a click selects things): focus where the pointer is
				float mx, my;
				{
					std::scoped_lock l(_mouseLock);
					mx = _mouseX, my = _mouseY;
				}
				if (_view.w > 1 && _view.h > 1 && mx >= _view.x && mx <= _view.x + _view.w && my >= _view.y && my <= _view.y + _view.h) {
					SetFocusPoint((mx - _view.x) / _view.w, (my - _view.y) / _view.h);
					Notify("Focus set at the pointer");
				} else Notify("Point at the scene, then press the focus key", true);
				break;
			}
			SetFocusPicking(!_focusPicking);
			break;
		case Action::TakePhoto:
			Shoot();
			break;
		case Action::ToggleFreeze:
			if (needs(PM_CAP_FREEZE, "Freezing time")) {
				const bool f = !TimeFrozen();
				FreezeTime(f);
				Notify(f ? "Time frozen" : "Time running");
			}
			break;
		case Action::StepFrame:
			if (needs(PM_CAP_STEP, "Frame stepping") && _adapter.IsFrozen() && !_adapter.IsStepping())
				_adapter.StepGameTime(static_cast<float>(_cfg.s.stepSeconds));
			break;
		case Action::ToggleFreeCamera:
			if (needs(PM_CAP_FREECAM, "The floating camera")) {
				const bool on = !_adapter.IsFreeCamera();
				_adapter.SetFreeCamera(on);
				Notify(on ? "Floating camera" : "Camera back on the player");
			}
			break;
		case Action::ToggleHud:
			if (needs(PM_CAP_HUD, "Hiding the HUD")) _adapter.SetHudVisible(!_adapter.IsHudVisible());
			break;
		case Action::ToggleSlowMotion:
			if (needs(PM_CAP_TIMESCALE, "Slow motion")) {
				_slowMotion = !_slowMotion;
				ApplyTimeScale();
			}
			break;
		case Action::TimeSlower:
		case Action::TimeFaster:
		case Action::TimeReset:
			if (needs(PM_CAP_TIMESCALE, "Time scale")) {
				const double step = std::max(1.01, _cfg.s.timeScaleStep);
				_baseTimeScale = a == Action::TimeReset ? 1.0 : a == Action::TimeSlower ? _baseTimeScale / step : _baseTimeScale * step;
				_baseTimeScale = std::clamp(_baseTimeScale, 1.0 / 64.0, 8.0);
				if (a == Action::TimeReset) _slowMotion = false;
				ApplyTimeScale();
			}
			break;
		case Action::Hotsample:
			SetHotsample(_hotsampleIndex ? 0 : _lastHotsample);
			break;
		case Action::ZoomIn:
		case Action::ZoomOut:
			Zoom(a == Action::ZoomIn ? 1 : -1);
			break;
		default:
			break;
		}
	}

	void Photomode::SetCameraOn(bool on)
	{
		if (on == _cameraOn) return;
		_cameraOn = on;
		const bool keepFgOnOpen = _keepFrameGen || (_fgFilmOn != 0 && !TimeFrozen() && !_freezeOnOpen && !_view.rot);
		hookshot::SetFrameGen(!on || keepFgOnOpen);  // (keep Frame Gen on seamlessly when Smooth Motion is enabled and time is running)
		if (!on) hookshot::SetPhotoCapture(false);
		hookshot::SetFarBlur(!on);   // (the game's own distance blur: far things stay sharp while the camera is up)
		hookshot::SetGodMode(on);    // (no damage while taking photos: night skeletons, hostile areas)
		if (on) {
			_openDayTimeSec = 0.0;
			_openDayTimeValid = hookshot::ClockSeconds(_openDayTimeSec);
			if (_takeNamePending) BeginTakeName();
			_dayTimeChanged = false;
			// the time of day stops while the camera is up (the user 2026-12-06: "when we enter photomode lets make it so daytime
			// stops advancing automatically"): Hold Daytime starts On, and can be switched off on the Time / Weather page
			_holdDayPending = true;
			AutoRig(true);
			{  // (once: how this game draws a frame on Vulkan, for the HUD filter)
				static bool dumped = false;
				if (!dumped) vkdepth::DumpPasses();
				dumped = true;
			}
			if (CamOurs() && _adapter.Has(PM_CAP_HUD) && _adapter.IsHudVisible()) {
				_adapter.SetHudVisible(false);  // a camera session hides the game HUD, like the mod
				_hudHiddenByCamera = true;
			}
			_meterCountdown = 0;
			// without FOV control the lens starts at the game's own view (no crop); zooming in from there crops
			if (!_adapter.Has(PM_CAP_FOV) && _gameFov >= 0) {
						const auto  sensors = SensorFormats();
				const auto& s = sensors[static_cast<std::size_t>(std::clamp(_cs.sensor, 0, static_cast<int>(sensors.size()) - 1))];
				_cs.focalMm = std::round(FocalForHorizontalFov(s.widthMm, _gameFov > 0 ? GameFovDeg(_gameFov) : 90.0) * 10.0) / 10.0;
			}
			ApplyFov();
			_clean = false;  // the viewfinder (readout + keys along the bottom); Tab opens the settings panel, as in the camera mod
		} else {
			if (_camPathPlaying) StopCameraPath(false);
			_panelOpen = false;
			_helpOpen = false;
			_rebindAction.reset();
			_rebind.Cancel();
			hookshot::SetFlyPaused(false);
			_maskDrawing = _maskDragging = false;
			if (!_doubleFirst.Count()) _doubleExposure = false;
			_afNotifyPending = false;
			_wl.clear();
			hookshot::SetNativeSpots({});
			_sceneActors.clear();
			_sceneUndo.clear();
			_sceneRedo.clear();
			_sceneLastSnap.clear();
			_sceneSnapInit = false;
			_wlUndo.clear();
			_wlRedo.clear();
			_wlLastSnap.clear();
			_wlSnapInit = false;
			_sceneEditing = false;
			_sceneActorSel = 0;
			_sceneDrag.reset();
			_sceneJointDrag.reset();
			_sceneSliderOrigin.reset();
			_sceneSliderPreview.reset();
			_sceneJointEditing = false;
			_sceneJointSel = -1;
			_backdrop = 0;
			_backdropStyle = _backdropEdge = 1;
			_backdropOffset = 2;
			_backdropWallInit = false;  // the next session's backdrop is placed afresh, not where the last one stood
			_studioPropDrag = 0;
			_editorEnabled = true;      // SHOW EDIT Off is a before / after look, not a setting to carry over
			_timeTyping.store(false, std::memory_order_relaxed);
			_durTyping.store(false, std::memory_order_relaxed);
			_focusTrackMode = 0;
			_focusTargetValid = _focusRetarget = false;
			_focusTrackDistM = 0.0F;
			_tlFocusOv = {};
			{
				std::scoped_lock l(_timeTypeLock);
				_timeTypeStr.clear();
			}
			_dayMinute = -1;
			_hidePlayer = false;
			hookshot::SetHidePlayer(false);
			_hideMonsters = _hideNpcs = _hideAnimals = false;
			SendHideWorld();
			hookshot::SetSceneActors({});  // (the game's own Link goes back where he stood: HookshotAdapter's live slot)
			// the Player entry is not kept: next time he is taken from where the game has him
			if (std::erase_if(_sceneActors, [](const hookshot::SceneActor& a) { return a.livePlayer || a.liveActor; })) {
				_sceneActorSel = std::clamp(_sceneActorSel, 0, std::max(0, static_cast<int>(_sceneActors.size()) - 1));
				_sceneEditing = false;
			}
			_wlSel = -1;
			_wlDrag = {};
			_lwDrag = -1;
			_dayHour = -1;
			_draggingDayHour = false;
			_holdDayPending = false;
			hookshot::SetDaytimeHeld(false);
			if (_gameWeather != 0) {  // the game's own weather comes back (it blends over a few seconds)
				_gameWeather = 0;
				hookshot::SetGameWeather({});
			}
			_focusPicking = false;
			_openCell = -1;
			AutoRig(false);
			if (_hudHiddenByCamera) _adapter.SetHudVisible(true);
			_hudHiddenByCamera = false;
			_adapter.SetHorizontalFov(0.0F);  // the game's own FOV again
			_sentHfov = -1.0F;
			_adapter.SetViewRoll(0.0F);  // and its view upright
			_sentViewRoll = 0.0F;
			_poseMode = false;
			_dragging = false;
			if (_charOff[0] || _charOff[1] || _charOff[2] || _charOff[3]) _adapter.ResetPoseTarget();  // moved characters go back
			for (int& v : _charOff) v = 0;
			EndBlenderXform(true);
			if (_boneEdit) SetBoneEdit(false);  // custom pose and pose last for the camera session
			if (_poseIndex >= 0) {
				_poseIndex = -1;
				ApplyPose();
			}
		}
		UpdateInputBlock();
	}

	// Opening the camera is one step: time stops and the camera comes off the player, wherever the game allows it
	// (an engine adapter, or photomode's universal clock and camera). Closing it puts back what it changed.
	void Photomode::AutoRig(bool on)
	{
		if (emu::Active()) return;  // emulators pause themselves
		if (on && !CamOurs()) {  // Game's camera control: nothing frozen, nothing floating, the game's keys untouched; only the shader patch is made ready
			if (!_adapter.Native(PM_CAP_FREECAM) && !ucam::Enabled() && _cfg.Value("universal", "universal_camera." + ExeKey()).value_or("") != "Off") ucam::Enable(true);  // (not where it was switched off for this game)
			return;
		}
		if (on) {
			if (!_adapter.Native(PM_CAP_FREEZE) && !timehook::Enabled()) timehook::Enable(true);
			if (!_adapter.Native(PM_CAP_HUD) && !hud::Enabled()) hud::Enable(true);
			if (!_adapter.Native(PM_CAP_FREECAM) && !ucam::Enabled()) ucam::Enable(true);  // (works where the game started with photomode loaded)
			if (_freezeOnOpen && _adapter.Has(PM_CAP_FREEZE) && !_adapter.IsFrozen()) {  // (else the Freeze key, F2 by default)
				_adapter.SetFrozen(true);
				_frozenByCamera = true;
			}
			if (_adapter.Has(PM_CAP_FREECAM) && !_adapter.IsFreeCamera()) {
				_adapter.SetFreeCamera(true);
				_floatByCamera = true;
			}
		} else {
			if (_floatByCamera) _adapter.SetFreeCamera(false);
			if (_frozenByCamera) _adapter.SetFrozen(false);
			_floatByCamera = _frozenByCamera = false;
		}
	}

	// Camera range, like Cyberpunk's photo mode: the floating camera stays within a few metres of where it started (the
	// player is right there). Works for every camera photomode can read and place: engine adapters and the universal one.
	void Photomode::UpdateCameraRange()
	{
		const bool floating = _cameraOn && _adapter.IsFreeCamera() && _adapter.Has(PM_CAP_CAMERA_READ) && _adapter.Has(PM_CAP_CAMERA_WRITE);
		PmCameraPose p{};
		if (!floating || !_adapter.GetCamera(p)) {
			_rangeSet = false;
			_rangeFrames = 0;
			return;
		}
		// the origin: where the floating camera is once it has settled (an engine adapter starts its free camera a frame
		// or more after it is asked to, and reports the game camera until then)
		if (!_rangeSet) {
			if (p.position[0] == 0 && p.position[1] == 0 && p.position[2] == 0) return;
			if (++_rangeFrames < 15) return;
			for (int i = 0; i < 3; ++i) _rangeOrigin[i] = p.position[i];
			_rangeSet = true;
			_rangeWarned = false;
			log::Info("camera range: origin ({:.1f}, {:.1f}, {:.1f}), {} units/m", p.position[0], p.position[1], p.position[2], p.unitsPerMeter);
			return;
		}
		static constexpr double kMetres[] = { 5, 10, 15, 30, 0 };
		const double upm = p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
		const double r = kMetres[std::clamp(_rangeIndex, 0, 4)] * upm;
		if (r <= 0 || _seq.Active()) return;  // no limit, or a stepped exposure is moving the camera on purpose
		double d[3], len = 0;
		for (int i = 0; i < 3; ++i) d[i] = p.position[i] - _rangeOrigin[i], len += d[i] * d[i];
		len = std::sqrt(len);
		if (len <= r * 1.002) {  // (slack: a camera put back exactly on the edge must not count as outside next frame)
			_rangeClamps = 0;
			return;
		}
		// far outside for half a second (not just pushing against the edge): the camera was moved some other way (a
		// teleport, a new level): start over there
		if (len > r * 2.0 ? ++_rangeClamps > 30 : (_rangeClamps = 0, false)) {
			for (int i = 0; i < 3; ++i) _rangeOrigin[i] = p.position[i];
			_rangeClamps = 0;
			log::Info("camera range: the camera stayed outside the range; new origin ({:.1f}, {:.1f}, {:.1f})", p.position[0], p.position[1], p.position[2]);
			return;
		}
		for (int i = 0; i < 3; ++i) p.position[i] = static_cast<float>(_rangeOrigin[i] + d[i] * r * 0.998 / len);
		_adapter.SetCamera(p);
		if (!_rangeWarned) {
			log::Info("camera range: kept within {:.0f} units of the origin (was {:.0f})", r, len);
			_rangeWarned = true;
			Notify(std::format("Camera range {:.0f} m (Camera page: Cam Range)", r / upm));
		}
	}

	// No flying through the ground or walls. Photomode has no access to a game's collision, but it has the picture's
	// depth: the nearest thing in view (an 8x8 grid of depths) may not come closer than 30 cm. A move that brings it
	// closer than that is undone (the camera keeps its direction); moving away is always allowed. What is out of view
	// (the ground straight below a level camera) only stops the camera once it comes into view, just above it.
	void Photomode::SetCamPathPoint(int index)
	{
		if (index < 0 || index >= kMaxCamPathPoints) return;
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) {
			Notify("Camera position unavailable");
			return;
		}
		if (index >= static_cast<int>(_camPath.size())) _camPath.resize(static_cast<std::size_t>(index) + 1);
		auto& pt = _camPath[static_cast<std::size_t>(index)];
		pt.pose = cp;
		pt.valid = true;
		_camPathUseCam = true;
		Notify(std::format("Camera Point {} set", static_cast<char>('A' + index)));
	}

	void Photomode::JumpCamPathPoint(int index)
	{
		if (index < 0 || index >= static_cast<int>(_camPath.size())) return;
		const auto& pt = _camPath[static_cast<std::size_t>(index)];
		if (!pt.valid) return;
		if (!_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
		StopLiveDof();  // (the lens run would put its own base pose back)
		_adapter.SetCamera(pt.pose);
		_colValid = _colFloorValid = false;  // a jump, not a flight: the collision measures again from here
		hookshot::SetFloorLimit(false, 0.0);
		Notify(std::format("Moved to Point {}", static_cast<char>('A' + index)));
	}

	void Photomode::SetZoomPathPoint(int index)
	{
		if (index < 0 || index >= kMaxCamPathPoints) return;
		if (index >= static_cast<int>(_zoomPath.size())) _zoomPath.resize(static_cast<std::size_t>(index) + 1);
		auto& pt = _zoomPath[static_cast<std::size_t>(index)];
		pt.value = std::clamp(_cs.focalMm, 14.0, 600.0);
		pt.valid = true;
		_camPathUseZoom = true;
		Notify(std::format("Zoom {} set ({:.0f} mm)", static_cast<char>('A' + index), pt.value));
	}

	void Photomode::JumpZoomPathPoint(int index)
	{
		if (index < 0 || index >= static_cast<int>(_zoomPath.size())) return;
		const auto& pt = _zoomPath[static_cast<std::size_t>(index)];
		if (!pt.valid) return;
		_cs.focalMm = std::clamp(pt.value, 14.0, 600.0);
		ApplyFov();
		Notify(std::format("Zoom set to {} ({:.0f} mm)", static_cast<char>('A' + index), pt.value));
	}

	void Photomode::SetFocusPathPoint(int index)
	{
		if (index < 0 || index >= kMaxCamPathPoints) return;
		double distM = 0.0;
		if (_afMode) {
			if (_afLockM > 0.0F) {
				distM = static_cast<double>(_afLockM);
			} else {
				PmCameraPose cp{};
				const double upm = (_adapter.GetCamera(cp) && cp.unitsPerMeter > 0.0F) ? static_cast<double>(cp.unitsPerMeter) : 1.0;
				const float units = AfDistance();
				if (units > 0.0F) distM = static_cast<double>(units) / upm;
			}
		} else {
			const double m = cam::kFocusM[static_cast<std::size_t>(std::clamp(_cs.focus, 0, static_cast<int>(cam::kFocusM.size()) - 1))];
			distM = m > 0.0 ? m : 200.0;
		}
		if (!(distM > 0.05)) {
			Notify("No focus distance measured yet (aim or click to focus first)");
			return;
		}
		distM = std::clamp(distM, 0.15, 250.0);
		if (index >= static_cast<int>(_focusPath.size())) _focusPath.resize(static_cast<std::size_t>(index) + 1);
		auto& pt = _focusPath[static_cast<std::size_t>(index)];
		pt.value = distM;
		pt.valid = true;
		_camPathUseFocus = true;
		Notify(std::format("Focus {} set ({:.2f} m)", static_cast<char>('A' + index), pt.value));
	}

	void Photomode::JumpFocusPathPoint(int index)
	{
		if (index < 0 || index >= static_cast<int>(_focusPath.size())) return;
		const auto& pt = _focusPath[static_cast<std::size_t>(index)];
		if (!pt.valid) return;
		if (_afMode) {
			_afLockM = static_cast<float>(std::clamp(pt.value, 0.15, 250.0));
			PmCameraPose cp{};
			if (_adapter.GetCamera(cp)) _afLockPose = cp;
			_afLockU = _cs.focusU, _afLockV = _cs.focusV;
		} else {
			int best = 0;
			double bestDiff = 1e9;
			for (int k = 0; k < static_cast<int>(cam::kFocusM.size()); ++k) {
				const double km = cam::kFocusM[static_cast<std::size_t>(k)] > 0.0 ? cam::kFocusM[static_cast<std::size_t>(k)] : 200.0;
				const double d = std::abs(km - pt.value);
				if (d < bestDiff) bestDiff = d, best = k;
			}
			_cs.focus = best;
		}
		Notify(std::format("Focus set to {} ({:.2f} m)", static_cast<char>('A' + index), pt.value));
	}

	int Photomode::CamPathSegmentCount() const
	{
		auto countValid = [](const auto& vec) {
			int n = 0;
			for (const auto& pt : vec) if (pt.valid) ++n;
			return n;
		};
		int maxPts = 0;
		if (_camPathUseCam) maxPts = std::max(maxPts, countValid(_camPath));
		if (_camPathUseZoom) maxPts = std::max(maxPts, countValid(_zoomPath));
		if (_camPathUseFocus) maxPts = std::max(maxPts, countValid(_focusPath));
		if (maxPts < 2) maxPts = std::max<int>(2, static_cast<int>(_camPath.size()));
		return std::clamp(maxPts - 1, 1, kMaxCamPathPoints - 1);
	}

	namespace
	{
		// Per Segment timing. The menu shows one duration between point slot i and slot i + 1 (segs[i]); playback walks only
		// the points that are set. A leg between two set points therefore lasts the sum of the durations shown between
		// them, so an unset slot in the middle can't pair a leg with another leg's duration. Returns the number of legs.
		constexpr std::size_t kPathLegCap = 16;
		template <class V, std::size_t N>
		int PathLegSeconds(const V& pts, const std::array<float, N>& segs, std::array<double, kPathLegCap>& out)
		{
			int legs = 0, prev = -1;
			for (int i = 0; i < static_cast<int>(pts.size()) && i <= static_cast<int>(N); ++i) {
				if (!pts[static_cast<std::size_t>(i)].valid) continue;
				if (prev >= 0 && legs < static_cast<int>(kPathLegCap)) {
					double s = 0.0;
					for (int k = prev; k < i; ++k) s += std::max(0.1, static_cast<double>(segs[static_cast<std::size_t>(k)]));
					out[static_cast<std::size_t>(legs++)] = s;
				}
				prev = i;
			}
			return legs;
		}
		// the legs of the path that is playing (taken when it starts, like the points themselves)
		std::array<double, kPathLegCap> s_camLegs{}, s_zoomLegs{}, s_focusLegs{};
		int                             s_camLegN = 0, s_zoomLegN = 0, s_focusLegN = 0;
		double                          s_legTotal = 0.0;  // the longest track's sum
	}

	double Photomode::CamPathTotalSeconds() const
	{
		if (_camPathTiming == 0) return std::max(0.1, static_cast<double>(_camPathSec));
		auto trackSum = [](const auto& vec, const std::array<float, kMaxCamPathPoints - 1>& segs) {
			std::array<double, kPathLegCap> legs{};
			const int n = PathLegSeconds(vec, segs, legs);
			double s = 0.0;
			for (int k = 0; k < n; ++k) s += legs[static_cast<std::size_t>(k)];
			return s;
		};
		double best = 0.0;
		if (_camPathUseCam) best = std::max(best, trackSum(_camPath, _camPathSegSec));
		if (_camPathUseZoom) best = std::max(best, trackSum(_zoomPath, _zoomPathSegSec));
		if (_camPathUseFocus) best = std::max(best, trackSum(_focusPath, _focusPathSegSec));
		if (!(best > 0.0)) {
			const int segs = CamPathSegmentCount();
			for (int k = 0; k < segs; ++k) best += std::max(0.1, static_cast<double>(_camPathSegSec[static_cast<std::size_t>(k)]));
		}
		return std::max(0.1, best);
	}

	void Photomode::StartCameraPath()
	{
		if (!_cameraOn) return;
		_durTyping.store(false, std::memory_order_relaxed);
		_camPathActive.clear();
		_zoomPathActive.clear();
		_focusPathActive.clear();
		if (_camPathUseCam)
			for (const auto& pt : _camPath)
				if (pt.valid) _camPathActive.push_back(pt);
		if (_camPathUseZoom)
			for (const auto& pt : _zoomPath)
				if (pt.valid) _zoomPathActive.push_back(pt);
		if (_camPathUseFocus)
			for (const auto& pt : _focusPath)
				if (pt.valid) _focusPathActive.push_back(pt);
		if (_camPathActive.size() < 2) _camPathActive.clear();
		if (_zoomPathActive.size() < 2) _zoomPathActive.clear();
		if (_focusPathActive.size() < 2) _focusPathActive.clear();
		if (_camPathActive.empty() && _zoomPathActive.empty() && _focusPathActive.empty()) {
			Notify("Set at least 2 points in Camera, Zoom, or Focus first");
			return;
		}
		// Unwrap yaw & roll along the camera path so every transition takes the shortest rotational arc
		for (std::size_t i = 1; i < _camPathActive.size(); ++i) {
			const auto& prev = _camPathActive[i - 1].pose;
			auto& cur = _camPathActive[i].pose;
			cur.yaw = prev.yaw + static_cast<float>(std::remainder(static_cast<double>(cur.yaw - prev.yaw), 360.0));
			cur.roll = prev.roll + static_cast<float>(std::remainder(static_cast<double>(cur.roll - prev.roll), 360.0));
		}
		// The frozen lens run is not updated while a path plays: left on, its held / accumulated picture would stay on screen
		// for the whole glide and the weather would stay anchored to its old base pose.
		StopLiveDof();
		static_assert(kMaxCamPathPoints - 1 <= static_cast<int>(kPathLegCap));
		s_camLegN = _camPathActive.empty() ? 0 : PathLegSeconds(_camPath, _camPathSegSec, s_camLegs);
		s_zoomLegN = _zoomPathActive.empty() ? 0 : PathLegSeconds(_zoomPath, _zoomPathSegSec, s_zoomLegs);
		s_focusLegN = _focusPathActive.empty() ? 0 : PathLegSeconds(_focusPath, _focusPathSegSec, s_focusLegs);
		s_legTotal = 0.0;
		const auto legSum = [](const std::array<double, kPathLegCap>& legs, int n) {
			double s = 0.0;
			for (int k = 0; k < n; ++k) s += legs[static_cast<std::size_t>(k)];
			return s;
		};
		s_legTotal = std::max({ legSum(s_camLegs, s_camLegN), legSum(s_zoomLegs, s_zoomLegN), legSum(s_focusLegs, s_focusLegN) });
		if (!_camPathActive.empty() && !_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
		LARGE_INTEGER nowQpc{};
		QueryPerformanceCounter(&nowQpc);
		_camPathStartQpc = nowQpc.QuadPart;
		_camPathElapsed = 0.0;
		_camPathPlaying = true;
		_camPathWasClean = _clean;
		// Record: the move goes into a video file. The menus are always hidden for it (the file holds what is on screen).
		_camPathHideUiWas = _camPathHideUi;
		_recFromPath = _camPathRecord && StartRecording(L"motion");
		_replayFromPath = _replayWithMove && _replayState == 0 && _replaySel >= 0 && StartReplay();
		if (_recFromPath) _camPathHideUi = true;
		_camPathEscPrev = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
		_camPathSpacePrev = (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
		_camPathFocusM = !_focusPathActive.empty() ? static_cast<float>(std::clamp(_focusPathActive[0].value, 0.15, 250.0)) : 0.0F;
		if (_camPathHideUi) {
			_clean = true;
			if (_hwnd) PostMessageW(_hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
		// Any path (zoom-only and focus-only too) holds the fly keys and the mouse look: Space stops the playback and is
		// also "fly up", so a path without a camera track used to fly the camera away while it played.
		hookshot::SetFloorLimit(false, 0.0);
		hookshot::SetCameraPathActive(true);
		if (!_camPathActive.empty()) _adapter.SetCamera(_camPathActive[0].pose);
		if (!_zoomPathActive.empty()) {
			_cs.focalMm = std::clamp(_zoomPathActive[0].value, 14.0, 600.0);
			ApplyFov();
		}
		log::Info("campath: started (cam {}, zoom {}, focus {}, timing {}, total {:.1f}s, ease {}, mode {}, hideUi {})",
			_camPathActive.size(), _zoomPathActive.size(), _focusPathActive.size(), _camPathTiming, CamPathTotalSeconds(), _camPathEase, _camPathMode, _camPathHideUi);
	}

	void Photomode::StopCameraPath(bool notify)
	{
		if (!_camPathPlaying) return;
		if (_tlPlaying) {  // (Esc / camera off while the timeline plays: the take holds where it is)
			_tlPlaying = false;
			if (_tlExporting) _tlExporting = false, _tlEnd = _tlEndWas;
			if (_tlUseTake && hookshot::WorldReplayStatus().state == 2) hookshot::WorldReplayPause(true);
		}
		if (_camPathFocusM > 0.0F && _afMode) {
			_afLockM = _camPathFocusM;
			PmCameraPose cp{};
			if (_adapter.GetCamera(cp)) _afLockPose = cp;
			_afLockU = _cs.focusU, _afLockV = _cs.focusV;
		}
		_camPathFocusM = 0.0F;
		_camPathPlaying = false;
		if (_replayFromPath) StopReplay(false);
		_replayFromPath = false;
		hookshot::SetCameraPathActive(false);
		_colValid = _colFloorValid = false;  // the camera is somewhere else now: the collision measures again from here
		hookshot::SetFloorLimit(false, 0.0);
		if (_camPathHideUi) {
			_clean = _camPathWasClean;
			if (_hwnd) PostMessageW(_hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
		_camPathHideUi = _camPathHideUiWas;
		if (_recFromPath) StopRecording();
		_recFromPath = false;
		if (notify) Notify("Camera motion stopped");
		log::Info("campath: stopped at {:.2f}s", _camPathElapsed);
	}

	bool Photomode::StartRecording(const std::wstring& tag)
	{
		if (_rec) {
			Notify(_rec->Finished() ? "The last video is still being closed" : "Already recording", true);
			return false;
		}
		if (!_renderer || std::string_view(_renderer->Api()) != "Vulkan") {
			Notify("Video recording works in Hookshot / Longshot (Vulkan) only", true);
			return false;
		}
		auto path = MakeCapturePath(_cfg.OutputDir(), _exeStem, tag);
		path.replace_extension(L".mp4");
		std::string err;
		// the video is the framing aspect's part of the picture, not the screen with bars (even sizes: H.264 needs them)
		auto crop = cam::CropRect(static_cast<int>(_bbWidth), static_cast<int>(_bbHeight), _cs.aspect);
		if (crop.w <= 0 || crop.h <= 0) crop = { 0, 0, static_cast<int>(_bbWidth), static_cast<int>(_bbHeight) };
		crop.w &= ~1, crop.h &= ~1;
		_renderer->SetRecordCrop(crop.x, crop.y, crop.w, crop.h);
		_rec = rec::Recorder::Start(path, _recFps, _recAudio, static_cast<std::uint32_t>(crop.w), static_cast<std::uint32_t>(crop.h), err, _recSystemAudio);
		_recArmMs = GetTickCount64();
		if (!_rec) {
			Notify("Video recording could not start: " + err, true);
			log::Info("record: could not start: {}", err);
			return false;
		}
		return true;
	}

	void Photomode::StopRecording()
	{
		if (_rec) _rec->Stop();  // (the file is closed in the background: UpdateRecording reports it)
	}

	// ---- Replay (Motion tab): the world recorded and drawn again (hookshot::WorldReplay*) -------------------------------
	// F11 (or GAMEPLAY) records every character, monster, Link and his gear as the game draws them, with the game's sound;
	// Play Take draws the take again with the live game while the camera flies freely (2026-12-04, the user: "all characters,
	// NPCs, monsters ... the entire world really, to be able to replay properly").
	bool Photomode::ReplayAvailable() const
	{
		return hookshot::IsLongshot();
	}
	void Photomode::ReplayStep(bool) {}  // (the input-recording replay's 60 lock: not needed by the world replay)
	void Photomode::RefreshReplayTakes()
	{
		const std::filesystem::path keep = _replaySel >= 0 && static_cast<std::size_t>(_replaySel) < _replayTakes.size() ? _replayTakes[static_cast<std::size_t>(_replaySel)] : std::filesystem::path();
		_replayTakes.clear();
		std::error_code ec;
		for (std::filesystem::directory_iterator it(_dllDir / L"replays", ec), end; !ec && it != end; it.increment(ec))
			if (it->is_regular_file(ec) && it->path().extension() == L".pmworld") _replayTakes.push_back(it->path());
		std::sort(_replayTakes.begin(), _replayTakes.end(), [](const auto& a, const auto& b) { return a.filename() > b.filename(); });
		_replaySel = _replayTakes.empty() ? -1 : 0;
		for (std::size_t i = 0; i < _replayTakes.size(); ++i)
			if (_replayTakes[i] == keep) _replaySel = static_cast<int>(i);
	}
	void Photomode::BeginTakeName()
	{
		_takeNamePending = false;
		if (_takeNameFile.empty() || !std::filesystem::exists(_takeNameFile)) return;
		{
			std::scoped_lock l(_durTypeLock);
			_takeNameStr.clear();
		}
		_takeNaming = true;
	}
	void Photomode::EndTakeName(bool a_save)
	{
		if (!_takeNaming.exchange(false)) return;
		std::string name;
		{
			std::scoped_lock l(_durTypeLock);
			name = _takeNameStr;
		}
		while (!name.empty() && (name.back() == ' ' || name.back() == '.')) name.pop_back();
		while (!name.empty() && name.front() == ' ') name.erase(name.begin());
		if (!a_save || name.empty()) return;
		const auto dir = _takeNameFile.parent_path();
		auto to = dir / (Widen(name) + L".pmworld");
		for (int k = 2; std::filesystem::exists(to) && k < 100; ++k) to = dir / (Widen(std::format("{} ({})", name, k)) + L".pmworld");
		if (hookshot::WorldReplayStatus().state == 2) StopReplay(false);
		hookshot::WorldReplayClose();  // (the take just saved is open: Windows refuses to rename a mapped file)
		rec::TakeAudioOff();
		std::error_code ec;
		std::filesystem::rename(_takeNameFile, to, ec);
		if (ec) { Notify("The take could not be renamed", true); log::Info("replay: rename failed: {}", ec.message()); return; }
		auto wavFrom = _takeNameFile, wavTo = to;
		wavFrom.replace_extension(L".wav"), wavTo.replace_extension(L".wav");
		std::filesystem::rename(wavFrom, wavTo, ec);
		wavFrom.replace_extension(L".emits"), wavTo.replace_extension(L".emits");
		std::filesystem::rename(wavFrom, wavTo, ec);
		wavFrom.replace_extension(L".map"), wavTo.replace_extension(L".map");
		std::filesystem::rename(wavFrom, wavTo, ec);
		log::Info("replay: take named '{}'", Narrow(to.wstring()));
		_takeNameFile = to;
		RefreshReplayTakes();
		for (std::size_t i = 0; i < _replayTakes.size(); ++i)
			if (_replayTakes[i] == to) _replaySel = static_cast<int>(i);
		Notify(std::format("Take named \"{}\"", Narrow(to.stem().wstring())));
	}
	void Photomode::ToggleGameplayRecording()
	{
		if (!ReplayAvailable()) { Notify("Gameplay recording needs Longshot", true); return; }
		const auto st = hookshot::WorldReplayStatus();
		if (st.state == 1) {
			hookshot::WorldReplayStopRecording();
			const auto sound = rec::TakeAudioStop();
			_replayState = 0;
			RefreshReplayTakes();
			for (std::size_t i = 0; i < _replayTakes.size(); ++i)
				if (_replayTakes[i] == _replayRecFile) _replaySel = static_cast<int>(i);
			const auto after = hookshot::WorldReplayStatus();
			log::Info("replay: take saved '{}' ({:.1f} s, {} skeletons, sound {:.1f} MB)", Narrow(_replayRecFile.wstring()), after.duration, after.tracks, static_cast<double>(sound) / 1048576.0);
			Notify(std::format("Take saved: {:.1f} s (the Replay tab plays it)", after.duration));
			_takeNameFile = _replayRecFile;  // (the user 2026-12-04: "pops up a window where we can name the take")
			if (_cameraOn) BeginTakeName();
			else _takeNamePending = true;
			return;
		}
		if (st.state == 2) StopReplay(false);
		if (TimeFrozen()) FreezeTime(false);  // (a take is the game running)
		std::error_code ec;
		std::filesystem::create_directories(_dllDir / L"replays", ec);
		SYSTEMTIME t{};
		GetLocalTime(&t);
		_replayRecFile = _dllDir / L"replays" / std::format(L"take_{:04}{:02}{:02}_{:02}{:02}{:02}.pmworld", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		if (!hookshot::WorldReplayRecord(_replayRecFile)) { Notify("Could not start recording the world", true); return; }
		auto wav = _replayRecFile;
		wav.replace_extension(L".wav");
		const bool sound = rec::TakeAudioStart(wav);
		_replayState = 1;
		log::Info("replay: recording the world to '{}' (sound {})", Narrow(_replayRecFile.wstring()), sound ? "on" : "not available");
		Notify(sound ? "Recording gameplay: play, then press the key again to stop" : "Recording gameplay (no sound: the game's sound output is not known yet)");
	}
	void Photomode::ReplaySetClock()
	{
		const double c = hookshot::WorldReplayTakeClock();
		if (c < 0 || !hookshot::CanSetDayHour()) return;
		const int m = static_cast<int>(c / 60.0) % (24 * 60);
		_dayHour = m / 60, _dayMinute = m % 60;  // (applied by UpdateDayHour, as the TIME slider does)
		log::Info("replay: time of day set to the take's {:02}:{:02}", _dayHour, _dayMinute);
	}
	bool Photomode::StartReplay()
	{
		if (_replaySel < 0 || static_cast<std::size_t>(_replaySel) >= _replayTakes.size()) { Notify("No take yet: record gameplay first", true); return false; }
		if (hookshot::WorldReplayStatus().state == 1) { Notify("Gameplay is being recorded: stop that first", true); return false; }
		const auto& file = _replayTakes[static_cast<std::size_t>(_replaySel)];
		if (!hookshot::WorldReplayOpen(file)) { Notify("That take could not be read", true); return false; }
		if (const auto want = hookshot::WorldReplayTakeMap(), now = hookshot::WorldReplayCurrentMap(); !want.empty() && !now.empty() && want != now) {
			Notify(std::format("That take was recorded in {}: go there to play it", want), true);
			log::Info("replay: not played: take map '{}', current map '{}'", want, now);
			return false;
		}
		if (TimeFrozen()) FreezeTime(false);  // (the game draws the take while it runs)
		ReplaySetClock();
		hookshot::WorldReplaySpeed(kReplaySpeeds[static_cast<std::size_t>(std::clamp(_replaySpeedSel, 0, static_cast<int>(kReplaySpeeds.size()) - 1))]);
		hookshot::WorldReplayLoop(_replayLoop);
		hookshot::WorldReplayPlay(true);
		auto wav = file;
		wav.replace_extension(L".wav");
		_replaySound = rec::TakeAudioPlay(wav);
		_replayState = hookshot::WorldReplayStatus().state;
		_replayFrozePaused = false;
		_replayStandIns.clear(), _replayStandInStep = 0, _replayStandInAt = NowSeconds() + 0.3, _replayRestartAt = 0, _replayStandInFirst = true, _replayMissing.clear();
		log::Info("replay: playing '{}' (sound {})", Narrow(file.wstring()), _replaySound);
		return _replayState == 2;
	}
	void Photomode::StopReplay(bool a_notify)
	{
		if (hookshot::WorldReplayStatus().state != 2) return;
		hookshot::WorldReplayPlay(false);
		rec::TakeAudioOff();
		_replayState = 0;
		_replayStandIns.clear(), _replayStandInStep = 0;
		log::Info("replay: stopped ({})", rec::TakeAudioInfo());
		if (a_notify) Notify("Replay stopped");
	}
	void Photomode::UpdateReplay()
	{
		hookshot::WorldReplayPresent();
		if (hookshot::WorldReplayStatus().state == 1 && hookshot::WorldReplayMapChanged()) {
			ToggleGameplayRecording();  // (stops and saves it)
			Notify("The take ended at the map change (a take plays in one map)", true);
		}
		const auto st = hookshot::WorldReplayStatus();
		_replayState = st.state;
		if (st.state != 2) { _replayClockT = -1; _replayLootBlocked.clear(); _replayFx.clear(); return; }
		// (the take's light: its time of day again whenever it starts over, loops or is wound back; the game's day runs on while it plays)
		// (a loop or a jump back no longer puts the take's time of day back: the user 2026-12-07 wants to change time, weather and lights
		// for a replay. The take sets its time once, when it is opened; Hold Daytime keeps it from running on.)
		if (_replayClockT >= 0 && st.time < _replayClockT - 1.0) _replayLootBlocked.clear();
		_replayClockT = st.time;
		// (a bomb that went off in the take: drawn as photomode's own explosion where its track ends, growing for 0.3 s and fading
		// out by 1.2 s. ESTIMATES, a look: 0.6 -> 2.6 m. The game's own explosion is not in the take)
		const bool hadFx = !_replayFx.empty();
		_replayFx.clear();
		for (const auto& b2 : hookshot::WorldReplayBursts(1.2F)) {
			if (b2.kind == 2) {
				// a lit bomb: a small flame on its fuse, and a red glow round it that flashes faster as it is about to go off
				// (ESTIMATES, a look: flame 0.09 m; glow 0.35 m; flashes at about 2 / (seconds left + 0.25) a second)
				SceneFx flame;
				flame.type = 3, flame.pos = b2.position, flame.radius = 0.065F, flame.amount = 0.95F, flame.seed = 3.0F + static_cast<float>(_replayFx.size());
				flame.toCam = 0.02F;
				_replayFx.push_back(flame);
				SceneFx spark = flame;  // (and a few sparks flying off it)
				spark.type = 2, spark.radius = 0.09F, spark.amount = 0.7F, spark.seed = 9.0F + static_cast<float>(_replayFx.size());
				_replayFx.push_back(spark);
				const float left = b2.age;
				float glow;
				if (left < 0) glow = 0.18F + 0.12F * std::sin(static_cast<float>(st.time) * 6.2832F * 1.2F);
				else {
					const float phase = -2.0F * 6.2832F * std::log(left + 0.25F);
					const float s = 0.5F + 0.5F * std::sin(phase);
					glow = (0.12F + 0.75F * s * s) * std::clamp(1.0F - left / 6.0F, 0.35F, 1.0F);
				}
				SceneFx red;
				red.type = 6, red.pos = b2.middle, red.radius = 0.35F, red.amount = glow, red.hue = 0.0F, red.seed = 5.0F + static_cast<float>(_replayFx.size());
				red.toCam = 0.3F;
				_replayFx.push_back(red);
				continue;
			}
			SceneFx fx;
			fx.pos = b2.position;
			const float grow = std::clamp(b2.age / 0.3F, 0.0F, 1.0F);
			const float ease = 1.0F - (1.0F - grow) * (1.0F - grow);
			if (b2.kind == 1) {  // (an enemy's death: a smoke puff 0.4 -> 1.2 m, gone by 1.2 s; ESTIMATE, a look)
				fx.type = 0;
				fx.pos[2] += 0.3F;
				fx.radius = 0.4F + 0.8F * ease;
				fx.amount = 0.8F * std::clamp(1.0F - std::max(0.0F, b2.age - 0.3F) / 0.9F, 0.0F, 1.0F);
			} else {
				fx.type = 1;
				fx.radius = 0.6F + 2.0F * ease;
				fx.amount = std::clamp(1.0F - std::max(0.0F, b2.age - 0.25F) / 0.95F, 0.0F, 1.0F);
			}
			fx.seed = 1.0F + static_cast<float>(_replayFx.size());
			_replayFx.push_back(fx);
		}
		{  // (logged once per change of what is drawn)
			static int kinds = -1;
			int now = 0;
			for (const auto& fx : _replayFx) now |= 1 << fx.type;
			if (now != kinds && !_replayFx.empty())
				log::Info("replay: drawing {} effect(s) (kinds {:#x}: 1 smoke, 2 explosion, 8 flame, 64 glow) at {:.2f} s, first at {:.2f} {:.2f} {:.2f}", _replayFx.size(), now, st.time,
					_replayFx[0].pos[0], _replayFx[0].pos[1], _replayFx[0].pos[2]);
			kinds = now;
			(void)hadFx;
		}
		// frozen time: the replay holds too (the game does not draw new poses), and goes on when time runs again
		if (TimeFrozen() && !st.paused) hookshot::WorldReplayPause(true), _replayFrozePaused = true;
		else if (!TimeFrozen() && _replayFrozePaused) hookshot::WorldReplayPause(false), _replayFrozePaused = false;
		const auto now = hookshot::WorldReplayStatus();
		rec::TakeAudioSet(now.time, !now.paused && std::abs(now.speed - 1.0F) < 0.01F);
		_replayLastT = now.time;
		UpdateReplayStandIns();
	}
	// recorded characters and items with no live skeleton (a killed enemy, an arrow, a bomb): spawned from the Studio
	// catalog by their pack, out of the Studio list, only while their recorded copy is there (from 1.2 s before it starts:
	// spawning takes about a second, ESTIMATE) and removed after; the replay matches them to their tracks like any live
	// skeleton. Checked every 0.3 s. The clock waits at the start for the first ones.
	void Photomode::UpdateReplayStandIns()
	{
		if (!_replayFollow.empty() && _cameraOn) {  // test: the camera follows a recorded character
			std::array<float, 3> g{};
			PmCameraPose cp{};
			if (hookshot::WorldReplayTrackPlace(_replayFollow, g) && _adapter.GetCamera(cp)) {
				const double d = _replayFollowDist, h = 0.45 * d, a = _replayFollowSide * 0.0174533;
				cp.position[0] = static_cast<float>(g[0] - std::sin(a) * d), cp.position[1] = static_cast<float>(g[2] - std::cos(a) * d), cp.position[2] = static_cast<float>(g[1] + 0.6 + h);
				cp.yaw = static_cast<float>(90.0 - _replayFollowSide), cp.pitch = static_cast<float>(-std::atan2(h, d) * 57.29578), cp.roll = 0;
				_adapter.SetCamera(cp);
			}
		}
		if (_replayRestartAt > 0 && NowSeconds() >= _replayRestartAt) {
			_replayRestartAt = 0;
			hookshot::WorldReplayPause(false);
		}
		if (NowSeconds() < _replayStandInAt || !_cameraOn || !hookshot::CanBuildScene()) return;
		if (!hookshot::WorldReplayScanned()) return;  // (today's skeletons not known yet)
		_replayStandInAt = NowSeconds() + 0.3;
		const auto& assets = hookshot::SceneAssets();
		auto        want = hookshot::WorldReplayStandIns(1.2);
		// a swarm's children (EnvironmentalAnimal_Bird_Swarm_Ground_Child0 .. 9) come from one actor, the swarm: it stands in once for
		// all of them, and its own children are then drawn as the recorded ones (they bind by model name)
		{
			std::vector<hookshot::WorldReplayStandIn> merged;
			for (auto& s : want) {
				const auto k = s.model.rfind("_Child");
				const bool child = k != std::string::npos && k + 6 < s.model.size() && std::all_of(s.model.begin() + static_cast<std::ptrdiff_t>(k + 6), s.model.end(), [](char c) { return c >= '0' && c <= '9'; });
				if (!child) { merged.push_back(std::move(s)); continue; }
				const auto swarm = s.model.substr(0, k);
				auto it = std::find_if(merged.begin(), merged.end(), [&swarm](const hookshot::WorldReplayStandIn& m) { return m.pack == swarm && m.model == swarm; });
				if (it == merged.end()) { merged.push_back({ swarm, swarm, std::min(1, std::max(0, s.count)), s.position, s.present }); continue; }
				if (s.count > 0 && it->count <= 0) it->count = 1, it->position = s.position;
				it->present += s.present;
			}
			// (the swarm's own children count as live once it is in: it stays while any recorded child is there)
			for (auto& m : merged)
				if (m.count <= 0 && m.present > 0)
					for (std::size_t i = 0; i < assets.size(); ++i)
						if (assets[i].pack == m.pack && std::ranges::any_of(_replayStandIns, [i](const hookshot::SceneActor& a) { return a.asset == static_cast<int>(i); })) { m.count = 1; break; }
			want = std::move(merged);
		}
		std::string missing, which;
		int         added = 0, removed = 0;
		for (const auto& s : want) {
			int asset = -1;
			for (std::size_t i = 0; i < assets.size() && asset < 0; ++i)
				if (assets[i].pack == s.pack) asset = static_cast<int>(i);
			for (std::size_t i = 0; i < assets.size() && asset < 0; ++i)
				if (assets[i].pack == s.model) asset = static_cast<int>(i);
			if (asset < 0) {
				if (s.count > 0 && _replayMissing.insert(s.pack).second) missing += " " + s.pack;
				continue;
			}
			int have = 0;
			for (const auto& a : _replayStandIns) have += a.asset == asset;
			int wantN = std::max(0, s.count);  // (s.count is the recorded copies there now minus the live ones; ours are not counted live)
			// (a rupee or heart stand-in is a real pickup: never spawned where the live Link stands, or he would collect it and the save
			// would change. ESTIMATE: 1.2 m covers the pickup reach)
			if (wantN > have && _replayLootBlocked.contains(s.pack)) wantN = have;
			if (wantN > have && (s.pack.starts_with("Obj_Rupee") || s.pack.starts_with("Obj_Heart"))) {
				std::array<float, 3> link{};
				if (hookshot::PlayerPosition(link)) {
					const float dx = link[0] - s.position[0], dy = link[1] - s.position[1], dz = link[2] - s.position[2];
					if (dx * dx + dy * dy + dz * dz < 1.2F * 1.2F) {
						if (_replayMissing.insert("near Link: " + s.pack).second) log::Info("replay: {} not spawned: it would appear where the live Link stands (he would pick it up)", s.pack);
						wantN = have;
					}
				}
			}
			if (have != std::min(wantN, static_cast<int>(hookshot::kMaxSceneActors))) which += std::format(" {} {}->{}", s.pack, have, wantN);
			for (; have > wantN; --have, ++removed)
				for (auto it = _replayStandIns.rbegin(); it != _replayStandIns.rend(); ++it)
					if (it->asset == asset) { _replayStandIns.erase(std::next(it).base()); break; }
			for (; have < wantN && _sceneActors.size() + _replayStandIns.size() < hookshot::kMaxSceneActors; ++have, ++added) {
				hookshot::SceneActor a;
				a.id = _nextSceneActor++;
				a.asset = asset;
				a.position = s.position;
				// (a thrown thing (bomb, bombchu, arrow) is spawned high above its place: until the replay drives it (up to about a second)
				// its own physics dropped it in view at Link's hands, then it jumped into them, the user 2026-12-06. 150 m: ESTIMATE, out of sight)
				if (s.model.starts_with("Obj_Bomb") || s.model.find("Arrow") != std::string::npos) a.position[2] += 150.0F;
				a.idleAnim = true;
				a.replayStandIn = true;
				_replayStandIns.push_back(a);
			}
		}
		// (a loot stand-in falls and bounces with its own physics: if it ends up within the live Link's reach it is taken away at once
		// and not spawned again until the take starts over, so he never collects it. Lab wr123: the rupee spawned 1.2 m+ away)
		{
			std::array<float, 3> link{};
			if (hookshot::PlayerPosition(link))
				for (auto it = _replayStandIns.begin(); it != _replayStandIns.end();) {
					const auto& pack = assets[static_cast<std::size_t>(it->asset)].pack;
					std::array<float, 3> p{};
					if ((pack.starts_with("Obj_Rupee") || pack.starts_with("Obj_Heart")) && hookshot::SceneActorPosition(it->id, p)) {
						const float dx = link[0] - p[0], dy = link[1] - p[1], dz = link[2] - p[2];
						if (_replayMissing.insert(std::format("loot dist {}", it->id)).second)
							log::Info("replay: {} stand-in {:.2f} m from the live Link", pack, std::sqrt(dx * dx + dy * dy + dz * dz));
						if (dx * dx + dy * dy + dz * dz < 1.2F * 1.2F) {
							log::Info("replay: {} stand-in taken away: it came within the live Link's reach", pack);
							_replayLootBlocked.insert(pack);
							it = _replayStandIns.erase(it), ++removed;
							continue;
						}
					}
					++it;
				}
		}
		if (added || removed) hookshot::WorldReplayRescan();
		if (added && _replayStandInFirst) {  // (the first ones: the take waits at its start until they are in the world)
			hookshot::WorldReplayPause(true);
			_replayRestartAt = NowSeconds() + 1.2;
		}
		_replayStandInFirst = false;
		if (added || removed || !missing.empty())
			log::Info("replay: {} stand-ins added, {} removed at {:.2f} s:{}{}", added, removed, hookshot::WorldReplayStatus().time, which, missing.empty() ? std::string() : " (not in the catalog:" + missing + ")");
	}

	void Photomode::UpdateRecording()
	{
		if (!_rec) {
			if (_renderer) _renderer->SetRecorder(nullptr);
			return;
		}
		if (!_rec->Finished()) {
			if (_renderer) _renderer->SetRecorder(_rec.get());
			if (const auto st = _rec->GetStats(); !st.error.empty()) _rec->Stop();
			return;
		}
		if (_renderer) _renderer->SetRecorder(nullptr);
		const auto st = _rec->GetStats();
		const auto file = _rec->Path();
		_rec.reset();
		std::error_code ec;
		const auto      bytes = std::filesystem::file_size(file, ec);
		log::Info("record: {} '{}': {}x{}, {} of {} frames ({} left out), {:.2f} s, {:.1f} MB, encoder '{}' ({}), convert {:.2f} ms avg {:.2f} max, encode call {:.2f} ms avg {:.2f} max, sound {} ({} samples, {} above the noise floor, peak {:.5f}){}",
			st.error.empty() ? "saved" : "ENDED EARLY", Narrow(file.wstring()), st.w, st.h, st.frames, st.wanted, st.wanted - std::min(st.wanted, st.frames), st.seconds,
			ec ? 0.0 : static_cast<double>(bytes) / 1e6, st.encoder, st.hardware ? "hardware" : "software", st.convertMsAvg, st.convertMsMax, st.writeMsAvg, st.writeMsMax,
			st.audio ? "on" : "off", st.audioFrames, st.audioLoud, st.audioPeak, st.error.empty() ? std::string() : " | " + st.error);
		if (!st.error.empty()) Notify("Video recording ended early: " + st.error, true);
		else if (!st.frames) Notify("Video recording saved no frames", true);
		else Notify(std::format("Saved {} ({:.1f} s{}) in {}", Narrow(file.filename().wstring()), st.seconds,
				st.wanted > st.frames ? std::format(", {} frames left out", st.wanted - st.frames) : std::string(), Narrow(file.parent_path().wstring())));
	}

	void Photomode::UpdateCameraPath()
	{
		TimelineKeys();
		if (_tlPlaying) {
			UpdateTimeline();
			return;
		}
		if (!_camPathPlaying) return;
		if (!_cameraOn || (_camPathActive.empty() && _zoomPathActive.empty() && _focusPathActive.empty())) {
			StopCameraPath(false);
			return;
		}
		// Allow Space to cancel cleanly even while UI is hidden (Esc is handled in HandleKeys)
		const bool spaceNow = GameHasFocus() && ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0);
		if (spaceNow && !_camPathSpacePrev) {
			_camPathSpacePrev = spaceNow;
			StopCameraPath(true);
			return;
		}
		_camPathSpacePrev = spaceNow;

		LARGE_INTEGER nowQpc{}, freqQpc{};
		QueryPerformanceCounter(&nowQpc);
		QueryPerformanceFrequency(&freqQpc);
		// a recorded move starts when the encoder is ready (about half a second), so the file holds the whole move
		if (_recFromPath && _rec && !_rec->Ready() && !_rec->Finished() && GetTickCount64() - _recArmMs < 3000) _camPathStartQpc = nowQpc.QuadPart;
		const double elapsed = freqQpc.QuadPart > 0 ? static_cast<double>(nowQpc.QuadPart - _camPathStartQpc) / static_cast<double>(freqQpc.QuadPart) : 0.0;
		const double delay = std::max(0.0, static_cast<double>(_camPathDelay));
		// (Per Segment: the legs taken when the path started, so the total and the legs always agree)
		const double totalDur = _camPathTiming == 1 && s_legTotal > 0.0 ? std::max(0.1, s_legTotal) : CamPathTotalSeconds();
		const double moveElapsed = std::max(0.0, elapsed - delay);
		_camPathElapsed = moveElapsed;

		double tSec = 0.0;
		bool finished = false;
		if (_camPathMode == 0) {  // Once
			if (moveElapsed >= totalDur) {
				tSec = totalDur;
				const double endHold = _camPathHideUi ? 0.25 : 0.0;
				if (moveElapsed >= totalDur + endHold) finished = true;
			} else {
				tSec = moveElapsed;
			}
		} else if (_camPathMode == 1) {  // Ping-Pong
			const double cycle = std::fmod(moveElapsed, 2.0 * totalDur);
			tSec = cycle <= totalDur ? cycle : 2.0 * totalDur - cycle;
		} else {  // Loop
			tSec = std::fmod(moveElapsed, totalDur);
		}
		tSec = std::clamp(tSec, 0.0, totalDur);

		const auto applyEase = [this](double u) -> double {
			u = std::clamp(u, 0.0, 1.0);
			if (_camPathEase == 0) return u * u * (3.0 - 2.0 * u);                                 // Smooth (cubic)
			if (_camPathEase == 1) return u;                                                       // Linear
			if (_camPathEase == 2) return u * u;                                                   // Ease In
			if (_camPathEase == 3) return 1.0 - (1.0 - u) * (1.0 - u);                             // Ease Out
			return u * u * u * (u * (u * 6.0 - 15.0) + 10.0);                                      // Slow Smooth (quintic)
		};

		// Map tSec to segment index + local [0..1] progress for a track with n points
		const auto evalTrackParam = [&](int n, const std::array<double, kPathLegCap>& legSec, int legN, int& outSeg, double& outF) {
			const int segs = n - 1;
			if (_camPathTiming == 1 && legN == segs) {  // Per Segment: the durations share the total time out between the legs
				// The easing runs over the WHOLE move (eased per leg, the camera stopped at every middle point and the
				// spline through the points was lost); within the eased time each leg keeps its share.
				const double te = applyEase(totalDur > 0.0 ? tSec / totalDur : 1.0) * totalDur;
				double acc = 0.0;
				outSeg = segs - 1;
				outF = 1.0;
				for (int k = 0; k < segs; ++k) {
					const double sd = std::max(0.1, legSec[static_cast<std::size_t>(k)]);
					if (te <= acc + sd) {
						outSeg = k;
						outF = std::clamp((te - acc) / sd, 0.0, 1.0);
						return;
					}
					acc += sd;
				}
			} else {  // Total Time: ease across the whole track
				const double e = applyEase(totalDur > 0.0 ? tSec / totalDur : 1.0);
				const double s = e * static_cast<double>(segs);
				outSeg = std::clamp(static_cast<int>(std::floor(s)), 0, segs - 1);
				outF = std::clamp(s - static_cast<double>(outSeg), 0.0, 1.0);
			}
		};

		const auto sampleSpline = [](const auto& pts, int seg, double f, auto getter) -> double {
			const int n = static_cast<int>(pts.size());
			if (n == 2) return getter(pts[0]) * (1.0 - f) + getter(pts[1]) * f;
			const double p0 = getter(pts[static_cast<std::size_t>(std::max(0, seg - 1))]);
			const double p1 = getter(pts[static_cast<std::size_t>(seg)]);
			const double p2 = getter(pts[static_cast<std::size_t>(seg + 1)]);
			const double p3 = getter(pts[static_cast<std::size_t>(std::min(n - 1, seg + 2))]);
			const double f2 = f * f, f3 = f2 * f;
			return 0.5 * ((2.0 * p1) + (-p0 + p2) * f + (2.0 * p0 - 5.0 * p1 + 4.0 * p2 - p3) * f2 + (-p0 + 3.0 * p1 - 3.0 * p2 + p3) * f3);
		};

		// 1. Camera track
		if (_camPathActive.size() >= 2) {
			int seg = 0;
			double f = 0.0;
			evalTrackParam(static_cast<int>(_camPathActive.size()), s_camLegs, s_camLegN, seg, f);
			PmCameraPose out = _camPathActive[0].pose;
			for (int k = 0; k < 3; ++k)
				out.position[k] = static_cast<float>(sampleSpline(_camPathActive, seg, f, [k](const CamPathPoint& pt) { return static_cast<double>(pt.pose.position[k]); }));
			out.yaw = static_cast<float>(sampleSpline(_camPathActive, seg, f, [](const CamPathPoint& pt) { return static_cast<double>(pt.pose.yaw); }));
			out.pitch = static_cast<float>(std::clamp(sampleSpline(_camPathActive, seg, f, [](const CamPathPoint& pt) { return static_cast<double>(pt.pose.pitch); }), -89.9, 89.9));
			out.roll = static_cast<float>(sampleSpline(_camPathActive, seg, f, [](const CamPathPoint& pt) { return static_cast<double>(pt.pose.roll); }));
			_adapter.SetCamera(out);
		}

		// 2. Zoom track (log-space focal length for optically uniform dolly zooms)
		if (_zoomPathActive.size() >= 2) {
			int seg = 0;
			double f = 0.0;
			evalTrackParam(static_cast<int>(_zoomPathActive.size()), s_zoomLegs, s_zoomLegN, seg, f);
			const double logF = sampleSpline(_zoomPathActive, seg, f, [](const ScalarPathPoint& pt) { return std::log(std::clamp(pt.value, 14.0, 600.0)); });
			const double newFocal = std::clamp(std::exp(logF), 14.0, 600.0);
			if (std::abs(newFocal - _cs.focalMm) > 1e-3) {
				_cs.focalMm = newFocal;
				ApplyFov();
			}
		}

		// 3. Focus track (diopter 1/d interpolation for cinema-smooth rack focus)
		if (_focusPathActive.size() >= 2) {
			int seg = 0;
			double f = 0.0;
			evalTrackParam(static_cast<int>(_focusPathActive.size()), s_focusLegs, s_focusLegN, seg, f);
			const double invD = sampleSpline(_focusPathActive, seg, f, [](const ScalarPathPoint& pt) { return 1.0 / std::clamp(pt.value, 0.15, 250.0); });
			_camPathFocusM = static_cast<float>(std::clamp(1.0 / std::max(invD, 1.0 / 250.0), 0.15, 250.0));
		}

		if (finished) StopCameraPath(false);
	}

	// ---- Replay timeline ----------------------------------------------------------------------------------------------------
	// Works like Minecraft's Flashback replay editor (the user 2026-12-06): camera tracks with keys, and a key on a camera track
	// cuts to that camera; Zoom and Focus are tracks of their own; the gameplay take (or the live world) runs underneath.
	bool Photomode::TimelineShown() const
	{
		return _cameraOn && _panelOpen && !_clean && ActiveTabName() == "Replay";
	}

	// The strip's length: 10 s, or 3 s past the last key (room to add the next one), or the take, or the Out point. Held while a key
	// is dragged, so the scale does not move under the pointer.
	double Photomode::TlLength() const
	{
		if (_tlDrag == 2 && _tlLenHold > 0) return _tlLenHold;
		double len = 10.0;
		for (const auto& c : _tl.cams)
			if (!c.keys.empty()) len = std::max(len, c.keys.back().t + 3.0);
		for (const auto* lanes : { &_tl.zooms, &_tl.focuses })
			for (const auto& l : *lanes)
				if (!l.keys.empty()) len = std::max(len, l.keys.back().t + 3.0);
		if (_tl.outT > 0) len = std::max(len, _tl.outT);
		if (_tlUseTake) {
			const auto st = hookshot::WorldReplayStatus();
			if (st.loaded && st.duration > 0) len = std::max(len, st.duration);
		}
		return len;
	}

	double Photomode::TlRangeStart() const { return _tl.inT >= 0 ? _tl.inT : 0.0; }
	double Photomode::TlRangeEnd() const
	{
		if (_tl.outT > TlRangeStart() + 0.05) return _tl.outT;
		// no Out point: the last key (or the take's end), so Play stops where the shot ends
		double end = 0;
		for (const auto& c : _tl.cams)
			if (c.on && !c.keys.empty()) end = std::max(end, c.keys.back().t);
		for (const auto* lanes : { &_tl.zooms, &_tl.focuses })
			for (const auto& l : *lanes)
				if (l.on && !l.keys.empty()) end = std::max(end, l.keys.back().t);
		if (_tlUseTake) {
			const auto st = hookshot::WorldReplayStatus();
			if (st.loaded && st.duration > 0) end = std::max(end, st.duration);
		}
		return end > TlRangeStart() + 0.05 ? end : TlLength();
	}

	void Photomode::TlSnap()
	{
		_tlUndo.push_back(_tl);
		if (_tlUndo.size() > 50) _tlUndo.erase(_tlUndo.begin());
		_tlRedo.clear();
	}

	void Photomode::TlSetRange(bool out, bool clear)
	{
		TlSnap();
		double& v = out ? _tl.outT : _tl.inT;
		if (clear) { v = -1; Notify(out ? "Out point cleared" : "In point cleared"); return; }
		v = _tlHead;
		if (_tl.inT >= 0 && _tl.outT >= 0 && _tl.outT < _tl.inT + 0.05) (out ? _tl.inT : _tl.outT) = -1;
		Notify(std::format("{} point at {:.1f} s", out ? "Out" : "In", v));
	}

	// a key's own moment: the playhead and every row go there (double-click, << / >>, the key menu's Go To)
	void Photomode::TlGoToKey(int track, int key)
	{
		if (_tlPlaying) TlStop(false);
		if (auto* vk = TlValueTrack(track)) {
			if (key < 0 || key >= static_cast<int>(vk->size())) return;
			const auto k = (*vk)[static_cast<std::size_t>(key)];
			TlApplyAt(k.t);
			// that key's own value, even where another Zoom / Focus row is the one used there
			if (TlIsZoom(track)) _cs.focalMm = std::clamp(k.v, 14.0, 600.0), ApplyFov();
			else if (k.v > 0) {
				_afMode = true;
				_afLockM = static_cast<float>(k.v);
				if (PmCameraPose cp{}; _adapter.GetCamera(cp)) _afLockPose = cp;
				_afLockU = _cs.focusU, _afLockV = _cs.focusV;
			}
			Notify(TlIsZoom(track) ? std::format("Zoom key: {:.0f} mm at {:.1f} s", k.v, k.t) : std::format("Focus key: {:.2f} m at {:.1f} s", k.v, k.t));
			return;
		}
		if (track < 0 || track >= static_cast<int>(_tl.cams.size())) return;
		const auto& keys = _tl.cams[static_cast<std::size_t>(track)].keys;
		if (key < 0 || key >= static_cast<int>(keys.size())) return;
		TlApplyAt(keys[static_cast<std::size_t>(key)].t);
		// as THAT camera, even where another one is the one shown
		StopLiveDof();
		if (!_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
		_adapter.SetCamera(keys[static_cast<std::size_t>(key)].pose);
	}

	// Export Video: a recorded run from In to Out (or the whole shot), stopped at its end, menus hidden in the file
	void Photomode::TlExport()
	{
		if (_tlPlaying) TlStop(false);
		_tlHead = TlRangeStart();
		const bool recWas = _camPathRecord;
		_tlEndWas = _tlEnd;
		_tlEnd = 0;
		_camPathRecord = true;
		_tlExporting = true;
		TlPlay();
		_camPathRecord = recWas;
		if (!_tlPlaying) _tlExporting = false, _tlEnd = _tlEndWas;
	}

	Photomode::TlValueLane* Photomode::TlLane(int track)
	{
		auto& lanes = TlIsZoom(track) ? _tl.zooms : _tl.focuses;
		const int i = TlIsZoom(track) ? track - kTlZoom : TlIsFocus(track) ? track - kTlFocus : -1;
		return i >= 0 && i < static_cast<int>(lanes.size()) ? &lanes[static_cast<std::size_t>(i)] : nullptr;
	}
	std::vector<Photomode::TlValueKey>* Photomode::TlValueTrack(int track)
	{
		auto* l = TlLane(track);
		return l ? &l->keys : nullptr;
	}
	int Photomode::TlAddLane(bool focus)
	{
		auto& lanes = focus ? _tl.focuses : _tl.zooms;
		lanes.emplace_back();
		return (focus ? kTlFocus : kTlZoom) + static_cast<int>(lanes.size()) - 1;
	}

	// a key of the camera / zoom / focus rows between from and to (playback): from then on those keys drive it
	void Photomode::TlArm(double from, double to, bool inclusiveFrom)
	{
		const double a = std::min(from, to), b = std::max(from, to);
		const auto hit = [&](double t) { return (inclusiveFrom ? t >= a - 1.0 / 60.0 : t > a) && t <= b + 1e-6; };
		if (!_tlArmCam)
			for (const auto& c : _tl.cams)
				if (c.on) for (const auto& k : c.keys) if (hit(k.t)) _tlArmCam = true;
		for (const bool focus : { false, true }) {
			bool& arm = focus ? _tlArmFocus : _tlArmZoom;
			if (arm) continue;
			for (const auto& l : focus ? _tl.focuses : _tl.zooms)
				if (l.on) for (const auto& k : l.keys) if (hit(k.t)) arm = true;
		}
	}

	// The camera shown at t: the one with the latest key at or before t (a key on another camera = a cut to it). Same time: the
	// camera that goes on after t wins (it is where the move continues), else the higher one. Before the first key: the camera
	// that has it. -1: no keys at all.
	int Photomode::TlLiveCam(double t) const
	{
		int    best = -1;
		double bt = -1e18;
		bool   bNext = false;
		int    first = -1;
		double ft = 1e18;
		for (int ci = 0; ci < static_cast<int>(_tl.cams.size()); ++ci) {
			const auto& keys = _tl.cams[static_cast<std::size_t>(ci)].keys;
			if (keys.empty() || !_tl.cams[static_cast<std::size_t>(ci)].on) continue;
			if (keys.front().t < ft) ft = keys.front().t, first = ci;
			double last = -1e18;
			bool   next = false;
			for (const auto& k : keys) {
				if (k.t <= t + 1e-6) last = k.t;
				else next = true;
			}
			if (last < -1e17) continue;
			if (last > bt + 1e-6 || (std::abs(last - bt) <= 1e-6 && (next || !bNext))) best = ci, bt = last, bNext = next;
		}
		return best >= 0 ? best : first;
	}

	namespace
	{
		// the position of t between two keys, eased: Smooth eases in at the track's first key and out at its last (a move through
		// middle keys does not stop there), Linear is constant speed
		// ease of a key (the move from it to the next): 0 Smooth, 1 Linear, 2 Hold, 3 Ease In, 4 Ease Out, 5 Slow Smooth
		double TlEaseF(double f, int ease, bool first, bool last)
		{
			if (ease == 3) return f * f;
			if (ease == 4) return 1.0 - (1.0 - f) * (1.0 - f);
			if (ease == 5) return f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
			if (ease != 0) return f;
			if (first && last) return f * f * (3.0 - 2.0 * f);
			if (first) return f * f * (2.0 - f);
			if (last) return 1.0 - (1.0 - f) * (1.0 - f) * (1.0 + f);
			return f;
		}
		double TlCatmull(double f, double v0, double v1, double v2, double v3)
		{
			const double f2 = f * f, f3 = f2 * f;
			return 0.5 * ((2.0 * v1) + (-v0 + v2) * f + (2.0 * v0 - 5.0 * v1 + 4.0 * v2 - v3) * f2 + (-v0 + 3.0 * v1 - 3.0 * v2 + v3) * f3);
		}
		// a Zoom / Focus track at t, interpolated in the space `to` maps into (log focal length, dioptres)
		template <class Keys, class To, class From>
		double TlValueAt(const Keys& keys, double t, To to, From from)
		{
			const int n = static_cast<int>(keys.size());
			if (n == 1 || t <= keys.front().t) return keys.front().v;
			if (t >= keys.back().t) return keys.back().v;
			int k = 0;
			while (k + 1 < n && keys[static_cast<std::size_t>(k + 1)].t <= t) ++k;
			const auto& a = keys[static_cast<std::size_t>(k)];
			const auto& b = keys[static_cast<std::size_t>(k + 1)];
			if (a.ease == 2) return a.v;
			const bool first = k == 0 || keys[static_cast<std::size_t>(k - 1)].ease == 2, last = k + 2 >= n || b.ease == 2;
			const double f = TlEaseF(std::clamp((t - a.t) / std::max(1e-6, b.t - a.t), 0.0, 1.0), a.ease, first, last);
			const auto& p0 = !first ? keys[static_cast<std::size_t>(k - 1)] : a;
			const auto& p3 = !last ? keys[static_cast<std::size_t>(k + 2)] : b;
			if (a.ease == 1) return from(to(a.v) + (to(b.v) - to(a.v)) * f);
			return from(TlCatmull(f, to(p0.v), to(a.v), to(b.v), to(p3.v)));
		}
	}

	// The Focus row's mode at t: the latest key at or before t on the row in use. Point keys followed by another Point key move the
	// + mark between them (eased like the other keys); Link / Target keys hold until the next key.
	bool Photomode::TlFocusAt(double t, TlFocusNow& out) const
	{
		out = {};
		const TlValueLane* best = nullptr;
		double bt = -1e18;
		for (const auto& l : _tl.focuses) {
			if (!l.on) continue;
			for (const auto& k : l.keys)
				if (k.t <= t + 1e-6 && k.t >= bt) bt = k.t, best = &l;
		}
		if (!best) return false;
		const auto& keys = best->keys;
		int i = -1;
		for (int k = 0; k < static_cast<int>(keys.size()); ++k) if (keys[static_cast<std::size_t>(k)].t <= t + 1e-6) i = k;
		if (i < 0) return false;
		const auto& a = keys[static_cast<std::size_t>(i)];
		if (a.mode < 0) return false;
		out.active = true;
		out.mode = a.mode;
		out.u = a.u, out.v = a.v2;
		if (a.mode == 3) out.target = a.target, out.hasTarget = true;
		if (a.mode == 0 && i + 1 < static_cast<int>(keys.size()) && a.ease != 2) {
			const auto& b = keys[static_cast<std::size_t>(i + 1)];
			if (b.mode == 0) {
				const double f = TlEaseF(std::clamp((t - a.t) / std::max(1e-6, b.t - a.t), 0.0, 1.0), a.ease, true, true);
				out.u = static_cast<float>(a.u + (b.u - a.u) * f);
				out.v = static_cast<float>(a.v2 + (b.v2 - a.v2) * f);
			}
		}
		return true;
	}

	// The camera at t (Catmull-Rom through the shown camera's keys, yaw / roll the short way round), and the Zoom / Focus tracks
	// (focal length in log space, focus in dioptres). focalMm / focusM stay 0 where their track is empty.
	bool Photomode::TlEval(double t, PmCameraPose& pose, double& focalMm, double& focusM) const
	{
		// a Zoom / Focus row: the one (eye on) with the latest key at or before t; none before the first key (0)
		const auto lane = [t](const std::vector<TlValueLane>& lanes) -> const TlValueLane* {
			const TlValueLane* best = nullptr;
			double bt = -1e18;
			for (const auto& l : lanes) {
				if (!l.on) continue;
				for (const auto& k : l.keys)
					if (k.t <= t + 1e-6 && k.t >= bt) bt = k.t, best = &l;
			}
			return best;
		};
		const auto* zl = lane(_tl.zooms);
		const auto* fl = lane(_tl.focuses);
		focalMm = !zl ? 0.0 : std::clamp(TlValueAt(zl->keys, t, [](double v) { return std::log(std::clamp(v, 14.0, 600.0)); }, [](double v) { return std::exp(v); }), 14.0, 600.0);
		focusM = 0.0;
		if (fl) {
			const TlValueKey* at = nullptr;
			for (const auto& k : fl->keys) if (k.t <= t + 1e-6) at = &k;
			std::vector<TlValueKey> dist;  // (fixed-distance keys of older saves; the focus modes are TlFocusAt's)
			for (const auto& k : fl->keys) if (k.mode < 0 && k.v > 0) dist.push_back(k);
			if (at && at->mode < 0 && !dist.empty())
				focusM = std::clamp(TlValueAt(dist, t, [](double v) { return 1.0 / std::clamp(v, 0.15, 250.0); }, [](double v) { return 1.0 / std::max(v, 1.0 / 250.0); }), 0.15, 250.0);
		}
		const int cam = TlLiveCam(t);
		if (cam < 0) return false;
		const auto& keys = _tl.cams[static_cast<std::size_t>(cam)].keys;
		const int n = static_cast<int>(keys.size());
		if (n == 1 || t <= keys.front().t) { pose = keys.front().pose; return true; }
		if (t >= keys.back().t) { pose = keys.back().pose; return true; }
		int k = 0;
		while (k + 1 < n && keys[static_cast<std::size_t>(k + 1)].t <= t) ++k;
		const auto& a = keys[static_cast<std::size_t>(k)];
		const auto& b = keys[static_cast<std::size_t>(k + 1)];
		if (a.ease == 2) { pose = a.pose; return true; }
		const bool first = k == 0 || keys[static_cast<std::size_t>(k - 1)].ease == 2, last = k + 2 >= n || b.ease == 2;
		const double f = TlEaseF(std::clamp((t - a.t) / std::max(1e-6, b.t - a.t), 0.0, 1.0), a.ease, first, last);
		const auto& p0 = !first ? keys[static_cast<std::size_t>(k - 1)] : a;
		const auto& p3 = !last ? keys[static_cast<std::size_t>(k + 2)] : b;
		const bool linear = a.ease == 1;
		const auto cr = [&](double v0, double v1, double v2, double v3) { return linear ? v1 + (v2 - v1) * f : TlCatmull(f, v0, v1, v2, v3); };
		const auto unwrap = [](double from, double to) { return from + std::remainder(to - from, 360.0); };
		pose = a.pose;
		for (int i = 0; i < 3; ++i) pose.position[i] = static_cast<float>(cr(p0.pose.position[i], a.pose.position[i], b.pose.position[i], p3.pose.position[i]));
		const double y1 = a.pose.yaw, y0 = unwrap(y1, p0.pose.yaw), y2 = unwrap(y1, b.pose.yaw), y3 = unwrap(y2, p3.pose.yaw);
		pose.yaw = static_cast<float>(std::remainder(cr(y0, y1, y2, y3), 360.0));
		const double r1 = a.pose.roll, r0 = unwrap(r1, p0.pose.roll), r2 = unwrap(r1, b.pose.roll), r3 = unwrap(r2, p3.pose.roll);
		pose.roll = static_cast<float>(cr(r0, r1, r2, r3));
		pose.pitch = static_cast<float>(std::clamp(cr(p0.pose.pitch, a.pose.pitch, b.pose.pitch, p3.pose.pitch), -89.9, 89.9));
		return true;
	}

	// The playhead was moved by hand (or a key clicked): the camera, zoom, focus and the take show that moment.
	void Photomode::TlApplyAt(double t, bool a_moveCamera)
	{
		_tlHead = std::clamp(t, 0.0, TlLength());
		if (!_cameraOn) return;
		PmCameraPose pose{};
		double focal = 0, focus = 0;
		const bool cam = a_moveCamera && TlEval(_tlHead, pose, focal, focus);
		if (!a_moveCamera) focal = focus = 0;
		if (cam) {
			StopLiveDof();
			if (!_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
			_adapter.SetCamera(pose);
		}
		if (focal > 0 && std::abs(focal - _cs.focalMm) > 1e-3) _cs.focalMm = focal, ApplyFov();
		if (TlFocusNow fn; a_moveCamera && TlFocusAt(_tlHead, fn)) {
			_focusTrackMode = fn.mode;
			if (fn.mode == 3) _focusTarget = fn.target, _focusTargetValid = true;
			if (fn.mode == 0) _cs.focusU = fn.u, _cs.focusV = fn.v, _afLockM = 0;
		}
		if (focus > 0 && _afMode) {  // (held as the locked autofocus distance while editing; playback overrides it every frame)
			_afLockM = static_cast<float>(focus);
			if (PmCameraPose cp{}; _adapter.GetCamera(cp)) _afLockPose = cp;
			_afLockU = _cs.focusU, _afLockV = _cs.focusV;
		}
		if (_tlUseTake) {
			if (hookshot::WorldReplayStatus().state == 0) StartReplay();
			if (hookshot::WorldReplayStatus().state == 2) {
				hookshot::WorldReplayPause(true);
				hookshot::WorldReplaySeek(_tlHead);
			}
		}
	}

	void Photomode::TlSortKeys(int track)
	{
		const auto keep = [&](auto& keys) {
			const double selT = track == _tlTrack && _tlKey >= 0 && _tlKey < static_cast<int>(keys.size()) ? keys[static_cast<std::size_t>(_tlKey)].t : -1;
			std::stable_sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.t < b.t; });
			if (selT >= 0)
				for (int i = 0; i < static_cast<int>(keys.size()); ++i)
					if (keys[static_cast<std::size_t>(i)].t == selT) _tlKey = i;
		};
		if (auto* v = TlValueTrack(track)) keep(*v);
		else if (track >= 0 && track < static_cast<int>(_tl.cams.size())) keep(_tl.cams[static_cast<std::size_t>(track)].keys);
	}

	// the focus distance as the camera has it now (metres; 0 = none measured yet)
	double Photomode::TlCurrentFocusM()
	{
		double distM = 0.0;
		if (_afMode) {
			if (_afLockM > 0.0F) distM = _afLockM;
			else {
				PmCameraPose cp{};
				const double upm = (_adapter.GetCamera(cp) && cp.unitsPerMeter > 0.0F) ? static_cast<double>(cp.unitsPerMeter) : 1.0;
				if (const float u = AfDistance(); u > 0.0F) distM = u / upm;
			}
		} else {
			const double m = cam::kFocusM[static_cast<std::size_t>(std::clamp(_cs.focus, 0, static_cast<int>(cam::kFocusM.size()) - 1))];
			distM = m > 0.0 ? m : 200.0;
		}
		return distM > 0.05 ? std::clamp(distM, 0.15, 250.0) : 0.0;
	}

	// + Key on the selected row: a camera row keeps the camera as it is now, Zoom the focal length, Focus the focus distance
	// (a key within 0.05 s of the playhead is replaced).
	void Photomode::TlAddKey()
	{
		if (!_cameraOn) return;
		TlSnap();
		if ((TlIsZoom(_tlTrack) || TlIsFocus(_tlTrack)) && !TlLane(_tlTrack)) {  // (a Zoom / Focus row asked for before it exists)
			const int made = TlAddLane(TlIsFocus(_tlTrack));
			if (made < 0) return;
			_tlTrack = made;
		}
		if (auto* vk = TlValueTrack(_tlTrack)) {
			const bool zoom = TlIsZoom(_tlTrack);
			TlValueKey k;
			k.t = _tlHead;
			k.v = zoom ? _cs.focalMm : TlCurrentFocusM();
			if (zoom && !(k.v > 0)) return;
			if (!zoom) {  // (the user 2026-12-07: Point = the + mark, keyed so it can move; Link; Target)
				k.mode = _focusTrackMode == 3 && _focusTargetValid ? 3 : _focusTrackMode == 2 ? 2 : 0;
				k.u = _cs.focusU, k.v2 = _cs.focusV;
				if (k.mode == 3) k.target = _focusTarget;
			}
			for (int i = 0; i < static_cast<int>(vk->size()); ++i)
				if (std::abs((*vk)[static_cast<std::size_t>(i)].t - k.t) < 0.05) {
					k.ease = (*vk)[static_cast<std::size_t>(i)].ease;
					(*vk)[static_cast<std::size_t>(i)] = k, _tlKey = i;
					Notify(std::format("{} key at {:.1f} s replaced", zoom ? "Zoom" : "Focus", k.t));
					return;
				}
			vk->push_back(k);
			_tlKey = static_cast<int>(vk->size()) - 1;
			TlSortKeys(_tlTrack);
			Notify(zoom ? std::format("Zoom key {:.0f} mm at {:.1f} s", k.v, k.t) : std::format("Focus key ({}) at {:.1f} s", FocusModeLabel(k.mode, k.mode == 3 ? &k.target : nullptr), k.t));
			return;
		}
		TlKey k;
		if (!_adapter.GetCamera(k.pose)) { Notify("The camera's place is not known", true); return; }
		k.t = _tlHead;
		k.focalMm = _cs.focalMm;
		_tlTrack = std::clamp(_tlTrack, 0, static_cast<int>(_tl.cams.size()) - 1);
		_tlCam = _tlTrack;
		auto& keys = _tl.cams[static_cast<std::size_t>(_tlTrack)].keys;
		for (int i = 0; i < static_cast<int>(keys.size()); ++i)
			if (std::abs(keys[static_cast<std::size_t>(i)].t - k.t) < 0.05) {
				k.ease = keys[static_cast<std::size_t>(i)].ease;
				keys[static_cast<std::size_t>(i)] = k, _tlKey = i;
				Notify(std::format("Camera {} key at {:.1f} s replaced", _tlTrack + 1, k.t));
				return;
			}
		keys.push_back(k);
		_tlKey = static_cast<int>(keys.size()) - 1;
		TlSortKeys(_tlTrack);
		Notify(std::format("Camera {} key at {:.1f} s", _tlTrack + 1, k.t));
	}

	void Photomode::TlDeleteKey()
	{
		if (!TlSelEase()) return;
		TlSnap();
		if (auto* vk = TlValueTrack(_tlTrack)) {
			if (_tlKey >= 0 && _tlKey < static_cast<int>(vk->size())) vk->erase(vk->begin() + _tlKey);
			_tlKey = -1;
			return;
		}
		if (_tlTrack < 0 || _tlTrack >= static_cast<int>(_tl.cams.size())) return;
		auto& keys = _tl.cams[static_cast<std::size_t>(_tlTrack)].keys;
		if (_tlKey < 0 || _tlKey >= static_cast<int>(keys.size())) return;
		keys.erase(keys.begin() + _tlKey);
		_tlKey = -1;
	}

	// + Camera: a new camera row, selected, with its first key = the camera as it is now at the playhead (= a cut to it there).
	void Photomode::TlAddCamera()
	{
		TlSnap();
		const auto undoSize = _tlUndo.size();
		_tl.cams.emplace_back();
		_tlTrack = _tlCam = static_cast<int>(_tl.cams.size()) - 1;
		_tlKey = -1;
		TlAddKey();
		if (_tlUndo.size() > undoSize) _tlUndo.pop_back();  // (one undo step for the camera and its first key)
	}

	void Photomode::TlDeleteCamera(int cam)
	{
		if (cam < 0 || cam >= static_cast<int>(_tl.cams.size())) return;
		TlSnap();
		_tl.cams.erase(_tl.cams.begin() + cam);
		if (_tl.cams.empty()) _tl.cams.emplace_back();
		_tlTrack = _tlCam = std::clamp(cam - 1, 0, static_cast<int>(_tl.cams.size()) - 1);
		_tlKey = -1;
		Notify(std::format("Camera {} deleted", cam + 1));
	}

	void Photomode::TlRefreshFiles(bool force)
	{
		if (!force && GetTickCount64() < _tlFilesAt + 1000) return;
		_tlFilesAt = GetTickCount64();
		_tlFiles.clear();
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator(_dllDir / L"timelines", ec))
			if (e.is_regular_file(ec) && e.path().extension() == L".pmtimeline") _tlFiles.push_back(e.path());
		std::ranges::sort(_tlFiles, [](const auto& a, const auto& b) {
			std::error_code e1, e2;
			return std::filesystem::last_write_time(a, e1) > std::filesystem::last_write_time(b, e2);
		});
	}

	// the timeline's keys, rows, range and which take it plays (by file name), as the Save State lines
	void Photomode::TlSaveFile()
	{
		std::error_code ec;
		const auto dir = _dllDir / L"timelines";
		std::filesystem::create_directories(dir, ec);
		std::wstring take = L"Live world";
		const bool useTake = _tlUseTake && _replaySel >= 0 && static_cast<std::size_t>(_replaySel) < _replayTakes.size();
		if (useTake) take = _replayTakes[static_cast<std::size_t>(_replaySel)].stem().wstring();
		SYSTEMTIME t{};
		GetLocalTime(&t);
		auto f = dir / std::format(L"{} {:04}-{:02}-{:02} {:02}.{:02}.{:02}.pmtimeline", take, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		std::ofstream out(f, std::ios::binary);
		out << "photomode_timeline 1\n" << EncodeTimeline(_tl);
		if (useTake) {
			const auto u = _replayTakes[static_cast<std::size_t>(_replaySel)].filename().u8string();
			out << "tl_take " << std::string(u.begin(), u.end()) << "\n";
		}
		out.close();
		if (!out) { Notify("Could not save the timeline", true); return; }
		const auto u = f.stem().u8string();
		Notify("Timeline saved: " + std::string(u.begin(), u.end()));
		log::Info("timeline: saved {}", f.string());
		TlRefreshFiles(true);
	}

	void Photomode::TlLoadFile(const std::filesystem::path& f)
	{
		std::ifstream in(f, std::ios::binary);
		std::vector<std::string> lines;
		std::string take;
		for (std::string line; std::getline(in, line);) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.starts_with("tl_take ")) take = line.substr(8);
			else lines.push_back(line);
		}
		const auto tl = DecodeTimeline(lines);
		if (!tl) { Notify("That timeline could not be read", true); return; }
		if (_tlPlaying) TlStop(false);
		TlSnap();
		_tl = *tl, _tlHead = 0, _tlCam = _tlTrack = 0, _tlKey = -1;
		bool found = take.empty();
		if (!take.empty()) {
			RefreshReplayTakes();
			for (int i = 0; i < static_cast<int>(_replayTakes.size()); ++i) {
				const auto u = _replayTakes[static_cast<std::size_t>(i)].filename().u8string();
				if (std::string(u.begin(), u.end()) == take) {
					if (hookshot::WorldReplayStatus().state == 2 && i != _replaySel) StopReplay(false);
					_replaySel = i, _tlUseTake = true, found = true;
				}
			}
		} else {
			if (hookshot::WorldReplayStatus().state == 2) StopReplay(false);
			_tlUseTake = false;
		}
		const auto u = f.stem().u8string();
		Notify(found ? "Timeline loaded: " + std::string(u.begin(), u.end()) : std::format("Timeline loaded, but its take ({}) is gone: it plays on the live world", take), !found);
		if (!found) _tlUseTake = false;
		TlApplyAt(0, true);
		log::Info("timeline: loaded {} (take '{}' {})", f.string(), take, found ? "found" : "missing");
	}

	void Photomode::TlDeleteFile(int index)
	{
		if (index < 0 || static_cast<std::size_t>(index) >= _tlFiles.size()) return;
		std::error_code ec;
		std::filesystem::remove(_tlFiles[static_cast<std::size_t>(index)], ec);
		Notify(ec ? std::string("That timeline could not be deleted") : std::string("Timeline deleted"), static_cast<bool>(ec));
		TlRefreshFiles(true);
	}

	void Photomode::TlDeleteTake(int index)
	{
		if (index < 0 || static_cast<std::size_t>(index) >= _replayTakes.size()) return;
		const auto f = _replayTakes[static_cast<std::size_t>(index)];
		if (hookshot::WorldReplayStatus().state == 2) StopReplay(false);
		hookshot::WorldReplayClose();  // (an open take is mapped: Windows refuses to delete it)
		rec::TakeAudioOff();
		_replayState = 0;
		if (index == _replaySel) _tlUseTake = false;
		std::error_code ec;
		std::filesystem::remove(f, ec);
		auto w = f;
		for (const auto* ext : { L".wav", L".emits", L".map" }) w.replace_extension(ext), std::filesystem::remove(w, ec);
		if (std::filesystem::exists(f, ec)) { log::Info("replay: take NOT deleted '{}' ({})", f.string(), ec.message()); Notify("That take could not be deleted", true); return; }
		log::Info("replay: take deleted '{}'", f.string());
		const auto u = f.stem().u8string();
		Notify("Take deleted: " + std::string(u.begin(), u.end()));
		RefreshReplayTakes();
	}

	int* Photomode::TlSelEase()
	{
		if (auto* vk = TlValueTrack(_tlTrack)) return _tlKey >= 0 && _tlKey < static_cast<int>(vk->size()) ? &(*vk)[static_cast<std::size_t>(_tlKey)].ease : nullptr;
		if (_tlTrack < 0 || _tlTrack >= static_cast<int>(_tl.cams.size())) return nullptr;
		auto& keys = _tl.cams[static_cast<std::size_t>(_tlTrack)].keys;
		return _tlKey >= 0 && _tlKey < static_cast<int>(keys.size()) ? &keys[static_cast<std::size_t>(_tlKey)].ease : nullptr;
	}

	void Photomode::TlCutHere() {}  // (cuts are keys on another camera now)

	void Photomode::TlPlay()
	{
		if (!_cameraOn || _tlPlaying) return;
		bool anyKey = false;
		for (const auto& c : _tl.cams) anyKey |= !c.keys.empty();
		for (const auto* lanes : { &_tl.zooms, &_tl.focuses })
			for (const auto& l : *lanes) anyKey |= !l.keys.empty();
		if (!anyKey && !_tlUseTake) { Notify("Add a key first (+ KEY keeps the camera as it is now)", true); return; }
		if (_camPathPlaying) StopCameraPath(false);
		_durTyping.store(false, std::memory_order_relaxed);
		_tlPop = 0;
		StopLiveDof();
		if (_tlHead < TlRangeStart() - 0.01 || _tlHead >= TlRangeEnd() - 0.05) _tlHead = TlRangeStart();
		if (_tlUseTake) {
			if (hookshot::WorldReplayStatus().state == 0 && !StartReplay()) return;
			hookshot::WorldReplayLoop(false);  // (the timeline loops it, or holds its end)
			hookshot::WorldReplaySeek(_tlHead);
			hookshot::WorldReplayPause(false);
		}
		LARGE_INTEGER q{};
		QueryPerformanceCounter(&q);
		LARGE_INTEGER fq{};
		QueryPerformanceFrequency(&fq);
		_tlStartQpc = q.QuadPart + static_cast<std::int64_t>(_tlDelay * static_cast<double>(fq.QuadPart)), _tlStartHead = _tlHead, _tlEndAt = -1, _tlDir = 1;
		_tlPlaying = true;
		_camPathPlaying = true;  // (the camera-path guards: no photo key, fly keys held, focus override)
		_camPathElapsed = 0;
		_camPathWasClean = _clean;
		_camPathHideUiWas = _camPathHideUi;
		_recFromPath = _camPathRecord && StartRecording(L"replay");
		if (_recFromPath) _camPathHideUi = true;
		_camPathEscPrev = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
		_camPathSpacePrev = (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
		_camPathFocusM = 0;
		if (_camPathHideUi) {
			_clean = true;
			if (_hwnd) PostMessageW(_hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
		hookshot::SetFloorLimit(false, 0.0);
		hookshot::SetCameraPathActive(true);
		// the camera stays where it is until the playhead reaches a key (one right at the playhead counts: it is there now)
		_tlArmCam = _tlArmZoom = _tlArmFocus = false;
		TlArm(_tlHead, _tlHead, true);
		_tlArmPrev = _tlHead;
		PmCameraPose pose{};
		double focal = 0, focus = 0;
		if (TlEval(_tlHead, pose, focal, focus) && _tlArmCam) {
			if (!_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
			_adapter.SetCamera(pose);
		}
		if (_tlArmZoom && focal > 0 && std::abs(focal - _cs.focalMm) > 1e-3) _cs.focalMm = focal, ApplyFov();
		_camPathFocusM = _tlArmFocus ? static_cast<float>(focus) : 0.0F;
		if (TlFocusNow fn; _tlArmFocus && TlFocusAt(_tlHead, fn)) _tlFocusOv = fn;
		else _tlFocusOv = {};
		if (!_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
		log::Info("timeline: playing from {:.2f} s (length {:.1f} s, {} cameras, {} zoom and {} focus rows, take {}, record {}; keys drive camera {} zoom {} focus {} from the start)",
			_tlHead, TlLength(), _tl.cams.size(), _tl.zooms.size(), _tl.focuses.size(), _tlUseTake, _recFromPath, _tlArmCam, _tlArmZoom, _tlArmFocus);
	}

	void Photomode::TlStop(bool a_notify)
	{
		if (!_tlPlaying) return;
		_replayFromPath = false;
		_tlFocusOv = {};
		StopCameraPath(false);  // (also ends _tlPlaying, an export run, and holds the take)
		if (a_notify) Notify("Timeline paused");
		log::Info("timeline: stopped at {:.2f} s", _tlHead);
	}

	// Space plays / pauses while the Replay tab is open (or the timeline plays with its menus hidden). While Space is held after
	// that the fly keys stay held, so it does not fly the camera up as well (the user 2026-12-06).
	void Photomode::TimelineKeys()
	{
		const bool down = GameHasFocus() && (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
		const bool edge = down && !_tlSpaceWas;
		_tlSpaceWas = down;
		// right mouse held (flying the camera) + Space = fly up as everywhere else; Space alone = play / pause (the user 2026-12-06)
		const bool flying = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
		const bool hiddenOnReplay = _cameraOn && _clean && _cleanPanelWas && ActiveTabName() == "Replay";  // (HIDE PHOTOMODE: Space still plays)
		if (edge && !flying && (TimelineShown() || _tlPlaying || hiddenOnReplay) && !_durTyping.load(std::memory_order_relaxed) && !_takeNaming.load()) {
			if (_tlPlaying) TlStop(false);
			else TlPlay();
			_tlSpaceHold = true;
			_camPathSpacePrev = true;
		}
		if (_tlSpaceHold && !down) _tlSpaceHold = false;
		// On the Replay tab the camera only moves while the right mouse button is held (the user 2026-12-06): WASD, Space, Shift ...
		// are held otherwise, so Space can play / pause and the keys don't drift the camera while editing the timeline.
		const bool lockTab = TimelineShown() && !flying;
		// while it plays too: right mouse held = fly freely (the camera keys wait until it is let go; the user 2026-12-06: "let me
		// move around while the video plays using the same method")
		_tlFlying = flying && GameHasFocus() && _tlPlaying;
		const bool want = (_camPathPlaying && !_tlFlying) || (_tlSpaceHold && !flying) || lockTab;
		if (want != _tlFlyLock || (want && !hookshot::CameraPathActive())) {
			if (want || _tlFlyLock) hookshot::SetCameraPathActive(want);
			_tlFlyLock = want;
		}
	}

	void Photomode::UpdateTimeline()
	{
		if (!_cameraOn) { TlStop(false); return; }
		LARGE_INTEGER q{}, fq{};
		QueryPerformanceCounter(&q);
		QueryPerformanceFrequency(&fq);
		// a recorded run starts when the encoder is ready (about half a second), so the file holds all of it; then the start delay
		const bool arming = _recFromPath && _rec && !_rec->Ready() && !_rec->Finished() && GetTickCount64() - _recArmMs < 3000;
		if (arming) _tlStartQpc = q.QuadPart + static_cast<std::int64_t>(_tlDelay * static_cast<double>(fq.QuadPart));
		const double since = fq.QuadPart > 0 ? static_cast<double>(q.QuadPart - _tlStartQpc) / static_cast<double>(fq.QuadPart) : 0.0;
		const bool waiting = arming || since < 0;
		if (_tlUseTake) {
			const auto st = hookshot::WorldReplayStatus();
			if (waiting && !st.paused) hookshot::WorldReplayPause(true);
			else if (!waiting && st.paused && _tlEndAt < 0) hookshot::WorldReplayPause(false);
		}
		const double len = TlRangeEnd(), start = TlRangeStart();  // (In / Out, or the whole shot)
		const bool bounce = _tlEnd == 2 && !_tlUseTake;
		double head = _tlStartHead + std::max(0.0, since) * (bounce ? _tlDir : 1);
		// the take is the clock while it runs (it waits for its stand-ins at the start, and its speed applies)
		if (_tlUseTake && !waiting) {
			const auto st = hookshot::WorldReplayStatus();
			if (st.state == 2 && !st.paused && st.time < st.duration - 0.05) {
				head = st.time;
				_tlStartQpc = q.QuadPart, _tlStartHead = head;
			}
		}
		if (bounce && (head >= len || head <= start) && since > 0) {
			head = head >= len ? len : start;
			_tlDir = head >= len ? -1 : 1;
			_tlStartQpc = q.QuadPart, _tlStartHead = head;
		} else if (head >= len) {
			if (_tlEnd != 0) {
				head = start;
				_tlStartQpc = q.QuadPart, _tlStartHead = start;
				if (_tlUseTake) hookshot::WorldReplaySeek(start), hookshot::WorldReplayPause(false);
			} else {
				head = len;
				if (_tlEndAt < 0) _tlEndAt = NowSeconds();
			}
		}
		_tlHead = head;
		_camPathElapsed = head;
		// a jump back (loop) is not a pass over the keys in between
		if (std::abs(head - _tlArmPrev) < 1.0 || (bounce && head < _tlArmPrev)) TlArm(_tlArmPrev, head, false);
		else if (head < _tlArmPrev) TlArm(head, head, true);
		_tlArmPrev = head;
		PmCameraPose pose{};
		double focal = 0, focus = 0;
		if (TlEval(head, pose, focal, focus) && !_tlFlying && _tlArmCam) _adapter.SetCamera(pose);
		if (_tlArmZoom && focal > 0 && std::abs(focal - _cs.focalMm) > 1e-3) _cs.focalMm = focal, ApplyFov();
		_camPathFocusM = _tlArmFocus ? static_cast<float>(focus) : 0.0F;
		if (TlFocusNow fn; _tlArmFocus && TlFocusAt(head, fn)) _tlFocusOv = fn;
		else _tlFocusOv = {};
		if (_tlEndAt >= 0 && NowSeconds() - _tlEndAt >= (_camPathHideUi ? 0.25 : 0.0)) {
			TlStop(false);
			Notify("Timeline played to its end");
		}
	}

	void Photomode::TimelineCommand(const std::string& a)
	{
		std::istringstream ss(a);
		std::string sub;
		double v1 = -1, v2 = -1;
		ss >> sub >> v1 >> v2;
		if (sub == "key") TlAddKey();
		else if (sub == "del") TlDeleteKey();
		else if (sub == "cam") TlAddCamera();
		else if (sub == "delcam") TlDeleteCamera(static_cast<int>(v1));
		else if (sub == "play") TlPlay();
		else if (sub == "stop") TlStop(true);
		else if (sub == "head") TlApplyAt(v1, v2 != 0);  // tl head <s> [0 = scrub: the camera stays]
		else if (sub == "in") TlSetRange(false, v1 == 0);  // tl in [0 = clear]
		else if (sub == "out") TlSetRange(true, v1 == 0);
		else if (sub == "export") TlExport();
		else if (sub == "save") TlSaveFile();
		else if (sub == "open") { TlRefreshFiles(true); if (v1 >= 0 && v1 < static_cast<double>(_tlFiles.size())) TlLoadFile(_tlFiles[static_cast<std::size_t>(v1)]); }
		else if (sub == "focusat") {  // tl focusat <t>: logs the Focus row's mode there
			TlFocusNow fn;
			const bool on = TlFocusAt(v1, fn);
			log::Info("timeline: focus at {:.2f} s: {} mode {} + at {:.3f} {:.3f} target '{}' (kind {} track {})", v1, on ? "keyed" : "none", fn.mode, fn.u, fn.v, fn.target.name, fn.target.kind, fn.target.track);
		}
		else if (sub == "undo") { if (!_tlUndo.empty()) _tlRedo.push_back(_tl), _tl = _tlUndo.back(), _tlUndo.pop_back(), _tlKey = -1; }
		else if (sub == "redo") { if (!_tlRedo.empty()) _tlUndo.push_back(_tl), _tl = _tlRedo.back(), _tlRedo.pop_back(), _tlKey = -1; }
		else if (sub == "row") {  // tl row zoom|focus: add that row
			std::istringstream t2(a);
			std::string w, which;
			t2 >> w >> which;
			if (const int made = TlAddLane(which == "focus"); made >= 0) _tlTrack = made, _tlKey = -1;
		}
		else if (sub == "track") {  // tl track <camera 0..> | zoom [i] | focus [i]
			std::istringstream t2(a);
			std::string w, which;
			int li = 0;
			t2 >> w >> which >> li;
			_tlTrack = which == "zoom" ? kTlZoom + li : which == "focus" ? kTlFocus + li : std::clamp(std::atoi(which.c_str()), 0, static_cast<int>(_tl.cams.size()) - 1);
			if (_tlTrack < kTlZoom) _tlCam = _tlTrack;
			_tlKey = -1;
		} else if (sub == "sel") _tlKey = static_cast<int>(v1);
		else if (sub == "take") _tlUseTake = v1 > 0.5;
		else if (sub == "loop") _tlEnd = std::clamp(static_cast<int>(v1), 0, 2);
		else if (sub == "delay") _tlDelay = std::clamp(v1, 0.0, 10.0);
		else if (sub == "len") _tl.length = std::clamp(v1, 2.0, 3600.0);
		else if (sub == "ease") {
			if (auto* vk = TlValueTrack(_tlTrack)) { if (_tlKey >= 0 && _tlKey < static_cast<int>(vk->size())) (*vk)[static_cast<std::size_t>(_tlKey)].ease = std::clamp(static_cast<int>(v1), 0, 5); }
			else if (_tlTrack >= 0 && _tlTrack < static_cast<int>(_tl.cams.size())) {
				auto& keys = _tl.cams[static_cast<std::size_t>(_tlTrack)].keys;
				if (_tlKey >= 0 && _tlKey < static_cast<int>(keys.size())) keys[static_cast<std::size_t>(_tlKey)].ease = std::clamp(static_cast<int>(v1), 0, 5);
			}
		} else if (sub == "eval") {  // tl eval <t>: logs the camera / zoom / focus there (no change)
			PmCameraPose p{};
			double f = 0, fo = 0;
			const bool ok = TlEval(v1, p, f, fo);
			log::Info("timeline eval {:.2f} s: camera {} {} at {:.2f} {:.2f} {:.2f} yaw {:.1f} pitch {:.1f}, zoom {:.1f}, focus {:.2f}", v1, TlLiveCam(v1) + 1, ok,
				p.position[0], p.position[1], p.position[2], p.yaw, p.pitch, f, fo);
			return;
		} else if (sub == "clear") {
			TlStop(false);
			_tl = TimelineData{}, _tlHead = 0, _tlCam = _tlTrack = 0, _tlKey = -1;
		}
		std::istringstream enc(EncodeTimeline(_tl));
		for (std::string line; std::getline(enc, line);) log::Info("timeline: {}", line);
		PmCameraPose cp{};
		_adapter.GetCamera(cp);
		std::array<float, 3> link{};
		const bool haveLink = hookshot::PlayerPosition(link);
		log::Info("timeline: head {:.2f} s, length {:.1f} s, range {:.2f}..{:.2f}, track {} key {}, playing {}, take {}, undo {} redo {}, camera {:.2f} {:.2f} {:.2f} yaw {:.1f}, focal {:.0f}, focus {:.2f} (lock {:.2f}), live Link {}",
			_tlHead, TlLength(), TlRangeStart(), TlRangeEnd(), _tlTrack, _tlKey, _tlPlaying, _tlUseTake, _tlUndo.size(), _tlRedo.size(), cp.position[0], cp.position[1], cp.position[2], cp.yaw, _cs.focalMm,
			TlCurrentFocusM(), _afLockM, haveLink ? std::format("{:.2f} {:.2f} {:.2f}", link[0], link[1], link[2]) : std::string("?"));
	}

	// Save State lines: tl_len <s>, tl_cam (starts a camera), tl_key t px py pz pitch yaw roll upm hfov focal focus ease,
	// tl_zoom t mm ease, tl_focus t m ease
	std::string Photomode::EncodeTimeline(const TimelineData& tl)
	{
		std::string s = std::format("tl_len {:.3f}\n", tl.length);
		s += std::format("tl_range {:.4f} {:.4f}\n", tl.inT, tl.outT);
		for (const auto& c : tl.cams) {
			s += c.on ? "tl_cam\n" : "tl_cam 0\n";
			for (const auto& k : c.keys)
				s += std::format("tl_key {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.4f} {:.6f} {:.4f} {:.3f} {:.3f} {}\n", k.t, k.pose.position[0],
					k.pose.position[1], k.pose.position[2], k.pose.pitch, k.pose.yaw, k.pose.roll, k.pose.unitsPerMeter, k.pose.hfovDeg, k.focalMm, k.focusM, k.ease);
		}
		// a Zoom / Focus row starts with tl_zoomtrack / tl_focustrack <on>; its keys follow
		for (const auto& l : tl.zooms) {
			s += std::format("tl_zoomtrack {}\n", l.on ? 1 : 0);
			for (const auto& k : l.keys) s += std::format("tl_zoom {:.4f} {:.3f} {}\n", k.t, k.v, k.ease);
		}
		for (const auto& l : tl.focuses) {
			s += std::format("tl_focustrack {}\n", l.on ? 1 : 0);
			for (const auto& k : l.keys)
				s += std::format("tl_focus {:.4f} {:.3f} {} {} {:.4f} {:.4f} {} {:.4f} {:.4f} {:.4f} {} {} {:.4f} {:.4f} {:.4f} {}\n", k.t, k.v, k.ease, k.mode, k.u, k.v2,
					k.target.kind, k.target.spot[0], k.target.spot[1], k.target.spot[2], k.target.id, k.target.track, k.target.offset[0], k.target.offset[1],
					k.target.offset[2], k.target.name);
		}
		return s;
	}

	std::optional<Photomode::TimelineData> Photomode::DecodeTimeline(const std::vector<std::string>& lines)
	{
		TimelineData tl;
		tl.cams.clear();
		bool any = false;
		for (const auto& line : lines) {
			std::istringstream in(line);
			std::string key;
			in >> key;
			if (key == "tl_len") {
				in >> tl.length;
				any = true;
			} else if (key == "tl_cam") {
				if (true) {
					tl.cams.emplace_back();
					int on = 1;
					if (in >> on) tl.cams.back().on = on != 0;
				}
				any = true;
			} else if (key == "tl_rows") {  // (saves of 2026-12-06: one Zoom and one Focus row, shown / eye)
				int a = 0, b = 0, c = 1, d = 1;
				in >> a >> b >> c >> d;
				if (a && tl.zooms.empty()) tl.zooms.push_back({ {}, c != 0 });
				if (b && tl.focuses.empty()) tl.focuses.push_back({ {}, d != 0 });
				any = true;
			} else if (key == "tl_zoomtrack" || key == "tl_focustrack") {
				auto& lanes = key == "tl_zoomtrack" ? tl.zooms : tl.focuses;
				int on = 1;
				in >> on;
				lanes.push_back({ {}, on != 0 });
				any = true;
			} else if (key == "tl_range") {
				in >> tl.inT >> tl.outT;
				any = true;
			} else if (key == "tl_key" && !tl.cams.empty()) {
				TlKey k;
				in >> k.t >> k.pose.position[0] >> k.pose.position[1] >> k.pose.position[2] >> k.pose.pitch >> k.pose.yaw >> k.pose.roll
					>> k.pose.unitsPerMeter >> k.pose.hfovDeg >> k.focalMm >> k.focusM >> k.ease;
				if (in) k.ease = std::clamp(k.ease, 0, 5), tl.cams.back().keys.push_back(k);
			} else if (key == "tl_zoom" || key == "tl_focus") {
				TlValueKey k;
				in >> k.t >> k.v >> k.ease;
				const bool ok = static_cast<bool>(in);
				if (key == "tl_focus") {  // (the focus mode fields; older lines end after the ease: a fixed distance)
					int mode = -1;
					if (in >> mode) {
						k.mode = std::clamp(mode, -1, 3);
						auto& tg = k.target;
						in >> k.u >> k.v2 >> tg.kind >> tg.spot[0] >> tg.spot[1] >> tg.spot[2] >> tg.id >> tg.track >> tg.offset[0] >> tg.offset[1] >> tg.offset[2];
						std::getline(in, tg.name);
						if (!tg.name.empty() && tg.name.front() == ' ') tg.name.erase(0, 1);
					}
				}
				auto& lanes = key == "tl_zoom" ? tl.zooms : tl.focuses;
				if (lanes.empty()) lanes.emplace_back();  // (older saves: keys with no row line)
				if (ok && (k.v > 0 || k.mode >= 0)) k.ease = std::clamp(k.ease, 0, 5), lanes.back().keys.push_back(k);
				any = true;
			}
		}
		if (!any) return std::nullopt;
		if (tl.cams.empty()) tl.cams.emplace_back();
		const auto byT = [](const auto& a, const auto& b) { return a.t < b.t; };
		for (auto& c : tl.cams) std::stable_sort(c.keys.begin(), c.keys.end(), byT);
		for (auto* lanes : { &tl.zooms, &tl.focuses })
			for (auto& l : *lanes) std::stable_sort(l.keys.begin(), l.keys.end(), byT);
		tl.length = std::clamp(tl.length, 2.0, 3600.0);
		return tl;
	}

	void Photomode::UpdateCameraCollision()
	{
		if (!_camCollision) {
			_colValid = _colFloorValid = false;
			hookshot::SetFloorLimit(false, 0.0);
			return;
		}
		const bool floating = _cameraOn && !_seq.Active() && !TiledActive() && _adapter.IsFreeCamera() && _adapter.Has(PM_CAP_CAMERA_READ) &&
			_adapter.Has(PM_CAP_CAMERA_WRITE);
		if (!floating) hookshot::SetFloorLimit(false, 0.0);
		// The live blur and blur photos move the camera a few cm over the lens opening every frame. Those are not the user
		// flying: taken for a move down near the "floor" they were undone, which pushed the camera up a little each frame
		// (a stutter when zoomed in) and restarted the live blur before it could build up.
		if (floating && (_ldof.active || _job.dof)) {
			hookshot::SetFloorLimit(false, 0.0);  // (the floor limit clamped the lens positions below the base pose, which restarted the run)
			return;
		}
		PmCameraPose p{};
		float        grid[64];
		const int    n = floating && _renderer && _depthEnabled ? _renderer->DepthGrid(grid, 64) : 0;
		if (!n || !_adapter.GetCamera(p)) {
			_colValid = false;
			hookshot::SetFloorLimit(false, 0.0);
			return;
		}
		// A jump (Go A / Go B, a Save State load, a path's end) is not a flight: measured against the old pose it was
		// taken back whole when the new place is close to something, and the old floor limit held the camera up.
		// ESTIMATE: more than 2 m between two presents counts as a jump.
		if (_colValid) {
			const double upmJ = p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
			if (std::hypot(p.position[0] - _colPose.position[0], p.position[1] - _colPose.position[1], p.position[2] - _colPose.position[2]) > 2.0 * upmJ) {
				_colValid = _colFloorValid = false;
				hookshot::SetFloorLimit(false, 0.0);
			}
		}
		// Inner 4x4 grid (rows 2..5, cols 2..5): take the 3rd-nearest sample so 1-2 stray grass/hair pixels don't snag the camera.
		std::array<double, 16> inner{};
		int                    innerN = 0;
		if (n == 64) {
			for (int gy = 2; gy <= 5; ++gy)
				for (int gx = 2; gx <= 5; ++gx) {
					const float gval = grid[gy * 8 + gx];
					if (gval >= 0) inner[static_cast<std::size_t>(innerN++)] = DepthToMetres(gval);
				}
		} else {
			for (int i = 0; i < n && innerN < 16; ++i)
				if (grid[i] >= 0) inner[static_cast<std::size_t>(innerN++)] = DepthToMetres(grid[i]);
		}
		// Nothing measurable in view (sky): no limit at all. Left on, the last floor limit stopped the camera descending past
		// the old floor's height (off a ledge, downhill) until ground came back into view; the old pose must not be kept either.
		if (innerN < 3) {
			_colValid = false;
			hookshot::SetFloorLimit(false, 0.0);
			return;
		}
		std::sort(inner.begin(), inner.begin() + innerN);
		const double nearest = inner[2];  // 3rd-nearest inner sample (robust against single-pixel edges)
		if (nearest > 1e8) {
			_colValid = false;
			hookshot::SetFloorLimit(false, 0.0);
			return;
		}
		const bool moved = _colValid && (std::abs(p.position[0] - _colPose.position[0]) > 1e-4F ||
		                                 std::abs(p.position[1] - _colPose.position[1]) > 1e-4F ||
		                                 std::abs(p.position[2] - _colPose.position[2]) > 1e-4F);
		const bool horizMoved = _colValid && (std::abs(p.position[0] - _colPose.position[0]) > 1e-4F ||
		                                      std::abs(p.position[1] - _colPose.position[1]) > 1e-4F);
		const bool movingDown = _colValid && (p.position[2] < _colPose.position[2] - 1e-4F);
		const bool fovChanged = _colValid && std::abs(p.hfovDeg - _colPose.hfovDeg) > 0.05F;
		// Ground floor: sample only the bottom 2 rows (rows 6..7) within 4.5 m below the camera and take the median height.
		// Never push a stationary camera (zooming in/out must not affect collision), never bounce upward when holding Shift,
		// and reject sudden abyss drops while descending so Shift+move can't break through thin terrain.
		bool nearFloor = false;
		{
			constexpr double kDeg = 3.14159265358979323846 / 180.0;
			const double upm = p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
			if (!fovChanged) {
				const double tanX = std::tan(std::clamp(static_cast<double>(p.hfovDeg), 1.0, 170.0) * kDeg / 2), tanY = tanX * _bbHeight / std::max(1u, _bbWidth);
				const double cp = std::cos(p.pitch * kDeg), sp = std::sin(p.pitch * kDeg);
				std::array<double, 16> floorSamples{};
				int                    floorN = 0;
				for (int i = 48; i < n && n == 64; ++i) {
					if (grid[i] < 0) continue;
					const double z = DepthToMetres(grid[i]);
					if (z <= 0 || z > 4.5) continue;
					const double v = 1.0 - ((i / 8) + 0.5) / 8.0 * 2.0;      // up in the picture
					const double dz = (cp * v * tanY + sp) * z;              // metres above the camera (roll ignored)
					if (dz < -0.08) floorSamples[static_cast<std::size_t>(floorN++)] = p.position[2] + dz * upm;
				}
				if (floorN >= 3) {
					std::sort(floorSamples.begin(), floorSamples.begin() + floorN);
					const double newFloor = floorSamples[static_cast<std::size_t>(floorN / 2)];
					// Reject sudden >1.5 m floor drops while descending (camera poked into a thin terrain seam / grass)
					const bool abyssDrop = _colFloorValid && movingDown && newFloor < _colFloor - 1.5 * upm;
					if (!abyssDrop) {
						if (!_colFloorValid) {
							_colFloor = newFloor;
						} else if (newFloor > _colFloor) {
							// Never raise the floor while resting near it (prevents cobblestone/grass bounce when sliding with Shift)
							if (horizMoved && p.position[2] > _colFloor + 0.40 * upm) _colFloor = std::min(newFloor, _colFloor + 0.10 * upm);
						} else {
							if (horizMoved || !movingDown) _colFloor = newFloor;
						}
						_colFloorAt[0] = p.position[0], _colFloorAt[1] = p.position[1];
						_colFloorValid = true;
					}
				} else if (_colFloorValid && std::hypot(p.position[0] - _colFloorAt[0], p.position[1] - _colFloorAt[1]) > 3.0 * upm) {
					_colFloorValid = false;
				}
			}
			// Never set floorZ above the camera's current Z: guarantees zero upward bounce on Shift+slide and zero bump on zoom.
			const double lowest = std::min(_colFloor + 0.25 * upm, static_cast<double>(p.position[2]));
			nearFloor = _colFloorValid && p.position[2] <= _colFloor + 0.35 * upm;
			hookshot::SetFloorLimit(_colFloorValid, lowest);
		}
		static constexpr double kLimit = 0.35;  // metres
		if (moved && !fovChanged && nearest < kLimit && nearest < _colMin - 1e-4) {
			// Only the part of the move that goes towards what is in view is taken back, so the camera slides along the
			// ground or a wall (undoing the whole move made it stick and stutter when flown low).
			constexpr double kDeg = 3.14159265358979323846 / 180.0;
			double fw[3] = { std::cos(p.pitch * kDeg) * std::cos(p.yaw * kDeg), std::cos(p.pitch * kDeg) * std::sin(p.yaw * kDeg), nearFloor ? 0.0 : std::sin(p.pitch * kDeg) };
			const double flen = std::hypot(fw[0], fw[1], fw[2]);
			if (flen > 1e-6) {
				for (int i = 0; i < 3; ++i) fw[i] /= flen;
				double along = 0;
				for (int i = 0; i < 3; ++i) along += (p.position[i] - _colPose.position[i]) * fw[i];
				if (along > 0) {
					for (int i = 0; i < 3; ++i) p.position[i] = static_cast<float>(p.position[i] - along * fw[i]);
					_adapter.SetCamera(p);
					if (!_colWarned) {
						_colWarned = true;
						log::Info("camera collision: something is {:.2f} m from the lens; the camera slides along it", nearest);
					}
					_colPose = p;
					return;
				}
			}
		}
		_colPose = p;
		_colMin = nearest;
		_colValid = true;
	}

	void Photomode::StopLiveDof()
	{
		if (!_ldof.on) return;
		if (_ldof.active && _adapter.Has(PM_CAP_CAMERA_WRITE)) _adapter.SetCamera(_ldof.base);
		if (_renderer) _renderer->SetAccumulate(-1.0F);
		_ldof = {};
		hookshot::SetLensSampling(_job.dof || TiledActive());
	}

	void Photomode::UpdateLiveDof()
	{
		struct LensFlag  // (the Hookshot freeze must not take lens sampling for flying)
		{
			Photomode* p;
			~LensFlag() {
			hookshot::SetLensSampling(p->_ldof.active || p->_job.dof || p->TiledActive());
			hookshot::SetPhotoCapture(p->_seq.Active() || p->_job.dof || p->TiledActive());
		}
		} lensFlag{ this };
		const bool want = _renderer && _cameraOn && _cs.dof && _liveDof && _liveRealDof && _depthEnabled && TimeFrozen() &&
			!_seq.Active() && !TiledActive() && !EditBlurOff() &&
			_adapter.Native(PM_CAP_CAMERA_READ) && _adapter.Native(PM_CAP_CAMERA_WRITE) && _adapter.IsFreeCamera();
		PmCameraPose p{};
		if (!want || !_adapter.GetCamera(p)) {
			StopLiveDof();
			return;
		}
		const double upm = p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
		const double sig = _cs.focalMm * 1000.0 + cam::FNumber(_cs) * 7.0 + _cs.focusU * 3.0 + _cs.focusV * 5.0 + _cs.focus * 11.0 +
			_fxFog * 13.0 + _fxFogBright * 17.0 + _fxFogSat * 19.0 + _fxDepth * 23.0 + _fxHue * 0.029 + _fxRain * 29.0 + _fxSnow * 31.0 + _fxWind * 37.0 + _fxLightning * 41.0 + _fxClouds * 43.0;
		auto moved = [](const PmCameraPose& a, const PmCameraPose& b) {
			double d = 0;
			for (int i = 0; i < 3; ++i) d += std::abs(a.position[i] - b.position[i]);
			return d > 1e-4 || std::abs(a.yaw - b.yaw) > 0.01 || std::abs(a.pitch - b.pitch) > 0.01 || std::abs(a.roll - b.roll) > 0.01;
		};
		if (!_ldof.on) {
			_ldof.on = true;
			_ldof.base = _ldof.lastSet = p;
			_ldof.stillSince = _now;
			_ldof.sig = sig;
			_renderer->SetAccumulate(-1.0F);
			return;
		}
		if (moved(p, _ldof.lastSet)) {  // the user moved the camera: its new place (our lens offset taken back out), wait for stillness
			for (int i = 0; i < 3; ++i) _ldof.base.position[i] += p.position[i] - _ldof.lastSet.position[i];
			_ldof.base.yaw += p.yaw - _ldof.lastSet.yaw;
			_ldof.base.pitch += p.pitch - _ldof.lastSet.pitch;
			_ldof.base.roll += p.roll - _ldof.lastSet.roll;
			_ldof.base.hfovDeg = p.hfovDeg;
			if (_ldof.active) _adapter.SetCamera(_ldof.base);
			_ldof.lastSet = _ldof.active ? _ldof.base : p;
			_ldof.active = false;
			_ldof.n = 0;
			_ldof.stillSince = _now;
			_renderer->SetAccumulate(-1.0F);
			return;
		}
		if (sig != _ldof.sig) {  // a lens setting changed (zoom, aperture, focus): like a move. The camera goes back to its place and
			// the screen blur shows until the lens has been still for a moment. (It used to start again at once: the starting
			// picture was then taken from a shifted camera and before the game had drawn the new zoom: a double exposure.)
			_ldof.sig = sig;
			if (_ldof.active) {
				_adapter.SetCamera(_ldof.base);
				PmCameraPose back{};
				_ldof.lastSet = _adapter.GetCamera(back) ? back : _ldof.base;
			}
			_ldof.active = false;
			_ldof.n = 0;
			_ldof.stillSince = _now;
			_renderer->SetAccumulate(-1.0F);
			return;
		}
		if (_now - _ldof.stillSince < 0.4) {
			_renderer->SetAccumulate(-1.0F);
			return;
		}
		if (_ldof.n == 0) {  // the lens for this run: aperture and focus distance, as a photo would use them
			double focus = cam::kFocusM[static_cast<std::size_t>(_cs.focus)] * upm;
			if (_afMode) {
				const float d = AfDistance();
				if (d <= 0 && hookshot::Active()) {
					_ldof.focusM = 0;
					return;  // the scene's depth can be unavailable during a camera cut; retry before locking focus
				}
				if (d > 0) focus = d;
			}
			_ldof.focusUnits = focus;
			_ldof.focusM = focus / upm;
			_ldof.apertureUnits = cam::ApertureDiameterUnits(_cs.focalMm, cam::FNumber(_cs), upm);
		}
		constexpr int kN = 96;  // (64 at first, then 128 with kHold 3: 6 s to finish was too long; each has a small say, see kMaxStep)
		// Each lens position is held for kHold presents and only the last of them is blended in: the game shows a camera
		// a few presents after it is set, and its temporal anti-aliasing smears a camera that jumps every frame (streaks).
		// The kN positions are averaged with equal weight, then the picture is held and the camera goes back: blending on
		// for ever (a running average over a cycling lens position) made the blurred areas wander ("breathing").
		constexpr int   kHold = 2;  // (4 with Hookshot's frame generation on, then 3; 2 is NOT yet checked in game for streaks)
		constexpr float kKeep = 1e-6F;  // (blend nothing in: the picture so far stays)
		// It starts from the screen blur of the view as it stands (weight kPrior positions) and the real positions are blended
		// in on top, in a scattered order: the picture goes from the estimate to the real thing without ever passing through
		// a sharper or a doubled state (in ring order the blur grew from nothing every time the camera stopped).
		constexpr float kPrior = 6.0F;
		// No single position may change the picture by more than 1/24: the first ones went in at 1/7, 1/8 ... and every one
		// shifts whatever is out of focus, which showed as a shake each time the camera stopped.
		constexpr float kMaxStep = 1.0F / 24.0F;
		_ldof.prior = _ldof.n == 0;
		if (_ldof.prior) {
			if (!_renderer->SetAccumulate(1.0F)) {  // this renderer can't: the screen blur instead
				_ldof.active = _ldof.prior = false;
				return;
			}
			_ldof.active = true;
			++_ldof.n;
			return;
		}
		const int       m = _ldof.n - 1, pos = m / kHold, sub = m % kHold;
		PmCameraPose    got{};
		if (pos >= kN) {  // done
			if (m == kN * kHold) {
				_adapter.SetCamera(_ldof.base);
				_ldof.lastSet = _adapter.GetCamera(got) ? got : _ldof.base;
				++_ldof.n;
			}
			_renderer->SetAccumulate(kKeep);
			return;
		}
		const float alpha = sub == kHold - 1 ? std::min(kMaxStep, 1.0F / (kPrior + static_cast<float>(pos + 1))) : kKeep;
		if (!_renderer->SetAccumulate(alpha)) {  // this renderer can't: the screen blur instead
			_ldof.active = false;
			return;
		}
		if (sub == 0) {
			const PmCameraPose s = FromPose(cam::ApertureSample(ToPose(_ldof.base), (pos * 37) % kN, kN, _ldof.apertureUnits, _ldof.focusUnits), _ldof.base);
			_adapter.SetCamera(s);
			_ldof.lastSet = _adapter.GetCamera(got) ? got : s;  // (what the adapter reports back, so its rounding is not taken for a move)
		}
		_ldof.active = true;
		++_ldof.n;
	}

	void Photomode::SetPanelOpen(bool open)
	{
		_panelOpen = open && _cameraOn;
		_lwClickRow = -1;
		_openCell = -1;
		if (_panelOpen) {
			_focusPicking = false;
			std::scoped_lock l(_mouseLock);
			_mouseX = _clientW * 0.5F;
			_mouseY = _clientH * 0.55F;
		} else {
			if (_draggingDayHour) {
				_dayHour = -1;
				_draggingDayHour = false;
			}
			_lwDrag = -1;
			_sceneSliderPreview.reset();
			_durTyping.store(false, std::memory_order_relaxed);  // (a duration being typed must not keep the number keys)
			SaveIfDirty(_now + 10.0);  // closing the panel saves, like the mod
		}
		UpdateInputBlock();
	}

	void Photomode::SetFocusPicking(bool on)
	{
		_focusPicking = on && _cameraOn && !_panelOpen;
		if (_focusPicking) {
			std::scoped_lock l(_mouseLock);
			_mouseX = _view.x + _cs.focusU * _view.w;
			_mouseY = _view.y + _cs.focusV * _view.h;
		}
		UpdateInputBlock();
	}

	void Photomode::SetFocusPoint(float u, float v)
	{
		_focusRetarget = _focusTrackMode == 3;  // (Target: pick what is at the new point once it is measured)
		_cs.focusU = std::clamp(u, 0.0F, 1.0F);
		_cs.focusV = std::clamp(v, 0.0F, 1.0F);
		if (_afMode) {
			_afProbeAfter = _afProbeUntil = 0;
			_afLockM = 0;
			if (hookshot::Active()) {
				StopLiveDof();  // selecting the same point must also allow a fresh autofocus
				_afProbeAfter = _now + 0.12;
				_afProbeUntil = _now + 2.0;
				_afNotifyPending = true;
				MarkDirty();
				return;
			}
			const float d = TraceAtFocus();
			PmCameraPose p{};
			const float  upm = _adapter.GetCamera(p) && p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0F;
			if (d > 0) {
				Notify(std::format("Focus {}", cam::FocusLabel(d / upm)));
				LockFocus(d, p);
			} else _afNotifyPending = _adapter.Has(PM_CAP_TRACE);
		}
		MarkDirty();
	}

	void Photomode::LockFocus(float units, const PmCameraPose& p)
	{
		const double upm = p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
		_afLockM = static_cast<float>(units / upm);
		_afLockPose = _afLastPose = p;
		_afLockU = _cs.focusU;
		_afLockV = _cs.focusV;
		_afNextMeasure = _now + 0.5;
		// Target: a new focus point (F, a click) picks what is there now
		if (_focusRetarget && _focusTrackMode == 3 && units > 0.0F) {
			_focusRetarget = false;
			(void)LockFocusToCurrentSpot(true);
		}
	}

	// what the + mark is on now: the spot (camera axes), then the nearest Studio character, the take's recorded thing (a replay
	// plays) or live character within reach of it; else the spot itself (a tree, a wall)
	bool Photomode::PickFocusTarget(FocusTarget& out, double& distM, bool notify)
	{
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) {
			if (notify) Notify("Camera unavailable for focus lock");
			return false;
		}
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 1.0;
		double z = 0.0;
		float raw = 0.0F;
		if (_renderer && _renderer->DepthProbe(raw)) {
			const double m = DepthToMetres(raw);
			if (m > 0.15 && m < 250.0) z = m;
		}
		if (!(z > 0.15) && _afLockM > 0.15F) z = static_cast<double>(_afLockM);
		if (!(z > 0.15)) {
			const float u = TraceAtFocus();
			if (u > 0.0F) z = static_cast<double>(u) / upm;
		}
		if (!(z > 0.15)) {
			if (notify) Notify("Aim at a surface (or press F to pick a spot) first");
			return false;
		}
		z = std::clamp(z, 0.15, 250.0);
		const cam::Pose pose{ { cp.position[0], cp.position[1], cp.position[2] }, cp.pitch, cp.yaw, cp.roll };
		const auto fwd = cam::Forward(pose), right = cam::Right(pose), up = cam::Up(pose);
		const double tx = std::tan(cp.hfovDeg * 3.14159265358979 / 360.0);
		const double ty = tx * _view.h / std::max(1.0F, _view.w);
		const double nx = (_cs.focusU * 2.0 - 1.0) * tx, ny = (1.0 - _cs.focusV * 2.0) * ty;
		const std::array<double, 3> S{ cp.position[0] + (fwd.x + right.x * nx + up.x * ny) * z * upm, cp.position[1] + (fwd.y + right.y * nx + up.y * ny) * z * upm,
			cp.position[2] + (fwd.z + right.z * nx + up.z * ny) * z * upm };
		distM = z;
		out = {};
		out.kind = 0, out.spot = S, out.name = "the spot";
		// reach (ESTIMATES): 1 m sideways of a thing's root, from 0.5 m under it to 2.5 m over it (its body); 0.5 m of a Studio joint
		const double reachH = 1.0 * upm, below = 0.5 * upm, above = 2.5 * upm;
		double best = 1e30;
		for (const auto& a : _sceneActors) {
			std::array<float, 3> pos = a.position;
			if (!hookshot::SceneActorPosition(a.id, pos)) continue;
			double d = 1e30;
			hookshot::SceneJointPoints pts;
			if (hookshot::SceneActorJoints(a.id, pts))
				for (const auto& j : pts)
					if (j.valid) d = std::min(d, std::hypot(j.position[0] - S[0], j.position[1] - S[1], j.position[2] - S[2]) * 2.0);
			const double dz = S[2] - pos[2];
			if (dz >= -below && dz <= above) d = std::min(d, std::hypot(S[0] - pos[0], S[1] - pos[1]));
			if (d <= reachH && d < best) {
				best = d;
				out.kind = 1, out.id = a.id, out.name = hookshot::SceneActorLabel(a);
				out.offset = { S[0] - pos[0], S[1] - pos[1], S[2] - pos[2] };
			}
		}
		const bool replay = hookshot::WorldReplayStatus().state == 2;
		if (out.kind == 0 && replay) {
			std::string name;
			const std::array<float, 3> g{ static_cast<float>(S[0]), static_cast<float>(S[2]), static_cast<float>(S[1]) };
			const int tr = hookshot::WorldReplayNearestTrack(g, static_cast<float>(reachH), static_cast<float>(below), static_cast<float>(above), name);
			std::array<float, 3> at{};
			if (tr >= 0 && hookshot::WorldReplayTrackIndexPlace(tr, at)) {
				out.kind = 2, out.track = tr, out.name = name;
				out.offset = { S[0] - at[0], S[1] - at[2], S[2] - at[1] };
			}
		}
		if (out.kind == 0 && !replay) {  // (while a take plays the live characters are hidden)
			std::vector<hookshot::WorldCharacter> wc;
			if (hookshot::WorldCharacters(wc))
				for (const auto& c : wc) {
					const double dz = S[2] - c.position[2];
					const double d = std::hypot(S[0] - c.position[0], S[1] - c.position[1]);
					if (dz >= -below && dz <= above && d <= reachH && d < best) {
						best = d;
						out.kind = 3, out.id = c.actor, out.name = c.name;
						out.offset = { S[0] - c.position[0], S[1] - c.position[1], S[2] - c.position[2] };
					}
				}
		}
		if (out.kind >= 2) {  // (a readable name: the model's pack without its kind)
			std::string n = out.name;
			if (const auto dot = n.find('.'); dot != std::string::npos) n = n.substr(0, dot);
			for (const std::string_view pre : { "Enemy_", "Npc_", "Obj_", "Animal_", "Weapon_", "Item_", "Player_" })
				if (n.starts_with(pre)) {
					n = pre == "Player_" ? std::string("Link") : n.substr(pre.size());
					break;
				}
			for (auto& ch : n) if (ch == '_') ch = ' ';
			out.name = n;
		}
		return true;
	}

	bool Photomode::LockFocusToCurrentSpot(bool notify)
	{
		FocusTarget t;
		double z = 0;
		if (!PickFocusTarget(t, z, notify)) return false;
		_focusTarget = t, _focusTargetValid = true;
		_focusTrackMode = 3;
		_focusTrackDistM = static_cast<float>(z);
		if (notify) Notify(std::format("Focus follows {} ({:.2f} m)", t.name, z));
		log::Info("focustrack: target {} (kind {}, track {}, id {:x}) at {:.2f} m", t.name, t.kind, t.track, t.id, z);
		return true;
	}

	bool Photomode::FocusTargetPlace(const FocusTarget& t, std::array<double, 3>& out, double) const
	{
		std::array<double, 3> base{};
		switch (t.kind) {
		case 0: out = t.spot; return true;
		case 1: {
			const auto it = std::ranges::find(_sceneActors, t.id, &hookshot::SceneActor::id);
			if (it == _sceneActors.end()) return false;
			std::array<float, 3> pos = it->position;
			(void)hookshot::SceneActorPosition(it->id, pos);
			base = { pos[0], pos[1], pos[2] };
			break;
		}
		case 2: {
			std::array<float, 3> g{};
			if (hookshot::WorldReplayStatus().state != 2 || !hookshot::WorldReplayTrackIndexPlace(t.track, g)) return false;
			base = { g[0], g[2], g[1] };
			break;
		}
		case 3: {
			std::array<float, 3> p{};
			if (!hookshot::WorldActorPlace(t.id, p)) return false;
			base = { p[0], p[1], p[2] };
			break;
		}
		default: return false;
		}
		out = { base[0] + t.offset[0], base[1] + t.offset[1], base[2] + t.offset[2] };
		return true;
	}

	void Photomode::UpdateFocusTrack()
	{
		const bool ov = _tlFocusOv.active;
		const int mode = ov ? _tlFocusOv.mode : _focusTrackMode;
		if (ov && mode == 0) {  // a Point key: the + mark goes where the keys put it (the autofocus follows it)
			_cs.focusU = std::clamp(_tlFocusOv.u, 0.0F, 1.0F);
			_cs.focusV = std::clamp(_tlFocusOv.v, 0.0F, 1.0F);
		}
		if (!_cameraOn || mode <= 0) {
			_focusTrackDistM = 0.0F;
			return;
		}
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) {
			_focusTrackDistM = 0.0F;
			return;
		}
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 1.0;
		std::array<double, 3> target{};
		bool haveTarget = false;
		if (mode == 2) {  // Link
			std::array<float, 3> pos{}, g{};
			if (hookshot::WorldReplayStatus().state == 2 && hookshot::WorldReplayTrackPlace("Player_", g)) {
				// a take plays: Link as the take draws him (the live actor stays where the take was started)
				target = { g[0], g[2], g[1] + 1.1 * upm };  // (1.1 m: ESTIMATE, between child and adult head height)
				haveTarget = true;
			} else if (!hookshot::PlayerPosition(pos)) (void)hookshot::LivePlayerAsset();
			if (!haveTarget && hookshot::PlayerPosition(pos)) {
				const int pa = hookshot::LivePlayerAsset();
				const auto& assets = hookshot::SceneAssets();
				const bool child = pa >= 0 && static_cast<std::size_t>(pa) < assets.size() && assets[static_cast<std::size_t>(pa)].pack == "Player_Child";
				target = { pos[0], pos[1], pos[2] + (child ? 0.90 : 1.35) * upm };
				haveTarget = true;
			}
		} else if (mode == 3) {
			if (ov) haveTarget = _tlFocusOv.hasTarget && FocusTargetPlace(_tlFocusOv.target, target, upm);
			else haveTarget = _focusTargetValid && FocusTargetPlace(_focusTarget, target, upm);
		}
		if (!haveTarget) {  // (lost: the + mark's autofocus takes over)
			_focusTrackDistM = 0.0F;
			return;
		}
		const cam::Pose pose{ { cp.position[0], cp.position[1], cp.position[2] }, cp.pitch, cp.yaw, cp.roll };
		const auto fwd = cam::Forward(pose);
		const double planeM = ((target[0] - cp.position[0]) * fwd.x + (target[1] - cp.position[1]) * fwd.y + (target[2] - cp.position[2]) * fwd.z) / upm;
		_focusTrackDistM = static_cast<float>(std::clamp(planeM, 0.15, 250.0));
	}

	std::string Photomode::FocusModeLabel(int mode, const FocusTarget* t) const
	{
		if (mode == 2) return "Link";
		if (mode == 3) return t ? "Target: " + t->name : std::string("Target");
		return "Point (+)";
	}

	std::vector<std::string> Photomode::FocusTrackOptions() const
	{
		return { "Point (+)", "Link", _focusTrackMode == 3 && _focusTargetValid ? "Target: " + _focusTarget.name : std::string("Target (what the + is on)") };
	}

	int Photomode::FocusTrackIndex() const { return _focusTrackMode == 2 ? 1 : _focusTrackMode == 3 ? 2 : 0; }

	// 0 Point, 1 Link, 2 Target (picks what the + mark is on now)
	void Photomode::SelectFocusTrack(int index)
	{
		if (index <= 0) {
			_focusTrackMode = 0;
			_focusTargetValid = false;
			_focusTrackDistM = 0.0F;
			Notify("Focus follows the + mark");
			return;
		}
		if (index == 1) {
			_focusTrackMode = 2;
			(void)hookshot::LivePlayerAsset();  // ensures player position hook is installed even before Studio/Lights are opened
			UpdateFocusTrack();
			Notify(_focusTrackDistM > 0.0F ? std::format("Focus follows Link ({:.2f} m)", _focusTrackDistM) : std::string("Focus follows Link"));
			log::Info("focustrack: tracking Link (dist {:.2f} m)", _focusTrackDistM);
			return;
		}
		if (!LockFocusToCurrentSpot(true)) Notify("Aim the + at something first", true);
	}

	float Photomode::AfDistance() const
	{
		if (_focusTrackDistM > 0.0F) {
			PmCameraPose p{};
			const double upm = _adapter.GetCamera(p) && p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
			return static_cast<float>(_focusTrackDistM * upm);
		}
		if (_afMode && _afLockM > 0) {
			PmCameraPose p{};
			const double upm = _adapter.GetCamera(p) && p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
			return static_cast<float>(_afLockM * upm);
		}
		return TraceAtFocus();
	}

	// the user 2026-11-27: "the background focus thing ... its flashing the blur on and off" while zooming. The shader's autofocus
	// picked the nearest depth at the focus mark every frame; a zoom slides the mark between the subject and the background,
	// so the focus jumped between them. Now the distance is measured once and held: zooming (a lens change) keeps it; the
	// camera moving, or another focus point, lets go and it is measured again once the camera has been still for 0.25 s.
	// It is NOT re-measured while the camera stands still (the user: flashing "focused on links forehead and am not moving": the
	// per-frame autofocus flipped between his forehead and what is behind it at the edge). A walking subject: press focus again.
	void Photomode::UpdateFocusLock()
	{
		if (!_cameraOn || !_afMode || _afNotifyPending) {  // (pending: a new focus point is being measured; that sets the lock)
			_afLockM = 0;
			return;
		}
		// photomode moves the camera itself, or focus is tracked. A playing path stops this only when its Focus Points drive
		// the focus: otherwise the distance measured before Play stayed for the whole glide. Now the lock lets go as the
		// camera moves (the shader focuses each frame, as when flying) and is measured again once the camera is still.
		if (_ldof.active || _job.dof || TiledActive() || _seq.Active() || (_camPathPlaying && _camPathFocusM > 0.0F) || _focusTrackDistM > 0.0F) return;
		// playing (the timeline or a take) with the focus on the + mark: focus every frame, things move under it (the user
		// 2026-12-07: the thrown bomb stayed blurry, the distance held from before)
		if (_tlPlaying || (hookshot::WorldReplayStatus().state == 2 && !hookshot::WorldReplayStatus().paused)) { _afLockM = 0; return; }
		PmCameraPose p{};
		if (!_adapter.GetCamera(p)) return;
		auto moved = [](const PmCameraPose& a, const PmCameraPose& b) {
			double d = 0;
			for (int i = 0; i < 3; ++i) d += std::abs(a.position[i] - b.position[i]);
			return d > 1e-3 || std::abs(a.yaw - b.yaw) > 0.02 || std::abs(a.pitch - b.pitch) > 0.02 || std::abs(a.roll - b.roll) > 0.02;
		};
		if (moved(p, _afLastPose)) _afStillSince = _now;
		_afLastPose = p;
		// A character or item that appears, goes or is moved changes what the focus point lies on (a Save State load
		// measured before its characters were back and kept the background's distance): let go and measure again.
		{
			std::uint64_t sig = 1469598103934665603ULL;
			auto mix = [&sig](std::uint64_t v) { sig = (sig ^ v) * 1099511628211ULL; };
			for (const auto& s : _sceneActors) {
				std::array<float, 3> at{};
				const bool there = hookshot::SceneActorPosition(s.id, at);
				mix(s.id);
				mix(there ? 1 : 0);
				if (there)
					for (float v : at) mix(static_cast<std::uint64_t>(std::llround(static_cast<double>(v) * 10.0)));  // (10 cm steps of the game's units)
			}
			if (sig != _afSceneSig) {
				_afSceneSig = sig;
				_afLockM = 0;
				_afNextMeasure = _now + 0.5;  // (ESTIMATE: time for a new model to be drawn into the depth)
				return;
			}
		}
		if (_afLockM > 0 && (moved(p, _afLockPose) || _cs.focusU != _afLockU || _cs.focusV != _afLockV)) _afLockM = 0;
		if (_afLockM > 0 || _now - _afStillSince < 0.25 || _now < _afNextMeasure) return;
		const float d = TraceAtFocus();
		if (d > 0) LockFocus(d, p);
		else _afNextMeasure = _now + 0.25;
	}

	void Photomode::UpdateInputBlock() { _adapter.SetGameInputBlocked(_panelOpen || _helpOpen || _focusPicking || _poseMode || FileDialogOpen()); }
	bool Photomode::FileDialogOpen() const { return _recipeDialogOpen.load() || _pickingFolder.load() || GetTickCount64() < _dialogClosedMs + 400; }

	void Photomode::ApplyTimeScale(bool announce)
	{
		static constexpr double kSlow[] = { 0.5, 0.25, 0.1, 0.05, 0.01 };
		const double eff = _baseTimeScale * (_slowMotion ? kSlow[std::clamp(_slowIndex, 0, 4)] : 1.0);
		_adapter.SetTimeScale(static_cast<float>(eff));
		if (announce) Notify(std::format("Time {:.3g}x{}", eff, _slowMotion ? " (slow-mo)" : ""));
	}

	// ---- vertical frames rendered sideways ----
	bool Photomode::WantRotate() const
	{
		const auto& a = cam::kAspects[static_cast<std::size_t>(std::clamp(_cs.aspect, 0, static_cast<int>(cam::kAspects.size()) - 1))];
		return _cameraOn && _vertical == 0 && a.w > 0 && a.h > a.w && _adapter.CanViewRoll();
	}

	void Photomode::UpdateView()
	{
		const bool  rot = WantRotate();
		const float roll = rot ? kViewRoll : 0.0F;
		if (roll != _sentViewRoll) {
			_adapter.SetViewRoll(roll);
			_sentViewRoll = roll;
			log::Info("view: vertical frame {}", rot ? "rendered sideways (full resolution)" : "upright");
		}
		const float W = static_cast<float>(std::max<std::uint32_t>(1, _bbWidth)), H = static_cast<float>(std::max<std::uint32_t>(1, _bbHeight));
		_view.rot = rot;
		if (rot) {  // the upright frame is H wide and W tall: scaled so its crop fills the screen, centred
			const auto  c = cam::CropRect(static_cast<int>(H), static_cast<int>(W), _cs.aspect);
			const float s = std::min(W / std::max(1, c.w), H / std::max(1, c.h));
			_view.w = H * s;
			_view.h = W * s;
			_view.x = (W - _view.w) * 0.5F;
			_view.y = (H - _view.h) * 0.5F;
		} else {
			_view.x = _view.y = 0;
			_view.w = W;
			_view.h = H;
		}
	}

	bool Photomode::GetViewCamera(PmCameraPose& cp) const
	{
		if (!_adapter.GetCamera(cp)) return false;
		if (_view.rot && _bbWidth && _bbHeight) {  // the game's horizontal FOV spans the frame's height
			const double t = std::tan(cp.hfovDeg * 3.14159265358979 / 360.0) * _bbHeight / _bbWidth;
			cp.hfovDeg = static_cast<float>(std::atan(t) * 360.0 / 3.14159265358979);
		}
		return true;
	}

	void Photomode::RecordShownCamera()
	{
		_poseHistAt = (_poseHistAt + 1) % _poseHist.size();
		_poseHistOk[_poseHistAt] = GetViewCamera(_poseHist[_poseHistAt]);
	}

	bool Photomode::GetShownCamera(PmCameraPose& cp, bool a_overlay) const
	{
		const std::size_t n = _poseHist.size();
		// presents between the camera we set and the picture on screen: 2.5 with the game's frame generation off (3.2, verified by the
		// user). With it on: 0.5, measured on Longshot 4.0 fullscreen 4K (lab lagfs 2026-12-06, the user's settings; a light's icon
		// tracked against a fixed spot of scenery while the camera turned: 1.0 / 2.2 / 3.7 / 4.7 / 6.4 video frames behind at 2.5 / 5 /
		// 8 / 10.5 / 14, i.e. zero at about 0.5). (The earlier 10.5 came from a measurement that added up frame-to-frame shifts and
		// drifted.) `fxlag <n>` sets a fixed value, `fxlag -1` auto.
		float want = _shownLag >= 0.0F ? _shownLag : hookshot::FrameGenRunning() ? 0.5F : 2.5F;
		if (a_overlay && _iconLagSel > 0) want = static_cast<float>(_iconLagSel - 1) * 0.5F;
		const float lag = std::clamp(want, 0.0F, static_cast<float>(n - 2));
		const auto  k0 = static_cast<std::size_t>(lag);
		const float t = lag - static_cast<float>(k0);
		const std::size_t i0 = (_poseHistAt + n - k0) % n, i1 = (_poseHistAt + n - k0 - 1) % n;
		if (!_poseHistOk[i0]) return GetViewCamera(cp);
		cp = _poseHist[i0];
		if (t <= 0.0F || !_poseHistOk[i1]) return true;
		const PmCameraPose& b = _poseHist[i1];
		auto ang = [t](float a, float c) { float d = std::remainder(c - a, 360.0F); return a + d * t; };
		for (int i = 0; i < 3; ++i) cp.position[i] += (b.position[i] - cp.position[i]) * t;
		cp.pitch = cp.pitch + (b.pitch - cp.pitch) * t;
		cp.yaw = ang(cp.yaw, b.yaw);
		cp.roll = ang(cp.roll, b.roll);
		return true;
	}

	bool Photomode::GetFxCamera(PmCameraPose& cp) const
	{
		if (TiledActive() && _tiled.pan) {
			cp = _tiled.baseTilePose;
			return true;
		}
		if (_job.dof) {
			cp = _job.base;
			return true;
		}
		if (_ldof.active) {
			cp = _ldof.base;
			return true;
		}
		return GetShownCamera(cp);
	}

	void Photomode::ToRender(float u, float v, float& ru, float& rv) const
	{
		if (!_view.rot) {
			ru = u;
			rv = v;
		} else if constexpr (kRotMap > 0) {
			ru = v;
			rv = 1.0F - u;
		} else {
			ru = 1.0F - v;
			rv = u;
		}
	}

	// Distance to the focus point in world units: the adapter's ray trace when it has one, else the game's depth buffer
	// at that point (universal; metres times the camera's units per metre, or 100).
	float Photomode::TraceAtFocus() const
	{
		float u, v;
		ToRender(_cs.focusU, _cs.focusV, u, v);
		const float traced = _adapter.Has(PM_CAP_TRACE) ? _adapter.TraceDistance(u, v) : 0.0F;
		PmCameraPose cp{};
		const double upm = _adapter.GetCamera(cp) && cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		float raw = 0;
		double m = 0;
		if (_renderer && _depthEnabled && _renderer->DepthProbe(raw)) m = DepthToMetres(raw);
		if (m <= 0) return traced > 0 ? traced : 0.0F;
		// The sky (nothing drawn at the focus point): infinity, as a camera's autofocus would settle. It used to count as "no
		// answer", and the lens-position blur then fell back to the manual focus distance (everything out of focus).
		if (m > 5e4) return traced > 0 ? traced : static_cast<float>(1e5 * upm);
		// A trace that stops within a metre of the lens while the picture there is much farther away hit something
		// that isn't drawn (the player's collision, a camera blocker: "Focus 0.2 m" on a distant tree): trust the picture.
		if (traced > 0 && !(traced < upm && m * upm > traced * 3.0)) return traced;
		return static_cast<float>(m * upm);
	}

	// Device depth -> metres, as the film shader does (the DEPTH tab's projection and planes, or the game's profile).
	double Photomode::DepthToMetres(float d) const
	{
		static constexpr double kNear[] = { 0.0001, 0.0003, 0.001, 0.003, 0.01, 0.03, 0.05, 0.1, 0.2, 0.5, 1.0 };  // (sub-mm: emulated consoles' depth scales)
		static constexpr double kFar[] = { 100, 300, 1000, 3000, 10000 };
		const double n = kNear[std::clamp(_nearIndex, 0, 10)], f = kFar[std::clamp(_farIndex, 0, 4)];
		const bool   reversed = _depthProj == 1 || (_depthProj == 0 && depth::GetStatus().reversed != 0);
		if (reversed) return d <= 1e-7F ? 1e5 : n / d;
		return d >= 0.9999999F ? 1e5 : n * f / (f - d * (f - n));
	}

	void Photomode::Upright(const std::uint8_t*& data, std::uint32_t& pitch, std::uint32_t& w, std::uint32_t& h)
	{
		if (!_view.rot) return;
		const std::uint32_t ow = h, oh = w;  // the upright frame
		_rotBuf.resize(static_cast<std::size_t>(ow) * oh * 4);
		auto* out = reinterpret_cast<std::uint32_t*>(_rotBuf.data());
		for (std::uint32_t Y = 0; Y < h; ++Y) {
			const auto* in = reinterpret_cast<const std::uint32_t*>(data + static_cast<std::size_t>(Y) * pitch);
			if constexpr (kRotMap > 0) {  // rendered (X, Y) -> frame (h - 1 - Y, X)
				std::uint32_t* o = out + (h - 1 - Y);
				for (std::uint32_t X = 0; X < w; ++X, o += ow) *o = in[X];
			} else {            // rendered (X, Y) -> frame (Y, w - 1 - X)
				std::uint32_t* o = out + static_cast<std::size_t>(w - 1) * ow + Y;
				for (std::uint32_t X = 0; X < w; ++X, o -= ow) *o = in[X];
			}
		}
		data = _rotBuf.data();
		pitch = ow * 4;
		w = ow;
		h = oh;
	}

	void Photomode::ApplyFov()
	{
		if (!_cameraOn) return;
		const auto sensors = SensorFormats();
		const auto& s = sensors[static_cast<std::size_t>(std::clamp(_cs.sensor, 0, static_cast<int>(sensors.size()) - 1))];
		const float fov = static_cast<float>(HorizontalFovDeg(s.widthMm, _cs.focalMm));
		if (fov == _sentHfov) return;
		_sentHfov = fov;
		_adapter.SetHorizontalFov(fov);
	}

	// The universal camera can zoom for real: its shader patch is in and no adapter sets the FOV.
	bool Photomode::UniversalZoom() const { return _cameraOn && !_adapter.Has(PM_CAP_FOV) && ucam::CanTile(); }
	bool Photomode::CanZoom() const { return _adapter.Has(PM_CAP_FOV) || ucam::CanTile(); }

	void Photomode::Zoom(int dir)
	{
		if (!CanZoom()) {  // never a crop: say why instead
			static double last = -10;
			if (_now - last > 3) {
				last = _now;
				Notify("This game can't zoom yet: start it once with photomode (Always Ready), then the lens zooms for real", true);
			}
			return;
		}
		const auto stops = cam::FocalStops(cam::LensOf(_cs));
		auto       it = std::lower_bound(stops.begin(), stops.end(), _cs.focalMm - 0.01);
		int        i = static_cast<int>(it - stops.begin());
		if (dir > 0 && i < static_cast<int>(stops.size()) && std::abs(stops[static_cast<std::size_t>(i)] - _cs.focalMm) < 0.01) ++i;
		if (dir < 0) --i;
		i = std::clamp(i, 0, static_cast<int>(stops.size()) - 1);
		_cs.focalMm = stops[static_cast<std::size_t>(i)];
		ApplyFov();
		MarkDirty();
	}

	void Photomode::SetHotsample(int idx)
	{
		_hotsample.End();
		_hsRamp.active = false;
		if (_hotsampleIndex && _adapter.CanSetResolution()) _adapter.SetResolution(0, 0);  // the game's own resolution again
		_hotsampleIndex = 0;
		if (idx <= 0) return;
		RECT rc{};
		GetClientRect(_hwnd, &rc);
		const auto& asp = cam::kAspects[static_cast<std::size_t>(std::clamp(_cs.aspect, 0, static_cast<int>(cam::kAspects.size()) - 1))];
		double       aspect = asp.w ? static_cast<double>(asp.w) / asp.h : (rc.bottom > 0 ? static_cast<double>(rc.right) / rc.bottom : 16.0 / 9.0);
		// Hookshot draws its own 16:9 picture inside whatever window it gets: the window keeps its shape there and the
		// photo is cut to the frame as usual (a 4:5 window gave the whole game screen with bars, and lost depth and the HUD filter)
		if (hookshot::Active() && rc.bottom > 0) aspect = static_cast<double>(rc.right) / rc.bottom;
		if (WantRotate()) aspect = 1.0 / aspect;  // rendered sideways: the game's frame is the vertical frame turned on its side
		// the long side of the frame: a multiple of the current window, or a fixed 8K / 16K
		const int longNow = std::max<int>(rc.right, rc.bottom);
		int       longSide = 0;
		switch (idx) {
		case 1: longSide = longNow * 2; break;
		case 2: longSide = longNow * 3; break;
		case 3: longSide = longNow * 4; break;
		case 4: longSide = 7680; break;
		default: longSide = 15360; break;
		}
		longSide = std::min(longSide, 16384);
		const int w = aspect >= 1.0 ? longSide : static_cast<int>(std::lround(longSide * aspect));
		const int h = aspect >= 1.0 ? static_cast<int>(std::lround(longSide / aspect)) : longSide;
		// Never jump straight there: ramp up, at most doubling the pixels per step, measuring the game's video memory
		// after each step and stopping before it would run out (UpdateHotsampleRamp). An 8K jump froze the PC.
		const auto vi = vram::Query();
		_hsRamp = {};
		_hsRamp.active = true;
		_hsRamp.targetW = w;
		_hsRamp.targetH = h;
		_hsRamp.prevPixels = static_cast<double>(_bbWidth) * _bbHeight;
		_hsRamp.prevUsage = vi.ok ? static_cast<double>(vi.usage) : 0.0;
		_hsRamp.startPixels = _hsRamp.prevPixels;
		_hsRamp.startUsage = _hsRamp.prevUsage;
		_hotsampleIndex = idx;
		_lastHotsample = idx;
		log::Info("hotsample: target {}x{}; VRAM {} {:.2f} of {:.2f} GB at {}x{}", w, h, vi.ok ? "now" : "unknown", vi.usage / 1e9, vi.budget / 1e9, _bbWidth, _bbHeight);
		if (!vi.ok) {  // can't measure: allow only a modest size
			const double s = std::sqrt(std::min(1.0, (4.0 * _hsRamp.prevPixels) / (static_cast<double>(w) * h)));
			_hsRamp.targetW = static_cast<int>(w * s);
			_hsRamp.targetH = static_cast<int>(h * s);
		}
		if (vi.ok && vi.usage > vi.budget * (_vramLimit - 0.15)) {  // already near the limit: not even the first step
			_hsRamp.active = false;
			_hotsampleIndex = 0;
			Notify(std::format("Not enough free video memory to hotsample ({:.1f} of {:.1f} GB in use)", vi.usage / 1e9, vi.budget / 1e9), true);
			return;
		}
		HotsampleStep();
		Notify(std::format("Hotsampling towards {}x{} ({}), checking video memory...", _hsRamp.targetW, _hsRamp.targetH, asp.w ? asp.label : std::string_view("window")));
	}

	// One ramp step: at most twice the pixels of the last measured size, never past the target.
	void Photomode::HotsampleStep()
	{
		const double target = static_cast<double>(_hsRamp.targetW) * _hsRamp.targetH;
		const double next = std::min(target, std::max(_hsRamp.prevPixels, 1.0) * 2.0);
		const double s = std::sqrt(next / target);
		ApplyHotsampleSize(static_cast<int>(std::lround(_hsRamp.targetW * s)), static_cast<int>(std::lround(_hsRamp.targetH * s)));
		_hsRamp.nextCheck = _now + 3.0;  // let the game rebuild its targets at the new size first
	}

	void Photomode::ApplyHotsampleSize(int w, int h)
	{
		w &= ~1;
		h &= ~1;
		_hsRamp.curW = w;
		_hsRamp.curH = h;
		if (_adapter.CanSetResolution()) _adapter.SetResolution(w, h);  // games that render at their own resolution setting
		if (_hotsample.Active()) _hotsample.Resize(w, h);
		else if (!_hotsample.Begin(_hwnd, w, h)) {  // and let the window grow past the screen (Windows clamps it otherwise)
			Notify("Hotsampling failed (no game window yet?)", true);
			_hsRamp.active = false;
			_hotsampleIndex = 0;
		}
		log::Info("hotsample: step {}x{}", w, h);
	}

	// Every frame while hotsampling: grow step by step while the measured video memory says the next step fits, and
	// drop straight back to normal if the card gets close to full (the watchdog).
	void Photomode::UpdateHotsampleRamp()
	{
		if (!_hotsampleIndex) return;
		const auto vi = vram::Query();
		if (vi.ok && vi.usage > vi.budget * std::min(_vramLimit + 0.07, 0.92)) {
			log::Info("hotsample: VRAM {:.2f} of {:.2f} GB at {}x{}: stopping", vi.usage / 1e9, vi.budget / 1e9, _hsRamp.curW, _hsRamp.curH);
			SetHotsample(0);
			Notify(std::format("Video memory almost full ({:.1f} of {:.1f} GB): hotsampling stopped", vi.usage / 1e9, vi.budget / 1e9), true);
			return;
		}
		if (!_hsRamp.active || _now < _hsRamp.nextCheck) return;
		const double pixels = static_cast<double>(_bbWidth) * _bbHeight;  // what the game actually renders now
		const double target = static_cast<double>(_hsRamp.targetW) * _hsRamp.targetH;
		if (!vi.ok || pixels >= target * 0.97) {  // (the window can come out a few pixels short of the ask)
			_hsRamp.active = false;
			Notify(std::format("Hotsampling {}x{}: shoot, then turn it off{}", _bbWidth, _bbHeight,
				vi.ok ? std::format(" (video memory {:.1f} of {:.1f} GB)", vi.usage / 1e9, vi.budget / 1e9) : std::string()));
			return;
		}
		// video memory per pixel, from the last two measured sizes (at least the average so far: never optimistic)
		const double used = static_cast<double>(vi.usage);
		double       perPixel = pixels > _hsRamp.prevPixels + 1 ? (used - _hsRamp.prevUsage) / (pixels - _hsRamp.prevPixels) : 0.0;
		// the larger of the last step's cost and the average since the start, plus 25%: memory is still being allocated
		// for a while after a resize, so a single step under-reads (SH2: 321 bytes/pixel measured, ~410 real)
		if (pixels > _hsRamp.startPixels + 1) perPixel = std::max(perPixel, (used - _hsRamp.startUsage) / (pixels - _hsRamp.startPixels));
		perPixel = std::max(perPixel, 0.0) * 1.25;
		const double nextPixels = std::min(target, pixels * 2.0);
		const double limit = vi.budget * _vramLimit;
		const double projected = used + perPixel * (nextPixels - pixels);
		log::Info("hotsample: at {}x{} VRAM {:.2f} GB, {:.0f} bytes/pixel, next {:.1f} MP -> {:.2f} GB (limit {:.2f})", _bbWidth, _bbHeight, used / 1e9, perPixel,
			nextPixels / 1e6, projected / 1e9, limit / 1e9);
		_hsRamp.prevPixels = pixels;
		_hsRamp.prevUsage = used;
		if (projected <= limit) {
			HotsampleStep();
			return;
		}
		// the full next step won't fit: go as far as the memory allows (if that's still worth it), then stop
		const double fit = perPixel > 0 ? pixels + (limit - used) / perPixel : pixels;
		_hsRamp.active = false;
		if (fit > pixels * 1.15) {
			const double s = std::sqrt(fit / target);
			ApplyHotsampleSize(static_cast<int>(_hsRamp.targetW * s), static_cast<int>(_hsRamp.targetH * s));
		}
		Notify(std::format("Hotsampling capped at about {}x{} to stay within video memory: shoot, then turn it off", _hsRamp.curW, _hsRamp.curH), true);
	}

	void Photomode::StartCapture()
	{
		if (_seq.Active()) return;
		if (!_renderer) {
			Notify("Not ready: photomode hasn't attached to the game's renderer yet", true);
			return;
		}
		_job = {};
		const bool canStep = CanStepTime();
		const bool canDof = _adapter.Has(PM_CAP_CAMERA_READ) && _adapter.Has(PM_CAP_CAMERA_WRITE) && _adapter.IsFreeCamera();
		// the shutter is no longer a user-facing long exposure: a photo is Clean Shot frames + blur samples (kLongExposure
		// keeps the old path for the tests)
		cam::State cs = _cs;
		// A slow shutter while time runs: a real long exposure (motion blur from what moves), made of the frames that happen
		// while the shutter is open; time is not frozen for it. Otherwise the shutter only sets brightness (Realistic Exposure).
		// (frozen or not: a slow shutter lets time run while it is open, as a real camera would see the scene move, then the
		// freeze comes back)
		const bool liveLong = cam::ShutterSeconds(_cs) >= 1.0 / 30.0;
		const bool unfreezeForShutter = liveLong && TimeFrozen();
		// (a long exposure is the game simply running for the shutter's time, every frame taken: the camera is not moved over
		// the lens opening for it, which shook the whole picture; the screen blur stays on those frames)
		const bool dof = _cs.dof && canDof && !liveLong;
		if (!kLongExposure) cs.shutterBlur = liveLong;
		const int n0 = liveLong ? std::max(cam::SubframeCount(cs, false, 1.0 / _frameDt, false), dof ? 8 : 1)
			: cam::SubframeCount(cs, canStep || (dof && _adapter.Has(PM_CAP_FREEZE)), 1.0 / _frameDt, dof);  // (blur samples need a frozen scene, not time stepping)
		if (liveLong) log::Info("shoot: long exposure {:.3f} s with time running: {} live frames{}", cam::ShutterSeconds(_cs), n0, unfreezeForShutter ? " (unfrozen for it)" : "");
		const int nMotion = cam::SubframeCount(cs, canStep, 1.0 / _frameDt, false);

		// Clean Shot: more frames with time frozen (and our own sub-pixel offset where the free camera's patch is in);
		// the plan is run by the same sequencer as a long exposure, so Sub-frames / Settle / depth of field all still apply
		FramePlanIn pin;
		pin.samples = n0;
		pin.motionSamples = nMotion;
		pin.canStep = canStep;
		pin.shutterBlur = cs.shutterBlur;
		pin.clean = CleanShotFrames(_cs.cleanShot);
		pin.jitterAvailable = ucam::CanJitter();
		pin.settle = _cs.settle;
		const FramePlanOut fp = PlanFrames(pin);
		const int          n = liveLong ? 1 << 30 : fp.frames;  // (a long exposure ends on the clock, not on a count)

		ShutterPlan plan;
		plan.samples = n;
		plan.shutterSeconds = cs.shutterBlur ? cam::ShutterSeconds(_cs) : 0.0;
		plan.stepTime = fp.stepTime;
		plan.settleFrames = liveLong ? 0 : fp.settle;
		_job.jitter = fp.jitter && !liveLong;
		if (liveLong) {
			plan.stepTime = false;
			_job.live = true;
			_job.liveSeconds = cam::ShutterSeconds(_cs);
		}
		if (_job.jitter) ApplyJitter(0);

		if (!_cameraOn && !_shot.hud && _cs.hideHud && _adapter.Has(PM_CAP_HUD) && _adapter.IsHudVisible()) {
			_adapter.SetHudVisible(false);
			_job.restoreHud = true;
			plan.settleFrames = std::max(plan.settleFrames, 2);
		}
		if (_sRigsSent && _sRigsAuto && !_sLights.empty()) {  // studio stands and housings leave the shot first
			_adapter.StudioShowRigs(false);
			_sRigsSent = false;
			plan.settleFrames = std::max(plan.settleFrames, 3);
		}
		if (unfreezeForShutter) {
			FreezeTime(false);
			_job.refreeze = true;
			plan.settleFrames = std::max(plan.settleFrames, 4);  // (the world gets moving before the shutter opens)
		}
		if ((fp.wantFreeze || (dof && n0 > 1)) && !liveLong && !_shot.noFreeze && !TimeFrozen() && (canStep || _adapter.Has(PM_CAP_FREEZE))) {
			FreezeTime(true);
			_job.restoreFrozen = true;
		}
		_job.samples = n;
		_job.timeStep = fp.timeStep;
		_job.stepSeconds = static_cast<float>(plan.shutterSeconds / n);

		if (dof && _adapter.GetCamera(_job.base)) {
			const double upm = _job.base.unitsPerMeter > 0 ? _job.base.unitsPerMeter : 100.0;
			double       focus = cam::kFocusM[static_cast<std::size_t>(_cs.focus)] * upm;  // 0 = infinity
			if (_afMode) {
				const float d = AfDistance();
				if (d > 0) focus = d;
			}
			_job.dof = true;
			_job.focusUnits = focus;
			_job.apertureUnits = cam::ApertureDiameterUnits(_cs.focalMm, cam::FNumber(_cs), upm);
			_adapter.SetCamera(FromPose(cam::ApertureSample(ToPose(_job.base), 0, n, _job.apertureUnits, _job.focusUnits), _job.base));
			if (!plan.stepTime) {
				plan.stepTime = true;  // the sequencer then waits between samples for the moved camera to render
				plan.settleFrames = std::max(1, _cs.settle);
			}
		} else if (_cs.dof && !canDof && n == 1 && !(_liveDof && depth::GetStatus().found)) {
			// say why the photo has no blur, once per camera session is enough
			static bool told = false;
			if (!told) Notify("No depth buffer found yet, so this photo has no depth of field");
			told = true;
		}

		_job.tag = std::wstring(L"f") + std::to_wstring(static_cast<int>(std::lround(cam::FNumber(_cs) * 10))) + L"_" +
		           [&] {
					   auto s = cam::ShutterLabel(cam::ShutterSeconds(_cs));
					   std::erase(s, '"');
					   std::replace(s.begin(), s.end(), '/', '-');
					   return std::wstring(s.begin(), s.end()) + L"s";
				   }() +
		           L"_iso" + std::to_wstring(cam::Iso(_cs));
		_seq.Start(plan);
		if (liveLong) log::Info("capture: every frame for {:.2f} s, time running, {}x{}", _job.liveSeconds, _bbWidth, _bbHeight);
		else log::Info("capture: {} frames (clean {}, motion {}, time {}{}{}), settle {}, {}x{}", n, pin.clean, nMotion, TimeFrozen() ? "frozen" : "running", _job.timeStep ? ", stepped" : "",
			_job.jitter ? ", sub-pixel jitter" : "", plan.settleFrames, _bbWidth, _bbHeight);
		if (n > 1 && !liveLong) NotifyProgress(std::format("Shooting 0/{}{}", n, _job.dof ? " (depth of field)" : ""));
	}

	void Photomode::OnCaptureStep()
	{
		const int k = _seq.Captured();  // index of the next sample
		if (_job.dof) {
			_adapter.SetCamera(FromPose(cam::ApertureSample(ToPose(_job.base), k, _job.samples, _job.apertureUnits, _job.focusUnits), _job.base));
		}
		if (_job.timeStep) StepTime(_job.stepSeconds);
	}

	void Photomode::Shoot()
	{
		if (_doubleWriteResult.load() == 1) return;
		if (_seq.Active() || _flow.Active() || TiledActive()) return;
		if (_camPathPlaying) {  // a photo's lens positions / tiles and the path would both move the camera
			Notify("Camera motion is playing: stop it (Esc / Space) before taking a photo", true);
			return;
		}
		if (!_renderer) {
			Notify("Not ready: photomode hasn't attached to the game's renderer yet", true);
			return;
		}
		static constexpr int kTiles[] = { 0, 2, 3, 4, 6, 8 };
		ShootPlan            plan;
		// A bigger photo where the game can't render bigger but tiles are possible (an adapter's camera, the universal
		// camera): tiles, unless Hotsample was asked for by name. (A size saved earlier as "hotsample" would only stretch.)
		if (!_doubleExposure && _tileCount == 0 && _photoSize > 0 && _photoMethod != 1 && CanTileAny() && !_adapter.Has(PM_CAP_RESOLUTION)) {
			_tileCount = std::clamp(_photoSize, 1, 3);  // 2x2, 3x3, 4x4
			_photoSize = 0;
		}
		if (!_doubleExposure && _photoMethod == 1 && _tileCount > 0) {  // Hotsample asked for by name: a size turned into tiles earlier goes back
			_photoSize = std::clamp(_tileCount, 1, 3);
			_tileCount = 0;
		}
		// A long exposure (slow shutter) is never tiled: what moves would differ from tile to tile. Auto sends it to
		// hotsampling; with Tiled chosen by name the tiles are shot without the long exposure.
		const bool slow = cam::ShutterSeconds(_cs) >= 1.0 / 30.0;
		if (!_doubleExposure && slow && _tileCount > 0 && _photoMethod != 2) {
			_photoSize = std::clamp(_tileCount, 1, 3);
			_tileCount = 0;
		} else if (!_doubleExposure && slow && _tileCount > 0) Notify("Tiled photos can't be long exposures: this one has no motion blur (use Hotsample for that)");
		plan.tiled = !_doubleExposure && _tileCount > 0;
		if (_photoMethod == 2 && plan.tiled && !CanTileAny()) {
			Notify("Tiled photos need the universal camera, which is off in this game: shooting at the screen size", true);
			plan.tiled = false;
		}
		plan.resize = !_doubleExposure && !plan.tiled && _photoSize > 0 && _hotsampleIndex == 0;
		plan.tileFallback = CanTileAny() && !WantRotate() && !slow;  // (a long exposure is never turned into tiles: it would lose its motion blur)
		_shot = {};
		_shot.doubleExposure = _doubleExposure;
		_shot.wasFrozen = TimeFrozen();
		_shotSince = _now;
		// hold the moment while the picture is prepared and grows (a frozen game can't be changed by what we do)
		_shot.big = plan.tiled || plan.resize || CleanShotFrames(_cs.cleanShot) >= 2;
		if (_shot.big && !TimeFrozen()) {
			if (CamOurs()) {
				if (_adapter.Has(PM_CAP_FREEZE)) {
					FreezeTime(true);
					_shot.unfreeze = true;
				}
			} else {
				plan.probe = true;  // Game's camera: maybe the game's own photo mode already holds it still: look before freezing
			}
		}
		// the HUD and the light rigs leave the picture (rigs stay away while the chain runs: see StudioSync)
		if (_cs.hideHud && _adapter.Has(PM_CAP_HUD) && _adapter.IsHudVisible()) {
			_adapter.SetHudVisible(false);
			_shot.hud = true;
			plan.prepFrames = 4;
		}
		if (_sRigsSent && _sRigsAuto && !_sLights.empty()) {
			_adapter.StudioShowRigs(false);
			_sRigsSent = false;
			plan.prepFrames = 4;
		}
		_tileShots = plan.tiled ? kTiles[std::clamp(_tileCount, 1, 5)] : 0;
		log::Info("shoot: start (camera control {}, photo size {}, tiles {}, clean {} frames, probe {}); we froze time: {}, hid the HUD: {}; time frozen now {}; window {}x{}", CamOurs() ? "Ours" : "Game's",
			plan.resize ? _photoSize : 0, _tileShots, CleanShotFrames(_cs.cleanShot), plan.probe, _shot.unfreeze, _shot.hud, TimeFrozen(), _bbWidth, _bbHeight);
		_flow.Start(plan);
		NotifyProgress("Shooting...");
	}

	void Photomode::NotifyProgress(std::string text)
	{
		std::scoped_lock l(_toastLock);
		std::erase_if(_toasts, [](const Toast& t) { return t.text.starts_with("Shooting"); });
		_toasts.push_back({ std::move(text), NowSeconds() + 2.0, false });
		if (_toasts.size() > 3) _toasts.erase(_toasts.begin());
	}

	void Photomode::ApplyJitter(int k)
	{
		if (k < 0 || !_bbWidth || !_bbHeight) {
			ucam::SetJitter(0, 0);
			return;
		}
		double x, y;
		HaltonJitter(k, x, y);
		x *= 2.0 * _jitterRadius;  // (+-0.5 px at radius 0.5)
		y *= 2.0 * _jitterRadius;
		ucam::SetJitter(2.0 * x / _bbWidth, 2.0 * y / _bbHeight);
	}

	// Everything Shoot() changed goes back, whatever happened (success, failure, abort).
	void Photomode::RestoreShot()
	{
		log::Info("shoot: restoring (window back {}, unfreeze {}, HUD back {})", _shot.resized, _shot.unfreeze, _shot.hud);
		ucam::SetJitter(0, 0);
		if (_shot.resized) SetHotsample(0);
		if (_shot.unfreeze) FreezeTime(false);
		else if (_shot.wasFrozen && !TimeFrozen()) {  // frozen when we began, and something let go meanwhile (a game that stalls while resized releases the clock)
			log::Info("shoot: time had been released during the shot; frozen again as it was");
			FreezeTime(true);
		}
		if (_shot.hud) _adapter.SetHudVisible(true);
		if (_shot.wasFrozen && _shot.resized) _refreezeUntil = _now + 10.0;  // putting the window back can make such a game release the clock a moment later
		_shot = {};
		_tileShots = 0;
	}

	void Photomode::UpdateShoot()
	{
		if (_refreezeUntil > 0) {
			if (_now > _refreezeUntil || !_cameraOn) {
				_refreezeUntil = 0;
			} else if (!TimeFrozen() && !_flow.Active()) {
				log::Info("shoot: the game let go of the frozen clock after the window was put back; frozen again as it was");
				FreezeTime(true);
				_refreezeUntil = 0;
			}
		}
		if (_probeCmd && _probe.done && !_flow.Active()) {
			log::Info("probe: changed share {:.4f} at >{} levels, {:.4f} at >4 ({})", _probe.share, kProbeLevel, _probe.share4, _probe.share < kStaticShare ? "static" : "moving");
			_probe.active = false;
			_probeCmd = false;
		}
		if (!_flow.Active()) return;
		ShootInput in;
		in.busy = _seq.Active() || TiledActive();
		in.resizeFailed = _shot.resized && !_hotsampleIndex;  // refused, or stopped on the way (video memory)
		in.resizeReady = _shot.resized && _hotsampleIndex && !_hsRamp.active;
		in.probeDone = _probe.done;
		// the window was asked to grow but the back buffer did not (Crimson Desert): say so within ~2 s, not after a long wait
		in.resizeStalled = _flow.Stage() == ShootStage::Resize && _shot.resized && _now - _shotResizeSince > 2.0 && _bbWidth == _shot.origW && _bbHeight == _shot.origH;
		if (_flow.Stage() == ShootStage::Resize && _now - _shotResizeSince > 25.0) {  // a game that won't grow (or stalls when resized): give up, put it back
			log::Info("shoot: the window didn't reach its size within 25 s; giving up");
			Notify("This game can't be shot at a bigger size: try a tiled shot instead", true);
			_flow.Abort();
		}
		const auto cmd = _flow.OnFrame(in);
		if (cmd.startProbe) {
			_probe = {};
			_probe.active = true;
			_probe.wait = 1;
		}
		if (cmd.probeFinished) {
			_probe.active = false;
			const bool isStatic = _probe.done && _probe.share < kStaticShare;
			log::Info("shoot: the game looks {} (changed share {:.4f} over {} s apart)", isStatic ? "paused: its own photo mode holds it, nothing is frozen by us" : "to be running", _probe.share, kProbeSeconds);
			if (isStatic) {
				_shot.noFreeze = true;
			} else if (_shot.big) {
				if (!_adapter.Native(PM_CAP_FREEZE) && !timehook::Enabled()) timehook::Enable(true);
				if (_adapter.Has(PM_CAP_FREEZE)) {
					FreezeTime(true);
					_shot.unfreeze = true;
				} else {
					log::Info("shoot: no way to freeze this game; the frames are averaged live");
				}
			}
		}
		if (cmd.undoResize) {
			SetHotsample(0);
			_shot.resized = false;
			if (cam::ShutterSeconds(_cs) >= 1.0 / 30.0) {
				log::Info("shoot: the back buffer did not grow; the long exposure is shot at the screen size");
				Notify("This game can't render bigger than its window: the long exposure is shot at the screen size (tiles can't be long exposures)", true);
			} else if (CanTileAny() && !WantRotate()) {
				_tileShots = std::clamp(_photoSize + 1, 2, 4);
				log::Info("shoot: the back buffer did not grow ({}x{}); shooting a {}x{} tiled photo instead", _bbWidth, _bbHeight, _tileShots, _tileShots);
				Notify(std::format("This game can't grow its window: shooting a {0}x{0} tiled photo instead", _tileShots));
			} else {
				log::Info("shoot: the back buffer did not grow and tiles are not available; shooting at the screen size");
				Notify("This game can't be shot bigger than the screen (no resize, no tiles): shooting at the screen size", true);
			}
		}
		if (cmd.startResize) {
			_shot.origW = _bbWidth;
			_shot.origH = _bbHeight;
			_shotResizeSince = _now;
			SetHotsample(std::clamp(_photoSize, 0, 3));
			_shot.resized = true;
			NotifyProgress(std::format("Shooting: growing to {}x{}...", _bbWidth, _bbHeight));
		}
		if (cmd.startCapture) {
			log::Info("shoot: capturing at {}x{}", _bbWidth, _bbHeight);
			StartCapture();
		}
		if (cmd.startTiled) StartTiledShot(_tileShots);
		if (cmd.restore) {
			RestoreShot();
			if (cmd.failed) log::Info("shoot: ended early, everything put back");
		}
	}

	bool Photomode::CamOurs()
	{
		// (Hookshot / Longshot: "Ours" unless the settings say otherwise. A fresh install has no such line, and with "Game's"
		// tiled photos came out mis-aimed and blown out in the lab: every verified run had "Ours" in its settings file.)
		if (_camControl < 0) _camControl = _cfg.Value("universal", "camera_control." + ExeKey()).value_or(hookshot::Detect() ? "Ours" : "Game's") == "Ours" ? 1 : 0;
		return _camControl == 1;
	}

	void Photomode::SetCamControl(int v)
	{
		const bool wasOurs = CamOurs();
		_camControl = v ? 1 : 0;
		_cfg.SetValue("universal", "camera_control." + ExeKey(), _camControl ? "Ours" : "Game's");
		MarkDirty();
		if (_cameraOn && wasOurs != CamOurs()) {  // switched while the camera is up
			if (CamOurs()) AutoRig(true);
			else AutoRig(false);
		}
		UpdateInputBlock();
		Notify(CamOurs() ? "Camera control: Ours (opening the camera freezes time and takes the camera)" : "Camera control: Game's (the game's own camera and time stay as they are)");
	}

	std::string Photomode::ExeKey() const
	{
		std::string exe;
		for (const wchar_t ch : _exeStem) exe += ch < 128 ? static_cast<char>(ch) : '_';
		return exe;
	}

	void Photomode::RestartGame(bool now)
	{
		if (!now && _now - _restartArmed >= 5.0) {
			_restartArmed = _now;
			Notify("Click again to restart the game with photomode loaded from the start (unsaved progress is lost)", true);
			return;
		}
		_restartArmed = -1e9;
		if (_adapter.IsFrozen()) _adapter.SetFrozen(false);
		SetHotsample(0);
		{  // the restart is for the free camera: it is on in the new process, whatever could be hooked in this one
			std::string exe;
			for (const wchar_t ch : _exeStem) exe += ch < 128 ? static_cast<char>(ch) : '_';
			_cfg.SetValue("universal", "universal_camera." + exe, "On");
		}
		SaveCellValues();  // settings are on disk for the new process
		_cfg.Save();
		if (!RestartGameWithPhotomode()) Notify("Couldn't restart the game (see the log). Start photomode first, then the game.", true);
	}

	void Photomode::PickOutputFolder()
	{
		if (_pickingFolder.exchange(true)) return;
		std::thread([this] {
			CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			IFileOpenDialog* dlg = nullptr;
			if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
				DWORD opt = 0;
				dlg->GetOptions(&opt);
				dlg->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
				dlg->SetTitle(L"Photomode: save photos and clips to");
				IShellItem* cur = nullptr;
				if (SUCCEEDED(SHCreateItemFromParsingName(_cfg.OutputDir().c_str(), nullptr, IID_PPV_ARGS(&cur)))) {
					dlg->SetFolder(cur);
					cur->Release();
				}
				if (SUCCEEDED(dlg->Show(_hwnd))) {
					IShellItem* it = nullptr;
					PWSTR       path = nullptr;
					if (SUCCEEDED(dlg->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
						_cfg.s.outputDir = Narrow(std::wstring(path));
						log::Info("photos now go to {}", _cfg.s.outputDir);
						Notify("Photos and clips go to " + _cfg.s.outputDir);
						MarkDirty();
					}
					CoTaskMemFree(path);
					if (it) it->Release();
				}
				dlg->Release();
			}
			CoUninitialize();
			_dialogClosedMs = GetTickCount64();
			_pickingFolder = false;
		}).detach();
	}

	IniFile Photomode::MakeRecipeFile() const
	{
		IniFile recipe;
		recipe.Set("photomode_recipe", "version", "2");
		recipe.Set("grade", "editor_point_curve", film::EncodePointCurve(_gradeAdjustments.pointCurve));
		for (const auto& tab : _tabs) {
			if (tab.name != "Recipes" && tab.name != "Editor") continue;
			for (const auto& cell : tab.cells) {
				if (!cell.key.empty()) recipe.Set("grade", cell.key, cell.Value());
			}
		}
		if (_importedLut) {
			recipe.Set("lut", "name", _importedLutName);
			recipe.Set("lut", "cube", _importedLutData);
		}
		// Editor masks (2026-11-26): count, then one line per mask in the Save State's editor_mask form
		recipe.Set("masks", "count", std::to_string(std::min(_editorMasks.size(), kMaxEditorMasks)));
		for (std::size_t i = 0; i < _editorMasks.size() && i < kMaxEditorMasks; ++i)
			recipe.Set("masks", std::format("mask_{}", i), EncodeEditorMask(_editorMasks[i]));
		return recipe;
	}

	void Photomode::OpenRecipeDialog(bool exporting)
	{
		if (_recipeDialogOpen.exchange(true)) return;
		const HWND owner = _hwnd;
		const auto directory = _dllDir / L"recipes";
		std::thread([this, exporting, owner, directory, recipe = exporting ? MakeRecipeFile() : IniFile{}] {
			const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
			{
				ComPtr<IFileDialog> dialog;
				const CLSID& type = exporting ? CLSID_FileSaveDialog : CLSID_FileOpenDialog;
				if (SUCCEEDED(com) && SUCCEEDED(CoCreateInstance(type, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
					const COMDLG_FILTERSPEC filters[]{
						{ L"Photomode recipe", L"*.pmrecipe" },
						{ L"3D color LUT", L"*.cube" },
						{ L"Recipe or LUT", L"*.pmrecipe;*.cube" }
					};
					if (exporting) dialog->SetFileTypes(1, filters);
					else dialog->SetFileTypes(3, filters), dialog->SetFileTypeIndex(3);
					dialog->SetTitle(exporting ? L"Save photomode recipe" : L"Import recipe or 3D LUT");
					dialog->SetDefaultExtension(L"pmrecipe");
					DWORD options = 0;
					dialog->GetOptions(&options);
					dialog->SetOptions(options | FOS_FORCEFILESYSTEM);
					std::error_code ec;
					std::filesystem::create_directories(directory, ec);
					ComPtr<IShellItem> folder;
					if (SUCCEEDED(SHCreateItemFromParsingName(directory.c_str(), nullptr, IID_PPV_ARGS(&folder)))) dialog->SetFolder(folder.Get());
					if (exporting) dialog->SetFileName(L"Look.pmrecipe");
					if (SUCCEEDED(dialog->Show(owner))) {
						ComPtr<IShellItem> item;
						PWSTR name = nullptr;
						if (SUCCEEDED(dialog->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
							const std::filesystem::path path(name);
							CoTaskMemFree(name);
							if (exporting) {
								const bool saved = recipe.Save(path);
								Notify(saved ? "Saved recipe " + Narrow(path.filename().wstring()) : "Could not save the recipe", !saved);
							} else {
								std::scoped_lock lock(_recipeImportLock);
								_recipeImport = path;
							}
						}
					}
				} else {
					Notify("Could not open the recipe file picker", true);
				}
			}
			if (SUCCEEDED(com)) CoUninitialize();
			_dialogClosedMs = GetTickCount64();  // (the click that closed it is not a click in the game)
			_recipeDialogOpen = false;
		}).detach();
	}

	void Photomode::ApplyRecipeImport()
	{
		if (_seq.Active() || _flow.Active() || TiledActive()) return;
		std::filesystem::path path;
		{
			std::scoped_lock lock(_recipeImportLock);
			path.swap(_recipeImport);
		}
		if (path.empty()) return;
		LoadRecipeFile(path);
	}

	void Photomode::SetImportedLut(std::optional<film::Lut3D> cube, std::string name, std::string data)
	{
		_importedLut = std::move(cube);
		++_cubeVersion;
		_importedLutName = _importedLut ? std::move(name) : std::string{};
		if (!_importedLut) _importedLutData.clear();
		else _importedLutData = data.empty() ? film::EncodeCube(*_importedLut) : std::move(data);
		_lutKey = -1;
		MarkDirty();
	}

	void Photomode::LoadRecipeFile(const std::filesystem::path& path)
	{
		IniFile recipe;
		std::error_code ec;
		const auto bytes = std::filesystem::file_size(path, ec);
		auto extension = Narrow(path.extension().wstring());
		std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (extension == ".cube") {
			std::ifstream input;
			if (!ec && bytes <= film::kMaxCubeBytes) input.open(path, std::ios::binary);
			auto cube = input ? film::ReadCube(input) : std::optional<film::Lut3D>{};
			if (!cube) {
				Notify("Could not read a supported 3D .cube LUT", true);
				return;
			}
			SetImportedLut(std::move(cube), Narrow(path.filename().wstring()));
			_gradeAdjustments.lutAmount = 100;
			Notify("Loaded LUT " + _importedLutName);
			return;
		}
		if (ec || bytes > film::kMaxCubeBytes + 64 * 1024 || !recipe.Load(path)) {
			Notify("Could not read the recipe file", true);
			return;
		}
		const int version = recipe.GetInt("photomode_recipe", "version", 0);
		if (version != 1 && version != 2) {
			Notify("Unsupported recipe version", true);
			return;
		}
		std::vector<std::pair<const Cell*, int>> changes;
		std::vector<const Cell*> defaults;
		for (const auto& tab : _tabs) {
			if (tab.name != "Recipes" && !(tab.name == "Editor" && version == 2)) continue;
			for (const auto& cell : tab.cells) {
				if (cell.key.empty()) continue;
				const auto value = recipe.Get("grade", cell.key);
				if (!value && cell.key.starts_with("editor_mask_")) {
					defaults.push_back(&cell);
					continue;
				}
				const auto choices = cell.options();
				const auto it = value ? std::find(choices.begin(), choices.end(), *value) : choices.end();
				if (it == choices.end()) {
					Notify("Recipe has a missing or invalid " + cell.label + " setting", true);
					return;
				}
				changes.emplace_back(&cell, static_cast<int>(it - choices.begin()));
			}
		}
		auto data = version == 2 ? recipe.Get("lut", "cube") : std::nullopt;
		auto cube = data ? film::DecodeCube(*data) : std::optional<film::Lut3D>{};
		if (data && !cube) {
			Notify("Recipe contains an invalid LUT", true);
			return;
		}
		auto pointCurve = film::DecodePointCurve(recipe.GetString("grade", "editor_point_curve", "linear"));
		if (!pointCurve) { Notify("Recipe contains an invalid point curve", true); return; }
		// Editor masks: a recipe is the whole look, so one without a [masks] section (older files) clears them
		std::vector<EditorMask> masks;
		{
			const int count = std::clamp(recipe.GetInt("masks", "count", 0), 0, static_cast<int>(kMaxEditorMasks));
			for (int i = 0; i < count; ++i) {
				const auto line = recipe.Get("masks", std::format("mask_{}", i));
				auto mk = line ? DecodeEditorMask(*line) : std::nullopt;
				if (!mk) { Notify("Recipe contains an invalid mask", true); return; }
				masks.push_back(*mk);
			}
		}
		if (version == 1)
			for (const auto& tab : _tabs)
				if (tab.name == "Editor")
					for (const auto& cell : tab.cells) cell.reset();
		for (const auto& [cell, index] : changes) cell->select(index);
		for (const Cell* cell : defaults) cell->reset();
		SetPointCurve(std::move(*pointCurve));
		_editorMasks = std::move(masks);
		_editorMaskTab = _editorMasks.empty() ? -1 : 0;
		_maskDragMode = 0;
		SetImportedLut(std::move(cube), recipe.GetString("lut", "name", "Recipe LUT"), std::move(data).value_or(""));
		Notify("Loaded recipe " + Narrow(path.filename().wstring()));
	}

	void Photomode::ToggleDoubleExposure()
	{
		if (_seq.Active() || _flow.Active() || TiledActive() || _doubleWriteResult.load() != 0) return;
		if (_doubleFirst.Count()) {
			std::error_code error;
			std::filesystem::remove(_doublePending, error);
			if (error) { Notify("Could not discard the saved exposure", true); return; }
		}
		_doubleExposure = !_doubleExposure;
		_doubleFirst = {};
		if (_doubleExposure) Notify("Double exposure: take two photos at screen size");
	}

	void Photomode::UpdateDoubleExposure()
	{
		const int result = _doubleWriteResult.load();
		if (result == 0 || result == 1) return;
		_doubleWriteResult = 0;
		if (result < 0) return;
		_doubleFirst = {};
		_doubleExposure = false;
	}

	void Photomode::FinishCapture()
	{
		if (_job.jitter) ucam::SetJitter(0, 0);
		if (_job.dof) _adapter.SetCamera(_job.base);
		_job.dof = false;  // (it stayed set after the photo and kept the live blur switched off: "depth broke")
		if (_job.restoreFrozen) FreezeTime(false);
		if (_job.refreeze) FreezeTime(true);
		if (_job.restoreHud) _adapter.SetHudVisible(true);
		if (_job.failed || _acc.Count() == 0) {
			Notify("Capture failed (see pm_core log)", true);
			return;
		}
		if (_shot.doubleExposure) {
			if (!_doubleExposure || _doubleWriteResult.load() != 0) return;
			if (!_doubleFirst.Count()) {
				std::error_code error;
				std::filesystem::create_directories(_doublePending.parent_path(), error);
				auto temp = _doublePending;
				temp += std::format(L".{}.tmp", GetCurrentProcessId());
				std::ofstream output(temp, std::ios::binary | std::ios::trunc);
				const bool written = _acc.SaveExposure(output);
				output.close();
				if (!written || !output || !MoveFileExW(temp.c_str(), _doublePending.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
					std::filesystem::remove(temp, error);
					Notify("Could not save the first exposure. Take it again to retry.", true);
					return;
				}
				_doubleFirst = std::move(_acc);
				_acc = {};
				Notify("First exposure saved. Reframe and take the second photo.");
				return;
			}
			if (!_acc.Blend(_doubleFirst, _doubleBlend, (_doubleBalance + 1) * 0.1F)) {
				Notify("Use the first exposure's aspect and render size, or cancel Double Exposure", true);
				return;
			}
			_doubleWriteResult = 1;
		}
		const auto path = MakeCapturePath(_cfg.OutputDir(), _exeStem, _shot.doubleExposure ? L"double" : _job.tag);
		auto done = [this, doubleExposure = _shot.doubleExposure, name = Narrow(path.filename().wstring())](bool ok) {
			Notify(ok ? "Saved " + name : "Saving failed: " + name, !ok);
			if (doubleExposure) {
				std::error_code error;
				if (ok) std::filesystem::remove(_doublePending, error);
				if (error) Notify("Photo saved, but the pending exposure could not be removed", true);
				_doubleWriteResult = ok && !error ? 2 : -1;
			}
		};
		if (_png16) SavePng16Async(path, _acc.Width(), _acc.Height(), _acc.ResolveRgb16(), std::move(done));  // full precision (default)
		else SavePngAsync(path, _acc.Width(), _acc.Height(), _acc.ResolveRgba8(), std::move(done));
	}

	// ---- game time (through the adapter) ----------------------------------------------------------------------

	bool Photomode::CanStepTime() const { return _adapter.Has(PM_CAP_FREEZE) && _adapter.Has(PM_CAP_STEP); }
	bool Photomode::TimeFrozen() const { return _adapter.IsFrozen(); }
	void Photomode::FreezeTime(bool f)
	{
		if (f && _renderer) _renderer->SetFramegenFilm(false);
		_adapter.SetFrozen(f);
	}
	void Photomode::StepTime(float s) { _adapter.StepGameTime(s); }
	bool Photomode::TimeStepping() const { return _adapter.IsStepping(); }

	// ---- studio lights -------------------------------------------------------------------------------------------

	const std::vector<std::string>& Photomode::StudioTypes()
	{
		static const std::vector<std::string> k{ "Spot", "Fresnel", "Softbox", "Bulb", "Reflector", "Backdrop", "Prop" };
		return k;
	}
	// Quick positions round the subject (the Position cell): angle, height above the head. + angles = camera-left.
	const std::vector<std::string>& Photomode::StudioPlaces()
	{
		static const std::vector<std::string> k{ "Key Left", "Key Right", "Fill Left", "Fill Right", "Side Left", "Side Right", "Rim Left", "Rim Right", "Back", "Top", "Front", "Under" };
		return k;
	}
	namespace
	{
		constexpr double kPlaceAngle[]{ 45, -45, 45, -45, 90, -90, 135, -135, 180, 0, 0, 0 };
		constexpr double kPlaceHeight[]{ 0.4, 0.4, 0.0, 0.0, 0.1, 0.1, 0.5, 0.5, 0.5, 1.4, 0.1, -0.8 };
		constexpr double kPlaceDist[]{ 1.5, 1.5, 2.0, 2.0, 1.3, 1.3, 2.0, 2.0, 2.2, 0.3, 1.6, 0.9 };

		Photomode::SetupLight SL(int type, double angle, double dist, double height, float cd, float kelvin = 5600, float hue = 0, float sat = 0)
		{
			Photomode::SetupLight l;
			l.type = type;
			l.angle = angle;
			l.distM = dist;
			l.heightM = height;
			l.intensity = cd;
			l.kelvin = kelvin;
			l.hue = hue;
			l.sat = sat;
			switch (type) {
			case 0: l.cone = 30, l.soft = 0.1F; break;
			case 1: l.cone = 50, l.soft = 0.4F; break;
			case 2: l.width = 60, l.height = 90, l.soft = 0.3F; break;
			case 3: l.soft = 0.2F; break;
			case 4: l.width = 80, l.height = 80, l.shadows = 0; break;
			default: l.width = 800, l.height = 400, l.intensity = 0, l.kelvin = 0; break;
			}
			return l;
		}
		Photomode::SetupLight Backdrop(double dist, float grey, float g2 = -1, float b2 = -1)
		{
			auto l = SL(5, 180, dist, 0, 0);
			l.color[0] = grey;
			l.color[1] = g2 < 0 ? grey : g2;
			l.color[2] = b2 < 0 ? grey : b2;
			return l;
		}

		// hue (degrees), saturation (0..1) -> linear RGB at full value
		std::array<float, 3> Hue(float h, float s)
		{
			h = std::fmod(std::fmod(h, 360.0F) + 360.0F, 360.0F) / 60.0F;
			const float c = 1.0F, x = c * (1 - std::abs(std::fmod(h, 2.0F) - 1));
			float r = 0, g = 0, b = 0;
			if (h < 1) r = c, g = x;
			else if (h < 2) r = x, g = c;
			else if (h < 3) g = c, b = x;
			else if (h < 4) g = x, b = c;
			else if (h < 5) r = x, b = c;
			else r = c, b = x;
			s = std::clamp(s, 0.0F, 1.0F);
			return { 1 + (r - 1) * s, 1 + (g - 1) * s, 1 + (b - 1) * s };
		}
	}

	// ---- WP-A lights ----
	std::vector<std::string> Photomode::LightPresetNames()
	{
		std::vector<std::string> v{ "None" };  // 0 = no lights; then the presets
		for (const auto& p : sl::Presets()) v.emplace_back(p.name);
		return v;
	}

	bool Photomode::AddScreenLight(const sl::Light& l)
	{
		if (!_rig.Add(l)) return false;
		_rigSel = _rig.count - 1;
		RigChanged();
		return true;
	}

	void Photomode::RemoveScreenLight(int i)
	{
		_rig.Remove(i);
		_rigSel = std::clamp(_rigSel, 0, std::max(0, _rig.count - 1));
		RigChanged();
	}

	void Photomode::ClearScreenLights()
	{
		_rig = sl::Rig{};
		_rigSel = 0;
		RigChanged();
	}

	bool Photomode::ApplyLightPreset(int a_choice)  // an index into LightPresetNames(): 0 = None
	{
		const auto& ps = sl::Presets();
		if (a_choice == 0) {
			_lightPreset = 0;
			_scan.active = false;
			ClearScreenLights();
			if (_adapter.CanStudio()) _sLights.clear();
			MarkDirty();
			return true;
		}
		const int index = a_choice - 1;
		if (index < 0 || index >= static_cast<int>(ps.size())) return false;
		_lightPreset = a_choice;
		if (_adapter.CanStudio()) {  // a game with real lights: the engine setup of the same name ("Rim" is the engine's "Rim Pair")
			std::string want(ps[static_cast<std::size_t>(index)].name);
			if (want == "Rim") want = "Rim Pair";
			for (const auto& su : BuiltInSetups())
				if (su.name == want) {
					ApplySetup(su);
					ClearScreenLights();
					return true;
				}
		}
		if (_cameraOn && _renderer && _depthEnabled) {  // find the subject and measure the scene first (a second or so), then light it
			StartLightScan(a_choice);
			return true;
		}
		ApplyScreenPreset(index);
		return true;
	}

	void Photomode::ApplyScreenPreset(int index)
	{
		const auto& ps = sl::Presets();
		sl::ApplyPreset(_rig, index);
		_rigSel = 0;
		const int bd = ps[static_cast<std::size_t>(index)].backdrop;
		if (bd >= 0) _backdrop = bd;
		RigChanged();
	}

	// ---- finding the subject for the screen lights ----
	// The lights sit at the focus point. When that is far away (centre autofocus on distant cliffs) or empty, look at a 5 x 3 grid in the
	// middle of the frame (probing the depth buffer, a frame or two per point), take the nearest surface that several neighbouring points agree
	// on (a sizeable one, not a speck), and focus there. The brightness of the scene (the meter's mean) scales the lights' power.
	void Photomode::StartLightScan(int choice)
	{
		float raw = 0;
		double m = 0;
		if (_renderer && _renderer->DepthProbe(raw)) m = DepthToMetres(raw);
		_scan = LightScan{};
		_scan.active = true;
		_scan.pending = choice;
		_scan.u0 = _cs.focusU;
		_scan.v0 = _cs.focusV;
		_scan.phase = 1;  // (the subject is picked by the shader: the CPU depth probe is too unreliable for it in some games)
		_scan.metres = m;
		_scan.t = _now;
		_rig.count = 0;  // measure the scene as it is, without the previous lights
		_rig.ambient = 1.0F;
		_rig.floorShadow = 0.0F;
		RigChanged();
		_meterCountdown = 0;
	}

	void Photomode::StepLightScan()
	{
		if (!_scan.active) {
			if (_rig.autoSubject && (std::abs(_cs.focusU - _rigFocusU) > 1e-4F || std::abs(_cs.focusV - _rigFocusV) > 1e-4F)) {
				_rig.autoSubject = false;  // the user pointed at someone (F): their focus point is the subject now
				RigChanged();
			}
			return;
		}
		if (!_cameraOn || !_renderer || !_depthEnabled) {
			FinishLightScan();
			return;
		}
		static constexpr float kU[5] = { 0.38F, 0.44F, 0.5F, 0.56F, 0.62F }, kV[3] = { 0.36F, 0.48F, 0.60F };
		if (_scan.phase == 0) {
			if (_scan.idx < 15) {
				const float u = kU[_scan.idx % 5], v = kV[_scan.idx / 5];
				_cs.focusU = u;
				_cs.focusV = v;
				if (++_scan.wait >= 10 && _now - _scan.t >= 0.3) {  // (a probe is read back when its frame slot comes round again: up to the swap chain's buffer count in frames)
					float raw = 0;
					const double m = _renderer->DepthProbe(raw) ? DepthToMetres(raw) : 0.0;
					_scan.pts.push_back({ u, v, static_cast<float>(m) });
					++_scan.idx;
					_scan.wait = 0;
					_scan.t = _now;
				}
				return;
			}
			{
				std::string s;
				for (const auto& q : _scan.pts) s += std::format("({:.2f},{:.2f}){:.1f} ", q[0], q[1], q[2]);
				log::Info("light scan: {}", s);
			}
			int best = -1;
			for (int pass = 0; pass < 2 && best < 0; ++pass)
				for (std::size_t i = 0; i < _scan.pts.size(); ++i) {
					const float r = _scan.pts[i][2];
					if (r < 0.3F || r > 2000.0F) continue;  // nothing, or the sky
					int support = 0;
					for (std::size_t j = 0; j < _scan.pts.size(); ++j)
						if (j != i && std::abs(_scan.pts[j][2] - r) < 0.12F * r) ++support;
					if (pass == 0 && support < 2) continue;  // pass 1: any surface at all
					if (pass == 0 && r < 1.0F) continue;  // (grass and leaves right at the lens)
					// nearest wins, with a mild pull to the middle of the frame
					auto score = [&](std::size_t k) { return _scan.pts[k][2] * (1.0F + 2.0F * std::hypot(_scan.pts[k][0] - 0.5F, _scan.pts[k][1] - 0.5F)); };
					if (best < 0 || score(i) < score(static_cast<std::size_t>(best))) best = static_cast<int>(i);
				}
			if (best >= 0) {
				_cs.focusU = _scan.pts[static_cast<std::size_t>(best)][0];
				_cs.focusV = _scan.pts[static_cast<std::size_t>(best)][1];
				_scan.metres = _scan.pts[static_cast<std::size_t>(best)][2];
				_scan.moved = true;
				_afMode = true;
			} else {
				_cs.focusU = _scan.u0;
				_cs.focusV = _scan.v0;
			}
			_scan.phase = 1;
			_scan.wait = 0;
			return;
		}
		if (++_scan.wait >= 14) FinishLightScan();  // (the meter reads every 8 frames: at least one fresh reading of the scene)
	}

	void Photomode::FinishLightScan()
	{
		const int choice = _scan.pending;
		const bool moved = _scan.moved;
		const double m = _scan.metres;
		_scan.active = false;
		// scene-relative power: a lit surface adds light*(albedo*0.7 + a 0.12 floor): the floor lights a dark cave on its own, while a sunlit scene needs more power to show (tested: Crimson Desert daylight needs ~3x, a Skyrim cave blows out above ~1x)
		_rigGain = _stats.valid ? static_cast<float>(std::clamp(6.0 * _stats.meanLuma, 1.0, 3.0)) : 2.0F;  // (a key of power 3 x gain ~2.5 reads clearly on a sunlit character: tested in Crimson Desert)
		ApplyScreenPreset(choice - 1);
		_rigFocusU = _cs.focusU;
		_rigFocusV = _cs.focusV;
		Notify("Lighting the subject nearest the middle of the frame; press F on someone to change", false);
		MarkDirty();
	}
	const std::vector<Photomode::StudioSetup>& Photomode::BuiltInSetups()
	{
		static const std::vector<StudioSetup> k = [] {
			std::vector<StudioSetup> v;
			auto fill = [](SetupLight l, float scale) { l.intensity *= scale; return l; };
			v.push_back({ "Three-Point", { SL(2, 45, 1.5, 0.4, 400), fill(SL(2, -45, 2.0, 0.0, 400), 0.3F), SL(0, 150, 2.0, 0.6, 900) } });
			v.push_back({ "Studio Portrait", { SL(2, 40, 1.4, 0.4, 400), fill(SL(2, -50, 2.0, 0.0, 400), 0.3F), SL(0, 150, 2.0, 0.6, 700), Backdrop(2.2, 0.18F) } });
			v.push_back({ "High Key", { SL(2, 30, 1.5, 0.4, 450), SL(2, -30, 1.5, 0.4, 450), SL(4, 0, 0.8, -0.6, 60), Backdrop(2.0, 0.85F) } });
			v.push_back({ "Low Key", { SL(2, 80, 1.2, 0.5, 300), SL(0, -140, 2.0, 0.5, 400), Backdrop(2.5, 0.01F) } });
			v.push_back({ "Rembrandt", { SL(2, 50, 1.2, 0.7, 500), SL(4, -60, 1.0, -0.2, 50) } });
			v.push_back({ "Butterfly", { SL(2, 0, 1.2, 0.8, 450), SL(4, 0, 0.7, -0.6, 60) } });
			v.push_back({ "Loop", { SL(2, 35, 1.5, 0.4, 400), fill(SL(2, -40, 2.2, 0.0, 400), 0.25F) } });
			v.push_back({ "Split", { SL(1, 90, 1.2, 0.1, 600) } });
			v.push_back({ "Clamshell", { SL(2, 0, 1.0, 0.6, 350), fill(SL(2, 0, 0.9, -0.5, 350), 0.45F) } });
			v.push_back({ "Rim Pair", { SL(0, 135, 2.0, 0.4, 900), SL(0, -135, 2.0, 0.4, 900), fill(SL(2, 0, 2.5, 0.0, 400), 0.15F) } });
			v.push_back({ "Neon Two-Tone", { SL(0, 110, 1.8, 0.2, 1400, 6500, 300, 1), SL(0, -110, 1.8, 0.2, 1400, 6500, 185, 1), SL(3, 0, 2.0, -0.3, 30, 6500, 230, 0.8F) } });
			v.push_back({ "Noir", { [] { auto l = SL(0, 70, 2.5, 1.2, 2500, 4300); l.cone = 20, l.soft = 0; return l; }() } });
			v.push_back({ "Candlelight", { SL(3, 30, 0.6, -0.25, 40, 2000), SL(3, -150, 1.5, 0.0, 15, 2000) } });
			v.push_back({ "Silhouette", { [] { auto l = SL(2, 180, 2.0, 0.3, 2000); l.width = 120, l.height = 180; return l; }() } });
			v.push_back({ "Hazy Beam", { [] { auto l = SL(0, 120, 3.0, 1.5, 3000, 5600); l.cone = 20, l.haze = 6; return l; }(), fill(SL(2, -40, 2.0, 0.2, 400), 0.3F) } });
			return v;
		}();
		return k;
	}

	std::vector<const Photomode::StudioSetup*> Photomode::AllSetups() const
	{
		std::vector<const StudioSetup*> v;
		for (const auto& s : BuiltInSetups()) v.push_back(&s);
		for (const auto& s : _sUserSetups) v.push_back(&s);
		return v;
	}

	// The subject: the point in focus.
	bool Photomode::StudioSubject(double out[3], double& floorZ, PmCameraPose& cp) const
	{
		if (!_adapter.GetCamera(cp)) return false;
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		double d = cam::kFocusM[static_cast<std::size_t>(_cs.focus)] * upm;
		if (_afMode) {
			const float t = TraceAtFocus();
			if (t > 0) d = t;
		}
		if (d <= 0 || d > 30 * upm) d = 2.5 * upm;
		const auto f = cam::Forward(ToPose(cp));
		out[0] = cp.position[0] + f.x * d;
		out[1] = cp.position[1] + f.y * d;
		out[2] = cp.position[2] + f.z * d;
		floorZ = std::min<double>(out[2], cp.position[2]) - 1.6 * upm;
		return true;
	}

	std::vector<std::string> Photomode::AnchorNames() const
	{
		std::vector<std::string> v;
		for (int i = 0; i < _adapter.CharacterCount(); ++i) v.push_back(_adapter.CharacterName(i));
		return v;
	}

	std::string Photomode::ResolveSubject() const
	{
		if (_sSubject != "@player") return _sSubject;
		if (_adapter.CharacterCount() > 0) return _adapter.CharacterName(0);  // the player's character comes first
		return "@focus";
	}

	// Where a light's anchor is now: its head, the way it faces (@focus: towards the camera it was placed from).
	bool Photomode::AnchorOf(StudioLight& s, double head[3], double& front, double& floorZ, double& upm) const
	{
		PmCameraPose cp{};
		if (!_adapter.GetCamera(cp)) return false;
		upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		if (s.attach.empty()) return false;
		if (s.attach == "@focus") {
			if (!StudioSubject(head, floorZ, cp)) return false;
			if (s.baseYaw > 1e8) s.baseYaw = cp.yaw;
			front = s.baseYaw + 180.0;
			return true;
		}
		for (int i = 0; i < _adapter.CharacterCount(); ++i) {
			if (_adapter.CharacterName(i) != s.attach) continue;
			float h[3], y = 0;
			if (!_adapter.CharacterPose(i, h, y)) return false;
			for (int k = 0; k < 3; ++k) head[k] = h[k];
			front = y;
			floorZ = head[2] - 1.62 * upm;
			return true;
		}
		return false;
	}

	void Photomode::StudioPlace(StudioLight& s, bool rebase)
	{
		if (s.attach.empty()) return;  // free-standing: stays where it was put
		if (rebase && s.attach == "@focus") s.baseYaw = 1e9;
		double head[3], front = 0, floorZ = 0, upm = 100;
		if (!AnchorOf(s, head, front, floorZ, upm)) return;
		const double a = (front + s.angle) * 3.14159265358979 / 180.0;
		const double d = std::max(0.1, s.distM) * upm;
		s.l.floorZ = static_cast<float>(floorZ);
		if (s.l.type >= 5) {  // backdrop: its wall at the orbit place, on the floor, facing the subject
			s.l.position[0] = static_cast<float>(head[0] + std::cos(a) * d);
			s.l.position[1] = static_cast<float>(head[1] + std::sin(a) * d);
			s.l.position[2] = static_cast<float>(floorZ);
			s.l.yaw = static_cast<float>(front + s.angle + 180.0);
			s.l.pitch = 0;
			return;
		}
		const double px = head[0] + std::cos(a) * d, py = head[1] + std::sin(a) * d, pz = head[2] + s.heightM * upm;
		s.l.position[0] = static_cast<float>(px);
		s.l.position[1] = static_cast<float>(py);
		s.l.position[2] = static_cast<float>(pz);
		if (s.aim) {
			const double dx = head[0] - px, dy = head[1] - py, dz = head[2] - pz;
			s.l.yaw = static_cast<float>(std::atan2(dy, dx) * 57.29577951);
			s.l.pitch = static_cast<float>(std::atan2(dz, std::sqrt(dx * dx + dy * dy)) * 57.29577951);
		} else {
			s.l.yaw = static_cast<float>(front + s.relYaw);
		}
	}

	void Photomode::StudioOrbitFromPosition(StudioLight& s)
	{
		double head[3], front = 0, floorZ = 0, upm = 100;
		if (s.attach.empty() || !AnchorOf(s, head, front, floorZ, upm)) return;
		const double z = s.l.type >= 5 ? head[2] : s.l.position[2];
		const double dx = s.l.position[0] - head[0], dy = s.l.position[1] - head[1];
		s.distM = std::max(0.1, std::hypot(dx, dy) / upm);
		s.angle = std::remainder(std::atan2(dy, dx) * 57.29577951 - front, 360.0);
		if (s.l.type < 5) s.heightM = (z - head[2]) / upm;
		s.relYaw = std::remainder(s.l.yaw - front, 360.0);
	}

	// Change what a light is attached to without it jumping: its orbit is re-measured round the new anchor.
	void Photomode::StudioSetAttach(StudioLight& s, const std::string& attach)
	{
		s.attach = attach;
		s.baseYaw = 1e9;
		StudioOrbitFromPosition(s);
		if (!s.attach.empty()) StudioPlace(s);
	}

	void Photomode::StudioGel(StudioLight& s)
	{
		if (s.l.type >= 5) return;  // backdrops keep their own colour
		const auto c = Hue(s.hue, s.sat);
		for (int k = 0; k < 3; ++k) s.l.color[k] = c[static_cast<std::size_t>(k)];
	}

	// Free-standing at the camera, shining where it looks.
	void Photomode::StudioHere(StudioLight& s)
	{
		PmCameraPose cp{};
		if (!_adapter.GetCamera(cp)) return;
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		for (int i = 0; i < 3; ++i) s.l.position[i] = cp.position[i];
		s.l.pitch = cp.pitch;
		s.l.yaw = cp.yaw;
		s.l.floorZ = static_cast<float>(cp.position[2] - 1.6 * upm);
		if (s.l.type >= 5) {  // a backdrop "here" stands here, facing back the way the camera looks
			s.l.position[2] = s.l.floorZ;
			s.l.yaw = static_cast<float>(cp.yaw + 180);
			s.l.pitch = 0;
		}
		s.attach.clear();
		s.aim = false;
	}

	void Photomode::StudioAdd(int type)
	{
		if (!_adapter.CanStudio()) {
			Notify("Studio lights need an engine adapter (Unreal); the Studio tab's depth lights work everywhere", true);
			return;
		}
		if (_sLights.size() >= 16) return;
		// a classic three-point setup as lights are added: key, fill, rim, then more round the back
		int lights = 0;
		for (const auto& e : _sLights) lights += e.l.type < 5;
		static constexpr int order[]{ 0, 3, 7, 6, 9, 8 };
		const int place = order[std::min(lights, 5)];
		SetupLight sl = SL(std::clamp(type, 0, 5), kPlaceAngle[place], kPlaceDist[place], kPlaceHeight[place],
			type == 0 ? 1600.0F : type == 1 ? 800.0F : type == 2 ? 400.0F : type == 3 ? 100.0F : 50.0F,
			type == 1 ? 3200.0F : type == 3 ? 2700.0F : 5600.0F);
		if (place == 3) sl.intensity *= 0.35F;  // fill: well under the key
		if (sl.type == 5) {
			sl = Backdrop(2.5, 0.18F);
		}
		StudioSetup one{ "", { sl } };
		const auto before = _sLights.size();
		ApplySetup(one);  // (adds; ApplySetup with one light never clears)
		if (_sLights.size() > before)
			Notify(std::format("{} added, attached to {}", StudioTypes()[static_cast<std::size_t>(sl.type)],
				_sLights.back().attach == "@focus" ? std::string("the focus point") : _sLights.back().attach));
	}

	// A prop: a copy of the object at the focus point (the adapter keeps the mesh), stood on the floor beside the subject.
	void Photomode::StudioAddProp()
	{
		if (!_adapter.CanProps()) {
			Notify("Props need an engine adapter that can copy objects (Unreal)", true);
			return;
		}
		std::string name;
		const int   idx = _adapter.PropFromFocus(name);
		if (idx < 0) {
			Notify("Focus on an object first (click it, or F), then + Prop copies it", true);
			return;
		}
		SetupLight sl;
		sl.type = 6;
		sl.angle = 30;
		sl.distM = 1.2;
		sl.heightM = 0;
		sl.intensity = 0;
		sl.width = 1;
		sl.height = 0;
		sl.depth = static_cast<float>(idx);
		const auto before = _sLights.size();
		ApplySetup(StudioSetup{ "", { sl } });
		if (_sLights.size() > before) {
			_sLights.back().aim = false;
			Notify(std::format("Prop: {} (G move, R turn, Prop Size)", name));
		}
	}

	// A setup's lights round the chosen subject. A named setup replaces the lights there were; one light (Add) adds.
	void Photomode::ApplySetup(const StudioSetup& su)
	{
		if (!_adapter.CanStudio()) {
			Notify("Studio lights need an engine adapter (Unreal)", true);
			return;
		}
		if (!su.name.empty()) _sLights.clear();
		const std::string subject = ResolveSubject();
		for (const auto& sl : su.lights) {
			if (_sLights.size() >= 16) break;
			StudioLight s;
			s.attach = subject;
			s.l.type = sl.type;
			s.angle = sl.angle;
			s.distM = sl.distM;
			s.heightM = sl.heightM;
			s.l.intensity = sl.intensity;
			s.l.kelvin = sl.kelvin;
			s.l.width = sl.width;
			s.l.height = sl.height;
			s.l.coneDeg = sl.cone;
			s.l.softness = sl.soft;
			s.l.shadows = sl.shadows;
			s.l.haze = sl.haze;
			s.l.depth = sl.depth;
			s.hue = sl.hue;
			s.sat = sl.sat;
			if (sl.type >= 5) for (int k = 0; k < 3; ++k) s.l.color[k] = sl.color[k];
			else StudioGel(s);
			StudioPlace(s, true);
			_sLights.push_back(s);
		}
		_sSel = std::max(0, static_cast<int>(_sLights.size()) - 1);
		if (!su.name.empty()) {
			Notify(std::format("{}: {} lights on {}", su.name, su.lights.size(), subject == "@focus" ? std::string("the focus point") : subject));
			log::Info("studio: setup {} on {}", su.name, subject);
		}
		MarkDirty();
	}

	// Saves the lights as a setup round the subject (dist\setups\Setup N.pmlights), so it can be put on anyone later.
	void Photomode::SaveSetup()
	{
		if (_sLights.empty()) return;
		const auto dir = _dllDir / L"setups";
		std::error_code ec;
		std::filesystem::create_directories(dir, ec);
		int n = 1;
		while (std::filesystem::exists(dir / std::format(L"Setup {}.pmlights", n))) ++n;
		const auto path = dir / std::format(L"Setup {}.pmlights", n);
		std::ofstream out(path);
		out << "# photomode light setup: one line per light (angle, distance and height round the subject)\n";
		for (auto s : _sLights) {
			if (s.attach.empty()) {  // free-standing: saved where it stands relative to the subject now
				s.attach = ResolveSubject();
				StudioOrbitFromPosition(s);
			}
			out << std::format("type={} angle={:.1f} dist={:.2f} height={:.2f} cd={:.0f} kelvin={:.0f} hue={:.0f} sat={:.2f} w={:.0f} h={:.0f} cone={:.0f} soft={:.2f} shadows={} haze={:.1f} depth={:.0f} r={:.3f} g={:.3f} b={:.3f}\n",
				s.l.type, s.angle, s.distM, s.heightM, s.l.intensity, s.l.kelvin, s.hue, s.sat, s.l.width, s.l.height, s.l.coneDeg, s.l.softness, s.l.shadows, s.l.haze, s.l.depth,
				s.l.color[0], s.l.color[1], s.l.color[2]);
		}
		out.close();
		LoadSetups();
		Notify(std::format("Saved as Setup {} (Setup list)", n));
		log::Info("studio: saved setup {}", n);
	}

	void Photomode::LoadSetups()
	{
		_sUserSetups.clear();
		std::error_code ec;
		for (const auto& e : std::filesystem::directory_iterator(_dllDir / L"setups", ec)) {
			if (e.path().extension() != L".pmlights") continue;
			std::ifstream in(e.path());
			StudioSetup   su;
			su.name = e.path().stem().string();
			std::string line;
			while (std::getline(in, line)) {
				if (line.empty() || line[0] == '#') continue;
				SetupLight         l;
				std::istringstream ls(line);
				std::string        kv;
				while (ls >> kv) {
					const auto eq = kv.find('=');
					if (eq == std::string::npos) continue;
					const std::string k = kv.substr(0, eq);
					const float       v = std::strtof(kv.c_str() + eq + 1, nullptr);
					if (k == "type") l.type = std::clamp(static_cast<int>(v), 0, 5);
					else if (k == "angle") l.angle = v;
					else if (k == "dist") l.distM = v;
					else if (k == "height") l.heightM = v;
					else if (k == "cd") l.intensity = v;
					else if (k == "kelvin") l.kelvin = v;
					else if (k == "hue") l.hue = v;
					else if (k == "sat") l.sat = v;
					else if (k == "w") l.width = v;
					else if (k == "h") l.height = v;
					else if (k == "cone") l.cone = v;
					else if (k == "soft") l.soft = v;
					else if (k == "shadows") l.shadows = static_cast<int>(v);
					else if (k == "haze") l.haze = v;
					else if (k == "depth") l.depth = v;
					else if (k == "r") l.color[0] = v;
					else if (k == "g") l.color[1] = v;
					else if (k == "b") l.color[2] = v;
				}
				su.lights.push_back(l);
			}
			if (!su.lights.empty()) _sUserSetups.push_back(std::move(su));
		}
	}

	void Photomode::StudioDelete()
	{
		if (!SelLight()) return;
		_sLights.erase(_sLights.begin() + _sSel);
		_sSel = std::clamp(_sSel, 0, std::max(0, static_cast<int>(_sLights.size()) - 1));
		MarkDirty();
	}

	void Photomode::StudioSync()
	{
		if (!_adapter.CanStudio()) return;
		// attached lights follow their person (or the subject) every frame; the one being dragged
		// has its orbit re-measured instead, so it stays where the pointer puts it
		for (std::size_t i = 0; i < _sLights.size(); ++i) {
			auto& s = _sLights[i];
			if (s.attach.empty()) continue;
			if (_sDrag.mode && _sDrag.light == static_cast<int>(i)) StudioOrbitFromPosition(s);
			else if (s.attach != "@focus") StudioPlace(s);  // (the focus point: placed once, not dragged round by the camera)
		}
		for (std::size_t i = 0; i < std::max(_sLights.size(), _sSent.size()); ++i) {
			if (i >= _sLights.size()) {
				_adapter.StudioSet(static_cast<int>(i), nullptr);
				continue;
			}
			if (i < _sSent.size() && std::memcmp(&_sSent[i], &_sLights[i].l, sizeof(PmStudioLight)) == 0) continue;
			// sizes are kept in centimetres (the cells' "60x90" etc.); the API wants world units
			PmCameraPose cp{};
			const float  upm = _adapter.GetCamera(cp) && cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0F;
			PmStudioLight l = _sLights[i].l;
			l.width *= upm / 100.0F;
			l.height *= upm / 100.0F;
			l.depth *= upm / 100.0F;
			_adapter.StudioSet(static_cast<int>(i), &l);
		}
		_sSent.resize(_sLights.size());
		for (std::size_t i = 0; i < _sLights.size(); ++i) _sSent[i] = _sLights[i].l;
		// rigs: shown while setting up, never in a photo (with Auto)
		const bool rigs = _sRigs && !(_sRigsAuto && (_seq.Active() || _flow.Active() || TiledActive()));
		if (rigs != _sRigsSent) {
			_adapter.StudioShowRigs(rigs);
			_sRigsSent = rigs;
		}
	}

	void Photomode::MarkDirty() { _dirtySince = _now; }

	void Photomode::SaveIfDirty(double now)
	{
		if (_dirtySince < 0 || now - _dirtySince < 1.0 || _selftest) return;
		_dirtySince = -1.0;
		SaveCellValues();
		if (!_cfg.Save()) Notify("Couldn't save settings", true);
	}

	void Photomode::Notify(std::string text, bool error)
	{
		log::Info("{}{}", error ? "! " : "", text);
		std::scoped_lock l(_toastLock);
		_toasts.push_back({ std::move(text), NowSeconds() + (error ? 5.0 : 2.5), error });
		if (_toasts.size() > 3) _toasts.erase(_toasts.begin());
	}

	// Scripted control (for directed tests in real gameplay): write commands, one per line, to pm_command.txt next to
	// pm_core.dll. The file is read and deleted within half a second; each line is logged with "cmd:".
	//   camera on|off   freeze on|off   float on|off   hud on|off   dof on|off   link on|off   step <s>
	//   focal <mm>   fstop <f>   shutter <s>   iso <n>   ev <stops>   aspect <index>   grid <index>
	//   af <u> <v>   focus <m>   move <forward m> <right m> <up m>   turn <yaw> <pitch> <roll>   pose? / log
	//   backdrop <0..7>   light <slot 0|1> <pos 0..6> [power]   shoot [label]
	void Photomode::RunCommands()
	{
		if (!_overlayReady || _seq.Active() || _flow.Active() || TiledActive() || _now < _nextCommandPoll) return;
		_nextCommandPoll = _now + 0.5;
		const auto path = _dllDir / L"pm_command.txt";
		std::error_code ec;
		if (!std::filesystem::exists(path, ec)) return;
		std::vector<std::string> lines;
		{
			std::ifstream in(path);
			for (std::string l; std::getline(in, l);)
				if (!l.empty() && l[0] != '#') lines.push_back(l);
		}
		std::filesystem::remove(path, ec);
		const auto nearest = [](const auto& table, double v) {
			std::size_t best = 0;
			for (std::size_t i = 1; i < table.size(); ++i)
				if (std::abs(std::log(table[i] / v)) < std::abs(std::log(table[best] / v))) best = i;
			return static_cast<int>(best);
		};
		for (std::size_t li = 0; li < lines.size(); ++li) {
			const auto&        line = lines[li];
			std::istringstream is(line);
			std::string        c, a;
			is >> c;
			std::getline(is >> std::ws, a);
			std::istringstream as(a);
			double             x = 0, y = 0, z = 0;
			as >> x >> y >> z;
			const bool on = a.rfind("on", 0) == 0;
			log::Info("cmd: {}", line);
			if (c == "tl") { TimelineCommand(a); continue; }
			if (c == "iconlag") { _iconLagSel = x < 0 ? 0 : static_cast<int>(std::lround(x * 2.0)) + 1; continue; }  // test: presents the drawn icons wait for the picture (-1 = auto)  // (its own function: the else-if chain below is at the compiler's nesting limit)
			if (c == "camera") SetCameraOn(on);
			else if (c == "recipe_import") LoadRecipeFile(std::filesystem::path(std::u8string(a.begin(), a.end())));
			else if (c == "recipe_export") {
				const bool ok = MakeRecipeFile().Save(std::filesystem::path(std::u8string(a.begin(), a.end())));
				Notify(ok ? "Saved recipe" : "Could not save the recipe", !ok);
			}
			else if (c == "freeze") FreezeTime(on);
			else if (c == "float") _adapter.SetFreeCamera(on);
			else if (c == "hud") _adapter.SetHudVisible(on);
			else if (c == "dof") _cs.dof = on;
			else if (c == "blurlab") _blurLab = static_cast<int>(x);  // (timing the blur's parts in the lab: film.glsl BlurLab)
			else if (c == "link") _exposureLinked = on;
			else if (c == "step") _adapter.StepGameTime(static_cast<float>(x));
			else if (c == "tiled") {  // tiled <n>: shoot an n x n tiled photo now (2..8); tiled 0: back to normal photos
				_tileCount = 0;
				if (x >= 2) StartTiledShot(static_cast<int>(x));
			} else if (c == "alwaysready") {  // alwaysready on|off: install / remove the loader in the game's folder
				std::string why;
				const bool  ok = on ? loader::Install(why) : loader::Remove(why);
				log::Info("cmd: always ready {} -> {}", on ? "on" : "off", ok ? "ok" : why);
			} else if (c == "restartgame") RestartGame(true);  // start the game again with photomode loaded from the start
			else if (c == "probe") { _probe = {}; _probe.active = true; _probe.wait = 1; _probeCmd = true; }  // probe: measure whether the picture is standing still (logged)
			else if (c == "blurmode") _blurStyle = std::clamp(static_cast<int>(x), 0, 1);  // blurmode 0|1: two-layer gather | the camera mod's gather
			else if (c == "cleanjitter") { _jitterRadius = std::clamp(x, 0.05, 1.0); _jitterTent = y > 0.5; }  // cleanjitter <radius px> <tent 0|1> (tuning)
			else if (c == "camcontrol") SetCamControl(a.starts_with("o") || a.starts_with("O") ? 1 : 0);  // camcontrol ours|games
			else if (c == "photosize")_photoSize = std::clamp(static_cast<int>(x), 0, 3);  // photosize <0 screen, 1 2x, 2 3x, 3 4x>
			else if (c == "photodir") {  // photodir <folder> (test: this game session only, never saved; empty = the saved folder again)
				_cfg.s.outputDirTest = a;  // (it used to overwrite the saved photo folder: the user's videos went to the test folder, 2026-12-07)
				log::Info("cmd: photos go to {}", Narrow(_cfg.OutputDir().wstring()));
			}
			// universal fallbacks: utime on|off, uhud on|off, hudmode <0..2>, hudtrace, timescale <x>, slowmo on|off, freezescale <x>
			else if (c == "vkhud") {  // vkhud <w> <h> [from] [to]: test which Vulkan passes draw the HUD
				unsigned w = 0, h = 0, f0 = 0, t0 = 0;
				sscanf_s(a.c_str(), "%u %u %u %u", &w, &h, &f0, &t0);
				vkdepth::HudDebug(w, h, f0, t0);
			} else if (c == "hk") hookshot::Command(a);  // hk step <s> | hk ramp <x>
			else if (c == "utime") timehook::Enable(on);
			else if (c == "uhud") hud::Enable(on);
			else if (c == "ucam") ucam::Command(a);  // universal camera (beta): ucam on|off|move|turn|reset|fov|upm|guard|scope|status
			else if (c == "hudmode") hud::SetMode(static_cast<int>(x));
			else if (c == "hudtrace") hud::TraceNextFrame();
			else if (c == "depthlist") depth::LogCandidates();  // every depth buffer seen recently and the pick
			else if (c == "depthstats") _depthStatsWanted = true;  // the raw depth values of the next frame (grid + range)
			else if (c == "uhudhide") hud::Enable(true), hud::SetHidden(on);  // force the universal filter (tests it even where an adapter hides the HUD)
			else if (c == "tstatus") timehook::LogStatus();
			else if (c == "freezescale") timehook::SetFreezeScale(x);
			else if (c == "timescale" || c == "slowmo") {
				if (c == "timescale") _baseTimeScale = std::clamp(x, 1.0 / 64.0, 8.0);
				else _slowMotion = on;
				ApplyTimeScale();
			}
			else if (c == "focal") _cs.focalMm = std::clamp(x, 14.0, 600.0);
			else if (c == "fstop") _cs.aperture = nearest(cam::kFStops, x);
			else if (c == "shutter") _cs.shutter = nearest(cam::kShutters, x);
			else if (c == "iso") _cs.iso = nearest(cam::kIsos, x);
			else if (c == "ev") _cs.ev = std::clamp(cam::kEvBase + static_cast<int>(std::lround(x * 3)), 0, cam::kEvCount - 1);
			else if (c == "aspect") _cs.aspect = static_cast<int>(x);
			else if (c == "vertical") _vertical = static_cast<int>(x);  // 0 rotate, 1 crop
			else if (c == "grid") _cs.grid = static_cast<int>(x);
			else if (c == "af") {
				_afMode = true;
				SetFocusPoint(static_cast<float>(x), static_cast<float>(y));
			} else if (c == "focus") {
				_afMode = false;
				_cs.focus = x <= 0 ? static_cast<int>(cam::kFocusM.size()) - 1 : nearest(std::span(cam::kFocusM.data(), cam::kFocusM.size() - 1), x);
			} else if (c == "move" || c == "turn") {
				PmCameraPose p{};
				if (!_adapter.GetCamera(p)) continue;
				if (c == "turn") {
					p.yaw += static_cast<float>(x);
					p.pitch = std::clamp(p.pitch + static_cast<float>(y), -89.0F, 89.0F);
					p.roll += static_cast<float>(z);
				} else {
					const double upm = p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
					const auto   pose = ToPose(p);
					const auto   f = cam::Forward(pose), r = cam::Right(pose);
					p.position[0] += static_cast<float>((f.x * x + r.x * y) * upm);
					p.position[1] += static_cast<float>((f.y * x + r.y * y) * upm);
					p.position[2] += static_cast<float>((f.z * x + r.z * y + z) * upm);
				}
				_adapter.SetCamera(p);
			} else if (c == "pose") {  // pose list [0|1] | pose <index> [percent] | pose find <text> [percent] | pose off
				std::istringstream ps(a);
				std::string        w;
				ps >> w;
				if (w == "list") {
					ps >> _poseTarget;
					RequestPoses();
				} else if (w == "off") {
					_poseIndex = -1;
					ApplyPose();
				} else if (w == "find") {
					std::string t;
					ps >> t >> _posePos;
					for (std::size_t i = 0; i < _poseNames.size(); ++i)
						if (_poseNames[i].find(t) != std::string::npos) {
							_poseIndex = static_cast<int>(i);
							break;
						}
					log::Info("cmd: pose {} = {}", _poseIndex, _poseIndex >= 0 && _poseIndex < static_cast<int>(_poseNames.size()) ? _poseNames[static_cast<std::size_t>(_poseIndex)] : "none");
					ApplyPose();
				} else {
					_poseIndex = std::atoi(w.c_str());
					ps >> _posePos;
					ApplyPose();
				}
			} else if (c == "bones") SetBoneEdit(on);  // bones on|off
			else if (c == "posemode") SetPoseMode(on);
			else if (c == "panel") SetPanelOpen(on);
			else if (c == "simple" || c == "full") {  // simple | full: the panel's mode
				_clean = false;
				SetPanelOpen(c == "full");  // (old names: simple = the viewfinder alone, full = the settings panel)
			}
			else if (c == "wpreset") {
				ApplyWorldLightPreset(std::clamp(static_cast<int>(x), 1, 6));
			}
			else if (c == "fx") {
				// fx add <kind 0..7> [size m] [strength 0..1] | fx clear | fx sel <i> | fx size <m> | fx amount <0..1> | fx fog <0..1> | fx log
				std::istringstream fs(a);
				std::string verb;
				fs >> verb;
				if (verb == "add") {
					int kind = 0; float size = -1, amount = -1;
					fs >> kind >> size >> amount;
					AddSceneFx(kind);
					if (auto* s = SelFx()) {
						if (size > 0) s->radius = std::clamp(size, 0.05F, 30.0F);
						if (amount >= 0) s->amount = std::clamp(amount, 0.0F, 1.0F);
					}
				} else if (verb == "clear") { _sceneFx.clear(); _fxSel = -1; }
				else if (verb == "sel") { int i = 0; fs >> i; _fxSel = std::clamp(i, 0, static_cast<int>(_sceneFx.size()) - 1); }
				else if (verb == "size") { float v = 1; fs >> v; if (auto* s = SelFx()) s->radius = std::clamp(v, 0.05F, 30.0F); }
				else if (verb == "amount") { float v = 1; fs >> v; if (auto* s = SelFx()) s->amount = std::clamp(v, 0.0F, 1.0F); }
				else if (verb == "fog") { float v = 0; fs >> v; _fxFog = std::clamp(v, 0.0F, 1.0F); }
				for (std::size_t i = 0; i < _sceneFx.size(); ++i) {
					const auto& e = _sceneFx[i];
					log::Info("fx {}: {} strength {:.2f} size {:.2f} m at {:.0f} {:.0f} {:.0f}{}", i, kSceneFxNames[std::clamp(e.type, 0, 7)],
						e.amount, e.radius, e.pos[0], e.pos[1], e.pos[2], static_cast<int>(i) == _fxSel ? " (selected)" : "");
				}
				MarkDirty();
			}
			else if (c == "weather") {  // weather <rain> <snow> <wind -1..1> [clock seconds, -1 = keep] [lightning 0..1] [storm clouds 0..1]
				float rn = 0, sn = 0, wd = 0, ck = -1, lt = 0, cl = 0;
				std::istringstream ws(a);
				ws >> rn >> sn >> wd >> ck >> lt >> cl;
				_fxClouds = std::clamp(cl, 0.0F, 1.0F);
				_fxLightning = std::clamp(lt, 0.0F, 1.0F);
				_fxRain = std::clamp(rn, 0.0F, 1.0F);
				_fxSnow = std::clamp(sn, 0.0F, 1.0F);
				_fxWind = std::clamp(wd, -1.0F, 1.0F);
				if (ck >= 0) _fxClock = ck;
				MarkDirty();
			}
			else if (c == "addmask") {
				// addmask clear | vignette | subject | <type 0..2> <exposure EV> <temp> <saturation> [invert 0|1] [feather 0..1] [contrast] [size or depth range]
				if (a == "clear") {
					_editorMasks.clear();
					_editorMaskTab = -1;
				} else if (a == "vignette") AddEditorMask(VignetteMask());
				else if (a == "subject") AddEditorMask(SubjectMask());
				else {
					EditorMask mk;
					std::istringstream ms(a);
					float ev = 0.0F, temp = 0.0F, sat = 0.0F;
					ms >> mk.type >> ev >> temp >> sat;
					mk.adj.exposure = std::clamp(static_cast<int>(std::lround(ev * 40.0F)), -200, 200);  // (the Exposure cell: 1 step = 0.025 EV)
					mk.adj.temperature = std::clamp(static_cast<int>(std::lround(temp * 100.0F)), -100, 100);
					mk.adj.basicSaturation = std::clamp(static_cast<int>(std::lround(sat * 100.0F)), -100, 100);
					mk.type = std::clamp(mk.type, 0, 2);
					mk.startX = 0.50F; mk.startY = 0.50F;
					mk.endX = 0.72F; mk.endY = 0.72F;
					mk.feather = 0.45F;
					int inv = 0;
					float feather = mk.feather, contrast = 0.0F, size = -1.0F;
					if (ms >> inv) mk.invert = inv != 0;
					if (ms >> feather) mk.feather = std::clamp(feather, 0.0F, 1.0F);
					if (ms >> contrast) mk.adj.contrast = std::clamp(static_cast<int>(std::lround(contrast * 100.0F)), -100, 100);
					if (ms >> size && size > 0.0F) {
						if (mk.type == 2) mk.depthRange = std::clamp(size, 0.05F, 4.0F);
						else { mk.endX = mk.startX + size; mk.endY = mk.startY + size; }
					}
					AddEditorMask(mk);
				}
				MarkDirty();
			}
			else if (c == "masklayer") {  // masklayer <i>: edit mask i (0-based), -1 = the full frame (as a click on its chip)
				_editorMaskTab = std::clamp(static_cast<int>(x), -1, static_cast<int>(_editorMasks.size()) - 1);
				_sideScroll = 0;
				MarkDirty();
			}
			else if (c == "maskset") {
				// maskset <editor cell key> <value>: set that Editor field on the selected mask's own edit (e.g. maskset editor_hsl_0_1 -100)
				std::istringstream ms(a);
				std::string key;
				int value = 0;
				ms >> key >> value;
				const auto tab = std::ranges::find(_tabs, "Editor", &Tab::name);
				if (tab != _tabs.end() && _editorMaskTab >= 0 && _editorMaskTab < static_cast<int>(_editorMasks.size())) {
					for (const auto& cell : tab->cells)
						if (cell.key == key && cell.gradeOffset >= 0) {
							auto& adj = _editorMasks[static_cast<std::size_t>(_editorMaskTab)].adj;
							*reinterpret_cast<int*>(reinterpret_cast<char*>(&adj) + cell.gradeOffset) = std::clamp(value, cell.gradeMin, cell.gradeMin + cell.editorSteps);
							log::Info("maskset: mask {} {} = {}", _editorMaskTab + 1, key, value);
						}
				}
				MarkDirty();
			}
			else if (c == "maskinv") {  // maskinv <0|1>: invert the selected mask
				if (_editorMaskTab >= 0 && _editorMaskTab < static_cast<int>(_editorMasks.size()))
					_editorMasks[static_cast<std::size_t>(_editorMaskTab)].invert = x > 0.5;
				MarkDirty();
			}
			else if (c == "panellog") {  // panellog: where the side panel's +, layer chips and rows are, as pointer u v (centres)
				const auto uv = [this](float px, float py) {
					return std::format("{:.4f} {:.4f}", (px - _view.x) / std::max(1.0F, _view.w), (py - _view.y) / std::max(1.0F, _view.h));
				};
				log::Info("panel +: {}", uv((_lwPlus[0] + _lwPlus[2]) * 0.5F, (_lwPlus[1] + _lwPlus[3]) * 0.5F));
				for (const auto& ch : _lwChips) log::Info("panel chip {}: {}", static_cast<int>(ch[4]), uv((ch[0] + ch[2]) * 0.5F, (ch[1] + ch[3]) * 0.5F));
				for (const auto& t : _lwTabRects) log::Info("panel tab {}: {}", static_cast<int>(t[4]), uv((t[0] + t[2]) * 0.5F, (t[1] + t[3]) * 0.5F));
				if (_maskAddMenu) log::Info("panel menu: {} .. {}", uv(_maskMenuRect[0], _maskMenuRect[1]), uv(_maskMenuRect[2], _maskMenuRect[3]));
				const auto rows = SidePanelRows();
				for (std::size_t i = 0; i < rows.size() && i < _lwRows.size(); ++i)
					log::Info("panel row {} {} '{}': {} (value {})", i, rows[i].kind, rows[i].label,
						uv((_lwRows[i][0] + _lwRows[i][2]) * 0.5F, (_lwRows[i][1] + _lwRows[i][3]) * 0.5F),
						uv((_lwRows[i][4] + _lwRows[i][5]) * 0.5F, (_lwRows[i][1] + _lwRows[i][3]) * 0.5F));
			}
			else if (c == "masklog") {
				for (std::size_t i = 0; i < _editorMasks.size(); ++i) log::Info("mask {}: {}", i, EncodeEditorMask(_editorMasks[i]));
			}
			else if (c == "wlight") {  // world lights: wlight add <0 soft|1 rim|2 spot> | del | sel <i> | nudge <axis 0..2> <m> | turn <yaw> <pitch> | power <x> | clear | log
				std::istringstream ws(a);
				std::string        sub;
				ws >> sub;
				if (sub == "add") { int t = 0; ws >> t; AddWorldLight(t); }
				else if (sub == "del") DeleteWorldLight(_wlSel);
				else if (sub == "undo" || sub == "redo") {  // test: Ctrl+Z / Ctrl+Y on the Lights page
					const bool did = sub == "undo" ? UndoLights() : RedoLights();
					log::Info("wlight {}: {} ({} lights, {} undo, {} redo)", sub, did ? "done" : "nothing", _wl.size(), _wlUndo.size(), _wlRedo.size());
				}
				else if (sub == "sel") { int i = 0; ws >> i; _wlSel = std::clamp(i, -1, static_cast<int>(_wl.size()) - 1); }
				else if (sub == "nudge") { int ax = 0; double m = 0; ws >> ax >> m; NudgeWorldLight(ax, m); }
				else if (sub == "clear") { _wl.clear(); _wlSel = -1; }
				else if (sub == "aim" && _wlSel >= 0 && _wlSel < static_cast<int>(_wl.size())) {  // (AIM AT FOCUS)
					PmCameraPose cp{};
					double       s[3], z;
					if (GetViewCamera(cp) && WlSubject(cp, s, z)) {
						auto&        w = _wl[static_cast<std::size_t>(_wlSel)];
						const double dx = s[0] - w.pos[0], dy = s[1] - w.pos[1], dz = s[2] - w.pos[2];
						w.yaw = static_cast<float>(std::atan2(dy, dx) * 57.29577951308232);
						w.pitch = static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) * 57.29577951308232);
					}
				}
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "turn") { auto& w = _wl[static_cast<std::size_t>(_wlSel)]; ws >> w.yaw >> w.pitch; }
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "power") { ws >> _wl[static_cast<std::size_t>(_wlSel)].look.power; }
				else if (sub == "follow") { int on = 0; ws >> on; SetWorldLightFollow(_wlSel, on != 0); }  // lights pass: Snap to Camera
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "cone") { auto& lk = _wl[static_cast<std::size_t>(_wlSel)].look; ws >> lk.coneDeg; float sf = -1; if (ws >> sf) lk.soft = sf; }  // (OUTER ANGLE in degrees, optional INNER as 1 - share)
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "softness") { ws >> _wl[static_cast<std::size_t>(_wlSel)].look.diffuseSoftness; }  // (Softness slider, 0..1)
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "affect") {  // 0 both, 1 characters, 2 scene
					int v = 0;
					ws >> v;
					_wl[static_cast<std::size_t>(_wlSel)].look.affect = static_cast<sl::Affect>(std::clamp(v, 0, 2));
				}
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "set") {  // set <range m> <cone deg> <soft 0..1> <diffuse softness 0..1> <kelvin>
					auto& look = _wl[static_cast<std::size_t>(_wlSel)].look;
					ws >> look.radius >> look.coneDeg >> look.soft >> look.diffuseSoftness >> look.kelvin;
				}
				else if (sub == "liftscale") { float s = 1; ws >> s; _liftScale = std::clamp(s, 0.0F, 1.0F); }
				else if (sub == "charfill") { int on = 1; ws >> on; _charFill = on != 0; float g = 0; if (ws >> g && g > 0) _charFillGain = g; }  // character fill A/B
				else if (sub == "grid") { ws >> _softGrid; float m = 0; if (ws >> m && m > 0) _softFace = m; _softGrid = std::clamp(_softGrid, 0, 6); }  // lab: soft-light grid test
				else if (sub == "nightlift") { int on = 1; ws >> on; _nightLift = on != 0; }  // night lift A/B
				else if (sub == "quality") { int on = 2; ws >> on; _rig.quality = on != 0; _rig.round2 = on >= 2; _rig.debug = std::max(0, on - 2); ++_rigVersion; }  // 0 before, 1 round 1, 2 round 2, 3 / 4 depth views  // A/B of the lights pass shading
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "shadow") { int on = 1; ws >> on; _wl[static_cast<std::size_t>(_wlSel)].look.shadow = on != 0; }
				// REFLECTOR (add it with `wlight add 7`): wlight refl <0 silver|1 gold|2 white> [size m] | wlight on <0|1>
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "refl") {
					auto& w = _wl[static_cast<std::size_t>(_wlSel)];
					int   surface = w.reflSurface;
					float size = w.reflSize;
					ws >> surface;
					if (!(ws >> size)) size = w.reflSize;
					w.reflSurface = std::clamp(surface, 0, 2);
					w.reflSize = std::clamp(size, 0.3F, 2.0F);
				}
				else if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) && sub == "on") { int on = 1; ws >> on; _wl[static_cast<std::size_t>(_wlSel)].on = on != 0; }
				if (sub == "log") {
					// (the shader only gets the capsules while a light is set to Characters Only / Scene Only: build them here anyway)
					PmCameraPose lcp{};
					auto probe = std::make_unique<sl::Rig>();
					if (GetViewCamera(lcp)) CharacterCapsules(lcp, *probe);
					log::Info("wlight: {} character capsules for {} Studio characters + Link (in the shader now: {}), quality {}",
						probe->capsuleCount, _sceneActors.size(), _rig.capsuleCount, int(_rig.quality));
				}
				for (std::size_t i = 0; i < _wl.size(); ++i)
					log::Info("wlight {}{}: type {} at ({:.2f}, {:.2f}, {:.2f}) yaw {:.1f} pitch {:.1f} power {:g}", i + 1, static_cast<int>(i) == _wlSel ? "*" : "", static_cast<int>(_wl[i].look.type),
						_wl[i].pos[0], _wl[i].pos[1], _wl[i].pos[2], _wl[i].yaw, _wl[i].pitch, _wl[i].look.power);
				for (int i = 0; i < _rig.count; ++i)
					log::Info("wlight {} in view: ({:.2f}, {:.2f}, {:.2f}) m, aim ({:.2f}, {:.2f}, {:.2f})", i + 1, _rig.lights[static_cast<std::size_t>(i)].vpos[0], _rig.lights[static_cast<std::size_t>(i)].vpos[1],
						_rig.lights[static_cast<std::size_t>(i)].vpos[2], _rig.lights[static_cast<std::size_t>(i)].vdir[0], _rig.lights[static_cast<std::size_t>(i)].vdir[1], _rig.lights[static_cast<std::size_t>(i)].vdir[2]);
			}
			else if (c == "posebank") {  // test: posebank build [pack part] | cancel
				if (a == "cancel") CancelPoseBankBuild("cancelled");
				else if (!PoseBankBuilding()) StartPoseBankBuild(a.size() > 6 && a.starts_with("build ") ? a.substr(6) : std::string());
				log::Info("posebank: {}", PoseBankBuildStatus());
			}
			else if (c == "bankcap") {  // test: bankcap player | bankcap dump <file>: record the live player's joints (lab: Link's moves for the bank)
				if (a == "player") {
					EditLivePlayer();
					const auto it = std::ranges::find(_sceneActors, true, &hookshot::SceneActor::livePlayer);
					hookshot::BankCaptureStart(it != _sceneActors.end() ? it->id : 0);
					log::Info("bankcap: recording {}", it != _sceneActors.end() ? "the player" : "NOTHING (no player entry)");
				} else if (a.starts_with("dump ")) {
					std::vector<hookshot::BankBone> bones;
					std::vector<hookshot::BankFrame> frames;
					hookshot::BankCaptureTake(bones, frames);
					std::ofstream f(std::filesystem::path(a.substr(5)));
					for (const auto& b : bones) f << "j " << b.name << ' ' << b.parent << '\n';
					for (const auto& fr : frames) {
						f << "t " << fr.t << '\n';
						for (const auto& m : fr.m) {
							for (float v : m) f << v << ' ';
							f << '\n';
						}
					}
					log::Info("bankcap: wrote {} joints, {} frames", bones.size(), frames.size());
				} else if (a == "stop") hookshot::BankCaptureStart(0);
			}
			else if (c == "holdday") {  // test: holdday on|off (the Time / Weather panel's Hold Daytime; ends with the camera)
				const bool ok = hookshot::SetDaytimeHeld(a == "on" || a == "1");
				log::Info("holdday: {} -> {}", ok ? "ok" : "refused", hookshot::DaytimeHeld() ? "held" : "running");
			}
			else if (c == "actor") {  // test: actor add <name> | sel <i> | pose|expr|spose|sexpr|look|idle <i> | yaw <deg> | joint <j> <rx> <ry> <rz> | del | list
				std::istringstream ss(a);
				std::string        sub, text;
				ss >> sub;
				std::getline(ss >> std::ws, text);
				const auto& assets = hookshot::SceneAssets();
				auto lower = [](std::string s) { for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); return s; };
				auto* sel = _sceneActorSel >= 0 && _sceneActorSel < static_cast<int>(_sceneActors.size()) ? &_sceneActors[static_cast<std::size_t>(_sceneActorSel)] : nullptr;
				const double value = std::atof(text.c_str());
				if (sub == "facesave") SaveCustomFaceNow();  // test: actor facesave | faceload <i> | facedel <i>
				else if (sub == "faceload") ApplyCustomFace(std::atoi(text.c_str()));
				else if (sub == "facedel") DeleteCustomFace(std::atoi(text.c_str()));
				else if (sub == "add") {
					int found = -1;
					for (std::size_t i = 0; i < assets.size() && found < 0; ++i)
						if (lower(assets[i].pack) == lower(text) || lower(assets[i].label) == lower(text)) found = static_cast<int>(i);
					for (std::size_t i = 0; i < assets.size() && found < 0; ++i)
						if (lower(assets[i].pack).find(lower(text)) != std::string::npos) found = static_cast<int>(i);
					if (found >= 0) {
						_sceneAsset = found;
						const auto before = _sceneActors.size();
						AddSceneActor();
						log::Info("actor add {} ({}): {} poses, {} expressions, {}", assets[static_cast<std::size_t>(found)].pack, assets[static_cast<std::size_t>(found)].label,
							assets[static_cast<std::size_t>(found)].poses.size(), assets[static_cast<std::size_t>(found)].expressions.size(), _sceneActors.size() > before ? "added" : "NOT added");
					} else log::Info("actor add: nothing matches '{}'", text);
				} else if (sub == "world" || sub == "worldedit") {  // test: actor world (list) / actor worldedit <i>
						std::vector<hookshot::WorldCharacter> chars;
						hookshot::WorldCharacters(chars);
						if (sub == "world")
							for (std::size_t i = 0; i < chars.size(); ++i)
								log::Info("actor world {}: {} kind {} actor 0x{:x} at {:.2f} {:.2f} {:.2f}, yaw {:.0f}, asset {}", i, chars[i].name, chars[i].kind, chars[i].actor,
									chars[i].position[0], chars[i].position[1], chars[i].position[2], chars[i].yaw, hookshot::AssetForModel(chars[i].name));
						else if (value >= 0 && static_cast<std::size_t>(value) < chars.size())
							log::Info("actor worldedit {}: {}", chars[static_cast<std::size_t>(value)].name, EditWorldCharacter(chars[static_cast<std::size_t>(value)]) ? "editing" : "NOT added");
						log::Info("actor world: {} characters", chars.size());
				} else if (sub == "player") {
						const int asset = hookshot::LivePlayerAsset();
						EditLivePlayer();
						log::Info("actor player: asset {} ({}), yaw {:.1f}, {}", asset, asset >= 0 ? assets[static_cast<std::size_t>(asset)].pack : std::string("not known yet"),
							hookshot::LivePlayerYaw(), std::ranges::any_of(_sceneActors, [](const hookshot::SceneActor& s) { return s.livePlayer; }) ? "editing" : "NOT added");
					} else if (sub == "sel") _sceneActorSel = static_cast<int>(value);
				else if (sub == "list") {
					for (std::size_t i = 0; i < _sceneActors.size(); ++i) {
						const auto& s = _sceneActors[i];
						std::array<float, 3> p{};
						const bool there = hookshot::SceneActorPosition(s.id, p);
						log::Info("actor {}: {} pose {} expr {} shared pose {} shared expr {} idle {} at {:.2f} {:.2f} {:.2f} ({}{})", i, assets[static_cast<std::size_t>(s.asset)].pack, s.pose, s.expression,
							s.sharedPose, s.sharedExpression, s.idleAnim, p[0], p[1], p[2], there ? "in the world" : "not there", hookshot::SceneActorFailed(s.id) ? ", FAILED" : "");
						log::Info("actor {}: face live {} bank {} sliders {:.1f} {:.1f} {:.1f} {:.1f} {:.1f} eyes {:.1f} {:.1f}", i, s.liveFace, s.bankFace,
							s.faceSlider[0], s.faceSlider[1], s.faceSlider[2], s.faceSlider[3], s.faceSlider[4], s.eyeClose[0], s.eyeClose[1]);
						log::Info("actor {}: yaw {:.1f} pitch {:.1f} roll {:.1f} quat {} base {:.1f} ({:.3f} {:.3f} {:.3f} {:.3f}) noclip {} hold height {} undo steps {} redo {}", i, s.yaw, s.pitch, s.roll, s.hasRotQuat, s.rotBaseYaw,
							s.rotQuat[0], s.rotQuat[1], s.rotQuat[2], s.rotQuat[3], s.noclip, s.holdHeight, _sceneUndo.size(), _sceneRedo.size());
					}
				} else if (sub == "undo" || sub == "redo") {  // test: actor undo | redo (Ctrl+Z / Ctrl+Y)
					const bool did = sub == "undo" ? UndoScene() : RedoScene();
					log::Info("actor: {} {} ({} actors, {} undo steps, {} redo)", sub, did ? "done" : "had nothing", _sceneActors.size(), _sceneUndo.size(), _sceneRedo.size());
				} else if (sub == "autoreset") {
					_autoResetMonsters = value != 0;
					log::Info("actor: autoreset {}", _autoResetMonsters ? "on" : "off");
				} else if (sub == "resetdarklink") {
					_resetDarkLink = value != 0;
					log::Info("actor: reset Dark Link {}", _resetDarkLink ? "on" : "off");
				} else if (sel) {
					if (sub == "pose") sel->pose = static_cast<int>(value);
					else if (sub == "expr") sel->expression = static_cast<int>(value), sel->liveFace = 0;
					else if (sub == "spose") sel->sharedPose = static_cast<int>(value);
					else if (sub == "sexpr") sel->sharedExpression = static_cast<int>(value);
					else if (sub == "bpose" || sub == "bface") {  // a pose bank entry by key ("<pack>/<clip>", or part of it); "0" = none
						const auto bank = hookshot::SceneBankPoses();
						int found = 0;
						for (std::size_t i = 0; i < bank.size() && !found && text != "0"; ++i)
							if (bank[i].face == (sub == "bface") && lower(bank[i].key).find(lower(text)) != std::string::npos) found = static_cast<int>(i) + 1;
						(sub == "bface" ? sel->bankFace : sel->bankPose) = found;
						(sub == "bface" ? sel->expression : sel->pose) = 0;
						if (sub == "bface") sel->liveFace = 0;
						log::Info("actor: bank {} {}", sub == "bface" ? "face" : "pose", found ? bank[static_cast<std::size_t>(found) - 1].key : "none");
					}
					else if (sub == "cface") {  // a common expression by number (1 Happy .. 6 Hurt), 0 = none
						sel->liveFace = std::clamp(static_cast<int>(value), 0, hookshot::kCommonFaceCount);
						sel->bankFace = 0, sel->expression = 0;
						log::Info("actor: common face {} ({})", sel->liveFace, hookshot::SceneCommonFaceLabel(sel->liveFace - 1));
					}
					else if (sub == "eyeauto") sel->eyeManual = false, sel->eyeClose = {}, _eyePending[sel->id] = GetTickCount64() + 6000;  // as the menu does after an expression is picked
				else if (sub == "fstr") sel->faceStrength = static_cast<float>(std::clamp(value, 0.0, 2.0));
					else if (sub == "fs") {  // actor fs <0 brows|1 brow shape|2 one brow|3 smile|4 mouth open> <-1..1>
						std::istringstream fs(text);
						int which = -1;
						double v = 0;
						fs >> which >> v;
						if (which >= 0 && which < static_cast<int>(hookshot::kSceneFaceSliders)) {
							sel->faceSlider[static_cast<std::size_t>(which)] = static_cast<float>(std::clamp(v, which == 4 ? 0.0 : -1.0, 1.0));
							log::Info("actor: face slider {} ({}) {:.2f}", which, hookshot::kSceneFaceSliderLabels[which], sel->faceSlider[static_cast<std::size_t>(which)]);
						}
					}
					else if (sub == "eyeaim") {  // actor eyeaim <degrees, + = the character's right> <degrees, + = up (the user 2026-11-28)>
						std::istringstream es(text);
						double yaw = 0, pitch = 0;
						es >> yaw >> pitch;
						sel->eyeAim = { static_cast<float>(std::clamp(yaw, -45.0, 45.0)), static_cast<float>(std::clamp(pitch, -20.0, 20.0)) };
						log::Info("actor: eye direction {:.0f} {:.0f}", sel->eyeAim[0], sel->eyeAim[1]);
					}
					else if (sub == "eye") {  // actor eye <left 0..1> <right 0..1>: the character's own left and right
						std::istringstream es(text);
						double left = 0, right = 0;
						es >> left >> right;
						sel->eyeClose = { static_cast<float>(std::clamp(left, 0.0, 1.0)), static_cast<float>(std::clamp(right, 0.0, 1.0)) };
					}
					else if (sub == "part") {  // part <0 brows|1 eyes|2 mouth> <key part | 0 (as the expression) | default> [strength]
						std::istringstream ps(text);
						int         part = 0;
						std::string key;
						float       strength = 1;
						ps >> part >> key;
						if (!(ps >> strength)) strength = 1;
						if (part >= 0 && part < 3) {
							const auto bank = hookshot::SceneBankPoses();
							int found = key == "default" ? -1 : 0;
							for (std::size_t i = 0; i < bank.size() && !found && key != "0"; ++i)
								if (bank[i].face && lower(bank[i].key).find(lower(key)) != std::string::npos) found = static_cast<int>(i) + 1;
							sel->partFace[static_cast<std::size_t>(part)] = found;
							sel->partStrength[static_cast<std::size_t>(part)] = std::clamp(strength, 0.0F, 1.0F);
							log::Info("actor: face part {} = {} at {:.0f}%", part, found > 0 ? bank[static_cast<std::size_t>(found) - 1].key : found < 0 ? "default" : "as the expression", strength * 100);
						}
					}
					else if (sub == "look") sel->lookAtCamera = static_cast<int>(value);
					else if (sub == "hand") {  // actor hand <left> <right>: 0 Default, 1 Relaxed, 2 Fist, 3 Point, 4 Peace, 5 Open
						std::istringstream hs(text);
						int left = 0, right = 0;
						hs >> left >> right;
						sel->leftHand = std::clamp(left, 0, 5), sel->rightHand = std::clamp(right, 0, 5);
					}
					else if (sub == "hold") {  // test: actor hold <holder index, -1 = nobody> <0 right | 1 left | 2 back>
						std::istringstream hs(text);
						int holder = -1, where = 0;
						hs >> holder >> where;
						sel->heldBy = holder >= 0 && holder < static_cast<int>(_sceneActors.size()) ? _sceneActors[static_cast<std::size_t>(holder)].id : 0;
						sel->holdHand = std::clamp(where, 0, 2);
					}
					else if (sub == "grip") {  // test: actor grip <shift x y z cm> <turn x y z deg>
						std::istringstream hs(text);
						for (auto& v : sel->holdOffset) hs >> v;
						for (auto& v : sel->holdTurn) hs >> v;
					}
					else if (sub == "idle") sel->idleAnim = value >= 0.5;
					else if (sub == "yaw") {
						const float base = sel->hasRotQuat ? sel->rotBaseYaw : sel->yaw;
						const float nv = static_cast<float>(value);
						hookshot::ApplyActorRotDelta(*sel, base, 1, std::remainder(nv - sel->yaw, 360.0F));
						sel->yaw = nv;
					}
					else if (sub == "pitch") {
						const float base = sel->hasRotQuat ? sel->rotBaseYaw : sel->yaw;
						const float nv = static_cast<float>(value);
						hookshot::ApplyActorRotDelta(*sel, base, 0, std::remainder(nv - sel->pitch, 360.0F));
						sel->pitch = nv;
					}
					else if (sub == "roll") {
						const float base = sel->hasRotQuat ? sel->rotBaseYaw : sel->yaw;
						const float nv = static_cast<float>(value);
						hookshot::ApplyActorRotDelta(*sel, base, 2, std::remainder(nv - sel->roll, 360.0F));
						sel->roll = nv;
					}
					else if (sub == "rotreset") sel->pitch = 0.0F, sel->roll = 0.0F, sel->rotQuat = { 0.0F, 0.0F, 0.0F, 1.0F }, sel->hasRotQuat = false;
					else if (sub == "noclip") sel->noclip = value >= 0.5, sel->holdHeight = sel->holdHeight || sel->noclip;
					else if (sub == "zrel") sel->position[2] += static_cast<float>(value), sel->holdHeight = true, _groundRetryId = _groundRetryId == sel->id ? -1 : _groundRetryId;  // test: lift it by <m>
					else if (sub == "z") sel->position[2] = static_cast<float>(value), sel->holdHeight = true, _groundRetryId = _groundRetryId == sel->id ? -1 : _groundRetryId;  // test: lift it (then `actor ground`)
					else if (sub == "shift") {  // test: actor shift <dx> <dy> (metres, like a drag on the floor)
						std::istringstream ss(text);
						float dx = 0, dy = 0;
						ss >> dx >> dy;
						sel->position[0] += dx, sel->position[1] += dy;
					}
					else if (sub == "tolink") {  // test: actor tolink <dx> <dy>: put it that far from Link (metres)
							std::istringstream ss(text);
							float dx = 1.5F, dy = 0;
							ss >> dx >> dy;
							std::array<float, 3> link{};
							if (hookshot::PlayerPosition(link)) {
								sel->position = { link[0] + dx, link[1] + dy, link[2] };
								log::Info("actor tolink: Link at {:.2f} {:.2f} {:.2f}, actor to {:.2f} {:.2f}", link[0], link[1], link[2], sel->position[0], sel->position[1]);
							}
						}
						else if (sub == "ground") RequestGround(sel->id);
					else if (sub == "joint") {
						std::istringstream js(text);
						int                j = 0;
						float              r[3]{};
						js >> j >> r[0] >> r[1] >> r[2];
						if (j >= 0 && j < static_cast<int>(sel->joints.size())) sel->joints[static_cast<std::size_t>(j)].rotation = { r[0], r[1], r[2] };
					} else if (sub == "frame") {  // test: actor frame [metres]: the free camera that far in front of it, at head height, facing it
						// height from the character's own joints (sampled for a few seconds after this command: send it twice)
						_frameJointsUntil = GetTickCount64() + 4000;
						PmCameraPose cp{};
						std::array<float, 3> at = sel->position;
						(void)hookshot::SceneActorPosition(sel->id, at);
						double height = 0;
						hookshot::SceneJointPoints points;
						if (hookshot::SceneActorJoints(sel->id, points))
							for (const auto& pt : points)
								if (pt.valid) height = std::max(height, static_cast<double>(pt.position[2] - at[2]));
						const double d = value > 0.2 ? value : std::max(2.2, 1.5 * height);
						const bool flat = height <= 0.2 && value > 0.2;  // a lying item (or joints not read yet: send it twice): look down at it from above
						if (_adapter.GetCamera(cp) && (height > 0.2 || flat)) {
							constexpr double kDeg = 3.14159265358979 / 180.0;
							const double yaw = sel->yaw * kDeg, fx = std::sin(yaw), fy = std::cos(yaw), upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 1.0;
							cp.position[0] = static_cast<float>(at[0] + fx * d * upm);
							cp.position[1] = static_cast<float>(at[1] + fy * d * upm);
							cp.position[2] = static_cast<float>(at[2] + (flat ? 0.6 * d : 0.88 * height) * upm);
							cp.yaw = static_cast<float>(std::atan2(-fy, -fx) / kDeg), cp.pitch = flat ? -31.0F : 0.0F, cp.roll = 0;
							_adapter.SetCamera(cp);
							log::Info("actor frame: camera at {:.2f} {:.2f} {:.2f} yaw {:.0f} (actor at {:.2f} {:.2f} {:.2f} yaw {:.0f}, {:.2f} m tall)", cp.position[0], cp.position[1], cp.position[2], cp.yaw, at[0], at[1], at[2], sel->yaw, height);
						} else log::Info("actor frame: no joints read yet (send it again)");
					} else if (sub == "centroid") {  // test: the middle of the character's joints (follows the body however the game moves it)
						hookshot::SceneJointPoints points;
						double c[3]{};
						int    n = 0;
						if (hookshot::SceneActorJoints(sel->id, points))
							for (const auto& pt : points)
								if (pt.valid) { for (int k = 0; k < 3; ++k) c[k] += pt.position[k]; ++n; }
						if (n) log::Info("actor centroid: {:.3f} {:.3f} {:.3f} ({} joints)", c[0] / n, c[1] / n, c[2] / n, n);
						else log::Info("actor centroid: no joints");
					} else if (sub == "joints") {  // test: the joint slots this character has (label, parent, where)
						hookshot::SceneJointPoints points;
						const bool have = hookshot::SceneActorJoints(sel->id, points);
						PmCameraPose cam{};
						const bool view = GetViewCamera(cam);
						for (std::size_t j = 0; have && j < points.size(); ++j) {
							hookshot::SceneJointInfo info;
							float sx = 0, sy = 0;  // where the handle is, as pointer u v (for `pointer` + `click` tests)
							const bool on = view && ViewProject(cam, points[j].position[0], points[j].position[1], points[j].position[2], sx, sy);
							if (points[j].valid && hookshot::SceneActorJointInfo(sel->id, j, info))
								log::Info("actor joints {}: {} parent {} at {:.2f} {:.2f} {:.2f} screen {}{}", j, info.label, info.parent,
									points[j].position[0], points[j].position[1], points[j].position[2],
									on ? std::format("{:.4f} {:.4f}", (sx - _view.x) / std::max(1.0F, _view.w), (sy - _view.y) / std::max(1.0F, _view.h)) : std::string("off"),
									static_cast<int>(j) == _sceneJointSel ? " SELECTED" : "");
						}
						log::Info("actor joints: selected {}, handles {}, joint target {}", _sceneJointSel, _sceneJointHandles, SceneJointTarget() != 0);
					} else if (sub == "del") DeleteSceneActor();
					else if (sub == "reset") ResetSceneActorAnimation(_sceneActorSel, "Reset Animation");
					else if (sub == "autoreset") _autoResetMonsters = value != 0;
					log::Info("actor {}: {} {}", _sceneActorSel, sub, text);
				}
			}
			else if (c == "state") {  // state save | load <i> | del <i>
				std::istringstream ss(a);
				std::string        sub;
				int                i = _stateSel;
				ss >> sub >> i;
				if (sub == "save") SaveStateNow();
				else if (sub == "load") ApplyState(i);
				else if (sub == "del") DeleteState(i);
			}
			else if (c == "cpose") {  // custom poses: cpose save | load <i> | del <i> ("pose" is the game-pose command above)
				std::istringstream ss(a);
				std::string        sub;
				int                i = _customPoseSel;
				ss >> sub >> i;
				if (sub == "save") SaveCustomPoseNow();
				else if (sub == "load") ApplyCustomPose(i);
				else if (sub == "del") DeleteCustomPose(i);
			}
			else if (c == "tab") {  // tab <name>: open the panel on that page
				for (std::size_t t = 0; t < _tabs.size(); ++t) {
					std::string n = _tabs[t].name, want = a;
					for (auto& ch : n) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
					for (auto& ch : want) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
					if (want == "relight") want = "lights";
					else if (want == "keys") want = "hotkeys";
					else if (want == "scene") want = "studio";
					else if (want == "motion") want = "replay";
					else if (want == "photo") want = "shot";
					else if (want == "look" || want == "film") want = "recipes";
					else if (want == "troubleshooting" || want == "advanced") want = "advanced settings";
					else if (want == "states" || want == "state" || want == "savestate") want = "save state";
					else if (want == "dof" || want == "depth of field") want = "focus";
					if (n == want) {
							SetActiveTab(static_cast<int>(t));
						_page = 0;
						SetPanelOpen(true);
					}
				}
			} else if (c == "pointer") {  // pointer <u> <v>: the panel's pointer at that point of the frame (0..1)
				std::scoped_lock l(_mouseLock);
				_mouseX = _view.x + static_cast<float>(x) * _view.w;
				_mouseY = _view.y + static_cast<float>(y) * _view.h;
			} else if (c == "click") {  // click [right|middle]: as if that mouse button went down where the pointer is
				std::scoped_lock l(_mouseLock);
				_mouseEvents.push_back({ a == "right" ? MouseEv::RightDown : a == "middle" ? MouseEv::MiddleDown : MouseEv::LeftDown });
			} else if (c == "wheel") {
				std::scoped_lock l(_mouseLock);
				_mouseEvents.push_back({ MouseEv::Wheel, static_cast<float>(x) });
			}
			else if (c == "prop") StudioAddProp();  // prop: copy the object at the focus point
			else if (c == "lightlines") _sMarkers = on;
			else if (c == "help") _helpOpen = on;
			else if (c == "set") {  // set <cell label> <option text or index>: any panel setting by name (case-insensitive)
				auto low = [](std::string s) { for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); return s; };
				bool        done = false;
				std::string label = a, val;
				// the label is the longest leading run of words that names a cell; the rest is the value
				for (std::size_t sp = a.size(); !done && sp != std::string::npos && sp > 0; sp = sp == 0 ? std::string::npos : a.rfind(' ', sp - 1)) {
					const std::string lab = a.substr(0, sp), v = sp < a.size() ? a.substr(sp + 1) : std::string();
					for (auto& t : _tabs)
						for (auto& cell : t.cells) {
							if (done || low(cell.label) != low(lab)) continue;
							const auto opts = cell.options();
							int        idx = -1;
							for (int i = 0; i < static_cast<int>(opts.size()); ++i)
								if (low(opts[static_cast<std::size_t>(i)]) == low(v)) idx = i;
							if (idx < 0 && !v.empty() && std::isdigit(static_cast<unsigned char>(v[0])) && v.find_first_not_of("0123456789") == std::string::npos) idx = std::atoi(v.c_str());
							if (idx >= 0 && idx < static_cast<int>(opts.size())) cell.select(idx), done = true;
							else if (cell.click && v.empty()) cell.click(), done = true;
							if (done) label = lab, val = v;
						}
					if (sp == 0) break;
				}
				log::Info("cmd: set {} {} -> {}", label, val, done ? "ok" : "no such cell or value");
				MarkDirty();
			}
			else if (c == "light") {  // light add <type 0-5> | sel <i> | place <i> | dist <i> | height <i> | power <cd> | kelvin <k> | cone <deg> | size <w> <h> | soft <0-1> | color <r> <g> <b> | here | del | clear
				std::istringstream ls(a);
				std::string        w;
				double             v = 0, v2 = 0, v3 = 0;
				ls >> w >> v >> v2 >> v3;
				if (w == "add") StudioAdd(static_cast<int>(v));
				else if (w == "sel") _sSel = std::clamp(static_cast<int>(v), 0, std::max(0, static_cast<int>(_sLights.size()) - 1));
				else if (w == "del") StudioDelete();
				else if (w == "clear") _sLights.clear();
				else if (w == "setup") {  // light setup <index> [subject name]
					const auto all = AllSetups();
					if (v >= 0 && v < all.size()) _sSetup = static_cast<int>(v), ApplySetup(*all[static_cast<std::size_t>(v)]);
				} else if (w == "subject") {  // light subject <name> | player | focus
					const std::string n = a.size() > 8 ? a.substr(8) : std::string("player");
					_sSubject = n == "player" ? "@player" : n == "focus" ? "@focus" : n;
				}
				else if (w == "save") SaveSetup();
				else if (w == "list") {
					for (std::size_t i = 0; i < _sLights.size(); ++i) {
						const auto& s = _sLights[i];
						log::Info("cmd: light {} {} on {} angle {:.0f} dist {:.2f} height {:.2f} at ({:.0f}, {:.0f}, {:.0f}) yaw {:.0f} pitch {:.0f}", i + 1, StudioTypes()[static_cast<std::size_t>(s.l.type)],
							s.attach.empty() ? std::string("(free)") : s.attach, s.angle, s.distM, s.heightM, s.l.position[0], s.l.position[1], s.l.position[2], s.l.yaw, s.l.pitch);
					}
					for (int i = 0; i < _adapter.CharacterCount(); ++i) {
						float h[3]{}, y = 0;
						const bool ok = _adapter.CharacterPose(i, h, y);
						log::Info("cmd: character {} {} {} ({:.0f}, {:.0f}, {:.0f}) facing {:.0f}", i, _adapter.CharacterName(i), ok ? "at" : "n/a", h[0], h[1], h[2], y);
					}
				}
				else if (auto* s = SelLight()) {
					if (w == "place") { const int p = std::clamp(static_cast<int>(v), 0, 11); s->angle = kPlaceAngle[p], s->heightM = kPlaceHeight[p], s->distM = kPlaceDist[p], s->aim = true; StudioPlace(*s, true); }
					else if (w == "dist") s->distM = v, StudioPlace(*s, true);  // metres
					else if (w == "angle") s->angle = v, StudioPlace(*s, true);  // degrees, + = camera-left
					else if (w == "hue") s->hue = static_cast<float>(v), s->sat = static_cast<float>(v2), StudioGel(*s);
					else if (w == "haze") s->l.haze = static_cast<float>(v);
					else if (w == "attach") {  // light attach <name> | focus | free
						const std::string n = a.size() > 7 ? a.substr(7) : std::string("focus");
						StudioSetAttach(*s, n == "free" ? std::string() : n == "focus" ? std::string("@focus") : n);
					}
					else if (w == "height") s->heightM = v, StudioPlace(*s, true);  // metres above the head
					else if (w == "power") s->l.intensity = static_cast<float>(v);
					else if (w == "kelvin") s->l.kelvin = static_cast<float>(v);
					else if (w == "cone") s->l.coneDeg = static_cast<float>(v);
					else if (w == "size") s->l.width = static_cast<float>(v), s->l.height = static_cast<float>(v2);
					else if (w == "soft") s->l.softness = static_cast<float>(v);
					else if (w == "shadows") s->l.shadows = v != 0;
					else if (w == "color") s->l.color[0] = static_cast<float>(v), s->l.color[1] = static_cast<float>(v2), s->l.color[2] = static_cast<float>(v3);
					else if (w == "here") StudioHere(*s);
				}
				for (std::size_t i = 0; i < _sLights.size(); ++i) {
					const auto& l = _sLights[i].l;
					log::Info("cmd: light {} {} at ({:.0f}, {:.0f}, {:.0f}) pitch {:.1f} yaw {:.1f} {:.0f} cd {:.0f} K floor {:.0f}", i, StudioTypes()[static_cast<std::size_t>(l.type)],
						l.position[0], l.position[1], l.position[2], l.pitch, l.yaw, l.intensity, l.kelvin, l.floorZ);
				}
			} else if (c == "campos") {  // campos x y z pitch yaw: put the free camera there (world units, degrees)
				double       pitch = 0, yaw = 0;
				as >> pitch >> yaw;
				PmCameraPose cp{};
				if (_adapter.GetCamera(cp)) {
					cp.position[0] = static_cast<float>(x), cp.position[1] = static_cast<float>(y), cp.position[2] = static_cast<float>(z);
					cp.pitch = static_cast<float>(pitch), cp.yaw = static_cast<float>(yaw), cp.roll = 0;
					_adapter.SetCamera(cp);
				}
			} else if (c == "rigs") {  // rigs on | off | auto | manual
				if (a == "auto" || a == "manual") _sRigsAuto = a == "auto";
				else _sRigs = on;
			} else if (c == "action") {  // action <hotkey name>: as pressing that hotkey (freeze, floating_camera, shoot, ...)
				for (int i = 0; i < kActionCount; ++i)
					if (GetActionInfo(static_cast<Action>(i)).id == a) RunAction(static_cast<Action>(i));
			} else if (c == "hotsample") SetHotsample(static_cast<int>(x));  // 0 off, 1 x2, 2 x3, 3 x4, 4 8K, 5 16K
			else if (c == "vramlimit") _vramLimit = std::clamp(x, 0.1, 0.85);  // tests: cap lower (never higher than the default)
			else if (c == "vram") {
				const auto vi = vram::Query();
				log::Info("cmd: VRAM {} {:.2f} of {:.2f} GB budget at {}x{}", vi.ok ? "ok" : "unknown", vi.usage / 1e9, vi.budget / 1e9, _bbWidth, _bbHeight);
			}
			else if (c == "recipe") {  // recipe <name> [strength %]
				const auto& rs = film::Recipes();
				std::string name = a;
				int         pct = -1;
				if (const auto sp = a.find_last_of(' '); sp != std::string::npos && std::isdigit(static_cast<unsigned char>(a[sp + 1]))) {
					name = a.substr(0, sp);
					pct = std::atoi(a.c_str() + sp + 1);
				}
				for (std::size_t i = 0; i < rs.size(); ++i)
					if (rs[i].name == name) _recipe = static_cast<int>(i);
				if (pct >= 0) _recipeStrength = std::clamp(pct, 0, 150);
				log::Info("cmd: recipe {} at {}%", rs[static_cast<std::size_t>(_recipe)].name, _recipeStrength);
			}
			else if (c == "expression") {  // expression <name>
				const auto& all = FaceExpressions();
				for (std::size_t i = 0; i < all.size(); ++i)
					if (a == all[i].name) ApplyExpression(static_cast<int>(i));
			}
			else if (c == "morph") {  // morph <name> <weight 0..1> | morph off
				std::istringstream ms(a);
				std::string        name;
				float              wgt = 0;
				ms >> name >> wgt;
				if (name == "off") {
					_morphs.clear();
					_adapter.SetMorph(nullptr, 0);
				} else SetMorph(name, wgt);
			} else if (c == "ringturn") {  // ringturn <bone> x|y|z <deg>: what dragging that colour ring does
				std::istringstream rs(a);
				std::string        name, ax;
				float              deg = 0;
				rs >> name >> ax >> deg;
				for (std::size_t k = 0; k < _boneKeys.size(); ++k) {
					float axes[9];
					if (_boneNames[static_cast<std::size_t>(_boneKeys[k])] != name || !_adapter.GetBoneWorldAxes(_boneKeys[k], axes)) continue;
					const int i = ax == "y" ? 1 : ax == "z" ? 2 : 0;
					_boneSel = static_cast<int>(k);
					_adapter.RotateBoneWorld(name, axes[i * 3], axes[i * 3 + 1], axes[i * 3 + 2], deg);
				}
			} else if (c == "select") {  // select <bone>: as clicking a joint in Pose Mode (shows its rings, fingers)
				for (std::size_t k = 0; k < _boneKeys.size(); ++k)
					if (_boneNames[static_cast<std::size_t>(_boneKeys[k])] == a) _boneSel = static_cast<int>(k);
			}
			else if (c == "jointturn") {  // jointturn <bone> view|up|right <deg>: the same turn a mouse drag makes
				std::istringstream js(a);
				std::string        name, ax;
				float              deg = 0;
				js >> name >> ax >> deg;
				for (std::size_t k = 0; k < _boneKeys.size(); ++k)
					if (_boneNames[static_cast<std::size_t>(_boneKeys[k])] == name) {
						_boneSel = static_cast<int>(k);
						TurnJoint(static_cast<int>(k), ax == "up" ? 1 : ax == "right" ? 2 : 0, deg);
					}
			} else if (c == "jointlog") {  // the projected joints, as Pose Mode draws them
				std::string s;
				for (std::size_t k = 0; k < _jointScreen.size() && k < _boneKeys.size(); ++k)
					if (_jointScreen[k][2]) s += std::format("{}({:.0f},{:.0f}) ", _boneNames[static_cast<std::size_t>(_boneKeys[k])], _jointScreen[k][0], _jointScreen[k][1]);
				log::Info("cmd: joints {}", s.empty() ? std::string("none (Pose Mode off or no bones yet)") : s);
			}
			else if (c == "bone") {                    // bone <name> <bend> <turn> <tilt>
				std::istringstream bs(a);
				std::string        name;
				float              p = 0, yw = 0, r = 0;
				bs >> name >> p >> yw >> r;
				auto& o = _boneOffsets[name];
				o = { p, yw, r };
				SetBoneOffset(name, -1, 0);
			} else if (c == "posesave") SavePose(a);
			else if (c == "poseload") {
				if (!LoadPose(PoseDir() / (a + ".pose"))) log::Info("cmd: no pose file {}", a);
			} else if (c == "lightpreset") {  // lightpreset <0..9>: ApplyLightPreset
				if (!ApplyLightPreset(static_cast<int>(x))) log::Info("cmd: no light preset {}", x);
			} else if (c == "lightsclear") ClearScreenLights();
			else if (c == "lightadd") {  // lightadd <type 0 soft|1 rim|2 spot> <angle> <dist> <height> <power> [kelvin]
				std::istringstream ls(a);
				double             ty = 0, an = 45, di = 1.5, he = 0.4, pw = 2, k = 5600;
				ls >> ty >> an >> di >> he >> pw;
				if (!(ls >> k)) k = 5600;
				sl::Light l;
				l.type = static_cast<sl::Type>(std::clamp(static_cast<int>(ty), 0, 2));
				l.angleDeg = static_cast<float>(an);
				l.distM = static_cast<float>(di);
				l.heightM = static_cast<float>(he);
				l.power = static_cast<float>(pw);
				l.kelvin = static_cast<float>(k);
				if (!AddScreenLight(l)) log::Info("cmd: 6 lights already");
			} else if (c == "lightmove") {  // lightmove <index> <angle> [dist] [height]
				const int i = static_cast<int>(x);
				if (i >= 0 && i < _rig.count) {
					auto& l = _rig.lights[static_cast<std::size_t>(i)];
					l.angleDeg = static_cast<float>(y);
					if (as >> z) l.distM = static_cast<float>(z);
					double hh = 0;
					if (as >> hh) l.heightM = static_cast<float>(hh);
					RigChanged();
				}
			} else if (c == "ambient") {  // ambient <0..1>
				_rig.ambient = static_cast<float>(std::clamp(x, 0.0, 1.0));
				RigChanged();
			} else if (c == "bounce") {  // bounce <0..2> (round 5: one-bounce light strength)
				_rig.bounce = static_cast<float>(std::clamp(x, 0.0, 2.0));
				RigChanged();
			} else if (c == "floorshadow") {  // floorshadow <0..1>
				_rig.floorShadow = static_cast<float>(std::clamp(x, 0.0, 1.0));
				RigChanged();
			} else if (c == "halfblur") {  // halfblur 0|1|2: the live blur at half resolution off, above 1440p (default), always
				g_pmHalfBlur = static_cast<int>(x); log::Info("half-resolution blur {}", g_pmHalfBlur.load());
			} else if (c == "lightpass") {  // lightpass 0|1: the backdrop and lights worked out before the blur (1) or after it (0, the old way)
				g_pmLightPass = static_cast<int>(x); log::Info("light pass {}", g_pmLightPass.load());
			} else if (c == "blurtest") {
				g_pmBlurTest = static_cast<int>(x);
			} else if (c == "lowlat") { g_pmLowLatency = static_cast<int>(x); log::Info("low latency wait {}", g_pmLowLatency.load());
			} else if (c == "fxpack") {  // (test: the rain / snow values last sent to the shader)
				const auto& q = g_fxPackSeen;
				log::Info("fx pack: clock {:.2f} streak {:.2f} down {:.2f} {:.2f} {:.2f} north {:.2f} {:.2f} {:.2f} rain {:.2f} snow {:.2f}", q[18], q[19], q[20], q[21], q[22], q[23], q[24], q[25], q[5], q[26]);
			} else if (c == "hideworld") {  // test: hideworld <bits> (1 monsters, 2 NPCs, 4 animals)
				const int k = static_cast<int>(x);
				_hideMonsters = (k & 1) != 0, _hideNpcs = (k & 2) != 0, _hideAnimals = (k & 4) != 0;
				SendHideWorld();
				log::Info("hide world {}", k);
			} else if (c == "movetaps") { _movingTaps = static_cast<int>(x); log::Info("blur taps while the camera moves: {}", _movingTaps);
			} else if (c == "fxlag") {  // test: presents the weather's camera waits for the picture (see GetShownCamera)
				_shownLag = x < 0 ? -1.0F : std::clamp(static_cast<float>(x), 0.0F, 14.0F);
				log::Info("weather camera lag {} presents", _shownLag);
			} else if (c == "spin") {
				_spinDeg = static_cast<float>(x);
				std::istringstream ss(a);
				double yy = 0, pp = 0;
				ss >> yy >> pp;
				_spinPitch = static_cast<float>(pp);
			} else if (c == "frametimes") {
				_frameTiming = std::clamp(static_cast<int>(x), 10, 5000);
			} else if (c == "fgfilm") {  // test: the film pass before frame generation while time runs (1, the default) or frame generation off (0)
			_fgFilmOn = std::clamp(static_cast<int>(x), 0, 2);
		} else if (c == "fgshot") {  // test: keep it on during photos too, so a photo shows what frame generation puts on screen
			_fgShotTest = x != 0;
		} else if (c == "fgkeep") {  // test: keep the game's frame generation on while the camera is up
				_keepFrameGen = x != 0;
				hookshot::SetFrameGen(!_cameraOn || _keepFrameGen);
			} else if (c == "replay") {  // test: replay rec (toggle) | play [index] | stop | list
				std::istringstream in(a);
				std::string w;
				in >> w;
				if (w == "rec") ToggleGameplayRecording();
				else if (w == "stop") StopReplay(true);
				else if (w == "play") { int i = -1; RefreshReplayTakes(); if (in >> i) _replaySel = i; StartReplay(); }
				else if (w == "look" || w == "follow") {  // test: replay look <model prefix> [metres]: the free camera that far south of where it is now, looking at it (follow: every frame; follow with no name stops)
					if (w == "follow") { _replayFollow.clear(); _replayFollowDist = 4; _replayFollowSide = 0; in >> _replayFollow >> _replayFollowDist >> _replayFollowSide; }
					std::string pre = w == "follow" ? std::string() : std::string("?");
					double d = 4;
					if (!pre.empty()) in >> pre >> d;
					std::array<float, 3> g{};
					PmCameraPose cp{};
					if (pre.empty()) {}
					else if (hookshot::WorldReplayTrackPlace(pre, g) && _adapter.GetCamera(cp)) {
						const double h = 0.5 * d;
						cp.position[0] = g[0], cp.position[1] = static_cast<float>(g[2] - d), cp.position[2] = static_cast<float>(g[1] + 0.6 + h);
						cp.yaw = 90.0F, cp.pitch = static_cast<float>(-std::atan2(h, d) * 57.29578), cp.roll = 0;
						_adapter.SetCamera(cp);
						log::Info("replay look: {} at {:.2f} {:.2f} {:.2f}", pre, g[0], g[1], g[2]);
					} else log::Info("replay look: no {} now", pre);
				}
				else if (w == "list") { RefreshReplayTakes(); for (std::size_t i = 0; i < _replayTakes.size(); ++i) log::Info("replay take {}: {}", i, _replayTakes[i].string()); }
				else if (w == "pause") { int v = 1; in >> v; hookshot::WorldReplayPause(v != 0); }
				else if (w == "seek") { double v = 0; in >> v; hookshot::WorldReplaySeek(v); }
				else if (w == "speed") { int v = 2; in >> v; _replaySpeedSel = std::clamp(v, 0, static_cast<int>(kReplaySpeeds.size()) - 1); hookshot::WorldReplaySpeed(kReplaySpeeds[static_cast<std::size_t>(_replaySpeedSel)]); }
				else if (w == "loop") { int v = 1; in >> v; _replayLoop = v != 0; hookshot::WorldReplayLoop(_replayLoop); }
				else if (w == "name") {  // test: replay name <text> (as typed + Enter) | replay name (= Esc, keeps the date name)
					std::string rest;
					std::getline(in >> std::ws, rest);
					_takeNamePending = false;
					if (!_takeNaming.load()) BeginTakeName();
					{
						std::scoped_lock l(_durTypeLock);
						_takeNameStr = rest;
					}
					EndTakeName(!rest.empty());
				}
				const auto st = hookshot::WorldReplayStatus();
				log::Info("replay: state {}, {:.2f} of {:.2f} s, paused {}, speed {}, {} tracks, {} drawn, {} folded | {}", st.state, st.time, st.duration, st.paused, st.speed, st.tracks, st.bound, st.folded,
					rec::TakeAudioInfo());
			} else if (c == "rec") {  // test: rec start|stop|fps <n>|audio 0|1|motion 0|1|mute 0|1|status
				std::istringstream ss(a);
				std::string        sub;
				double             val = 0;
				ss >> sub >> val;
				if (sub == "start") StartRecording(L"video");
				if (sub == "stop") StopRecording();
				if (sub == "fps") _recFps = std::clamp(static_cast<int>(val), 10, 120);
				if (sub == "audio") _recAudio = val >= 0.5;
				if (sub == "motion") _camPathRecord = val >= 0.5;
				if (sub == "mute") log::Info("record: speakers {} for this game: {}", val >= 0.5 ? "muted" : "unmuted", rec::MuteOwnSession(val >= 0.5) ? "done" : "no sound session found");
				if (sub == "system") _recSystemAudio = val >= 0.5;
				if (sub == "audiotest")  // (on its own thread: it listens for 3 s each way)
					std::thread([] {
						log::Info("record: audiotest, this game only: {}", rec::LoopbackTest(false, 3000));
						log::Info("record: audiotest, everything on the speakers: {}", rec::LoopbackTest(true, 3000));
					}).detach();
				if (sub == "status") log::Info("record: sound sessions: {}", rec::OwnSessionInfo());
				if (_rec) {
					const auto st = _rec->GetStats();
					log::Info("record: status {}x{}, {} of {} frames, sound {} samples peak {:.5f}", st.w, st.h, st.frames, st.wanted, st.audioFrames, st.audioPeak);
				} else {
					log::Info("record: not recording (fps {}, sound {}, record camera moves {})", _recFps, _recAudio, _camPathRecord);
				}
			} else if (c == "campath") {  // test: campath seta|setb|add|zooma|zoomb|focusa|focusb|clear|timing|dur|seg|ease|mode|hideui|play|stop
				std::istringstream ss(a);
				std::string sub;
				double val = 0, val2 = 0;
				ss >> sub >> val >> val2;
				if (sub == "seta") SetCamPathPoint(0);
				if (sub == "setb") SetCamPathPoint(1);
				if (sub == "add" && static_cast<int>(_camPath.size()) < kMaxCamPathPoints) {
					const int idx = static_cast<int>(_camPath.size());
					_camPath.push_back({});
					SetCamPathPoint(idx);
				}
				if (sub == "zooma") SetZoomPathPoint(0);
				if (sub == "zoomb") SetZoomPathPoint(1);
				if (sub == "focusa") { if (val > 0.1) _afLockM = static_cast<float>(val); SetFocusPathPoint(0); }
				if (sub == "focusb") { if (val > 0.1) _afLockM = static_cast<float>(val); SetFocusPathPoint(1); }
				if (sub == "clear") { StopCameraPath(false); _camPath.assign(2, {}); _zoomPath.assign(2, {}); _focusPath.assign(2, {}); _camPathUseZoom = _camPathUseFocus = false; }
				if (sub == "timing") _camPathTiming = std::clamp(static_cast<int>(val), 0, 1);
				if (sub == "dur") _camPathSec = std::clamp(static_cast<float>(val), 0.1F, 300.0F);
				if (sub == "seg" && static_cast<int>(val) >= 0 && static_cast<int>(val) < kMaxCamPathPoints - 1)
					_camPathSegSec[static_cast<std::size_t>(val)] = std::clamp(static_cast<float>(val2), 0.1F, 300.0F);
				if (sub == "zseg" && static_cast<int>(val) >= 0 && static_cast<int>(val) < kMaxCamPathPoints - 1)
					_zoomPathSegSec[static_cast<std::size_t>(val)] = std::clamp(static_cast<float>(val2), 0.1F, 300.0F);
				if (sub == "fseg" && static_cast<int>(val) >= 0 && static_cast<int>(val) < kMaxCamPathPoints - 1)
					_focusPathSegSec[static_cast<std::size_t>(val)] = std::clamp(static_cast<float>(val2), 0.1F, 300.0F);
				if (sub == "track") SelectFocusTrack(static_cast<int>(val));
				if (sub == "tracklog") log::Info("focustrack: mode {} dist {:.2f} m", _focusTrackMode, _focusTrackDistM);
				if (sub == "delay") _camPathDelay = std::clamp(static_cast<float>(val), 0.0F, 30.0F);
				if (sub == "ease") _camPathEase = std::clamp(static_cast<int>(val), 0, 4);
				if (sub == "mode") _camPathMode = std::clamp(static_cast<int>(val), 0, 2);
				if (sub == "hideui") _camPathHideUi = val >= 0.5;
				if (sub == "play") StartCameraPath();
				if (sub == "stop") StopCameraPath(false);
			} else if (c == "double") {  // double on|off [blend 0..3] [second 0..9] (test: Double Exposure)
				std::istringstream ds(a);
				std::string onOff;
				int blend = -1, second = -1;
				ds >> onOff >> blend >> second;
				if ((onOff == "on") != _doubleExposure) ToggleDoubleExposure();
				if (blend >= 0) _doubleBlend = std::clamp(blend, 0, 3);
				if (second >= 0) _doubleBalance = std::clamp(second, 0, 9);
				log::Info("double exposure {} blend {} second {}%", _doubleExposure, _doubleBlend, (_doubleBalance + 1) * 10);
			} else if (c == "backdrop") {  // backdrop <colour> | backdrop place (test: the wall behind the subject)
				if (a == "place") PlaceBackdropBehindSubject();
				else _backdrop = static_cast<int>(x);
			}
			else if (c == "light" && x >= 0 && x <= 1) {
				_lightPos[static_cast<int>(x)] = static_cast<int>(y);
				if (as) _lightPower[static_cast<int>(x)] = static_cast<int>(z);
			} else if (c == "log") {
				PmCameraPose p{};
				const bool   ok = _adapter.GetCamera(p);
				log::Info("cmd: camera {} at ({:.0f}, {:.0f}, {:.0f}) pitch {:.1f} yaw {:.1f} roll {:.1f} hfov {:.1f}; frozen {} floating {} focal {} f/{} AF {} trace {:.0f}",
					ok, p.position[0], p.position[1], p.position[2], p.pitch, p.yaw, p.roll, p.hfovDeg, _adapter.IsFrozen(), _adapter.IsFreeCamera(), _cs.focalMm,
					cam::FNumber(_cs), _afMode, TraceAtFocus());
				log::Info("cmd: blur {}", g_dofWhy);
				{
					float raw = -1;
					const bool have = _renderer && _renderer->DepthProbe(raw);
					log::Info("cmd: depth probe {} raw {:.6f} -> {:.2f} m (zoom x{:.2f})", have ? "ok" : "none", raw, have ? DepthToMetres(raw) : 0.0, _lastZoom);
				}
			} else if (c == "shoot" || c == "uishot" || c == "wait") {
				if (c == "uishot") { _shotWithOverlay = true; Shoot(); }
				else if (c == "shoot") { _shotWithOverlay = false; Shoot(); }  // the rest runs after the photo
				else _nextCommandPoll = _now + std::clamp(x, 0.0, 60.0);
				if (li + 1 < lines.size() && !std::filesystem::exists(path, ec)) {
					std::ofstream out(path);
					for (std::size_t k = li + 1; k < lines.size(); ++k) out << lines[k] << '\n';
				}
				MarkDirty();
				return;
			} else log::Info("cmd: unknown command {}", c);
			MarkDirty();
		}
	}

	void Photomode::RequestPoses()
	{
		if (!_adapter.CanPose()) return;
		if (_poseIndex >= 0) {  // a new list: give the old target its own animation back first
			_poseIndex = -1;
			_adapter.SetPose(-1, 0);
		}
		_adapter.RequestPoses(_poseTarget);
		_posesPending = true;
		_poseNames.clear();
	}

	void Photomode::ApplyPose()
	{
		_adapter.SetPose(_poseIndex, static_cast<float>(_posePos) / 100.0F);
		MarkDirty();
	}

	// ---- custom poses ----------------------------------------------------------------------------------------

	void Photomode::SetBoneEdit(bool on)
	{
		if (!_adapter.CanEditBones()) return;
		if (on == _boneEdit && !on) return;
		_boneEdit = on;
		_adapter.EditBones(on);
		_bonesPending = on;
		if (on) SendBoneOffsets();
		MarkDirty();
	}

	void Photomode::SendBoneOffsets()
	{
		_adapter.SetBoneOffset(nullptr, 0, 0, 0);
		for (const auto& [bone, o] : _boneOffsets)
			if (o[0] != 0 || o[1] != 0 || o[2] != 0) _adapter.SetBoneOffset(bone.c_str(), o[0], o[1], o[2]);
	}

	void Photomode::SetBoneOffset(const std::string& bone, int axis, float deg)
	{
		auto& o = _boneOffsets[bone];
		if (axis >= 0 && axis < 3) o[static_cast<std::size_t>(axis)] = deg;
		if (!_boneEdit) SetBoneEdit(true);  // editing starts with the first change
		else _adapter.SetBoneOffset(bone.c_str(), o[0], o[1], o[2]);
		MarkDirty();
	}

	const std::string* Photomode::SelectedBone() const
	{
		if (_boneSel < 0 || _boneSel >= static_cast<int>(_boneKeys.size())) return nullptr;
		const int i = _boneKeys[static_cast<std::size_t>(_boneSel)];
		return i >= 0 && i < static_cast<int>(_boneNames.size()) ? &_boneNames[static_cast<std::size_t>(i)] : nullptr;
	}

	std::filesystem::path Photomode::PoseDir() const
	{
		std::string c = _poseTargetName.empty() ? std::string("player") : _poseTargetName;
		while (!c.empty() && (std::isdigit(static_cast<unsigned char>(c.back())) || c.back() == '_')) c.pop_back();  // instance number
		return _dllDir / L"poses" / std::filesystem::path(c.empty() ? std::string("character") : c);
	}

	std::vector<std::filesystem::path> Photomode::SavedPoses() const
	{
		std::vector<std::filesystem::path> v;
		std::error_code                    ec;
		for (const auto& e : std::filesystem::directory_iterator(PoseDir(), ec))
			if (e.path().extension() == L".pose") v.push_back(e.path());
		std::sort(v.begin(), v.end());
		return v;
	}

	// A pose file: the base animation and its moment, then one line per rotated bone.
	//   base Npc_Idle_Danger 50
	//   bone head 10 -25 0
	std::string Photomode::SavePose(std::string name)
	{
		std::error_code ec;
		std::filesystem::create_directories(PoseDir(), ec);
		if (name.empty())
			for (int i = 1; i < 1000 && name.empty(); ++i) {
				const auto n = std::format("pose_{:03}", i);
				if (!std::filesystem::exists(PoseDir() / (n + ".pose"), ec)) name = n;
			}
		std::ofstream out(PoseDir() / (name + ".pose"));
		const bool    hasBase = _poseIndex >= 0 && _poseIndex < static_cast<int>(_poseNames.size());
		out << "base " << (hasBase ? _poseNames[static_cast<std::size_t>(_poseIndex)] : std::string("-")) << ' ' << _posePos << '\n';
		for (const auto& [bone, o] : _boneOffsets)
			if (o[0] != 0 || o[1] != 0 || o[2] != 0) out << "bone " << bone << ' ' << o[0] << ' ' << o[1] << ' ' << o[2] << '\n';
		for (const auto& [m, wgt] : _morphs) out << "morph " << m << ' ' << wgt << '\n';
		log::Info("pose saved: {}", (PoseDir() / (name + ".pose")).string());
		Notify("Saved pose " + name);
		return name;
	}

	bool Photomode::LoadPose(const std::filesystem::path& file)
	{
		std::ifstream in(file);
		if (!in) return false;
		_boneOffsets.clear();
		_morphs.clear();
		_adapter.SetMorph(nullptr, 0);
		std::string base = "-";
		int         pct = 0;
		for (std::string line; std::getline(in, line);) {
			std::istringstream is(line);
			std::string        k, n;
			is >> k >> n;
			if (k == "base") {
				base = n;
				is >> pct;
			} else if (k == "bone") {
				std::array<float, 3> o{};
				is >> o[0] >> o[1] >> o[2];
				_boneOffsets[n] = o;
			} else if (k == "morph") {
				float wgt = 0;
				is >> wgt;
				SetMorph(n, wgt);
			}
		}
		_poseIndex = -1;
		for (std::size_t i = 0; i < _poseNames.size(); ++i)
			if (_poseNames[i] == base) _poseIndex = static_cast<int>(i);
		_posePos = pct;
		if (base != "-" && _poseIndex < 0) Notify("Base animation " + base + " isn't loaded right now: using the current pose", true);
		ApplyPose();  // the adapter re-bases editing on it
		SetBoneEdit(true);
		log::Info("pose loaded: {} (base {} at {}%, {} bones)", file.string(), base, pct, _boneOffsets.size());
		Notify("Loaded pose " + file.stem().string());
		return true;
	}

	// ---- Pose Mode: on-screen posing ---------------------------------------------------------------------------

	void Photomode::SetPoseMode(bool on)
	{
		on = on && _cameraOn && _adapter.CanPoseOnScreen();
		if (on == _poseMode) return;
		_poseMode = on;
		_dragging = false;
		_hoverJoint = -1;
		if (on) {
			_panelOpen = false;
			_focusPicking = false;
			_openCell = -1;
			if (!_boneEdit) SetBoneEdit(true);
			std::scoped_lock l(_mouseLock);
			_mouseX = _clientW * 0.5F;
			_mouseY = _clientH * 0.5F;
		}
		UpdateInputBlock();
		Notify(on ? "Pose Mode: click a joint, drag to rotate" : "Pose Mode off");
		MarkDirty();
	}

	// Turn one key joint about a camera axis (world space), then read back its new offset for saving.
	void Photomode::TurnJoint(int key, int axis, float deg)
	{
		if (key < 0 || key >= static_cast<int>(_boneKeys.size()) || deg == 0) return;
		PmCameraPose p{};
		if (!_adapter.GetCamera(p)) return;
		const auto pose = ToPose(p);
		const auto a = axis == 0 ? cam::Forward(pose) : axis == 1 ? cam::Up(pose) : cam::Right(pose);
		const auto& bone = _boneNames[static_cast<std::size_t>(_boneKeys[static_cast<std::size_t>(key)])];
		_adapter.RotateBoneWorld(bone, static_cast<float>(a.x), static_cast<float>(a.y), static_cast<float>(a.z), deg);
		MarkDirty();
	}

	void Photomode::UpdatePoseMode(float w, float h)
	{
		if (!_poseMode) return;
		if (!_cameraOn || !_boneEdit) {
			SetPoseMode(false);
			return;
		}
		if (_boneKeys.empty()) return;  // the bone list hasn't arrived yet
		if (!_bonesTracked || _jointParentKey.size() != _boneKeys.size()) {
			std::vector<int> idx(_boneKeys.begin(), _boneKeys.end());
			_adapter.TrackBones(idx);
			_jointParentKey.assign(_boneKeys.size(), -1);
			_jointDetailOf.resize(_boneKeys.size(), -1);
			for (std::size_t k = 0; k < _boneKeys.size(); ++k) {
				bool parentFound = false;
				for (int b = _adapter.GetBoneParent(_boneKeys[k]), guard = 0; b >= 0 && guard < 512; b = _adapter.GetBoneParent(b), ++guard) {
					const auto it = std::find(_boneKeys.begin(), _boneKeys.end(), b);
					if (it == _boneKeys.end()) continue;
					const int pk = static_cast<int>(it - _boneKeys.begin());
					if (!parentFound) {  // nearest ancestor that is also a key joint (the line drawn to it)
						_jointParentKey[k] = pk;
						parentFound = true;
					}
					if (_jointDetailOf[k] == -2 && _jointDetailOf[static_cast<std::size_t>(pk)] == -1) {  // a detail's owner: first main ancestor
						_jointDetailOf[k] = pk;
						break;
					}
					if (_jointDetailOf[k] != -2) break;
				}
				if (_jointDetailOf[k] == -2) _jointDetailOf[k] = -1;  // no main ancestor: show it always
			}
			_bonesTracked = true;
		}
		// project the joints with the camera the frame was rendered with
		PmCameraPose cp{};
		_jointScreen.assign(_boneKeys.size(), { 0, 0, 0 });
		if (GetViewCamera(cp)) {
			const auto   pose = ToPose(cp);
			const double tx = std::tan(cp.hfovDeg * 3.14159265358979 / 360.0), ty = tx * h / w;
			for (std::size_t k = 0; k < _boneKeys.size(); ++k) {
				float wp[3];
				if (!_adapter.GetBoneWorld(_boneKeys[k], wp)) continue;
				const cam::Vec3 v{ wp[0] - cp.position[0], wp[1] - cp.position[1], wp[2] - cp.position[2] };
				const auto f = cam::Forward(pose);
				if (v.x * f.x + v.y * f.y + v.z * f.z <= 1.0) continue;  // behind the camera
				const auto s = cam::Project(pose, { wp[0], wp[1], wp[2] });
				_jointScreen[k] = { _view.x + static_cast<float>(w * 0.5 * (1 + s[0] / tx)), _view.y + static_cast<float>(h * 0.5 * (1 - s[1] / ty)), 1 };
			}
		}
		float mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _mouseX;
			my = _mouseY;
		}
		UpdateGizmo(w, h);
		// hover: the nearest visible joint under the pointer
		if (!_dragging) {
			_hoverJoint = -1;
			float best = 18 * Gui();
			for (std::size_t k = 0; k < _jointScreen.size(); ++k) {
				const auto& j = _jointScreen[k];
				if (!j[2] || !JointVisible(static_cast<int>(k))) continue;
				const float d = std::hypot(j[0] - mx, j[1] - my);
				if (d < best) {
					best = d;
					_hoverJoint = static_cast<int>(k);
				}
			}
		}
		// drag: rotate the selected joint. Plain = about the view axis, following the pointer around the joint (Blender R);
		// Ctrl = trackball about the camera's up and right axes (Blender R R).
		if (_dragging) {
			if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
				_dragging = false;
				_gizmoAxis = -1;
			} else if (mx != _dragX || my != _dragY) {
				const auto& j = _jointScreen[static_cast<std::size_t>(std::clamp(_boneSel, 0, static_cast<int>(_jointScreen.size()) - 1))];
				if (_gizmoAxis >= 0 && _gizmoAxis < 3 && _gizmo.ok) {
					// a colour ring: the grabbed point slides along the ring; turn by the matching angle about that axis
					PmCameraPose cp{};
					if (GetViewCamera(cp)) {
						const auto& a = _gizmo.axis[_gizmoAxis];
						float       x0 = 0, y0 = 0, x1 = 0, y1 = 0;
						ProjectTo(cp, RingPoint(_gizmo.c, a, _gizmo.r, _gizmoTheta), w, h, x0, y0);
						ProjectTo(cp, RingPoint(_gizmo.c, a, _gizmo.r, _gizmoTheta + 0.01), w, h, x1, y1);
						const double tX = (x1 - x0) / 0.01, tY = (y1 - y0) / 0.01, t2 = tX * tX + tY * tY;  // pixels per radian
						if (t2 > 1.0) {
							const double dth = std::clamp(((mx - _dragX) * tX + (my - _dragY) * tY) / t2, -0.5, 0.5);
							const auto&  bone = _boneNames[static_cast<std::size_t>(_boneKeys[static_cast<std::size_t>(_boneSel)])];
							_adapter.RotateBoneWorld(bone, static_cast<float>(a[0]), static_cast<float>(a[1]), static_cast<float>(a[2]), static_cast<float>(dth * 57.2957795));
							_gizmoTheta += dth;
						}
					}
				} else if (GetAsyncKeyState(VK_CONTROL) & 0x8000) {
					TurnJoint(_boneSel, 1, (mx - _dragX) * 0.5F * kPoseTrackUpSign);
					TurnJoint(_boneSel, 2, (my - _dragY) * 0.5F * kPoseTrackRightSign);
				} else if (j[2]) {
					const float a0 = std::atan2(_dragY - j[1], _dragX - j[0]), a1 = std::atan2(my - j[1], mx - j[0]);
					float       d = (a1 - a0) * 57.2957795F;
					if (d > 180) d -= 360;
					if (d < -180) d += 360;
					TurnJoint(_boneSel, 0, d * kPoseSweepSign);
				}
				_dragX = mx;
				_dragY = my;
			}
		}
		// the adapter's resulting offsets (every joint: several can turn in one frame), so a saved pose has them
		for (int k : _boneKeys) {
			const auto& b = _boneNames[static_cast<std::size_t>(k)];
			float       o[3];
			if (_adapter.GetBoneOffset(b, o)) _boneOffsets[b] = { o[0], o[1], o[2] };
		}
	}

	bool Photomode::JointVisible(int k) const
	{
		if (k < 0 || k >= static_cast<int>(_jointDetailOf.size())) return true;
		const int owner = _jointDetailOf[static_cast<std::size_t>(k)];
		if (owner < 0) return true;
		return _boneSel == owner || (_boneSel >= 0 && _boneSel < static_cast<int>(_jointDetailOf.size()) && _jointDetailOf[static_cast<std::size_t>(_boneSel)] == owner);
	}

	// The selected joint's rotation gizmo: X red, Y green, Z blue rings in the bone's own axes, plus a white view ring.
	void Photomode::UpdateGizmo(float w, float h)
	{
		_gizmo.ok = false;
		for (auto& r : _gizmoRings) r.clear();
		if (_boneSel < 0 || _boneSel >= static_cast<int>(_boneKeys.size()) || _boneSel >= static_cast<int>(_jointScreen.size())) return;
		const auto& js = _jointScreen[static_cast<std::size_t>(_boneSel)];
		PmCameraPose cp{};
		float        pos[3], ax[9];
		const int    bone = _boneKeys[static_cast<std::size_t>(_boneSel)];
		if (!js[2] || !GetViewCamera(cp) || !_adapter.GetBoneWorld(bone, pos) || !_adapter.GetBoneWorldAxes(bone, ax)) return;
		const auto  f = cam::Forward(ToPose(cp));
		const double depth = (pos[0] - cp.position[0]) * f.x + (pos[1] - cp.position[1]) * f.y + (pos[2] - cp.position[2]) * f.z;
		const bool  detail = _boneSel < static_cast<int>(_jointDetailOf.size()) && _jointDetailOf[static_cast<std::size_t>(_boneSel)] >= 0;
		const double radiusPx = (detail ? 34.0 : 60.0) * Gui();
		_gizmo.c = { pos[0], pos[1], pos[2] };
		for (int i = 0; i < 3; ++i) _gizmo.axis[i] = { ax[i * 3], ax[i * 3 + 1], ax[i * 3 + 2] };
		_gizmo.r = radiusPx * depth * 2.0 * std::tan(cp.hfovDeg * 3.14159265358979 / 360.0) / w;  // that many pixels on screen
		_gizmo.ok = depth > 1.0;
		if (!_gizmo.ok) return;
		constexpr int kSeg = 64;
		for (int i = 0; i < 3; ++i)
			for (int s = 0; s <= kSeg; ++s) {
				float sx, sy;
				if (ProjectTo(cp, RingPoint(_gizmo.c, _gizmo.axis[i], _gizmo.r, s * 6.28318530718 / kSeg), w, h, sx, sy))
					_gizmoRings[static_cast<std::size_t>(i)].push_back({ _view.x + sx, _view.y + sy });
			}
		for (int s = 0; s <= kSeg; ++s) {  // the view ring: a screen circle a little larger
			const double th = s * 6.28318530718 / kSeg;
			_gizmoRings[3].push_back({ js[0] + static_cast<float>(std::cos(th) * radiusPx * 1.25), js[1] + static_cast<float>(std::sin(th) * radiusPx * 1.25) });
		}
		// grab handles: on each colour ring the point that sticks out furthest on screen (kept apart from each other),
		// on the view ring the top
		_gizmoHandle = { -1, -1, -1, 3 * kSeg / 4 };
		const float apart = 24 * Gui();
		for (int i = 0; i < 3; ++i) {
			const auto& r = _gizmoRings[static_cast<std::size_t>(i)];
			float       best = -1;
			for (std::size_t s = 0; s + 1 < r.size(); ++s) {
				bool clash = false;
				for (int j = 0; j < 4; ++j) {
					const int hs = _gizmoHandle[static_cast<std::size_t>(j)];
					if (j == i || hs < 0 || hs >= static_cast<int>(_gizmoRings[static_cast<std::size_t>(j)].size())) continue;
					const auto& o = _gizmoRings[static_cast<std::size_t>(j)][static_cast<std::size_t>(hs)];
					clash |= std::hypot(r[s][0] - o[0], r[s][1] - o[1]) < apart;
				}
				const float d = std::hypot(r[s][0] - js[0], r[s][1] - js[1]) - (clash ? 10000.0F : 0.0F);
				if (d > best) {
					best = d;
					_gizmoHandle[static_cast<std::size_t>(i)] = static_cast<int>(s);
				}
			}
		}
	}

	// Mouse down on a ring of the selected joint: grab it (the nearest within a few pixels).
	bool Photomode::GizmoHit(float mx, float my)
	{
		if (!_gizmo.ok) return false;
		// the handles first: big round targets
		for (int i = 0; i < 4; ++i) {
			const auto& r = _gizmoRings[static_cast<std::size_t>(i)];
			const int   hs = _gizmoHandle[static_cast<std::size_t>(i)];
			if (hs < 0 || hs >= static_cast<int>(r.size())) continue;
			if (std::hypot(r[static_cast<std::size_t>(hs)][0] - mx, r[static_cast<std::size_t>(hs)][1] - my) <= 12 * Gui()) {
				_gizmoAxis = i;
				_gizmoTheta = hs * 6.28318530718 / 64.0;
				return true;
			}
		}
		float best = 7 * Gui();
		int   hitAxis = -1;
		std::size_t hitSeg = 0;
		for (int i = 0; i < 4; ++i) {
			const auto& r = _gizmoRings[static_cast<std::size_t>(i)];
			for (std::size_t s = 0; s + 1 < r.size(); ++s) {
				const float ax = r[s][0], ay = r[s][1], bx = r[s + 1][0], by = r[s + 1][1];
				const float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
				const float t = l2 > 0 ? std::clamp(((mx - ax) * dx + (my - ay) * dy) / l2, 0.0F, 1.0F) : 0.0F;
				const float d = std::hypot(ax + t * dx - mx, ay + t * dy - my);
				if (d < best) {
					best = d;
					hitAxis = i;
					hitSeg = s;
				}
			}
		}
		if (hitAxis < 0) return false;
		_gizmoAxis = hitAxis;
		_gizmoTheta = hitSeg * 6.28318530718 / 64.0;  // colour rings: the segment's angle (no points are skipped in front of the camera)
		return true;
	}

	// FACS-based presets (the action-unit names used by modern face rigs, as on SH2's the user). A shape the character
	// doesn't have is skipped. "_?" means both the _L and _R shape.
	const std::vector<Photomode::FaceExpression>& Photomode::FaceExpressions()
	{
		static const std::vector<FaceExpression> k = {
			{ "Neutral", {} },
			{ "Smile", { { "lipCornerPuller_?", 0.8F }, { "cheekRaiser_?", 0.5F } } },
			{ "Grin", { { "lipCornerPuller_?", 1.0F }, { "cheekRaiser_?", 0.8F }, { "upperLipRaiser_?", 0.4F }, { "lipStretcher_?", 0.3F }, { "jawOpen", 0.15F } } },
			{ "Angry", { { "browLowerer_?", 1.0F }, { "noseWrinkler_?", 0.5F }, { "lipTightener", 0.6F }, { "lidTightener_?", 0.5F }, { "upperLipRaiser_?", 0.3F } } },
			{ "Snarl", { { "browLowerer_?", 0.8F }, { "noseWrinkler_?", 1.0F }, { "upperLipRaiser_?", 0.9F }, { "lipCornerDepressor_?", 0.3F }, { "jawOpen", 0.2F } } },
			{ "Fear", { { "innerBrowRaiser_?", 1.0F }, { "outerBrowRaiser_?", 0.6F }, { "eyeOpen_?", 0.8F }, { "lipStretcher_?", 0.7F }, { "jawOpen", 0.25F } } },
			{ "Scream", { { "innerBrowRaiser_?", 0.8F }, { "browLowerer_?", 0.4F }, { "eyeOpen_?", 0.6F }, { "lipStretcher_?", 1.0F }, { "upperLipRaiser_?", 0.5F }, { "jawOpen", 0.9F } } },
			{ "Surprise", { { "innerBrowRaiser_?", 1.0F }, { "outerBrowRaiser_?", 1.0F }, { "eyeOpen_?", 1.0F }, { "jawOpen", 0.5F } } },
			{ "Pain", { { "browLowerer_?", 0.9F }, { "eyeClosed50_?", 1.0F }, { "cheekRaiser_?", 0.6F }, { "upperLipRaiser_?", 0.6F }, { "lipStretcher_?", 0.6F }, { "jawClencher", 0.6F } } },
			{ "Sad", { { "innerBrowRaiser_?", 0.9F }, { "lipCornerDepressor_?", 0.8F }, { "eyeClosed50_?", 0.4F }, { "lowerLipDepressor_?", 0.2F } } },
			{ "Disgust", { { "noseWrinkler_?", 0.8F }, { "upperLipRaiser_?", 0.8F }, { "browLowerer_?", 0.4F }, { "lipCornerDepressor_?", 0.3F } } },
			{ "Determined", { { "browLowerer_?", 0.5F }, { "lidTightener_?", 0.5F }, { "lipPressor", 0.7F }, { "jawClencher", 0.5F } } },
			{ "Eyes Closed", { { "eyeClosed_?", 1.0F } } },
			{ "Wink", { { "eyeClosed_L", 1.0F }, { "cheekRaiser_L", 0.6F }, { "lipCornerPuller_L", 0.5F } } },
		};
		return k;
	}

	void Photomode::ApplyExpression(int i)
	{
		const auto& all = FaceExpressions();
		_expression = std::clamp(i, 0, static_cast<int>(all.size()) - 1);
		_morphs.clear();
		_adapter.SetMorph(nullptr, 0);
		int set = 0, missing = 0;
		for (const auto& [shape, wgt] : all[static_cast<std::size_t>(_expression)].shapes) {
			std::string s = shape;
			std::vector<std::string> names;
			if (s.size() > 2 && s.substr(s.size() - 2) == "_?") {
				names = { s.substr(0, s.size() - 1) + "L", s.substr(0, s.size() - 1) + "R" };
			} else names = { s };
			for (const auto& n : names) {
				if (std::find(_morphNames.begin(), _morphNames.end(), n) == _morphNames.end()) {
					++missing;
					continue;
				}
				SetMorph(n, wgt);
				++set;
			}
		}
		log::Info("expression {}: {} shapes set, {} not on this character", all[static_cast<std::size_t>(_expression)].name, set, missing);
		if (_expression > 0 && set == 0) Notify("This character's face has none of the expression shapes", true);
		MarkDirty();
	}

	void Photomode::SetMorph(const std::string& name, float w)
	{
		if (w == 0) _morphs.erase(name);
		else _morphs[name] = w;
		_adapter.SetMorph(name.c_str(), w);
		MarkDirty();
	}

	void Photomode::RunAutoTest()
	{
		if (!_overlayReady || _seq.Active() || _now < _autoNext) return;
		if (!_autotest) {
			// re-run whenever pm_autotest.txt appears again (it is deleted when a run finishes)
			if (_autoReadyAt == 0.0 || _now < _autoPoll) return;
			_autoPoll = _now + 2.0;
			if (!std::filesystem::exists(_dllDir / L"pm_autotest.txt")) return;
			_autotest = true;
			_autoStage = AutotestWantsAdapter(_dllDir / L"pm_autotest.txt") ? 100 : 0;
			_autoNext = _now + 5.0;
			log::Info("autotest: trigger file is back, running again in 5 s");
			return;
		}
		if (_autoReadyAt == 0.0) {
			_autoReadyAt = _now;
			_autoNext = _now + 60.0;  // let the game reach its menu / first scene
			log::Info("autotest: starting in 60 s");
			return;
		}
		const auto shoot = [this](const char* what) {
			log::Info("autotest: {} (frame {:.2f} ms)", what, _frameDt * 1000.0);
			StartCapture();
		};
		const auto st = depth::GetStatus();
		switch (_autoStage++) {
		case 0:
			log::Info("autotest: frame time {:.2f} ms, back buffer {}x{}, renderer {}", _frameDt * 1000.0, _bbWidth, _bbHeight, _renderer->Api());
			log::Info("autotest: depth found {} {}x{} format {} reversed {} binds {}", st.found, st.width, st.height, static_cast<int>(st.format), st.reversed, st.binds);
			depth::LogCandidates();
			shoot("1 plain game frame (camera off)");
			break;
		case 1:
			SetCameraOn(true);
			_cs = cam::State{};
			_cs.aspect = 0;
			_cs.grid = 0;
			_cs.dof = false;
			_afMode = false;
			_autoNext = _now + 3.0;  // let the frame time settle with the camera's film pass on
			return;
		case 2:
			shoot("2 camera on, neutral f/2.8 1/1000 ISO 100, no DOF");
			break;
		case 3:
			_depthView = 1;
			shoot("3 depth view");
			break;
		case 4:
			_depthView = 2;
			_cs.dof = true;
			_cs.aperture = 0;
			_afMode = true;
			_cs.focusU = _cs.focusV = 0.5F;
			shoot("4 focus map, AF at centre, f/1.4");
			break;
		case 5:
			_depthView = 0;
			_autoNext = _now + 3.0;
			return;
		case 6:
			shoot("5 depth of field: 50 mm f/1.4, AF at centre (live-DOF frame time measured)");
			break;
		case 7:
			_afMode = false;
			_cs.focus = 5;  // 2 m
			shoot("6 depth of field: 50 mm f/1.4, manual focus 2 m");
			break;
		case 8:
			_cs.focus = 6;
			_cs.focalMm = 135;
			_cs.aperture = 3;  // f/2
			_afMode = true;
			shoot("7 depth of field: 135 mm f/2, AF at centre");
			break;
		case 9:
			_cs.focalMm = 50;
			_cs.aperture = 0;
			SetPanelOpen(true);
			log::Info("autotest: 8 settings panel open for 6 s (screenshot window)");
			_autoNext = _now + 6.0;
			return;
		case 10:
			SetPanelOpen(false);
			_cs = cam::State{};
			_cs.aspect = 0;
			_cs.grid = 0;
			_cs.dof = true;
			_cs.aperture = 6;  // f/2.8
			_afMode = true;
			_cs.focusU = _cs.focusV = 0.5F;
			_backdrop = 3;     // grey sweep, 1 m behind the subject
			_backdropStyle = 1;
			_backdropOffset = 2;
			shoot("9 studio: grey sweep backdrop 1 m behind the AF subject, f/2.8");
			break;
		case 11:
			_lightPos[0] = 1;   // warm key left
			_lightTemp[0] = 1;
			_lightPower[0] = 3;
			_lightPos[1] = 6;   // blue rim right
			_lightTemp[1] = 6;
			_lightPower[1] = 3;
			shoot("10 studio: + warm key light left, blue rim light right");
			break;
		case 12:
			_backdrop = 0;
			_lightPos[0] = _lightPos[1] = 0;
			_cs.dof = false;
			_autoStage = 19;
			_autoNext = _now + 1.0;
			return;
		// ---- adapter test (time, HUD, lens FOV, floating camera, stepped exposures) ----
		case 100:
			log::Info("autotest: A adapter {} loaded {}", _adapter.Name(), _adapter.Loaded());
			if (!_adapter.Loaded()) {
				log::Info("autotest: A no adapter loaded, nothing to test");
				_autoStage = 19;
				return;
			}
			shoot("A1 plain game frame (camera off, HUD as the game has it)");
			break;
		case 101:
			SetCameraOn(true);
			_cs = cam::State{};
			_cs.aspect = 0;
			_cs.grid = 0;
			_cs.dof = false;
			_afMode = false;
			_autoNext = _now + 3.0;
			return;
		case 102: {
			PmCameraPose p{};
			const bool   ok = _adapter.GetCamera(p);
			log::Info("autotest: A HUD visible {} | camera ok {} pos ({:.0f}, {:.0f}, {:.0f}) pitch {:.1f} yaw {:.1f} hfov {:.1f}", _adapter.IsHudVisible(), ok,
				p.position[0], p.position[1], p.position[2], p.pitch, p.yaw, p.hfovDeg);
			shoot("A2 camera on (HUD hidden by the adapter), 50 mm lens");
			break;
		}
		case 103:
			_cs.focalMm = 135;
			_autoNext = _now + 2.0;
			return;
		case 104: {
			PmCameraPose p{};
			_adapter.GetCamera(p);
			log::Info("autotest: A 135 mm lens: game hfov now {:.1f} (want {:.1f})", p.hfovDeg, HorizontalFovDeg(36.0, 135.0));
			shoot("A3 135 mm lens drives the game FOV");
			break;
		}
		case 105:
			_cs.focalMm = 24;
			_autoNext = _now + 2.0;
			return;
		case 106: {
			PmCameraPose p{};
			_adapter.GetCamera(p);
			log::Info("autotest: A 24 mm lens: game hfov now {:.1f} (want {:.1f})", p.hfovDeg, HorizontalFovDeg(36.0, 24.0));
			shoot("A4 24 mm lens");
			break;
		}
		case 107:
			_cs.focalMm = 50;
			FreezeTime(true);
			_autoNext = _now + 2.0;
			return;
		case 108:
			log::Info("autotest: A frozen {}", _adapter.IsFrozen());
			shoot("A5 time frozen");
			break;
		case 109:
			shoot("A6 time frozen, 3 s later (should match A5)");
			break;
		case 110:
			StepTime(0.5F);
			log::Info("autotest: A stepping 0.5 s, stepping now {}", _adapter.IsStepping());
			_autoNext = _now + 1.0;
			return;
		case 111:
			log::Info("autotest: A step done {} (still frozen {})", !_adapter.IsStepping(), _adapter.IsFrozen());
			shoot("A7 after one 0.5 s step (should differ from A6 where anything moves)");
			break;
		case 112:
			_adapter.SetFreeCamera(true);
			_autoNext = _now + 2.0;
			return;
		case 113: {
			PmCameraPose p{};
			_adapter.GetCamera(p);
			log::Info("autotest: A floating camera {} at ({:.0f}, {:.0f}, {:.0f}) yaw {:.1f}", _adapter.IsFreeCamera(), p.position[0], p.position[1], p.position[2], p.yaw);
			// turn 20 degrees right and back off 0.3 m (the menu set is a small room)
			const float y = p.yaw * 3.14159265F / 180.0F;
			p.position[0] -= std::cos(y) * 30.0F;
			p.position[1] -= std::sin(y) * 30.0F;
			p.yaw += 20.0F;
			p.roll = 10.0F;  // the horizon should tilt (roll reaches the view)
			_adapter.SetCamera(p);
			_autoNext = _now + 2.0;
			return;
		}
		case 114: {
			PmCameraPose p{};
			_adapter.GetCamera(p);
			log::Info("autotest: A floating camera moved to ({:.0f}, {:.0f}, {:.0f})", p.position[0], p.position[1], p.position[2]);
			shoot("A8 floating camera turned 20 deg right, 0.3 m back, rolled 10 deg");
			break;
		}
		case 115:
			_cs.dof = true;
			_cs.aperture = 3;  // f/2
			_cs.focalMm = 85;
			_afMode = true;
			_cs.focusU = _cs.focusV = 0.5F;
			_autoNext = _now + 2.0;
			return;
		case 116:
			if (_adapter.Has(PM_CAP_TRACE)) {
				const float d = TraceAtFocus();
				log::Info("autotest: A autofocus trace at the centre: {:.1f} units ({:.2f} m)", d, d / 100.0F);
			}
			shoot("A9 aperture-sampled depth of field (real camera jitter): 85 mm f/2, AF at centre");
			break;
		case 117:
			_cs.dof = false;
			_cs.focalMm = 50;
			_exposureLinked = false;
			_cs.shutter = 33;  // 1/4 s
			shoot("A10 1/4 s stepped exposure while frozen (Exposure Link off)");
			break;
		case 118:
			_cs.shutter = cam::kShutterBase;
			_exposureLinked = true;
			_adapter.SetFreeCamera(false);
			FreezeTime(false);
			SetCameraOn(false);
			_autoNext = _now + 2.0;
			return;
		case 119:
			log::Info("autotest: A afterwards: frozen {} floating {} HUD visible {}", _adapter.IsFrozen(), _adapter.IsFreeCamera(), _adapter.IsHudVisible());
			_autoStage = 19;
			return;
		case 19:
			SetPanelOpen(false);
			SetCameraOn(false);
			log::Info("autotest: frame time with camera off {:.2f} ms", _frameDt * 1000.0);
			depth::LogCandidates();
			log::Info("autotest: done");
			_autotest = false;
			{
				std::error_code ec;
				std::filesystem::remove(_dllDir / L"pm_autotest.txt", ec);
			}
			return;
		default:
			return;
		}
		_autoNext = _now + 3.0;
	}

	void Photomode::RunSelfTest()
	{
		if (!_selftest || !_overlayReady || _seq.Active()) return;
		++_selftestFrames;
		if (_selftestHotsample) {
			switch (_selftestStage) {
			case 0:
				if (_selftestFrames < 40) return;
				SetCameraOn(true);
				_cs = cam::State{};
				_cs.aspect = cam::kAspectBase;  // 3:2
				_cs.grid = 0;
				log::Info("selftest: hotsample 2x at 3:2 (window {}x{})", _bbWidth, _bbHeight);
				SetHotsample(1);
				break;
			case 1:
				if (_selftestFrames < 90) return;  // let the game follow the new window size
				log::Info("selftest: hotsample back buffer now {}x{}", _bbWidth, _bbHeight);
				StartCapture();
				break;
			case 2:
				SetHotsample(0);
				_cs.aspect = 4;  // 16:9
				break;
			case 3:
				if (_selftestFrames < 140) return;
				log::Info("selftest: hotsample 2x at 16:9");
				SetHotsample(1);
				break;
			case 4:
				if (_selftestFrames < 190) return;
				log::Info("selftest: hotsample back buffer now {}x{}", _bbWidth, _bbHeight);
				StartCapture();
				break;
			case 5:
				SetHotsample(0);
				log::Info("selftest: done");
				break;
			default:
				return;
			}
			++_selftestStage;
			return;
		}
		if (_selftestStudio) {
			if (_selftestStage == 0 && _selftestFrames >= 60) {
				SetCameraOn(true);
				_cs = cam::State{};
				_cs.aspect = 0;
				_cs.grid = 0;
				_cs.focalMm = 50;
				_cs.focus = 6;  // 3 m: the orange post
				_cs.focusU = 0.67F;
				_cs.focusV = 0.45F;
				_gameFov = -1;  // the test window renders through the 50 mm lens
				_cs.dof = false;
				log::Info("selftest: studio 1 plain");
				StartCapture();
				_selftestStage = 1;
			} else if (_selftestStage == 1 && _selftestFrames >= 80) {
				_backdrop = 3;  // grey
				_backdropStyle = 1;
				_backdropOffset = 2;  // +1 m
				log::Info("selftest: studio 2 grey sweep backdrop 1 m behind the subject");
				StartCapture();
				_selftestStage = 2;
			} else if (_selftestStage == 2 && _selftestFrames >= 100) {
				_lightPos[0] = 1;  // key left
				_lightTemp[0] = 0; // 2700K
				_lightPower[0] = 3;
				_lightPos[1] = 6;  // rim right
				_lightTemp[1] = 6; // blue gel
				_lightPower[1] = 3;
				_cs.dof = true;
				_cs.aperture = 6;  // f/2.8
				log::Info("selftest: studio 3 + warm key left, blue rim right, f/2.8");
				StartCapture();
				_selftestStage = 3;
			} else if (_selftestStage == 3) {
				log::Info("selftest: done");
				_selftestStage = 4;
			}
			return;
		}
		if (_selftestBlur) {
			if (_selftestStage == 0 && _selftestFrames >= 60) {
				SetCameraOn(true);
				_cs = cam::State{};
				_cs.aspect = 0;
				_cs.dof = false;
				_cs.grid = 0;
				_exposureLinked = false;  // same brightness at both shutter speeds: only the blur may differ
				_cs.shutter = cam::kShutterBase;
				log::Info("selftest: moving post at 1/1000 s");
				StartCapture();
				_selftestStage = 1;
			} else if (_selftestStage == 1 && _selftestFrames >= 90) {
				_cs.shutter = 33;  // 1/4 s
				log::Info("selftest: moving post at 1/4 s ({} live frames)", cam::SubframeCount(_cs, false, 1.0 / _frameDt, false));
				StartCapture();
				_selftestStage = 2;
			} else if (_selftestStage == 2) {
				log::Info("selftest: done");
				_selftestStage = 3;
			}
			return;
		}
		if (_selftestDof) {
			if (_selftestStage == 0 && _selftestFrames >= 60) {
				SetCameraOn(true);
				_cs = cam::State{};
				_cs.aspect = 0;  // native frame, to match the reference pixel for pixel
				_cs.focalMm = 50;
				_cs.sensor = 0;
				_cs.aperture = _selftestAperture;
				_cs.focus = _selftestFocus;
				_cs.bokeh = 3;
				_cs.grid = 0;
				_afMode = false;
				_liveDof = true;
				_selftestNeutral = true;
				_gameFov = -1;  // the test window really renders through the 50 mm lens
				const auto st = depth::GetStatus();
				log::Info("selftest: depth {} {}x{} reversed {}; shooting 50 mm f/{} focus {}", st.found, st.width, st.height, st.reversed,
					cam::FLabel(cam::FNumber(_cs)), cam::FocusLabel(cam::kFocusM[static_cast<std::size_t>(_cs.focus)]));
				StartCapture();
				_selftestStage = 1;
			} else if (_selftestStage == 1) {
				log::Info("selftest: done");
				_selftestStage = 2;
			}
			return;
		}
		switch (_selftestStage) {
		case 0:
			if (_selftestFrames < 30) return;
			log::Info("selftest: plain photo, camera off");
			StartCapture();
			break;
		case 1:
			if (_selftestFrames < 50) return;
			log::Info("selftest: camera on, +2 EV, 3:2 frame");
			SetCameraOn(true);
			_cs.ev = cam::kEvBase + 6;
			StartCapture();
			break;
		case 2:
			if (_selftestFrames < 80) return;
			log::Info("selftest: 1/8 s long exposure from live frames");
			_cs.ev = cam::kEvBase;
			_cs.shutter = 30;
			StartCapture();
			break;
		case 3:
			if (_selftestFrames < 140) return;
			log::Info("selftest: settings panel open");
			_cs.shutter = cam::kShutterBase;
			SetPanelOpen(true);
			break;
		case 4: {
			if (_selftestFrames < 170) return;
			const auto st = depth::GetStatus();
			log::Info("selftest: depth {} {}x{} reversed {} binds {} copied {}", st.found, st.width, st.height, st.reversed, st.binds, st.copied);
			log::Info("selftest: depth of field 85 mm f/1.4 focused at 5 m");
			SetPanelOpen(false);
			_cs.aperture = 0;
			_cs.focalMm = 85;
			_cs.focus = 8;  // 5 m
			_afMode = false;
			StartCapture();
			break;
		}
		case 5:
			if (_selftestFrames < 200) return;
			log::Info("selftest: autofocus on the near panel (focus map view)");
			_afMode = true;
			_cs.focusU = 0.5F - 0.55F / 2;  // the green panel, NDC (-0.55, -0.25) -> screen
			_cs.focusV = 0.5F + 0.25F / 2;
			_depthView = 2;
			StartCapture();
			break;
		case 6:
			if (_selftestFrames < 230) return;
			log::Info("selftest: depth view");
			_depthView = 1;
			StartCapture();
			break;
		case 7:
			if (_selftestFrames < 260) return;
			log::Info("selftest: autofocus on the near panel, f/1.4");
			_depthView = 0;
			StartCapture();
			break;
		case 8:
			log::Info("selftest: done");
			break;
		default:
			return;
		}
		++_selftestStage;
	}
}
