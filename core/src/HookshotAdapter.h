#pragma once
// Built-in adapter for Hookshot (the native recompilation of Zelda: Ocarina of Time for Switch 2): a real free camera
// and a real zoom, by replacing the game's own view matrix and lens (its sead camera and perspective projection in the
// guest memory) at the moment the game writes them. The game then renders, lights, fogs and culls for that camera
// itself, which the universal (shader-patching) camera can't do here.
#include "pm/adapter_api.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pm::hookshot
{
	// The adapter for this process, or nullptr if it isn't Hookshot.
	const PmAdapterV1* Detect();
	void Command(const std::string& a_args);  // test knobs
	// Longshot's own input recording: a_what 0 record start (a_file), 1 record stop, 2 play start (a_file), 3 play stop,
	// 4 status (returns 0 idle, 1 recording, 2 playing; a_status gets a text). Under -99 = not available in this game.
	int InputMovie(int a_what, const std::string& a_file, std::string* a_status);
	// World replay (Motion > Replay): every skeleton the game solves, recorded to a file and drawn again by the live ones
	struct WorldReplayInfo
	{
		int                   state = 0;  // 0 off, 1 recording, 2 playing
		double                time = 0, duration = 0;
		bool                  paused = false, loop = true, loaded = false;
		float                 speed = 1;
		int                   tracks = 0, bound = 0, folded = 0;
		std::uint64_t         bytes = 0;
		std::filesystem::path file;
	};
	bool            IsLongshot();
	bool            WorldReplayRecord(const std::filesystem::path& a_file);
	void            WorldReplayStopRecording();
	std::string     WorldReplayCurrentMap();   // the game's map now ("" while unknown)
	bool            WorldReplayMapChanged();   // recording: the map changed since the take began (Photomode stops the take)
	std::string     WorldReplayTakeMap();      // the open take's map ("" for older takes)
	double          WorldReplayTakeClock();    // the open take's time of day when it began, seconds since midnight (< 0: not known)
	bool            WorldReplayOpen(const std::filesystem::path& a_file);
	void            WorldReplayClose();  // stop and let go of the open take (its file can then be deleted)
	void            WorldReplayPlay(bool a_on);  // from the start / stop (the live world is drawn again)
	void            WorldReplayPause(bool a_paused);
	void            WorldReplaySpeed(float a_speed);
	void            WorldReplayLoop(bool a_loop);
	void            WorldReplaySeek(double a_seconds);
	WorldReplayInfo WorldReplayStatus();
	// recorded characters / items with no live skeleton to draw them (a killed enemy, an arrow): how many copies to spawn
	struct WorldReplayStandIn { std::string pack, model; int count = 0; std::array<float, 3> position{}; int present = 0; };  // position: photomode axes; present: recorded copies there now
	std::vector<WorldReplayStandIn> WorldReplayStandIns(double a_ahead);  // per recorded model: copies wanted now minus live ones (<= 0: none)
	// bombs that went off during the take (their track ends before the take does): where and how long ago, for a drawn explosion
	// kind 0 a bomb going off, 1 an enemy's death (age: seconds since), 2 a lit bomb (position: its fuse tip, middle: its body, age: seconds
	// until it goes off, -1 never in the take). Positions in photomode axes.
	struct WorldReplayBurst { std::array<float, 3> position{}; float age = 0; int kind = 0; std::array<float, 3> middle{}; };
	std::vector<WorldReplayBurst> WorldReplayBursts(float a_window);
	bool WorldReplayTrackPlace(const std::string& a_prefix, std::array<float, 3>& a_out);
	// Focus Target (the user 2026-12-07): the recorded thing nearest a picked spot at the replay's time (game axes; -1 none within
	// a_maxH game units sideways and a_below .. a_above of its root), and a track's place by its number (held at its ends)
	int  WorldReplayNearestTrack(const std::array<float, 3>& a_game, float a_maxH, float a_below, float a_above, std::string& a_name);
	bool WorldReplayTrackIndexPlace(int a_track, std::array<float, 3>& a_out);
	bool WorldActorPlace(std::uint64_t a_actor, std::array<float, 3>& a_out);  // a live character's place now (photomode axes)  // test: where a recorded character of that model is now (game axes)
	void WorldReplayRescan();  // scan today's skeletons now (a stand-in was just added or removed)
	bool WorldReplayScanned();  // today's skeletons have been scanned since the replay started
	void            WorldReplayPresent();  // once a present
	int WholeSteps(int a_value);  // Longshot's real-time step row: 0 = whole steps, 1 = wall clock, < 0 reads (test only, see the .cpp); returns the value before (-100 = not available)
	[[nodiscard]] bool Active();             // in Hookshot with the gameplay camera found
	void SetTile(int a_n, int a_ix, int a_iy);      // tile (ix, iy) of an n x n grid through the game's lens (n <= 1: off)
	void SetJitter(double a_x, double a_y);        // a sub-pixel offset in clip units (Clean Shot)
	void SetPhotoCapture(bool a_on);  // a photo is being captured: no frozen-update windows (they move eyelids, cloth between frames / tiles)
	void SetLensSampling(bool a_on);  // photomode moves the camera over the lens opening (not the user flying)
	[[nodiscard]] bool Floating();           // our free camera is on
	[[nodiscard]] bool MovedWithin(unsigned ms);  // the user moved our free camera in the last ms milliseconds
	bool FrameClock(double& a_frames);      // test: the game's frame clock (frames, 60 a second while running)
	void SetGameWeather(const std::string& a_name);  // force the game's weather by name (empty = the game's own)
	std::string GameWeather();                       // the weather name the game asked for last
	bool WeatherAvailable();                         // the game's weather update was found (or not looked for yet)
	void SetGodMode(bool a_on);            // no damage to Link while on (photo mode camera up)
	void SetFrameGen(bool a_allow);        // Hookshot's own frame generation: off while the camera is up (the blur's depth lags behind made frames)
	bool FrameGenRunning();                // the game handed a frame to its frame generation in the last 150 ms
	void SetFarBlur(bool a_keep);           // the game's own distance blur (Hyrule Field): false = off while the camera is up
	[[nodiscard]] bool ClockSeconds(double& a_seconds);  // the game world's time of day, seconds since midnight
	[[nodiscard]] bool CanSetDayHour();
	[[nodiscard]] bool RequestDayHour(int a_hour);
	[[nodiscard]] bool RequestDayTime(int a_hour, int a_minute);
	[[nodiscard]] bool CanHoldDaytime();
	[[nodiscard]] bool DaytimeHeld();
	bool SetDaytimeHeld(bool a_hold);
	struct NativeSpot
	{
		std::array<float, 3> position{}, direction{}, color{};  // Longshot world axes (Y up), linear RGB
		float intensity = 0, range = 0, inner = 0, outer = 0;  // metres, full cone angles in radians
		float source = 0.05F;  // the light's source radius, metres (spot +44)
		bool operator==(const NativeSpot&) const = default;
	};
	// (go native, 2026-11-27: every light type is built from game spotlights; a softbox, ring or bar uses several)
	inline constexpr std::size_t kMaxNativeSpots = 40;
	[[nodiscard]] bool CanUseNativeSpots();
	void SetNativeSpots(std::span<const NativeSpot> a_lights);
	// (not a design limit: the scratch memory for spawn requests is sized by it. the user: "if someone wants to spawn 100
	// characters and crash their game thats on them")
	inline constexpr std::size_t kMaxSceneActors = 32;
	struct ScenePose { const char* label; const char* command; float frame; };
	enum class SceneCategory : std::uint8_t { Main, Npc, Monster, Animal, Item, Shop };
	struct SceneAsset {
		std::string pack, label;
		bool jointEdits = true;
		std::span<const ScenePose> poses{};
		std::span<const ScenePose> expressions{};
		SceneCategory category = SceneCategory::Npc;
		bool editOnly = false;  // a monster the game placed can be clicked and edited, but it is not offered to add (its AI)
		bool replayOnly = false;  // only spawned by the world replay as a stand-in (arrows, bombs ...): not in the Studio lists
	};
	const std::vector<SceneAsset>& SceneAssets();
	// people (main characters, NPCs, shopkeepers): the shared human poses, faces and hands are offered only to them
	inline bool SceneAssetIsHumanoid(std::size_t asset) { const auto& a = SceneAssets(); return asset < a.size() && (a[asset].category == SceneCategory::Main || a[asset].category == SceneCategory::Npc || a[asset].category == SceneCategory::Shop); }
	// Items a hand can hold: everything but furniture and fixtures (Obj_*: the Castle Town bed ...; the user 2026-11-29 "for
	// environmental items just remove the hold in hand option")
	inline bool IsHoldableItem(std::string_view pack) { return !pack.starts_with("Obj_"); }
	// Add Items > Quick Jump groups (the user 2026-11-29: "add items quick jump should be organized different ... equipment, decorative")
	// (the user 2026-11-29: "maybe 'weapons' instead of just swords/shields? that way all weapons (including arrows) are just together.
	// then Gear can hold the shields")
	inline constexpr const char* kItemGroupLabels[]{ "All", "Weapons", "Gear", "Bottles", "Masks", "Character Props", "Furniture & Decor" };
	inline int ItemGroup(std::string_view pack)
	{
		if (pack.starts_with("Obj_")) return 6;
		if (pack.find("Mask") != std::string_view::npos) return 4;
		if (pack.starts_with("Weapon_Bottle")) return 3;
		if (pack.starts_with("Weapon_Shield") || pack.starts_with("Weapon_Sheath") || pack.starts_with("Weapon_FishingRod") || pack.starts_with("Item_")) return 2;
		if (pack.starts_with("Weapon_") || pack.starts_with("Pouch_") || pack.starts_with("Shop_Arrow")) return 1;  // swords, bows, arrows, hookshot, hammer ...
		return 5;
	}
	struct SceneJoint { const char* bone; const char* label; int parent; };
	inline constexpr std::size_t kSceneFaceSliders = 5;
	inline constexpr const char* kSceneFaceSliderLabels[kSceneFaceSliders]{ "Brow Height", "Brow Shape", "One Brow", "Smile", "Mouth Open" };  // ("Brows" is the Brows part's strength)
	inline constexpr std::array kSceneJoints{
		SceneJoint{ "Waist", "Waist", -1 }, SceneJoint{ "Spine_1", "Lower spine", 0 },
		SceneJoint{ "Spine_2", "Upper spine", 1 }, SceneJoint{ "Neck", "Neck", 2 }, SceneJoint{ "Head", "Head", 3 },
		SceneJoint{ "Arm_1_L", "Left shoulder", 2 }, SceneJoint{ "Arm_2_L", "Left elbow", 5 }, SceneJoint{ "Wrist_L", "Left wrist", 6 },
		SceneJoint{ "Arm_1_R", "Right shoulder", 2 }, SceneJoint{ "Arm_2_R", "Right elbow", 8 }, SceneJoint{ "Wrist_R", "Right wrist", 9 },
		SceneJoint{ "Leg_1_L", "Left hip", 0 }, SceneJoint{ "Leg_2_L", "Left knee", 11 }, SceneJoint{ "Ankle_L", "Left ankle", 12 },
		SceneJoint{ "Leg_1_R", "Right hip", 0 }, SceneJoint{ "Leg_2_R", "Right knee", 14 }, SceneJoint{ "Ankle_R", "Right ankle", 15 },
		SceneJoint{ "Finger_A_1_L", "Left thumb", 7 }, SceneJoint{ "Finger_B_1_L", "Left index", 7 },
		SceneJoint{ "Finger_C_1_L", "Left middle", 7 }, SceneJoint{ "Finger_D_1_L", "Left ring", 7 },
		SceneJoint{ "Finger_E_1_L", "Left pinky", 7 },
		SceneJoint{ "Finger_A_1_R", "Right thumb", 10 }, SceneJoint{ "Finger_B_1_R", "Right index", 10 },
		SceneJoint{ "Finger_C_1_R", "Right middle", 10 }, SceneJoint{ "Finger_D_1_R", "Right ring", 10 },
		SceneJoint{ "Finger_E_1_R", "Right pinky", 10 }
	};
	struct SceneJointEdit
	{
		std::array<float, 3> rotation{}, translation{};  // degrees and metres in local joint axes
		bool operator==(const SceneJointEdit&) const = default;
	};
	struct SceneJointPoint
	{
		std::array<float, 3> position{};
		std::array<std::array<float, 3>, 3> axes{};
		bool valid = false;
	};
	// After the 27 fixed (human) joints, each character's own: the body joints of its skeleton that are not among them
	// (a monster's legs, a tail, a skirt, a hat), in skeleton order, up to kSceneOwnJoints (the user 2026-11-28: "each character
	// having specific joints"). Shared poses, look-at and hand targets use the fixed ones only.
	inline constexpr std::size_t kSceneOwnJoints = 40;
	inline constexpr std::size_t kSceneJointSlots = kSceneJoints.size() + kSceneOwnJoints;
	using SceneJointPoints = std::array<SceneJointPoint, kSceneJointSlots>;
	struct SceneJointInfo { std::string bone, label; int parent = -1; };  // parent: a slot, -1 = none
	// A slot's joint on this character: always true for a fixed slot; for an own slot, true once its rig is read and it has one.
	bool SceneActorJointInfo(std::uint64_t id, std::size_t slot, SceneJointInfo& out);
	struct SceneSharedPose {
		std::string_view key, label;
		std::array<std::array<float, 3>, kSceneJoints.size()> rotation{};
	};
	std::span<const SceneSharedPose> SceneSharedPoses();
	// The game's own poses and faces as still joint values, usable on any character with the same joint names.
	// own: one of the faces every character's animation graph has (captured on that character itself)
	struct SceneBankPose { std::string key, label, pack, source; bool face = false; bool own = false; bool propped = false; };  // key = "<source pack>/<clip>"
	std::span<const SceneBankPose> SceneBankPoses();
	// The in-game pose bank builder (PoseBankBuild.cpp): records the game's own clips on one scene character as still
	// joint values, as the lab script did, and writes poses.pmbank next to pm_core.dll.
	struct BankBone { std::string name; int parent = -1; };
	struct BankFrame { double t = 0; std::vector<std::array<float, 12>> m; };  // seconds since the capture started; per joint 3 rotation columns + translation
	void SetPoseBankBuilding(bool on);  // on: no held poses, no bank (clips play as clips)
	void BankCaptureStart(std::uint64_t id);  // record this scene character from now on (0 = stop)
	std::size_t BankCaptureTake(std::vector<BankBone>& bones, std::vector<BankFrame>& frames);  // what was recorded since the start / last take
	std::size_t BankCaptureCount();
	void ReloadPoseBank();
	std::filesystem::path PoseBankPath();
	// The common expressions: the same list for every character. Each is the character's own built-in face of that name;
	// where its animation graph has none, the same face of the most similar head in the bank (borrowed = true).
	inline constexpr int kCommonFaceCount = 6;
	const char* SceneCommonFaceLabel(int which);
	const char* SceneCommonFaceCommand(int which);
	int SceneCommonFace(std::string_view pack, int which, bool& borrowed);  // 1 + index into SceneBankPoses(), 0 = none
	[[nodiscard]] bool SceneActorSupportsBank(std::uint64_t id, bool face);
	std::uint64_t SceneActorSharedPoseMask(std::uint64_t id);
	struct SceneActor;
	// How far the face chosen in actor closes each eye (0..1, the eye sliders' scale), once the character shows that face. False until known.
	bool SceneActorEyeSuggestion(std::uint64_t id, const SceneActor& actor, std::array<float, 2>& out);
	// Whether a face of the pose bank (index into SceneBankPoses()) comes from a head about this character's size.
	bool SceneActorFaceFits(std::uint64_t id, int bankIndex);
	struct SceneSharedExpression { std::string_view key, label; };
	std::span<const SceneSharedExpression> SceneSharedExpressions();
	bool SceneActorSupportsSharedExpressions(std::uint64_t id);
	struct SceneActor
	{
		std::uint64_t id = 0;  // session identity
		int asset = 0;
		std::array<float, 3> position{};  // photomode world axes (Z up)
		float yaw = 0;
		float pitch = 0;  // Rotate X (degrees)
		float roll = 0;   // Rotate Y (degrees)
		float spawnYaw = 0.0F;
		bool hasSpawnYaw = false;
		std::array<float, 4> rotQuat{ 0.0F, 0.0F, 0.0F, 1.0F };  // unit quaternion (x, y, z, w) in fixed spawn-aligned frame (zero gimbal lock)
		bool hasRotQuat = false;
		float rotBaseYaw = 0.0F;
		int pose = 0;
		int sharedPose = 0;
		int expression = 0;
		std::array<SceneJointEdit, kSceneJointSlots> joints{};
		// own-joint edits by joint name, not yet placed in joints (a Save State or custom pose read before the rig was known)
		std::vector<std::pair<std::string, SceneJointEdit>> pendingJoints;
		int sharedExpression = 0;
		int lookAtCamera = 0;  // 0 Off, 1 Head, 2 Eyes, 3 Both
		int leftHand = 0;      // 0 Default, 1 Relaxed, 2 Fist, 3 Point, 4 Peace, 5 Open
		int rightHand = 0;
		bool idleAnim = false; // false = hold base pose steady (no idle arm-lifting); true = allow idle animation
		int bankPose = 0;      // 0 = none, else 1 + index into SceneBankPoses(): a still pose from the pose bank
		int bankFace = 0;      // the same for the face
		float faceStrength = 1;                         // 0..1: how much of the Expression is laid on
		std::array<int, 3> partFace{};                  // Brows, Eyes, Mouth: 0 = as the Expression, -1 = the character's own default, else 1 + index into SceneBankPoses()
		std::array<float, 2> eyeClose{};                // 0..1 per eye (the character's left, right): towards its own blink
		// Where the eyes point (the user 2026-11-28: "adjust where their eyes point in general"): degrees from straight ahead,
		// [0] + = towards the character's own right, [1] + = down. With Look at Camera on Eyes / Both it is added to the camera turn.
		std::array<float, 2> eyeAim{};
		std::array<float, 3> partStrength{ 1, 1, 1 };   // 0..1 per part (on top of faceStrength where the part follows the Expression)
		std::array<float, 10> fingerCurl{};  // 0..4 Left Thumb..Pinky, 5..9 Right Thumb..Pinky (-0.25 open .. 1.0 fist, bends all 3 segments)
		int liveFace = 0;      // 0 = none, else 1 + a common face (SceneCommonFaceLabel): played by the character's own animation and held still
		bool eyeManual = false; // the eye sliders alone close the eyes: where the chosen face closes an eye, its lids go back to the default first
		bool replayStandIn = false; // world replay: spawned to draw a recorded character that is not in the world now (not in the Studio list)
		bool livePlayer = false; // the game's own Link (nothing is spawned; position and facing stay the game's)
		std::uint64_t liveActor = 0; // a character the game placed, clicked in the Studio: its actor (edited like livePlayer)
		bool holdHeight = false; // its height was set by hand: kept there against the game's gravity (a new one falls onto the real ground)
		bool noclip = false;     // visual 3D offset: sit on ledges/benches or touch other characters without physics collision/stuttering
		// Face sliders, laid on top of any face (the user 2026-11-27: "mouth open/closed, smile/frown, eye brow sliders"):
		// 0 Brows (-1 down .. 1 up), 1 Brow Shape (-1 angry .. 1 worried), 2 One Brow (-1 left up .. 1 right up),
		// 3 Smile (-1 frown .. 1 smile), 4 Mouth Open (0 .. 1)
		std::array<float, kSceneFaceSliders> faceSlider{};
		// Held in a character's hand (the user 2026-11-27: "if i spawned Zelda and wanted her to hold a sword"): the item follows
		// that character's wrist every frame; its own position and facing are not used while held.
		std::uint64_t heldBy = 0;            // id of the scene character holding it, 0 = stands on its own
		int holdHand = 0;                    // 0 right hand, 1 left hand, 2 on the back (upper spine)
		std::array<float, 3> holdOffset{};   // centimetres along the wrist's own axes
		std::array<float, 3> holdTurn{};     // degrees about the wrist's own x, y, z
		bool operator==(const SceneActor&) const = default;
	};
	inline std::array<float, 4> QuatAxisAngle(float ax, float ay, float az, float deg)
	{
		const double half = static_cast<double>(deg) * 0.5 * (3.14159265358979323846 / 180.0);
		const float s = static_cast<float>(std::sin(half));
		const float c = static_cast<float>(std::cos(half));
		return { ax * s, ay * s, az * s, c };
	}
	inline std::array<float, 4> QuatMul(const std::array<float, 4>& a, const std::array<float, 4>& b)
	{
		return {
			a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
			a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
			a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
			a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]
		};
	}
	inline std::array<float, 4> QuatNorm(const std::array<float, 4>& q)
	{
		const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
		if (n < 1e-6F) return { 0.0F, 0.0F, 0.0F, 1.0F };
		return { q[0] / n, q[1] / n, q[2] / n, q[3] / n };
	}
	inline std::array<std::array<float, 3>, 3> QuatToMat3(const std::array<float, 4>& q)
	{
		const float x = q[0], y = q[1], z = q[2], w = q[3];
		const float xx = x * x, yy = y * y, zz = z * z;
		const float xy = x * y, xz = x * z, yz = y * z;
		const float wx = w * x, wy = w * y, wz = w * z;
		return { {
			{ 1.0F - 2.0F * (yy + zz), 2.0F * (xy + wz), 2.0F * (xz - wy) },
			{ 2.0F * (xy - wz), 1.0F - 2.0F * (xx + zz), 2.0F * (yz + wx) },
			{ 2.0F * (xz + wy), 2.0F * (yz - wx), 1.0F - 2.0F * (xx + yy) }
		} };
	}
	// Apply an incremental rotation around the fixed spawn-aligned axes (gameAxis: 0=X pitch, 1=Y spin/yaw, 2=Z roll)
	// so Rotate X, Rotate Y, and Rotate Z stay 90 deg orthogonal at every orientation (zero gimbal lock).
	inline void ApplyActorRotDelta(SceneActor& actor, float baseYaw, int gameAxis, float deltaDeg)
	{
		if (!actor.hasRotQuat) {
			actor.rotBaseYaw = baseYaw;
			auto q = QuatAxisAngle(0.0F, 1.0F, 0.0F, actor.yaw - baseYaw);
			q = QuatMul(q, QuatAxisAngle(0.0F, 0.0F, 1.0F, actor.roll));
			q = QuatMul(q, QuatAxisAngle(1.0F, 0.0F, 0.0F, actor.pitch));
			actor.rotQuat = QuatNorm(q);
			actor.hasRotQuat = true;
		}
		if (std::abs(deltaDeg) < 1e-5F) return;
		const auto dq = gameAxis == 0 ? QuatAxisAngle(1.0F, 0.0F, 0.0F, deltaDeg)
		              : gameAxis == 1 ? QuatAxisAngle(0.0F, 1.0F, 0.0F, deltaDeg)
		                              : QuatAxisAngle(0.0F, 0.0F, 1.0F, deltaDeg);
		actor.rotQuat = QuatNorm(QuatMul(dq, actor.rotQuat));
	}
	// The yaw the game's own placement gets: with a quaternion the quaternion carries every turn on top of
	// rotBaseYaw, so the actor itself is placed at rotBaseYaw only (placing it at actor.yaw turns it twice).
	inline float ActorGameYaw(const SceneActor& actor)
	{
		return actor.hasRotQuat ? actor.rotBaseYaw : actor.yaw;
	}
	// A quaternion that is only a turn about the vertical axis goes back to a plain yaw (no quaternion), so a
	// character that was merely turned does not count as joint-edited.
	inline void NormalizeActorRot(SceneActor& actor)
	{
		if (!actor.hasRotQuat) return;
		const auto q = QuatNorm(actor.rotQuat);
		if (std::abs(q[0]) > 1e-4F || std::abs(q[2]) > 1e-4F) return;
		float turn = 2.0F * std::atan2(q[1], q[3]) * (180.0F / 3.14159265F);
		float yaw = actor.rotBaseYaw + turn;
		yaw = std::remainder(yaw, 360.0F);
		actor.yaw = yaw;
		actor.pitch = 0.0F;
		actor.roll = 0.0F;
		actor.rotQuat = { 0.0F, 0.0F, 0.0F, 1.0F };
		actor.hasRotQuat = false;
		actor.rotBaseYaw = 0.0F;
	}
	// The name a scene character is shown by: "Player" for the game's own Link, else its asset's label.
	inline std::string SceneActorLabel(const SceneActor& actor)
	{
		if (actor.livePlayer) return "Player";
		const auto& assets = SceneAssets();
		return actor.asset >= 0 && static_cast<std::size_t>(actor.asset) < assets.size() ? assets[static_cast<std::size_t>(actor.asset)].label : std::string();
	}
	[[nodiscard]] bool CanBuildScene();
	[[nodiscard]] bool CanUseScenePresets();
	[[nodiscard]] bool CanEditSceneJoints();
	void SetSceneActors(std::span<const SceneActor> a_actors, bool sampleJoints = false);
	void SetSceneCameraPosition(const std::array<float, 3>& position);
	bool SceneActorJoints(std::uint64_t id, SceneJointPoints& points);
	[[nodiscard]] bool SceneActorPosition(std::uint64_t id, std::array<float, 3>& position);
	[[nodiscard]] bool SceneActorFailed(std::uint64_t id);
	[[nodiscard]] bool PlayerPosition(std::array<float, 3>& position);
	// The scene asset (Player_Child / Player_Adult) of the game's own Link, -1 while he isn't known; his facing in degrees.
	[[nodiscard]] int LivePlayerAsset();
	[[nodiscard]] float LivePlayerYaw();
	void SetHidePlayer(bool hide);
	[[nodiscard]] bool HidePlayer();
	// Studio > Hide Monsters / NPCs / Animals: bits 1 monsters, 2 NPCs, 4 animals (while the camera is up)
	void SetHideWorld(int kinds);
	[[nodiscard]] int HideWorld();
	// The game's own monsters, NPCs and animals near enough to be in memory (for clicking one to edit it). Position in photomode
	// axes; kind 1 monster, 2 NPC, 4 animal. Refreshed by a background scan every 3 s while asked.
	struct WorldCharacter { std::uint64_t actor = 0; std::string name; int kind = 0; std::array<float, 3> position{}; float yaw = 0; };
	bool WorldCharacters(std::vector<WorldCharacter>& out);
	void WatchWorld();  // keep that list fresh (call each frame while it may be clicked)
	// The Studio catalog entry for a model name (exact pack, else the longest pack sharing its start), -1 if none.
	[[nodiscard]] int AssetForModel(std::string_view model);
	void MouseLook(float a_dx, float a_dy);  // raw mouse counts while floating
	void SetFlyScale(double a_move, double a_look);  // x the flight speed (4 m/s) and the mouse look (1 = default)
	void SetFloorLimit(bool a_on, double a_floorZ);  // floor clamp enforced inside the flight loop (zero Shift bounce/breakthrough)
	void SetCameraPathActive(bool a_on);  // pauses manual flight/mouse look while a scripted camera path plays
	bool CameraPathActive();
	void SetFlyPaused(bool a_on);         // pauses manual flight/mouse look while a modal window (Keys & Hotkeys) is open
}
