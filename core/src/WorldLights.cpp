// World-placed lights (Lights tab) and saved lighting setups (Save State tab).
//
// Lights: each light has a place and an aim in the WORLD (game units), so it stays where it was put while the camera moves
// (Cyberpunk's photo mode lights, CharLi). Once a frame UpdateWorldLights turns them into the film shader's view space (metres:
// x right, y up, z away from the camera) and hands them over as an "absolute" screen-light rig (logic/ScreenLights.h). The light
// comes from the depth buffer for Point and Spot. Native Spot submits its world transform to Longshot's lighting pool.
//
// Save states: camera framing, photo settings, focus point, and the placed lights.
#include "logic/CameraModel.h"
#include "HookshotAdapter.h"
#include "Log.h"
#include "Photomode.h"
#include "VkDepth.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <format>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>

namespace pm
{
	namespace
	{
		constexpr double kRad = 3.14159265358979 / 180.0;
		constexpr float kSceneJointHandleMetres = 0.28F;
		constexpr ImU32 kGizmoAxis[]{ IM_COL32(240, 70, 70, 255), IM_COL32(110, 220, 80, 255), IM_COL32(70, 130, 255, 255) };
		void DrawAxisArrow(ImDrawList* dl, ImVec2 from, ImVec2 to, int axis, float g, bool active)
		{
			const float length = std::max(1.0F, std::hypot(to.x - from.x, to.y - from.y));
			const float ux = (to.x - from.x) / length, uy = (to.y - from.y) / length;
			const float head = (active ? 9.0F : 7.0F) * g;
			const ImU32 color = kGizmoAxis[axis];
			dl->AddLine(from, to, color, (active ? 3.5F : 2.0F) * g);
			dl->AddTriangleFilled({ to.x + ux * head, to.y + uy * head },
				{ to.x - uy * head * 0.55F, to.y + ux * head * 0.55F },
				{ to.x + uy * head * 0.55F, to.y - ux * head * 0.55F }, color);
			dl->AddText({ to.x + ux * head * 1.4F - 3 * g, to.y + uy * head * 1.4F - 6 * g }, color,
				axis == 0 ? "X" : axis == 1 ? "Y" : "Z");
		}
		cam::Pose        PoseOf(const PmCameraPose& p) { return cam::Pose{ { p.position[0], p.position[1], p.position[2] }, p.pitch, p.yaw, p.roll }; }
		double           Upm(const PmCameraPose& p) { return p.unitsPerMeter > 0 ? p.unitsPerMeter : 100.0; }
		cam::Vec3        Aim(float yaw, float pitch) { return cam::Forward(cam::Pose{ {}, pitch, yaw, 0 }); }
		// ---- REFLECTOR (2026-11-26) -------------------------------------------------------------------------------------
		// A bounce panel: no light of its own, it bounces what falls on it. Surfaces, linear RGB reflectance:
		//   Silver, Gold: the measured normal-incidence reflectance (F0) of the metals, Real-Time Rendering 4th ed., Table 9.2
		//     (silver 0.972 0.960 0.915, gold 1.000 0.782 0.344). A photo reflector is a metallised fabric, not polished metal:
		//     using the metal's colour for it is an ESTIMATE.
		//   White: matte white fabric, 0.85 flat: ESTIMATE.
		// lobe: how tightly the bounce leaves the panel (cos^n around its aim). White 1 = Lambertian (a matte surface, physics);
		// silver / gold 8 = a crinkled shiny fabric, between matte and mirror: ESTIMATE, a look choice.
		struct ReflectorSurface
		{
			const char* name;
			float       rgb[3];
			float       lobe;
		};
		constexpr ReflectorSurface kReflectorSurfaces[]{
			{ "Silver", { 0.972F, 0.960F, 0.915F }, 8.0F },
			{ "Gold", { 1.000F, 0.782F, 0.344F }, 8.0F },
			{ "White", { 0.85F, 0.85F, 0.85F }, 1.0F },
		};
		constexpr int   kReflectorSurfaceCount = 3;
		constexpr float kReflectorMinSize = 0.3F, kReflectorMaxSize = 2.0F;  // metres (1.0 default: a common 5-in-1 size is 80-107 cm)
		// Puts the surface and size into the shader light (sl::Light), keeping its place, aim and strength.
		void ApplyReflector(sl::Light& look, int surface, float size)
		{
			const auto& s = kReflectorSurfaces[std::clamp(surface, 0, kReflectorSurfaceCount - 1)];
			look.type = sl::Type::Reflector;
			for (int i = 0; i < 3; ++i) look.reflect[i] = s.rgb[i];
			look.lobe = s.lobe;
			look.panelM = std::clamp(size, kReflectorMinSize, kReflectorMaxSize);
			look.spec = false;
			look.shadow = false;
		}
		// ---- end REFLECTOR ----
		const char*      WorldLightName(sl::Type type, [[maybe_unused]] bool native = false, int fixture = 0)
		{
			if (fixture == 4) return "Reflector";  // (REFLECTOR)
			if (fixture == 1) return "Softbox";
			if (fixture == 2) return "Ring Light";
			if (fixture == 3) return "Favela Bar";
			if (type == sl::Type::Spot) return "Spot";
			if (type == sl::Type::Rim) return "Rim / Backlight";
			return "Point";
		}
	}

	bool Photomode::LightsEditing() const { return _cameraOn && _panelOpen && ActiveTabName() == "Lights"; }

	// the user 2026-11-27: "when using LIGHTS, TIME/WEATHER, STUDIO we should default to disabled blur, but maybe have a box
	// we can check for it. maybe a hotkey". Photos keep their blur; the B key / the side panel's box turns it back on.
	bool Photomode::EditPage() const
	{
		if (!_cameraOn || !_panelOpen) return false;
		const std::string p = ActiveTabName();
		return p == "Lights" || p == "Time / Weather" || p == "Studio";
	}
	// B toggles the live blur preview on/off across every tab; menus no longer auto-disable blur.
	bool Photomode::EditBlurOff() const { return _cameraOn && _otherBlurOff; }

	bool Photomode::WorldLightsOn() const
	{
		PmCameraPose cp{};
		return _adapter.GetCamera(cp);
	}

	void Photomode::PlaceBackdropBehindSubject()
	{
		PmCameraPose camera{};
		if (!GetViewCamera(camera)) return;
		const double upm = Upm(camera);
		const auto fwd = cam::Forward(PoseOf(camera));
		std::array<float, 3> base{};
		if (_sceneActorSel >= 0 && static_cast<std::size_t>(_sceneActorSel) < _sceneActors.size()) {
			base = _sceneActors[_sceneActorSel].position;
		} else if (!hookshot::PlayerPosition(base)) {
			double subj[3]{}, metres = 0;
			if (WlSubject(camera, subj, metres)) {
				base = { static_cast<float>(subj[0]), static_cast<float>(subj[1]), static_cast<float>(subj[2]) };
			} else {
				base = { static_cast<float>(camera.position[0] + fwd.x * 3.0 * upm),
					static_cast<float>(camera.position[1] + fwd.y * 3.0 * upm),
					static_cast<float>(camera.position[2] + fwd.z * 3.0 * upm) };
			}
		}
		const double behind = 1.8 * upm;
		_backdropPos = {
			static_cast<float>(base[0] + fwd.x * behind),
			static_cast<float>(base[1] + fwd.y * behind),
			static_cast<float>(base[2] + (std::min(_backdropHeight, 3.5F) * 0.5F) * upm)
		};
		_backdropYaw = static_cast<float>(std::remainder(camera.yaw + 180.0, 360.0));
		_backdropOrigin = _backdropPos;
		_backdropWallInit = true;
	}

	void Photomode::PlaceFxAtFocus()
	{
		PmCameraPose camera{};
		if (!GetViewCamera(camera)) return;
		double subj[3]{}, metres = 3.0;
		if (WlSubject(camera, subj, metres)) {
			_fxPos = { static_cast<float>(subj[0]), static_cast<float>(subj[1]), static_cast<float>(subj[2]) };
		} else {
			const auto fwd = cam::Forward(PoseOf(camera));
			const double upm = Upm(camera);
			_fxPos = {
				static_cast<float>(camera.position[0] + fwd.x * 3.0 * upm),
				static_cast<float>(camera.position[1] + fwd.y * 3.0 * upm),
				static_cast<float>(camera.position[2] + fwd.z * 3.0 * upm)
			};
		}
		_fxPosInit = true;
		if (_fxSel >= 0 && _fxSel < static_cast<int>(_sceneFx.size())) _sceneFx[static_cast<std::size_t>(_fxSel)].pos = _fxPos;
	}

	void Photomode::AddSceneFx(int type)
	{
		if (_sceneFx.size() >= kMaxSceneFx) return;
		SceneFx fx;
		fx.type = std::clamp(type, 0, 7);
		// starting sizes per kind (metres): a fire or a glow is small, an explosion or a dust cloud big. ESTIMATES (look choices)
		static constexpr float kStartRadius[8]{ 2.0F, 2.5F, 1.0F, 0.6F, 3.0F, 1.2F, 0.5F, 1.0F };
		static constexpr float kStartHue[8]{ 32.0F, 32.0F, 32.0F, 30.0F, 35.0F, 25.0F, 200.0F, 210.0F };
		fx.radius = kStartRadius[fx.type];
		fx.hue = kStartHue[fx.type];
		fx.seed = static_cast<float>(1 + _sceneFx.size() * 7 % 100);
		_sceneFx.push_back(fx);
		_fxSel = static_cast<int>(_sceneFx.size()) - 1;
		PlaceFxAtFocus();
	}

	std::array<float, 121> Photomode::FxObjectPack() const
	{
		std::array<float, 121> pack{};
		if (!_cameraOn || _sceneFx.empty()) return pack;
		PmCameraPose cp{};
		if (!GetFxCamera(cp)) return pack;
		const auto pose = cam::Pose{ { cp.position[0], cp.position[1], cp.position[2] }, cp.pitch, cp.yaw, cp.roll };
		const auto f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double upm = cp.unitsPerMeter > 0 ? cp.unitsPerMeter : 100.0;
		std::size_t n = 0;
		for (const auto& fx : _sceneFx) {
			if (n >= kMaxSceneFx || fx.amount <= 0.001F) continue;
			const double dx = (fx.pos[0] - cp.position[0]) / upm, dy = (fx.pos[1] - cp.position[1]) / upm, dz = (fx.pos[2] - cp.position[2]) / upm;
			float* o = &pack[1 + 10 * n];
			o[0] = static_cast<float>(fx.type);
			o[1] = std::clamp(fx.amount, 0.0F, 1.0F);
			o[2] = static_cast<float>(dx * r.x + dy * r.y + dz * r.z);
			o[3] = static_cast<float>(dx * u.x + dy * u.y + dz * u.z);
			o[4] = static_cast<float>(dx * f.x + dy * f.y + dz * f.z);
			o[5] = std::clamp(fx.radius, 0.05F, 30.0F);
			o[6] = fx.seed;
			o[7] = fx.hue;
			++n;
		}
		pack[0] = static_cast<float>(n);
		return pack;
	}

	void Photomode::SyncBackdropPresetColor()
	{
		// Approximate HSV for presets 1..7 (Black, White, Grey, Blue, Green, Warm, Teal)
		static constexpr float kPresetHsv[][3] = {
			{ 0.0F, 0.0F, 0.0F },
			{ 240.0F, 0.14F, 0.08F }, // Black
			{ 55.0F, 0.02F, 0.90F },  // White
			{ 0.0F, 0.0F, 0.46F },    // Grey
			{ 220.0F, 0.72F, 0.58F }, // Blue
			{ 125.0F, 0.78F, 0.70F }, // Green
			{ 24.0F, 0.58F, 0.68F },  // Warm
			{ 183.0F, 0.78F, 0.55F }  // Teal
		};
		const auto& hsv = kPresetHsv[std::clamp(_backdrop, 1, 7)];
		_backdropHue = hsv[0];
		_backdropSat = hsv[1];
		_backdropVal = hsv[2];
	}

	void Photomode::AddSceneActor()
	{
		if (!hookshot::CanBuildScene() || _sceneActors.size() >= hookshot::kMaxSceneActors) return;
		PmCameraPose camera{};
		double position[3]{}, metres = 0;
		if (!GetViewCamera(camera) || !WlSubject(camera, position, metres)) return;
		const double scale = std::clamp(metres, 1.8, 5.0) / metres;
		for (int axis = 0; axis < 3; ++axis)
			position[axis] = std::lerp(camera.position[axis], position[axis], scale);
		const auto side = cam::Right(PoseOf(camera));
		hookshot::SceneActor actor;
		actor.id = _nextSceneActor++;
		actor.asset = _sceneAsset;
		const double offset = 0.9 + 0.4 * _sceneActors.size();
		std::array<float, 3> playerPos{};
		float spawnZ = hookshot::PlayerPosition(playerPos)
			? playerPos[2]
			: static_cast<float>(position[2] + 0.08);
		actor.position = { static_cast<float>(position[0] + side.x * offset),
			static_cast<float>(position[1] + side.y * offset), spawnZ };
		// The ground where the character goes, from the depth picture: of the 8x8 depth samples, those landing within
		// 1.5 m (else 3 m) of its spot sideways and below the camera, at least 3 of them; the floor is their lowest
		// cluster (a wall or a body in the view gives higher points). Characters without gravity (shopkeepers) stay where they are added:
		// at Link's height they floated wherever he stood higher (the user: "shop keepers spawn floating").
		if (float grid[64]; _renderer && _depthEnabled && _renderer->DepthGrid(grid, 64) == 64) {
			const auto   pose = PoseOf(camera);
			const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
			const double tx = std::tan(camera.hfovDeg * kRad / 2), ty = tx * _view.h / std::max(1.0F, _view.w), upm = Upm(camera);
			std::vector<double> zs;
			int valid = 0;
			for (const double reach : { 1.5, 3.0 }) {  // ESTIMATE: 1.5 m, else 3 m when the spot has too few samples
				zs.clear(), valid = 0;
				for (int i = 0; i < 64; ++i) {
					if (grid[i] < 0) continue;
					const double m = DepthToMetres(grid[i]);
					if (!(m > 0.2 && m < 40)) continue;
					++valid;
					const double nx = (((i % 8) + 0.5) / 8.0 * 2 - 1) * tx, ny = (1 - ((i / 8) + 0.5) / 8.0 * 2) * ty;
					const double px = camera.position[0] + (f.x + r.x * nx + u.x * ny) * m * upm;
					const double py = camera.position[1] + (f.y + r.y * nx + u.y * ny) * m * upm;
					const double pz = camera.position[2] + (f.z + r.z * nx + u.z * ny) * m * upm;
					if (std::hypot(px - actor.position[0], py - actor.position[1]) < reach * upm && pz < camera.position[2]) zs.push_back(pz);
				}
				if (zs.size() >= 3) break;
			}
			if (zs.size() < 3) log::Info("scene: no ground found under the new character ({} of {} depth samples near it); at Link's height", zs.size(), valid);
			if (zs.size() >= 3) {
				// the floor is the lowest cluster: steps, walls and bodies only give higher points (2 samples once put
				// the keeper on a step 0.65 m up). ESTIMATE: a cluster is 0.25 m deep.
				std::ranges::sort(zs);
				std::size_t low = 1;
				while (low < zs.size() && zs[low] - zs.front() < 0.25 * upm) ++low;
				const double ground = zs[(low - 1) / 2];
				log::Info("scene: ground under the new character at {:.2f} ({} depth samples; Link at {:.2f})", ground, zs.size(), spawnZ);
				actor.position[2] = static_cast<float>(ground);
			}
		}
		actor.yaw = static_cast<float>(std::remainder(camera.yaw + 180.0, 360.0));
		actor.spawnYaw = actor.yaw;
		actor.hasSpawnYaw = true;
		_sceneActors.push_back(actor);
		RequestGround(actor.id);  // checked again round its feet once it is drawn
		_groundRetryId = actor.id, _groundRetryAt = 0;  // and again each second while its feet aren't in view
		_groundRetryEnd = NowSeconds() + 60;  // ESTIMATE: long enough to turn the camera to it
		_sceneActorSel = static_cast<int>(_sceneActors.size()) - 1;
		_sceneEditing = true;
		_sideScroll = 0;
		_sceneJointEditing = false;
		_sceneJointSel = -1;
		_sceneJointDrag.reset();
	}

	// The game's own Link, edited like a spawned character (pose, face, eyes, look at camera, joints): nothing is spawned,
	// he stays where the game has him. Only one entry for him; picking it again selects the one there is.
	void Photomode::EditLivePlayer()
	{
		if (!kEditWorldCharacters) return;
		const int asset = hookshot::LivePlayerAsset();
		if (!hookshot::CanBuildScene() || asset < 0) return;
		auto existing = std::ranges::find(_sceneActors, true, &hookshot::SceneActor::livePlayer);
		if (existing == _sceneActors.end()) {
			if (_sceneActors.size() >= hookshot::kMaxSceneActors) return;
			hookshot::SceneActor actor;
			actor.id = _nextSceneActor++;
			actor.asset = asset;
			actor.livePlayer = true;
			std::array<float, 3> playerPos{};
			if (hookshot::PlayerPosition(playerPos)) actor.position = playerPos;
			actor.yaw = hookshot::LivePlayerYaw();
			actor.spawnYaw = actor.yaw;
			actor.hasSpawnYaw = true;
			_sceneActors.push_back(actor);
			existing = _sceneActors.end() - 1;
		}
		_sceneActorSel = static_cast<int>(existing - _sceneActors.begin());
		_sceneEditing = true;
		_sideScroll = 0;
		_sceneJointEditing = false;
		_sceneJointSel = -1;
		_sceneJointDrag.reset();
	}

	// A character the game placed (the user 2026-11-28: "if i find a character i can click on them to edit like we did with the
	// player character"): bound like the Player entry (SceneActor::liveActor), nothing spawned; it needs a catalog entry for its
	// poses and faces (the model name's pack). Picking it again selects the entry there is.
	bool Photomode::EditWorldCharacter(const hookshot::WorldCharacter& c)
	{
		if (!kEditWorldCharacters) return false;
		const int asset = hookshot::AssetForModel(c.name);
		if (!hookshot::CanBuildScene() || asset < 0) {
			Notify(std::format("{} can't be edited yet (not in the character list)", c.name), true);
			return false;
		}
		auto existing = std::ranges::find(_sceneActors, c.actor, &hookshot::SceneActor::liveActor);
		if (existing == _sceneActors.end()) {
			if (_sceneActors.size() >= hookshot::kMaxSceneActors) {
				Notify("The scene is full: remove a character first", true);
				return false;
			}
			hookshot::SceneActor actor;
			actor.id = _nextSceneActor++;
			actor.asset = asset;
			actor.liveActor = c.actor;
			actor.position = c.position;
			actor.yaw = c.yaw;
			actor.spawnYaw = actor.yaw;
			actor.hasSpawnYaw = true;
			_sceneActors.push_back(actor);
			existing = _sceneActors.end() - 1;
		}
		_sceneActorSel = static_cast<int>(existing - _sceneActors.begin());
		_sceneEditing = true;
		_sideScroll = 0;
		_sceneJointEditing = false;
		_sceneJointSel = -1;
		_sceneJointDrag.reset();
		return true;
	}

	void Photomode::DeleteSceneActor()
	{
		if (_sceneActorSel < 0 || _sceneActorSel >= static_cast<int>(_sceneActors.size())) return;
		_sceneActors.erase(_sceneActors.begin() + _sceneActorSel);
		_sceneEditing = false;
		_sideScroll = 0;
		_sceneActorSel = std::clamp(_sceneActorSel, 0, std::max(0, static_cast<int>(_sceneActors.size()) - 1));
		_sceneJointEditing = false;
		_sceneJointSel = -1;
		_sceneJointDrag.reset();
	}

	// A moved monster / boss walks and animates out of the pose it was spawned in (the user 2026-11-29: "bosses still animate when
	// moved"). Reset Animation spawns it again in place (where it was moved to, not where it first stood): a new id is a fresh
	// spawn at its current position; anything it holds follows the new id.
	void Photomode::ResetSceneActorAnimation(int index, const char* why)
	{
		if (index < 0 || index >= static_cast<int>(_sceneActors.size())) return;
		auto& actor = _sceneActors[static_cast<std::size_t>(index)];
		if (actor.livePlayer || actor.liveActor) return;
		const auto old = actor.id;
		actor.id = _nextSceneActor++;
		for (auto& other : _sceneActors) if (other.heldBy == old) other.heldBy = actor.id;
		// the new id is not a step to undo (the automatic reset after a move made one): undo's starting point takes it too
		for (auto& snap : _sceneLastSnap) {
			if (snap.id == old) snap.id = actor.id;
			if (snap.heldBy == old) snap.heldBy = actor.id;
		}
		if (auto w = _monsterMoves.find(old); w != _monsterMoves.end()) _monsterMoves[actor.id] = w->second, _monsterMoves.erase(w);
		const auto& assets = hookshot::SceneAssets();
		log::Info("actor: {} spawned again at {:.2f} {:.2f} {:.2f} ({})", actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size() ? assets[static_cast<std::size_t>(actor.asset)].pack : std::string("?"),
			actor.position[0], actor.position[1], actor.position[2], why);
	}

	void Photomode::AutoResetMovedMonsters()
	{
		const auto& assets = hookshot::SceneAssets();
		const auto now = GetTickCount64();
		for (int i = 0; i < static_cast<int>(_sceneActors.size()); ++i) {
			const auto& a = _sceneActors[static_cast<std::size_t>(i)];
			if (a.livePlayer || a.liveActor || a.asset < 0 || static_cast<std::size_t>(a.asset) >= assets.size() ||
				assets[static_cast<std::size_t>(a.asset)].category != hookshot::SceneCategory::Monster) continue;
			// Dark Link is not respawned to reset him (the user 2026-11-30 "dark link keeps turning invisible": his log has a respawn
			// after every turn / move edit). HYPOTHESIS, not checked in the lab: a new Dark Link starts hidden (his reflection
			// entrance) and the monster hold stops him before he shows. Cost: when moved he may play his own animation.
			if (assets[static_cast<std::size_t>(a.asset)].pack == "Enemy_MiddleBoss_DarkLink" && !_resetDarkLink) continue;
			auto [it, fresh] = _monsterMoves.try_emplace(a.id, MonsterMoveWatch{ a.position, a.yaw, 0, false });
			auto& w = it->second;
			if (fresh) continue;
			const float moved = std::hypot(a.position[0] - w.position[0], a.position[1] - w.position[1], a.position[2] - w.position[2]);
			const float turned = std::abs(std::remainder(a.yaw - w.yaw, 360.0F));
			if (moved > 0.03F || turned > 0.5F) {
				w.position = a.position, w.yaw = a.yaw, w.changedAt = now, w.pending = true;
				continue;
			}
			// Tiny ground-snap right after spawn (< 3 cm) updates baseline without triggering a redundant respawn.
			if (w.position != a.position || w.yaw != a.yaw) w.position = a.position, w.yaw = a.yaw;
			const bool dragging = _sceneDrag && _sceneDrag->start.id == a.id;
			if (w.pending && !dragging && _autoResetMonsters && now - w.changedAt >= 600) {
				w.pending = false;
				ResetSceneActorAnimation(i, "moved: automatic reset");
			}
		}
		std::erase_if(_monsterMoves, [this](const auto& e) { return std::ranges::find(_sceneActors, e.first, &hookshot::SceneActor::id) == _sceneActors.end(); });
	}

	void Photomode::BeginSceneDrag(float x, float y)
	{
		if (StartSceneJointDrag(x, y)) return;
		_sceneDrag.reset();
		_studioPropDrag = 0;
		PmCameraPose camera{};
		if (!GetViewCamera(camera)) return;
		const float g = Gui();
		// Check 3D draggable Action FX handle first, then 3D Backdrop Wall handle
		const bool fxVis = SelFx() != nullptr;
		if (fxVis) {
			float fxX, fxY;
			if (ViewProject(camera, FxDragPos()[0], FxDragPos()[1], FxDragPos()[2], fxX, fxY) && std::hypot(x - fxX, y - fxY) <= 18 * g) {
				_studioPropDrag = 2;
				_studioPick = 2;
				_studioPropDragX = x; _studioPropDragY = y;
				_studioPropDragPos = FxDragPos();
				_studioPropDragYaw = FxDragRadius();
				_studioPropDragShift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
				_studioPropDragCtrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
				return;
			}
		}
		_studioPropAxis = -1;
		// an arrow of the backdrop / effect gizmo: move along that axis (the user: "when i click the arrows to move the backdrop it doesnt work")
		const auto grabArrow = [&](int kind, const std::array<float, 3>& pos, double arm) {
			float sx = 0, sy = 0;
			const int axis = PropArrowAt(camera, pos, arm, x, y, sx, sy);
			if (axis < 0) return false;
			_studioPropDrag = kind;
			_studioPick = kind;
			_studioPropAxis = axis, _studioPropAxisSX = sx, _studioPropAxisSY = sy, _studioPropAxisLen = static_cast<float>(arm);
			_studioPropDragX = x; _studioPropDragY = y;
			_studioPropDragPos = pos;
			_studioPropDragYaw = kind == 1 ? _backdropYaw : FxDragRadius();
			_studioPropDragShift = _studioPropDragCtrl = false;
			return true;
		};
		if (fxVis && grabArrow(2, FxDragPos(), Upm(camera) * 0.5)) return;
		if (BackdropGizmo() && grabArrow(1, _backdropPos, Upm(camera) * 0.6)) return;
		if (BackdropGizmo()) {
			float bx, by;
			if (ViewProject(camera, _backdropPos[0], _backdropPos[1], _backdropPos[2], bx, by) && std::hypot(x - bx, y - by) <= 22 * g) {
				_studioPropDrag = 1;
				_studioPick = 1;
				_studioPropDragX = x; _studioPropDragY = y;
				_studioPropDragPos = _backdropPos;
				_studioPropDragYaw = _backdropYaw;
				_studioPropDragShift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
				_studioPropDragCtrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
				return;
			}
		}
		const int previousActor = _sceneActorSel;
		_sceneActorSel = -1;
		_studioPick = 0;
		const auto forward = cam::Forward(PoseOf(camera));
		double nearest = std::numeric_limits<double>::infinity();
		for (std::size_t i = 0; i < _sceneActors.size(); ++i) {
			auto actor = _sceneActors[i];
			(void)hookshot::SceneActorPosition(actor.id, actor.position);
			const auto& p = actor.position;
			const float limit = std::numeric_limits<float>::infinity();
			float left = limit, right = -limit, top = limit, bottom = -limit;
			hookshot::SceneJointPoints points;
			if (hookshot::SceneActorJoints(actor.id, points)) {
				for (const auto& point : points) {
					float px, py;
					const auto& w = point.position;
					if (!point.valid || !ViewProject(camera, w[0], w[1], w[2], px, py)) continue;
					left = std::min(left, px);
					right = std::max(right, px);
					top = std::min(top, py);
					bottom = std::max(bottom, py);
				}
			}
			const float g = Gui();
			if (left == limit) {
				float sx, sy, tx, ty;
				const bool prop = actor.asset == 0;
				if (!ViewProject(camera, p[0], p[1], p[2], sx, sy) ||
					!ViewProject(camera, p[0], p[1], p[2] + (prop ? 0.7 : 1.9) * Upm(camera), tx, ty)) continue;
				const float width = std::clamp(std::hypot(tx - sx, ty - sy) * (prop ? 0.9F : 0.30F), 14 * g, 150 * g);
				left = (sx + tx) / 2 - width;
				right = (sx + tx) / 2 + width;
				top = std::min(sy, ty);
				bottom = std::max(sy, ty);
			}
			const float padding = std::max(11 * g, 0.13F * (bottom - top));
			if (x < left - padding || x > right + padding || y < top - padding || y > bottom + padding) continue;
			const double depth = (p[0] - camera.position[0]) * forward.x + (p[1] - camera.position[1]) * forward.y +
				(p[2] - camera.position[2]) * forward.z;
			if (depth >= nearest) continue;
			nearest = depth;
			_sceneActorSel = static_cast<int>(i);
			_sceneDrag = SceneDrag{ actor, actor, x, y, (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0,
				(GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 };
		}
		if (!_sceneDrag && kEditWorldCharacters) {  // nothing of ours there: one of the game's own characters?
			std::vector<hookshot::WorldCharacter> chars;
			hookshot::WorldCharacters(chars);
			const hookshot::WorldCharacter* hit = nullptr;
			double hitDepth = std::numeric_limits<double>::infinity();
			const float g = Gui();
			for (const auto& c : chars) {
				const auto& p = c.position;
				float sx, sy, tx, ty;
				// ESTIMATE: a box 1.7 m tall from the feet, 0.3 of its height either side (as a spawned character with no joints)
				if (!ViewProject(camera, p[0], p[1], p[2], sx, sy) || !ViewProject(camera, p[0], p[1], p[2] + 1.7 * Upm(camera), tx, ty)) continue;
				const float width = std::clamp(std::hypot(tx - sx, ty - sy) * 0.30F, 14 * g, 150 * g);
				const float top = std::min(sy, ty), bottom = std::max(sy, ty), pad = 11 * g;
				if (x < (sx + tx) / 2 - width - pad || x > (sx + tx) / 2 + width + pad || y < top - pad || y > bottom + pad) continue;
				const double depth = (p[0] - camera.position[0]) * forward.x + (p[1] - camera.position[1]) * forward.y + (p[2] - camera.position[2]) * forward.z;
				if (depth <= 0 || depth >= hitDepth) continue;
				hitDepth = depth, hit = &c;
			}
			if (hit && EditWorldCharacter(*hit)) {
				log::Info("studio: clicked the game's {} (actor 0x{:x})", hit->name, hit->actor);
				return;
			}
		}
		if (_sceneDrag && (!_sceneEditing || previousActor != _sceneActorSel)) {
			_sceneEditing = true;
			_sceneJointEditing = false;
			_sceneJointSel = -1;
			_sideScroll = 0;
		} else if (!_sceneDrag) _sceneEditing = false;
	}

	std::uint64_t Photomode::SceneJointTarget() const
	{
		if (!_sceneEditing || !_sceneJointEditing || !_panelOpen || _clean || ActiveTabName() != "Studio" || _sceneActorSel < 0 ||
			static_cast<std::size_t>(_sceneActorSel) >= _sceneActors.size()) return 0;
		const auto& actor = _sceneActors[_sceneActorSel];
		return hookshot::SceneAssets()[actor.asset].jointEdits ? actor.id : 0;
	}

	std::string Photomode::SceneJointLabel(std::size_t slot) const
	{
		hookshot::SceneJointInfo info;
		return hookshot::SceneActorJointInfo(SceneJointTarget(), slot, info) ? info.label : std::string("Joint");
	}

	void Photomode::ResolvePendingJoints()
	{
		for (auto& actor : _sceneActors) {
			if (actor.pendingJoints.empty()) continue;
			// Placing them is not a step to undo: when undo's starting point already holds the same waiting edits (the load
			// that brought them has its step), the same is done there. If it does not yet (the load was this frame), the
			// placing is part of the load's own step.
			hookshot::SceneActor* snap = nullptr;
			if (const auto at = std::ranges::find(_sceneLastSnap, actor.id, &hookshot::SceneActor::id);
				at != _sceneLastSnap.end() && at->pendingJoints == actor.pendingJoints) snap = &*at;
			hookshot::SceneJointInfo info;
			if (!hookshot::SceneActorJointInfo(actor.id, hookshot::kSceneJoints.size(), info)) {
				// rig not read yet, or no own joints at all: give up once the fixed joints are known
				hookshot::SceneJointPoints points;
				if (hookshot::SceneActorJoints(actor.id, points)) {
					log::Info("studio: {} has no own joints: {} saved joint edits dropped", hookshot::SceneActorLabel(actor), actor.pendingJoints.size());
					actor.pendingJoints.clear();
					if (snap) snap->pendingJoints.clear();
				}
				continue;
			}
			std::size_t placed = 0;
			for (std::size_t s = hookshot::kSceneJoints.size(); s < hookshot::kSceneJointSlots && hookshot::SceneActorJointInfo(actor.id, s, info); ++s)
				for (const auto& [name, edit] : actor.pendingJoints)
					if (name == info.bone) {
						actor.joints[s] = edit, ++placed;
						if (snap) snap->joints[s] = edit;
					}
			log::Info("studio: {}: {} of {} own joint edits placed", hookshot::SceneActorLabel(actor), placed, actor.pendingJoints.size());
			actor.pendingJoints.clear();
			if (snap) snap->pendingJoints.clear();
		}
	}

	bool Photomode::ProjectJointAxis(const PmCameraPose& camera, const hookshot::SceneJointPoint& point,
		int axis, float& x, float& y) const
	{
		const double length = Upm(camera) * kSceneJointHandleMetres;
		const auto& p = point.position;
		const auto& v = point.axes[axis];
		return ViewProject(camera, p[0] + v[0] * length, p[1] + v[1] * length, p[2] + v[2] * length, x, y);
	}

	bool Photomode::ProjectJointRing(const PmCameraPose& camera, const hookshot::SceneJointPoint& point,
		int axis, std::array<std::array<float, 2>, 33>& ring) const
	{
		const double length = Upm(camera) * kSceneJointHandleMetres;
		const auto& u = point.axes[(axis + 1) % 3];
		const auto& v = point.axes[(axis + 2) % 3];
		for (std::size_t i = 0; i < ring.size(); ++i) {
			const double angle = i * (360.0 * kRad / (ring.size() - 1));
			const double c = std::cos(angle) * length, s = std::sin(angle) * length;
			const auto& p = point.position;
			if (!ViewProject(camera, p[0] + c * u[0] + s * v[0], p[1] + c * u[1] + s * v[1],
				p[2] + c * u[2] + s * v[2], ring[i][0], ring[i][1])) return false;
		}
		return true;
	}

	// Whether a click at (x, y) would grab a joint: used where the bottom menu strip covers part of the picture (a character's feet in a
	// full-body shot), so a handle there can still be picked. Same reach as StartSceneJointDrag: 14 GUI px round a joint, and the selected
	// joint's arrows / rings (kSceneJointHandleMetres long) plus 16 GUI px.
	bool Photomode::SceneJointHandleAt(float x, float y) const
	{
		const auto id = SceneJointTarget();
		PmCameraPose camera{};
		hookshot::SceneJointPoints points;
		if (!id || !_sceneJointHandles || !GetViewCamera(camera) || !hookshot::SceneActorJoints(id, points)) return false;
		for (std::size_t i = 0; i < points.size(); ++i) {
			const auto& p = points[i];
			float sx, sy;
			if (!p.valid || !ViewProject(camera, p.position[0], p.position[1], p.position[2], sx, sy)) continue;
			if (std::hypot(x - sx, y - sy) < 14 * Gui()) return true;
			if (static_cast<int>(i) != _sceneJointSel) continue;
			for (int axis = 0; axis < 3; ++axis) {
				float ex, ey;
				if (ProjectJointAxis(camera, p, axis, ex, ey) && std::hypot(x - sx, y - sy) < std::hypot(ex - sx, ey - sy) + 16 * Gui()) return true;
			}
		}
		return false;
	}

	bool Photomode::StartSceneJointDrag(float x, float y)
	{
		const auto id = SceneJointTarget();
		if (!id) return false;
		_sceneJointDrag.reset();
		if (!_sceneJointHandles) return true;  // handles hidden: nothing on screen to grab
		PmCameraPose camera{};
		hookshot::SceneJointPoints points;
		if (!GetViewCamera(camera) || !hookshot::SceneActorJoints(id, points)) return true;
		if (_sceneJointSel >= 0) {
			const auto& point = points[_sceneJointSel];
			float cx, cy;
			if (point.valid && ViewProject(camera, point.position[0], point.position[1], point.position[2], cx, cy)) {
				int axis = -1;
				float dx = 0, dy = 0, nearest = 16 * Gui();  // generous screen-space ring/arrow hit radius (Blender-style)
				const bool rotate = _sceneJointTool == 1;
				const auto consider = [&](int i, float px, float py, float vx, float vy, float start) {
					const float len2 = vx * vx + vy * vy;
					if (len2 < 1.0F) return;
					const float t = std::clamp(((x - px) * vx + (y - py) * vy) / len2, start, 1.0F);
					const float distance = std::hypot(x - px - t * vx, y - py - t * vy);
					if (distance < nearest) {
						axis = i;
						dx = vx;
						dy = vy;
						nearest = distance;
					}
				};
				for (int i = 0; i < 3; ++i) {
					if (rotate) {
						if (std::hypot(x - cx, y - cy) < 12 * Gui()) continue;
						std::array<std::array<float, 2>, 33> ring;
						if (!ProjectJointRing(camera, point, i, ring)) continue;
						for (std::size_t j = 1; j < ring.size(); ++j)
							consider(i, ring[j - 1][0], ring[j - 1][1], ring[j][0] - ring[j - 1][0],
								ring[j][1] - ring[j - 1][1], 0);
						continue;
					}
					float ex, ey;
					if (!ProjectJointAxis(camera, point, i, ex, ey) || std::hypot(ex - cx, ey - cy) < 12 * Gui()) continue;
					consider(i, cx, cy, ex - cx, ey - cy, 0.30F);
				}
				if (axis >= 0) {
					const auto& edit = _sceneActors[_sceneActorSel].joints[_sceneJointSel];
					_sceneJointDrag = SceneJointDrag{ id, _sceneJointSel, edit, x, y, rotate, point, axis, dx, dy };
					return true;
				}
			}
		}
		int closest = -1;
		float distance = 14 * Gui();
		for (std::size_t i = 0; i < points.size(); ++i) {
			const auto& p = points[i];
			float sx, sy;
			if (!p.valid || !ViewProject(camera, p.position[0], p.position[1], p.position[2], sx, sy)) continue;
			const float d = std::hypot(x - sx, y - sy) - (static_cast<int>(i) == _sceneJointSel ? 0.5F * Gui() : 0.0F);
			if (d < distance) distance = d, closest = static_cast<int>(i);
		}
		_sceneJointSel = closest;
		if (closest >= 0) {
			const auto& joint = _sceneActors[_sceneActorSel].joints[closest];
			_sceneJointDrag = SceneJointDrag{ id, closest, joint, x, y, _sceneJointTool == 1, points[closest] };
		}
		return true;
	}

	void Photomode::UpdateSceneJointDrag(float x, float y)
	{
		if (!_sceneJointDrag) return;
		const auto& drag = *_sceneJointDrag;
		if (SceneJointTarget() != drag.actor) {
			_sceneJointDrag.reset();
			return;
		}
		auto& joint = _sceneActors[_sceneActorSel].joints[drag.joint];
		joint = drag.start;
		const float fine = (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 0.25F : 1.0F;
		const float dx = (x - drag.x) * fine, dy = (y - drag.y) * fine;
		if (drag.axis >= 0) {
			const float length = std::hypot(drag.axisX, drag.axisY);
			const float along = (dx * drag.axisX + dy * drag.axisY) / length;
			if (!drag.rotate) {
				joint.translation[drag.axis] = std::clamp(joint.translation[drag.axis] + kSceneJointHandleMetres * along / length, -0.5F, 0.5F);
			} else {
				joint.rotation[drag.axis] = std::remainder(joint.rotation[drag.axis] + along / Gui(), 360.0F);
			}
		} else if (!drag.rotate) {
			PmCameraPose camera{};
			double ray0[3], ray1[3];
			if (GetViewCamera(camera) && MouseRay(camera, drag.x, drag.y, ray0) &&
				MouseRay(camera, drag.x + dx, drag.y + dy, ray1)) {
				const auto f = cam::Forward(PoseOf(camera));
				const auto& p = drag.point.position;
				const double depth = (p[0] - camera.position[0]) * f.x + (p[1] - camera.position[1]) * f.y +
					(p[2] - camera.position[2]) * f.z;
				const auto scale = [&](const double* ray) {
					return depth / std::max(1e-6, ray[0] * f.x + ray[1] * f.y + ray[2] * f.z);
				};
				const double t0 = scale(ray0), t1 = scale(ray1);
				for (int axis = 0; axis < 3; ++axis) {
					const auto& local = drag.point.axes[axis];
					double delta = 0;
					for (int k = 0; k < 3; ++k) delta += local[k] * (ray1[k] * t1 - ray0[k] * t0);
					joint.translation[axis] = std::clamp(joint.translation[axis] + static_cast<float>(delta / Upm(camera)), -0.5F, 0.5F);
				}
			}
		} else {
			joint.rotation[0] = std::remainder(joint.rotation[0] - dy / Gui(), 360.0F);
			joint.rotation[1] = std::remainder(joint.rotation[1] + dx / Gui(), 360.0F);
		}
		if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
			_sceneJointDrag.reset();
		}
	}

	void Photomode::RecordSceneUndoIfChanged()
	{
		// A change photomode made by itself (eye hand-over, a loaded Save State ...) is not a step to undo: the list as it is
		// now is the new starting point; the undo and redo lists stay. Done mid-drag too: left until the drag ended, the whole
		// drag would be taken as automatic and get no step.
		if (_sceneAutoEdit) {
			_sceneAutoEdit = false;
			_sceneLastSnap = _sceneActors;
			_sceneSnapInit = true;
			return;
		}
		// Snapshot only when not mid-drag / mid-slider so an entire drag becomes one clean undo step
		if (_sceneDrag || _sceneJointDrag || _lwDrag >= 0 || _sceneSliderPreview) return;
		if (!_sceneSnapInit) {
			_sceneLastSnap = _sceneActors;
			_sceneSnapInit = true;
			return;
		}
		if (_sceneActors == _sceneLastSnap) return;
		_sceneUndo.push_back(_sceneLastSnap);
		if (_sceneUndo.size() > 50) _sceneUndo.erase(_sceneUndo.begin());
		_sceneRedo.clear();
		_sceneLastSnap = _sceneActors;
	}

	bool Photomode::UndoScene()
	{
		if (_sceneUndo.empty()) return false;
		_sceneRedo.push_back(_sceneActors);
		if (_sceneRedo.size() > 50) _sceneRedo.erase(_sceneRedo.begin());
		_sceneActors = std::move(_sceneUndo.back());
		_sceneUndo.pop_back();
		_sceneLastSnap = _sceneActors;
		_sceneSnapInit = true;
		_sceneActorSel = std::clamp(_sceneActorSel, 0, std::max(0, static_cast<int>(_sceneActors.size()) - 1));
		if (_sceneActors.empty()) _sceneEditing = false;
		_sceneJointDrag.reset();
		// a drag in progress would write its value over the restored list (or onto another row of a changed page)
		_sceneDrag.reset();
		_sceneSliderPreview.reset();
		_sceneSliderOrigin.reset();
		if (_draggingDayHour) _dayHour = -1;
		_lwDrag = -1;
		_draggingDayHour = false;
		_sceneAutoEdit = false;
		_groundRetryId = -1;  // (no late ground snap onto a restored character)
		Notify("Undo");
		return true;
	}

	bool Photomode::RedoScene()
	{
		if (_sceneRedo.empty()) return false;
		_sceneUndo.push_back(_sceneActors);
		if (_sceneUndo.size() > 50) _sceneUndo.erase(_sceneUndo.begin());
		_sceneActors = std::move(_sceneRedo.back());
		_sceneRedo.pop_back();
		_sceneLastSnap = _sceneActors;
		_sceneSnapInit = true;
		_sceneActorSel = std::clamp(_sceneActorSel, 0, std::max(0, static_cast<int>(_sceneActors.size()) - 1));
		if (_sceneActors.empty()) _sceneEditing = false;
		_sceneJointDrag.reset();
		_sceneDrag.reset();
		_sceneSliderPreview.reset();
		_sceneSliderOrigin.reset();
		if (_draggingDayHour) _dayHour = -1;
		_lwDrag = -1;
		_draggingDayHour = false;
		_sceneAutoEdit = false;
		_groundRetryId = -1;
		Notify("Redo");
		return true;
	}

	void Photomode::ResetSceneJoint()
	{
		if (!SceneJointTarget() || _sceneJointSel < 0) return;
		auto& actor = _sceneActors[_sceneActorSel];
		actor.joints[_sceneJointSel] = {};
		if (_sceneJointSel >= 17 && _sceneJointSel < 27) actor.fingerCurl[static_cast<std::size_t>(_sceneJointSel - 17)] = 0.0F;
		_sceneJointDrag.reset();
	}

	void Photomode::DrawSceneJoints(ImDrawList* dl, float g, const PmCameraPose& camera) const
	{
		const auto id = SceneJointTarget();
		hookshot::SceneJointPoints points;
		if (!id || !_sceneJointHandles || !hookshot::SceneActorJoints(id, points)) return;
		std::array<ImVec2, hookshot::kSceneJointSlots> projected{};
		std::array<bool, hookshot::kSceneJointSlots> visible{};
		std::array<int, hookshot::kSceneJointSlots> parents{};
		for (std::size_t i = 0; i < points.size(); ++i) {
			const auto& p = points[i];
			visible[i] = p.valid && ViewProject(camera, p.position[0], p.position[1], p.position[2], projected[i].x, projected[i].y);
			hookshot::SceneJointInfo info;
			parents[i] = visible[i] && hookshot::SceneActorJointInfo(id, i, info) ? info.parent : -1;
		}
		// (a parent slot can come after its child among a character's own joints: lines once every point is projected)
		for (std::size_t i = 0; i < points.size(); ++i)
			if (const int parent = parents[i]; visible[i] && parent >= 0 && static_cast<std::size_t>(parent) < points.size() && visible[static_cast<std::size_t>(parent)])
				dl->AddLine(projected[static_cast<std::size_t>(parent)], projected[i], IM_COL32(255, 235, 186, 210), 1.4F * g);
		for (std::size_t i = 0; i < points.size(); ++i) {
			if (!visible[i]) continue;
			const bool selected = static_cast<int>(i) == _sceneJointSel;
			const bool finger = i >= 17 && i < hookshot::kSceneJoints.size();
			const auto color = selected ? IM_COL32(255, 226, 77, 255) : (finger ? IM_COL32(210, 225, 255, 195) : IM_COL32(245, 245, 245, 220));
			dl->AddCircleFilled(projected[i], (selected ? 6.0F : (finger ? 2.8F : 4.0F)) * g, color);
			if (!selected) continue;
			dl->AddCircle(projected[i], 11 * g, color, 0, 2.0F * g);
			for (int axis = 0; axis < 3; ++axis) {
				const bool active = _sceneJointDrag && _sceneJointDrag->axis == axis;
				if (_sceneJointTool == 1) {
					std::array<std::array<float, 2>, 33> ring;
					if (ProjectJointRing(camera, points[i], axis, ring)) {
						for (std::size_t j = 1; j < ring.size(); ++j)
							dl->AddLine({ ring[j - 1][0], ring[j - 1][1] }, { ring[j][0], ring[j][1] }, kGizmoAxis[axis], (active ? 4.2F : 2.6F) * g);
						// Blender-style clickable bead handles along each rotation ring
						for (const std::size_t node : { std::size_t{ 5 }, std::size_t{ 16 }, std::size_t{ 27 } }) {
							const ImVec2 pt{ ring[node][0], ring[node][1] };
							dl->AddCircleFilled(pt, (active ? 5.2F : 4.0F) * g, kGizmoAxis[axis]);
							dl->AddCircle(pt, (active ? 5.2F : 4.0F) * g, IM_COL32(15, 15, 15, 220), 0, 1.2F * g);
						}
					}
					continue;
				}
				float x, y;
				if (!ProjectJointAxis(camera, points[i], axis, x, y) ||
					std::hypot(x - projected[i].x, y - projected[i].y) < 12 * g) continue;
				DrawAxisArrow(dl, projected[i], { x, y }, axis, g, active);
			}
			dl->AddText({ projected[i].x + 9 * g, projected[i].y }, color, SceneJointLabel(i).c_str());
		}
	}

	int Photomode::PropArrowAt(const PmCameraPose& camera, const std::array<float, 3>& pos, double arm, float x, float y, float& sx, float& sy) const
	{
		const float g = Gui();
		float bx, by;
		if (!ViewProject(camera, pos[0], pos[1], pos[2], bx, by) || std::hypot(x - bx, y - by) <= 22 * g) return -1;  // the ring is a free move
		int   best = -1;
		float bestD = 9 * g;  // ESTIMATE: how near the arrow's line a click counts (pixels at GUI scale 1)
		for (int a = 0; a < 3; ++a) {
			double ep[3]{ pos[0], pos[1], pos[2] };
			ep[a] += arm;
			float ex, ey;
			if (!ViewProject(camera, ep[0], ep[1], ep[2], ex, ey)) continue;
			const float vx = ex - bx, vy = ey - by, len2 = vx * vx + vy * vy;
			if (len2 < 25 * g * g) continue;  // pointing at the camera: no line to grab
			const float t = std::clamp(((x - bx) * vx + (y - by) * vy) / len2, 0.0F, 1.15F);
			const float d = std::hypot(x - (bx + vx * t), y - (by + vy * t));
			if (d < bestD) bestD = d, best = a, sx = vx, sy = vy;
		}
		return best;
	}

	void Photomode::UpdateSceneDrag(float x, float y)
	{
		if (_studioPropDrag != 0) {
			if (!_panelOpen || _clean || ActiveTabName() != "Studio" || !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
				_studioPropDrag = 0;
				_studioPropAxis = -1;
				return;
			}
			if (_studioPropAxis >= 0) {  // along one axis: the pointer's travel along the arrow on screen, in the arrow's world length
				const float len2 = std::max(1.0F, _studioPropAxisSX * _studioPropAxisSX + _studioPropAxisSY * _studioPropAxisSY);
				const float t = ((x - _studioPropDragX) * _studioPropAxisSX + (y - _studioPropDragY) * _studioPropAxisSY) / len2;
				auto& pos = _studioPropDrag == 1 ? _backdropPos : FxDragPos();
				pos = _studioPropDragPos;
				pos[static_cast<std::size_t>(_studioPropAxis)] += t * _studioPropAxisLen;
				if (_studioPropDrag == 1) _backdropOrigin = _backdropPos;
				return;
			}
			PmCameraPose camera{};
			if (GetViewCamera(camera)) {
				const auto forward = cam::Forward(PoseOf(camera));
				const auto& p = _studioPropDragPos;
				const double depth = (p[0] - camera.position[0]) * forward.x + (p[1] - camera.position[1]) * forward.y +
					(p[2] - camera.position[2]) * forward.z;
				const double scale = 2 * std::max(0.2, depth) * std::tan(camera.hfovDeg * kRad / 2) / std::max(1.0F, _view.w);
				const float dx = x - _studioPropDragX, dy = y - _studioPropDragY;
				if (_studioPropDrag == 1) {
					if (_studioPropDragShift) _backdropYaw = std::remainder(_studioPropDragYaw + dx / Gui(), 360.0F);
					else if (_studioPropDragCtrl) _backdropPos[2] = _studioPropDragPos[2] - static_cast<float>(dy * scale);
					else {
						const double yaw = camera.yaw * kRad;
						_backdropPos[0] = _studioPropDragPos[0] + static_cast<float>((-std::sin(yaw) * dx - std::cos(yaw) * dy) * scale);
						_backdropPos[1] = _studioPropDragPos[1] + static_cast<float>((std::cos(yaw) * dx - std::sin(yaw) * dy) * scale);
					}
					_backdropOrigin = _backdropPos;
				} else if (_studioPropDrag == 2) {
					if (_studioPropDragShift) FxDragRadius() = std::clamp(_studioPropDragYaw * std::exp(dx * 0.006F / Gui()), 0.05F, 30.0F);
					else if (_studioPropDragCtrl) FxDragPos()[2] = _studioPropDragPos[2] - static_cast<float>(dy * scale);
					else {
						const double yaw = camera.yaw * kRad;
						FxDragPos()[0] = _studioPropDragPos[0] + static_cast<float>((-std::sin(yaw) * dx - std::cos(yaw) * dy) * scale);
						FxDragPos()[1] = _studioPropDragPos[1] + static_cast<float>((std::cos(yaw) * dx - std::sin(yaw) * dy) * scale);
					}
				}
			}
			return;
		}
		if (!_sceneDrag) return;
		if (!_panelOpen || _clean || ActiveTabName() != "Studio") {
			_sceneDrag.reset();
			return;
		}
		auto& drag = *_sceneDrag;
		PmCameraPose camera{};
		if (GetViewCamera(camera)) {
			const auto forward = cam::Forward(PoseOf(camera));
			const auto& p = drag.start.position;
			const double depth = (p[0] - camera.position[0]) * forward.x + (p[1] - camera.position[1]) * forward.y +
				(p[2] - camera.position[2]) * forward.z;
			const double scale = 2 * std::max(0.0, depth) * std::tan(camera.hfovDeg * kRad / 2) / std::max(1.0F, _view.w);
			const float dx = x - drag.x, dy = y - drag.y;
			drag.preview = drag.start;
			if (std::hypot(dx, dy) > 3 * Gui()) {
				if (drag.turn) drag.preview.yaw = std::remainder(drag.start.yaw + dx / Gui(), 360.0F);
				else if (drag.height) drag.preview.position[2] -= static_cast<float>(dy * scale);
				else {
					const double yaw = camera.yaw * kRad;
					drag.preview.position[0] += static_cast<float>((-std::sin(yaw) * dx - std::cos(yaw) * dy) * scale);
					drag.preview.position[1] += static_cast<float>((std::cos(yaw) * dx - std::sin(yaw) * dy) * scale);
				}
			}
		}
		const auto it = std::ranges::find(_sceneActors, drag.start.id, &hookshot::SceneActor::id);
		if (it != _sceneActors.end() && it->heldBy) {  // held: the hand places it (a drag only selects it)
			if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) _sceneDrag.reset();
			return;
		}
		if (it != _sceneActors.end() && (it->position != drag.preview.position || it->yaw != drag.preview.yaw)) {
			if (it->position[2] != drag.preview.position[2]) it->holdHeight = true;  // raised / lowered by hand: stays there
			if (it->hasRotQuat && it->yaw != drag.preview.yaw)
				hookshot::ApplyActorRotDelta(*it, it->rotBaseYaw, 1, std::remainder(drag.preview.yaw - it->yaw, 360.0F));
			it->position = drag.preview.position;
			it->yaw = drag.preview.yaw;
		}
		if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) return;
		if (it != _sceneActors.end() && drag.turn) hookshot::NormalizeActorRot(*it);  // a turn that left only a plain yaw
		if (_groundRetryId == drag.start.id && drag.preview.position != drag.start.position) _groundRetryId = -1;  // the user placed it
		// dropped after a plain move: put it on the ground where it landed (the user: "shopkeeper still floats" after a drag)
		// (no ground after a move: characters and items stay wherever they are put, in the air too; only a new one is put
		// on the ground. the user 2026-11-27: "characters i put up in the air should also stay up, they should just SPAWN on the ground")
		if (_groundId == drag.start.id && drag.preview.position != drag.start.position) _groundId = -1;
		_sceneDrag.reset();
	}

	bool Photomode::GroundNear(const PmCameraPose& camera, const float* grid, const std::array<float, 4>& win, double x, double y,
		double reachM, double& ground, int& samples) const
	{
		const auto   pose = PoseOf(camera);
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double tx = std::tan(camera.hfovDeg * kRad / 2), ty = tx * _view.h / std::max(1.0F, _view.w), upm = Upm(camera);
		std::vector<double> zs;
		for (int i = 0; i < 64; ++i) {
			if (grid[i] < 0) continue;
			const double m = DepthToMetres(grid[i]);
			if (!(m > 0.2 && m < 40)) continue;
			const double gu = win[0] + (win[2] - win[0]) * (((i % 8) + 0.5) / 8.0), gv = win[1] + (win[3] - win[1]) * (((i / 8) + 0.5) / 8.0);
			const double nx = (gu * 2 - 1) * tx, ny = (1 - gv * 2) * ty;
			const double px = camera.position[0] + (f.x + r.x * nx + u.x * ny) * m * upm;
			const double py = camera.position[1] + (f.y + r.y * nx + u.y * ny) * m * upm;
			const double pz = camera.position[2] + (f.z + r.z * nx + u.z * ny) * m * upm;
			if (std::hypot(px - x, py - y) < reachM * upm) zs.push_back(pz);
		}
		samples = static_cast<int>(zs.size());
		if (zs.size() < 5) return false;  // ESTIMATE: 5 of the window's 64 (3 once put a character on a step)
		// the floor is the lowest cluster: steps, walls and bodies (the character's own) only give higher points.
		// ESTIMATE: a cluster is 0.25 m deep.
		std::ranges::sort(zs);
		std::size_t low = 1;
		while (low < zs.size() && zs[low] - zs.front() < 0.25 * upm) ++low;
		ground = zs[(low - 1) / 2];
		return true;
	}

	void Photomode::UpdateSceneGround()
	{
		if (_groundId < 0) {
			if (_groundRetryId < 0) return;
			const double now = NowSeconds();
			if (now > _groundRetryEnd) _groundRetryId = -1;
			else if (now >= _groundRetryAt) RequestGround(_groundRetryId);
			return;
		}
		const auto it = std::ranges::find(_sceneActors, _groundId, &hookshot::SceneActor::id);
		PmCameraPose camera{};
		const bool retry = _groundId == _groundRetryId;
		bool settled = false;  // put down, or a floor found that isn't believable: no more tries
		const auto finish = [&] {
			if (retry) {
				if (settled || it == _sceneActors.end()) _groundRetryId = -1;
				else _groundRetryAt = NowSeconds() + 1.0;
			}
			_groundId = -1;
			_groundWin = { 0, 0, 1, 1 };
			vkdepth::SetGridWindow(0, 0, 1, 1);
		};
		if (it == _sceneActors.end() || !_renderer || !_depthEnabled || !GetViewCamera(camera)) return finish();
		const auto   pose = PoseOf(camera);
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double tx = std::tan(camera.hfovDeg * kRad / 2), ty = tx * _view.h / std::max(1.0F, _view.w), upm = Upm(camera);
		if (_groundFrames == 0) {
			// the grid window: 1.2 m either side of the feet, from 0.4 m above them to 2 m below (a floating
			// character's floor shows below its feet). ESTIMATE sizes.
			const double dx = it->position[0] - camera.position[0], dy = it->position[1] - camera.position[1], dz = it->position[2] - camera.position[2];
			const double d = dx * f.x + dy * f.y + dz * f.z;
			if (d < 0.3 * upm) return finish();
			const double uc = ((dx * r.x + dy * r.y + dz * r.z) / d / tx + 1) / 2, vc = (1 - (dx * u.x + dy * u.y + dz * u.z) / d / ty) / 2;
			const double du = upm / (2 * tx * d), dv = upm / (2 * ty * d);
			_groundWin = { static_cast<float>(std::clamp(uc - 1.2 * du, 0.0, 0.95)), static_cast<float>(std::clamp(vc - 0.4 * dv, 0.0, 0.95)),
				static_cast<float>(std::clamp(uc + 1.2 * du, 0.05, 1.0)), static_cast<float>(std::clamp(vc + 2.0 * dv, 0.05, 1.0)) };
			if (_groundWin[2] - _groundWin[0] < 0.04F || _groundWin[3] - _groundWin[1] < 0.04F) return finish();
			vkdepth::SetGridWindow(_groundWin[0], _groundWin[1], _groundWin[2], _groundWin[3]);
		}
		if (++_groundFrames < 8) return;  // the probe reads back a few presents later. ESTIMATE: 8 frames
		float grid[64];
		double ground = 0;
		int samples = 0;
		if (_renderer->DepthGrid(grid, 64) == 64 && (GroundNear(camera, grid, _groundWin, it->position[0], it->position[1], 0.8, ground, samples) ||
			GroundNear(camera, grid, _groundWin, it->position[0], it->position[1], 1.5, ground, samples))) {
			// only a believable floor: up to 3 m down or 0.5 m up from where it was dropped. ESTIMATE limits
			const double change = ground - it->position[2];
			if (change > -3.0 * upm && change < 0.5 * upm) {
				log::Info("scene: character {} put on the ground at {:.2f} (was {:.2f}, {} depth samples)", _groundId, ground, it->position[2], samples);
				it->position[2] = static_cast<float>(ground);
				it->holdHeight = false;
				// not a step to undo: the same goes into undo's starting point (only these two values, so a slider drag that
				// is going on at this moment still gets its own step)
				if (const auto snap = std::ranges::find(_sceneLastSnap, it->id, &hookshot::SceneActor::id); snap != _sceneLastSnap.end())
					snap->position[2] = it->position[2], snap->holdHeight = false;
			} else
				log::Info("scene: ground under character {} at {:.2f} is too far from {:.2f}; left where it is", _groundId, ground, it->position[2]);
			settled = true;
		} else if (!retry || _groundRetryAt == 0)
			log::Info("scene: no ground found under character {} ({} depth samples near it){}", _groundId, samples,
				retry ? "; trying again while it comes into view" : "");
		finish();
	}

	void Photomode::DrawSceneActors(ImDrawList* dl, float g) const
	{
		PmCameraPose camera{};
		if (!_panelOpen || ActiveTabName() != "Studio" || !GetShownCamera(camera)) return;
		if (SceneJointTarget()) {
			DrawSceneJoints(dl, g, camera);
			return;
		}
		// Hide actor selection circles while inside an actor's pose/face editing menu, and while actively flying (prevents Frame Gen lag float)
		if (_sceneEditing || (!_sceneDrag && hookshot::MovedWithin(120))) return;
		for (std::size_t i = 0; i < _sceneActors.size(); ++i) {
			const auto& actor = _sceneActors[i];
			auto p = actor.position;
			const hookshot::SceneActor* preview = nullptr;
			if (_sceneDrag && _sceneDrag->start.id == actor.id) preview = &_sceneDrag->preview;
			else if (_sceneSliderPreview && _sceneSliderPreview->id == actor.id) preview = &*_sceneSliderPreview;
			if (preview) p = preview->position;
			else (void)hookshot::SceneActorPosition(actor.id, p);
			float x, y;
			if (!ViewProject(camera, p[0], p[1], p[2], x, y)) continue;
			const bool selected = static_cast<int>(i) == _sceneActorSel;
			const bool failed = hookshot::SceneActorFailed(actor.id);
			const auto color = failed ? IM_COL32(255, 105, 105, 255) : selected ? IM_COL32(255, 226, 77, 255) : IM_COL32(255, 255, 255, 200);
			dl->AddCircle({ x, y }, 7 * g, color, 24, 1.6F * g);
			if (failed) {
				const auto label = hookshot::SceneActorLabel(actor) + " (spawn failed)";
				dl->AddText({ x + 11 * g, y + 3 * g }, color, label.c_str());
				continue;
			}
			if (!selected) continue;
			const double yaw = (preview ? preview->yaw : actor.yaw) * kRad;
			const double arm = Upm(camera) * 0.9;
			float endX, endY;
			if (ViewProject(camera, p[0] + std::cos(yaw) * arm, p[1] + std::sin(yaw) * arm, p[2], endX, endY))
				dl->AddLine({ x, y }, { endX, endY }, color, 1.6F * g);
			dl->AddText({ x + 11 * g, y + 3 * g }, color, hookshot::SceneActorLabel(actor).c_str());
		}
		// 3D Draggable Backdrop Wall Gizmo (only while the Backdrop tab is open: the user 2026-11-29 "backdrop handles should go
		// away when im not actively selecting it")
		if (BackdropGizmo()) {
			float bx, by;
			if (ViewProject(camera, _backdropPos[0], _backdropPos[1], _backdropPos[2], bx, by)) {
				const bool active = _studioPropDrag == 1;
				const ImU32 col = active ? IM_COL32(120, 220, 255, 255) : IM_COL32(255, 226, 77, 235);
				const double upm = Upm(camera);
				const double arm = upm * 0.6;
				for (int a = 0; a < 3; ++a) {
					double ep[3]{ _backdropPos[0], _backdropPos[1], _backdropPos[2] };
					ep[a] += arm;
					float ex, ey;
					if (ViewProject(camera, ep[0], ep[1], ep[2], ex, ey)) DrawAxisArrow(dl, { bx, by }, { ex, ey }, a, g, active);
				}
				dl->AddCircleFilled({ bx, by }, 7 * g, IM_COL32(20, 22, 28, 220));
				dl->AddCircle({ bx, by }, 9 * g, col, 24, 2.0F * g);
				dl->AddText({ bx + 13 * g, by - 7 * g }, col, "Backdrop (drag / Shift: turn / Ctrl: height)");
			}
		}
		// 3D Draggable Action FX Gizmo (Explosion / Smoke / Sparks)
		if (const SceneFx* sfx = SelFx()) {
			float fxX, fxY;
			if (ViewProject(camera, sfx->pos[0], sfx->pos[1], sfx->pos[2], fxX, fxY)) {
				const bool active = _studioPropDrag == 2;
				const ImU32 col = active ? IM_COL32(120, 220, 255, 255) : IM_COL32(255, 145, 55, 245);
				const double upm = Upm(camera);
				const double arm = upm * 0.5;
				for (int a = 0; a < 3; ++a) {
					double ep[3]{ sfx->pos[0], sfx->pos[1], sfx->pos[2] };
					ep[a] += arm;
					float ex, ey;
					if (ViewProject(camera, ep[0], ep[1], ep[2], ex, ey)) DrawAxisArrow(dl, { fxX, fxY }, { ex, ey }, a, g, active);
				}
				dl->AddCircleFilled({ fxX, fxY }, 7 * g, IM_COL32(255, 110, 30, 200));
				dl->AddCircle({ fxX, fxY }, 10 * g, col, 24, 2.0F * g);
				dl->AddText({ fxX + 13 * g, fxY - 7 * g }, col, std::format("{} (drag / Shift: size / Ctrl: height)", kSceneFxNames[std::clamp(sfx->type, 0, 7)]).c_str());
			}
		}
	}

	// A new light near the subject (the focus point, at the depth the buffer gives there; else 3 m ahead), on the camera's left
	// and a little up for a key light, on its right for the next one, behind the subject for a rim; aimed at the subject.
	bool Photomode::AddWorldLight(int type)
	{
		if (_wl.size() >= static_cast<std::size_t>(sl::kMaxLights)) {
			Notify(std::format("{} lights is the most", sl::kMaxLights), true);
			return false;
		}
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) {
			Notify("Lights need the camera's place in the world (the game's adapter)", true);
			return false;
		}
		const auto   pose = PoseOf(cp);
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double upm = Upm(cp);
		double       z = 3.0;  // metres to the subject, along the view
		float        raw = 0;
		if (_renderer && _renderer->DepthProbe(raw)) {
			const double m = DepthToMetres(raw);
			if (m > 0.3 && m < 60) z = m;
		}
		const double tx = std::tan(cp.hfovDeg * kRad / 2), ty = tx * _view.h / std::max(1.0F, _view.w);
		const double nx = (_cs.focusU * 2 - 1) * tx, ny = (1 - _cs.focusV * 2) * ty;
		double       s[3];
		s[0] = cp.position[0] + (f.x + r.x * nx + u.x * ny) * z * upm;
		s[1] = cp.position[1] + (f.y + r.y * nx + u.y * ny) * z * upm;
		s[2] = cp.position[2] + (f.z + r.z * nx + u.z * ny) * z * upm;
		const double side = (_wl.size() % 2 == 0) ? -1.0 : 1.0;  // first on the camera's left, then right, ...
		const double dist = std::clamp(z * 0.5, 0.8, 2.5);
		double       off[3]{ r.x * side, r.y * side, 0 };        // sideways, along the floor
		double       back = type == 1 ? 1.0 : -1.0;              // rim: behind the subject; others: towards the camera
		const double fl = std::max(1e-6, std::hypot(f.x, f.y));
		WorldLight   w;
		for (int i = 0; i < 3; ++i) w.pos[i] = s[i];
		w.pos[0] += (off[0] * 0.8 + f.x / fl * back * 0.8) * dist * upm;
		w.pos[1] += (off[1] * 0.8 + f.y / fl * back * 0.8) * dist * upm;
		w.pos[2] += (type == 1 ? 0.4 : 0.6) * dist * upm;
		const double dx = s[0] - w.pos[0], dy = s[1] - w.pos[1], dz = s[2] - w.pos[2];
		w.yaw = static_cast<float>(std::atan2(dy, dx) / kRad);
		w.pitch = static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) / kRad);
		w.native = type != 7 && hookshot::CanUseNativeSpots();  // (go native: game lights by default; ENGINE row switches to a screen light)
		if (type == 4) {  // Softbox: wide, ultra-soft directional key light
			w.fixture = 1;
			w.look.type = sl::Type::Spot;
			w.look.power = 2.4F;  // (round 9: x 2/3 of the old defaults, judged on default settings, no grade; ESTIMATE)
			w.look.radius = static_cast<float>(std::max(3.5, dist * 2.6));
			w.look.coneDeg = 62.0F;
			w.look.soft = 0.85F;
			w.look.diffuseSoftness = 0.95F;
		} else if (type == 5) {  // Ring Light: directional beauty wrap fill shining forward from the ring
			w.fixture = 2;
			const double ringBack = std::clamp(z * 0.45, 0.7, 1.8);
			w.pos[0] = s[0] - f.x * ringBack * upm;
			w.pos[1] = s[1] - f.y * ringBack * upm;
			w.pos[2] = s[2] - f.z * ringBack * upm + 0.12 * upm;
			const double rdx = s[0] - w.pos[0], rdy = s[1] - w.pos[1], rdz = s[2] - w.pos[2];
			w.yaw = static_cast<float>(std::atan2(rdy, rdx) / kRad);
			w.pitch = static_cast<float>(std::atan2(rdz, std::hypot(rdx, rdy)) / kRad);
			w.look.type = sl::Type::Spot;
			w.look.power = 1.8F;
			w.look.radius = static_cast<float>(std::clamp(z * 0.65, 2.2, 4.5));
			w.look.coneDeg = 58.0F;
			w.look.soft = 0.85F;
			w.look.diffuseSoftness = 0.94F;
		} else if (type == 6) {  // Favela Bar (CharLi-style elongated LED wash bar: starts vertical, fully rotatable via Roll)
			w.fixture = 3;
			w.roll = 90.0F;
			// (2026-11-28, Point / Ring / Favela looked alike from the front: a strip light stands square beside the subject at
			// her height, 0.9 m off, for one tall stripe of side light. Placement is an ESTIMATE, the usual strip-light spot.)
			{
				const double bd = std::clamp(z * 0.3, 0.6, 1.2);
				w.pos[0] = s[0] + r.x * side * bd * upm;
				w.pos[1] = s[1] + r.y * side * bd * upm;
				w.pos[2] = s[2];
				const double bdx = s[0] - w.pos[0], bdy = s[1] - w.pos[1];
				w.yaw = static_cast<float>(std::atan2(bdy, bdx) / kRad);
				w.pitch = 0.0F;
			}
			w.look.type = sl::Type::Spot;
			w.look.power = 2.8F;
			w.look.radius = static_cast<float>(std::clamp(dist * 2.4, 3.5, 8.0));
			w.look.coneDeg = 76.0F;
			w.look.soft = 0.94F;
			w.look.diffuseSoftness = 0.98F;
			w.look.kelvin = 5400.0F;
		} else if (type == 7) {  // ---- REFLECTOR: a panel at the subject's side, a little below the focus point, facing it ----
			// Placement (1.2 m off, 45 degrees towards the camera, 0.3 m below the focus point): ESTIMATE, the usual
			// fill-from-below spot for a hand-held reflector; drag it to the shadow side.
			const double rd = std::clamp(z * 0.4, 0.8, 1.5);
			w.pos[0] = s[0] + (r.x * side * 0.71 - f.x / fl * 0.71) * rd * upm;
			w.pos[1] = s[1] + (r.y * side * 0.71 - f.y / fl * 0.71) * rd * upm;
			w.pos[2] = s[2] - 0.3 * upm;
			const double rdx = s[0] - w.pos[0], rdy = s[1] - w.pos[1], rdz = s[2] - w.pos[2];
			w.yaw = static_cast<float>(std::atan2(rdy, rdx) / kRad);
			w.pitch = static_cast<float>(std::atan2(rdz, std::hypot(rdx, rdy)) / kRad);
			w.fixture = 4;
			w.look.power = 1.0F;   // Strength 100 %
			w.look.radius = 3.0F;  // (unused by a reflector)
			ApplyReflector(w.look, w.reflSurface, w.reflSize);
		} else {
			w.fixture = 0;
			w.look.type = static_cast<sl::Type>(std::clamp(type, 0, 2));
			w.look.power = type >= 2 ? 2.7F : type == 1 ? 2.5F : 2.0F;
			w.look.radius = static_cast<float>(std::max(2.0, dist * 2.0));
			// (the user 2026-11-27, types looked alike: a Spot is a tight beam with a crisp edge, a Rim tighter still. ESTIMATES, look choices.)
			w.look.coneDeg = type == 2 ? 20.0F : type == 1 ? 16.0F : 25.0F;
			w.look.soft = type == 2 ? 0.15F : type == 1 ? 0.3F : 0.5F;
			if (type == 0) {
				// A bare bulb: tungsten colour (a household incandescent bulb is about 2700 K) and close to the subject, so its
				// fall-off shows across the body. The distance is an ESTIMATE (look choice).
				w.look.kelvin = 2700.0F;
				const double pd = std::clamp(z * 0.3, 0.6, 1.2);
				w.pos[0] = s[0] + (r.x * side * 0.7 - f.x / fl * 0.7) * pd * upm;
				w.pos[1] = s[1] + (r.y * side * 0.7 - f.y / fl * 0.7) * pd * upm;
				w.pos[2] = s[2] + 0.25 * pd * upm;
				const double pdx = s[0] - w.pos[0], pdy = s[1] - w.pos[1], pdz = s[2] - w.pos[2];
				w.yaw = static_cast<float>(std::atan2(pdy, pdx) / kRad);
				w.pitch = static_cast<float>(std::atan2(pdz, std::hypot(pdx, pdy)) / kRad);
			}
		}
		w.look.shadow = !w.native;  // lights pass (2026-11-26): new lights cast a shadow through the depth buffer (SHADOW row)
		w.spawnRange = w.look.radius;
		w.spawnYaw = w.yaw;
		w.spawnPitch = w.pitch;
		w.spawnDistance = static_cast<float>(std::hypot(w.pos[0] - cp.position[0], w.pos[1] - cp.position[1], w.pos[2] - cp.position[2]) / upm);
		if (_wl.empty()) _rigGain = _stats.valid ? static_cast<float>(std::clamp(6.0 * _stats.meanLuma, 1.0, 3.0)) : 2.0F;  // (as the presets: a sunlit scene needs more)
		_wl.push_back(w);
		_wlSel = static_cast<int>(_wl.size()) - 1;
		log::Info("lights: added {} light {} at ({:.2f}, {:.2f}, {:.2f}), subject {:.2f} m away", WorldLightName(w.look.type, w.native, w.fixture), _wlSel + 1, w.pos[0], w.pos[1], w.pos[2], z);
		Notify(std::format("{} {} added: drag fixture or arrows to move it", WorldLightName(w.look.type, w.native, w.fixture), _wlSel + 1));
		return true;
	}

	void Photomode::ApplyWorldLightPreset(int preset)
	{
		PmCameraPose cp{};
		double s[3]{}, z = 3.0;
		if (!GetViewCamera(cp) || !WlSubject(cp, s, z)) return;
		const auto pose = PoseOf(cp);
		const auto f = cam::Forward(pose), r = cam::Right(pose);
		const double upm = Upm(cp);
		const double fl = std::max(1e-6, std::hypot(f.x, f.y));
		const double fx = f.x / fl, fy = f.y / fl;
		const double dist = std::clamp(z * 0.55, 1.1, 2.8);

		_wl.clear();
		_wlSel = -1;
		_wlDrag = {};
		_rigGain = _stats.valid ? static_cast<float>(std::clamp(6.0 * _stats.meanLuma, 1.0, 3.0)) : 2.0F;

		auto place = [&](sl::Type type, double sideM, double fwdM, double upM, float power, float radius,
			float kelvin, float hue, float sat, float coneDeg = 35.0F, float soft = 0.6F, bool shadow = false) {
			if (_wl.size() >= sl::kMaxLights) return;
			WorldLight w;
			w.pos[0] = s[0] + (r.x * sideM + fx * fwdM) * upm;
			w.pos[1] = s[1] + (r.y * sideM + fy * fwdM) * upm;
			w.pos[2] = s[2] + upM * upm;
			const double dx = s[0] - w.pos[0], dy = s[1] - w.pos[1], dz = s[2] - w.pos[2];
			w.yaw = static_cast<float>(std::atan2(dy, dx) / kRad);
			w.pitch = static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) / kRad);
			w.look.type = type;
			w.look.power = power;
			w.look.radius = radius;
			w.look.kelvin = kelvin;
			w.look.hue = hue;
			w.look.sat = sat;
			w.look.coneDeg = coneDeg;
			w.look.soft = soft;
			w.look.shadow = shadow;
			w.spawnRange = radius;
			w.spawnYaw = w.yaw;
			w.spawnPitch = w.pitch;
			w.spawnDistance = static_cast<float>(std::hypot(w.pos[0] - cp.position[0], w.pos[1] - cp.position[1], w.pos[2] - cp.position[2]) / upm);
			_wl.push_back(w);
		};

		if (preset == 1) {  // 3-Point Portrait
			place(sl::Type::Spot, -dist * 0.9, -dist * 0.8, dist * 0.7, 4.8F, 5.0F, 4800.0F, 0, 0, 52.0F, 0.75F);
			place(sl::Type::Soft, dist * 1.1, -dist * 0.6, dist * 0.2, 2.2F, 4.5F, 6800.0F, 0, 0);
			place(sl::Type::Rim, dist * 0.5, dist * 0.9, dist * 0.8, 3.4F, 4.0F, 6200.0F, 0, 0);
			_rig.ambient = 0.80F;
			Notify("Applied 3-Point Portrait lighting");
		} else if (preset == 2) {  // Cyberpunk Neon
			place(sl::Type::Spot, -dist * 0.95, -dist * 0.6, dist * 0.5, 6.2F, 5.5F, 5600.0F, 320.0F, 0.90F, 50.0F, 0.70F);
			place(sl::Type::Rim, dist * 0.95, dist * 0.5, dist * 0.5, 5.8F, 5.5F, 5600.0F, 190.0F, 0.92F);
			_rig.ambient = 0.45F;
			Notify("Applied Cyberpunk Neon lighting");
		} else if (preset == 3) {  // Film Noir
			place(sl::Type::Spot, -dist * 1.1, -dist * 0.5, dist * 0.95, 7.5F, 6.0F, 5200.0F, 0, 0, 28.0F, 0.25F, true);
			_rig.contact = 0.75F;
			_rig.ambient = 0.25F;
			Notify("Applied Film Noir lighting");
		} else if (preset == 4) {  // Golden Hour
			place(sl::Type::Spot, -dist * 1.3, -dist * 0.4, dist * 0.45, 5.6F, 7.0F, 3400.0F, 0, 0, 60.0F, 0.80F);
			place(sl::Type::Soft, dist * 1.2, -dist * 0.5, dist * 0.9, 2.0F, 6.0F, 8200.0F, 0, 0);
			_rig.ambient = 0.85F;
			Notify("Applied Golden Hour lighting");
		} else if (preset == 5) {  // Moonlight Rim
			place(sl::Type::Rim, 0.0, dist * 0.8, dist * 1.2, 5.2F, 6.0F, 9200.0F, 215.0F, 0.35F);
			place(sl::Type::Soft, -dist * 0.8, -dist * 0.9, dist * 0.2, 1.4F, 4.5F, 7800.0F, 215.0F, 0.20F);
			_rig.ambient = 0.40F;
			Notify("Applied Moonlight Rim lighting");
		} else if (preset == 6) {  // Rembrandt
			place(sl::Type::Spot, -dist * 0.85, -dist * 0.75, dist * 0.95, 5.8F, 5.0F, 4400.0F, 0, 0, 34.0F, 0.45F, true);
			place(sl::Type::Soft, dist * 1.0, -dist * 0.7, -dist * 0.1, 1.5F, 4.0F, 4800.0F, 0, 0);
			_rig.contact = 0.65F;
			_rig.ambient = 0.55F;
			Notify("Applied Rembrandt lighting");
		}
		if (!_wl.empty()) _wlSel = 0;
		++_rigVersion;
	}

	void Photomode::DeleteWorldLight(int i)
	{
		if (i < 0 || i >= static_cast<int>(_wl.size())) return;
		_wl.erase(_wl.begin() + i);
		_wlSel = _wl.empty() ? -1 : std::clamp(_wlSel, 0, static_cast<int>(_wl.size()) - 1);
		_wlDrag = {};
	}

	void Photomode::NudgeWorldLight(int axis, double metres)
	{
		if (_wlSel < 0 || _wlSel >= static_cast<int>(_wl.size())) return;
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) return;
		const auto pose = PoseOf(cp);
		auto       a = axis == 0 ? cam::Right(pose) : axis == 1 ? cam::Vec3{ 0, 0, 1 } : cam::Forward(pose);
		if (axis == 2) {  // forward along the floor
			const double l = std::max(1e-6, std::hypot(a.x, a.y));
			a = { a.x / l, a.y / l, 0 };
		}
		auto& w = _wl[static_cast<std::size_t>(_wlSel)];
		w.pos[0] += a.x * metres * Upm(cp);
		w.pos[1] += a.y * metres * Upm(cp);
		w.pos[2] += a.z * metres * Upm(cp);
	}

	// ---- lights pass (2026-11-26): Snap to Camera and the character mask ------------------------------------------------

	void Photomode::SetWorldLightFollow(int i, bool on)
	{
		if (i < 0 || i >= static_cast<int>(_wl.size())) return;
		auto& w = _wl[static_cast<std::size_t>(i)];
		if (w.follow == on) return;
		w.follow = on;
		PmCameraPose cp{};
		if (!on || !GetViewCamera(cp)) return;  // off: the light stays where the camera last put it
		// On the camera, a hand's width above the lens (like a light on the hot shoe). ESTIMATE: 0.12 m up, a look choice.
		w.followOff[0] = 0, w.followOff[1] = 0.12F, w.followOff[2] = 0;
		FollowCameraLights(TiledActive() && _tiled.pan ? _tiled.base : cp);
	}

	void Photomode::FollowCameraLights(const PmCameraPose& cp)
	{
		const auto   pose = PoseOf(cp);
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double upm = Upm(cp);
		for (auto& w : _wl) {
			if (!w.follow) continue;
			const double o[3]{ w.followOff[0] * upm, w.followOff[1] * upm, w.followOff[2] * upm };
			w.pos[0] = cp.position[0] + r.x * o[0] + u.x * o[1] + f.x * o[2];
			w.pos[1] = cp.position[1] + r.y * o[0] + u.y * o[1] + f.y * o[2];
			w.pos[2] = cp.position[2] + r.z * o[0] + u.z * o[1] + f.z * o[2];
			w.yaw = static_cast<float>(cp.yaw), w.pitch = static_cast<float>(cp.pitch);  // (as MOVE TO CAMERA: Aim(yaw, pitch) = the view)
		}
	}

	// The "characters" of the lighting mode: every Studio character as capsules along its body joints (Waist .. Ankle,
	// shoulder .. wrist, neck, head), and Link as one upright capsule at his position. The shader marks a pixel as a
	// character when its depth-buffer position lies inside one. Why this source: these joints are the game's own skeleton
	// (read every frame for the Studio gizmo), they are in the same world space as the camera, and depth keeps a wall
	// behind a character out of the mask. The game's stencil / G-buffer (if it marks characters) was not looked into, so
	// characters the game placed itself (townspeople) are NOT in the mask.
	void Photomode::CharacterCapsules(const PmCameraPose& cp, sl::Rig& rig) const
	{
		rig.capsuleCount = 0;
		const auto   pose = PoseOf(cp);
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double upm = Upm(cp);
		auto view = [&](const double w[3], float out[3]) {
			const double d[3]{ (w[0] - cp.position[0]) / upm, (w[1] - cp.position[1]) / upm, (w[2] - cp.position[2]) / upm };
			out[0] = static_cast<float>(d[0] * r.x + d[1] * r.y + d[2] * r.z);
			out[1] = static_cast<float>(d[0] * u.x + d[1] * u.y + d[2] * u.z);
			out[2] = static_cast<float>(d[0] * f.x + d[1] * f.y + d[2] * f.z);
		};
		int group = 0;  // (lights round 10: one group per character, see sl::Capsule::group)
		auto add = [&](const double a[3], const double b[3], float radius, float radiusB = -1) {
			if (rig.capsuleCount >= sl::kMaxCapsules) return;
			auto& c = rig.capsules[static_cast<std::size_t>(rig.capsuleCount++)];
			c.group = group;
			view(a, c.a), view(b, c.b);
			c.radius = radius;
			c.radiusB = radiusB;
		};
		rig.up[0] = static_cast<float>(r.z), rig.up[1] = static_cast<float>(u.z), rig.up[2] = static_cast<float>(f.z);  // world Z in view space
		// Capsule radii per bone (metres). ESTIMATES (look choices, roomy so clothes and hair fall inside): torso 0.20,
		// head 0.16, upper arm / thigh 0.10, forearm / shin 0.08; a skirt / tunic is covered by the hip-to-knee capsules.
		auto radiusOf = [](int joint) {
			switch (joint) {
			case 1: case 2: return 0.20F;            // waist -> lower spine, lower -> upper spine
			case 3: return 0.12F;                     // upper spine -> neck
			case 4: return 0.16F;                     // neck -> head
			case 5: case 8: return 0.13F;             // upper spine -> shoulder
			case 6: case 9: case 11: case 14: return 0.10F;  // shoulder -> elbow, waist -> hip
			case 12: case 15: return 0.13F;           // hip -> knee (dress / tunic room)
			default: return 0.08F;                    // forearms, shins
			}
		};
		for (const auto& actor : _sceneActors) {
			if (actor.asset == 0) continue;  // (the bed: a prop, not a character)
			++group;
			hookshot::SceneJointPoints points;
			if (!hookshot::SceneActorJoints(actor.id, points)) {
				// joints not read yet (added with time frozen): one upright capsule at its place. ESTIMATE 1.7 m tall, 0.35 m round
				std::array<float, 3> p = actor.position;
				(void)hookshot::SceneActorPosition(actor.id, p);
				const double feet[3]{ p[0], p[1], p[2] + 0.3 * upm }, head[3]{ p[0], p[1], p[2] + 1.45 * upm };
				add(feet, head, 0.35F);
				continue;
			}
			if (points[0].valid && points[13].valid && points[16].valid) {
				// A dress or long tunic: a round cone from the waist (0.22 m) widening to the hem (0.45 m) just above the floor between
				// the ankles. ESTIMATES from Zelda's dress in the lab (2026-11-26); on slim legs it is wider than the character round
				// the shins. Flat ground inside it is left out by the shader (surfaces facing up).
				const auto& w0 = points[0].position;
				const auto& l = points[13].position;
				const auto& r = points[16].position;
				const double waist[3]{ w0[0], w0[1], w0[2] }, hem[3]{ (l[0] + r[0]) / 2, (l[1] + r[1]) / 2, (l[2] + r[2]) / 2 + 0.12 * upm };
				add(waist, hem, 0.22F, 0.45F);
			}
			for (std::size_t j = 1; j < 17 && j < points.size(); ++j) {
				const int parent = hookshot::kSceneJoints[j].parent;
				if (parent < 0 || !points[j].valid || !points[static_cast<std::size_t>(parent)].valid) continue;
				const auto& pa = points[static_cast<std::size_t>(parent)].position;
				const auto& pb = points[j].position;
				const double a[3]{ pa[0], pa[1], pa[2] }, b[3]{ pb[0], pb[1], pb[2] };
				add(a, b, radiusOf(static_cast<int>(j)));
				if (j == 4) {  // the head bone sits at the neck's top: a sphere a little above it holds the skull and hair
					const double top[3]{ pb[0], pb[1], pb[2] + 0.12 * upm };  // ESTIMATE 0.12 m
					add(b, top, 0.15F);
				}
				if (j == 13 || j == 16) {  // ankle -> the ground under it (feet). ESTIMATE 0.08 m down
					const double foot[3]{ pb[0], pb[1], pb[2] - 0.08 * upm };
					add(b, foot, 0.09F);
				}
			}
			// a rig without the human joints (a monster): a capsule along each of its own bones. ESTIMATE 0.10 m round
			if (!points[0].valid)
				for (std::size_t j = hookshot::kSceneJoints.size(); j < points.size(); ++j) {
					hookshot::SceneJointInfo info;
					if (!points[j].valid || !hookshot::SceneActorJointInfo(actor.id, j, info) || info.parent < 0 ||
						static_cast<std::size_t>(info.parent) >= points.size() || !points[static_cast<std::size_t>(info.parent)].valid) continue;
					const auto& pa = points[static_cast<std::size_t>(info.parent)].position;
					const auto& pb = points[j].position;
					const double a[3]{ pa[0], pa[1], pa[2] }, b[3]{ pb[0], pb[1], pb[2] };
					add(a, b, 0.10F);
				}
		}
		std::array<float, 3> link{};
		if (!_hidePlayer && hookshot::PlayerPosition(link)) {
			// Link: his joints are not read; one upright capsule from his feet. ESTIMATE: 1.55 m tall (adult; a child is in it
			// too, with room above), 0.32 m round (shield and sword on his back included).
			++group;
			const double feet[3]{ link[0], link[1], link[2] + 0.25 * upm }, head[3]{ link[0], link[1], link[2] + 1.30 * upm };
			add(feet, head, 0.32F);
		}
	}

	void Photomode::UpdateWorldLights()
	{
		if (_wl.empty()) {
			hookshot::SetNativeSpots({});
			if (_rig.absolute) {  // the last light went: no lights in the shader either
				_rig.absolute = false;
				_rig.count = 0;
				_rig.liftCount = 0;
				++_rigVersion;
			}
			return;
		}
		PmCameraPose cp{};
		if (!_cameraOn || !GetViewCamera(cp)) {
			hookshot::SetNativeSpots({});
			return;
		}
		FollowCameraLights(TiledActive() && _tiled.pan ? _tiled.base : cp);
		// The lights go into view space with the camera the picture on screen was DRAWN from (a few presents behind the one
		// just requested), as the weather does since 2026-11-28 19:00: with the requested camera the lights ran ahead of the
		// world while the view turned and caught up when it stopped (the user 2026-11-28: "the lights move around weird again,
		// its kinda like how the sky was moving with the storm clouds earlier"). The game's own spots are placed in the world
		// and were never affected.
		if (PmCameraPose shown{}; GetShownCamera(shown)) cp = shown;
		const auto   pose = PoseOf(cp);
		const auto   f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		const double upm = Upm(cp);
		sl::Rig      next = _rig;
		next.absolute = true;
		next.autoSubject = false;
		next.count = 0;
		next.liftCount = 0;
		std::array<hookshot::NativeSpot, hookshot::kMaxNativeSpots> nativeSpots{};
		std::size_t nativeCount = 0;
		// A Favela Bar is drawn as two lights. With the six slots nearly full that pushed the lights after it out of the
		// picture without a word, so a bar only gets its second slot when every light still fits.
		int slotsLeft = sl::kMaxLights;
		for (const auto& w : _wl)
			if (w.on && !(w.native && hookshot::CanUseNativeSpots())) --slotsLeft;
		for (const auto& w : _wl) {
			if (!w.on) continue;  // (STATE Off in the LIGHTING window)
			sl::Light    l = w.look;
			const auto   a = Aim(w.yaw, w.pitch);
			if (w.fixture == 4) {  // ---- REFLECTOR: what the other lights put on its face (the scene's own light: film.glsl) ----
				ApplyReflector(l, w.reflSurface, w.reflSize);
				double in[3]{};
				for (const auto& o : _wl) {
					if (&o == &w || !o.on || o.fixture == 4) continue;  // (no bounce of a bounce)
					const double L[3]{ (o.pos[0] - w.pos[0]) / upm, (o.pos[1] - w.pos[1]) / upm, (o.pos[2] - w.pos[2]) / upm };
					const double d2 = L[0] * L[0] + L[1] * L[1] + L[2] * L[2], d = std::sqrt(std::max(d2, 1e-6));
					const double facing = (L[0] * a.x + L[1] * a.y + L[2] * a.z) / d;  // the panel's face looks along its aim
					if (facing <= 0) continue;
					// the same fall-off as the shader's world lights (film.glsl ScreenLights), with the same gain as Pack
					const double rr = std::max(0.05F, o.look.radius), q = d2 / (9.0 * rr * rr);
					double att = std::max(0.0F, o.look.power) * _rigGain * (o.look.type == sl::Type::Rim ? 1.5 : 1.0) / (1.0 + d2 / (rr * rr));
					att *= std::clamp(1.0 - q * q, 0.0, 1.0);
					if (o.look.type == sl::Type::Spot || o.native) {
						const auto   oa = Aim(o.yaw, o.pitch);
						const double cosA = -(L[0] * oa.x + L[1] * oa.y + L[2] * oa.z) / d;
						const double outer = std::cos(std::clamp(o.look.coneDeg, 3.0F, 85.0F) * kRad);
						const double inner = std::cos(std::clamp(o.look.coneDeg * (1.0F - std::clamp(o.look.soft, 0.0F, 1.0F) * 0.9F), 1.0F, 85.0F) * kRad);
						const double t = std::clamp((cosA - outer) / std::max(1e-6, inner - outer), 0.0, 1.0);
						att *= t * t * (3 - 2 * t);
					}
					const auto c = sl::Color(o.look);
					for (int k = 0; k < 3; ++k) in[k] += c[static_cast<std::size_t>(k)] * att * facing;
				}
				for (int k = 0; k < 3; ++k) l.incident[k] = static_cast<float>(in[k]);
			}
			if (w.native && hookshot::CanUseNativeSpots()) {
				// ---- go native (2026-11-27): every light type is made of the game's own spotlights (real shading and shadows).
				// The game's point light (pool at manager +88) takes our fields but barely lights anything (lab p30), so a Point is
				// one wide spot aimed where it points. A Softbox, Ring Light or Favela Bar is several spots spread over its face:
				// their overlapping shadows make the soft edge of a large source. Sizes are ESTIMATES (look choices): softbox
				// face 0.6 m square (4 spots), ring 0.46 m across (6), bar 1.1 m long (4).
				const cam::Vec3 upRef = std::abs(a.z) < 0.92 ? cam::Vec3{ 0, 0, 1 } : cam::Vec3{ 1, 0, 0 };
				cam::Vec3 bu{ upRef.y * a.z - upRef.z * a.y, upRef.z * a.x - upRef.x * a.z, upRef.x * a.y - upRef.y * a.x };
				const double bl = std::max(1e-6, std::hypot(bu.x, bu.y, bu.z));
				bu = { bu.x / bl, bu.y / bl, bu.z / bl };
				const cam::Vec3 bv{ a.y * bu.z - a.z * bu.y, a.z * bu.x - a.x * bu.z, a.x * bu.y - a.y * bu.x };
				const double cr = std::cos(w.roll * kRad), sr = std::sin(w.roll * kRad);
				const cam::Vec3 U{ bu.x * cr + bv.x * sr, bu.y * cr + bv.y * sr, bu.z * cr + bv.z * sr };
				const cam::Vec3 V{ bv.x * cr - bu.x * sr, bv.y * cr - bu.y * sr, bv.z * cr - bu.z * sr };
				std::array<std::array<double, 2>, 36> offs{};
				int n = 1;
				// Hard vs soft (the user 2026-11-28: "a soft light should look different from a hard light"). The game spot's source size
				// (+44) does nothing (lab k56-k58), so softness = many spots over a large face: lab k58, a side light at night, the
				// keeper's floor shadow had a crisp edge with 1, 4 or 9 spots and a gradual soft edge with 5x5 over 1.0 m and 6x6 over
				// 1.4 m. Softbox = 5x5 over 1.0 m (fewer if the 40-spot budget is short), Favela = 8 along 1.1 m (soft along the bar),
				// Ring = 10 on a 0.5 m ring. Spot / Rim / Point stay single sources (crisp). Face sizes and counts: ESTIMATES.
				const int budget = static_cast<int>(nativeSpots.size() - nativeCount);
				if (w.fixture == 1) {
					int g = _softGrid >= 2 ? _softGrid : 5;  // (lab: wlight grid <n> [m])
					while (g > 2 && g * g > budget) --g;
					const double face = _softGrid >= 2 ? _softFace : 1.0;
					n = g * g;
					// (spread as a Halton (2, 3) set, not rows: in rows the 25 shadow copies lined up into a staircase, lab k59)
					const auto halton = [](int i, int b) { double f = 1, r = 0; for (; i > 0; i /= b) f /= b, r += f * (i % b); return r; };
					for (int k = 0; k < n; ++k) offs[static_cast<std::size_t>(k)] = { face * (halton(k + 1, 2) - 0.5), face * (halton(k + 1, 3) - 0.5) };
				}
				else if (w.fixture == 2) { n = 10; for (int k = 0; k < n; ++k) offs[static_cast<std::size_t>(k)] = { 0.25 * std::cos(k * 36.0 * kRad), 0.25 * std::sin(k * 36.0 * kRad) }; }
				else if (w.fixture == 3) { n = 8; for (int k = 0; k < n; ++k) offs[static_cast<std::size_t>(k)] = { 1.1 * ((k + 0.5) / n - 0.5), 0 }; }
				// (lights pass round 3: the user found the native spot "very dim even on max". Its intensity rises faster towards the top of
				// the slider: x1 at the bottom, x4 at the top, x1.75 at 50 % (lab: above x4 the game's fog glows grey). ESTIMATE: the x4.)
				// (Softbox x1.6: it sits furthest from the subject and was the weakest type in lab g31. ESTIMATE, a look choice.)
				// (round 14, the user: "dim", and "too hazy" when bright and close. With the fog bit off (adapter), lab k39 showed the default
				// Spot right at about 2x the old intensity and the old top (x4 boost) blown out at 1.3 m. Now 72 x (power / 2.7)^0.75:
				// default Spot 2.7 -> 72 (old 36), top 24 -> 371 (old 960). ESTIMATE, a look choice; replaces the round-3 curve above.)
				const float total = 72.0F * std::pow(std::max(l.power, 0.0F) / 2.7F, 0.75F) * (w.fixture == 1 ? 1.6F : 1.0F);
				const bool  point = w.fixture == 0 && l.type == sl::Type::Soft;  // (Soft = the "Point" type)
				const float outer = point ? static_cast<float>(125.0 * kRad) : static_cast<float>(2.0 * std::clamp(l.coneDeg, 3.0F, 80.0F) * kRad);
				const float inner = std::max(0.01F, outer * (point ? 0.35F : 1 - l.soft));
				// (the user 2026-11-27: "light types don't seem to change anything other than brightness". A Point is now a bare bulb: six
				// spots from one place along its own +-aim, +-U, +-V, so it also lights what is beside and behind it, the walls round it.
				// Each takes 60 % of the light's intensity (ESTIMATE, a look choice: a subject faces one or two of them).)
				const bool bulb = point;
				if (bulb) n = 6;
				const cam::Vec3 bulbDir[6]{ a, { -a.x, -a.y, -a.z }, U, { -U.x, -U.y, -U.z }, V, { -V.x, -V.y, -V.z } };
				for (int k = 0; k < n && nativeCount < nativeSpots.size(); ++k) {
					const auto& o = offs[static_cast<std::size_t>(bulb ? 0 : k)];
					const double p[3]{ w.pos[0] + (U.x * o[0] + V.x * o[1]) * upm, w.pos[1] + (U.y * o[0] + V.y * o[1]) * upm, w.pos[2] + (U.z * o[0] + V.z * o[1]) * upm };
					auto& native = nativeSpots[nativeCount++];
					const cam::Vec3 dk = bulb ? bulbDir[k] : a;
					native.position = { static_cast<float>(p[0]), static_cast<float>(p[2]), static_cast<float>(p[1]) };
					native.direction = { static_cast<float>(dk.x), static_cast<float>(dk.z), static_cast<float>(dk.y) };
					native.color = sl::Color(l);
					// (round 14: the game shrinks a spot's reach as its intensity drops (lab: radius ~ sqrt(intensity)), so an even split left
					// Softbox / Ring / Favela placed at their defaults nearly unlit (lab k40 / k41). Each spot of a cluster gets x3 its share.
					// ESTIMATE, from the k41 gain sweep.)
					// (more spots light less in total for the same sum (lab k58 floor: 4 spots 133, 25 -> 99, 36 -> 63): x (n / 4)^0.35
					// on top. ESTIMATE from those three points.)
					native.intensity = bulb ? total * 0.6F : total / static_cast<float>(n) * (n > 1 ? 3.0F * std::pow(std::max(n, 4) / 4.0F, 0.35F) : 1.0F);
					native.range = l.radius;
					native.outer = outer;
					native.inner = inner;
				}
				// night lift: where this light reaches, Realistic Exposure's night darkening is taken off (film.glsl NightLift).
				// Reach = the game's own: lab 2026-11-22 the spot's derived radius (+368) was 5.78 m at intensity 10 and 11.3-11.8 m
				// at 40, i.e. 1.83 x sqrt(intensity) (measured); a cluster's spots sit close together, so one entry at its centre.
				if (next.liftCount < sl::kMaxLifts && nativeCount > 0) {
					auto& lift = next.lifts[static_cast<std::size_t>(next.liftCount++)];
					const double d[3]{ (w.pos[0] - cp.position[0]) / upm, (w.pos[1] - cp.position[1]) / upm, (w.pos[2] - cp.position[2]) / upm };
					lift.pos[0] = static_cast<float>(d[0] * r.x + d[1] * r.y + d[2] * r.z);
					lift.pos[1] = static_cast<float>(d[0] * u.x + d[1] * u.y + d[2] * u.z);
					lift.pos[2] = static_cast<float>(d[0] * f.x + d[1] * f.y + d[2] * f.z);
					lift.dir[0] = static_cast<float>(a.x * r.x + a.y * r.y + a.z * r.z);
					lift.dir[1] = static_cast<float>(a.x * u.x + a.y * u.y + a.z * u.z);
					lift.dir[2] = static_cast<float>(a.x * f.x + a.y * f.y + a.z * f.z);
					lift.cosOuter = bulb ? -1.01F : std::cos(std::min(outer, static_cast<float>(170.0 * kRad)) * 0.5F);  // (a bulb lights all round)
					lift.cosInner = bulb ? -1.0F : std::cos(inner * 0.5F);
					lift.reach = 1.83F * std::sqrt(std::max(nativeSpots[nativeCount - 1].intensity, 0.0F)) + (n > 1 ? 0.5F : 0.0F);
				}
				// Character fill (2026-11-28, the user: "it still just looks like different brightness"). The game's lights hardly light
				// characters: lab k65, one Spot beside the keeper, face 104 -> 110 against the floor beside her 62 -> 170 (of 255), and
				// no flag at +264 / +265 / +305 / +306 / +308 changed that. So on characters (their skeleton capsules) the same light is
				// also drawn by photomode's screen light, hard for Spot / Rim (narrow falloff), soft for Softbox / Ring / Favela / Point
				// (wide falloff). The game light keeps the floor, the walls and the real shadows. Softness values: ESTIMATES.
				if (_charFill && next.count < sl::kMaxLights) {
					sl::Light cl = l;
					cl.affect = sl::Affect::Characters;
					cl.shadow = false;
					cl.power *= _charFillGain;
					cl.type = l.type == sl::Type::Rim ? sl::Type::Rim : (point || w.fixture != 0) ? sl::Type::Soft : sl::Type::Spot;
					cl.diffuseSoftness = w.fixture == 1 ? 0.95F : w.fixture == 3 ? 0.85F : w.fixture == 2 ? 0.75F : point ? 0.5F : 0.1F;
					if (w.fixture == 1 || w.fixture == 3) cl.spec = false;  // (a big source has no small bright highlight)
					const double dd[3]{ (w.pos[0] - cp.position[0]) / upm, (w.pos[1] - cp.position[1]) / upm, (w.pos[2] - cp.position[2]) / upm };
					cl.vpos[0] = static_cast<float>(dd[0] * r.x + dd[1] * r.y + dd[2] * r.z);
					cl.vpos[1] = static_cast<float>(dd[0] * u.x + dd[1] * u.y + dd[2] * u.z);
					cl.vpos[2] = static_cast<float>(dd[0] * f.x + dd[1] * f.y + dd[2] * f.z);
					cl.vdir[0] = static_cast<float>(a.x * r.x + a.y * r.y + a.z * r.z);
					cl.vdir[1] = static_cast<float>(a.x * u.x + a.y * u.y + a.z * u.z);
					cl.vdir[2] = static_cast<float>(a.x * f.x + a.y * f.y + a.z * f.z);
					next.Add(cl);
				}
				continue;
			}
			const double d[3]{ (w.pos[0] - cp.position[0]) / upm, (w.pos[1] - cp.position[1]) / upm, (w.pos[2] - cp.position[2]) / upm };
			l.vpos[0] = static_cast<float>(d[0] * r.x + d[1] * r.y + d[2] * r.z);
			l.vpos[1] = static_cast<float>(d[0] * u.x + d[1] * u.y + d[2] * u.z);
			l.vpos[2] = static_cast<float>(d[0] * f.x + d[1] * f.y + d[2] * f.z);
			l.vdir[0] = static_cast<float>(a.x * r.x + a.y * r.y + a.z * r.z);
			l.vdir[1] = static_cast<float>(a.x * u.x + a.y * u.y + a.z * u.z);
			l.vdir[2] = static_cast<float>(a.x * f.x + a.y * f.y + a.z * f.z);
			// Favela Bar (fixture == 3): emit along its rolled bar axis so ROLL visibly rotates the light strip
			const bool twoSlots = w.fixture == 3 && slotsLeft > 0;
			if (twoSlots) --slotsLeft;
			if (twoSlots && next.count + 2 <= sl::kMaxLights) {
				const cam::Vec3 upRef = std::abs(a.z) < 0.92 ? cam::Vec3{ 0, 0, 1 } : cam::Vec3{ 1, 0, 0 };
				cam::Vec3 bu0{ upRef.y * a.z - upRef.z * a.y, upRef.z * a.x - upRef.x * a.z, upRef.x * a.y - upRef.y * a.x };
				const double buLen = std::max(1e-6, std::hypot(bu0.x, bu0.y, bu0.z));
				bu0.x /= buLen; bu0.y /= buLen; bu0.z /= buLen;
				const cam::Vec3 bv0{ a.y * bu0.z - a.z * bu0.y, a.z * bu0.x - a.x * bu0.z, a.x * bu0.y - a.y * bu0.x };
				const double crl = std::cos(w.roll * kRad), srl = std::sin(w.roll * kRad);
				const cam::Vec3 barAxis{ bu0.x * crl + bv0.x * srl, bu0.y * crl + bv0.y * srl, bu0.z * crl + bv0.z * srl };
				const double halfLen = 0.55;  // metres along bar axis
				for (double sign : { -1.0, 1.0 }) {
					sl::Light seg = l;
					seg.power *= 0.58F;
					const double od[3]{ d[0] + barAxis.x * halfLen * sign, d[1] + barAxis.y * halfLen * sign, d[2] + barAxis.z * halfLen * sign };
					seg.vpos[0] = static_cast<float>(od[0] * r.x + od[1] * r.y + od[2] * r.z);
					seg.vpos[1] = static_cast<float>(od[0] * u.x + od[1] * u.y + od[2] * u.z);
					seg.vpos[2] = static_cast<float>(od[0] * f.x + od[1] * f.y + od[2] * f.z);
					next.Add(seg);
				}
			} else {
				next.Add(l);
			}
		}
		hookshot::SetNativeSpots(std::span(nativeSpots).first(nativeCount));
		// night lift (the user 2026-11-27, "darken unlit parts only"): Realistic Exposure darkens the game's finished picture by the
		// Scene Light's stops (Auto: up to 6 at night), which turned the game lights' clipped white into dull grey (lab k49: brightest
		// pixel 33 of 255). Where the game lights reach, the picture keeps the exposure it would have with Scene Light at Daylight.
		next.liftStops = 0.0F;
		if (_exposureLinked && _nightLift && next.liftCount > 0) {
			double sceneStops = cam::SceneStops(_cs), clock = 0;
			if (_cs.sceneLight == 0 && hookshot::ClockSeconds(clock)) sceneStops = cam::AutoSceneStops(clock / 3600.0);
			const double withNight = cam::ExposureMultiplier(cam::FNumber(_cs), cam::ShutterSeconds(_cs), cam::Iso(_cs), cam::EvComp(_cs) - sceneStops, cam::NdStops(_cs));
			const double without = cam::ExposureMultiplier(cam::FNumber(_cs), cam::ShutterSeconds(_cs), cam::Iso(_cs), cam::EvComp(_cs), cam::NdStops(_cs));
			next.liftStops = static_cast<float>(std::round(std::max(0.0, std::log2(without / std::max(withNight, 1e-9)) * _liftScale) * 16.0) / 16.0);  // (1/16 stop: no re-upload every frame)
		}
		next.capsuleCount = 0;
		if (next.liftStops > 0.0F) CharacterCapsules(cp, next);  // (night lift: characters keep the lift by beam, film.glsl)
		for (int i = 0; i < next.count && next.capsuleCount == 0; ++i)  // (round 3: a light with SHADOW on needs them too: the characters' cast shadows are made from them)
			if (next.lights[static_cast<std::size_t>(i)].affect != sl::Affect::Both || next.lights[static_cast<std::size_t>(i)].shadow) {
				CharacterCapsules(cp, next);
				break;
			}
		// only a real change re-uploads the shader's data (a still camera with still lights changes nothing)
		std::array<std::uint8_t, sl::kPackFloats * 4> a{}, b{};
		sl::Pack(next, a.data(), 0, _rigGain);
		sl::Pack(_rig, b.data(), 0, _rigGain);
		if (a != b || !_rig.absolute) {
			_rig = next;
			++_rigVersion;
		}
	}

	// ---- the gizmo -------------------------------------------------------------------------------------------------

	double Photomode::WlArm(const PmCameraPose& cp, int i) const
	{
		const auto&  w = _wl[static_cast<std::size_t>(i)];
		const double d = std::sqrt(std::pow(w.pos[0] - cp.position[0], 2) + std::pow(w.pos[1] - cp.position[1], 2) + std::pow(w.pos[2] - cp.position[2], 2));
		return std::max(0.05 * Upm(cp), d * 0.12 * std::tan(cp.hfovDeg * kRad / 2));
	}

	bool Photomode::WlScreen(const PmCameraPose& cp, int i, int part, float& sx, float& sy) const
	{
		if (i < 0 || i >= static_cast<int>(_wl.size())) return false;
		const auto& w = _wl[static_cast<std::size_t>(i)];
		double      p[3]{ w.pos[0], w.pos[1], w.pos[2] };
		if (part >= 1 && part <= 3) p[part - 1] += WlArm(cp, i);
		else if (part == 4) {
			const auto a = Aim(w.yaw, w.pitch);
			const double k = WlArm(cp, i) * 1.4;
			p[0] += a.x * k, p[1] += a.y * k, p[2] += a.z * k;
		}
		return ViewProject(cp, p[0], p[1], p[2], sx, sy);
	}

	// Hover and drag (Lights tab, panel open, pointer over the picture). Moves are measured from where the drag began, so going
	// back undoes exactly.
	void Photomode::UpdateLightGizmo(float mx, float my)
	{
		PmCameraPose cp{};
		if (!LightsEditing() || _wl.empty() || _seq.Active() || !GetViewCamera(cp)) {
			_wlHover = -1;
			_wlDrag = {};
			return;
		}
		const float g = Gui();
		if (_wlDrag.mode == 0 && mx >= _lwRect[0] && mx < _lwRect[2] && my >= _lwRect[1] && my < _lwRect[3]) {  // over the LIGHTING window
			_wlHover = -1;
			return;
		}
		if (_wlDrag.mode == 0) {
			_wlHover = -1;
			_wlHoverPart = 0;
			float best = 1e9F;
			auto  consider = [&](int i, int part, float reach) {
				float sx, sy;
				if (!WlScreen(cp, i, part, sx, sy)) return;
				float d = std::hypot(sx - mx, sy - my);
				if (part >= 1 && part <= 3) {  // an arrow: anywhere along its shaft
					float cx, cy;
					if (WlScreen(cp, i, 0, cx, cy)) {
						const float vx = sx - cx, vy = sy - cy, l2 = vx * vx + vy * vy;
						const float t = l2 > 1 ? std::clamp(((mx - cx) * vx + (my - cy) * vy) / l2, 0.0F, 1.0F) : 1.0F;
						if (t > 0.3F) d = std::hypot(cx + vx * t - mx, cy + vy * t - my);
					}
				}
				if (d < reach * g && d < best) best = d, _wlHover = i, _wlHoverPart = part;
			};
			if (_wlSel >= 0 && _wlSel < static_cast<int>(_wl.size())) {  // the selected light's handles first
				for (int part = 1; part <= 3; ++part) consider(_wlSel, part, 7);
				if (_wl[static_cast<std::size_t>(_wlSel)].look.type == sl::Type::Spot) consider(_wlSel, 4, 9);
			}
			if (_wlHover < 0)
				for (int i = 0; i < static_cast<int>(_wl.size()); ++i) consider(i, 0, 14);
			return;
		}
		if (_wlDrag.light < 0 || _wlDrag.light >= static_cast<int>(_wl.size()) || !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
			if (_wlDrag.light >= 0 && _wlDrag.light < static_cast<int>(_wl.size())) {
				const auto& w = _wl[static_cast<std::size_t>(_wlDrag.light)];
				log::Info("lights: light {} now at ({:.2f}, {:.2f}, {:.2f}) yaw {:.1f} pitch {:.1f}", _wlDrag.light + 1, w.pos[0], w.pos[1], w.pos[2], w.yaw, w.pitch);
			}
			_wlDrag = {};
			return;
		}
		auto&        w = _wl[static_cast<std::size_t>(_wlDrag.light)];
		const bool   shiftNow = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
		if (shiftNow != _wlDrag.wasShift) {
			// Re-anchor at current position so pressing/releasing Shift for fine movement NEVER snaps or resets the light
			_wlDrag.orig = w;
			_wlDrag.mx0 = mx;
			_wlDrag.my0 = my;
			_wlDrag.wasShift = shiftNow;
		}
		const auto&  o = _wlDrag.orig;
		const double k = shiftNow ? 0.25 : 1.0;  // Shift: fine
		const double dx = (mx - _wlDrag.mx0) * k, dy = (my - _wlDrag.my0) * k;
		const auto   f = cam::Forward(PoseOf(cp));
		w = o;
		if (_wlDrag.mode == 1 && _wlDrag.axis < 0) {  // on the plane through the light that faces the camera
			const double depth = (o.pos[0] - cp.position[0]) * f.x + (o.pos[1] - cp.position[1]) * f.y + (o.pos[2] - cp.position[2]) * f.z;
			double       d0[3], d1[3];
			if (depth > 0 && MouseRay(cp, _wlDrag.mx0, _wlDrag.my0, d0) && MouseRay(cp, static_cast<float>(_wlDrag.mx0 + dx), static_cast<float>(_wlDrag.my0 + dy), d1)) {
				const double t0 = depth / std::max(1e-6, d0[0] * f.x + d0[1] * f.y + d0[2] * f.z);
				const double t1 = depth / std::max(1e-6, d1[0] * f.x + d1[1] * f.y + d1[2] * f.z);
				for (int i = 0; i < 3; ++i) w.pos[i] = o.pos[i] + d1[i] * t1 - d0[i] * t0;
			}
		} else if (_wlDrag.mode == 1) {  // along one world axis: the pointer's travel along the arrow as it looks on screen
			_wl[static_cast<std::size_t>(_wlDrag.light)] = o;  // (the arrow as it was when the drag began)
			float cx, cy, tx, ty;
			double t = -dy / 150.0;
			if (WlScreen(cp, _wlDrag.light, 0, cx, cy) && WlScreen(cp, _wlDrag.light, _wlDrag.axis + 1, tx, ty)) {
				const double vx = tx - cx, vy = ty - cy, l2 = vx * vx + vy * vy;
				if (l2 > 9) t = (dx * vx + dy * vy) / l2;
			}
			w.pos[_wlDrag.axis] = o.pos[_wlDrag.axis] + t * WlArm(cp, _wlDrag.light);
		} else {  // aim: the handle follows the pointer on the plane facing the camera through where it was grabbed
			const auto   a0 = Aim(o.yaw, o.pitch);
			const double arm = WlArm(cp, _wlDrag.light) * 1.4;
			const double h[3]{ o.pos[0] + a0.x * arm, o.pos[1] + a0.y * arm, o.pos[2] + a0.z * arm };
			const double depth = (h[0] - cp.position[0]) * f.x + (h[1] - cp.position[1]) * f.y + (h[2] - cp.position[2]) * f.z;
			double       d1[3];
			if (depth > 0 && MouseRay(cp, static_cast<float>(_wlDrag.mx0 + dx), static_cast<float>(_wlDrag.my0 + dy), d1)) {
				const double t1 = depth / std::max(1e-6, d1[0] * f.x + d1[1] * f.y + d1[2] * f.z);
				const double v[3]{ cp.position[0] + d1[0] * t1 - o.pos[0], cp.position[1] + d1[1] * t1 - o.pos[1], cp.position[2] + d1[2] * t1 - o.pos[2] };
				if (std::abs(v[0]) + std::abs(v[1]) + std::abs(v[2]) > 1e-6) {
					w.yaw = static_cast<float>(std::atan2(v[1], v[0]) / kRad);
					w.pitch = static_cast<float>(std::atan2(v[2], std::hypot(v[0], v[1])) / kRad);
				}
			}
		}
	}

	bool Photomode::WorldLightWheel(int dir)
	{
		if (_studioPropDrag != 0) {
			PmCameraPose cp{};
			if (!GetViewCamera(cp)) return false;
			auto& pos = _studioPropDrag == 1 ? _backdropPos : FxDragPos();
			const double upm = Upm(cp);
			const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
			const double step = 0.25 * upm * static_cast<double>(dir);
			if (shift) {
				pos[2] += static_cast<float>(step);
				_studioPropDragPos[2] += static_cast<float>(step);
			} else {
				const double dx = pos[0] - cp.position[0], dy = pos[1] - cp.position[1], dz = pos[2] - cp.position[2];
				const double len = std::hypot(dx, dy, dz);
				if (len > 1e-6) {
					// Scroll down (dir < 0) pulls toward camera; scroll up (dir > 0) pushes away
					const double scale = std::clamp(len + step, 0.35 * upm, 120.0 * upm) / len;
					const float nx = static_cast<float>(cp.position[0] + dx * scale);
					const float ny = static_cast<float>(cp.position[1] + dy * scale);
					const float nz = static_cast<float>(cp.position[2] + dz * scale);
					_studioPropDragPos[0] += nx - pos[0];
					_studioPropDragPos[1] += ny - pos[1];
					_studioPropDragPos[2] += nz - pos[2];
					pos = { nx, ny, nz };
				}
			}
			if (_studioPropDrag == 1) _backdropOrigin = _backdropPos;
			return true;
		}
		if (!LightsEditing() || _wlDrag.mode != 1 || _wlDrag.light < 0 || _wlDrag.light >= static_cast<int>(_wl.size())) return false;
		PmCameraPose cp{};
		if (!GetViewCamera(cp)) return false;
		auto& w = _wl[static_cast<std::size_t>(_wlDrag.light)];
		const double upm = Upm(cp);
		const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
		const double step = 0.25 * upm * static_cast<double>(dir);
		if (shift) {
			// LMB held + Shift + Scroll: move light up / down (world Z) without flying the camera
			w.pos[2] += step;
			_wlDrag.orig.pos[2] += step;
		} else {
			// LMB held + Scroll: scroll down pulls toward camera, scroll up pushes away
			const double dx = w.pos[0] - cp.position[0], dy = w.pos[1] - cp.position[1], dz = w.pos[2] - cp.position[2];
			const double len = std::hypot(dx, dy, dz);
			const double nextLen = std::clamp(len + step, 0.35 * upm, 120.0 * upm);
			if (len > 1e-6) {
				const double scale = nextLen / len;
				const double nx = cp.position[0] + dx * scale;
				const double ny = cp.position[1] + dy * scale;
				const double nz = cp.position[2] + dz * scale;
				_wlDrag.orig.pos[0] += nx - w.pos[0];
				_wlDrag.orig.pos[1] += ny - w.pos[1];
				_wlDrag.orig.pos[2] += nz - w.pos[2];
				w.pos[0] = nx; w.pos[1] = ny; w.pos[2] = nz;
			}
		}
		return true;
	}

	void Photomode::DrawLightGizmo(ImDrawList* dl, float g) const
	{
		PmCameraPose cp{};
		if (!LightsEditing() || !GetShownCamera(cp)) return;
		auto banner = [&](const std::string& s) {
			const auto  ts = ImGui::CalcTextSize(s.c_str());
			const float x = _view.x + (_view.w - ts.x) * 0.5F, y = _view.y + 34 * g;
			dl->AddRectFilled({ x - 8 * g, y - 4 * g }, { x + ts.x + 8 * g, y + ts.y + 4 * g }, IM_COL32(0, 0, 0, 170), 4 * g);
			dl->AddText({ x, y }, IM_COL32(255, 255, 255, 255), s.c_str());
		};
		if (_wl.empty()) {
			banner("Add Light puts a light by the subject (focus point)  \xC2\xB7  then drag it here, or use the sliders");
			return;
		}
		// (the icons stay up while the camera moves: the user 2026-11-28 "i'd prefer if they could stay visible when i move through a
		// scene". They were hidden for 200 ms after any camera move because they slide a little against the older picture.)
		for (int i = 0; i < static_cast<int>(_wl.size()); ++i) {
			const auto& w = _wl[static_cast<std::size_t>(i)];
			float       sx, sy;
			if (!WlScreen(cp, i, 0, sx, sy)) continue;
			const bool  sel = i == _wlSel, hov = i == _wlHover && _wlHoverPart == 0;
			const auto  c = sl::Color(w.look);
			const float mxc = std::max({ c[0], c[1], c[2], 1e-3F });
			const int   cr = static_cast<int>(std::pow(c[0] / mxc, 1 / 2.2F) * 255);
			const int   cg = static_cast<int>(std::pow(c[1] / mxc, 1 / 2.2F) * 255);
			const int   cb = static_cast<int>(std::pow(c[2] / mxc, 1 / 2.2F) * 255);
			const ImU32 glowOuter = IM_COL32(cr, cg, cb, sel ? 48 : 26);
			const ImU32 glowMid = IM_COL32(cr, cg, cb, sel ? 115 : 68);
			const ImU32 faceFill = IM_COL32(cr, cg, cb, w.on ? (sel ? 230 : 195) : 70);
			const ImU32 coreBright = IM_COL32(255, 255, 255, w.on ? (sel ? 240 : 195) : 60);
			const ImU32 bodyFill = IM_COL32(34, 38, 46, 252);
			const ImU32 bodyDark = IM_COL32(20, 23, 30, 255);
			const ImU32 coneCol = IM_COL32(cr, cg, cb, sel ? 165 : 70);
			const ImU32 ring = sel ? IM_COL32(255, 210, 77, 255) : hov ? IM_COL32(120, 220, 255, 255) : (w.native ? IM_COL32(255, 190, 95, 225) : IM_COL32(215, 222, 232, 210));
			const float edgeW = (sel || hov ? 2.0F : 1.3F) * g;

			// Local 3D orthonormal frame (dir, rightU, upV) rotated by w.roll around dir
			const auto dir = Aim(w.yaw, w.pitch);
			const cam::Vec3 upRef = std::abs(dir.z) < 0.92 ? cam::Vec3{ 0, 0, 1 } : cam::Vec3{ 1, 0, 0 };
			cam::Vec3 u0{ upRef.y * dir.z - upRef.z * dir.y, upRef.z * dir.x - upRef.x * dir.z, upRef.x * dir.y - upRef.y * dir.x };
			const double uLen = std::max(1e-6, std::hypot(u0.x, u0.y, u0.z));
			u0.x /= uLen; u0.y /= uLen; u0.z /= uLen;
			const cam::Vec3 v0{ dir.y * u0.z - dir.z * u0.y, dir.z * u0.x - dir.x * u0.z, dir.x * u0.y - dir.y * u0.x };
			const double crl = std::cos(w.roll * kRad), srl = std::sin(w.roll * kRad);
			const cam::Vec3 u{ u0.x * crl + v0.x * srl, u0.y * crl + v0.y * srl, u0.z * crl + v0.z * srl };
			const cam::Vec3 v{ -u0.x * srl + v0.x * crl, -u0.y * srl + v0.y * crl, -u0.z * srl + v0.z * crl };
			const double upm = Upm(cp);
			// Fixed real-world fixture size (~0.45 m) so lights stay anchored in 3D space as the camera moves
			const double sz = upm * 0.45;
			// True 3D front-vs-back check: are we looking into the front emitting face or at the solid back housing?
			const double toCamX = cp.position[0] - w.pos[0], toCamY = cp.position[1] - w.pos[1], toCamZ = cp.position[2] - w.pos[2];
			const bool lookingAtFront = (toCamX * dir.x + toCamY * dir.y + toCamZ * dir.z) > 0.0;

			auto proj = [&](double df, double du, double dv, ImVec2& out) -> bool {
				return ViewProject(cp,
					w.pos[0] + dir.x * df + u.x * du + v.x * dv,
					w.pos[1] + dir.y * df + u.y * du + v.y * dv,
					w.pos[2] + dir.z * df + u.z * du + v.z * dv,
					out.x, out.y);
			};
			auto drawQuad = [&](const ImVec2& a, const ImVec2& b, const ImVec2& c2, const ImVec2& d, ImU32 fillC, ImU32 lineC, float lw) {
				ImVec2 q[4]{ a, b, c2, d };
				if ((fillC >> 24) > 0) dl->AddConvexPolyFilled(q, 4, fillC);
				if ((lineC >> 24) > 0 && lw > 0.0F) dl->AddPolyline(q, 4, lineC, ImDrawFlags_Closed, lw);
			};

			// Draw 3D spotlight beam cone BEHIND the fixture when viewed from the back so the solid housing occludes it
			auto drawSpotCone = [&]() {
				if (!((w.look.type == sl::Type::Spot || w.native) && w.fixture == 0)) return;
				const double coneLen = std::clamp(static_cast<double>(w.look.radius) * 0.38, 0.9, 2.4) * upm;
				const double coneAngle = std::clamp(static_cast<double>(w.look.coneDeg), 8.0, 75.0) * kRad;
				const double coneRad = coneLen * std::tan(coneAngle);
				constexpr int kSegs = 24;
				ImVec2 conePts[kSegs], originPt;
				if (!proj(sz * 0.14, 0.0, 0.0, originPt)) originPt = { sx, sy };
				bool coneOk = true;
				for (int s = 0; s < kSegs; ++s) {
					const double a = s * (360.0 * kRad / kSegs);
					if (!proj(sz * 0.14 + coneLen, std::cos(a) * coneRad, std::sin(a) * coneRad, conePts[s])) { coneOk = false; break; }
				}
				if (coneOk) {
					dl->AddPolyline(conePts, kSegs, coneCol, ImDrawFlags_Closed, (sel ? 1.5F : 1.0F) * g);
					for (int s = 0; s < kSegs; s += 6)
						dl->AddLine(originPt, conePts[s], coneCol, (sel ? 1.3F : 0.9F) * g);
				}
			};

			if (!lookingAtFront) drawSpotCone();

			bool drewFixture = false;
			if (w.fixture == 3) {
				// Favela Bar (CharLi-style elongated LED studio wash bar with opaque back casing + glowing front diffuser)
				const double hw = sz * 1.15, hh = sz * 0.18, bd = sz * 0.16, cap = sz * 0.10;
				ImVec2 f0, f1, f2, f3, b0, b1, b2, b3, c0, c1, c2, c3, g0, g1, g2, g3;
				if (proj(0.0, -hw, -hh, f0) && proj(0.0, hw, -hh, f1) && proj(0.0, hw, hh, f2) && proj(0.0, -hw, hh, f3) &&
					proj(-bd, -hw, -hh, b0) && proj(-bd, hw, -hh, b1) && proj(-bd, hw, hh, b2) && proj(-bd, -hw, hh, b3) &&
					proj(0.01 * sz, -hw * 0.94, -hh * 0.34, c0) && proj(0.01 * sz, hw * 0.94, -hh * 0.34, c1) &&
					proj(0.01 * sz, hw * 0.94, hh * 0.34, c2) && proj(0.01 * sz, -hw * 0.94, hh * 0.34, c3) &&
					proj(0.0, -(hw + cap), -(hh * 1.45), g0) && proj(0.0, hw + cap, -(hh * 1.45), g1) &&
					proj(0.0, hw + cap, hh * 1.45, g2) && proj(0.0, -(hw + cap), hh * 1.45, g3)) {
					auto drawWashRays = [&]() {
						ImVec2 r0, r1, r2, r3;
						const double rayLen = sz * 1.15, spread = sz * 0.42;
						if (proj(rayLen, -(hw + spread), -(hh + spread * 0.5), r0) && proj(rayLen, hw + spread, -(hh + spread * 0.5), r1) &&
							proj(rayLen, hw + spread, hh + spread * 0.5, r2) && proj(rayLen, -(hw + spread), hh + spread * 0.5, r3)) {
							dl->AddLine(f0, r0, coneCol, 1.1F * g);
							dl->AddLine(f1, r1, coneCol, 1.1F * g);
							dl->AddLine(f2, r2, coneCol, 1.1F * g);
							dl->AddLine(f3, r3, coneCol, 1.1F * g);
						}
					};
					auto drawSides = [&]() {
						drawQuad(b3, b2, f2, f3, bodyFill, ring, edgeW * 0.8F);
						drawQuad(b0, b1, f1, f0, bodyFill, ring, edgeW * 0.8F);
						drawQuad(b0, f0, f3, b3, bodyDark, ring, edgeW * 0.9F);
						drawQuad(b1, f1, f2, b2, bodyDark, ring, edgeW * 0.9F);
					};
					auto drawCaps = [&]() {
						ImVec2 el0, el1, el2, el3, er0, er1, er2, er3;
						const double zCap = lookingAtFront ? 0.0 : -bd;
						if (proj(zCap, -(hw + cap), -hh * 1.15, el0) && proj(zCap, -hw, -hh * 1.15, el1) &&
							proj(zCap, -hw, hh * 1.15, el2) && proj(zCap, -(hw + cap), hh * 1.15, el3) &&
							proj(zCap, hw, -hh * 1.15, er0) && proj(zCap, hw + cap, -hh * 1.15, er1) &&
							proj(zCap, hw + cap, hh * 1.15, er2) && proj(zCap, hw, hh * 1.15, er3)) {
							drawQuad(el0, el1, el2, el3, bodyDark, ring, edgeW * 0.9F);
							drawQuad(er0, er1, er2, er3, bodyDark, ring, edgeW * 0.9F);
						}
					};
					if (lookingAtFront) {
						if (w.on) drawQuad(g0, g1, g2, g3, glowOuter, 0, 0);
						drawQuad(b0, b1, b2, b3, bodyDark, ring, edgeW * 0.7F);
						drawSides();
						drawCaps();
						drawQuad(f0, f1, f2, f3, faceFill, ring, edgeW);
						if (w.on) drawQuad(c0, c1, c2, c3, coreBright, 0, 0);
						drawWashRays();
					} else {
						drawWashRays();
						drawSides();
						drawQuad(b0, b1, b2, b3, bodyDark, ring, edgeW);
						drawCaps();
						// Subtle dark back spine line so it reads unmistakably as the rear casing
						ImVec2 sp0, sp1;
						if (proj(-bd - 0.01 * sz, -hw * 0.8, 0.0, sp0) && proj(-bd - 0.01 * sz, hw * 0.8, 0.0, sp1))
							dl->AddLine(sp0, sp1, IM_COL32(90, 96, 110, 210), 1.4F * g);
					}
					drewFixture = true;
				}
			} else if (w.fixture == 1) {
				// Softbox: tapered dark pyramid hood + glowing rectangular front diffuser panel (opaque from behind!)
				const double fw = sz * 0.56, fh = sz * 0.42, fd = sz * 0.16;
				const double bw = sz * 0.16, bh = sz * 0.14, bd = -sz * 0.38;
				ImVec2 f0, f1, f2, f3, b0, b1, b2, b3, in0, in1, in2, in3;
				if (proj(fd, -fw, -fh, f0) && proj(fd, fw, -fh, f1) && proj(fd, fw, fh, f2) && proj(fd, -fw, fh, f3) &&
					proj(bd, -bw, -bh, b0) && proj(bd, bw, -bh, b1) && proj(bd, bw, bh, b2) && proj(bd, -bw, bh, b3) &&
					proj(fd + 0.01 * sz, -fw * 0.72, -fh * 0.72, in0) && proj(fd + 0.01 * sz, fw * 0.72, -fh * 0.72, in1) &&
					proj(fd + 0.01 * sz, fw * 0.72, fh * 0.72, in2) && proj(fd + 0.01 * sz, -fw * 0.72, fh * 0.72, in3)) {
					auto drawHood = [&]() {
						drawQuad(b0, b1, f1, f0, bodyFill, ring, edgeW * 0.85F);
						drawQuad(b1, b2, f2, f1, bodyDark, ring, edgeW * 0.85F);
						drawQuad(b2, b3, f3, f2, bodyFill, ring, edgeW * 0.85F);
						drawQuad(b3, b0, f0, f3, bodyDark, ring, edgeW * 0.85F);
					};
					if (lookingAtFront) {
						drawQuad(b0, b1, b2, b3, bodyDark, ring, edgeW * 0.7F);
						drawHood();
						drawQuad(f0, f1, f2, f3, faceFill, ring, edgeW);
						if (w.on) drawQuad(in0, in1, in2, in3, coreBright, 0, 0);
					} else {
						// From behind: solid dark fabric pyramid hood completely hides the front diffuser
						drawHood();
						drawQuad(b0, b1, b2, b3, bodyDark, ring, edgeW);
					}
					drewFixture = true;
				}
			} else if (w.fixture == 2) {
				// Ring Light: real 3D hollow circular LED ring (glowing front, matte dark back housing)
				constexpr int kSegs = 28;
				const double rOut = sz * 0.50, rIn = sz * 0.33, rMid = sz * 0.415, bd = -sz * 0.08;
				ImVec2 outP[kSegs], inP[kSegs], midP[kSegs], backOutP[kSegs], backInP[kSegs];
				bool ok = true;
				for (int s = 0; s < kSegs; ++s) {
					const double a = s * (360.0 * kRad / kSegs);
					const double ca = std::cos(a), sa = std::sin(a);
					if (!proj(0.0, ca * rOut, sa * rOut, outP[s]) || !proj(0.0, ca * rIn, sa * rIn, inP[s]) ||
						!proj(0.01 * sz, ca * rMid, sa * rMid, midP[s]) ||
						!proj(bd, ca * rOut, sa * rOut, backOutP[s]) || !proj(bd, ca * rIn, sa * rIn, backInP[s])) {
						ok = false;
						break;
					}
				}
				if (ok) {
					if (lookingAtFront) {
						for (int s = 0; s < kSegs; ++s) {
							const int n = (s + 1) % kSegs;
							drawQuad(backOutP[s], backOutP[n], outP[n], outP[s], bodyDark, 0, 0);
							drawQuad(inP[s], outP[s], outP[n], inP[n], faceFill, 0, 0);
						}
						dl->AddPolyline(outP, kSegs, ring, ImDrawFlags_Closed, edgeW);
						dl->AddPolyline(inP, kSegs, ring, ImDrawFlags_Closed, edgeW * 0.85F);
						if (w.on) dl->AddPolyline(midP, kSegs, coreBright, ImDrawFlags_Closed, (sel ? 2.2F : 1.5F) * g);
					} else {
						for (int s = 0; s < kSegs; ++s) {
							const int n = (s + 1) % kSegs;
							drawQuad(outP[s], outP[n], backOutP[n], backOutP[s], bodyFill, 0, 0);
							drawQuad(backInP[s], backOutP[s], backOutP[n], backInP[n], bodyDark, 0, 0);
						}
						dl->AddPolyline(backOutP, kSegs, ring, ImDrawFlags_Closed, edgeW);
						dl->AddPolyline(backInP, kSegs, ring, ImDrawFlags_Closed, edgeW * 0.85F);
					}
					ImVec2 m0, m1;
					if (proj(bd * 0.5, 0.0, -rOut, m0) && proj(bd * 0.5, 0.0, -(rOut + sz * 0.24), m1))
						dl->AddLine(m0, m1, ring, 2.8F * g);
					drewFixture = true;
				}
			} else if (w.fixture == 4) {
				// ---- REFLECTOR: a round panel at its real size, the surface's colour in front, dark fabric behind ----
				constexpr int kSegs = 28;
				const double  rr = upm * std::clamp(w.reflSize, kReflectorMinSize, kReflectorMaxSize) * 0.5;
				const auto&   surf = kReflectorSurfaces[std::clamp(w.reflSurface, 0, kReflectorSurfaceCount - 1)];
				const int     fr = static_cast<int>(std::pow(surf.rgb[0], 1 / 2.2F) * 235), fg = static_cast<int>(std::pow(surf.rgb[1], 1 / 2.2F) * 235),
				              fb = static_cast<int>(std::pow(surf.rgb[2], 1 / 2.2F) * 235);
				const ImU32   front = IM_COL32(fr, fg, fb, w.on ? (sel ? 150 : 110) : 50);
				ImVec2        rim[kSegs], hi[kSegs];
				bool          ok = true;
				for (int s = 0; s < kSegs && ok; ++s) {
					const double an = s * (360.0 * kRad / kSegs), ca = std::cos(an), sa = std::sin(an);
					ok = proj(0.0, ca * rr, sa * rr, rim[s]) && proj(0.005 * upm, ca * rr * 0.55, sa * rr * 0.55, hi[s]);
				}
				if (ok) {
					dl->AddConvexPolyFilled(rim, kSegs, lookingAtFront ? front : bodyDark);
					if (lookingAtFront && w.on && surf.lobe > 1.5F) dl->AddPolyline(hi, kSegs, IM_COL32(255, 255, 255, sel ? 120 : 70), ImDrawFlags_Closed, 1.0F * g);
					dl->AddPolyline(rim, kSegs, ring, ImDrawFlags_Closed, edgeW * 1.4F);
					drewFixture = true;
				}
			} else if (w.look.type == sl::Type::Spot || w.native) {
				// Studio Fresnel Spotlight housing + 4 flared barn doors (solid opaque back cap occludes lens from behind!)
				constexpr int kSegs = 12;
				const double rBack = sz * 0.18, rFront = sz * 0.26, zBack = -sz * 0.36, zFront = sz * 0.14;
				ImVec2 bP[kSegs], fP[kSegs], cP[kSegs];
				bool ok = true;
				for (int s = 0; s < kSegs; ++s) {
					const double a = s * (360.0 * kRad / kSegs);
					const double ca = std::cos(a), sa = std::sin(a);
					if (!proj(zBack, ca * rBack, sa * rBack, bP[s]) || !proj(zFront, ca * rFront, sa * rFront, fP[s]) ||
						!proj(zFront + 0.01 * sz, ca * rFront * 0.55, sa * rFront * 0.55, cP[s])) {
						ok = false;
						break;
					}
				}
				if (ok) {
					auto drawBarnDoors = [&]() {
						const double dIn = rFront * 0.92, dOut = rFront * 1.65, zDoor = zFront + sz * 0.24;
						ImVec2 dl0, dl1, dl2, dl3;
						if (proj(zFront, -dIn, dIn, dl0) && proj(zFront, dIn, dIn, dl1) && proj(zDoor, dOut, dOut, dl2) && proj(zDoor, -dOut, dOut, dl3))
							drawQuad(dl0, dl1, dl2, dl3, bodyFill, ring, edgeW * 0.85F);
						if (proj(zFront, -dIn, -dIn, dl0) && proj(zFront, dIn, -dIn, dl1) && proj(zDoor, dOut, -dOut, dl2) && proj(zDoor, -dOut, -dOut, dl3))
							drawQuad(dl0, dl1, dl2, dl3, bodyFill, ring, edgeW * 0.85F);
						if (proj(zFront, -dIn, -dIn, dl0) && proj(zFront, -dIn, dIn, dl1) && proj(zDoor, -dOut, dOut, dl2) && proj(zDoor, -dOut, -dOut, dl3))
							drawQuad(dl0, dl1, dl2, dl3, bodyDark, ring, edgeW * 0.85F);
						if (proj(zFront, dIn, -dIn, dl0) && proj(zFront, dIn, dIn, dl1) && proj(zDoor, dOut, dOut, dl2) && proj(zDoor, dOut, -dOut, dl3))
							drawQuad(dl0, dl1, dl2, dl3, bodyDark, ring, edgeW * 0.85F);
					};
					auto drawBarrel = [&]() {
						for (int s = 0; s < kSegs; ++s) {
							const int n = (s + 1) % kSegs;
							drawQuad(bP[s], bP[n], fP[n], fP[s], (s % 2 == 0) ? bodyFill : bodyDark, 0, 0);
						}
					};
					if (lookingAtFront) {
						dl->AddConvexPolyFilled(bP, kSegs, bodyDark);
						drawBarrel();
						dl->AddConvexPolyFilled(fP, kSegs, faceFill);
						if (w.on) dl->AddConvexPolyFilled(cP, kSegs, coreBright);
						dl->AddPolyline(fP, kSegs, ring, ImDrawFlags_Closed, edgeW);
						drawBarnDoors();
					} else {
						// Looking from BEHIND: barn doors in front -> barrel -> solid opaque dark back cap on top (NO lens bleeding through!)
						drawBarnDoors();
						drawBarrel();
						dl->AddConvexPolyFilled(bP, kSegs, bodyDark);
						dl->AddPolyline(bP, kSegs, ring, ImDrawFlags_Closed, edgeW);
					}
					drewFixture = true;
				}
			} else if (w.look.type == sl::Type::Rim) {
				// Rim / Backlight: sleek vertical studio kicker strip (opaque dark back casing from behind!)
				const double hw = sz * 0.16, hh = sz * 0.65, bd = sz * 0.14;
				ImVec2 f0, f1, f2, f3, b0, b1, b2, b3, c0, c1, c2, c3;
				if (proj(0.0, -hw, -hh, f0) && proj(0.0, hw, -hh, f1) && proj(0.0, hw, hh, f2) && proj(0.0, -hw, hh, f3) &&
					proj(-bd, -hw, -hh, b0) && proj(-bd, hw, -hh, b1) && proj(-bd, hw, hh, b2) && proj(-bd, -hw, hh, b3) &&
					proj(0.01 * sz, -hw * 0.45, -hh * 0.88, c0) && proj(0.01 * sz, hw * 0.45, -hh * 0.88, c1) &&
					proj(0.01 * sz, hw * 0.45, hh * 0.88, c2) && proj(0.01 * sz, -hw * 0.45, hh * 0.88, c3)) {
					auto drawRimSides = [&]() {
						drawQuad(b0, f0, f3, b3, bodyFill, ring, edgeW * 0.8F);
						drawQuad(b1, f1, f2, b2, bodyFill, ring, edgeW * 0.8F);
						drawQuad(b3, b2, f2, f3, bodyDark, ring, edgeW * 0.8F);
						drawQuad(b0, b1, f1, f0, bodyDark, ring, edgeW * 0.8F);
					};
					if (lookingAtFront) {
						drawQuad(b0, b1, b2, b3, bodyDark, ring, edgeW * 0.7F);
						drawRimSides();
						drawQuad(f0, f1, f2, f3, faceFill, ring, edgeW);
						if (w.on) drawQuad(c0, c1, c2, c3, coreBright, 0, 0);
					} else {
						drawRimSides();
						drawQuad(b0, b1, b2, b3, bodyDark, ring, edgeW);
					}
					drewFixture = true;
				}
			} else {
				// Point light: 3D studio lantern / practical bulb cage with top socket (fixed world size)
				constexpr int kSegs = 16;
				const double rad = sz * 0.28;
				ImVec2 eq[kSegs], mer1[kSegs], mer2[kSegs], sock0, sock1;
				bool ok = true;
				for (int s = 0; s < kSegs; ++s) {
					const double a = s * (360.0 * kRad / kSegs);
					const double ca = std::cos(a) * rad, sa = std::sin(a) * rad;
					if (!ViewProject(cp, w.pos[0] + ca, w.pos[1] + sa, w.pos[2], eq[s].x, eq[s].y) ||
						!ViewProject(cp, w.pos[0] + ca, w.pos[1], w.pos[2] + sa, mer1[s].x, mer1[s].y) ||
						!ViewProject(cp, w.pos[0], w.pos[1] + ca, w.pos[2] + sa, mer2[s].x, mer2[s].y)) {
						ok = false;
						break;
					}
				}
				if (ok) {
					float radPx = std::max(4.0F * g, std::hypot(eq[0].x - sx, eq[0].y - sy));
					if (w.on) {
						dl->AddCircleFilled({ sx, sy }, radPx * 1.35F, glowOuter);
						dl->AddCircleFilled({ sx, sy }, radPx * 0.85F, glowMid);
					}
					dl->AddCircleFilled({ sx, sy }, radPx * 0.52F, faceFill);
					if (w.on) dl->AddCircleFilled({ sx, sy }, radPx * 0.26F, coreBright);
					dl->AddPolyline(eq, kSegs, ring, ImDrawFlags_Closed, edgeW * 0.85F);
					dl->AddPolyline(mer1, kSegs, ring, ImDrawFlags_Closed, edgeW * 0.85F);
					dl->AddPolyline(mer2, kSegs, ring, ImDrawFlags_Closed, edgeW * 0.85F);
					if (ViewProject(cp, w.pos[0], w.pos[1], w.pos[2] + rad, sock0.x, sock0.y) &&
						ViewProject(cp, w.pos[0], w.pos[1], w.pos[2] + rad * 1.45, sock1.x, sock1.y))
						dl->AddLine(sock0, sock1, ring, 3.0F * g);
					drewFixture = true;
				}
			}

			// Fallback marker if close to camera clip plane
			const float rr = (sel || hov ? 11.0F : 8.5F) * g;
			if (!drewFixture) {
				dl->AddCircleFilled({ sx, sy }, rr * 1.4F, glowMid);
				dl->AddCircleFilled({ sx, sy }, rr * 0.72F, faceFill);
				dl->AddCircle({ sx, sy }, rr, ring, 0, edgeW);
			}

			if (lookingAtFront) drawSpotCone();

			const std::string label = std::format("{} {}", i + 1, WorldLightName(w.look.type, w.native, w.fixture));
			const float lblOffX = (w.fixture == 3 ? 28.0F : 18.0F) * g;
			const float lblOffY = (w.fixture == 3 ? -22.0F : -10.0F) * g;
			dl->AddText({ sx + lblOffX, sy + lblOffY }, ring, label.c_str());
			if (!sel) continue;
			for (int a = 0; a < 3; ++a) {  // move arrows, Blender's colours
				float tx, ty;
				if (!WlScreen(cp, i, a + 1, tx, ty)) continue;
				const bool  h = _wlHover == i && _wlHoverPart == a + 1;
				const bool  d = _wlDrag.mode == 1 && _wlDrag.axis == a;
				DrawAxisArrow(dl, { sx, sy }, { tx, ty }, a, g, h || d);
			}
			if (w.look.type == sl::Type::Spot) {  // the beam and its aim handle
				float hx, hy;
				if (WlScreen(cp, i, 4, hx, hy)) {
					const bool hh = (_wlHover == i && _wlHoverPart == 4) || _wlDrag.mode == 2;
					dl->AddLine({ sx, sy }, { hx, hy }, IM_COL32(255, 230, 140, 220), 1.5F * g);
					dl->AddCircleFilled({ hx, hy }, (hh ? 7.0F : 5.0F) * g, hh ? IM_COL32(120, 220, 255, 255) : IM_COL32(255, 230, 140, 255));
					dl->AddCircle({ hx, hy }, (hh ? 7.0F : 5.0F) * g, IM_COL32(0, 0, 0, 200), 0, 1.0F * g);
				}
			}
		}
		const char* tip = nullptr;
		if (_wlDrag.mode == 1) tip = _wlDrag.axis < 0 ? "moving  \xC2\xB7  Shift: fine" : "moving along the arrow  \xC2\xB7  Shift: fine";
		else if (_wlDrag.mode == 2) tip = "pointing the spot";
		else if (_wlHover >= 0) tip = _wlHoverPart == 0 ? "click: select  \xC2\xB7  drag: move" : _wlHoverPart == 4 ? "drag: point the spot" : "drag: move along this axis";
		if (tip) {
			float mx, my;
			{
				std::scoped_lock l(const_cast<std::mutex&>(_mouseLock));
				mx = _mouseX;
				my = _mouseY;
			}
			const float tw = ImGui::CalcTextSize(tip).x;
			dl->AddText({ std::min(mx + 16 * g, ImGui::GetIO().DisplaySize.x - tw - 6 * g), my + 14 * g }, IM_COL32(255, 255, 255, 230), tip);
		}
		banner("Click a light to select  \xC2\xB7  drag the ring to move  \xC2\xB7  arrows: X / Y / Z  \xC2\xB7  spot: drag the yellow dot to aim  \xC2\xB7  Del deletes");
	}

	// ---- Alt / Ctrl + wheel -------------------------------------------------------------------------------------------

	bool Photomode::ModifierWheel(int dir)
	{
		const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0, ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
		if (!alt && !ctrl) return false;
		const double m = dir > 0 ? 1.25 : 0.8;
		std::string  text;
		if (alt) {
			_flySpeed = std::clamp(_flySpeed * m, 0.05, 20.0);
			text = std::format("Flight speed x{:.2f}", _flySpeed);
		} else {
			_lookSpeed = std::clamp(_lookSpeed * m, 0.1, 5.0);
			text = std::format("Look sensitivity x{:.2f}", _lookSpeed);
		}
		if (std::abs(_flySpeed - 1) < 0.03) _flySpeed = 1;  // (back on the default exactly)
		if (std::abs(_lookSpeed - 1) < 0.03) _lookSpeed = 1;
		hookshot::SetFlyScale(_flySpeed, _lookSpeed);
		{
			std::scoped_lock l(_toastLock);
			std::erase_if(_toasts, [](const Toast& t) { return t.text.starts_with("Flight speed") || t.text.starts_with("Look sensitivity"); });
			_toasts.push_back({ std::move(text), NowSeconds() + 1.5, false });
			if (_toasts.size() > 3) _toasts.erase(_toasts.begin());
		}
		MarkDirty();
		return true;
	}

	// ---- save states ------------------------------------------------------------------------------------------------

	std::filesystem::path Photomode::StateFile() const { return _dllDir / L"states" / std::filesystem::path(ExeKey() + ".txt"); }

	void Photomode::LoadStates()
	{
		_statesLoaded = true;
		_states.clear();
		std::ifstream in(StateFile(), std::ios::binary);
		std::string   line;
		int savedActor = -1;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.starts_with("state ")) {
				savedActor = -1;
				_states.push_back({});
				_states.back().name = line.substr(6);
			} else if (_states.empty()) {
				continue;
			} else if (line.starts_with("pose ")) {
				auto& p = _states.back().pose;
				std::istringstream s(line.substr(5));
				s >> p.position[0] >> p.position[1] >> p.position[2] >> p.pitch >> p.yaw >> p.roll >> p.hfovDeg >> p.unitsPerMeter;
			} else if (line.starts_with("focus ")) {
				std::istringstream s(line.substr(6));
				s >> _states.back().focusU >> _states.back().focusV;
			} else if (line.starts_with("lights ")) {
				auto& state = _states.back();
				int version = 0;
				std::istringstream fields(line.substr(7));
				if (fields >> version >> state.ambient >> state.contact >> state.gain && version == 1 &&
					std::isfinite(state.ambient) && std::isfinite(state.contact) && std::isfinite(state.gain)) {
					if (!(fields >> state.bounce) || !std::isfinite(state.bounce)) state.bounce = 1.0F;  // (older states: no bounce field)
					state.bounce = std::clamp(state.bounce, 0.0F, 2.0F);
					state.lights.emplace();
					state.ambient = std::clamp(state.ambient, 0.0F, 1.0F);
					state.contact = std::clamp(state.contact, 0.0F, 1.0F);
					state.gain = std::clamp(state.gain, 0.0F, 6.0F);
				}
			} else if (line.starts_with("light ")) {
				auto& lights = _states.back().lights;
				if (!lights || lights->size() >= sl::kMaxLights) continue;
				WorldLight light;
				auto& look = light.look;
				int type = 0;
				std::istringstream fields(line.substr(6));
				if (!(fields >> light.pos[0] >> light.pos[1] >> light.pos[2] >> light.yaw >> light.pitch >> type >> light.on >>
					look.power >> look.radius >> look.kelvin >> look.hue >> look.sat >> look.coneDeg >> look.soft >> look.spec >> look.shadow)) continue;
				const double values[] = { light.pos[0], light.pos[1], light.pos[2], light.yaw, light.pitch, look.power, look.radius,
					look.kelvin, look.hue, look.sat, look.coneDeg, look.soft };
				if (std::any_of(std::begin(values), std::end(values), [](double v) { return !std::isfinite(v); })) continue;
				light.native = type == 3;
				look.type = static_cast<sl::Type>(std::clamp(type, 0, 2));
				look.power = std::clamp(look.power, 0.0F, 24.0F);
				look.radius = std::clamp(look.radius, 0.5F, 20.0F);
				look.kelvin = std::clamp(look.kelvin, 1500.0F, 12000.0F);
				look.sat = std::clamp(look.sat, 0.0F, 1.0F);
				look.coneDeg = std::clamp(look.coneDeg, 3.0F, 80.0F);
				look.soft = std::clamp(look.soft, 0.0F, 1.0F);
				light.spawnRange = look.radius;
				light.spawnYaw = light.yaw;
				light.spawnPitch = light.pitch;
				float softness = 0.65F, range = light.spawnRange, yaw = light.spawnYaw, pitch = light.spawnPitch, distance = 3;
				if (fields >> softness >> range >> yaw >> pitch >> distance && std::isfinite(softness) &&
					std::isfinite(range) && std::isfinite(yaw) && std::isfinite(pitch) && std::isfinite(distance)) {
					look.diffuseSoftness = std::clamp(softness, 0.0F, 1.0F);
					light.spawnRange = std::clamp(range, 0.5F, 20.0F);
					light.spawnYaw = std::remainder(yaw, 360.0F);
					light.spawnPitch = std::clamp(pitch, -90.0F, 90.0F);
					light.spawnDistance = std::clamp(distance, 0.25F, 120.0F);
					int fixture = 0;
					if (fields >> fixture) {
						light.fixture = std::clamp(fixture, 0, 4);
						float roll = light.fixture == 3 ? 90.0F : 0.0F;
						if (fields >> roll && std::isfinite(roll)) light.roll = std::remainder(roll, 360.0F);
						int affect = 0, follow = 0;  // lights pass (2026-11-26); older lines end before these
						float off[3]{};
						if (fields >> affect >> follow >> off[0] >> off[1] >> off[2] && std::isfinite(off[0]) && std::isfinite(off[1]) && std::isfinite(off[2])) {
							look.affect = static_cast<sl::Affect>(std::clamp(affect, 0, 2));
							light.follow = follow != 0;
							for (int k = 0; k < 3; ++k) light.followOff[k] = std::clamp(off[k], -20.0F, 20.0F);
							// ---- REFLECTOR: surface and size, after the lights pass fields (missing in older files: Silver, 1 m) ----
							int   surface = 0;
							float size = 1.0F;
							if (fields >> surface >> size && std::isfinite(size)) {
								light.reflSurface = std::clamp(surface, 0, kReflectorSurfaceCount - 1);
								light.reflSize = std::clamp(size, kReflectorMinSize, kReflectorMaxSize);
								int engine = 0;  // (go native: 1 = game light; files without it keep "type 3 = Native Spot")
								if (fields >> engine) light.native = engine != 0;
							}
						}
						if (light.fixture == 4) {
							light.native = false;
							ApplyReflector(look, light.reflSurface, light.reflSize);
							look.power = std::clamp(look.power, 0.0F, 3.0F);
						} else if (hookshot::CanUseNativeSpots()) {
							light.native = true;  // (the user 2026-11-27: game lights only; the ENGINE row is gone, so an older Screen Light loads as a game light)
						}
					}
				}
				lights->push_back(light);
			} else if (line.starts_with("cell ")) {
				const auto eq = line.find('=');
				if (eq != std::string::npos) _states.back().cells.emplace_back(line.substr(5, eq - 5), line.substr(eq + 1));
			} else if (line == "lut none") {
				_states.back().lutData.emplace();
			} else if (line.starts_with("lut data ") && line.size() <= film::kMaxCubeBytes + 4096) {
				auto& state = _states.back();
				std::istringstream fields(line.substr(9));
				std::string name, data;
				if ((fields >> std::quoted(name)) && std::getline(fields >> std::ws, data) && !data.empty()) {
					state.lutData = std::move(data);
					state.lutName = std::move(name);
				}
			} else if (line == "scene 1") {
				savedActor = -1;
				_states.back().actors.emplace();
			} else if (line.starts_with("backdrop ")) {
				int color, style, distance, edge;
				std::istringstream fields(line.substr(9));
				if ((fields >> color >> style >> distance >> edge) && color >= 0 && color < 9 &&
					style >= 0 && style < 2 && distance >= 0 && distance < 7 && edge >= 0 && edge < 4) {
					_states.back().backdrop = std::array{ color, style, distance, edge };
				}
			} else if (line.starts_with("actor ") || line.starts_with("actor_pack ")) {
				savedActor = -1;
				auto& actors = _states.back().actors;
				if (!actors || actors->size() >= hookshot::kMaxSceneActors) continue;
				hookshot::SceneActor actor;
				const bool named = line.starts_with("actor_pack ");
				std::istringstream fields(line.substr(named ? 11 : 6));
				const auto& catalog = hookshot::SceneAssets();
				if (named) {
					std::string pack;
					fields >> pack;
					actor.asset = static_cast<int>(std::ranges::find(catalog, pack, &hookshot::SceneAsset::pack) - catalog.begin());
				} else if (!(fields >> actor.asset) || actor.asset < 0 || actor.asset > 1) continue;
				if (fields >> actor.position[0] >> actor.position[1] >> actor.position[2] >> actor.yaw &&
					actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < catalog.size() && !catalog[actor.asset].editOnly && std::isfinite(actor.yaw) &&
					std::all_of(actor.position.begin(), actor.position.end(), [](float v) { return std::isfinite(v); })) {
					int pose = 0;
					if (named && (fields >> pose))
						actor.pose = std::clamp(pose, 0, std::max(0, static_cast<int>(catalog[actor.asset].poses.size()) - 1));
					savedActor = static_cast<int>(actors->size());
					actor.id = static_cast<std::uint64_t>(savedActor) + 1;  // (a stand-in id, for actor_hold; new ids are given when the state is applied)
					actor.holdHeight = true;  // where it was saved, in the air too
					actors->push_back(actor);
				}
			} else if (line.starts_with("actor_shared_pose ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				const auto poses = hookshot::SceneSharedPoses();
				const auto pose = std::ranges::find(poses, std::string_view(line).substr(18), &hookshot::SceneSharedPose::key);
				if (pose != poses.end()) actor.sharedPose = static_cast<int>(pose - poses.begin());
			} else if (line.starts_with("actor_shared_expression ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				const auto expressions = hookshot::SceneSharedExpressions();
				const auto key = std::string_view(line).substr(std::string_view("actor_shared_expression ").size());
				const auto expression = std::ranges::find(expressions, key, &hookshot::SceneSharedExpression::key);
				if (expression != expressions.end()) actor.sharedExpression = static_cast<int>(expression - expressions.begin());
			} else if (line.starts_with("actor_expression ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				const auto expressions = hookshot::SceneAssets()[actor.asset].expressions;
				const auto command = std::string_view(line).substr(17);
				const auto expression = std::ranges::find_if(expressions, [command](const auto& clip) { return command == clip.command; });
				if (expression != expressions.end()) actor.expression = static_cast<int>(expression - expressions.begin());
			} else if ((line.starts_with("actor_bank_pose ") || line.starts_with("actor_bank_face ")) && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				const bool face = line.starts_with("actor_bank_face ");
				const auto key = std::string_view(line).substr(16);
				const auto bank = hookshot::SceneBankPoses();
				for (std::size_t i = 0; i < bank.size(); ++i)
					if (bank[i].face == face && bank[i].key == key) (face ? actor.bankFace : actor.bankPose) = static_cast<int>(i) + 1;
			} else if (line.starts_with("actor_live_face ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(16));
				fields >> actor.liveFace;
				actor.liveFace = std::clamp(actor.liveFace, 0, hookshot::kCommonFaceCount);
			} else if (line.starts_with("actor_eyes ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(11));
				fields >> actor.eyeClose[0] >> actor.eyeClose[1];
			int manual = 0;
			if (fields >> manual) actor.eyeManual = manual != 0;
			} else if (line.starts_with("actor_eye_aim ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(14));
				fields >> actor.eyeAim[0] >> actor.eyeAim[1];
				actor.eyeAim = { std::clamp(actor.eyeAim[0], -45.0F, 45.0F), std::clamp(actor.eyeAim[1], -20.0F, 20.0F) };
			} else if (line.starts_with("actor_rot ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(10));
				float pitch = 0, roll = 0, baseYaw = 0;
				int hasQ = 0;
				std::array<float, 4> q{ 0.0F, 0.0F, 0.0F, 1.0F };
				if (fields >> pitch >> roll >> hasQ >> baseYaw >> q[0] >> q[1] >> q[2] >> q[3] &&
					std::isfinite(pitch) && std::isfinite(roll) && std::isfinite(baseYaw) &&
					std::ranges::all_of(q, [](float v) { return std::isfinite(v); })) {
					actor.pitch = pitch;
					actor.roll = roll;
					actor.hasRotQuat = hasQ != 0;
					actor.rotBaseYaw = baseYaw;
					actor.rotQuat = q;
				}
			} else if (line.starts_with("actor_place ") && savedActor >= 0 && _states.back().actors) {
				// actor_place <No Collision 0|1> <has a spawn turn 0|1> <spawn turn, degrees> (states from before 2026-12-02 have no
				// such line: No Collision off, no spawn turn)
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(12));
				int noclip = 0, hasSpawn = 0;
				float spawnYaw = 0;
				if (fields >> noclip >> hasSpawn >> spawnYaw && std::isfinite(spawnYaw)) {
					actor.noclip = noclip != 0;
					actor.hasSpawnYaw = hasSpawn != 0;
					actor.spawnYaw = spawnYaw;
				}
			} else if (line.starts_with("actor_hold ") && savedActor >= 0 && _states.back().actors) {
				// actor_hold <holder: its place in this state's list, from 0> <hand 0 right, 1 left> <shift x y z cm> <turn x y z degrees>
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(11));
				int holder = -1, hand = 0;
				std::array<float, 3> shift{}, turn{};
				if (fields >> holder >> hand >> shift[0] >> shift[1] >> shift[2] >> turn[0] >> turn[1] >> turn[2] && holder >= 0 && holder != savedActor &&
					std::ranges::all_of(shift, [](float v) { return std::isfinite(v); }) && std::ranges::all_of(turn, [](float v) { return std::isfinite(v); })) {
					actor.heldBy = static_cast<std::uint64_t>(holder) + 1;
					actor.holdHand = std::clamp(hand, 0, 2);
					actor.holdOffset = shift, actor.holdTurn = turn;
				}
			} else if (line.starts_with("actor_face_sliders ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(19));
				for (auto& v : actor.faceSlider) {
					if (!(fields >> v)) break;
					v = std::clamp(v, -1.0F, 1.0F);
				}
			} else if (line.starts_with("actor_face ") && savedActor >= 0 && _states.back().actors) {
				// actor_face <expression strength> then per part (brows, eyes, mouth): <strength> <key | = (as the expression) | - (default)>
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(11));
				fields >> actor.faceStrength;
				const auto bank = hookshot::SceneBankPoses();
				for (std::size_t part = 0; part < 3; ++part) {
					std::string key;
					if (!(fields >> actor.partStrength[part] >> key)) break;
					actor.partFace[part] = key == "-" ? -1 : 0;
					for (std::size_t i = 0; i < bank.size(); ++i)
						if (bank[i].face && bank[i].key == key) actor.partFace[part] = static_cast<int>(i) + 1;
				}
			} else if (line.starts_with("actor_joint ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				if (!hookshot::SceneAssets()[actor.asset].jointEdits) continue;
				std::istringstream fields(line.substr(12));
				std::string name;
				hookshot::SceneJointEdit edit;
				if (!(fields >> name >> edit.rotation[0] >> edit.rotation[1] >> edit.rotation[2] >>
					edit.translation[0] >> edit.translation[1] >> edit.translation[2])) continue;
				const auto joint = std::ranges::find_if(hookshot::kSceneJoints, [&](const auto& item) { return name == item.bone; });
				const auto finite = [](float value) { return std::isfinite(value); };
				if (!std::ranges::all_of(edit.rotation, finite) || !std::ranges::all_of(edit.translation, finite)) continue;
				for (float& value : edit.rotation) value = std::remainder(value, 360.0F);
				for (float& value : edit.translation) value = std::clamp(value, -0.5F, 0.5F);
				if (joint == hookshot::kSceneJoints.end()) actor.pendingJoints.emplace_back(name, edit);  // one of the character's own joints
				else actor.joints[static_cast<std::size_t>(joint - hookshot::kSceneJoints.begin())] = edit;
			} else if (line.starts_with("actor_head_hand ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::istringstream fields(line.substr(16));
				int look = 0, lh = 0, rh = 0;
				if (fields >> look >> lh >> rh) {
					actor.lookAtCamera = std::clamp(look, 0, 3);
					actor.leftHand = std::clamp(lh, 0, 5);
					actor.rightHand = std::clamp(rh, 0, 5);
				}
			} else if (line.starts_with("backdrop_wall ")) {
				std::array<float, 10> w{};
				std::istringstream fields(line.substr(14));
				bool ok = true;
				for (float& v : w) if (!(fields >> v) || !std::isfinite(v)) { ok = false; break; }
				if (ok) _states.back().backdropWall = w;
			} else if (line.starts_with("editor_mask ")) {
				auto& masks = _states.back().editorMasks;
				if (!masks) masks.emplace();
				if (masks->size() >= kMaxEditorMasks) continue;
				if (auto mk = DecodeEditorMask(line.substr(12))) masks->push_back(*mk);
			} else if (line.starts_with("scene_fx ")) {
				std::array<float, 8> fx{};
				std::istringstream fields(line.substr(9));
				bool ok = true;
				for (float& v : fx) if (!(fields >> v) || !std::isfinite(v)) { ok = false; break; }
				if (ok) _states.back().sceneFx = fx;
			} else if (line == "scene_fx_objs" || line.starts_with("scene_fx_objs ")) {
				_states.back().sceneFxObjs.emplace();
			} else if (line.starts_with("scene_fx_obj ")) {
				auto& objs = _states.back().sceneFxObjs;
				if (!objs) objs.emplace();
				SceneFx fx;
				std::istringstream fields(line.substr(13));
				if ((fields >> fx.type >> fx.amount >> fx.pos[0] >> fx.pos[1] >> fx.pos[2] >> fx.radius >> fx.seed >> fx.hue) &&
					std::isfinite(fx.pos[0]) && std::isfinite(fx.pos[1]) && std::isfinite(fx.pos[2]) && objs->size() < kMaxSceneFx) {
					fx.type = std::clamp(fx.type, 0, 7);
					fx.amount = std::clamp(fx.amount, 0.0F, 1.0F);
					fx.radius = std::clamp(fx.radius, 0.05F, 30.0F);
					objs->push_back(fx);
				}
			} else if (line.starts_with("scene_weather ")) {
				std::array<float, 4> weather{};  // snow, wind, lightning, storm clouds (older states have two or three)
				std::istringstream fields(line.substr(14));
				bool ok = true;
				for (int i = 0; i < 2; ++i) if (!(fields >> weather[i]) || !std::isfinite(weather[i])) { ok = false; break; }
				if (ok && (!(fields >> weather[2]) || !std::isfinite(weather[2]))) weather[2] = 0.0F;
				if (ok && (!(fields >> weather[3]) || !std::isfinite(weather[3]))) weather[3] = 0.0F;
				if (ok) _states.back().sceneWeather = weather;
			} else if (line.starts_with("scene_fx_place ")) {
				std::array<float, 7> place{};
				std::istringstream fields(line.substr(15));
				bool ok = true;
				for (float& v : place) if (!(fields >> v) || !std::isfinite(v)) { ok = false; break; }
				if (ok) _states.back().sceneFxPlace = place;
			} else if (line.starts_with("actor_fingers ") && savedActor >= 0 && _states.back().actors) {
				auto& actor = (*_states.back().actors)[savedActor];
				std::array<float, 10> curl{};
				std::istringstream fields(line.substr(14));
				bool ok = true;
				for (float& v : curl) if (!(fields >> v) || !std::isfinite(v)) { ok = false; break; }
				if (ok) {
					for (float& v : curl) v = std::clamp(v, -0.25F, 1.0F);
					actor.fingerCurl = curl;
				}
			} else if (line.starts_with("actor_idle ") && savedActor >= 0 && _states.back().actors) {
				int idle = 0;
				std::istringstream fields(line.substr(11));
				if (fields >> idle) (*_states.back().actors)[savedActor].idleAnim = idle != 0;
			} else if (line.starts_with("hide_world ")) {
				int hw = 0;
				std::istringstream fields(line.substr(11));
				if (fields >> hw) _states.back().hideWorld = hw;
			} else if (line.starts_with("day_time ")) {
				int dm = -1;
				if (std::istringstream(line.substr(9)) >> dm && dm >= 0 && dm < 24 * 60) _states.back().dayMinutes = dm;
			} else if (line.starts_with("hide_link ")) {
				int hl = 0;
				std::istringstream fields(line.substr(10));
				if (fields >> hl) _states.back().hidePlayer = hl != 0;
			}
		}
		_stateSel = std::clamp(_stateSel, 0, std::max(0, static_cast<int>(_states.size()) - 1));
	}

	bool Photomode::WriteStates()
	{
		const auto path = StateFile();
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		const auto temp = std::filesystem::path(path).concat(L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp");
		std::ofstream out(temp, std::ios::binary | std::ios::trunc);
		for (const auto& st : _states) {
			const auto& p = st.pose;
			out << "state " << st.name << "\n";
			out << std::format("pose {} {} {} {} {} {} {} {}\n", p.position[0], p.position[1], p.position[2], p.pitch, p.yaw, p.roll, p.hfovDeg, p.unitsPerMeter);
			out << std::format("focus {} {}\n", st.focusU, st.focusV);
			if (st.lights) {
				out << std::format("lights 1 {} {} {} {}\n", st.ambient, st.contact, st.gain, st.bounce);
				for (const auto& light : *st.lights) {
					const auto& look = light.look;
					out << std::format("light {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {}\n",
						light.pos[0], light.pos[1], light.pos[2], light.yaw, light.pitch,
						light.fixture == 4 ? 0 : static_cast<int>(look.type), int(light.on),  // (go native: the real type; the engine flag is the last field)
						look.power, look.radius, look.kelvin, look.hue, look.sat, look.coneDeg, look.soft, int(look.spec), int(look.shadow),
						look.diffuseSoftness, light.spawnRange, light.spawnYaw, light.spawnPitch, light.spawnDistance, light.fixture, light.roll,
						static_cast<int>(look.affect), int(light.follow), light.followOff[0], light.followOff[1], light.followOff[2],
						light.reflSurface, light.reflSize, int(light.native));  // (REFLECTOR: surface and size, then the engine flag (go native); older readers stop before them)
				}
			}
			if (st.actors) {
				out << "scene 1\n";
				for (const auto& actor : *st.actors) {
					out << std::format("actor_pack {} {} {} {} {} {}\n", hookshot::SceneAssets()[actor.asset].pack,
						actor.position[0], actor.position[1], actor.position[2], actor.yaw, actor.pose);
					const auto shared = hookshot::SceneSharedPoses();
					if (actor.sharedPose > 0 && static_cast<std::size_t>(actor.sharedPose) < shared.size())
						out << std::format("actor_shared_pose {}\n", shared[actor.sharedPose].key);
					const auto sharedExpressions = hookshot::SceneSharedExpressions();
					if (actor.sharedExpression > 0 && static_cast<std::size_t>(actor.sharedExpression) < sharedExpressions.size())
						out << std::format("actor_shared_expression {}\n", sharedExpressions[actor.sharedExpression].key);
					const auto expressions = hookshot::SceneAssets()[actor.asset].expressions;
					if (actor.expression > 0 && static_cast<std::size_t>(actor.expression) < expressions.size())
						out << std::format("actor_expression {}\n", expressions[actor.expression].command);
					const auto bank = hookshot::SceneBankPoses();
					if (actor.bankPose > 0 && static_cast<std::size_t>(actor.bankPose) <= bank.size())
						out << std::format("actor_bank_pose {}\n", bank[static_cast<std::size_t>(actor.bankPose) - 1].key);
					if (actor.bankFace > 0 && static_cast<std::size_t>(actor.bankFace) <= bank.size())
						out << std::format("actor_bank_face {}\n", bank[static_cast<std::size_t>(actor.bankFace) - 1].key);
					if (actor.faceStrength != 1 || actor.partFace != std::array<int, 3>{} || actor.partStrength != std::array<float, 3>{ 1, 1, 1 }) {
						out << std::format("actor_face {}", actor.faceStrength);
						for (std::size_t part = 0; part < 3; ++part) {
							const int f = actor.partFace[part];
							out << std::format(" {} {}", actor.partStrength[part], f < 0 ? "-" : f > 0 && static_cast<std::size_t>(f) <= bank.size() ? bank[static_cast<std::size_t>(f) - 1].key : "=");
						}
						out << "\n";
					}
					if (actor.liveFace > 0) out << std::format("actor_live_face {}\n", actor.liveFace);
					if (actor.eyeClose != std::array<float, 2>{} || actor.eyeManual) out << std::format("actor_eyes {} {} {}\n", actor.eyeClose[0], actor.eyeClose[1], actor.eyeManual ? 1 : 0);
					if (actor.eyeAim != std::array<float, 2>{}) out << std::format("actor_eye_aim {} {}\n", actor.eyeAim[0], actor.eyeAim[1]);
					if (actor.faceSlider != decltype(actor.faceSlider){}) {
						out << "actor_face_sliders";
						for (const float v : actor.faceSlider) out << ' ' << v;
						out << "\n";
					}
					if (actor.lookAtCamera || actor.leftHand || actor.rightHand)
						out << std::format("actor_head_hand {} {} {}\n", actor.lookAtCamera, actor.leftHand, actor.rightHand);
					if (actor.fingerCurl != std::array<float, 10>{}) {
						out << "actor_fingers";
						for (const float v : actor.fingerCurl) out << std::format(" {}", v);
						out << "\n";
					}
					if (actor.idleAnim) out << "actor_idle 1\n";
					if (actor.hasRotQuat || actor.pitch != 0.0F || actor.roll != 0.0F)
						out << std::format("actor_rot {} {} {} {} {} {} {} {}\n", actor.pitch, actor.roll, actor.hasRotQuat ? 1 : 0,
							actor.rotBaseYaw, actor.rotQuat[0], actor.rotQuat[1], actor.rotQuat[2], actor.rotQuat[3]);
					// actor_place <No Collision 0|1> <has a spawn turn 0|1> <spawn turn, degrees>: only when there is something to keep
					if (actor.noclip || actor.hasSpawnYaw)
						out << std::format("actor_place {} {} {}\n", actor.noclip ? 1 : 0, actor.hasSpawnYaw ? 1 : 0, actor.spawnYaw);
					if (actor.heldBy) {
						const auto& list = *st.actors;
						const auto holder = std::ranges::find(list, actor.heldBy, &hookshot::SceneActor::id);
						if (holder != list.end())
							out << std::format("actor_hold {} {} {} {} {} {} {} {}\n", holder - list.begin(), actor.holdHand,
								actor.holdOffset[0], actor.holdOffset[1], actor.holdOffset[2], actor.holdTurn[0], actor.holdTurn[1], actor.holdTurn[2]);
					}
					for (std::size_t i = 0; i < actor.joints.size(); ++i) {
						const auto& edit = actor.joints[i];
						if (edit == hookshot::SceneJointEdit{}) continue;
						hookshot::SceneJointInfo info;
						if (!hookshot::SceneActorJointInfo(actor.id, i, info)) continue;
						out << std::format("actor_joint {} {} {} {} {} {} {}\n", info.bone,
							edit.rotation[0], edit.rotation[1], edit.rotation[2], edit.translation[0], edit.translation[1], edit.translation[2]);
					}
				}
			}
			if (st.backdrop) {
				const auto [color, style, distance, edge] = *st.backdrop;
				out << std::format("backdrop {} {} {} {}\n", color, style, distance, edge);
			}
			if (st.backdropWall) {
				const auto& w = *st.backdropWall;
				out << std::format("backdrop_wall {} {} {} {} {} {} {} {} {} {}\n",
					w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]);
			}
			if (st.editorMasks) {
				for (const auto& mk : *st.editorMasks) out << "editor_mask " << EncodeEditorMask(mk) << "\n";
			}
			if (st.sceneFx) {
				const auto& fx = *st.sceneFx;
				out << std::format("scene_fx {} {} {} {} {} {} {} {}\n",
					fx[0], fx[1], fx[2], fx[3], fx[4], fx[5], fx[6], fx[7]);
			}
			if (st.sceneFxPlace) {
				const auto& fp = *st.sceneFxPlace;
				out << std::format("scene_fx_place {} {} {} {} {} {} {}\n", fp[0], fp[1], fp[2], fp[3], fp[4], fp[5], fp[6]);
			}
			if (st.sceneFxObjs) {
				out << "scene_fx_objs\n";
				for (const auto& fx : *st.sceneFxObjs)
					out << std::format("scene_fx_obj {} {} {} {} {} {} {} {}\n", fx.type, fx.amount, fx.pos[0], fx.pos[1], fx.pos[2], fx.radius, fx.seed, fx.hue);
			}
			if (st.sceneWeather) out << std::format("scene_weather {} {} {} {}\n", (*st.sceneWeather)[0], (*st.sceneWeather)[1], (*st.sceneWeather)[2], (*st.sceneWeather)[3]);
			if (st.hidePlayer) out << std::format("hide_link {}\n", int(*st.hidePlayer));
			if (st.dayMinutes) out << std::format("day_time {}\n", *st.dayMinutes);
			if (st.hideWorld) out << std::format("hide_world {}\n", *st.hideWorld);
			if (st.lutData) {
				if (st.lutData->empty()) out << "lut none\n";
				else out << "lut data " << std::quoted(st.lutName) << ' ' << *st.lutData << '\n';
			}
			for (const auto& [k, v] : st.cells) out << "cell " << k << "=" << v << "\n";
		}
		out.close();
		if (out && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
		std::filesystem::remove(temp, ec);
		Notify("Could not write the save states file", true);
		return false;
	}

	void Photomode::SaveStateNow()
	{
		if (!_statesLoaded) LoadStates();
		SaveState st;
		if (!_adapter.GetCamera(st.pose)) {
			Notify("Save State needs the camera's place (the game's adapter)", true);
			return;
		}
		int n = 1;
		for (bool taken = true; taken; ++n) {
			taken = false;
			for (const auto& s : _states) taken |= s.name == std::format("State {}", n);
			if (!taken) break;
		}
		st.name = std::format("State {}", n);
		st.focusU = _cs.focusU;
		st.focusV = _cs.focusV;
		st.lights = _wl;
		if (hookshot::CanBuildScene()) st.actors = _sceneActors;
		st.backdrop = std::array{ _backdrop, _backdropStyle, _backdropOffset, _backdropEdge };
		st.backdropWall = std::array{ _backdropWallInit ? 1.0F : 0.0F, _backdropPos[0], _backdropPos[1], _backdropPos[2],
			_backdropYaw, _backdropWidth, _backdropHeight, _backdropHue, _backdropSat, _backdropVal };
		st.editorMasks = _editorMasks;
		st.sceneFx = std::array{ 0.0F, 0.0F, 0.0F, _fxFog, _fxRain, _fxDepth, _fxSeed, _fxHue };  // (0..2: the old single effect, now sceneFxObjs)
		st.sceneFxObjs = _sceneFx;
		st.sceneFxPlace = std::array{ _fxPosInit ? 1.0F : 0.0F, _fxPos[0], _fxPos[1], _fxPos[2], _fxRadius, _fxFogSat, _fxFogBright };
		st.sceneWeather = std::array{ _fxSnow, _fxWind, _fxLightning, _fxClouds };
		st.hidePlayer = _hidePlayer;
		// the time of day (the user 2026-11-29: "loading a save state doesnt load the time, so if i saved at 6AM and load at noon its staying noon")
		if (double clock = 0; hookshot::ClockSeconds(clock)) st.dayMinutes = static_cast<int>(std::fmod(clock / 60.0, 24.0 * 60.0));
		st.hideWorld = (_hideMonsters ? 1 : 0) | (_hideNpcs ? 2 : 0) | (_hideAnimals ? 4 : 0);
		st.ambient = _rig.ambient;
		st.bounce = _rig.bounce;
		st.contact = _rig.contact;
		st.gain = _rigGain;
		st.lutData = _importedLutData;
		st.lutName = _importedLutName;
		st.cells.emplace_back("editor_point_curve", film::EncodePointCurve(_gradeAdjustments.pointCurve));
		for (const auto& t : _tabs) {
			if (t.name != "Camera" && t.name != "Recipes" && t.name != "Shot" && t.name != "Editor") continue;
			for (const auto& c : t.cells) {
				if (c.key.empty() || !c.options) continue;
				if (c.editorSection >= 0) {
					st.cells.emplace_back(c.key, c.Value());
					continue;
				}
				const auto opts = c.options();
				if (opts.empty()) continue;
				st.cells.emplace_back(c.key, opts[static_cast<std::size_t>(std::clamp(c.index(), 0, static_cast<int>(opts.size()) - 1))]);
			}
		}
		_states.push_back(std::move(st));
		if (!WriteStates()) {
			_states.pop_back();
			return;
		}
		_stateSel = static_cast<int>(_states.size()) - 1;
		log::Info("save state: {} at ({:.2f}, {:.2f}, {:.2f})", _states.back().name, _states.back().pose.position[0], _states.back().pose.position[1], _states.back().pose.position[2]);
		Notify(_states.back().name + " saved");
	}

	void Photomode::ApplyState(int i)
	{
		if (!_statesLoaded) LoadStates();
		if (i < 0 || i >= static_cast<int>(_states.size())) {
			Notify("No save state yet: Save State first", true);
			return;
		}
		const auto& st = _states[static_cast<std::size_t>(i)];
		const auto pointCurve = std::ranges::find(st.cells, "editor_point_curve", &std::pair<std::string, std::string>::first);
		if (pointCurve != st.cells.end()) {
			if (auto points = film::DecodePointCurve(pointCurve->second)) SetPointCurve(std::move(*points));
		} else if (std::ranges::any_of(st.cells, [](const auto& cell) { return cell.first.starts_with("editor_"); })) {
			SetPointCurve({});
		}
		if (st.lutData) {
			auto cube = st.lutData->empty() ? std::optional<film::Lut3D>{} : film::DecodeCube(*st.lutData);
			if (!st.lutData->empty() && !cube) {
				Notify("Could not load the LUT in this save state", true);
				return;
			}
			SetImportedLut(std::move(cube), st.lutName, *st.lutData);
		}
		for (const auto& [k, v] : st.cells)  // the camera settings first (the lens sets the field of view)
			for (auto& t : _tabs)
				for (auto& c : t.cells) {
					if (c.key != k || !c.options) continue;
					const auto opts = c.options();
					for (int o = 0; o < static_cast<int>(opts.size()); ++o)
						if (opts[static_cast<std::size_t>(o)] == v) {
							if (c.index() != o) c.select(o);
							break;
						}
				}
		SetFocusPoint(st.focusU, st.focusV);
		if (!_adapter.IsFreeCamera()) _adapter.SetFreeCamera(true);
		PmCameraPose p = st.pose;
		_adapter.SetCamera(p);
		if (st.lights) {
			_wl = *st.lights;
			_wlSel = _wl.empty() ? -1 : 0;
			_wlDrag = {};
			_lwDrag = -1;
			_rig.ambient = st.ambient;
			_rig.bounce = st.bounce;
			_rig.contact = st.contact;
			_rigGain = st.gain;
			++_rigVersion;
		}
		if (st.actors && hookshot::CanBuildScene()) {
			_sceneSliderPreview.reset();
			_lwDrag = -1;
			_sceneActors = *st.actors;
			_sceneEditing = false;
			_sideScroll = 0;
			{  // new ids, and an item held in a hand keeps its holder
				std::vector<std::uint64_t> oldIds;
				for (auto& actor : _sceneActors) oldIds.push_back(actor.id), actor.id = _nextSceneActor++;
				for (auto& actor : _sceneActors) {
					if (!actor.heldBy) continue;
					const auto at = std::ranges::find(oldIds, actor.heldBy);
					actor.heldBy = at == oldIds.end() ? 0 : _sceneActors[static_cast<std::size_t>(at - oldIds.begin())].id;
				}
			}
			_sceneActorSel = 0;
			_sceneJointSel = -1;
			_sceneJointDrag.reset();
			_sceneJointEditing = false;
			// a loaded scene is a new start for undo: nothing from before it can be stepped back to, and the load is no step
			_sceneDrag.reset();
			_sceneSliderOrigin.reset();
			_groundRetryId = -1;
			_sceneUndo.clear();
			_sceneRedo.clear();
			_sceneLastSnap = _sceneActors;
			_sceneSnapInit = true;
			_sceneAutoEdit = false;
		}
		if (st.backdrop) {
			const auto [color, style, distance, edge] = *st.backdrop;
			_backdrop = color;
			_backdropStyle = style;
			_backdropOffset = distance;
			_backdropEdge = edge;
		}
		if (st.backdropWall) {
			const auto& w = *st.backdropWall;
			_backdropWallInit = w[0] > 0.5F;
			_backdropPos = { w[1], w[2], w[3] };
			_backdropOrigin = _backdropPos;
			_backdropYaw = w[4];
			_backdropWidth = std::clamp(w[5], 0.5F, 20.0F);
			_backdropHeight = std::clamp(w[6], 0.5F, 15.0F);
			_backdropHue = std::clamp(w[7], 0.0F, 360.0F);
			_backdropSat = std::clamp(w[8], 0.0F, 1.0F);
			_backdropVal = std::clamp(w[9], 0.0F, 1.0F);
		} else if (st.backdrop) {
			_backdropWallInit = false;  // a state from before walls: its backdrop is placed behind the subject when first drawn
		}
		// A state holds what it was saved with. Anything an older state has no record of (masks, effects, Hide Link) is
		// left as it is now, the same rule as for lights, characters and the backdrop above.
		if (st.editorMasks) {
			_editorMasks = *st.editorMasks;
			_editorMaskTab = _editorMasks.empty() ? -1 : 0;
			_maskDragMode = 0;
		}
		if (st.sceneFx) {
			const auto& fx = *st.sceneFx;
			_fxFog = fx[3];
			_fxRain = fx[4]; _fxDepth = fx[5]; _fxSeed = fx[6]; _fxHue = fx[7];
		}
		_fxSnow = st.sceneWeather ? std::clamp((*st.sceneWeather)[0], 0.0F, 1.0F) : 0.0F;  // (states saved before snow existed: none)
		_fxWind = st.sceneWeather ? std::clamp((*st.sceneWeather)[1], -1.0F, 1.0F) : 0.0F;
		_fxLightning = st.sceneWeather ? std::clamp((*st.sceneWeather)[2], 0.0F, 1.0F) : 0.0F;
		_fxClouds = st.sceneWeather ? std::clamp((*st.sceneWeather)[3], 0.0F, 1.0F) : 0.0F;
		if (st.sceneFxPlace) {
			const auto& fp = *st.sceneFxPlace;
			_fxPosInit = fp[0] > 0.5F;
			_fxPos = { fp[1], fp[2], fp[3] };
			_fxRadius = std::clamp(fp[4], 0.4F, 12.0F);
			_fxFogSat = std::clamp(fp[5], 0.0F, 1.0F);
			_fxFogBright = std::clamp(fp[6], 0.0F, 1.5F);
		}
		if (st.sceneFxObjs) {
			_sceneFx = *st.sceneFxObjs;
			_fxSel = _sceneFx.empty() ? -1 : 0;
		} else if (st.sceneFx && st.sceneFxPlace && (*st.sceneFxPlace)[0] > 0.5F) {
			// an older state: its one placed smoke / explosion / sparks become effect objects at the same spot
			const auto& ofx = *st.sceneFx;
			const auto& ofp = *st.sceneFxPlace;
			_sceneFx.clear();
			for (int k = 0; k < 3; ++k)
				if (ofx[static_cast<std::size_t>(k)] > 0.001F) {
					SceneFx o;
					o.type = k, o.amount = std::clamp(ofx[static_cast<std::size_t>(k)], 0.0F, 1.0F), o.pos = { ofp[1], ofp[2], ofp[3] };
					o.radius = std::clamp(ofp[4], 0.05F, 30.0F), o.seed = ofx[6], o.hue = ofx[7];
					_sceneFx.push_back(o);
				}
			_fxSel = _sceneFx.empty() ? -1 : 0;
		}
		if (st.hideWorld) {
			_hideMonsters = (*st.hideWorld & 1) != 0, _hideNpcs = (*st.hideWorld & 2) != 0, _hideAnimals = (*st.hideWorld & 4) != 0;
			SendHideWorld();
		}
		if (st.dayMinutes && hookshot::CanSetDayHour()) {  // (applied by UpdateDayHour, as the TIME slider does)
			_dayHour = *st.dayMinutes / 60;
			_dayMinute = *st.dayMinutes % 60;
		}
		if (st.hidePlayer) {
			_hidePlayer = *st.hidePlayer;
			hookshot::SetHidePlayer(_hidePlayer);
		}
		log::Info("save state: loaded {}{}", st.name, st.dayMinutes ? "" : " (no time of day in it)");
		// a state saved before 2026-11-29 holds no time of day (the user: "saved at 6 AM, loaded at noon, stays noon": his State 1
		// was from 2026-11-28): say so, so it can be saved again
		Notify(st.dayMinutes || !hookshot::CanSetDayHour() ? st.name + " loaded" : st.name + " loaded (saved before states kept the time: save it again to keep it)");
		MarkDirty();
	}

	void Photomode::DeleteState(int i)
	{
		if (!_statesLoaded) LoadStates();
		if (i < 0 || i >= static_cast<int>(_states.size())) return;
		auto removed = std::move(_states[static_cast<std::size_t>(i)]);
		_states.erase(_states.begin() + i);
		if (!WriteStates()) {
			_states.insert(_states.begin() + i, std::move(removed));
			return;
		}
		_stateSel = std::clamp(_stateSel, 0, std::max(0, static_cast<int>(_states.size()) - 1));
		Notify(removed.name + " deleted");
	}

	// ---- custom poses -----------------------------------------------------------------------------------------------

	std::filesystem::path Photomode::CustomPoseFile() const
	{
		return _dllDir / L"states" / std::filesystem::path(ExeKey() + ".poses.txt");
	}

	void Photomode::LoadCustomPoses()
	{
		_customPosesLoaded = true;
		_customPoses.clear();
		std::ifstream in(CustomPoseFile(), std::ios::binary);
		std::string   line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			if (line.starts_with("pose ")) {
				_customPoses.push_back({});
				_customPoses.back().name = line.substr(5);
			} else if (_customPoses.empty()) {
				continue;
			} else if (line.starts_with("shared ")) {
				_customPoses.back().sharedPoseKey = line.substr(7);
			} else if (line.starts_with("hands ")) {
				int lh = 0, rh = 0;
				std::istringstream f(line.substr(6));
				if (f >> lh >> rh) {
					_customPoses.back().leftHand = std::clamp(lh, 0, 5);
					_customPoses.back().rightHand = std::clamp(rh, 0, 5);
				}
			} else if (line.starts_with("joint ")) {
				std::string key;
				float rx = 0, ry = 0, rz = 0, tx = 0, ty = 0, tz = 0;
				std::istringstream f(line.substr(6));
				if ((f >> key >> rx >> ry >> rz >> tx >> ty >> tz) &&
					std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz) &&
					std::isfinite(tx) && std::isfinite(ty) && std::isfinite(tz)) {
					const hookshot::SceneJointEdit edit{
						{ std::clamp(rx, -180.0F, 180.0F), std::clamp(ry, -180.0F, 180.0F), std::clamp(rz, -180.0F, 180.0F) },
						{ std::clamp(tx, -2.0F, 2.0F), std::clamp(ty, -2.0F, 2.0F), std::clamp(tz, -2.0F, 2.0F) }
					};
					const auto fixed = std::ranges::find_if(hookshot::kSceneJoints, [&](const auto& item) { return key == item.bone; });
					if (fixed != hookshot::kSceneJoints.end()) _customPoses.back().joints[static_cast<std::size_t>(fixed - hookshot::kSceneJoints.begin())] = edit;
					else _customPoses.back().own.emplace_back(key, edit);  // one of a character's own joints
				}
			}
		}
		_customPoseSel = std::clamp(_customPoseSel, 0, std::max(0, static_cast<int>(_customPoses.size()) - 1));
	}

	bool Photomode::WriteCustomPoses()
	{
		const auto path = CustomPoseFile();
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		if (!out) {
			Notify("Could not write custom poses file", true);
			return false;
		}
		for (const auto& p : _customPoses) {
			out << "pose " << p.name << "\n";
			if (!p.sharedPoseKey.empty()) out << "shared " << p.sharedPoseKey << "\n";
			if (p.leftHand || p.rightHand) out << "hands " << p.leftHand << " " << p.rightHand << "\n";
			for (std::size_t j = 0; j < p.joints.size(); ++j) {
				const auto& e = p.joints[j];
				if (e == hookshot::SceneJointEdit{}) continue;
				out << std::format("joint {} {:.3f} {:.3f} {:.3f} {:.4f} {:.4f} {:.4f}\n",
					hookshot::kSceneJoints[j].bone,
					e.rotation[0], e.rotation[1], e.rotation[2],
					e.translation[0], e.translation[1], e.translation[2]);
			}
			for (const auto& [bone, e] : p.own)
				out << std::format("joint {} {:.3f} {:.3f} {:.3f} {:.4f} {:.4f} {:.4f}\n", bone,
					e.rotation[0], e.rotation[1], e.rotation[2], e.translation[0], e.translation[1], e.translation[2]);
		}
		out.flush();
		return static_cast<bool>(out);
	}

	void Photomode::SaveCustomPoseNow()
	{
		if (!_customPosesLoaded) LoadCustomPoses();
		if (_sceneActorSel < 0 || _sceneActorSel >= static_cast<int>(_sceneActors.size())) {
			Notify("Select a Studio actor first", true);
			return;
		}
		const auto& actor = _sceneActors[static_cast<std::size_t>(_sceneActorSel)];
		CustomPose p;
		int num = 1;
		for (const auto& existing : _customPoses) {
			int n = 0;
			if (sscanf_s(existing.name.c_str(), "Custom Pose %d", &n) == 1 && n >= num) num = n + 1;
		}
		p.name = std::format("Custom Pose {}", num);
		const auto sharedPoses = hookshot::SceneSharedPoses();
		if (actor.sharedPose > 0 && static_cast<std::size_t>(actor.sharedPose) < sharedPoses.size())
			p.sharedPoseKey = std::string(sharedPoses[static_cast<std::size_t>(actor.sharedPose)].key);
		p.leftHand = actor.leftHand;
		p.rightHand = actor.rightHand;
		std::copy_n(actor.joints.begin(), p.joints.size(), p.joints.begin());
		for (std::size_t s = hookshot::kSceneJoints.size(); s < actor.joints.size(); ++s) {
			hookshot::SceneJointInfo info;
			if (actor.joints[s] != hookshot::SceneJointEdit{} && hookshot::SceneActorJointInfo(actor.id, s, info)) p.own.emplace_back(info.bone, actor.joints[s]);
		}
		_customPoses.push_back(std::move(p));
		if (!WriteCustomPoses()) {
			_customPoses.pop_back();
			return;
		}
		_customPoseSel = static_cast<int>(_customPoses.size()) - 1;
		log::Info("custom pose: saved {}", _customPoses.back().name);
		Notify(_customPoses.back().name + " saved");
	}

	void Photomode::ApplyCustomPose(int i)
	{
		if (!_customPosesLoaded) LoadCustomPoses();
		if (i < 0 || i >= static_cast<int>(_customPoses.size())) {
			Notify("No custom pose saved yet", true);
			return;
		}
		if (_sceneActorSel < 0 || _sceneActorSel >= static_cast<int>(_sceneActors.size())) {
			Notify("Select a Studio actor first", true);
			return;
		}
		auto& actor = _sceneActors[static_cast<std::size_t>(_sceneActorSel)];
		const auto& p = _customPoses[static_cast<std::size_t>(i)];
		if (hookshot::SceneAssets()[static_cast<std::size_t>(actor.asset)].category == hookshot::SceneCategory::Item) return;  // (items don't pose)
		{  // already on this character as saved: nothing to do (the arrows on a one-pose list re-loaded it on every click:
		   // the user 2026-11-28 "clicking the custom pose arrows keeps 'loading custom pose'")
			auto joints = decltype(actor.joints){};
			std::ranges::copy(p.joints, joints.begin());
			if (_customPoseSel == i && actor.joints == joints && actor.leftHand == p.leftHand && actor.rightHand == p.rightHand && p.own.empty()) return;
		}
		actor.sharedPose = 0;
		if (!p.sharedPoseKey.empty()) {
			const auto sharedPoses = hookshot::SceneSharedPoses();
			for (std::size_t k = 1; k < sharedPoses.size(); ++k) {
				if (sharedPoses[k].key == p.sharedPoseKey) {
					actor.sharedPose = static_cast<int>(k);
					break;
				}
			}
		}
		actor.leftHand = p.leftHand;
		actor.rightHand = p.rightHand;
		actor.joints = {};
		std::ranges::copy(p.joints, actor.joints.begin());
		actor.pendingJoints = p.own;  // (placed by name once this character's own joints are known: ResolvePendingJoints)
		_customPoseSel = i;
		_sceneJointDrag.reset();
		MarkDirty();
		log::Info("custom pose: loaded {}", p.name);
		Notify(p.name + " loaded");
	}

	void Photomode::DeleteCustomPose(int i)
	{
		if (!_customPosesLoaded) LoadCustomPoses();
		if (i < 0 || i >= static_cast<int>(_customPoses.size())) return;
		auto removed = std::move(_customPoses[static_cast<std::size_t>(i)]);
		_customPoses.erase(_customPoses.begin() + i);
		if (!WriteCustomPoses()) {
			_customPoses.insert(_customPoses.begin() + i, std::move(removed));
			return;
		}
		_customPoseSel = std::clamp(_customPoseSel, 0, std::max(0, static_cast<int>(_customPoses.size()) - 1));
		Notify(removed.name + " deleted");
	}

	// ---- saved expressions (the user 2026-11-27: "a 'Save expression' button like we do for saving poses in the joint editor") ----
	namespace
	{
		std::string BankKey(int bank)  // 1 + index into SceneBankPoses() -> its key ("" for none)
		{
			const auto all = hookshot::SceneBankPoses();
			return bank > 0 && static_cast<std::size_t>(bank) <= all.size() ? all[static_cast<std::size_t>(bank) - 1].key : std::string();
		}
		int BankIndex(const std::string& key)
		{
			if (key.empty()) return 0;
			const auto all = hookshot::SceneBankPoses();
			for (std::size_t i = 0; i < all.size(); ++i)
				if (all[i].key == key) return static_cast<int>(i) + 1;
			return 0;
		}
	}

	void Photomode::LoadCustomFaces()
	{
		_customFacesLoaded = true;
		_customFaces.clear();
		std::ifstream in(_dllDir / L"states" / std::filesystem::path(ExeKey() + ".faces.txt"), std::ios::binary);
		std::string   line;
		while (std::getline(in, line)) {
			if (!line.empty() && line.back() == '\r') line.pop_back();
			const auto sp = line.find(' ');
			const std::string key = line.substr(0, sp), rest = sp == std::string::npos ? std::string() : line.substr(sp + 1);
			if (key == "face") { _customFaces.push_back({}); _customFaces.back().name = rest; continue; }
			if (_customFaces.empty()) continue;
			auto& f = _customFaces.back();
			std::istringstream v(rest);
			if (key == "pack") f.pack = rest;
			else if (key == "expression") v >> f.expression;
			else if (key == "live") v >> f.liveFace;
			else if (key == "shared") f.sharedKey = rest;
			else if (key == "bank") f.bankKey = rest;
			else if (key == "strength") v >> f.faceStrength;
			else if (key == "eyes") v >> f.eyeClose[0] >> f.eyeClose[1];
			else if (key == "parts") v >> f.partStrength[0] >> f.partStrength[1] >> f.partStrength[2];
			else if (key == "sliders") for (auto& s : f.faceSlider) v >> s;
			else if (key.starts_with("part") && key.size() == 5 && key[4] >= '0' && key[4] <= '2') f.partKey[static_cast<std::size_t>(key[4] - '0')] = rest;
		}
		_customFaceSel = std::clamp(_customFaceSel, 0, std::max(0, static_cast<int>(_customFaces.size()) - 1));
	}

	bool Photomode::WriteCustomFaces()
	{
		const auto path = _dllDir / L"states" / std::filesystem::path(ExeKey() + ".faces.txt");
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		std::ofstream out(path, std::ios::binary | std::ios::trunc);
		if (!out) {
			Notify("Could not write the saved expressions file", true);
			return false;
		}
		for (const auto& f : _customFaces) {
			out << "face " << f.name << "\npack " << f.pack << "\n";
			out << std::format("expression {}\nlive {}\n", f.expression, f.liveFace);
			if (!f.sharedKey.empty()) out << "shared " << f.sharedKey << "\n";
			if (!f.bankKey.empty()) out << "bank " << f.bankKey << "\n";
			for (std::size_t p = 0; p < 3; ++p)
				if (!f.partKey[p].empty()) out << "part" << p << " " << f.partKey[p] << "\n";
			out << std::format("strength {:.2f}\neyes {:.2f} {:.2f}\nparts {:.2f} {:.2f} {:.2f}\nsliders", f.faceStrength, f.eyeClose[0], f.eyeClose[1],
				f.partStrength[0], f.partStrength[1], f.partStrength[2]);
			for (const float s : f.faceSlider) out << std::format(" {:.2f}", s);
			out << "\n";
		}
		out.flush();
		return static_cast<bool>(out);
	}

	void Photomode::SaveCustomFaceNow()
	{
		if (!_customFacesLoaded) LoadCustomFaces();
		if (_sceneActorSel < 0 || _sceneActorSel >= static_cast<int>(_sceneActors.size())) {
			Notify("Select a Studio character first", true);
			return;
		}
		const auto& a = _sceneActors[static_cast<std::size_t>(_sceneActorSel)];
		CustomFace f;
		int num = 1;
		for (const auto& existing : _customFaces) {
			int n = 0;
			if (sscanf_s(existing.name.c_str(), "Expression %d", &n) == 1 && n >= num) num = n + 1;
		}
		f.name = std::format("Expression {}", num);
		const auto& assets = hookshot::SceneAssets();
		if (a.asset >= 0 && static_cast<std::size_t>(a.asset) < assets.size()) f.pack = assets[static_cast<std::size_t>(a.asset)].pack;
		f.expression = a.expression, f.liveFace = a.liveFace;
		const auto shared = hookshot::SceneSharedExpressions();
		if (a.sharedExpression > 0 && static_cast<std::size_t>(a.sharedExpression) < shared.size()) f.sharedKey = std::string(shared[static_cast<std::size_t>(a.sharedExpression)].key);
		f.bankKey = BankKey(a.bankFace);
		for (std::size_t p = 0; p < 3; ++p) f.partKey[p] = a.partFace[p] < 0 ? std::string("-") : BankKey(a.partFace[p]);
		f.faceStrength = a.faceStrength, f.eyeClose = a.eyeClose, f.partStrength = a.partStrength, f.faceSlider = a.faceSlider;
		_customFaces.push_back(std::move(f));
		if (!WriteCustomFaces()) {
			_customFaces.pop_back();
			return;
		}
		_customFaceSel = static_cast<int>(_customFaces.size()) - 1;
		log::Info("saved expression: {}", _customFaces.back().name);
		Notify(_customFaces.back().name + " saved");
	}

	void Photomode::ApplyCustomFace(int i)
	{
		if (!_customFacesLoaded) LoadCustomFaces();
		if (i < 0 || i >= static_cast<int>(_customFaces.size())) {
			Notify("No expression saved yet", true);
			return;
		}
		if (_sceneActorSel < 0 || _sceneActorSel >= static_cast<int>(_sceneActors.size())) {
			Notify("Select a Studio character first", true);
			return;
		}
		auto& a = _sceneActors[static_cast<std::size_t>(_sceneActorSel)];
		const auto& f = _customFaces[static_cast<std::size_t>(i)];
		const auto& assets = hookshot::SceneAssets();
		const bool same = a.asset >= 0 && static_cast<std::size_t>(a.asset) < assets.size() && assets[static_cast<std::size_t>(a.asset)].pack == f.pack;
		// a character's own Expression list differs per character: it only carries over to the same character
		a.expression = same ? f.expression : 0;
		a.liveFace = f.liveFace;
		a.sharedExpression = 0;
		const auto shared = hookshot::SceneSharedExpressions();
		for (std::size_t k = 1; k < shared.size() && !f.sharedKey.empty(); ++k)
			if (shared[k].key == f.sharedKey) a.sharedExpression = static_cast<int>(k);
		a.bankFace = BankIndex(f.bankKey);
		for (std::size_t p = 0; p < 3; ++p) a.partFace[p] = f.partKey[p] == "-" ? -1 : BankIndex(f.partKey[p]);
		a.faceStrength = f.faceStrength, a.eyeClose = f.eyeClose, a.partStrength = f.partStrength, a.faceSlider = f.faceSlider;
		a.eyeManual = true;
		_customFaceSel = i;
		MarkDirty();
		log::Info("saved expression: loaded {}{}", f.name, same || !f.expression ? "" : " (made on another character: its own Expression left out)");
		Notify(f.name + " loaded");
	}

	void Photomode::DeleteCustomFace(int i)
	{
		if (!_customFacesLoaded) LoadCustomFaces();
		if (i < 0 || i >= static_cast<int>(_customFaces.size())) return;
		auto removed = std::move(_customFaces[static_cast<std::size_t>(i)]);
		_customFaces.erase(_customFaces.begin() + i);
		if (!WriteCustomFaces()) {
			_customFaces.insert(_customFaces.begin() + i, std::move(removed));
			return;
		}
		_customFaceSel = std::clamp(_customFaceSel, 0, std::max(0, static_cast<int>(_customFaces.size()) - 1));
		Notify(removed.name + " deleted");
	}
}

// ---- the LIGHTING window (the user, 2026-11-22: "its own pop up ... just like cyberpunks") --------------------------------
namespace pm
{
	namespace
	{
		constexpr ImU32 kWinBg = IM_COL32(12, 12, 16, 222), kAccent = IM_COL32(255, 226, 77, 255), kLabel = IM_COL32(205, 205, 212, 255);
		constexpr ImU32 kDim = IM_COL32(110, 110, 118, 255), kValue = IM_COL32(255, 255, 255, 255), kTrack = IM_COL32(255, 255, 255, 40);
		bool  InR(const float r[4], float x, float y) { return x >= r[0] && x < r[2] && y >= r[1] && y < r[3]; }
		ImU32 HueCol(float h, int a = 255)
		{
			const float r = std::clamp(std::abs(h * 6 - 3) - 1, 0.0F, 1.0F), g = std::clamp(2 - std::abs(h * 6 - 2), 0.0F, 1.0F), b = std::clamp(2 - std::abs(h * 6 - 4), 0.0F, 1.0F);
			return IM_COL32(static_cast<int>(r * 255), static_cast<int>(g * 255), static_cast<int>(b * 255), a);
		}
		constexpr float kKMin = 1500, kKMax = 10000;
	}

	bool Photomode::WlSubject(const PmCameraPose& cp, double s[3], double& z) const
	{
		const auto pose = PoseOf(cp);
		const auto f = cam::Forward(pose), r = cam::Right(pose), u = cam::Up(pose);
		z = 3.0;
		float raw = 0;
		if (_renderer && _renderer->DepthProbe(raw)) {
			const double m = DepthToMetres(raw);
			if (m > 0.2 && m < 80) z = m;
		}
		const double tx = std::tan(cp.hfovDeg * kRad / 2), ty = tx * _view.h / std::max(1.0F, _view.w);
		const double nx = (_cs.focusU * 2 - 1) * tx, ny = (1 - _cs.focusV * 2) * ty, upm = Upm(cp);
		s[0] = cp.position[0] + (f.x + r.x * nx + u.x * ny) * z * upm;
		s[1] = cp.position[1] + (f.y + r.y * nx + u.y * ny) * z * upm;
		s[2] = cp.position[2] + (f.z + r.z * nx + u.z * ny) * z * upm;
		return true;
	}

	std::vector<Photomode::LightRow> Photomode::LightRows()
	{
		const bool            has = _wlSel >= 0 && _wlSel < static_cast<int>(_wl.size());
		auto                  L = [this]() -> WorldLight& { return _wl[static_cast<std::size_t>(_wlSel)]; };
		std::vector<LightRow> rows;
		auto choice = [&](std::string label, int count, std::function<float()> get, std::function<void(float)> set, std::function<std::string()> text, bool en) {
			LightRow r;
			r.label = std::move(label), r.kind = 0, r.count = count, r.get = std::move(get), r.set = std::move(set), r.text = std::move(text), r.enabled = en;
			rows.push_back(std::move(r));
		};
		auto slider = [&](std::string label, int kind, std::function<float()> get, std::function<void(float)> set, std::function<std::string()> text, bool en, float initial) {
			LightRow r;
			r.label = std::move(label), r.kind = kind, r.get = std::move(get), r.set = std::move(set), r.text = std::move(text), r.enabled = en;
			r.reset = [set = r.set, initial] { set(std::clamp(initial, 0.0F, 1.0F)); };
			rows.push_back(std::move(r));
		};
		auto button = [&](std::string label, std::string text, std::function<void()> act, bool en) {
			LightRow r;
			r.label = std::move(label), r.kind = 5, r.text = [text] { return text; }, r.set = [act](float) { act(); }, r.get = [] { return 0.0F; }, r.enabled = en;
			rows.push_back(std::move(r));
		};
		const bool supportsNative = hookshot::CanUseNativeSpots();
		const bool native = has && L().native && supportsNative;
		const bool spot = has && L().look.type == sl::Type::Spot;
		{
			LightRow r;
			r.label = "LIGHT", r.kind = 0, r.wrap = true, r.enabled = !_wl.empty();
			r.count = std::max(1, static_cast<int>(_wl.size()));
			r.get = [this] { return static_cast<float>(std::max(0, _wlSel)); };
			r.set = [this](float v) { if (!_wl.empty()) _wlSel = std::clamp(static_cast<int>(v), 0, static_cast<int>(_wl.size()) - 1); };
			r.text = [this, has] { return _wl.empty() ? std::string("none") : has ? std::format("{}  of  {}", _wlSel + 1, _wl.size()) : std::string("Select a light"); };
			if (_wl.size() >= 3) {
				const std::size_t nLights = _wl.size();
				r.options = [nLights] {
					std::vector<std::string> opts;
					opts.reserve(nLights);
					for (std::size_t k = 0; k < nLights; ++k) opts.push_back(std::format("Light {}", k + 1));
					return opts;
				};
			}
			rows.push_back(std::move(r));
		}
		// (2026-11-28, the user: "just have an "add light" button for now rather than specific types since they aren't working anyway ...
		// just having a standard "light" is fine for now. just use the natural light.") One button: a game Spot light (its own shading
		// and shadows). The other types stay in the code (Save States, `wlight add <t>`), out of the menu: TYPE is hidden below.)
		button("ADD LIGHT", "+ Add Light", [this] { AddWorldLight(2); }, WorldLightsOn());
		button("DELETE LIGHT", "Delete", [this] { DeleteWorldLight(_wlSel); }, has);
		// every light on / off at once (the user 2026-11-28: "we should have a TOGGLE ALL LIGHTS ON/OFF box"); shows On while any is on
		choice("ALL LIGHTS", 2, [this] { return std::ranges::any_of(_wl, &WorldLight::on) ? 1.0F : 0.0F; },
			[this](float v) { for (auto& w : _wl) w.on = v > 0.5F; },
			[this] { return std::string(_wl.empty() ? "-" : std::ranges::any_of(_wl, &WorldLight::on) ? "On" : "All Off"); }, !_wl.empty());
		choice("STATE", 2, [=] { return has && L().on ? 1.0F : 0.0F; }, [=](float v) { if (has) L().on = v > 0.5F; }, [=] { return std::string(has ? (L().on ? "On" : "Off") : "-"); }, has);
		choice("TYPE", 7, [=] {  // (REFLECTOR: the last entry)
				if (!has) return 0.0F;
				const int cur = L().fixture == 1 ? 4 : L().fixture == 2 ? 5 : L().fixture == 3 ? 6 : L().fixture == 4 ? 7 : static_cast<int>(L().look.type);
				return static_cast<float>(cur > 3 ? cur - 1 : std::clamp(cur, 0, 2));
			},
			[=](float v) {
				if (!has) return;
				const int raw = static_cast<int>(v);
				const int idx = raw >= 3 ? raw + 1 : raw;
				if (idx == 7) L().native = false;
				else if (L().fixture == 4) L().native = supportsNative;  // (a reflector turned into a light: a game light)
				if (idx != 7 && L().fixture == 4) { L().look.power = 2.0F; L().look.spec = true; }  // (REFLECTOR -> a light: a light's brightness)
				if (idx == 7) {  // ---- REFLECTOR ----
					if (L().fixture != 4) L().look.power = 1.0F;  // Strength 100 %
					L().fixture = 4;
					ApplyReflector(L().look, L().reflSurface, L().reflSize);
				}
				else if (idx == 4) { L().fixture = 1; L().look.type = sl::Type::Spot; }
				else if (idx == 5) { L().fixture = 2; L().look.type = sl::Type::Spot; }
				else if (idx == 6) { L().fixture = 3; L().look.type = sl::Type::Spot; }
				else {
					L().fixture = 0;
					L().look.type = idx == 3 ? sl::Type::Spot : static_cast<sl::Type>(std::clamp(idx, 0, 2));
				}
			},
			[=] { return std::string(has ? WorldLightName(L().look.type, native, L().fixture) : "-"); }, has);
		choice("ENGINE", 2, [=] { return has && L().native ? 0.0F : 1.0F; }, [=](float v) { if (has && L().fixture != 4) L().native = supportsNative && v < 0.5F; },
			[=] { return std::string(!has || L().fixture == 4 ? "-" : native ? "Game Light (real shadows)" : "Screen Light"); }, has && supportsNative && L().fixture != 4);
		choice("SHADOW", 2, [=] { return has && L().look.shadow ? 1.0F : 0.0F; },
			[=](float v) {
				if (!has) return;
				L().look.shadow = v > 0.5F;
				if (L().look.shadow && _rig.contact < 0.5F) _rig.contact = 0.7F;
			},
			[=] { return std::string(has && !native ? (L().look.shadow ? "On" : "Off") : "-"); }, has && !native);
		// lights pass (2026-11-26): what the light lights, and the camera-mounted toggle
		choice("LIGHTS", 3, [=] { return has ? static_cast<float>(static_cast<int>(L().look.affect)) : 0.0F; },
			[=](float v) { if (has) L().look.affect = static_cast<sl::Affect>(std::clamp(static_cast<int>(v), 0, 2)); },
			[=] {
				if (!has || native) return std::string("-");
				static constexpr const char* kAffect[]{ "Characters + Scene", "Characters Only", "Scene Only" };
				return std::string(kAffect[std::clamp(static_cast<int>(L().look.affect), 0, 2)]);
			}, has && !native);
		rows.back().options = [] { return std::vector<std::string>{ "Characters + Scene", "Characters Only", "Scene Only" }; };
		// (a checkbox, the user 2026-11-27: "make the snap to camera a checkbox with a hot key"; the key is Snap Light To Camera, K by default)
		choice("SNAP TO CAMERA", 2, [=] { return has && L().follow ? 1.0F : 0.0F; }, [=](float v) { if (has) SetWorldLightFollow(_wlSel, v > 0.5F); },
			[=] { return std::string(has ? (L().follow ? "Follows the camera" : "") : "-"); }, has);
		rows.back().kind = 10;
		const bool following = has && L().follow;
		const float defaultPower = spot ? 2.7F : has && L().look.type == sl::Type::Rim ? 2.5F : 2.0F;
		slider("BRIGHTNESS", 1, [=] { return has ? std::sqrt(std::clamp(L().look.power / 24.0F, 0.0F, 1.0F)) : 0.0F; }, [=](float v) { if (has) L().look.power = 24.0F * v * v; },
			[=] { return has ? std::format("{:.0f}", std::sqrt(std::clamp(L().look.power / 24.0F, 0.0F, 1.0F)) * 100) : std::string("-"); }, has, std::sqrt(defaultPower / 24.0F));
		slider("RANGE", 1, [=] { return has ? std::sqrt(std::clamp((L().look.radius - 0.5F) / 19.5F, 0.0F, 1.0F)) : 0.0F; }, [=](float v) { if (has) L().look.radius = 0.5F + 19.5F * v * v; },
			[=] { return has ? std::format("{:.1f} m", L().look.radius) : std::string("-"); }, has,
			has ? std::sqrt(std::clamp((L().spawnRange - 0.5F) / 19.5F, 0.0F, 1.0F)) : 0.0F);
		slider("SOFTNESS", 1, [=] { return has ? L().look.diffuseSoftness : 0.0F; }, [=](float v) { if (has) L().look.diffuseSoftness = v; },
			[=] { return has ? std::format("{:.0f}%", L().look.diffuseSoftness * 100) : std::string("-"); },
			has && !native && L().look.type != sl::Type::Rim, sl::Light{}.diffuseSoftness);
		PmCameraPose camera{};
		const bool canMove = has && !following && GetViewCamera(camera);
		const double upm = Upm(camera);
		cam::Vec3 offset{};
		if (canMove) offset = { L().pos[0] - camera.position[0], L().pos[1] - camera.position[1], L().pos[2] - camera.position[2] };
		const double length = std::hypot(offset.x, offset.y, offset.z), distance = length / upm;
		const auto direction = length > 0.0001 ? cam::Vec3{ offset.x / length, offset.y / length, offset.z / length } : cam::Forward(PoseOf(camera));
		constexpr float nearDistance = 0.25F, farDistance = 120.0F;
		auto distanceSlider = [](double metres) { return std::sqrt(std::clamp(static_cast<float>((metres - nearDistance) / (farDistance - nearDistance)), 0.0F, 1.0F)); };
		slider("DISTANCE", 1, [=] { return distanceSlider(distance); }, [=](float v) {
			if (!canMove) return;
			const double units = (nearDistance + (farDistance - nearDistance) * v * v) * upm;
			L().pos[0] = camera.position[0] + direction.x * units;
			L().pos[1] = camera.position[1] + direction.y * units;
			L().pos[2] = camera.position[2] + direction.z * units;
		}, [=] { return canMove ? std::format("{:.1f} m", distance) : std::string("-"); }, canMove, has ? distanceSlider(L().spawnDistance) : 0.0F);
		slider("HUE", 2, [=] { return has ? L().look.hue / 360.0F : 0.0F; }, [=](float v) { if (has) L().look.hue = v * 360.0F; },
			[=] { return has ? std::format("{:.0f}", L().look.hue) : std::string("-"); }, has, 0.0F);
		slider("SATURATION", 3, [=] { return has ? L().look.sat : 0.0F; }, [=](float v) { if (has) L().look.sat = v; },
			[=] { return has ? std::format("{:.0f}", L().look.sat * 100) : std::string("-"); }, has, 0.0F);
		slider("TEMPERATURE", 4, [=] { return has ? (L().look.kelvin - kKMin) / (kKMax - kKMin) : 0.0F; }, [=](float v) { if (has) L().look.kelvin = kKMin + v * (kKMax - kKMin); },
			[=] { return has ? std::format("{:.0f} K", std::round(L().look.kelvin / 50) * 50) : std::string("-"); }, has, (sl::Light{}.kelvin - kKMin) / (kKMax - kKMin));
		slider("INNER ANGLE", 1, [=] { return spot ? std::clamp(1.0F - L().look.soft, 0.0F, 1.0F) : 0.0F; }, [=](float v) { if (spot) L().look.soft = 1.0F - v; },
			[=] { return spot ? std::format("{:.0f}", L().look.coneDeg * (1.0F - L().look.soft)) : std::string("-"); }, spot, 0.5F);
		slider("OUTER ANGLE", 1, [=] { return spot ? (L().look.coneDeg - 3.0F) / 77.0F : 0.0F; }, [=](float v) { if (spot) L().look.coneDeg = 3.0F + 77.0F * v; },
			[=] { return spot ? std::format("{:.0f}", L().look.coneDeg) : std::string("-"); }, spot, (25.0F - 3.0F) / 77.0F);
		slider("TURN", 1, [=] { return has ? (std::remainder(L().yaw, 360.0F) + 180.0F) / 360.0F : 0.5F; }, [=](float v) { if (has) L().yaw = v * 360.0F - 180.0F; },
			[=] { return has ? std::format("{:.0f}", std::remainder(L().yaw, 360.0F)) : std::string("-"); }, has && !following, has ? (std::remainder(L().spawnYaw, 360.0F) + 180.0F) / 360.0F : 0.5F);
		slider("TILT", 1, [=] { return has ? (L().pitch + 90.0F) / 180.0F : 0.5F; }, [=](float v) { if (has) L().pitch = v * 180.0F - 90.0F; },
			[=] { return has ? std::format("{:.0f}", L().pitch) : std::string("-"); }, has && !following, has ? (L().spawnPitch + 90.0F) / 180.0F : 0.5F);
		const bool canRoll = has && (L().fixture == 1 || L().fixture == 3 || L().look.type == sl::Type::Rim);
		slider("ROLL", 1, [=] { return canRoll ? (std::remainder(L().roll, 360.0F) + 180.0F) / 360.0F : 0.5F; },
			[=](float v) { if (canRoll) L().roll = v * 360.0F - 180.0F; },
			[=] { return canRoll ? std::format("{:.0f}", std::remainder(L().roll, 360.0F)) : std::string("-"); },
			canRoll, has && L().fixture == 3 ? 0.75F : 0.5F);
		choice("HIGHLIGHTS", 2, [=] { return has && L().look.spec ? 1.0F : 0.0F; }, [=](float v) { if (has) L().look.spec = v > 0.5F; },
			[=] { return std::string(has && !native ? (L().look.spec ? "On" : "Off") : "-"); }, has && !native);
		button("MOVE TO CAMERA", "Here", [this, has] {
			PmCameraPose cp{};
			if (!has || !GetViewCamera(cp)) return;
			auto& w = _wl[static_cast<std::size_t>(_wlSel)];
			for (int i = 0; i < 3; ++i) w.pos[i] = cp.position[i];
			w.yaw = static_cast<float>(cp.yaw), w.pitch = static_cast<float>(cp.pitch);
		}, has && !following);
		button("AIM AT FOCUS", "Aim", [this, has] {
			PmCameraPose cp{};
			double       s[3], z;
			if (!has || !GetViewCamera(cp) || !WlSubject(cp, s, z)) return;
			auto&        w = _wl[static_cast<std::size_t>(_wlSel)];
			const double dx = s[0] - w.pos[0], dy = s[1] - w.pos[1], dz = s[2] - w.pos[2];
			w.yaw = static_cast<float>(std::atan2(dy, dx) / kRad);
			w.pitch = static_cast<float>(std::atan2(dz, std::hypot(dx, dy)) / kRad);
		}, has && !following);
		slider("SCENE DARKEN", 1, [this] { return (1.0F - _rig.ambient) / 0.95F; }, [this](float v) { _rig.ambient = 1.0F - 0.95F * v; ++_rigVersion; },
			[this] { return std::format("{:.0f}%", (1.0F - _rig.ambient) * 100); }, true, 0.0F);
		// Round 5: how strongly light bounces off what the lights hit (100 % = physical, up to 200 % for a brighter room).
		slider("BOUNCE LIGHT", 1, [this] { return _rig.bounce / 2.0F; }, [this](float v) { _rig.bounce = 2.0F * v; ++_rigVersion; },
			[this] { return std::format("{:.0f}%", _rig.bounce * 100); }, true, 0.5F);
		button("CLEAR ALL LIGHTS", "Clear", [this] { _wl.clear(); _wlSel = -1; _wlDrag = {}; }, !_wl.empty());
		// the user 2026-11-27 ("if we're using the game light only, remove that option"; "BOUNCE LIGHT doesn't do anything"): where the
		// game's own lights work, every light is one, so the engine choice and the controls only the screen lights used go.
		if (supportsNative) {
			static constexpr std::string_view kScreenOnly[]{ "ENGINE", "SHADOW", "SOFTNESS", "HIGHLIGHTS", "BOUNCE LIGHT" };
			std::erase_if(rows, [](const LightRow& r) { return std::find(std::begin(kScreenOnly), std::end(kScreenOnly), r.label) != std::end(kScreenOnly); });
		}
		// ---- REFLECTOR: a reflector makes no light, so the light's own controls go (brightness, colour, range, cone, shadow,
		// highlights, roll) and SURFACE / SIZE / STRENGTH come in after TYPE. Place, aim, distance, Move To Camera and Aim At
		// Focus stay: they work as for any light (the panel faces where it aims).
		if (has && L().fixture == 4) {
			static constexpr std::string_view kLightOnly[]{ "SHADOW", "BRIGHTNESS", "RANGE", "SOFTNESS", "HUE", "SATURATION", "TEMPERATURE",
				"INNER ANGLE", "OUTER ANGLE", "ROLL", "HIGHLIGHTS" };
			std::erase_if(rows, [](const LightRow& r) { return std::find(std::begin(kLightOnly), std::end(kLightOnly), r.label) != std::end(kLightOnly); });
			std::vector<LightRow> extra;
			{
				LightRow r;
				r.label = "SURFACE", r.kind = 0, r.count = kReflectorSurfaceCount, r.wrap = true;
				r.get = [=] { return static_cast<float>(L().reflSurface); };
				r.set = [=](float v) { L().reflSurface = std::clamp(static_cast<int>(v), 0, kReflectorSurfaceCount - 1); };
				r.text = [=] { return std::string(kReflectorSurfaces[std::clamp(L().reflSurface, 0, kReflectorSurfaceCount - 1)].name); };
				r.options = [] {
					std::vector<std::string> opts;
					for (int k = 0; k < kReflectorSurfaceCount; ++k) opts.emplace_back(kReflectorSurfaces[k].name);
					return opts;
				};
				extra.push_back(std::move(r));
			}
			{
				LightRow r;
				r.label = "SIZE", r.kind = 1;
				r.get = [=] { return (L().reflSize - kReflectorMinSize) / (kReflectorMaxSize - kReflectorMinSize); };
				r.set = [=](float v) { L().reflSize = kReflectorMinSize + std::clamp(v, 0.0F, 1.0F) * (kReflectorMaxSize - kReflectorMinSize); };
				r.text = [=] { return std::format("{:.2f} m", L().reflSize); };
				r.reset = [=] { L().reflSize = 1.0F; };
				extra.push_back(std::move(r));
			}
			{
				LightRow r;  // 0..300 %: ESTIMATE of a useful range (100 % = the physical bounce of the panel)
				r.label = "STRENGTH", r.kind = 1;
				r.get = [=] { return std::clamp(L().look.power / 3.0F, 0.0F, 1.0F); };
				r.set = [=](float v) { L().look.power = 3.0F * std::clamp(v, 0.0F, 1.0F); };
				r.text = [=] { return std::format("{:.0f}%", L().look.power * 100); };
				r.reset = [=] { L().look.power = 1.0F; };
				extra.push_back(std::move(r));
			}
			auto at = std::find_if(rows.begin(), rows.end(), [](const LightRow& r) { return r.label == "TYPE"; });
			rows.insert(at == rows.end() ? rows.end() : at + 1, std::make_move_iterator(extra.begin()), std::make_move_iterator(extra.end()));
		}
		// ---- end REFLECTOR ----
		// (2026-11-28: one standard light, see ADD LIGHT: no TYPE row)
		rows.erase(std::remove_if(rows.begin(), rows.end(), [](const LightRow& r) { return r.label == "TYPE"; }), rows.end());
		return rows;
	}

	std::vector<Photomode::LightRow> Photomode::TimeWeatherRows()
	{
		std::vector<LightRow> rows;
		const auto heading = [&](std::string label) {
			LightRow r;
			r.kind = 7;
			r.enabled = false;
			r.label = std::move(label);
			rows.push_back(std::move(r));
		};
		const auto choice = [&](std::string label, int count, std::function<float()> get, std::function<void(float)> set, std::function<std::string()> text, bool en = true) {
			LightRow r;
			r.label = std::move(label), r.kind = 0, r.count = count, r.wrap = true, r.get = std::move(get), r.set = std::move(set), r.text = std::move(text), r.enabled = en;
			rows.push_back(std::move(r));
		};
		const auto slider = [&](std::string label, int kind, std::function<float()> get, std::function<void(float)> set, std::function<std::string()> text, float initial, bool en = true) {
			LightRow r;
			r.label = std::move(label), r.kind = kind, r.get = std::move(get), r.set = std::move(set), r.text = std::move(text), r.enabled = en;
			r.reset = [set = r.set, initial] { set(std::clamp(initial, 0.0F, 1.0F)); };
			rows.push_back(std::move(r));
		};
		const auto button = [&](std::string label, std::string text, std::function<void()> act, bool en = true) {
			LightRow r;
			r.label = std::move(label), r.kind = 5, r.text = [text] { return text; }, r.set = [act](float) { act(); }, r.get = [] { return 0.0F; }, r.enabled = en;
			rows.push_back(std::move(r));
		};

		heading("Time Controls");
		choice("FREEZE TIME", 2, [this] { return TimeFrozen() ? 1.0F : 0.0F; },
			[this](float v) { FreezeTime(v > 0.5F); },
			[this] { return std::string(TimeFrozen() ? "Frozen" : "Running"); },
			_adapter.Has(PM_CAP_FREEZE));
		if (_adapter.Has(PM_CAP_STEP)) {
			button("STEP FRAME", "Step", [this] {
				if (_adapter.IsFrozen() && !_adapter.IsStepping()) _adapter.StepGameTime(static_cast<float>(_cfg.s.stepSeconds));
			}, TimeFrozen());
		}
		if (_adapter.Has(PM_CAP_TIMESCALE)) {
			choice("SLOW MOTION", 2, [this] { return _slowMotion ? 1.0F : 0.0F; },
				[this](float v) { _slowMotion = v > 0.5F; ApplyTimeScale(false); },
				[this] { return std::string(_slowMotion ? "On" : "Off"); });
		}
		if (hookshot::CanSetDayHour()) {
			LightRow day;
			day.label = "DAY TIME";
			day.kind = 1;
			day.step = 1.0F / 23.0F;
			day.commitOnRelease = true;
			day.get = [this] {
				double seconds = 0;
				const int hour = _dayHour >= 0 ? _dayHour : hookshot::ClockSeconds(seconds) ? static_cast<int>(seconds / 3600.0) : 0;
				return static_cast<float>(hour) / 23.0F;
			};
			day.set = [this](float v) { _dayHour = static_cast<int>(std::lround(v * 23.0F)); };
			day.text = [this] {
				if (_timeTyping.load(std::memory_order_relaxed)) {
					std::scoped_lock l(_timeTypeLock);
					return _timeTypeStr.empty() ? std::string("__:00") : _timeTypeStr + "_";
				}
				if (_dayHour >= 0) return std::format("{:02}:00", _dayHour);
				double seconds = 0;
				if (!hookshot::ClockSeconds(seconds)) return std::string("-");
				const int minutes = static_cast<int>(seconds / 60.0);
				return std::format("{:02}:{:02}", minutes / 60, minutes % 60);
			};
			day.reset = [this] {
				if (_openDayTimeValid && hookshot::CanSetDayHour()) {
					const int totalMin = std::clamp(static_cast<int>(std::floor(_openDayTimeSec / 60.0)), 0, 23 * 60 + 59);
					if (hookshot::RequestDayTime(totalMin / 60, totalMin % 60)) {
						_dayHour = -1;
						_dayMinute = -1;
						_dayTimeChanged = false;
					}
				}
			};
			rows.push_back(std::move(day));
			choice("HOLD DAYTIME", 2, [] { return hookshot::DaytimeHeld() ? 1.0F : 0.0F; },
				[this](float v) {
					if (!hookshot::SetDaytimeHeld(v > 0.5F)) Notify("Could not change Hold Daytime", true);
				},
				[] { return std::string(hookshot::DaytimeHeld() ? "On" : "Off"); },
				hookshot::CanHoldDaytime() || hookshot::DaytimeHeld());
		}

		heading("Weather Effects");
		if (hookshot::WeatherAvailable()) {
			// The game's own weather (sky, clouds, rain, snow, light): VERIFIED in the lab 2026-11-27 in Hyrule Field.
			choice("GAME WEATHER", static_cast<int>(kGameWeathers.size()), [this] { return static_cast<float>(_gameWeather); },
				[this](float v) {
					_gameWeather = std::clamp(static_cast<int>(v), 0, static_cast<int>(kGameWeathers.size()) - 1);
					hookshot::SetGameWeather(kGameWeathers[_gameWeather].name);
				},
				[this] { return std::string(kGameWeathers[std::clamp(_gameWeather, 0, static_cast<int>(kGameWeathers.size()) - 1)].label); });
			// double-click / middle-click: the game's own weather again (the user 2026-11-28: it didn't reset)
			rows.back().reset = [this] {
				_gameWeather = 0;
				hookshot::SetGameWeather({});
			};
			rows.back().options = [] {
				std::vector<std::string> opts;
				opts.reserve(kGameWeathers.size());
				for (const auto& w : kGameWeathers) opts.emplace_back(w.label);
				return opts;
			};
		}
		slider("ATMOS FOG", 1, [this] { return _fxFog; }, [this](float v) { _fxFog = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", _fxFog * 100.0F); }, 0.0F);
		// (0 .. 100 %: the slider went to 120 %, the user: "fog brightness goes to 120% for some reason")
		slider("FOG BRIGHTNESS", 1, [this] { return std::clamp(_fxFogBright, 0.0F, 1.0F); }, [this](float v) { _fxFogBright = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", std::clamp(_fxFogBright, 0.0F, 1.0F) * 100.0F); }, 0.75F, _fxFog > 0.001F);
		slider("FOG SATURATION", 1, [this] { return _fxFogSat; }, [this](float v) { _fxFogSat = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", _fxFogSat * 100.0F); }, 0.0F, _fxFog > 0.001F);
		slider("RAIN", 1, [this] { return _fxRain; }, [this](float v) { _fxRain = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", _fxRain * 100.0F); }, 0.0F);
		slider("SNOW", 1, [this] { return _fxSnow; }, [this](float v) { _fxSnow = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", _fxSnow * 100.0F); }, 0.0F);
		slider("WIND", 1, [this] { return _fxWind * 0.5F + 0.5F; }, [this](float v) { _fxWind = std::clamp(v * 2.0F - 1.0F, -1.0F, 1.0F); },
			[this] { return std::format("{:+.0f}%", _fxWind * 100.0F); }, 0.5F, _fxRain > 0.001F || _fxSnow > 0.001F);
		slider("LIGHTNING", 1, [this] { return _fxLightning; }, [this](float v) { _fxLightning = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", _fxLightning * 100.0F); }, 0.0F);
		slider("STORM CLOUDS", 1, [this] { return _fxClouds; }, [this](float v) { _fxClouds = std::clamp(v, 0.0F, 1.0F); },
			[this] { return std::format("{:.0f}%", _fxClouds * 100.0F); }, 0.0F);
		const bool weatherOn = _fxFog > 0.001F || _fxRain > 0.001F || _fxSnow > 0.001F || _fxLightning > 0.001F || _fxClouds > 0.001F;
		slider("FOG DISTANCE", 1, [this] { return std::clamp((_fxDepth - 0.5F) / 14.5F, 0.0F, 1.0F); },
			[this](float v) { _fxDepth = 0.5F + v * 14.5F; },
			[this] { return std::format("{:.1f} m", _fxDepth); }, (3.5F - 0.5F) / 14.5F, weatherOn);
		slider("WEATHER SEED", 1, [this] { return std::clamp(_fxSeed / 20.0F, 0.0F, 1.0F); },
			[this](float v) { _fxSeed = v * 20.0F; },
			[this] { return std::format("{:.1f}", _fxSeed); }, 1.0F / 20.0F, weatherOn);
		slider("WEATHER TINT", 2, [this] { return std::clamp(_fxHue / 360.0F, 0.0F, 1.0F); },
			[this](float v) { _fxHue = v * 360.0F; },
			[this] { return std::format("{:.0f}\xC2\xB0", _fxHue); }, 32.0F / 360.0F, weatherOn);
		button("CLEAR WEATHER", "Clear", [this] { _fxFog = _fxRain = _fxSnow = _fxWind = _fxLightning = _fxClouds = 0.0F; }, weatherOn);
		return rows;
	}

	void Photomode::UpdateDayHour()
	{
		if (hookshot::DaytimeHeld() && (!_cameraOn || !hookshot::CanHoldDaytime())) hookshot::SetDaytimeHeld(false);
		if (_draggingDayHour && _lwDrag < 0) {
			_draggingDayHour = false;
			_dayHour = -1;
			_dayMinute = -1;
		}
		if (_dayHour < 0 || _draggingDayHour) return;
		if (!_cameraOn || !hookshot::CanSetDayHour()) {
			_dayHour = -1;
			_dayMinute = -1;
		} else {
			if (!_openDayTimeValid) _openDayTimeValid = hookshot::ClockSeconds(_openDayTimeSec);
			if (_dayMinute >= 0 && hookshot::RequestDayTime(_dayHour, _dayMinute)) {
				_dayTimeChanged = true;
				_dayHour = -1;
				_dayMinute = -1;
			} else if (_dayMinute < 0 && hookshot::RequestDayHour(_dayHour)) {
				_dayTimeChanged = true;
				_dayHour = -1;
			}
		}
	}

	void Photomode::ResetTimeAndWeather()
	{
		// Time controls
		if (_adapter.Has(PM_CAP_FREEZE) && TimeFrozen()) FreezeTime(false);
		if (_adapter.Has(PM_CAP_TIMESCALE)) {
			_slowMotion = false;
			_baseTimeScale = 1.0;
			ApplyTimeScale(false);
		}
		if (hookshot::DaytimeHeld()) hookshot::SetDaytimeHeld(false);
		_timeTyping.store(false, std::memory_order_relaxed);
		{
			std::scoped_lock l(_timeTypeLock);
			_timeTypeStr.clear();
		}
		_draggingDayHour = false;
		_dayHour = -1;
		_dayMinute = -1;
		if (_dayTimeChanged && _openDayTimeValid && hookshot::CanSetDayHour()) {
			const int totalMin = std::clamp(static_cast<int>(std::floor(_openDayTimeSec / 60.0)), 0, 23 * 60 + 59);
			if (hookshot::RequestDayTime(totalMin / 60, totalMin % 60)) _dayTimeChanged = false;
		}

		// Game weather & overlay weather effects
		if (_gameWeather != 0) {
			_gameWeather = 0;
			hookshot::SetGameWeather({});
		}
		_fxFog = 0.0F;
		_fxFogBright = 0.75F;
		_fxFogSat = 0.0F;
		_fxRain = 0.0F;
		_fxSnow = 0.0F;
		_fxWind = 0.0F;
		_fxLightning = 0.0F;
		_fxLightningPlaced = false;
		_fxClouds = 0.0F;
		_fxDepth = 3.5F;
		_fxSeed = 1.0F;
		_fxHue = 32.0F;
		MarkDirty();
	}

	void Photomode::LightRowStep(LightRow& r, int dir)
	{
		if (!r.enabled) return;
		if (r.kind == 10) r.set(r.get() > 0.5F ? 0.0F : 1.0F);  // a checkbox: either arrow ticks / unticks it
		else if (r.kind == 0 || r.kind == 6 || r.kind == 9) {
			const auto opts = r.options ? r.options() : std::vector<std::string>{};
			int v = static_cast<int>(r.get() + 0.5F);
			const int stepDir = dir >= 0 ? 1 : -1;
			for (int tries = 0; tries < std::max(1, r.count); ++tries) {
				v += stepDir;
				v = r.wrap ? (v % r.count + r.count) % r.count : std::clamp(v, 0, r.count - 1);
				if (v < static_cast<int>(opts.size()) && opts[static_cast<std::size_t>(v)].starts_with("--- ")) {
					if (!r.wrap && (v == 0 || v == r.count - 1)) break;
					continue;
				}
				break;
			}
			r.set(static_cast<float>(v));
		} else if (r.kind >= 1 && r.kind <= 4) {
			const float k = r.step > 0 ? r.step : (GetAsyncKeyState(VK_SHIFT) & 0x8000) ? 0.002F : 0.01F;
			r.set(std::clamp(r.get() + k * static_cast<float>(dir), 0.0F, 1.0F));
		}
	}

	std::vector<Photomode::LightRow> Photomode::SidePanelRows()
	{
		// Browser-style tabs (the user 2026-11-27: "instead of scrolling down a huge list with different sections ... tabs").
		// Each heading's section becomes a tab; rows above the first heading stay above the tabs. The Editor keeps its
		// foldable sections (the user: "keep our editor the same ... since that's more like LR").
		_backdropTabOpen = false;
		auto all = SidePanelSections();
		const std::string page = ActiveTabName();
		if (page == "Editor") return all;
		// (blur while editing is the B key only: the user 2026-11-27 "remove the option, just keep it as a hotkey")
		if (page == "Studio" && _sceneEditing) {
			// a character opens on Move and Rotate (the user 2026-11-27: "MOVE AND ROTATE should be the first tab")
			auto isHead = [](const LightRow& r) { return r.kind == 7; };
			const auto first = std::ranges::find_if(all, isHead);
			const auto move = std::ranges::find_if(all, [](const LightRow& r) { return r.kind == 7 && r.label == "Move and Rotate"; });
			if (first != all.end() && move != all.end() && move != first) {
				const auto end = std::find_if(move + 1, all.end(), isHead);
				std::rotate(first, move, end);
			}
		}
		// a character (or Motion page) is ONE page, its headings dividing collapsible sections (same arrow toggle as Editor)
		if ((page == "Studio" && _sceneEditing) || page == "Motion") {
			std::vector<LightRow> folded;
			folded.reserve(all.size());
			bool secOpen = true;
			auto isStatusBanner = [](const std::string& s) {
				return s == "Spawning..." || s == "Could not spawn in this location" ||
					s == "Link loads when time is running" || s == "Add a character first";
			};
			for (auto& r : all) {
				if (r.kind == 7) {
					if (isStatusBanner(r.label)) {
						folded.push_back(std::move(r));
						continue;
					}
					const std::string secKey = page + "/" + r.label;
					const bool closed = _sideSecClosed[secKey];
					secOpen = !closed;
					r.count = 1;
					r.enabled = true;
					r.get = [this, secKey] { return _sideSecClosed[secKey] ? 0.0F : 1.0F; };
					r.set = [this, secKey](float) {
						_sideSecClosed[secKey] = !_sideSecClosed[secKey];
						_lwList = -1;
					};
					folded.push_back(std::move(r));
					continue;
				}
				if (secOpen) folded.push_back(std::move(r));
			}
			return folded;
		}
		std::vector<std::size_t> heads;
		for (std::size_t i = 0; i < all.size(); ++i)
			if (all[i].kind == 7) heads.push_back(i);
		if (heads.size() < 2) return all;
		const std::string key = page == "Studio" ? (_sceneEditing ? "Studio/character" : "Studio/list") : page;
		int& sel = _sideTabSel[key];
		sel = std::clamp(sel, 0, static_cast<int>(heads.size()) - 1);
		_backdropTabOpen = key == "Studio/list" && all[heads[static_cast<std::size_t>(sel)]].label == "Backdrop";
		std::vector<LightRow> rows(std::make_move_iterator(all.begin()), std::make_move_iterator(all.begin() + static_cast<std::ptrdiff_t>(heads[0])));
		LightRow strip;
		strip.kind = 9;
		strip.label = "Sections";
		strip.count = static_cast<int>(heads.size());
		for (const auto h : heads) strip.tabs.push_back(all[h].label);
		strip.get = [&sel] { return static_cast<float>(sel); };
		strip.set = [this, &sel](float v) {
			const int pick = std::max(0, static_cast<int>(v + 0.5F));
			if (pick == sel) return;
			sel = pick;  // (clamped to the tab count on the next build)
			_sideScroll = 0;
			_lwSel = -1;
			_lwList = -1;
			_lwDrag = -1;
		};
		strip.wrap = true;
		rows.push_back(std::move(strip));
		const std::size_t from = heads[static_cast<std::size_t>(sel)] + 1;
		const std::size_t to = static_cast<std::size_t>(sel) + 1 < heads.size() ? heads[static_cast<std::size_t>(sel) + 1] : all.size();
		for (std::size_t i = from; i < to; ++i) rows.push_back(std::move(all[i]));
		return rows;
	}

	std::vector<Photomode::LightRow> Photomode::MotionRows()
	{
		if (_camPath.size() < 2) _camPath.resize(2);
		if (_zoomPath.size() < 2) _zoomPath.resize(2);
		if (_focusPath.size() < 2) _focusPath.resize(2);
		std::vector<LightRow> rows;
		const auto heading = [&](std::string label) {
			LightRow row;
			row.kind = 7;
			row.enabled = false;
			row.label = std::move(label);
			rows.push_back(std::move(row));
		};
		const bool camReady = WorldLightsOn();
		int camValid = 0, zoomValid = 0, focusValid = 0;
		for (const auto& pt : _camPath) if (pt.valid) ++camValid;
		for (const auto& pt : _zoomPath) if (pt.valid) ++zoomValid;
		for (const auto& pt : _focusPath) if (pt.valid) ++focusValid;
		const bool canPlay = (_camPathUseCam && camValid >= 2) || (_camPathUseZoom && zoomValid >= 2) || (_camPathUseFocus && focusValid >= 2);

		const bool perSeg = _camPathTiming == 1;
		constexpr float kMinSec = 0.5F, kMaxSec = 60.0F;
		const auto addSegRow = [&](std::string label, int targetId, float* secPtr) {
			LightRow r;
			r.kind = 1;
			r.label = std::move(label);
			r.enabled = !_camPathPlaying;
			r.step = 0.5F / (kMaxSec - kMinSec);
			r.get = [secPtr] { return std::clamp((*secPtr - kMinSec) / (kMaxSec - kMinSec), 0.0F, 1.0F); };
			r.set = [secPtr](float v) {
				const float sec = kMinSec + std::clamp(v, 0.0F, 1.0F) * (kMaxSec - kMinSec);
				*secPtr = std::round(sec * 10.0F) * 0.1F;
			};
			r.reset = [secPtr] { *secPtr = 5.0F; };
			r.text = [this, targetId, secPtr] {
				if (_durTyping.load(std::memory_order_relaxed) && _durTypeTarget == targetId) {
					std::scoped_lock l(_durTypeLock);
					return _durTypeStr.empty() ? std::string("__ s") : _durTypeStr + "_";
				}
				return std::format("{:.1f} s", *secPtr);
			};
			rows.push_back(std::move(r));
		};

		// ---- 1. Camera Points ----
		heading("Camera Points");
		{
			LightRow r;
			r.kind = 10;
			r.label = "USE CAMERA";
			r.enabled = !_camPathPlaying;
			r.get = [this] { return _camPathUseCam ? 1.0F : 0.0F; };
			r.set = [this](float v) { _camPathUseCam = v > 0.5F; };
			r.reset = [this] { _camPathUseCam = true; };
			r.text = [] { return std::string(); };
			rows.push_back(std::move(r));
		}
		for (int i = 0; i < static_cast<int>(_camPath.size()); ++i) {
			const char letter = static_cast<char>('A' + i);
			const bool isSet = _camPath[static_cast<std::size_t>(i)].valid;
			LightRow row;
			row.kind = 5;
			row.label = isSet ? std::format("POINT {} (SET)", letter) : std::format("POINT {}", letter);
			row.enabled = camReady && !_camPathPlaying;
			row.get = [] { return 0.0F; };
			row.set = [this, i](float) { SetCamPathPoint(i); };
			row.text = [letter] { return std::format("Set {}", letter); };
			row.text2 = isSet ? std::format("Go {}", letter) : std::string("-");
			row.click2 = [this, i] {
				if (i >= 0 && i < static_cast<int>(_camPath.size()) && _camPath[static_cast<std::size_t>(i)].valid && !_camPathPlaying)
					JumpCamPathPoint(i);
			};
			rows.push_back(std::move(row));
			if (perSeg && i + 1 < static_cast<int>(_camPath.size()))
				addSegRow(std::format("{} -> {}", letter, static_cast<char>(letter + 1)), i, &_camPathSegSec[static_cast<std::size_t>(i)]);
		}
		if (_camPath.size() == 2 && _camPath[0].valid && _camPath[1].valid) {
			LightRow sw;
			sw.kind = 5;
			sw.label = "DIRECTION";
			sw.enabled = !_camPathPlaying;
			sw.get = [] { return 0.0F; };
			sw.set = [this](float) {
				std::swap(_camPath[0], _camPath[1]);
				Notify("Swapped Camera A and B");
			};
			sw.text = [] { return std::string("Swap A / B"); };
			rows.push_back(std::move(sw));
		}
		{
			LightRow wp;
			wp.kind = 5;
			wp.label = "WAYPOINTS";
			wp.enabled = camReady && !_camPathPlaying;
			wp.get = [] { return 0.0F; };
			wp.set = [this](float) {
				if (static_cast<int>(_camPath.size()) < kMaxCamPathPoints) {
					const int idx = static_cast<int>(_camPath.size());
					_camPath.push_back({});
					SetCamPathPoint(idx);
				} else {
					Notify("Maximum 8 camera points reached");
				}
			};
			wp.text = [this] { return static_cast<int>(_camPath.size()) < kMaxCamPathPoints ? std::string("+ Point") : std::string("Max 8"); };
			wp.text2 = "Clear";
			wp.click2 = [this] {
				StopCameraPath(false);
				_camPath.assign(2, {});
				Notify("Camera points cleared");
			};
			rows.push_back(std::move(wp));
		}

		// ---- 2. Zoom Points (FOV / Focal Length — great for dolly zooms!) ----
		heading("Zoom Points");
		{
			LightRow r;
			r.kind = 10;
			r.label = "USE ZOOM";
			r.enabled = !_camPathPlaying;
			r.get = [this] { return _camPathUseZoom ? 1.0F : 0.0F; };
			r.set = [this](float v) { _camPathUseZoom = v > 0.5F; };
			r.reset = [this] { _camPathUseZoom = false; };
			r.text = [] { return std::string(); };
			rows.push_back(std::move(r));
		}
		for (int i = 0; i < static_cast<int>(_zoomPath.size()); ++i) {
			const char letter = static_cast<char>('A' + i);
			const auto& pt = _zoomPath[static_cast<std::size_t>(i)];
			LightRow row;
			row.kind = 5;
			row.label = pt.valid ? std::format("ZOOM {} ({:.0f}mm)", letter, pt.value) : std::format("ZOOM {}", letter);
			row.enabled = camReady && !_camPathPlaying;
			row.get = [] { return 0.0F; };
			row.set = [this, i](float) { SetZoomPathPoint(i); };
			row.text = [letter] { return std::format("Set {}", letter); };
			row.text2 = pt.valid ? std::format("Go {}", letter) : std::string("-");
			row.click2 = [this, i] {
				if (i >= 0 && i < static_cast<int>(_zoomPath.size()) && _zoomPath[static_cast<std::size_t>(i)].valid && !_camPathPlaying)
					JumpZoomPathPoint(i);
			};
			rows.push_back(std::move(row));
			if (perSeg && i + 1 < static_cast<int>(_zoomPath.size()))
				addSegRow(std::format("Z: {} -> {}", letter, static_cast<char>(letter + 1)), 10 + i, &_zoomPathSegSec[static_cast<std::size_t>(i)]);
		}
		if (_zoomPath.size() == 2 && _zoomPath[0].valid && _zoomPath[1].valid) {
			LightRow sw;
			sw.kind = 5;
			sw.label = "ZOOM ORDER";
			sw.enabled = !_camPathPlaying;
			sw.get = [] { return 0.0F; };
			sw.set = [this](float) {
				std::swap(_zoomPath[0], _zoomPath[1]);
				Notify("Swapped Zoom A and B");
			};
			sw.text = [] { return std::string("Swap A / B"); };
			rows.push_back(std::move(sw));
		}
		{
			LightRow zp;
			zp.kind = 5;
			zp.label = "ZOOM STOPS";
			zp.enabled = camReady && !_camPathPlaying;
			zp.get = [] { return 0.0F; };
			zp.set = [this](float) {
				if (static_cast<int>(_zoomPath.size()) < kMaxCamPathPoints) {
					const int idx = static_cast<int>(_zoomPath.size());
					_zoomPath.push_back({});
					SetZoomPathPoint(idx);
				} else {
					Notify("Maximum 8 zoom points reached");
				}
			};
			zp.text = [this] { return static_cast<int>(_zoomPath.size()) < kMaxCamPathPoints ? std::string("+ Point") : std::string("Max 8"); };
			zp.text2 = "Clear";
			zp.click2 = [this] {
				StopCameraPath(false);
				_zoomPath.assign(2, {});
				_camPathUseZoom = false;
				Notify("Zoom points cleared");
			};
			rows.push_back(std::move(zp));
		}

		// ---- 3. Focus Points (Rack Focus + 3D Focus Tracking) ----
		heading("Focus Points");
		{
			const auto ftOpts = FocusTrackOptions();
			LightRow r;
			r.kind = 0;
			r.label = "FOCUS TRACK";
			r.count = static_cast<int>(ftOpts.size());
			r.wrap = true;
			r.enabled = camReady && !_camPathPlaying;
			r.options = [this] { return FocusTrackOptions(); };
			r.get = [this] { return static_cast<float>(FocusTrackIndex()); };
			r.set = [this](float v) { SelectFocusTrack(static_cast<int>(std::lround(v))); };
			r.reset = [this] { SelectFocusTrack(0); };
			r.text = [this] {
				const auto opts = FocusTrackOptions();
				const int idx = std::clamp(FocusTrackIndex(), 0, std::max(0, static_cast<int>(opts.size()) - 1));
				return opts.empty() ? std::string("Off") : opts[static_cast<std::size_t>(idx)];
			};
			rows.push_back(std::move(r));
		}
		{
			LightRow lk;
			lk.kind = 5;
			lk.label = (_focusTrackMode > 0 && _focusTrackDistM > 0.0F)
				? std::format("TRACKED ({:.1f}m)", _focusTrackDistM)
				: std::string("LOCK TO SPOT");
			lk.enabled = camReady && !_camPathPlaying;
			lk.get = [] { return 0.0F; };
			lk.set = [this](float) { LockFocusToCurrentSpot(true); };
			lk.text = [] { return std::string("Lock Spot"); };
			lk.text2 = _focusTrackMode > 0 ? std::string("Unlock") : std::string("-");
			lk.click2 = [this] { if (_focusTrackMode > 0) SelectFocusTrack(0); };
			rows.push_back(std::move(lk));
		}
		{
			LightRow r;
			r.kind = 10;
			r.label = "USE RACK FOCUS";
			r.enabled = !_camPathPlaying;
			r.get = [this] { return _camPathUseFocus ? 1.0F : 0.0F; };
			r.set = [this](float v) { _camPathUseFocus = v > 0.5F; };
			r.reset = [this] { _camPathUseFocus = false; };
			r.text = [] { return std::string(); };
			rows.push_back(std::move(r));
		}
		for (int i = 0; i < static_cast<int>(_focusPath.size()); ++i) {
			const char letter = static_cast<char>('A' + i);
			const auto& pt = _focusPath[static_cast<std::size_t>(i)];
			LightRow row;
			row.kind = 5;
			row.label = pt.valid
				? (pt.value >= 100.0 ? std::format("FOCUS {} (inf)", letter) : std::format("FOCUS {} ({:.1f}m)", letter, pt.value))
				: std::format("FOCUS {}", letter);
			row.enabled = camReady && !_camPathPlaying;
			row.get = [] { return 0.0F; };
			row.set = [this, i](float) { SetFocusPathPoint(i); };
			row.text = [letter] { return std::format("Set {}", letter); };
			row.text2 = pt.valid ? std::format("Go {}", letter) : std::string("-");
			row.click2 = [this, i] {
				if (i >= 0 && i < static_cast<int>(_focusPath.size()) && _focusPath[static_cast<std::size_t>(i)].valid && !_camPathPlaying)
					JumpFocusPathPoint(i);
			};
			rows.push_back(std::move(row));
			if (perSeg && i + 1 < static_cast<int>(_focusPath.size()))
				addSegRow(std::format("F: {} -> {}", letter, static_cast<char>(letter + 1)), 20 + i, &_focusPathSegSec[static_cast<std::size_t>(i)]);
		}
		if (_focusPath.size() == 2 && _focusPath[0].valid && _focusPath[1].valid) {
			LightRow sw;
			sw.kind = 5;
			sw.label = "FOCUS ORDER";
			sw.enabled = !_camPathPlaying;
			sw.get = [] { return 0.0F; };
			sw.set = [this](float) {
				std::swap(_focusPath[0], _focusPath[1]);
				Notify("Swapped Focus A and B");
			};
			sw.text = [] { return std::string("Swap A / B"); };
			rows.push_back(std::move(sw));
		}
		{
			LightRow fp;
			fp.kind = 5;
			fp.label = "FOCUS STOPS";
			fp.enabled = camReady && !_camPathPlaying;
			fp.get = [] { return 0.0F; };
			fp.set = [this](float) {
				if (static_cast<int>(_focusPath.size()) < kMaxCamPathPoints) {
					const int idx = static_cast<int>(_focusPath.size());
					_focusPath.push_back({});
					SetFocusPathPoint(idx);
				} else {
					Notify("Maximum 8 focus points reached");
				}
			};
			fp.text = [this] { return static_cast<int>(_focusPath.size()) < kMaxCamPathPoints ? std::string("+ Point") : std::string("Max 8"); };
			fp.text2 = "Clear";
			fp.click2 = [this] {
				StopCameraPath(false);
				_focusPath.assign(2, {});
				_camPathUseFocus = false;
				Notify("Focus points cleared");
			};
			rows.push_back(std::move(fp));
		}

		// ---- 4. Movement (shared timing, easing, playback & Hide UI) ----
		heading("Movement");
		{
			static const std::vector<std::string> kTimings{ "Total Time", "Per Segment" };
			LightRow r;
			r.kind = 0;
			r.label = "TIMING";
			r.count = static_cast<int>(kTimings.size());
			r.wrap = true;
			r.enabled = !_camPathPlaying;
			r.options = [] { return kTimings; };
			r.get = [this] { return static_cast<float>(std::clamp(_camPathTiming, 0, 1)); };
			r.set = [this](float v) { _camPathTiming = std::clamp(static_cast<int>(std::lround(v)), 0, 1); };
			r.reset = [this] { _camPathTiming = 0; };
			r.text = [this] { return kTimings[static_cast<std::size_t>(std::clamp(_camPathTiming, 0, 1))]; };
			rows.push_back(std::move(r));
		}
		if (!perSeg) {
			addSegRow("DURATION", -1, &_camPathSec);
		}
		{
			static const std::vector<std::string> kEases{ "Smooth", "Linear", "Ease In", "Ease Out", "Slow Smooth" };
			LightRow r;
			r.kind = 0;
			r.label = "EASING";
			r.count = static_cast<int>(kEases.size());
			r.wrap = true;
			r.enabled = !_camPathPlaying;
			r.options = [] { return kEases; };
			r.get = [this] { return static_cast<float>(std::clamp(_camPathEase, 0, static_cast<int>(kEases.size()) - 1)); };
			r.set = [this](float v) { _camPathEase = std::clamp(static_cast<int>(std::lround(v)), 0, static_cast<int>(kEases.size()) - 1); };
			r.reset = [this] { _camPathEase = 0; };
			r.text = [this] { return kEases[static_cast<std::size_t>(std::clamp(_camPathEase, 0, static_cast<int>(kEases.size()) - 1))]; };
			rows.push_back(std::move(r));
		}
		{
			static const std::vector<std::string> kModes{ "Once", "Ping-Pong", "Loop" };
			LightRow r;
			r.kind = 0;
			r.label = "PLAYBACK";
			r.count = static_cast<int>(kModes.size());
			r.wrap = true;
			r.enabled = !_camPathPlaying;
			r.options = [] { return kModes; };
			r.get = [this] { return static_cast<float>(std::clamp(_camPathMode, 0, static_cast<int>(kModes.size()) - 1)); };
			r.set = [this](float v) { _camPathMode = std::clamp(static_cast<int>(std::lround(v)), 0, static_cast<int>(kModes.size()) - 1); };
			r.reset = [this] { _camPathMode = 0; };
			r.text = [this] { return kModes[static_cast<std::size_t>(std::clamp(_camPathMode, 0, static_cast<int>(kModes.size()) - 1))]; };
			rows.push_back(std::move(r));
		}
		{
			constexpr float kMaxDelay = 5.0F;
			LightRow r;
			r.kind = 1;
			r.label = "START DELAY";
			r.enabled = !_camPathPlaying;
			r.step = 0.5F / kMaxDelay;
			r.get = [this] { return std::clamp(_camPathDelay / kMaxDelay, 0.0F, 1.0F); };
			r.set = [this](float v) { _camPathDelay = std::round(std::clamp(v, 0.0F, 1.0F) * kMaxDelay * 10.0F) * 0.1F; };
			r.reset = [this] { _camPathDelay = 0.0F; };
			r.text = [this] {
				if (_durTyping.load(std::memory_order_relaxed) && _durTypeTarget == -2) {
					std::scoped_lock l(_durTypeLock);
					return _durTypeStr.empty() ? std::string("__ s") : _durTypeStr + "_";
				}
				return _camPathDelay <= 0.05F ? std::string("None") : std::format("{:.1f} s", _camPathDelay);
			};
			rows.push_back(std::move(r));
		}
		{
			LightRow r;
			r.kind = 10;
			r.label = "HIDE UI ON PLAY";
			r.enabled = !_camPathPlaying;
			r.get = [this] { return _camPathHideUi ? 1.0F : 0.0F; };
			r.set = [this](float v) { _camPathHideUi = v > 0.5F; };
			r.reset = [this] { _camPathHideUi = true; };
			r.text = [] { return std::string(); };
			rows.push_back(std::move(r));
		}

		// ---- 5. Run ----
		heading("Run");
		{
			const double totalSec = CamPathTotalSeconds();
			LightRow r;
			r.kind = 5;
			r.label = _camPathPlaying ? "PLAYING" : "CAMERA MOVE";
			r.enabled = _camPathPlaying || (camReady && canPlay);
			r.get = [] { return 0.0F; };
			r.set = [this](float) {
				if (_camPathPlaying) StopCameraPath(true);
				else StartCameraPath();
			};
			r.text = [this, canPlay, totalSec] {
				if (_camPathPlaying) return std::format("Stop ({:.1f}s)", _camPathElapsed);
				if (!canPlay) return std::string("Set 2+ points");
				return std::format("Play ({:.1f}s)", totalSec);
			};
			rows.push_back(std::move(r));
		}
		return rows;
	}

	std::vector<Photomode::LightRow> Photomode::SidePanelSections()
	{
		if (ActiveTabName() == "Editor") return EditorRows();
		if (ActiveTabName() == "Time / Weather") return TimeWeatherRows();
		if (ActiveTabName() == "Motion") return MotionRows();
		if (ActiveTabName() != "Studio") return LightRows();
		auto* actor = _sceneActorSel >= 0 && static_cast<std::size_t>(_sceneActorSel) < _sceneActors.size()
			? &_sceneActors[_sceneActorSel] : nullptr;
		constexpr std::array travel{ 10.0F, 10.0F, 12.0F };
		if (actor && (!_sceneSliderOrigin || _sceneSliderOrigin->id != actor->id)) _sceneSliderOrigin = *actor;
		if (actor && !_sceneSliderPreview) {
			for (std::size_t i = 0; i < travel.size(); ++i)
				if (std::abs(actor->position[i] - _sceneSliderOrigin->position[i]) > travel[i] + 0.001F)
					_sceneSliderOrigin->position[i] = actor->position[i];
		}
		std::vector<LightRow> rows;
		const auto heading = [&](std::string label) {
			LightRow row;
			row.kind = 7;
			row.enabled = false;
			row.label = std::move(label);
			rows.push_back(std::move(row));
		};
		const auto button = [&](std::string label, std::string value, std::function<void()> click, bool enabled = true) {
			LightRow row;
			row.kind = 5;
			row.label = std::move(label);
			row.enabled = enabled;
			row.set = [click = std::move(click)](float) { click(); };
			row.text = [value = std::move(value)] { return value; };
			rows.push_back(std::move(row));
		};
		const auto& cells = _tabs[_activeTab].cells;
		if (!_sceneEditing || !actor) {
			heading(std::format("Scene ({}/{})", _sceneActors.size(), hookshot::kMaxSceneActors));  // (was "In Scene": the user 2026-11-29)
			for (std::size_t i = 0; i < _sceneActors.size(); ++i) {
				const auto& item = _sceneActors[i];
				LightRow row;
				row.kind = 5;
				row.label = hookshot::SceneActorLabel(item);
				row.text = [] { return std::string("Edit"); };
				row.set = [this, i](float) {
					_sceneActorSel = static_cast<int>(i);
					_sceneEditing = true;
					_sceneJointEditing = false;
					_sceneJointSel = -1;
					_sideScroll = 0;
				};
				row.text2 = "Remove";
				row.click2 = [this, i] {
					if (i < _sceneActors.size()) {
						_sceneActorSel = static_cast<int>(i);
						DeleteSceneActor();
					}
				};
				rows.push_back(std::move(row));
			}
			{
				LightRow scRow;
				scRow.kind = 5;
				scRow.label = "Scene Backup";
				scRow.text = [] { return std::string("Save"); };
				scRow.set = [this](float) { SaveStateNow(); };
				scRow.text2 = "Load Last";
				scRow.click2 = [this] {
					if (!_statesLoaded) LoadStates();
					if (!_states.empty()) ApplyState(static_cast<int>(_states.size()) - 1);
					else Notify("No saved scene yet — click Save first", true);
				};
				rows.push_back(std::move(scRow));
			}
			if (!_sceneActors.empty() || _backdrop > 0 || _hidePlayer || _hideMonsters || _hideNpcs || _hideAnimals) {
				const bool armed = _now < _clearSceneConfirmUntil;
				button("Clear Scene", armed ? "Confirm Clear?" : "Clear", [this] {
					if (_now < _clearSceneConfirmUntil) {
						_clearSceneConfirmUntil = 0.0;
						_sceneActors.clear();
						_sceneActorSel = -1;
						_sceneEditing = false;
						_sceneJointEditing = false;
						_sceneJointSel = -1;
						_sceneJointDrag.reset();
						// the same as the menu's Clear Scene: the backdrop and Hide Link belong to the scene too
						_backdrop = 0;
						_backdropWallInit = false;
						_hideMonsters = _hideNpcs = _hideAnimals = false;
						SendHideWorld();
						_hidePlayer = false;
						hookshot::SetHidePlayer(false);
						Notify("Scene cleared");
					} else {
						_clearSceneConfirmUntil = _now + 3.5;
						Notify("Click Clear Scene again within 3s to confirm");
					}
				});
			}
			// the Hide switches belong to the whole scene: at the bottom of the Scene tab, under Clear Scene (the user 2026-11-29; they
			// were on the Backdrop tab)
			for (const char* hideLabel : { "Hide Link", "Hide Monsters", "Hide NPCs", "Hide Animals" })
			if (const auto hideLink = std::ranges::find(cells, hideLabel, &Cell::label); hideLink != cells.end()) {
				LightRow row;
				row.label = hideLink->label;
				row.count = static_cast<int>(hideLink->options().size());
				row.get = [hideLink] { return static_cast<float>(hideLink->index()); };
				row.set = [hideLink](float value) { hideLink->select(static_cast<int>(value)); };
				row.reset = hideLink->reset;
				row.text = [hideLink] { return hideLink->Value(); };
				rows.push_back(std::move(row));
			}
			// (tab order, the user 2026-11-27: SCENE | ADD CHARACTER | ADD ITEMS | EFFECTS | BACKDROP; built below as lambdas)
			const auto backdropRows = [&] {
			// added like a character (the user 2026-11-29: "clicking add backdrop just drops one and then has the settings rather than an
			// on/off button ... we need the remove backdrop in the tab"): one Add button, then its colour (no "Off" in it) and Remove
			if (const auto backdrop = std::ranges::find(cells, "Backdrop", &Cell::label); backdrop != cells.end()) {
				if (_backdrop <= 0) {
					button("Add Backdrop", "+ Add", [backdrop] { backdrop->select(3); });  // (Grey: a plain studio wall)
				} else {
					LightRow row;
					row.label = "COLOUR";
					row.count = static_cast<int>(backdrop->options().size()) - 1;
					row.wrap = true;
					row.get = [backdrop] { return static_cast<float>(std::max(0, backdrop->index() - 1)); };
					row.set = [backdrop](float value) { backdrop->select(static_cast<int>(value + 0.5F) + 1); };
					row.reset = [backdrop] { backdrop->select(3); };
					row.text = [backdrop] { return backdrop->Value(); };
					row.options = [backdrop] {
						const auto all = backdrop->options();
						std::vector<std::string> opts;
						for (std::size_t k = 1; k < all.size(); ++k) opts.push_back(all[k]);
						return opts;
					};
					rows.push_back(std::move(row));
				}
			}
			if (_backdrop > 0)
				for (const char* label : { "Style", "Behind Subj", "Edge" })
					if (const auto cell = std::ranges::find(cells, label, &Cell::label); cell != cells.end()) {
						LightRow row;
						row.label = cell->label;
						for (char& ch : row.label) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
						row.count = static_cast<int>(cell->options().size());
						row.wrap = row.count > 2;
						row.get = [cell] { return static_cast<float>(cell->index()); };
						row.set = [cell](float value) { cell->select(static_cast<int>(value)); };
						row.reset = cell->reset;
						row.text = [cell] { return cell->Value(); };
						if (row.count >= 3 && cell->options) row.options = cell->options;
						rows.push_back(std::move(row));
					}
			if (_backdrop > 0) {
				auto wallSlider = [&rows](std::string label, float lo, float hi, float def, const char* unit,
					std::function<float()> get, std::function<void(float)> set, bool hue = false) {
					LightRow row;
					row.label = std::move(label);
					row.kind = hue ? 2 : 1;
					row.get = [get, lo, hi] { return (get() - lo) / std::max(0.0001F, hi - lo); };
					row.set = [set, lo, hi](float t) { set(lo + std::clamp(t, 0.0F, 1.0F) * (hi - lo)); };
					row.reset = [set, def] { set(def); };
					row.text = [get, unit] { return std::format("{:.1f}{}", get(), unit); };
					rows.push_back(std::move(row));
				};
				button("Place Wall", "Behind Subj", [this] { PlaceBackdropBehindSubject(); });
				wallSlider("WALL WIDTH", 0.5F, kBackdropEndlessW, kBackdropEndlessW, " m", [this] { return _backdropWidth; }, [this](float v) { _backdropWidth = v; });
				rows.back().text = [this] { return _backdropWidth >= kBackdropEndlessW - 0.01F ? std::string("Endless") : std::format("{:.1f} m", _backdropWidth); };
				wallSlider("WALL HEIGHT", 0.5F, kBackdropEndlessH, kBackdropEndlessH, " m", [this] { return _backdropHeight; }, [this](float v) { _backdropHeight = v; });
				rows.back().text = [this] { return _backdropHeight >= kBackdropEndlessH - 0.01F ? std::string("Endless") : std::format("{:.1f} m", _backdropHeight); };
				wallSlider("WALL TURN", -180.0F, 180.0F, 0.0F, "°", [this] { return _backdropYaw; }, [this](float v) { _backdropYaw = v; });
				const float bx = _backdropOrigin[0], by = _backdropOrigin[1], bz = _backdropOrigin[2];
				wallSlider("WALL X", bx - 10.0F, bx + 10.0F, bx, " m", [this] { return _backdropPos[0]; }, [this](float v) { _backdropPos[0] = v; });
				wallSlider("WALL Y", by - 10.0F, by + 10.0F, by, " m", [this] { return _backdropPos[1]; }, [this](float v) { _backdropPos[1] = v; });
				wallSlider("WALL HEIGHT Z", bz - 10.0F, bz + 10.0F, bz, " m", [this] { return _backdropPos[2]; }, [this](float v) { _backdropPos[2] = v; });
				wallSlider("WALL HUE", 0.0F, 360.0F, 0.0F, "°", [this] { return _backdropHue; }, [this](float v) { _backdropHue = v; _backdrop = 8; }, true);
				wallSlider("WALL SAT", 0.0F, 100.0F, 0.0F, "%", [this] { return _backdropSat * 100.0F; }, [this](float v) { _backdropSat = v * 0.01F; _backdrop = 8; });
				wallSlider("WALL LIGHT", 0.0F, 100.0F, 18.0F, "%", [this] { return _backdropVal * 100.0F; }, [this](float v) { _backdropVal = v * 0.01F; _backdrop = 8; });
			}
			if (_backdrop > 0)
				if (const auto backdrop = std::ranges::find(cells, "Backdrop", &Cell::label); backdrop != cells.end())
					button("Remove Backdrop", "Remove", [backdrop] { backdrop->select(0); });
			};
			const auto effectRows = [&] {
				auto fxSlider = [&rows](std::string label, float lo, float hi, float def, const char* unit,
					std::function<float()> get, std::function<void(float)> set, bool hue = false) {
					LightRow row;
					row.label = std::move(label);
					row.kind = hue ? 2 : 1;
					row.get = [get, lo, hi] { return (get() - lo) / std::max(0.0001F, hi - lo); };
					row.set = [set, lo, hi](float t) { set(lo + std::clamp(t, 0.0F, 1.0F) * (hi - lo)); };
					row.reset = [set, def] { set(def); };
					row.text = [get, unit] { return std::format("{:.0f}{}", get(), unit); };
					rows.push_back(std::move(row));
				};
				// every placed effect is its own object (like scene characters): pick one, then its kind, size, strength, tint
				// (one "Effects" heading: a second "Effects in Scene" heading made the first an empty tab and put the effects in
				// another one: the user 2026-11-28 "we have an EFFECTS tab with nothing in it")
				// like characters and items (the user 2026-11-29: "a tab that says Add Effects, then a list, then adding places at focus
				// point, and brings up the editing tab when clicked"): the placed effects (Edit / Remove), then one + Add per kind
				if (_fxSel >= static_cast<int>(_sceneFx.size())) _fxSel = static_cast<int>(_sceneFx.size()) - 1;
				if (_fxEditing && _fxSel >= 0) {
					const auto sel = [this]() -> SceneFx& { return _sceneFx[static_cast<std::size_t>(std::clamp(_fxSel, 0, static_cast<int>(_sceneFx.size()) - 1))]; };
					button("Effects List", "Back", [this] { _fxEditing = false; _sideScroll = 0; });
					{
						LightRow kind;
						kind.label = "KIND";
						kind.count = static_cast<int>(std::size(kSceneFxNames));
						kind.wrap = true;
						kind.get = [sel] { return static_cast<float>(sel().type); };
						kind.set = [sel](float v) { sel().type = std::clamp(static_cast<int>(v + 0.5F), 0, 7); };
						kind.text = [sel] { return std::string(kSceneFxNames[std::clamp(sel().type, 0, 7)]); };
						kind.options = [] {
							std::vector<std::string> opts;
							for (const char* n : kSceneFxNames) opts.emplace_back(n);
							return opts;
						};
						rows.push_back(std::move(kind));
					}
					fxSlider("STRENGTH", 0.0F, 100.0F, 60.0F, "%", [sel] { return sel().amount * 100.0F; }, [sel](float v) { sel().amount = v * 0.01F; });
					{  // size on a log scale, so a 5 cm spark and a 30 m blast are both easy to set
						LightRow size;
						size.label = "SIZE";
						size.kind = 1;
						constexpr float kLo = 0.05F, kHi = 30.0F;
						size.get = [sel] { return std::log(std::clamp(sel().radius, kLo, kHi) / kLo) / std::log(kHi / kLo); };
						size.set = [sel](float t) { sel().radius = kLo * std::pow(kHi / kLo, std::clamp(t, 0.0F, 1.0F)); };
						size.reset = [sel] { sel().radius = 1.0F; };
						size.text = [sel] { const float r = sel().radius; return r < 1.0F ? std::format("{:.0f} cm", r * 100.0F) : std::format("{:.1f} m", r); };
						rows.push_back(std::move(size));
					}
					button("Move Effect", "To Focus", [this] { PlaceFxAtFocus(); });
					fxSlider("PATTERN", 0.0F, 100.0F, 1.0F, "", [sel] { return sel().seed; }, [sel](float v) { sel().seed = v; });
					fxSlider("TINT", 0.0F, 360.0F, 32.0F, "°", [sel] { return sel().hue; }, [sel](float v) { sel().hue = v; }, true);
					button("Copy Effect", "Duplicate", [this, sel] {
						if (_sceneFx.size() >= kMaxSceneFx) return;
						auto copy = sel();
						copy.seed = std::fmod(copy.seed + 17.0F, 100.0F);
						_sceneFx.push_back(copy);
						_fxSel = static_cast<int>(_sceneFx.size()) - 1;
					}, _sceneFx.size() < kMaxSceneFx);
					button("Remove Effect", "Remove", [this] {
						if (_fxSel >= 0 && _fxSel < static_cast<int>(_sceneFx.size())) _sceneFx.erase(_sceneFx.begin() + _fxSel);
						_fxSel = std::min(_fxSel, static_cast<int>(_sceneFx.size()) - 1);
						if (_sceneFx.empty()) _fxPosInit = false;
						_fxEditing = false;
					});
				} else {
					_fxEditing = false;
					for (std::size_t i = 0; i < _sceneFx.size(); ++i) {
						LightRow row;
						row.kind = 5;
						row.label = std::format("{}: {}", i + 1, kSceneFxNames[std::clamp(_sceneFx[i].type, 0, 7)]);
						row.text = [] { return std::string("Edit"); };
						row.set = [this, i](float) { _fxSel = static_cast<int>(i); _fxEditing = true; _studioPick = 2; _sideScroll = 0; };
						row.text2 = "Remove";
						row.click2 = [this, i] {
							if (i < _sceneFx.size()) _sceneFx.erase(_sceneFx.begin() + static_cast<std::ptrdiff_t>(i));
							_fxSel = std::min(_fxSel, static_cast<int>(_sceneFx.size()) - 1);
							if (_sceneFx.empty()) _fxPosInit = false;
						};
						rows.push_back(std::move(row));
					}
					if (!_sceneFx.empty())
						button("Clear All Effects", "Clear", [this] { _sceneFx.clear(); _fxSel = -1; _fxPosInit = false; });
					const bool room = _sceneFx.size() < kMaxSceneFx;
					for (int k = 0; k < static_cast<int>(std::size(kSceneFxNames)); ++k)
						button(kSceneFxNames[k], "+ Add", [this, k] { AddSceneFx(k); _fxEditing = true; _studioPick = 2; _sideScroll = 0; }, room);
				}
			};
			const auto addRows = [&](bool items) {
			constexpr int kItemGroup = static_cast<int>(hookshot::SceneCategory::Item);
			const auto group = std::ranges::find(cells, "Asset Group", &Cell::label);
			const auto groups = group->options();
			if (!items) {  // the character categories (Items has its own tab)
				const auto charGroup = [this] { return _sceneAssetGroup == kItemGroup ? 0 : _sceneAssetGroup; };
				LightRow filter;
				filter.label = "Category";
				filter.count = static_cast<int>(groups.size()) - 1;
				filter.wrap = true;
				filter.get = [charGroup] { const int g = charGroup(); return static_cast<float>(g < kItemGroup ? g : g - 1); };
				filter.set = [this, group](float value) {
					const int v = static_cast<int>(value + 0.5F);
					group->select(v < kItemGroup ? v : v + 1);
					_sceneAlphaFilter = 0;
				};
				filter.text = [charGroup, groups] { return groups[static_cast<std::size_t>(charGroup())]; };
				filter.options = [groups] {
					std::vector<std::string> opts;
					for (int k = 0; k < static_cast<int>(groups.size()); ++k)
						if (k != kItemGroup) opts.push_back(groups[static_cast<std::size_t>(k)]);
					return opts;
				};
				rows.push_back(std::move(filter));
				if (charGroup() == static_cast<int>(hookshot::SceneCategory::Monster)) {  // (the user 2026-11-29: "basic enemies and bosses as options")
					LightRow kind;
					kind.label = "Monster Kind";
					kind.count = 3;
					kind.wrap = true;
					kind.get = [this] { return static_cast<float>(std::clamp(_sceneMonsterKind, 0, 2)); };
					kind.set = [this](float v) { _sceneMonsterKind = std::clamp(static_cast<int>(v + 0.5F), 0, 2); _sideScroll = 0; };
					kind.reset = [this] { _sceneMonsterKind = 0; };
					kind.text = [this] { static constexpr const char* k[]{ "All", "Basic Enemies", "Bosses" }; return std::string(k[std::clamp(_sceneMonsterKind, 0, 2)]); };
					kind.options = [] { return std::vector<std::string>{ "All", "Basic Enemies", "Bosses" }; };
					rows.push_back(std::move(kind));
				}
			}
			{
				static constexpr const char* kAlphaLabels[]{ "All", "A - D", "E - H", "I - L", "M - P", "Q - T", "U - Z" };
				const auto* labels = items ? hookshot::kItemGroupLabels : kAlphaLabels;  // (items: by kind, 7 entries too)
				static_assert(std::size(hookshot::kItemGroupLabels) == std::size(kAlphaLabels));
				LightRow alpha;
				alpha.label = items ? "Type" : "Quick Jump";
				alpha.count = 7;
				alpha.wrap = true;
				alpha.get = [this] { return static_cast<float>(std::clamp(_sceneAlphaFilter, 0, 6)); };
				alpha.set = [this](float value) { _sceneAlphaFilter = std::clamp(static_cast<int>(value), 0, 6); };
				alpha.reset = [this] { _sceneAlphaFilter = 0; _sideScroll = 0; };
				alpha.text = [this, labels] { return std::string(labels[std::clamp(_sceneAlphaFilter, 0, 6)]); };
				alpha.options = [labels] {
					std::vector<std::string> opts;
					for (int k = 0; k < 7; ++k) opts.emplace_back(labels[k]);
					return opts;
				};
				rows.push_back(std::move(alpha));
			}
			const auto matchesAlpha = [this](const std::string& label) -> bool {
				if (_sceneAlphaFilter <= 0 || label.empty()) return true;
				const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(label[0])));
				switch (_sceneAlphaFilter) {
				case 1: return ch >= 'A' && ch <= 'D';
				case 2: return ch >= 'E' && ch <= 'H';
				case 3: return ch >= 'I' && ch <= 'L';
				case 4: return ch >= 'M' && ch <= 'P';
				case 5: return ch >= 'Q' && ch <= 'T';
				case 6: return ch >= 'U' && ch <= 'Z';
				default: return true;
				}
			};
			const bool hasRoom = _sceneActors.size() < hookshot::kMaxSceneActors;
			const auto& catalog = hookshot::SceneAssets();
			const auto activeCat = items ? hookshot::SceneCategory::Item
			                             : static_cast<hookshot::SceneCategory>(std::clamp(_sceneAssetGroup == kItemGroup ? 0 : _sceneAssetGroup, 0, 5));
			constexpr std::array<std::string_view, 12> featured{
				"Player_Adult", "Player_Child", "Npc_Hylia_Zelda_Adult", "Npc_Hylia_Zelda_Child",
				"Npc_Hylia_Sheik_Adult", "Npc_Kokiri_Saria_Child", "Npc_Hylia_Malon_Adult",
				"Npc_Hylia_Impa_Child", "Npc_Zora_Ruto_Adult_001", "Npc_Gerudo_Nabooru_Adult",
				"Npc_Goron_Darunia_Adult", "Dm_Npc_Gerudo_Ganondorf"
			};
			const auto addEntry = [&](int i) {
				if (items ? (_sceneAlphaFilter > 0 && hookshot::ItemGroup(catalog[i].pack) != _sceneAlphaFilter) : !matchesAlpha(catalog[i].label)) return;
			if (catalog[i].category == hookshot::SceneCategory::Monster) {
				const std::string_view pack = catalog[i].pack;
				// the game's helper entries, not monsters (the user 2026-11-29: "anything with DICTIONARY in the name seems to be broken";
				// Enemy_Dictionary_Template "could not spawn" in his log). The others are left out by their names (parts of a
				// boss, its attention points, managers): not each spawned to check.
				for (const std::string_view bad : { "Dictionary", "Template", "Manager", "_Attention", "EffectLocater", "ShockWave", "_Spawn", "_Dummy", "_Base" })
					if (pack.find(bad) != std::string_view::npos) return;
				// Spawned one at a time in the lab (run monsters3, 2026-11-29, Hyrule Field bridge by day): these never appeared
				// ("not there") or left nothing visible in the photo (hidden until the player comes near, underground, under
				// water, seen only through the Lens of Truth, or a part of a boss fight). (the user: "a lot of them are invisible")
				for (const std::string_view hidden : {
						 "Enemy_Anubis", "Enemy_Anubis_MagicField", "Enemy_BabyDodongo", "Enemy_Biri", "Enemy_Bubble_Red", "Enemy_CrazyFloorTile",
						 "Enemy_DeadHand", "Enemy_DeadHand_Hand", "Enemy_Dekubaba_DekuStickDrop", "Enemy_Dekubaba_Withered_DekuStickDrop",
						 "Enemy_DungeonBoss_Barinade_Beam", "Enemy_DungeonBoss_BongoBongo", "Enemy_DungeonBoss_Ganon_LegAttention",
						 "Enemy_DungeonBoss_Gohma_Egg", "Enemy_DungeonBoss_PhantomGanon", "Enemy_Floormaster_Little_Truth", "Enemy_Floormaster_Truth",
						 "Enemy_GhostPicturePerformer_PhantomGanon", "Enemy_GhostPicturePerformer_PhantomGanonHorse",
						 "Enemy_GhostPicturePerformer_PhantomGanonHorse_Imitation", "Enemy_GhostPicturePerformer_PhantomGanonImitation",
						 "Enemy_Keese_Truth", "Enemy_Leever", "Enemy_Leever_Big", "Enemy_Leever_Fixed", "Enemy_Octorok", "Enemy_Peahat_Larva",
						 "Enemy_PhantomGanonHorse", "Enemy_Poe_Big", "Enemy_Poe_Hyrule", "Enemy_Shabom_BigOctoChild", "Enemy_Skulltula_Truth",
						 "Enemy_Stalchild", "Enemy_Stalchild_Big", "Enemy_Stinger", "Enemy_Tentacle_Blue", "Enemy_Tentacle_Green",
						 "Enemy_Tentacle_Red", "Enemy_Wallmaster" })
					if (pack == hidden) return;
				// the same monster again under another spawn rule (the user 2026-11-29: "Amos, Amos ALWAYSRESPAWN ... look identical"): only
				// the plain one is listed when it exists
				for (const std::string_view rule : { "_AlwaysRespawn", "_ClimaxOnly", "_Undefeated", "_Fixed", "_DekuStickDrop", "_SpiritTemple",
						 "_ShadowTemple", "_SecondHalfBattle", "_Independent" })
					if (const auto at = pack.find(rule); at != std::string_view::npos && at > 0) {
						const std::string_view base = pack.substr(0, at);
						if (std::ranges::any_of(catalog, [base](const auto& e) { return e.category == hookshot::SceneCategory::Monster && e.pack == base; })) return;
					}
				const bool boss = pack.find("DungeonBoss") != std::string_view::npos || pack.find("MiddleBoss") != std::string_view::npos ||
					pack.find("_Boss") != std::string_view::npos;
				if ((_sceneMonsterKind == 1 && boss) || (_sceneMonsterKind == 2 && !boss)) return;
			}
				button(catalog[i].label, "+ Add", [this, i] { _sceneAsset = i; AddSceneActor(); }, hasRoom);
			};
			if (activeCat == hookshot::SceneCategory::Main) {
				// the game's own Link first (the user: "Player")
				if (kEditWorldCharacters && hookshot::LivePlayerAsset() >= 0 && matchesAlpha("Player"))
					button("Player", "Edit", [this] { EditLivePlayer(); },
						hasRoom || std::ranges::find(_sceneActors, true, &hookshot::SceneActor::livePlayer) != _sceneActors.end());
				for (const auto pack : featured)
					if (const auto entry = std::ranges::find(catalog, pack, &hookshot::SceneAsset::pack); entry != catalog.end())
						addEntry(static_cast<int>(entry - catalog.begin()));
			}
			for (int i = 0; i < static_cast<int>(catalog.size()); ++i) {
				const auto& entry = catalog[i];
				if (entry.category != activeCat) continue;
				if (activeCat == hookshot::SceneCategory::Main && std::ranges::find(featured, entry.pack) != featured.end()) continue;
				addEntry(i);
			}
			};
			heading("Add Character");
			addRows(false);
			heading("Add Items");
			addRows(true);
			heading("Add Effects");  // (the user 2026-11-29)
			effectRows();
			heading("Backdrop");
			backdropRows();
			return rows;
		}
		button("Character List", "Back", [this] {
			_sceneEditing = false;
			_sceneJointEditing = false;
			_sceneJointSel = -1;
			_sideScroll = 0;
		});
		std::array<float, 3> nativePosition{};
		if (!hookshot::SceneActorPosition(actor->id, nativePosition)) {
			const bool link = hookshot::SceneAssets()[actor->asset].pack.starts_with("Player_");
			heading(hookshot::SceneActorFailed(actor->id) ? "Could not spawn in this location" :
				link && TimeFrozen() ? "Link loads when time is running" : "Spawning...");
		}
		if (hookshot::SceneAssets()[static_cast<std::size_t>(actor->asset)].category == hookshot::SceneCategory::Item &&
			hookshot::IsHoldableItem(hookshot::SceneAssets()[static_cast<std::size_t>(actor->asset)].pack)) {
			// Move to Hand / Move to Back, then adjust it with Move and Rotate (the user 2026-11-29: "instead of hold or equip on back
			// maybe we could just have a move to hand and move to back then manually adjust"). It stays on that hand or back, so it
			// follows a pose change and can be tilted (a free-standing item only takes a place and a facing).
			heading("Put It On a Character");
			std::vector<std::uint64_t> holders;
			std::vector<std::string> names;
			for (const auto& other : _sceneActors)
				if (other.id != actor->id && other.id && hookshot::SceneAssets()[static_cast<std::size_t>(other.asset)].category != hookshot::SceneCategory::Item) {
					holders.push_back(other.id);
					names.push_back(hookshot::SceneActorLabel(other));
				}
			if (actor->heldBy && std::ranges::find(holders, actor->heldBy) == holders.end()) actor->heldBy = 0;  // (the holder was removed)
			if (holders.empty()) heading("Add a character first");
			else {
				if (actor->heldBy) _sceneHoldWho = actor->heldBy;
				if (std::ranges::find(holders, _sceneHoldWho) == holders.end()) _sceneHoldWho = holders.front();
				if (holders.size() > 1) {
					LightRow who;
					who.label = "CHARACTER";
					who.count = static_cast<int>(holders.size());
					who.wrap = true;
					who.get = [this, holders] { return static_cast<float>(std::ranges::find(holders, _sceneHoldWho) - holders.begin()); };
					who.set = [this, actor, holders](float v) {
						_sceneHoldWho = holders[static_cast<std::size_t>(std::clamp(static_cast<int>(v + 0.5F), 0, static_cast<int>(holders.size()) - 1))];
						if (actor->heldBy) actor->heldBy = _sceneHoldWho;  // (moves it to the same place on the other character)
					};
					who.text = [this, holders, names] {
						const auto at = std::ranges::find(holders, _sceneHoldWho);
						return at == holders.end() ? std::string() : names[static_cast<std::size_t>(at - holders.begin())];
					};
					if (holders.size() >= 3) who.options = [names] { return names; };
					rows.push_back(std::move(who));
				}
				const auto moveTo = [this, actor](int where) {
					actor->heldBy = _sceneHoldWho;
					actor->holdHand = where;
					actor->holdOffset = {};
					actor->holdTurn = {};
					// a shield on the back lies flat against it: the user's own adjustment of 2026-11-30 (Hylian Shield on Nabooru:
					// X -11 cm, Z 17 cm, rotate X -88, Z -15) is the starting point. Other shields / bodies not checked.
					if (where == 2 && hookshot::SceneAssets()[static_cast<std::size_t>(actor->asset)].pack.starts_with("Weapon_Shield_"))
						actor->holdOffset = { -11.0F, 0.0F, 17.0F }, actor->holdTurn = { -88.0F, 0.0F, -15.0F };
					if (where < 2)  // the hand closes round it (a Fist, if that hand was on Default)
						if (const auto h = std::ranges::find(_sceneActors, actor->heldBy, &hookshot::SceneActor::id); h != _sceneActors.end()) {
							int& preset = where ? h->leftHand : h->rightHand;
							if (preset == 0) preset = 2;
						}
				};
				const auto drop = [actor] {
					std::array<float, 3> at{};
					if (hookshot::SceneActorPosition(actor->id, at)) actor->position = at;  // (where it is now)
					actor->heldBy = 0;
				};
				button("Move to Right Hand", actor->heldBy && actor->holdHand == 0 ? "Drop" : "Move", [actor, moveTo, drop] { if (actor->heldBy && actor->holdHand == 0) drop(); else moveTo(0); });
				button("Move to Left Hand", actor->heldBy && actor->holdHand == 1 ? "Drop" : "Move", [actor, moveTo, drop] { if (actor->heldBy && actor->holdHand == 1) drop(); else moveTo(1); });
				button("Move to Back", actor->heldBy && actor->holdHand == 2 ? "Drop" : "Move", [actor, moveTo, drop] { if (actor->heldBy && actor->holdHand == 2) drop(); else moveTo(2); });
			}
			if (actor->heldBy) {
				// Move and Rotate for an item on a character: along and about the hand's (or back's) own axes
				heading("Move and Rotate");
				static constexpr const char* kAxis[3]{ "X", "Y", "Z" };
				const auto slider = [&rows](std::string label, float span, const char* unit, std::function<float()> current, std::function<void(float)> assign) {
					LightRow row;
					row.label = std::move(label);
					row.kind = 1;
					row.get = [current, span] { return (current() + span) / (2 * span); };
					row.set = [assign, span](float t) { assign((2 * std::clamp(t, 0.0F, 1.0F) - 1) * span); };
					row.reset = [assign] { assign(0); };
					row.text = [current, unit] { return std::format("{:.0f}{}", current(), unit); };
					rows.push_back(std::move(row));
				};
				for (int a = 0; a < 3; ++a)
					slider(std::format("POSITION {}", kAxis[a]), 40.0F, " cm", [actor, a] { return actor->holdOffset[static_cast<std::size_t>(a)]; },
						[actor, a](float v) { actor->holdOffset[static_cast<std::size_t>(a)] = v; });
				for (int a = 0; a < 3; ++a)
					slider(std::format("ROTATE {}", kAxis[a]), 180.0F, "°", [actor, a] { return actor->holdTurn[static_cast<std::size_t>(a)]; },
						[actor, a](float v) { actor->holdTurn[static_cast<std::size_t>(a)] = v; });
			}
		}
		// items don't pose or make faces (the user 2026-11-28: "no poses or expressions for items at all really")
		const bool itemActor = actor && hookshot::SceneAssets()[static_cast<std::size_t>(actor->asset)].category == hookshot::SceneCategory::Item;
		if (!itemActor) heading("Pose and Expression");
		if (actor && !itemActor) {
			LightRow idle;
			idle.label = "IDLE ANIMATION";
			idle.kind = 0;
			idle.count = 2;
			idle.wrap = true;
			idle.get = [actor] { return actor->idleAnim ? 1.0F : 0.0F; };
			idle.set = [actor](float v) { actor->idleAnim = v > 0.5F; };
			idle.reset = [actor] { actor->idleAnim = false; };
			idle.text = [actor] { return std::string(actor->idleAnim ? "On" : "Off (Held)"); };
			rows.push_back(std::move(idle));
		}
		auto slider = [&rows](std::string label, float center, float span, float initial, const char* unit,
			std::function<float()> current, std::function<void(float)> assign) {
			LightRow row;
			row.label = std::move(label);
			row.kind = 1;
			row.enabled = static_cast<bool>(assign);
			row.get = [current, center, span] { return current ? (current() - center + span) / (2 * span) : 0.5F; };
			row.set = [assign, center, span](float t) { if (assign) assign(center + (2 * t - 1) * span); };
			row.reset = [assign, initial] { if (assign) assign(initial); };
			row.text = [current, unit] { return current ? std::format("{:.2f}{}", current(), unit) : std::string("-"); };
			rows.push_back(std::move(row));
		};
		for (const auto& cell : cells) {
			if (cell.label == "Asset Group" || cell.label == "Asset" || cell.label == "Add Actor" ||
				cell.label == "Selected Actor" || cell.label == "Clear Scene") continue;
			if (cell.hidden && cell.hidden()) continue;
			// (an item's use states, bow drawn / shot and slingshot pulled, are its "Pose" list: kept, as STATE. They were hidden with
			// the items' poses: the user 2026-11-29 "not seeing a way to pull the bow string back")
			const bool itemState = itemActor && cell.label == "Pose" && hookshot::SceneAssets()[static_cast<std::size_t>(actor->asset)].poses.size() > 1;
			if (itemActor && cell.studioAxis < 0 && cell.label != "Remove Actor" && !itemState) continue;
			if (cell.label == "Edit Joints") heading("Joint Editor");
			// (the presets above, the hand-made face below: the user 2026-11-27 "some way to divide the preset stuff from the custom stuff")
			if (cell.label == "Left Eye") heading("Custom Face");
			// a held item is placed by the hand it is in: its own move / turn did nothing (the user 2026-11-29: "clicking and dragging
			// the item, or using the move and rotate sliders when GRIP is on does nothing"), so GRIP SHIFT / TURN replace them
			if (actor && actor->heldBy && cell.studioAxis >= 0) continue;  // (its own Move and Rotate are above)
			if (cell.label == "Position X") heading("Move and Rotate");
			if (cell.label == "Hide Joint Handles") {  // a checkbox (the user 2026-11-29: "make the Joint Handles option a checkbox")
				LightRow row;
				row.label = cell.label;
				row.kind = 10;
				row.get = [this] { return _sceneJointHandles ? 0.0F : 1.0F; };
				row.set = [this](float v) { _sceneJointHandles = v < 0.5F; };
				row.reset = [this] { _sceneJointHandles = true; };
				row.text = [] { return std::string(); };
				rows.push_back(std::move(row));
				continue;
			}
			// the backdrop and Hide Link belong to the whole scene: they are on the Studio list page
			if (cell.label == "Backdrop" || cell.label == "Style" || cell.label == "Behind Subj" || cell.label == "Edge" || cell.label.starts_with("Hide ")) continue;
			// Put "Reset Actor" right above "Remove Actor" so pose/face/joint edits can be cleared in one click
			if (actor && !itemActor && cell.label == "Remove Actor") {
				LightRow rr;
				rr.label = "RESET ACTOR";
				rr.kind = 5;
				rr.count = 1;
				rr.enabled = true;
				rr.get = [] { return 0.0F; };
				rr.set = [this, actor](float) {
					actor->pitch = 0.0F;
					actor->roll = 0.0F;
					actor->rotQuat = { 0.0F, 0.0F, 0.0F, 1.0F };
					actor->hasRotQuat = false;
					actor->pose = 0;
					actor->sharedPose = 0;
					actor->bankPose = 0;
					actor->expression = 0;
					actor->sharedExpression = 0;
					actor->bankFace = 0;
					actor->liveFace = 0;
					actor->faceStrength = 1.0F;
					actor->partFace = {};
					actor->partStrength = { 1.0F, 1.0F, 1.0F };
					actor->eyeClose = {};
					actor->eyeAim = {};
					actor->eyeManual = false;
					actor->faceSlider = {};
					actor->lookAtCamera = 0;
					actor->leftHand = 0;
					actor->rightHand = 0;
					// a hand that holds an item keeps its grip (the Fist it got when the item was put in it)
					for (const auto& item : _sceneActors)
						if (item.heldBy == actor->id && item.holdHand == 0) actor->rightHand = 2;
						else if (item.heldBy == actor->id && item.holdHand == 1) actor->leftHand = 2;
					actor->fingerCurl = {};
					actor->joints = {};
					actor->pendingJoints.clear();
					actor->idleAnim = false;
					// No Collision off, and a height set by hand is given up: a spawned character goes back on the ground the way a
					// new one is put there (the Player and clicked world characters are placed by the game itself)
					const bool raised = actor->noclip || actor->holdHeight;
					actor->noclip = false;
					actor->holdHeight = false;
					if (raised && !actor->livePlayer && !actor->liveActor) RequestGround(actor->id);
					_eyePending.erase(actor->id);  // no eye hand-over left waiting from the face that was just cleared
					_sceneJointDrag.reset();
					Notify("Actor reset to default");
				};
				rr.reset = [] {};
				rr.text = [] { return std::string("Reset"); };
				rows.push_back(std::move(rr));
			}
			LightRow row;
			row.label = itemActor && cell.label == "Remove Actor" ? std::string("Remove Item") : itemState ? std::string("State") : cell.label;  // (the user 2026-11-29)
			for (char& ch : row.label) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
			// strengths and the two eyes are sliders
			if (actor) {
				float* value = nullptr;
				bool eye = false;
				if (cell.label == "Expression Strength") value = &actor->faceStrength;
				else if (cell.label == "Brows Strength") value = &actor->partStrength[0];
				else if (cell.label == "Eyes Strength") value = &actor->partStrength[1];
				else if (cell.label == "Mouth Strength") value = &actor->partStrength[2];
				else if (cell.label == "Left Eye") value = &actor->eyeClose[0], eye = true;
				else if (cell.label == "Right Eye") value = &actor->eyeClose[1], eye = true;
				// the eye direction: sliders (the user 2026-11-28: "the eyes direction adjusting shouldve been sliders"), right = the
				// character's right / up. ESTIMATE: +-30 degrees across, +-10 up / down (the old list's ends)
				if (cell.label == "Eyes Left / Right" || cell.label == "Eyes Up / Down") {
					const std::size_t axis = cell.label == "Eyes Up / Down" ? 1 : 0;
					const float span = axis == 0 ? 45.0F : 20.0F;  // (the user 2026-11-28 "go a bit further with the eye sliders"; were 30 / 10)
					float* v = &actor->eyeAim[axis];
					row.kind = 1;
					row.enabled = !cell.Lock();
					row.get = [v, span] { return std::clamp((*v + span) / (2 * span), 0.0F, 1.0F); };
					row.set = [v, span](float t) { *v = (2 * std::clamp(t, 0.0F, 1.0F) - 1) * span; };
					row.reset = [v] { *v = 0; };
					row.text = [v, axis] {
						const int d = static_cast<int>(std::lround(*v));
						return d == 0 ? std::string("Straight") : std::format("{} {}°", axis == 0 ? (d < 0 ? "Left" : "Right") : (d < 0 ? "Down" : "Up"), std::abs(d));
					};
					rows.push_back(std::move(row));
					continue;
				}
				int sliderIndex = -1;
				for (std::size_t s = 0; s < hookshot::kSceneFaceSliders; ++s)
					if (cell.label == hookshot::kSceneFaceSliderLabels[s]) sliderIndex = static_cast<int>(s);
				if (sliderIndex >= 0) {
					// face sliders: the middle is neutral (Mouth Open starts closed at the left)
					float* v = &actor->faceSlider[static_cast<std::size_t>(sliderIndex)];
					const bool open = sliderIndex == 4;
					row.kind = 1;
					row.enabled = !cell.Lock();
					row.get = [v, open] { return open ? std::clamp(*v, 0.0F, 1.0F) : std::clamp((*v + 1) / 2, 0.0F, 1.0F); };
					row.set = [v, open](float t) { t = std::clamp(t, 0.0F, 1.0F); *v = open ? t : 2 * t - 1; };
					row.reset = [v] { *v = 0; };
					row.text = [v] { const int p = static_cast<int>(std::lround(*v * 100)); return p == 0 ? std::string("0") : std::format("{:+}%", p); };
					rows.push_back(std::move(row));
					continue;
				}
				if (value) {
					row.kind = 1;
					row.enabled = !cell.Lock();
					// strengths go to 200 % (100 % = the game's own face, in the middle of the slider); the eyes to closed
					const float top = eye ? 1.0F : 2.0F;
					row.get = [value, top] { return std::clamp(*value / top, 0.0F, 1.0F); };
					row.set = [value, top](float t) { *value = std::clamp(t, 0.0F, 1.0F) * top; };
					row.reset = [value, eye] { *value = eye ? 0.0F : 1.0F; };
					row.text = [value, eye] {
						const int percent = static_cast<int>(std::lround(std::clamp(*value, 0.0F, eye ? 1.0F : 2.0F) * 100));
						return eye ? (percent == 0 ? std::string("Open") : percent == 100 ? std::string("Closed") : std::format("{}% closed", percent)) : std::format("{}%", percent);
					};
					rows.push_back(std::move(row));
					continue;
				}
			}
			if (cell.studioAxis >= 0) {
				if (!actor) continue;
				const int axis = cell.studioAxis;
				const bool angle = axis >= 3;
				const float center = angle ? 0.0F : _sceneSliderOrigin->position[axis];
				const float spawnZ = actor->hasSpawnYaw ? std::remainder(actor->spawnYaw, 360.0F) : std::remainder(_sceneSliderOrigin->yaw, 360.0F);
				const float initial = axis == 3 ? spawnZ
				                    : axis == 4 ? 0.0F
				                    : axis == 5 ? 0.0F
				                                : center;
				slider(std::move(row.label), center, angle ? 180.0F : travel[axis], initial, angle ? "°" : " m",
					[this, actor, axis] {
						const auto& display = _sceneSliderPreview && _sceneSliderPreview->id == actor->id ? *_sceneSliderPreview : *actor;
						if (axis == 3) return std::remainder(display.yaw, 360.0F);
						if (axis == 4) return std::remainder(display.pitch, 360.0F);
						if (axis == 5) return std::remainder(display.roll, 360.0F);
						return display.position[axis];
					},
					[this, actor, axis](float value) {
						const float baseYaw = actor->hasSpawnYaw ? actor->spawnYaw : (_sceneSliderOrigin ? _sceneSliderOrigin->yaw : actor->yaw);
						if (axis == 3) {
							// a turn about the vertical alone is a plain yaw: no quaternion is started for it (one that exists is turned)
							const float delta = std::remainder(value - actor->yaw, 360.0F);
							if (actor->hasRotQuat) hookshot::ApplyActorRotDelta(*actor, actor->rotBaseYaw, 1, delta);
							actor->yaw = value;
						} else if (axis == 4) {
							const float delta = std::remainder(value - actor->pitch, 360.0F);
							hookshot::ApplyActorRotDelta(*actor, baseYaw, 0, delta);
							actor->pitch = value;
						} else if (axis == 5) {
							const float delta = std::remainder(value - actor->roll, 360.0F);
							hookshot::ApplyActorRotDelta(*actor, baseYaw, 2, delta);
							actor->roll = value;
						} else {
							actor->position[axis] = value;
						}
						// What is left as a turn about the vertical only goes back to a plain yaw; anything tilted keeps its
						// quaternion (the X and Y readouts at 0 do not mean upright when Z was turned in between: overwriting it
						// here made the body snap). Not in the middle of a drag: the readouts would change under the pointer; a
						// drag does it on release (UpdateLightWindow).
						if (axis >= 3 && _lwDrag < 0) hookshot::NormalizeActorRot(*actor);
						// raised or lowered by hand: kept there against gravity, and no longer put on the ground (the height slider let
						// the character fall back: the user 2026-11-28 "you still didnt fix the characters dropping when i increase height")
						if (axis == 2) actor->holdHeight = true;
						if (axis < 3) {
							if (_groundRetryId == actor->id) _groundRetryId = -1;
							if (_groundId == actor->id) _groundId = -1;
						}
					});
				if (axis == 3) {
					// Middle-click / double-click on Rotate Z: reset to spawn yaw (or 0 deg if already at spawn yaw)
					rows.back().reset = [actor, spawnZ] {
						const float targetYaw = std::abs(std::remainder(actor->yaw - spawnZ, 360.0F)) < 0.25F ? 0.0F : spawnZ;
						const float delta = std::remainder(targetYaw - actor->yaw, 360.0F);
						if (actor->hasRotQuat) hookshot::ApplyActorRotDelta(*actor, actor->rotBaseYaw, 1, delta);
						actor->yaw = targetYaw;
						// (a quaternion is dropped only when what is left of it is a plain turn: the X and Y readouts at 0 don't say that)
						hookshot::NormalizeActorRot(*actor);
					};
				}
				// Right after Rotate Z (axis 3): add No Collision (noclip) toggle for characters so they can sit on ledges/benches or touch each other smoothly
				if (axis == 3 && !itemActor) {
					LightRow nc;
					nc.label = "NO COLLISION";
					nc.kind = 10;
					nc.enabled = true;
					nc.get = [actor] { return actor->noclip ? 1.0F : 0.0F; };
					nc.set = [actor](float v) {
						actor->noclip = v > 0.5F;
						if (actor->noclip) actor->holdHeight = true;
					};
					nc.reset = [actor] { actor->noclip = false; };
					nc.text = [] { return std::string(); };
					rows.push_back(std::move(nc));
				}
				continue;
			}
			row.kind = cell.click ? 5 : 0;
			row.count = cell.click ? 1 : static_cast<int>(cell.options().size());
			row.enabled = !cell.Lock() && row.count > 0;
			row.wrap = row.count > 2;
			row.get = [index = cell.index] { return index ? static_cast<float>(index()) : 0.0F; };
			row.set = [click = cell.click, select = cell.select](float value) {
				if (click) click();
				else if (select) select(static_cast<int>(value));
			};
			row.reset = cell.reset;
			row.text = [&cell] { return cell.Value(); };
			if (!cell.click && row.count >= 3 && cell.options)
				row.options = cell.options;
			rows.push_back(std::move(row));
			if (cell.label == "Joint Tool" && actor && _sceneJointSel >= 0) {
				auto& joint = actor->joints[_sceneJointSel];
				const bool turn = _sceneJointTool == 1;
				auto& values = turn ? joint.rotation : joint.translation;
				for (int axis = 0; axis < 3; ++axis) {
					const std::string label = std::string(turn ? "ROTATE " : "MOVE ") + static_cast<char>('X' + axis);
					slider(label, 0, turn ? 180.0F : 0.5F, 0, turn ? "°" : " m",
						[&values, axis] { return values[axis]; }, [&values, axis](float value) { values[axis] = value; });
				}
				if (_sceneJointSel >= 17 && _sceneJointSel < 27) {
					const int f = _sceneJointSel - 17;
					LightRow fr;
					fr.label = "OPEN / CLOSED";
					fr.kind = 1;
					fr.get = [actor, f] { return std::clamp((actor->fingerCurl[f] + 0.25F) / 1.25F, 0.0F, 1.0F); };
					fr.set = [actor, f](float t) { actor->fingerCurl[f] = -0.25F + std::clamp(t, 0.0F, 1.0F) * 1.25F; };
					fr.reset = [actor, f] { actor->fingerCurl[f] = 0.0F; };
					fr.text = [actor, f] { return std::format("{:.0f}%", actor->fingerCurl[f] * 100.0F); };
					rows.push_back(std::move(fr));
				}
			}
		}
		return rows;
	}

	int Photomode::SideKind() const
	{
		const auto name = ActiveTabName();
		return name == "Editor" ? 1 : name == "Studio" ? 2 : name == "Time / Weather" ? 3 : name == "Motion" ? 4 : 0;
	}

	void Photomode::DrawLightWindow(ImDrawList* dl, float w, float h)
	{
		const bool editor = ActiveTabName() == "Editor";
		const bool studio = ActiveTabName() == "Studio";
		const bool timeWeather = ActiveTabName() == "Time / Weather";
		const bool motion = ActiveTabName() == "Motion";
		const float g = Gui();
		auto        rows = SidePanelRows();
		if (rows.empty()) return;
		const float fs = 9.0F * g * 1.25F;
		ImFont*     font = ImGui::GetFont();
		const float panelTop = h - 62.0F * g;  // (above the camera strip: tab bar 16 + row 46)
		const float titleH = 26 * g;
		// Editor: the layer chips (Full Frame, Mask 1 ...) under the title; the rows start below them
		const float chipH = editor && !_sideLayout[1].min ? 22 * g : 0.0F;
		const float headH = titleH + chipH;
		float mx, my;
		{
			std::scoped_lock l(_mouseLock);
			mx = _helpOpen ? -1e6F : _mouseX;
			my = _helpOpen ? -1e6F : _mouseY;
		}
		// the window's own place and size (dragged by the title, resized by the corner, folded by the title's button)
		auto& lay = _sideLayout[static_cast<std::size_t>(SideKind())];
		if (_helpOpen) _sideDragMode = 0;
		if (_sideDragMode && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
			_sideDragMode = 0;
			MarkDirty();  // (saved with the other settings)
		}
		const float defaultW = (editor ? 310 : 270) * g;
		if (_sideDragMode == 2) {
			const float left = lay.x >= 0 ? lay.x * w : w - 14 * g - (lay.w > 0 ? lay.w * g : defaultW);
			const float top = (lay.y >= 0 ? lay.y * h : std::max(10 * g, h * 0.08F)) + headH;
			lay.x = left / w;  // the left edge stays where it is while the corner is dragged
			lay.w = (mx + _sideDragX - left) / g;
			lay.hgt = (my + _sideDragY - top) / g;
		}
		const float panelW = lay.w > 0 ? std::clamp(lay.w * g, 200 * g, std::max(200 * g, w - 8 * g)) : defaultW;
		if (lay.w > 0) lay.w = panelW / g;
		if (_sideDragMode == 1) {
			// (a negative place means "the default place": dragged past the left or top edge the window stays at the edge)
			lay.x = std::max(0.0F, (mx - _sideDragX) / w);
			lay.y = std::max(0.0F, (my - _sideDragY) / h);
		}
		const float x0 = lay.x >= 0 ? std::clamp(lay.x * w, 0.0F, std::max(0.0F, w - panelW)) : w - 14 * g - panelW;
		const float y0 = lay.y >= 0 ? std::clamp(lay.y * h, 0.0F, std::max(0.0F, h - titleH)) : std::max(10 * g, h * 0.08F);
		if (lay.x >= 0) lay.x = x0 / w;
		if (lay.y >= 0) lay.y = y0 / h;
		const float x1 = x0 + panelW;
		const bool  folded = lay.min;
		const bool scrollable = editor || studio || timeWeather || motion || lay.hgt > 0 || lay.y >= 0;  // (a moved or resized window scrolls; it never squeezes its rows)
		// room for the rows: down to the camera strip where the window sits above it, else down to the screen's edge
		const float floorY = y0 + headH + 60 * g < panelTop - 22 * g ? panelTop - 22 * g : h - 8 * g;
		float       available = std::max(17 * g, floorY - y0 - headH);
		if (lay.hgt > 0) {
			// Time Controls only has 3 rows, so if Time / Weather was saved at a tiny height, expand it when
			// switching to Weather Effects (unless actively dragging the resize handle) so the sliders aren't hidden.
			// Only a clearly broken height is put back to the default (the old bad value was 81); anything from 120 up is the
			// user's own size and is kept. 120 is an ESTIMATE of "too small to be meant".
			if (timeWeather && _sideDragMode != 2 && lay.hgt < 120.0F) lay.hgt = 0;
			else {
				available = std::clamp(lay.hgt * g, 34 * g, std::max(34 * g, h - 8 * g - y0 - headH));
				lay.hgt = available / g;
			}
		}
		const float rowH = scrollable ? 17 * g : std::min(17 * g, available / static_cast<float>(rows.size()));
		// the section tabs (kind 9): laid out left to right, onto a new line where they don't fit
		const float tabFs = fs * 0.92F, tabPad = 8 * g, tabGap = 3 * g, tabLineH = 22 * g;
		const auto tabLayout = [&](const LightRow& row) {
			std::vector<std::array<float, 3>> out;  // x from the window's left, line, width
			float x = 8 * g;
			int   line = 0;
			for (const auto& t : row.tabs) {
				const float tw = std::min(font->CalcTextSizeA(tabFs, 1e9F, 0, t.c_str()).x + 2 * tabPad, panelW - 16 * g);
				if (x > 8 * g && x + tw > panelW - 8 * g) x = 8 * g, ++line;
				out.push_back({ x, static_cast<float>(line), tw });
				x += tw + tabGap;
			}
			return out;
		};
		const auto height = [&](const LightRow& row) {
			if (row.kind == 9) return (tabLayout(row).empty() ? 1.0F : tabLayout(row).back()[1] + 1.0F) * tabLineH + 8 * g;
			return row.kind == 8 ? 140 * g : row.kind == 7 ? 23 * g : rowH;
		};
		float content = 0;
		for (const auto& row : rows) content += height(row);
		_sideTop = y0 + headH;
		_sideBottom = folded ? _sideTop : _sideTop + std::min(content, available);
		_sideScrollMax = folded || content - available < 1.0F ? 0.0F : content - available;
		_sideScroll = std::clamp(_sideScroll, 0.0F, _sideScrollMax);
		const float y1 = folded ? _sideTop : _sideBottom + 4 * g;
		_lwRect[0] = x0, _lwRect[1] = y0, _lwRect[2] = x1, _lwRect[3] = y1;
		_lwTitle[0] = x0, _lwTitle[1] = y0, _lwTitle[2] = x1, _lwTitle[3] = y0 + titleH;
		if (folded) _lwGrip[0] = _lwGrip[1] = _lwGrip[2] = _lwGrip[3] = 0;
		else _lwGrip[0] = x1 - 13 * g, _lwGrip[1] = y1 - 13 * g, _lwGrip[2] = x1, _lwGrip[3] = y1;
		auto text = [&](const std::string& s, float x, float y, ImU32 c, float size = 0) { dl->AddText(font, size > 0 ? size : fs, { x, y }, c, s.c_str()); };
		auto width = [&](const std::string& s, float size = 0) { return font->CalcTextSizeA(size > 0 ? size : fs, 1e9F, 0, s.c_str()).x; };
		// the window: an angled corner, a thin accent edge
		const ImVec2 poly[5] = { { x0, y0 }, { x1 - 12 * g, y0 }, { x1, y0 + 12 * g }, { x1, y1 }, { x0, y1 } };
		dl->AddConvexPolyFilled(poly, 5, kWinBg);
		dl->AddPolyline(poly, 5, IM_COL32(255, 226, 77, 120), ImDrawFlags_Closed, 1.0F * g);
		// title: a bulb, LIGHTING, and the way back to the camera menu
		const float tY = y0 + 6 * g, big = fs * 1.35F;
		if (!editor && !studio && !timeWeather && !motion) {
			dl->AddCircle({ x0 + 14 * g, tY + big * 0.42F }, 4.5F * g, kAccent, 0, 1.5F * g);
			dl->AddLine({ x0 + 12 * g, tY + big * 0.42F + 6 * g }, { x0 + 16 * g, tY + big * 0.42F + 6 * g }, kAccent, 1.5F * g);
		}
		std::string title = editor ? "EDITOR" : studio ? (_sceneEditing ? "CHARACTER" : "STUDIO") : timeWeather ? "TIME / WEATHER" : motion ? "CAMERA MOTION" : "LIGHTING";
		if (studio && _sceneEditing && _sceneActorSel >= 0 && _sceneActorSel < static_cast<int>(_sceneActors.size()))
			title = hookshot::SceneActorLabel(_sceneActors[_sceneActorSel]);
		const std::string back = "< CAMERA";
		const float       bw = width(back);
		_lwBack[0] = x1 - 18 * g - bw - 4 * g, _lwBack[1] = y0, _lwBack[2] = x1 - 14 * g, _lwBack[3] = y0 + titleH;
		// the fold button, left of "< CAMERA": a bar when open, a box when folded
		_lwMinBtn[0] = _lwBack[0] - 20 * g, _lwMinBtn[1] = y0, _lwMinBtn[2] = _lwBack[0] - 2 * g, _lwMinBtn[3] = y0 + titleH;
		{
			const ImU32 c = InR(_lwMinBtn, mx, my) ? kAccent : kDim;
			const float cx = (_lwMinBtn[0] + _lwMinBtn[2]) * 0.5F, cy = y0 + titleH * 0.5F;
			if (folded) dl->AddRect({ cx - 4.5F * g, cy - 4.5F * g }, { cx + 4.5F * g, cy + 4.5F * g }, c, 0, 0, 1.4F * g);
			else dl->AddLine({ cx - 4.5F * g, cy + 3.5F * g }, { cx + 4.5F * g, cy + 3.5F * g }, c, 1.6F * g);
		}
		dl->PushClipRect({ x0, y0 }, { _lwMinBtn[0] - 2 * g, y0 + titleH }, true);
		text(title, x0 + (editor || studio || timeWeather || motion ? 10 : 24) * g, tY, kAccent, big);
		dl->PopClipRect();
		text(back, x1 - 18 * g - bw, tY + 2 * g, InR(_lwBack, mx, my) ? kAccent : kDim);
		_lwPlus = {};
		_lwChips.clear();
		if (editor) {
			// + right of EDITOR: adds a mask (a small menu of the kinds); greyed at 4 masks
			const float px = x0 + 10 * g + width(title, big) + 9 * g, py = y0 + 5 * g, ps = titleH - 10 * g;
			_lwPlus = { px, py, px + ps, py + ps };
			const bool full = _editorMasks.size() >= kMaxEditorMasks;
			const ImU32 c = full ? kDim : _maskAddMenu || InR(_lwPlus.data(), mx, my) ? kAccent : kValue;
			dl->AddRect({ px, py }, { px + ps, py + ps }, c, 3 * g, 0, 1.3F * g);
			const float cx = px + ps * 0.5F, cy = py + ps * 0.5F, arm = ps * 0.28F;
			dl->AddLine({ cx - arm, cy }, { cx + arm, cy }, c, 1.6F * g);
			dl->AddLine({ cx, cy - arm }, { cx, cy + arm }, c, 1.6F * g);
		}
		if (folded) {
			_maskAddMenu = false;
			_lwRows.clear();
			_lwHover = -1;
			return;
		}
		dl->AddLine({ x0 + 8 * g, y0 + titleH - 2 * g }, { x1 - 8 * g, y0 + titleH - 2 * g }, IM_COL32(255, 255, 255, 34), 1.0F * g);
		if (editor) {
			// the layer chips: the full-frame edit, then each mask; the picked one is filled
			const float cfs = fs * 0.92F, cy0 = y0 + titleH + 2 * g, cy1 = y0 + headH - 3 * g;
			std::vector<std::string> labels{ "FULL FRAME" };
			for (std::size_t m = 0; m < _editorMasks.size(); ++m) {
				const int t = _editorMasks[m].type;
				labels.push_back(std::format("{} {}", m + 1, t == 0 ? "RADIAL" : t == 1 ? "LINEAR" : "SUBJECT"));
			}
			float total = 0;
			for (const auto& l : labels) total += width(l, cfs) + 14 * g + 4 * g;
			if (total > panelW - 16 * g) {  // (too narrow for the names: numbers only)
				for (std::size_t m = 1; m < labels.size(); ++m) labels[m] = std::to_string(m);
				labels[0] = "FULL";
			}
			float cx = x0 + 8 * g;
			for (std::size_t k = 0; k < labels.size(); ++k) {
				const int   layer = static_cast<int>(k) - 1;
				const float cw = width(labels[k], cfs) + 14 * g;
				const std::array<float, 5> rc{ cx, cy0, cx + cw, cy1, static_cast<float>(layer) };
				const bool picked = layer == _editorMaskTab;
				const bool off = layer >= 0 && !_editorMasks[static_cast<std::size_t>(layer)].enabled;
				const bool hov = mx >= rc[0] && mx < rc[2] && my >= rc[1] && my < rc[3];
				if (picked) dl->AddRectFilled({ rc[0], rc[1] }, { rc[2], rc[3] }, kAccent, 3 * g);
				else dl->AddRect({ rc[0], rc[1] }, { rc[2], rc[3] }, hov ? kAccent : IM_COL32(255, 255, 255, 70), 3 * g, 0, 1.0F * g);
				text(labels[k], cx + 7 * g, (cy0 + cy1) * 0.5F - cfs * 0.55F,
					picked ? IM_COL32(20, 20, 24, 255) : off ? kDim : hov ? kAccent : kLabel, cfs);
				_lwChips.push_back(rc);
				cx += cw + 4 * g;
			}
		}

		_lwRows.assign(rows.size(), {});
		_lwTabRects.clear();
		_lwHover = -1;
		const float vx0 = x0 + (editor ? 140 : 112) * g, vx1 = x1 - (_sideScrollMax > 0 ? 16 : 10) * g;
		const float arrowW = 30 * g;
		float rowY = _sideTop - _sideScroll;
		dl->PushClipRect({ x0, _sideTop }, { x1, _sideBottom }, true);
		for (std::size_t i = 0; i < rows.size(); ++i) {
			auto&       r = rows[i];
			const float ry0 = rowY, ry1 = (rowY += height(r)), cy = (ry0 + ry1) * 0.5F;
			_lwRows[i] = { x0, ry0, x1, ry1, vx0, vx1 };
			if (ry1 <= _sideTop || ry0 >= _sideBottom) continue;
			const bool hov = mx >= x0 && mx < x1 && my >= std::max(ry0, _sideTop) && my < std::min(ry1, _sideBottom);
			if (hov) _lwHover = static_cast<int>(i);
			if (r.kind == 9) {  // the section tabs: the open one filled and joined to the line under the strip
				const auto  places = tabLayout(r);
				const int   open = static_cast<int>(r.get() + 0.5F);
				const float baseY = ry1 - 4 * g;
				dl->AddLine({ x0 + 6 * g, baseY }, { x1 - 6 * g, baseY }, IM_COL32(255, 226, 77, 110), 1.0F * g);
				for (std::size_t k = 0; k < places.size(); ++k) {
					const float tx0 = x0 + places[k][0], tx1 = tx0 + places[k][2];
					const float ty0 = ry0 + 3 * g + places[k][1] * tabLineH, ty1 = ty0 + tabLineH - 2 * g;
					const bool  picked = static_cast<int>(k) == open;
					const bool  over = mx >= tx0 && mx < tx1 && my >= ty0 && my < ty1 && my >= _sideTop && my < _sideBottom;
					// (joined to the line under the strip only from the last line of tabs: from an upper line it covered the tabs
					// below it, the user 2026-11-27 "this menu is broken")
					const bool lastLine = places[k][1] >= places.back()[1];
					if (picked) dl->AddRectFilled({ tx0, ty0 }, { tx1, lastLine ? std::max(ty1, baseY) : ty1 }, kAccent, 4 * g, ImDrawFlags_RoundCornersTop);
					else {
						dl->AddRectFilled({ tx0, ty0 }, { tx1, ty1 }, over ? IM_COL32(255, 226, 77, 40) : IM_COL32(255, 255, 255, 14), 4 * g, ImDrawFlags_RoundCornersTop);
						dl->AddRect({ tx0, ty0 }, { tx1, ty1 }, over ? kAccent : IM_COL32(255, 255, 255, 60), 4 * g, ImDrawFlags_RoundCornersTop, 1.0F * g);
					}
					dl->PushClipRect({ tx0 + 3 * g, ty0 }, { tx1 - 3 * g, ty1 }, true);
					const float tw = width(r.tabs[k], tabFs);
					text(r.tabs[k], std::max(tx0 + tabPad, (tx0 + tx1 - tw) * 0.5F), (ty0 + ty1) * 0.5F - tabFs * 0.55F,
						picked ? IM_COL32(20, 20, 24, 255) : over ? kAccent : kLabel, tabFs);
					dl->PopClipRect();
					_lwTabRects.push_back({ tx0, ty0, tx1, ty1, static_cast<float>(k) });
				}
				continue;
			}
			if (r.kind == 7 && r.count == 1 && r.get) {  // a section heading that folds (Editor): arrow down = open, right = shut
				const bool open = r.get() > 0.5F;
				if (hov) dl->AddRectFilled({ x0 + 2 * g, ry0 + 1 }, { x1 - 2 * g, ry1 - 1 }, IM_COL32(255, 226, 77, 22));
				const float ax = x0 + 14 * g, ay = cy, a = 3.6F * g;
				if (open) dl->AddTriangleFilled({ ax - a, ay - a * 0.6F }, { ax + a, ay - a * 0.6F }, { ax, ay + a * 0.8F }, kAccent);
				else dl->AddTriangleFilled({ ax - a * 0.6F, ay - a }, { ax - a * 0.6F, ay + a }, { ax + a * 0.8F, ay }, kAccent);
				text(r.label, x0 + 24 * g, cy - fs * 0.55F, open ? kAccent : kLabel);
				dl->AddLine({ x0 + 10 * g, ry1 - g }, { vx1, ry1 - g }, IM_COL32(255, 255, 255, 45));
				continue;
			}
			if (r.kind == 7) {
				text(r.label, x0 + 10 * g, cy - fs * 0.55F, kAccent);
				dl->AddLine({ x0 + 10 * g, ry1 - g }, { vx1, ry1 - g }, IM_COL32(255, 255, 255, 45));
				continue;
			}
			if (r.kind == 8) {
				const float left = x0 + 14 * g, top = ry0 + 8 * g, bottom = ry1 - 8 * g;
				_lwRows[i][4] = left;
				dl->AddRectFilled({ left, top }, { vx1, bottom }, IM_COL32(14, 14, 18, 235));
				for (int n = 0; n <= 4; ++n) {
					const float t = n / 4.0F;
					const float x = std::lerp(left, vx1, t), y = std::lerp(top, bottom, t);
					dl->AddLine({ x, top }, { x, bottom }, IM_COL32(255, 255, 255, 45));
					dl->AddLine({ left, y }, { vx1, y }, IM_COL32(255, 255, 255, 45));
				}
				dl->AddLine({ left, bottom }, { vx1, top }, kDim);
				ImVec2 curve[65];
				for (int n = 0; n <= 64; ++n) {
					const float t = n / 64.0F;
					curve[n] = { std::lerp(left, vx1, t), std::lerp(bottom, top, std::clamp(film::PointCurve(EditAdj().pointCurve, t), 0.0F, 1.0F)) };
				}
				dl->AddPolyline(curve, 65, kAccent, 0, 1.4F * g);
				for (const auto& point : EditAdj().pointCurve)
					dl->AddCircleFilled({ std::lerp(left, vx1, point.x / float(film::kCurveUnits)),
						std::lerp(bottom, top, point.y / float(film::kCurveUnits)) }, 3.6F * g, kValue);
				continue;
			}
			const bool sel = static_cast<int>(i) == _lwSel;
			if (r.enabled && (hov || sel || _lwDrag == static_cast<int>(i))) dl->AddRectFilled({ x0 + 2 * g, ry0 + 1 }, { x1 - 2 * g, ry1 - 1 }, IM_COL32(255, 226, 77, hov ? 34 : 20));
			if (sel) dl->AddRectFilled({ x0 + 2 * g, ry0 + 2 }, { x0 + 4 * g, ry1 - 2 }, kAccent);
			const ImU32 lc = r.enabled ? kLabel : kDim, vc = r.enabled ? kValue : kDim;
			const std::string v = r.text ? r.text() : std::string();
			// long names (the user 2026-11-29: "names cut off in menus"): a lone button moves to the right edge to give the name room,
			// and a name that still doesn't fit is drawn smaller (down to 70 %)
			float labelRight = vx0, buttonCx = (vx0 + vx1) * 0.5F, labelSize = fs;
			{
				const float lx = x0 + 10 * g;
				if (r.kind == 5 && r.text2.empty() && (width(r.label) > vx0 - lx - 4 * g || v.starts_with("+ "))) {  // (+ Add buttons always at the right edge: the user 2026-11-29)
					const float bw = width(v) + 20 * g;
					buttonCx = vx1 - bw * 0.5F;
					labelRight = vx1 - bw - 6 * g;
				}
				const float avail = labelRight - lx - 3 * g, lw = width(r.label);
				if (lw > avail && lw > 0) labelSize = std::max(fs * 0.7F, fs * avail / lw);
			}
			dl->PushClipRect({ x0, ry0 }, { labelRight, ry1 }, true);
			text(r.label, x0 + 10 * g, cy - labelSize * 0.55F, lc, labelSize);
			dl->PopClipRect();
			if (r.kind == 0 || r.kind == 6) {  // arrows either side, the value in the middle
				const float ah = 4 * g, cx = (vx0 + vx1) * 0.5F;
				const bool  inMid = hov && mx >= vx0 + arrowW && mx <= vx1 - arrowW;
				dl->AddTriangleFilled({ vx0 + 2 * g, cy }, { vx0 + 2 * g + ah * 1.6F, cy - ah }, { vx0 + 2 * g + ah * 1.6F, cy + ah }, r.enabled ? (hov && mx < vx0 + arrowW ? kAccent : kLabel) : kDim);
				dl->AddTriangleFilled({ vx1 - 2 * g, cy }, { vx1 - 2 * g - ah * 1.6F, cy + ah }, { vx1 - 2 * g - ah * 1.6F, cy - ah }, r.enabled ? (hov && mx > vx1 - arrowW ? kAccent : kLabel) : kDim);
				if (r.kind == 6 && r.enabled) {  // the button in the middle
					const float tw = width(v);
					dl->AddRect({ cx - tw * 0.5F - 8 * g, cy - fs * 0.62F }, { cx + tw * 0.5F + 8 * g, cy + fs * 0.62F }, inMid ? kAccent : IM_COL32(255, 255, 255, 90), 2 * g, 0, 1.0F * g);
				}
				dl->PushClipRect({ vx0 + 14 * g, ry0 }, { vx1 - 14 * g, ry1 }, true);
				text(v, std::max(vx0 + 14 * g, cx - width(v) * 0.5F), cy - fs * 0.55F, r.kind == 6 && inMid ? kAccent : vc);
				dl->PopClipRect();
				if (r.options && r.enabled) {  // a drop-down: a frame round the value and a mark, so it reads as something to click
					const float bx0 = vx0 + arrowW, bx1 = vx1 - arrowW;
					dl->AddRect({ bx0, ry0 + 2 * g }, { bx1, ry1 - 2 * g }, inMid ? kAccent : IM_COL32(255, 255, 255, 60), 2 * g, 0, 1.0F * g);
					const float tx = bx1 - 7 * g;
					dl->AddTriangleFilled({ tx - 3 * g, cy - 1.5F * g }, { tx + 3 * g, cy - 1.5F * g }, { tx, cy + 2.5F * g }, inMid ? kAccent : kLabel);
				}
			} else if (r.kind == 10) {  // a checkbox: a box (ticked or not), then the optional text beside it
				const float bs = fs * 0.95F, bx = vx0 + 6 * g, on = r.get() > 0.5F;
				const bool  hb = hov && r.enabled && mx >= vx0;
				dl->AddRect({ bx, cy - bs * 0.5F }, { bx + bs, cy + bs * 0.5F }, hb ? kAccent : (r.enabled ? kLabel : kDim), 2 * g, 0, 1.5F * g);
				if (on) {
					dl->AddRectFilled({ bx + 2.5F * g, cy - bs * 0.5F + 2.5F * g }, { bx + bs - 2.5F * g, cy + bs * 0.5F - 2.5F * g }, r.enabled ? kAccent : kDim, 1.5F * g);
					const ImVec2 tick[3]{ { bx + bs * 0.24F, cy + bs * 0.02F }, { bx + bs * 0.43F, cy + bs * 0.22F }, { bx + bs * 0.78F, cy - bs * 0.22F } };
					dl->AddPolyline(tick, 3, IM_COL32(20, 20, 20, 255), 0, 2.0F * g);
				}
				dl->PushClipRect({ bx + bs, ry0 }, { vx1, ry1 }, true);
				text(v, bx + bs + 8 * g, cy - fs * 0.55F, hb ? kAccent : vc);
				dl->PopClipRect();
			} else if (r.kind == 5) {  // one or two side-by-side buttons
				if (!r.text2.empty() && r.click2) {
					const float mid = (vx0 + vx1) * 0.5F;
					const float tw1 = width(v), cx1 = (vx0 + mid - 2 * g) * 0.5F;
					const float tw2 = width(r.text2), cx2 = (mid + 2 * g + vx1) * 0.5F;
					const bool hb1 = hov && r.enabled && mx < mid;
					const bool hb2 = hov && r.enabled && mx >= mid;
					dl->AddRect({ vx0, cy - fs * 0.62F }, { mid - 2 * g, cy + fs * 0.62F }, hb1 ? kAccent : IM_COL32(255, 255, 255, r.enabled ? 90 : 30), 2 * g, 0, 1.0F * g);
					text(v, cx1 - tw1 * 0.5F, cy - fs * 0.55F, hb1 ? kAccent : vc);
					dl->AddRect({ mid + 2 * g, cy - fs * 0.62F }, { vx1, cy + fs * 0.62F }, hb2 ? IM_COL32(255, 110, 110, 255) : IM_COL32(255, 255, 255, r.enabled ? 90 : 30), 2 * g, 0, 1.0F * g);
					text(r.text2, cx2 - tw2 * 0.5F, cy - fs * 0.55F, hb2 ? IM_COL32(255, 110, 110, 255) : vc);
				} else {
					const float tw = width(v), cx = buttonCx;
					const bool  hb = hov && r.enabled;
					dl->AddRect({ cx - tw * 0.5F - 10 * g, cy - fs * 0.62F }, { cx + tw * 0.5F + 10 * g, cy + fs * 0.62F }, hb ? kAccent : IM_COL32(255, 255, 255, r.enabled ? 90 : 30), 2 * g, 0, 1.0F * g);
					text(v, cx - tw * 0.5F, cy - fs * 0.55F, hb ? kAccent : vc);
				}
			} else {  // a slider: the number, then the bar
				const float nx = vx0 + (studio ? 52 : 40) * g, hh = (r.kind == 1 ? 2.0F : 4.0F) * g, by0 = cy - hh, by1 = cy + hh;
				_lwRows[i][4] = nx;
				dl->PushClipRect({ vx0, ry0 }, { nx - 3 * g, ry1 }, true);
				text(v, vx0, cy - fs * 0.55F, vc);
				dl->PopClipRect();
				const float t = std::clamp(r.get(), 0.0F, 1.0F), xv = nx + (vx1 - nx) * t;
				const int   a = r.enabled ? 255 : 90;
				if (r.kind == 1) {
					dl->AddRectFilled({ nx, by0 }, { vx1, by1 }, kTrack);
					dl->AddRectFilled({ nx, by0 }, { xv, by1 }, r.enabled ? kAccent : kDim);
				} else if (r.kind == 2) {  // the hues
					for (int k = 0; k < 6; ++k) {
						const float a0 = nx + (vx1 - nx) * static_cast<float>(k) / 6.0F, a1 = nx + (vx1 - nx) * static_cast<float>(k + 1) / 6.0F;
						const ImU32 c0 = HueCol(static_cast<float>(k) / 6.0F, a), c1 = HueCol(static_cast<float>(k + 1) / 6.0F, a);
						dl->AddRectFilledMultiColor({ a0, by0 }, { a1, by1 }, c0, c1, c1, c0);
					}
				} else if (r.kind == 3) {  // white to the light's hue
					const float hue = _wlSel >= 0 && _wlSel < static_cast<int>(_wl.size()) ? _wl[static_cast<std::size_t>(_wlSel)].look.hue / 360.0F : 0.0F;
					const ImU32 c1 = HueCol(hue, a);
					dl->AddRectFilledMultiColor({ nx, by0 }, { vx1, by1 }, IM_COL32(255, 255, 255, a), c1, c1, IM_COL32(255, 255, 255, a));
				} else {  // warm to cold
					const ImU32 st[4] = { IM_COL32(255, 120, 20, a), IM_COL32(255, 190, 120, a), IM_COL32(255, 245, 235, a), IM_COL32(190, 210, 255, a) };
					const float at[4] = { 0, (3000 - kKMin) / (kKMax - kKMin), (5600 - kKMin) / (kKMax - kKMin), 1 };
					for (int k = 0; k < 3; ++k) {
						const float a0 = nx + (vx1 - nx) * at[k], a1 = nx + (vx1 - nx) * at[k + 1];
						dl->AddRectFilledMultiColor({ a0, by0 }, { a1, by1 }, st[k], st[k + 1], st[k + 1], st[k]);
					}
				}
				if (r.kind >= 2) {  // a marker over the colour bar
					dl->AddTriangleFilled({ xv, by0 + 1 * g }, { xv + 3.5F * g, by0 - 4 * g }, { xv - 3.5F * g, by0 - 4 * g }, r.enabled ? kValue : kDim);
					dl->AddTriangleFilled({ xv, by1 - 1 * g }, { xv - 3.5F * g, by1 + 4 * g }, { xv + 3.5F * g, by1 + 4 * g }, r.enabled ? kValue : kDim);
				} else if (r.enabled) dl->AddCircleFilled({ xv, cy }, 3.5F * g, kValue);
			}
		}
		dl->PopClipRect();
		if (_sideScrollMax > 0) {
			const float thumb = available * available / content;
			const float y = _sideTop + (available - thumb) * _sideScroll / _sideScrollMax;
			dl->AddRectFilled({ x1 - 7 * g, _sideTop }, { x1 - 4 * g, _sideBottom }, kTrack);
			dl->AddRectFilled({ x1 - 7 * g, y }, { x1 - 4 * g, y + thumb }, kAccent);
		}
		{  // the resize corner
			const ImU32 c = _sideDragMode == 2 || InR(_lwGrip, mx, my) ? kAccent : IM_COL32(255, 255, 255, 90);
			for (int k = 1; k <= 3; ++k)
				dl->AddLine({ x1 - 3.5F * k * g, y1 - 1.5F * g }, { x1 - 1.5F * g, y1 - 3.5F * k * g }, c, 1.0F * g);
		}
		if (editor && _maskAddMenu) {
			static constexpr std::array kinds{ "Radial", "Linear Gradient", "Subject (Depth)", "Vignette" };
			const float ih = 19 * g, mw = 150 * g;
			const float mx0 = std::min(_lwPlus[0], x1 - mw - 4 * g), my0 = _lwPlus[3] + 3 * g;
			_maskMenuRect = { mx0, my0, mx0 + mw, my0 + ih * kinds.size() + 4 * g };
			dl->AddRectFilled({ _maskMenuRect[0], _maskMenuRect[1] }, { _maskMenuRect[2], _maskMenuRect[3] }, IM_COL32(18, 18, 22, 250), 3 * g);
			dl->AddRect({ _maskMenuRect[0], _maskMenuRect[1] }, { _maskMenuRect[2], _maskMenuRect[3] }, IM_COL32(255, 226, 77, 140), 3 * g, 0, 1.0F * g);
			const bool full = _editorMasks.size() >= kMaxEditorMasks;
			for (std::size_t k = 0; k < kinds.size(); ++k) {
				const float iy = my0 + 2 * g + ih * k;
				const bool  oh = !full && mx >= mx0 && mx < mx0 + mw && my >= iy && my < iy + ih;
				if (oh) dl->AddRectFilled({ mx0 + g, iy }, { mx0 + mw - g, iy + ih }, IM_COL32(255, 226, 77, 40));
				text(std::string("+ ") + kinds[k], mx0 + 8 * g, iy + ih * 0.5F - fs * 0.55F, full ? kDim : oh ? kAccent : kValue);
			}
			if (full) text("Up to 4 masks", mx0 + 8 * g, _maskMenuRect[3] + 3 * g, IM_COL32(242, 92, 92, 255));
		}
		if (editor) {
			dl->PushClipRect({ x0, y1 }, { x1, y1 + 24 * g }, true);
			text("Scroll for more  /  Double-click a slider to reset", x0 + 10 * g, y1 + 4 * g, kDim);
			dl->PopClipRect();
		}
		else if (studio) {
			const auto& notice = _tabs[_activeTab].notice;
			if (notice) {
				dl->AddRectFilled({ x0, y1 }, { x1, y1 + 17 * g }, kWinBg);
				text(notice(), x0 + 10 * g, y1 + 3 * g, kLabel);
			}
		}
		else if (motion) {
			dl->AddRectFilled({ x0, y1 }, { x1, y1 + 17 * g }, kWinBg);
			text("Click time number to type   Esc / Space: stop", x0 + 10 * g, y1 + 3 * g, kLabel);
		}
		else if (timeWeather) {}  // (the light hints below showed under Time / Weather too: the user 2026-11-27)
		else if (!WorldLightsOn()) text("Lights need the game's camera (adapter)", x0 + 10 * g, y1 + 4 * g, IM_COL32(242, 92, 92, 255));
		else if (_wl.empty()) text("ADD LIGHT puts one by the focus point", x0 + 10 * g, y1 + 4 * g, kDim);
		else text("drag lights  \xC2\xB7  double-click slider to reset  \xC2\xB7  Shift: fine", x0 + 10 * g, y1 + 4 * g, kDim);
		// Draw the open drop-down list LAST so it always renders cleanly above the panel footer & instructions
		if (_lwList >= 0) {
			const auto li = static_cast<std::size_t>(_lwList);
			if (li >= rows.size() || rows[li].label != _lwListLabel || !rows[li].options || !rows[li].enabled) _lwList = -1;
			else {
				const auto options = rows[li].options();
				const int count = static_cast<int>(options.size()), current = static_cast<int>(std::lround(rows[li].get()));
				const float rh = 15 * g;
				const int shown = std::min(count, 16);
				const float lh = shown * rh + 4 * g;
				float ly0 = _lwRows[li][3];
				if (ly0 + lh > h - 4 * g) ly0 = std::max(4 * g, _lwRows[li][1] - lh);
				const float lx0 = x0 + 6 * g, lx1 = x1 - 6 * g;
				_lwListShown = shown, _lwListRowH = rh;
				_lwListScroll = std::clamp(_lwListScroll, 0, std::max(0, count - shown));
				_lwListRect = { lx0, ly0, lx1, ly0 + lh };
				dl->AddRectFilled({ lx0, ly0 }, { lx1, ly0 + lh }, IM_COL32(16, 16, 20, 248), 2 * g);
				dl->AddRect({ lx0, ly0 }, { lx1, ly0 + lh }, kAccent, 2 * g, 0, 1.0F * g);
				dl->PushClipRect({ lx0, ly0 }, { lx1 - 8 * g, ly0 + lh }, true);
				for (int k = 0; k < shown; ++k) {
					const int o = _lwListScroll + k;
					const float oy = ly0 + 2 * g + k * rh;
					const auto& opt = options[static_cast<std::size_t>(o)];
					if (opt.starts_with("--- ")) {
						std::string hdr = opt.substr(4);
						if (hdr.size() >= 4 && hdr.ends_with(" ---")) hdr.resize(hdr.size() - 4);
						dl->AddLine({ lx0 + 6 * g, oy + 2 * g }, { lx1 - 10 * g, oy + 2 * g }, IM_COL32(255, 226, 77, 55), 1.0F);
						text(hdr, lx0 + 8 * g, oy + rh * 0.5F - fs * 0.50F, IM_COL32(255, 226, 77, 200));
						continue;
					}
					const bool oh = mx >= lx0 && mx < lx1 && my >= oy && my < oy + rh;
					if (oh) dl->AddRectFilled({ lx0 + g, oy }, { lx1 - g, oy + rh }, IM_COL32(255, 226, 77, 40));
					text(opt, lx0 + 8 * g, oy + rh * 0.5F - fs * 0.55F, o == current ? kAccent : oh ? kValue : kLabel);
				}
				dl->PopClipRect();
				if (count > shown) {
					const float track = lh - 4 * g, thumb = track * shown / count;
					const float ty = ly0 + 2 * g + (track - thumb) * _lwListScroll / static_cast<float>(count - shown);
					dl->AddRectFilled({ lx1 - 6 * g, ly0 + 2 * g }, { lx1 - 3 * g, ly0 + lh - 2 * g }, kTrack);
					dl->AddRectFilled({ lx1 - 6 * g, ty }, { lx1 - 3 * g, ty + thumb }, kAccent);
				}
			}
		}
	}

	namespace
	{
		// true once Shift (fine adjust) was used in the side-panel slider drag in progress: see UpdateLightWindow
		bool g_lwDragFine = false;
	}

	bool Photomode::LightWindowMouse(const MouseEvent& event, float mx, float my)
	{
		const int lastRow = _lwClickRow;
		_lwClickRow = -1;
		if (_lwList >= 0) {  // an open drop-down list takes the mouse: wheel scrolls it, a click picks or closes it
			const bool inside = mx >= _lwListRect[0] && mx < _lwListRect[2] && my >= _lwListRect[1] && my < _lwListRect[3];
			if (event.type == MouseEv::Wheel) {
				_lwListScroll += event.wheel > 0 ? -3 : 3;
				if (_lwListScroll < 0) _lwListScroll = 0;
				return true;
			}
			if (event.type == MouseEv::LeftDown || event.type == MouseEv::MiddleDown || event.type == MouseEv::RightDown) {
				if (inside && event.type == MouseEv::LeftDown && _lwListRowH > 0) {
					auto rows = SidePanelRows();
					const auto li = static_cast<std::size_t>(_lwList);
					if (li < rows.size() && rows[li].label == _lwListLabel && rows[li].enabled) {
						const int pick = _lwListScroll + static_cast<int>((my - _lwListRect[1] - 2 * Gui()) / _lwListRowH);
						if (pick >= 0 && pick < rows[li].count && pick < _lwListScroll + _lwListShown) {
							const auto opts = rows[li].options ? rows[li].options() : std::vector<std::string>{};
							if (pick < static_cast<int>(opts.size()) && opts[static_cast<std::size_t>(pick)].starts_with("--- "))
								return true;  // clicking a section separator keeps the dropdown open
							rows[li].set(static_cast<float>(pick));
						}
					}
				}
				_lwList = -1;
				return true;
			}
			if (inside) return true;
		}
		if (_maskAddMenu && ActiveTabName() == "Editor") {  // the add-mask menu takes the next click
			const bool inside = InR(_maskMenuRect.data(), mx, my);
			if (event.type == MouseEv::Wheel && inside) return true;
			if (event.type == MouseEv::LeftDown || event.type == MouseEv::MiddleDown || event.type == MouseEv::RightDown) {
				_maskAddMenu = false;
				if (inside && event.type == MouseEv::LeftDown) {
					const float ih = 19 * Gui();
					const int pick = static_cast<int>((my - _maskMenuRect[1] - 2 * Gui()) / ih);
					EditorMask mk;
					if (pick == 0) { mk.type = 0; mk.startX = 0.50F; mk.startY = 0.50F; mk.endX = 0.70F; mk.endY = 0.70F; mk.feather = 0.45F; AddEditorMask(mk); }
					else if (pick == 1) { mk.type = 1; mk.startX = 0.50F; mk.startY = 0.25F; mk.endX = 0.50F; mk.endY = 0.75F; mk.feather = 0.45F; AddEditorMask(mk); }
					else if (pick == 2) AddEditorMask(SubjectMask());
					else if (pick == 3) AddEditorMask(VignetteMask());
					return true;
				}
				if (InR(_lwPlus.data(), mx, my)) return true;  // (a second click on + just closes it)
			}
		}
		if (!InR(_lwRect, mx, my)) {
			if (event.type == MouseEv::LeftDown) {
				_timeTyping.store(false, std::memory_order_relaxed);
				_durTyping.store(false, std::memory_order_relaxed);
			}
			return false;
		}
		if (event.type == MouseEv::LeftDown && InR(_lwBack, mx, my)) {
			SetActiveTab(0);
			return true;
		}
		if (event.type == MouseEv::LeftDown) {
			auto& lay = _sideLayout[static_cast<std::size_t>(SideKind())];
			if (InR(_lwPlus.data(), mx, my)) {  // + : the add-mask menu
				_maskAddMenu = !_maskAddMenu;
				_lwDrag = -1;
				return true;
			}
			for (const auto& c : _lwChips)
				if (mx >= c[0] && mx < c[2] && my >= c[1] && my < c[3]) {  // a layer chip: edit that layer
					_editorMaskTab = static_cast<int>(c[4]);
					_sideScroll = 0;
					_maskDragMode = 0;
					_lwDrag = -1;
					_lwSel = -1;
					MarkDirty();
					return true;
				}
			if (InR(_lwMinBtn, mx, my)) {  // fold to the title bar / open again
				lay.min = !lay.min;
				_lwDrag = -1;
				MarkDirty();
				return true;
			}
			if (InR(_lwGrip, mx, my)) {  // the corner: resize
				_sideDragMode = 2;
				_sideDragX = _lwRect[2] - mx;
				_sideDragY = _sideBottom - my;
				_lwDrag = -1;
				return true;
			}
			if (InR(_lwTitle, mx, my)) {  // the title: move; a double-click puts the window back where and how it started
				if (event.time - _sideTitleClick <= GetDoubleClickTime()) {
					lay = {};
					_sideTitleClick = 0;
					MarkDirty();
				} else {
					_sideTitleClick = event.time;
					_sideDragMode = 1;
					_sideDragX = mx - _lwRect[0];
					_sideDragY = my - _lwRect[1];
				}
				_lwDrag = -1;
				return true;
			}
		}
		if (event.type == MouseEv::Wheel && _sideScrollMax > 0 &&
			(ActiveTabName() == "Editor" || !(GetAsyncKeyState(VK_SHIFT) & 0x8000))) {
			if (_lwDrag < 0) _sideScroll = std::clamp(_sideScroll + (event.wheel > 0 ? -51 : 51) * Gui(), 0.0F, _sideScrollMax);
			return true;
		}
		if (my < _sideTop || my >= _sideBottom) return true;
		auto rows = SidePanelRows();
		int  hit = -1;
		for (std::size_t i = 0; i < _lwRows.size() && i < rows.size(); ++i)
			if (mx >= _lwRows[i][0] && mx < _lwRows[i][2] && my >= _lwRows[i][1] && my < _lwRows[i][3]) hit = static_cast<int>(i);
		if (hit < 0) return true;
		_lwSel = hit;
		auto&       r = rows[static_cast<std::size_t>(hit)];
		const auto  rr = _lwRows[static_cast<std::size_t>(hit)];
		const float arrowW = 30 * Gui();
		if (!r.enabled) return true;
		if (r.kind == 9) {  // the section tabs: a click opens that section
			if (event.type == MouseEv::LeftDown)
				for (const auto& t : _lwTabRects)
					if (mx >= t[0] && mx < t[2] && my >= t[1] && my < t[3]) {
						r.set(t[4]);
						break;
					}
			if (event.type == MouseEv::Wheel) LightRowStep(r, event.wheel > 0 ? -1 : 1);
			return true;
		}
		if (r.kind == 7) {  // a heading: a click folds / unfolds its section (Editor)
			if (event.type == MouseEv::LeftDown && r.set) {
				_lwDrag = -1;
				r.set(0);
			}
			return true;
		}
		if (event.type == MouseEv::Wheel) {
			LightRowStep(r, event.wheel > 0 ? 1 : -1);
		} else if (event.type == MouseEv::MiddleDown) {
			if (r.reset) {
				_lwDrag = -1;
				r.reset();
				return true;
			}
		} else if (event.type == MouseEv::LeftDown) {
			const float tolerance = 8 * Gui();
			const bool isDoubleClick = r.reset && lastRow == hit && _lwClickLight == _wlSel && event.time >= _lwClickTime &&
				event.time - _lwClickTime <= GetDoubleClickTime() &&
				std::abs(mx - _lwClickX) <= tolerance && std::abs(my - _lwClickY) <= tolerance;
			if (r.kind == 8) {
				EditCurvePoint(event, mx, my, hit);
			}
			else if (r.kind == 5) {
				if (!r.text2.empty() && r.click2 && mx >= (rr[4] + rr[5]) * 0.5F) r.click2();
				else r.set(0);
			}
			else if (r.kind == 10) {
				if (r.enabled) LightRowStep(r, 1);  // a click on the box or its text ticks / unticks it
			}
			else if (r.kind == 0 || r.kind == 6) {
				if (mx < rr[4]) {
					if (isDoubleClick) {
						_lwDrag = -1;
						r.reset();
						return true;
					}
					_lwClickRow = hit;
					_lwClickLight = _wlSel;
					_lwClickTime = event.time;
					_lwClickX = mx;
					_lwClickY = my;
				} else if (mx < rr[4] + arrowW) LightRowStep(r, -1);
				else if (mx > rr[5] - arrowW) LightRowStep(r, 1);
				else if (r.kind == 6) r.set(-1);
				else if (r.options) {  // the whole list, opened at the current choice
					_lwList = hit, _lwListLabel = r.label;
					_lwListScroll = std::max(0, static_cast<int>(std::lround(r.get())) - 6);
				}
				else if (r.count == 2) r.set(r.get() > 0.5F ? 0.0F : 1.0F);  // a click on On / Off flips it (the user 2026-11-29)
				else LightRowStep(r, 1);
			} else {
				if (r.label == "DAY TIME" && mx < rr[4] - 4 * Gui()) {
					// Clicking directly on the displayed time (e.g. 16:03) lets you type a new hour inline + Enter!
					std::scoped_lock l(_timeTypeLock);
					_timeTypeStr.clear();
					_timeTyping.store(true, std::memory_order_relaxed);
					_durTyping.store(false, std::memory_order_relaxed);
					Notify("Type hour (0-23) and press Enter (Esc to cancel)");
					return true;
				}
				if (ActiveTabName() == "Motion" && mx < rr[4] - 4 * Gui()) {
					int target = -99;
					if (r.label == "DURATION") target = -1;
					else if (r.label == "START DELAY") target = -2;
					else if (r.label.size() == 6 && r.label.substr(1, 4) == " -> " && r.label[0] >= 'A' && r.label[0] <= 'G')
						target = r.label[0] - 'A';
					else if (r.label.size() == 9 && r.label.starts_with("Z: ") && r.label.substr(4, 4) == " -> " && r.label[3] >= 'A' && r.label[3] <= 'G')
						target = 10 + (r.label[3] - 'A');
					else if (r.label.size() == 9 && r.label.starts_with("F: ") && r.label.substr(4, 4) == " -> " && r.label[3] >= 'A' && r.label[3] <= 'G')
						target = 20 + (r.label[3] - 'A');
					if (target != -99) {
						std::scoped_lock l(_durTypeLock);
						_durTypeStr.clear();
						_durTypeTarget = target;
						_durTyping.store(true, std::memory_order_relaxed);
						_timeTyping.store(false, std::memory_order_relaxed);
						Notify(std::format("Type {} in seconds (e.g. 3.5) and press Enter (Esc to cancel)", r.label));
						return true;
					}
				}
				_timeTyping.store(false, std::memory_order_relaxed);
				_durTyping.store(false, std::memory_order_relaxed);
				if (isDoubleClick) {
					_lwDrag = -1;
					r.reset();
					return true;
				}
				_lwClickRow = hit;
				_lwClickLight = _wlSel;
				_lwClickTime = event.time;
				_lwClickX = mx;
				_lwClickY = my;
				if (mx >= rr[4] - 4 * Gui()) {
					_lwDrag = hit;
					_draggingDayHour = r.commitOnRelease;
					_lwDragPrevX = mx;
					const bool shiftFine = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
					g_lwDragFine = shiftFine;
					if (shiftFine) {
						_lwDragVal = std::clamp(r.get(), 0.0F, 1.0F);
					} else {
						_lwDragVal = std::clamp((mx - rr[4]) / std::max(1.0F, rr[5] - rr[4]), 0.0F, 1.0F);
						r.set(_lwDragVal);
					}
				}
			}
		}
		return true;
	}

	namespace
	{
		film::CurvePoint CurveCoordinates(float x, float y, const std::array<float, 6>& row, float margin)
		{
			const float top = row[1] + margin, bottom = row[3] - margin;
			const auto unit = [](float t) { return static_cast<int>(std::lround(std::clamp(t, 0.0F, 1.0F) * film::kCurveUnits)); };
			return { unit((x - row[4]) / (row[5] - row[4])), unit((bottom - y) / (bottom - top)) };
		}
	}

	void Photomode::SetPointCurve(std::vector<film::CurvePoint> points)
	{
		_gradeAdjustments.pointCurve = std::move(points);
		_curvePoint = _curveClickPoint = -1;
		_lutKey = -1;
		MarkDirty();
	}

	void Photomode::EditCurvePoint(const MouseEvent& event, float x, float y, int rowIndex)
	{
		const auto& row = _lwRows[rowIndex];
		const float margin = 8 * Gui();
		if (x < row[4] - margin || x > row[5] + margin || y < row[1] || y > row[3]) return;
		const auto where = CurveCoordinates(x, y, row, margin);
		auto& points = EditAdj().pointCurve;
		int hit = -1;
		float best = 8 * Gui();
		for (int i = 0; i < static_cast<int>(points.size()); ++i) {
			const float dx = (points[i].x - where.x) * (row[5] - row[4]) / film::kCurveUnits;
			const float dy = (points[i].y - where.y) * (row[3] - row[1] - 2 * margin) / film::kCurveUnits;
			if (const float distance = std::hypot(dx, dy); distance < best) { best = distance; hit = i; }
		}
		if (hit >= 0 && hit == _curveClickPoint && event.time >= _curveClickTime && event.time - _curveClickTime <= GetDoubleClickTime()) {
			points.erase(points.begin() + hit);
			_curvePoint = _curveClickPoint = _lwDrag = -1;
			_lutKey = -1;
			MarkDirty();
			return;
		}
		if (hit < 0) {
			const auto insert = std::ranges::lower_bound(points, where.x, {}, &film::CurvePoint::x);
			if (insert != points.end() && insert->x == where.x) hit = static_cast<int>(insert - points.begin());
			else {
				if (points.size() >= film::kMaxCurvePoints) return;
				hit = static_cast<int>(insert - points.begin());
				points.insert(insert, where);
				_lutKey = -1;
				MarkDirty();
			}
		}
		_curvePoint = _curveClickPoint = hit;
		_curveClickTime = event.time;
		_lwClickX = x;
		_lwClickY = y;
		_lwDrag = rowIndex;
	}

	void Photomode::SetCurvePoint(float x, float y, const std::array<float, 6>& row)
	{
		auto& points = EditAdj().pointCurve;
		if (_curvePoint < 0 || _curvePoint >= static_cast<int>(points.size())) return;
		auto next = CurveCoordinates(x, y, row, 8 * Gui());
		const int low = _curvePoint > 0 ? points[_curvePoint - 1].x + 1 : 0;
		const int high = _curvePoint + 1 < static_cast<int>(points.size()) ? points[_curvePoint + 1].x - 1 : film::kCurveUnits;
		next.x = std::clamp(next.x, low, high);
		if (points[_curvePoint] == next) return;
		points[_curvePoint] = next;
		_lutKey = -1;
		MarkDirty();
	}

	// ---- Editor masks: presets and the one text form used by Save State and recipes ----
	Photomode::EditorMask Photomode::VignetteMask()
	{
		// A centred radial mask, inverted, darkening. Radius 0.70 of the frame (an ellipse of the frame's shape, so the
		// corners reach the full effect and the edge middles about two thirds), feather 80 %, -1 EV.
		// All ESTIMATES (look choices, no source data).
		EditorMask mk;
		mk.type = 0;
		mk.invert = true;
		mk.startX = 0.50F; mk.startY = 0.50F;
		mk.endX = 1.20F; mk.endY = 1.20F;
		mk.feather = 0.80F;
		mk.adj.exposure = -40;  // -1 EV (the Exposure slider's unit is 0.025 EV)
		return mk;
	}

	std::vector<int*> Photomode::AdjFields(film::Adjustments& a)
	{
		// (the saved order of a mask's edit: append new fields at the END only, older lines then still load)
		std::vector<int*> f{ &a.temperature, &a.tint, &a.exposure, &a.contrast, &a.basicHighlights, &a.basicShadows, &a.whites, &a.blacks,
			&a.basicClarity, &a.vibrance, &a.basicSaturation };
		for (int& v : a.curve) f.push_back(&v);
		for (auto& row : a.mixer) for (int& v : row) f.push_back(&v);
		f.push_back(&a.calibrationTint);
		for (int i = 0; i < 3; ++i) { f.push_back(&a.gradeHue[static_cast<std::size_t>(i)]); f.push_back(&a.gradeAmount[static_cast<std::size_t>(i)]); f.push_back(&a.gradeLuminance[static_cast<std::size_t>(i)]); }
		f.push_back(&a.gradeBalance);
		for (auto& row : a.calibration) for (int& v : row) f.push_back(&v);
		f.push_back(&a.lutAmount);
		return f;
	}

	film::Adjustments& Photomode::EditAdj()
	{
		if (_editorMaskTab >= 0 && _editorMaskTab < static_cast<int>(_editorMasks.size()))
			return _editorMasks[static_cast<std::size_t>(_editorMaskTab)].adj;
		return _gradeAdjustments;
	}

	Photomode::EditorMask Photomode::SubjectMask()
	{
		EditorMask mk;
		mk.type = 2;
		mk.feather = 0.50F;
		mk.depthRange = 0.50F;
		return mk;
	}

	// v2 (2026-11-26): "v2 type enabled invert sx sy ex ey feather range grain opacity <point curve> <every AdjFields int>".
	// The older form (type enabled invert sx sy ex ey feather EV contrast highlights shadows temp tint saturation [range]) still loads:
	// its seven numbers become the matching Editor sliders (Exposure in 0.025 EV steps, the rest x100).
	std::string Photomode::EncodeEditorMask(const EditorMask& mk)
	{
		auto adj = mk.adj;
		std::string s = std::format("v2 {} {} {} {} {} {} {} {} {} {} {} {}", mk.type, int(mk.enabled), int(mk.invert), mk.startX, mk.startY,
			mk.endX, mk.endY, mk.feather, mk.depthRange, mk.grain, mk.opacity, film::EncodePointCurve(adj.pointCurve));
		for (int* v : AdjFields(adj)) s += std::format(" {}", *v);
		return s;
	}

	std::optional<Photomode::EditorMask> Photomode::DecodeEditorMask(const std::string& text)
	{
		EditorMask mk;
		int en = 1, inv = 0;
		std::istringstream fields(text);
		std::string first;
		if (!(fields >> first)) return std::nullopt;
		if (first == "v2") {
			std::string curve;
			if (!(fields >> mk.type >> en >> inv >> mk.startX >> mk.startY >> mk.endX >> mk.endY >> mk.feather >> mk.depthRange >> mk.grain >>
				mk.opacity >> curve)) return std::nullopt;
			auto points = film::DecodePointCurve(curve);
			if (!points) return std::nullopt;
			mk.adj.pointCurve = std::move(*points);
			for (int* v : AdjFields(mk.adj)) {
				int value = 0;
				if (!(fields >> value)) break;  // (a shorter line: the rest keep their defaults)
				*v = std::clamp(value, -400, 400);
			}
		} else {
			float exposure = 0, contrast = 0, highlights = 0, shadows = 0, temp = 0, tint = 0, saturation = 0;
			try { mk.type = std::stoi(first); } catch (...) { return std::nullopt; }
			if (!(fields >> en >> inv >> mk.startX >> mk.startY >> mk.endX >> mk.endY >> mk.feather >>
				exposure >> contrast >> highlights >> shadows >> temp >> tint >> saturation)) return std::nullopt;
			float range = 0.5F;
			if (fields >> range) mk.depthRange = range;
			for (float v : { exposure, contrast, highlights, shadows, temp, tint, saturation })
				if (!std::isfinite(v)) return std::nullopt;
			const auto pct = [](float v) { return static_cast<int>(std::lround(std::clamp(v, -1.0F, 1.0F) * 100.0F)); };
			mk.adj.exposure = static_cast<int>(std::lround(std::clamp(exposure, -5.0F, 5.0F) * 40.0F));
			mk.adj.contrast = pct(contrast);
			mk.adj.basicHighlights = pct(highlights);
			mk.adj.basicShadows = pct(shadows);
			mk.adj.temperature = pct(temp);
			mk.adj.tint = pct(tint);
			mk.adj.basicSaturation = pct(saturation);
		}
		for (float v : { mk.startX, mk.startY, mk.endX, mk.endY, mk.feather, mk.depthRange, mk.opacity })
			if (!std::isfinite(v)) return std::nullopt;
		mk.type = std::clamp(mk.type, 0, 2);
		mk.enabled = en != 0;
		mk.invert = inv != 0;
		mk.feather = std::clamp(mk.feather, 0.0F, 1.0F);
		mk.depthRange = std::clamp(mk.depthRange, 0.05F, 4.0F);
		mk.grain = std::clamp(mk.grain, 0, 100);
		mk.opacity = std::clamp(mk.opacity, 0.0F, 1.0F);
		mk.adj.exposure = std::clamp(mk.adj.exposure, -200, 200);
		mk.adj.lutAmount = std::clamp(mk.adj.lutAmount, 0, 100);
		return mk;
	}

	void Photomode::AddEditorMask(const EditorMask& mk)
	{
		if (_editorMasks.size() >= kMaxEditorMasks) {
			Notify("Up to 4 masks: delete one first", true);
			return;
		}
		_editorMasks.push_back(mk);
		_editorMaskTab = static_cast<int>(_editorMasks.size()) - 1;
		_maskOutline = true;
		_maskDragMode = 0;
		_sideScroll = 0;
		MarkDirty();
	}

	bool Photomode::MaskMouse(const MouseEvent& event, float x, float y)
	{
		if (_view.w <= 0 || _view.h <= 0 ||
			x < _view.x || x > _view.x + _view.w || y < _view.y || y > _view.y + _view.h) return false;
		const float g = Gui();
		const float u = (x - _view.x) / _view.w;
		const float v = (y - _view.y) / _view.h;

		// Interactive Lightroom-style handles for additive Editor masks
		if (!_editorMasks.empty() && !_maskDrawing) {
			if (event.type == MouseEv::RightDown) {
				_maskDragMode = 0;
				return true;
			}
			if (event.type != MouseEv::LeftDown) return false;
			const float pinR = 12.0F * g;
			auto toPx = [this](float nx, float ny) {
				return ImVec2{ _view.x + _view.w * nx, _view.y + _view.h * ny };
			};
			// 1. Check active mask's resize/move handles first
			if (_editorMaskTab >= 0 && _editorMaskTab < static_cast<int>(_editorMasks.size())) {
				const auto& mk = _editorMasks[static_cast<std::size_t>(_editorMaskTab)];
				const auto a = toPx(mk.startX, mk.startY);
				const auto b = toPx(mk.endX, mk.endY);
				auto beginDrag = [&](int mode) {
					_maskDragMode = mode;
					_maskDragStartX = u;
					_maskDragStartY = v;
					_maskDragOrig = { mk.startX, mk.startY, mk.endX, mk.endY };
					_maskOutline = true;
				};
				if (mk.type == 2) {
					// (a Subject mask follows the scene depth: nothing to drag on the photo)
				} else if (mk.type == 0) {
					const float rx = std::max(std::abs(b.x - a.x), _view.w * 0.015F);
					const float ry = std::max(std::abs(b.y - a.y), _view.h * 0.015F);
					if (std::hypot(x - a.x, y - a.y) <= pinR) { beginDrag(1); return true; }
					if (std::hypot(x - (a.x + rx), y - a.y) <= pinR || std::hypot(x - (a.x - rx), y - a.y) <= pinR) { beginDrag(3); return true; }
					if (std::hypot(x - a.x, y - (a.y + ry)) <= pinR || std::hypot(x - a.x, y - (a.y - ry)) <= pinR) { beginDrag(4); return true; }
					if (std::hypot(x - b.x, y - b.y) <= pinR) { beginDrag(2); return true; }
					// Clicking inside the active radial ellipse moves it
					const float ex = (x - a.x) / rx, ey = (y - a.y) / ry;
					if (ex * ex + ey * ey <= 1.0F) { beginDrag(1); return true; }
				} else {
					const ImVec2 mid{ (a.x + b.x) * 0.5F, (a.y + b.y) * 0.5F };
					if (std::hypot(x - mid.x, y - mid.y) <= pinR) { beginDrag(1); return true; }
					if (std::hypot(x - b.x, y - b.y) <= pinR) { beginDrag(2); return true; }
					if (std::hypot(x - a.x, y - a.y) <= pinR) { beginDrag(5); return true; }
				}
			}
			// 2. Check pins of all masks to select & start moving
			for (std::size_t i = 0; i < _editorMasks.size(); ++i) {
				const auto& mk = _editorMasks[i];
				if (mk.type == 2) continue;
				const auto pin = mk.type == 0 ? toPx(mk.startX, mk.startY)
					: toPx((mk.startX + mk.endX) * 0.5F, (mk.startY + mk.endY) * 0.5F);
				if (std::hypot(x - pin.x, y - pin.y) <= pinR) {
					_editorMaskTab = static_cast<int>(i);
					_maskDragMode = 1;
					_maskDragStartX = u;
					_maskDragStartY = v;
					_maskDragOrig = { mk.startX, mk.startY, mk.endX, mk.endY };
					_maskOutline = true;
					return true;
				}
			}
			return true;  // Consume viewport clicks in Editor so autofocus never triggers
		}

		if (!_maskDrawing || !film::SpatialMask(_gradeAdjustments.mask)) return false;
		if (event.type == MouseEv::RightDown) { _maskDrawing = _maskDragging = false; return true; }
		if (event.type != MouseEv::LeftDown) return false;
		auto& grade = _gradeAdjustments;
		grade.maskStartX = grade.maskEndX = static_cast<int>(std::lround(u * film::kCurveUnits));
		grade.maskStartY = grade.maskEndY = static_cast<int>(std::lround(v * film::kCurveUnits));
		_maskDragging = true;
		_lutKey = -1;
		MarkDirty();
		return true;
	}

	void Photomode::UpdateMaskDrag(float x, float y)
	{
		if (ActiveTabName() != "Editor") {
			_maskDragMode = 0;
			_maskDragging = false;
			return;
		}
		if (_maskDragMode > 0) {
			if (_editorMaskTab < 0 || _editorMaskTab >= static_cast<int>(_editorMasks.size())) {
				_maskDragMode = 0;
				return;
			}
			auto& mk = _editorMasks[static_cast<std::size_t>(_editorMaskTab)];
			const float u = std::clamp((x - _view.x) / std::max(1.0F, _view.w), 0.0F, 1.0F);
			const float v = std::clamp((y - _view.y) / std::max(1.0F, _view.h), 0.0F, 1.0F);
			const float du = u - _maskDragStartX;
			const float dv = v - _maskDragStartY;
			if (_maskDragMode == 1) {  // Move entire mask: the start (centre) stays on the photo, the shape keeps its size
				// (the end used to be clamped to the photo too, which squashed a mask whose edge lies outside it: the vignette)
				const float mu = std::clamp(_maskDragOrig[0] + du, 0.0F, 1.0F) - _maskDragOrig[0];
				const float mv = std::clamp(_maskDragOrig[1] + dv, 0.0F, 1.0F) - _maskDragOrig[1];
				mk.startX = _maskDragOrig[0] + mu;
				mk.startY = _maskDragOrig[1] + mv;
				mk.endX = _maskDragOrig[2] + mu;
				mk.endY = _maskDragOrig[3] + mv;
			} else if (_maskDragMode == 2) {  // Resize corner / move linear end
				mk.endX = u;
				mk.endY = v;
			} else if (_maskDragMode == 3) {  // Resize radial width
				mk.endX = mk.startX + std::max(0.015F, std::abs(u - mk.startX));
			} else if (_maskDragMode == 4) {  // Resize radial height
				mk.endY = mk.startY + std::max(0.015F, std::abs(v - mk.startY));
			} else if (_maskDragMode == 5) {  // Move linear start
				mk.startX = u;
				mk.startY = v;
			}
			MarkDirty();
			if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) _maskDragMode = 0;
			return;
		}
		if (!_maskDragging) return;
		const auto unit = [](float t) { return static_cast<int>(std::lround(std::clamp(t, 0.0F, 1.0F) * film::kCurveUnits)); };
		auto& grade = _gradeAdjustments;
		const int endX = unit((x - _view.x) / std::max(1.0F, _view.w));
		const int endY = unit((y - _view.y) / std::max(1.0F, _view.h));
		if (endX != grade.maskEndX || endY != grade.maskEndY) {
			grade.maskEndX = endX;
			grade.maskEndY = endY;
			_lutKey = -1;
			MarkDirty();
		}
		if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) _maskDragging = _maskDrawing = false;
	}

	void Photomode::DrawMaskOutline(ImDrawList* dl) const
	{
		const float g = Gui();
		dl->PushClipRect({ _view.x, _view.y }, { _view.x + _view.w, _view.y + _view.h }, true);
		// Draw additive Lightroom-style masks
		if (!_editorMasks.empty() && _maskOutline) {
			auto toPx = [this](float nx, float ny) {
				return ImVec2{ _view.x + _view.w * nx, _view.y + _view.h * ny };
			};
			for (std::size_t i = 0; i < _editorMasks.size(); ++i) {
				const auto& mk = _editorMasks[i];
				const bool active = static_cast<int>(i) == _editorMaskTab;
				const auto a = toPx(mk.startX, mk.startY);
				const auto b = toPx(mk.endX, mk.endY);
				const ImU32 col = active ? kAccent : IM_COL32(220, 220, 220, 140);
				if (mk.type == 2) {
					if (active)
						dl->AddText({ _view.x + 20 * g, _view.y + 20 * g }, kValue,
							mk.invert ? "Subject mask (inverted): everything nearer or further than the focus distance"
							          : "Subject mask: what sits at the focus distance (press F to set it)");
				} else if (mk.type == 0) {
					const float rx = std::max(std::abs(b.x - a.x), _view.w * 0.015F);
					const float ry = std::max(std::abs(b.y - a.y), _view.h * 0.015F);
					if (active) {
						ImVec2 outer[64], inner[64];
						const float innerScale = std::clamp(1.0F - mk.feather, 0.02F, 1.0F);
						for (int k = 0; k < 64; ++k) {
							const float t = k * 6.2831853F / 64.0F;
							const float ct = std::cos(t), st = std::sin(t);
							outer[k] = { a.x + ct * rx, a.y + st * ry };
							inner[k] = { a.x + ct * rx * innerScale, a.y + st * ry * innerScale };
						}
						dl->AddPolyline(outer, 64, col, ImDrawFlags_Closed, 1.6F * g);
						if (mk.feather > 0.03F)
							dl->AddPolyline(inner, 64, IM_COL32(255, 226, 77, 110), ImDrawFlags_Closed, 1.0F * g);
						// 4 cardinal resize handles
						for (const ImVec2 h : { ImVec2{ a.x + rx, a.y }, ImVec2{ a.x - rx, a.y },
							ImVec2{ a.x, a.y + ry }, ImVec2{ a.x, a.y - ry } }) {
							dl->AddCircleFilled(h, 4.5F * g, kValue);
							dl->AddCircle(h, 4.5F * g, IM_COL32(15, 15, 15, 220), 0, 1.2F * g);
						}
					}
					// Center pin
					dl->AddCircleFilled(a, (active ? 6.0F : 4.5F) * g, active ? kAccent : IM_COL32(240, 240, 240, 180));
					dl->AddCircle(a, (active ? 6.0F : 4.5F) * g, IM_COL32(15, 15, 15, 220), 0, 1.4F * g);
				} else {
					const ImVec2 mid{ (a.x + b.x) * 0.5F, (a.y + b.y) * 0.5F };
					if (active) {
						const float dx = b.x - a.x, dy = b.y - a.y;
						const float len = std::hypot(dx, dy);
						if (len >= 1.0F) {
							const float ext = std::hypot(_view.w, _view.h) / len;
							for (const auto p : { a, b })
								dl->AddLine({ p.x - dy * ext, p.y + dx * ext }, { p.x + dy * ext, p.y - dx * ext }, col, 1.2F * g);
							dl->AddLine({ mid.x - dy * ext, mid.y + dx * ext }, { mid.x + dy * ext, mid.y - dx * ext }, IM_COL32(255, 226, 77, 110), 1.0F * g);
						}
						dl->AddLine(a, b, col, 1.3F * g);
						dl->AddCircleFilled(a, 4.5F * g, kValue);
						dl->AddCircleFilled(b, 4.5F * g, kValue);
					}
					dl->AddCircleFilled(mid, (active ? 6.0F : 4.5F) * g, active ? kAccent : IM_COL32(240, 240, 240, 180));
					dl->AddCircle(mid, (active ? 6.0F : 4.5F) * g, IM_COL32(15, 15, 15, 220), 0, 1.4F * g);
				}
			}
		}

		const auto& grade = _gradeAdjustments;
		if (!film::SpatialMask(grade.mask)) {
			dl->PopClipRect();
			return;
		}
		if (_maskDrawing) {
			const char* hint = grade.mask == static_cast<int>(film::Mask::Radial)
				? "Drag from the center to draw an ellipse" : "Drag from full strength to the fade edge";
			dl->AddText({ _view.x + 20 * g, _view.y + 20 * g }, kValue, hint);
		}
		if (!_maskOutline) {
			dl->PopClipRect();
			return;
		}
		const auto point = [this](int x, int y) {
			return ImVec2{ _view.x + _view.w * x / film::kCurveUnits, _view.y + _view.h * y / film::kCurveUnits };
		};
		const auto a = point(grade.maskStartX, grade.maskStartY);
		const auto b = point(grade.maskEndX, grade.maskEndY);
		const float dx = b.x - a.x, dy = b.y - a.y;
		const float size = std::hypot(dx, dy);
		if (grade.mask == static_cast<int>(film::Mask::Radial)) {
			ImVec2 vertices[64];
			for (int i = 0; i < 64; ++i) {
				const float t = i * 6.2831853F / 64;
				vertices[i] = { a.x + std::cos(t) * std::max(std::abs(dx), _view.w * 0.01F),
					a.y + std::sin(t) * std::max(std::abs(dy), _view.h * 0.01F) };
			}
			dl->AddPolyline(vertices, 64, kAccent, ImDrawFlags_Closed, 1.5F * g);
		} else if (size >= 1) {
			const float extent = std::hypot(_view.w, _view.h) / size;
			for (const auto p : { a, b })
				dl->AddLine({ p.x - dy * extent, p.y + dx * extent },
					{ p.x + dy * extent, p.y - dx * extent }, kAccent, g);
		}
		dl->AddLine(a, b, kAccent, g);
		dl->AddCircleFilled(a, 3 * g, kValue);
		dl->AddCircleFilled(b, 3 * g, kValue);
		dl->PopClipRect();
	}

	void Photomode::UpdateLightWindow(float mx, float my)
	{
		if (_lwDrag < 0) return;
		if (!HasSidePanel() || _lwDrag >= static_cast<int>(_lwRows.size())) {
			if (_draggingDayHour) _dayHour = -1;
			_lwDrag = -1;
			_draggingDayHour = false;
			_sceneSliderPreview.reset();
			return;
		}
		auto rows = SidePanelRows();
		if (_lwDrag >= static_cast<int>(rows.size()) || !rows[static_cast<std::size_t>(_lwDrag)].enabled) {
			if (_draggingDayHour) _dayHour = -1;
			_lwDrag = -1;
			_draggingDayHour = false;
			_sceneSliderPreview.reset();
			return;
		}
		if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
			if (_sceneSliderPreview) {
				const auto actor = std::ranges::find(_sceneActors, _sceneSliderPreview->id, &hookshot::SceneActor::id);
				if (actor != _sceneActors.end()) {
					if (actor->position[2] != _sceneSliderPreview->position[2]) actor->holdHeight = true;
					actor->position = _sceneSliderPreview->position;
					actor->yaw = _sceneSliderPreview->yaw;
				}
				_sceneSliderPreview.reset();
			}
			// the end of a Rotate slider drag: a rotation that is only a turn about the vertical goes back to a plain yaw
			if (ActiveTabName() == "Studio" && _sceneActorSel >= 0 && _sceneActorSel < static_cast<int>(_sceneActors.size()))
				hookshot::NormalizeActorRot(_sceneActors[static_cast<std::size_t>(_sceneActorSel)]);
			_lwDrag = -1;
			_draggingDayHour = false;
			g_lwDragFine = false;
			return;
		}
		if (std::abs(mx - _lwClickX) > 4 * Gui()) _lwClickRow = -1;
		const auto rr = _lwRows[static_cast<std::size_t>(_lwDrag)];
		auto& row = rows[static_cast<std::size_t>(_lwDrag)];
		if (row.kind == 8) {
			if (std::hypot(mx - _lwClickX, my - _lwClickY) > 4 * Gui()) _curveClickPoint = -1;
			SetCurvePoint(mx, my, rr);
		}
		else {
			const float span = std::max(1.0F, rr[5] - rr[4]);
			const bool shiftFine = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
			// Once Shift (fine) was used in this drag the bar no longer sits under the pointer, so the rest of the drag stays
			// relative: letting Shift go carries on from the value at full speed (it jumped to the pointer before).
			if (shiftFine) g_lwDragFine = true;
			if (shiftFine) _lwDragVal = std::clamp(_lwDragVal + (mx - _lwDragPrevX) / span * 0.12F, 0.0F, 1.0F);
			else if (g_lwDragFine) _lwDragVal = std::clamp(_lwDragVal + (mx - _lwDragPrevX) / span, 0.0F, 1.0F);
			else _lwDragVal = std::clamp((mx - rr[4]) / span, 0.0F, 1.0F);
			_lwDragPrevX = mx;
			row.set(_lwDragVal);
		}
	}

	void Photomode::LightWindowKeys()
	{
		static constexpr int kVk[5] = { VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN };
		bool                 edge[5]{};
		for (int i = 0; i < 5; ++i) {
			const bool down = (GetAsyncKeyState(kVk[i]) & 0x8000) != 0;
			edge[i] = down && !_lwKeyWas[i];
			_lwKeyWas[i] = down;
		}
		auto      rows = SidePanelRows();
		const int n = static_cast<int>(rows.size());
		if (n == 0) return;
		if (edge[0]) _lwSel = (_lwSel - 1 + n) % n;
		if (edge[1]) _lwSel = (_lwSel + 1) % n;
		_lwSel = std::clamp(_lwSel, 0, n - 1);
		auto& r = rows[static_cast<std::size_t>(_lwSel)];
		if (edge[2]) LightRowStep(r, -1);
		if (edge[3]) LightRowStep(r, 1);
		if (edge[4] && r.enabled) {
			if (r.kind == 5) r.set(0);
			else if (r.kind == 6) r.set(-1);
			else if (r.kind == 10) LightRowStep(r, 1);
		}
	}
}
