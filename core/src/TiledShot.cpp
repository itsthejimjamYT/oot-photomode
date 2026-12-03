// Tiled shots: photos far bigger than the game can render at once. With time frozen, the universal camera shows one
// tile of an n x n grid of the frame at a time (magnified to the full screen), each tile is captured at the screen's
// resolution, and the tiles are put together into one n-times-larger image. Video memory use stays at one screen.
//
// Each tile goes through the film pass like any frame (exposure, recipe; depth of field with the aperture scaled by
// n and the focus distance fixed before the first tile). Screen-space effects of the game (bloom, vignette, SSAO) are
// computed per tile, so a game heavy on those can show seams.
#include "Photomode.h"
#include <algorithm>
#include <execution>
#include <numeric>

#include "HookshotAdapter.h"
#include "ImageWriter.h"
#include "Log.h"
#include "UniversalCamera.h"

#include <algorithm>
#include <format>

namespace pm
{
	namespace
	{
		constexpr int kSettleFrames = 8;  // presents between moving to a tile and capturing it (temporal effects settle)
	}

	bool Photomode::TiledActive() const { return _tiled.n > 1; }

	bool Photomode::PanTiles() const
	{
		// (the free camera need not be on: a tiled shot turns it on at the game's own view and off again afterwards. Before
		// 2026-11-29 it had to be on, and "Size Method: Tiled" with it off fell back to a hotsample that Longshot can't do)
		return !ucam::CanTile() && _adapter.Native(PM_CAP_CAMERA_READ) && _adapter.Native(PM_CAP_CAMERA_WRITE) && _adapter.Native(PM_CAP_FOV) &&
		       _adapter.Native(PM_CAP_FREECAM);
	}
	bool Photomode::CanTileAny() const { return ucam::CanTile() || PanTiles(); }

	namespace
	{
		// a camera's right / up / forward in world space (Z up, yaw from +X towards +Y, pitch up, roll)
		void BasisOf(const PmCameraPose& p, double r[3], double u[3], double f[3])
		{
			constexpr double kDeg = 3.14159265358979323846 / 180.0;
			const double cp = std::cos(p.pitch * kDeg), sp = std::sin(p.pitch * kDeg), cy = std::cos(p.yaw * kDeg), sy = std::sin(p.yaw * kDeg);
			const double cr = std::cos(p.roll * kDeg), sr = std::sin(p.roll * kDeg);
			const double r0[3] = { -sy, cy, 0 }, u0[3] = { -sp * cy, -sp * sy, cp };
			f[0] = cp * cy, f[1] = cp * sy, f[2] = sp;
			for (int i = 0; i < 3; ++i) r[i] = r0[i] * cr + u0[i] * sr, u[i] = u0[i] * cr - r0[i] * sr;
		}
		double Dot(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
	}

	std::array<float, 9> Photomode::MaskProjection() const
	{
		if (!TiledActive()) {
			if (_view.rot) return { 0, -1, 1, 1, 0, 0, 0, 0, 1 };
			return { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		}
		const auto& tile = _tiled;
		if (!tile.pan) {
			const float scale = 1.0F / tile.n;
			return { scale, 0, tile.ix * scale, 0, scale, tile.iy * scale, 0, 0, 1 };
		}
		const double x[]{ 2 * tile.tileTanX * tile.tr[0], 2 * tile.tileTanX * tile.tr[1], 2 * tile.tileTanX * tile.tr[2] };
		const double y[]{ -2 * tile.tileTanY * tile.tu[0], -2 * tile.tileTanY * tile.tu[1], -2 * tile.tileTanY * tile.tu[2] };
		double origin[3];
		for (int i = 0; i < 3; ++i) origin[i] = tile.tf[i] - 0.5 * (x[i] + y[i]);
		std::array<float, 9> transform{};
		const double* rays[]{ x, y, origin };
		for (int i = 0; i < 3; ++i) {
			const double depth = Dot(rays[i], tile.mf);
			transform[i] = static_cast<float>((depth + Dot(rays[i], tile.mr) / tile.tanX) * 0.5);
			transform[3 + i] = static_cast<float>((depth - Dot(rays[i], tile.mu) / tile.tanY) * 0.5);
			transform[6 + i] = static_cast<float>(depth);
		}
		return transform;
	}

	// Turns the adapter's camera to the current tile and narrows its lens so the tile's part of the frame is covered.
	void Photomode::AimPanTile(int frame)
	{
		constexpr double kDeg = 3.14159265358979323846 / 180.0;
		auto&        t = _tiled;
		// the photo's camera for this frame: the base, or the base moved to a point of the lens opening and re-aimed at
		// the focus point (what a normal blur photo does); the tile is cut out of THAT camera's frame
		t.sample = t.base;
		if (t.aperture) {
			cam::Pose b;
			b.pos = { t.base.position[0], t.base.position[1], t.base.position[2] };
			b.pitch = t.base.pitch, b.yaw = t.base.yaw, b.roll = t.base.roll;
			const cam::Pose a = cam::ApertureSample(b, frame, t.clean, t.apertureUnits, t.focusUnits);
			t.sample.position[0] = static_cast<float>(a.pos.x), t.sample.position[1] = static_cast<float>(a.pos.y), t.sample.position[2] = static_cast<float>(a.pos.z);
			t.sample.pitch = static_cast<float>(a.pitch), t.sample.yaw = static_cast<float>(a.yaw), t.sample.roll = static_cast<float>(a.roll);
		}
		BasisOf(t.sample, t.mr, t.mu, t.mf);
		const double cx = t.tanX * (2.0 * (t.ix + 0.5) / t.n - 1.0), cy = t.tanY * (1.0 - 2.0 * (t.iy + 0.5) / t.n);
		double       d[3];
		for (int i = 0; i < 3; ++i) d[i] = t.mr[i] * cx + t.mu[i] * cy + t.mf[i];
		const double len = std::sqrt(Dot(d, d));
		PmCameraPose p = t.sample;
		p.yaw = static_cast<float>(std::atan2(d[1], d[0]) / kDeg);
		p.pitch = static_cast<float>(std::asin(std::clamp(d[2] / len, -1.0, 1.0)) / kDeg);
		// Roll: the tile camera keeps the photo camera's "right" (made square to the tile's direction), so it sits the same
		// way in the photo's frame at every lens position. With roll 0 in the WORLD instead, its tilt against the photo
		// changed with each lens position's pitch (by tile angle x pitch change): what is in focus then slid a few pixels
		// between frames far from the tile's centre, which smeared the film grain and anything the game's temporal
		// upscaler carried over; worst in a 2x2, whose four tile corners meet on the subject. (2026-11-25)
		p.roll = 0;
		{
			double r0[3], u0[3], f0[3], tr[3];
			BasisOf(p, r0, u0, f0);
			const double k = Dot(t.mr, f0);
			for (int i = 0; i < 3; ++i) tr[i] = t.mr[i] - f0[i] * k;
			p.roll = static_cast<float>(std::atan2(Dot(tr, u0), Dot(tr, r0)) / kDeg);
		}
		BasisOf(p, t.tr, t.tu, t.tf);
		// Un-jittered tile camera aimed from t.base (same tile pan & roll math without aperture shift), so weather and placed
		// FX stay rock-steady across all aperture frames (no multi-dot snow splitting) and stitch seamlessly across tiles.
		{
			double bmr[3], bmu[3], bmf[3], bd[3];
			BasisOf(t.base, bmr, bmu, bmf);
			for (int i = 0; i < 3; ++i) bd[i] = bmr[i] * cx + bmu[i] * cy + bmf[i];
			const double blen = std::sqrt(Dot(bd, bd));
			PmCameraPose bp = t.base;
			bp.yaw = static_cast<float>(std::atan2(bd[1], bd[0]) / kDeg);
			bp.pitch = static_cast<float>(std::asin(std::clamp(bd[2] / blen, -1.0, 1.0)) / kDeg);
			bp.roll = 0;
			double br0[3], bu0[3], bf0[3], btr[3];
			BasisOf(bp, br0, bu0, bf0);
			const double bk = Dot(bmr, bf0);
			for (int i = 0; i < 3; ++i) btr[i] = bmr[i] - bf0[i] * bk;
			bp.roll = static_cast<float>(std::atan2(Dot(btr, bu0), Dot(btr, br0)) / kDeg);
			t.baseTilePose = bp;
		}
		// how wide the tile camera must see: the tile's corners, seen from it
		double maxU = 0, maxV = 0;
		for (int sx = -1; sx <= 1; sx += 2)
			for (int sy = -1; sy <= 1; sy += 2) {
				double ray[3];
				for (int i = 0; i < 3; ++i) ray[i] = t.mr[i] * (cx + sx * t.tanX / t.n) + t.mu[i] * (cy + sy * t.tanY / t.n) + t.mf[i];
				const double den = Dot(ray, t.tf);
				maxU = std::max(maxU, std::abs(Dot(ray, t.tr) / den));
				maxV = std::max(maxV, std::abs(Dot(ray, t.tu) / den));
			}
		const double aspect = static_cast<double>(t.w) / t.h;
		t.tileTanY = std::max(maxV, maxU / aspect) * 1.10;  // (room for the feather strip, fill-blur taps, and the picture's edge)
		t.tileTanX = t.tileTanY * aspect;
		_adapter.SetCamera(p);
		_adapter.SetHorizontalFov(static_cast<float>(2.0 * std::atan(t.tileTanX) / kDeg));
	}

	void Photomode::StartTiledShot(int n)
	{
		if (TiledActive() || _seq.Active()) return;
		n = std::clamp(n, 2, 8);
		if (!CanTileAny()) {
			Notify("Tiled photos need the free camera's shader patch: start the game with photomode ready (Always Ready), then try again", true);
			return;
		}
		if (!_renderer || WantRotate()) {
			Notify("Tiled photos aren't available with a sideways vertical frame", true);
			return;
		}
		// keep the total under about 250 megapixels (1.5 GB of 16-bit RGB)
		while (n > 2 && static_cast<double>(_bbWidth) * _bbHeight * n * n > 250e6) --n;
		_tiled = {};
		_tiled.n = n;
		_tiled.w = _bbWidth;
		_tiled.h = _bbHeight;
		_tiled.zoom = std::max(1.0F, _lastZoom);
		_tiled.clean = std::max(1, CleanShotFrames(_cs.cleanShot));  // Clean Shot: every tile is the average of this many frames
		if (_tiled.clean < 2) _tiled.clean = 1;
		// focus: fixed in metres before the view starts jumping between tiles
		_tiled.focusM = -1;
		if (_afMode && _ldof.active && _ldof.focusM > 0) {
			_tiled.focusM = static_cast<float>(_ldof.focusM);  // use the focus held by the frozen lens preview
		} else if (_afMode) {
			PmCameraPose cp{};
			const double upm = (_adapter.GetCamera(cp) && cp.unitsPerMeter > 0) ? cp.unitsPerMeter : 100.0;
			const float  traced = TraceAtFocus();
			if (traced > 0) {
				_tiled.focusM = static_cast<float>(traced / upm);
			} else {
				float raw = 0;
				if (_renderer->DepthProbe(raw)) _tiled.focusM = static_cast<float>(DepthToMetres(raw));
			}
		} else {
			_tiled.focusM = static_cast<float>(cam::kFocusM[static_cast<std::size_t>(_cs.focus)]);
		}
		try {
			_tiled.big.assign(static_cast<std::size_t>(_tiled.w) * n * _tiled.h * n * 3, 0);
		} catch (...) {
			Notify("Not enough memory for a tiled photo that big", true);
			_tiled = {};
			return;
		}
		// Stop the preview before reading the base pose or aiming the first tile. Its cleanup restores the user's camera.
		StopLiveDof();
		if (!TimeFrozen() && _adapter.Has(PM_CAP_FREEZE)) {
			FreezeTime(true);
			_tiled.unfreeze = true;
		}
		if (PanTiles() && _adapter.GetCamera(_tiled.base) && _tiled.base.hfovDeg > 1) {
			if (!_adapter.IsFreeCamera()) {  // the game's own camera: fly ours from exactly there for the shot
				_adapter.SetFreeCamera(true);
				_adapter.SetCamera(_tiled.base);
				_tiled.floated = true;
			}
			_tiled.pan = true;
			_tiled.zoom = 1;
			_tiled.tanX = std::tan(_tiled.base.hfovDeg * 3.14159265358979323846 / 360.0);
			_tiled.tanY = _tiled.tanX * _tiled.h / _tiled.w;
			// the real aperture blur, as in a normal photo: Blur Quality frames per tile (at most 32), each from another
			// point of the lens opening
			if (_cs.dof) {
				const double upm = _tiled.base.unitsPerMeter > 0 ? _tiled.base.unitsPerMeter : 100.0;
				_tiled.apertureUnits = cam::ApertureDiameterUnits(_cs.focalMm, cam::FNumber(_cs), upm);
				_tiled.focusUnits = (_tiled.focusM > 0 ? _tiled.focusM : 3.0) * upm;
				_tiled.aperture = _tiled.apertureUnits > 0;
				if (_tiled.aperture)
					_tiled.clean = std::clamp(cam::kBokehSamples[static_cast<std::size_t>(std::clamp(_cs.bokeh, 0, 3))], 8, 32);
			}
			AimPanTile(0);
		} else ucam::SetTile(n, 0, 0);
		if (_tiled.longExp) _tiled.clean = std::clamp(static_cast<int>(std::lround(cam::ShutterSeconds(_cs) / std::max(1e-3, _frameDt))), 2, 3600);
		if (_tiled.clean > 1) ApplyJitter(0);
		_tiled.wait = (_tiled.pan ? 3 : 1) * kSettleFrames + 4;  // (a turned camera: the game's temporal effects need longer)
		NotifyProgress(std::format("Shooting tile 1/{} ({}x{})", n * n, _tiled.w * n, _tiled.h * n));
		log::Info("tiled shot: {}x{} tiles of {}x{} -> {}x{}, focus {:.2f} m, lens crop x{:.2f}, Clean Shot {} frames per tile, time {}", n, n, _tiled.w, _tiled.h, _tiled.w * n, _tiled.h * n,
			_tiled.focusM, _tiled.zoom, _tiled.clean, TimeFrozen() ? "frozen" : "RUNNING (no freeze available: moving things will tear)");
	}

	// Called once per frame; true when this frame's image must be captured as the current tile.
	bool Photomode::TiledWantsCapture()
	{
		if (!TiledActive() || _tiled.done) return false;
		if (_bbWidth != _tiled.w || _bbHeight != _tiled.h) {  // the game changed size: give up cleanly
			Notify("Tiled photo cancelled: the game's resolution changed", true);
			EndTiledShot(false);
			return false;
		}
		return --_tiled.wait <= 0;
	}

	void Photomode::TiledTile(const std::uint8_t* data, std::uint32_t pitch, std::uint32_t w, std::uint32_t h, PixelFormat fmt)
	{
		if (!TiledActive() || w != _tiled.w || h != _tiled.h) return;
		if (_tiled.pan) {
			auto& t = _tiled;
			t.acc.Reset(w, h);
			if (!t.acc.Add(data, pitch, fmt, 1.0F)) t.failed = true;
			else {
				// Every frame of the tile (one, or one per point of the lens opening) is straightened into `sum`. The tile is
				// taken kFeather pixels wider than its place to the right and below: the next tiles fade in over that strip,
				// so a tile border never shows as a line (the world creeps on between tiles).
				constexpr std::uint32_t kFeather = 48;
				const auto&       px = t.acc.LinearSum();  // (linear floats: the sRGB conversion happens once per tile, not per frame)
				const std::size_t bigW = static_cast<std::size_t>(w) * t.n, bigH = static_cast<std::size_t>(h) * t.n, row = static_cast<std::size_t>(w) * 3;
				const std::size_t X0 = static_cast<std::size_t>(t.ix) * w, Y0 = static_cast<std::size_t>(t.iy) * h;
				const std::uint32_t ew = static_cast<std::uint32_t>(std::min<std::size_t>(w + kFeather, bigW - X0));
				const std::uint32_t eh = static_cast<std::uint32_t>(std::min<std::size_t>(h + kFeather, bigH - Y0));
				if (t.got == 0) t.sum.assign(static_cast<std::size_t>(ew) * eh * 3, 0.0F);
				// (rows in parallel: Catmull-Rom bicubic resampling preserves crisp detail at 2x2 as well as 3x3/4x4)
				auto rowFn = [&](std::uint32_t y) {
					const double ty = t.tanY * (1.0 - (Y0 + y + 0.5) / bigH * 2.0);
					// (the ray's three dot products are linear in x along a row: start values and steps)
					const double tx0 = t.tanX * ((X0 + 0.5) / bigW * 2.0 - 1.0), dtx = t.tanX * 2.0 / bigW;
					double       ray0[3];
					for (int i = 0; i < 3; ++i) ray0[i] = t.mr[i] * tx0 + t.mu[i] * ty + t.mf[i];
					double       nu = Dot(ray0, t.tr), nv = Dot(ray0, t.tu), nd = Dot(ray0, t.tf);
					const double du = Dot(t.mr, t.tr) * dtx, dv = Dot(t.mr, t.tu) * dtx, dd = Dot(t.mr, t.tf) * dtx;
					const double ku = 0.5 * w / t.tileTanX, kv = 0.5 * h / t.tileTanY;
					const int    maxX = static_cast<int>(w) - 1, maxY = static_cast<int>(h) - 1;
					float*       dst = &t.sum[static_cast<std::size_t>(y) * ew * 3];
					const bool fastBilinear = t.clean > 1;  // multi-frame aperture/Clean Shot average already supersamples sub-pixel detail (4x faster CPU warp at 4K)
					for (std::uint32_t x = 0; x < ew; ++x, nu += du, nv += dv, nd += dd, dst += 3) {
						const double inv = 1.0 / nd;
						const double fx = std::clamp(nu * inv * ku + 0.5 * w - 0.5, 0.0, w - 1.001);
						const double fy = std::clamp(0.5 * h - nv * inv * kv - 0.5, 0.0, h - 1.001);
						const int    ix = static_cast<int>(fx), iy = static_cast<int>(fy);
						const float  ax = static_cast<float>(fx - ix), ay = static_cast<float>(fy - iy);
						if (fastBilinear) {
							const int    ix1 = std::min(ix + 1, maxX), iy1 = std::min(iy + 1, maxY);
							const float* p00 = &px[static_cast<std::size_t>(iy) * row + static_cast<std::size_t>(ix) * 3];
							const float* p10 = &px[static_cast<std::size_t>(iy) * row + static_cast<std::size_t>(ix1) * 3];
							const float* p01 = &px[static_cast<std::size_t>(iy1) * row + static_cast<std::size_t>(ix) * 3];
							const float* p11 = &px[static_cast<std::size_t>(iy1) * row + static_cast<std::size_t>(ix1) * 3];
							const float  w00 = (1.0F - ax) * (1.0F - ay), w10 = ax * (1.0F - ay), w01 = (1.0F - ax) * ay, w11 = ax * ay;
							dst[0] += p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
							dst[1] += p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
							dst[2] += p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
							continue;
						}
						const float  ax2 = ax * ax, ax3 = ax2 * ax;
						const float  ay2 = ay * ay, ay3 = ay2 * ay;
						const float  wx[4] = {
							-0.5F * ax + ax2 - 0.5F * ax3,
							1.0F - 2.5F * ax2 + 1.5F * ax3,
							0.5F * ax + 2.0F * ax2 - 1.5F * ax3,
							-0.5F * ax2 + 0.5F * ax3
						};
						const float  wy[4] = {
							-0.5F * ay + ay2 - 0.5F * ay3,
							1.0F - 2.5F * ay2 + 1.5F * ay3,
							0.5F * ay + 2.0F * ay2 - 1.5F * ay3,
							-0.5F * ay2 + 0.5F * ay3
						};
						float acc[3] = { 0.0F, 0.0F, 0.0F };
						for (int j = -1; j <= 2; ++j) {
							const int    sy = std::clamp(iy + j, 0, maxY);
							const float* rp = &px[static_cast<std::size_t>(sy) * row];
							const float  wj = wy[j + 1];
							float        rowC[3] = { 0.0F, 0.0F, 0.0F };
							for (int i = -1; i <= 2; ++i) {
								const int    sx = std::clamp(ix + i, 0, maxX);
								const float* p = rp + static_cast<std::size_t>(sx) * 3;
								const float  wi = wx[i + 1];
								rowC[0] += p[0] * wi;
								rowC[1] += p[1] * wi;
								rowC[2] += p[2] * wi;
							}
							acc[0] += rowC[0] * wj;
							acc[1] += rowC[1] * wj;
							acc[2] += rowC[2] * wj;
						}
						dst[0] += std::max(acc[0], 0.0F);
						dst[1] += std::max(acc[1], 0.0F);
						dst[2] += std::max(acc[2], 0.0F);
					}
				};
				std::vector<std::uint32_t> rows(eh);
				std::iota(rows.begin(), rows.end(), 0u);
				std::for_each(std::execution::par, rows.begin(), rows.end(), rowFn);
				if (++t.got < t.clean) {  // the next frame (aperture blur: the next point of the lens opening)
					AimPanTile(t.got);
					// (2 presents per lens sample, as the frozen preview's kHold = 2: the shown picture trails the requested camera by
					// about 2.5 presents, and with 1 the captured frame could still show the previous lens position)
					t.wait = t.longExp ? 0 : 2;
					NotifyProgress(std::format("Shooting tile {}/{}  frame {}/{}", t.iy * t.n + t.ix + 1, t.n * t.n, t.got + 1, t.clean));
					return;
				}
				const float inv = 1.0F / static_cast<float>(t.clean);
				auto smooth = [](float u) { return u * u * (3.0F - 2.0F * u); };
				for (std::uint32_t y = 0; y < eh; ++y) {
					std::uint16_t* dst = &t.big[((Y0 + y) * bigW + X0) * 3];
					const float*   src = &t.sum[static_cast<std::size_t>(y) * ew * 3];
					const float    wy = t.iy > 0 && y < kFeather ? smooth((y + 0.5F) / kFeather) : 1.0F;  // fade in over the tile above's strip
					for (std::uint32_t x = 0; x < ew; ++x, dst += 3, src += 3) {
						const float wx = t.ix > 0 && x < kFeather ? smooth((x + 0.5F) / kFeather) : 1.0F;
						const float a = wy * wx;
						for (int c = 0; c < 3; ++c) {
							const float v = std::clamp(LinearToSrgb(src[c] * inv), 0.0F, 1.0F) * 65535.0F;  // (the sum is linear)
							dst[c] = static_cast<std::uint16_t>(std::clamp(dst[c] * (1 - a) + v * a + 0.5F, 0.0F, 65535.0F));
						}
					}
				}
				t.got = 0;
			}
			if (++t.ix >= t.n) {
				t.ix = 0;
				++t.iy;
			}
			if (t.iy >= t.n || t.failed) {
				t.done = true;
				return;
			}
			AimPanTile(0);
			t.wait = 3 * kSettleFrames;
			NotifyProgress(std::format("Shooting tile {}/{}", t.iy * t.n + t.ix + 1, t.n * t.n));
			return;
		}
		if (_tiled.got == 0) _tiled.acc.Reset(w, h);
		float weight = 1.0F;
		if (_tiled.clean > 1 && _jitterTent) {
			double jx, jy;
			HaltonJitter(_tiled.got, jx, jy);
			weight = static_cast<float>(JitterWeight(jx * 2 * _jitterRadius, jy * 2 * _jitterRadius, _jitterRadius));
		}
		if (!_tiled.acc.Add(data, pitch, fmt, weight)) {
			_tiled.failed = true;
		} else if (++_tiled.got < _tiled.clean) {
			// more frames of this tile: its own sub-pixel offset, a couple of frames to show
			ApplyJitter(_tiled.got);
			_tiled.wait = _tiled.longExp ? 0 : 2;  // (a long exposure takes every frame)
			NotifyProgress(std::format("Shooting tile {}/{}  frame {}/{}", _tiled.iy * _tiled.n + _tiled.ix + 1, _tiled.n * _tiled.n, _tiled.got + 1, _tiled.clean));
			return;
		} else {
			_tiled.got = 0;
			const auto        px = _tiled.acc.ResolveRgb16();
			const std::size_t bigW = static_cast<std::size_t>(w) * _tiled.n, row = static_cast<std::size_t>(w) * 3;
			if (_tiled.pan) {
				// straighten the turned tile: every pixel of its part of the big image looks along a ray of the photo's camera;
				// where that ray lands in the tile camera's picture is the colour (bilinear)
				const auto&       t = _tiled;
				const std::size_t bigH = static_cast<std::size_t>(h) * t.n;
				for (std::uint32_t y = 0; y < h; ++y) {
					const std::size_t Y = static_cast<std::size_t>(t.iy) * h + y;
					const double      ty = t.tanY * (1.0 - (Y + 0.5) / bigH * 2.0);
					for (std::uint32_t x = 0; x < w; ++x) {
						const std::size_t X = static_cast<std::size_t>(t.ix) * w + x;
						const double      tx = t.tanX * ((X + 0.5) / bigW * 2.0 - 1.0);
						double            ray[3];
						for (int i = 0; i < 3; ++i) ray[i] = t.mr[i] * tx + t.mu[i] * ty + t.mf[i];
						const double den = Dot(ray, t.tf);
						const double fx = std::clamp((Dot(ray, t.tr) / den / t.tileTanX + 1.0) * 0.5 * w - 0.5, 0.0, w - 1.001);
						const double fy = std::clamp((1.0 - Dot(ray, t.tu) / den / t.tileTanY) * 0.5 * h - 0.5, 0.0, h - 1.001);
						const auto   x0 = static_cast<std::size_t>(fx), y0 = static_cast<std::size_t>(fy);
						const double ax = fx - x0, ay = fy - y0;
						const std::uint16_t* p00 = &px[(y0 * w + x0) * 3];
						const std::uint16_t* p10 = p00 + 3;
						const std::uint16_t* p01 = p00 + row;
						const std::uint16_t* p11 = p01 + 3;
						std::uint16_t*       dst = &_tiled.big[(Y * bigW + X) * 3];
						for (int c = 0; c < 3; ++c)
							dst[c] = static_cast<std::uint16_t>((p00[c] * (1 - ax) + p10[c] * ax) * (1 - ay) + (p01[c] * (1 - ax) + p11[c] * ax) * ay + 0.5);
					}
				}
			} else
			for (std::uint32_t y = 0; y < h; ++y) {
				const std::size_t dst = ((static_cast<std::size_t>(_tiled.iy) * h + y) * bigW + static_cast<std::size_t>(_tiled.ix) * w) * 3;
				std::copy_n(px.begin() + static_cast<std::ptrdiff_t>(y * row), row, _tiled.big.begin() + static_cast<std::ptrdiff_t>(dst));
			}
		}
		// next tile
		if (++_tiled.ix >= _tiled.n) {
			_tiled.ix = 0;
			++_tiled.iy;
		}
		if (_tiled.iy >= _tiled.n || _tiled.failed) {
			_tiled.done = true;  // finished on the next frame (outside the renderer's capture callback)
			return;
		}
		if (_tiled.pan) AimPanTile();
		else ucam::SetTile(_tiled.n, _tiled.ix, _tiled.iy);
		if (_tiled.clean > 1) ApplyJitter(0);
		_tiled.wait = (_tiled.pan ? 3 : 1) * kSettleFrames;
		NotifyProgress(std::format("Shooting tile {}/{}", _tiled.iy * _tiled.n + _tiled.ix + 1, _tiled.n * _tiled.n));
	}

	void Photomode::UpdateTiledShot()
	{
		if (TiledActive() && _tiled.done) EndTiledShot(!_tiled.failed);
	}

	void Photomode::EndTiledShot(bool save)
	{
		if (_tiled.pan) {  // the camera and the lens the photo was framed with
			_adapter.SetCamera(_tiled.base);
			_adapter.SetHorizontalFov(_tiled.base.hfovDeg);
			_sentHfov = -1;  // (the lens setting is sent again)
			ApplyFov();
			if (_tiled.floated) _adapter.SetFreeCamera(false);
		} else ucam::SetTile(1, 0, 0);
		ucam::SetJitter(0, 0);
		if (_tiled.unfreeze) FreezeTime(false);
		if (_tiled.refreeze) FreezeTime(true);
		if (save) {
			const std::uint32_t bw = _tiled.w * _tiled.n, bh = _tiled.h * _tiled.n;
			// the framing the viewfinder showed: the lens crop (no FOV control) and the aspect, cut out of the full image
			const auto zw = static_cast<std::uint32_t>(bw / _tiled.zoom) & ~1u, zh = static_cast<std::uint32_t>(bh / _tiled.zoom) & ~1u;
			const std::uint32_t zx = (bw - zw) / 2, zy = (bh - zh) / 2;
			const auto crop = cam::CropRect(static_cast<int>(zw), static_cast<int>(zh), _cs.aspect);
			const std::uint32_t cx = zx + static_cast<std::uint32_t>(crop.x), cy = zy + static_cast<std::uint32_t>(crop.y);
			const auto cw = static_cast<std::uint32_t>(crop.w), ch = static_cast<std::uint32_t>(crop.h);
			std::vector<std::uint16_t> out;
			if (cw == bw && ch == bh) out = std::move(_tiled.big);
			else {
				try {  // (a second buffer nearly as big as the photo: running out of memory must end the shot, not the game)
					out.resize(static_cast<std::size_t>(cw) * ch * 3);
				} catch (...) {
					Notify("Not enough memory for a tiled photo that big", true);
					_tiled = {};
					return;
				}
				for (std::uint32_t y = 0; y < ch; ++y)
					std::copy_n(_tiled.big.begin() + static_cast<std::ptrdiff_t>((static_cast<std::size_t>(cy + y) * bw + cx) * 3), static_cast<std::size_t>(cw) * 3,
						out.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * cw * 3));
			}
			const auto path = MakeCapturePath(_cfg.OutputDir(), _exeStem, std::format(L"tiled{}x{}", _tiled.n, _tiled.n));
			const auto u8 = path.filename().u8string();
			Notify(std::format("Tiled photo {}x{} captured, saving...", cw, ch));
			SavePng16Async(path, cw, ch, std::move(out), [this, name = std::string(u8.begin(), u8.end())](bool ok) {
				Notify(ok ? "Saved " + name : "Saving failed: " + name, !ok);
			});
		} else if (_tiled.failed) {
			Notify("Tiled photo failed (see the log)", true);
		}
		_tiled = {};
	}
}
