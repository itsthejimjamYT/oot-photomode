// The pose bank builder (Advanced Settings > Build Pose Bank): makes poses.pmbank on the player's own install, from their
// own game. The bank is game data, so it is never shipped; this builds it the way the lab scripts did (scratch\lod\bank.py,
// ownface.py), the same steps and timings:
//   - every character with pose / expression tables: spawned alone, its default (rest) recorded 4 s, then each pose played
//     5 s and each expression 4 s; of the samples at least 60 % as far from the rest as the farthest one, the one closest to
//     all the others is kept (ESTIMATE of a rule; the values themselves are the game's);
//   - the characters known to have their own faces (the list below, measured in the lab): the common faces through the
//     face graph (steady part after 0.8 s, kept if they move the face at all) and the blink.
// Nothing is written until every character is done: the new file goes to poses.pmbank.tmp, then replaces the old one.
// While it runs the bank is switched off (clips play as clips) and nothing is held; Cancel or closing the camera puts that back.
#include "HookshotAdapter.h"
#include "Log.h"
#include "Photomode.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace pm
{
	struct PoseBankBuilder
	{
		enum class Phase { Clear, Spawn, Appear, Settle, Rest, ClipRec, ClipBack, OwnDefault, OwnRec, BlinkDefault, BlinkRec, Done };
		struct Job { int asset = -1; bool own = false; };
		std::vector<Job> jobs;
		std::size_t job = 0;
		Phase phase = Phase::Clear;
		double until = 0, deadline = 0;
		std::uint64_t actor = 0;
		int step = 0;            // clip: 1.. poses then expressions; own: index into kCommon
		std::vector<hookshot::BankBone> bones;
		std::vector<int> body, face, keep, lids;
		std::vector<std::array<float, 12>> rest;
		double blinkDist = 0;
		std::vector<std::array<float, 12>> blink;
		std::vector<std::string> out;                 // this character's lines
		std::map<std::string, std::string> clipText, ownText;  // by pack: the joined file's order
		int stored = 0, skipped = 0;
		int charStored = 0;      // stored for the character being recorded
		bool retried = false;    // it was placed again once after storing nothing
	};

	namespace
	{
		constexpr const char* kCommon[]{ "Face_Def_Joy_Wait", "Face_Def_Sad_Wait", "Face_Def_Angry_Wait", "Face_Def_Surprise_Wait", "Face_Def_Think_Wait", "Face_Damage" };
		constexpr const char* kBlink = "Face_Eye_Blink";
		// Characters whose own face graph answers the common faces (lab survey, ownface.py over the whole catalog, 2026-11-28).
		constexpr const char* kOwnFaces[]{ "Npc_Gerudo_Nabooru_Adult", "Npc_Goron_001_Child", "Npc_Goron_Darunia_Adult", "Npc_Hylia_Impa_Child",
			"Npc_Hylia_Malon_Adult", "Npc_Hylia_Malon_Child", "Npc_Hylia_Sheik_Adult", "Npc_Hylia_Soldier_001", "Npc_Hylia_Talon_Child",
			"Npc_Hylia_Zelda_Adult", "Npc_Hylia_Zelda_Child", "Npc_Kokiri_Fado_Child", "Npc_Kokiri_Mido_Child", "Npc_Kokiri_Saria_Child",
			"Npc_Zora_Ruto_Adult_001", "Npc_Zora_Ruto_Child_001" };

		using Frames = std::vector<hookshot::BankFrame>;
		using Matrix = std::vector<std::array<float, 12>>;

		double Dist(const Matrix& a, const Matrix& b, const std::vector<int>& idx)
		{
			double d = 0;
			for (int i : idx)
				for (int k = 0; k < 12; ++k) {
					const double x = static_cast<double>(a[static_cast<std::size_t>(i)][static_cast<std::size_t>(k)]) - b[static_cast<std::size_t>(i)][static_cast<std::size_t>(k)];
					d += x * x;
				}
			return d;
		}
		// the sample closest to all the others
		std::size_t Medoid(const Frames& rows, const std::vector<std::size_t>& pick, const std::vector<int>& idx)
		{
			std::size_t best = pick.front();
			double bestSum = -1;
			for (std::size_t i : pick) {
				double sum = 0;
				for (std::size_t j : pick) sum += Dist(rows[i].m, rows[j].m, idx);
				if (bestSum < 0 || sum < bestSum) bestSum = sum, best = i;
			}
			return best;
		}
		void Lines(std::vector<std::string>& out, const Matrix& m, const std::vector<hookshot::BankBone>& bones, const std::vector<int>& idx)
		{
			for (int i : idx) {
				std::string line = "b " + bones[static_cast<std::size_t>(i)].name;
				char num[32];
				for (float v : m[static_cast<std::size_t>(i)]) {
					std::snprintf(num, sizeof num, " %.7g", static_cast<double>(v));
					line += num;
				}
				out.push_back(std::move(line));
			}
		}
	}

	bool Photomode::PoseBankBuilding() const { return _bankBuild && _bankBuild->phase != PoseBankBuilder::Phase::Done; }

	std::string Photomode::PoseBankBuildStatus() const
	{
		if (PoseBankBuilding()) {
			const auto& b = *_bankBuild;
			const auto& assets = hookshot::SceneAssets();
			const auto& j = b.jobs[std::min(b.job, b.jobs.size() - 1)];
			return std::format("{}/{} {} (click: cancel)", b.job + 1, b.jobs.size(), assets[static_cast<std::size_t>(j.asset)].label);
		}
		std::error_code ec;
		return std::filesystem::exists(hookshot::PoseBankPath(), ec) ? "built (click: rebuild)" : "not built yet";
	}

	void Photomode::StartPoseBankBuild(const std::string& only)
	{
		if (PoseBankBuilding()) { CancelPoseBankBuild("cancelled"); return; }
		if (!_cameraOn) { Notify("Open the camera first: the pose bank is built from characters placed in front of it.", true); return; }
		if (!hookshot::CanBuildScene()) { Notify("The pose bank needs Longshot's Studio characters.", true); return; }
		if (!_sceneActors.empty()) { Notify("Remove the Studio characters first: building the pose bank needs an empty scene.", true); return; }
		if (TimeFrozen()) { Notify("Unfreeze time first: the poses are recorded while the game plays them.", true); return; }
		auto b = std::make_shared<PoseBankBuilder>();
		const auto& assets = hookshot::SceneAssets();
		for (std::size_t i = 0; i < assets.size(); ++i)
			if (!assets[i].editOnly && assets[i].category != hookshot::SceneCategory::Item && (assets[i].poses.size() > 1 || assets[i].expressions.size() > 1)) b->jobs.push_back({ static_cast<int>(i), false });
		for (const char* pack : kOwnFaces)
			for (std::size_t i = 0; i < assets.size(); ++i)
				if (assets[i].pack == pack) { b->jobs.push_back({ static_cast<int>(i), true }); break; }
		if (!only.empty())  // (test: only the characters whose pack contains this; the file then holds only them)
			std::erase_if(b->jobs, [&](const PoseBankBuilder::Job& j) { return assets[static_cast<std::size_t>(j.asset)].pack.find(only) == std::string::npos; });
		if (b->jobs.empty()) { Notify("No characters with poses were found.", true); return; }
		_bankBuild = std::move(b);
		hookshot::SetPoseBankBuilding(true);
		log::Info("pose bank: building from {} characters into {}", _bankBuild->jobs.size(), hookshot::PoseBankPath().string());
		Notify(std::format("Building the pose bank: {} characters, about {} minutes. Keep the camera open and time running.",
			_bankBuild->jobs.size(), 1 + static_cast<int>(_bankBuild->jobs.size()) / 2));
	}

	void Photomode::CancelPoseBankBuild(const char* why)
	{
		if (!_bankBuild) return;
		const auto id = _bankBuild->actor;
		_bankBuild.reset();
		hookshot::Command("facecmd off");
		hookshot::SetPoseBankBuilding(false);  // the old bank (if any) is still the one in use
		std::erase_if(_sceneActors, [id](const hookshot::SceneActor& s) { return id && s.id == id; });
		_sceneActorSel = 0, _sceneEditing = false;
		log::Info("pose bank: {} (nothing written)", why);
		Notify(std::format("Pose bank {}: nothing was changed.", why), true);
	}

	void Photomode::UpdatePoseBankBuild()
	{
		if (!PoseBankBuilding()) return;
		if (!_cameraOn) { CancelPoseBankBuild("stopped (the camera was closed)"); return; }
		const auto keepAlive = _bankBuild;  // (a failed write cancels, which drops _bankBuild while this runs)
		auto& b = *keepAlive;
		const double now = NowSeconds();
		if (now < b.until) return;
		const auto& assets = hookshot::SceneAssets();
		const auto& job = b.jobs[b.job];
		const auto& asset = assets[static_cast<std::size_t>(job.asset)];
		auto* actor = [&]() -> hookshot::SceneActor* {
			for (auto& s : _sceneActors) if (s.id == b.actor && b.actor) return &s;
			return nullptr;
		}();
		Frames rows;
		auto take = [&] { hookshot::BankCaptureTake(b.bones, rows); return rows.size(); };
		auto next = [&] {
			std::erase_if(_sceneActors, [&](const hookshot::SceneActor& s) { return s.id == b.actor; });
			b.actor = 0, _sceneActorSel = 0;
			hookshot::BankCaptureStart(0);
			hookshot::Command("facecmd off");
			b.charStored = 0, b.retried = false;
			if (++b.job < b.jobs.size()) { b.phase = PoseBankBuilder::Phase::Clear; return; }
			// everything recorded: write the new bank next to pm_core.dll, then use it
			std::string text = "pmbank 1\n";
			for (const auto* part : { &b.clipText, &b.ownText })
				for (const auto& [pack, t] : *part) text += t + "\n";
			const auto path = hookshot::PoseBankPath();
			auto tmp = path;
			tmp += L".tmp";
			{
				std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
				f << text;
				if (!f) { CancelPoseBankBuild("could not be written"); return; }
			}
			std::error_code ec;
			std::filesystem::rename(tmp, path, ec);
			if (ec) { CancelPoseBankBuild("could not be written"); return; }
			b.phase = PoseBankBuilder::Phase::Done;
			hookshot::SetPoseBankBuilding(false);
			hookshot::ReloadPoseBank();
			log::Info("pose bank: written ({} poses and faces, {} not stored, {} KB) to {}", b.stored, b.skipped, text.size() / 1024, path.string());
			Notify(std::format("Pose bank built: {} poses and faces.", b.stored));
		};
		// one recorded clip -> its still moment (bank.py)
		auto keepClip = [&](const std::vector<int>& idx, std::string header, double from, double share, double minPeak) {
			std::vector<std::size_t> pick;
			std::vector<double> ds(rows.size());
			double top = 0;
			for (std::size_t i = 0; i < rows.size(); ++i)
				if (rows[i].m.size() == b.rest.size() && rows[i].t > from) ds[i] = Dist(rows[i].m, b.rest, idx), top = std::max(top, ds[i]);
			for (std::size_t i = 0; i < rows.size(); ++i)
				if (rows[i].m.size() == b.rest.size() && rows[i].t > from && ds[i] >= share * top) pick.push_back(i);
			if (pick.empty() || idx.empty()) { ++b.skipped; log::Info("pose bank:   {}: {} samples, nothing to keep", header, rows.size()); return; }
			const auto m = Medoid(rows, pick, idx);
			const double kept = Dist(rows[m].m, b.rest, idx);
			const bool skip = (minPeak > 0 && top < minPeak) || (minPeak <= 0 && kept < -minPeak);
			log::Info("pose bank:   {}: {} samples, peak {:.4f}, kept {:.4f} at {:.2f} s{}", header, rows.size(), top, kept, rows[m].t, skip ? ": NOT stored" : "");
			if (skip) { ++b.skipped; return; }
			b.out.push_back(std::move(header));
			Lines(b.out, rows[m].m, b.bones, idx);
			++b.stored, ++b.charStored;
		};
		// A character that stored nothing did not move (seen when the camera was far from Link: the game does not animate a
		// character placed there). Place it again once; if it still does not move, stop and write nothing, so a bank is never
		// replaced by an emptier one.
		auto finishCharacter = [&](std::map<std::string, std::string>& texts) {
			if (b.charStored == 0) {
				if (!b.retried) {
					log::Info("pose bank: {} stored nothing: placing it again", asset.pack);
					std::erase_if(_sceneActors, [&](const hookshot::SceneActor& s) { return s.id == b.actor; });
					b.actor = 0, _sceneActorSel = 0;
					hookshot::BankCaptureStart(0);
					hookshot::Command("facecmd off");
					b.retried = true;
					b.phase = PoseBankBuilder::Phase::Clear;
					return;
				}
				CancelPoseBankBuild("stopped: the characters do not move here (open the camera close to Link, somewhere open, and try again)");
				return;
			}
			texts[asset.pack] = [&] { std::string t; for (const auto& l : b.out) { if (!t.empty()) t += '\n'; t += l; } return t; }();
			next();
		};
		auto watchBlink = [&] {
			for (const auto& r : rows)
				if (r.m.size() == b.rest.size() && !b.lids.empty()) {
					const double d = Dist(r.m, b.rest, b.lids);
					if (d > b.blinkDist) b.blinkDist = d, b.blink = r.m;
				}
		};
		using P = PoseBankBuilder::Phase;
		switch (b.phase) {
		case P::Clear:
			hookshot::Command("facecmd off");
			b.until = now + 2.5;
			b.phase = P::Spawn;
			break;
		case P::Spawn: {
			_sceneAsset = job.asset;
			const auto before = _sceneActors.size();
			AddSceneActor();
			if (_sceneActors.size() == before) { log::Info("pose bank: {} could not be added: skipped", asset.pack); next(); break; }
			_sceneActors.back().idleAnim = true;
			b.actor = _sceneActors.back().id;
			_sceneEditing = false;
			hookshot::BankCaptureStart(b.actor);
			b.deadline = now + 30;  // the slot waits for its model
			b.phase = P::Appear;
			break;
		}
		default:
			break;
		}
		if (b.phase == P::Appear) {
			if (hookshot::BankCaptureCount() == 0) {
				if (now >= b.deadline) { log::Info("pose bank: {} did not appear: skipped", asset.pack); next(); }
				else b.until = now + 0.1;
				return;
			}
			b.until = now + (job.own ? 2.5 : 3.0);
			b.phase = P::Settle;
			return;
		}
		switch (b.phase) {
		case P::Settle:
			take();  // (the way in is not part of the rest)
			b.until = now + (job.own ? 2.5 : 4.0);
			b.phase = P::Rest;
			break;
		case P::Rest: {
			if (!actor || !take()) { log::Info("pose bank: {} went away: skipped", asset.pack); next(); break; }
			const auto n = b.bones.size();
			std::vector<bool> isFace(n);
			for (int pass = 0; pass < 4; ++pass)
				for (std::size_t i = 0; i < n; ++i)
					if (b.bones[i].name == "Face_Root" || (b.bones[i].parent >= 0 && static_cast<std::size_t>(b.bones[i].parent) < n && isFace[static_cast<std::size_t>(b.bones[i].parent)])) isFace[i] = true;
			b.body.clear(), b.face.clear(), b.lids.clear();
			for (std::size_t i = 0; i < n; ++i) {
				const bool ph = b.bones[i].name.starts_with("Ph_");
				if (!isFace[i] && !ph) b.body.push_back(static_cast<int>(i));
				if (isFace[i] && (!job.own || !ph)) b.face.push_back(static_cast<int>(i));
				if (isFace[i] && !ph && b.bones[i].name.starts_with("Eyelid")) b.lids.push_back(static_cast<int>(i));
			}
			b.keep = job.own ? b.face : b.body;
			if (!job.own) b.keep.insert(b.keep.end(), b.face.begin(), b.face.end());
			if (b.keep.empty()) { log::Info("pose bank: {} has no joints to record: skipped", asset.pack); next(); break; }
			std::vector<std::size_t> all;
			for (std::size_t i = 0; i < rows.size(); ++i) if (rows[i].m.size() == n) all.push_back(i);
			b.rest = rows[Medoid(rows, all, b.keep)].m;
			b.out = { std::format("source {} | {}", asset.pack, asset.label) };
			Lines(b.out, b.rest, b.bones, b.keep);
			b.blinkDist = 0, b.blink.clear();
			if (job.own) watchBlink();
			b.step = job.own ? 0 : 1;
			b.phase = job.own ? P::OwnDefault : P::ClipBack;
			b.until = now;
			log::Info("pose bank: {}: {} joints ({} body, {} face)", asset.pack, n, b.body.size(), b.face.size());
			break;
		}
		case P::ClipBack: {  // start the next clip (step 1.. = poses, then expressions)
			const int poses = std::max(0, static_cast<int>(asset.poses.size()) - 1), exprs = std::max(0, static_cast<int>(asset.expressions.size()) - 1);
			const int total = poses + exprs;
			if (!actor) { log::Info("pose bank: {} went away: skipped", asset.pack); next(); break; }
			if (b.step > total) { finishCharacter(b.clipText); break; }
			if (b.step <= poses) actor->pose = b.step;
			else actor->expression = b.step - poses, actor->liveFace = 0;
			take();
			b.until = now + (b.step <= poses ? 5.0 : 4.0);
			b.phase = P::ClipRec;
			break;
		}
		case P::ClipRec: {
			const int poses = std::max(0, static_cast<int>(asset.poses.size()) - 1);
			const bool isPose = b.step <= poses;
			take();
			const auto& clip = isPose ? asset.poses[static_cast<std::size_t>(b.step)] : asset.expressions[static_cast<std::size_t>(b.step - poses)];
			keepClip(isPose ? b.body : b.face, std::format("pose {} | {} | {}", clip.command, clip.label, isPose ? "body" : "face"), -1, 0.6, 1e-4);
			if (actor) { if (isPose) actor->pose = 0; else actor->expression = 0; }
			++b.step;
			b.until = now + 2.0;
			b.phase = P::ClipBack;
			break;
		}
		case P::OwnDefault:
			if (b.step >= static_cast<int>(std::size(kCommon))) { hookshot::Command("facecmd Face_Default 0"); b.until = now + 0.6; b.phase = P::BlinkDefault; break; }
			hookshot::Command("facecmd Face_Default 0");  // back to the default first: a command the graph lacks would keep the last face
			b.until = now + 0.6;
			b.phase = P::OwnRec;
			b.step = b.step | 0x100;  // (marks "the command is not sent yet")
			break;
		case P::OwnRec:
			if (b.step & 0x100) {
				b.step &= 0xFF;
				hookshot::Command(std::format("facecmd {} 0", kCommon[b.step]));
				take();
				b.until = now + 1.7;
				break;
			}
			take();
			watchBlink();
			// the steady face after 0.8 s, kept if it moves the face at all (ESTIMATE of a line: noise ~0.05, the weakest real face 2.0)
			keepClip(b.face, std::format("pose {} | {} | own", kCommon[b.step], kCommon[b.step]), 0.8, 0.0, -0.5);
			++b.step;
			b.phase = P::OwnDefault;
			b.until = now;
			break;
		case P::BlinkDefault:
			hookshot::Command(std::format("facecmd {} 0", kBlink));
			take();
			b.until = now + 1.5;
			b.phase = P::BlinkRec;
			break;
		case P::BlinkRec:
			take();
			watchBlink();
			if (!b.blink.empty() && b.blinkDist > 0.5) {
				b.out.push_back("pose Blink | Blink | blink");
				Lines(b.out, b.blink, b.bones, b.lids);
				++b.stored, ++b.charStored;
			}
			finishCharacter(b.ownText);
			break;
		default:
			break;
		}
	}
}
