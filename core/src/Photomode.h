#pragma once
// The camera session: a floating real camera inside any game.
// Camera mode = the viewfinder (the Realistic Digital Camera mod's look), with the settings panel on Tab.
#include "Adapter.h"
#include "CameraModel.h"
#include "FilmRecipes.h"
#include "Hotsample.h"
#include "HookshotAdapter.h"
#include "Meter.h"
#include "Renderer.h"
#include "ScreenLights.h"
#include "Settings.h"
#include "Shutter.h"
#include "CleanShot.h"

#include <Windows.h>

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct ImDrawList;

namespace pm
{
	class Photomode
	{
	public:
		static Photomode& Get();

		void Start(HMODULE a_self);  // runs on a worker thread right after injection

		// Called from the swap-chain hooks (game's present thread).
		void OnPresent(IDXGISwapChain* a_sc);
		void OnPresent9(::IDirect3DDevice9* a_dev);  // D3D9 games
		void OnPresentGL(HDC a_dc);                  // OpenGL games and emulators (inside wglSwapBuffers)
		// Vulkan (inside vkQueuePresentKHR; VkHook.cpp holds the frame's queue / image / semaphores)
		void OnPresentVk(void* a_swapchain, HWND a_hwnd, std::uint32_t a_w, std::uint32_t a_h);
		void OnVkSwapchainGone(void* a_swapchain);
		void OnReset9(bool a_before);                // around IDirect3DDevice9::Reset
		void OnResizeBegin(IDXGISwapChain* a_sc);
		void OnResizeEnd(IDXGISwapChain* a_sc);

		LRESULT WndProc(HWND a_wnd, UINT a_msg, WPARAM a_wp, LPARAM a_lp);

		// One adjustable setting in the panel, backed by a list of options (PhotoPanelScreen.Cell).
		struct Cell
		{
			std::string                                key;  // [camera] key in the ini; empty = not saved
			std::string                                label;
			std::function<std::vector<std::string>()> options;
			std::function<int()>                       index;
			std::function<void(int)>                   select;
			std::function<void()>                      reset;
			std::function<int()>                       lock;   // 0 free, 1 camera-driven (P/A/S), 2 needs an adapter
			std::function<std::string()>               value;  // optional display override
			std::function<void()>                      click;  // optional custom click (hotkeys)
			bool                                       reversed = false;  // the wheel steps the other way (shutter)
			bool                                       big = false;       // a big accent button row (SHOOT)
			std::function<std::string()>               hint;              // a short plain-words note shown near the foot while the row is selected
			std::function<bool()>                      hidden;           // true = left out of the menus (real-camera settings, Zoom without a real zoom); the cell stays
			int                                        editorSection = -1;
			int                                        editorSteps = 0;
			// Editor grade cells: where their int lives inside film::Adjustments (bytes from its start), so the same row can edit a
			// mask's own Adjustments (Photomode::EditAdj) while the cell itself (ini, recipes) stays the full-frame value
			std::ptrdiff_t                             gradeOffset = -1;
			int                                        gradeMin = 0, gradeInitial = 0;
			std::function<std::string(int)>            gradeText;        // a field's value as text (the same format as the cell's)
			bool                                       hueSlider = false;
			int                                        studioAxis = -1;

			[[nodiscard]] std::string Value() const;
			[[nodiscard]] int         Lock() const { return lock ? lock() : 0; }
			void                      Step(int a_dir) const;
		};
		struct Tab
		{
			std::string       name;
			std::vector<Cell> cells;
			bool              more = false;  // a page about the program, not the camera: behind MORE
			int               mainCount = 0;   // Full menu: only this many cells show, then "More settings >" opens the rest (0 = all)
			bool              expanded = false;
			Cell              moreCell, backCell;
			std::function<std::string()> notice;  // set: one clear line at the top (what this page needs); cells that need it are hidden
		};

		// A row of the SIMPLE panel (the default): a slider over a cell, or a row of preset chips.
		struct SimpleRow
		{
			std::string                               label;
			int                                       icon = 0;
			Cell                                      cell;        // slider rows
			bool                                      chips = false;
			std::function<std::vector<std::string>()> chipNames;   // the last chip may be "More" (opens the full menu on moreTab)
			std::function<int()>                      chipSel;
			std::function<void(int)>                  chipPick;
			std::string                               moreTab;
			std::function<bool()>                     hidden;
		};

	private:
		struct CaptureJob
		{
			bool         restoreFrozen = false;
			bool         refreeze = false;  // a long exposure ran time for its shutter: freeze again afterwards
			bool         live = false;      // a long exposure: every frame the game shows while the shutter is open, by the clock
			double       liveSeconds = 0, liveStart = 0;
			bool         restoreHud = false;
			bool         jitter = false;  // Clean Shot offsets each frame
			bool         dof = false;
			bool         timeStep = false;
			bool         failed = false;
			int          samples = 1;
			float        stepSeconds = 0.0F;
			PmCameraPose base{};
			double       apertureUnits = 0.0;
			double       focusUnits = 0.0;
			cam::Rect    crop{};
			std::wstring tag;
		};

		struct Toast
		{
			std::string text;
			double      until;
			bool        error;
		};

		enum class MouseEv { LeftDown, RightDown, MiddleDown, Wheel };
		struct MouseEvent
		{
			MouseEv type;
			float   wheel = 0.0F;
			ULONGLONG time = GetTickCount64();
		};

		bool       InitOverlay(IDXGISwapChain* a_sc);
		bool       InitOverlay9(::IDirect3DDevice9* a_dev);
		bool       InitOverlayGL(HDC a_dc);
		bool       InitOverlayVk();
		bool          _vkFrame = false;  // this frame came from vkQueuePresentKHR
		void*         _vkKey = nullptr;
		HWND          _vkHwnd = nullptr;
		std::uint32_t _vkW = 0, _vkH = 0;
		void       Frame(IDXGISwapChain* a_sc, ::IDirect3DDevice9* a_dev9, HDC a_dcGL);
		void*      _presentKey = nullptr;  // the swap chain or D3D9 device the overlay was made for
		// emulators: photomode presents for a paused emulator (KeepAlive), and keeps its hotkeys from it
		void                           KeepAlive();
		[[nodiscard]] bool             IsOurKey(unsigned a_vk) const;
		void                           OnDinputMouse(int a_what, float a_wheel);
		bool                           _kaStarted = false;
		std::atomic<bool>              _kaStop{ false }, _kaSynthetic{ false };
		std::atomic<IDXGISwapChain*>   _kaSc{ nullptr };
		std::atomic<double>            _lastRealPresent{ 0.0 };
		bool                           _kaLogged = false;
		void       HandleKeys(double a_now);
		void       RunAction(Action a_action);
		void       SetCameraOn(bool a_on);
		void       SetPanelOpen(bool a_open);
		void       SetFocusPicking(bool a_on);
		void       UpdateInputBlock();
		void       ApplyTimeScale(bool a_announce = true);
		void       ApplyFov();
		void       SetHotsample(int a_index);
		// hotsampling ramps up in steps, checking video memory (Vram.h) so the card never runs out
		struct HotsampleRamp
		{
			bool   active = false;
			int    targetW = 0, targetH = 0, curW = 0, curH = 0;
			double prevPixels = 0, prevUsage = 0, nextCheck = 0;
			double startPixels = 0, startUsage = 0;
		} _hsRamp;
		void HotsampleStep();
		void ApplyHotsampleSize(int a_w, int a_h);
		void UpdateHotsampleRamp();
		double _vramLimit = 0.85;  // hotsampling grows only while projected video memory stays under this share of the budget
		void       Zoom(int a_dir);
		void       StartCapture();
		// The shutter as the user presses it: at the chosen Photo Size the game renders bigger for the shot only
		// (hotsampled up within video memory, settled, shot, back), with time held still meanwhile.
		void              Shoot();
		void              UpdateShoot();
		void              PickOutputFolder();  // Windows' folder picker for where photos and clips go
		// Tiled shots (TiledShot.cpp): n x n screen-sized tiles through the universal camera, stitched into one image
		struct TiledState
		{
			int           n = 0, ix = 0, iy = 0, wait = 0;
			std::uint32_t w = 0, h = 0;
			float         zoom = 1, focusM = -1;
			bool          unfreeze = false, failed = false, done = false;
			bool          longExp = false, refreeze = false;  // a slow shutter: every tile is a live long exposure (time runs)
			int           clean = 1, got = 0;  // Clean Shot: frames averaged per tile, taken so far
			Accumulator   acc;
			std::vector<std::uint16_t> big;
			// Pan tiles (an engine adapter's camera, no shader patch): the camera is TURNED towards each tile with a narrower
			// lens, and each tile is straightened (reprojected onto the frame's plane) as it is put into the big image.
			bool          pan = false;
			bool          floated = false;          // the shot turned the free camera on (and turns it off at the end)
			PmCameraPose  base{};                   // the camera the photo is of
			double        tanX = 0, tanY = 0;       // its half field of view (tangents)
			double        mr[3]{}, mu[3]{}, mf[3]{};  // its right / up / forward
			double        tr[3]{}, tu[3]{}, tf[3]{};  // the current tile camera's
			double        tileTanX = 0, tileTanY = 0;
			// ... with the real aperture blur: every frame of a tile is taken from another point of the lens opening
			// (the same positions a normal blur photo uses), straightened, and summed
			bool          aperture = false;
			double        apertureUnits = 0, focusUnits = 0;
			PmCameraPose  sample{};                 // the photo's camera for the current frame (base, moved on the lens)
			PmCameraPose  baseTilePose{};           // un-jittered tile camera aimed from base (for seamless weather / FX across tiles and aperture frames)
			std::vector<float> sum;                 // w * h * 3: the current tile, straightened, summed over its frames
		};
		[[nodiscard]] bool PanTiles() const;    // tiles by turning an adapter's camera are possible now
		[[nodiscard]] bool CanTileAny() const;  // ... or through the universal camera's shader patch
		void               AimPanTile(int a_frame = 0);
		TiledState         _tiled;
		int                _tileCount = 0;  // Frame page: 0 off, else index into {2, 3, 4, 6, 8}
		[[nodiscard]] bool TiledActive() const;
		void               StartTiledShot(int a_n);
		bool               TiledWantsCapture();
		void               TiledTile(const std::uint8_t* a_data, std::uint32_t a_pitch, std::uint32_t a_w, std::uint32_t a_h, PixelFormat a_fmt);
		void               UpdateTiledShot();
		void               EndTiledShot(bool a_save);
		void              RestartGame(bool a_now = false);  // Rig > Restart Game: second click within 5 s does it
		double            _restartArmed = -1e9;
		[[nodiscard]] std::string ExeKey() const;  // the exe name as used in per-game ini keys
		bool              _autoLoaderDone = false;  // Always Ready is installed by itself on the first attach to a game
		bool              _dormant = false;   // loaded by the Always Ready loader: asleep until photomode.exe attaches
		HANDLE            _attachEvent = nullptr;
		int               _photoSize = 0;      // 0 screen, else a SetHotsample index
		// how many times the screen's size the photo will be (Photo Size or tiles)
		int PhotoScale() const
		{
			static constexpr int kTileN[] = { 1, 2, 3, 4, 6, 8 };
			return _tileCount > 0 ? kTileN[std::clamp(_tileCount, 0, 5)] : _photoSize > 0 ? std::clamp(_photoSize, 0, 3) + 1 : 1;
		}
		int               _photoMethod = 0;    // how a bigger photo is made: 0 auto, 1 hotsample (the game renders bigger), 2 tiled
		// camera collision (from the picture's depth): the last camera position that was clear of everything
		PmCameraPose      _colPose{};
		double            _colMin = 0;
		bool              _colValid = false, _colWarned = false;
		double            _colFloor = 0, _colFloorAt[2]{};  // the ground's height near the camera (world Z) and where it was seen
		bool              _colFloorValid = false;
		void              UpdateCameraCollision();
		// Live real depth of field: while time is frozen and the camera still, the camera visits a new point of the lens
		// opening every frame and the renderer blends the frames (IRenderer::SetAccumulate): the view settles into the
		// same blur a photo gets. Any movement or lens change starts again.
		struct LiveDof
		{
			double focusM = 0;  // the run's focus distance in metres (for the fill blur)
			bool         on = false, active = false;
			bool         prior = false;  // this frame is the starting picture (camera in place, the full screen blur)
			PmCameraPose base{}, lastSet{};
			double       stillSince = 0, focusUnits = 0, apertureUnits = 0;
			int          n = 0;
			double       sig = 0;  // the lens settings it was started with
		};
		LiveDof           _ldof;
		void              UpdateLiveDof();
		void              StopLiveDof();
		bool              _png16 = true;       // photos as 16-bit-per-channel PNGs (else 8-bit)
		// the one-press Shoot chain (logic/CleanShot.h ShootFlow) and what it must put back at the end
		ShootFlow         _flow;
		bool              _doubleExposure = false;
		Accumulator       _doubleFirst;
		std::filesystem::path _doublePending;
		std::atomic<int>  _doubleWriteResult{ 0 }; // 0 idle, 1 saving, 2 completed, -1 retry
		void              ToggleDoubleExposure();
		void              UpdateDoubleExposure();
		int               _tileShots = 0;  // tiles per side for the running chain
		struct ShotRestore
		{
			bool unfreeze = false, hud = false, resized = false, wasFrozen = false, big = false, noFreeze = false;
			bool doubleExposure = false;
			std::uint32_t origW = 0, origH = 0;
		} _shot;
		double            _shotSince = 0, _shotResizeSince = 0, _refreezeUntil = 0;
		void              RestoreShot();
		// "is the game paused?" probe (Game's camera control): two coarse luma grids a few frames apart
		struct Probe
		{
			bool          active = false, done = false;
			int           have = 0, wait = 0;
			double        share = 1.0, share4 = 1.0, t0 = 0;
			unsigned char a[kProbeW * kProbeH]{}, b[kProbeW * kProbeH]{};
		} _probe;
		bool              _probeCmd = false;
		// Camera control, per game: 0 = Game's (photomode leaves the game's camera, time and keys alone: it sits on top of the game's own
		// photo mode), 1 = Ours (opening the camera freezes time and floats the camera: AutoRig). Saved per exe; default Game's.
		int               _camControl = -1;
		[[nodiscard]] bool CamOurs();
		void              SetCamControl(int a_value);
		static constexpr bool kLongExposure = false;  // the shutter as a user-facing long exposure is gone (the tests keep it)
		double            _jitterRadius = 0.3;  // Clean Shot: sub-pixel offsets spread over +-radius pixel (0.5 softened DLSS pictures too much; sharpness tested in Crimson Desert)
		bool              _jitterTent = true;   // ... and weigh frames near the pixel centre more
		void              ApplyJitter(int a_frame);  // Clean Shot: frame k's sub-pixel offset through the universal camera
		void              NotifyProgress(std::string a_text);
		std::atomic<bool> _pickingFolder{ false };
		void       OnCaptureStep();
		void       FinishCapture();
		void       SetFocusPoint(float a_u, float a_v);
		FilmParams MakeFilm() const;
		void       MarkDirty();
		void       SaveIfDirty(double a_now);
		void       Notify(std::string a_text, bool a_error = false);
		void       RunSelfTest();

		// The time source photos use: the game (through the adapter).
		[[nodiscard]] bool CanStepTime() const;
		[[nodiscard]] bool TimeFrozen() const;
		void               FreezeTime(bool a_frozen);
		void               AutoRig(bool a_on);
		void               UpdateCameraRange();
		[[nodiscard]] bool UniversalZoom() const;
		[[nodiscard]] bool CanZoom() const;
		void               MenuKeys();
		int                _keyRow = -1;          // the row the arrow keys are on (-1: the mouse decides)
		float              _keyMouse[2]{ -1, -1 };  // where the pointer was when a key moved it
		bool               _menuKeyWas[7]{};
		double             _menuEnterUntil = 0;
		void               StepTime(float a_seconds);
		[[nodiscard]] bool TimeStepping() const;

		// CameraUi.cpp: the mod's viewfinder + panel
		void               BuildTabs();
		void               LoadCellValues();
		void               SaveCellValues();
		[[nodiscard]] std::string CellKey(const std::string& a_key) const;  // settings key (depth calibration: per game)
		void               ProcessMouse(const std::vector<MouseEvent>& a_events, float a_w, float a_h);
		void               DrawUi(double a_now);
		void               DrawViewfinder(ImDrawList* a_dl, float a_w, float a_h);
		void               DrawPanel(ImDrawList* a_dl, float a_w, float a_h);
		void               DrawPopup(ImDrawList* a_dl, float a_w, float a_h);
		// the photo mode menu, Cyberpunk-style: a column on the right with the page name, a grid of page tabs, the
		// page's settings as rows (label, < value >, a slider for lists), and pages / resets / hints at the foot
		struct PanelGeom
		{
			float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
			float titleY1 = 0, listY0 = 0, footY0 = 0, rowH = 0, valueX0 = 0;
			int   perPage = 8;
		};
		[[nodiscard]] PanelGeom Panel(float a_w, float a_h) const;
		[[nodiscard]] bool      InPanel(float a_x, float a_y, float a_w, float a_h) const;
		void               DrawToasts(ImDrawList* a_dl, float a_w, float a_h, double a_now);
		void               DrawBlurLoading(ImDrawList* a_dl, float a_w, float a_h, double a_now);
		std::vector<Cell*> PageCells();
		int                PageCount() const;
		int                CellAt(float a_x, float a_y, float a_w, float a_h);
		std::string        ReadoutLine() const;
		std::string        HintLine() const;
		std::string        SummaryLine() const;
		float              Gui() const;  // GUI scale: 1 GUI pixel in screen pixels

		HMODULE               _self = nullptr;
		std::filesystem::path _dllDir;
		std::wstring          _exeStem;
		std::string           _imguiIniPath;

		Config     _cfg;
		Adapter    _adapter;
		cam::State _cs;
		bool       _afMode = true;   // autofocus at the focus point by default
		// The autofocus distance, held once measured (metres, 0 = none: the shader autofocuses every frame). A zoom keeps it, as a
		// real lens keeps its focus; a camera move lets go and measures again once the camera is still (UpdateFocusLock).
		float        _afLockM = 0, _afLockU = -1, _afLockV = -1;
		std::uint64_t _afSceneSig = 0;  // the scene's characters / items and where they are, when the focus was last measured
		PmCameraPose _afLockPose{}, _afLastPose{};
		double       _afStillSince = 0, _afNextMeasure = 0;
		void  UpdateFocusLock();
		void  LockFocus(float units, const PmCameraPose& p);
		float AfDistance() const;  // world units: the held distance, else a fresh measurement (0 = none)
		bool       _exposureLinked = true;  // shutter / aperture / ISO change brightness like a real camera
		float      _charFillGain = 1.0F;    // lab: character fill strength (`wlight charfill 1 <gain>`)
		bool       _charFill = false;
		float      _liftScale = 0.6F;       // share of the Scene Light stops the night lift takes back (`wlight liftscale <x>`). ESTIMATE: lab k86 (01:00, keeper, default Spot): 0.6 gives the lit face / floor the brightness they have with Realistic Exposure off (1.0 blew them out)        // game lights also light characters by the screen light (`wlight charfill 0|1`)
		int        _softGrid = 0;          // lab: Softbox as an n x n grid of game spots (`wlight grid <n>`, 0 = the 4-spot face)
		float      _softFace = 0.6F;        // lab: Softbox face width in m (`wlight grid <n> <m>`)
		bool       _nightLift = true;      // night lift: what the game lights reach keeps its brightness under Realistic Exposure (lab: `wlight nightlift 0|1`)
		int        _rangeIndex = 4;          // Cam Range: 5 / 10 / 15 / 30 m / no limit
		bool       _rangeSet = false, _rangeWarned = false;
		int        _rangeFrames = 0, _rangeClamps = 0;
		double     _rangeOrigin[3]{};
		std::atomic<bool> _osCursor{ false };  // Windows' cursor is visible over the game: the menu follows it
		bool       _freezeOnOpen = false;  // opening the camera also freezes time (else the Freeze key does it)
		bool       _camCollision = true;   // depth-based camera collision (stops flying through walls / ground)
		bool       _fpsCounter = true;     // live FPS + photomode GPU ms readout in viewfinder
		double     _fpsSmooth = 0.0;       // exponential moving average of present FPS
		bool       _flipVertical = false;  // this game's free camera up / down was mirrored (Vulkan y convention guessed wrong)
		bool       _cullWarned = false;
		std::atomic<double> _winMouseAt{ -10.0 };  // the window last got a mouse button / wheel (DirectInput clicks are used otherwise)      // the universal camera turned beyond what the game drew (hint shown)
		bool       _frozenByCamera = false, _floatByCamera = false, _adapterAllowed = false;  // what opening the camera switched on
		int        _uiSize = 1;

		// live depth of field from the game's depth buffer (DEPTH tab)
		bool _depthEnabled = true;
		bool _liveDof = true;
		int  _blurStyle = 0;  // the live blur: 0 = two-layer lens gather, 1 = the camera mod's gather (film.glsl ModBlur)
		bool _liveRealDof = true;  // frozen preview built from real lens positions (off: looked like blended frames; photos still use them)
		int  _depthProj = 0;   // 0 auto, 1 reversed, 2 standard
		int  _nearIndex = 7;   // kNear (10 cm)
		int  _farIndex = 2;    // kFarM
		int  _depthView = 0;   // 0 off, 1 depth, 2 focus map
		int  _gameFov = 0;     // DEPTH tab: 0 auto (lens FOV if the adapter applies it, else 90 deg), else a value

		mutable float _lastZoom = 1.0F;  // the crop zoom the last frame used (for the info line)
		int  _bokehBoost = 0;

		// STUDIO tab: backdrop + two lights, all depth based (works in any game with depth)
		int _backdrop = 0;          // 0 off, then colours (8 = Custom)
		int _backdropStyle = 1;     // 0 flat, 1 sweep
		int _backdropOffset = 2;    // index: how far behind the subject the backdrop starts
		int _backdropEdge = 1;      // index: softness of the cut
		bool _backdropWallInit = false;
		std::array<float, 3> _backdropPos{};
		std::array<float, 3> _backdropOrigin{};
		float _backdropYaw = 0.0F;
		// at the slider's top (kBackdropEndlessW / H) the wall has no edge that way: it covers everything behind its plane
		// (the user 2026-11-29: "i seem to be able to see behind the black backdrop": a 3.5 m wall showed the sky above it)
		static constexpr float kBackdropEndlessW = 20.0F, kBackdropEndlessH = 15.0F;
		float _backdropWidth = kBackdropEndlessW;
		float _backdropHeight = kBackdropEndlessH;
		float _backdropHue = 0.0F;
		float _backdropSat = 0.0F;
		float _backdropVal = 0.18F;
		std::array<float, 16> _lutWallPack{};
		void PlaceBackdropBehindSubject();
		void SyncBackdropPresetColor();
		int _lightPos[2]{ 0, 0 };   // 0 off, key left/right, top, front, rim left/right
		int _lightTemp[2]{ 3, 3 };  // colour temperature / gel
		int _lightPower[2]{ 2, 1 };  // 0 off (physically correct for the image), 1 low, 2 high: brighten clipped highlights

		// WP-A screen lights: up to 6 depth-based lights round the subject, in any game (logic/ScreenLights.h). Read by the film
		// shader from extra rows of the grade LUT texture (DX11 / DX12 / Vulkan); GL / D3D9 get the first two as the old lights.
		sl::Rig       _rig;
		int           _rigSel = 0;          // the light the Lights page edits
		int           _lightPreset = 0;     // the preset the page shows
		std::uint64_t _rigVersion = 1;      // bumped on every change: the shader's data is re-uploaded
		std::uint64_t _lutRigVersion = 0;   // the rig version / rotation the LUT buffer was last built for
		int           _lutRot = 0;
		float         _rigGain = 2.0F;      // light power scale from the scene's brightness at the time a preset was applied
		// Applying a preset first finds the subject (the nearest sizeable surface in the middle of the frame, when the focus point is
		// far or empty) and measures the scene's brightness, then places the lights there (StepLightScan, run once per frame).
		struct LightScan
		{
			bool  active = false;
			int   phase = 0;   // 0 looking for the subject, 1 measuring brightness
			int   idx = 0, wait = 0, pending = 0;
			float u0 = 0.5F, v0 = 0.5F;
			bool  moved = false;
			double metres = 0;
			double t = 0;  // when the current grid point was set
			std::vector<std::array<float, 3>> pts;  // u, v, metres
		} _scan;
		float _rigFocusU = 0.5F, _rigFocusV = 0.5F;  // the focus when a preset picked its subject: moving it (F) turns the automatic subject off
		void StartLightScan(int choice);
		void StepLightScan();
		void FinishLightScan();
		void ApplyScreenPreset(int index);

		// World lights (2026-11-22, Zelda; like Cyberpunk's photo mode lights + CharLi): screen lights placed in the WORLD (game
		// units), so they stay put while the camera moves. Once a frame they are turned into the shader's view space (_rig, absolute).
		// The Lights tab edits them: a Blender-style gizmo on screen (drag the ring: move on the screen's plane; drag an arrow: along
		// world X / Y / Z; drag the aim handle: point a spot) plus sliders (nudge, turn, tilt, colour, brightness ...).
		struct WorldLight
		{
			double    pos[3]{};               // world units
			float     yaw = 0, pitch = 0, roll = 0;  // orientation (degrees; roll rotates bar/softbox/rim around aim axis)
			sl::Light look;                    // type, colour, power, falloff, cone ... (its angle / distance / height are unused)
			bool      on = true;               // STATE: off = kept, not lit
			bool      native = false;          // use Longshot's engine spotlight
			int       fixture = 0;             // 0 standard (Point/Rim/Spot), 1 Softbox, 2 Ring Light, 3 Favela Bar
			float     spawnRange = 3, spawnYaw = 0, spawnPitch = 0, spawnDistance = 3;
			// Snap to Camera (lights pass 2026-11-26): while on, the light rides on the camera like a camera-mounted light. Its
			// place is kept as an offset in the camera's frame (metres right / up / forward) and it aims where the camera looks.
			bool      follow = false;
			float     followOff[3]{ 0, 0, 0 };
			// ---- REFLECTOR (fixture 4, 2026-11-26): a bounce panel. look.type = Reflector, look.power = Strength (1 = 100 %).
			int       reflSurface = 0;         // 0 Silver, 1 Gold, 2 White (WorldLights.cpp kReflectorSurfaces)
			float     reflSize = 1.0F;         // panel diameter, metres
		};
		void SetWorldLightFollow(int i, bool on);
		void FollowCameraLights(const PmCameraPose& cp);  // puts the following lights on the camera, once a frame
		void CharacterCapsules(const PmCameraPose& cp, sl::Rig& rig) const;  // Studio characters + Link as view-space capsules
		std::vector<WorldLight> _wl;
		int                     _wlSel = -1;
		int                     _wlAddType = 2;  // Point (0), Rim (1), Spot (2), Native Spot (3), Softbox (4), Ring Light (5), Favela Bar (6), Reflector (7)
		int                     _wlPreset = 0;
		void                    ApplyWorldLightPreset(int preset);
		struct WlDrag
		{
			int        mode = 0;   // 0 none, 1 move, 2 aim
			int        light = -1, axis = -1;  // axis -1: on the screen's plane, else world X / Y / Z
			float      mx0 = 0, my0 = 0;
			bool       wasShift = false;
			WorldLight orig;
		} _wlDrag;
		// Light icons are projected with the camera of now while the shown picture is a frame or two older, so they swim while
		// the camera moves: they are hidden then (last pose and when it last changed, kept by the draw call).
		mutable float     _gzCam[6]{};
		mutable long long _gzMovedMs = 0;
		int  _wlHover = -1, _wlHoverPart = 0;  // part: 0 the ring, 1..3 the X / Y / Z arrow, 4 the aim handle
		bool LightsEditing() const;            // the Lights tab is open: gizmo on, clicks pick lights (not focus)
		bool EditPage() const;                 // Lights, Time / Weather or Studio open in the panel
		bool EditBlurOff() const;              // ... and the live blur is off there (default; B or the panel box shows it)
		bool _editBlur = false;
		bool _otherBlurOff = false;  // B on the other tabs (Camera, Editor, ...): the preview without blur (photos keep it)
		bool WorldLightsOn() const;            // the camera's pose is known: lights can be placed in the world
		bool AddWorldLight(int type);
		void DeleteWorldLight(int i);
		void UpdateWorldLights();              // world -> view space into _rig, once a frame
		bool WlScreen(const PmCameraPose& cp, int i, int part, float& sx, float& sy) const;  // a gizmo part on screen
		double WlArm(const PmCameraPose& cp, int i) const;  // gizmo arrow length (world units): about the same size on screen at any distance
		void UpdateLightGizmo(float mx, float my);
		bool WorldLightWheel(int dir);
		void DrawLightGizmo(ImDrawList* dl, float g) const;
		void NudgeWorldLight(int axis, double metres);  // camera-relative: 0 right, 1 up, 2 forward
		bool WlSubject(const PmCameraPose& cp, double s[3], double& metres) const;  // the point at the focus mark (depth there, else 3 m)
		// The LIGHTING window (Cyberpunk-style, right side): opens with the Lights tab; rows of choices and sliders on the selected light.
		struct LightRow
		{
			std::string                  label;
			int                          kind = 0;  // choice, four slider styles, button, action with arrows, heading, curve
			std::function<float()>       get;       // slider kinds: 0..1; choices: the option index
			std::function<void(float)>   set;
			std::function<void()>        reset;
			std::function<std::string()> text;
			std::string                  text2;     // optional second button on kind == 5 rows (e.g. Edit + Remove)
			std::function<void()>        click2;
			int                          count = 1; // choices: how many options
			float                        step = 0;  // fixed slider step, when the range has discrete values
			bool                         enabled = true;
			bool                         wrap = false;
			bool                         commitOnRelease = false;
			std::function<std::vector<std::string>()> options;  // choices with a long list: clicking the value opens it as a drop-down
			std::vector<std::string>     tabs;      // kind == 9: the section tabs (get = the open one, set = open another)
		};
		bool                               HasSidePanel() const;
		std::vector<LightRow>              LightRows();
		std::vector<LightRow>              EditorRows();
		std::vector<LightRow>              TimeWeatherRows();
		std::vector<LightRow>              MotionRows();
		std::vector<LightRow>              SidePanelSections();  // every row of the page, sections under kind 7 headings
		std::vector<LightRow>              SidePanelRows();      // the same, with the sections as tabs (not the Editor)
		void                               DrawLightWindow(ImDrawList* dl, float w, float h);
		bool                               LightWindowMouse(const MouseEvent& event, float mx, float my);
		void                               UpdateLightWindow(float mx, float my);
		void                               EditCurvePoint(const MouseEvent& event, float x, float y, int rowIndex);
		void                               SetCurvePoint(float x, float y, const std::array<float, 6>& row);
		void                               SetPointCurve(std::vector<film::CurvePoint> points);
		bool                               MaskMouse(const MouseEvent& event, float x, float y);
		void                               UpdateMaskDrag(float x, float y);
		void                               DrawMaskOutline(ImDrawList* dl) const;
		struct EditorMask
		{
			int type = 0;         // 0 Radial, 1 Linear Gradient, 2 Subject (scene depth round the focus distance)
			bool enabled = true;
			bool invert = false;
			float startX = 0.50F, startY = 0.50F;
			float endX = 0.72F, endY = 0.70F;
			float feather = 0.50F;
			float depthRange = 0.5F;  // Subject: half width of the kept depth band, stops of distance (0.5 = 0.71x .. 1.41x the focus distance; ESTIMATE default)
			// the mask's own edit: every Editor slider (2026-11-26), applied on top of the full-frame edit where the mask is
			film::Adjustments adj{ .lutAmount = 0 };  // (lutAmount 0: the full frame already carries the imported LUT)
			int   grain = 0;          // 0..100 % film grain added inside the mask
			float opacity = 1.0F;     // 0..1: how much of the mask's edit shows
			bool operator==(const EditorMask&) const = default;
		};
		static constexpr std::size_t kMaxEditorMasks = 4;
		static std::vector<int*>   AdjFields(film::Adjustments& a);  // every Editor int of an Adjustments, in the saved order
		film::Adjustments&         EditAdj();                        // the Adjustments the Editor panel edits now: the selected mask's or the full frame's
		std::uint32_t              _editorCollapsed = 0;             // Editor sections folded shut (bit = section id), saved in the ini
		bool                       _maskAddMenu = false;             // the + menu under the Editor title is open
		std::array<float, 4>       _lwPlus{}, _maskMenuRect{};
		std::vector<std::array<float, 5>> _lwChips;                  // layer chips: x0 y0 x1 y1 layer (-1 = full frame)
		std::vector<std::array<float, 5>> _lwTabRects;               // section tabs: x0 y0 x1 y1 tab index
		std::map<std::string, int>        _sideTabSel;               // the open section tab per panel page (the user 2026-11-27: browser-style tabs)
		std::map<std::string, bool>       _sideSecClosed;            // collapsible section headers (Studio/other pages, same arrow toggle as Editor)
		std::array<std::vector<std::uint8_t>, 4> _maskLutData;       // each mask's own baked colour LUT (33^3)
		std::array<std::optional<film::Adjustments>, 4> _maskLutBaked;
		std::array<std::uint64_t, 4> _maskLutCube{};
		std::uint64_t              _cubeVersion = 1;
		static EditorMask          VignetteMask();
		static EditorMask          SubjectMask();
		static std::string         EncodeEditorMask(const EditorMask& mk);
		static std::optional<EditorMask> DecodeEditorMask(const std::string& fields);
		void                       AddEditorMask(const EditorMask& mk);
		std::vector<EditorMask>            _editorMasks;
		int                                _editorMaskTab = -1;  // -1 = Global, 0..N-1 = Mask tab
		int                                _maskDragMode = 0;    // 0 none, 1 move, 2 resize end/corner, 3 resize X, 4 resize Y, 5 move start
		float                              _maskDragStartX = 0.0F, _maskDragStartY = 0.0F;
		std::array<float, 4>               _maskDragOrig{};
		std::array<float, 65>              _lutMaskPack{};
		// Action Scene Effects & Weather (row 36 of gradeLut)
		float _fxSmoke = 0.0F;
		float _fxExplosion = 0.0F;
		float _fxSparks = 0.0F;
		float _fxFog = 0.0F;
		float _fxRain = 0.0F;
		float _fxSnow = 0.0F;
		float _fxWind = 0.0F;      // -1 .. 1: how far rain and snow lean
		float _fxLightning = 0.0F; // 0 .. 1: a lightning bolt in the sky and its flash on the scene
		float _fxLightningAz = 0.0F; // where the bolt stands (world azimuth, radians): where the camera looked when lightning was switched on
		bool  _fxLightningPlaced = false;
		float _fxClouds = 0.0F;    // 0 .. 1: storm clouds over the sky, and the scene dimmed under them
		double _fxClock = 0.0;     // seconds of falling: stands still while time is frozen
		double _fxClockAt = 0.0;
		float _fxDepth = 3.5F;
		float _fxSeed = 1.0F;
		float _fxHue = 32.0F;
		float _fxFogSat = 0.0F;     // 0% = pure white fog, 100% = full hue tint
		float _fxFogBright = 0.75F; // 0..100% fog brightness
		bool  _editorEnabled = true;
		float _editorOpacity = 1.0F;
		int   _grainAmount = 0;  // 0..100% film grain (Recipes + Editor)
		int   _grainSize = 0;    // index into GrainSizes(): 0 = the old Small (1x), 2 = the old Large (1.6x), up to 6x
		int   _grainRough = 50;  // 0..100%: 0 = soft, rounded grain, 50 = the grain as it always was, 100 = harsh, clumped
		int   _vignette = 0;     // -100..100: left (negative) lightens the corners, right darkens them
		static constexpr std::array<float, 9> GrainSizes() { return { 1.0F, 1.3F, 1.6F, 2.0F, 2.5F, 3.0F, 4.0F, 5.0F, 6.0F }; }
		std::atomic<bool> _timeTyping{ false };
		std::string       _timeTypeStr;
		std::mutex        _timeTypeLock;
		int               _dayMinute = -1;
		bool  _fxPosInit = false;   // (the old single effect: only read from older Save States, turned into an effect object)
		std::array<float, 3> _fxPos{};
		float _fxRadius = 2.0F;
		void  PlaceFxAtFocus();
		// Placed effects as separate objects, each with its own type, place, size, strength, pattern and tint (film.glsl FxObject)
		struct SceneFx
		{
			int                  type = 0;  // 0 smoke, 1 explosion, 2 sparks, 3 fire, 4 dust, 5 embers, 6 magic glow, 7 steam
			float                amount = 0.6F;
			std::array<float, 3> pos{};     // world (game units)
			float                radius = 1.0F;  // metres
			float                seed = 1.0F;
			float                hue = 32.0F;
		};
		static constexpr std::size_t kMaxSceneFx = 12;
		static constexpr const char* kSceneFxNames[8]{ "Smoke", "Explosion", "Sparks", "Fire", "Dust Cloud", "Embers", "Magic Glow", "Steam" };
		std::vector<SceneFx> _sceneFx;
		int                  _fxSel = -1;    // the effect being edited (Studio > Effects), -1 = the list
		bool                 _fxEditing = false;
		std::uint64_t        _sceneHoldWho = 0;      // Move to Hand / Back: the character it goes on
		int                  _sceneMonsterKind = 0;
		int                  _blurLab = 0;  // `blurlab N`: lab variants of the live blur, for timing (film.glsl BlurLab)
		std::uint64_t        _frameJointsUntil = 0;  // test command 'actor frame' samples joints until then  // Add Character > Monsters: 0 all, 1 basic enemies, 2 bosses  // Studio > Effects shows the selected effect's settings, not the list
		int                  _fxAddType = 0; // the kind "Add Effect" places
		void                 AddSceneFx(int type);
		[[nodiscard]] const SceneFx* SelFx() const { return _fxSel >= 0 && _fxSel < static_cast<int>(_sceneFx.size()) ? &_sceneFx[static_cast<std::size_t>(_fxSel)] : nullptr; }
		[[nodiscard]] SceneFx* SelFx() { return _fxSel >= 0 && _fxSel < static_cast<int>(_sceneFx.size()) ? &_sceneFx[static_cast<std::size_t>(_fxSel)] : nullptr; }
		std::array<float, 3>& FxDragPos() { auto* s = SelFx(); return s ? s->pos : _fxPos; }
		float&                FxDragRadius() { auto* s = SelFx(); return s ? s->radius : _fxRadius; }
		[[nodiscard]] std::array<float, 121> FxObjectPack() const;  // row 36 texels 128..248
		std::array<float, 121> _lutFxObjPack{};
		int   _studioPropDrag = 0;  // 0 none, 1 backdrop wall, 2 action FX
		float _studioPropDragX = 0.0F, _studioPropDragY = 0.0F;
		std::array<float, 3> _studioPropDragPos{};
		float _studioPropDragYaw = 0.0F;
		bool  _studioPropDragShift = false, _studioPropDragCtrl = false;
		int   _studioPropAxis = -1;                  // an arrow grabbed: move along that world axis only (0 X, 1 Y, 2 Z)
		float _studioPropAxisSX = 0, _studioPropAxisSY = 0, _studioPropAxisLen = 1;  // the arrow on screen (pixels) and its length in world units
		int   PropArrowAt(const PmCameraPose& camera, const std::array<float, 3>& pos, double arm, float x, float y, float& sx, float& sy) const;
		double _clearSceneConfirmUntil = 0.0;
		int   _sceneAlphaFilter = 0;  // 0 All, 1 A-D, 2 E-H, 3 I-L, 4 M-P, 5 Q-T, 6 U-Z
		std::array<float, 40> _lutFxPack{};
		// ---- LENS EFFECTS (bloom, chromatic aberration; lens-effects session 2026-11-26). Percent values, 0..100.
		bool  _bloomOn = false;
		int   _bloomStrength = 30;
		int   _bloomSize = 50;
		int   _bloomThreshold = 60;  // where bloom starts, as a share of white in exposed light
		bool  _caOn = false;
		int   _caStrength = 30;
		[[nodiscard]] bool                  LensFxActive() const;
		[[nodiscard]] std::array<float, 14> LensPack() const;  // film.glsl "LENS EFFECTS": LUT row 36 texels 96..109
		std::array<float, 14>               _lutLensPack{};
		// ---- end LENS EFFECTS
		bool                               _maskDrawing = false, _maskDragging = false, _maskOutline = true;
		std::array<float, 9>               MaskProjection() const;
		void                               LightWindowKeys();
		void                               LightRowStep(LightRow& r, int dir);
		void                               UpdateDayHour();
		void                               ResetTimeAndWeather();
		int                                _dayHour = -1;
		bool                               _draggingDayHour = false;
		bool                               _openDayTimeValid = false;
		bool                               _dayTimeChanged = false;
		double                             _openDayTimeSec = 0.0;
		// Game Weather (Time / Weather window): index into kGameWeathers; 0 = the game's own. Put back when the camera closes.
		struct GameWeatherEntry { const char* label; const char* name; };
		static constexpr std::array<GameWeatherEntry, 9> kGameWeathers{ {
			{ "Game's", "" }, { "Clear", "Default" }, { "Cloudy", "Cloudy" }, { "Rain", "Rainy" }, { "Thunderstorm", "Thunderstorm" },
			{ "Snow", "Snowy" }, { "Dark Clouds", "GanonCloudy" }, { "Dark Rain", "GanonRainy" }, { "Ash", "Cloudy_Ash" } } };
		int                                _gameWeather = 0;
		mutable float                      _lwRect[4]{}, _lwBack[4]{};
		// The side window of each kind (0 Lighting, 1 Editor, 2 Characters, 3 Time / Weather) can be dragged by its title,
		// resized by its bottom right corner and folded to its title bar. Saved in the settings file.
		struct SideLayout
		{
			float x = -1, y = -1;  // top left as a share of the screen; -1 = the default place (right edge)
			float w = 0, hgt = 0;  // width / rows' height in GUI units; 0 = the default size
			bool  min = false;     // folded to the title bar
		};
		std::array<SideLayout, 5>          _sideLayout{};
		int                                _sideDragMode = 0;  // 0 none, 1 moving, 2 resizing
		float                              _sideDragX = 0, _sideDragY = 0;
		ULONGLONG                          _sideTitleClick = 0;
		mutable float                      _lwMinBtn[4]{}, _lwGrip[4]{}, _lwTitle[4]{};
		int                                SideKind() const;
		// ---- Camera Motion (A -> B smooth glide, zoom & rack focus for OBS recording)
		struct CamPathPoint
		{
			PmCameraPose pose{};
			bool         valid = false;
		};
		struct ScalarPathPoint
		{
			double value = 0.0;
			bool   valid = false;
		};
		static constexpr int               kMaxCamPathPoints = 8;
		std::vector<CamPathPoint>          _camPath{ 2 };         // Camera points A, B, ...
		std::vector<ScalarPathPoint>       _zoomPath{ 2 };        // Zoom (focal mm) points A, B, ...
		std::vector<ScalarPathPoint>       _focusPath{ 2 };       // Focus (metres) points A, B, ...
		std::vector<CamPathPoint>          _camPathActive;        // active snapshots during playback
		std::vector<ScalarPathPoint>       _zoomPathActive;
		std::vector<ScalarPathPoint>       _focusPathActive;
		bool                               _camPathUseCam = true;
		bool                               _camPathUseZoom = false;
		bool                               _camPathUseFocus = false;
		int                                _camPathTiming = 0;    // 0 Total Time, 1 Per Segment
		float                              _camPathSec = 5.0F;    // total duration in seconds (0.5..60.0 slider, typed 0.1..300)
		std::array<float, kMaxCamPathPoints - 1> _camPathSegSec{ 5.0F, 5.0F, 5.0F, 5.0F, 5.0F, 5.0F, 5.0F };
		std::array<float, kMaxCamPathPoints - 1> _zoomPathSegSec{ 5.0F, 5.0F, 5.0F, 5.0F, 5.0F, 5.0F, 5.0F };
		std::array<float, kMaxCamPathPoints - 1> _focusPathSegSec{ 5.0F, 5.0F, 5.0F, 5.0F, 5.0F, 5.0F, 5.0F };
		float                              _camPathDelay = 0.0F;  // start delay before movement (0..5 s slider, typed 0..30)
		int                                _camPathEase = 0;      // 0 Smooth, 1 Linear, 2 Ease In, 3 Ease Out, 4 Slow Smooth
		int                                _camPathMode = 0;      // 0 Once, 1 Ping-Pong, 2 Loop
		bool                               _camPathHideUi = true;
		bool                               _camPathPlaying = false;
		bool                               _camPathWasClean = false;
		bool                               _camPathEscPrev = false;
		bool                               _camPathSpacePrev = false;
		float                              _camPathFocusM = 0.0F; // live rack-focus override during playback
		std::int64_t                       _camPathStartQpc = 0;
		double                             _camPathElapsed = 0.0;
		// ---- 3D Focus Lock & Character Tracking (works in normal camera & Camera Motion)
		int                                _focusTrackMode = 0;      // 0 Off, 1 Locked Spot, 2 Link, 3 Studio actor
		std::uint64_t                      _focusTrackActorId = 0;
		std::array<double, 3>              _focusTrackSpot{};
		bool                               _focusTrackSpotValid = false;
		float                              _focusTrackDistM = 0.0F;
		bool                               LockFocusToCurrentSpot(bool notify = true);
		void                               UpdateFocusTrack();
		std::vector<std::string>           FocusTrackOptions() const;
		int                                FocusTrackIndex() const;
		void                               SelectFocusTrack(int index);
		// Inline keyboard typing for Motion duration & per-track segment durations
		std::atomic<bool>                  _durTyping{ false };
		int                                _durTypeTarget = -1;   // -1 total, -2 delay, 0..6 cam seg, 10..16 zoom seg, 20..26 focus seg
		std::mutex                         _durTypeLock;
		std::string                        _durTypeStr;
		void                               SetCamPathPoint(int index);
		void                               JumpCamPathPoint(int index);
		void                               SetZoomPathPoint(int index);
		void                               JumpZoomPathPoint(int index);
		void                               SetFocusPathPoint(int index);
		void                               JumpFocusPathPoint(int index);
		int                                CamPathSegmentCount() const;
		double                             CamPathTotalSeconds() const;
		void                               StartCameraPath();
		void                               StopCameraPath(bool notify = false);
		void                               UpdateCameraPath();
		std::vector<std::array<float, 6>>  _lwRows;  // per row: x0, y0, x1, y1, value-area x0, x1
		int                                _lwHover = -1, _lwSel = 0, _lwDrag = -1;
		float                              _lwDragPrevX = 0.0F, _lwDragVal = 0.0F;
	int                                _lwList = -1, _lwListScroll = 0, _lwListShown = 0;  // the open drop-down: its row, first option shown, how many fit
	std::string                        _lwListLabel;
	std::array<float, 4>               _lwListRect{};
	float                              _lwListRowH = 0;
		float                              _sideScroll = 0, _sideScrollMax = 0, _sideTop = 0, _sideBottom = 0;
		int                                _curvePoint = -1;
		int                                _curveClickPoint = -1;
		ULONGLONG                          _curveClickTime = 0;
		int                                _lwClickRow = -1, _lwClickLight = -1;
		float                              _lwClickX = 0, _lwClickY = 0;
		ULONGLONG                          _lwClickTime = 0;
		bool                               _lwKeyWas[5]{};

		// Alt+wheel = flight speed, Ctrl+wheel = look sensitivity (multipliers of the defaults; saved)
		double _flySpeed = 1.0, _lookSpeed = 1.0;
		bool   ModifierWheel(int dir);

		std::vector<hookshot::SceneActor> _sceneActors;
		std::vector<std::vector<hookshot::SceneActor>> _sceneUndo, _sceneRedo;
		std::vector<hookshot::SceneActor>              _sceneLastSnap;
		bool                                           _sceneSnapInit = false;
		// Set by anything that changes _sceneActors without the user asking (ground snap, eye hand-over,
		// pending joints placed, monster auto-reset, Save State load): the undo recorder takes the new list
		// as its baseline without pushing an undo step, then clears it.
		bool                                           _sceneAutoEdit = false;
		bool                                           _undoKeyDown = false, _redoKeyDown = false;
		void RecordSceneUndoIfChanged();
		bool UndoScene();
		bool RedoScene();
	std::unordered_map<std::uint64_t, std::uint64_t> _eyePending;  // characters whose eye sliders wait for what their new face does to the eyes (until this tick)
		bool _sceneEditing = false;
		std::uint64_t _nextSceneActor = 1;
		int _sceneActorSel = 0, _sceneAsset = 0;
		void AddSceneActor();
		void EditLivePlayer();
		// Editing the game's own characters (the Player entry, clicking an NPC / monster in the world) is switched off for 1.0:
		// buggy (the height slider sent Link 350 km up). Spawned characters only. Set true to bring it back.
		static constexpr bool kEditWorldCharacters = false;
		bool EditWorldCharacter(const hookshot::WorldCharacter& c);  // a monster / NPC / animal the game placed, edited like the player
		void DeleteSceneActor();
		void ResetSceneActorAnimation(int index, const char* why);
		void AutoResetMovedMonsters();
		struct MonsterMoveWatch { std::array<float, 3> position{}; float yaw = 0; std::uint64_t changedAt = 0; bool pending = false; };
		std::unordered_map<std::uint64_t, MonsterMoveWatch> _monsterMoves;
		bool _autoResetMonsters = true;  // a moved monster is spawned again where it now stands 0.6 s after the move (its animation from the start)
		bool _resetDarkLink = false;  // Dark Link too (`actor resetdarklink 1`): off, he seemed to turn invisible after each respawn (2026-11-30)
		// Advanced Settings > Build Pose Bank (PoseBankBuild.cpp): records the game's own poses into poses.pmbank on this install
		std::shared_ptr<struct PoseBankBuilder> _bankBuild;
		bool        PoseBankBuilding() const;
		std::string PoseBankBuildStatus() const;
		void        StartPoseBankBuild(const std::string& only = {});
		void        CancelPoseBankBuild(const char* why);
		void        UpdatePoseBankBuild();
		int _sceneAssetGroup = 0;
		std::optional<hookshot::SceneActor> _sceneSliderOrigin, _sceneSliderPreview;
		void BeginSceneDrag(float x, float y);
		void UpdateSceneDrag(float x, float y);
		void DrawSceneActors(ImDrawList* dl, float g) const;
		std::uint64_t SceneJointTarget() const;
		std::string   SceneJointLabel(std::size_t slot) const;  // a joint slot's name on the character being edited
		void          ResolvePendingJoints();                   // own-joint edits read by name, put in their slots once the rig is known
		bool StartSceneJointDrag(float x, float y);
		bool SceneJointHandleAt(float x, float y) const;  // a joint handle (or the selected joint's arrows / rings) under the pointer
		void UpdateSceneJointDrag(float x, float y);
		void DrawSceneJoints(ImDrawList* dl, float g, const PmCameraPose& camera) const;
		void ResetSceneJoint();
		bool _hidePlayer = false;
		bool _hideMonsters = false, _hideNpcs = false, _hideAnimals = false;  // Studio > Hide Monsters / NPCs / Animals
		void SendHideWorld() const;
		bool _sceneJointEditing = false;
		int _sceneJointTool = 1;  // Rotate by default (the user 2026-11-29)
		bool _sceneJointHandles = true;  // the skeleton and the rings on screen while editing joints (H, or the Joint Handles row)
		int _sceneJointSel = -1;
		struct SceneJointDrag
		{
			std::uint64_t actor;
			int joint;
			hookshot::SceneJointEdit start;
			float x, y;
			bool rotate;
			hookshot::SceneJointPoint point;
			int axis = -1;
			float axisX = 0, axisY = 0;
		};
		std::optional<SceneJointDrag> _sceneJointDrag;
		bool ProjectJointAxis(const PmCameraPose& camera, const hookshot::SceneJointPoint& point,
			int axis, float& x, float& y) const;
		bool ProjectJointRing(const PmCameraPose& camera, const hookshot::SceneJointPoint& point,
			int axis, std::array<std::array<float, 2>, 33>& ring) const;
		struct SceneDrag
		{
			hookshot::SceneActor start, preview;
			float x, y;
			bool turn, height;
		};
		std::optional<SceneDrag> _sceneDrag;
		// Putting a character on the ground a few frames after it was added or dropped: the depth probe's 8x8 grid is
		// moved round its feet (vkdepth::SetGridWindow), read back, and the lowest surface near it becomes its height.
		int                  _groundId = -1, _groundFrames = 0;
		std::array<float, 4> _groundWin{ 0, 0, 1, 1 };
		void RequestGround(int id) { _groundId = id, _groundFrames = 0; }
		// a new character whose feet weren't in view: tried again each second until they are (or 60 s pass)
		int                  _groundRetryId = -1;
		double               _groundRetryAt = 0, _groundRetryEnd = 0;
		void UpdateSceneGround();
		bool GroundNear(const PmCameraPose& camera, const float* grid, const std::array<float, 4>& win, double x, double y,
			double reachM, double& ground, int& samples) const;

		// Save states store camera settings and, for newer states, the placed lights in dist\states\<exe>.txt.
		struct SaveState
		{
			std::string                                      name;
			PmCameraPose                                     pose{};
			float                                            focusU = 0.5F, focusV = 0.5F;
			std::vector<std::pair<std::string, std::string>> cells;  // key -> option label (Camera and Shot tabs)
			std::optional<std::vector<WorldLight>>           lights;
			std::optional<std::vector<hookshot::SceneActor>> actors;
			std::optional<std::string>                       lutData;
			std::string                                      lutName;
			std::optional<std::array<int, 4>>                backdrop;  // color, style, distance, edge
			std::optional<std::array<float, 10>>             backdropWall;  // init, px, py, pz, yaw, w, h, hue, sat, val
			std::optional<std::vector<EditorMask>>           editorMasks;
			std::optional<std::array<float, 8>>              sceneFx;       // smoke, exp, sparks, fog, rain, depth, seed, hue
			std::optional<std::array<float, 7>>              sceneFxPlace;  // placed, px, py, pz, radius, fog saturation, fog brightness
			std::optional<std::vector<SceneFx>>              sceneFxObjs;   // the placed effects (newer states; older ones: the one smoke / explosion / sparks above)
			std::optional<std::array<float, 4>>              sceneWeather;  // snow, wind, lightning, storm clouds
			std::optional<bool>                              hidePlayer;
			std::optional<int>                               dayMinutes;  // the game's time of day (minutes since midnight)
			std::optional<int>                               hideWorld;  // Hide Monsters / NPCs / Animals bits
			float                                            ambient = 1.0F, contact = 0.0F, gain = 1.0F, bounce = 1.0F;
		};
		std::vector<SaveState> _states;
		int                    _stateSel = 0;
		bool                   _statesLoaded = false;
		std::filesystem::path  StateFile() const;
		void                   LoadStates();
		bool                   WriteStates();
		void                   SaveStateNow();
		void                   ApplyState(int i);
		void                   DeleteState(int i);

		struct CustomPose {
			std::string name;
			std::string sharedPoseKey;
			int         leftHand = 0, rightHand = 0;
			std::array<hookshot::SceneJointEdit, hookshot::kSceneJoints.size()> joints{};
			std::vector<std::pair<std::string, hookshot::SceneJointEdit>> own;  // the character's own joints, by name
		};
		std::vector<CustomPose> _customPoses;
		int                     _customPoseSel = 0;
		bool                    _customPosesLoaded = false;
		std::filesystem::path   CustomPoseFile() const;
		void                    LoadCustomPoses();
		bool                    WriteCustomPoses();
		void                    SaveCustomPoseNow();
		void                    ApplyCustomPose(int i);
		void                    DeleteCustomPose(int i);
		// saved expressions (the face cells of a Studio character), states\<exe>.faces.txt
		struct CustomFace {
			std::string name;
			std::string pack;        // the character it was made on: its own Expression index only applies to that character
			int         expression = 0, liveFace = 0;
			std::string sharedKey, bankKey;
			std::array<std::string, 3> partKey{};  // "" = as the Expression, "-" = the character's own default, else a bank key
			float       faceStrength = 1;
			std::array<float, 2> eyeClose{};
			std::array<float, 3> partStrength{ 1, 1, 1 };
			std::array<float, hookshot::kSceneFaceSliders> faceSlider{};
		};
		std::vector<CustomFace> _customFaces;
		int                     _customFaceSel = 0;
		bool                    _customFacesLoaded = false;
		int                     _movingTaps = 0;   // blur taps while the free camera moves (`movetaps <n>`, 0 = off; off by default since the user 2026-11-28)
		float                   _spinDeg = 0.0F;   // test: camera turn per present (`spin <deg>`)
		float                   _spinPitch = 0.0F; // test: camera tilt per present (`spin <deg> <pitch deg>`)
		int                     _frameTiming = 0;  // test: presents left to time (`frametimes <n>`)
		bool                    _keepFrameGen = false;  // test: `fgkeep 1` leaves the game's frame generation on with the camera up
		int                     _fgFilmOn = 1;  // (2026-12-01: On by default so DLSS/FSR Frame Gen stays active at 4K and the half-res film pass runs once per game frame before framegen)
		//          // Troubleshooting > Smooth Motion Off / On / Auto (test `fgfilm 0|1|2`): the film pass before frame generation while time runs
		bool                    _fgShotTest = false;    // test `fgshot 1`: that also during photos (a photo then shows frame generation's output)
		void                    LoadCustomFaces();
		bool                    WriteCustomFaces();
		void                    SaveCustomFaceNow();
		void                    ApplyCustomFace(int i);
		void                    DeleteCustomFace(int i);

		IDXGISwapChain*            _sc = nullptr;
		std::unique_ptr<IRenderer> _renderer;
		int                        _initAttempts = 0;
		bool                       _overlayReady = false;
		bool                       _imguiContext = false;
		HWND                       _hwnd = nullptr;
		WNDPROC                    _origWndProc = nullptr;
		std::uint32_t              _bbWidth = 0, _bbHeight = 0;
		std::uint32_t              _frameNo = 0;
		double                     _lastPresent = 0.0, _frameDt = 1.0 / 60.0, _prevPresent = 0.0;

		bool   _cameraOn = false;
		bool   _shotWithOverlay = false;
		bool   _panelOpen = false;
		bool   _focusPicking = false;
		bool   _hudHiddenByCamera = false;
		double _baseTimeScale = 1.0;
		bool   _slowMotion = false;
		int    _slowIndex = 1;
		int    _hotsampleIndex = 0, _lastHotsample = 1;
		bool   _escWasDown = false;

		// Vertical frames (9:16, 4:5, ...) rendered sideways: the adapter rolls the view 90 degrees so the frame's long
		// side uses the screen's width (full resolution instead of a narrow crop); the preview is turned back upright on
		// screen and photos are turned on the CPU. Logical ("frame") coordinates are always upright.
		struct ViewMap
		{
			bool  rot = false;
			float x = 0, y = 0, w = 1, h = 1;  // where the whole upright frame sits on screen (render pixels)
		};
		ViewMap                   _view;
		int                       _vertical = 0;  // 0 rotate (when the adapter can), 1 crop
		float                     _sentViewRoll = 0;
		std::vector<std::uint8_t> _rotBuf;
		[[nodiscard]] bool WantRotate() const;
		void               UpdateView();
		bool               GetViewCamera(PmCameraPose& cp) const;               // the camera as the upright frame sees it
		// The camera the picture on screen was drawn from: the requested camera reaches the screen a few presents later (the
		// game builds its frame from it, then it is drawn and presented), so screen effects placed in the world (storm
		// clouds, rain, snow) use the pose from `_shownLag` presents ago, or they run ahead of the picture while it turns.
		bool               GetShownCamera(PmCameraPose& cp) const;
		bool               GetFxCamera(PmCameraPose& cp) const;
		void               RecordShownCamera();
		std::array<PmCameraPose, 16> _poseHist{};
		std::array<bool, 16>         _poseHistOk{};
		unsigned                     _poseHistAt = 0;
		float                        _shownLag = 2.5F;  // presents; measured in the lab (Longshot, 720p): clouds led the picture by about 2.5 (`fxlag`)
		void               ToRender(float u, float v, float& ru, float& rv) const;  // frame (0..1) -> rendered image (0..1)
		float              TraceAtFocus() const;  // adapter ray trace, else the depth buffer (universal)
		double             DepthToMetres(float a_deviceDepth) const;
		// a frame from the renderer, turned upright when the view is rolled (photos, light meter)
		void               Upright(const std::uint8_t*& data, std::uint32_t& pitch, std::uint32_t& w, std::uint32_t& h);

		Hotsampler       _hotsample;
		ShutterSequencer _seq;
		Accumulator      _acc;
		CaptureJob       _job;
		FrameStats       _stats;
		int              _meterCountdown = 0;

		ComboCapture          _rebind;
		std::optional<Action> _rebindAction;

		// mouse: written by the window thread, read on the present thread
		mutable std::mutex      _mouseLock;
		std::vector<MouseEvent> _mouseEvents;
		float                   _mouseX = 0.0F, _mouseY = 0.0F;
		bool                    _rawMouse = false;  // the game uses raw input: take deltas and buttons from WM_INPUT
		float                   _mouseScaleX = 1.0F, _mouseScaleY = 1.0F;  // window pixels -> render pixels
		float                   _clientW = 1.0F, _clientH = 1.0F;

		// panel state (PhotoPanelScreen)
		std::vector<Tab>   _tabs;
		int                _activeTab = 0;
		int                _page = 0;
		int                _hovered = -1;
		bool               _clean = false;        // Clean View hides the entire photomode overlay while the camera stays up
		bool               _simple = true;        // (unused since the camera-mod panel came back; kept for the old simple-panel helpers below)
		std::vector<SimpleRow> _simpleRows;
		int                _simpleSel = 0, _simpleDrag = -1;
		std::vector<std::array<float, 4>> _simpleRect, _simpleBar;   // per visible row (screen px), from the last draw
		struct ChipHit { std::array<float, 4> r; int row, chip; };
		std::vector<ChipHit> _chipHits;
		float              _simplePanel[4]{};
		std::vector<int>   SimpleVisible() const;
		void               DrawSimple(ImDrawList* a_dl, float a_w, float a_h);
		bool               SimpleMouse(int a_type, float a_wheel, float a_mx, float a_my);
		void               SimpleKeys(const bool* a_edge);
		void               SimpleSet(int a_row, int a_option);
		void               SetActiveTab(int a_tab);
		// ---- LIGHT-PRESETS begin  (another worker replaces the bodies; the Simple panel only calls these two)
		// ---- LIGHT-PRESETS end
	public:
		static void LoadOverlayFont();   // a proportional UI font for the overlay (system Segoe UI, else ImGui's built-in)
	private:
		int                _openCell = -1;
		int                _openHover = 0, _openScroll = 0;
		float              _popup[4]{};
		std::vector<float> _tabX;
		float              _resetPage[4]{}, _resetAll[4]{}, _moreX[4]{}, _pageBtn[4]{}, _pagePrevBtn[4]{}, _prevTab[4]{}, _nextTab[4]{};
		mutable float      _shootBtn[3]{};  // the round shutter button in the middle of the panel: centre x, y, radius
		mutable float      _keysBtn[4]{};  // the KEYS button, top right
		struct HelpKeyHit { float r[4]{}; Action action{}; };
		mutable std::vector<HelpKeyHit> _helpHits;
		mutable float                   _helpBox[4]{}, _helpResetBtn[4]{}, _helpCloseBtn[4]{};
		bool                            HandleHelpMouse(const MouseEvent& e, float mx, float my);

		std::mutex         _toastLock;
		std::vector<Toast> _toasts;
		double             _dirtySince = -1.0;
		double             _now = 0.0;

		bool                               _depthStatsWanted = false;  // `depthstats` command
		// Studio lights (engine adapter, PM_CAP_STUDIO): real lights placed around the subject, each with a visible
		// rig that hides itself while a photo is taken (or always, with Rigs: Hidden).
		// Lights like Cyberpunk's photo mode (easy) with CharLi's range: each light is either ATTACHED to someone (a
		// character, or the subject at the focus point) and orbits them (angle / distance / height, aimed at their head,
		// moving and turning with them), or FREE-STANDING (stays where it was put). One-click
		// setups (built-in or saved to dist\setups) place whole lighting schemes around the chosen subject.
		struct StudioLight
		{
			PmStudioLight l{};
			std::string   attach = "@focus";  // "" free-standing; "@focus" the subject at the focus point; else a character's name
			double        angle = 45;    // degrees round the anchor from its front (@focus: from the camera); + = camera-left of a person facing the camera
			double        distM = 1.5;   // from the anchor, along the floor
			double        heightM = 0.4; // above the anchor's head
			bool          aim = true;    // point at the anchor's head; off: relYaw and l.pitch hold, turning with the person
			double        relYaw = 0;    // manual aim, relative to the anchor's front
			double        baseYaw = 1e9; // @focus: the camera yaw the orbit is measured from (set when placed or edited)
			float         hue = 0, sat = 0;  // a gel over the colour temperature (sat 0 = none)
		};
	public:  // (setup data is plain and used by file-scope helpers)
		struct SetupLight
		{
			int    type = 2;
			double angle = 45, distM = 1.5, heightM = 0.4;
			float  intensity = 400, kelvin = 5600, hue = 0, sat = 0, width = 60, height = 90, cone = 30, soft = 0.3F, haze = 0;
			int    shadows = 1;
			float  color[3]{ 1, 1, 1 };  // backdrops
			float  depth = 0;
		};
		// ---- WP-A lights (the Lights page block in CameraUi.cpp calls these) ----
		// One call applies preset `index` of LightPresetNames(): with an engine adapter that has real lights (CanStudio) the matching
		// engine setup, otherwise the screen-space rig. Returns false for a bad index.
		bool ApplyLightPreset(int index);
		static std::vector<std::string> LightPresetNames();
		int  LightCount() const { return _rig.count; }
		bool AddScreenLight(const sl::Light& l);   // false when 6 are used
		void RemoveScreenLight(int i);
		void ClearScreenLights();
		sl::Rig& Rig() { return _rig; }           // edit, then call RigChanged()
		void RigChanged() { ++_rigVersion; MarkDirty(); }
		struct StudioSetup
		{
			std::string             name;
			std::vector<SetupLight> lights;
		};

	private:
		std::vector<StudioLight>  _sLights;
		std::vector<PmStudioLight> _sSent;      // what the adapter has, per id
		int                       _sSel = 0;     // the light the cells edit
		int                       _sAddType = 2; // the type Add makes (softbox)
		int                       _sSetup = 0;   // the setup the Setup cell shows
		std::string               _sSubject = "@player";  // who setups and new lights attach to ("@player" = the first character)
		std::vector<StudioSetup>  _sUserSetups;  // loaded from dist\setups
		bool                      _sRigs = true; // stands and housings visible while setting up
		bool                      _sRigsAuto = true;  // ... but never in a photo
		bool                      _sRigsSent = true;
		static const std::vector<std::string>& StudioTypes();
		static const std::vector<std::string>& StudioPlaces();
		static const std::vector<StudioSetup>& BuiltInSetups();
		std::vector<const StudioSetup*> AllSetups() const;
		StudioLight* SelLight() { return _sSel >= 0 && _sSel < static_cast<int>(_sLights.size()) ? &_sLights[static_cast<std::size_t>(_sSel)] : nullptr; }
		bool         StudioSubject(double out[3], double& floorZ, PmCameraPose& cam) const;  // the subject at the focus point
		std::vector<std::string> AnchorNames() const;  // characters lights can attach to now
		std::string  ResolveSubject() const;           // _sSubject with "@player" made a name (or "@focus")
		bool         AnchorOf(StudioLight& s, double head[3], double& front, double& floorZ, double& upm) const;
		void         StudioAdd(int type);
		void         StudioAddProp();
		void         StudioPlace(StudioLight& s, bool rebase = false);  // attached: to its orbit place (rebase: @focus re-measures from the camera)
		void         StudioOrbitFromPosition(StudioLight& s);           // attached: the orbit that gives its current position / direction
		void         StudioSetAttach(StudioLight& s, const std::string& attach);
		void         StudioGel(StudioLight& s);                         // colour from hue / saturation
		void         StudioHere(StudioLight& s);    // move to the camera, shining where it looks (free-standing)
		void         StudioDelete();
		void         StudioSync();                  // each frame: attached lights follow, then send what changed
		void         ApplySetup(const StudioSetup& su);
		void         SaveSetup();
		void         LoadSetups();
		// Blender-style editing on the Studio page: G grab, R rotate, then X / Y / Z to lock an axis (G Z raises and
		// lowers), Shift for fine moves; click or Enter keeps it, right-click or Esc puts it back. Delete removes it.
		struct BlenderXform
		{
			int         mode = 0;   // 0 none, 1 grab, 2 rotate
			int         axis = -1;  // -1 free (grab: the plane facing the camera; rotate: turn), 0 X, 1 Y, 2 Z
			int         light = -1;
			float       mx0 = 0, my0 = 0;
			StudioLight orig{};
		};
		BlenderXform              _bx;
		std::array<bool, 9>       _bxKeyWas{};
		bool                      _backdropTabOpen = false;  // the Studio list's Backdrop tab is open: its gizmo shows
		bool BackdropGizmo() const { return _backdrop > 0 && _backdropWallInit && (_backdropTabOpen || _studioPropDrag == 1); }
		int                       _studioPick = 0;  // what was last clicked on the Studio page: 0 a character / item, 1 the backdrop, 2 an effect
		void                      StudioKeys();
		void                      UpdateBlenderXform(float mx, float my);
		void                      EndBlenderXform(bool keep);
		[[nodiscard]] const std::string& ActiveTabName() const;
		[[nodiscard]] bool OnStudioPage() const;  // Lights or Props: markers, G / R keys and click-select belong to the studio items
		// Pose page: the characters near the camera, clickable on screen
		int                       _charHover = -1;
		struct CharMark
		{
			int         index;
			float       x, y;
			std::string name;
		};
		std::vector<CharMark>     _charMarks;          // projected heads, for drawing and clicking
		double                    _posePickAt = -1;    // a clicked character: ask for its poses once the focus trace has hit it
		int                       _charOff[4]{};       // the pose target moved: cm right / away / up (as the camera saw it), degrees turned
		void                      UpdateCharacterHover(float mx, float my);
		void                      PickCharacterAt(float x, float y);
		void                      DrawEditHints(ImDrawList* a_dl, float a_g) const;
		// On-screen editing while the panel is open: drag a light's ring to move it over the floor (Shift: up / down), drag
		// the handle at the end of its beam to turn it; the wheel over a light turns it (Shift: tilts).
		struct StudioDrag
		{
			int    mode = 0;     // 0 none, 1 move, 2 turn
			int    light = -1;
			bool   vertical = false;
			bool   havePrev = false;
			double prev[3]{};    // the pointer's point on the drag plane last frame
			double anchor[3]{};  // a point the drag plane goes through, fixed while it is in use (a plane that moved with the
			                     // light would run away with it)
			double depth = 0;    // turn: distance along the view of the plane the beam end follows
		};
		StudioDrag _sDrag;
		bool       _sMarkers = true;      // the on-screen rings, beams and handles (Light Lines)
		bool       _helpOpen = false;     // the hotkey list (Help)
		void       DrawHelp(ImDrawList* dl, float w, float h) const;
		int        _sHover = -1;          // the light under the pointer
		bool       _sHoverHandle = false; // ... its beam handle rather than its ring
		bool ViewProject(const PmCameraPose& vc, double x, double y, double z, float& sx, float& sy) const;  // vc: GetViewCamera
		bool MouseRay(const PmCameraPose& vc, float mx, float my, double dir[3]) const;  // from vc.position
		bool StudioMarkerAt(const PmCameraPose& vc, std::size_t i, float& sx, float& sy, float& ex, float& ey, bool& beam) const;
		void UpdateStudioDrag(float mx, float my);
		void StudioWheel(int light, int dir, bool tilt);

		// PM_SELFTEST=1 in the game's environment (set by pm_testhost)
		bool _selftest = false;
		int  _selftestFrames = 0;
		int  _selftestStage = 0;
		bool _selftestDof = false;      // PM_SELFTEST=dof:<aperture index>:<focus index>: one DOF photo vs a reference
		int  _selftestAperture = 0, _selftestFocus = 6;
		bool _selftestNeutral = false;
		bool _selftestBlur = false;
		bool _selftestStudio = false;
		bool   _selftestHotsample = false;
		double _nextAdapterScan = 0;
		float  _sentHfov = -1.0F;  // last lens FOV sent to the adapter
		bool   _afNotifyPending = false;  // a focus point was picked; say its traced distance when it arrives
		double _afProbeAfter = 0, _afProbeUntil = 0;
		// film recipe (logic/FilmRecipes): index into film::Recipes(), strength in percent; the baked LUT for the renderer
		int                       _recipe = 0;
		int                       _recipeStrength = 100;
		film::Adjustments         _gradeAdjustments;
		std::optional<film::Lut3D> _importedLut;
		std::array<float, 9>      _lutMaskProjection{};
		std::string               _importedLutData;
		std::string               _importedLutName;
		void                      SetImportedLut(std::optional<film::Lut3D> cube, std::string name = {}, std::string data = {});
		std::atomic<bool>         _recipeDialogOpen{ false };
		std::mutex                _recipeImportLock;
		std::filesystem::path     _recipeImport;
		void                      OpenRecipeDialog(bool exporting);
		IniFile                   MakeRecipeFile() const;
		void                      ApplyRecipeImport();
		void                      LoadRecipeFile(const std::filesystem::path& path);
		int                       _lutKey = -1;
		std::vector<std::uint8_t> _lutData;
		std::uint64_t             _lutVersion = 0;
		// poses (engine adapter): the target's animations, one held at a point of its length
		int                      _poseTarget = 0;  // 0 player, 1 character at the focus point
		int                      _poseIndex = -1;  // -1: the character's own animation
		int                      _posePos = 0;     // percent of the animation
		bool                     _posesPending = false;
		std::vector<std::string> _poseNames;
		std::string              _poseTargetName;
		void                     RequestPoses();
		void                     ApplyPose();
		// custom poses: bone rotations on top of the base pose, saved as text files in dist/poses/<character>/
		bool                                         _boneEdit = false;
		bool                                         _bonesPending = false;
		std::vector<std::string>                     _boneNames;  // all bones of the edited character
		std::vector<int>                             _boneKeys;   // the ones offered in the UI (body, not twist/IK/face)
		int                                          _boneSel = 0;  // index into _boneKeys
		std::map<std::string, std::array<float, 3>>  _boneOffsets;  // bone -> pitch, yaw, roll degrees
		int                                          _savedPoseIndex = 0;
		void                                         SetBoneEdit(bool on);
		void                                         SendBoneOffsets();
		void                                         SetBoneOffset(const std::string& bone, int axis, float deg);
		std::filesystem::path                        PoseDir() const;
		std::vector<std::filesystem::path>           SavedPoses() const;
		std::string                                  SavePose(std::string name);
		// scene presets (ScenePreset.cpp): camera cells + studio lights / props + pose, per game, in distscenes<game>
		std::filesystem::path                        SceneDir() const;
		std::vector<std::filesystem::path>           SavedScenes() const;
		void                                         SaveScene();
		void                                         LoadScene(const std::filesystem::path& file);
		void                                         DeleteScene();
		int                                          _sceneIndex = 0;
		int                                          _sliderCell = -1;  // a value slider being dragged with the mouse
		std::vector<Cell*>                           TabCells(int a_tab) const;  // the cells of a page that are shown
		bool                                         LoadPose(const std::filesystem::path& file);
		[[nodiscard]] const std::string*             SelectedBone() const;
		// Pose Mode (Blender-like): the skeleton drawn over the character; click a joint, drag to rotate it
		bool                                 _poseMode = false;
		bool                                 _bonesTracked = false;
		std::vector<int>                     _jointParentKey;  // per _boneKeys entry: index of its nearest key ancestor, -1 none
		std::vector<std::array<float, 3>>    _jointScreen;     // per _boneKeys entry: x, y, valid (render pixels)
		int                                  _hoverJoint = -1;   // index into _boneKeys
		bool                                 _dragging = false;
		float                                _dragX = 0, _dragY = 0;
		std::vector<int>                     _jointDetailOf;  // per _boneKeys entry: -1 main joint, else the key it belongs to (fingers -> hand, jaw/eyes -> head)
		int                                  _gizmoAxis = -1;   // ring being dragged: 0 X red, 1 Y green, 2 Z blue, 3 view white
		double                               _gizmoTheta = 0;   // where on the ring it was grabbed (radians)
		std::array<std::vector<std::array<float, 2>>, 4> _gizmoRings;  // the selected joint's rings on screen (for drawing and grabbing)
		std::array<int, 4>                               _gizmoHandle{ -1, -1, -1, -1 };  // per ring: the vertex its grab handle sits on
		struct GizmoFrame
		{
			bool                  ok = false;
			std::array<double, 3> c{}, axis[3]{};
			double                r = 0;  // ring radius, world units
		} _gizmo;
		[[nodiscard]] bool JointVisible(int key) const;  // detail joints only around their selected owner
		bool               GizmoHit(float mx, float my);  // grab a ring of the selected joint
		void               UpdateGizmo(float w, float h);
		// face shapes (morph targets)
		std::vector<std::string>     _morphNames;
		std::map<std::string, float> _morphs;  // shape -> weight 0..1
		int                          _morphSel = 0;
		void                         SetMorph(const std::string& name, float w);
		// expression presets: FACS shape names (left/right shapes listed once with "_?" = both sides)
		struct FaceExpression
		{
			const char*                                          name;
			std::vector<std::pair<const char*, float>> shapes;
		};
		static const std::vector<FaceExpression>& FaceExpressions();
		int                                       _expression = 0;
		void                                      ApplyExpression(int i);
		void                                 SetPoseMode(bool on);
		void                                 UpdatePoseMode(float w, float h);
		void                                 TurnJoint(int key, int axis, float deg);  // axis 0 view, 1 camera up, 2 camera right
		void                                 DrawSkeleton(ImDrawList* dl, float g) const;
		void                                 DrawStudioMarkers(ImDrawList* dl, float w, float h, float g) const;  // where the lights are, while setting up
		double _selftestT0 = 0.0;   // PM_SELFTEST=studio: plain, backdrop, backdrop + lights     // PM_SELFTEST=blur: the same moving scene at 1/1000 and 1/4 s  // exposure 1, no grain/tint: only the blur differs from the reference

		// pm_autotest.txt next to pm_core.dll: a hands-free test inside a real game (no input needed)
		void   RunAutoTest();
		void   RunCommands();  // pm_command.txt next to pm_core.dll: scripted control for directed tests
		double _nextCommandPoll = 0;
		bool   _autotest = false;
		int    _autoStage = 0;
		double _autoReadyAt = 0.0, _autoNext = 0.0, _autoPoll = 0.0;
	};

	double NowSeconds();
	std::array<float, 3> LightColor(int a_index);
}
