#include "DxbcPatch.h"

#include <cmath>
#include <cstring>
#include <format>

namespace pm::dxbc
{
	namespace
	{
		std::uint32_t Rd(const std::uint8_t* p)
		{
			std::uint32_t v;
			std::memcpy(&v, p, 4);
			return v;
		}
		void Wr(std::uint8_t* p, std::uint32_t v) { std::memcpy(p, &v, 4); }

		// ---- MD5 block function (RFC 1321) -----------------------------------------------------------------
		struct Md5K
		{
			std::uint32_t k[64];
			Md5K()
			{
				for (int i = 0; i < 64; ++i) k[i] = static_cast<std::uint32_t>(std::floor(std::fabs(std::sin(i + 1.0)) * 4294967296.0));
			}
		};
		void Md5Block(std::uint32_t s[4], const std::uint8_t* blk)
		{
			static const Md5K kK;
			static constexpr int kR[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
				4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
			std::uint32_t m[16];
			for (int i = 0; i < 16; ++i) m[i] = Rd(blk + i * 4);
			std::uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
			for (int i = 0; i < 64; ++i) {
				std::uint32_t f;
				int           g;
				if (i < 16) f = (b & c) | (~b & d), g = i;
				else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
				else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
				else f = c ^ (b | ~d), g = (7 * i) % 16;
				const std::uint32_t t = d;
				d = c;
				c = b;
				const std::uint32_t x = a + f + kK.k[i] + m[g];
				b = b + ((x << kR[i]) | (x >> (32 - kR[i])));
				a = t;
			}
			s[0] += a, s[1] += b, s[2] += c, s[3] += d;
		}

		// ---- token stream ------------------------------------------------------------------------------------
		enum : std::uint32_t
		{
			kOpAdd = 0, kOpAnd = 1, kOpDp4 = 17, kOpEq = 24, kOpCustomData = 53, kOpMovc = 55, kOpRet = 62, kOpRetc = 63,
			kOpDclConstantBuffer = 89, kOpDclIndexRange = 91, kOpDclOutputSiv = 103, kOpDclTemps = 104, kOpDclGlobalFlags = 106,
			kOpInterfaceCall = 120, kOpDclFunctionBody = 144, kOpDclFunctionTable = 145, kOpDclInterface = 146,
		};
		enum : std::uint32_t { kTypeTemp = 0, kTypeOutput = 2, kTypeImm32 = 4, kTypeImm64 = 5, kTypeCb = 8 };
		constexpr std::uint32_t kNamePosition = 1;

		bool IsDcl(std::uint32_t op) { return (op >= 88 && op <= 106) || (op >= 143 && op <= 162) || op == 206; }

		struct OutRef
		{
			std::size_t tok, idx;  // positions of the operand token and its register index
		};

		// Skips one operand starting at j; records top-level output-register references to `posReg`.
		bool SkipOperand(const std::vector<std::uint32_t>& t, std::size_t& j, std::size_t end, int posReg, std::vector<OutRef>* refs, std::string& why)
		{
			if (j >= end) return why = "operand past instruction end", false;
			const std::size_t   tokPos = j;
			const std::uint32_t tok = t[j++];
			const std::uint32_t ncomp = tok & 3, type = (tok >> 12) & 0xFF, dim = (tok >> 20) & 3;
			for (bool ext = (tok >> 31) != 0; ext;) {
				if (j >= end) return why = "extended operand past end", false;
				ext = (t[j++] >> 31) != 0;
			}
			if (type == kTypeImm32) {
				if (ncomp == 3) return why = "N-component immediate", false;
				j += ncomp == 1 ? 1 : ncomp == 2 ? 4 : 0;
				return j <= end || (why = "immediate past end", false);
			}
			if (type == kTypeImm64) return why = "64-bit immediate", false;
			std::size_t idx0 = 0;
			for (std::uint32_t d = 0; d < dim; ++d) {
				const std::uint32_t repr = (tok >> (22 + 3 * d)) & 7;
				if (d == 0) idx0 = j;
				if (repr == 2 && d == 0 && type == kTypeOutput) return why = "relatively indexed output", false;
				switch (repr) {
				case 0: j += 1; break;
				case 1: j += 2; break;
				case 2:
					if (!SkipOperand(t, j, end, -1, nullptr, why)) return false;
					break;
				case 3:
					j += 1;
					if (!SkipOperand(t, j, end, -1, nullptr, why)) return false;
					break;
				case 4:
					j += 2;
					if (!SkipOperand(t, j, end, -1, nullptr, why)) return false;
					break;
				default: return why = "unknown index representation", false;
				}
				if (j > end) return why = "index past end", false;
			}
			if (refs && type == kTypeOutput && dim == 1) {
				const std::uint32_t repr0 = (tok >> 22) & 7;
				if (repr0 != 0) return why = "relatively indexed output", false;
				if (static_cast<int>(t[idx0]) == posReg) refs->push_back({ tokPos, idx0 });
			}
			return true;
		}

		constexpr std::uint32_t Op(std::uint32_t op, std::uint32_t len) { return op | (len << 24); }
		constexpr std::uint32_t kSrcTempXyzw = 0x00100E46, kSrcCbXyzw = 0x00208E46, kSrcTempW = 0x0010003A, kSrcTempX = 0x0010000A,
								kSrcTempXxxx = 0x00100006, kSrcCbX = 0x0020800A, kImm1 = 0x00004001;
		constexpr std::uint32_t DstTemp(std::uint32_t mask) { return 0x00100002 | (mask << 4); }
		constexpr std::uint32_t DstOut(std::uint32_t mask) { return 0x00102002 | (mask << 4); }
	}

	void Checksum(const void* blob, std::size_t size, std::uint32_t out[4])
	{
		const auto*       p = static_cast<const std::uint8_t*>(blob) + 20;
		const std::size_t n = size - 20;
		std::uint32_t     s[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
		const std::size_t full = n & ~static_cast<std::size_t>(63);
		for (std::size_t i = 0; i < full; i += 64) Md5Block(s, p + i);
		const std::size_t   last = n - full;
		const std::uint32_t bits = static_cast<std::uint32_t>(n * 8);
		std::uint8_t        blk[64]{};
		if (last >= 56) {
			std::memcpy(blk, p + full, last);
			blk[last] = 0x80;
			Md5Block(s, blk);
			std::memset(blk, 0, sizeof(blk));
			Wr(blk, bits);
			Wr(blk + 60, (bits >> 2) | 1);
		} else {
			Wr(blk, bits);
			std::memcpy(blk + 4, p + full, last);
			blk[4 + last] = 0x80;
			Wr(blk + 60, (bits >> 2) | 1);
		}
		Md5Block(s, blk);
		for (int i = 0; i < 4; ++i) out[i] = s[i];
	}

	bool ChecksumMatches(const void* blob, std::size_t size)
	{
		if (size < 32) return false;
		std::uint32_t h[4];
		Checksum(blob, size, h);
		return std::memcmp(h, static_cast<const std::uint8_t*>(blob) + 4, 16) == 0;
	}

	bool PatchPositionOutput(const void* blob, std::size_t size, std::uint32_t slot, std::vector<std::uint8_t>& out, PatchInfo& info, std::string& why)
	{
		const auto* b = static_cast<const std::uint8_t*>(blob);
		if (!b || size < 32 || std::memcmp(b, "DXBC", 4) != 0) return why = "not DXBC", false;
		const std::uint32_t total = Rd(b + 24), count = Rd(b + 28);
		if (total != size || count > 64 || 32 + count * 4 > size) return why = "bad container header", false;
		std::vector<std::uint32_t> offs(count);
		int                        shader = -1;
		for (std::uint32_t i = 0; i < count; ++i) {
			offs[i] = Rd(b + 32 + i * 4);
			if (offs[i] + 8 > size || offs[i] + 8 + Rd(b + offs[i] + 4) > size) return why = "chunk out of range", false;
			if (std::memcmp(b + offs[i], "SHEX", 4) == 0 || std::memcmp(b + offs[i], "SHDR", 4) == 0) shader = static_cast<int>(i);
		}
		if (shader < 0) return why = "no SHEX/SHDR chunk", false;
		const std::uint32_t chunkSize = Rd(b + offs[shader] + 4);
		if (chunkSize < 8 || chunkSize % 4) return why = "bad shader chunk", false;
		std::vector<std::uint32_t> t(chunkSize / 4);
		std::memcpy(t.data(), b + offs[shader] + 8, chunkSize);
		info.programType = t[0] >> 16;
		if (info.programType != 1 && info.programType != 4) return why = std::format("program type {}", info.programType), false;
		if (((t[0] >> 4) & 0xF) > 5 || (((t[0] >> 4) & 0xF) == 5 && (t[0] & 0xF) > 0)) return why = "shader model above 5.0", false;
		const std::size_t len = t[1];
		if (len < 2 || len > t.size()) return why = "bad program length", false;

		// ---- pass 1: instruction boundaries and declarations
		struct Ins
		{
			std::size_t at, n;
			std::uint32_t op;
		};
		std::vector<Ins> ins;
		int              numTemps = -1, posReg = -1;
		std::uint32_t    posMask = 0xF;
		std::size_t      tempsAt = 0, cbEnd = 0, flagsEnd = 0, firstCode = len;
		for (std::size_t i = 2; i < len;) {
			const std::uint32_t op = t[i] & 0x7FF;
			std::size_t         n = (t[i] >> 24) & 0x7F;
			if (op == kOpCustomData) n = i + 1 < len ? t[i + 1] : 0;
			if (n == 0 || i + n > len) return why = std::format("bad instruction length at {}", i), false;
			ins.push_back({ i, n, op });
			if (IsDcl(op)) {
				if (op == kOpDclFunctionBody || op == kOpDclFunctionTable || op == kOpDclInterface) return why = "class linkage", false;
				if (op == kOpDclIndexRange) return why = "index range", false;
				if (op == kOpDclTemps) tempsAt = i, numTemps = static_cast<int>(t[i + 1]);
				if (op == kOpDclConstantBuffer) {
					if (n >= 3 && t[i + 2] == slot) return why = std::format("uses cb{}", slot), false;
					cbEnd = i + n;
				}
				if (op == kOpDclGlobalFlags && ins.size() == 1) flagsEnd = i + n;
				if (op == kOpDclOutputSiv && n == 4 && ((t[i + 1] >> 12) & 0xFF) == kTypeOutput && (t[i + 3] & 0xFFFF) == kNamePosition) {
					posReg = static_cast<int>(t[i + 2]);
					posMask = (t[i + 1] >> 4) & 0xF;
				}
			} else if (op != kOpCustomData && firstCode == len) {
				firstCode = i;
			}
			i += n;
		}
		if (posReg < 0) return why = "no SV_Position output", false;
		if (firstCode == len) return why = "no code", false;

		// ---- pass 2: position writes and returns
		std::vector<OutRef>      refs;
		std::vector<std::size_t> rets;
		for (const Ins& in : ins) {
			if (IsDcl(in.op) || in.op == kOpCustomData) continue;
			if (in.op == kOpInterfaceCall) return why = "interface call", false;
			if (in.at < firstCode) return why = "declaration after code", false;
			if (in.op == kOpRet || in.op == kOpRetc) rets.push_back(in.at);
			std::size_t j = in.at + 1;
			for (bool ext = (t[in.at] >> 31) != 0; ext;) {
				if (j >= in.at + in.n) return why = "extended opcode past end", false;
				ext = (t[j++] >> 31) != 0;
			}
			while (j < in.at + in.n)
				if (!SkipOperand(t, j, in.at + in.n, posReg, &refs, why)) return false;
		}
		if (refs.empty()) return why = "position never written", false;
		if (rets.empty()) return why = "no ret", false;

		// ---- rewrite
		const std::uint32_t rT = numTemps < 0 ? 0 : static_cast<std::uint32_t>(numTemps), rU = rT + 1, rV = rT + 2;
		for (const OutRef& r : refs) {
			t[r.tok] = (t[r.tok] & ~(0xFFu << 12)) | (kTypeTemp << 12);
			t[r.idx] = rT;
		}
		if (numTemps >= 0) t[tempsAt + 1] = static_cast<std::uint32_t>(numTemps) + 3;
		info.posReg = posReg;
		info.firstTemp = static_cast<int>(rT);
		info.rewrites = static_cast<int>(refs.size());
		info.epilogues = static_cast<int>(rets.size());

		std::vector<std::uint32_t> epi;
		for (std::uint32_t c = 0; c < 4; ++c) epi.insert(epi.end(), { Op(kOpDp4, 8), DstTemp(1u << c), rU, kSrcTempXyzw, rT, kSrcCbXyzw, slot, c });
		epi.insert(epi.end(), { Op(kOpAdd, 8), DstTemp(0xF), rU, kSrcTempXyzw, rU, kSrcCbXyzw, slot, 4 });
		epi.insert(epi.end(), { Op(kOpAdd, 7), DstTemp(0xF), rU, kSrcTempXyzw, rU, kSrcTempXyzw, rT });
		epi.insert(epi.end(), { Op(kOpEq, 7), DstTemp(1), rV, kSrcTempW, rT, kImm1, 0x3F800000u });
		epi.insert(epi.end(), { Op(kOpAnd, 8), DstTemp(1), rV, kSrcTempX, rV, kSrcCbX, slot, 5 });
		epi.insert(epi.end(), { Op(kOpMovc, 9), DstOut(posMask), static_cast<std::uint32_t>(posReg), kSrcTempXxxx, rV, kSrcTempXyzw, rT, kSrcTempXyzw, rU });
		const std::uint32_t dclCb[4] = { Op(kOpDclConstantBuffer, 4), kSrcCbXyzw, slot, kConstantRows };
		const std::uint32_t dclTemps[2] = { Op(kOpDclTemps, 2), 3 };
		const std::size_t   cbAt = cbEnd ? cbEnd : flagsEnd ? flagsEnd : 2;

		std::vector<std::uint32_t> nt(t.begin(), t.begin() + 2);
		std::size_t                ri = 0;
		for (std::size_t i = 2; i <= len; ++i) {
			if (i == cbAt) nt.insert(nt.end(), std::begin(dclCb), std::end(dclCb));
			if (i == firstCode && numTemps < 0) nt.insert(nt.end(), std::begin(dclTemps), std::end(dclTemps));
			if (ri < rets.size() && rets[ri] == i) {
				nt.insert(nt.end(), epi.begin(), epi.end());
				++ri;
			}
			if (i < len) nt.push_back(t[i]);
		}
		nt.insert(nt.end(), t.begin() + len, t.end());  // (trailing padding, if any)
		nt[1] = static_cast<std::uint32_t>(len + (nt.size() - t.size()));

		// ---- rebuild the container
		const std::uint32_t newChunk = static_cast<std::uint32_t>(nt.size() * 4);
		const std::int64_t  delta = static_cast<std::int64_t>(newChunk) - chunkSize;
		out.assign(b, b + size);
		const std::size_t at = offs[shader] + 8;
		out.erase(out.begin() + static_cast<std::ptrdiff_t>(at), out.begin() + static_cast<std::ptrdiff_t>(at + chunkSize));
		out.insert(out.begin() + static_cast<std::ptrdiff_t>(at), reinterpret_cast<const std::uint8_t*>(nt.data()),
			reinterpret_cast<const std::uint8_t*>(nt.data()) + newChunk);
		Wr(out.data() + offs[shader] + 4, newChunk);
		for (std::uint32_t i = 0; i < count; ++i)
			if (offs[i] > offs[shader]) Wr(out.data() + 32 + i * 4, static_cast<std::uint32_t>(offs[i] + delta));
		Wr(out.data() + 24, static_cast<std::uint32_t>(out.size()));
		std::uint32_t h[4];
		Checksum(out.data(), out.size(), h);
		std::memcpy(out.data() + 4, h, 16);
		return true;
	}
}
