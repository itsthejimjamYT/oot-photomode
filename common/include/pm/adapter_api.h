#pragma once
/*
 * Photomode adapter API (C ABI, version 1).
 *
 * pm_core.dll is game-agnostic: it hooks the swap chain, draws the overlay, handles hotkeys and captures
 * frames. Everything that needs to reach INTO the game (time, camera, HUD, input) comes from an adapter:
 *   - an ENGINE adapter (Unreal, Unity, ...) that works across many games on that engine, or
 *   - a GAME adapter for one specific game (Skyrim, Cyberpunk, Crimson Desert, ...).
 *
 * An adapter is any DLL loaded in the game process that exports:
 *     extern "C" __declspec(dllexport) const PmAdapterV1* PM_GetAdapter(void);
 * pm_core scans the process's modules for that export when it starts and again when asked.
 * Function pointers may be NULL when the adapter can't do that thing; `caps` says what is supported.
 * All calls are made from the game's present (render) thread; adapters must marshal to the game
 * thread themselves if the engine requires it.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PM_ADAPTER_API_VERSION 1

enum PmCaps
{
	PM_CAP_FREEZE = 1u << 0,
	PM_CAP_STEP = 1u << 1,        /* StepGameTime */
	PM_CAP_TIMESCALE = 1u << 2,
	PM_CAP_FREECAM = 1u << 3,
	PM_CAP_FOV = 1u << 4,
	PM_CAP_HUD = 1u << 5,
	PM_CAP_CAMERA_READ = 1u << 6, /* GetCamera */
	PM_CAP_CAMERA_WRITE = 1u << 7,/* SetCamera (camera paths, DOF jitter) */
	PM_CAP_BLOCK_INPUT = 1u << 8,
	PM_CAP_TRACE = 1u << 9,       /* TraceDistance: autofocus on the focus point */
	PM_CAP_POSE = 1u << 10,       /* character poses (the pose functions at the end of the struct) */
	PM_CAP_BONES = 1u << 11,      /* custom poses: per-bone rotation (EditBones ... SetBoneOffset) */
	PM_CAP_FACE = 1u << 12,       /* face shapes: morph targets (GetMorphCount ... SetMorph) */
	PM_CAP_RESERVED13 = 1u << 13, /* was theater (removed 2026-11-13); never set */
	PM_CAP_RESOLUTION = 1u << 14, /* SetResolution: the game renders at a chosen size (hotsampling) */
	PM_CAP_STUDIO = 1u << 15      /* studio: real lights, reflectors and backdrops placed in the scene (StudioSet ...) */
};

/* World convention for poses (adapters convert from their engine):
 * Z up; yaw in degrees from +X towards +Y; pitch in degrees, positive looks up; roll in degrees.
 * Unreal already matches this (X forward, Y right, Z up). */
typedef struct PmCameraPose
{
	float position[3]; /* engine world units */
	float pitch, yaw, roll; /* degrees */
	float hfovDeg;     /* horizontal FOV actually used for rendering */
	float unitsPerMeter; /* e.g. 100 for Unreal, 70 for Skyrim; 0 if unknown */
} PmCameraPose;

/* A studio item (PM_CAP_STUDIO): a real light placed in the scene, with a visible rig (stand, housing, softbox face) that
 * can be hidden, or a backdrop. Lights shine along (pitch, yaw), as the camera looks. */
typedef struct PmStudioLight
{
	int   type;          /* 0 spot, 1 fresnel, 2 softbox, 3 bulb, 4 reflector (bounce card), 5 backdrop (seamless wall + floor),
	                        6 prop (a copy of a scene object: `depth` = its PropFromFocus index, `width` = scale, 1 = as found) */
	float position[3];   /* world units */
	float pitch, yaw;    /* degrees: the way it shines (backdrop: the way its face looks) */
	float intensity;     /* candela (backdrop: unused) */
	float kelvin;        /* colour temperature; 0 = colour only */
	float color[3];      /* linear RGB (lights: a gel over the temperature; backdrop: its colour) */
	float width, height; /* softbox / reflector / backdrop size, world units */
	float coneDeg;       /* spot / fresnel outer cone, full angle */
	float softness;      /* 0..1: source size (spot, bulb) or barn doors (softbox) */
	int   shadows;       /* cast shadows */
	float floorZ;        /* the floor under it (world Z), for its stand; the backdrop's floor */
	float haze;          /* volumetric scattering (beams in fog): 0 = the engine default (1), up to about 8 */
	float depth;         /* backdrop: how far its floor sweep comes forward (world units; 0 = its height / 2) */
} PmStudioLight;

typedef struct PmAdapterV1
{
	uint32_t    structSize;   /* sizeof(PmAdapterV1) */
	uint32_t    apiVersion;   /* PM_ADAPTER_API_VERSION */
	const char* name;         /* "Unreal Engine 5.4", "Skyrim SE", ... */
	uint32_t    caps;         /* PmCaps bits */

	void (*OnPresent)(void);  /* every frame, before pm_core's own work */

	void (*SetFrozen)(int frozen);
	int (*IsFrozen)(void);
	/* While frozen: advance about `seconds` of game time, then freeze again. */
	void (*StepGameTime)(float seconds);
	int (*IsStepping)(void);   /* non-zero until the step has been rendered */

	void (*SetTimeScale)(float scale);
	float (*GetTimeScale)(void);

	void (*SetFreeCamera)(int enabled);
	int (*IsFreeCamera)(void);

	void (*SetHorizontalFov)(float degrees); /* <= 0 restores the game's own FOV */

	int (*GetCamera)(PmCameraPose* out);       /* non-zero on success */
	void (*SetCamera)(const PmCameraPose* pose); /* free camera only */

	void (*SetHudVisible)(int visible);
	int (*IsHudVisible)(void);

	void (*SetGameInputBlocked)(int blocked); /* while the overlay has focus */

	/* Distance in world units from the camera to the first surface under screen point (u, v), both 0..1 with a
	 * top-left origin. <= 0 if nothing was hit. Used for autofocus. */
	float (*TraceDistance)(float u, float v);

	/* ---- appended later in version 1: check structSize before using anything below ---- */

	/* Poses: hold one of the character's animations at a chosen point, like a photo-mode pose.
	 * RequestPoses makes a new list of the animations usable on the target (0 = the player's character,
	 * 1 = the character under the focus point); it is built on the game thread, so GetPoseCount returns -1 until
	 * it is ready (0 = no character or no animations). GetPoseTarget/GetPoseName copy a UTF-8 name and return its
	 * length. SetPose holds animation `index` at `position` (0..1 of its length); index < 0 gives the character its
	 * own animation back. */
	void (*RequestPoses)(int target);
	int (*GetPoseCount)(void);
	int (*GetPoseName)(int index, char* out, int outSize);
	int (*GetPoseTarget)(char* out, int outSize);
	void (*SetPose)(int index, float position);

	/* Custom poses (PM_CAP_BONES): EditBones(1) starts editing from the character's current pose (the pose target's,
	 * else the player's); calling it again re-bases on the current pose; EditBones(0) gives the character back.
	 * GetBoneCount is -1 until editing has started. SetBoneOffset rotates one bone in its own axes (degrees) relative
	 * to the pose editing started from, replacing that bone's previous offset; bone NULL clears every offset. */
	void (*EditBones)(int enable);
	int (*GetBoneCount)(void);
	int (*GetBoneName)(int index, char* out, int outSize);
	void (*SetBoneOffset)(const char* bone, float pitch, float yaw, float roll);

	/* On-screen posing (also PM_CAP_BONES; check structSize): TrackBones picks the bones (GetBoneName indices) whose
	 * world positions are refreshed every tick for GetBoneWorld (non-zero when valid). GetBoneParent gives the parent
	 * index (-1 for the root). RotateBoneWorld turns a bone by `degrees` about a WORLD axis (right-handed about the
	 * axis in the engine's world space); the adapter folds it into that bone's offset, readable with GetBoneOffset. */
	void (*TrackBones)(const int* indices, int count);
	int (*GetBoneWorld)(int index, float out[3]);
	int (*GetBoneParent)(int index);
	void (*RotateBoneWorld)(const char* bone, float axisX, float axisY, float axisZ, float degrees);
	int (*GetBoneOffset)(const char* bone, float out[3]);

	/* Rotation gizmo (also PM_CAP_BONES; check structSize): a tracked bone's own X, Y, Z axes in world space
	 * (9 floats, X axis first). Non-zero when valid. */
	int (*GetBoneWorldAxes)(int index, float axes[9]);

	/* Face (PM_CAP_FACE; check structSize): the pose target's morph targets (blend shapes). GetMorphCount is -1 until
	 * the list exists (made with RequestPoses or EditBones). SetMorph sets one shape's weight (0..1, more allowed);
	 * name NULL clears every weight set this way. */
	int (*GetMorphCount)(void);
	int (*GetMorphName)(int index, char* out, int outSize);
	void (*SetMorph)(const char* name, float weight);

	/* Seven slots that held theater (record / replay) functions, removed 2026-11-13. Kept so the struct layout and
	 * every later offset stay the same for adapters built before; always NULL, never called. */
	void* reservedTheater1[7];

	/* Resolution (PM_CAP_RESOLUTION): render at w x h (the window follows); 0, 0 restores the game's own. */
	void (*SetResolution)(int w, int h);

	/* Three slots that held theater target functions, removed 2026-11-13 (layout kept; always NULL). */
	void* reservedTheater2[3];

	/* Studio (PM_CAP_STUDIO; check structSize): StudioSet creates or updates item `id` (0..31); NULL removes it.
	 * StudioClear removes every item. StudioShowRigs(0) hides the stands, housings and panels (the light stays), so
	 * they are never in the shot; backdrops always show. */
	void (*StudioSet)(int id, const PmStudioLight* item);
	void (*StudioClear)(void);
	void (*StudioShowRigs)(int show);

	/* Line traces (PM_CAP_TRACE; check structSize), for keeping camera moves out of walls: RequestTraces queues `count`
	 * segments (6 floats each: from xyz, to xyz; at most 64) to be traced on the game thread (characters ignored);
	 * GetTraces returns 1 once they are done and fills out[i] with the hit fraction along segment i (1 = clear). */
	void (*RequestTraces)(const float* segments, int count);
	int (*GetTraces)(float* out, int count);

	/* View roll (check structSize): the rendered view is rolled by this many degrees on top of the camera's own roll
	 * (90 = sideways, for vertical photos at the full long side of the frame; 0 = off). Everything else stays upright:
	 * GetCamera, SetCamera and the free camera's controls use the camera without it. TraceDistance's (u, v) is in the
	 * rendered (rolled) image. */
	void (*SetViewRoll)(float degrees);

	/* Characters (check structSize), for lights attached to people: the characters near the camera now, the player's
	 * first (refreshed by the adapter about once a second). CharacterPose gives the head (or centre) in world space and
	 * the way the character faces (yaw, degrees). reservedTheater3 held a theater function (removed 2026-11-13;
	 * layout kept; always NULL). */
	int (*CharacterCount)(void);
	int (*CharacterName)(int index, char* out, int outSize);
	int (*CharacterPose)(int index, float head[3], float* yaw);
	void* reservedTheater3;

	/* Moving the pose target (check structSize), like Cyberpunk's photo mode: shift the character (or the player when
	 * nothing has been picked) by world units and turn it by degrees, teleporting (no collision). ResetPoseTarget puts
	 * every moved character back where it was. */
	void (*MovePoseTarget)(float dx, float dy, float dz, float dyaw);
	void (*ResetPoseTarget)(void);

	/* Props (check structSize): the object under the last autofocus point is added to the adapter's prop list; returns
	 * its index for a type-6 studio item (and writes its name), or -1 when the focus point isn't on a copyable object. */
	int (*PropFromFocus)(char* name, int nameSize);
} PmAdapterV1;

typedef const PmAdapterV1* (*PmGetAdapterFn)(void);

#ifdef __cplusplus
}
#endif
