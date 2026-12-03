#include "DxilPatch.h"

#include <Windows.h>
#include <Unknwn.h>
#include <objidl.h>
#include <dxcapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <format>
#include <mutex>
#include <sstream>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace pm::dxil
{
	namespace
	{
		std::uint32_t Rd(const std::uint8_t* p)
		{
			std::uint32_t v;
			std::memcpy(&v, p, 4);
			return v;
		}

		// ---- container -----------------------------------------------------------------------------------------
		// "DXBC", 16-byte hash, version, total size, part count, part offsets; each part: fourcc, size, data
		bool FindPart(const void* blob, std::size_t n, std::uint32_t fourcc, const std::uint8_t** data, std::uint32_t* size)
		{
			const auto* b = static_cast<const std::uint8_t*>(blob);
			if (!b || n < 32 || std::memcmp(b, "DXBC", 4) != 0) return false;
			const std::uint32_t parts = Rd(b + 28);
			if (32 + 4ull * parts > n) return false;
			for (std::uint32_t i = 0; i < parts; ++i) {
				const std::uint32_t off = Rd(b + 32 + 4 * i);
				if (off + 8ull > n) return false;
				const std::uint32_t sz = Rd(b + off + 4);
				if (off + 8ull + sz > n) return false;
				if (Rd(b + off) == fourcc) {
					if (data) *data = b + off + 8;
					if (size) *size = sz;
					return true;
				}
			}
			return false;
		}
		constexpr std::uint32_t FourCC(const char (&s)[5]) { return static_cast<std::uint32_t>(s[0]) | (s[1] << 8) | (s[2] << 16) | (static_cast<std::uint32_t>(s[3]) << 24); }

		// ---- DXC ---------------------------------------------------------------------------------------------------
		std::mutex             g_loadLock;
		std::atomic<bool>      g_loaded{ false }, g_tried{ false };
		DxcCreateInstanceProc  g_createCompiler = nullptr, g_createValidator = nullptr;
		std::string            g_from;
		std::uint32_t          g_valMajor = 1, g_valMinor = 0;

		bool TryDir(const std::filesystem::path& dir)
		{
			if (dir.empty()) return false;
			const auto c = dir / L"dxcompiler.dll", v = dir / L"dxil.dll";
			std::error_code ec;
			if (!std::filesystem::exists(c, ec) || !std::filesystem::exists(v, ec)) return false;
			HMODULE mc = LoadLibraryExW(c.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			HMODULE mv = LoadLibraryExW(v.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!mc || !mv) return false;
			auto fc = reinterpret_cast<DxcCreateInstanceProc>(reinterpret_cast<void*>(GetProcAddress(mc, "DxcCreateInstance")));
			auto fv = reinterpret_cast<DxcCreateInstanceProc>(reinterpret_cast<void*>(GetProcAddress(mv, "DxcCreateInstance")));
			if (!fc || !fv) return false;
			ComPtr<IDxcValidator> val;
			if (FAILED(fv(CLSID_DxcValidator, IID_PPV_ARGS(&val)))) return false;
			ComPtr<IDxcVersionInfo> vi;
			if (SUCCEEDED(val.As(&vi))) {
				UINT32 a = 1, b = 0;
				vi->GetVersion(&a, &b);
				g_valMajor = a, g_valMinor = b;
			}
			g_createCompiler = fc;
			g_createValidator = fv;
			g_from = dir.string();
			return true;
		}

		struct Tools
		{
			ComPtr<IDxcCompiler>  compiler;
			ComPtr<IDxcLibrary>   library;
			ComPtr<IDxcAssembler> assembler;
			ComPtr<IDxcValidator> validator;
			bool                  ok = false;
		};
		// DXC objects are pooled and never released: releasing them from a thread_local destructor at thread exit
		// crashed inside dxil.dll (its per-thread state is already gone by then)
		std::mutex          g_poolLock;
		std::vector<Tools*> g_pool;
		struct Lease
		{
			Tools* t = nullptr;
			Lease()
			{
				{
					std::scoped_lock l(g_poolLock);
					if (!g_pool.empty()) t = g_pool.back(), g_pool.pop_back();
				}
				if (!t) {
					t = new Tools();
					if (g_loaded)
						t->ok = SUCCEEDED(g_createCompiler(CLSID_DxcCompiler, IID_PPV_ARGS(&t->compiler))) && SUCCEEDED(g_createCompiler(CLSID_DxcLibrary, IID_PPV_ARGS(&t->library))) &&
								SUCCEEDED(g_createCompiler(CLSID_DxcAssembler, IID_PPV_ARGS(&t->assembler))) &&
								SUCCEEDED(g_createValidator(CLSID_DxcValidator, IID_PPV_ARGS(&t->validator)));
				}
			}
			~Lease()
			{
				std::scoped_lock l(g_poolLock);
				g_pool.push_back(t);
			}
			Tools& operator*() { return *t; }
		};

		std::string ErrorText(IDxcOperationResult* r)
		{
			ComPtr<IDxcBlobEncoding> e;
			if (!r || FAILED(r->GetErrorBuffer(&e)) || !e || !e->GetBufferSize()) return {};
			std::string s(static_cast<const char*>(e->GetBufferPointer()), e->GetBufferSize());
			while (!s.empty() && (s.back() == '\0' || s.back() == '\n' || s.back() == '\r')) s.pop_back();
			return s;
		}

		// ---- LLVM IR text ------------------------------------------------------------------------------------------
		std::string_view Trim(std::string_view s)
		{
			while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
			while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
			return s;
		}

		// splits "a, b, {c, d}, !"x,y"" at top-level commas
		std::vector<std::string> SplitTop(std::string_view s)
		{
			std::vector<std::string> out;
			int                      depth = 0;
			bool                     q = false;
			std::size_t              st = 0;
			for (std::size_t i = 0; i < s.size(); ++i) {
				const char c = s[i];
				if (q) {
					if (c == '"') q = false;
					continue;
				}
				if (c == '"') q = true;
				else if (c == '{' || c == '[' || c == '(' || c == '<') ++depth;
				else if (c == '}' || c == ']' || c == ')' || c == '>') --depth;
				else if (c == ',' && depth == 0) {
					out.emplace_back(Trim(s.substr(st, i - st)));
					st = i + 1;
				}
			}
			if (st < s.size() || !out.empty()) out.emplace_back(Trim(s.substr(st)));
			return out;
		}

		// the code before a trailing "; comment" (outside strings)
		std::string_view StripComment(std::string_view s)
		{
			bool q = false;
			for (std::size_t i = 0; i < s.size(); ++i) {
				if (s[i] == '"') q = !q;
				else if (s[i] == ';' && !q) return Trim(s.substr(0, i));
			}
			return Trim(s);
		}

		bool ParseInt(std::string_view s, long long& v)
		{
			s = Trim(s);
			const auto r = std::from_chars(s.data(), s.data() + s.size(), v);
			return r.ec == std::errc{} && r.ptr == s.data() + s.size();
		}
		// "i32 5" -> 5
		bool TypedInt(std::string_view s, long long& v)
		{
			s = Trim(s);
			const auto sp = s.find(' ');
			return sp != std::string_view::npos && ParseInt(s.substr(sp + 1), v);
		}
		// "!12" -> 12
		bool MdRef(std::string_view s, long long& v)
		{
			s = Trim(s);
			return s.size() > 1 && s[0] == '!' && ParseInt(s.substr(1), v);
		}

		struct Module
		{
			std::vector<std::string>      lines;
			std::unordered_map<long long, std::size_t> md;  // numbered metadata -> line
			long long                     maxMd = -1;

			explicit Module(const std::string& text)
			{
				std::size_t st = 0;
				while (st <= text.size()) {
					std::size_t e = text.find('\n', st);
					if (e == std::string::npos) e = text.size();
					std::string l = text.substr(st, e - st);
					if (!l.empty() && l.back() == '\r') l.pop_back();
					lines.push_back(std::move(l));
					st = e + 1;
				}
				for (std::size_t i = 0; i < lines.size(); ++i) {
					const std::string& l = lines[i];
					if (l.size() < 2 || l[0] != '!' || l[1] < '0' || l[1] > '9') continue;
					long long id = 0;
					const auto eq = l.find(" = ");
					if (eq != std::string::npos && ParseInt(std::string_view(l).substr(1, eq - 1), id)) {
						md[id] = i;
						maxMd = std::max(maxMd, id);
					}
				}
			}
			// the field list of numbered node !id ("!{...}" or "distinct !{...}")
			bool Node(long long id, std::vector<std::string>& f) const
			{
				const auto it = md.find(id);
				if (it == md.end()) return false;
				std::string_view l = lines[it->second];
				const auto o = l.find("!{"), c = l.rfind('}');
				if (o == std::string_view::npos || c == std::string_view::npos || c < o) return false;
				f = SplitTop(l.substr(o + 2, c - o - 2));
				return true;
			}
			void SetNode(long long id, const std::vector<std::string>& f)
			{
				std::string s = std::format("!{} = !{{", id);
				for (std::size_t i = 0; i < f.size(); ++i) s += (i ? ", " : "") + f[i];
				s += "}";
				lines[md[id]] = s;
			}
			long long AddNode(const std::vector<std::string>& f)
			{
				const long long id = ++maxMd;
				lines.push_back("");
				md[id] = lines.size() - 1;
				SetNode(id, f);
				return id;
			}
			// "!dx.x = !{!3}" -> 3
			bool Named(const char* name, long long& id, std::size_t* line = nullptr) const
			{
				const std::string pre = std::string(name) + " = !{";
				for (std::size_t i = 0; i < lines.size(); ++i) {
					if (lines[i].rfind(pre, 0) == 0) {
						const auto f = SplitTop(std::string_view(lines[i]).substr(pre.size(), lines[i].size() - pre.size() - 1));
						if (line) *line = i;
						return !f.empty() && MdRef(f[0], id);
					}
				}
				return false;
			}
			bool Has(std::string_view needle) const
			{
				for (const auto& l : lines)
					if (l.find(needle) != std::string::npos) return true;
				return false;
			}
			std::string Text() const
			{
				std::string s;
				for (const auto& l : lines) s += l, s += '\n';
				return s;
			}
		};

		bool IsLabel(std::string_view l)
		{
			l = Trim(l);
			if (l.rfind("; <label>:", 0) == 0) return true;
			if (l.empty() || l[0] == ';') return false;
			const auto c = StripComment(l);
			return !c.empty() && c.back() == ':' && c.find(' ') == std::string_view::npos;
		}
		bool IsTerminator(std::string_view l)
		{
			l = StripComment(l);
			return l.rfind("ret ", 0) == 0 || l == "ret" || l.rfind("br ", 0) == 0 || l.rfind("switch ", 0) == 0 || l == "unreachable" ||
				   l.rfind("indirectbr ", 0) == 0;
		}

		// "call void @dx.op.storeOutput.f32(i32 5, i32 id, i32 row, i8 col, float v)" -> its arguments
		bool StoreArgs(std::string_view l, const char* fn, std::vector<std::string>& a)
		{
			const auto p = l.find(fn);
			if (p == std::string_view::npos) return false;
			const auto par = l.find('(', p);  // fn may be a prefix ("@dx.op.storeOutput." + overload)
			if (par == std::string_view::npos) return false;
			const auto o = par + 1;
			int        depth = 1;
			std::size_t e = o;
			for (; e < l.size() && depth; ++e) {
				if (l[e] == '(') ++depth;
				else if (l[e] == ')') --depth;
			}
			if (depth) return false;
			a = SplitTop(l.substr(o, e - 1 - o));
			return true;
		}
		// "float %12" -> "%12"
		std::string Value(const std::string& typed)
		{
			const auto sp = typed.find(' ');
			return sp == std::string::npos ? typed : std::string(Trim(std::string_view(typed).substr(sp + 1)));
		}
	}

	Kind Classify(const void* blob, std::size_t n)
	{
		if (FindPart(blob, n, FourCC("DXIL"), nullptr, nullptr)) return Kind::Dxil;
		if (FindPart(blob, n, FourCC("SHEX"), nullptr, nullptr) || FindPart(blob, n, FourCC("SHDR"), nullptr, nullptr)) return Kind::Dxbc;
		return Kind::Unknown;
	}

	bool Load(const std::wstring& pmDir)
	{
		if (g_loaded) return true;
		std::scoped_lock l(g_loadLock);
		if (g_loaded || g_tried) return g_loaded;
		g_tried = true;
		wchar_t env[MAX_PATH]{};
		if (GetEnvironmentVariableW(L"PM_DXC_DIR", env, MAX_PATH) && TryDir(env)) return g_loaded = true;
		if (!pmDir.empty() && TryDir(std::filesystem::path(pmDir) / L"dxc")) return g_loaded = true;
		if (HMODULE m = GetModuleHandleW(L"dxcompiler.dll")) {  // the game's own copy
			wchar_t p[MAX_PATH]{};
			GetModuleFileNameW(m, p, MAX_PATH);
			if (TryDir(std::filesystem::path(p).parent_path())) return g_loaded = true;
		}
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		if (TryDir(std::filesystem::path(exe).parent_path())) return g_loaded = true;
		return false;
	}
	bool        Loaded() { return g_loaded; }
	std::string LoadedFrom() { return g_loaded ? std::format("{} (validator {}.{})", g_from, g_valMajor, g_valMinor) : std::string("not loaded"); }

	bool PatchText(const std::string& ll, std::uint32_t reg, std::uint32_t space, std::string& out, std::string& why)
	{
		Module m(ll);
		std::vector<std::string> f;
		long long smId = 0, epId = 0;
		if (!m.Named("!dx.shaderModel", smId) || !m.Node(smId, f) || f.size() < 3) return why = "no shader model metadata", false;
		long long smMajor = 0, smMinor = 0;
		if (f[0] != "!\"vs\"" && f[0] != "!\"ds\"") return why = "not a vertex or domain shader (" + f[0] + ")", false;
		if (!TypedInt(f[1], smMajor) || !TypedInt(f[2], smMinor)) return why = "bad shader model", false;
		const bool sm66 = smMajor > 6 || (smMajor == 6 && smMinor >= 6);

		if (!m.Named("!dx.entryPoints", epId) || !m.Node(epId, f) || f.size() < 4) return why = "no entry point metadata", false;
		const auto at = f[0].find('@');
		if (at == std::string::npos) return why = "entry without a function", false;
		const std::string entry = f[0].substr(at);  // "@main"
		long long sigs = 0, res = -1;
		if (!MdRef(f[2], sigs)) return why = "no signatures", false;
		const bool resNull = f[3] == "null";
		if (!resNull && !MdRef(f[3], res)) return why = "bad resource list", false;
		// No resource list: a fullscreen / screen-space shader, unless it fetches everything through the descriptor heap
		// (SM 6.6 bindless, as GPU-driven engines do: Crimson Desert's world geometry). Then the list is created.
		const bool bindless = m.Has("@dx.op.createHandleFromHeap(");
		if (resNull && !bindless) return why = "no resources (cannot be world geometry)", false;
		const std::vector<std::string> ep = f;

		// the SV_Position output element
		std::vector<std::string> sg, outs, el;
		long long outList = 0, posId = -1;
		if (!m.Node(sigs, sg) || sg.size() < 2 || !MdRef(sg[1], outList) || !m.Node(outList, outs)) return why = "no output signature", false;
		for (const auto& e : outs) {
			long long id = 0, eId = 0, sv = 0;
			if (!MdRef(e, id) || !m.Node(id, el) || el.size() < 4) continue;
			if (TypedInt(el[3], sv) && sv == 3 && TypedInt(el[0], eId)) posId = eId;
		}
		if (posId < 0) return why = "no SV_Position output", false;

		// resources: our cbuffer appended to the CBV list
		std::vector<std::string> rs;
		if (resNull) {
			rs = { "null", "null", "null", "null" };
			res = m.AddNode(rs);
			auto e2 = ep;
			e2[3] = std::format("!{}", res);
			m.SetNode(epId, e2);
			m.lines.push_back(std::format("!dx.resources = !{{!{}}}", res));
		}
		if (!m.Node(res, rs) || rs.size() < 4) return why = "bad resource node", false;
		long long cbvId = 0;
		std::vector<std::string> cbvs;
		const bool hadCbvs = rs[2] != "null";
		if (hadCbvs && (!MdRef(rs[2], cbvId) || !m.Node(cbvId, cbvs))) return why = "bad CBV list", false;
		long long nextId = 0;
		for (const auto& c : cbvs) {
			long long n = 0, id = 0;
			std::vector<std::string> cf;
			if (!MdRef(c, n) || !m.Node(n, cf) || cf.empty() || !TypedInt(cf[0], id)) return why = "bad CBV entry", false;
			long long sp = 0, lb = 0;
			if (cf.size() > 4 && TypedInt(cf[3], sp) && TypedInt(cf[4], lb) && sp == space && lb == reg) return why = "the shader already uses our register", false;
			nextId = std::max(nextId, id + 1);
		}

		// the entry function's position stores
		std::size_t fnStart = std::string::npos, fnEnd = std::string::npos;
		for (std::size_t i = 0; i < m.lines.size(); ++i) {
			if (fnStart == std::string::npos) {
				if (m.lines[i].rfind("define ", 0) == 0 && m.lines[i].find(entry + "(") != std::string::npos) fnStart = i;
			} else if (m.lines[i] == "}") {
				fnEnd = i;
				break;
			}
		}
		if (fnStart == std::string::npos || fnEnd == std::string::npos) return why = "entry function not found", false;
		struct Store { std::size_t line; int col; std::string value; };
		std::vector<Store> stores;
		for (std::size_t i = fnStart + 1; i < fnEnd; ++i) {
			const std::string& l = m.lines[i];
			if (l.find("@dx.op.storeOutput") == std::string::npos) continue;
			std::vector<std::string> a;
			const bool f32 = StoreArgs(l, "@dx.op.storeOutput.f32(", a);
			if (!f32 && !StoreArgs(l, "@dx.op.storeOutput.", a)) return why = "unparsed storeOutput", false;
			long long id = -1, row = -1, col = -1;
			if (a.size() != 5 || !TypedInt(a[1], id)) return why = "unparsed storeOutput", false;
			if (id != posId) continue;
			if (!f32) return why = "position stored as non-f32", false;
			if (!TypedInt(a[2], row) || row != 0 || !TypedInt(a[3], col) || col < 0 || col > 3) return why = "position stored with a dynamic row/column", false;
			stores.push_back({ i, static_cast<int>(col), Value(a[4]) });
		}
		if (stores.empty()) return why = "position never stored", false;
		std::vector<std::size_t> rets;
		for (std::size_t i = fnStart + 1; i < fnEnd; ++i)
			if (StripComment(m.lines[i]) == "ret void") rets.push_back(i);
		if (rets.empty()) return why = "no ret in the entry function", false;

		// simple shape (what DXC emits for almost everything): each component stored once, all in the returning block
		bool simple = stores.size() == 4 && rets.size() == 1;
		{
			bool seen[4]{};
			for (const auto& st : stores) {
				if (seen[st.col]) simple = false;
				seen[st.col] = true;
			}
			for (std::size_t i = stores.front().line; simple && i < rets[0]; ++i)
				if (IsLabel(m.lines[i]) || IsTerminator(m.lines[i])) simple = false;
			if (simple && stores.back().line > rets[0]) simple = false;
		}

		// ---- edit ----
		// the transform + new stores for the position values in comp[]; tag makes the value names unique per use
		const auto epilogue = [&](const std::string comp[4], const std::string& tag) {
			std::vector<std::string> code;
			if (sm66) {
				code.push_back(std::format("  %pm.hb = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind {{ i32 {0}, i32 {0}, i32 {1}, i8 2 }}, i32 {0}, i1 false)", reg, space));
				code.push_back(std::format("  %pm.h = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %pm.hb, %dx.types.ResourceProperties {{ i32 13, i32 {} }})", kConstantRows * 16));
			} else {
				code.push_back(std::format("  %pm.h = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 {}, i32 {}, i1 false)", nextId, reg));
			}
			const char* xyzw = "xyzw";
			for (std::uint32_t r = 0; r < kConstantRows; ++r) {
				code.push_back(std::format("  %pm.c{0} = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %pm.h, i32 {0})", r));
				for (int c = 0; c < 4; ++c) code.push_back(std::format("  %pm.c{0}{1} = extractvalue %dx.types.CBufRet.f32 %pm.c{0}, {2}", r, xyzw[c], c));
			}
			for (int r = 0; r < 4; ++r) {
				for (int c = 0; c < 4; ++c) code.push_back(std::format("  %pm.m{0}{1} = fmul float %pm.c{0}{2}, {3}", r, c, xyzw[c], comp[c]));
				code.push_back(std::format("  %pm.s{0}a = fadd float %pm.m{0}0, %pm.m{0}1", r));
				code.push_back(std::format("  %pm.s{0}b = fadd float %pm.m{0}2, %pm.m{0}3", r));
				code.push_back(std::format("  %pm.s{0}c = fadd float %pm.s{0}a, %pm.s{0}b", r));
				code.push_back(std::format("  %pm.s{0}d = fadd float %pm.s{0}c, %pm.c4{1}", r, xyzw[r]));
				code.push_back(std::format("  %pm.n{0} = fadd float {1}, %pm.s{0}d", r, comp[r]));
			}
			code.push_back(std::format("  %pm.w1 = fcmp oeq float {}, 1.000000e+00", comp[3]));
			code.push_back("  %pm.g = fcmp une float %pm.c5x, 0.000000e+00");
			code.push_back("  %pm.k = and i1 %pm.w1, %pm.g");
			for (int r = 0; r < 4; ++r) {
				code.push_back(std::format("  %pm.o{0} = select i1 %pm.k, float {1}, float %pm.n{0}", r, comp[r]));
				code.push_back(std::format("  call void @dx.op.storeOutput.f32(i32 5, i32 {}, i32 0, i8 {}, float %pm.o{})", posId, r, r));
			}
			if (!tag.empty())  // "%pm.x" -> "%pm<tag>.x" (the stack slots are named %pmslot<n>, so they are not touched)
				for (auto& l : code)
					for (std::size_t q = 0; (q = l.find("%pm.", q)) != std::string::npos; q += 4 + tag.size()) l.insert(q + 3, tag);
			return code;
		};
		std::unordered_map<std::size_t, std::string>              replaced;  // line -> its replacement ("" = dropped)
		std::unordered_map<std::size_t, std::vector<std::string>> before;    // lines inserted before a line
		if (simple) {
			std::string comp[4];
			for (const auto& st : stores) comp[st.col] = st.value, replaced[st.line] = "";
			before[rets[0]] = epilogue(comp, "");
		} else {
			// general shape (several stores per component, branches, early returns): the stores go to four stack slots,
			// and every ret reads them back
			std::vector<std::string> init;
			for (int c = 0; c < 4; ++c) init.push_back(std::format("  %pmslot{} = alloca float, align 4", c));
			for (int c = 0; c < 4; ++c) init.push_back(std::format("  store float 0.000000e+00, float* %pmslot{}, align 4", c));
			std::size_t firstCode = fnStart + 1;
			while (firstCode < fnEnd && (Trim(m.lines[firstCode]).empty() || IsLabel(m.lines[firstCode]))) ++firstCode;  // after a named entry label
			before[firstCode] = init;
			for (const auto& st : stores) replaced[st.line] = std::format("  store float {}, float* %pmslot{}, align 4", st.value, st.col);
			for (std::size_t k = 0; k < rets.size(); ++k) {
				const std::string        tag = std::format("r{}", k);
				std::vector<std::string> code;
				std::string              comp[4];
				for (int c = 0; c < 4; ++c) {
					comp[c] = std::format("%pmload{}c{}", tag, c);
					code.push_back(std::format("  {} = load float, float* %pmslot{}, align 4", comp[c], c));
				}
				const auto e = epilogue(comp, tag);
				code.insert(code.end(), e.begin(), e.end());
				auto& bf = before[rets[k]];
				bf.insert(bf.end(), code.begin(), code.end());
			}
		}

		// metadata
		const long long entryNode = m.AddNode({ std::format("i32 {}", nextId), "%pm.CB* undef", "!\"\"", std::format("i32 {}", space), std::format("i32 {}", reg), "i32 1",
			std::format("i32 {}", kConstantRows * 16), "null" });
		if (hadCbvs) {
			cbvs.push_back(std::format("!{}", entryNode));
			m.SetNode(cbvId, cbvs);
		} else {
			rs[2] = std::format("!{}", m.AddNode({ std::format("!{}", entryNode) }));
			m.SetNode(res, rs);
		}

		// declarations and types we use
		std::vector<std::string> decls, types;
		types.push_back(std::format("%pm.CB = type {{ [{} x <4 x float>] }}", kConstantRows));
		if (!m.Has("%dx.types.Handle = type")) types.push_back("%dx.types.Handle = type { i8* }");
		if (!m.Has("%dx.types.CBufRet.f32 = type")) types.push_back("%dx.types.CBufRet.f32 = type { float, float, float, float }");
		if (!m.Has("@dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32)"))
			decls.push_back("declare %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32, %dx.types.Handle, i32) #9001");
		if (sm66) {
			if (!m.Has("%dx.types.ResBind = type")) types.push_back("%dx.types.ResBind = type { i32, i32, i32, i8 }");
			if (!m.Has("%dx.types.ResourceProperties = type")) types.push_back("%dx.types.ResourceProperties = type { i32, i32 }");
			if (!m.Has("@dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1)"))
				decls.push_back("declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #9002");
			if (!m.Has("@dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties)"))
				decls.push_back("declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #9002");
		} else if (!m.Has("@dx.op.createHandle(i32, i8, i32, i32, i1)")) {
			decls.push_back("declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #9001");
		}

		// assemble the text: types before the first define, code before ret, the old stores dropped, decls after the function
		std::string o;
		o.reserve(ll.size() + 8192);
		bool typesDone = false;
		for (std::size_t i = 0; i < m.lines.size(); ++i) {
			if (!typesDone && m.lines[i].rfind("define ", 0) == 0) {
				for (const auto& t : types) o += t + "\n";
				o += "\n";
				typesDone = true;
			}
			if (const auto bf = before.find(i); bf != before.end())
				for (const auto& c : bf->second) o += c + "\n";
			if (const auto rp = replaced.find(i); rp != replaced.end()) {
				if (!rp->second.empty()) o += rp->second + "\n";
				continue;
			}
			o += m.lines[i];
			o += '\n';
			if (i == fnEnd) {
				o += "\n";
				for (const auto& d : decls) o += d + "\n";
			}
		}
		// attribute groups for our declarations (any unused number works)
		if (!decls.empty()) o += "attributes #9001 = { nounwind readonly }\nattributes #9002 = { nounwind readnone }\n";
		out = std::move(o);
		return true;
	}

	bool Disassemble(const void* blob, std::size_t n, std::string& out)
	{
		Lease lease;
		Tools& t = *lease;
		if (!t.ok) return false;
		ComPtr<IDxcBlobEncoding> in, dis;
		if (FAILED(t.library->CreateBlobWithEncodingFromPinned(blob, static_cast<UINT32>(n), 0, &in))) return false;
		if (FAILED(t.compiler->Disassemble(in.Get(), &dis)) || !dis) return false;
		out.assign(static_cast<const char*>(dis->GetBufferPointer()), dis->GetBufferSize());
		while (!out.empty() && out.back() == '\0') out.pop_back();
		return true;
	}

	namespace
	{
		bool AssembleAndSign(Tools& t, const std::string& text, std::vector<std::uint8_t>& out, std::string& why)
		{
			ComPtr<IDxcBlobEncoding>    src;
			ComPtr<IDxcOperationResult> ar, vr;
			if (FAILED(t.library->CreateBlobWithEncodingFromPinned(text.data(), static_cast<UINT32>(text.size()), CP_UTF8, &src))) return why = "blob", false;
			HRESULT st = E_FAIL;
			if (FAILED(t.assembler->AssembleToContainer(src.Get(), &ar)) || !ar || FAILED(ar->GetStatus(&st)) || FAILED(st)) {
				why = "assemble: " + ErrorText(ar.Get());
				return false;
			}
			ComPtr<IDxcBlob> c;
			ar->GetResult(&c);
			if (!c) return why = "assemble: no result", false;
			if (FAILED(t.validator->Validate(c.Get(), DxcValidatorFlags_InPlaceEdit, &vr)) || !vr || FAILED(vr->GetStatus(&st)) || FAILED(st)) {
				why = "validate: " + ErrorText(vr.Get());
				return false;
			}
			const auto* p = static_cast<const std::uint8_t*>(c->GetBufferPointer());
			out.assign(p, p + c->GetBufferSize());
			return true;
		}

		// "!N = !{i32 1, i32 8}" for !dx.valver: lowered to the validator's version if newer
		void ClampValver(std::string& text)
		{
			Module m(text);
			long long id = 0;
			std::vector<std::string> f;
			if (!m.Named("!dx.valver", id) || !m.Node(id, f) || f.size() < 2) return;
			long long a = 0, b = 0;
			if (!TypedInt(f[0], a) || !TypedInt(f[1], b)) return;
			if (a < g_valMajor || (a == g_valMajor && b <= g_valMinor)) return;
			f[0] = std::format("i32 {}", g_valMajor);
			f[1] = std::format("i32 {}", g_valMinor);
			m.SetNode(id, f);
			text = m.Text();
		}
	}

	bool PatchPositionOutput(const void* blob, std::size_t n, std::uint32_t reg, std::uint32_t space, std::vector<std::uint8_t>& out, std::string& why)
	{
		if (!g_loaded) return why = "DXC not loaded", false;
		Lease lease;
		Tools& t = *lease;
		if (!t.ok) return why = "DXC instances", false;
		std::string ll, patched;
		if (!Disassemble(blob, n, ll)) return why = "disassemble failed", false;
		if (!PatchText(ll, reg, space, patched, why)) {
			// diagnostics: a folder "dxil_dump" next to pm_core.dll keeps the first refused shaders as text
			static std::atomic<int> dumped{ 0 };
			HMODULE self = nullptr;
			wchar_t p[MAX_PATH]{};
			GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&PatchPositionOutput), &self);
			GetModuleFileNameW(self, p, MAX_PATH);
			const auto dir = std::filesystem::path(p).parent_path() / L"dxil_dump";
			std::error_code ec;
			if (std::filesystem::is_directory(dir, ec) && dumped.fetch_add(1) < 12)
				std::ofstream(dir / std::format("refused_{}.ll", dumped.load())) << "; " << why << "\n" << ll;
			return false;
		}
		ClampValver(patched);
		return AssembleAndSign(t, patched, out, why);
	}

	bool Assemble(const std::string& ll, std::vector<std::uint8_t>& out, std::string& why)
	{
		if (!g_loaded) return why = "DXC not loaded", false;
		Lease lease;
		Tools& t = *lease;
		if (!t.ok) return why = "DXC instances", false;
		std::string text = ll;
		ClampValver(text);
		return AssembleAndSign(t, text, out, why);
	}

	bool Compile(const std::string& hlsl, const wchar_t* profile, std::vector<std::uint8_t>& out, std::string& errors)
	{
		Lease lease;
		Tools& t = *lease;
		if (!t.ok) return errors = "DXC not loaded", false;
		ComPtr<IDxcBlobEncoding>    src;
		ComPtr<IDxcOperationResult> r;
		t.library->CreateBlobWithEncodingFromPinned(hlsl.data(), static_cast<UINT32>(hlsl.size()), CP_UTF8, &src);
		const std::wstring valver = std::format(L"{}.{}", g_valMajor, g_valMinor);
		LPCWSTR            args[] = { L"-validator-version", valver.c_str() };
		HRESULT            st = E_FAIL;
		if (FAILED(t.compiler->Compile(src.Get(), L"t.hlsl", L"main", profile, args, 2, nullptr, 0, nullptr, &r)) || FAILED(r->GetStatus(&st)) || FAILED(st)) {
			errors = ErrorText(r.Get());
			return false;
		}
		ComPtr<IDxcBlob> b;
		r->GetResult(&b);
		const auto* p = static_cast<const std::uint8_t*>(b->GetBufferPointer());
		out.assign(p, p + b->GetBufferSize());
		return true;
	}
}
