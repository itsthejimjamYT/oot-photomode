// The camera UI, ported from the Realistic Digital Camera mod (PhotoOverlay.java + PhotoPanelScreen.java):
// a viewfinder (framing bars, grid, focus mark, light meter, histogram, settings readout) and a settings
// panel docked along the bottom with tabs and a row of cells. Scroll a cell to step it, click it for the full
// list, middle-click to reset it. Drawn with ImGui draw lists; all layout values are the mod's GUI pixels.
#include "CameraMath.h"
#include "FilmRecipes.h"
#include "CameraModel.h"
#include "Depth.h"
#include "HudFilter.h"
#include "Log.h"
#include "LoaderInstall.h"
#include "Photomode.h"
#include "TimeHook.h"
#include "HookshotAdapter.h"
#include "UniversalCamera.h"
#include "VkHook.h"
#include <windows.h>
#include <shellapi.h>

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <sstream>

namespace pm
{
	namespace
	{
		// PhotoPanelScreen / PhotoOverlay colours (ARGB)
		constexpr std::uint32_t BG = 0xD8000000, POPUP_BG = 0xF2000000, BORDER = 0x33FFFFFF, DIVIDER = 0x22FFFFFF;
		constexpr std::uint32_t LABEL_COLOR = 0xFF9A9A9A, VALUE_COLOR = 0xFFFFFFFF, ACCENT = 0xFFFFE24D, TAB_DIM = 0xFF808080;
		constexpr std::uint32_t HOVER_FILL = 0x26FFFFFF, SELECT_FILL = 0x1AFFE24D, HINT_COLOR = 0xFF808080, SUMMARY_COLOR = 0xFF6E6E6E;
		constexpr std::uint32_t BAR_COLOR = 0xFF000000, GRID_COLOR = 0x40FFFFFF, TEXT_COLOR = 0xFFFFFFFF, OVERLAY_HINT = 0xFFB0B0B0;
		constexpr std::uint32_t FOCUS_COLOR = 0x99FFFFFF, PICK_COLOR = 0xFFFFE24D;
		constexpr std::uint32_t METER_TRACK = 0x88FFFFFF, METER_OK = 0xFF6BE06B, METER_WARN = 0xFFF2C14E, METER_CLIP = 0xFFF25C5C;
		constexpr std::uint32_t ERROR_COLOR = 0xFFF25C5C;

		constexpr float TABBAR_H = 16, ROW_H = 46, PANEL_H = TABBAR_H + ROW_H;
		constexpr float POPUP_ITEM_H = 14, POPUP_MIN_W = 84;
		constexpr int   POPUP_MAX_ROWS = 10, PER_PAGE = 8;  // (the mod pages its long tab at 7; its widest row holds 9)
		constexpr float FONT = 9;  // the mod's font height in GUI pixels

		ImU32 Col(std::uint32_t argb, float alpha = 1.0F)
		{
			const auto a = static_cast<int>(((argb >> 24) & 0xFF) * std::clamp(alpha, 0.0F, 1.0F));
			return IM_COL32((argb >> 16) & 0xFF, (argb >> 8) & 0xFF, argb & 0xFF, a);
		}

		std::string Upper(std::string s)
		{
			std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
			return s;
		}

		std::string Keyname(const Hotkeys& hk, Action a) { return FormatCombo(hk.Get(a)); }

		std::vector<std::string> Labels(std::size_t n, const std::function<std::string(std::size_t)>& f)
		{
			std::vector<std::string> v;
			v.reserve(n);
			for (std::size_t i = 0; i < n; ++i) v.push_back(f(i));
			return v;
		}
	}

	// ---- Cell ------------------------------------------------------------------------------------------

	std::string Photomode::Cell::Value() const
	{
		if (value) return value();
		const auto opts = options();
		if (opts.empty()) return {};
		return opts[static_cast<std::size_t>(std::clamp(index(), 0, static_cast<int>(opts.size()) - 1))];
	}

	void Photomode::Cell::Step(int dir) const
	{
		const int n = static_cast<int>(options().size());
		if (n == 0 || Lock()) return;
		const int i = std::clamp(index() + (reversed ? -dir : dir), 0, n - 1);
		if (i != index()) select(i);
	}

	// ---- tabs ------------------------------------------------------------------------------------------

	namespace
	{
		std::string PathText(const std::filesystem::path& p)
		{
			const auto u = p.u8string();
			return std::string(u.begin(), u.end());
		}
	}

	void Photomode::BuildTabs()
	{
		using namespace cam;
		auto& s = _cs;
		auto  dirty = [this] { MarkDirty(); };

		// a list cell bound to an int field of the camera state
		auto list = [&](std::string key, std::string label, std::vector<std::string> opts, int* field, int def,
						std::function<void()> after = nullptr, std::function<int()> lock = nullptr) {
			Cell c;
			c.key = std::move(key);
			c.label = std::move(label);
			c.options = [opts] { return opts; };
			c.index = [field] { return *field; };
			c.select = [field, after, dirty](int i) {
				*field = i;
				if (after) after();
				dirty();
			};
			c.reset = [field, def, after, dirty] {
				*field = def;
				if (after) after();
				dirty();
			};
			c.lock = std::move(lock);
			return c;
		};
		auto toggle = [&](std::string key, std::string label, bool* field, bool def, std::vector<std::string> names = { "Off", "On" }) {
			Cell c;
			c.key = std::move(key);
			c.label = std::move(label);
			c.options = [names] { return names; };
			c.index = [field] { return *field ? 1 : 0; };
			c.select = [field, dirty](int i) {
				*field = i == 1;
				dirty();
			};
			c.reset = [field, def, dirty] {
				*field = def;
				dirty();
			};
			return c;
		};
		auto needs = [this](std::uint32_t cap) { return std::function<int()>([this, cap] { return _adapter.Has(cap) ? 0 : 2; }); };
		// a button cell: click runs it, middle-click resets
		auto action = [](std::string label, std::function<std::string()> value, std::function<void()> click, std::function<void()> reset = nullptr) {
			Cell c;
			c.label = std::move(label);
			c.options = [] { return std::vector<std::string>{}; };
			c.index = [] { return 0; };
			c.select = [](int) {};
			c.reset = reset ? std::move(reset) : [] {};
			c.value = std::move(value);
			c.click = std::move(click);
			return c;
		};

		const auto fstops = Labels(kFStops.size(), [](std::size_t i) { return "f/" + FLabel(kFStops[i]); });
		const auto shutters = Labels(kShutters.size(), [](std::size_t i) { return ShutterLabel(kShutters[i]); });
		const auto evs = Labels(kEvCount, [](std::size_t i) { return EvLabel(-kEvLimit + static_cast<double>(i) * kEvStep); });
		const auto wbs = Labels(kWbKelvin.size(), [](std::size_t i) { return std::format("{}K", kWbKelvin[i]); });
		const auto nds = Labels(kNd.size(), [](std::size_t i) { return std::string(kNd[i].label); });
		const auto modes = Labels(kModes.size(), [](std::size_t i) { return std::string(kModes[i]); });

		// ---- EXPOSURE
		Tab exposure{ "Exposure" };
		exposure.cells.push_back(list("mode", "Mode", modes, &s.mode, 3));
		exposure.cells.push_back(list("aperture", "Aperture", fstops, &s.aperture, kApertureBase, nullptr, [&s] { return ApertureAuto(s) ? 1 : 0; }));
		exposure.cells.push_back(list("shutter", "Shutter", shutters, &s.shutter, kShutterBase, nullptr, [&s] { return ShutterAuto(s) ? 1 : 0; }));
		exposure.cells.back().reversed = true;  // scroll up = a faster shutter (1/1000 -> 1/1250)
		{
			Cell iso;
			iso.key = "iso";
			iso.label = "ISO";
			std::vector<std::string> opts{ "AUTO" };
			for (int v : kIsos) opts.push_back(std::to_string(v));
			iso.options = [opts] { return opts; };
			iso.index = [&s] { return s.autoIso ? 0 : s.iso + 1; };
			iso.select = [&s, dirty](int i) {
				s.autoIso = i == 0;
				if (i > 0) s.iso = i - 1;
				dirty();
			};
			iso.reset = [&s, dirty] {
				s.autoIso = false;
				s.iso = kIsoBase;
				dirty();
			};
			iso.value = [&s] { return s.autoIso ? std::format("AUTO {}", Iso(s)) : std::to_string(Iso(s)); };
			exposure.cells.push_back(std::move(iso));
		}
		exposure.cells.push_back(list("exposure", "Exposure", evs, &s.ev, kEvBase));
		exposure.cells.push_back(list("white_balance", "White Bal", wbs, &s.wb, kWbBase));
		exposure.cells.push_back(list("nd_filter", "ND Filter", nds, &s.nd, 0));
		{
			// Games brighten their night (and dim their noon) so you can play: the picture says nothing about how much light
			// the scene would really have. This tells the camera, so night needs a slow shutter or a high ISO as it would.
			Cell c = list("scene_light_auto", "Scene Light", Labels(kSceneLight.size(), [](std::size_t i) { return std::string(kSceneLight[i].label); }), &s.sceneLight, 0);
			c.hint = [] { return std::string("How much light the scene would really have (games brighten their nights). Auto follows the game's clock where it can be read."); };
			exposure.cells.push_back(std::move(c));
		}
		// Real Exposure: On = aperture, shutter and ISO brighten and darken the picture like a real camera. Off = they only
		// do their other jobs (aperture: blur; shutter: motion blur; ISO: grain) and Exposure (EV) alone sets brightness.
		exposure.cells.push_back(toggle("real_exposure", "Realistic Exposure", &_exposureLinked, false));
		exposure.cells.push_back(toggle("freeze_on_open", "Freeze When Opened", &_freezeOnOpen, false));
		exposure.cells.push_back(toggle("camera_collision", "Camera Collision", &_camCollision, true));
		exposure.cells.push_back(list("camera_range", "Cam Range", { "5 m", "10 m", "15 m", "30 m", "No limit" }, &_rangeIndex, 4));


		// ---- LENS (the creative camera: one 14-600 mm zoom)
		Tab lens{ "Lens" };
		{
			Cell focal;
			focal.key = "focal_length";
			focal.label = "Focal";
			const auto stops = FocalStops(LensOf(s));
			const auto opts = Labels(stops.size(), [stops](std::size_t i) { return std::format("{:.0f}mm", stops[i]); });
			focal.options = [opts] { return opts; };
			focal.index = [stops, &s] {
				int best = 0;
				for (int i = 0; i < static_cast<int>(stops.size()); ++i) {
					if (std::abs(stops[static_cast<std::size_t>(i)] - s.focalMm) < std::abs(stops[static_cast<std::size_t>(best)] - s.focalMm)) best = i;
				}
				return best;
			};
			focal.select = [this, stops, &s, dirty](int i) {
				s.focalMm = stops[static_cast<std::size_t>(i)];
				ApplyFov();
				dirty();
			};
			focal.reset = [this, &s, dirty] {
				s.focalMm = 50;
				ApplyFov();
				dirty();
			};
			focal.value = [&s] { return std::format("{:.0f}mm", s.focalMm); };
			lens.cells.push_back(std::move(focal));
		}
		{
			const auto sensors = SensorFormats();
			static constexpr const char* kShort[] = { "Full Frame", "APS-C", "APS-C Canon", "Micro 4/3", "Super 35", "Medium Fmt", "1-inch" };
			const auto opts = Labels(sensors.size(), [](std::size_t i) { return std::string(i < std::size(kShort) ? kShort[i] : "Sensor"); });
			lens.cells.push_back(list("sensor", "Sensor", opts, &s.sensor, 0, [this] { ApplyFov(); }));
		}
		{
			Cell focus;
			focus.key = "focus_mode";  // (new key: autofocus is the default)
			focus.label = "Focus";
			std::vector<std::string> opts{ "AF Point" };
			for (double m : kFocusM) opts.push_back(FocusLabel(m));
			focus.options = [opts] { return opts; };
			focus.index = [this, &s] { return _afMode ? 0 : s.focus + 1; };
			focus.select = [this, &s, dirty](int i) {
				_afMode = i == 0;
				if (i > 0) s.focus = i - 1;
				dirty();
			};
			focus.reset = [this, &s, dirty] {
				_afMode = true;
				s.focus = 6;
				dirty();
			};
			focus.value = [this, &s] {
				if (_afMode) return std::string(_adapter.Has(PM_CAP_TRACE) || depth::GetStatus().found ? "AF Point" : "AF n/a");
				return FocusLabel(kFocusM[static_cast<std::size_t>(s.focus)]);
			};
			lens.cells.push_back(std::move(focus));
		}
		lens.cells.push_back(toggle("dof", "Depth of Field", &s.dof, true));  // (new key: on by default for everyone)
		// without an adapter that sets the FOV: longer lenses magnify the centre of the frame (hotsample for full detail)
		lens.cells.push_back(list("bokeh_quality", "Bokeh", Labels(kBokehSamples.size(), [](std::size_t i) { return std::format("{} samples", kBokehSamples[i]); }), &s.bokeh, 1));

		// ---- FILM: the camera mod's film recipes
		Tab filmTab{ "Film" };
		{
			std::vector<std::string> names;
			for (const auto& r : film::Recipes()) names.emplace_back(r.name);
			filmTab.cells.push_back(list("recipe", "Recipe", names, &_recipe, 0));
			std::vector<std::string> pct;
			for (int p = 0; p <= 150; p += 10) pct.push_back(std::format("{}%", p));
			Cell c = list("recipe_strength", "Strength", pct, nullptr, 10);
			c.index = [this] { return _recipeStrength / 10; };
			c.select = [this](int i) { _recipeStrength = i * 10; MarkDirty(); };
			c.reset = [this] { _recipeStrength = 100; MarkDirty(); };
			filmTab.cells.push_back(std::move(c));
		}
		{
			const auto values = Labels(11, [](std::size_t i) { return std::format("{:+}", static_cast<int>(i) - 5); });
			auto grade = [&](const char* key, const char* label, int& field) {
				Cell c;
				c.key = key;
				c.label = label;
				c.options = [values] { return values; };
				c.index = [&field] { return field + 5; };
				c.select = [this, &field](int i) { field = i - 5; _lutKey = -1; MarkDirty(); };
				c.reset = [select = c.select] { select(5); };
				filmTab.cells.push_back(std::move(c));
			};
			grade("grade_highlights", "Highlights", _gradeAdjustments.highlights);
			grade("grade_shadows", "Shadows", _gradeAdjustments.shadows);
			grade("grade_saturation", "Saturation", _gradeAdjustments.saturation);
			grade("grade_warmth", "Warmth", _gradeAdjustments.warmth);
			grade("grade_clarity", "Clarity", _gradeAdjustments.clarity);
			{
				const auto grainVals = Labels(21, [](std::size_t i) { return std::format("{}%", i * 5); });
				Cell gc;
				gc.key = "grade_grain";
				gc.label = "Grain";
				gc.options = [grainVals] { return grainVals; };
				gc.index = [this] { return std::clamp(_grainAmount / 5, 0, 20); };
				gc.select = [this](int i) { _grainAmount = std::clamp(i * 5, 0, 100); MarkDirty(); };
				gc.reset = [this] { _grainAmount = 0; MarkDirty(); };
				filmTab.cells.push_back(std::move(gc));
			}
			{
				const auto sizes = GrainSizes();
				std::vector<std::string> names;
				for (float s : sizes) names.push_back(std::format("{:g}x", s));
				filmTab.cells.push_back(list("grade_grain_size2", "Grain Size", names, &_grainSize, 0));  // (new key: was Small / Large)
				const auto pctVals = Labels(21, [](std::size_t i) { return std::format("{}%", i * 5); });
				Cell rc;
				rc.key = "grade_grain_rough";
				rc.label = "Grain Roughness";
				rc.options = [pctVals] { return pctVals; };
				rc.index = [this] { return std::clamp(_grainRough / 5, 0, 20); };
				rc.select = [this](int i) { _grainRough = std::clamp(i * 5, 0, 100); MarkDirty(); };
				rc.reset = [this] { _grainRough = 50; MarkDirty(); };
				filmTab.cells.push_back(std::move(rc));
				const auto vigVals = Labels(41, [](std::size_t i) { const int v = static_cast<int>(i) * 5 - 100; return v == 0 ? std::string("0") : std::format("{:+}", v); });
				Cell vc;
				vc.key = "grade_vignette";
				vc.label = "Vignette";
				vc.options = [vigVals] { return vigVals; };
				vc.index = [this] { return std::clamp((_vignette + 100) / 5, 0, 40); };
				vc.select = [this](int i) { _vignette = std::clamp(i * 5 - 100, -100, 100); MarkDirty(); };
				vc.reset = [this] { _vignette = 0; MarkDirty(); };
				filmTab.cells.push_back(std::move(vc));
			}
			// ---- LENS EFFECTS (bloom, chromatic aberration: LensFx.cpp, film.glsl "LENS EFFECTS"; Vulkan only)
			{
				const auto pct = Labels(21, [](std::size_t i) { return std::format("{}%", i * 5); });
				auto percent = [&](const char* key, const char* label, int* field, int def) {
					Cell c;
					c.key = key;
					c.label = label;
					c.options = [pct] { return pct; };
					c.index = [field] { return std::clamp(*field / 5, 0, 20); };
					c.select = [this, field](int i) { *field = std::clamp(i * 5, 0, 100); MarkDirty(); };
					c.reset = [this, field, def] { *field = def; MarkDirty(); };
					return c;
				};
				filmTab.cells.push_back(toggle("lens_bloom", "Bloom", &_bloomOn, false));
				filmTab.cells.push_back(percent("lens_bloom_strength", "Bloom Strength", &_bloomStrength, 30));
				filmTab.cells.push_back(percent("lens_bloom_size", "Bloom Size", &_bloomSize, 50));
				filmTab.cells.push_back(percent("lens_bloom_threshold", "Bloom Threshold", &_bloomThreshold, 60));
				filmTab.cells.push_back(toggle("lens_chromatic", "Chromatic Aberration", &_caOn, false));
				filmTab.cells.push_back(percent("lens_chromatic_strength", "CA Strength", &_caStrength, 30));
			}
			// ---- end LENS EFFECTS
			filmTab.cells.push_back(action("Save / Export Recipe", [] { return std::string("Save"); }, [this] { OpenRecipeDialog(true); }));
			filmTab.cells.push_back(action("Import Recipe", [] { return std::string("Open"); }, [this] { OpenRecipeDialog(false); }));
		}

		Tab editor{ "Editor" };
		const auto addGrade = [&](int section, std::string key, std::string label, int& field, int min = -100, int max = 100,
			int initial = 0, bool hue = false, float scale = 1.0F) {
			Cell c;
			c.key = "editor_" + key;
			c.label = std::move(label);
			c.options = [min, max, hue, scale] {
				return Labels(max - min + 1, [=](std::size_t i) {
					const int value = static_cast<int>(i) + min;
					if (hue) return std::format("{} deg", value);
					if (scale != 1.0F) return std::format("{:+.2f}", value * scale);
					return min < 0 ? std::format("{:+}", value) : std::to_string(value);
				});
			};
			c.index = [&field, min] { return field - min; };
			c.select = [this, &field, min](int i) {
				const int next = min + i;
				if (field == next) return;
				field = next;
				_lutKey = -1;
				MarkDirty();
			};
			c.reset = [select = c.select, initial, min] { select(initial - min); };
			c.value = [&field, min, hue, scale] {
				if (hue) return std::format("{} deg", field);
				if (scale != 1.0F) return std::format("{:+.2f}", field * scale);
				return min < 0 ? std::format("{:+}", field) : std::to_string(field);
			};
			c.editorSection = section;
			c.editorSteps = max - min;
			// (where the field sits in film::Adjustments, so a mask layer edits the same field of its own Adjustments)
			c.gradeOffset = reinterpret_cast<char*>(&field) - reinterpret_cast<char*>(&_gradeAdjustments);
			if (c.gradeOffset < 0 || c.gradeOffset >= static_cast<std::ptrdiff_t>(sizeof(film::Adjustments))) c.gradeOffset = -1;
			c.gradeMin = min;
			c.gradeInitial = initial;
			c.gradeText = [min, hue, scale](int v) {
				if (hue) return std::format("{} deg", v);
				if (scale != 1.0F) return std::format("{:+.2f}", v * scale);
				return min < 0 ? std::format("{:+}", v) : std::to_string(v);
			};
			c.hueSlider = hue;
			editor.cells.push_back(std::move(c));
		};
		auto& grade = _gradeAdjustments;
		addGrade(0, "temperature", "Temperature", grade.temperature);
		addGrade(0, "tint", "Tint", grade.tint);
		addGrade(0, "exposure", "Exposure (EV)", grade.exposure, -200, 200, 0, false, 0.025F);
		addGrade(0, "contrast", "Contrast", grade.contrast);
		addGrade(0, "highlights", "Highlights", grade.basicHighlights);
		addGrade(0, "shadows", "Shadows", grade.basicShadows);
		addGrade(0, "whites", "Whites", grade.whites);
		addGrade(0, "blacks", "Blacks", grade.blacks);
		addGrade(0, "clarity", "Clarity", grade.basicClarity);
		addGrade(0, "vibrance", "Vibrance", grade.vibrance);
		addGrade(0, "saturation", "Saturation", grade.basicSaturation);
		addGrade(1, "curve_darks", "Darks", grade.curve[0]);
		addGrade(1, "curve_shadows", "Shadows", grade.curve[1]);
		addGrade(1, "curve_lights", "Lights", grade.curve[2]);
		addGrade(1, "curve_highlights", "Highlights", grade.curve[3]);
		constexpr std::array mixerNames{ "Red", "Orange", "Yellow", "Green", "Aqua", "Blue", "Purple", "Magenta" };
		constexpr std::array attributes{ "Hue", "Saturation", "Luminance" };
		for (int attribute = 0; attribute < 3; ++attribute)
			for (std::size_t color = 0; color < mixerNames.size(); ++color)
				addGrade(2 + attribute, std::format("hsl_{}_{}", color, attribute), mixerNames[color], grade.mixer[color][attribute]);
		constexpr std::array zones{ "Shadows", "Midtones", "Highlights" };
		constexpr std::array primaryNames{ "Red", "Green", "Blue" };
		addGrade(6, "calibration_tint", "Shadows Tint", grade.calibrationTint);
		for (int i = 0; i < 3; ++i) {
			addGrade(5, std::format("grade_{}_hue", i), std::format("{} Hue", zones[i]), grade.gradeHue[i], 0, 359, 0, true);
			addGrade(5, std::format("grade_{}_amount", i), std::format("{} Saturation", zones[i]), grade.gradeAmount[i], 0, 100);
			addGrade(5, std::format("grade_{}_luminance", i), std::format("{} Luminance", zones[i]), grade.gradeLuminance[i]);
			for (int attribute = 0; attribute < 3; ++attribute)
				addGrade(6, std::format("primary_{}_{}", i, attribute), std::format("{} {}", primaryNames[i], attributes[attribute]),
					grade.calibration[i][attribute]);
		}
		addGrade(5, "grade_balance", "Balance", grade.gradeBalance);
		addGrade(7, "lut_amount", "LUT Amount (%)", grade.lutAmount, 0, 100, 100);
		// (the old single grade mask, "Masking", is gone: masks are layers now, added with the + by the EDITOR title)

		// ---- FRAME
		Tab frame{ "Frame" };
		frame.cells.push_back(list("aspect", "Aspect", Labels(kAspects.size(), [](std::size_t i) { return std::string(kAspects[i].label); }), &s.aspect, kAspectBase));
		// vertical aspects: render the game sideways for the full long side (adapters with a view roll), or crop the frame
		frame.cells.push_back(list("vertical", "Vertical", { "Rotate", "Crop" }, &_vertical, 0));
		frame.cells.push_back(toggle("motion_blur", "Motion Blur", &s.shutterBlur, true));
		frame.cells.push_back(list("subframes", "Sub-frames", Labels(kSubframes.size(), [](std::size_t i) { return i == 0 ? std::string("Auto") : std::to_string(kSubframes[i]); }), &s.subframes, 0));
		frame.cells.push_back(list("settle", "Settle", Labels(9, [](std::size_t i) { return std::format("{} fr", i); }), &s.settle, 2));
		// ---- WP-B cells begin
		// Clean Shot: a photo averages this many frames with time frozen (the game's temporal jitter, dither and hair noise cancel)
		frame.cells.push_back(list("clean_shot", "Clean Shot",
			Labels(kCleanShotFrames.size(), [](std::size_t i) { return i == 0 ? std::string("Off") : std::format("{} frames", kCleanShotFrames[i]); }), &s.cleanShot, kCleanShotDefault));
		// Camera control (per game, saved in the ini; default Game's): Game's = photomode sits on top of the game's own photo mode and
		// leaves its camera, time and keys alone; Ours = opening photomode freezes time and floats the camera (for games with no photo mode)
		{
			Cell c;
			c.key = "";
			c.label = "Camera Control";
			c.options = [] { return std::vector<std::string>{ "Game's", "Ours" }; };
			c.index = [this] { return CamOurs() ? 1 : 0; };
			c.select = [this](int i) { SetCamControl(i); };
			c.reset = [this] { SetCamControl(0); };
			frame.cells.push_back(std::move(c));
		}
		// ---- WP-B cells end
		{
			// the photo's resolution: the game renders this big for the shot only (within video memory), then goes back
			Cell c = list("photo_size", "Photo Size", { "Screen", "2x", "3x", "4x" }, &_photoSize, 0, [this] {
				_tileCount = std::clamp(_photoSize, 0, 3);
			});
			c.value = [this] {
				static constexpr const char* kN[] = { "Screen", "2x", "3x", "4x" };
				const int i = std::clamp(_photoSize, 0, 3);
				// the photo's own size: the frame's aspect cut from the screen, times the size
				const auto crop = WantRotate() ? cam::CropRect(static_cast<int>(_bbHeight), static_cast<int>(_bbWidth), _cs.aspect)
				                               : cam::CropRect(static_cast<int>(_bbWidth), static_cast<int>(_bbHeight), _cs.aspect);
				if (i <= 3) return std::format("{} {}x{}", kN[i], crop.w * (i + 1), crop.h * (i + 1));
				return std::string(kN[i]);
			};
			frame.cells.push_back(std::move(c));
		}
		{
			// far bigger photos without more video memory: the frame is shot as n x n screen-sized tiles (time frozen,
			// through the free camera's shader patch) and stitched
			Cell c = list("tiled_shot", "Tiled Shot", { "Off", "2x2", "3x3", "4x4", "6x6", "8x8" }, &_tileCount, 0, [this] {
				_photoSize = std::clamp(_tileCount, 0, 3);
			});
			c.value = [this] {
				static constexpr int kT[] = { 0, 2, 3, 4, 6, 8 };
				const int n = kT[std::clamp(_tileCount, 0, 5)];
				if (!CanTileAny()) return std::string(_tileCount ? "needs free cam" : "Off");
				return n ? std::format("{0}x{0} {1}x{2}", n, _bbWidth * n, _bbHeight * n) : std::string("Off");
			};
			c.lock = [this] { return CanTileAny() ? 0 : 2; };
			frame.cells.push_back(std::move(c));
		}
		frame.cells.push_back(toggle("png_16bit", "Format", &_png16, true, { "PNG 8-bit", "PNG 16-bit" }));
		{
			Cell c = action("Save To", [this] {
				auto s = PathText(_cfg.OutputDir());
				return s.size() > 15 ? "..." + s.substr(s.size() - 12) : s;
			}, [this] { PickOutputFolder(); }, [this] {
				_cfg.s.outputDir.clear();  // middle-click: back to dist\captures
				Notify("Photos go to " + PathText(_cfg.OutputDir()));
				MarkDirty();
			});
			frame.cells.push_back(std::move(c));
		}
		frame.cells.push_back(toggle("hide_hud_in_photos", "Hide HUD", &s.hideHud, true));

		// ---- DISPLAY
		Tab display{ "Display" };
		display.cells.push_back(list("grid", "Grid", Labels(kGrids.size(), [](std::size_t i) { return std::string(kGrids[i]); }), &s.grid, 1));
		display.cells.push_back(list("histogram", "Histogram", Labels(kHistogramModes.size(), [](std::size_t i) { return std::string(kHistogramModes[i]); }), &s.histogram, 1));
		display.cells.push_back(toggle("meter", "Meter", &s.meter, true));
		display.cells.push_back(toggle("fps_counter", "FPS Counter", &_fpsCounter, true));
		display.cells.push_back(list("metering", "Metering", Labels(kMetering.size(), [](std::size_t i) { return std::string(kMetering[i]); }), &s.metering, 1));
		display.cells.push_back(list("overlay", "Overlay", Labels(kAnchors.size(), [](std::size_t i) { return std::string(kAnchors[i]); }), &s.anchor, 0));
		display.cells.push_back(list("opacity", "Opacity", { "100%", "75%", "50%", "25%" }, &s.opacity, 0));
		display.cells.back().reversed = true;  // scroll up = more opaque (25% -> 100%)
		display.cells.push_back(list("ui_size", "UI Size", { "Small", "Medium", "Large" }, &_uiSize, 1));

		// ---- RIG: what the camera body can't do on its own (needs an adapter)
		Tab rig{ "Rig" };
		// universal fallbacks for games without an adapter (TimeHook.h, HudFilter.h); off until tried in a game
		// saved per game ([universal] <name>.<exe> = On), never globally: a fallback that works in one game may not in another
		auto UniversalCell = [this](std::string name, std::string label, std::uint32_t cap, std::function<bool(bool)> enable,
								 std::function<bool()> enabled, std::function<void()> dirtyFn) {
			std::string exe;
			for (const wchar_t ch : _exeStem) exe += ch < 128 ? static_cast<char>(ch) : '_';
			const std::string iniKey = name + "." + exe;
			if (_cfg.Value("universal", iniKey).value_or("Off") == "On" && enable(true)) log::Info("{} is on for this game (settings)", label);
			Cell c;
			c.label = std::move(label);
			c.options = [] { return std::vector<std::string>{ "Off", "On" }; };
			c.index = [enabled] { return enabled() ? 1 : 0; };
			c.select = [this, enable, enabled, dirtyFn, iniKey](int i) {
				if (!enable(i == 1)) Notify("Universal fallback failed to start (see the log)", true);
				_cfg.SetValue("universal", iniKey, enabled() ? "On" : "Off");
				dirtyFn();
			};
			c.reset = [this, enable, dirtyFn, iniKey] {
				enable(false);
				_cfg.SetValue("universal", iniKey, "Off");
				dirtyFn();
			};
			c.value = [this, cap, enabled] { return _adapter.Native(cap) ? std::string("adapter") : std::string(enabled() ? "On" : "Off"); };
			c.lock = [this, cap] { return _adapter.Native(cap) ? 2 : 0; };
			return c;
		};
		rig.cells.push_back(UniversalCell("universal_time", "Universal Time", PM_CAP_FREEZE, [](bool on) { return timehook::Enable(on); },
			[] { return timehook::Enabled(); }, dirty));
		rig.cells.push_back(UniversalCell("universal_hud", "Universal HUD", PM_CAP_HUD, [](bool on) { return hud::Enable(on); },
			[] { return hud::Enabled(); }, dirty));
		// patched vertex shaders (UniversalCamera.h); takes effect fully after a game restart (shaders are patched as created)
		rig.cells.push_back(toggle("flip_vertical", "Flip Up/Down", &_flipVertical, false));  // free camera up / down mirrored in this game
		rig.cells.push_back(UniversalCell("universal_camera", "Universal Camera (beta)", PM_CAP_FREECAM, [](bool on) { return ucam::Enable(on); },
			[] { return ucam::Enabled(); }, dirty));
		// attached after the game started? One click starts the game again with photomode in from the first moment
		// (what the universal camera and Vulkan need). Two clicks, because unsaved progress is lost.
		{
			// a small loader in the game's folder (like ReShade's): the game then starts with photomode asleep inside,
			// so attaching later has the free camera, Vulkan and depth without a restart
			Cell c;
			c.label = "Always Ready";
			c.options = [] { return std::vector<std::string>{ "Off", "On" }; };
			c.index = [] { return loader::GetState() == loader::State::Installed ? 1 : 0; };
			c.select = [this](int i) {
				std::string why;
				// the choice is remembered per game: Off stays off (photomode installs it by itself otherwise)
				_cfg.SetValue("universal", "always_ready." + ExeKey(), i == 1 ? "On" : "Off");
				MarkDirty();
				if (i == 1) {
					if (loader::Install(why)) Notify("Always Ready: on. From the next start of this game, just attach.");
					else Notify("Always Ready: " + why, true);
				} else if (loader::Remove(why)) Notify("Always Ready: off for this game (loader removed from its folder)");
				else Notify("Always Ready: " + why, true);
			};
			c.reset = [] { std::string why; loader::Remove(why); };
			c.value = [] {
				const auto s = loader::GetState();
				return std::string(s == loader::State::Installed ? "On" : s == loader::State::OtherMod ? "other mod" : "Off");
			};
			c.lock = [] { return loader::GetState() == loader::State::OtherMod ? 2 : 0; };
			rig.cells.push_back(std::move(c));
		}
		rig.cells.push_back(action("Restart Game", [this] { return _now - _restartArmed < 5.0 ? std::string("click again") : std::string("w/ photomode"); },
			[this] { RestartGame(); }));
		// Poses and faces come from the player's own game (the bank is game data and is not shipped): one click records them.
		rig.cells.push_back(action("Build Pose Bank", [this] { return PoseBankBuildStatus(); }, [this] { StartPoseBankBuild(); }));
		{
			Cell c;
			c.label = "Camera";
			c.options = [] { return std::vector<std::string>{ "Player", "Floating" }; };
			c.index = [this] { return _adapter.IsFreeCamera() ? 1 : 0; };
			c.select = [this](int i) { _adapter.SetFreeCamera(i == 1); };
			c.reset = [this] { _adapter.SetFreeCamera(false); };
			c.lock = needs(PM_CAP_FREECAM);
			rig.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.label = "Time";
			c.options = [] { return std::vector<std::string>{ "Running", "Frozen" }; };
			c.index = [this] { return _adapter.IsFrozen() ? 1 : 0; };
			c.select = [this](int i) { _adapter.SetFrozen(i == 1); };
			c.reset = [this] { _adapter.SetFrozen(false); };
			c.lock = needs(PM_CAP_FREEZE);
			rig.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.label = "Time Scale";
			std::vector<std::string> opts;
			for (int e = -6; e <= 3; ++e) opts.push_back(e < 0 ? std::format("1/{}x", 1 << -e) : std::format("{}x", 1 << e));
			c.options = [opts] { return opts; };
			c.index = [this] { return std::clamp(static_cast<int>(std::lround(std::log2(_baseTimeScale))) + 6, 0, 9); };
			c.select = [this](int i) {
				_baseTimeScale = std::pow(2.0, i - 6);
				ApplyTimeScale(false);
			};
			c.reset = [this] {
				_baseTimeScale = 1.0;
				ApplyTimeScale(false);
			};
			c.lock = needs(PM_CAP_TIMESCALE);
			rig.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.key = "slow_motion";
			c.label = "Slow-Mo";
			c.options = [] { return std::vector<std::string>{ "x0.5", "x0.25", "x0.1", "x0.05", "x0.01" }; };
			c.index = [this] { return _slowIndex; };
			c.select = [this, dirty](int i) {
				_slowIndex = i;
				if (_slowMotion) ApplyTimeScale(false);
				dirty();
			};
			c.reset = [this, dirty] {
				_slowIndex = 1;
				dirty();
			};
			c.value = [this] {
				static constexpr const char* kNames[] = { "x0.5", "x0.25", "x0.1", "x0.05", "x0.01" };
				return std::string(kNames[std::clamp(_slowIndex, 0, 4)]) + (_slowMotion ? " ON" : "");
			};
			c.lock = needs(PM_CAP_TIMESCALE);
			rig.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.label = "Game HUD";
			c.options = [] { return std::vector<std::string>{ "Shown", "Hidden" }; };
			c.index = [this] { return _adapter.IsHudVisible() ? 0 : 1; };
			c.select = [this](int i) { _adapter.SetHudVisible(i == 0); };
			c.reset = [this] { _adapter.SetHudVisible(false); };
			c.lock = needs(PM_CAP_HUD);
			rig.cells.push_back(std::move(c));
		}

		// ---- DEPTH: the game's depth buffer, for live depth of field
		Tab depthTab{ "Depth" };
		{
			Cell c;
			c.label = "Depth Buffer";
			c.options = [] { return std::vector<std::string>{}; };
			c.index = [] { return 0; };
			c.select = [](int) {};
			c.reset = [] {};
			c.value = [this] {
				if (!_depthEnabled) return std::string("off");
				const auto st = depth::GetStatus();
				if (!st.found) return std::string("searching");
				return std::format("{}x{}{}", st.usedW ? st.usedW : st.width, st.usedH ? st.usedH : st.height,
					st.reversed == 1 ? " rev-Z" : st.reversed == 0 ? " std-Z" : "");
			};
			depthTab.cells.push_back(std::move(c));
		}
		depthTab.cells.push_back(toggle("find_depth", "Find Depth", &_depthEnabled, true));
		depthTab.cells.push_back(toggle("live_dof", "Live DOF", &_liveDof, true));
		depthTab.cells.push_back(list("depth_projection", "Projection", { "Auto", "Reversed", "Standard" }, &_depthProj, 0));
		depthTab.cells.push_back(list("near_plane", "Near Plane", { "0.1 mm", "0.3 mm", "1 mm", "3 mm", "1 cm", "3 cm", "5 cm", "10 cm", "20 cm", "50 cm", "1 m" }, &_nearIndex, 7));
		depthTab.cells.push_back(list("far_plane", "Far Plane", { "100 m", "300 m", "1 km", "3 km", "10 km" }, &_farIndex, 2));
		depthTab.cells.push_back(list("game_fov", "Game FOV", { "Auto", "40", "50", "60", "70", "75", "80", "85", "90", "100", "110" }, &_gameFov, 0));
		depthTab.cells.push_back(list("bokeh_boost", "Bokeh Boost", { "Off", "Low", "High" }, &_bokehBoost, 0));
		depthTab.cells.push_back(list("blur_style", "Blur Style", { "Lens", "Camera Mod" }, &_blurStyle, 0));
		// Longshot / Hookshot with time running: On = the game's frame generation stays on and the blur is drawn on each game
		// frame before it (paced to the screen; heavy blur costs game frames), Off = frame generation off while the camera is up
		// (every frame drawn by the game, not paced to the screen).
		depthTab.cells.push_back(list("smooth_motion_v4", "Smooth Motion", { "Off", "On", "Auto" }, &_fgFilmOn, 1));
		depthTab.cells.push_back(list("", "Depth View", { "Off", "Depth", "Focus" }, &_depthView, 0));

		// ---- STUDIO: depth-based backdrop and lights around the focused subject
		Tab studio{ "Relight" };  // screen-space backdrop and lights: works without an adapter
		studio.cells.push_back(list("backdrop", "Backdrop", { "Off", "Black", "White", "Grey", "Blue", "Green", "Warm", "Teal", "Custom" }, &_backdrop, 0, [this] {
			if (_backdrop > 0) {
				if (!_backdropWallInit) PlaceBackdropBehindSubject();
				if (_backdrop < 8) SyncBackdropPresetColor();
			} else {
				_backdropWallInit = false;
			}
		}));
		studio.cells.push_back(list("backdrop_style", "Style", { "Flat", "Sweep" }, &_backdropStyle, 1));
		studio.cells.push_back(list("backdrop_distance", "Behind Subj", { "+0.3 m", "+0.5 m", "+1 m", "+2 m", "+3 m", "+5 m", "+10 m" }, &_backdropOffset, 2));
		studio.cells.push_back(list("backdrop_edge", "Edge", { "Hard", "Soft", "Softer", "Softest" }, &_backdropEdge, 1));
		// (the two older fixed screen lights were replaced by the WP-A screen-light system: see the WP-A lights cells block)


		// ---- LIGHTS (engine adapter): real lights and backdrops in the scene. Easy first (page 1: a setup on someone, add,
		// pick, orbit), then the light itself (page 2), then the finer controls and backdrops (pages 3-4).
		Tab lights{ "Studio" };  // real lights and backdrops in the scene; click them on screen, G / R to move and turn
		{
			auto needStudio = [this] { return std::function<int()>([this] { return _adapter.CanStudio() ? 0 : 2; }); };
			auto needSel = [this] { return std::function<int()>([this] { return !_adapter.CanStudio() ? 2 : SelLight() ? 0 : 1; }); };
			// a cell for the selected light; `applies` greys it out (n/a) for types it doesn't fit
			auto lightCell = [&](std::string label, std::vector<std::string> opts, std::function<int(const StudioLight&)> get, std::function<void(StudioLight&, int)> set,
								 std::function<bool(const StudioLight&)> applies = nullptr) {
				Cell c;
				c.label = std::move(label);
				c.options = [opts] { return opts; };
				c.index = [this, get] { const auto* s = SelLight(); return s ? get(*s) : 0; };
				c.select = [this, set](int i) {
					if (auto* s = SelLight()) {
						set(*s, i);
						MarkDirty();
					}
				};
				c.reset = [] {};
				c.lock = [this, applies] { const auto* s = SelLight(); return !_adapter.CanStudio() ? 2 : !s ? 1 : applies && !applies(*s) ? 2 : 0; };
				return c;
			};
			auto isLight = [](const StudioLight& s) { return s.l.type < 5; };
			auto isBackdrop = [](const StudioLight& s) { return s.l.type == 5; };
			auto nearest = [](const std::vector<double>& v, double x) {
				int best = 0;
				for (std::size_t i = 0; i < v.size(); ++i)
					if (std::abs(v[i] - x) < std::abs(v[static_cast<std::size_t>(best)] - x)) best = static_cast<int>(i);
				return best;
			};

			// page 1 ------------------------------------------------------------------------------------------------
			{
				Cell c;
				c.label = "+ Light";
				c.options = [] {
					auto t = StudioTypes();
					t.resize(5);  // (the backdrop has its own button)
					return t;
				};
				c.index = [this] { return std::clamp(_sAddType, 0, 4); };
				c.select = [this](int i) { _sAddType = i; };
				c.value = [this] { return "Add " + StudioTypes()[static_cast<std::size_t>(std::clamp(_sAddType, 0, 4))]; };
				c.click = [this] { StudioAdd(std::clamp(_sAddType, 0, 4)); };  // click adds one; the wheel picks the kind
				c.reset = [this] { _sLights.clear(); };
				c.lock = needStudio();
				lights.cells.push_back(std::move(c));
			}
			{
				Cell c = action("+ Backdrop", [] { return std::string("Add Wall"); }, [this] { StudioAdd(5); });
				c.lock = needStudio();
				lights.cells.push_back(std::move(c));
			}
			{  // props: a copy of the object at the focus point (focus on it first), moved like a light (G / R)
				Cell c = action("+ Prop", [] { return std::string("Copy Focused"); }, [this] { StudioAddProp(); });
				c.lock = [this] { return _adapter.CanProps() ? 0 : 2; };
				lights.cells.push_back(std::move(c));
			}
			lights.cells.push_back(lightCell("Prop Size", { "25%", "50%", "75%", "100%", "150%", "200%", "300%" },
				[](const StudioLight& s) {
					static const double k[] = { 0.25, 0.5, 0.75, 1, 1.5, 2, 3 };
					int b = 3;
					for (int i = 0; i < 7; ++i)
						if (std::abs(k[i] - s.l.width) < std::abs(k[b] - s.l.width)) b = i;
					return b;
				},
				[](StudioLight& s, int i) {
					static const float k[] = { 0.25F, 0.5F, 0.75F, 1, 1.5F, 2, 3 };
					s.l.width = k[std::clamp(i, 0, 6)];
				},
				[](const StudioLight& s) { return s.l.type == 6; }));
			{
				Cell c;
				c.label = "Setup";
				c.options = [this] {
					std::vector<std::string> v;
					for (const auto* s : AllSetups()) v.push_back(s->name);
					return v;
				};
				c.index = [this] { return _sSetup; };
				c.select = [this](int i) {  // choosing a setup puts it on the subject at once
					const auto all = AllSetups();
					_sSetup = std::clamp(i, 0, static_cast<int>(all.size()) - 1);
					ApplySetup(*all[static_cast<std::size_t>(_sSetup)]);
				};
				c.reset = [this] { _sLights.clear(); };  // middle-click: clear all lights
				c.lock = needStudio();
				lights.cells.push_back(std::move(c));
			}
			{
				Cell c;
				c.label = "Subject";  // who setups and new lights attach to
				c.options = [this] {
					std::vector<std::string> v{ "Player", "Focus Point" };
					for (const auto& n : AnchorNames()) v.push_back(n);
					return v;
				};
				c.index = [this] {
					if (_sSubject == "@player") return 0;
					if (_sSubject == "@focus") return 1;
					const auto n = AnchorNames();
					const auto it = std::find(n.begin(), n.end(), _sSubject);
					return it == n.end() ? 0 : static_cast<int>(it - n.begin()) + 2;
				};
				c.select = [this](int i) {
					const auto n = AnchorNames();
					_sSubject = i == 0 ? "@player" : i == 1 ? "@focus" : n[static_cast<std::size_t>(std::clamp(i - 2, 0, static_cast<int>(n.size()) - 1))];
				};
				c.reset = [this] { _sSubject = "@player"; };
				c.lock = needStudio();
				lights.cells.push_back(std::move(c));
			}
			{
				Cell c;
				c.label = "Selected";
				c.options = [this] {
					std::vector<std::string> v;
					for (std::size_t i = 0; i < _sLights.size(); ++i) v.push_back(std::format("{} {}", i + 1, StudioTypes()[static_cast<std::size_t>(_sLights[i].l.type)]));
					if (v.empty()) v.push_back("none");
					return v;
				};
				c.index = [this] { return _sSel; };
				c.select = [this](int i) { _sSel = i; };
				c.reset = [this] { StudioDelete(); };  // middle-click deletes it
				c.lock = needSel();
				lights.cells.push_back(std::move(c));
			}
			{
				Cell c = action("Delete", [] { return std::string("selected"); }, [this] { StudioDelete(); });
				c.lock = needSel();
				lights.cells.push_back(std::move(c));
			}
			{
				std::vector<double>      v;
				std::vector<std::string> o;
				for (int a = -180; a < 180; a += 5) {
					v.push_back(a);
					o.push_back(a == 0 ? std::string("0\xC2\xB0 front") : a == -180 ? std::string("180\xC2\xB0 back") : std::format("{}\xC2\xB0 {}", std::abs(a), a > 0 ? "L" : "R"));
				}
				lights.cells.push_back(lightCell("Angle", o, [v, nearest](const StudioLight& s) { return nearest(v, std::remainder(s.angle, 360.0)); },
					[this, v](StudioLight& s, int i) {
						if (s.attach.empty()) StudioSetAttach(s, ResolveSubject());  // a free light starts orbiting the subject
						s.angle = v[static_cast<std::size_t>(i)];
						StudioPlace(s, true);
					}));
			}
			{
				std::vector<double>      v;
				std::vector<std::string> o;
				for (double d = 0.25; d <= 10.01; d += d < 3 ? 0.25 : 0.5) {
					v.push_back(d);
					o.push_back(std::format("{:.2g} m", d));
				}
				lights.cells.push_back(lightCell("Distance", o, [v, nearest](const StudioLight& s) { return nearest(v, s.distM); }, [this, v](StudioLight& s, int i) {
					if (s.attach.empty()) StudioSetAttach(s, ResolveSubject());
					s.distM = v[static_cast<std::size_t>(i)];
					StudioPlace(s, true);
				}));
			}
			{
				std::vector<double>      v;
				std::vector<std::string> o;
				for (int k = -20; k <= 30; ++k) {
					v.push_back(k / 10.0);
					o.push_back(std::format("{:+.1f} m", k / 10.0));
				}
				lights.cells.push_back(lightCell("Height", o, [v, nearest](const StudioLight& s) { return nearest(v, s.heightM); }, [this, v](StudioLight& s, int i) {
					if (s.attach.empty()) StudioSetAttach(s, ResolveSubject());
					s.heightM = v[static_cast<std::size_t>(i)];
					StudioPlace(s, true);
				}, isLight));
			}

			// page 2: the light ----------------------------------------------------------------------------------------
			{
				static const std::vector<double> pw{ 5, 10, 15, 25, 35, 50, 70, 100, 140, 200, 280, 400, 560, 800, 1100, 1600, 2200, 3200, 4500, 6400, 9000, 12800, 25600 };
				std::vector<std::string> o;
				for (double p : pw) o.push_back(std::format("{:.0f} cd", p));
				lights.cells.push_back(lightCell("Power", o, [nearest](const StudioLight& s) {
					std::vector<double> lg;
					for (double p : pw) lg.push_back(std::log(p));
					return nearest(lg, std::log(std::max(s.l.intensity, 1.0F)));
				}, [](StudioLight& s, int i) { s.l.intensity = static_cast<float>(pw[static_cast<std::size_t>(i)]); }, isLight));
			}
			{
				// quick colours: white light at a temperature, or a gel (hue, saturation)
				struct Q { const char* name; float kelvin, hue, sat; };
				static const std::vector<Q> q{ { "Daylight", 5600, 0, 0 }, { "Tungsten", 3200, 0, 0 }, { "Candle", 2000, 0, 0 }, { "Overcast", 6500, 0, 0 },
					{ "Sky Blue", 9000, 0, 0 }, { "Red", 5600, 0, 1 }, { "Orange", 5600, 25, 1 }, { "Amber", 5600, 40, 0.85F }, { "Yellow", 5600, 55, 0.9F },
					{ "Green", 5600, 120, 1 }, { "Teal", 5600, 170, 1 }, { "Cyan", 5600, 185, 1 }, { "Blue", 5600, 225, 1 }, { "Purple", 5600, 270, 1 },
					{ "Magenta", 5600, 300, 1 }, { "Pink", 5600, 330, 0.6F } };
				std::vector<std::string> o;
				for (const auto& e : q) o.push_back(e.name);
				lights.cells.push_back(lightCell("Colour", o, [](const StudioLight& s) {
					for (std::size_t i = 0; i < q.size(); ++i)
						if (std::abs(q[i].kelvin - s.l.kelvin) < 1 && std::abs(q[i].sat - s.sat) < 0.01F && (q[i].sat == 0 || std::abs(q[i].hue - s.hue) < 1)) return static_cast<int>(i);
					return 0;
				}, [this](StudioLight& s, int i) {
					const auto& e = q[static_cast<std::size_t>(i)];
					s.l.kelvin = e.kelvin, s.hue = e.hue, s.sat = e.sat;
					StudioGel(s);
				}, isLight));
			}
			lights.cells.push_back(lightCell("Type", { "Spot", "Fresnel", "Softbox", "Bulb", "Reflector" }, [](const StudioLight& s) { return std::clamp(s.l.type, 0, 4); },
				[](StudioLight& s, int i) {
					s.l.type = i;
					if ((i == 2 || i == 4) && s.l.width <= 0) s.l.width = 60, s.l.height = 90;
					if ((i == 0 || i == 1) && s.l.coneDeg <= 0) s.l.coneDeg = 30;
				}, isLight));
			{
				static const std::vector<std::array<float, 2>> sz{ { 30, 30 }, { 40, 40 }, { 60, 60 }, { 60, 90 }, { 90, 120 }, { 120, 180 }, { 30, 140 }, { 150, 150 }, { 200, 200 } };
				lights.cells.push_back(lightCell("Size", { "30x30", "40x40", "60x60", "60x90", "90x120", "120x180", "Strip 30x140", "150x150", "Octa 200" }, [](const StudioLight& s) {
					for (std::size_t i = 0; i < sz.size(); ++i)
						if (std::abs(sz[i][0] - s.l.width) + std::abs(sz[i][1] - s.l.height) < 1) return static_cast<int>(i);
					return 3;
				}, [](StudioLight& s, int i) {
					s.l.width = sz[static_cast<std::size_t>(i)][0];
					s.l.height = sz[static_cast<std::size_t>(i)][1];
				}, [](const StudioLight& s) { return s.l.type == 2 || s.l.type == 4; }));
			}
			{
				std::vector<double>      v;
				std::vector<std::string> o;
				for (int b = 5; b <= 120; b += 5) v.push_back(b), o.push_back(std::format("{}\xC2\xB0", b));
				lights.cells.push_back(lightCell("Beam", o, [v, nearest](const StudioLight& s) { return nearest(v, s.l.coneDeg); },
					[v](StudioLight& s, int i) { s.l.coneDeg = static_cast<float>(v[static_cast<std::size_t>(i)]); }, [](const StudioLight& s) { return s.l.type <= 1; }));
			}
			lights.cells.push_back(lightCell("Softness", { "0%", "10%", "20%", "30%", "40%", "50%", "60%", "70%", "80%", "90%", "100%" },
				[](const StudioLight& s) { return static_cast<int>(std::lround(s.l.softness * 10)); }, [](StudioLight& s, int i) { s.l.softness = i / 10.0F; }, isLight));
			lights.cells.push_back(lightCell("Shadows", { "Off", "On" }, [](const StudioLight& s) { return s.l.shadows ? 1 : 0; }, [](StudioLight& s, int i) { s.l.shadows = i; }, isLight));

			// page 3: fine control -------------------------------------------------------------------------------------
			{
				std::vector<double>      v;
				std::vector<std::string> o;
				for (int k = 1500; k <= 12000; k += 100) v.push_back(k), o.push_back(std::format("{}K", k));
				lights.cells.push_back(lightCell("Temp", o, [v, nearest](const StudioLight& s) { return nearest(v, s.l.kelvin); },
					[v](StudioLight& s, int i) { s.l.kelvin = static_cast<float>(v[static_cast<std::size_t>(i)]); }, isLight));
			}
			{
				std::vector<std::string> o;
				for (int h = 0; h < 360; h += 5) o.push_back(std::format("{}\xC2\xB0", h));
				lights.cells.push_back(lightCell("Gel Hue", o, [](const StudioLight& s) { return static_cast<int>(std::lround(s.hue / 5)) % 72; }, [this](StudioLight& s, int i) {
					s.hue = i * 5.0F;
					if (s.sat <= 0) s.sat = 1;
					StudioGel(s);
				}, isLight));
			}
			{
				std::vector<std::string> o;
				for (int p = 0; p <= 100; p += 5) o.push_back(std::format("{}%", p));
				lights.cells.push_back(lightCell("Gel Sat", o, [](const StudioLight& s) { return static_cast<int>(std::lround(s.sat * 20)); }, [this](StudioLight& s, int i) {
					s.sat = i / 20.0F;
					StudioGel(s);
				}, isLight));
			}
			lights.cells.push_back(lightCell("Haze", { "Normal", "x2", "x3", "x4", "x6", "x8" }, [](const StudioLight& s) {
				static constexpr float h[]{ 0, 2, 3, 4, 6, 8 };
				for (int i = 5; i > 0; --i)
					if (s.l.haze >= h[i] - 0.01F) return i;
				return 0;
			}, [](StudioLight& s, int i) {
				static constexpr float h[]{ 0, 2, 3, 4, 6, 8 };
				s.l.haze = h[i];
			}, isLight));
			lights.cells.push_back(lightCell("Aim", { "Manual", "At Subject" }, [](const StudioLight& s) { return s.aim ? 1 : 0; }, [this](StudioLight& s, int i) {
				s.aim = i != 0;
				if (s.aim && s.attach.empty()) StudioSetAttach(s, ResolveSubject());
				StudioPlace(s);
			}, isLight));
			{
				Cell c;
				c.label = "Attach To";
				c.options = [this] {
					std::vector<std::string> v{ "Free-standing", "Focus Point" };
					for (const auto& n : AnchorNames()) v.push_back(n);
					return v;
				};
				c.index = [this] {
					const auto* s = SelLight();
					if (!s || s->attach.empty()) return 0;
					if (s->attach == "@focus") return 1;
					const auto n = AnchorNames();
					const auto it = std::find(n.begin(), n.end(), s->attach);
					return it == n.end() ? 1 : static_cast<int>(it - n.begin()) + 2;
				};
				c.select = [this](int i) {
					auto* s = SelLight();
					if (!s) return;
					const auto n = AnchorNames();
					StudioSetAttach(*s, i == 0 ? std::string() : i == 1 ? std::string("@focus") : n[static_cast<std::size_t>(std::clamp(i - 2, 0, static_cast<int>(n.size()) - 1))]);
					MarkDirty();
				};
				c.reset = [] {};
				c.lock = needSel();
				lights.cells.push_back(std::move(c));
			}
			lights.cells.push_back(lightCell("Position", StudioPlaces(), [](const StudioLight&) { return 0; }, [this](StudioLight& s, int i) {
				static constexpr double a[]{ 45, -45, 45, -45, 90, -90, 135, -135, 180, 0, 0, 0 }, hgt[]{ 0.4, 0.4, 0.0, 0.0, 0.1, 0.1, 0.5, 0.5, 0.5, 1.4, 0.1, -0.8 },
					d[]{ 1.5, 1.5, 2.0, 2.0, 1.3, 1.3, 2.0, 2.0, 2.2, 0.3, 1.6, 0.9 };
				if (s.attach.empty()) StudioSetAttach(s, ResolveSubject());
				s.angle = a[i], s.heightM = hgt[i], s.distM = d[i], s.aim = true;
				StudioPlace(s, true);
			}, isLight));

			// page 4: backdrops, the set, and saving ---------------------------------------------------------------------
			{
				struct B { const char* name; float r, g, b; };
				static const std::vector<B> bc{ { "White", 0.85F, 0.85F, 0.85F }, { "Light Grey", 0.45F, 0.45F, 0.45F }, { "Mid Grey", 0.18F, 0.18F, 0.18F },
					{ "Charcoal", 0.05F, 0.05F, 0.055F }, { "Black", 0.008F, 0.008F, 0.008F }, { "Cream", 0.75F, 0.66F, 0.5F }, { "Tan", 0.42F, 0.3F, 0.18F },
					{ "Red", 0.5F, 0.03F, 0.03F }, { "Orange", 0.7F, 0.25F, 0.04F }, { "Yellow", 0.75F, 0.6F, 0.05F }, { "Green", 0.05F, 0.4F, 0.08F },
					{ "Teal", 0.03F, 0.3F, 0.3F }, { "Sky", 0.25F, 0.45F, 0.75F }, { "Navy", 0.03F, 0.06F, 0.25F }, { "Purple", 0.22F, 0.06F, 0.4F },
					{ "Pink", 0.75F, 0.3F, 0.45F }, { "Chroma Green", 0.02F, 0.6F, 0.05F }, { "Chroma Blue", 0.02F, 0.1F, 0.7F } };
				std::vector<std::string> o;
				for (const auto& e : bc) o.push_back(e.name);
				lights.cells.push_back(lightCell("Backdrop", o, [](const StudioLight& s) {
					for (std::size_t i = 0; i < bc.size(); ++i)
						if (std::abs(bc[i].r - s.l.color[0]) + std::abs(bc[i].g - s.l.color[1]) + std::abs(bc[i].b - s.l.color[2]) < 0.01F) return static_cast<int>(i);
					return 2;
				}, [](StudioLight& s, int i) {
					const auto& e = bc[static_cast<std::size_t>(i)];
					s.l.color[0] = e.r, s.l.color[1] = e.g, s.l.color[2] = e.b;
				}, isBackdrop));
			}
			{
				std::vector<double>      v;
				std::vector<std::string> o;
				for (int m = 1; m <= 20; ++m) v.push_back(m * 100.0), o.push_back(std::format("{} m", m));
				lights.cells.push_back(lightCell("BD Width", o, [v, nearest](const StudioLight& s) { return nearest(v, s.l.width); },
					[v](StudioLight& s, int i) { s.l.width = static_cast<float>(v[static_cast<std::size_t>(i)]); }, isBackdrop));
				lights.cells.push_back(lightCell("BD Height", o, [v, nearest](const StudioLight& s) { return nearest(v, s.l.height); },
					[v](StudioLight& s, int i) { s.l.height = static_cast<float>(v[static_cast<std::size_t>(i)]); }, isBackdrop));
				std::vector<double>      dv{ 0 };
				std::vector<std::string> dopt{ "Auto" };
				for (int m = 1; m <= 12; ++m) dv.push_back(m * 50.0), dopt.push_back(std::format("{:.1f} m", m * 0.5));
				lights.cells.push_back(lightCell("BD Floor", dopt, [dv, nearest](const StudioLight& s) { return nearest(dv, s.l.depth); },
					[dv](StudioLight& s, int i) { s.l.depth = static_cast<float>(dv[static_cast<std::size_t>(i)]); }, isBackdrop));
			}
			{
				Cell c = action("Save Setup", [this] { return std::format("{} saved", _sUserSetups.size()); }, [this] { SaveSetup(); });
				c.lock = needSel();
				lights.cells.push_back(std::move(c));
			}
			{
				Cell c = action("Move Here", [] { return std::string("to camera"); }, [this] {
					if (auto* s = SelLight()) StudioHere(*s);
				});
				c.lock = needSel();
				lights.cells.push_back(std::move(c));
			}
			{
				Cell c;
				c.label = "Rigs";
				c.options = [] { return std::vector<std::string>{ "Hidden", "Shown", "Auto" }; };  // Auto: shown, but never in a shot
				c.index = [this] { return !_sRigs ? 0 : _sRigsAuto ? 2 : 1; };
				c.select = [this](int i) {
					_sRigs = i != 0;
					_sRigsAuto = i == 2;
				};
				c.reset = [this] { _sRigs = _sRigsAuto = true; };
				c.lock = needStudio();
				lights.cells.push_back(std::move(c));
			}
			// the on-screen rings, beams and handles (also the Light Lines hotkey); off = nothing to grab
			lights.cells.push_back(toggle("light_lines", "Light Lines", &_sMarkers, true, { "Hidden", "Shown" }));
		}

		// ---- POSE (engine adapter): hold one of the character's own animations at a chosen point
		Tab pose{ "Pose" };
		{
			Cell c = list("", "Character", { "Player", "At Focus" }, &_poseTarget, 0, [this] { RequestPoses(); }, needs(PM_CAP_POSE));
			c.click = [this] { RequestPoses(); };  // click: find the character (again)
			c.value = [this] {
				if (!_adapter.CanPose()) return std::string("n/a");
				if (_posesPending) return std::string("looking...");
				return _poseTargetName.empty() ? std::string(_poseTarget ? "At Focus" : "Player") : _poseTargetName.substr(0, 16);
			};
			pose.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.label = "Pose";
			c.options = [this] {
				std::vector<std::string> v{ "Own Anim" };
				v.insert(v.end(), _poseNames.begin(), _poseNames.end());
				return v;
			};
			c.index = [this] { return _poseIndex + 1; };
			c.select = [this](int i) {
				_poseIndex = i - 1;
				ApplyPose();
			};
			c.reset = [this] {
				_poseIndex = -1;
				ApplyPose();
			};
			c.value = [this] {
				if (_poseIndex < 0 || _poseIndex >= static_cast<int>(_poseNames.size())) return std::string(_poseNames.empty() ? "click Character" : "Own Anim");
				const auto& n = _poseNames[static_cast<std::size_t>(_poseIndex)];
				return n.size() > 18 ? n.substr(n.size() - 18) : n;
			};
			c.lock = needs(PM_CAP_POSE);
			pose.cells.push_back(std::move(c));
		}
		{
			std::vector<std::string> pct;
			for (int i = 0; i <= 100; i += 2) pct.push_back(std::format("{}%", i));
			Cell c = list("", "Moment", pct, nullptr, 0, nullptr, needs(PM_CAP_POSE));
			c.index = [this] { return _posePos / 2; };
			c.select = [this](int i) {
				_posePos = i * 2;
				if (_poseIndex >= 0) ApplyPose();
			};
			c.reset = [this] {
				_posePos = 0;
				if (_poseIndex >= 0) ApplyPose();
			};
			pose.cells.push_back(std::move(c));
		}
		pose.cells.push_back(action("Release", [this] { return _poseIndex >= 0 || _boneEdit ? std::string("posed") : std::string("-"); }, [this] {
			SetBoneEdit(false);
			_boneOffsets.clear();
			_poseIndex = -1;
			ApplyPose();
		}));
		// move the character (Cyberpunk-style): left / right and forward / back as the camera sees it, up / down, turn
		{
			auto needMove = [this] { return std::function<int()>([this] { return _adapter.CanMoveCharacter() ? 0 : 2; }); };
			static constexpr const char* kMove[] = { "Move L/R", "Move Fwd", "Move Up", "Turn" };
			for (int axis = 0; axis < 4; ++axis) {
				std::vector<std::string> o;
				const int                lim = axis == 3 ? 180 : 300, step = 5;
				for (int v = -lim; v <= lim; v += step) o.push_back(axis == 3 ? std::format("{}\xC2\xB0", v) : std::format("{:+} cm", v));
				Cell c;
				c.label = kMove[axis];
				c.options = [o] { return o; };
				c.index = [this, axis, lim, step] { return (std::clamp(_charOff[axis], -lim, lim) + lim) / step; };
				c.select = [this, axis, lim, step](int i) {
					const int now = i * step - lim, d = now - _charOff[axis];
					_charOff[axis] = now;
					if (!d) return;
					if (axis == 3) {
						_adapter.MovePoseTarget(0, 0, 0, static_cast<float>(d));
						return;
					}
					PmCameraPose p{};
					const double upm = _adapter.GetCamera(p) && p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0;
					const double m = d / 100.0 * upm, yaw = p.yaw * 3.14159265358979 / 180.0;
					if (axis == 0) _adapter.MovePoseTarget(static_cast<float>(-std::sin(yaw) * m), static_cast<float>(std::cos(yaw) * m), 0, 0);  // camera right
					else if (axis == 1) _adapter.MovePoseTarget(static_cast<float>(std::cos(yaw) * m), static_cast<float>(std::sin(yaw) * m), 0, 0);  // away from the camera
					else _adapter.MovePoseTarget(0, 0, static_cast<float>(m), 0);
				};
				c.reset = [this, axis] {  // middle-click: everything back where it was
					(void)axis;
					_adapter.ResetPoseTarget();
					for (int& v : _charOff) v = 0;
				};
				c.lock = needMove();
				pose.cells.push_back(std::move(c));
			}
			Cell r = action("Put Back", [this] { return _charOff[0] || _charOff[1] || _charOff[2] || _charOff[3] ? std::string("moved") : std::string("-"); }, [this] {
				_adapter.ResetPoseTarget();
				for (int& v : _charOff) v = 0;
			});
			r.lock = needMove();
			pose.cells.push_back(std::move(r));
		}
		// custom pose: rotate single joints on top of the pose above, save / load as files
		auto needBones = [this] { return std::function<int()>([this] { return _adapter.CanEditBones() ? 0 : 2; }); };
		{
			Cell c = toggle("", "Edit Bones", &_boneEdit, false);
			c.select = [this](int i) { SetBoneEdit(i == 1); };
			c.reset = [this] { SetBoneEdit(false); };
			c.lock = needBones();
			pose.cells.push_back(std::move(c));
		}
		{
			Cell c = action("Pose Mode", [this] { return _poseMode ? std::string("ON") : FormatCombo(_cfg.s.hotkeys.Get(Action::PoseMode)); }, [this] { SetPoseMode(!_poseMode); });
			c.lock = needBones();
			pose.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.label = "Bone";
			c.options = [this] {
				std::vector<std::string> v;
				for (int k : _boneKeys) v.push_back(_boneNames[static_cast<std::size_t>(k)]);
				return v;
			};
			c.index = [this] { return _boneSel; };
			c.select = [this](int i) { _boneSel = i; MarkDirty(); };
			c.reset = [this] { _boneSel = 0; MarkDirty(); };
			c.value = [this] {
				const auto* b = SelectedBone();
				return b ? (b->size() > 16 ? b->substr(0, 16) : *b) : std::string(_boneEdit ? "loading" : "edit first");
			};
			c.lock = needBones();
			pose.cells.push_back(std::move(c));
		}
		std::vector<std::string> degs;
		for (int d = -180; d <= 180; d += 5) degs.push_back(std::format("{}°", d));
		static constexpr const char* kAxis[] = { "Bend", "Turn", "Tilt" };  // pitch, yaw, roll in the bone's own axes
		for (int axis = 0; axis < 3; ++axis) {
			Cell c;
			c.label = kAxis[axis];
			c.options = [degs] { return degs; };
			c.index = [this, axis] {
				const auto* b = SelectedBone();
				const auto  it = b ? _boneOffsets.find(*b) : _boneOffsets.end();
				const float v = it != _boneOffsets.end() ? it->second[static_cast<std::size_t>(axis)] : 0.0F;
				return static_cast<int>(std::lround(v / 5.0F)) + 36;
			};
			c.select = [this, axis](int i) {
				if (const auto* b = SelectedBone()) SetBoneOffset(*b, axis, static_cast<float>((i - 36) * 5));
			};
			c.reset = [this, axis] {
				if (const auto* b = SelectedBone()) SetBoneOffset(*b, axis, 0.0F);
			};
			c.lock = needBones();
			pose.cells.push_back(std::move(c));
		}
		pose.cells.push_back(action("Save Pose", [this] { return std::format("{} saved", SavedPoses().size()); }, [this] { SavePose({}); }));
		{
			Cell c;
			c.label = "Load Pose";
			c.options = [this] {
				std::vector<std::string> v;
				for (const auto& p : SavedPoses()) v.push_back(p.stem().string());
				return v;
			};
			c.index = [this] { return _savedPoseIndex; };
			c.select = [this](int i) {
				const auto files = SavedPoses();
				if (i >= 0 && i < static_cast<int>(files.size())) {
					_savedPoseIndex = i;
					LoadPose(files[static_cast<std::size_t>(i)]);
				}
			};
			c.reset = [this] { _savedPoseIndex = 0; };
			c.value = [this] {
				const auto files = SavedPoses();
				return files.empty() ? std::string("none") : files[static_cast<std::size_t>(std::clamp(_savedPoseIndex, 0, static_cast<int>(files.size()) - 1))].stem().string();
			};
			c.lock = needBones();
			pose.cells.push_back(std::move(c));
		}

		// face: the character's morph targets (blend shapes), one picked at a time with its amount
		auto needFace = [this] { return std::function<int()>([this] { return _adapter.CanFace() && !_morphNames.empty() ? 0 : 2; }); };
		{
			Cell c;
			c.label = "Expression";
			c.options = [] {
				std::vector<std::string> v;
				for (const auto& e : FaceExpressions()) v.emplace_back(e.name);
				return v;
			};
			c.index = [this] { return _expression; };
			c.select = [this](int i) { ApplyExpression(i); };
			c.reset = [this] { ApplyExpression(0); };
			c.lock = needFace();
			pose.cells.push_back(std::move(c));
		}
		{
			Cell c;
			c.label = "Face Shape";
			c.options = [this] { return _morphNames; };
			c.index = [this] { return _morphSel; };
			c.select = [this](int i) { _morphSel = i; MarkDirty(); };
			c.reset = [this] { _morphSel = 0; MarkDirty(); };
			c.value = [this] {
				if (_morphNames.empty()) return std::string(_adapter.CanFace() ? "list poses" : "n/a");
				const auto& n = _morphNames[static_cast<std::size_t>(std::clamp(_morphSel, 0, static_cast<int>(_morphNames.size()) - 1))];
				return n.size() > 16 ? n.substr(0, 16) : n;
			};
			c.lock = needFace();
			pose.cells.push_back(std::move(c));
		}
		{
			std::vector<std::string> pct;
			for (int i = 0; i <= 100; i += 5) pct.push_back(std::format("{}%", i));
			Cell c;
			c.label = "Amount";
			c.options = [pct] { return pct; };
			c.index = [this] {
				if (_morphNames.empty()) return 0;
				const auto it = _morphs.find(_morphNames[static_cast<std::size_t>(std::clamp(_morphSel, 0, static_cast<int>(_morphNames.size()) - 1))]);
				return it == _morphs.end() ? 0 : static_cast<int>(std::lround(it->second * 20));
			};
			c.select = [this](int i) {
				if (!_morphNames.empty()) SetMorph(_morphNames[static_cast<std::size_t>(std::clamp(_morphSel, 0, static_cast<int>(_morphNames.size()) - 1))], i / 20.0F);
			};
			c.reset = [this] {
				if (!_morphNames.empty()) SetMorph(_morphNames[static_cast<std::size_t>(std::clamp(_morphSel, 0, static_cast<int>(_morphNames.size()) - 1))], 0);
			};
			c.lock = needFace();
			pose.cells.push_back(std::move(c));
		}

		// ---- KEYS: every hotkey, click to rebind (Esc cancels), middle-click for the default
		Tab keys{ "Hotkeys" };  // (was "Keys": the user 2026-11-28 "HOTKEYS (change the name)")
		for (int i = 0; i < kActionCount; ++i) {
			const auto a = static_cast<Action>(i);
			Cell       c;
			c.label = std::string(GetActionInfo(a).label);
			c.options = [] { return std::vector<std::string>{}; };
			c.index = [] { return 0; };
			c.select = [](int) {};
			c.value = [this, a] {
				if (_rebindAction == a) return std::string("PRESS KEY");
				bool clash = false;
				for (const auto& [x, y] : _cfg.s.hotkeys.Conflicts()) clash |= x == a || y == a;
				return FormatCombo(_cfg.s.hotkeys.Get(a)) + (clash ? " !" : "");
			};
			c.click = [this, a] {
				_rebindAction = a;
				_rebind.Begin();
			};
			c.reset = [this, a, dirty] {
				_cfg.s.hotkeys.Set(a, ParseCombo(GetActionInfo(a).defaultCombo).value_or(KeyCombo{}));
				dirty();
			};
			keys.cells.push_back(std::move(c));
		}

		// ---- SCENE PRESETS (ScenePreset.cpp): the whole setup in one file per game
		Tab sceneTab{ "Scenes" };
		sceneTab.cells.push_back(action("Save Scene", [this] { return std::format("{} saved", SavedScenes().size()); }, [this] { SaveScene(); }));
		{
			Cell c;
			c.label = "Scene";  // pick which one; Load Scene below applies it
			c.options = [this] {
				std::vector<std::string> v;
				for (const auto& p : SavedScenes()) v.push_back(PathText(p.stem()));
				return v;
			};
			c.index = [this] { return _sceneIndex; };
			c.select = [this](int i) { _sceneIndex = i; };
			c.reset = [this] { _sceneIndex = 0; };
			c.value = [this] {
				const auto files = SavedScenes();
				return files.empty() ? std::string("none saved") : PathText(files[static_cast<std::size_t>(std::clamp(_sceneIndex, 0, static_cast<int>(files.size()) - 1))].stem());
			};
			sceneTab.cells.push_back(std::move(c));
		}
		sceneTab.cells.push_back(action("Load Scene", [] { return std::string("apply"); }, [this] {
			const auto files = SavedScenes();
			if (files.empty()) Notify("No saved scene yet: Save Scene first", true);
			else LoadScene(files[static_cast<std::size_t>(std::clamp(_sceneIndex, 0, static_cast<int>(files.size()) - 1))]);
		}));
		sceneTab.cells.push_back(action("Delete Scene", [this] {
			const auto files = SavedScenes();
			return files.empty() ? std::string("-") : PathText(files[static_cast<std::size_t>(std::clamp(_sceneIndex, 0, static_cast<int>(files.size()) - 1))].stem());
		}, [this] { DeleteScene(); }));

		// ---- THE WORKFLOW (the user's own photo method, left to right):
		//   1 POSE -> 2 CAMERA -> 3 LIGHTS -> 4 PROPS -> 5 FOCUS -> 6 SHOT; MORE: Look, Display, Keys, Troubleshooting.
		// Cells are moved from the pages above (their logic is untouched). A page whose features this game lacks shows one line
		// saying what is needed instead of a wall of "n/a".
		std::vector<Tab*> sources{ &exposure, &lens, &filmTab, &frame, &display, &rig, &depthTab, &studio, &lights, &pose, &keys, &sceneTab };
		auto take = [&](const std::string& key, const std::string& label = {}, Tab* only = nullptr) {
			for (Tab* t : sources)
				if (!only || t == only) for (auto it = t->cells.begin(); it != t->cells.end(); ++it)
					if (key.empty() ? it->label == label : it->key == key) {
						Cell c = std::move(*it);
						t->cells.erase(it);
						return c;
					}
			return Cell{};
		};
		auto put = [](Tab& t, Cell c) {
			if (c.options) t.cells.push_back(std::move(c));
		};

		Tab poseP{ "Pose" };
		poseP.cells = std::move(pose.cells);
		for (auto& c : poseP.cells) {  // (these two have no lock of their own: without an adapter there is nothing to release or save)
			if (c.label == "Release") c.lock = needs(PM_CAP_POSE);
			else if (c.label == "Save Pose") c.lock = needs(PM_CAP_POSE);
		}
		poseP.notice = [this] {
			return _adapter.CanPose() || _adapter.CanMoveCharacter() || _adapter.CanEditBones() || _adapter.CanFace()
			           ? std::string() : std::string("Poses need an engine adapter (Unreal, Unity). None here yet.");
		};

		// ---- CAMERA: the real camera again (focal length, aperture, shutter speed, ISO, exposure compensation, white balance).
		// Aperture drives the depth of field, focal length the zoom (never a crop), and with Real Exposure (default On) they change the brightness.
		Tab cameraP{ "Camera" };
		{
			auto rename = [](Cell c, const char* label) {
				c.label = label;
				return c;
			};
			Cell focalC = rename(take("focal_length"), "Focal Length");
			focalC.hidden = [this] { return !CanZoom(); };  // never a crop: no real zoom, no focal length row
			Cell shutterC = rename(take("shutter"), "Shutter Speed");
			shutterC.hint = [this] {
				return std::string("A slow shutter (1/30 or slower) with time running takes a real long exposure: what moves blurs. Freeze time (X) for a still scene.");
			};
			cameraP.cells.push_back(std::move(focalC));
			cameraP.cells.push_back(rename(take("aperture"), "Aperture"));
			cameraP.cells.push_back(std::move(shutterC));
			cameraP.cells.push_back(take("iso"));
			{  // Realistic Exposure: on, aperture / shutter / ISO brighten and darken like a real camera; off, they keep only
				// their blur (aperture: depth of field, shutter: motion blur) and Exposure Comp. alone sets the brightness
				Cell real = take("real_exposure");
				real.hint = [] { return std::string("On: aperture, shutter and ISO change the brightness like a real camera. Off: they only change depth of field and motion blur."); };
				cameraP.cells.push_back(std::move(real));
			}
			cameraP.cells.push_back(rename(take("exposure"), "Exposure Comp."));
			cameraP.cells.push_back(rename(take("white_balance"), "White Balance"));
			cameraP.cells.push_back(rename(take("mode"), "Shooting Mode"));
			cameraP.cells.push_back(rename(take("nd_filter"), "ND Filter"));
			cameraP.cells.push_back(take("focus_mode"));
			{
				Cell ft;
				ft.label = "Focus Follows";
				ft.options = [this] { return FocusTrackOptions(); };
				ft.index = [this] { return FocusTrackIndex(); };
				ft.select = [this](int i) { SelectFocusTrack(i); };
				ft.reset = [this] { SelectFocusTrack(0); };
				ft.hint = [] { return std::string("Point: autofocus at the + mark. Link: stays on Link. Target: stays on what the + is on when you pick it (a monster, a character, the bomb in a replay; scenery: that spot)."); };
				cameraP.cells.push_back(std::move(ft));
			}
			cameraP.cells.push_back(take("dof"));
			cameraP.cells.push_back(rename(take("camera_range"), "Camera Range"));
			cameraP.cells.push_back(take("camera_collision"));
			cameraP.cells.push_back(take("freeze_on_open"));
		}
		Tab lightsP{ "Lights" };
		lightsP.cells = std::move(lights.cells);
		for (const auto& c : studio.cells) lightsP.cells.push_back(c);
		// ---- WP-A lights cells begin ----  (screen-space lights: any game with depth, no adapter; ApplyLightPreset(int) is the one call that
		// applies a preset, real engine lights where CanStudio, else these. The menu rebuild may move these cells but keep that name.)
		{
			auto selLight = [this]() -> sl::Light* { return _rigSel >= 0 && _rigSel < _rig.count ? &_rig.lights[static_cast<std::size_t>(_rigSel)] : nullptr; };
			auto nearestIdx = [](const std::vector<float>& v, float x) {
				int best = 0;
				for (std::size_t i = 0; i < v.size(); ++i)
					if (std::abs(v[i] - x) < std::abs(v[static_cast<std::size_t>(best)] - x)) best = static_cast<int>(i);
				return best;
			};
			auto labels = [](const std::vector<float>& v, const char* fmt) {
				std::vector<std::string> o;
				for (float x : v) o.push_back(std::vformat(fmt, std::make_format_args(x)));
				return o;
			};
			// a cell that edits the selected light; greyed while there is none
			auto lc = [this, selLight](std::string label, std::vector<std::string> opts, std::function<int(const sl::Light&)> get, std::function<void(sl::Light&, int)> set) {
				Cell c;
				c.label = std::move(label);
				c.options = [opts] { return opts; };
				c.index = [selLight, get] { const auto* l = selLight(); return l ? get(*l) : 0; };
				c.select = [this, selLight, set](int i) {
					if (auto* l = selLight()) {
						set(*l, i);
						RigChanged();
					}
				};
				c.reset = [] {};
				c.lock = [selLight] { return selLight() ? 0 : 1; };
				return c;
			};
			Cell preset;
			preset.label = "Lighting";
			preset.options = [] { return LightPresetNames(); };
			preset.index = [this] { return _lightPreset; };
			preset.select = [this](int i) { ApplyLightPreset(i); };
			preset.reset = [this] { ClearScreenLights(); _rig.ambient = 1.0F; RigChanged(); };
			lightsP.cells.push_back(preset);
			lightsP.cells.push_back(action("Screen Lights", [this] { return _rig.count == 0 ? std::string("none: + Add") : std::format("{} of {}: + Add", _rig.count, sl::kMaxLights); },
				[this] {
					sl::Light l;
					l.angleDeg = 45;
					if (!AddScreenLight(l)) Notify("6 screen lights is the most", true);
				},
				[this] { ClearScreenLights(); }));
			Cell pick;
			pick.label = "Light";
			pick.options = [this] {
				std::vector<std::string> o;
				for (int i = 0; i < std::max(1, _rig.count); ++i) o.push_back(_rig.count ? std::to_string(i + 1) : std::string("-"));
				return o;
			};
			pick.index = [this] { return std::clamp(_rigSel, 0, std::max(0, _rig.count - 1)); };
			pick.select = [this](int i) { _rigSel = std::clamp(i, 0, std::max(0, _rig.count - 1)); };
			pick.reset = [] {};
			pick.lock = [this] { return _rig.count ? 0 : 1; };
			lightsP.cells.push_back(pick);
			lightsP.cells.push_back(action("Delete Light", [this] { return std::string(_rig.count ? "Delete" : "-"); }, [this] { if (_rig.count) RemoveScreenLight(_rigSel); }));
			lightsP.cells.push_back(lc("L Type", { "Soft", "Rim", "Spot" }, [](const sl::Light& l) { return static_cast<int>(l.type); },
				[](sl::Light& l, int i) { l.type = static_cast<sl::Type>(i); }));
			std::vector<float> angles;
			for (int a = -180; a <= 180; a += 15) angles.push_back(static_cast<float>(a));
			lightsP.cells.push_back(lc("L Angle", labels(angles, "{:.0f} deg"), [angles, nearestIdx](const sl::Light& l) { return nearestIdx(angles, l.angleDeg); },
				[angles](sl::Light& l, int i) { l.angleDeg = angles[static_cast<std::size_t>(i)]; }));
			const std::vector<float> dists{ 0.5F, 0.75F, 1.0F, 1.5F, 2.0F, 2.5F, 3.0F, 4.0F };
			lightsP.cells.push_back(lc("L Distance", labels(dists, "{:.2f} m"), [dists, nearestIdx](const sl::Light& l) { return nearestIdx(dists, l.distM); },
				[dists](sl::Light& l, int i) { l.distM = dists[static_cast<std::size_t>(i)]; }));
			const std::vector<float> heights{ -1.0F, -0.6F, -0.3F, 0.0F, 0.2F, 0.4F, 0.6F, 0.8F, 1.0F, 1.5F, 2.0F };
			lightsP.cells.push_back(lc("L Height", labels(heights, "{:+.1f} m"), [heights, nearestIdx](const sl::Light& l) { return nearestIdx(heights, l.heightM); },
				[heights](sl::Light& l, int i) { l.heightM = heights[static_cast<std::size_t>(i)]; }));
			const std::vector<float> powers{ 0.25F, 0.5F, 1.0F, 1.5F, 2.0F, 3.0F, 4.0F, 6.0F, 8.0F };
			lightsP.cells.push_back(lc("L Power", labels(powers, "x{:g}"), [powers, nearestIdx](const sl::Light& l) { return nearestIdx(powers, l.power); },
				[powers](sl::Light& l, int i) { l.power = powers[static_cast<std::size_t>(i)]; }));
			// colour: a temperature, or a gel (a hue at full strength)
			static constexpr float kKelv[5] = { 2700, 3200, 4300, 5600, 6500 };
			static constexpr float kGelHue[6] = { 0, 60, 120, 180, 235, 300 };
			lightsP.cells.push_back(lc("L Color", { "2700K", "3200K", "4300K", "5600K", "6500K", "Red", "Yellow", "Green", "Cyan", "Blue", "Magenta" },
				[](const sl::Light& l) {
					if (l.sat > 0.5F) {
						int best = 0;
						for (int i = 0; i < 6; ++i)
							if (std::abs(kGelHue[i] - l.hue) < std::abs(kGelHue[best] - l.hue)) best = i;
						return 5 + best;
					}
					int best = 0;
					for (int i = 0; i < 5; ++i)
						if (std::abs(kKelv[i] - l.kelvin) < std::abs(kKelv[best] - l.kelvin)) best = i;
					return best;
				},
				[](sl::Light& l, int i) {
					if (i < 5) l.kelvin = kKelv[i], l.sat = 0.0F;
					else l.kelvin = 6500.0F, l.hue = kGelHue[i - 5], l.sat = 1.0F;
				}));
			const std::vector<float> radii{ 1.5F, 2.0F, 3.0F, 4.5F, 7.0F };
			lightsP.cells.push_back(lc("L Falloff", { "Tight", "Short", "Normal", "Long", "Wide" }, [radii, nearestIdx](const sl::Light& l) { return nearestIdx(radii, l.radius); },
				[radii](sl::Light& l, int i) { l.radius = radii[static_cast<std::size_t>(i)]; }));
			const std::vector<float> cones{ 10, 15, 20, 30, 45, 60 };
			lightsP.cells.push_back(lc("L Cone", labels(cones, "{:.0f} deg"), [cones, nearestIdx](const sl::Light& l) { return nearestIdx(cones, l.coneDeg); },
				[cones](sl::Light& l, int i) { l.coneDeg = cones[static_cast<std::size_t>(i)]; }));
			lightsP.cells.push_back(lc("L Shadow", { "Off", "Contact" }, [](const sl::Light& l) { return l.shadow ? 1 : 0; }, [](sl::Light& l, int i) { l.shadow = i == 1; }));
			lightsP.cells.push_back(lc("L Highlights", { "Off", "On" }, [](const sl::Light& l) { return l.spec ? 1 : 0; }, [](sl::Light& l, int i) { l.spec = i == 1; }));
			// the whole scene: darken first (low key), contact shadow strength, a shadow under the subject on the backdrop
			const std::vector<float> ambients{ 1.0F, 0.8F, 0.65F, 0.5F, 0.35F, 0.25F, 0.15F, 0.08F };
			Cell amb;
			amb.label = "Ambient";
			amb.options = [ambients] { return std::vector<std::string>{ "Full", "80%", "65%", "50%", "35%", "25%", "15%", "8%" }; };
			amb.index = [this, ambients, nearestIdx] { return nearestIdx(ambients, _rig.ambient); };
			amb.select = [this, ambients](int i) { _rig.ambient = ambients[static_cast<std::size_t>(i)]; RigChanged(); };
			amb.reset = [this] { _rig.ambient = 1.0F; RigChanged(); };
			lightsP.cells.push_back(amb);
			const std::vector<float> strengths{ 0.0F, 0.4F, 0.7F, 1.0F };
			Cell con;
			con.label = "Contact Shadow";
			con.options = [] { return std::vector<std::string>{ "Off", "Low", "Medium", "High" }; };
			con.index = [this, strengths, nearestIdx] { return nearestIdx(strengths, _rig.contact); };
			con.select = [this, strengths](int i) { _rig.contact = strengths[static_cast<std::size_t>(i)]; RigChanged(); };
			con.reset = [this] { _rig.contact = 0.0F; RigChanged(); };
			lightsP.cells.push_back(con);
			Cell flr;
			flr.label = "Floor Shadow";
			flr.options = [] { return std::vector<std::string>{ "Off", "Low", "Medium", "High" }; };
			flr.index = [this, strengths, nearestIdx] { return nearestIdx(strengths, _rig.floorShadow); };
			flr.select = [this, strengths](int i) { _rig.floorShadow = strengths[static_cast<std::size_t>(i)]; RigChanged(); };
			flr.reset = [this] { _rig.floorShadow = 0.0F; RigChanged(); };
			lightsP.cells.push_back(flr);
		}
		// ---- WP-A lights cells end ----
		// (no notice: the real-light controls report n/a without an engine adapter and are simply not shown)
		// Hide HUD and the vertical-photo choice stay as hidden cells for saved settings and scripted "set" lines.
		std::vector<Cell> fixedCells;
		for (const char* k : { "hide_hud_in_photos", "vertical" }) {
			Cell c = take(k);
			if (!c.options) continue;
			c.hidden = [] { return true; };
			fixedCells.push_back(std::move(c));
		}
		Tab shotP{ "Shot" };
		put(shotP, take("photo_size"));
		// how a bigger photo is made: Auto picks; Hotsample = the game renders bigger; Tiled = several shots stitched
		shotP.cells.push_back(list("photo_method", "Size Method", { "Auto", "Hotsample", "Tiled" }, &_photoMethod, 0));
		for (const char* k : { "aspect", "png_16bit" }) put(shotP, take(k));
		shotP.cells.push_back(action("Double Exposure", [this] {
			if (_doubleWriteResult.load() == 1) return "Saving";
			return _doubleExposure ? (_doubleFirst.Count() ? "Second shot" : "First shot") : "Off";
		}, [this] { ToggleDoubleExposure(); }, [this] { if (_doubleExposure) ToggleDoubleExposure(); }));
		// how the two shots are put together (the user 2026-12-06: wanted the artistic silhouette look; Screen with a white
		// backdrop behind the subject in one shot gives it). Shown while Double Exposure is on.
		{
			auto blend = list("double_blend", "Exposure Blend", { "Even", "Screen", "Lighten", "Darken" }, &_doubleBlend, 0);
			blend.hidden = [this] { return !_doubleExposure; };
			shotP.cells.push_back(std::move(blend));
			auto bal = list("double_second", "Second Shot", { "10%", "20%", "30%", "40%", "50%", "60%", "70%", "80%", "90%", "100%" }, &_doubleBalance, 4);
			bal.hidden = [this] { return !_doubleExposure; };
			shotP.cells.push_back(std::move(bal));
		}
		put(shotP, take("", "Save To"));
		// ---- WP-B cells begin
		// (Clean Shot is automatic now: its frames count stays a setting on the Troubleshooting page)
		// ---- WP-B cells end
		for (auto& c : shotP.cells) {
			if (c.label == "Format") c.label = "File Type";
		}
		// (no SHOOT cell: the round shutter button sits in the middle of the panel on every tab)

		// everything else (switches for games that need help, calibration, odd settings) lives on ONE page, in plain words
		Tab trouble{ "Troubleshooting" };
		for (Tab* t : { &rig, &exposure, &lens, &frame, &depthTab })
			for (auto& c : t->cells) trouble.cells.push_back(std::move(c));
		for (auto& c : fixedCells) trouble.cells.push_back(std::move(c));
		for (auto& c : trouble.cells) {
			if (c.label == "Sensor") c.hidden = [] { return true; };  // (a real-camera setting nobody needs)
			static const std::pair<const char*, const char*> kNames[] = {
				{ "Universal Time", "Freeze Time (any game)" }, { "Universal HUD", "Hide HUD (any game)" }, { "Universal Camera (beta)", "Free Camera (any game)" },
				{ "Always Ready", "Start With Photomode" }, { "Camera", "Free Camera" }, { "Time", "Game Time" }, { "Time Scale", "Game Speed" },
				{ "Game HUD", "Game HUD" }, { "Real Exposure", "Camera Changes Brightness" }, { "Clean Shot", "Noise Clean-up Frames" },
				{ "Sub-frames", "Motion Blur Samples" }, { "Settle", "Settle Frames" }, { "Bokeh", "Blur Quality" }, { "Bokeh Boost", "Blur Boost" },
				{ "Depth View", "Show Depth" }, { "Live DOF", "Live Blur" }, { "Projection", "Depth Direction" }, { "Near Plane", "Depth Near Limit" },
				{ "Far Plane", "Depth Far Limit" }, { "Game FOV", "Game's Field Of View" }, { "Tiled Shot", "Tiled Photo" }, { "Motion Blur", "Motion Blur" },
				{ "Camera Control", "Camera Control" } };
			for (const auto& [from, to] : kNames)
				if (c.label == from) c.label = to;
		}
		// the first few cells are the most used: the Full menu shows only those, the rest is behind "More settings"
		auto prioritize = [](Tab& t, std::initializer_list<const char*> labels) {
			std::vector<Cell> out;
			for (const char* l : labels)
				for (auto it = t.cells.begin(); it != t.cells.end(); ++it)
					if (it->label == l) {
						out.push_back(std::move(*it));
						t.cells.erase(it);
						break;
					}
			for (auto& c : t.cells) out.push_back(std::move(c));
			t.cells = std::move(out);
		};
		prioritize(lightsP, { "Setup", "+ Light", "Selected", "Power", "Colour", "Angle", "Lighting", "Screen Lights", "Light", "L Angle", "L Distance", "L Power", "L Color", "Backdrop", "Light 1", "L1 Color", "L1 Power", "Light 2" });
		// the Camera tab's first page in the mod's Exposure order (Mode, Aperture, Shutter, ISO, Exposure, White Bal), the lens beside the mode
		prioritize(cameraP, { "Shooting Mode", "Focal Length", "Aperture", "Shutter Speed", "ISO", "Exposure Comp.", "White Balance", "Realistic Exposure", "Scene Light" });
		// Zelda only (Hookshot / Longshot): what can't do anything there is left out of the menus. The cells stay (hidden), so
		// saved settings and scripted "set" lines still find them.
		{
			auto hideCells = [](Tab& t, std::initializer_list<const char*> labels) {
				for (auto& c : t.cells)
					for (const char* l : labels)
						if (c.label == l) c.hidden = [] { return true; };
			};
			// other games' switches (the adapter does these here), time speed (no such control in this game), stepped motion
			// blur (no time stepping: a slow shutter is the long exposure), redundant controls, and per-game depth calibration
			hideCells(trouble, { "Freeze Time (any game)", "Hide HUD (any game)", "Flip Up/Down", "Free Camera (any game)", "Start With Photomode", "Restart Game",
				"Game Speed", "Slow-Mo", "Motion Blur", "Motion Blur Samples", "Noise Clean-up Frames", "Camera Control", "Game's Field Of View",
				"Free Camera", "Game Time", "Scene Light", "Tiled Photo", "Depth Buffer", "Find Depth", "Depth Direction", "Depth Near Limit", "Depth Far Limit",
				"Blur Boost", "Blur Style" });
			hideCells(shotP, { "Size Method" });  // hotsampling is only an upscale here: bigger photos are always tiles (Auto)
			hideCells(keys, { "Step Frame", "Slow-Mo", "Time -", "Time +", "Time 1x", "Hotsample", "Pose Mode", "Light Lines" });
		}
		// One tab bar (the user, 2026-11-22): CAMERA, RECIPES, SHOT, LIGHTS, SAVE STATE, DISPLAY, KEYS, ADVANCED SETTINGS. No MORE group.
		// The old preset / round-the-subject light controls are kept as hidden cells on Advanced Settings (saved settings and
		// scripted "set" lines still find them); the Lights tab now places individual lights in the world (WorldLights.cpp).
		for (auto& c : lightsP.cells) {
			c.hidden = [] { return true; };
			trouble.cells.push_back(std::move(c));
		}
		filmTab.name = "Recipes";
		trouble.name = "Advanced Settings";

		// ---- LIGHTS: Add Light, then the selected light's sliders (the gizmo on screen does the same by mouse)
		Tab wlTab{ "Lights" };
		{
			auto sel = [this]() -> WorldLight* { return _wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) ? &_wl[static_cast<std::size_t>(_wlSel)] : nullptr; };
			auto none = [this] { return std::function<int()>([this] { return _wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) ? 0 : 1; }); };
			// a cell on the selected light: get / set by option index
			auto lc = [&](std::string label, std::vector<std::string> opts, std::function<int(const WorldLight&)> get, std::function<void(WorldLight&, int)> set) {
				Cell c;
				c.label = std::move(label);
				c.options = [opts] { return opts; };
				c.index = [sel, get] { auto* w = sel(); return w ? get(*w) : 0; };
				c.value = [sel, get, opts] { auto* w = sel(); return w ? opts[static_cast<std::size_t>(std::clamp(get(*w), 0, static_cast<int>(opts.size()) - 1))] : std::string("-"); };
				c.select = [sel, set](int i) { if (auto* w = sel()) set(*w, i); };
				c.reset = [] {};
				c.lock = none();
				return c;
			};
			auto nearest = [](const std::vector<float>& v, float x) {
				int b = 0;
				for (int i = 1; i < static_cast<int>(v.size()); ++i)
					if (std::abs(v[static_cast<std::size_t>(i)] - x) < std::abs(v[static_cast<std::size_t>(b)] - x)) b = i;
				return b;
			};
			auto lab = [](const std::vector<float>& v, const char* fmt) {
				std::vector<std::string> o;
				for (float x : v) o.push_back(std::vformat(fmt, std::make_format_args(x)));
				return o;
			};
			static const std::vector<std::string> kTypes{ "Point", "Rim", "Spot", "Native Spot" };
			Cell add = action("Add Light", [this] { return std::format("+ {}  ({} of {})", kTypes[static_cast<std::size_t>(_wlAddType)], _wl.size(), sl::kMaxLights); },
				[this] { AddWorldLight(_wlAddType); });
			add.options = [] {
				auto options = kTypes;
				if (!hookshot::CanUseNativeSpots()) options.pop_back();
				return options;
			};
			add.index = [this] { return _wlAddType; };
			add.select = [this](int i) { _wlAddType = std::clamp(i, 0, hookshot::CanUseNativeSpots() ? 3 : 2); };
			add.lock = [this] { return WorldLightsOn() ? 0 : 2; };
			wlTab.cells.push_back(add);
			Cell pick;
			pick.label = "Light";
			pick.options = [this] {
				std::vector<std::string> o;
				for (std::size_t i = 0; i < _wl.size(); ++i) {
					const auto& light = _wl[i];
					o.push_back(std::format("{} {}", i + 1, kTypes[light.native && hookshot::CanUseNativeSpots() ? 3 : static_cast<std::size_t>(light.look.type)]));
				}
				if (o.empty()) o.push_back("none");
				return o;
			};
			pick.index = [this] { return std::max(0, _wlSel); };
			pick.select = [this](int i) { if (!_wl.empty()) _wlSel = std::clamp(i, 0, static_cast<int>(_wl.size()) - 1); };
			pick.reset = [] {};
			pick.lock = [this] { return _wl.empty() ? 1 : 0; };
			wlTab.cells.push_back(pick);
			Cell del = action("Delete Light", [this] { return std::string(_wlSel >= 0 ? "Delete" : "-"); }, [this] { DeleteWorldLight(_wlSel); });
			del.lock = none();
			wlTab.cells.push_back(del);
			const std::vector<float> powers{ 0.25F, 0.5F, 0.75F, 1, 1.5F, 2, 3, 4, 6, 8, 12, 16, 24 };
			wlTab.cells.push_back(lc("Brightness", lab(powers, "x{:g}"), [=](const WorldLight& w) { return nearest(powers, w.look.power); },
				[=](WorldLight& w, int i) { w.look.power = powers[static_cast<std::size_t>(i)]; }));
			static constexpr float kKelv[6] = { 1900, 2700, 3200, 4300, 5600, 6500 };
			static constexpr float kGelHue[7] = { 0, 30, 60, 120, 180, 235, 300 };
			wlTab.cells.push_back(lc("Light Color", { "Candle", "2700K", "3200K", "4300K", "5600K", "6500K", "Red", "Orange", "Yellow", "Green", "Cyan", "Blue", "Magenta" },
				[](const WorldLight& w) {
					int b = 0;
					if (w.look.sat > 0.5F) {
						for (int i = 0; i < 7; ++i)
							if (std::abs(kGelHue[i] - w.look.hue) < std::abs(kGelHue[b] - w.look.hue)) b = i;
						return 6 + b;
					}
					for (int i = 0; i < 6; ++i)
						if (std::abs(kKelv[i] - w.look.kelvin) < std::abs(kKelv[b] - w.look.kelvin)) b = i;
					return b;
				},
				[](WorldLight& w, int i) {
					if (i < 6) w.look.kelvin = kKelv[i], w.look.sat = 0.0F;
					else w.look.kelvin = 6500.0F, w.look.hue = kGelHue[i - 6], w.look.sat = 1.0F;
				}));
			// moves, camera-relative: the wheel nudges 10 cm (Shift: 2 cm); a click opens "<" / ">"
			auto nudge = [&](std::string label, int axis, std::string minus, std::string plus) {
				Cell c;
				c.label = std::move(label);
				c.options = [minus, plus] { return std::vector<std::string>{ minus, "-", plus }; };
				c.index = [] { return 1; };
				c.select = [this, axis](int i) {
					if (i == 1) return;
					const double m = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 0.02 : 0.1;
					NudgeWorldLight(axis, i == 0 ? -m : m);
				};
				c.value = [] { return std::string("< scroll >"); };
				c.reset = [] {};
				c.lock = none();
				c.hint = [] { return std::string("Scroll to move the light 10 cm (Shift: 2 cm), or drag it on screen."); };
				return c;
			};
			wlTab.cells.push_back(nudge("Move L/R", 0, "Left", "Right"));
			wlTab.cells.push_back(nudge("Move Up/Down", 1, "Down", "Up"));
			wlTab.cells.push_back(nudge("Move Fwd/Back", 2, "Back", "Forward"));
			std::vector<float> yaws, pitches;
			for (int a = -180; a < 180; a += 5) yaws.push_back(static_cast<float>(a));
			for (int a = -90; a <= 90; a += 5) pitches.push_back(static_cast<float>(a));
			wlTab.cells.push_back(lc("Turn", lab(yaws, "{:.0f} deg"),
				[=](const WorldLight& w) { return nearest(yaws, std::remainder(w.yaw, 360.0F)); },
				[=](WorldLight& w, int i) { w.yaw = yaws[static_cast<std::size_t>(i)]; }));
			wlTab.cells.push_back(lc("Tilt", lab(pitches, "{:.0f} deg"), [=](const WorldLight& w) { return nearest(pitches, w.pitch); },
				[=](WorldLight& w, int i) { w.pitch = pitches[static_cast<std::size_t>(i)]; }));
			auto types = kTypes;
			if (!hookshot::CanUseNativeSpots()) types.pop_back();
			wlTab.cells.push_back(lc("Type", std::move(types),
				[](const WorldLight& w) { return w.native && hookshot::CanUseNativeSpots() ? 3 : static_cast<int>(w.look.type); },
				[](WorldLight& w, int i) {
					w.native = i == 3 && hookshot::CanUseNativeSpots();
					w.look.type = static_cast<sl::Type>(std::clamp(i, 0, 2));
				}));
			const std::vector<float> radii{ 1, 1.5F, 2, 3, 4.5F, 7, 10 };
			wlTab.cells.push_back(lc("Reach", { "Very short", "Short", "Medium", "Normal", "Long", "Very long", "Huge" },
				[=](const WorldLight& w) { return nearest(radii, w.look.radius); }, [=](WorldLight& w, int i) { w.look.radius = radii[static_cast<std::size_t>(i)]; }));
			const std::vector<float> cones{ 8, 12, 15, 20, 25, 30, 40, 50, 60 };
			Cell beam = lc("Beam", lab(cones, "{:.0f} deg"), [=](const WorldLight& w) { return nearest(cones, w.look.coneDeg); },
				[=](WorldLight& w, int i) { w.look.coneDeg = cones[static_cast<std::size_t>(i)]; });
			beam.lock = [sel] { auto* w = sel(); return w && w->look.type == sl::Type::Spot ? 0 : 1; };
			wlTab.cells.push_back(beam);
			const std::vector<float> softs{ 0, 0.25F, 0.5F, 0.75F, 1 };
			Cell soft = lc("Beam Edge", { "Hard", "Firm", "Medium", "Soft", "Very soft" }, [=](const WorldLight& w) { return nearest(softs, w.look.soft); },
				[=](WorldLight& w, int i) { w.look.soft = softs[static_cast<std::size_t>(i)]; });
			soft.lock = beam.lock;
			wlTab.cells.push_back(soft);
			wlTab.cells.push_back(lc("Highlights", { "Off", "On" }, [](const WorldLight& w) { return w.look.spec ? 1 : 0; }, [](WorldLight& w, int i) { w.look.spec = i == 1; }));
			wlTab.cells.push_back(lc("Shadow", { "Off", "Contact" }, [](const WorldLight& w) { return w.look.shadow ? 1 : 0; }, [](WorldLight& w, int i) { w.look.shadow = i == 1; }));
			// the whole scene
			const std::vector<float> ambients{ 1.0F, 0.8F, 0.65F, 0.5F, 0.35F, 0.25F, 0.15F, 0.08F };
			Cell amb;
			amb.label = "Scene Darken";
			amb.options = [] { return std::vector<std::string>{ "Off", "80%", "65%", "50%", "35%", "25%", "15%", "8%" }; };
			amb.index = [this, ambients, nearest] { return nearest(ambients, _rig.ambient); };
			amb.select = [this, ambients](int i) { _rig.ambient = ambients[static_cast<std::size_t>(i)]; ++_rigVersion; };
			amb.reset = [this] { _rig.ambient = 1.0F; ++_rigVersion; };
			amb.hint = [] { return std::string("Darkens the game's own light so your lights stand out (low key)."); };
			wlTab.cells.push_back(amb);
			wlTab.cells.push_back(action("Clear All Lights", [this] { return std::string(_wl.empty() ? "-" : "Clear"); }, [this] { _wl.clear(); _wlSel = -1; _wlDrag = {}; }));
			wlTab.notice = [this] { return WorldLightsOn() ? std::string() : std::string("Lights need the game's camera (Hookshot / Longshot adapter)."); };
		}

		// ---- SAVE STATE: the framing of a photo, to come back to after moving off to place lights
		Tab stTab{ "Save State" };
		{
			stTab.cells.push_back(action("Save State", [this] {
				if (!_statesLoaded) LoadStates();
				return std::format("Save ({} saved)", _states.size());
			}, [this] { SaveStateNow(); }));
			Cell pick;
			pick.label = "State";
			pick.options = [this] {
				if (!_statesLoaded) LoadStates();
				std::vector<std::string> o;
				for (const auto& s : _states) o.push_back(s.name);
				if (o.empty()) o.push_back("none");
				return o;
			};
			pick.index = [this] { return std::clamp(_stateSel, 0, std::max(0, static_cast<int>(_states.size()) - 1)); };
			pick.select = [this](int i) { _stateSel = i; };
			pick.reset = [] {};
			pick.lock = [this] { return _states.empty() ? 1 : 0; };
			stTab.cells.push_back(pick);
			Cell load = action("Load State", [this] { return std::string(_states.empty() ? "-" : "Load"); }, [this] { ApplyState(_stateSel); });
			load.lock = pick.lock;
			stTab.cells.push_back(load);
			Cell del = action("Delete State", [this] { return std::string(_states.empty() ? "-" : "Delete"); }, [this] { DeleteState(_stateSel); });
			del.lock = pick.lock;
			stTab.cells.push_back(del);
			stTab.notice = [this] { return WorldLightsOn() ? std::string() : std::string("Save states need the game's camera (Hookshot / Longshot adapter)."); };
		}

		Tab motionTab{ "Replay" };
		motionTab.notice = [] { return std::string(); };

		Tab twTab{ "Time / Weather" };
		twTab.notice = [] { return std::string(); };

		// Tab order: CAMERA, RECIPES, SHOT, STUDIO, TIME / WEATHER, LIGHTS, EDITOR, SAVE STATE, MOTION, DISPLAY,
		// ADVANCED SETTINGS (Hotkeys rebinding lives directly in the Ctrl+H KEYS window; Studio goes in below)
		(void)keys;
		_tabs = { std::move(cameraP), std::move(filmTab), std::move(shotP), std::move(twTab), std::move(wlTab), std::move(editor), std::move(stTab),
			std::move(motionTab), std::move(display), std::move(trouble) };

		if (hookshot::CanBuildScene()) {
			Tab scene{ "Studio" };
			const auto selected = [this]() -> hookshot::SceneActor* {
				if (_sceneActorSel < 0 || static_cast<std::size_t>(_sceneActorSel) >= _sceneActors.size()) return nullptr;
				return &_sceneActors[static_cast<std::size_t>(_sceneActorSel)];
			};
			const auto needsActor = [selected] { return selected() ? 0 : 2; };
			std::vector<std::string> groups{ "Main Characters", "NPCs", "Monsters", "Animals", "Items & Props", "Shopkeepers" };
			const auto choices = [this] {
				std::vector<int> indices;
				const auto& assets = hookshot::SceneAssets();
				const auto cat = static_cast<hookshot::SceneCategory>(std::clamp(_sceneAssetGroup, 0, 5));
				for (int i = 0; i < static_cast<int>(assets.size()); ++i)
					if (assets[i].category == cat && !assets[i].editOnly && !assets[i].replayOnly)
						indices.push_back(i);
				if (indices.empty() && !assets.empty()) indices.push_back(0);
				return indices;
			};
			scene.cells.push_back(list("", "Asset Group", groups, &_sceneAssetGroup, 0, [this, choices] {
				const auto indices = choices();
				if (std::ranges::find(indices, _sceneAsset) == indices.end()) _sceneAsset = indices.front();
			}));
			Cell asset;
			asset.label = "Asset";
			asset.options = [choices] {
				std::vector<std::string> names;
				for (int index : choices()) names.push_back(hookshot::SceneAssets()[index].label);
				return names;
			};
			asset.index = [this, choices] {
				const auto indices = choices();
				const auto found = std::ranges::find(indices, _sceneAsset);
				return found == indices.end() ? 0 : static_cast<int>(found - indices.begin());
			};
			asset.select = [this, choices](int i) { _sceneAsset = choices()[i]; };
			asset.reset = [this, choices] { _sceneAsset = choices().front(); };
			scene.cells.push_back(std::move(asset));
			auto add = action("Add Actor", [this] { return std::format("+ Add ({}/{})", _sceneActors.size(), hookshot::kMaxSceneActors); },
				[this] { AddSceneActor(); });
			add.lock = [this] { return _sceneActors.size() >= hookshot::kMaxSceneActors ? 2 : 0; };
			scene.cells.push_back(std::move(add));
			Cell actor;
			actor.label = "Selected Actor";
			actor.options = [this] {
				std::vector<std::string> options;
				for (std::size_t i = 0; i < _sceneActors.size(); ++i)
					options.push_back(std::format("{} {}", i + 1, hookshot::SceneActorLabel(_sceneActors[i])));
				if (options.empty()) options.emplace_back("None");
				return options;
			};
			actor.index = [this] { return std::max(0, _sceneActorSel); };
			actor.select = [this](int i) {
				_sceneActorSel = i;
				_sceneJointEditing = false;
				_sceneJointSel = -1;
				_sceneJointDrag.reset();
			};
			actor.reset = [select = actor.select] { select(0); };
			actor.value = [this, selected] {
				const auto* item = selected();
				return item ? std::format("{} {}", _sceneActorSel + 1, hookshot::SceneActorLabel(*item))
				            : std::string("Select in frame");
			};
			actor.lock = [this] { return _sceneActors.empty() ? 2 : 0; };
			scene.cells.push_back(std::move(actor));
			// Pose and Expression: the character's own, then every other character's from the pose bank (still poses laid on
			// by joint name), then the shared library. One choice at a time in each list.
			struct StudioChoice { std::string label; int native = 0, bank = 0, shared = 0, live = 0; };
			const auto studioChoices = [selected](bool face) {
				std::vector<StudioChoice> list;
				list.push_back({ "Default" });
				const auto* item = selected();
				if (!item) return list;
				const auto& asset = hookshot::SceneAssets()[item->asset];
				const auto native = face ? asset.expressions : asset.poses;
				// the shared human poses and faces only fit people (the user 2026-11-29: "only need preset poses and expressions for
				// humanoids"; the Dinolfos broke in them): monsters and animals keep only their own stances
				const bool human = hookshot::SceneAssetIsHumanoid(item->asset);
				if (face && !human) return list;
				bool common = false;
				if (face && hookshot::SceneActorSupportsBank(item->id, true)) {
					// the common expressions first: the same list on every character, each its own built-in face
					// (the captured one where the pose bank has it, else played by the character's own animation and held)
					common = true;
					for (int k = 0; k < hookshot::kCommonFaceCount; ++k)
						list.push_back({ std::string(hookshot::SceneCommonFaceLabel(k)), 0, 0, 0, k + 1 });
				}
				// the eyes have their own sliders, so no "Eyes Closed" face; and no second "Sad" / "Surprised" next to the common ones
				const auto listed = [&](std::string_view label) {
					if (face && label == "Eyes Closed") return true;
					return std::ranges::any_of(list, [&](const StudioChoice& c) { return c.label == label; });
				};
				if (!face && human) {  // the model and action poses first: the same list on every character
					const auto mask = hookshot::SceneActorSharedPoseMask(item->id);
					const auto shared = hookshot::SceneSharedPoses();
					for (std::size_t i = 1; i < shared.size(); ++i)
						if (((mask >> i) & 1) && shared[i].key.starts_with("m-")) list.push_back({ std::string(shared[i].label), 0, 0, static_cast<int>(i) });
				}
				for (std::size_t i = 1; i < native.size(); ++i)
					if (!listed(native[i].label)) list.push_back({ native[i].label, static_cast<int>(i) });
				if (human && hookshot::SceneActorSupportsBank(item->id, face)) {
					const auto bank = hookshot::SceneBankPoses();
					for (std::size_t i = 0; i < bank.size(); ++i)
						if (bank[i].face == face && bank[i].pack != asset.pack && !bank[i].own && !bank[i].propped && !(face && bank[i].label == "Eyes Closed") &&
							(face || !bank[i].pack.starts_with("Player_")) &&
							(!face || hookshot::SceneActorFaceFits(item->id, static_cast<int>(i))))
							list.push_back({ std::format("{} ({})", bank[i].label, bank[i].source), 0, static_cast<int>(i) + 1 });
				}
				if (!face && human) {
					const auto mask = hookshot::SceneActorSharedPoseMask(item->id);
					const auto shared = hookshot::SceneSharedPoses();
					for (std::size_t i = 1; i < shared.size(); ++i)
						if (((mask >> i) & 1) && !shared[i].key.starts_with("m-")) list.push_back({ std::string(shared[i].label), 0, 0, static_cast<int>(i) });
				} else if (!common && hookshot::SceneActorSupportsSharedExpressions(item->id)) {  // the older made-up shapes: only where no common face exists
					const auto shared = hookshot::SceneSharedExpressions();
					for (std::size_t i = 1; i < shared.size(); ++i)
						if (std::ranges::none_of(list, [&](const StudioChoice& e) { return e.label == shared[i].label; }))
							list.push_back({ std::string(shared[i].label), 0, 0, static_cast<int>(i) });
				}
				return list;
			};
			for (const bool face : { false, true }) {
				Cell cell;
				cell.label = face ? "Expression" : "Pose";
				cell.options = [studioChoices, face] {
					std::vector<std::string> labels;
					for (const auto& c : studioChoices(face)) labels.push_back(c.label);
					return labels;
				};
				cell.index = [selected, studioChoices, face] {
					const auto* item = selected();
					if (!item) return 0;
					const int native = face ? item->expression : item->pose, bank = face ? item->bankFace : item->bankPose;
					const int shared = face ? item->sharedExpression : item->sharedPose;
					const auto list = studioChoices(face);
					int live = face ? item->liveFace : 0;
					if (face && !live && !native && bank > 0) {  // an older Save State names the character's own captured common face
						const auto all = hookshot::SceneBankPoses();
						if (static_cast<std::size_t>(bank) <= all.size() && all[static_cast<std::size_t>(bank) - 1].own &&
							all[static_cast<std::size_t>(bank) - 1].pack == hookshot::SceneAssets()[item->asset].pack)
							for (int k = 0; k < hookshot::kCommonFaceCount; ++k)
								if (all[static_cast<std::size_t>(bank) - 1].key.ends_with(std::string("/") + hookshot::SceneCommonFaceCommand(k))) live = k + 1;
					}
					for (std::size_t i = 1; i < list.size(); ++i) {
						if (live > 0 ? list[i].live == live : native > 0 ? list[i].native == native : bank > 0 ? list[i].bank == bank : shared > 0 && list[i].shared == shared)
							return static_cast<int>(i);
					}
					return 0;
				};
				cell.select = [this, selected, studioChoices, face](int index) {
					auto* item = selected();
					if (!item) return;
					const auto list = studioChoices(face);
					const auto choice = index > 0 && index < static_cast<int>(list.size()) ? list[static_cast<std::size_t>(index)] : StudioChoice{};
					(face ? item->expression : item->pose) = choice.native;
					(face ? item->bankFace : item->bankPose) = choice.bank;
					(face ? item->sharedExpression : item->sharedPose) = choice.shared;
					if (face) {
						item->liveFace = choice.live;
						// the eyes are the eye sliders' alone: a new face leaves them as they are (the user 2026-11-26)
						item->eyeManual = true;
					}
				};
				cell.reset = [select = cell.select] { select(0); };
				cell.hidden = [studioChoices, face] { return studioChoices(face).size() <= 1; };
				scene.cells.push_back(std::move(cell));
			}
			{
				// Expression strength, and the face in parts: brows, eyes and mouth can each come from another expression
				const auto percents = [] {
					std::vector<std::string> labels;
					for (int i = 0; i <= 20; ++i) labels.push_back(std::format("{}%", i * 10));  // up to 200 %: a stronger face
					return labels;
				};
				const auto canFace = [selected] { const auto* item = selected(); return item && hookshot::SceneActorSupportsBank(item->id, true) && !hookshot::SceneBankPoses().empty(); };
				const auto strengthCell = [&](std::string label, std::function<float*(hookshot::SceneActor&)> value, std::function<bool()> hidden) {
					Cell cell;
					cell.label = std::move(label);
					cell.options = percents;
					cell.index = [selected, value] { auto* item = selected(); return item ? std::clamp(static_cast<int>(std::lround(*value(*item) * 10)), 0, 20) : 10; };
					cell.select = [selected, value](int index) { if (auto* item = selected()) *value(*item) = static_cast<float>(std::clamp(index, 0, 20)) / 10.0F; };
					cell.reset = [select = cell.select] { select(10); };
					cell.hidden = std::move(hidden);
					scene.cells.push_back(std::move(cell));
				};
				strengthCell("Expression Strength", [](hookshot::SceneActor& a) { return &a.faceStrength; },
					[selected, canFace] { const auto* item = selected(); return !canFace() || !(item->bankFace > 0 || item->expression > 0 || item->liveFace > 0); });
				// one slider per eye, towards the character's own blink (both = eyes closed, one = a wink)
				for (std::size_t side = 0; side < 2; ++side) {
					Cell cell;
					cell.label = side == 0 ? "Left Eye" : "Right Eye";
					cell.options = [] {
						std::vector<std::string> labels{ "Open" };
						for (int i = 1; i < 10; ++i) labels.push_back(std::format("{}% closed", i * 10));
						labels.emplace_back("Closed");
						return labels;
					};
					cell.index = [selected, side] { auto* item = selected(); return item ? std::clamp(static_cast<int>(std::lround(item->eyeClose[side] * 10)), 0, 10) : 0; };
					cell.select = [selected, side](int index) { if (auto* item = selected()) item->eyeClose[side] = static_cast<float>(std::clamp(index, 0, 10)) / 10.0F; };
					cell.reset = [select = cell.select] { select(0); };
					cell.hidden = [selected] { const auto* item = selected(); return !item || !hookshot::SceneActorSupportsBank(item->id, true); };
					scene.cells.push_back(std::move(cell));
				}
				// face sliders on top of any face: brows, brow shape, one brow, smile / frown, mouth open (the user 2026-11-27)
				for (std::size_t which = 0; which < hookshot::kSceneFaceSliders; ++which) {
					const bool open = which == 4;  // Mouth Open runs 0..100 %, the others -100..100 %
					Cell cell;
					cell.label = hookshot::kSceneFaceSliderLabels[which];
					cell.options = [open] {
						std::vector<std::string> labels;
						for (int i = open ? 0 : -10; i <= 10; ++i) labels.push_back(i == 0 ? std::string("0") : std::format("{:+}%", i * 10));
						return labels;
					};
					cell.index = [selected, which, open] {
						const auto* item = selected();
						const int step = item ? static_cast<int>(std::lround(item->faceSlider[which] * 10)) : 0;
						return std::clamp(open ? step : step + 10, 0, open ? 10 : 20);
					};
					cell.select = [selected, which, open](int index) {
						if (auto* item = selected()) item->faceSlider[which] = static_cast<float>(open ? std::clamp(index, 0, 10) : std::clamp(index, 0, 20) - 10) / 10.0F;
					};
					cell.reset = [select = cell.select, open] { select(open ? 0 : 10); };
					cell.hidden = [selected] { const auto* item = selected(); return !item || !hookshot::SceneActorSupportsSharedExpressions(item->id); };
					scene.cells.push_back(std::move(cell));
				}
				// bank faces as list entries: 0 "Default" (the part follows the expression), then every captured face. One entry, not
				// "As Expression" and "Default" (the user 2026-11-28: "AS EXPRESSION should really always just be default")
				const auto faces = [selected] {  // every captured face; of the built-in common ones only the character's own
					std::vector<int> list;
					const auto bank = hookshot::SceneBankPoses();
					const auto* item = selected();
					const std::string own = item ? hookshot::SceneAssets()[item->asset].pack : std::string();
					for (std::size_t i = 0; i < bank.size(); ++i)
						if (bank[i].face && (!bank[i].own || bank[i].pack == own) && (!item || hookshot::SceneActorFaceFits(item->id, static_cast<int>(i)))) list.push_back(static_cast<int>(i) + 1);
					return list;
				};
				static constexpr const char* kParts[]{ "Brows", "Eyes", "Mouth" };
				for (std::size_t part = 0; part < 3; ++part) {
					Cell cell;
					cell.label = kParts[part];
					cell.options = [faces] {
						std::vector<std::string> labels{ "Default" };
						const auto bank = hookshot::SceneBankPoses();
						for (const int f : faces()) labels.push_back(std::format("{} ({})", bank[static_cast<std::size_t>(f) - 1].label, bank[static_cast<std::size_t>(f) - 1].source));
						return labels;
					};
					cell.index = [selected, faces, part] {
						const auto* item = selected();
						if (!item || item->partFace[part] <= 0) return 0;
						const auto list = faces();
						const auto found = std::ranges::find(list, item->partFace[part]);
						return found != list.end() ? static_cast<int>(found - list.begin()) + 1 : 0;
					};
					cell.select = [this, selected, faces, part](int index) {
						auto* item = selected();
						if (!item) return;
						const auto list = faces();
						item->partFace[part] = index <= 0 ? 0 : index - 1 < static_cast<int>(list.size()) ? list[static_cast<std::size_t>(index) - 1] : 0;
						if (part == 1) item->eyeManual = true;  // (the eye sliders keep the eyes)
					};
					cell.reset = [select = cell.select] { select(0); };
					cell.hidden = [canFace] { return !canFace(); };
					scene.cells.push_back(std::move(cell));
					strengthCell(std::format("{} Strength", kParts[part]), [part](hookshot::SceneActor& a) { return &a.partStrength[part]; },
						[selected, canFace, part] { const auto* item = selected(); return !canFace() || !(item->partFace[part] > 0 || item->bankFace > 0 || item->expression > 0 || item->liveFace > 0); });
				}
			}
			{
				// saved expressions, like Save Custom Pose in the joint editor (the user 2026-11-27: "we should have a 'Save expression' button")
				const auto noFace = [selected] { const auto* item = selected(); return !item || !hookshot::SceneActorSupportsSharedExpressions(item->id); };
				Cell savedFace;
				savedFace.label = "Saved Expression";
				savedFace.options = [this] {
					if (!_customFacesLoaded) LoadCustomFaces();
					std::vector<std::string> labels;
					if (_customFaces.empty()) labels.emplace_back("None saved");
					else for (const auto& f : _customFaces) labels.push_back(f.name);
					return labels;
				};
				savedFace.index = [this] {
					if (!_customFacesLoaded) LoadCustomFaces();
					return _customFaces.empty() ? 0 : std::clamp(_customFaceSel, 0, static_cast<int>(_customFaces.size()) - 1);
				};
				savedFace.select = [this](int i) {
					if (!_customFacesLoaded) LoadCustomFaces();
					if (!_customFaces.empty()) ApplyCustomFace(std::clamp(i, 0, static_cast<int>(_customFaces.size()) - 1));
				};
				savedFace.hidden = noFace;
				scene.cells.push_back(std::move(savedFace));
				auto saveFace = action("Save Expression", [] { return std::string("Save"); }, [this] { SaveCustomFaceNow(); });
				saveFace.hidden = noFace;
				scene.cells.push_back(std::move(saveFace));
				auto delFace = action("Delete Expression", [this] {
					if (!_customFacesLoaded) LoadCustomFaces();
					if (_customFaces.empty()) return std::string("None");
					return _customFaces[static_cast<std::size_t>(std::clamp(_customFaceSel, 0, static_cast<int>(_customFaces.size()) - 1))].name;
				}, [this] { DeleteCustomFace(_customFaceSel); });
				delFace.hidden = noFace;
				delFace.lock = [this] { if (!_customFacesLoaded) LoadCustomFaces(); return _customFaces.empty(); };
				scene.cells.push_back(std::move(delFace));
			}
			if (hookshot::CanEditSceneJoints()) {
				Cell lookAt;
				lookAt.label = "Look at Camera";
				lookAt.options = [] { return std::vector<std::string>{ "Off", "Head", "Eyes", "Both" }; };
				lookAt.index = [selected] { const auto* item = selected(); return item ? std::clamp(item->lookAtCamera, 0, 3) : 0; };
				lookAt.select = [selected](int i) { if (auto* item = selected()) item->lookAtCamera = std::clamp(i, 0, 3); };
				lookAt.reset = [selected] { if (auto* item = selected()) item->lookAtCamera = 0; };
				lookAt.hidden = [selected] { const auto* item = selected(); return !item || !hookshot::SceneAssets()[item->asset].jointEdits; };
				scene.cells.push_back(std::move(lookAt));

				// Eye direction by hand (the user 2026-11-28): across in 5 degree steps (the character's own left / right, as the
				// Left Eye / Left Hand cells), up / down in 2 degree steps; sliders in the Studio side panel. With Look at Camera on
				// Eyes or Both it shifts the gaze from the camera. A positive up / down turn looks UP (it was labelled Down:
				// the user 2026-11-28 "the up/down eye sliders are backwards").
				const auto addEyeAim = [&](std::string label, std::size_t axis, int steps, float stepDeg, const char* neg, const char* pos) {
					Cell eye;
					eye.label = std::move(label);
					eye.options = [steps, stepDeg, neg, pos] {
						std::vector<std::string> labels;
						for (int i = -steps; i <= steps; ++i)
							labels.push_back(i == 0 ? std::string("Straight") : std::format("{} {:.0f}°", i < 0 ? neg : pos, std::abs(i) * stepDeg));
						return labels;
					};
					eye.index = [selected, axis, steps, stepDeg] { const auto* item = selected(); return item ? std::clamp(static_cast<int>(std::lround(item->eyeAim[axis] / stepDeg)) + steps, 0, 2 * steps) : steps; };
					eye.select = [selected, axis, steps, stepDeg](int i) { if (auto* item = selected()) item->eyeAim[axis] = static_cast<float>(std::clamp(i, 0, 2 * steps) - steps) * stepDeg; };
					eye.reset = [selected, axis] { if (auto* item = selected()) item->eyeAim[axis] = 0; };
					eye.hidden = [selected] { const auto* item = selected(); return !item || !hookshot::SceneAssets()[item->asset].jointEdits; };
					scene.cells.push_back(std::move(eye));
				};
				// (the user 2026-11-28 "go a bit further with the eye sliders": +-45 across, +-20 up / down; were +-30 / +-10)
				addEyeAim("Eyes Left / Right", 0, 9, 5.0F, "Left", "Right");
				addEyeAim("Eyes Up / Down", 1, 10, 2.0F, "Down", "Up");

				const auto addHandCell = [&](std::string label, int hookshot::SceneActor::*field) {
					Cell hand;
					hand.label = std::move(label);
					hand.options = [] { return std::vector<std::string>{ "Default", "Relaxed", "Fist", "Point", "Peace", "Open" }; };
					hand.index = [selected, field] { const auto* item = selected(); return item ? std::clamp(item->*field, 0, 5) : 0; };
					hand.select = [selected, field](int i) { if (auto* item = selected()) item->*field = std::clamp(i, 0, 5); };
					hand.reset = [selected, field] { if (auto* item = selected()) item->*field = 0; };
					hand.hidden = [selected] { const auto* item = selected(); return !item || !hookshot::SceneAssets()[item->asset].jointEdits; };
					scene.cells.push_back(std::move(hand));
				};
				addHandCell("Left Hand", &hookshot::SceneActor::leftHand);
				addHandCell("Right Hand", &hookshot::SceneActor::rightHand);
				// where they show (the user 2026-11-28): Look at Camera and the hands with the pose and expression, the eye direction
				// with the hand-made face (after Right Eye)
				const auto moveAfter = [&](std::initializer_list<const char*> labels, const char* after) {
					std::vector<Cell> moved;
					for (const char* l : labels) {
						const auto it = std::ranges::find(scene.cells, std::string_view(l), &Cell::label);
						if (it != scene.cells.end()) moved.push_back(std::move(*it)), scene.cells.erase(it);
					}
					auto at = std::ranges::find(scene.cells, std::string_view(after), &Cell::label);
					if (at == scene.cells.end()) { for (auto& c : moved) scene.cells.push_back(std::move(c)); return; }
					scene.cells.insert(at + 1, std::make_move_iterator(moved.begin()), std::make_move_iterator(moved.end()));
				};
				moveAfter({ "Look at Camera", "Left Hand", "Right Hand" }, "Expression Strength");
				moveAfter({ "Eyes Left / Right", "Eyes Up / Down" }, "Right Eye");
			}
			if (hookshot::CanEditSceneJoints()) {
				auto joints = toggle("", "Edit Joints", &_sceneJointEditing, false);
				const auto modeSelect = joints.select;
				joints.select = [this, modeSelect](int on) {
					modeSelect(on);
					_sceneJointSel = -1;
					_sceneJointDrag.reset();
				};
				joints.hidden = [selected] { const auto* item = selected(); return !item || !hookshot::SceneAssets()[item->asset].jointEdits; };
				scene.cells.push_back(std::move(joints));
				struct JointEntry { int slot; std::string label; };
				const auto jointEntries = [this] {
					std::vector<JointEntry> out;
					hookshot::SceneJointPoints points;
					const auto id = SceneJointTarget();
					if (!id || !hookshot::SceneActorJoints(id, points)) return out;
					auto addGroup = [&](const char* hdr, std::initializer_list<int> slots) {
						bool any = false;
						for (int s : slots)
							if (s >= 0 && s < static_cast<int>(points.size()) && points[static_cast<std::size_t>(s)].valid) { any = true; break; }
						if (!any) return;
						out.push_back({ -1, std::string("--- ") + hdr + " ---" });
						for (int s : slots)
							if (s >= 0 && s < static_cast<int>(points.size()) && points[static_cast<std::size_t>(s)].valid)
								out.push_back({ s, SceneJointLabel(s) });
					};
					addGroup("HEAD / NECK", { 4, 3 });
					addGroup("TORSO", { 2, 1, 0 });
					addGroup("ARMS / HANDS", { 5, 6, 7, 8, 9, 10 });
					addGroup("LEGS / FEET", { 11, 12, 13, 14, 15, 16 });
					addGroup("FINGERS", { 17, 18, 19, 20, 21, 22, 23, 24, 25, 26 });
					// Omit the OTHER section on humanoid characters; only list non-toe own joints for non-humanoids
					// (animals/monsters) that have none of the standard humanoid joints above.
					if (out.empty()) {
						for (int s = static_cast<int>(hookshot::kSceneJoints.size()); s < static_cast<int>(points.size()); ++s) {
							if (!points[static_cast<std::size_t>(s)].valid) continue;
							const std::string lbl = SceneJointLabel(s);
							std::string low = lbl;
							for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
							if (low.find("toe") != std::string::npos) continue;
							out.push_back({ s, lbl });
						}
					}
					return out;
				};
				Cell pickJoint;
				pickJoint.label = "Joint";
				pickJoint.options = [jointEntries] {
					std::vector<std::string> labels;
					for (const auto& e : jointEntries()) labels.push_back(e.label);
					return labels;
				};
				pickJoint.index = [this, jointEntries] {
					const auto entries = jointEntries();
					for (int i = 0; i < static_cast<int>(entries.size()); ++i)
						if (entries[static_cast<std::size_t>(i)].slot == _sceneJointSel && _sceneJointSel >= 0) return i;
					for (int i = 0; i < static_cast<int>(entries.size()); ++i)
						if (entries[static_cast<std::size_t>(i)].slot >= 0) return i;
					return 0;
				};
				pickJoint.select = [this, jointEntries](int i) {
					const auto entries = jointEntries();
					if (i >= 0 && i < static_cast<int>(entries.size()) && entries[static_cast<std::size_t>(i)].slot >= 0)
						_sceneJointSel = entries[static_cast<std::size_t>(i)].slot;
					_sceneJointDrag.reset();
				};
				pickJoint.reset = [this] { _sceneJointSel = -1; _sceneJointDrag.reset(); };
				pickJoint.value = [this] {
					return _sceneJointSel < 0 ? std::string("Select a joint") : SceneJointLabel(_sceneJointSel);
				};
				pickJoint.hidden = [jointEntries] { return jointEntries().empty(); };
				scene.cells.push_back(std::move(pickJoint));
				auto handles = toggle("", "Hide Joint Handles", &_sceneJointHandles, true, { "Hidden", "Shown" });  // a checkbox in the side panel (the user 2026-11-29)
				handles.hidden = [this] { return !SceneJointTarget(); };
				scene.cells.push_back(std::move(handles));
				auto tool = list("", "Joint Tool", { "Move", "Rotate" }, &_sceneJointTool, 1);
				tool.hidden = [this] { return !SceneJointTarget() || _sceneJointSel < 0; };
				scene.cells.push_back(std::move(tool));
				auto reset = action("Reset Joint", [this] {
					return _sceneJointSel < 0 ? std::string("Select a joint") :
						SceneJointLabel(_sceneJointSel);
				}, [this] { ResetSceneJoint(); });
				reset.hidden = [this] { return !SceneJointTarget(); };
				scene.cells.push_back(std::move(reset));
				auto resetAll = action("Reset Joints", [] { return std::string("Reset"); }, [this, selected] {
					if (auto* item = selected()) {
						item->joints = {};
						item->fingerCurl = {};
					}
					_sceneJointDrag.reset();
				});
				resetAll.hidden = [this] { return !SceneJointTarget(); };
				scene.cells.push_back(std::move(resetAll));
				Cell customPose;
				customPose.label = "Custom Pose";
				customPose.options = [this] {
					if (!_customPosesLoaded) LoadCustomPoses();
					std::vector<std::string> labels;
					if (_customPoses.empty()) labels.emplace_back("None saved");
					else for (const auto& p : _customPoses) labels.push_back(p.name);
					return labels;
				};
				customPose.index = [this] {
					if (!_customPosesLoaded) LoadCustomPoses();
					return _customPoses.empty() ? 0 : std::clamp(_customPoseSel, 0, static_cast<int>(_customPoses.size()) - 1);
				};
				customPose.select = [this](int i) {
					if (!_customPosesLoaded) LoadCustomPoses();
					if (!_customPoses.empty()) ApplyCustomPose(std::clamp(i, 0, static_cast<int>(_customPoses.size()) - 1));
				};
				customPose.lock = needsActor;
				scene.cells.push_back(std::move(customPose));
				auto savePose = action("Save Custom Pose", [] { return std::string("Save"); }, [this] { SaveCustomPoseNow(); });
				savePose.lock = needsActor;
				scene.cells.push_back(std::move(savePose));
				auto delPose = action("Delete Custom Pose", [this] {
					if (!_customPosesLoaded) LoadCustomPoses();
					if (_customPoses.empty()) return std::string("None");
					return _customPoses[static_cast<std::size_t>(std::clamp(_customPoseSel, 0, static_cast<int>(_customPoses.size()) - 1))].name;
				}, [this] { DeleteCustomPose(_customPoseSel); });
				delPose.lock = [this] {
					if (!_customPosesLoaded) LoadCustomPoses();
					return _customPoses.empty();
				};
				scene.cells.push_back(std::move(delPose));
			}
			auto transform = [&](std::string name, int axis, float step) {
				Cell cell;
				cell.label = std::move(name);
				cell.studioAxis = axis;
				cell.options = [] { return std::vector<std::string>{ "Decrease", "Current", "Increase" }; };
				cell.index = [] { return 1; };
				cell.select = [this, selected, axis, step](int i) {
					if (auto* item = selected()) {
						// a placement by hand stays: no more automatic putting on the ground (the user 2026-11-27: items
						// "always seem to drop to the ground, even if i move them up in the air")
						if (_groundRetryId == item->id) _groundRetryId = -1;
						if (_groundId == item->id) _groundId = -1;
						const float delta = step * static_cast<float>(i - 1);
						if (axis == 3) item->yaw = std::remainder(item->yaw + delta, 360.0F);
						else if (axis == 4) item->pitch = std::remainder(item->pitch + delta, 360.0F);
						else if (axis == 5) item->roll = std::remainder(item->roll + delta, 360.0F);
						else item->position[axis] += delta, item->holdHeight = item->holdHeight || axis == 2;
					}
				};
				cell.lock = needsActor;
				scene.cells.push_back(std::move(cell));
			};
			transform("Position X", 0, 0.25F);
			transform("Position Y", 1, 0.25F);
			transform("Height", 2, 0.25F);
			transform("Rotate X", 4, 15.0F);
			transform("Rotate Y", 5, 15.0F);
			transform("Rotate Z", 3, 15.0F);
			auto remove = action("Remove Actor", [] { return std::string("Remove"); }, [this] { DeleteSceneActor(); });
			remove.lock = needsActor;
			scene.cells.push_back(std::move(remove));
			// Monsters run their own AI, which still moves them a little when they are edited (the user 2026-11-29: "maybe we need a
			// 'reset animation' button for bosses"): spawn it again in the same place with the same settings (a new id = a fresh
			// actor; whatever holds a reference to the old id follows).
			auto respawn = action("Reset Animation", [] { return std::string("Reset"); }, [this] { ResetSceneActorAnimation(_sceneActorSel, "Reset Animation"); });
			respawn.lock = needsActor;
			respawn.hidden = [this] {
				if (_sceneActorSel < 0 || _sceneActorSel >= static_cast<int>(_sceneActors.size())) return true;
				const auto& a = _sceneActors[static_cast<std::size_t>(_sceneActorSel)];
				return a.livePlayer || a.liveActor || a.asset < 0 || static_cast<std::size_t>(a.asset) >= hookshot::SceneAssets().size() ||
					hookshot::SceneAssets()[static_cast<std::size_t>(a.asset)].category != hookshot::SceneCategory::Monster;
			};
			scene.cells.push_back(std::move(respawn));
			auto hideLink = toggle("", "Hide Link", &_hidePlayer, false);
			const auto onHideLink = hideLink.select;
			hideLink.select = [this, onHideLink](int on) {
				onHideLink(on);
				hookshot::SetHidePlayer(_hidePlayer);
			};
			scene.cells.push_back(std::move(hideLink));
			for (auto [label, flag] : { std::pair{ "Hide Monsters", &_hideMonsters }, std::pair{ "Hide NPCs", &_hideNpcs }, std::pair{ "Hide Animals", &_hideAnimals } }) {
				auto cell = toggle("", label, flag, false);
				const auto on = cell.select;
				cell.select = [this, on](int v) {
					on(v);
					SendHideWorld();
				};
				scene.cells.push_back(std::move(cell));
			}
			for (const char* key : { "backdrop", "backdrop_style", "backdrop_distance", "backdrop_edge" }) {
				auto cell = take(key, {}, &studio);
				cell.key.clear();  // the backdrop belongs to a photo session or Save State
				if (std::string_view(key) != "backdrop")
					cell.hidden = [this] { return _backdrop == 0; };
				put(scene, std::move(cell));
			}
			scene.cells.push_back(action("Clear Scene", [] { return std::string("Clear"); }, [this] {
				_sceneActors.clear();
				_sceneEditing = false;
				_sideScroll = 0;
				_sceneActorSel = 0;
				_sceneJointEditing = false;
				_sceneJointSel = -1;
				_sceneJointDrag.reset();
				_backdrop = 0;
				_backdropWallInit = false;
				_hidePlayer = false;
				hookshot::SetHidePlayer(false);
				_hideMonsters = _hideNpcs = _hideAnimals = false;
				SendHideWorld();
			}));
			scene.notice = [this] {
				if (!_sceneEditing) return std::string("Select a character in the scene or the list to edit");
				if (const auto id = SceneJointTarget()) {
					hookshot::SceneJointPoints points;
					if (hookshot::SceneActorJoints(id, points))
						return std::string(_sceneJointHandles ? "Click a joint   G: move   R: rotate   H: hide handles" : "Handles hidden: sliders only   H: show handles");
					std::array<float, 3> position;
					return hookshot::SceneActorPosition(id, position) ? std::string("No editable joints on this rig") :
						std::string("Waiting for the character rig");
				}
				return std::string("Drag actor to move   Shift: turn   Ctrl: height");
			};
			// faces, hands and eye aim are for people only (monsters / animals: own stances, joint editing, look at camera)
			for (auto& c : scene.cells) {
				static constexpr std::string_view kHumanOnly[]{ "Expression Strength", "Left Eye", "Right Eye", "Brows", "Eyes", "Mouth", "Saved Expression",
					"Save Expression", "Delete Expression", "Left Hand", "Right Hand", "Eyes Left / Right", "Eyes Up / Down" };
				bool humanOnly = std::ranges::find(kHumanOnly, std::string_view(c.label)) != std::end(kHumanOnly);
				for (std::size_t w = 0; w < hookshot::kSceneFaceSliders; ++w) humanOnly |= c.label == hookshot::kSceneFaceSliderLabels[w];
				if (!humanOnly) continue;
				c.hidden = [selected, old = c.hidden] { const auto* item = selected(); return (item && !hookshot::SceneAssetIsHumanoid(item->asset)) || (old && old()); };
			}
			const auto position = std::ranges::find(_tabs, "Time / Weather", &Tab::name);
			_tabs.insert(position, std::move(scene));
		}
	}

	// (the Lighting chips call Photomode::ApplyLightPreset / LightPresetNames in Photomode.cpp: one preset list for the whole menu)

	// The depth calibration (projection, planes, the game's FOV) belongs to one game: saved as "<key>.<exe>" in the shared
	// settings file, so one game's (or one profile's) values never leak into another.
	std::string Photomode::CellKey(const std::string& key) const
	{
		if (key != "depth_projection" && key != "near_plane" && key != "far_plane" && key != "game_fov" && key != "flip_vertical") return key;
		std::string e;
		for (const wchar_t ch : _exeStem) e += static_cast<char>(ch < 128 ? ch : L'_');
		for (auto& ch : e) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		return key + "." + e;
	}

	void Photomode::LoadCellValues()
	{
		// Every game start begins with the default camera (the user 2026-11-29: "reset all camera settings when closing and
		// reopening the game. keep save states, but everything else should reset"). Only what isn't a camera setting is
		// read back: the per-game depth calibration (focus needs it), the menu size and window layout. Hotkeys
		// ([hotkeys]), the photo folder ([capture]) and save states (their own files) are not in these cells at all.
		constexpr bool kRestoreCamera = false;
		if (kRestoreCamera) {
			if (const auto saved = _cfg.Value("camera", "editor_point_curve"); saved)
				if (auto points = film::DecodePointCurve(*saved)) _gradeAdjustments.pointCurve = std::move(*points);
			if (auto data = _cfg.Value("grade_lut", "cube"); data && !data->empty()) {
				auto cube = film::DecodeCube(*data);
				if (cube) SetImportedLut(std::move(cube), _cfg.Value("grade_lut", "name").value_or("Saved LUT"), std::move(*data));
				else Notify("Saved LUT could not be read", true);
			}
		}
		for (auto& t : _tabs) {
			for (auto& c : t.cells) {
				if (c.key.empty()) continue;
				// (preferences, not camera settings: kept like the menu size)
				const bool preference = c.key == "ui_size" || c.key == "camera_collision" || c.key == "fps_counter" || c.key == "smooth_motion_v4";
				if (!kRestoreCamera && CellKey(c.key) == c.key && !preference) continue;
				const auto v = _cfg.Value("camera", CellKey(c.key));
				if (!v) continue;
				const auto opts = c.options();
				for (int i = 0; i < static_cast<int>(opts.size()); ++i) {
					if (opts[static_cast<std::size_t>(i)] == *v) {
						c.select(i);
						break;
					}
				}
			}
		}
		// Photo Size and Tiled Shot mirror each other when picked, so the one loaded last overwrote the other: a saved
		// "photo_size = 4x" with "tiled_shot = Off" came back as Screen at every start. The saved pair is put back as written.
		{
			auto saved = [this](const char* key, std::initializer_list<const char*> names) {
				const auto v = _cfg.Value("camera", key);
				int        i = 0;
				for (const char* n : names) {
					if (v && *v == n) return i;
					++i;
				}
				return -1;
			};
			const int size = saved("photo_size", { "Screen", "2x", "3x", "4x" });
			const int tiles = saved("tiled_shot", { "Off", "2x2", "3x3", "4x4", "6x6", "8x8" });
			if (kRestoreCamera && size >= 0 && tiles >= 0) {
				_photoSize = size;
				_tileCount = tiles > 0 ? tiles : size;  // a bigger size is shot as tiles here: keep the two cells in step
				if (tiles > 3) _photoSize = 3;
			}
		}
		if (const auto v = _cfg.Value("camera", "editor_collapsed")) _editorCollapsed = static_cast<std::uint32_t>(std::strtoul(v->c_str(), nullptr, 10));  // folded Editor sections
		for (std::size_t i = 0; i < _sideLayout.size(); ++i) {  // where each side window was left
			const auto v = _cfg.Value("camera", std::format("side_window_{}", i));
			SideLayout s;
			int        folded = 0;
			if (!v || sscanf_s(v->c_str(), "%f %f %f %f %d", &s.x, &s.y, &s.w, &s.hgt, &folded) != 5) continue;
			if (!std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.w) || !std::isfinite(s.hgt)) continue;
			s.x = s.x < 0 ? -1.0F : std::min(s.x, 1.0F);
			s.y = s.y < 0 ? -1.0F : std::min(s.y, 1.0F);
			s.w = std::clamp(s.w, 0.0F, 4000.0F);
			s.hgt = std::clamp(s.hgt, 0.0F, 4000.0F);
			s.min = folded != 0;
			_sideLayout[i] = s;
		}
		if (const auto fp = _cfg.Value("camera", "focus_point"); kRestoreCamera && fp) {
			float u = 0.5F, v = 0.5F;
			if (sscanf_s(fp->c_str(), "%f,%f", &u, &v) == 2) {
				_cs.focusU = std::clamp(u, 0.0F, 1.0F);
				_cs.focusV = std::clamp(v, 0.0F, 1.0F);
			}
		}
		auto num = [this](const char* k, double def, double lo, double hi) {
			const auto v = _cfg.Value("camera", k);
			double     d = def;
			if (v && sscanf_s(v->c_str(), "%lf", &d) != 1) d = def;
			return std::clamp(d, lo, hi);
		};
		_flySpeed = kRestoreCamera ? num("fly_speed", 1.0, 0.05, 20.0) : 1.0;
		_lookSpeed = kRestoreCamera ? num("look_speed", 1.0, 0.1, 5.0) : 1.0;
		hookshot::SetFlyScale(_flySpeed, _lookSpeed);
		// The game's HUD stays hidden in photos and vertical images use the best framing available.
		_cs.hideHud = true;
		_vertical = 0;
		_photoMethod = 0;  // (Size Method is not in the menu: Auto)
		_backdrop = 0;     // backdrops belong to a photo session or Save State
		_dirtySince = -1.0;  // loading isn't a change
	}

	void Photomode::SaveCellValues()
	{
		for (auto& t : _tabs) {
			for (auto& c : t.cells) {
				if (c.key.empty()) continue;
				if (c.editorSection >= 0) _cfg.SetValue("camera", CellKey(c.key), c.Value());
				else {
					const auto opts = c.options();
					if (!opts.empty()) _cfg.SetValue("camera", CellKey(c.key), opts[static_cast<std::size_t>(std::clamp(c.index(), 0, static_cast<int>(opts.size()) - 1))]);
				}
			}
		}
		_cfg.SetValue("camera", "focus_point", std::format("{:.3f},{:.3f}", _cs.focusU, _cs.focusV));
		_cfg.SetValue("camera", "fly_speed", std::format("{:.3f}", _flySpeed));
		_cfg.SetValue("camera", "look_speed", std::format("{:.3f}", _lookSpeed));
		_cfg.SetValue("grade_lut", "name", _importedLutName);
		_cfg.SetValue("grade_lut", "cube", _importedLutData);
		_cfg.SetValue("camera", "editor_point_curve", film::EncodePointCurve(_gradeAdjustments.pointCurve));
		_cfg.SetValue("camera", "editor_collapsed", std::to_string(_editorCollapsed));
		for (std::size_t i = 0; i < _sideLayout.size(); ++i) {
			const auto& s = _sideLayout[i];
			_cfg.SetValue("camera", std::format("side_window_{}", i), std::format("{:.4f} {:.4f} {:.1f} {:.1f} {}", s.x, s.y, s.w, s.hgt, int(s.min)));
		}
	}

	// ---- layout helpers --------------------------------------------------------------------------------

	float Photomode::Gui() const
	{
		static constexpr float kSize[] = { 0.75F, 1.0F, 1.3F };
		const float h = ImGui::GetIO().DisplaySize.y;
		return std::max(0.75F, h / 540.0F * kSize[std::clamp(_uiSize, 0, 2)]);
	}

	// The mod's panel: a strip along the bottom of the screen: the tab bar, then one row of controls.
	Photomode::PanelGeom Photomode::Panel(float w, float h) const
	{
		const float g = Gui();
		PanelGeom   p;
		p.x0 = 0;
		p.x1 = w;
		p.y0 = h - PanelH() * g;
		p.y1 = p.footY0 = h;
		p.titleY1 = p.listY0 = p.y0 + TABBAR_H * g;
		p.rowH = ROW_H * g;
		p.perPage = PER_PAGE;
		return p;
	}

	bool Photomode::InPanel(float x, float y, float w, float h) const
	{
		if (!_panelOpen) return false;
		const auto p = Panel(w, h);
		if (HasSidePanel() && x >= _lwRect[0] && x < _lwRect[2] && y >= _lwRect[1] && y < _lwRect[3]) return true;
		if (TimelineShown() && x >= _tlRect[0] && x < _tlRect[2] && y >= _tlRect[1] && y < _tlRect[3]) return true;
		if (TimelineShown() && _tlPop && x >= _tlPopRect[0] && x < _tlPopRect[2] && y >= _tlPopRect[1] && y < _tlPopRect[3]) return true;
		return x >= p.x0 && x < p.x1 && y >= p.y0 && y < p.y1;
	}

	namespace
	{
		bool In(const float r[4], float x, float y) { return x >= r[0] && x < r[2] && y >= r[1] && y < r[3]; }
		void SetRect(float r[4], float x0, float y0, float x1, float y1) { r[0] = x0, r[1] = y0, r[2] = x1, r[3] = y1; }
	}

	// The cells of a tab that are shown: a tab with a notice hides the cells this game cannot do (no wall of n/a).
	std::vector<Photomode::Cell*> Photomode::TabCells(int a_tab) const
	{
		std::vector<Cell*> out;
		if (a_tab < 0 || a_tab >= static_cast<int>(_tabs.size())) return out;
		auto&      t = const_cast<Tab&>(_tabs[static_cast<std::size_t>(a_tab)]);
		if (t.name == "Lights" || t.name == "Editor" || t.name == "Studio" || t.name == "Replay") return out;
		std::vector<Cell*> bigs;
		for (auto& c : t.cells) {
			if (c.hidden && c.hidden()) continue;  // (Sensor, Focal Length without a real zoom)
			if (c.Lock() == 2) continue;  // n/a here (needs something Hookshot / Longshot don't offer): not shown at all
			(c.big ? bigs : out).push_back(&c);
		}
		out.insert(out.end(), bigs.begin(), bigs.end());
		return out;
	}

	void Photomode::SetActiveTab(int a_tab)
	{
		if (a_tab == _activeTab) return;
		_sceneDrag.reset();
		_sceneJointDrag.reset();
		_sceneSliderPreview.reset();
		_maskDrawing = _maskDragging = false;
		if (_draggingDayHour) {
			_dayHour = -1;
			_draggingDayHour = false;
		}
		_lwDrag = -1;
		_lwSel = 0;
		_lwClickRow = -1;
		_lwRows.clear();
		_sideScroll = 0;
		_sideScrollMax = 0;
		std::ranges::fill(_lwRect, 0.0F);
		_durTyping.store(false, std::memory_order_relaxed);  // (a duration being typed on Motion must not keep the number keys)
		_activeTab = a_tab;
		_page = 0;
		_openCell = -1;
	}

	bool Photomode::OnStudioPage() const
	{
		const auto& n = ActiveTabName();
		return n == "Lights" || n == "Props";
	}

	// A long tab is paged, with the mod's arrow strip at the right end of the row.
	std::vector<Photomode::Cell*> Photomode::PageCells()
	{
		const auto         cells = TabCells(_activeTab);
		std::vector<Cell*> out;
		const int          pages = PageCount();
		const int          start = pages > 1 ? std::min(_page, pages - 1) * PER_PAGE : 0;
		const int          end = pages > 1 ? std::min(static_cast<int>(cells.size()), start + PER_PAGE) : static_cast<int>(cells.size());
		for (int i = start; i < end; ++i) out.push_back(cells[static_cast<std::size_t>(i)]);
		return out;
	}

	int Photomode::PageCount() const
	{
		const int n = static_cast<int>(TabCells(_activeTab).size());
		return n > PER_PAGE + 1 ? (n + PER_PAGE - 1) / PER_PAGE : 1;
	}

	namespace
	{
		constexpr float SHUTTER_GAP = 30;  // half the width kept free in the middle of the row for the shutter button (GUI px)
		// Control i of n: half of them left of the shutter button, half right of it.
		void CellSpan(int i, int n, float w, float left, float right, float g, float& x0, float& x1)
		{
			const int   nl = (n + 1) / 2, nr = n - nl;
			const float lEnd = w / 2 - SHUTTER_GAP * g, rBegin = w / 2 + SHUTTER_GAP * g;
			if (i < nl) {
				const float span = (lEnd - left) / static_cast<float>(std::max(nl, 1));
				x0 = std::round(left + static_cast<float>(i) * span);
				x1 = std::round(left + static_cast<float>(i + 1) * span);
			} else {
				const float span = (right - rBegin) / static_cast<float>(std::max(nr, 1));
				x0 = std::round(rBegin + static_cast<float>(i - nl) * span);
				x1 = std::round(rBegin + static_cast<float>(i - nl + 1) * span);
			}
		}
	}

	int Photomode::CellAt(float x, float y, float w, float h)
	{
		const float g = Gui();
		const float rowTop = h - PanelH() * g + TABBAR_H * g;
		const float left = PageCount() > 1 ? 28 * g : 0.0F;
		const float right = PageCount() > 1 ? w - 28 * g : w;  // (beyond left/right are the page arrows)
		if (y < rowTop || y > h || x < left || x >= right) return -1;
		const int n = static_cast<int>(PageCells().size());
		if (n == 0) return -1;
		for (int i = 0; i < n; ++i) {
			float x0, x1;
			CellSpan(i, n, w, left, right, g, x0, x1);
			if (x >= x0 && x < x1) return i;
		}
		return -1;  // (the shutter button's gap)
	}

	std::string Photomode::ReadoutLine() const
	{
		using namespace cam;
		const auto& s = _cs;
		const double ev = EvComp(s);
		std::string  out;
		if (s.mode != 3) out += std::string(kModes[static_cast<std::size_t>(s.mode)]) + "  \xC2\xB7  ";
		out += std::string(kAspects[static_cast<std::size_t>(s.aspect)].label);
		out += std::format("   \xC2\xB7   f/{} \xC2\xB7 {} \xC2\xB7 ISO {}", FLabel(FNumber(s)), ShutterLabel(ShutterSeconds(s)), s.autoIso ? std::format("AUTO {}", Iso(s)) : std::to_string(Iso(s)));
		if (std::abs(ev) >= 0.05) out += std::format("   \xC2\xB7   {:+.1f} EV", ev);
		if (WbKelvin(s) != 5500) out += std::format("   \xC2\xB7   {}K", WbKelvin(s));
		const bool canStep = _adapter.Has(PM_CAP_FREEZE) && _adapter.Has(PM_CAP_STEP);
		const bool dof = s.dof && _adapter.Has(PM_CAP_CAMERA_WRITE) && _adapter.IsFreeCamera();
		if (SubframeCount(s, canStep, 1.0 / _frameDt, false) > 1) out += "   \xC2\xB7   LONG";
		if (dof || (s.dof && _liveDof && _depthEnabled && depth::GetStatus().found)) out += "   \xC2\xB7   DOF";
		if (s.nd) out += std::string("   \xC2\xB7   ") + std::string(kNd[static_cast<std::size_t>(s.nd)].label);
		if (_adapter.IsFreeCamera()) out += "   \xC2\xB7   FLOAT";
		if (_adapter.IsFrozen()) out += "   \xC2\xB7   FROZEN";
		if (_hotsampleIndex) out += "   \xC2\xB7   HOTSAMPLE";
		out += std::format("   \xC2\xB7   ~{:.0f}mm", s.focalMm);
		return out;
	}

	// Pose Mode overlay: bones as lines between key joints, joints as dots (hover = cyan, selected = yellow with a
	// rotation ring while dragging)
	// Studio lights on screen while the panel is open: a ring per light with its number and type, a line along its beam,
	// the selected one brighter. Never in photos (the overlay is drawn after the capture).
	void Photomode::DrawStudioMarkers(ImDrawList* dl, float /*w*/, float /*h*/, float g) const  // projected into _view
	{
		if (!_panelOpen || !_sMarkers || _sLights.empty() || _seq.Active()) return;
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) return;
		for (std::size_t i = 0; i < _sLights.size(); ++i) {
			const auto& l = _sLights[i].l;
			float       sx = 0, sy = 0, ex = 0, ey = 0;
			bool        beam = false;
			if (!StudioMarkerAt(cp, i, sx, sy, ex, ey, beam)) continue;
			const bool  sel = static_cast<int>(i) == _sSel || static_cast<int>(i) == _sDrag.light;
			const bool  hov = static_cast<int>(i) == _sHover;
			const ImU32 col = sel ? IM_COL32(255, 210, 77, 255) : (hov ? IM_COL32(120, 220, 255, 255) : IM_COL32(230, 230, 230, 170));
			const float th = (sel || hov ? 2.5F : 1.5F) * g;
			if (beam) {  // the beam, with a handle at its end to turn the light
				dl->AddLine({ sx, sy }, { ex, ey }, col, th);
				const bool hh = hov && _sHoverHandle;
				dl->AddCircleFilled({ ex, ey }, (hh ? 7.0F : 5.0F) * g, hh ? IM_COL32(120, 220, 255, 255) : col);
				dl->AddCircle({ ex, ey }, (hh ? 7.0F : 5.0F) * g, IM_COL32(0, 0, 0, 200), 0, 1.0F * g);
			}
			dl->AddCircle({ sx, sy }, (sel || hov ? 11.0F : 8.0F) * g, col, 0, th);
			dl->AddCircleFilled({ sx, sy }, 3 * g, col);
			const std::string label = std::format("{} {}", i + 1, StudioTypes()[static_cast<std::size_t>(l.type)]);
			dl->AddText({ sx + 13 * g, sy - 8 * g }, col, label.c_str());
		}
		if (_sDrag.mode == 1 || (_sHover >= 0 && !_sHoverHandle && _sDrag.mode == 0)) {
			const char* tip = _sDrag.mode == 1 ? (_sDrag.vertical ? "moving up / down" : "moving  \xC2\xB7  hold Shift: up / down")
			                                   : "drag: move  \xC2\xB7  Shift+drag: height  \xC2\xB7  wheel: turn  \xC2\xB7  Shift+wheel: tilt";
			float mx, my;
			{
				std::scoped_lock l(const_cast<std::mutex&>(_mouseLock));
				mx = _mouseX;
				my = _mouseY;
			}
			const float tw = ImGui::CalcTextSize(tip).x;
			dl->AddText({ std::min(mx + 16 * g, ImGui::GetIO().DisplaySize.x - tw - 6 * g), my + 14 * g }, IM_COL32(255, 255, 255, 230), tip);
		} else if (_sDrag.mode == 2 || (_sHover >= 0 && _sHoverHandle)) {
			float mx, my;
			{
				std::scoped_lock l(const_cast<std::mutex&>(_mouseLock));
				mx = _mouseX;
				my = _mouseY;
			}
			const float tw = ImGui::CalcTextSize("drag: point the light").x;
			dl->AddText({ std::min(mx + 16 * g, ImGui::GetIO().DisplaySize.x - tw - 6 * g), my + 14 * g }, IM_COL32(255, 255, 255, 230), "drag: point the light");
		}
	}

	// Interactive Keys & Hotkeys window (Ctrl+H): click any keybind to rebind (single key or Ctrl/Shift/Alt combos),
	// middle-click / right-click a row to reset that key, or click Reset Defaults at the bottom.
	bool Photomode::HandleHelpMouse(const MouseEvent& e, float mx, float my)
	{
		if (!_helpOpen) return false;
		if (!In(_helpBox, mx, my)) return false;
		if (e.type == MouseEv::LeftDown) {
			if (In(_helpCloseBtn, mx, my)) {
				_helpOpen = false;
				_rebindAction.reset();
				_rebind.Cancel();
				UpdateInputBlock();
				return true;
			}
			if (In(_helpResetBtn, mx, my)) {
				_rebindAction.reset();
				_rebind.Cancel();
				_cfg.s.hotkeys.ResetToDefaults();
				MarkDirty();
				Notify("All hotkeys reset to defaults");
				return true;
			}
			for (const auto& h : _helpHits) {
				if (In(h.r, mx, my)) {
					if (_rebindAction == h.action) {
						_rebindAction.reset();
						_rebind.Cancel();
					} else {
						_rebindAction = h.action;
						_rebind.Begin();
					}
					return true;
				}
			}
			return true;
		}
		if (e.type == MouseEv::MiddleDown || e.type == MouseEv::RightDown) {
			for (const auto& h : _helpHits) {
				if (In(h.r, mx, my)) {
					if (_rebindAction == h.action) {
						_rebindAction.reset();
						_rebind.Cancel();
					}
					_cfg.s.hotkeys.Set(h.action, ParseCombo(GetActionInfo(h.action).defaultCombo).value_or(KeyCombo{}));
					MarkDirty();
					Notify(std::format("{} reset to {}", GetActionInfo(h.action).label, FormatCombo(_cfg.s.hotkeys.Get(h.action))));
					return true;
				}
			}
			return true;
		}
		return true;  // eat scroll/other events over the Keys window
	}

	void Photomode::DrawHelp(ImDrawList* dl, float w, float h) const
	{
		const float g = Gui();
		struct Group { const char* name; std::vector<Action> acts; };
		static const std::vector<Group> groups{
			{ "CAMERA", { Action::ToggleCamera, Action::TogglePanel, Action::CleanView, Action::TakePhoto, Action::FocusPick, Action::ZoomIn, Action::ZoomOut, Action::ToggleHud } },
			{ "TIME & TOOLS", { Action::ToggleFreeze, Action::ToggleFreeCamera, Action::AddLight, Action::SnapLight, Action::PreviewBlur, Action::RecordGameplay, Action::Help } },
		};
		static const std::vector<std::pair<const char*, const char*>> mouse{
			{ "Scroll", "Zoom / change hovered setting" },
			{ "Hold Right-Click", "Look around with menu open" },
			{ "Middle-Click", "Reset a setting or hotkey" },
			{ "Click Scene", "Focus there (menu open)" },
			{ "Click Light", "Lights tab: pick / drag a light" },
			{ "Alt + Scroll", "Camera flight speed" },
			{ "Ctrl + Scroll", "Camera look sensitivity" },
			{ "WASD", "Fly camera forward / strafe" },
			{ "E / Space", "Fly camera up" },
			{ "Q / Shift", "Fly camera down" },
			{ "Ctrl / Alt", "Fast fly / slow fly" },
			{ "Z / C / V", "Roll camera / level roll" },
			{ "Ctrl+Z / Ctrl+Y", "Undo / redo in Studio" },
		};

		float mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _mouseX;
			my = _mouseY;
		}

		std::size_t leftRows = 0;
		for (const auto& grp : groups) leftRows += grp.acts.size() + 1;
		const std::size_t rightRows = mouse.size() + 1;
		const std::size_t maxRows = std::max(leftRows, rightRows);

		constexpr float col1U = 225.0F, col2U = 285.0F, gapU = 22.0F, padU = 16.0F;
		constexpr float headU = 28.0F, rowU = 16.5F, footU = 24.0F;
		const float bwU = col1U + gapU + col2U + padU * 2.0F;
		const float bhU = headU + static_cast<float>(maxRows) * rowU + footU + padU * 2.0F;

		const float availW = std::max(100.0F, w - 20.0F * g);
		const float availH = std::max(100.0F, (_panelOpen ? h - PanelH() * g - 16.0F * g : h - 20.0F * g));
		const float sc = std::min({ 1.0F, availW / (bwU * g), availH / (bhU * g) });
		const float s = g * sc;

		ImFont* const font = ImGui::GetFont();
		const float   fs = FONT * s * 1.25F;
		const float   fsTitle = FONT * s * 1.45F;
		const float   fsSmall = FONT * s * 1.05F;
		auto textW = [&](const std::string& str, float sz) {
			return font ? font->CalcTextSizeA(sz, FLT_MAX, 0.0F, str.c_str()).x : ImGui::CalcTextSize(str.c_str()).x;
		};
		auto addTxt = [&](float x, float y, float sz, ImU32 col, const std::string& str) {
			dl->AddText(font, sz, { x, y }, col, str.c_str());
		};

		const float bw = bwU * s, bh = bhU * s, pad = padU * s, rowH = rowU * s;
		const float x0 = std::round((w - bw) * 0.5F);
		const float y0 = std::round(std::max(8.0F * s, (availH - bh) * 0.5F + 8.0F * s));
		SetRect(_helpBox, x0, y0, x0 + bw, y0 + bh);

		const ImU32 bgCol = IM_COL32(14, 14, 18, 242);
		const ImU32 borderCol = IM_COL32(255, 210, 77, 210);
		const ImU32 divCol = IM_COL32(255, 255, 255, 32);
		const ImU32 headCol = IM_COL32(255, 210, 77, 255);
		const ImU32 labelCol = IM_COL32(232, 232, 238, 255);
		const ImU32 keyCol = IM_COL32(130, 225, 255, 255);
		const ImU32 dimCol = IM_COL32(165, 165, 178, 255);
		const ImU32 errCol = IM_COL32(255, 100, 90, 255);

		dl->AddRectFilled({ x0, y0 }, { x0 + bw, y0 + bh }, bgCol, 8.0F * s);
		dl->AddRect({ x0, y0 }, { x0 + bw, y0 + bh }, borderCol, 8.0F * s, 0, 1.5F * s);

		// Header
		addTxt(x0 + pad, y0 + pad * 0.72F, fsTitle, headCol, "KEYS & HOTKEYS");
		const std::string sub = _rebindAction ? "Press any key or combo (Ctrl/Shift/Alt + key)  -  Esc to cancel"
		                                      : "Click a keybind to change (combos supported)  -  Middle-click resets";
		addTxt(x0 + pad + textW("KEYS & HOTKEYS", fsTitle) + 14.0F * s, y0 + pad * 0.72F + (fsTitle - fsSmall) * 0.65F, fsSmall,
			_rebindAction ? headCol : dimCol, sub);

		// Close button (top-right X)
		const float cbSz = 16.0F * s;
		SetRect(_helpCloseBtn, x0 + bw - pad - cbSz, y0 + pad * 0.65F, x0 + bw - pad, y0 + pad * 0.65F + cbSz);
		const bool closeHov = In(_helpCloseBtn, mx, my);
		dl->AddRectFilled({ _helpCloseBtn[0], _helpCloseBtn[1] }, { _helpCloseBtn[2], _helpCloseBtn[3] },
			closeHov ? IM_COL32(255, 210, 77, 60) : IM_COL32(255, 255, 255, 18), 4.0F * s);
		const float xw = textW("X", fs);
		addTxt((_helpCloseBtn[0] + _helpCloseBtn[2] - xw) * 0.5F, _helpCloseBtn[1] + (cbSz - fs) * 0.5F, fs, closeHov ? headCol : labelCol, "X");

		const float bodyY = y0 + pad + headU * s;
		dl->AddLine({ x0 + pad, bodyY - 5.0F * s }, { x0 + bw - pad, bodyY - 5.0F * s }, divCol, 1.0F * s);

		const auto conflicts = _cfg.s.hotkeys.Conflicts();
		_helpHits.clear();

		// Left column: interactive keybinds
		const float col1X = x0 + pad, col1W = col1U * s;
		float y = bodyY;
		for (const auto& grp : groups) {
			addTxt(col1X, y + (rowH - fsSmall) * 0.5F, fsSmall, headCol, grp.name);
			y += rowH;
			for (Action a : grp.acts) {
				const float ry0 = y, ry1 = y + rowH - 1.5F * s;
				HelpKeyHit hit{};
				SetRect(hit.r, col1X, ry0, col1X + col1W, ry1);
				hit.action = a;
				_helpHits.push_back(hit);

				const bool listening = _rebindAction == a;
				const bool hov = In(hit.r, mx, my);
				if (listening) dl->AddRectFilled({ hit.r[0], hit.r[1] }, { hit.r[2], hit.r[3] }, IM_COL32(255, 210, 77, 45), 3.0F * s);
				else if (hov)  dl->AddRectFilled({ hit.r[0], hit.r[1] }, { hit.r[2], hit.r[3] }, IM_COL32(255, 255, 255, 22), 3.0F * s);

				const float ty = ry0 + (ry1 - ry0 - fs) * 0.5F;
				addTxt(col1X + 4.0F * s, ty, fs, listening || hov ? IM_COL32(255, 255, 255, 255) : labelCol, std::string(GetActionInfo(a).label));

				bool clash = false;
				for (const auto& [ca, cb] : conflicts) clash |= ca == a || cb == a;
				const std::string k = listening ? "Press key(s)..." : (FormatCombo(_cfg.s.hotkeys.Get(a)) + (clash ? " !" : ""));
				const float pillW = std::max(72.0F * s, textW(k, fs) + 12.0F * s);
				const float px0 = col1X + col1W - pillW - 2.0F * s, px1 = col1X + col1W - 2.0F * s;
				dl->AddRectFilled({ px0, ry0 + 1.0F * s }, { px1, ry1 - 1.0F * s },
					listening ? IM_COL32(255, 210, 77, 70) : hov ? IM_COL32(255, 255, 255, 32) : IM_COL32(255, 255, 255, 16), 3.0F * s);
				if (listening) dl->AddRect({ px0, ry0 + 1.0F * s }, { px1, ry1 - 1.0F * s }, headCol, 3.0F * s, 0, 1.2F * s);
				const ImU32 kc = listening ? headCol : clash ? errCol : k.empty() || k == "None" ? dimCol : keyCol;
				const float kw = textW(k, fs);
				addTxt((px0 + px1 - kw) * 0.5F, ty, fs, kc, k.empty() ? "-" : k);
				y += rowH;
			}
		}

		// Vertical divider
		const float divX = col1X + col1W + gapU * 0.5F * s;
		dl->AddLine({ divX, bodyY }, { divX, y0 + bh - pad - footU * s }, divCol, 1.0F * s);

		// Right column: Mouse & Flying controls
		const float col2X = col1X + col1W + gapU * s, col2W = col2U * s;
		y = bodyY;
		addTxt(col2X, y + (rowH - fsSmall) * 0.5F, fsSmall, headCol, "MOUSE & FLYING");
		y += rowH;
		for (const auto& [k, d] : mouse) {
			const float ty = y + (rowH - fs) * 0.5F;
			addTxt(col2X + 4.0F * s, ty, fs, keyCol, k);
			addTxt(col2X + col2W * 0.42F, ty, fs, labelCol, d);
			y += rowH;
		}

		// Footer: Reset Defaults button + Close hint
		const float footY = y0 + bh - pad - footU * s + 4.0F * s;
		dl->AddLine({ x0 + pad, footY - 4.0F * s }, { x0 + bw - pad, footY - 4.0F * s }, divCol, 1.0F * s);
		const std::string rstLbl = "Reset All Keys";
		const float rbw = textW(rstLbl, fs) + 16.0F * s, rbh = 17.0F * s;
		SetRect(_helpResetBtn, x0 + pad, footY + 1.0F * s, x0 + pad + rbw, footY + 1.0F * s + rbh);
		const bool rstHov = In(_helpResetBtn, mx, my);
		dl->AddRectFilled({ _helpResetBtn[0], _helpResetBtn[1] }, { _helpResetBtn[2], _helpResetBtn[3] },
			rstHov ? IM_COL32(255, 210, 77, 55) : IM_COL32(255, 255, 255, 20), 4.0F * s);
		dl->AddRect({ _helpResetBtn[0], _helpResetBtn[1] }, { _helpResetBtn[2], _helpResetBtn[3] },
			rstHov ? headCol : IM_COL32(255, 255, 255, 50), 4.0F * s, 0, 1.0F * s);
		addTxt(_helpResetBtn[0] + 8.0F * s, _helpResetBtn[1] + (rbh - fs) * 0.5F, fs, rstHov ? headCol : labelCol, rstLbl);

		const std::string closeHint = std::format("{} / Esc: close", FormatCombo(_cfg.s.hotkeys.Get(Action::Help)));
		addTxt(x0 + bw - pad - textW(closeHint, fsSmall), footY + (rbh - fsSmall) * 0.5F + 1.0F * s, fsSmall, dimCol, closeHint);
	}

	bool Photomode::ViewProject(const PmCameraPose& cp, double x, double y, double z, float& sx, float& sy) const
	{
		const auto pose = cam::Pose{ { cp.position[0], cp.position[1], cp.position[2] }, cp.pitch, cp.yaw, cp.roll };
		const auto f = cam::Forward(pose);
		const double minDepth = cp.unitsPerMeter > 0 ? cp.unitsPerMeter * 0.01 : 1.0;
		if ((x - cp.position[0]) * f.x + (y - cp.position[1]) * f.y + (z - cp.position[2]) * f.z <= minDepth) return false;
		const double tx = std::tan(cp.hfovDeg * 3.14159265358979 / 360.0), ty = tx * _view.h / _view.w;
		const auto   s = cam::Project(pose, { x, y, z });
		sx = _view.x + static_cast<float>(_view.w * 0.5 * (1 + s[0] / tx));
		sy = _view.y + static_cast<float>(_view.h * 0.5 * (1 - s[1] / ty));
		return true;
	}

	bool Photomode::MouseRay(const PmCameraPose& cp, float mx, float my, double dir[3]) const
	{
		const auto   pose = cam::Pose{ { cp.position[0], cp.position[1], cp.position[2] }, cp.pitch, cp.yaw, cp.roll };
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double tx = std::tan(cp.hfovDeg * 3.14159265358979 / 360.0), ty = tx * _view.h / _view.w;
		const double nx = ((mx - _view.x) / _view.w * 2.0 - 1.0) * tx, ny = (1.0 - (my - _view.y) / _view.h * 2.0) * ty;
		dir[0] = f.x + r.x * nx + u.x * ny;
		dir[1] = f.y + r.y * nx + u.y * ny;
		dir[2] = f.z + r.z * nx + u.z * ny;
		const double len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
		if (len < 1e-9) return false;
		for (int i = 0; i < 3; ++i) dir[i] /= len;
		return true;
	}

	// A light's marker on screen: its ring (a backdrop's is a metre up its wall) and, for lights, the end of a 0.6 m beam.
	bool Photomode::StudioMarkerAt(const PmCameraPose& cp, std::size_t i, float& sx, float& sy, float& ex, float& ey, bool& beam) const
	{
		const auto&  l = _sLights[i].l;
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		const double z = l.type >= 5 ? l.position[2] + 1.0 * upm : l.position[2];
		if (!ViewProject(cp, l.position[0], l.position[1], z, sx, sy)) return false;
		const auto lf = cam::Forward(cam::Pose{ { l.position[0], l.position[1], z }, l.pitch, l.yaw, 0 });
		const double len = (l.type >= 5 ? 1.0 : 0.6) * upm;
		beam = ViewProject(cp, l.position[0] + lf.x * len, l.position[1] + lf.y * len, z + lf.z * len, ex, ey);
		return true;
	}

	// Hover and drag for the studio markers (panel open). Moves use the pointer's travel on a plane through the light, so
	// the light never jumps to the pointer: the floor-level plane at its height, or (Shift) the upright plane facing the
	// camera for height. Turning points the light at the pointer's spot on a plane facing the camera at its beam's end.
	void Photomode::UpdateStudioDrag(float mx, float my)
	{
		PmCameraPose cp{};
		const bool   on = _panelOpen && _sMarkers && !_sLights.empty() && !_seq.Active() && OnStudioPage() && !_bx.mode && GetViewCamera(cp);
		if (!on) {
			_sHover = -1;
			_sDrag = {};
			return;
		}
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		const float  g = Gui();
		if (_sDrag.mode == 0) {  // hover: the nearest ring or handle within reach
			_sHover = -1;
			_sHoverHandle = false;
			float best = 16 * g;
			for (std::size_t i = 0; i < _sLights.size(); ++i) {
				float sx, sy, ex, ey;
				bool  beam = false;
				if (!StudioMarkerAt(cp, i, sx, sy, ex, ey, beam)) continue;
				const float dr = std::hypot(sx - mx, sy - my);
				if (dr < best) best = dr, _sHover = static_cast<int>(i), _sHoverHandle = false;
				if (beam) {
					const float dh = std::hypot(ex - mx, ey - my);
					if (dh < best) best = dh, _sHover = static_cast<int>(i), _sHoverHandle = true;
				}
			}
			return;
		}
		if (_sDrag.light < 0 || _sDrag.light >= static_cast<int>(_sLights.size()) || !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
			if (_sDrag.mode && _sDrag.light >= 0 && _sDrag.light < static_cast<int>(_sLights.size())) {
				const auto& l = _sLights[static_cast<std::size_t>(_sDrag.light)].l;
				log::Info("studio: light {} now at ({:.0f}, {:.0f}, {:.0f}) pitch {:.1f} yaw {:.1f}", _sDrag.light + 1, l.position[0], l.position[1], l.position[2], l.pitch, l.yaw);
			}
			_sDrag = {};
			MarkDirty();
			return;
		}
		auto&  s = _sLights[static_cast<std::size_t>(_sDrag.light)];
		double d[3];
		if (!MouseRay(cp, mx, my, d)) return;
		const double o[3]{ cp.position[0], cp.position[1], cp.position[2] };
		// the pointer ray against the plane through p with normal n (false when it runs along the plane or behind)
		auto hit = [&](const double p[3], const double n[3], double out[3]) {
			const double dn = d[0] * n[0] + d[1] * n[1] + d[2] * n[2];
			if (std::abs(dn) < 1e-4) return false;
			const double t = ((p[0] - o[0]) * n[0] + (p[1] - o[1]) * n[1] + (p[2] - o[2]) * n[2]) / dn;
			if (t <= 0 || t > 200 * upm) return false;
			for (int i = 0; i < 3; ++i) out[i] = o[i] + d[i] * t;
			return true;
		};
		const auto   f = cam::Forward(cam::Pose{ { o[0], o[1], o[2] }, cp.pitch, cp.yaw, cp.roll });
		const double fl = std::max(1e-6, std::hypot(f.x, f.y));
		const double facing[3]{ f.x / fl, f.y / fl, 0 };  // upright, facing the camera
		if (_sDrag.mode == 1) {
			const bool vertical = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 && s.l.type < 5;
			// the floor-level plane only while the view looks down onto it steeply enough; nearly edge-on (a light at
			// the camera's height) the pointer would skate off it, so then drag on the plane facing the camera:
			// left / right moves sideways, up / down pushes the light away / pulls it closer
			const bool flat = !vertical && std::abs(d[2]) >= 0.25;
			const int  kind = vertical ? 1 : (flat ? 0 : 2);
			if (kind != (_sDrag.vertical ? 1 : _sDrag.depth < 0 ? 2 : 0)) _sDrag.havePrev = false;  // a new plane: start from here
			_sDrag.vertical = vertical;
			_sDrag.depth = kind == 2 ? -1.0 : 0.0;  // (move mode doesn't use depth otherwise: it marks the screen-style plane)
			if (!_sDrag.havePrev)
				for (int i = 0; i < 3; ++i) _sDrag.anchor[i] = s.l.position[i];  // the plane stays put for this stretch
			const double up[3]{ 0, 0, 1 };
			double       now[3];
			if (!hit(_sDrag.anchor, kind == 0 ? up : facing, now)) return;
			if (_sDrag.havePrev) {
				double dv[3]{ now[0] - _sDrag.prev[0], now[1] - _sDrag.prev[1], now[2] - _sDrag.prev[2] };
				if (vertical) dv[0] = dv[1] = 0;
				else if (kind == 2) {  // pointer up = away from the camera along the floor
					const double away = dv[2] * 3.0;
					dv[0] += facing[0] * away;
					dv[1] += facing[1] * away;
					dv[2] = 0;
				} else dv[2] = 0;
				const double step = std::sqrt(dv[0] * dv[0] + dv[1] * dv[1] + dv[2] * dv[2]);
				if (step > 3 * upm) for (auto& e : dv) e *= 3 * upm / step;  // a grazing ray: never fling it
				for (int i = 0; i < 3; ++i) s.l.position[i] += static_cast<float>(dv[i]);
				if (s.l.type >= 5) s.l.floorZ = s.l.position[2];
				else if (vertical) s.l.floorZ = std::min(s.l.floorZ, s.l.position[2]);
			}
			for (int i = 0; i < 3; ++i) _sDrag.prev[i] = now[i];
			_sDrag.havePrev = true;
			// (an attached light stays attached: StudioSync re-measures its orbit from where it is put)
			if (s.aim && s.l.type < 5) {    // still pointing at the subject
				double sub[3], floorZ = 0;
				PmCameraPose c2{};
				double front = 0, u2 = 100;
				if (s.attach.empty() ? StudioSubject(sub, floorZ, c2) : AnchorOf(s, sub, front, floorZ, u2)) {
					const double dx = sub[0] - s.l.position[0], dy = sub[1] - s.l.position[1], dz = sub[2] - s.l.position[2];
					s.l.yaw = static_cast<float>(std::atan2(dy, dx) * 57.29577951);
					s.l.pitch = static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) * 57.29577951);
				}
			}
		} else {  // turn: point at the pointer
			const double z = s.l.type >= 5 ? s.l.position[2] + 1.0 * upm : s.l.position[2];
			if (_sDrag.depth <= 0) {  // the plane through where the beam's handle was grabbed
				const auto   lf = cam::Forward(cam::Pose{ { s.l.position[0], s.l.position[1], z }, s.l.pitch, s.l.yaw, 0 });
				const double len = (s.l.type >= 5 ? 1.0 : 0.6) * upm;
				const double e[3]{ s.l.position[0] + lf.x * len - o[0], s.l.position[1] + lf.y * len - o[1], z + lf.z * len - o[2] };
				_sDrag.depth = std::max(0.3 * upm, e[0] * f.x + e[1] * f.y + e[2] * f.z);
			}
			const double p[3]{ o[0] + f.x * _sDrag.depth, o[1] + f.y * _sDrag.depth, o[2] + f.z * _sDrag.depth };
			const double n[3]{ f.x, f.y, f.z };
			double       tgt[3];
			if (!hit(p, n, tgt)) return;
			const double dx = tgt[0] - s.l.position[0], dy = tgt[1] - s.l.position[1], dz = tgt[2] - z;
			if (std::hypot(dx, dy) + std::abs(dz) < 1.0) return;
			s.l.yaw = static_cast<float>(std::atan2(dy, dx) * 57.29577951);
			s.l.pitch = s.l.type >= 5 ? 0.0F : static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) * 57.29577951);
			s.aim = false;  // turned by hand (an attached light keeps its turn relative to its person)
		}
	}

	// Pose page: the characters near the camera as clickable labels at their heads.
	void Photomode::UpdateCharacterHover(float mx, float my)
	{
		_charMarks.clear();
		_charHover = -1;
		PmCameraPose cp{};
		if (!_panelOpen || ActiveTabName() != "Pose" || !_adapter.HasCharacters() || !GetViewCamera(cp)) return;
		const float g = Gui();
		float       best = 28 * g;
		for (int i = 0, n = std::min(_adapter.CharacterCount(), 16); i < n; ++i) {
			float head[3], yaw = 0, sx, sy;
			if (!_adapter.CharacterPose(i, head, yaw) || !ViewProject(cp, head[0], head[1], head[2], sx, sy)) continue;
			_charMarks.push_back({ i, sx, sy, _adapter.CharacterName(i) });
			const float d = std::hypot(sx - mx, sy - my);
			if (d < best) best = d, _charHover = static_cast<int>(_charMarks.size()) - 1;
		}
	}

	// Pick the character at a point on screen: focus there (the engine trace finds who it is), then list their poses.
	void Photomode::PickCharacterAt(float x, float y)
	{
		if (!_adapter.CanPose()) {
			Notify("Posing needs an engine adapter (Unreal)", true);
			return;
		}
		SetFocusPoint((x - _view.x) / _view.w, (y - _view.y) / _view.h);
		TraceAtFocus();
		_poseTarget = 1;  // "the character under the focus point"
		_posePickAt = _now + 0.25;  // the trace answers a frame or two later
		Notify("Finding that character...");
	}

	// The Studio page's G / R state (axis line and help line) and the Pose page's character labels.
	void Photomode::DrawEditHints(ImDrawList* dl, float g) const
	{
		auto banner = [&](const std::string& s) {
			const auto ts = ImGui::CalcTextSize(s.c_str());
			const float x = _view.x + (_view.w - ts.x) * 0.5F, y = _view.y + 34 * g;
			dl->AddRectFilled({ x - 8 * g, y - 4 * g }, { x + ts.x + 8 * g, y + ts.y + 4 * g }, IM_COL32(0, 0, 0, 170), 4 * g);
			dl->AddText({ x, y }, IM_COL32(255, 255, 255, 255), s.c_str());
		};
		if (_panelOpen && OnStudioPage() && _adapter.CanStudio()) {
			if (_bx.mode && _bx.light >= 0 && _bx.light < static_cast<int>(_sLights.size())) {
				PmCameraPose cp{};
				if (_bx.axis >= 0 && GetViewCamera(cp)) {  // the locked axis through the light, Blender's colours
					static constexpr ImU32 kAxisCol[3] = { IM_COL32(240, 70, 70, 255), IM_COL32(110, 220, 80, 255), IM_COL32(70, 130, 255, 255) };
					const auto&  p = _sLights[static_cast<std::size_t>(_bx.light)].l.position;
					const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0, len = 50 * upm;
					const double a[3]{ _bx.axis == 0 ? len : 0, _bx.axis == 1 ? len : 0, _bx.axis == 2 ? len : 0 };
					float x0, y0, x1, y1;
					// clip to the near side: draw from the light out each way as far as it projects
					for (double sgn : { 1.0, -1.0 }) {
						double f = 1.0;
						while (f > 0.01 && !ViewProject(cp, p[0] + a[0] * f * sgn, p[1] + a[1] * f * sgn, p[2] + a[2] * f * sgn, x1, y1)) f *= 0.5;
						if (f > 0.01 && ViewProject(cp, p[0], p[1], p[2], x0, y0)) dl->AddLine({ x0, y0 }, { x1, y1 }, kAxisCol[_bx.axis], 1.5F * g);
					}
				}
				static constexpr const char* kAx[] = { "free", "X", "Y", "Z (height)" };
				banner(std::format("{} light {}  |  axis: {}  |  X / Y / Z lock an axis  ·  Shift fine  ·  click / Enter keep  ·  right-click / Esc cancel",
					_bx.mode == 1 ? "MOVE" : (_bx.axis == 0 || _bx.axis == 1 ? "TILT" : "TURN"), _bx.light + 1,
					_bx.mode == 2 ? (_bx.axis == 0 || _bx.axis == 1 ? "tilt" : "turn") : kAx[_bx.axis + 1]));
			} else if (!_sLights.empty()) {
				banner("Click a light to select  ·  drag to move (Shift: height)  ·  G move  ·  R turn  ·  wheel turn  ·  Del delete  ·  L add");
			} else {
				banner("+ Light (or L) adds a light at the subject  ·  + Backdrop adds a wall  ·  or pick a Setup");
			}
		}
		if (_panelOpen && ActiveTabName() == "Pose" && _adapter.CanPose()) {
			for (std::size_t i = 0; i < _charMarks.size(); ++i) {
				const auto& m = _charMarks[i];
				const bool  hot = static_cast<int>(i) == _charHover;
				const ImU32 c = hot ? IM_COL32(255, 220, 80, 255) : IM_COL32(255, 255, 255, 220);
				dl->AddCircle({ m.x, m.y }, (hot ? 9.0F : 6.0F) * g, c, 16, 1.5F * g);
				const std::string n = m.name.size() > 24 ? m.name.substr(0, 24) : m.name;
				dl->AddText({ m.x + 11 * g, m.y - 7 * g }, c, n.c_str());
			}
			banner(_poseTargetName.empty() ? std::string("Click a character to pose them (presets in Pose, or Pose Mode / P to move joints)")
			                               : std::format("Posing {}  ·  pick a Pose, or Pose Mode (P) to move joints  ·  click another character to switch", _poseTargetName));
		}
	}

	const std::string& Photomode::ActiveTabName() const
	{
		static const std::string none;
		return _activeTab >= 0 && _activeTab < static_cast<int>(_tabs.size()) ? _tabs[static_cast<std::size_t>(_activeTab)].name : none;
	}

	bool Photomode::HasSidePanel() const
	{
		const auto& n = ActiveTabName();
		return n == "Lights" || n == "Editor" || n == "Studio" || n == "Time / Weather";  // (Replay: everything is on its timeline strip, the user 2026-12-06)
	}

	// The Editor panel (2026-11-26, the user: "like Lightroom"): the full-frame edit, or with a mask layer picked (the chips / + under the
	// EDITOR title, DrawLightWindow) the SAME sections and sliders editing that mask's own Adjustments, with the mask's options on top.
	// Every section folds shut by its heading (_editorCollapsed, saved in the ini).
	// Section ids (bits of _editorCollapsed): 0 Basic, 1 Tone Curve, 2..4 Color Mixer H/S/L, 5 Color Grading, 6 Camera Calibration,
	// 7 Imported LUT, 9 Effects, 10 Lens Effects, 11 the mask's options.
	std::vector<Photomode::LightRow> Photomode::EditorRows()
	{
		std::vector<LightRow> rows;
		const auto tab = std::ranges::find(_tabs, "Editor", &Tab::name);
		if (tab == _tabs.end()) return rows;
		if (_editorMaskTab >= static_cast<int>(_editorMasks.size())) _editorMaskTab = static_cast<int>(_editorMasks.size()) - 1;
		const bool onMask = _editorMaskTab >= 0;
		const std::size_t idx = onMask ? static_cast<std::size_t>(_editorMaskTab) : 0;

		bool open = true;  // the current section is unfolded
		const auto heading = [&](int id, std::string label) {
			LightRow h;
			h.kind = 7;
			h.label = std::move(label);
			h.count = 1;  // (a heading that folds: DrawLightWindow draws its arrow, a click on it folds / unfolds)
			h.get = [this, id] { return (_editorCollapsed >> id) & 1U ? 0.0F : 1.0F; };
			h.set = [this, id](float) { _editorCollapsed ^= 1U << id; MarkDirty(); };
			rows.push_back(std::move(h));
			open = !((_editorCollapsed >> id) & 1U);
		};
		const auto push = [&](LightRow r) { if (open) rows.push_back(std::move(r)); };
		const auto addRows = [&](int section) {
			if (!open) return;
			for (const auto& cell : tab->cells) {
				if (cell.editorSection != section) continue;
				if (cell.hidden && cell.hidden()) continue;
				LightRow row;
				row.label = cell.label;
				if (!cell.editorSteps) {  // a list cell (full frame only: a mask has no such setting)
					if (onMask) continue;
					row.count = static_cast<int>(cell.options().size());
					row.get = [&cell] { return static_cast<float>(cell.index()); };
					row.set = [this, &cell](float value) { cell.select(static_cast<int>(value)); _lwClickRow = -1; };
					row.reset = cell.reset;
					row.text = [&cell] { return cell.Value(); };
					if (row.count >= 3 && cell.options) row.options = cell.options;
					row.enabled = section != 7 || _importedLut.has_value();
					rows.push_back(std::move(row));
					continue;
				}
				const int steps = cell.editorSteps;
				row.kind = cell.hueSlider ? 2 : 1;
				row.step = 1.0F / steps;
				if (onMask && cell.gradeOffset >= 0) {
					// the same slider on the mask's own Adjustments (same type as the full frame's: the cell's byte offset into it)
					const auto field = [this, idx, off = cell.gradeOffset]() -> int& {
						return *reinterpret_cast<int*>(reinterpret_cast<char*>(&_editorMasks[idx].adj) + off);
					};
					const int lo = cell.gradeMin;
					const int initial = cell.key == "editor_lut_amount" ? 0 : cell.gradeInitial;
					row.get = [field, lo, steps] { return (field() - lo) / static_cast<float>(steps); };
					row.set = [this, field, lo, steps](float value) {
						field() = lo + static_cast<int>(std::lround(std::clamp(value, 0.0F, 1.0F) * steps));
						MarkDirty();
					};
					row.reset = [this, field, initial] { field() = initial; MarkDirty(); };
					row.text = [field, fmt = cell.gradeText] { return fmt ? fmt(field()) : std::to_string(field()); };
				} else if (onMask) {
					continue;  // (a full-frame-only setting)
				} else {
					row.get = [&cell, steps] { return cell.index() / static_cast<float>(steps); };
					row.set = [&cell, steps](float value) { cell.select(static_cast<int>(std::lround(value * steps))); };
					row.reset = cell.reset;
					row.text = [&cell] { return cell.Value(); };
				}
				row.enabled = section != 7 || _importedLut.has_value();
				rows.push_back(std::move(row));
			}
		};
		auto slider = [&](std::string label, std::function<float()> get, std::function<void(float)> set, std::function<void()> reset,
			std::function<std::string()> text, bool enabled = true) {
			LightRow r;
			r.kind = 1;
			r.label = std::move(label);
			r.get = std::move(get);
			r.set = [this, set = std::move(set)](float v) { set(std::clamp(v, 0.0F, 1.0F)); MarkDirty(); };
			r.reset = [this, reset = std::move(reset)] { reset(); MarkDirty(); };
			r.text = std::move(text);
			r.enabled = enabled;
			push(std::move(r));
		};
		auto choice = [&](std::string label, int count, std::function<float()> get, std::function<void(float)> set, std::function<void()> reset,
			std::function<std::string()> text, bool enabled = true) {
			LightRow r;
			r.label = std::move(label);
			r.count = count;
			r.wrap = true;
			r.get = std::move(get);
			r.set = [this, set = std::move(set)](float v) { set(v); MarkDirty(); };
			r.reset = [this, reset = std::move(reset)] { reset(); MarkDirty(); };
			r.text = std::move(text);
			r.enabled = enabled;
			push(std::move(r));
		};
		auto button = [&](std::string label, std::string text, std::function<void()> click, bool enabled = true) {
			LightRow r;
			r.kind = 5;
			r.label = std::move(label);
			r.text = [text = std::move(text)] { return text; };
			r.set = [click = std::move(click)](float) { click(); };
			r.enabled = enabled;
			push(std::move(r));
		};

		// ---- the mask's own options, on top of a mask layer
		if (onMask) {
			const auto& mk0 = _editorMasks[idx];
			heading(11, std::format("Mask {}: {}{}", idx + 1, mk0.type == 0 ? "Radial" : mk0.type == 1 ? "Linear Gradient" : "Subject (Depth)",
				mk0.invert ? ", inverted" : ""));
			{
				LightRow typeRow;
				typeRow.label = "MASK TYPE";
				typeRow.count = 3;
				typeRow.wrap = true;
				typeRow.get = [this, idx] { return static_cast<float>(_editorMasks[idx].type); };
				typeRow.set = [this, idx](float v) {
					auto& mk = _editorMasks[idx];
					const int t = std::clamp(static_cast<int>(v + 0.5F), 0, 2);
					if (t == mk.type) return;
					if (mk.type == 2 && t != 2) {  // (a Subject mask has no shape on the photo: give the new one a visible default)
						mk.startX = 0.50F; mk.startY = t == 0 ? 0.50F : 0.25F;
						mk.endX = t == 0 ? 0.70F : 0.50F; mk.endY = t == 0 ? 0.70F : 0.75F;
					}
					mk.type = t;
					_maskDragMode = 0;
					MarkDirty();
				};
				typeRow.reset = [this, idx] { _editorMasks[idx].type = 0; MarkDirty(); };
				typeRow.text = [this, idx] {
					const int t = _editorMasks[idx].type;
					return std::string(t == 0 ? "Radial" : t == 1 ? "Linear Gradient" : "Subject (Depth)");
				};
				push(std::move(typeRow));
			}
			choice("MASK", 2, [this, idx] { return _editorMasks[idx].enabled ? 1.0F : 0.0F; },
				[this, idx](float v) { _editorMasks[idx].enabled = v > 0.5F; }, [this, idx] { _editorMasks[idx].enabled = true; },
				[this, idx] { return std::string(_editorMasks[idx].enabled ? "On" : "Off"); });
			choice("INVERT", 2, [this, idx] { return _editorMasks[idx].invert ? 1.0F : 0.0F; },
				[this, idx](float v) { _editorMasks[idx].invert = v > 0.5F; }, [this, idx] { _editorMasks[idx].invert = false; },
				[this, idx] { return std::string(_editorMasks[idx].invert ? "On" : "Off"); });
			slider("FEATHER", [this, idx] { return _editorMasks[idx].feather; }, [this, idx](float v) { _editorMasks[idx].feather = v; },
				[this, idx] { _editorMasks[idx].feather = 0.5F; }, [this, idx] { return std::format("{:.0f}%", _editorMasks[idx].feather * 100.0F); });
			if (mk0.type == 0) {
				// SIZE: the ellipse's width as a share of the photo's width (2..150 %); the height keeps its proportion
				slider("SIZE", [this, idx] { const auto& mk = _editorMasks[idx]; return (std::abs(mk.endX - mk.startX) - 0.02F) / 1.48F; },
					[this, idx](float t) {
						auto& mk = _editorMasks[idx];
						const float rx = std::max(std::abs(mk.endX - mk.startX), 0.001F);
						const float ry = std::max(std::abs(mk.endY - mk.startY), 0.001F);
						const float k = (0.02F + t * 1.48F) / rx;
						mk.endX = mk.startX + rx * k;
						mk.endY = mk.startY + ry * k;
					},
					[this, idx] { auto& mk = _editorMasks[idx]; mk.endX = mk.startX + 0.2F; mk.endY = mk.startY + 0.2F; },
					[this, idx] { const auto& mk = _editorMasks[idx]; return std::format("{:.0f}%", std::abs(mk.endX - mk.startX) * 100.0F); });
			} else if (mk0.type == 2) {
				slider("DEPTH RANGE", [this, idx] { return (_editorMasks[idx].depthRange - 0.05F) / 2.95F; },
					[this, idx](float t) { _editorMasks[idx].depthRange = 0.05F + t * 2.95F; }, [this, idx] { _editorMasks[idx].depthRange = 0.5F; },
					[this, idx] { return std::format("{:.2f} stops", _editorMasks[idx].depthRange); });
			}
			if (mk0.type != 2) {
				slider("POSITION X", [this, idx] { return std::clamp(_editorMasks[idx].startX, 0.0F, 1.0F); },
					[this, idx](float v) { auto& mk = _editorMasks[idx]; const float d = v - mk.startX; mk.startX += d; mk.endX += d; },
					[this, idx] { auto& mk = _editorMasks[idx]; const float d = 0.5F - mk.startX; mk.startX += d; mk.endX += d; },
					[this, idx] { return std::format("{:.0f}%", _editorMasks[idx].startX * 100.0F); });
				slider("POSITION Y", [this, idx] { return std::clamp(_editorMasks[idx].startY, 0.0F, 1.0F); },
					[this, idx](float v) { auto& mk = _editorMasks[idx]; const float d = v - mk.startY; mk.startY += d; mk.endY += d; },
					[this, idx] { auto& mk = _editorMasks[idx]; const float d = 0.5F - mk.startY; mk.startY += d; mk.endY += d; },
					[this, idx] { return std::format("{:.0f}%", _editorMasks[idx].startY * 100.0F); });
			}
			button("Mask Outline", _maskOutline ? "Hide" : "Show", [this] { _maskOutline = !_maskOutline; });
			button("Mask Edit", "Reset", [this, idx] {
				auto& mk = _editorMasks[idx];
				mk.adj = film::Adjustments{ .lutAmount = 0 };
				mk.grain = 0;
				mk.opacity = 1.0F;
				MarkDirty();
			});
			button("Delete Mask", "Delete", [this, idx] {
				_editorMasks.erase(_editorMasks.begin() + static_cast<std::ptrdiff_t>(idx));
				_editorMaskTab = std::min(_editorMaskTab, static_cast<int>(_editorMasks.size()) - 1);
				_maskDragMode = 0;
				_sideScroll = 0;
				MarkDirty();
			});
		}

		// ---- the edit: the same sections on the full frame and on a mask
		heading(0, "Basic");
		if (!onMask) {  // (the user 2026-11-28: "move SHOW EDIT and the EDIT OPACITY to the very top of the editor, in basic")
			choice("SHOW EDIT", 2, [this] { return _editorEnabled ? 1.0F : 0.0F; }, [this](float v) { _editorEnabled = v > 0.5F; },
				[this] { _editorEnabled = true; }, [this] { return std::string(_editorEnabled ? "On (After)" : "Off (Before)"); });
			slider("EDIT OPACITY", [this] { return _editorOpacity; }, [this](float v) { _editorOpacity = v; }, [this] { _editorOpacity = 1.0F; },
				[this] { return std::format("{:.0f}%", _editorOpacity * 100.0F); }, _editorEnabled);
		}
		addRows(0);
		heading(1, "Tone Curve");
		if (open) {
			LightRow curve;
			curve.kind = 8;
			rows.push_back(std::move(curve));
			button("Point Curve", "Reset Points", [this] {
				EditAdj().pointCurve.clear();
				_curvePoint = _curveClickPoint = -1;
				_lutKey = -1;
				MarkDirty();
			});
			LightRow parametric;
			parametric.kind = 7;
			parametric.enabled = false;
			parametric.label = "Parametric Curve";
			rows.push_back(std::move(parametric));
		}
		addRows(1);
		heading(2, "Color Mixer / Hue");
		addRows(2);
		heading(3, "Color Mixer / Saturation");
		addRows(3);
		heading(4, "Color Mixer / Luminance");
		addRows(4);
		heading(5, "Color Grading");
		addRows(5);
		heading(9, "Effects");
		if (onMask) {
			slider("MASK OPACITY", [this, idx] { return _editorMasks[idx].opacity; }, [this, idx](float v) { _editorMasks[idx].opacity = v; },
				[this, idx] { _editorMasks[idx].opacity = 1.0F; }, [this, idx] { return std::format("{:.0f}%", _editorMasks[idx].opacity * 100.0F); });
			slider("FILM GRAIN", [this, idx] { return _editorMasks[idx].grain / 100.0F; },
				[this, idx](float v) { _editorMasks[idx].grain = static_cast<int>(std::lround(v * 100.0F)); }, [this, idx] { _editorMasks[idx].grain = 0; },
				[this, idx] { return std::format("{}%", _editorMasks[idx].grain); });
		} else {
			slider("FILM GRAIN", [this] { return std::clamp(_grainAmount / 100.0F, 0.0F, 1.0F); },
				[this](float v) { _grainAmount = static_cast<int>(std::lround(v * 100.0F)); }, [this] { _grainAmount = 0; },
				[this] { return std::format("{}%", _grainAmount); }, _editorEnabled);
		}
		// (one grain pattern for the whole photo: its size is shared by the full frame and the masks)
		{  // (the user 2026-11-28: "make the grain size a slider as well ... i want even larger grain as an option as well")
			constexpr int kSizes = static_cast<int>(GrainSizes().size()) - 1;
			LightRow r;
			r.kind = 1;
			r.step = 1.0F / kSizes;
			r.label = "GRAIN SIZE";
			r.get = [this] { return std::clamp(_grainSize, 0, kSizes) / static_cast<float>(kSizes); };
			r.set = [this](float v) { _grainSize = static_cast<int>(std::lround(std::clamp(v, 0.0F, 1.0F) * kSizes)); MarkDirty(); };
			r.reset = [this] { _grainSize = 0; MarkDirty(); };
			r.text = [this] { return std::format("{:g}x", GrainSizes()[static_cast<std::size_t>(std::clamp(_grainSize, 0, kSizes))]); };
			r.enabled = _editorEnabled;
			push(std::move(r));
		}
		slider("GRAIN ROUGHNESS", [this] { return _grainRough / 100.0F; }, [this](float v) { _grainRough = static_cast<int>(std::lround(v * 20.0F)) * 5; },
			[this] { _grainRough = 50; }, [this] { return std::format("{}%", _grainRough); }, _editorEnabled);
		if (!onMask)  // (left lighter, right darker: the user 2026-11-28)
			slider("VIGNETTE", [this] { return (_vignette + 100) / 200.0F; }, [this](float v) { _vignette = static_cast<int>(std::lround(v * 40.0F)) * 5 - 100; },
				[this] { _vignette = 0; }, [this] { return _vignette == 0 ? std::string("0") : std::format("{:+}", _vignette); },  // (plain -100..+100: the user 2026-11-29)
				_editorEnabled);
		// ---- LENS EFFECTS rows (the same settings as the Recipes tab's cells; LensFx.cpp). Lens light on the whole picture (bloom,
		// colour fringes), not a grade: on the full frame only.
		if (!onMask) {
			// (in the Effects section: the user 2026-11-28 "combine LENS EFFECTS and EFFECTS pages in the editor")
			auto onOff = [&](const char* label, bool* field) {
				choice(label, 2, [field] { return *field ? 1.0F : 0.0F; }, [field](float v) { *field = v > 0.5F; }, [field] { *field = false; },
					[field] { return std::string(*field ? "On" : "Off"); });
			};
			auto percent = [&](const char* label, int* field, int def, bool on) {
				LightRow r;
				r.label = label;
				r.kind = 1;
				r.step = 0.05F;
				r.get = [field] { return std::clamp(*field / 100.0F, 0.0F, 1.0F); };
				r.set = [this, field](float v) { *field = static_cast<int>(std::lround(std::clamp(v, 0.0F, 1.0F) * 20.0F)) * 5; MarkDirty(); };
				r.reset = [this, field, def] { *field = def; MarkDirty(); };
				r.text = [field] { return std::format("{}%", *field); };
				r.enabled = on;
				push(std::move(r));
			};
			onOff("BLOOM", &_bloomOn);
			percent("BLOOM STRENGTH", &_bloomStrength, 30, _bloomOn);
			percent("BLOOM SIZE", &_bloomSize, 50, _bloomOn);
			percent("BLOOM THRESHOLD", &_bloomThreshold, 60, _bloomOn);
			onOff("CHROMATIC ABERRATION", &_caOn);
			percent("CA STRENGTH", &_caStrength, 30, _caOn);
		}
		heading(6, "Camera Calibration");
		addRows(6);
		heading(7, "Imported LUT");
		addRows(7);
		if (!onMask) {
			button("IMPORT .CUBE", "Open File", [this] { OpenRecipeDialog(false); });
			button("REMOVE LUT", "Remove", [this] { SetImportedLut({}); }, _importedLut.has_value());
		}
		return rows;
	}

	// Studio page keys (panel open): G / R start a move / turn of the light under the pointer (else the selected one),
	// X / Y / Z lock an axis (again: free), Enter keeps, Esc puts it back, Delete removes the selected light.
	// Like a console photo mode: Up / Down pick a row, Left / Right change it, Enter opens its list (or presses it),
	// Page Up / Page Down go to the page before / after. In an open list: Up / Down and Enter.
	void Photomode::MenuKeys()
	{
		static constexpr int kVk[7] = { VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_PRIOR, VK_NEXT };
		bool edge[7]{};
		for (int i = 0; i < 7; ++i) {
			const bool down = (GetAsyncKeyState(kVk[i]) & 0x8000) != 0;
			edge[i] = down && !_menuKeyWas[i];
			_menuKeyWas[i] = down;
		}
		if (HasSidePanel()) {
			LightWindowKeys();
			for (int i = 0; i < 5; ++i) edge[i] = false;
		}
		if (edge[4] && _now < _menuEnterUntil) edge[4] = false;  // (one press: a pick must not reopen the list)
		bool any = false;
		for (bool e : edge) any |= e;
		if (!any) return;
		{
			std::scoped_lock l(_mouseLock);
			_keyMouse[0] = _mouseX;
			_keyMouse[1] = _mouseY;
		}
		auto      cells = PageCells();
		const int n = static_cast<int>(cells.size());
		if (_openCell >= 0 && _openCell < n) {  // the open list
			const auto& c = *cells[static_cast<std::size_t>(_openCell)];
			const int   no = static_cast<int>(c.options().size());
			if (_keyRow < 0) _keyRow = _openCell;
			if (edge[0] || edge[1]) {
				_openHover = std::clamp(_openHover + (edge[1] ? 1 : -1), 0, std::max(0, no - 1));
				const int rows = std::min(no, POPUP_MAX_ROWS);
				if (_openHover < _openScroll) _openScroll = _openHover;
				if (_openHover >= _openScroll + rows) _openScroll = _openHover - rows + 1;
			}
			if (edge[4] && _openHover >= 0 && _openHover < no) {
				c.select(_openHover);
				_openCell = -1;
				_menuEnterUntil = _now + 0.35;
			}
			return;
		}
		if (edge[5] || edge[6]) {  // the page before / after in this group
			std::vector<int> v;
			for (std::size_t i = 0; i < _tabs.size(); ++i)
				if (_tabs[i].more == _tabs[static_cast<std::size_t>(_activeTab)].more) v.push_back(static_cast<int>(i));
			const auto it = std::find(v.begin(), v.end(), _activeTab);
			const int  k = it == v.end() ? 0 : static_cast<int>(it - v.begin());
			const int  m = static_cast<int>(v.size());
			if (m > 0) SetActiveTab(v[static_cast<std::size_t>((k + (edge[6] ? 1 : m - 1)) % m)]);
			_page = 0;
			_keyRow = 0;
			return;
		}
		if (n == 0) return;
		if (_keyRow < 0) _keyRow = std::max(0, _hovered);
		if (edge[2] || edge[3]) {  // Left / Right: the control beside this one (the row runs across the screen)
			_keyRow += edge[3] ? 1 : -1;
			if (_keyRow >= n && PageCount() > 1) _page = (_page + 1) % PageCount(), _keyRow = 0;
			else if (_keyRow < 0 && PageCount() > 1) _page = (_page + PageCount() - 1) % PageCount(), _keyRow = static_cast<int>(PageCells().size()) - 1;
			_keyRow = std::clamp(_keyRow, 0, std::max(0, static_cast<int>(PageCells().size()) - 1));
			return;
		}
		const auto& c = *cells[static_cast<std::size_t>(std::clamp(_keyRow, 0, n - 1))];
		const int   no = static_cast<int>(c.options().size());
		if ((edge[0] || edge[1]) && !c.click) {  // Up / Down: one step, like the scroll wheel
			c.Step(edge[0] ? 1 : -1);
		} else if (edge[4] && !c.Lock()) {
			if (c.click) c.click();
			else if (no == 2) c.select(1 - c.index());
			else if (no > 2) {
				_openCell = std::clamp(_keyRow, 0, n - 1);
				_openHover = std::clamp(c.index(), 0, no - 1);
				const int rows = std::min(no, POPUP_MAX_ROWS);
				_openScroll = std::clamp(_openHover - rows / 2, 0, std::max(0, no - rows));
				_menuEnterUntil = _now + 0.35;
			}
		}
	}

	void Photomode::StudioKeys()
	{
		static constexpr int kVk[9] = { 'G', 'R', 'X', 'Y', 'Z', VK_RETURN, VK_ESCAPE, VK_DELETE, VK_BACK };
		bool edge[9]{};
		// (G, R, X, Y, Z not with Ctrl: Ctrl+Z / Ctrl+Y are undo / redo, which also share keys with the Rotate tool and axes)
		const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
		for (int i = 0; i < 9; ++i) {
			const bool down = (GetAsyncKeyState(kVk[i]) & 0x8000) != 0 && !(ctrl && i < 5);
			edge[i] = down && !_bxKeyWas[static_cast<std::size_t>(i)];
			_bxKeyWas[static_cast<std::size_t>(i)] = down;
		}
		// Backspace deletes the selection as Delete does (the user 2026-11-29), not while a time is being typed in
		if (edge[8] && !_timeTyping.load(std::memory_order_relaxed)) edge[7] = true;
		if (edge[7] && LightsEditing() && _wlSel >= 0) {  // Delete: the selected world light
			DeleteWorldLight(_wlSel);
			return;
		}
		if (ActiveTabName() == "Studio") {
			if (SceneJointTarget() && !_sceneJointDrag && _lwDrag < 0) {
				if (edge[0]) _sceneJointTool = 0;
				if (edge[1]) _sceneJointTool = 1;
				if (edge[0] || edge[1]) _lwClickRow = -1;
			}
			{  // H: the handles on screen, away or back (not with Ctrl: Ctrl+H is the key list)
				static bool hWas = false;
				const bool h = (GetAsyncKeyState('H') & 0x8000) != 0 && (GetAsyncKeyState(VK_CONTROL) & 0x8000) == 0;
				if (h && !hWas && SceneJointTarget()) _sceneJointHandles = !_sceneJointHandles;
				hWas = h;
			}
			if (edge[7]) {
				if (_studioPick == 2 && _fxSel >= 0 && _fxSel < static_cast<int>(_sceneFx.size())) {  // the effect last clicked
					_sceneFx.erase(_sceneFx.begin() + _fxSel);
					_fxSel = std::min(_fxSel, static_cast<int>(_sceneFx.size()) - 1);
					if (_sceneFx.empty()) _fxPosInit = false;
					_fxEditing = false;
					_studioPick = 0;
					Notify("Effect removed");
				} else if (_studioPick == 1 && _backdrop > 0) {  // the backdrop last clicked
					for (auto& tab : _tabs)
						for (auto& cell : tab.cells)
							if (cell.label == "Backdrop") cell.select(0);
					_studioPick = 0;
					Notify("Backdrop removed");
				} else if (SceneJointTarget()) ResetSceneJoint();
				else DeleteSceneActor();
			}
			if (edge[6]) {
				_sceneDrag.reset();
				if (_sceneJointDrag && SceneJointTarget() == _sceneJointDrag->actor)
					_sceneActors[_sceneActorSel].joints[_sceneJointDrag->joint] = _sceneJointDrag->start;
				_sceneJointDrag.reset();
				_sceneJointEditing = false;
			}
			return;
		}
		if (!_adapter.CanStudio()) return;
		if (edge[0] || edge[1]) {
			const int li = _sHover >= 0 ? _sHover : _sSel;
			if (li < 0 || li >= static_cast<int>(_sLights.size())) {
				Notify("Point at a light (or add one with + Light), then G to move / R to turn", true);
				return;
			}
			if (_bx.mode) EndBlenderXform(true);
			_sSel = li;
			_sDrag = {};
			_bx = {};
			_bx.mode = edge[0] ? 1 : 2;
			_bx.light = li;
			_bx.orig = _sLights[static_cast<std::size_t>(li)];
			std::scoped_lock l(_mouseLock);
			_bx.mx0 = _mouseX;
			_bx.my0 = _mouseY;
			return;
		}
		if (!_bx.mode) {
			if (edge[7]) StudioDelete();
			return;
		}
		for (int a = 0; a < 3; ++a)
			if (edge[2 + a]) _bx.axis = _bx.axis == a ? -1 : a;
		if (edge[5]) EndBlenderXform(true);
		else if (edge[6]) EndBlenderXform(false);
	}

	void Photomode::EndBlenderXform(bool keep)
	{
		if (!_bx.mode) return;
		if (_bx.light >= 0 && _bx.light < static_cast<int>(_sLights.size())) {
			auto& s = _sLights[static_cast<std::size_t>(_bx.light)];
			if (!keep) s = _bx.orig;
			log::Info("studio: light {} {} at ({:.0f}, {:.0f}, {:.0f}) pitch {:.1f} yaw {:.1f}", _bx.light + 1, keep ? "placed" : "put back", s.l.position[0], s.l.position[1],
				s.l.position[2], s.l.pitch, s.l.yaw);
		}
		_bx = {};
		MarkDirty();
	}

	// Each frame while G / R is active: the light follows the pointer from where it started (always measured from the
	// original, so moving back undoes exactly).
	void Photomode::UpdateBlenderXform(float mx, float my)
	{
		if (!_bx.mode) return;
		if (_bx.light < 0 || _bx.light >= static_cast<int>(_sLights.size()) || !_panelOpen) {
			_bx = {};
			return;
		}
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) return;
		auto&        s = _sLights[static_cast<std::size_t>(_bx.light)];
		const auto&  o = _bx.orig;
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		const double k = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 0.1 : 1.0;  // Shift: fine
		const float  dx = static_cast<float>((mx - _bx.mx0) * k), dy = static_cast<float>((my - _bx.my0) * k);
		s = o;
		if (_bx.mode == 1) {
			double p[3]{ o.l.position[0], o.l.position[1], o.l.position[2] };
			if (_bx.axis < 0) {  // free: on the plane through the light that faces the camera
				const auto   f = cam::Forward(cam::Pose{ { cp.position[0], cp.position[1], cp.position[2] }, cp.pitch, cp.yaw, cp.roll });
				const double depth = (p[0] - cp.position[0]) * f.x + (p[1] - cp.position[1]) * f.y + (p[2] - cp.position[2]) * f.z;
				double       d0[3], d1[3];
				if (depth > 1 && MouseRay(cp, _bx.mx0, _bx.my0, d0) && MouseRay(cp, _bx.mx0 + dx, _bx.my0 + dy, d1)) {
					const double t0 = depth / std::max(1e-6, d0[0] * f.x + d0[1] * f.y + d0[2] * f.z);
					const double t1 = depth / std::max(1e-6, d1[0] * f.x + d1[1] * f.y + d1[2] * f.z);
					for (int i = 0; i < 3; ++i) p[i] += d1[i] * t1 - d0[i] * t0;
				}
			} else {  // along one world axis: the pointer's travel along that axis as it looks on screen
				const double a[3]{ _bx.axis == 0 ? 1.0 : 0.0, _bx.axis == 1 ? 1.0 : 0.0, _bx.axis == 2 ? 1.0 : 0.0 };
				float sx0, sy0, sx1, sy1;
				double t = -dy / 150.0;  // (an axis pointing at the camera: up / down moves it)
				if (ViewProject(cp, p[0], p[1], p[2], sx0, sy0) && ViewProject(cp, p[0] + a[0] * upm, p[1] + a[1] * upm, p[2] + a[2] * upm, sx1, sy1)) {
					const double vx = sx1 - sx0, vy = sy1 - sy0, len2 = vx * vx + vy * vy;
					if (len2 > 9) t = (dx * vx + dy * vy) / len2;
				}
				for (int i = 0; i < 3; ++i) p[i] += a[i] * t * upm;
			}
			for (int i = 0; i < 3; ++i) s.l.position[i] = static_cast<float>(p[i]);
			if (s.l.type >= 5) s.l.floorZ = s.l.position[2];
			else s.l.floorZ = std::min(o.l.floorZ, s.l.position[2]);
		} else {
			if (_bx.axis == 0 || _bx.axis == 1) {  // tilt
				if (s.l.type < 5) s.l.pitch = std::clamp(o.l.pitch - dy * 0.3F, -89.0F, 89.0F);
			} else {  // turn
				s.l.yaw = std::fmod(o.l.yaw + dx * 0.3F + 540.0F, 360.0F) - 180.0F;
			}
			s.aim = false;
		}
		StudioOrbitFromPosition(s);  // attached lights keep the new place / turn relative to their person
	}

	void Photomode::StudioWheel(int light, int dir, bool tilt)
	{
		if (light < 0 || light >= static_cast<int>(_sLights.size())) return;
		auto& s = _sLights[static_cast<std::size_t>(light)];
		if (tilt && s.l.type < 5) s.l.pitch = std::clamp(s.l.pitch + dir * 5.0F, -89.0F, 89.0F);
		else s.l.yaw = std::fmod(s.l.yaw + dir * 5.0F + 540.0F, 360.0F) - 180.0F;
		s.aim = false;
		StudioOrbitFromPosition(s);  // attached: the turn is kept relative to the person
		_sSel = light;
		MarkDirty();
	}

	void Photomode::DrawSkeleton(ImDrawList* dl, float g) const
	{
		constexpr std::uint32_t kBone = 0xB0FFFFFF, kJoint = 0xE0FFFFFF, kHover = 0xFF4DD2FF, kSel = 0xFFFFE24D, kShadow = 0x90000000;
		for (std::size_t k = 0; k < _jointScreen.size() && k < _jointParentKey.size(); ++k) {
			const int pk = _jointParentKey[k];
			if (pk < 0 || !_jointScreen[k][2] || !_jointScreen[static_cast<std::size_t>(pk)][2]) continue;
			if (!JointVisible(static_cast<int>(k)) || !JointVisible(pk)) continue;
			const ImVec2 a{ _jointScreen[k][0], _jointScreen[k][1] }, b{ _jointScreen[static_cast<std::size_t>(pk)][0], _jointScreen[static_cast<std::size_t>(pk)][1] };
			dl->AddLine(a, b, Col(kShadow), 3 * g);
			dl->AddLine(a, b, Col(kBone), 1.5F * g);
		}
		for (std::size_t k = 0; k < _jointScreen.size(); ++k) {
			if (!_jointScreen[k][2] || !JointVisible(static_cast<int>(k))) continue;
			const ImVec2 c{ _jointScreen[k][0], _jointScreen[k][1] };
			const bool   sel = static_cast<int>(k) == _boneSel, hov = static_cast<int>(k) == _hoverJoint;
			const bool   detail = k < _jointDetailOf.size() && _jointDetailOf[k] >= 0;
			const float  r = (sel || hov ? (detail ? 4.0F : 6.0F) : (detail ? 2.5F : 4.0F)) * g;
			dl->AddCircleFilled(c, r + g, Col(kShadow));
			dl->AddCircleFilled(c, r, Col(sel ? kSel : hov ? kHover : kJoint));
		}
		// rotation gizmo on the selected joint: grab a ring to turn about that axis (white = about the view)
		static constexpr std::uint32_t kRing[4] = { 0xFFFF4040, 0xFF50E050, 0xFF4D7DFF, 0xC0FFFFFF };  // X red, Y green, Z blue, view
		for (int i = 0; i < 4; ++i) {
			const auto& ring = _gizmoRings[static_cast<std::size_t>(i)];
			if (ring.size() < 2) continue;
			const bool  active = _dragging && _gizmoAxis == i;
			const float thick = (active ? 3.0F : 1.6F) * g;
			for (std::size_t s = 0; s + 1 < ring.size(); ++s) {
				const ImVec2 a{ ring[s][0], ring[s][1] }, b{ ring[s + 1][0], ring[s + 1][1] };
				dl->AddLine(a, b, Col(kShadow), thick + 1.5F * g);
				dl->AddLine(a, b, Col(kRing[i]), thick);
			}
		}
		// grab handles: a solid knob on each ring (bigger while it is being dragged)
		for (int i = 0; i < 4; ++i) {
			const auto& ring = _gizmoRings[static_cast<std::size_t>(i)];
			const int   hs = _gizmoHandle[static_cast<std::size_t>(i)];
			if (hs < 0 || hs >= static_cast<int>(ring.size())) continue;
			const ImVec2 c{ ring[static_cast<std::size_t>(hs)][0], ring[static_cast<std::size_t>(hs)][1] };
			const float  r = (_dragging && _gizmoAxis == i ? 10.0F : 8.0F) * g;
			dl->AddCircleFilled(c, r + 1.5F * g, Col(kShadow));
			dl->AddCircleFilled(c, r, Col(kRing[i] | 0xFF000000));
			dl->AddCircle(c, r, Col(0xFFFFFFFF), 24, 1.2F * g);
		}
		if (const auto* b = SelectedBone(); b && _boneSel >= 0 && _boneSel < static_cast<int>(_jointScreen.size()) && _jointScreen[static_cast<std::size_t>(_boneSel)][2]) {
			const auto& j = _jointScreen[static_cast<std::size_t>(_boneSel)];
			const auto  it = _boneOffsets.find(*b);
			const auto  o = it != _boneOffsets.end() ? it->second : std::array<float, 3>{};
			const std::string label = std::format("{}  {:+.0f} {:+.0f} {:+.0f}", *b, o[0], o[1], o[2]);
			dl->AddText({ j[0] + 10 * g + 1, j[1] - 8 * g + 1 }, Col(kShadow), label.c_str());
			dl->AddText({ j[0] + 10 * g, j[1] - 8 * g }, Col(kSel), label.c_str());
		}
	}

	std::string Photomode::HintLine() const
	{
		const auto& hk = _cfg.s.hotkeys;
		if (_focusPicking) return std::format("move mouse to aim  \xC2\xB7  L-click: set focus  \xC2\xB7  {}: cancel", Keyname(hk, Action::FocusPick));
		if (_poseMode)
			return std::format("POSE  \xC2\xB7  click a joint  \xC2\xB7  drag: rotate  \xC2\xB7  Ctrl+drag: tumble  \xC2\xB7  wheel: twist  \xC2\xB7  R-click: reset joint  \xC2\xB7  {}/Esc: done",
				Keyname(hk, Action::PoseMode));
		return std::format("{} settings  \xC2\xB7  scroll zoom  \xC2\xB7  {} focus  \xC2\xB7  {} photo  \xC2\xB7  {} exit", Keyname(hk, Action::TogglePanel),
			Keyname(hk, Action::FocusPick), Keyname(hk, Action::TakePhoto), Keyname(hk, Action::ToggleCamera));
	}

	std::string Photomode::SummaryLine() const
	{
		using namespace cam;
		const auto& s = _cs;
		const auto  crop = _view.rot ? CropRect(static_cast<int>(_bbHeight), static_cast<int>(_bbWidth), s.aspect)  // rendered sideways: the full long side
		                             : CropRect(static_cast<int>(_bbWidth), static_cast<int>(_bbHeight), s.aspect);
		std::string out = s.mode != 3 ? std::string(kModes[static_cast<std::size_t>(s.mode)]) + "  \xC2\xB7  " : "";
		out += std::format("f/{} \xC2\xB7 {} \xC2\xB7 ISO {}", FLabel(FNumber(s)), ShutterLabel(ShutterSeconds(s)), Iso(s));
		if (WbKelvin(s) != 5500) out += std::format(" \xC2\xB7 {}K", WbKelvin(s));
		out += std::format("  \xC2\xB7  {} \xC2\xB7 {}x{}", kAspects[static_cast<std::size_t>(s.aspect)].label, crop.w * PhotoScale(), crop.h * PhotoScale());
		if (_lastZoom > 1.01F)  // universal lens zoom: how much real detail the crop has (hotsampling multiplies it)
			out += std::format("  ·  crop x{:.1f} ({}x{} of detail{})", _lastZoom, static_cast<int>(crop.w / _lastZoom), static_cast<int>(crop.h / _lastZoom), _hotsampleIndex ? "" : ", hotsample for more");
		return out;
	}

	// ---- input -----------------------------------------------------------------------------------------

	void Photomode::ProcessMouse(const std::vector<MouseEvent>& events, float w, float h)
	{
		float mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _mouseX;
			my = _mouseY;
		}
		const float g = Gui();

		for (const auto& e : events) {
			if (_helpOpen) {
				if (HandleHelpMouse(e, mx, my)) continue;
				if (_panelOpen && e.type == MouseEv::LeftDown && mx >= _keysBtn[0] && mx < _keysBtn[2] && my >= _keysBtn[1] && my < _keysBtn[3]) {
					_helpOpen = false;
					_rebindAction.reset();
					_rebind.Cancel();
					UpdateInputBlock();
				}
				continue;  // Keys window is modal: don't click or scroll controls behind it
			}
			if (_panelOpen && e.type == MouseEv::LeftDown && mx >= _hideBtn[0] && mx < _hideBtn[2] && my >= _hideBtn[1] && my < _hideBtn[3]) {
				RunAction(Action::CleanView);  // (everything keeps running; only photomode's drawing goes, the framing bars stay)
				continue;
			}
			if (_panelOpen && e.type == MouseEv::LeftDown && mx >= _keysBtn[0] && mx < _keysBtn[2] && my >= _keysBtn[1] && my < _keysBtn[3]) {
				_helpOpen = !_helpOpen;
				if (!_helpOpen) { _rebindAction.reset(); _rebind.Cancel(); }
				UpdateInputBlock();
				continue;
			}
			if (_panelOpen && e.type == MouseEv::LeftDown && _shootBtn[2] > 0 &&
				(mx - _shootBtn[0]) * (mx - _shootBtn[0]) + (my - _shootBtn[1]) * (my - _shootBtn[1]) <= _shootBtn[2] * _shootBtn[2]) {
				_openCell = -1;
				Shoot();
				continue;
			}
			if (_panelOpen) {
				const int  hit = CellAt(mx, my, w, h);
				auto       cells = PageCells();
				const bool inPopup = _openCell >= 0 && mx >= _popup[0] && mx < _popup[2] && my >= _popup[1] && my < _popup[3];
				const bool scene = !inPopup && !InPanel(mx, my, w, h);  // the picture, not the menu
				if (_bx.mode && scene) {  // a G / R move: click keeps it, right-click puts it back
					if (e.type == MouseEv::LeftDown) EndBlenderXform(true);
					else if (e.type == MouseEv::RightDown) EndBlenderXform(false);
					continue;
				}
				if (TimelineShown() && TimelineMouse(e, mx, my)) continue;
				if (HasSidePanel() && LightWindowMouse(e, mx, my)) continue;
				if (scene && ActiveTabName() == "Editor" && MaskMouse(e, mx, my)) continue;
				if (e.type == MouseEv::Wheel) {
					const int dir = e.wheel > 0 ? 1 : -1;
					if (inPopup) _openScroll -= dir;
					else if (WorldLightWheel(dir)) {}  // LMB-held on a light: wheel pulls toward/away; Shift+wheel moves up/down
					else if (scene && ModifierWheel(dir)) {}  // Alt: flight speed, Ctrl: look sensitivity
					else if (hit >= 0) {
						auto* cell = cells[static_cast<std::size_t>(hit)];
						cell->Step(cell->key == "recipe" ? -dir : dir);
					}
					else if (_sHover >= 0 && scene) StudioWheel(_sHover, dir, (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);  // turn / tilt a light
					else if (scene) Zoom(dir);  // the scene: zoom, as in the viewfinder
					continue;
				}
				if (e.type == MouseEv::MiddleDown) {
					if (hit >= 0) cells[static_cast<std::size_t>(hit)]->reset();
					continue;
				}
				if (e.type == MouseEv::RightDown) {
					_openCell = -1;
					continue;
				}
				// left click
				const int wasOpen = _openCell;
				if (_openCell >= 0) {
					if (inPopup) {
						const int row = static_cast<int>((my - _popup[1] - g) / (POPUP_ITEM_H * g));
						const int oi = _openScroll + row;
						const auto& c = *cells[static_cast<std::size_t>(_openCell)];
						if (oi >= 0 && oi < static_cast<int>(c.options().size())) c.select(oi);
						_openCell = -1;
						continue;
					}
					_openCell = -1;
				}
				// the menu's head and foot: page name arrows, tabs, MORE, pages, resets
				{
					auto goTab = [this](int t) {
						if (t == _activeTab) return;
						SetActiveTab(t);
						_page = 0;
					};
					auto group = [this](bool more) {
						std::vector<int> v;
						for (std::size_t i = 0; i < _tabs.size(); ++i)
							if (_tabs[i].more == more) v.push_back(static_cast<int>(i));
						return v;
					};
					bool used = true;
					if (In(_prevTab, mx, my) || In(_nextTab, mx, my)) {
						const auto v  = group(_tabs[static_cast<std::size_t>(_activeTab)].more);
						const auto it = std::find(v.begin(), v.end(), _activeTab);
						const int  k  = it == v.end() ? 0 : static_cast<int>(it - v.begin());
						const int  n  = static_cast<int>(v.size());
						if (n > 0) goTab(v[static_cast<std::size_t>((k + (In(_nextTab, mx, my) ? 1 : n - 1)) % n)]);
					} else if (In(_moreX, mx, my)) {
						const auto v = group(!_tabs[static_cast<std::size_t>(_activeTab)].more);
						if (!v.empty()) goTab(v.front());
					} else if (In(_pagePrevBtn, mx, my) && PageCount() > 1) {
						_page = (_page + PageCount() - 1) % PageCount();
					} else if (In(_pageBtn, mx, my) && PageCount() > 1) {
						_page = (_page + 1) % PageCount();
					} else if (In(_resetAll, mx, my)) {
						SetImportedLut({});
						SetPointCurve({});
						for (auto& t : _tabs) {
							if (t.name == "Advanced Settings" || t.name == "Hotkeys" || t.name == "Save State") continue;  // (per-game calibration: resetting the depth direction broke focus)
							for (auto& c : t.cells)
								if (!c.key.empty()) c.reset();
						}
						ResetTimeAndWeather();
						_flySpeed = 1.0;
						_lookSpeed = 1.0;
						hookshot::SetFlyScale(_flySpeed, _lookSpeed);
						Notify("All settings reset");
					} else if (In(_resetPage, mx, my)) {
						if (ActiveTabName() == "Editor") {
							for (const auto& cell : _tabs[_activeTab].cells) cell.reset();
							SetImportedLut({});
							SetPointCurve({});
							_editorMasks.clear();
							_editorMaskTab = -1;
						} else if (ActiveTabName() == "Time / Weather") {
							ResetTimeAndWeather();
						} else {
							for (auto* c : cells)
								if (!c->key.empty() || ActiveTabName() == "Hotkeys") c->reset();
						}
						Notify(_tabs[static_cast<std::size_t>(_activeTab)].name + " reset");
					} else {
						used = false;
						for (std::size_t i = 0; i < _tabs.size() && i * 4 + 3 < _tabX.size(); ++i)
							if (In(&_tabX[i * 4], mx, my)) {
								goTab(static_cast<int>(i));
								used = true;
							}
					}
					if (used) continue;
				}
				if (hit >= 0) {
					const auto& c = *cells[static_cast<std::size_t>(hit)];
					// as in the mod: scroll changes a value; a click opens the full list of a long option set, flips a two-way switch
					if (c.click) c.click();
					else if (c.Lock()) {
					} else if (c.options().size() > 2 && hit != wasOpen) {
						_openCell = hit;
						const int n = static_cast<int>(c.options().size());
						_openHover = std::clamp(c.index(), 0, n - 1);
						const int rows = std::min(n, POPUP_MAX_ROWS);
						_openScroll = std::clamp(_openHover - rows / 2, 0, std::max(0, n - rows));
					} else if (c.options().size() == 2) {
						c.select(1 - c.index());  // a two-way switch just flips
					}
					continue;
				}
				// a joint handle under the bottom strip (a character's feet in a full-body shot): the strip's empty part passes the click on
				if (!scene && !inPopup && e.type == MouseEv::LeftDown && ActiveTabName() == "Studio" && my >= Panel(w, h).titleY1 &&
					!(HasSidePanel() && In(_lwRect, mx, my)) && SceneJointHandleAt(mx, my)) {
					BeginSceneDrag(mx, my);
					continue;
				}
				if (scene && LightsEditing()) {  // the Lights tab: a click picks or drags a light (never sets the focus)
					if (e.type == MouseEv::LeftDown && _wlHover >= 0) {
						_wlSel = _wlHover;
						_wlDrag = {};
						_wlDrag.mode = _wlHoverPart == 4 ? 2 : 1;
						_wlDrag.axis = _wlHoverPart >= 1 && _wlHoverPart <= 3 ? _wlHoverPart - 1 : -1;
						_wlDrag.light = _wlHover;
						_wlDrag.mx0 = mx;
						_wlDrag.my0 = my;
						_wlDrag.orig = _wl[static_cast<std::size_t>(_wlHover)];
					} else if (e.type == MouseEv::LeftDown) _wlSel = -1;  // empty space deselects
					continue;
				}
				if (scene && _sHover >= 0) {  // a studio light: select it and drag (ring: move, beam handle: turn)
					_sSel = _sHover;
					_sDrag = {};
					_sDrag.mode = _sHoverHandle ? 2 : 1;
					_sDrag.light = _sHover;
					continue;
				}
				if (scene) {
					const auto& tab = ActiveTabName();
					if (tab == "Studio") {
						if (e.type == MouseEv::LeftDown) BeginSceneDrag(mx, my);
						continue;
					}
					if (tab == "Editor") continue;  // Editor clicks move/resize masks, never change focus
					if (OnStudioPage() && _adapter.CanStudio()) _sSel = -1;  // the Lights / Props pages: empty space deselects
					else if (tab == "Pose" && _adapter.CanPose()) {          // the Pose page: pick a character
						if (_charHover >= 0) PickCharacterAt(_charMarks[static_cast<std::size_t>(_charHover)].x, _charMarks[static_cast<std::size_t>(_charHover)].y);
						else PickCharacterAt(mx, my);
					} else SetFocusPoint((mx - _view.x) / _view.w, (my - _view.y) / _view.h);  // elsewhere: focus there
				}
				continue;
			}

			if (_poseMode) {
				if (e.type == MouseEv::LeftDown) {  // grab a ring of the selected joint, else select the joint under the pointer
					if (GizmoHit(mx, my)) {
						_dragging = true;
						_dragX = mx;
						_dragY = my;
					} else if (_hoverJoint >= 0) {
						_boneSel = _hoverJoint;
						_gizmoAxis = -1;
						_dragging = true;
						_dragX = mx;
						_dragY = my;
					}
				} else if (e.type == MouseEv::RightDown) {  // reset the selected joint
					if (const auto* b = SelectedBone()) {
						_boneOffsets[*b] = { 0, 0, 0 };
						SetBoneOffset(*b, -1, 0);
					}
				} else if (e.type == MouseEv::Wheel) {  // twist about the view axis
					TurnJoint(_boneSel, 0, (e.wheel > 0 ? 5.0F : -5.0F));
				}
				continue;
			}

			if (_focusPicking) {
				if (e.type == MouseEv::LeftDown) {
					SetFocusPoint((mx - _view.x) / _view.w, (my - _view.y) / _view.h);
					SetFocusPicking(false);
				} else if (e.type == MouseEv::RightDown) {
					SetFocusPicking(false);
				}
				continue;
			}

			// viewfinder: R-click put the camera down, scroll zoom. A photo is taken with its hotkey only (a click
			// took photos by accident).
			if (e.type == MouseEv::Wheel && !ModifierWheel(e.wheel > 0 ? 1 : -1)) Zoom(e.wheel > 0 ? 1 : -1);  // (the right button is "hold to look" with the menu open; it no longer exits)
		}
	}

	// ---- drawing ---------------------------------------------------------------------------------------

	namespace
	{
		struct Painter
		{
			ImDrawList* dl;
			float       g;
			float       size;
			ImFont*     font;

			float Width(const std::string& s) const { return font->CalcTextSizeA(size, FLT_MAX, 0, s.c_str()).x; }
			void  Fill(float x0, float y0, float x1, float y1, std::uint32_t c, float a = 1) const { dl->AddRectFilled({ x0, y0 }, { x1, y1 }, Col(c, a)); }
			void  Text(const std::string& s, float x, float y, std::uint32_t c, bool shadow = false, float a = 1) const
			{
				if (shadow) {
					// Minecraft-style drop shadow: the colour at a quarter brightness, one GUI pixel down-right
					const std::uint32_t sc = (c & 0xFF000000) | (((c >> 16 & 0xFF) / 4) << 16) | (((c >> 8 & 0xFF) / 4) << 8) | ((c & 0xFF) / 4);
					dl->AddText(font, size, { x + g, y + g }, Col(sc, a), s.c_str());
				}
				dl->AddText(font, size, { x, y }, Col(c, a), s.c_str());
			}
			void Centered(const std::string& s, float cx, float y, std::uint32_t c, bool shadow = false, float a = 1) const
			{
				Text(s, cx - Width(s) / 2, y, c, shadow, a);
			}
			void HLine(float x0, float x1, float y, std::uint32_t c) const { Fill(x0, y, x1 + g, y + g, c); }
			void VLine(float x, float y0, float y1, std::uint32_t c) const { Fill(x, y0, x + g, y1 + g, c); }
		};
	}

	void Photomode::DrawUi(double now)
	{
		auto*       dl = ImGui::GetForegroundDrawList();
		const auto& io = ImGui::GetIO();
		const float w = io.DisplaySize.x, h = io.DisplaySize.y;

		std::vector<MouseEvent> events;
		{
			std::scoped_lock l(_mouseLock);
			events.swap(_mouseEvents);
		}
		if (const bool dialog = FileDialogOpen(); dialog || _dialogWas) {  // a file picker is up: its clicks are not ours (or the game's)
			if (dialog) events.clear();
			if (dialog != _dialogWas) _dialogWas = dialog, UpdateInputBlock();
		}
		if (_cameraOn && !_seq.Active() && !TiledActive() && !(_camPathPlaying && _clean) && !FileDialogOpen()) {
			UpdatePoseMode(_view.w, _view.h);  // the frame as shown (vertical frames: upright, centred)
			{
				float mx, my;
				{
					std::scoped_lock l(_mouseLock);
					mx = _mouseX;
					my = _mouseY;
				}
				if (!_helpOpen) {
					UpdateStudioDrag(mx, my);  // studio lights: hover, move, turn
					UpdateBlenderXform(mx, my);
					UpdateLightGizmo(mx, my);  // world lights (Lights tab)
					UpdateSceneDrag(mx, my);
					UpdateSceneJointDrag(mx, my);
					UpdateLightWindow(mx, my);  // a slider dragged in the LIGHTING window
					UpdateMaskDrag(mx, my);
					UpdateCharacterHover(mx, my);
				}
				UpdateSceneGround();
			}
			ProcessMouse(events, w, h);
		}

		if (_cameraOn && !_clean) {
			DrawViewfinder(dl, w, h);
			if (_panelOpen) DrawPanel(dl, w, h);  // (it also draws KEYS, the button for the list of every key, in its tab bar)
			// joint handles that fall under the strip's control row are drawn again on top of it (they can be clicked there too)
			if (PmCameraPose jcam{}; _panelOpen && SceneJointTarget() && GetViewCamera(jcam)) {
				const auto p = Panel(w, h);
				dl->PushClipRect({ p.x0, p.titleY1 }, { p.x1, p.y1 }, true);
				DrawSceneJoints(dl, Gui(), jcam);
				dl->PopClipRect();
			}
		} else if (_cameraOn) {
			// Keep the chosen framing aspect ratio (letterbox / pillarbox black bars) while photomode is hidden or a move plays
			const float   g = Gui();
			const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };
			const auto    r = cam::CropRect(static_cast<int>(std::lround(_view.w)), static_cast<int>(std::lround(_view.h)), _cs.aspect);
			const float   fx0 = _view.x + static_cast<float>(r.x), fy0 = _view.y + static_cast<float>(r.y);
			const float   fx1 = fx0 + static_cast<float>(r.w), fy1 = fy0 + static_cast<float>(r.h);
			if (fx0 > 0) p.Fill(0, 0, fx0, h, BAR_COLOR);
			if (fx1 < w) p.Fill(fx1, 0, w, h, BAR_COLOR);
			if (fy0 > 0) p.Fill(0, 0, w, fy0, BAR_COLOR);
			if (fy1 < h) p.Fill(0, fy1, w, h, BAR_COLOR);
		}
		if (!_cameraOn || !_clean) {
			DrawToasts(dl, w, h, now);
			DrawBlurLoading(dl, w, h, now);
			if (_cameraOn && _helpOpen) DrawHelp(dl, w, h);
		}
		if (_cameraOn && _takeNaming.load(std::memory_order_relaxed)) DrawTakeName(dl, w, h, now);

		// pointer while the panel / focus picker owns the mouse. Where Windows' own cursor is showing over the game (windowed
		// games, emulators), the menu follows THAT cursor and draws none of its own: one pointer, never two in different places.
		{
			CURSORINFO ci{ sizeof(ci) };
			POINT      pt{};
			RECT       rc{};
			bool       os = false;
			if (_cameraOn && (_panelOpen || _helpOpen || _focusPicking) && _hwnd && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && GetCursorPos(&pt) &&
				ScreenToClient(_hwnd, &pt) && GetClientRect(_hwnd, &rc) && pt.x >= 0 && pt.y >= 0 && pt.x < rc.right && pt.y < rc.bottom) {
				os = true;
				std::scoped_lock l(_mouseLock);
				_mouseX = static_cast<float>(pt.x) * _mouseScaleX;
				_mouseY = static_cast<float>(pt.y) * _mouseScaleY;
			}
			_osCursor = os;
		}
		// Flying (menu closed, or the right button held with it open): Windows' cursor is held at the middle of the game's
		// window. It wandered onto a second monitor, where the next click took the focus away from the game.
		{
			static bool held = false;
			// The game holds the mouse inside its window itself while playing (SDL), and it only sets that hold again when it
			// thinks it changed. So the hold found when ours begins is kept and put back when ours ends: letting go completely
			// left the mouse free to leave the game after photomode, and a click on the other screen still fired in the game.
			static RECT gameClip{};
			static bool gameHeld = false;
			const bool  pointer = _panelOpen || _helpOpen || _focusPicking || _poseMode;
			const HWND  fg = GetForegroundWindow();
			const bool  ours = _cameraOn && _hwnd && fg && (fg == _hwnd || fg == GetAncestor(_hwnd, GA_ROOT) || IsChild(fg, _hwnd));
			const bool  fly = (!_camPathPlaying || _tlFlying) && !_helpOpen && ours && (ucam::Floating() || hookshot::Floating()) && (!pointer || (GetAsyncKeyState(VK_RBUTTON) & 0x8000));
			RECT        rc{};
			if (ours && (fly || pointer) && GetClientRect(_hwnd, &rc)) {
				// flying: held at the middle. Menu or focus picker open: anywhere inside the game's picture, never on another
				// monitor (there were two pointers then, and a click meant for the other screen also changed a setting here)
				POINT a{ 0, 0 }, b{ rc.right, rc.bottom };
				if (fly) a = { rc.right / 2, rc.bottom / 2 }, b = { a.x + 1, a.y + 1 };
				ClientToScreen(_hwnd, &a);
				ClientToScreen(_hwnd, &b);
				const RECT r{ a.x, a.y, b.x, b.y };
				if (!held) {
					const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
					const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
					gameHeld = GetClipCursor(&gameClip) && (gameClip.left > vx || gameClip.top > vy || gameClip.right < vx + vw || gameClip.bottom < vy + vh);
				}
				ClipCursor(&r);
				held = true;
			} else if (held) {
				const bool fgOurs = _hwnd && fg && (fg == _hwnd || fg == GetAncestor(_hwnd, GA_ROOT) || IsChild(fg, _hwnd));
				ClipCursor(gameHeld && fgOurs ? &gameClip : nullptr);  // (the game is not in front any more: free)
				held = false;
			}
		}
		if (_cameraOn && (_panelOpen || _helpOpen) && !_clean && !_osCursor) {
			float mx, my;
			{
				std::scoped_lock l(_mouseLock);
				mx = _mouseX;
				my = _mouseY;
			}
			const float g = Gui();
			const ImVec2 p[] = { { mx, my }, { mx, my + 11 * g }, { mx + 3 * g, my + 8 * g }, { mx + 7.5F * g, my + 8 * g } };
			dl->AddTriangleFilled(p[0], p[1], p[3], IM_COL32(255, 255, 255, 255));
			dl->AddTriangle(p[0], p[1], p[3], IM_COL32(0, 0, 0, 255), g);
		}
	}

	void Photomode::DrawViewfinder(ImDrawList* dl, float w, float h)
	{
		using namespace cam;
		const float   g = Gui();
		const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };

		// --- letterbox / pillarbox to the framing aspect
		// the crop, inside where the frame sits on screen (a vertical frame rendered sideways: upright and centred)
		const auto  r = CropRect(static_cast<int>(std::lround(_view.w)), static_cast<int>(std::lround(_view.h)), _cs.aspect);
		const float fx0 = _view.x + static_cast<float>(r.x), fy0 = _view.y + static_cast<float>(r.y);
		const float fx1 = fx0 + static_cast<float>(r.w), fy1 = fy0 + static_cast<float>(r.h);
		if (fx0 > 0) {
			p.Fill(0, 0, fx0, h, BAR_COLOR);
			p.Fill(fx1, 0, w, h, BAR_COLOR);
		}
		if (fy0 > 0) {
			p.Fill(0, 0, w, fy0, BAR_COLOR);
			p.Fill(0, fy1, w, h, BAR_COLOR);
		}

		// --- composition grid
		const float fw = fx1 - fx0, fh = fy1 - fy0;
		auto        lines = [&](std::initializer_list<float> fr) {
            for (float f : fr) {
                p.VLine(fx0 + std::round(fw * f), fy0, fy1, GRID_COLOR);
                p.HLine(fx0, fx1, fy0 + std::round(fh * f), GRID_COLOR);
            }
		};
		switch (_cs.grid) {
		case 1: lines({ 1.0F / 3, 2.0F / 3 }); break;
		case 2: lines({ 0.382F, 0.618F }); break;
		case 3: lines({ 0.5F }); break;
		case 4:
			dl->AddLine({ fx0, fy0 }, { fx1, fy1 }, Col(GRID_COLOR), g);
			dl->AddLine({ fx0, fy1 }, { fx1, fy0 }, Col(GRID_COLOR), g);
			break;
		case 5: lines({ 0.25F, 0.5F, 0.75F }); break;
		default: break;
		}

		// --- focus point
		auto marker = [&](float x, float y, float rr, std::uint32_t c) {
			p.HLine(x - rr, x + rr, y, c);
			p.VLine(x, y - rr, y + rr, c);
		};
		marker(std::round(_view.x + _cs.focusU * _view.w), std::round(_view.y + _cs.focusV * _view.h), 4 * g, FOCUS_COLOR);
		if (_poseMode) DrawSkeleton(dl, g);
		DrawStudioMarkers(dl, w, h, g);
		DrawLightGizmo(dl, g);
		DrawSceneActors(dl, g);
		DrawEditHints(dl, g);
		if (_focusPicking) {
			float mx, my;
			{
				std::scoped_lock l(_mouseLock);
				mx = _mouseX;
				my = _mouseY;
			}
			marker(mx, my, 8 * g, PICK_COLOR);
			dl->AddRect({ mx - 9 * g, my - 9 * g }, { mx + 9 * g, my + 9 * g }, Col(PICK_COLOR), 0, 0, g);
		}

		// --- histogram, pinned to a frame corner
		if (_cs.histogram > 0 && _stats.valid) {
			const float alpha = static_cast<float>(kOpacity[static_cast<std::size_t>(_cs.opacity)]);
			const float hw = 80 * g, hh = 40 * g, pad = 8 * g;
			const bool  right = _cs.anchor == 0 || _cs.anchor == 2, bottom = _cs.anchor == 2 || _cs.anchor == 3;
			const float hx = right ? fx1 - pad - hw : fx0 + pad;
			const float hy = bottom ? fy1 - pad - hh : fy0 + pad;
			p.Fill(hx, hy, hx + hw, hy + hh, 0x80000000, alpha);
			for (int q = 1; q < 4; ++q) p.Fill(hx + hw * q / 4, hy + 2 * g, hx + hw * q / 4 + g, hy + hh - 2 * g, 0x18FFFFFF, alpha);
			const float bw = (hw - 4 * g) / FrameStats::kBins;
			auto        plot = [&](const std::array<float, FrameStats::kBins>& bins, std::uint32_t c) {
                for (int i = 0; i < FrameStats::kBins; ++i) {
                    const float bh = bins[static_cast<std::size_t>(i)] * (hh - 4 * g);
                    if (bh < 0.5F) continue;
                    const float x = hx + 2 * g + i * bw;
                    p.Fill(x, hy + hh - 2 * g - bh, x + bw, hy + hh - 2 * g, c, alpha);
                }
			};
			if (_cs.histogram == 2) {
				plot(_stats.luma, 0xC0E0E0E0);
			} else {
				plot(_stats.r, 0x70FF4040);
				plot(_stats.g, 0x7040FF40);
				plot(_stats.b, 0x704060FF);
			}
		}

		// --- live FPS + photomode GPU ms readout (Display > FPS Counter; hidden in Clean View & photos)
		if (_fpsCounter && _fpsSmooth > 0.5) {
			const int   fps = static_cast<int>(std::lround(_fpsSmooth));
			const float gpuMs = _renderer ? _renderer->LastGpuMs() : -1.0F;
			const std::string txt = gpuMs >= 0.0F ? std::format("{} FPS  \xC2\xB7  PM {:.1f} ms", fps, gpuMs) : std::format("{} FPS", fps);
			const float pad = 8 * g, tw = p.Width(txt) + 12 * g, th = 18 * g;
			const float bx = fx0 + pad, by = fy0 + pad;
			const std::uint32_t col = fps >= 55 ? METER_OK : fps >= 35 ? METER_WARN : METER_CLIP;
			p.Fill(bx, by, bx + tw, by + th, 0x90000000);
			dl->AddRect({ bx, by }, { bx + tw, by + th }, Col(0x55FFFFFF));
			p.Text(txt, bx + 6 * g, by + (th - p.size) * 0.5F, col, true);
		}

		// --- light meter, top centre of the frame: +-3 stops, pointer above the track
		const float mcx = (fx0 + fx1) / 2;
		if (_cs.meter) {
			const float  y = fy0 + 16 * g, per = 34 * g, half = per * 3;
			const double stops = _stats.valid ? MeterStops(_stats.meanLuma) : 0.0;
			p.HLine(mcx - half, mcx + half, y, METER_TRACK);
			for (int st = -3; st <= 3; ++st) {
				const float th = (st == 0 ? 6 : 3) * g;
				p.VLine(mcx + st * per, y - th, y + th, METER_TRACK);
			}
			const float         c = static_cast<float>(std::clamp(stops, -3.15, 3.15));
			const float         px = mcx + std::round(c * per);
			const std::uint32_t col = std::abs(stops) <= 0.33 ? METER_OK : std::abs(stops) <= 1.0 ? METER_WARN : METER_CLIP;
			dl->AddTriangleFilled({ px - 4 * g, y - 9 * g }, { px + 5 * g, y - 9 * g }, { px + 0.5F * g, y - 4 * g }, Col(col));
			const std::string ml = (_cs.mode != 3 ? std::string(kModes[static_cast<std::size_t>(_cs.mode)]) + " \xC2\xB7 " : "") +
			                       Upper(std::string(kMetering[static_cast<std::size_t>(_cs.metering)]));
			p.Centered(ml, mcx, fy0 + 24 * g, OVERLAY_HINT, true);
		}

		// --- exposing progress
		if (_seq.Active() && _seq.Samples() > 1) {
			if (_job.live) p.Centered(std::format("EXPOSING  {:.1f} / {:.1f} s", _job.liveStart > 0 ? std::min(_now - _job.liveStart, _job.liveSeconds) : 0.0, _job.liveSeconds), mcx, fy0 + 38 * g, ACCENT, true);
			else p.Centered(std::format("EXPOSING  {} / {}", _seq.Captured(), _seq.Samples()), mcx, fy0 + 38 * g, ACCENT, true);
		}

		// --- readout + controls along the bottom (the panel owns that strip while it's open)
		if (!_panelOpen) {
			const std::string readout = ReadoutLine(), hint = HintLine();
			const float       longest = std::max(p.Width(readout), p.Width(hint));
			const float       avail = w - 12 * g;
			const float       sc = longest > avail ? avail / longest : 1.0F;
			const Painter     q{ dl, g * sc, p.size * sc, p.font };
			q.Centered(readout, w / 2, h - 5 * g - 24 * g * sc, TEXT_COLOR, true);
			q.Centered(hint, w / 2, h - 5 * g - 12 * g * sc, _focusPicking ? PICK_COLOR : OVERLAY_HINT, true);
		}
	}

	bool  Photomode::ReplayPanel() const { return _panelOpen && ActiveTabName() == "Replay"; }
	float Photomode::PanelH() const { return ReplayPanel() ? TABBAR_H + 2.0F : PANEL_H; }

	// The settings panel of the Realistic Digital Camera mod (PhotoPanelScreen): a strip along the bottom of the screen, no
	// dimming, with a row of tabs and under it the controls of the active tab, side by side. Scroll nudges the control under
	// the pointer, a click opens its list above it, middle-click resets it. Long tabs get the mod's page arrow on the right.
	void Photomode::DrawPanel(ImDrawList* dl, float w, float h)
	{
		const float   g = Gui();
		const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };
		const float   top = h - PanelH() * g, rowTop = top + TABBAR_H * g;
		float         mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _helpOpen ? -1e6F : _mouseX;
			my = _helpOpen ? -1e6F : _mouseY;
		}
		auto hot = [&](const float* r) { return In(r, mx, my); };
		// text that stays inside its cell: shrunk to fit
		auto fit = [&](const std::string& s, float cx, float y, float maxW, std::uint32_t c, bool shadow = false) {
			const float tw = p.Width(s);
			if (tw <= maxW) {
				p.Centered(s, cx, y, c, shadow);
				return;
			}
			const float   k = std::max(0.55F, maxW / tw);
			const Painter q{ dl, g, p.size * k, p.font };
			q.Centered(s, cx, y + p.size * (1 - k) * 0.6F, c, shadow);
		};

		p.Fill(0, top, w, h, BG);
		p.Fill(0, top, w, top + g, BORDER);
		p.Fill(0, rowTop, w, rowTop + g, DIVIDER);

		// --- tab bar: this group's tabs, then MORE (or back to the camera)
		const auto& tab = _tabs[static_cast<std::size_t>(std::clamp(_activeTab, 0, static_cast<int>(_tabs.size()) - 1))];
		const float ty = top + 1 * g, barY1 = top + TABBAR_H * g;
		// a narrow window: the whole bar (tabs and the buttons on the right) is shrunk so nothing runs into anything
		const std::string keysName = std::format("KEYS  {}", FormatCombo(_cfg.s.hotkeys.Get(Action::Help)));
		const std::string hideName = std::format("HIDE PHOTOMODE  {}", FormatCombo(_cfg.s.hotkeys.Get(Action::CleanView)));
		float barK = 1.0F;
		{
			float need = 10 * g + p.Width("RESET ALL") + p.Width("RESET PAGE") + p.Width(keysName) + p.Width(hideName) + 3 * 14 * g + 10 * g + 24 * g;
			for (const auto& t : _tabs)
				if (t.more == tab.more) need += p.Width(Upper(t.name)) + 18 * g;
			if (need > w) barK = std::max(0.5F, w / need);
		}
		const Painter bp{ dl, g, p.size * barK, p.font };
		float       tx = 10 * g;
		_tabX.assign(_tabs.size() * 4, -1.0F);
		for (std::size_t i = 0; i < _tabs.size(); ++i) {
			if (_tabs[i].more != tab.more) continue;
			const std::string name = Upper(_tabs[i].name);
			const float       tw = bp.Width(name);
			float             r[4];
			SetRect(r, tx - 4 * g, top, tx + tw + 4 * g, barY1);
			const bool cur = static_cast<int>(i) == _activeTab;
			bp.Text(name, tx, ty, cur ? ACCENT : hot(r) ? VALUE_COLOR : TAB_DIM);
			if (cur) p.Fill(tx, top + (TABBAR_H - 2) * g, tx + tw, top + (TABBAR_H - 1) * g, ACCENT);
			std::copy(r, r + 4, &_tabX[i * 4]);
			tx += tw + 18 * g * barK;
		}
		SetRect(_moreX, 0, 0, 0, 0);
		if (std::any_of(_tabs.begin(), _tabs.end(), [](const Tab& t) { return t.more; })) {  // (one tab bar now: no MORE group)
			const std::string name = tab.more ? "< CAMERA" : "MORE >";
			SetRect(_moreX, tx - 4 * g, top, tx + bp.Width(name) + 4 * g, barY1);
			bp.Text(name, tx, ty, hot(_moreX) ? ACCENT : TAB_DIM);
		}
		SetRect(_prevTab, 0, 0, 0, 0);
		SetRect(_nextTab, 0, 0, 0, 0);
		// right end of the bar: RESET ALL, RESET PAGE, KEYS (the list of every key)
		auto button = [&](const std::string& s, float xr, float* r, bool lit) {
			const float x = xr - bp.Width(s);
			SetRect(r, x - 4 * g, top, xr + 4 * g, barY1);
			bp.Text(s, x, ty, lit || hot(r) ? ACCENT : TAB_DIM);
			return x;
		};
		float bx = button("RESET ALL", w - 10 * g, _resetAll, false);
		bx = button("RESET PAGE", bx - 14 * g * barK, _resetPage, false);
		bx = button(keysName, bx - 14 * g * barK, _keysBtn, _helpOpen);
		button(hideName, bx - 14 * g * barK, _hideBtn, false);

		// --- the row of controls
		auto        cells = PageCells();
		const int   n = static_cast<int>(cells.size());
		const float left = PageCount() > 1 ? 28 * g : 0.0F;
		const float right = PageCount() > 1 ? w - 28 * g : w;
		_hovered = CellAt(mx, my, w, h);
		if (_keyRow >= 0) {  // the arrow keys have the panel until the pointer moves
			if (mx != _keyMouse[0] || my != _keyMouse[1]) _keyRow = -1;
			else _hovered = std::min(_keyRow, n - 1);
		}

		// --- one line just above the panel: a note for the control under the pointer, else what this tab needs in this game,
		// else the settings at a glance (the mod's summary line)
		{
			const std::string note = tab.notice && tab.name != "Studio" ? tab.notice() : std::string();
			std::string       line = SummaryLine();
			std::uint32_t     col = SUMMARY_COLOR;
			std::string       hint;
			if (_hovered >= 0 && _hovered < n && cells[static_cast<std::size_t>(_hovered)]->hint) hint = cells[static_cast<std::size_t>(_hovered)]->hint();
			if (!hint.empty()) line = hint, col = OVERLAY_HINT;
			else if (!note.empty() && n > 0) line = note, col = OVERLAY_HINT;
			if (!ReplayPanel()) fit(line, w / 2, top - 14 * g, w - 12 * g, col, true);  // (on Replay the timeline sits there)
			if (!ReplayPanel() && n == 0 && !note.empty()) fit(note, w / 2, rowTop + 15 * g, w - 24 * g, LABEL_COLOR);
		}

		for (int i = 0; i < n; ++i) {
			float x0, x1;
			CellSpan(i, n, w, left, right, g, x0, x1);
			const float cx = (x0 + x1) / 2;
			const auto& c = *cells[static_cast<std::size_t>(i)];
			const bool  hov = i == _hovered, open = i == _openCell;
			if (hov || open) p.Fill(x0, rowTop + g, x1, h, HOVER_FILL);
			else if (c.big) p.Fill(x0, rowTop + g, x1, h, SELECT_FILL);
			if (i > 0 && i != (n + 1) / 2) p.Fill(x0, rowTop + 6 * g, x0 + g, h - 6 * g, DIVIDER);

			const int   lock = c.Lock();
			const bool  active = (hov || open) && !lock;
			std::string value = lock == 2 ? "n/a" : c.Value();
			if (lock == 1 && tab.name == "Camera") value += " \xC2\xB7 A";  // (A: set by the auto mode, as in the mod)
			else if (active && !c.click) value = "< " + value + " >";
			const bool warn = c.click && value.ends_with(" !");
			const auto col = lock ? HINT_COLOR : warn ? ERROR_COLOR : active || c.big || (c.click && _rebindAction && value == "PRESS KEY") ? ACCENT : VALUE_COLOR;
			fit(Upper(c.label), cx, rowTop + 6 * g, x1 - x0 - 8 * g, c.big ? VALUE_COLOR : LABEL_COLOR);
			fit(value, cx, rowTop + 19 * g, x1 - x0 - 8 * g, col, true);
		}

		// --- the shutter button: a circle in the dead centre of the panel, on every tab but Replay (the user 2026-12-06: hidden
		// there, and the menu lowered, so the picture keeps more room above the timeline)
		_shootBtn[2] = 0;
		if (!ReplayPanel()) {
			const float cx = w / 2, cy = (rowTop + h) / 2, r = 17 * g;
			_shootBtn[0] = cx, _shootBtn[1] = cy, _shootBtn[2] = r;
			const bool busy = _seq.Active() || _flow.Active() || TiledActive();
			const bool over = (mx - cx) * (mx - cx) + (my - cy) * (my - cy) <= r * r;
			dl->AddCircleFilled({ cx, cy }, r, IM_COL32(20, 20, 20, 230), 48);
			dl->AddCircle({ cx, cy }, r, over || busy ? ACCENT : VALUE_COLOR, 48, 1.5F * g);
			dl->AddCircleFilled({ cx, cy }, (busy ? 9.0F : over ? 13.5F : 12.5F) * g, busy ? IM_COL32(230, 60, 50, 255) : over ? ACCENT : VALUE_COLOR, 48);
		}

		// --- left (<) and right (>) page arrows for multi-page tabs
		if (PageCount() > 1) {
			const std::string pg = std::format("{}/{}", _page + 1, PageCount());
			SetRect(_pagePrevBtn, 0.0F, rowTop, left, h);
			const bool pHot = hot(_pagePrevBtn);
			p.Fill(0.0F, rowTop + g, left, h, pHot ? HOVER_FILL : SELECT_FILL);
			p.Fill(left - g, rowTop + 6 * g, left, h - 6 * g, DIVIDER);
			p.Centered("<", left * 0.5F, rowTop + 9 * g, pHot ? ACCENT : VALUE_COLOR);
			p.Centered(pg, left * 0.5F, rowTop + 23 * g, LABEL_COLOR);

			SetRect(_pageBtn, right, rowTop, w, h);
			const bool aHot = hot(_pageBtn);
			p.Fill(right, rowTop + g, w, h, aHot ? HOVER_FILL : SELECT_FILL);
			p.Fill(right, rowTop + 6 * g, right + g, h - 6 * g, DIVIDER);
			const float acx = (right + w) / 2;
			p.Centered(">", acx, rowTop + 9 * g, aHot ? ACCENT : VALUE_COLOR);
			p.Centered(pg, acx, rowTop + 23 * g, LABEL_COLOR);
		} else {
			SetRect(_pagePrevBtn, 0, 0, 0, 0);
			SetRect(_pageBtn, 0, 0, 0, 0);
		}

		if (_openCell >= 0) DrawPopup(dl, w, h);
		if (ActiveTabName() == "Editor") DrawMaskOutline(dl);
		if (TimelineShown()) DrawTimeline(dl, w, h);
		else _tlRect[0] = _tlRect[1] = _tlRect[2] = _tlRect[3] = 0, _tlDrag = 0;
		if (HasSidePanel()) DrawLightWindow(dl, w, h);
	}

	// ---- The Replay timeline: a strip above the bottom menu (no side window). Kept simple like Minecraft's Flashback editor (the
	// user 2026-12-06: "I don't want this to feel like a super complex chore"): one row of playback buttons, + TRACK, EXPORT VIDEO
	// and a ... menu; under them the ruler and one row per track. Each row has an eye (on / off), a + (a key at the playhead from
	// the camera as it is now) and a ... menu. Click a key to pick it, drag to move it, double-click to go there, right-click for
	// its menu. Dragging the playhead leaves the camera where it is unless Ctrl is held. I / O set the range Play and Export use.
	namespace
	{
		std::string TlTakeName(const std::filesystem::path& f)
		{
			const auto u = f.stem().u8string();
			return std::string(u.begin(), u.end());
		}
		const char* const kTlEases[6]{ "Smooth", "Linear", "Hold (jump)", "Ease In", "Ease Out", "Slow Smooth" };
		// the drop-downs: 1 gameplay, 3 key, 4 + track, 5 ..., 6 export, 7 empty spot on a row, 8 a row's ...
		enum : int { kPopGameplay = 1, kPopKey = 3, kPopAddTrack = 4, kPopMore = 5, kPopExport = 6, kPopSpot = 7, kPopRow = 8 };
	}

	void Photomode::DrawTimeline(ImDrawList* dl, float w, float h)
	{
		const float g = Gui();
		const Painter p{ dl, g, FONT * g * 1.1F, ImGui::GetFont() };
		float mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _helpOpen ? -1e6F : _mouseX;
			my = _helpOpen ? -1e6F : _mouseY;
		}
		_tlCtl.clear();
		_tlRowList.clear();
		const auto now = GetTickCount64();
		const auto st = hookshot::WorldReplayStatus();
		const bool playing = _tlPlaying;
		const int  nCams = static_cast<int>(_tl.cams.size());

		// the rows: gameplay, the cameras, then Zoom / Focus once added. A group of 2+ tracks gets a header row (-10 cameras, -11 zoom,
		// -12 focus) that folds it; when the rows don't fit, the wheel over them scrolls (the gameplay row stays)
		const int nZoom = static_cast<int>(_tl.zooms.size()), nFocus = static_cast<int>(_tl.focuses.size());
		std::vector<int> all;
		const auto group = [&](int gi, int n, int base) {
			if (n >= 2) all.push_back(-10 - gi);
			if (n < 2 || !_tlFold[static_cast<std::size_t>(gi)])
				for (int i = 0; i < n; ++i) all.push_back(base + i);
		};
		group(0, nCams, 0);
		group(1, nZoom, kTlZoom);
		group(2, nFocus, kTlFocus);
		const float panelTop = h - PanelH() * g;
		const float rowH = 17 * g, btnH = 20 * g, rulerH = 13 * g;
		// (at most about 45% of the screen for the strip: ESTIMATE, a look choice)
		const int maxRows = std::max(3, static_cast<int>((h * 0.45F - btnH - rulerH - 11 * g) / rowH) - 1);
		const int shown = std::min(static_cast<int>(all.size()), maxRows);
		_tlScroll = std::clamp(_tlScroll, 0, static_cast<int>(all.size()) - shown);
		std::vector<int> rows{ -2 };
		rows.insert(rows.end(), all.begin() + _tlScroll, all.begin() + _tlScroll + shown);
		const float height = btnH + 6 * g + rulerH + rowH * static_cast<float>(rows.size()) + 5 * g;
		const float x0 = 8 * g, x1 = w - 8 * g;
		const float y1 = panelTop - 6 * g, y0 = y1 - height;
		SetRect(_tlRect, x0, y0, x1, y1);
		p.Fill(x0, y0, x1, y1, BG);
		p.Fill(x0, y0, x1, y0 + g, BORDER);

		const double len = TlLength();
		const float  labelW = 128 * g;
		_tlTrackX0 = x0 + labelW, _tlTrackX1 = x1 - 10 * g;
		const auto X = [&](double t) { return _tlTrackX0 + static_cast<float>(std::clamp(t / len, 0.0, 1.0)) * (_tlTrackX1 - _tlTrackX0); };

		// --- the button row
		float bx = x0 + 6 * g;
		const float by0 = y0 + 4 * g, by1 = by0 + btnH - 3 * g;
		const auto button = [&](const std::string& s, bool enabled, std::function<void(int)> fn, bool lit = false, std::uint32_t litCol = ACCENT) {
			const float bw = p.Width(s) + 12 * g;
			const std::array<float, 4> r{ bx, by0, bx + bw, by1 };
			const bool hov = enabled && mx >= r[0] && mx < r[2] && my >= r[1] && my < r[3];
			p.Fill(r[0], r[1], r[2], r[3], hov ? HOVER_FILL : lit ? SELECT_FILL : 0x14FFFFFF);
			p.Centered(s, (r[0] + r[2]) / 2, r[1] + 3 * g, !enabled ? HINT_COLOR : lit ? litCol : hov ? ACCENT : VALUE_COLOR);
			if (enabled) _tlCtl.push_back({ r, std::move(fn) });
			bx += bw + 3 * g;
			return r;
		};
		const auto left = [](std::function<void()> f) { return [f = std::move(f)](int b) { if (b == 0) f(); }; };
		const auto popButton = [&](const std::string& s, int pop, bool enabled = true, bool lit = false) {
			const auto r = button(s, enabled, left([this, pop] { _tlPop = _tlPop == pop ? 0 : pop; }), lit || _tlPop == pop);
			if (_tlPop == pop) _tlPopAt = { r[0], r[1] };
		};
		const auto allKeyTimes = [this] {
			std::vector<std::pair<int, int>> ks;  // (track, key)
			for (int ci = 0; ci < static_cast<int>(_tl.cams.size()); ++ci)
				for (int k = 0; k < static_cast<int>(_tl.cams[static_cast<std::size_t>(ci)].keys.size()); ++k) ks.emplace_back(ci, k);
			for (int li = 0; li < static_cast<int>(_tl.zooms.size()); ++li)
				for (int k = 0; k < static_cast<int>(_tl.zooms[static_cast<std::size_t>(li)].keys.size()); ++k) ks.emplace_back(kTlZoom + li, k);
			for (int li = 0; li < static_cast<int>(_tl.focuses.size()); ++li)
				for (int k = 0; k < static_cast<int>(_tl.focuses[static_cast<std::size_t>(li)].keys.size()); ++k) ks.emplace_back(kTlFocus + li, k);
			return ks;
		};
		const auto keyTime = [this](int track, int k) {
			if (auto* vk = TlValueTrack(track)) return (*vk)[static_cast<std::size_t>(k)].t;
			return _tl.cams[static_cast<std::size_t>(track)].keys[static_cast<std::size_t>(k)].t;
		};
		const auto jumpKey = [this, allKeyTimes, keyTime](int dir) {
			int bt = -1, bk = -1;
			double best = dir < 0 ? -1.0 : 1e18;
			for (const auto& [tr, k] : allKeyTimes()) {
				const double t = keyTime(tr, k);
				if (dir < 0 ? (t < _tlHead - 0.01 && t > best) : (t > _tlHead + 0.01 && t < best)) best = t, bt = tr, bk = k;
			}
			if (bt != -1) TlGoToKey(bt, bk);
			else if (dir < 0) TlApplyAt(0);
		};
		button("|<", !playing, left([this] { TlApplyAt(TlRangeStart()); }));
		button("<<", !playing, left([jumpKey] { jumpKey(-1); }));
		button(playing ? "PAUSE" : "PLAY", true, left([this] { if (_tlPlaying) TlStop(false); else TlPlay(); }), playing);
		button(">>", !playing, left([jumpKey] { jumpKey(1); }));
		if (_tlUseTake)
			button(std::format("{:g}x", kReplaySpeeds[static_cast<std::size_t>(std::clamp(_replaySpeedSel, 0, 3))]), true, [this](int b) {
				const int n = static_cast<int>(kReplaySpeeds.size());
				if (b == 0 || b == 3) _replaySpeedSel = (_replaySpeedSel + 1) % n;
				else if (b == 1 || b == 4) _replaySpeedSel = (_replaySpeedSel + n - 1) % n;
				else if (b == 2) _replaySpeedSel = 2;
				hookshot::WorldReplaySpeed(kReplaySpeeds[static_cast<std::size_t>(_replaySpeedSel)]);
			});
		{
			const int live = TlLiveCam(_tlHead);
			const std::string s = std::format("{:.1f} s{}", _tlHead, live >= 0 ? std::format("   CAMERA {}", live + 1) : std::string());
			p.Text(s, bx + 4 * g, by0 + 3 * g, VALUE_COLOR);
			bx += p.Width(s) + 16 * g;
		}
		popButton("+ TRACK", kPopAddTrack, !playing);
		popButton("EXPORT VIDEO", kPopExport, !playing);
		popButton("...", kPopMore, !playing);
		{
			const std::string hint = _tlDrag == 1 && !(GetAsyncKeyState(VK_CONTROL) & 0x8000) ? "hold Ctrl to see the keyed camera, Shift snaps to keys"
				: "right mouse: fly   Space: play   I / O: range   Ctrl+Z: undo";
			const Painter tiny{ dl, g, FONT * g * 0.9F, p.font };
			const float hw = tiny.Width(hint);
			if (x1 - 8 * g - hw > bx + 8 * g) tiny.Text(hint, x1 - 8 * g - hw, by0 + 4 * g, _tlDrag == 1 ? ACCENT : HINT_COLOR);
		}

		// --- ruler (with the In / Out range)
		_tlRulerY0 = y0 + 4 * g + btnH + 2 * g;
		const float ry1 = _tlRulerY0 + rulerH;
		p.Fill(_tlTrackX0, _tlRulerY0, _tlTrackX1, ry1, 0x10FFFFFF);
		{
			double step = 0.5;
			for (const double s : { 0.5, 1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0 }) {
				step = s;
				if ((_tlTrackX1 - _tlTrackX0) * static_cast<float>(s / len) >= 44 * g) break;
			}
			const Painter tiny{ dl, g, FONT * g * 0.9F, p.font };
			for (double t = 0; t <= len + 1e-6; t += step) {
				const float x = X(t);
				p.VLine(x, ry1 - 4 * g, ry1, LABEL_COLOR);
				tiny.Text(std::format("{:g}s", t), x + 2 * g, _tlRulerY0 + 1 * g, LABEL_COLOR);
			}
		}
		_tlRowsY0 = ry1;
		_tlRowH = rowH;
		const float rowsY1 = _tlRowsY0 + rowH * static_cast<float>(rows.size());
		_tlRowsYEnd = rowsY1;
		if (static_cast<int>(all.size()) > shown) {  // the scrollbar (track rows only)
			const float sy0 = _tlRowsY0 + rowH, sy1 = rowsY1, sh = sy1 - sy0;
			const float t0 = static_cast<float>(_tlScroll) / static_cast<float>(all.size()), t1 = static_cast<float>(_tlScroll + shown) / static_cast<float>(all.size());
			p.Fill(x1 - 4 * g, sy0, x1 - 1 * g, sy1, 0x20FFFFFF);
			p.Fill(x1 - 4 * g, sy0 + sh * t0, x1 - 1 * g, sy0 + sh * t1, 0xA0FFFFFF);
		}

		// --- the rows
		const Painter lab{ dl, g, FONT * g * 0.95F, p.font };
		const auto diamond = [&](float x, float cy, int ease, bool sel) {
			const float r = 4.5F * g;
			const auto  col = Col(sel ? ACCENT : VALUE_COLOR);
			if (ease == 2) dl->AddRectFilled({ x - r * 0.8F, cy - r * 0.8F }, { x + r * 0.8F, cy + r * 0.8F }, col);
			else dl->AddQuadFilled({ x, cy - r }, { x + r, cy }, { x, cy + r }, { x - r, cy }, col);
			if (ease == 1) dl->AddCircleFilled({ x, cy }, 1.4F * g, Col(BAR_COLOR));
		};
		// small icon buttons at the right end of a row's name: ... , + , eye (right to left)
		const auto icons = [&](int track, float ry, bool* eye, bool add) {
			float ix = _tlTrackX0 - 4 * g;
			const auto icon = [&](const std::string& s, std::function<void(int)> fn, bool dim) {
				const float iw = std::max(p.Width(s), 9 * g) + 6 * g;
				const std::array<float, 4> r{ ix - iw, ry + 1 * g, ix, ry + rowH - 1 * g };
				const bool hov = !playing && mx >= r[0] && mx < r[2] && my >= r[1] && my < r[3];
				if (hov) p.Fill(r[0], r[1], r[2], r[3], HOVER_FILL);
				lab.Centered(s, (r[0] + r[2]) / 2, ry + 2 * g, hov ? ACCENT : dim ? HINT_COLOR : VALUE_COLOR);
				if (!playing) _tlCtl.push_back({ r, std::move(fn) });
				ix -= iw + 1 * g;
				return r;
			};
			const auto mr = icon("...", [this, track](int b) {
				if (b != 0 && b != 1) return;
				_tlPop = kPopRow, _tlPopTrack = track;
			}, false);
			if (_tlPop == kPopRow && _tlPopTrack == track) _tlPopAt = { mr[0], mr[1] };
			if (add) icon("+", left([this, track] { _tlTrack = track; if (track < kTlZoom) _tlCam = track; TlAddKey(); }), false);
			if (eye) {
				const auto r = icon("  ", left([this, track] {
					auto* lane = TlLane(track);
					bool* on = lane ? &lane->on : track >= 0 && track < static_cast<int>(_tl.cams.size()) ? &_tl.cams[static_cast<std::size_t>(track)].on : nullptr;
					if (!on) return;
					TlSnap();
					*on = !*on;
					Notify(*on ? "Track on" : "Track off: left out when playing");
				}), !*eye);
				const ImVec2 c{ (r[0] + r[2]) / 2, (r[1] + r[3]) / 2 };
				dl->AddCircle(c, 4.0F * g, Col(*eye ? VALUE_COLOR : HINT_COLOR), 0, 1.2F * g);
				if (*eye) dl->AddCircleFilled(c, 1.8F * g, Col(VALUE_COLOR));
				else dl->AddLine({ c.x - 5 * g, c.y + 4 * g }, { c.x + 5 * g, c.y - 4 * g }, Col(HINT_COLOR), 1.2F * g);
			}
		};
		for (std::size_t ri = 0; ri < rows.size(); ++ri) {
			const int   track = rows[ri];
			const float ry = _tlRowsY0 + rowH * static_cast<float>(ri);
			const float cy = ry + rowH * 0.5F;
			_tlRowList.emplace_back(track, ry);
			const bool sel = track == _tlTrack;
			if (sel) p.Fill(x0, ry, x1, ry + rowH, SELECT_FILL);
			p.Fill(x0, ry, x1, ry + g, DIVIDER);
			if (track <= -10) {  // a group's header: click folds / opens it; folded, it shows every key of the group
				const int gi = -10 - track;
				const bool folded = _tlFold[static_cast<std::size_t>(gi)];
				const int n = gi == 0 ? nCams : gi == 1 ? nZoom : nFocus;
				const std::array<float, 4> r{ x0, ry, _tlTrackX0 - 2 * g, ry + rowH };
				const bool hov = !playing && mx >= r[0] && mx < r[2] && my >= r[1] && my < r[3];
				p.Fill(x0, ry, x1, ry + rowH, 0x12FFFFFF);
				lab.Text(std::format("{} {} ({})", folded ? ">" : "v", gi == 0 ? "CAMERAS" : gi == 1 ? "ZOOM" : "FOCUS", n), x0 + 6 * g, ry + 3 * g, hov ? ACCENT : LABEL_COLOR);
				if (!playing) _tlCtl.push_back({ r, left([this, gi] { _tlFold[static_cast<std::size_t>(gi)] = !_tlFold[static_cast<std::size_t>(gi)]; }) });
				if (folded) {
					for (const auto& [tr, k] : allKeyTimes())
						if ((gi == 0 && tr >= 0 && tr < kTlZoom) || (gi == 1 && TlIsZoom(tr)) || (gi == 2 && TlIsFocus(tr))) {
							const float x = X(keyTime(tr, k)), r2 = 3.0F * g;
							dl->AddQuadFilled({ x, cy - r2 }, { x + r2, cy }, { x, cy + r2 }, { x - r2, cy }, Col(LABEL_COLOR));
						}
				}
				continue;
			}
			if (track == -2) {  // gameplay
				const bool rec = st.state == 1;
				lab.Text(rec ? "GAMEPLAY (REC)" : "GAMEPLAY", x0 + 6 * g, ry + 3 * g, rec ? ERROR_COLOR : LABEL_COLOR);
				icons(-2, ry, nullptr, false);
				if (rec) lab.Text(std::format("recording gameplay: {:.1f} s   (F11 or ... to stop)", st.time), X(0) + 4 * g, ry + 3 * g, ERROR_COLOR);
				else if (_tlUseTake && st.loaded && st.duration > 0 && _replaySel >= 0 && static_cast<std::size_t>(_replaySel) < _replayTakes.size()) {
					p.Fill(X(0), ry + 3 * g, X(st.duration), ry + rowH - 3 * g, 0x6038A060);
					lab.Text(TlTakeName(_replayTakes[static_cast<std::size_t>(_replaySel)]), X(0) + 4 * g, ry + 3 * g, VALUE_COLOR);
				} else {
					lab.Text(_tlUseTake ? "take (plays with the timeline)" : "live world   (... to pick a recorded take, or F11 to record one)", X(0) + 4 * g, ry + 3 * g, HINT_COLOR);
				}
				continue;
			}
			if (track < kTlZoom) {  // a camera: tinted where it is the one shown (a key on another camera = a cut)
				auto& cam = _tl.cams[static_cast<std::size_t>(track)];
				lab.Text(std::format("CAMERA {}", track + 1), x0 + 6 * g, ry + 3 * g, sel ? ACCENT : cam.on ? LABEL_COLOR : HINT_COLOR);
				icons(track, ry, &cam.on, true);
				const int steps = std::max(64, static_cast<int>((_tlTrackX1 - _tlTrackX0) / (2 * g)));
				int runCam = -2;
				float runX = 0;
				for (int s = 0; s <= steps; ++s) {
					const double t = len * s / steps;
					const int    c = s < steps ? TlLiveCam(t) : -3;
					if (c != runCam) {
						if (runCam == track) p.Fill(runX, ry + 4 * g, X(t), ry + rowH - 4 * g, 0x30FFE24D);
						runCam = c, runX = X(t);
					}
				}
				const auto& keys = cam.keys;
				if (keys.empty()) lab.Text(track == 0 ? "click + to keep the camera as it is now, at the playhead" : "(no keys)", X(0) + 4 * g, ry + 3 * g, HINT_COLOR);
				for (int k = 0; k + 1 < static_cast<int>(keys.size()); ++k)
					p.Fill(X(keys[static_cast<std::size_t>(k)].t), cy - 0.5F * g, X(keys[static_cast<std::size_t>(k + 1)].t), cy + 0.5F * g,
						keys[static_cast<std::size_t>(k)].ease == 2 ? DIVIDER : LABEL_COLOR);
				for (int k = 0; k < static_cast<int>(keys.size()); ++k) diamond(X(keys[static_cast<std::size_t>(k)].t), cy, keys[static_cast<std::size_t>(k)].ease, sel && k == _tlKey);
				continue;
			}
			// Zoom / Focus
			const bool zoom = TlIsZoom(track);
			auto* laneP = TlLane(track);
			if (!laneP) continue;
			const auto& keys = laneP->keys;
			bool& on = laneP->on;
			const int  li = track - (zoom ? kTlZoom : kTlFocus);
			const bool several = (zoom ? _tl.zooms.size() : _tl.focuses.size()) > 1;
			std::string name = std::string(zoom ? "ZOOM" : "FOCUS") + (several ? std::format(" {}", li + 1) : std::string());
			if (!zoom && keys.empty() && !several) name = "FOCUS: " + FocusModeLabel(_focusTrackMode, _focusTargetValid ? &_focusTarget : nullptr);
			lab.Text(name, x0 + 6 * g, ry + 3 * g, sel ? ACCENT : on ? LABEL_COLOR : HINT_COLOR);
			icons(track, ry, &on, true);
			if (keys.empty())
				lab.Text(zoom ? "(no keys: the zoom stays as you set it)" : "(no keys: ... picks Point, Link or Target; + keys it so it can change)",
					X(0) + 4 * g, ry + 3 * g, HINT_COLOR);
			for (int k = 0; k + 1 < static_cast<int>(keys.size()); ++k)
				p.Fill(X(keys[static_cast<std::size_t>(k)].t), cy - 0.5F * g, X(keys[static_cast<std::size_t>(k + 1)].t), cy + 0.5F * g,
					keys[static_cast<std::size_t>(k)].ease == 2 ? DIVIDER : LABEL_COLOR);
			for (int k = 0; k < static_cast<int>(keys.size()); ++k) {
				const auto& key = keys[static_cast<std::size_t>(k)];
				diamond(X(key.t), cy, key.ease, sel && k == _tlKey);
				lab.Text(zoom ? std::format("{:.0f}mm", key.v) : key.mode < 0 ? std::format("{:.1f}m", key.v) : key.mode == 0 ? std::string("+") : key.mode == 2 ? std::string("Link") : key.target.name,
					X(key.t) + 6 * g, ry + 3 * g, LABEL_COLOR);
			}
		}
		// the In / Out range: what lies outside it is shaded
		{
			const double a = TlRangeStart(), b = _tl.outT > a + 0.05 ? _tl.outT : -1;
			if (_tl.inT > 0) p.Fill(_tlTrackX0, _tlRulerY0, X(a), rowsY1, 0x70000000);
			if (b > 0) p.Fill(X(b), _tlRulerY0, _tlTrackX1, rowsY1, 0x70000000);
			const auto bracket = [&](double t, bool out) {
				const float x = X(t);
				p.Fill(x - 0.5F * g, _tlRulerY0, x + 0.5F * g, rowsY1, 0xFF66CCFF);
				p.Fill(out ? x - 5 * g : x, _tlRulerY0, out ? x : x + 5 * g, _tlRulerY0 + 1.5F * g, 0xFF66CCFF);
				p.Text(out ? "OUT" : "IN", out ? x - 5 * g - p.Width("OUT") : x + 2 * g, _tlRulerY0 + 1 * g, 0xFF66CCFF);
			};
			if (_tl.inT >= 0) bracket(_tl.inT, false);
			if (b > 0) bracket(b, true);
		}
		// playhead
		{
			const float x = X(_tlHead);
			p.Fill(x - 0.5F * g, _tlRulerY0, x + 0.5F * g, y1, ERROR_COLOR);
			dl->AddTriangleFilled({ x - 4 * g, _tlRulerY0 }, { x + 4 * g, _tlRulerY0 }, { x, _tlRulerY0 + 5 * g }, Col(ERROR_COLOR));
		}

		// --- the open drop-down (above its button; its rows come last so they are on top)
		if (_tlPop) {
			struct Opt
			{
				std::string           label;
				bool                  cur = false;
				std::function<void()> pick;
				std::function<void()> del;
				bool                  asking = false;
				bool                  header = false;
				bool                  keepOpen = false;
			};
			std::vector<Opt> opts;
			const auto head = [&](std::string s) { opts.push_back({ std::move(s), false, {}, {}, false, true }); };
			const auto item = [&](std::string s, std::function<void()> f, bool cur = false, bool keep = false) { opts.push_back({ std::move(s), cur, std::move(f), {}, false, false, keep }); };
			const auto rowName = [this](int tr) {
				if (TlIsZoom(tr)) return _tl.zooms.size() > 1 ? std::format("Zoom {}", tr - kTlZoom + 1) : std::string("Zoom");
				if (TlIsFocus(tr)) return _tl.focuses.size() > 1 ? std::format("Focus {}", tr - kTlFocus + 1) : std::string("Focus");
				return std::format("Camera {}", tr + 1);
			};
			if (_tlPop == kPopGameplay) {
				head("Gameplay under the cameras:");
				item("Live world (no take)", [this] { if (hookshot::WorldReplayStatus().state == 2) StopReplay(false); _tlUseTake = false; }, !_tlUseTake);
				for (int i = 0; i < static_cast<int>(_replayTakes.size()); ++i) {
					opts.push_back({ "Take: " + TlTakeName(_replayTakes[static_cast<std::size_t>(i)]), _tlUseTake && i == _replaySel,
						[this, i] { if (hookshot::WorldReplayStatus().state == 2) StopReplay(false); _tlUseTake = true, _replaySel = i; TlApplyAt(_tlHead, false); },
						[this, i] {
							if (_tlTakeDel == i && GetTickCount64() <= _tlTakeDelAsk + 3000) _tlTakeDel = -1, TlDeleteTake(i);
							else _tlTakeDel = i, _tlTakeDelAsk = GetTickCount64();
						},
						_tlTakeDel == i && now <= _tlTakeDelAsk + 3000 });
				}
				const std::string hk = FormatCombo(_cfg.s.hotkeys.Get(Action::RecordGameplay));
				item(st.state == 1 ? std::format("Stop recording gameplay ({})", hk) : std::format("Record new gameplay ({})", hk), [this] { ToggleGameplayRecording(); });
			} else if (_tlPop == kPopKey) {
				const int tr = _tlPopTrack, k = _tlPopKey;
				int* ease = nullptr;
				double kt = 0;
				if (auto* vk = TlValueTrack(tr)) { if (k >= 0 && k < static_cast<int>(vk->size())) ease = &(*vk)[static_cast<std::size_t>(k)].ease, kt = (*vk)[static_cast<std::size_t>(k)].t; }
				else if (tr >= 0 && tr < nCams && k >= 0 && k < static_cast<int>(_tl.cams[static_cast<std::size_t>(tr)].keys.size()))
					ease = &_tl.cams[static_cast<std::size_t>(tr)].keys[static_cast<std::size_t>(k)].ease, kt = _tl.cams[static_cast<std::size_t>(tr)].keys[static_cast<std::size_t>(k)].t;
				if (!ease) _tlPop = 0;
				else {
					head(std::format("{} key at {:.1f} s: move to the next key", rowName(tr), kt));
					for (int i = 0; i < 6; ++i) item(kTlEases[i], [this, tr, k, i] {
						TlSnap();
						_tlTrack = tr, _tlKey = k;
						if (int* e = TlSelEase()) *e = i;
					}, *ease == i);
					item("Go to this key", [this, tr, k] { TlGoToKey(tr, k); });
					if (TlIsFocus(tr)) {
						head("This key's focus:");
						const auto setMode = [this, tr, kt](int which) {
							SelectFocusTrack(which);  // (Target: picks what the + is on now)
							const double headWas = _tlHead;
							_tlHead = kt, _tlTrack = tr;
							TlAddKey();
							_tlHead = headWas;
						};
						item("Point: the + mark (where it is now)", [setMode] { setMode(0); });
						item("Link", [setMode] { setMode(1); });
						item("Target: what the + is on now", [setMode] { setMode(2); });
					}
					item(TlIsZoom(tr) ? "Set to the zoom as it is now" : TlIsFocus(tr) ? "Set to the focus as it is now" : "Set to the camera as it is now", [this, tr, kt] {
						const double headWas = _tlHead;
						_tlHead = kt, _tlTrack = tr;
						if (tr < kTlZoom) _tlCam = tr;
						TlAddKey();  // (a key within 0.05 s is replaced, its move type kept)
						_tlHead = headWas;
					});
					item("Delete key", [this, tr, k] { _tlTrack = tr, _tlKey = k; TlDeleteKey(); Notify("Key deleted"); });
				}
			} else if (_tlPop == kPopAddTrack) {
				head("Add a track:");
				item(std::format("Camera {} (another angle: its keys cut to it)", nCams + 1),
					[this] { TlAddCamera(); });
				if (true)
					item(_tl.zooms.empty() ? std::string("Zoom (focal length keys)") : std::format("Zoom {} (another zoom row: its keys take over from there)", _tl.zooms.size() + 1),
						[this] { TlSnap(); if (const int t = TlAddLane(false); t >= 0) _tlTrack = t, _tlKey = -1; });
				if (true)
					item(_tl.focuses.empty() ? std::string("Focus (Point, Link or Target keys)") : std::format("Focus {} (another focus row: its keys take over from there)", _tl.focuses.size() + 1),
						[this] { TlSnap(); if (const int t = TlAddLane(true); t >= 0) _tlTrack = t, _tlKey = -1; });
			} else if (_tlPop == kPopExport) {
				head(std::format("Records {:.1f} s to {:.1f} s as a video ({})", TlRangeStart(), TlRangeEnd(), _tl.outT > 0 || _tl.inT > 0 ? "your In / Out range" : "the whole shot: I / O set a range"));
				item("Export at 30 fps", [this] { _recFps = 30; TlExport(); });
				item("Export at 60 fps", [this] { _recFps = 60; TlExport(); });
				head("Saves to " + [this] { const auto u = _cfg.OutputDir().u8string(); return std::string(u.begin(), u.end()); }());
				item("Open the video folder", [this] {
					std::error_code ec;
					std::filesystem::create_directories(_cfg.OutputDir(), ec);
					ShellExecuteW(nullptr, L"open", _cfg.OutputDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
				});
			} else if (_tlPop == kPopMore) {
				head("When it reaches the end:");
				static const char* const kEnds[3]{ "Stop", "Loop", "Ping-pong (live world only)" };
				for (int i = 0; i < 3; ++i) item(kEnds[i], [this, i] { _tlEnd = i; }, _tlEnd == i, true);
				head("Wait before moving:");
				for (const double d : { 0.0, 1.0, 2.0, 3.0, 5.0 })
					item(d == 0 ? std::string("No wait") : std::format("{:g} s", d), [this, d] { _tlDelay = d; }, std::abs(_tlDelay - d) < 0.01, true);
				head("While playing:");
				item("Keep the menus up", [this] { _camPathHideUi = false; }, !_camPathHideUi, true);
				item("Hide the menus", [this] { _camPathHideUi = true; }, _camPathHideUi, true);
				head("Save for later:");
				item("Save this timeline", [this] { TlSaveFile(); });
				TlRefreshFiles();
				for (int i = 0; i < static_cast<int>(_tlFiles.size()) && i < 12; ++i) {
					const auto u = _tlFiles[static_cast<std::size_t>(i)].stem().u8string();
					const auto f = _tlFiles[static_cast<std::size_t>(i)];
					opts.push_back({ "Load: " + std::string(u.begin(), u.end()), false, [this, f] { TlLoadFile(f); },
						[this, i] {
							if (_tlFileDel == i && GetTickCount64() <= _tlFileDelAsk + 3000) _tlFileDel = -1, TlDeleteFile(i);
							else _tlFileDel = i, _tlFileDelAsk = GetTickCount64();
						},
						_tlFileDel == i && now <= _tlFileDelAsk + 3000 });
				}
				head("Clean up:");
				if (_tl.inT >= 0 || _tl.outT >= 0) item("Clear the In / Out range", [this] { TlSnap(); _tl.inT = _tl.outT = -1; });
				opts.push_back({ now <= _tlClearAsk + 3000 ? "Click again to clear everything" : "Clear the whole timeline", false, [this] {
					if (GetTickCount64() > _tlClearAsk + 3000) { _tlClearAsk = GetTickCount64(); return; }
					_tlClearAsk = 0;
					TlSnap();
					_tl = TimelineData{}, _tlHead = 0, _tlCam = _tlTrack = 0, _tlKey = -1;
					Notify("Timeline cleared (Ctrl+Z brings it back)");
				}, {}, now <= _tlClearAsk + 3000, false, true });
			} else if (_tlPop == kPopSpot) {
				const int tr = _tlPopTrack;
				const double t = _tlPopT;
				head(std::format("At {:.1f} s:", t));
				if (tr != -2) item(std::format("Add a {} key here", rowName(tr)), [this, tr, t] {
					_tlHead = t, _tlTrack = tr, _tlKey = -1;
					if (tr < kTlZoom) _tlCam = tr;
					TlAddKey();
				});
				item("Move the playhead here", [this, t] { TlApplyAt(t, false); });
				item("Set the In point here", [this, t] { const double hw = _tlHead; _tlHead = t; TlSetRange(false, false); _tlHead = hw; });
				item("Set the Out point here", [this, t] { const double hw = _tlHead; _tlHead = t; TlSetRange(true, false); _tlHead = hw; });
			} else if (_tlPop == kPopRow) {
				const int tr = _tlPopTrack;
				if (tr == -2) _tlPop = kPopGameplay, RefreshReplayTakes();  // (drawn next frame)
				else {
					head(rowName(tr) + ":");
					item("Add a key at the playhead", [this, tr] { _tlTrack = tr, _tlKey = -1; if (tr < kTlZoom) _tlCam = tr; TlAddKey(); });
					if (TlIsFocus(tr)) {
						head("Focus follows (keys remember it):");
						const auto names = FocusTrackOptions();
						const int  fi = FocusTrackIndex();
						for (int i = 0; i < static_cast<int>(names.size()); ++i)
							item(i == 0 ? std::string("Point: the + mark") : i == 1 ? std::string("Link") : i == 2 && fi == 2 ? names[2] + " (click to pick again)" : std::string("Target: what the + is on now"),
								[this, i] { SelectFocusTrack(i); }, i == fi);
					}
					item("Clear its keys", [this, tr] {
						TlSnap();
						if (auto* vk = TlValueTrack(tr)) vk->clear();
						else if (tr >= 0 && tr < static_cast<int>(_tl.cams.size())) _tl.cams[static_cast<std::size_t>(tr)].keys.clear();
						_tlKey = -1;
					});
					if (tr < kTlZoom) {
						if (nCams > 1) opts.push_back({ _tlDelCam == tr && now <= _tlDelAsk + 3000 ? "Click again to delete this camera" : "Delete this camera", false, [this, tr] {
							if (_tlDelCam == tr && GetTickCount64() <= _tlDelAsk + 3000) _tlDelCam = -1, TlDeleteCamera(tr);
							else _tlDelCam = tr, _tlDelAsk = GetTickCount64();
						}, {}, _tlDelCam == tr && now <= _tlDelAsk + 3000, false, true });
					} else {
						item("Remove this track", [this, tr] {
							TlSnap();
							auto& lanes = TlIsZoom(tr) ? _tl.zooms : _tl.focuses;
							const int li = tr - (TlIsZoom(tr) ? kTlZoom : kTlFocus);
							if (li >= 0 && li < static_cast<int>(lanes.size())) lanes.erase(lanes.begin() + li);
							_tlTrack = 0, _tlKey = -1;
						});
					}
				}
			}
			if (_tlPop) {
				float pw = 0;
				for (const auto& o : opts) pw = std::max(pw, p.Width(o.label) + (o.del ? p.Width("delete?") + 16 * g : 0.0F));
				pw += 22 * g;
				const float ih = 15 * g;
				float px0 = std::min(_tlPopAt[0], w - pw - 4 * g), py1 = _tlPopAt[1] - 2 * g, py0 = py1 - ih * static_cast<float>(opts.size());
				if (py0 < 4 * g) py1 += 4 * g - py0, py0 = 4 * g;
				px0 = std::max(px0, 4 * g);
				p.Fill(px0, py0, px0 + pw, py1, POPUP_BG);
				for (std::size_t i = 0; i < opts.size(); ++i) {
					const auto& o = opts[i];
					const float iy = py0 + ih * static_cast<float>(i);
					if (o.header) { p.Text(o.label, px0 + 6 * g, iy + 2 * g, LABEL_COLOR); continue; }
					const bool hov = mx >= px0 && mx < px0 + pw && my >= iy && my < iy + ih;
					if (hov) p.Fill(px0, iy, px0 + pw, iy + ih, HOVER_FILL);
					if (o.cur) p.Text(">", px0 + 6 * g, iy + 2 * g, ACCENT);
					p.Text(o.label, px0 + 16 * g, iy + 2 * g, o.asking ? ERROR_COLOR : o.cur ? ACCENT : VALUE_COLOR);
					_tlCtl.push_back({ { px0, iy, px0 + pw, iy + ih }, [this, f = o.pick, keep = o.keepOpen](int b) {
						if (b != 0) return;
						const int was = _tlPop;
						if (f) f();
						if (!keep && _tlPop == was) _tlPop = 0;
					} });
					if (o.del) {
						const std::string xs = o.asking ? "delete?" : "x";
						const float xx1 = px0 + pw - 4 * g, xx0 = xx1 - p.Width(xs) - 8 * g;
						const bool  xh = mx >= xx0 && mx < xx1 && my >= iy && my < iy + ih;
						p.Text(xs, xx0 + 4 * g, iy + 2 * g, o.asking ? ERROR_COLOR : xh ? ACCENT : HINT_COLOR);
						_tlCtl.push_back({ { xx0, iy, xx1, iy + ih }, [f = o.del](int b) { if (b == 0) f(); } });
					}
				}
				_tlPopRect = { px0, py0, px0 + pw, py1 };
			}
		}
		if (!_tlPop) _tlPopRect = {};

		// --- drags (polled: the button may be let go outside the strip)
		if (_tlDrag) {
			if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
				if (_tlDrag == 2) TlSortKeys(_tlDragCam);
				_tlDrag = 0, _tlLenHold = 0;
			} else {
				double t = std::clamp(static_cast<double>((mx - _tlDragDx - _tlTrackX0) / std::max(1.0F, _tlTrackX1 - _tlTrackX0)) * len, 0.0, len);
				const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
				if (shift) {  // snap to the nearest key (playhead) or to the playhead (a key)
					double best = 8.0 * g;
					const auto snap = [&](double ct) { const float d = std::abs(X(ct) - X(t)); if (d < best) best = d, t = ct; };
					if (_tlDrag == 1) for (const auto& [tr, k] : allKeyTimes()) snap(keyTime(tr, k));
					else snap(_tlHead);
				}
				if (_tlDrag == 1) {
					const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
					if (std::abs(t - _tlHead) > 1e-3 || ctrl) TlApplyAt(t, ctrl);
				} else if (_tlDrag == 2) {
					double* kt = nullptr;
					if (auto* vk = TlValueTrack(_tlDragCam)) { if (_tlDragIdx >= 0 && _tlDragIdx < static_cast<int>(vk->size())) kt = &(*vk)[static_cast<std::size_t>(_tlDragIdx)].t; }
					else if (_tlDragCam >= 0 && _tlDragCam < nCams) {
						auto& keys = _tl.cams[static_cast<std::size_t>(_tlDragCam)].keys;
						if (_tlDragIdx >= 0 && _tlDragIdx < static_cast<int>(keys.size())) kt = &keys[static_cast<std::size_t>(_tlDragIdx)].t;
					}
					if (kt && std::abs(*kt - t) > 1e-3 && (_tlDragMoved || std::abs(mx - _tlDragDx - X(*kt)) > 3 * g)) {
						if (!_tlDragMoved) TlSnap();  // (one undo step for the whole drag; _tl itself is not touched by it)
						*kt = t, _tlDragMoved = true;
					}
				}
			}
		}
	}

	bool Photomode::TimelineMouse(const MouseEvent& e, float mx, float my)
	{
		const bool inPop = _tlPop && mx >= _tlPopRect[0] && mx < _tlPopRect[2] && my >= _tlPopRect[1] && my < _tlPopRect[3];
		if (!In(_tlRect, mx, my) && !inPop) {
			if (_tlPop && (e.type == MouseEv::LeftDown || e.type == MouseEv::RightDown)) _tlPop = 0;
			return false;
		}
		const int b = e.type == MouseEv::LeftDown ? 0 : e.type == MouseEv::RightDown ? 1 : e.type == MouseEv::MiddleDown ? 2 : e.type == MouseEv::Wheel ? (e.wheel > 0 ? 3 : 4) : -1;
		if (b < 0) return true;
		if ((b == 3 || b == 4) && !inPop && my >= _tlRowsY0 + _tlRowH && my < _tlRowsYEnd) {  // the wheel over the track rows scrolls them
			_tlScroll += b == 3 ? -1 : 1;
			return true;
		}
		// buttons, row icons and drop-down rows (last drawn = on top)
		for (auto it = _tlCtl.rbegin(); it != _tlCtl.rend(); ++it) {
			const auto& r = it->r;
			if (mx >= r[0] && mx < r[2] && my >= r[1] && my < r[3]) {
				const int before = _tlPop;
				auto fn = it->fn;  // (a copy: the call may change what the list holds)
				fn(b);
				if (!inPop && b <= 1 && _tlPop == before) _tlPop = 0;
				return true;
			}
		}
		if (inPop) return true;
		if (b <= 1) _tlPop = 0;
		const float g = Gui();
		const double len = TlLength();
		const int nCams = static_cast<int>(_tl.cams.size());
		const auto timeAt = [&](float x) { return std::clamp(static_cast<double>((x - _tlTrackX0) / std::max(1.0F, _tlTrackX1 - _tlTrackX0)) * len, 0.0, len); };
		int track = -1;  // -1 none, -2 gameplay
		for (const auto& [tr, ry] : _tlRowList)
			if (my >= ry && my < ry + _tlRowH) track = tr;
		const auto keyTimes = [&](int tr) {
			std::vector<double> ts;
			if (auto* vk = TlValueTrack(tr)) for (const auto& k : *vk) ts.push_back(k.t);
			else if (tr >= 0 && tr < nCams) for (const auto& k : _tl.cams[static_cast<std::size_t>(tr)].keys) ts.push_back(k.t);
			return ts;
		};
		const auto keyAt = [&](int tr) {
			const auto ts = keyTimes(tr);
			int best = -1;
			float bd = 6 * g;
			for (int k = 0; k < static_cast<int>(ts.size()); ++k) {
				const float x = _tlTrackX0 + static_cast<float>(ts[static_cast<std::size_t>(k)] / len) * (_tlTrackX1 - _tlTrackX0);
				if (std::abs(x - mx) < bd) bd = std::abs(x - mx), best = k;
			}
			return best;
		};
		if (b >= 3) return true;
		if (_tlPlaying) {  // a left click on the strip pauses it there (then picks / goes to what was clicked)
			if (b != 0) return true;
			TlStop(false);
		}
		const bool inLane = mx >= _tlTrackX0;
		if (b == 1) {  // right click: a key's menu, or what to do at that spot
			if (track == -1 || !inLane) {
				if (track == -2 && !inLane) _tlPop = kPopGameplay, _tlPopAt = { mx, my }, RefreshReplayTakes();
				return true;
			}
			if (track != -2)
				if (const int k = keyAt(track); k >= 0) {
					_tlTrack = track, _tlKey = k;
					if (track < kTlZoom) _tlCam = track;
					_tlPop = kPopKey, _tlPopTrack = track, _tlPopKey = k, _tlPopAt = { mx, my };
					return true;
				}
			_tlPop = kPopSpot, _tlPopTrack = track, _tlPopT = timeAt(mx), _tlPopAt = { mx, my };
			return true;
		}
		if (b == 2) {  // middle click: the key's next move type
			if (track >= 0)
				if (const int k = keyAt(track); k >= 0) {
					TlSnap();
					_tlTrack = track, _tlKey = k;
					if (int* ease = TlSelEase()) {
						*ease = (*ease + 1) % 6;
						Notify(std::format("Key: {}", kTlEases[*ease]));
					}
				}
			return true;
		}
		if (my >= _tlRulerY0 && my < _tlRowsY0) {  // ruler: the playhead (the camera follows only with Ctrl)
			_tlDrag = 1, _tlDragDx = 0;
			TlApplyAt(timeAt(mx), (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
			return true;
		}
		if (track == -2) {
			if (!inLane) _tlPop = kPopGameplay, _tlPopAt = { mx, my }, RefreshReplayTakes();
			else _tlDrag = 1, _tlDragDx = 0, TlApplyAt(timeAt(mx), (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
			return true;
		}
		if (track >= 0) {
			if (_tlTrack != track) _tlKey = -1;
			_tlTrack = track;
			if (track < kTlZoom) _tlCam = track;
			if (!inLane) return true;  // the row's name: just picked
			if (const int k = keyAt(track); k >= 0) {
				_tlKey = k;
				const auto tick = GetTickCount64();
				if (_tlClickTrack == track && _tlClickKey == k && tick - _tlClickMs < 400) {  // double-click: go there
					_tlClickMs = 0;
					TlGoToKey(track, k);
					return true;
				}
				_tlClickMs = tick, _tlClickTrack = track, _tlClickKey = k;
				const double kt = keyTimes(track)[static_cast<std::size_t>(k)];
				_tlLenHold = len;
				_tlDrag = 2, _tlDragCam = track, _tlDragIdx = k, _tlDragMoved = false;
				_tlDragDx = mx - (_tlTrackX0 + static_cast<float>(kt / len) * (_tlTrackX1 - _tlTrackX0));
				return true;
			}
			_tlKey = -1;
			_tlDrag = 1, _tlDragDx = 0;  // an empty spot: the playhead goes there
			TlApplyAt(timeAt(mx), (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
		}
		return true;
	}

	// The pick-a-value list of the mod: opens upward from its control, the current value in the accent colour.
	void Photomode::DrawPopup(ImDrawList* dl, float w, float h)
	{
		const float   g = Gui();
		const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };
		const float   panelTop = h - PanelH() * g;
		auto          cells = PageCells();
		if (_openCell >= static_cast<int>(cells.size())) {
			_openCell = -1;
			return;
		}
		const auto& c = *cells[static_cast<std::size_t>(_openCell)];
		const auto  opts = c.options();
		const int   rows = std::min(static_cast<int>(opts.size()), POPUP_MAX_ROWS);
		_openScroll = std::clamp(_openScroll, 0, std::max(0, static_cast<int>(opts.size()) - rows));
		const float ph = static_cast<float>(rows) * POPUP_ITEM_H * g + 2 * g;
		const float left = PageCount() > 1 ? 28 * g : 0.0F;
		const float right = PageCount() > 1 ? w - 28 * g : w;
		const auto  n = static_cast<float>(cells.size());
		float cx0, cx1;
		CellSpan(_openCell, static_cast<int>(n), w, left, right, g, cx0, cx1);
		float       pw = std::max(cx1 - cx0, POPUP_MIN_W * g);
		for (const auto& o : opts) pw = std::max(pw, p.Width(o) + 14 * g);
		const float px = std::max(0.0F, std::min(cx0, w - pw));
		const float py1 = panelTop - 2 * g, py0 = py1 - ph;
		float       mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _mouseX;
			my = _mouseY;
		}

		p.Fill(px, py0, px + pw, py1, POPUP_BG);
		p.Fill(px, py0, px + pw, py0 + g, BORDER);
		p.Fill(px, py1 - g, px + pw, py1, BORDER);
		for (int r = 0; r < rows; ++r) {
			const int   oi = _openScroll + r;
			const float iy = py0 + g + static_cast<float>(r) * POPUP_ITEM_H * g;
			const bool  cur = oi == c.index();
			const bool  hov = _keyRow >= 0 ? oi == _openHover : mx >= px && mx < px + pw && my >= iy && my < iy + POPUP_ITEM_H * g;
			if (hov) p.Fill(px, iy, px + pw, iy + POPUP_ITEM_H * g, HOVER_FILL);
			else if (cur) p.Fill(px, iy, px + pw, iy + POPUP_ITEM_H * g, SELECT_FILL);
			p.Text(opts[static_cast<std::size_t>(oi)], px + 6 * g, iy - 0.5F * g, cur ? ACCENT : VALUE_COLOR);
		}
		if (_openScroll > 0) p.Fill(px + pw - 4 * g, py0 + 2 * g, px + pw - 2 * g, py0 + 4 * g, VALUE_COLOR);
		if (_openScroll + rows < static_cast<int>(opts.size())) p.Fill(px + pw - 4 * g, py1 - 4 * g, px + pw - 2 * g, py1 - 2 * g, VALUE_COLOR);
		_popup[0] = px;
		_popup[1] = py0;
		_popup[2] = px + pw;
		_popup[3] = py1;
	}

	void Photomode::LoadOverlayFont()
	{
		auto& io = ImGui::GetIO();
		if (io.Fonts->Fonts.Size > 0) return;
		wchar_t win[MAX_PATH]{};
		if (GetWindowsDirectoryW(win, MAX_PATH)) {
			for (const wchar_t* name : { L"Fonts\\segoeui.ttf", L"Fonts\\tahoma.ttf", L"Fonts\\arial.ttf" }) {
				const auto path = std::filesystem::path(win) / name;
				std::error_code ec;
				if (!std::filesystem::exists(path, ec)) continue;
				const auto u8 = path.u8string();
				if (io.Fonts->AddFontFromFileTTF(std::string(u8.begin(), u8.end()).c_str(), 40.0F)) {  // (baked big: it is drawn at any size)
					io.FontGlobalScale = 14.0F / 40.0F;  // plain ImGui text (the keys box, the pointer label) stays a normal small size
					return;
				}
			}
		}
		io.Fonts->AddFontDefault();  // no system font: ImGui's own
	}

	// Top centre while the blur's shader is still being made (from the moment photomode is attached): a turning ring, how long
	// is left and a bar; "Blur ready" for a few seconds after. the user 2026-11-28: "a loading icon or something to show how long
	// until blur activates? blur never seemed to load this time around".
	void Photomode::DrawBlurLoading(ImDrawList* dl, float w, float, double now)
	{
		const vk::BlurLoad b = vk::GetBlurLoad();
		if (b.state == 0) return;
		const float   g = Gui();
		const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };
		std::string   text;
		if (b.state == 1) text = "Blur: waiting for the game to finish loading";
		else if (b.state == 2) {
			const int s = static_cast<int>(std::ceil(b.left));
			text = std::format("Blur loading: about {}{} left", s >= 60 ? std::format("{} min {:02} s", s / 60, s % 60) : std::format("{} s", s),
				b.measured ? "" : " (first time: a guess)");
		} else text = "Blur ready";
		const float a = b.state == 3 ? static_cast<float>(std::clamp(4.0 - b.elapsed, 0.0, 1.0)) : 1.0F;
		const float tw = p.Width(text), r = 5 * g, gap = 6 * g;
		const float x0 = (w - tw - 2 * r - gap) / 2, y = 10 * g, cy = y + p.size / 2;
		p.Fill(x0 - 8 * g, y - 5 * g, x0 + 2 * r + gap + tw + 8 * g, y + p.size + (b.state == 2 ? 9 : 5) * g, BG, 0.75F * a);
		if (b.state == 3) dl->AddCircleFilled({ x0 + r, cy }, r * 0.7F, Col(METER_OK, a));
		else {
			const float t = static_cast<float>(now * 5.0);  // (a turning arc)
			dl->PathArcTo({ x0 + r, cy }, r, t, t + 4.4F, 16);
			dl->PathStroke(Col(ACCENT, a), 0, 1.6F * g);
		}
		p.Text(text, x0 + 2 * r + gap, y, VALUE_COLOR, true, a);
		if (b.state == 2) {
			const float bx0 = x0 + 2 * r + gap, bx1 = bx0 + tw, by = y + p.size + 3 * g;
			p.Fill(bx0, by, bx1, by + 2 * g, METER_TRACK, 0.5F);
			p.Fill(bx0, by, bx0 + (bx1 - bx0) * b.fraction, by + 2 * g, ACCENT);
		}
	}

	void Photomode::DrawTakeName(ImDrawList* dl, float w, float h, double now)
	{
		const float   g = Gui();
		const Painter big{ dl, g, FONT * g * 1.6F, ImGui::GetFont() };
		const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };
		std::string name;
		{
			std::scoped_lock l(_durTypeLock);
			name = _takeNameStr;
		}
		const std::string title = "NAME THIS TAKE";
		const std::string field = name + (std::fmod(now, 1.0) < 0.55 ? "_" : " ");
		const std::string hint = "Enter: save with this name    Esc: skip (named by date and time)";
		const float bw = std::max({ 420 * g, big.Width(field) + 60 * g, p.Width(hint) + 60 * g });
		const float bh = 150 * g;
		const float x0 = (w - bw) / 2, y0 = (h - bh) / 2;
		p.Fill(x0, y0, x0 + bw, y0 + bh, BG, 0.92F);
		p.Fill(x0, y0, x0 + bw, y0 + 3 * g, ACCENT);
		p.Text(title, x0 + 24 * g, y0 + 18 * g, ACCENT, true);
		p.Fill(x0 + 24 * g, y0 + 54 * g, x0 + bw - 24 * g, y0 + 96 * g, METER_TRACK, 0.6F);
		big.Text(name.empty() && std::fmod(now, 1.0) >= 0.55 ? std::string(" ") : field, x0 + 34 * g, y0 + 62 * g, VALUE_COLOR, true);
		p.Text(hint, x0 + 24 * g, y0 + 112 * g, LABEL_COLOR, true, 0.85F);
	}

	void Photomode::DrawToasts(ImDrawList* dl, float w, float h, double now)
	{
		std::scoped_lock l(_toastLock);
		std::erase_if(_toasts, [now](const Toast& t) { return t.until < now; });
		if (_toasts.empty()) return;
		const float   g = Gui();
		const Painter p{ dl, g, FONT * g * 1.25F, ImGui::GetFont() };
		// like Minecraft's action-bar message: centred above the readout / panel, fading out
		float y = h - (_cameraOn && _panelOpen ? PanelH() + 30 : 44) * g;
		for (auto it = _toasts.rbegin(); it != _toasts.rend(); ++it) {
			const float a = static_cast<float>(std::clamp((it->until - now) / 0.5, 0.0, 1.0));
			p.Centered(it->text, w / 2, y, it->error ? ERROR_COLOR : VALUE_COLOR, true, a);
			y -= 11 * g;
		}
	}
}
