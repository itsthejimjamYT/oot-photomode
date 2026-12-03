#pragma once
// The camera: a port of the Realistic Digital Camera mod's model (same option tables, lenses, exposure
// formula, P/A/S/M auto-exposure and meter target), plus what a game-wide tool adds: depth of field by
// aperture sampling, shutter sub-frames and framing crops. Pure logic, unit-tested.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pm::cam
{
	// ---- option tables (third stops, as on a real body) ------------------------------------
	inline constexpr std::array<double, 25> kFStops{ 1.4, 1.6, 1.8, 2.0, 2.2, 2.5, 2.8, 3.2, 3.5, 4.0, 4.5, 5.0, 5.6, 6.3, 7.1, 8.0, 9.0,
		10.0, 11.0, 13.0, 14.0, 16.0, 18.0, 20.0, 22.0 };
	inline constexpr std::array<double, 55> kShutters{ 1 / 8000.0, 1 / 6400.0, 1 / 5000.0, 1 / 4000.0, 1 / 3200.0, 1 / 2500.0, 1 / 2000.0,
		1 / 1600.0, 1 / 1250.0, 1 / 1000.0, 1 / 800.0, 1 / 640.0, 1 / 500.0, 1 / 400.0, 1 / 320.0, 1 / 250.0, 1 / 200.0, 1 / 160.0, 1 / 125.0,
		1 / 100.0, 1 / 80.0, 1 / 60.0, 1 / 50.0, 1 / 40.0, 1 / 30.0, 1 / 25.0, 1 / 20.0, 1 / 15.0, 1 / 13.0, 1 / 10.0, 1 / 8.0, 1 / 6.0,
		1 / 5.0, 1 / 4.0, 1 / 3.0, 0.4, 0.5, 0.6, 0.8, 1.0, 1.3, 1.6, 2.0, 2.5, 3.0, 4.0, 5.0, 6.0, 8.0, 10.0, 13.0, 15.0, 20.0, 25.0, 30.0 };
	inline constexpr std::array<int, 29> kIsos{ 50, 100, 125, 160, 200, 250, 320, 400, 500, 640, 800, 1000, 1250, 1600, 2000, 2500, 3200, 4000,
		5000, 6400, 8000, 10000, 12800, 16000, 20000, 25600, 32000, 40000, 51200 };
	inline constexpr std::array<int, 16> kWbKelvin{ 2500, 2900, 3200, 3600, 4000, 4400, 4800, 5200, 5500, 5900, 6300, 6800, 7300, 8000, 9000,
		10000 };
	inline constexpr double kEvStep = 1.0 / 3.0;
	inline constexpr double kEvLimit = 5.0;
	inline constexpr int    kEvCount = 31;  // -5.0 .. +5.0 EV

	inline constexpr int kApertureBase = 6;  // f/2.8
	inline constexpr int kShutterBase = 9;   // 1/1000: with f/2.8 and ISO 100 the game image is unchanged
	inline constexpr int kIsoBase = 1;       // 100
	inline constexpr int kEvBase = 15;       // 0.0 EV
	inline constexpr int kWbBase = 8;        // 5500 K

	struct Lens
	{
		std::string_view label;
		int              minMm, maxMm;
		double           fShort, fLong;  // widest aperture at the short / long end
	};
	// The mod's Creative Camera: one unrestricted 14-600 mm zoom, every aperture at every focal length
	// (user decision 2026-11-08: no separate lenses). The table stays so lenses could come back later.
	inline constexpr std::array<Lens, 1> kLenses{ {
		{ "14-600mm", 14, 600, 1.4, 1.4 },
	} };

	struct NdFilter { std::string_view label; double stops; };
	inline constexpr std::array<NdFilter, 4> kNd{ { { "Off", 0 }, { "ND8", 3 }, { "ND64", 6 }, { "ND1000", 10 } } };

	struct Aspect { std::string_view label; int w, h; };  // w = 0: native (no crop)
	inline constexpr std::array<Aspect, 13> kAspects{ { { "Native", 0, 0 }, { "2.39:1", 239, 100 }, { "21:9", 21, 9 }, { "1.85:1", 185, 100 },
		{ "16:9", 16, 9 }, { "3:2", 3, 2 }, { "4:3", 4, 3 }, { "5:4", 5, 4 }, { "1:1", 1, 1 }, { "4:5", 4, 5 }, { "3:4", 3, 4 }, { "2:3", 2, 3 },
		{ "9:16", 9, 16 } } };
	inline constexpr int kAspectBase = 5;  // 3:2, the mod's default

	inline constexpr std::array<std::string_view, 4> kModes{ "P", "A", "S", "M" };
	inline constexpr std::array<std::string_view, 3> kMetering{ "Matrix", "Center", "Spot" };
	inline constexpr std::array<std::string_view, 6> kGrids{ "Off", "Thirds", "Phi", "Center", "Diagonal", "Grid 4x4" };
	inline constexpr std::array<std::string_view, 3> kHistogramModes{ "Off", "RGB", "Luma" };
	inline constexpr std::array<std::string_view, 4> kAnchors{ "Top Right", "Top Left", "Btm Right", "Btm Left" };
	inline constexpr std::array<double, 4>           kOpacity{ 1.0, 0.75, 0.5, 0.25 };
	// Manual focus distances in metres; 0 = infinity.
	inline constexpr std::array<double, 17> kFocusM{ 0.3, 0.5, 0.7, 1.0, 1.5, 2.0, 3.0, 4.0, 5.0, 7.0, 10.0, 15.0, 20.0, 30.0, 50.0, 100.0, 0.0 };
	inline constexpr std::array<int, 8>     kSubframes{ 0, 4, 8, 16, 32, 64, 128, 256 };  // 0 = auto
	inline constexpr std::array<int, 4>     kBokehSamples{ 16, 32, 64, 128 };

	enum class Mode { P, A, S, M };

	struct State
	{
		// exposure
		int  mode = 3;  // Mode::M
		int  aperture = kApertureBase;
		int  shutter = kShutterBase;
		bool autoIso = false;
		int  iso = kIsoBase;
		int  ev = kEvBase;
		int  wb = kWbBase;
		int  nd = 0;
		int  sceneLight = 0;  // index into kSceneLight
		// lens
		int    lens = 0;
		double focalMm = 50.0;
		int    sensor = 0;      // index into pm::SensorFormats()
		int    focus = 6;       // kFocusM index (3 m)
		bool   dof = true;
		int    bokeh = 1;       // kBokehSamples index
		// frame / capture
		int  aspect = kAspectBase;
		bool shutterBlur = true;
		int  subframes = 0;     // kSubframes index
		int  settle = 2;
		int  cleanShot = 2;     // CleanShot.h kCleanShotFrames index (Off, 8, 16, 32, 64): frames averaged with time frozen
		bool hideHud = true;
		// display
		int  grid = 1;
		int  histogram = 1;
		bool meter = true;
		int  metering = 1;
		int  anchor = 0;
		int  opacity = 0;
		// focus point on screen (0..1, top-left origin)
		float focusU = 0.5F, focusV = 0.5F;
	};

	[[nodiscard]] const Lens& LensOf(const State& s);
	[[nodiscard]] double      WidestApertureAt(const Lens& l, double focalMm);
	[[nodiscard]] int         WidestApertureIndex(const Lens& l, double focalMm);  // smallest usable kFStops index
	[[nodiscard]] std::vector<double> FocalStops(const Lens& l);                    // zoom positions within the lens
	[[nodiscard]] double              ClampFocal(const Lens& l, double focalMm);

	[[nodiscard]] double FNumber(const State& s);  // aperture, limited by the lens at its current focal length
	[[nodiscard]] inline double ShutterSeconds(const State& s) { return kShutters[static_cast<std::size_t>(s.shutter)]; }
	[[nodiscard]] inline int    Iso(const State& s) { return kIsos[static_cast<std::size_t>(s.iso)]; }
	[[nodiscard]] inline double EvComp(const State& s) { return -kEvLimit + s.ev * kEvStep; }
	// How much light the scene would really have, in stops below full daylight (the game shows every scene at a playable
	// brightness). From the usual exposure value table at ISO 100: sunny 15, overcast 12, sunset 10, dusk 7, lit night
	// street 4, full moon -2. ESTIMATE: which of these a game scene is, is the user's call.
	struct SceneLight { std::string_view label; double stops; };
	inline constexpr std::array<SceneLight, 7> kSceneLight{ { { "Auto", 0 }, { "Daylight", 0 }, { "Overcast -3", 3 }, { "Sunset -5", 5 }, { "Dusk -8", 8 }, { "Night -11", 11 }, { "Moonlight -17", 17 } } };
	// Auto: from the game's own clock where photomode can read it, as the camera mod does (ExposureParams.sceneLight):
	// light = 0.03 + 0.97 * daylight + 0.10 * (1 - daylight), so deep night is 0.13 of daylight (about 3 stops down).
	// daylight 0..1 from the hour. ESTIMATE: the hours it fades over (seen in Hookshot: 18:58 an orange sunset, 19:53 purple
	// dusk with stars; dawn assumed the mirror image).
	inline constexpr double kNightStops = 6.0;
	[[nodiscard]] inline double DaylightAt(double hour)
	{
		const auto ss = [](double a, double b, double x) { const double t = std::clamp((x - a) / (b - a), 0.0, 1.0); return t * t * (3 - 2 * t); };
		return ss(5.0, 6.5, hour) * (1.0 - ss(18.5, 20.0, hour));
	}
	[[nodiscard]] inline double AutoSceneStops(double hour)
	{
		const double d = DaylightAt(hour);
		// (the mod's 0.13 at night was only "a little under" for the user: night is kNightStops down. ESTIMATE, his call: "night should be DARK")
		return -std::log2(d + (1.0 - d) * std::pow(2.0, -kNightStops));
	}
	[[nodiscard]] inline double SceneStops(const State& s) { return kSceneLight[static_cast<std::size_t>(s.sceneLight)].stops; }
	[[nodiscard]] inline double NdStops(const State& s) { return kNd[static_cast<std::size_t>(s.nd)].stops; }
	[[nodiscard]] inline int    WbKelvin(const State& s) { return kWbKelvin[static_cast<std::size_t>(s.wb)]; }

	[[nodiscard]] std::string FLabel(double fNumber);      // "2.8", "4", "22"
	[[nodiscard]] std::string ShutterLabel(double seconds);  // "1/125", "0.4\"", "2\""
	[[nodiscard]] std::string EvLabel(double ev);            // "0.0 EV", "+1.3 EV"
	[[nodiscard]] std::string FocusLabel(double metres);     // "3 m", "inf"

	// Brightness multiplier for the (already tone-mapped) game image. Baseline f/2.8 . 1/1000 . ISO 100 = 1.0.
	// Same weights and soft shoulder as the mod (gentler than 1:1 stops, so the game stays readable).
	[[nodiscard]] double ExposureMultiplier(double fNumber, double shutterS, int iso, double evComp, double ndStops);
	[[nodiscard]] double ExposureMultiplier(const State& s);
	// Grain amount 0..1 (onset ISO 1600, full 4 stops later) and white-balance shift (-0.22 cool .. +0.22 warm).
	[[nodiscard]] double GrainAmount(int iso);
	[[nodiscard]] double WhiteBalanceShift(int kelvin);

	// Meter reading in stops from mean display luma (0 = correct; the mod's 0.45 target).
	[[nodiscard]] double MeterStops(double meanLuma);
	// One auto-exposure nudge for P/A/S and Auto ISO, by a third stop. Returns true if something moved.
	bool AutoExposeStep(State& s, double meterStops);
	[[nodiscard]] inline bool ApertureAuto(const State& s) { return s.mode == 0 || s.mode == 2; }  // P, S
	[[nodiscard]] inline bool ShutterAuto(const State& s) { return s.mode == 0 || s.mode == 1; }   // P, A

	// How many frames to average for one photo.
	//  canStep: the adapter can freeze and step game time (exact sub-frames across the shutter interval).
	//  otherwise live frames are averaged in real time, so the count follows the frame rate.
	[[nodiscard]] int SubframeCount(const State& s, bool canStep, double fps, bool dofActive);

	struct Rect { int x, y, w, h; };
	// Centred crop of a w x h frame to the chosen aspect (the black-bar area is outside it).
	[[nodiscard]] Rect CropRect(int w, int h, int aspectIndex);

	// ---- depth of field by aperture sampling ----------------------------------------------
	// World convention (adapter API): Z up, yaw in degrees from +X towards +Y, pitch in degrees, up positive.
	struct Vec3 { double x = 0, y = 0, z = 0; };
	struct Pose { Vec3 pos; double pitch = 0, yaw = 0, roll = 0; };

	Vec3 Forward(const Pose& p);
	Vec3 Right(const Pose& p);
	Vec3 Up(const Pose& p);

	// Camera k of n spread over the lens opening (Vogel disk), re-aimed at the focus point, so everything at
	// the focus distance stays put and everything else smears by the real circle of confusion.
	[[nodiscard]] Pose ApertureSample(const Pose& base, int k, int n, double apertureDiameterUnits, double focusDistanceUnits);
	// Aperture diameter in world units: focal / f-number (mm) -> metres -> units.
	[[nodiscard]] double ApertureDiameterUnits(double focalMm, double fNumber, double unitsPerMeter);
	// Tangent-plane image coordinates of a world point seen from a pose (for tests / focus checks).
	[[nodiscard]] std::array<double, 2> Project(const Pose& p, const Vec3& point);
}
