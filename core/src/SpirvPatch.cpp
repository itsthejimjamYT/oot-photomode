#include "SpirvPatch.h"

#include <cstring>
#include <set>
#include <unordered_map>

namespace pm::spirv
{
	namespace
	{
		// opcodes / enums used (SPIR-V unified1)
		enum : std::uint32_t
		{
			OpSourceContinued = 2, OpSource = 3, OpSourceExtension = 4, OpName = 5, OpMemberName = 6, OpString = 7, OpExtension = 10,
			OpExtInstImport = 11, OpMemoryModel = 14, OpEntryPoint = 15, OpExecutionMode = 16, OpCapability = 17, OpTypeBool = 20,
			OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeStruct = 30, OpTypePointer = 32, OpConstant = 43, OpFunction = 54,
			OpFunctionEnd = 56, OpVariable = 59, OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpDecorate = 71, OpMemberDecorate = 72,
			OpDecorationGroup = 73, OpGroupDecorate = 74, OpGroupMemberDecorate = 75, OpCompositeConstruct = 80, OpCompositeExtract = 81,
			OpFAdd = 129, OpDot = 148, OpLogicalAnd = 167, OpSelect = 169, OpFOrdEqual = 180, OpFOrdNotEqual = 182, OpReturn = 253,
			OpModuleProcessed = 330, OpExecutionModeId = 331, OpDecorateId = 332, OpDecorateString = 5632, OpMemberDecorateString = 5633,
		};
		constexpr std::uint32_t kMagic = 0x07230203, DecBlock = 2, DecBuiltIn = 11, DecOffset = 35, BuiltInPosition = 0;
		constexpr std::uint32_t ScOutput = 3, ScPushConstant = 9, ScFunction = 7, ModelVertex = 0;

		struct Ins
		{
			std::size_t   at = 0;
			std::uint32_t op = 0, n = 0;
		};

		bool Parse(const std::uint32_t* c, std::size_t words, std::vector<Ins>& out)
		{
			if (!c || words < 5 || c[0] != kMagic) return false;
			for (std::size_t at = 5; at < words;) {
				const std::uint32_t n = c[at] >> 16, op = c[at] & 0xFFFF;
				if (!n || at + n > words) return false;
				out.push_back({ at, op, n });
				at += n;
			}
			return true;
		}

		// OpEntryPoint: model, function, name (literal string), interface ids
		struct Entry
		{
			std::size_t                ins = 0;
			std::uint32_t              model = 0, fn = 0;
			std::string                name;
			std::vector<std::uint32_t> iface;
		};
		Entry ReadEntry(const std::uint32_t* c, const Ins& in, std::size_t idx)
		{
			Entry e;
			e.ins = idx;
			e.model = c[in.at + 1];
			e.fn = c[in.at + 2];
			std::size_t w = in.at + 3;
			const char* s = reinterpret_cast<const char*>(c + w);
			const std::size_t maxBytes = (in.n - 3) * 4;
			const std::size_t len = strnlen(s, maxBytes);
			e.name.assign(s, len);
			w += len / 4 + 1;
			for (; w < in.at + in.n; ++w) e.iface.push_back(c[w]);
			return e;
		}

		bool IsAnnotation(std::uint32_t op)
		{
			return op == OpDecorate || op == OpMemberDecorate || op == OpDecorationGroup || op == OpGroupDecorate || op == OpGroupMemberDecorate ||
				   op == OpDecorateId || op == OpDecorateString || op == OpMemberDecorateString;
		}
		bool IsPreamble(std::uint32_t op)
		{
			return op == OpCapability || op == OpExtension || op == OpExtInstImport || op == OpMemoryModel || op == OpEntryPoint || op == OpExecutionMode ||
				   op == OpExecutionModeId || op == OpString || op == OpSourceExtension || op == OpSource || op == OpSourceContinued || op == OpName ||
				   op == OpMemberName || op == OpModuleProcessed;
		}

		void Emit(std::vector<std::uint32_t>& o, std::uint32_t op, std::initializer_list<std::uint32_t> args)
		{
			o.push_back(static_cast<std::uint32_t>((args.size() + 1) << 16) | op);
			o.insert(o.end(), args.begin(), args.end());
		}
	}

	bool HasVertexEntry(const std::uint32_t* a_code, std::size_t a_words, const char* a_entry)
	{
		std::vector<Ins> ins;
		if (!Parse(a_code, a_words, ins)) return false;
		for (std::size_t i = 0; i < ins.size(); ++i) {
			if (ins[i].op == OpFunction) break;
			if (ins[i].op != OpEntryPoint || ins[i].n < 4) continue;
			const Entry e = ReadEntry(a_code, ins[i], i);
			if (e.model == ModelVertex && (!a_entry || e.name == a_entry)) return true;
		}
		return false;
	}

	bool PatchPositionOutput(const std::uint32_t* c, std::size_t words, const char* a_entry, std::uint32_t a_pushOffset,
		std::vector<std::uint32_t>& a_out, PatchInfo& a_info, std::string& a_why)
	{
		a_info = {};
		std::vector<Ins> ins;
		if (!Parse(c, words, ins)) {
			a_why = "not SPIR-V";
			return false;
		}
		if (a_pushOffset % 16) {
			a_why = "push offset not 16-aligned";
			return false;
		}
		const std::uint32_t version = c[1];
		std::uint32_t       bound = c[3];

		// ---- pass 1: what the module declares --------------------------------------------------------------------
		std::size_t firstFn = ins.size(), lastAnnot = SIZE_MAX, firstNonPre = SIZE_MAX;
		Entry       entry;
		bool        haveEntry = false;
		std::set<std::uint32_t>                                     posVars;   // OpDecorate x BuiltIn Position
		std::vector<std::pair<std::uint32_t, std::uint32_t>>        posMembers; // (struct, member)
		std::unordered_map<std::uint32_t, std::size_t>              def;       // result id -> instruction (types, variables)
		std::vector<std::size_t>                                    pushVars;
		std::uint32_t boolId = 0, intId = 0;
		std::vector<std::size_t> vectors, pointers;
		for (std::size_t i = 0; i < ins.size(); ++i) {
			const Ins& in = ins[i];
			const std::uint32_t* w = c + in.at;
			if (in.op == OpFunction) {
				firstFn = i;
				break;
			}
			if (firstNonPre == SIZE_MAX && !IsPreamble(in.op) && !IsAnnotation(in.op)) firstNonPre = i;
			if (IsAnnotation(in.op)) lastAnnot = i;
			switch (in.op) {
			case OpEntryPoint:
				if (in.n >= 4 && !haveEntry) {
					Entry e = ReadEntry(c, in, i);
					if (e.model == ModelVertex && (!a_entry || e.name == a_entry)) {
						entry = std::move(e);
						haveEntry = true;
					}
				}
				break;
			case OpDecorate:
				if (in.n >= 4 && w[2] == DecBuiltIn && w[3] == BuiltInPosition) posVars.insert(w[1]);
				break;
			case OpMemberDecorate:
				if (in.n >= 5 && w[3] == DecBuiltIn && w[4] == BuiltInPosition) posMembers.emplace_back(w[1], w[2]);
				break;
			case OpTypeBool:
				if (!boolId) boolId = w[1];
				def[w[1]] = i;
				break;
			case OpTypeInt:
				if (in.n >= 4 && w[2] == 32 && !intId) intId = w[1];
				def[w[1]] = i;
				break;
			case OpTypeFloat:
			case OpTypeStruct:
				def[w[1]] = i;
				break;
			case OpTypeVector:
				def[w[1]] = i;
				vectors.push_back(i);
				break;
			case OpTypePointer:
				def[w[1]] = i;
				pointers.push_back(i);
				break;
			case OpVariable:
				if (in.n >= 4) {
					def[w[2]] = i;
					if (w[3] == ScPushConstant) pushVars.push_back(i);
				}
				break;
			default: break;
			}
		}
		if (!haveEntry) {
			a_why = "no vertex entry point";
			return false;
		}
		if (firstFn == ins.size()) {
			a_why = "no functions";
			return false;
		}
		auto at = [&](std::uint32_t id) -> const std::uint32_t* {
			auto it = def.find(id);
			return it == def.end() ? nullptr : c + ins[it->second].at;
		};
		auto isFloat32 = [&](std::uint32_t id) { const auto* w = at(id); return w && (w[0] & 0xFFFF) == OpTypeFloat && (w[0] >> 16) == 3 && w[2] == 32; };
		auto isVec4f = [&](std::uint32_t id) { const auto* w = at(id); return w && (w[0] & 0xFFFF) == OpTypeVector && w[3] == 4 && isFloat32(w[2]); };
		// pointer (storage class, pointee) -> id
		auto findPtr = [&](std::uint32_t sc, std::uint32_t pointee) -> std::uint32_t {
			for (std::size_t i : pointers) {
				const auto* w = c + ins[i].at;
				if (w[2] == sc && w[3] == pointee) return w[1];
			}
			return 0;
		};
		const std::set<std::uint32_t> iface(entry.iface.begin(), entry.iface.end());

		// ---- the position output ----------------------------------------------------------------------------------
		std::uint32_t posVar = 0, posMember = 0, vec4Id = 0;
		bool          member = false;
		for (std::uint32_t v : posVars) {
			const auto* w = at(v);
			if (!w || (w[0] & 0xFFFF) != OpVariable || w[3] != ScOutput || !iface.contains(v)) continue;
			const auto* p = at(w[1]);
			if (!p || (p[0] & 0xFFFF) != OpTypePointer || !isVec4f(p[3])) continue;
			posVar = v;
			vec4Id = p[3];
			break;
		}
		if (!posVar) {
			for (auto [s, m] : posMembers) {
				const auto* sw = at(s);
				if (!sw || (sw[0] & 0xFFFF) != OpTypeStruct || 2 + m >= (sw[0] >> 16) || !isVec4f(sw[2 + m])) continue;
				for (std::uint32_t v : entry.iface) {
					const auto* w = at(v);
					if (!w || (w[0] & 0xFFFF) != OpVariable || w[3] != ScOutput) continue;
					const auto* p = at(w[1]);
					if (p && (p[0] & 0xFFFF) == OpTypePointer && p[3] == s) {
						posVar = v;
						posMember = m;
						vec4Id = sw[2 + m];
						member = true;
						break;
					}
				}
				if (posVar) break;
			}
		}
		if (!posVar) {
			a_why = posVars.empty() && posMembers.empty() ? "no Position output" : "Position output of an unexpected form";
			return false;
		}
		const std::uint32_t floatId = at(vec4Id)[2];

		// ---- the entry function and its returns ---------------------------------------------------------------------
		std::size_t              fnStart = SIZE_MAX;
		std::vector<std::size_t> returns;
		for (std::size_t i = firstFn; i < ins.size(); ++i) {
			if (ins[i].op == OpFunction && ins[i].n >= 3 && c[ins[i].at + 2] == entry.fn) fnStart = i;
			if (fnStart != SIZE_MAX) {
				if (ins[i].op == OpReturn) returns.push_back(i);
				if (ins[i].op == OpFunctionEnd) break;
			}
		}
		if (returns.empty()) {
			a_why = fnStart == SIZE_MAX ? "entry function not found" : "entry function never returns";
			return false;
		}

		// ---- push constant block: the shader's own, or a new one ----------------------------------------------------
		std::uint32_t pcVar = 0, pcStruct = 0, firstRow = 0;
		std::size_t   pcStructIns = SIZE_MAX;
		if (pushVars.size() > 1) {
			a_why = "several push constant blocks";
			return false;
		}
		if (pushVars.size() == 1) {
			const auto* w = c + ins[pushVars[0]].at;
			const auto* p = at(w[1]);
			const auto* s = p ? at(p[3]) : nullptr;
			if (!s || (s[0] & 0xFFFF) != OpTypeStruct) {
				a_why = "push constant block isn't a struct";
				return false;
			}
			pcVar = w[2];
			pcStruct = p[3];
			pcStructIns = def[pcStruct];
			firstRow = (s[0] >> 16) - 2;
			if (def[vec4Id] > pcStructIns) {
				a_why = "vec4 declared after the push constant struct";
				return false;
			}
			a_info.appendedToBlock = true;
		}

		// ---- new declarations -------------------------------------------------------------------------------------
		std::vector<std::uint32_t> decl, annot;
		if (!boolId) Emit(decl, OpTypeBool, { boolId = bound++ });
		std::uint32_t bvec4Id = 0;
		for (std::size_t i : vectors) {
			const auto* w = c + ins[i].at;
			if (w[2] == boolId && w[3] == 4) bvec4Id = w[1];
		}
		if (!bvec4Id) Emit(decl, OpTypeVector, { bvec4Id = bound++, boolId, 4 });
		if (!intId) Emit(decl, OpTypeInt, { intId = bound++, 32, 1 });
		std::uint32_t ptrPcV4 = findPtr(ScPushConstant, vec4Id);
		if (!ptrPcV4) Emit(decl, OpTypePointer, { ptrPcV4 = bound++, ScPushConstant, vec4Id });
		std::uint32_t ptrOutV4 = 0;
		if (member) {
			ptrOutV4 = findPtr(ScOutput, vec4Id);
			if (!ptrOutV4) Emit(decl, OpTypePointer, { ptrOutV4 = bound++, ScOutput, vec4Id });
		}
		bool newVar = false;
		if (!pcVar) {
			pcStruct = bound++;
			Emit(decl, OpTypeStruct, { pcStruct, vec4Id, vec4Id, vec4Id, vec4Id, vec4Id, vec4Id });
			const std::uint32_t ptrS = bound++;
			Emit(decl, OpTypePointer, { ptrS, ScPushConstant, pcStruct });
			pcVar = bound++;
			Emit(decl, OpVariable, { ptrS, pcVar, ScPushConstant });
			Emit(annot, OpDecorate, { pcStruct, DecBlock });
			newVar = true;
		}
		for (std::uint32_t r = 0; r < kRows; ++r) Emit(annot, OpMemberDecorate, { pcStruct, firstRow + r, DecOffset, a_pushOffset + 16 * r });
		std::uint32_t rowIdx[kRows], memberIdx = 0, f0 = bound++, f1 = bound++;
		for (std::uint32_t r = 0; r < kRows; ++r) Emit(decl, OpConstant, { intId, rowIdx[r] = bound++, firstRow + r });
		if (member) Emit(decl, OpConstant, { intId, memberIdx = bound++, posMember });
		Emit(decl, OpConstant, { floatId, f0, 0x00000000u });
		Emit(decl, OpConstant, { floatId, f1, 0x3F800000u });

		// ---- write the module ---------------------------------------------------------------------------------------
		std::vector<std::uint32_t> o;
		o.reserve(words + decl.size() + annot.size() + returns.size() * 96 + 8);
		o.insert(o.end(), c, c + 5);
		const std::size_t annotAfter = lastAnnot != SIZE_MAX ? lastAnnot : SIZE_MAX;
		std::size_t       ri = 0;
		for (std::size_t i = 0; i < ins.size(); ++i) {
			const Ins& in = ins[i];
			const std::uint32_t* w = c + in.at;
			if (annotAfter == SIZE_MAX && i == firstNonPre) o.insert(o.end(), annot.begin(), annot.end());
			if (i == firstFn) o.insert(o.end(), decl.begin(), decl.end());
			if (i == entry.ins && newVar && version >= 0x00010400) {  // SPIR-V 1.4+: every global the entry uses is listed
				o.push_back(((in.n + 1) << 16) | in.op);
				o.insert(o.end(), w + 1, w + in.n);
				o.push_back(pcVar);
			} else if (i == pcStructIns) {  // the shader's own push block grows by our six rows
				o.push_back(((in.n + kRows) << 16) | in.op);
				o.insert(o.end(), w + 1, w + in.n);
				for (std::uint32_t r = 0; r < kRows; ++r) o.push_back(vec4Id);
			} else if (ri < returns.size() && i == returns[ri]) {
				++ri;
				std::uint32_t ptr = posVar;
				if (member) Emit(o, OpAccessChain, { ptrOutV4, ptr = bound++, posVar, memberIdx });
				const std::uint32_t p = bound++;
				Emit(o, OpLoad, { vec4Id, p, ptr });
				std::uint32_t row[kRows];
				for (std::uint32_t r = 0; r < kRows; ++r) {
					const std::uint32_t a = bound++;
					Emit(o, OpAccessChain, { ptrPcV4, a, pcVar, rowIdx[r] });
					Emit(o, OpLoad, { vec4Id, row[r] = bound++, a });
				}
				std::uint32_t d[4];
				for (int k = 0; k < 4; ++k) Emit(o, OpDot, { floatId, d[k] = bound++, row[k], p });
				const std::uint32_t dv = bound++, t = bound++, t2 = bound++, g = bound++, wv = bound++, gc = bound++, wc = bound++, cnd = bound++,
									cv = bound++, res = bound++;
				Emit(o, OpCompositeConstruct, { vec4Id, dv, d[0], d[1], d[2], d[3] });
				Emit(o, OpFAdd, { vec4Id, t, p, dv });
				Emit(o, OpFAdd, { vec4Id, t2, t, row[4] });
				Emit(o, OpCompositeExtract, { floatId, g, row[5], 0 });
				Emit(o, OpCompositeExtract, { floatId, wv, p, 3 });
				Emit(o, OpFOrdNotEqual, { boolId, gc, g, f0 });
				Emit(o, OpFOrdEqual, { boolId, wc, wv, f1 });
				Emit(o, OpLogicalAnd, { boolId, cnd, gc, wc });
				Emit(o, OpCompositeConstruct, { bvec4Id, cv, cnd, cnd, cnd, cnd });
				Emit(o, OpSelect, { vec4Id, res, cv, p, t2 });
				Emit(o, OpStore, { ptr, res });
				o.insert(o.end(), w, w + in.n);
				++a_info.epilogues;
			} else {
				o.insert(o.end(), w, w + in.n);
			}
			if (annotAfter != SIZE_MAX && i == annotAfter) o.insert(o.end(), annot.begin(), annot.end());
		}
		o[3] = bound;
		a_info.perVertexBlock = member;
		a_out = std::move(o);
		(void)ScFunction;
		return true;
	}
}
