#pragma once
// Universal free camera for D3D11 games without an adapter (beta). Every vertex shader the game creates is patched
// (DxbcPatch.h) so its clip-space output position goes through one extra affine transform read from VS constant
// buffer slot 13: the camera move, expressed in the original camera's view space and re-projected with an estimate
// of the game's projection (FOV + aspect; w = view depth). The buffer is bound only while the game draws into its
// scene depth buffer (Depth.cpp's candidate), so shadow maps, post-processing and the UI (no depth / other targets)
// stay put; screen-space draws with w == 1 are kept too. Unbound = zeros = the original image.
//
// Nothing is hooked until it's switched on. Shaders are patched as they are created, so for the whole scene the
// game must start with it on: env PM_UCAM=1, or [universal] universal_camera.<exe> = On in photomode.ini (the Rig
// page toggle saves that) and inject early (`photomode.exe <exe> --wait` or `--launch`).
#include <string>

struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11DepthStencilView;
struct IDXGISwapChain;
struct PmCameraPose;

namespace pm::ucam
{
	void Install(ID3D11DeviceContext* a_dummyCtx);  // from hooks::Install: remembers the functions; hooks now only if on at startup
	bool Enable(bool a_on);                        // hooks on first use
	[[nodiscard]] bool Enabled();

	// The free camera (Adapter routes PM_CAP_FREECAM / CAMERA_READ / CAMERA_WRITE here when no adapter has them).
	// World frame: the game's camera at the time is the origin, looking along +X, Z up; units = the game's view units.
	void               SetFloating(bool a_on);
	[[nodiscard]] bool Floating();
	bool               GetPose(PmCameraPose& a_out);
	void               SetPose(const PmCameraPose& a_pose);

	// Tiled shots: the view becomes tile (ix, iy) of an n x n grid of the frame, magnified to fill the screen (n <= 1: off).
	// Works whenever the camera's shader patch is in (not only while floating).
	[[nodiscard]] bool CanTile();
	void               SetTile(int a_n, int a_ix, int a_iy);
	[[nodiscard]] bool CanJitter();  // the shader patch is in on D3D11, D3D12 or Vulkan: a sub-pixel offset can be applied
	void               SetZoom(double a_zoom);
	// Clean Shot: a sub-pixel offset of the whole picture in NDC units (2 * pixels / screen size); (0, 0) = off
	void               SetJitter(double a_ndcX, double a_ndcY);
	void               SetMenuKeys(bool a_on);  // the photo mode menu is open: the arrow keys are its, not the look's  // >= 1: the floating view magnified about its centre (the lens zooming in)
	void MouseLook(float a_dx, float a_dy);  // raw mouse counts while floating (0.1 degree per count)
	[[nodiscard]] bool ScopeAny();           // `ucam scope any`: every depth-tested draw moves (shared with UniversalCamera12)
	void OnPresent(IDXGISwapChain* a_sc);  // D3D11 frames: updates the constant buffer, flies with WASD/QE/arrows or a gamepad
	void OnSetRenderTargets11(ID3D11DeviceContext* a_ctx, unsigned a_n, ID3D11RenderTargetView* const* a_rtvs, ID3D11DepthStencilView* a_dsv);

	// `ucam on|off`, `ucam move <fwd> <right> <up>` (metres), `ucam turn <yaw> <pitch> [roll]`, `ucam reset`,
	// `ucam fov <horizontal deg>`, `ucam upm <units per metre>`, `ucam guard on|off`, `ucam scope depth|any`, `ucam status`
	void Command(const std::string& a_args);

	// for the Vulkan side (UniversalCameraVk.cpp), which shares the pose, fly input and commands
	[[nodiscard]] bool WantedAtStartup();  // env PM_UCAM=1 or the ini toggle; safe before Install
	[[nodiscard]] bool MovingNow();        // on and floating
	void               TickVk(unsigned a_w, unsigned a_h);  // once per Vulkan present: aspect + fly input
	// the six vec4 rows (D, c, guard) for the current pose; a_reversed 0/1 (-1 = Depth.cpp's), a_yDown = Vulkan clip y
	void BuildRows(float a_rows[6][4], int a_reversed, bool a_yDown);
}
