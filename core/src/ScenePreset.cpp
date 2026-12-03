#include "Log.h"
#include "Photomode.h"
#include "ScenePreset.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <sstream>

namespace pm
{
	using scene::GetNum;
	using scene::KV;
	using scene::Set;
	using scene::SetNum;

	std::filesystem::path Photomode::SceneDir() const
	{
		return _dllDir / L"scenes" / std::filesystem::path(ExeKey());
	}

	std::vector<std::filesystem::path> Photomode::SavedScenes() const
	{
		std::vector<std::filesystem::path> v;
		std::error_code                    ec;
		for (const auto& e : std::filesystem::directory_iterator(SceneDir(), ec))
			if (e.path().extension() == L".pmscene") v.push_back(e.path());
		std::sort(v.begin(), v.end());
		return v;
	}

	namespace
	{
		// camera cells that belong to the shot (not the program's own display / set-up / key pages)
		bool InScene(const std::string& tab) { return tab != "Display" && tab != "Advanced Settings" && tab != "Hotkeys" && tab != "Keys" && tab != "Lights" && tab != "Save State"; }
	}

	void Photomode::SaveScene()
	{
		scene::Scene sc;
		sc.game = ExeKey();
		for (const auto& t : _tabs) {
			if (!InScene(t.name)) continue;
			for (const auto& c : t.cells) {
				if (c.key.empty()) continue;
				const auto opts = c.options();
				if (opts.empty()) continue;
				Set(sc.camera, c.key, opts[static_cast<std::size_t>(std::clamp(c.index(), 0, static_cast<int>(opts.size()) - 1))]);  // (a key seen twice, like Blur, is stored once)
			}
		}
		sc.camera.emplace_back("focus_point", std::format("{:.4f},{:.4f}", _cs.focusU, _cs.focusV));
		for (const auto& s : _sLights) {
			KV k;
			SetNum(k, "type", s.l.type);
			for (int i = 0; i < 3; ++i) SetNum(k, std::format("pos{}", i), s.l.position[i]);
			SetNum(k, "pitch", s.l.pitch);
			SetNum(k, "yaw", s.l.yaw);
			SetNum(k, "intensity", s.l.intensity);
			SetNum(k, "kelvin", s.l.kelvin);
			for (int i = 0; i < 3; ++i) SetNum(k, std::format("color{}", i), s.l.color[i]);
			SetNum(k, "width", s.l.width);
			SetNum(k, "height", s.l.height);
			SetNum(k, "cone", s.l.coneDeg);
			SetNum(k, "soft", s.l.softness);
			SetNum(k, "shadows", s.l.shadows);
			SetNum(k, "floorZ", s.l.floorZ);
			SetNum(k, "haze", s.l.haze);
			SetNum(k, "depth", s.l.depth);  // (props: the adapter's index of the copied object, valid in this game session)
			Set(k, "attach", s.attach);
			SetNum(k, "angle", s.angle);
			SetNum(k, "dist", s.distM);
			SetNum(k, "heightM", s.heightM);
			SetNum(k, "aim", s.aim ? 1 : 0);
			SetNum(k, "relYaw", s.relYaw);
			SetNum(k, "baseYaw", s.baseYaw);
			SetNum(k, "hue", s.hue);
			SetNum(k, "sat", s.sat);
			sc.items.push_back(std::move(k));
		}
		if (_adapter.CanPose() && (_poseIndex >= 0 || !_boneOffsets.empty() || !_morphs.empty())) {
			const bool hasBase = _poseIndex >= 0 && _poseIndex < static_cast<int>(_poseNames.size());
			Set(sc.pose, "base", hasBase ? _poseNames[static_cast<std::size_t>(_poseIndex)] : std::string("-"));
			SetNum(sc.pose, "pos", _posePos);
			SetNum(sc.pose, "target", _poseTarget);
			for (const auto& [bone, o] : _boneOffsets)
				if (o[0] != 0 || o[1] != 0 || o[2] != 0) Set(sc.pose, "bone." + bone, std::format("{} {} {}", o[0], o[1], o[2]));
			for (const auto& [m, w] : _morphs) Set(sc.pose, "morph." + m, std::format("{}", w));
		}

		std::error_code ec;
		std::filesystem::create_directories(SceneDir(), ec);
		std::string name;
		for (int i = 1; i < 1000 && name.empty(); ++i) {
			const auto n = std::format("scene_{:03}", i);
			if (!std::filesystem::exists(SceneDir() / (n + ".pmscene"), ec)) name = n;
		}
		if (name.empty()) {
			Notify("Too many saved scenes", true);
			return;
		}
		std::ofstream out(SceneDir() / (name + ".pmscene"), std::ios::binary);
		out << scene::Serialize(sc);
		out.close();
		if (!out) {
			Notify("Could not write the scene file", true);
			return;
		}
		const auto files = SavedScenes();
		for (std::size_t i = 0; i < files.size(); ++i)
			if (files[i].stem().string() == name) _sceneIndex = static_cast<int>(i);
		const std::string what = std::format("{} settings, {} lights/props{}", sc.camera.size(), sc.items.size(), sc.pose.empty() ? "" : ", pose");
		log::Info("scene saved: {} ({})", (SceneDir() / (name + ".pmscene")).string(), what);
		Notify("Saved scene " + name + " (" + what + ")");
	}

	void Photomode::LoadScene(const std::filesystem::path& file)
	{
		std::ifstream     in(file, std::ios::binary);
		std::stringstream ss;
		ss << in.rdbuf();
		scene::Scene sc;
		if (!in || !scene::Parse(ss.str(), sc)) {
			Notify("Could not read " + file.filename().string(), true);
			return;
		}
		std::vector<std::string> skipped;

		// camera: every cell by its key, to the option of that name
		int applied = 0, missing = 0;
		for (const auto& [key, val] : sc.camera) {
			if (key == "focus_point") {
				float u = 0.5F, v = 0.5F;
				if (sscanf_s(val.c_str(), "%f,%f", &u, &v) == 2) {
					_cs.focusU = std::clamp(u, 0.0F, 1.0F);
					_cs.focusV = std::clamp(v, 0.0F, 1.0F);
					++applied;
				}
				continue;
			}
			bool done = false;
			for (auto& t : _tabs) {
				if (!InScene(t.name)) continue;
				for (auto& c : t.cells) {
					if (c.key != key) continue;
					const auto opts = c.options();
					for (int i = 0; i < static_cast<int>(opts.size()); ++i)
						if (opts[static_cast<std::size_t>(i)] == val) {
							c.select(i);
							done = true;
							break;
						}
					if (done) break;
				}
				if (done) break;
			}
			done ? ++applied : ++missing;
		}
		if (missing) skipped.push_back(std::format("{} settings this game lacks", missing));

		// lights, backdrops and props
		int lights = 0, props = 0;
		if (!sc.items.empty()) {
			if (!_adapter.CanStudio()) {
				skipped.push_back(std::format("{} lights/props (need an engine adapter)", sc.items.size()));
			} else {
				_sLights.clear();
				_sSel = 0;
				const auto anchors = AnchorNames();
				int        freed = 0, noProps = 0;
				for (const auto& k : sc.items) {
					if (_sLights.size() >= 16) break;
					StudioLight s;
					s.l.type = static_cast<int>(GetNum(k, "type"));
					if (s.l.type == 6 && !_adapter.CanProps()) {
						++noProps;
						continue;
					}
					for (int i = 0; i < 3; ++i) s.l.position[i] = static_cast<float>(GetNum(k, std::format("pos{}", i)));
					s.l.pitch = static_cast<float>(GetNum(k, "pitch"));
					s.l.yaw = static_cast<float>(GetNum(k, "yaw"));
					s.l.intensity = static_cast<float>(GetNum(k, "intensity"));
					s.l.kelvin = static_cast<float>(GetNum(k, "kelvin"));
					for (int i = 0; i < 3; ++i) s.l.color[i] = static_cast<float>(GetNum(k, std::format("color{}", i), 1));
					s.l.width = static_cast<float>(GetNum(k, "width"));
					s.l.height = static_cast<float>(GetNum(k, "height"));
					s.l.coneDeg = static_cast<float>(GetNum(k, "cone"));
					s.l.softness = static_cast<float>(GetNum(k, "soft"));
					s.l.shadows = static_cast<int>(GetNum(k, "shadows", 1));
					s.l.floorZ = static_cast<float>(GetNum(k, "floorZ"));
					s.l.haze = static_cast<float>(GetNum(k, "haze"));
					s.l.depth = static_cast<float>(GetNum(k, "depth"));
					s.attach = scene::Get(k, "attach");
					s.angle = GetNum(k, "angle", 45);
					s.distM = GetNum(k, "dist", 1.5);
					s.heightM = GetNum(k, "heightM", 0.4);
					s.aim = GetNum(k, "aim", 1) != 0;
					s.relYaw = GetNum(k, "relYaw");
					s.baseYaw = GetNum(k, "baseYaw", 1e9);
					s.hue = static_cast<float>(GetNum(k, "hue"));
					s.sat = static_cast<float>(GetNum(k, "sat"));
					if (!s.attach.empty() && s.attach != "@focus" && std::find(anchors.begin(), anchors.end(), s.attach) == anchors.end()) {
						s.attach.clear();  // that character is not here now: the light stays where it was put
						++freed;
					}
					if (s.l.type == 6) ++props;
					else ++lights;
					_sLights.push_back(std::move(s));
				}
				if (noProps) skipped.push_back(std::format("{} props (this adapter cannot copy objects)", noProps));
				if (freed) skipped.push_back(std::format("{} lights left free-standing (their character is not here)", freed));
			}
		}

		// pose
		bool posed = false;
		if (!sc.pose.empty()) {
			if (!_adapter.CanPose()) {
				skipped.push_back("the pose (needs an engine adapter)");
			} else {
				_boneOffsets.clear();
				_morphs.clear();
				_adapter.SetMorph(nullptr, 0);
				const std::string base = scene::Get(sc.pose, "base", "-");
				_poseTarget = static_cast<int>(GetNum(sc.pose, "target"));
				_poseIndex = -1;
				for (std::size_t i = 0; i < _poseNames.size(); ++i)
					if (_poseNames[i] == base) _poseIndex = static_cast<int>(i);
				_posePos = static_cast<int>(GetNum(sc.pose, "pos"));
				for (const auto& [k, v] : sc.pose) {
					if (k.starts_with("bone.")) {
						std::array<float, 3> o{};
						std::istringstream   is(v);
						is >> o[0] >> o[1] >> o[2];
						_boneOffsets[k.substr(5)] = o;
					} else if (k.starts_with("morph.")) {
						SetMorph(k.substr(6), static_cast<float>(std::atof(v.c_str())));
					}
				}
				if (base != "-" && _poseIndex < 0) skipped.push_back("the base animation (" + base + " is not loaded: use Pose > Character first)");
				ApplyPose();
				if (!_boneOffsets.empty()) SetBoneEdit(true);
				posed = true;
			}
		}

		MarkDirty();
		std::string msg = std::format("Loaded {}: {} settings, {} lights, {} props{}", file.stem().string(), applied, lights, props, posed ? ", pose" : "");
		if (!skipped.empty()) {
			msg += "; skipped ";
			for (std::size_t i = 0; i < skipped.size(); ++i) msg += (i ? ", " : "") + skipped[i];
		}
		log::Info("scene: {}", msg);
		Notify(msg, !skipped.empty());
	}

	void Photomode::DeleteScene()
	{
		const auto files = SavedScenes();
		if (files.empty()) {
			Notify("No saved scene to delete", true);
			return;
		}
		const auto&     f = files[static_cast<std::size_t>(std::clamp(_sceneIndex, 0, static_cast<int>(files.size()) - 1))];
		std::error_code ec;
		std::filesystem::remove(f, ec);
		Notify(ec ? "Could not delete " + f.filename().string() : "Deleted scene " + f.stem().string(), static_cast<bool>(ec));
		_sceneIndex = 0;
	}
}
