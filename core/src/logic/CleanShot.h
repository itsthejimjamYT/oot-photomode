#pragma once
// Clean Shot: a photo is the average of N frames taken with game time FROZEN, so the game's own temporal jitter, dither and
// hair/foliage noise average out (a "realistic long exposure" without motion). Where the free camera's shader patch is
// in, every frame also gets its own sub-pixel offset (Halton sequence) so edges are truly supersampled.
//
// This file holds the pure logic (no game, no renderer), so it is unit tested:
//  - PlanFrames: how many frames one photo takes and how they are paced, from Clean Shot, the shutter's motion blur and
//    depth-of-field aperture samples (the existing ShutterSequencer then runs the plan: nothing else is added to it)
//  - HaltonJitter: the per-frame sub-pixel offsets
//  - ShootFlow: the one-press Shoot chain (prepare -> resize -> settle -> capture -> restore) that ALWAYS ends in a restore
#include <array>

namespace pm
{
	inline constexpr std::array<int, 5> kCleanShotFrames{ 0, 8, 16, 32, 64 };  // 0 = off
	inline constexpr int                kCleanShotDefault = 2;                  // 16 frames

	[[nodiscard]] int CleanShotFrames(int a_index);  // frames for a kCleanShotFrames index (out of range: clamped)

	struct FramePlanIn
	{
		int  samples = 1;         // frames the shutter / aperture asks for (motion blur sub-frames, bokeh samples)
		int  motionSamples = 1;   // the part of that which is motion blur: > 1 means game time must move across the exposure
		bool canStep = false;     // game time can be frozen and stepped
		bool shutterBlur = true;  // Motion Blur setting on
		int  clean = 0;           // Clean Shot frames (< 2: off)
		bool jitterAvailable = false;  // the universal camera's shader patch can offset the picture
		int  settle = 2;          // the user's Settle setting (frames after a step / offset before capturing)
	};

	struct FramePlanOut
	{
		int  frames = 1;          // frames averaged into the photo
		bool stepTime = false;    // the sequencer steps and waits between frames (time stepping)
		bool timeStep = false;    // game time really advances between frames (motion blur)
		bool wantFreeze = false;  // hold game time while shooting
		bool jitter = false;      // give each frame its own sub-pixel offset
		int  settle = 0;          // frames to wait before each capture
	};

	[[nodiscard]] FramePlanOut PlanFrames(const FramePlanIn& a_in);

	// Offset of frame k (0-based) as a fraction of a pixel, each in (-0.5, 0.5): Halton bases 2 and 3.
	void HaltonJitter(int a_k, double& a_x, double& a_y);

	// Tent weight for a frame offset by (x, y) pixels when the offsets spread over +-radius: frames near the pixel centre count
	// more, so the average is sharper than a flat box of the same spread.
	[[nodiscard]] double JitterWeight(double a_x, double a_y, double a_radius);

	// Is the picture standing still? Two coarse luma grids (a_cells values 0..255 each) of frames a few frames apart:
	// the share of cells that changed by more than a_threshold. A paused game under TAA/DLSS jitter changes almost nowhere.
	[[nodiscard]] double ChangedShare(const unsigned char* a_a, const unsigned char* a_b, int a_cells, int a_threshold = 4);
	inline constexpr int    kProbeW = 64, kProbeH = 36;
	inline constexpr double kProbeSeconds = 0.3;  // time between the two grids (a paused game only shows TAA/DLSS noise)
	inline constexpr int    kProbeLevel = 4;      // a cell counts as changed above this many levels
	inline constexpr double kStaticShare = 0.0005;  // below this share (about one cell) the game counts as paused: a frozen game shows 0.0000, a quiet running scene 0.001-0.016

	// ---- the one-press Shoot ---------------------------------------------------------------------------------
	enum class ShootStage { Idle, Prep, Probe, Resize, Settle, Capture };

	struct ShootPlan
	{
		bool resize = false;   // render bigger (Photo Size) before the shot
		bool tiled = false;    // a tiled shot instead
		bool tileFallback = false;  // a resize that does not take falls back to a tiled shot (else: shoot at the screen size)
		bool probe = false;    // first look whether the game is already paused (its own photo mode) before deciding to freeze it
		int  probeTimeoutFrames = 180;
		int  stallFrames = 0;  // (unused by the logic: Photomode decides "did not grow" in wall time and reports resizeStalled)
		int  prepFrames = 3;   // frames for hidden HUD / light rigs to leave the picture
		int  settleFrames = 45;       // frames at the final size before the first capture (temporal effects settle)
		int  resizeTimeoutFrames = 3600;  // give up (and restore) when the size isn't reached
	};

	struct ShootInput
	{
		bool resizeReady = false;   // the new size is in place
		bool resizeFailed = false;  // the size is not possible: shoot at what we have
		bool busy = false;          // the sequencer or tiled shot is working
		bool failed = false;        // something went wrong: restore now
		bool probeDone = false;     // two frames were compared
		bool resizeStalled = false; // the back buffer did not grow after the resize was asked for
	};

	struct ShootCommand
	{
		bool startResize = false;
		bool startProbe = false;
		bool probeFinished = false;  // leaving the probe (done or timed out): Photomode freezes the game if it was not static
		bool undoResize = false;     // the resize did not take: put the window back (then tiles or the screen size follow)
		bool startCapture = false;
		bool startTiled = false;
		bool restore = false;   // put everything back (window size, HUD, rigs, freeze, jitter)
		bool failed = false;    // the chain ended because of a failure / abort
	};

	class ShootFlow
	{
	public:
		void               Start(const ShootPlan& a_plan);
		void               Abort() { _abort = true; }
		[[nodiscard]] bool Active() const { return _stage != ShootStage::Idle; }
		[[nodiscard]] ShootStage Stage() const { return _stage; }

		// once per presented frame
		ShootCommand OnFrame(const ShootInput& a_in);

	private:
		void Launch(ShootCommand& a_cmd);
		void Finish(ShootCommand& a_cmd, bool a_failed);

		ShootPlan  _plan{};
		ShootStage _stage = ShootStage::Idle;
		int        _wait = 0;
		int        _stageFrames = 0;
		bool       _abort = false;
	};
}
