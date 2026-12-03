#pragma once
// Finds a loaded engine/game adapter (any module exporting PM_GetAdapter) and wraps it with null checks.
#include "pm/adapter_api.h"
#include "HudFilter.h"
#include "TimeHook.h"
#include "UniversalCamera.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

namespace pm
{
	class Adapter
	{
	public:
		bool Find(bool a_quiet = false);  // scans loaded modules; true if one was found

		[[nodiscard]] bool        Loaded() const { return _a != nullptr; }
		// Has = the adapter, or photomode's universal fallback (clock scaling, HUD draw filter) while that is switched on
		[[nodiscard]] bool        Has(std::uint32_t a_cap) const { return Native(a_cap) || Universal(a_cap); }
		[[nodiscard]] bool        Native(std::uint32_t a_cap) const { return _a && (_a->caps & a_cap); }
		[[nodiscard]] bool        Universal(std::uint32_t a_cap) const
		{
			// time: all or nothing, so an adapter's freeze is never mixed with a clock-scaling step
			return ((a_cap & (PM_CAP_FREEZE | PM_CAP_STEP | PM_CAP_TIMESCALE)) && !Native(PM_CAP_FREEZE) && timehook::Enabled()) ||
				((a_cap & PM_CAP_HUD) && hud::Enabled()) ||
				// camera: the patched-vertex-shader free camera (UniversalCamera.h), only where no adapter flies one
				((a_cap & (PM_CAP_FREECAM | PM_CAP_CAMERA_READ | PM_CAP_CAMERA_WRITE)) && !Native(PM_CAP_FREECAM) && ucam::Enabled());
		}
		[[nodiscard]] std::string Name() const { return _a && _a->name ? _a->name : "none"; }
		[[nodiscard]] std::string ModuleName() const { return _module; }
		[[nodiscard]] void*       Module() const { return _handle; }

		void  OnPresent() const { if (_a && _a->OnPresent) _a->OnPresent(); }
		void  SetFrozen(bool f) const { if (Native(PM_CAP_FREEZE)) { if (_a->SetFrozen) _a->SetFrozen(f); } else if (Universal(PM_CAP_FREEZE)) timehook::SetFrozen(f); }
		bool  IsFrozen() const { return Native(PM_CAP_FREEZE) ? _a->IsFrozen && _a->IsFrozen() : Universal(PM_CAP_FREEZE) && timehook::Frozen(); }
		void  StepGameTime(float s) const { if (Native(PM_CAP_STEP)) { if (_a->StepGameTime) _a->StepGameTime(s); } else if (Universal(PM_CAP_STEP)) timehook::Step(s); }
		bool  IsStepping() const { return Native(PM_CAP_STEP) ? _a->IsStepping && _a->IsStepping() : Universal(PM_CAP_STEP) && timehook::Stepping(); }
		void  SetTimeScale(float s) const { if (Native(PM_CAP_TIMESCALE)) { if (_a->SetTimeScale) _a->SetTimeScale(s); } else if (Universal(PM_CAP_TIMESCALE)) timehook::SetScale(s); }
		void  SetFreeCamera(bool e) const { if (Native(PM_CAP_FREECAM)) { if (_a->SetFreeCamera) _a->SetFreeCamera(e); } else if (Universal(PM_CAP_FREECAM)) ucam::SetFloating(e); }
		bool  IsFreeCamera() const { return Native(PM_CAP_FREECAM) ? _a->IsFreeCamera && _a->IsFreeCamera() : Universal(PM_CAP_FREECAM) && ucam::Floating(); }
		void  SetHorizontalFov(float d) const { if (Has(PM_CAP_FOV) && _a->SetHorizontalFov) _a->SetHorizontalFov(d); }
		bool  GetCamera(PmCameraPose& p) const { return Native(PM_CAP_CAMERA_READ) ? _a->GetCamera && _a->GetCamera(&p) : Universal(PM_CAP_CAMERA_READ) && ucam::GetPose(p); }
		void  SetHudVisible(bool v) const { if (Native(PM_CAP_HUD)) { if (_a->SetHudVisible) _a->SetHudVisible(v); } else if (Universal(PM_CAP_HUD)) hud::SetHidden(!v); }
		bool  IsHudVisible() const { return Native(PM_CAP_HUD) ? !_a->IsHudVisible || _a->IsHudVisible() : !(Universal(PM_CAP_HUD) && hud::Hidden()); }
		void  SetGameInputBlocked(bool b) const { if (Has(PM_CAP_BLOCK_INPUT) && _a->SetGameInputBlocked) _a->SetGameInputBlocked(b); }
		void  SetCamera(const PmCameraPose& p) const { if (Native(PM_CAP_CAMERA_WRITE)) { if (_a->SetCamera) _a->SetCamera(&p); } else if (Universal(PM_CAP_CAMERA_WRITE)) ucam::SetPose(p); }
		float TraceDistance(float u, float v) const { return Has(PM_CAP_TRACE) && _a->TraceDistance ? _a->TraceDistance(u, v) : 0.0F; }
		bool  IsTimeScaleKnown() const { return Native(PM_CAP_TIMESCALE) && _a->GetTimeScale; }

		// poses (newer adapters only: the struct must reach SetPose)
		[[nodiscard]] bool CanPose() const { return Has(PM_CAP_POSE) && _a->structSize >= offsetof(PmAdapterV1, SetPose) + sizeof(void*) && _a->SetPose; }
		void RequestPoses(int target) const { if (CanPose()) _a->RequestPoses(target); }
		int  GetPoseCount() const { return CanPose() ? _a->GetPoseCount() : 0; }
		std::string GetPoseName(int i) const { return Str([&](char* b, int n) { return _a->GetPoseName(i, b, n); }); }
		std::string GetPoseTarget() const { return Str([&](char* b, int n) { return _a->GetPoseTarget(b, n); }); }
		void SetPose(int i, float pos) const { if (CanPose()) _a->SetPose(i, pos); }

		// custom poses (bone editing; newer adapters only)
		[[nodiscard]] bool CanEditBones() const { return Has(PM_CAP_BONES) && _a->structSize >= offsetof(PmAdapterV1, SetBoneOffset) + sizeof(void*) && _a->SetBoneOffset; }
		void EditBones(bool on) const { if (CanEditBones()) _a->EditBones(on ? 1 : 0); }
		int  GetBoneCount() const { return CanEditBones() ? _a->GetBoneCount() : -1; }
		std::string GetBoneName(int i) const { return CanEditBones() ? Str([&](char* b, int n) { return _a->GetBoneName(i, b, n); }) : std::string(); }
		void SetBoneOffset(const char* bone, float p, float y, float r) const { if (CanEditBones()) _a->SetBoneOffset(bone, p, y, r); }

		// on-screen posing
		[[nodiscard]] bool CanPoseOnScreen() const { return CanEditBones() && _a->structSize >= offsetof(PmAdapterV1, GetBoneOffset) + sizeof(void*) && _a->GetBoneOffset; }
		void TrackBones(const std::vector<int>& idx) const { if (CanPoseOnScreen()) _a->TrackBones(idx.data(), static_cast<int>(idx.size())); }
		bool GetBoneWorld(int i, float out[3]) const { return CanPoseOnScreen() && _a->GetBoneWorld(i, out) != 0; }
		int  GetBoneParent(int i) const { return CanPoseOnScreen() ? _a->GetBoneParent(i) : -1; }
		void RotateBoneWorld(const std::string& bone, float ax, float ay, float az, float deg) const { if (CanPoseOnScreen()) _a->RotateBoneWorld(bone.c_str(), ax, ay, az, deg); }
		bool GetBoneOffset(const std::string& bone, float out[3]) const { return CanPoseOnScreen() && _a->GetBoneOffset(bone.c_str(), out) != 0; }
		[[nodiscard]] bool HasGizmo() const { return CanPoseOnScreen() && _a->structSize >= offsetof(PmAdapterV1, GetBoneWorldAxes) + sizeof(void*) && _a->GetBoneWorldAxes; }
		bool GetBoneWorldAxes(int i, float axes[9]) const { return HasGizmo() && _a->GetBoneWorldAxes(i, axes) != 0; }

		// face shapes (morph targets)
		[[nodiscard]] bool CanFace() const { return Has(PM_CAP_FACE) && _a->structSize >= offsetof(PmAdapterV1, SetMorph) + sizeof(void*) && _a->SetMorph; }
		int  GetMorphCount() const { return CanFace() ? _a->GetMorphCount() : -1; }
		std::string GetMorphName(int i) const { return CanFace() ? Str([&](char* b, int n) { return _a->GetMorphName(i, b, n); }) : std::string(); }
		void SetMorph(const char* name, float w) const { if (CanFace()) _a->SetMorph(name, w); }

		// studio: real lights in the scene
		[[nodiscard]] bool CanStudio() const { return Has(PM_CAP_STUDIO) && _a->structSize >= offsetof(PmAdapterV1, StudioShowRigs) + sizeof(void*) && _a->StudioShowRigs; }
		void StudioSet(int id, const PmStudioLight* l) const { if (CanStudio()) _a->StudioSet(id, l); }
		void StudioClear() const { if (CanStudio()) _a->StudioClear(); }
		void StudioShowRigs(bool show) const { if (CanStudio()) _a->StudioShowRigs(show ? 1 : 0); }
		[[nodiscard]] bool CanProps() const { return CanStudio() && _a->structSize >= offsetof(PmAdapterV1, PropFromFocus) + sizeof(void*) && _a->PropFromFocus; }
		int PropFromFocus(std::string& name) const
		{
			if (!CanProps()) return -1;
			char b[256]{};
			const int i = _a->PropFromFocus(b, sizeof(b));
			name = b;
			return i;
		}
		// segment traces (async: request, then poll); unused since the theater's motion presets went, kept for camera moves
		[[nodiscard]] bool CanTraceSegments() const { return _a && _a->structSize >= offsetof(PmAdapterV1, GetTraces) + sizeof(void*) && _a->GetTraces; }
		void RequestTraces(const std::vector<float>& seg) const { if (CanTraceSegments()) _a->RequestTraces(seg.data(), static_cast<int>(seg.size() / 6)); }
		bool GetTraces(std::vector<float>& out) const { return CanTraceSegments() && _a->GetTraces(out.data(), static_cast<int>(out.size())) != 0; }
		// view roll (vertical frames rendered sideways)
		[[nodiscard]] bool CanViewRoll() const { return Native(PM_CAP_FREECAM) && _a->structSize >= offsetof(PmAdapterV1, SetViewRoll) + sizeof(void*) && _a->SetViewRoll; }
		void SetViewRoll(float deg) const { if (CanViewRoll()) _a->SetViewRoll(deg); }
		// characters near the camera (lights attached to people)
		[[nodiscard]] bool HasCharacters() const { return _a && _a->structSize >= offsetof(PmAdapterV1, CharacterPose) + sizeof(void*) && _a->CharacterPose; }
		int  CharacterCount() const { return HasCharacters() ? _a->CharacterCount() : 0; }
		std::string CharacterName(int i) const
		{
			if (!HasCharacters()) return {};
			char      buf[256]{};
			const int n = _a->CharacterName(i, buf, static_cast<int>(sizeof(buf)));
			return std::string(buf, static_cast<std::size_t>(std::clamp(n, 0, static_cast<int>(sizeof(buf)) - 1)));
		}
		bool CharacterPose(int i, float head[3], float& yaw) const { return HasCharacters() && _a->CharacterPose(i, head, &yaw) != 0; }
		// moving the posed character
		[[nodiscard]] bool CanMoveCharacter() const { return CanPose() && _a->structSize >= offsetof(PmAdapterV1, ResetPoseTarget) + sizeof(void*) && _a->MovePoseTarget; }
		void MovePoseTarget(float dx, float dy, float dz, float dyaw) const { if (CanMoveCharacter()) _a->MovePoseTarget(dx, dy, dz, dyaw); }
		void ResetPoseTarget() const { if (CanMoveCharacter() && _a->ResetPoseTarget) _a->ResetPoseTarget(); }
		// resolution (hotsampling in games that ignore window size)
		[[nodiscard]] bool CanSetResolution() const { return Has(PM_CAP_RESOLUTION) && _a->structSize >= offsetof(PmAdapterV1, SetResolution) + sizeof(void*) && _a->SetResolution; }
		void SetResolution(int w, int h) const { if (CanSetResolution()) _a->SetResolution(w, h); }

	private:
		template <class F>
		std::string Str(F f) const
		{
			if (!_a) return {};  // callers check their own capability
			char      buf[256]{};
			const int n = f(buf, static_cast<int>(sizeof(buf)));
			return std::string(buf, static_cast<std::size_t>(std::clamp(n, 0, static_cast<int>(sizeof(buf)) - 1)));
		}
		const PmAdapterV1* _a = nullptr;
		std::string        _module;
		void*              _handle = nullptr;  // the adapter's own module (many UE4SS mods are all called main.dll)
	};
}
