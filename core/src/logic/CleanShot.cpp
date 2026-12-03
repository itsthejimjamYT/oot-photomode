#include "CleanShot.h"

#include <algorithm>

namespace pm
{
	int CleanShotFrames(int i) { return kCleanShotFrames[static_cast<std::size_t>(std::clamp(i, 0, static_cast<int>(kCleanShotFrames.size()) - 1))]; }

	FramePlanOut PlanFrames(const FramePlanIn& in)
	{
		FramePlanOut out;
		const bool clean = in.clean >= 2;
		const int  base = std::max(1, in.samples);
		out.frames = std::max(base, clean ? in.clean : 1);
		// time moves across the exposure only for motion blur; Clean Shot alone is the frozen-time case
		out.timeStep = in.canStep && in.shutterBlur && base > 1 && (!clean || in.motionSamples > 1);
		out.stepTime = in.canStep && base > 1;  // (as before: the sequencer paces its frames like time steps)
		out.jitter = clean && in.jitterAvailable;
		out.wantFreeze = out.stepTime || clean;
		if (out.stepTime) {
			out.settle = std::max(0, in.settle);
			if (out.jitter) out.settle = std::max(out.settle, 2);
		} else if (clean) {
			out.settle = out.jitter ? std::max(2, in.settle) : 1;  // a fresh game frame each time (offset takes ~2 frames to show)
		}
		if (!in.canStep && !clean) out.settle = 0;  // live frames: every frame counts
		return out;
	}

	void HaltonJitter(int k, double& x, double& y)
	{
		auto halton = [](int index, int base) {
			double f = 1.0, r = 0.0;
			for (int i = index; i > 0; i /= base) {
				f /= base;
				r += f * (i % base);
			}
			return r;
		};
		k = std::max(0, k);
		x = halton(k + 1, 2) - 0.5;
		y = halton(k + 1, 3) - 0.5;
	}

	double JitterWeight(double x, double y, double r)
	{
		if (r <= 0) return 1.0;
		const double s = r * 1.25;  // (never quite zero at the edge of the spread)
		return std::max(0.0, 1.0 - std::abs(x) / s) * std::max(0.0, 1.0 - std::abs(y) / s);
	}

	double ChangedShare(const unsigned char* a, const unsigned char* b, int n, int threshold)
	{
		if (n <= 0) return 1.0;
		int changed = 0;
		for (int i = 0; i < n; ++i)
			if (std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])) > threshold) ++changed;
		return static_cast<double>(changed) / n;
	}

	void ShootFlow::Start(const ShootPlan& a_plan)
	{
		_plan = a_plan;
		_stage = ShootStage::Prep;
		_wait = std::max(0, _plan.prepFrames);
		_stageFrames = 0;
		_abort = false;
	}

	void ShootFlow::Launch(ShootCommand& cmd)
	{
		_stage = ShootStage::Capture;
		_stageFrames = 0;
		if (_plan.tiled) cmd.startTiled = true;
		else cmd.startCapture = true;
	}

	void ShootFlow::Finish(ShootCommand& cmd, bool failed)
	{
		cmd.restore = true;
		cmd.failed = failed;
		_stage = ShootStage::Idle;
	}

	ShootCommand ShootFlow::OnFrame(const ShootInput& in)
	{
		ShootCommand cmd;
		if (_stage == ShootStage::Idle) return cmd;
		if (_abort || in.failed) {
			Finish(cmd, true);
			return cmd;
		}
		++_stageFrames;
		switch (_stage) {
		case ShootStage::Prep:
			if (_wait > 0) {
				--_wait;
				break;
			}
			if (_plan.probe) {
				_stage = ShootStage::Probe;
				_stageFrames = 0;
				cmd.startProbe = true;
			} else if (_plan.resize && !_plan.tiled) {
				_stage = ShootStage::Resize;
				_stageFrames = 0;
				cmd.startResize = true;
			} else {
				Launch(cmd);
			}
			break;
		case ShootStage::Probe:
			if (in.probeDone || _stageFrames > _plan.probeTimeoutFrames) {
				_plan.probe = false;
				_stage = ShootStage::Prep;
				_wait = 3;  // (a freeze decided now needs a few frames to show)
				cmd.probeFinished = true;
			}
			break;
		case ShootStage::Resize:
			if (in.resizeStalled) {
				cmd.undoResize = true;
				_plan.tiled = _plan.tileFallback;
				_stage = ShootStage::Settle;
				_wait = 20;  // the window shrinks back
			} else if (in.resizeFailed) {
				Launch(cmd);  // not possible (video memory): shoot at the screen size
			} else if (in.resizeReady) {
				_stage = ShootStage::Settle;
				_wait = std::max(0, _plan.settleFrames);
			} else if (_stageFrames > _plan.resizeTimeoutFrames) {
				Finish(cmd, true);
			}
			break;
		case ShootStage::Settle:
			if (_wait > 0) --_wait;
			else Launch(cmd);
			break;
		case ShootStage::Capture:
			if (!in.busy) Finish(cmd, false);  // done (a one-frame capture is over before the next frame; a start that failed has told the user already)
			break;
		case ShootStage::Idle:
			break;
		}
		return cmd;
	}
}
