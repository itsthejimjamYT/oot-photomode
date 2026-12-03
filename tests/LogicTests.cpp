// Offline tests for the game-independent logic (no game, no GPU needed).
#include "CameraMath.h"
#include "CameraModel.h"
#include "FilmRecipes.h"
#include "Hotkeys.h"
#include "Meter.h"
#include "Ini.h"
#include "Keys.h"
#include "SceneFile.h"
#include "ScreenLights.h"
#include "Shutter.h"
#include "CleanShot.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <set>
#include <sstream>

namespace
{
	int g_failed = 0;
	int g_passed = 0;

#define CHECK(cond)                                                              \
	do {                                                                         \
		if (cond) {                                                              \
			++g_passed;                                                          \
		} else {                                                                 \
			++g_failed;                                                          \
			std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);          \
		}                                                                        \
	} while (0)

	bool Near(double a, double b, double eps = 1e-3) { return std::abs(a - b) < eps; }

	struct FakeKeys : pm::IKeyState
	{
		std::set<std::uint16_t> down;
		bool IsDown(std::uint16_t vk) const override { return down.contains(vk); }
	};

	void TestKeys()
	{
		using namespace pm;
		auto c = ParseCombo("Ctrl+Shift+F8");
		CHECK(c && c->vk == 0x77 && c->ctrl && c->shift && !c->alt);
		CHECK(c && FormatCombo(*c) == "Ctrl+Shift+F8");
		CHECK(ParseCombo(" control + pageup ") == (KeyCombo{ 0x21, true, false, false }));
		CHECK(ParseCombo("None") && ParseCombo("None")->empty());
		CHECK(ParseCombo("") && ParseCombo("")->empty());
		CHECK(!ParseCombo("Ctrl"));        // no main key
		CHECK(!ParseCombo("F8+Ctrl"));     // main key must be last
		CHECK(!ParseCombo("Ctrl+Banana"));
		CHECK(!ParseCombo("Escape"));      // reserved for cancelling a rebind
		CHECK(!ParseCombo("Ctrl++F2"));
		// every bindable key round-trips
		for (const auto& k : AllKeys()) {
			if (!IsBindableKey(k.vk)) continue;
			const KeyCombo kc{ k.vk, true, false, true };
			CHECK(ParseCombo(FormatCombo(kc)) == kc);
		}
	}

	void TestIni()
	{
		pm::IniFile ini;
		ini.Parse("; comment\r\n[hotkeys]\r\nfreeze = F2\r\n\r\n[camera]\r\nfocal_mm = 35\r\n");
		CHECK(ini.GetString("HOTKEYS", "Freeze", "") == "F2");
		CHECK(ini.GetDouble("camera", "focal_mm", 0) == 35.0);
		CHECK(ini.GetInt("camera", "missing", 7) == 7);
		ini.Set("hotkeys", "freeze", "Ctrl+F2");
		ini.Set("hotkeys", "photo", "F8");
		ini.Set("new", "x", "1");
		const auto s = ini.Serialize();
		CHECK(s.find("; comment") == 0);
		CHECK(s.find("freeze = Ctrl+F2") != std::string::npos);
		CHECK(s.find("photo = F8") < s.find("[camera]"));  // inserted inside its section
		CHECK(s.find("[new]\r\nx = 1") != std::string::npos);
		pm::IniFile over;
		over.Parse("[camera]\nfocal_mm = 85\n");
		ini.Overlay(over);
		CHECK(ini.GetDouble("camera", "focal_mm", 0) == 85.0);
		CHECK(ini.GetBool("x", "y", true));      // missing -> default
		CHECK(ini.GetBool("new", "x", false));   // "1" -> true
	}

	void TestHotkeys()
	{
		using namespace pm;
		Hotkeys hk;
		CHECK(hk.Get(Action::ToggleFreeze) == *ParseCombo("X"));
		CHECK(hk.Conflicts().empty());  // defaults never clash

		FakeKeys keys;
		double   t = 0;
		CHECK(hk.Poll(keys, t).empty());
		keys.down = { 0x58 };  // X
		auto fired = hk.Poll(keys, t += 0.016);
		CHECK(fired.size() == 1 && fired[0] == Action::ToggleFreeze);
		CHECK(hk.Poll(keys, t += 0.5).empty());  // held, not a repeating action
		keys.down = {};
		hk.Poll(keys, t += 0.016);

		// Ctrl+F8 fires only hotsample, not the plain F8 shoot
		keys.down = { kVkControl, 0x77 };
		fired = hk.Poll(keys, t += 0.016);
		CHECK(fired.size() == 1 && fired[0] == Action::Hotsample);
		CHECK(GetActionInfo(Action::TogglePanel).cameraOnly && !GetActionInfo(Action::TakePhoto).cameraOnly);
		keys.down = {};
		hk.Poll(keys, t += 0.016);

		// repeating action: fires on press, then after the repeat delay
		keys.down = { kVkControl, 0x21 };  // Ctrl+PageUp
		CHECK(hk.Poll(keys, t += 0.016).size() == 1);
		CHECK(hk.Poll(keys, t += 0.1).empty());
		CHECK(hk.Poll(keys, t += Hotkeys::kRepeatDelay).size() == 1);
		keys.down = {};
		hk.Poll(keys, t += 0.016);

		// rebinding + conflicts + save/load round trip
		hk.Set(Action::TakePhoto, *ParseCombo("X"));
		const auto conf = hk.Conflicts();
		CHECK(conf.size() == 1 && conf[0].first == Action::TakePhoto && conf[0].second == Action::ToggleFreeze);
		hk.Set(Action::TakePhoto, *ParseCombo("Alt+P"));
		hk.Set(Action::Hotsample, {});
		IniFile ini;
		hk.Save(ini);
		Hotkeys hk2;
		std::vector<std::string> errors;
		IniFile bad;
		bad.Parse("[hotkeys]\nfreeze = Ctrl+Nope\n");
		hk2.Load(ini, &errors);
		hk2.Load(bad, &errors);
		CHECK(hk2.Get(Action::TakePhoto) == *ParseCombo("Alt+P"));
		CHECK(hk2.Get(Action::Hotsample).empty());
		CHECK(hk2.Get(Action::ToggleFreeze) == *ParseCombo("X"));  // bad entry kept the old binding
		CHECK(errors.size() == 1);

		// every action id is unique and resolvable
		for (int i = 0; i < kActionCount; ++i) {
			CHECK(ActionFromId(GetActionInfo(static_cast<Action>(i)).id) == static_cast<Action>(i));
		}
	}

	void TestCapture()
	{
		using namespace pm;
		FakeKeys     keys;
		ComboCapture cap;
		keys.down = { 0x0D };  // Enter still held from clicking "rebind"
		cap.Begin();
		CHECK(cap.Poll(keys) == ComboCapture::Result::Pending);
		keys.down = {};
		CHECK(cap.Poll(keys) == ComboCapture::Result::Pending);
		keys.down = { kVkControl };  // modifier alone doesn't finish
		CHECK(cap.Poll(keys) == ComboCapture::Result::Pending);
		keys.down = { kVkControl, 0x4B };  // Ctrl+K
		CHECK(cap.Poll(keys) == ComboCapture::Result::Captured);
		CHECK(cap.Captured() == *ParseCombo("Ctrl+K"));
		CHECK(!cap.Active());

		keys.down = {};
		cap.Begin();
		cap.Poll(keys);
		keys.down = { kVkEscape };
		CHECK(cap.Poll(keys) == ComboCapture::Result::Cancelled);
	}

	void TestCameraMath()
	{
		using namespace pm;
		const auto* ff = FindSensor("FULL_FRAME");
		CHECK(ff != nullptr);
		CHECK(Near(HorizontalFovDeg(36, 50), 39.5978, 1e-3));   // 50 mm on full frame
		CHECK(Near(HorizontalFovDeg(36, 24), 73.7398, 1e-3));
		CHECK(Near(FocalForHorizontalFov(36, HorizontalFovDeg(36, 85)), 85));
		CHECK(Near(VerticalFovFromHorizontal(90, 1.0), 90));
		CHECK(Near(HorizontalFovFromVertical(VerticalFovFromHorizontal(70, 16.0 / 9.0), 16.0 / 9.0), 70));
		CHECK(Near(CropFactor(*ff), 1.0, 1e-3));
		CHECK(Near(CropFactor(*FindSensor("mft")), 2.0, 0.01));
		CHECK(Near(ApertureDiameterMm(50, 2), 25));
		CHECK(Near(Ev100(1.0, 1.0, 100), 0));
		CHECK(Near(Ev100(16, 1.0 / 100, 100), std::log2(25600.0)));  // sunny 16 ~ EV 14.6
		CHECK(Near(NextFocalLength(35, 1), 40));
		CHECK(Near(NextFocalLength(35, -1), 28));
		CHECK(Near(NextFocalLength(37, -1), 35));
		CHECK(Near(NextFocalLength(800, 1), 1000));
		CHECK(Near(*ParseShutter("1/50"), 0.02));
		CHECK(Near(*ParseShutter(" 2s "), 2));
		CHECK(Near(*ParseShutter("0.5"), 0.5));
		CHECK(!ParseShutter("1/0"));
		CHECK(!ParseShutter("fast"));
		CHECK(FormatShutter(1.0 / 8000) == "1/8000");
		CHECK(FormatShutter(2) == "2s");
	}

	// Runs a plan through the real ShutterSequencer like Photomode does; returns the captures made.
	int RunPlan(const pm::FramePlanOut& p, double shutterSeconds, int& steps)
	{
		using namespace pm;
		ShutterSequencer seq;
		ShutterPlan      sp;
		sp.samples = p.frames;
		sp.shutterSeconds = shutterSeconds;
		sp.stepTime = p.stepTime;
		sp.settleFrames = p.settle;
		seq.Start(sp);
		int captures = 0, frames = 0;
		steps = 0;
		while (seq.Active() && frames++ < 10000) {
			const auto c = seq.OnFrame(false);
			captures += c.capture;
			steps += c.step;
		}
		return captures;
	}

	void TestCleanShot()
	{
		using namespace pm;
		CHECK(CleanShotFrames(0) == 0 && CleanShotFrames(2) == 16 && CleanShotFrames(4) == 64);
		CHECK(CleanShotFrames(-3) == 0 && CleanShotFrames(99) == 64);
		CHECK(kCleanShotFrames[kCleanShotDefault] == 16);

		// Clean Shot alone, game can freeze + step: 16 frozen frames, no time movement, offset on, enough settle to see it
		FramePlanIn in;
		in.canStep = true;
		in.clean = 16;
		in.jitterAvailable = true;
		auto p = PlanFrames(in);
		CHECK(p.frames == 16 && !p.timeStep && p.jitter && p.wantFreeze && p.settle >= 2 && !p.stepTime);
		int steps = 0;
		CHECK(RunPlan(p, 0.001, steps) == 16 && steps == 0);

		// no shader patch (an adapter flies the camera): the game's own jitter, still frozen, frame after frame
		in.jitterAvailable = false;
		p = PlanFrames(in);
		CHECK(p.frames == 16 && !p.jitter && p.wantFreeze && p.settle == 1);

		// Off: exactly the old behaviour
		in = {};
		in.canStep = true;
		in.samples = 1;
		p = PlanFrames(in);
		CHECK(p.frames == 1 && !p.wantFreeze && !p.jitter && !p.timeStep);
		in.canStep = false;
		in.samples = 12;
		in.motionSamples = 12;
		p = PlanFrames(in);
		CHECK(p.frames == 12 && !p.stepTime && p.settle == 0 && !p.wantFreeze);  // live frames

		// motion blur 1/4 s (240 frames) + Clean Shot 16: the motion frames are plenty, time is stepped
		in = {};
		in.canStep = true;
		in.shutterBlur = true;
		in.samples = in.motionSamples = 240;
		in.clean = 16;
		in.jitterAvailable = true;
		p = PlanFrames(in);
		CHECK(p.frames == 240 && p.timeStep && p.stepTime && p.jitter && p.wantFreeze);
		CHECK(RunPlan(p, 0.25, steps) == 240 && steps == 239);

		// short motion blur (4 frames) + Clean Shot 16: at least 16 frames, time still moves across the exposure
		in.samples = in.motionSamples = 4;
		p = PlanFrames(in);
		CHECK(p.frames == 16 && p.timeStep && p.stepTime);
		in.shutterBlur = false;
		in.samples = in.motionSamples = 1;
		p = PlanFrames(in);
		CHECK(p.frames == 16 && !p.timeStep);

		// depth of field aperture samples (not motion) + Clean Shot: 64 bokeh samples already cover 16 clean frames, time frozen
		in = {};
		in.canStep = true;
		in.shutterBlur = true;
		in.samples = 64;
		in.motionSamples = 1;
		in.clean = 16;
		in.jitterAvailable = true;
		p = PlanFrames(in);
		CHECK(p.frames == 64 && !p.timeStep && p.wantFreeze);
		in.samples = 16;  // bokeh 16 and clean 32: the larger one
		in.clean = 32;
		CHECK(PlanFrames(in).frames == 32);

		// Halton: stays inside the pixel, distinct, evenly spread
		double sx = 0, sy = 0, ax = 0, ay = 0;
		std::set<std::pair<int, int>> seen;
		for (int k = 0; k < 64; ++k) {
			double x, y;
			HaltonJitter(k, x, y);
			CHECK(x > -0.5 && x < 0.5 && y > -0.5 && y < 0.5);
			sx += x;
			sy += y;
			seen.insert({ static_cast<int>(std::lround(x * 1000)), static_cast<int>(std::lround(y * 1000)) });
		}
		ax = sx / 64;
		ay = sy / 64;
		CHECK(seen.size() == 64 && std::abs(ax) < 0.02 && std::abs(ay) < 0.02);
		double x0, y0;
		HaltonJitter(0, x0, y0);
		CHECK(Near(x0, 0.0) && Near(y0, 1.0 / 3.0 - 0.5));

		// ---- the one-press Shoot chain ----
		auto run = [](ShootFlow& f, ShootInput in, int maxFrames, auto&& onCmd) {
			int frames = 0;
			while (f.Active() && frames++ < maxFrames) onCmd(f.OnFrame(in), in);
			return frames;
		};
		{  // plain: prep, capture (busy 5 frames), restore
			ShootFlow  f;
			ShootPlan  pl;
			f.Start(pl);
			int  captures = 0, restores = 0, busy = 0;
			bool failed = true;
			run(f, {}, 200, [&](const ShootCommand& c, ShootInput& i) {
				if (c.startCapture) { ++captures; busy = 5; }
				i.busy = busy > 0;
				if (busy > 0) --busy;
				restores += c.restore;
				if (c.restore) failed = c.failed;
			});
			CHECK(captures == 1 && restores == 1 && !failed && !f.Active());
		}
		{  // resize: ready after 20 frames, settle, capture, restore exactly once, in order
			ShootFlow f;
			ShootPlan pl;
			pl.resize = true;
			pl.settleFrames = 10;
			f.Start(pl);
			std::string order;
			int         t = 0, busy = 0;
			run(f, {}, 500, [&](const ShootCommand& c, ShootInput& i) {
				++t;
				if (c.startResize) order += "R";
				if (t > 20) i.resizeReady = true;
				if (c.startCapture) { order += "C"; busy = 3; }
				i.busy = busy > 0;
				if (busy > 0) --busy;
				if (c.restore) order += "X";
			});
			CHECK(order == "RCX");
		}
		{  // the size is impossible: shoot at the screen size, still restore
			ShootFlow f;
			ShootPlan pl;
			pl.resize = true;
			f.Start(pl);
			std::string order;
			int         busy = 0;
			run(f, {}, 500, [&](const ShootCommand& c, ShootInput& i) {
				if (c.startResize) { order += "R"; i.resizeFailed = true; }
				if (c.startCapture) { order += "C"; busy = 2; }
				i.busy = busy > 0;
				if (busy > 0) --busy;
				if (c.restore) order += "X";
			});
			CHECK(order == "RCX");
		}
		{  // the size is never reached: times out and restores (never stays resized)
			ShootFlow f;
			ShootPlan pl;
			pl.resize = true;
			pl.resizeTimeoutFrames = 50;
			f.Start(pl);
			bool restored = false, failed = false, captured = false;
			run(f, {}, 500, [&](const ShootCommand& c, ShootInput&) {
				captured |= c.startCapture;
				if (c.restore) { restored = true; failed = c.failed; }
			});
			CHECK(restored && failed && !captured && !f.Active());
		}
		{  // abort at any stage restores; a capture that is already over (or never started) still ends in a restore
			ShootFlow f;
			ShootPlan pl;
			pl.resize = true;
			f.Start(pl);
			f.OnFrame({});
			f.Abort();
			const auto c = f.OnFrame({});
			CHECK(c.restore && c.failed && !f.Active());
			f.Start(ShootPlan{});
			bool restored = false, failed = false;
			run(f, {}, 100, [&](const ShootCommand& cmd, ShootInput&) {  // busy stays false
				if (cmd.restore) { restored = true; failed = cmd.failed; }
			});
			CHECK(restored && !failed);
			f.Start(ShootPlan{});
			ShootInput bad;
			bad.failed = true;
			CHECK(f.OnFrame(bad).restore);
		}
		{  // Game's camera control: probe first; the freeze decision is Photomode's, the chain goes on either way
			ShootFlow f;
			ShootPlan pl;
			pl.probe = true;
			f.Start(pl);
			std::string order;
			int         busy = 0, t = 0;
			run(f, {}, 300, [&](const ShootCommand& c, ShootInput& i) {
				++t;
				if (c.startProbe) order += "P";
				if (order == "P" && t > 12) i.probeDone = true;
				if (c.probeFinished) order += "F";
				if (c.startCapture) { order += "C"; busy = 3; }
				i.busy = busy > 0;
				if (busy > 0) --busy;
				if (c.restore) order += "X";
			});
			CHECK(order == "PFCX");
			ShootFlow g;  // a probe that never answers times out and the shot goes on
			ShootPlan p2;
			p2.probe = true;
			p2.probeTimeoutFrames = 20;
			g.Start(p2);
			std::string o2;
			int         b2 = 0;
			run(g, {}, 300, [&](const ShootCommand& c, ShootInput& i) {
				if (c.startProbe) o2 += "P";
				if (c.probeFinished) o2 += "F";
				if (c.startCapture) { o2 += "C"; b2 = 2; }
				i.busy = b2 > 0;
				if (b2 > 0) --b2;
				if (c.restore) o2 += "X";
			});
			CHECK(o2 == "PFCX");
		}
		{  // the resize does not take (back buffer never grows): tiles when possible, else the screen size; the window is put back either way
			for (int tileFallback = 0; tileFallback < 2; ++tileFallback) {
				ShootFlow f;
				ShootPlan pl;
				pl.resize = true;
				pl.tileFallback = tileFallback != 0;
				f.Start(pl);
				std::string order;
				int         busy = 0;
				run(f, {}, 500, [&](const ShootCommand& c, ShootInput& i) {
					if (c.startResize) { order += "R"; i.resizeStalled = true; }
					if (c.undoResize) { order += "U"; i.resizeStalled = false; }
					if (c.startCapture) { order += "C"; busy = 2; }
					if (c.startTiled) { order += "T"; busy = 2; }
					i.busy = busy > 0;
					if (busy > 0) --busy;
					if (c.restore) order += "X";
				});
				CHECK(order == (tileFallback ? "RUTX" : "RUCX"));
			}
		}
		{  // static-picture probe and the tent weight
			unsigned char a[kProbeW * kProbeH], b[kProbeW * kProbeH];
			for (int i = 0; i < kProbeW * kProbeH; ++i) a[i] = b[i] = static_cast<unsigned char>(i % 200);
			CHECK(ChangedShare(a, b, kProbeW * kProbeH) == 0.0);
			for (int i = 0; i < kProbeW * kProbeH; ++i) b[i] = static_cast<unsigned char>(a[i] + 2);  // TAA-level noise
			CHECK(ChangedShare(a, b, kProbeW * kProbeH) < kStaticShare);
			for (int i = 0; i < 200; ++i) b[i] = static_cast<unsigned char>(a[i] + 40);  // a moving thing
			CHECK(ChangedShare(a, b, kProbeW * kProbeH) > kStaticShare);
			CHECK(Near(JitterWeight(0, 0, 0.3), 1.0));
			CHECK(JitterWeight(0.2, 0, 0.3) < JitterWeight(0.1, 0, 0.3) && JitterWeight(0.3, 0.3, 0.3) > 0.0);
			CHECK(Near(JitterWeight(0.5, 0.5, 0), 1.0));  // no radius: a flat box
			// weighted frames: a 3:1 weight of 0 and 255 averages (in linear light) to 25 % of white
			Accumulator acc;
			acc.Reset(1, 1);
			const std::uint8_t black[4]{ 0, 0, 0, 255 }, white[4]{ 255, 255, 255, 255 };
			acc.Add(black, 4, PixelFormat::RGBA8, 3.0F);
			acc.Add(white, 4, PixelFormat::RGBA8, 1.0F);
			const auto px = acc.ResolveRgb16();
			CHECK(Near(SrgbToLinear(px[0] / 65535.0F), 0.25, 0.01));
		}
		{  // tiled: starts the tiled shot, not a capture
			ShootFlow f;
			ShootPlan pl;
			pl.tiled = true;
			pl.resize = true;  // ignored with tiles
			f.Start(pl);
			bool tiled = false, plain = false, resized = false;
			int  busy = 0;
			run(f, {}, 200, [&](const ShootCommand& c, ShootInput& i) {
				tiled |= c.startTiled;
				plain |= c.startCapture;
				resized |= c.startResize;
				if (c.startTiled) busy = 4;
				i.busy = busy > 0;
				if (busy > 0) --busy;
			});
			CHECK(tiled && !plain && !resized);
		}
	}

	void TestShutter()
	{
		using namespace pm;
		ShutterSequencer seq;
		seq.Start({ 3, 0.03, 1, true });
		CHECK(Near(seq.StepSeconds(), 0.01));
		int captures = 0, steps = 0, frames = 0;
		bool finished = false;
		bool stepping = false;
		while (seq.Active() && frames < 100) {
			++frames;
			const auto c = seq.OnFrame(stepping);
			stepping = false;  // fake adapter finishes a step in one frame
			captures += c.capture;
			if (c.step) {
				++steps;
				stepping = true;
			}
			finished |= c.finished;
		}
		CHECK(captures == 3 && steps == 2 && finished);

		// live mode (no adapter): consecutive frames, no steps
		seq.Start({ 4, 0.1, 0, false });
		captures = steps = 0;
		for (int i = 0; i < 4; ++i) {
			const auto c = seq.OnFrame(false);
			captures += c.capture;
			steps += c.step;
		}
		CHECK(captures == 4 && steps == 0 && !seq.Active());

		// averaging happens in linear light: black + white = linear 0.5 = sRGB 188
		Accumulator acc;
		acc.Reset(2, 1);
		const std::uint8_t black[8] = { 0, 0, 0, 255, 0, 0, 0, 255 };
		const std::uint8_t white[8] = { 255, 255, 255, 255, 255, 255, 255, 255 };
		CHECK(acc.Add(black, 8, PixelFormat::RGBA8));
		CHECK(acc.Add(white, 8, PixelFormat::BGRA8));
		const auto img = acc.ResolveRgba8();
		CHECK(img.size() == 8 && img[0] == 188 && img[3] == 255);
		CHECK(!acc.Add(black, 8, PixelFormat::Unsupported));
	Accumulator first, second;
	first.Reset(2, 1);
	second.Reset(2, 1);
	CHECK(first.Add(black, 8, PixelFormat::RGBA8, 3.0F));
	CHECK(second.Add(white, 8, PixelFormat::RGBA8));
	std::stringstream pending;
	CHECK(second.SaveExposure(pending));
	Accumulator restored;
	CHECK(restored.LoadExposure(pending));
	CHECK(restored.ResolveRgb16() == second.ResolveRgb16());
	std::istringstream truncated(pending.str().substr(0, pending.str().size() - 1));
	CHECK(!restored.LoadExposure(truncated));
	CHECK(restored.ResolveRgb16() == second.ResolveRgb16());
	CHECK(first.BlendEqual(second));
	CHECK(first.ResolveRgba8()[0] == 188);
	CHECK(Near(pm::film::ToneCurve({}, 0.45F), 0.45F));
	CHECK(Near(pm::film::ToneCurve({ 0, 40, 0, 0 }, 1.0F / 3), 1.0F / 3 + 0.1F));
	second.Reset(1, 1);
	CHECK(second.Add(white, 4, PixelFormat::RGBA8));
	CHECK(!first.BlendEqual(second));
	CHECK(first.ResolveRgba8()[0] == 188);

		// 10-bit: full white in every channel
		acc.Reset(1, 1);
		const std::uint32_t w10 = 0x3FFu | (0x3FFu << 10) | (0x3FFu << 20) | (3u << 30);
		CHECK(acc.Add(reinterpret_cast<const std::uint8_t*>(&w10), 4, PixelFormat::RGB10A2));
		CHECK(acc.ResolveRgba8()[1] == 255);
		CHECK(acc.ResolveRgb16().size() == 3 && acc.ResolveRgb16()[2] == 65535);

		// 16-bit keeps what 8-bit rounds away: 10-bit code 513 of 1023 lies between two 8-bit steps
		acc.Reset(1, 1);
		const std::uint32_t g10 = 513u | (513u << 10) | (513u << 20);
		CHECK(acc.Add(reinterpret_cast<const std::uint8_t*>(&g10), 4, PixelFormat::RGB10A2));
		const auto v16 = acc.ResolveRgb16()[0];
		CHECK(std::abs(static_cast<int>(v16) - static_cast<int>(std::lround(513.0 / 1023.0 * 65535.0))) <= 2);
		CHECK(v16 % 257 != 0);  // not just an 8-bit value widened
	}
}

namespace
{
	void TestCameraModel()
	{
		using namespace pm::cam;
		State s;
		// baseline f/2.8 . 1/1000 . ISO 100 leaves the game image untouched
		CHECK(Near(ExposureMultiplier(s), 1.0));
		CHECK(FLabel(FNumber(s)) == "2.8" && ShutterLabel(ShutterSeconds(s)) == "1/1000" && Iso(s) == 100);
		// physical directions: slower shutter / wider aperture / higher ISO brighter; ND darker
		State t = s;
		t.shutter += 3;  // one stop slower
		CHECK(ExposureMultiplier(t) > 1.0);
		t = s;
		t.aperture -= 3;  // f/2.0
		CHECK(ExposureMultiplier(t) > 1.0);
		t = s;
		t.aperture += 3;  // f/4
		CHECK(ExposureMultiplier(t) < 1.0);
		t = s;
		t.nd = 2;  // ND64
		CHECK(Near(ExposureMultiplier(t), std::pow(2.0, -6.0)));
		CHECK(Near(EvComp(s), 0.0) && Near(-kEvLimit + (kEvCount - 1) * kEvStep, kEvLimit));
		CHECK(ShutterLabel(2.0) == "2\"" && ShutterLabel(0.5) == "0.5\"" && ShutterLabel(1.0 / 125) == "1/125");
		CHECK(FLabel(22) == "22" && FLabel(1.4) == "1.4" && FLabel(2.0) == "2.0");
		CHECK(GrainAmount(100) == 0.0 && GrainAmount(25600) > 0.99);
		CHECK(WhiteBalanceShift(5500) == 0.0 && WhiteBalanceShift(10000) > 0.2 && WhiteBalanceShift(2500) < -0.2);

		// creative zoom: 14-600 mm, f/1.4 available even at 600 mm
		const auto& zoomLens = LensOf(s);
		t = s;
		t.focalMm = 600;
		t.aperture = 0;
		CHECK(Near(FNumber(t), 1.4));
		CHECK(Near(ClampFocal(zoomLens, 8), 14) && Near(ClampFocal(zoomLens, 900), 600));
		const auto zoom = FocalStops(zoomLens);
		CHECK(zoom.front() == 14 && zoom.back() == 600 && zoom.size() > 15);
		// a variable-aperture zoom would still lose light in stops (kept for possible future lenses)
		constexpr Lens tele{ "200-600", 200, 600, 5.6, 6.3 };
		CHECK(Near(WidestApertureAt(tele, 200), 5.6) && Near(WidestApertureAt(tele, 600), 6.3));

		// meter + auto exposure
		CHECK(Near(MeterStops(0.45), 0.0) && MeterStops(0.1125) < -1.9);
		t = s;
		t.mode = 1;  // A: dark scene -> slower shutter
		CHECK(AutoExposeStep(t, -2.0) && t.shutter == s.shutter + 1);
		t = s;
		t.mode = 2;  // S: bright scene -> stop down
		CHECK(AutoExposeStep(t, 2.0) && t.aperture == s.aperture + 1);
		t = s;
		t.mode = 3;  // M without auto ISO never moves
		CHECK(!AutoExposeStep(t, -3.0));
		t.autoIso = true;
		CHECK(AutoExposeStep(t, -3.0) && t.iso == s.iso + 1);
		CHECK(!AutoExposeStep(t, 0.2));  // inside the dead band

		// sub-frames: live mode follows the frame rate; stepped mode follows the shutter; DOF adds samples
		t = s;
		t.shutter = 30;  // 1/8 s
		CHECK(SubframeCount(t, false, 64.0, false) == 8);
		CHECK(SubframeCount(t, true, 64.0, false) == 120);
		t.shutter = kShutterBase;
		CHECK(SubframeCount(t, true, 60.0, false) == 1);
		CHECK(SubframeCount(t, true, 60.0, true) == kBokehSamples[static_cast<std::size_t>(t.bokeh)]);
		t.shutterBlur = false;
		CHECK(SubframeCount(t, false, 60.0, false) == 1);

		// framing crop
		const auto r = CropRect(1920, 1080, kAspectBase);  // 3:2 in 16:9 -> pillarbox
		CHECK(r.h == 1080 && r.w == 1620 && r.x == 150 && r.y == 0);
		const auto r2 = CropRect(1920, 1080, 1);  // 2.39:1 -> letterbox
		CHECK(r2.w == 1920 && r2.h == 803 && r2.y == 138);
		CHECK(CropRect(1920, 1080, 0).w == 1920);

		// depth of field: the focus plane stays sharp, other depths smear, and smear grows as f-number drops
		Pose cam;
		cam.pos = { 0, 0, 170 };
		cam.yaw = 30;
		cam.pitch = -5;
		const double focusDist = 300;  // 3 m in Unreal units
		auto spread = [&](double fNumber, const Vec3& pt) {
			const double D = ApertureDiameterUnits(50, fNumber, 100.0);
			const auto   c = Project(cam, pt);
			double       worst = 0;
			for (int k = 0; k < 32; ++k) {
				const auto p = Project(ApertureSample(cam, k, 32, D, focusDist), pt);
				worst = std::max(worst, std::hypot(p[0] - c[0], p[1] - c[1]));
			}
			return worst;
		};
		const Vec3 f = Forward(cam);
		const Vec3 onFocus{ cam.pos.x + f.x * focusDist, cam.pos.y + f.y * focusDist, cam.pos.z + f.z * focusDist };
		const Vec3 far{ cam.pos.x + f.x * 3000, cam.pos.y + f.y * 3000, cam.pos.z + f.z * 3000 };
		CHECK(spread(1.4, onFocus) < 1e-6);
		CHECK(spread(1.4, far) > 0.005);
		CHECK(spread(1.4, far) > spread(2.8, far) && spread(2.8, far) > spread(8.0, far));
		CHECK(Near(ApertureDiameterUnits(50, 2.0, 100.0), 2.5));  // 25 mm = 2.5 cm
	}

	void TestMeter()
	{
		using namespace pm;
		// 4x2 RGBA: left half black, right half white
		std::uint8_t px[4 * 2 * 4]{};
		for (int y = 0; y < 2; ++y)
			for (int x = 2; x < 4; ++x)
				for (int c = 0; c < 4; ++c) px[(y * 4 + x) * 4 + c] = 255;
		const auto all = ComputeStats(px, 16, PixelFormat::RGBA8, 0, 0, 4, 2, 0, 0.5F, 0.5F);
		CHECK(all.valid && Near(all.meanLuma, 0.5, 1e-6));
		CHECK(all.luma[0] == 1.0F && all.luma[FrameStats::kBins - 1] == 1.0F);
		const auto spot = ComputeStats(px, 16, PixelFormat::RGBA8, 0, 0, 4, 2, 2, 0.9F, 0.5F);
		CHECK(Near(spot.meanLuma, 1.0, 1e-6));
	}
}

namespace
{
	// WP-A screen lights: presets, colours, and the byte packing the shaders read back (exact floats in RGBA8 texels)
	void TestScreenLights()
	{
		using namespace pm::sl;
		const auto& ps = Presets();
		CHECK(ps.size() == 10);
		const char* want[] = { "Rembrandt", "Butterfly", "Loop", "Split", "Rim", "Clamshell", "High Key", "Low Key", "Neon Two-Tone", "Noir" };
		for (std::size_t i = 0; i < ps.size() && i < 10; ++i) CHECK(ps[i].name == want[i]);
		Rig r;
		CHECK(!r.Active());
		for (int i = 0; i < 10; ++i) {
			CHECK(ApplyPreset(r, i));
			CHECK(r.count >= 1 && r.count <= kMaxLights);
			CHECK(r.Active());
		}
		CHECK(!ApplyPreset(r, 10) && !ApplyPreset(r, -1));
		for (int i = 0; i < 8; ++i) r.Add(Light{});
		CHECK(r.count == kMaxLights && !r.Add(Light{}));
		r.Remove(0);
		CHECK(r.count == kMaxLights - 1);
		// geometry: angle 0 = from the camera (z negative = towards the camera), + angle = camera left (x negative), 180 = behind
		Light l;
		l.angleDeg = 0, l.distM = 2, l.heightM = 0.5F;
		auto o = Offset(l);
		CHECK(Near(o[0], 0, 1e-4) && Near(o[1], 0.5, 1e-4) && Near(o[2], -2, 1e-4));
		l.angleDeg = 90;
		o = Offset(l);
		CHECK(Near(o[0], -2, 1e-4) && Near(o[2], 0, 1e-4));
		l.angleDeg = 180;
		CHECK(Near(Offset(l)[2], 2, 1e-4));
		// colour: luminance 1; 2700 K warm (r > b), 6500 K near neutral; a full red gel has no blue
		Light w, c;
		w.kelvin = 2700, c.kelvin = 6500;
		auto cw = Color(w), cc = Color(c);
		CHECK(cw[0] > cw[2] && Near(0.2126 * cw[0] + 0.7152 * cw[1] + 0.0722 * cw[2], 1.0, 1e-3));
		CHECK(Near(cc[0], cc[2], 0.15));
		Light g;
		g.hue = 0, g.sat = 1;
		CHECK(Color(g)[2] < Color(g)[0] * 0.1F);
		// packing: floats come back exactly from the RGBA8 bytes, as the shader reassembles them
		ApplyPreset(r, 4);
		std::vector<std::uint8_t> bytes(kPackFloats * 4);
		Pack(r, bytes.data());
		auto f = [&](int i) {
			std::uint32_t u = bytes[static_cast<std::size_t>(i) * 4] | (bytes[static_cast<std::size_t>(i) * 4 + 1] << 8) | (bytes[static_cast<std::size_t>(i) * 4 + 2] << 16) |
			                  (static_cast<std::uint32_t>(bytes[static_cast<std::size_t>(i) * 4 + 3]) << 24);
			float v;
			std::memcpy(&v, &u, 4);
			return v;
		};
		CHECK(f(0) == static_cast<float>(r.count));
		CHECK(Near(f(1), r.ambient, 1e-6));
		const auto o0 = Offset(r.lights[0]);
		CHECK(f(kHeader + 0) == o0[0] && f(kHeader + 2) == o0[2]);
		CHECK(f(kHeader + 6) == r.lights[0].power * (r.lights[0].type == Type::Rim ? 1.5F : 1.0F) && f(kHeader + 8) == static_cast<float>(static_cast<int>(r.lights[0].type)));
		CHECK(f(kHeader + kStride + 7) == r.lights[1].radius);
		// a sideways render turns the offsets: (x, y) -> (-y, x) for +1
		Pack(r, bytes.data(), 1);
		CHECK(Near(f(kHeader + 0), -o0[1], 1e-6) && Near(f(kHeader + 1), o0[0], 1e-6));
		CHECK(f(kHeader + 16) == 0.0F);
		r.absolute = true;
		r.lights[0].diffuseSoftness = 0.82F;
		Pack(r, bytes.data());
		CHECK(f(kHeader + 16) == 0.82F);
		// lights pass: per-light lighting mode and the character capsules after kExtra, capsules turned with a sideways render
		CHECK(f(kExtra + 0) == 0.0F && f(kExtra + 6) == 0.0F);
		r.lights[1].affect = Affect::Characters;
		r.lights[0].affect = Affect::Environment;
		r.capsuleCount = 2;
		r.capsules[1] = Capsule{ { 1, 2, 3 }, { 4, 5, 6 }, 0.2F };
		Pack(r, bytes.data());
		CHECK(f(kExtra + 0) == 2.0F && f(kExtra + 1) == 1.0F && f(kExtra + 6) == 2.0F);
		const int c1 = kCapsules + kCapsuleStride;
		CHECK(f(c1 + 0) == 1.0F && f(c1 + 5) == 6.0F && Near(f(c1 + 6), 0.2, 1e-6) && Near(f(c1 + 7), 0.2, 1e-6));
		CHECK(f(kExtra + 8) == 0.0F && f(kExtra + 9) == 1.0F);
		r.capsules[1].radiusB = 0.45F;
		Pack(r, bytes.data(), 1);
		CHECK(f(c1 + 0) == -2.0F && f(c1 + 1) == 1.0F && f(c1 + 2) == 3.0F && Near(f(c1 + 7), 0.45, 1e-6));
		CHECK(f(kExtra + 8) == -1.0F && f(kExtra + 9) == 0.0F);  // the world's up turns with a sideways render too
		r.capsuleCount = 999;
		Pack(r, bytes.data());
		CHECK(f(kExtra + 6) == static_cast<float>(kMaxCapsules));
	}
	void TestFilmRecipes()
	{
		using namespace pm::film;
		const auto& rs = Recipes();
		auto        find = [&](std::string_view n) -> const Recipe& {
			for (const auto& r : rs)
				if (r.name == n) return r;
			return rs[0];
		};
		auto near = [](float a, float b, float tol) { return std::abs(a - b) <= tol; };
		// Standard is the clean image
		const auto st = Grade(find("Standard"), 1.0F, { 0.3F, 0.5F, 0.7F });
		CHECK(near(st[0], 0.3F, 1e-6F) && near(st[1], 0.5F, 1e-6F) && near(st[2], 0.7F, 1e-6F));
		// B&W: grey in, grey out (any input comes out neutral)
		for (const char* n : { "Noir B&W", "Fine B&W" }) {
			const auto g = Grade(find(n), 1.0F, { 0.4F, 0.4F, 0.4F });
			const auto c = Grade(find(n), 1.0F, { 0.8F, 0.2F, 0.1F });
			std::printf("  %s grey %.3f %.3f %.3f  red %.3f %.3f %.3f\n", n, g[0], g[1], g[2], c[0], c[1], c[2]);
			CHECK(near(g[0], g[1], 0.05F) && near(g[1], g[2], 0.05F) && g[0] > 0.1F);
		}
		// Vivid: a mid grey stays near grey and keeps its brightness
		const auto v = Grade(find("Vivid Slide"), 1.0F, { 0.4F, 0.4F, 0.4F });
		std::printf("  Vivid grey %.3f %.3f %.3f\n", v[0], v[1], v[2]);
		CHECK(near(v[0], v[1], 0.05F) && near(v[1], v[2], 0.05F) && v[1] > 0.25F);
		// the baked strip LUT holds the same values: texel (x = b*n + r, y = g)
		const int  n = 33;
		const auto lut = BakeLut(find("Vivid Slide"), 1.0F, n);
		CHECK(lut.size() == static_cast<std::size_t>(n) * n * n * 4);
		const int  ri = 8, gi = 20, bi = 30;
		const auto e = Grade(find("Vivid Slide"), 1.0F, { ri / 32.0F, gi / 32.0F, bi / 32.0F });
		const std::size_t o = (static_cast<std::size_t>(gi) * n * n + static_cast<std::size_t>(bi) * n + ri) * 4;
		CHECK(std::abs(lut[o] - std::lround(std::clamp(e[0], 0.0F, 1.0F) * 255)) <= 1 && std::abs(lut[o + 2] - std::lround(std::clamp(e[2], 0.0F, 1.0F) * 255)) <= 1);
		Adjustments warm;
		warm.warmth = 4;
		const auto tuned = BakeLut(find("Standard"), 1.0F, 3, warm);
		const std::size_t midGray = ((1 * 3 + 1) * 3 + 1) * 4;
		CHECK(tuned[midGray] > tuned[midGray + 1] && tuned[midGray + 1] > tuned[midGray + 2]);

		const auto clean = BakeLut(find("Standard"), 1.0F, 3);
		Adjustments editor;
		editor.exposure = 40;  // one stop in linear light
		const auto exposed = BakeLut(find("Standard"), 1.0F, 3, editor);
		CHECK(exposed[0] == 0 && std::abs(exposed[midGray] - 175) <= 1);
		editor = {};
		editor.mixer[0][1] = -100;
		const auto desaturated = BakeLut(find("Standard"), 1.0F, 3, editor);
		CHECK(desaturated[8] == 128 && desaturated[9] == 128 && desaturated[10] == 128);
		CHECK(desaturated[midGray] == clean[midGray] && desaturated[midGray + 1] == clean[midGray + 1]);
		editor = {};
		editor.calibration[0][0] = 100;
		const auto calibrated = BakeLut(find("Standard"), 1.0F, 3, editor);
		CHECK(calibrated[9] > clean[9] && calibrated[midGray + 1] == clean[midGray + 1]);
		editor = {};
		editor.gradeHue[1] = 240;
		editor.gradeAmount[1] = 50;
		const auto graded = BakeLut(find("Standard"), 1.0F, 3, editor);
		CHECK(graded[midGray + 2] > graded[midGray]);

		editor = {};
		editor.contrast = -80;
		editor.mask = static_cast<int>(Mask::Hue);
		const auto redOnly = BakeLut(find("Standard"), 1.0F, 3, editor);
		const std::size_t blue = 6 * 4;
		CHECK(redOnly[8] < clean[8] && redOnly[blue + 2] == clean[blue + 2] && redOnly[midGray] == clean[midGray]);
		editor.maskInvert = 1;
		const auto skipRed = BakeLut(find("Standard"), 1.0F, 3, editor);
		CHECK(skipRed[8] == clean[8] && skipRed[blue + 2] < clean[blue + 2]);
		editor.mask = static_cast<int>(Mask::Luminance);
		editor.maskWidth = 5;
		editor.maskFeather = 5;
		editor.maskInvert = 0;
		const auto midtonesOnly = BakeLut(find("Standard"), 1.0F, 3, editor);
		CHECK(midtonesOnly[0] == clean[0] && midtonesOnly[midGray] < clean[midGray]);

		// A Resolve-style cube that swaps red and blue and expects inputs between 0 and 0.5.
		std::istringstream input("TITLE \"Swap\"\n# comment\nLUT_3D_SIZE 2\nLUT_3D_INPUT_RANGE 0 0.5\n"
			"0 0 0\n0 0 1\n0 1 0\n0 1 1\n1 0 0\n1 0 1\n1 1 0\n1 1 1\n");
		const auto cube = ReadCube(input);
		CHECK(cube.has_value());
		if (cube) {
			const auto result = cube->Sample({ 0.4F, 0.25F, 0.1F });
			CHECK(near(result[0], 0.2F, 1e-6F) && near(result[1], 0.5F, 1e-6F) && near(result[2], 0.8F, 1e-6F));
			const auto restored = DecodeCube(EncodeCube(*cube));
			CHECK(restored && restored->Sample({ 0.4F, 0.25F, 0.1F }) == result);
			Adjustments imported;
			imported.lutAmount = 50;
			const auto blended = BakeLut(find("Standard"), 1.0F, 3, imported, &*cube);
			CHECK(blended[8] == 128 && blended[9] == 0 && blended[10] == 128);
			imported.lutAmount = 0;
			CHECK(BakeLut(find("Standard"), 1.0F, 3, imported, &*cube) == clean);
		}
		for (const char* bad : {
			"LUT_3D_SIZE 66\n", "LUT_3D_SIZE 2\n0 0 0\n", "LUT_3D_SIZE 2\nnan 0 0\n",
			"LUT_3D_SIZE 2\n0 0 0 excess\n", "LUT_1D_SIZE 2\n0 0 0\n1 1 1\n"
		}) {
			std::istringstream malformed(bad);
			CHECK(!ReadCube(malformed));
		}
	}
}

static void TestSceneFile()
{
	using namespace pm::scene;
	Scene a;
	a.game = "SilentHill2";
	Set(a.camera, "aperture", "f/2.8");
	Set(a.camera, "shutter", "1/1000");
	KV l;
	Set(l, "type", "2");
	SetNum(l, "angle", 45.5);
	Set(l, "attach", "@focus");
	a.items.push_back(l);
	KV pr;
	Set(pr, "type", "6");
	Set(pr, "name", "SM_Tree=01\nbad");  // '=' kept, newline flattened
	a.items.push_back(pr);
	Set(a.pose, "name", "idle 2");
	Scene b;
	CHECK(Parse(Serialize(a), b));
	CHECK(b.game == "SilentHill2");
	CHECK(Get(b.camera, "aperture") == "f/2.8" && Get(b.camera, "shutter") == "1/1000");
	CHECK(b.items.size() == 2 && GetNum(b.items[0], "angle") == 45.5 && GetNum(b.items[0], "type") == 2);
	CHECK(Get(b.items[1], "name") == "SM_Tree=01 bad");
	CHECK(Get(b.pose, "name") == "idle 2" && Get(b.pose, "missing", "d") == "d" && GetNum(b.pose, "missing", 7) == 7);
	Scene c;
	CHECK(!Parse("hello", c) && !Parse("", c));
	CHECK(Parse("pmscene 1\r\ngame X\r\n[cam]\r\nfoo=bar\r\nrubbish\r\n", c) && Get(c.camera, "foo") == "bar");
	CHECK(SafeName("a/b:c*?") == "abc" && SafeName("  ") == "scene" && SafeName("My Scene.") == "My Scene");
}

int main()
{
	setvbuf(stdout, nullptr, _IONBF, 0);
	TestFilmRecipes();
	TestScreenLights();
	TestCameraModel();
	TestMeter();
	TestKeys();
	TestIni();
	TestHotkeys();
	TestCapture();
	TestCameraMath();
	TestShutter();
	TestCleanShot();
	TestSceneFile();
	std::printf("%d passed, %d failed\n", g_passed, g_failed);
	return g_failed == 0 ? 0 : 1;
}
