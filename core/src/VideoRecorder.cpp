#include "VideoRecorder.h"

#include "Log.h"

#include <Windows.h>

#include <audioclient.h>
#include <audiopolicy.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <tmmintrin.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <MinHook.h>

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <cmath>
#include <deque>
#include <format>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace pm::rec
{
	namespace
	{
		template <class T>
		struct Com
		{
			T* p = nullptr;
			Com() = default;
			Com(const Com&) = delete;
			Com& operator=(const Com&) = delete;
			~Com() { Reset(); }
			void Reset()
			{
				if (p) p->Release();
				p = nullptr;
			}
			T*  operator->() const { return p; }
			T** operator&() { return &p; }
			explicit operator bool() const { return p != nullptr; }
		};

		std::int64_t QpcHns()
		{
			static const std::int64_t freq = [] {
				LARGE_INTEGER f{};
				QueryPerformanceFrequency(&f);
				return f.QuadPart;
			}();
			LARGE_INTEGER n{};
			QueryPerformanceCounter(&n);
			return (n.QuadPart / freq) * 10'000'000 + (n.QuadPart % freq) * 10'000'000 / freq;
		}

		double NowMs() { return static_cast<double>(QpcHns()) / 10'000.0; }

		std::string Hr(HRESULT hr) { return std::format("0x{:08X}", static_cast<unsigned>(hr)); }

		std::string NarrowW(const wchar_t* w)
		{
			if (!w) return {};
			const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
			std::string s(n > 0 ? static_cast<std::size_t>(n - 1) : 0, '\0');
			if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
			return s;
		}

		// sRGB-encoded 8-bit RGBA / BGRA -> NV12, BT.709, video range (16..235). Coefficients x128:
		//   Y = 16 + 0.1826 R + 0.6142 G + 0.0620 B     U = 128 - 0.1006 R - 0.3386 G + 0.4392 B     V = 128 + 0.4392 R - 0.3989 G - 0.0403 B
		// (the BT.709 matrix scaled to video range; chroma is the average of each 2 x 2 block). a_w and a_h are even.
		void ToNv12(const std::uint8_t* a_src, std::uint32_t a_pitch, std::uint32_t a_w, std::uint32_t a_h, bool a_bgra, std::uint8_t* a_dst, std::uint32_t a_stride)
		{
			const int ri = a_bgra ? 2 : 0, bi = a_bgra ? 0 : 2;
			const auto coef = [&](int r, int g, int b) {
				char c[4] = { 0, static_cast<char>(g), 0, 0 };
				c[ri] = static_cast<char>(r);
				c[bi] = static_cast<char>(b);
				return _mm_setr_epi8(c[0], c[1], c[2], c[3], c[0], c[1], c[2], c[3], c[0], c[1], c[2], c[3], c[0], c[1], c[2], c[3]);
			};
			const __m128i cy = coef(23, 79, 8), cu = coef(-13, -43, 56), cv = coef(56, -51, -5);
			const __m128i yAdd = _mm_set1_epi16(16 * 128 + 64), cAdd = _mm_set1_epi16(128 * 128 + 64);
			const std::uint32_t w16 = a_w & ~15u;
			std::uint8_t*       uvPlane = a_dst + static_cast<std::size_t>(a_stride) * a_h;
			for (std::uint32_t y = 0; y < a_h; y += 2) {
				const std::uint8_t* s0 = a_src + static_cast<std::size_t>(a_pitch) * y;
				const std::uint8_t* s1 = s0 + a_pitch;
				std::uint8_t*       d0 = a_dst + static_cast<std::size_t>(a_stride) * y;
				std::uint8_t*       d1 = d0 + a_stride;
				std::uint8_t*       duv = uvPlane + static_cast<std::size_t>(a_stride) * (y / 2);
				std::uint32_t       x = 0;
				for (; x < w16; x += 16) {
					__m128i a[4], b[4];
					for (int k = 0; k < 4; ++k) {
						a[k] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s0 + x * 4 + k * 16));
						b[k] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s1 + x * 4 + k * 16));
					}
					const auto luma = [&](const __m128i* p, std::uint8_t* d) {
						const __m128i lo = _mm_hadd_epi16(_mm_maddubs_epi16(p[0], cy), _mm_maddubs_epi16(p[1], cy));
						const __m128i hi = _mm_hadd_epi16(_mm_maddubs_epi16(p[2], cy), _mm_maddubs_epi16(p[3], cy));
						_mm_storeu_si128(reinterpret_cast<__m128i*>(d),
							_mm_packus_epi16(_mm_srli_epi16(_mm_add_epi16(lo, yAdd), 7), _mm_srli_epi16(_mm_add_epi16(hi, yAdd), 7)));
					};
					luma(a, d0 + x);
					luma(b, d1 + x);
					__m128i q[2];
					for (int k = 0; k < 2; ++k) {  // 8 source pixels x 2 rows -> 4 averaged pixels
						const auto half = [&](int i) {
							const __m128i v = _mm_avg_epu8(a[i], b[i]);
							return _mm_avg_epu8(_mm_shuffle_epi32(v, _MM_SHUFFLE(3, 1, 2, 0)), _mm_shuffle_epi32(v, _MM_SHUFFLE(2, 0, 3, 1)));
						};
						q[k] = _mm_unpacklo_epi64(half(k * 2), half(k * 2 + 1));
					}
					const __m128i u = _mm_srai_epi16(_mm_add_epi16(_mm_hadd_epi16(_mm_maddubs_epi16(q[0], cu), _mm_maddubs_epi16(q[1], cu)), cAdd), 7);
					const __m128i v = _mm_srai_epi16(_mm_add_epi16(_mm_hadd_epi16(_mm_maddubs_epi16(q[0], cv), _mm_maddubs_epi16(q[1], cv)), cAdd), 7);
					_mm_storeu_si128(reinterpret_cast<__m128i*>(duv + x), _mm_unpacklo_epi8(_mm_packus_epi16(u, u), _mm_packus_epi16(v, v)));
				}
				for (; x < a_w; x += 2) {  // the last columns
					int rs = 0, gs = 0, bs = 0;
					for (int k = 0; k < 4; ++k) {
						const std::uint8_t* p = ((k & 2) ? s1 : s0) + (x + (k & 1)) * 4;
						const int           r = p[ri], g = p[1], b = p[bi];
						(((k & 2) ? d1 : d0))[x + (k & 1)] = static_cast<std::uint8_t>((23 * r + 79 * g + 8 * b + 16 * 128 + 64) >> 7);
						rs += r, gs += g, bs += b;
					}
					rs = (rs + 2) >> 2, gs = (gs + 2) >> 2, bs = (bs + 2) >> 2;
					duv[x] = static_cast<std::uint8_t>(std::clamp((-13 * rs - 43 * gs + 56 * bs + 128 * 128 + 64) >> 7, 0, 255));
					duv[x + 1] = static_cast<std::uint8_t>(std::clamp((56 * rs - 51 * gs - 5 * bs + 128 * 128 + 64) >> 7, 0, 255));
				}
			}
		}

		// ---- the game's own sound: WASAPI loopback of this process (Windows 10 2004 and later) ----
		struct ActivateHandler final : IActivateAudioInterfaceCompletionHandler, IAgileObject
		{
			std::atomic<long> refs{ 1 };
			HANDLE            done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			~ActivateHandler() { CloseHandle(done); }
			HRESULT __stdcall QueryInterface(REFIID iid, void** out) override
			{
				if (iid == __uuidof(IUnknown) || iid == __uuidof(IActivateAudioInterfaceCompletionHandler)) *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
				else if (iid == __uuidof(IAgileObject)) *out = static_cast<IAgileObject*>(this);
				else return *out = nullptr, E_NOINTERFACE;
				AddRef();
				return S_OK;
			}
			ULONG __stdcall AddRef() override { return static_cast<ULONG>(++refs); }
			ULONG __stdcall Release() override
			{
				const long n = --refs;
				if (!n) delete this;
				return static_cast<ULONG>(n);
			}
			HRESULT __stdcall ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override
			{
				SetEvent(done);
				return S_OK;
			}
		};

		// audioclientactivationparams.h (Windows SDK 10.0.20348 and later; this project builds with an older SDK): the same layout
		enum PmLoopbackMode { kPmLoopbackIncludeTree = 0, kPmLoopbackExcludeTree = 1 };
		struct PmLoopbackParams
		{
			DWORD          TargetProcessId;
			PmLoopbackMode ProcessLoopbackMode;
		};
		enum PmActivationType { kPmActivationDefault = 0, kPmActivationProcessLoopback = 1 };
		struct PmActivationParams
		{
			PmActivationType ActivationType;
			PmLoopbackParams ProcessLoopbackParams;
		};
		constexpr wchar_t kPmProcessLoopbackDevice[] = L"VAD\\Process_Loopback";

		constexpr int kRate = 48000, kChannels = 2, kBlock = kChannels * 2;  // 16-bit stereo
		// A loopback capture stream, 48 kHz 16-bit stereo, started. a_system false: only this process's sound (Windows 10 2004+);
		// true: everything that plays on the default speakers.
		HRESULT OpenLoopback(bool a_system, Com<IAudioClient>& client, Com<IAudioCaptureClient>& capture, HANDLE ev)
		{
			HRESULT hr = S_OK;
			if (a_system) {
				Com<IMMDeviceEnumerator> en;
				Com<IMMDevice>           dev;
				hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
				if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
				if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
			} else {
				PmActivationParams p{};
				p.ActivationType = kPmActivationProcessLoopback;
				p.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
				p.ProcessLoopbackParams.ProcessLoopbackMode = kPmLoopbackIncludeTree;
				PROPVARIANT pv{};
				pv.vt = VT_BLOB;
				pv.blob.cbSize = sizeof(p);
				pv.blob.pBlobData = reinterpret_cast<BYTE*>(&p);
				auto*                                      handler = new ActivateHandler;
				Com<IActivateAudioInterfaceAsyncOperation> op;
				hr = ActivateAudioInterfaceAsync(kPmProcessLoopbackDevice, __uuidof(IAudioClient), &pv, handler, &op);
				if (SUCCEEDED(hr) && WaitForSingleObject(handler->done, 3000) != WAIT_OBJECT_0) hr = E_ABORT;
				Com<IUnknown> unk;
				HRESULT       act = E_FAIL;
				if (SUCCEEDED(hr)) hr = op->GetActivateResult(&act, &unk);
				if (SUCCEEDED(hr)) hr = act;
				if (SUCCEEDED(hr)) hr = unk->QueryInterface(IID_PPV_ARGS(&client));
				handler->Release();
			}
			WAVEFORMATEX wf{};
			wf.wFormatTag = WAVE_FORMAT_PCM;
			wf.nChannels = kChannels;
			wf.nSamplesPerSec = kRate;
			wf.wBitsPerSample = 16;
			wf.nBlockAlign = kBlock;
			wf.nAvgBytesPerSec = kRate * kBlock;
			if (SUCCEEDED(hr))
				hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
					AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
					2'000'000, 0, &wf, nullptr);
			if (SUCCEEDED(hr)) hr = client->SetEventHandle(ev);
			if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&capture));
			if (SUCCEEDED(hr)) hr = client->Start();
			return hr;
		}
	}

	// ---- the game's sound taken where the game hands it to Windows (waveOutWrite: Longshot plays through winmm). Exact
	// samples, whatever the Windows volume, mute or other programs do. Needs the hooks in before the game opens its output
	// (pm_core loaded by the loader at game start); else the recorder falls back to Windows' loopback. ----
	namespace tap
	{
		using OpenFn = MMRESULT(WINAPI*)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
		using WriteFn = MMRESULT(WINAPI*)(HWAVEOUT, LPWAVEHDR, UINT);
		OpenFn                                o_open = nullptr;
		WriteFn                               o_write = nullptr;
		std::mutex                            mu;
		HWAVEOUT                              dev = nullptr;  // the game's output (the last one opened as 16-bit PCM)
		int                                   rate = 0, ch = 0;
		bool                                  on = false;
		std::deque<std::vector<std::uint8_t>> queue;
		std::size_t                           queued = 0;
		std::atomic<bool>                     installed{ false };
		bool                                  guessOk = false;  // the exe is Longshot: its output format is known
		// world replay takes: the game's sound goes to a WAV beside the take while it records, and the WAV's samples are
		// put in the game's own output buffers (in place of what the game made) while the take plays
		HANDLE              takeFile = INVALID_HANDLE_VALUE;  // recording
		std::uint64_t       takeBytes = 0;
		int                 takeRate = 0, takeCh = 0;
		HANDLE              playFile = INVALID_HANDLE_VALUE, playMap = nullptr;  // playing (the WAV mapped)
		const std::uint8_t* playData = nullptr;
		std::uint64_t       playBytes = 0;
		int                 playRate = 0, playCh = 0;
		bool                playOn = false, playRunning = false;
		double              playCursor = 0;  // bytes into the samples, for the next block
		double              playWant = 0;    // where the replay is (seconds), from the present thread
		std::uint64_t       playFilled = 0, playJumps = 0;
		void WriteWavHeader(HANDLE f, int rate, int ch, std::uint64_t bytes)
		{
			const std::uint32_t data = static_cast<std::uint32_t>(std::min<std::uint64_t>(bytes, 0xFFFFFFF0ULL));
			std::uint8_t h[44]{};
			const auto put32 = [&](int at, std::uint32_t v) { std::memcpy(h + at, &v, 4); };
			const auto put16 = [&](int at, std::uint16_t v) { std::memcpy(h + at, &v, 2); };
			std::memcpy(h, "RIFF", 4), put32(4, 36 + data), std::memcpy(h + 8, "WAVEfmt ", 8), put32(16, 16), put16(20, 1), put16(22, static_cast<std::uint16_t>(ch));
			put32(24, static_cast<std::uint32_t>(rate)), put32(28, static_cast<std::uint32_t>(rate * ch * 2)), put16(32, static_cast<std::uint16_t>(ch * 2)), put16(34, 16);
			std::memcpy(h + 36, "data", 4), put32(40, data);
			LARGE_INTEGER zero{};
			DWORD done = 0;
			SetFilePointerEx(f, zero, nullptr, FILE_BEGIN);
			WriteFile(f, h, sizeof h, &done, nullptr);
			SetFilePointerEx(f, zero, nullptr, FILE_END);
		}

		MMRESULT WINAPI Open(LPHWAVEOUT phwo, UINT id, LPCWAVEFORMATEX wf, DWORD_PTR cb, DWORD_PTR inst, DWORD flags)
		{
			const MMRESULT r = o_open(phwo, id, wf, cb, inst, flags);
			if (r == MMSYSERR_NOERROR && phwo && wf && !(flags & WAVE_FORMAT_QUERY)) {
				const bool pcm16 = wf->wBitsPerSample == 16 && wf->nChannels >= 1 && wf->nChannels <= 6 && wf->nBlockAlign == wf->nChannels * 2 &&
					(wf->wFormatTag == WAVE_FORMAT_PCM || (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22 &&
						reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf)->SubFormat == KSDATAFORMAT_SUBTYPE_PCM));
				log::Info("record: the game opened its sound output: {} Hz, {} channels, {} bit, format tag {}{}", wf->nSamplesPerSec, wf->nChannels, wf->wBitsPerSample,
					wf->wFormatTag, pcm16 ? "" : " (not 16-bit PCM: recordings use Windows' loopback instead)");
				std::scoped_lock l(mu);
				if (pcm16) dev = *phwo, rate = static_cast<int>(wf->nSamplesPerSec), ch = wf->nChannels;
				else if (dev == *phwo) dev = nullptr, rate = ch = 0;
			}
			return r;
		}

		MMRESULT WINAPI Write(HWAVEOUT hwo, LPWAVEHDR hdr, UINT cb)
		{
			if (hdr && hdr->lpData && hdr->dwBufferLength) {
				std::scoped_lock l(mu);
				// the output opened before the hooks were in (seen in lab run wr11): the first one written to is taken, in
				// Longshot's own format (measured 2026-12-03, lab run rec10: 48000 Hz, 2 channels, 16-bit)
				if (!dev && hwo && guessOk) {
					dev = hwo, rate = 48000, ch = 2;
					log::Info("record: the game's sound output was opened before the tap: taken from its first write as 48000 Hz, 2 channels, 16-bit");
				}
				if (hwo == dev && takeFile != INVALID_HANDLE_VALUE && rate == takeRate && ch == takeCh) {
					DWORD done = 0;
					if (WriteFile(takeFile, hdr->lpData, hdr->dwBufferLength, &done, nullptr)) takeBytes += done;
				}
				if (hwo == dev && playOn) {  // the take's sound instead of the game's (silence when paused or not at normal speed)
					auto* d = reinterpret_cast<std::uint8_t*>(hdr->lpData);
					const std::size_t n = hdr->dwBufferLength;
					const int block = ch * 2;
					if (!playRunning || playRate != rate || playCh != ch || !playData || block <= 0) std::memset(d, 0, n);
					else {
						// the block written now is heard a little later: aim at where the replay will be then (ESTIMATE 60 ms)
						const double want = (playWant + 0.06) * rate * block;
						if (std::abs(playCursor - want) > 0.15 * rate * block) playCursor = want, ++playJumps;
						std::uint64_t at = static_cast<std::uint64_t>(std::max(0.0, playCursor)) / static_cast<std::uint64_t>(block) * static_cast<std::uint64_t>(block);
						for (std::size_t k = 0; k < n; ++k, ++at) d[k] = at < playBytes ? playData[44 + at] : 0;
						playCursor += static_cast<double>(n);
						playFilled += n;
					}
				}
				if (on && hwo == dev && queued < (8u << 20)) {
					const auto* d = reinterpret_cast<const std::uint8_t*>(hdr->lpData);
					queue.emplace_back(d, d + hdr->dwBufferLength);
					queued += hdr->dwBufferLength;
				}
			}
			return o_write(hwo, hdr, cb);
		}

		bool Format(int& a_rate, int& a_ch)
		{
			std::scoped_lock l(mu);
			a_rate = rate, a_ch = ch;
			return installed.load() && dev && rate > 0;
		}

		void Enable(bool a_on)
		{
			std::scoped_lock l(mu);
			on = a_on;
			queue.clear();
			queued = 0;
		}

		std::deque<std::vector<std::uint8_t>> Take(int a_rate, int a_ch)
		{
			std::scoped_lock l(mu);
			queued = 0;
			if (rate != a_rate || ch != a_ch) queue.clear();  // (the game reopened its output in another format: silence from here)
			return std::exchange(queue, {});
		}
	}

	bool TakeAudioStart(const std::filesystem::path& a_wav)
	{
		TakeAudioStop();
		std::scoped_lock l(tap::mu);
		if (!tap::installed.load() || !tap::dev || tap::rate <= 0) return false;
		tap::takeFile = CreateFileW(a_wav.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (tap::takeFile == INVALID_HANDLE_VALUE) return false;
		tap::takeRate = tap::rate, tap::takeCh = tap::ch, tap::takeBytes = 0;
		tap::WriteWavHeader(tap::takeFile, tap::takeRate, tap::takeCh, 0);
		return true;
	}
	std::uint64_t TakeAudioStop()
	{
		std::scoped_lock l(tap::mu);
		if (tap::takeFile == INVALID_HANDLE_VALUE) return 0;
		tap::WriteWavHeader(tap::takeFile, tap::takeRate, tap::takeCh, tap::takeBytes);
		CloseHandle(tap::takeFile);
		tap::takeFile = INVALID_HANDLE_VALUE;
		return tap::takeBytes;
	}
	void TakeAudioOff()
	{
		std::scoped_lock l(tap::mu);
		tap::playOn = false;
		if (tap::playData) UnmapViewOfFile(tap::playData);
		if (tap::playMap) CloseHandle(tap::playMap);
		if (tap::playFile != INVALID_HANDLE_VALUE) CloseHandle(tap::playFile);
		tap::playData = nullptr, tap::playMap = nullptr, tap::playFile = INVALID_HANDLE_VALUE, tap::playBytes = 0;
	}
	bool TakeAudioPlay(const std::filesystem::path& a_wav)
	{
		TakeAudioOff();
		const HANDLE f = CreateFileW(a_wav.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (f == INVALID_HANDLE_VALUE) return false;
		LARGE_INTEGER size{};
		GetFileSizeEx(f, &size);
		const HANDLE m = size.QuadPart > 44 ? CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
		const auto* v = m ? static_cast<const std::uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0)) : nullptr;
		std::uint16_t fmt = 0, ch = 0, bits = 0;
		std::uint32_t rate = 0;
		if (v) std::memcpy(&fmt, v + 20, 2), std::memcpy(&ch, v + 22, 2), std::memcpy(&rate, v + 24, 4), std::memcpy(&bits, v + 34, 2);
		if (!v || std::memcmp(v, "RIFF", 4) != 0 || fmt != 1 || bits != 16 || !ch || !rate) {
			if (v) UnmapViewOfFile(v);
			if (m) CloseHandle(m);
			CloseHandle(f);
			return false;
		}
		std::scoped_lock l(tap::mu);
		tap::playFile = f, tap::playMap = m, tap::playData = v, tap::playBytes = static_cast<std::uint64_t>(size.QuadPart) - 44;
		tap::playRate = static_cast<int>(rate), tap::playCh = ch;
		tap::playOn = true, tap::playRunning = false, tap::playCursor = 0, tap::playFilled = 0, tap::playJumps = 0;
		return true;
	}
	void TakeAudioSet(double a_seconds, bool a_running)
	{
		std::scoped_lock l(tap::mu);
		tap::playWant = a_seconds, tap::playRunning = a_running;
	}
	std::string TakeAudioInfo()
	{
		std::scoped_lock l(tap::mu);
		return std::format("take sound: recording {} ({} bytes, {} Hz x {}), playing {} ({} Hz x {}, {} bytes, filled {}, jumps {})", tap::takeFile != INVALID_HANDLE_VALUE, tap::takeBytes,
			tap::takeRate, tap::takeCh, tap::playOn, tap::playRate, tap::playCh, tap::playBytes, tap::playFilled, tap::playJumps);
	}

	void InstallAudioTap()
	{
		if (tap::installed.exchange(true)) return;
		wchar_t sys[MAX_PATH]{};
		GetSystemDirectoryW(sys, MAX_PATH);
		const std::wstring path = std::wstring(sys) + L"\\winmm.dll";  // (the real one: the game's own folder holds photomode's loader under that name)
		HMODULE            mod = GetModuleHandleW(path.c_str());
		if (!mod) mod = LoadLibraryW(path.c_str());
		void* const open = mod ? reinterpret_cast<void*>(GetProcAddress(mod, "waveOutOpen")) : nullptr;
		void* const write = mod ? reinterpret_cast<void*>(GetProcAddress(mod, "waveOutWrite")) : nullptr;
		const MH_STATUS init = MH_Initialize();
		const bool ok = open && write && (init == MH_OK || init == MH_ERROR_ALREADY_INITIALIZED) &&
			MH_CreateHook(open, reinterpret_cast<void*>(&tap::Open), reinterpret_cast<void**>(&tap::o_open)) == MH_OK &&
			MH_CreateHook(write, reinterpret_cast<void*>(&tap::Write), reinterpret_cast<void**>(&tap::o_write)) == MH_OK &&
			MH_EnableHook(open) == MH_OK && MH_EnableHook(write) == MH_OK;
		if (!ok) tap::installed = false;
		{
			wchar_t exe[MAX_PATH]{};
			GetModuleFileNameW(nullptr, exe, MAX_PATH);
			std::wstring stem = exe;
			stem = stem.substr(stem.find_last_of(L"\\/") + 1);
			std::scoped_lock l(tap::mu);
			tap::guessOk = _wcsicmp(stem.c_str(), L"longshot.exe") == 0 || _wcsicmp(stem.c_str(), L"longshot-game.exe") == 0;
		}
		log::Info("record: sound tap on the game's waveOut output: {}", ok ? "in" : "NOT in (recordings use Windows' loopback)");
	}

	struct Recorder::Impl
	{
		struct Item
		{
			const std::uint8_t* data;
			std::uint32_t       pitch, w, h;
			PixelFormat         fmt;
			std::int64_t        t;
			std::atomic<int>*   busy;
		};

		std::filesystem::path path;
		int                   fps = 60;
		bool                  wantAudio = true;
		int                   aRate = kRate, aCh = kChannels, aBlock = kBlock;  // the sound track's format (the game's own when tapped)
		bool                  systemAudio = false;  // everything on the speakers instead of this game only
		std::uint32_t         hintW = 0, hintH = 0;  // the picture's size when the caller knows it: the encoder is opened at once
		std::int64_t          t0 = 0;        // QPC (100 ns) of the start: both tracks count from here
		std::int64_t          lastIdx = -1;  // (present thread)
		std::atomic<bool>     stopping{ false }, finished{ false }, failed{ false };
		std::atomic<int>      audioState{ 0 };  // 0 starting, 1 capturing, -1 none
		std::atomic<bool>     writerReady{ false };

		std::mutex              mu;
		std::condition_variable cv;
		std::deque<Item>        queue;

		std::thread video, audio;

		Com<IMFSinkWriter> writer;
		DWORD              vStream = 0, aStream = 0;
		std::mutex         writeMu;  // (audio samples wait while the writer is being closed)
		bool               writerOpen = false;

		mutable std::mutex statMu;
		Stats              st;
		double             convSum = 0, writeSum = 0;

		void Fail(std::string why)
		{
			log::Info("record: {}", why);
			std::scoped_lock l(statMu);
			if (st.error.empty()) st.error = std::move(why);
			failed = true;
			stopping = true;
			cv.notify_all();
		}

		bool OpenWriter(std::uint32_t w, std::uint32_t h)
		{
			// (the sound either started by now or is given up on: the file's tracks are fixed once writing begins)
			for (int i = 0; i < 100 && audioState.load() == 0; ++i) Sleep(10);
			const bool withAudio = audioState.load() == 1;
			Com<IMFAttributes> attr;
			MFCreateAttributes(&attr, 4);
			attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
			attr->SetUINT32(MF_LOW_LATENCY, TRUE);
			attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
			HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attr.p, &writer);
			if (FAILED(hr)) return Fail("the video file could not be created (" + Hr(hr) + ")"), false;
			// 0.12 bits per pixel per frame: 3840x2160 at 60 = 60 Mbit/s, 1920x1080 at 60 = 15 Mbit/s (ESTIMATE, a quality choice)
			const UINT32 bitrate = static_cast<UINT32>(std::clamp(static_cast<double>(w) * h * fps * 0.12, 4.0e6, 120.0e6));
			const auto   common = [&](IMFMediaType* t) {
                t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
                MFSetAttributeSize(t, MF_MT_FRAME_SIZE, w, h);
                MFSetAttributeRatio(t, MF_MT_FRAME_RATE, static_cast<UINT32>(fps), 1);
                MFSetAttributeRatio(t, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
                t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
                t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
                t->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
                t->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
                t->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
			};
			Com<IMFMediaType> out, in;
			MFCreateMediaType(&out);
			common(out.p);
			out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
			out->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
			out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
			if (FAILED(hr = writer->AddStream(out.p, &vStream))) return Fail("the H.264 track was refused (" + Hr(hr) + ")"), false;
			MFCreateMediaType(&in);
			common(in.p);
			in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
			in->SetUINT32(MF_MT_DEFAULT_STRIDE, w);
			if (FAILED(hr = writer->SetInputMediaType(vStream, in.p, nullptr)))
				return Fail(std::format("no H.264 encoder took {}x{} at {} fps ({})", w, h, fps, Hr(hr))), false;
			if (withAudio) {
				Com<IMFMediaType> ao, ai;
				MFCreateMediaType(&ao);
				ao->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
				ao->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
				ao->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
				ao->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, aRate);
				ao->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, aCh);
				ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24000);  // 192 kbit/s
				MFCreateMediaType(&ai);
				ai->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
				ai->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
				ai->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
				ai->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, aRate);
				ai->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, aCh);
				ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, aBlock);
				ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, aRate * aBlock);
				if (FAILED(hr = writer->AddStream(ao.p, &aStream)) || FAILED(hr = writer->SetInputMediaType(aStream, ai.p, nullptr))) {
					// (a stream once added can't be taken out again: start the file over without sound)
					log::Info("record: the sound track was refused ({}): recording without sound", Hr(hr));
					writer.Reset();
					audioState = -1;
					return OpenWriter(w, h);
				}
			}
			if (FAILED(hr = writer->BeginWriting())) return Fail("the encoder did not start (" + Hr(hr) + ")"), false;
			// which encoder Windows picked (the card's hardware one is asynchronous and names its vendor)
			std::string name = "unknown";
			bool        hw = false;
			Com<IMFSinkWriterEx> ex;
			if (SUCCEEDED(writer->QueryInterface(IID_PPV_ARGS(&ex)))) {
				for (DWORD i = 0;; ++i) {
					GUID               cat{};
					Com<IMFTransform> mft;
					if (FAILED(ex->GetTransformForStream(vStream, i, &cat, &mft))) break;
					if (cat != MFT_CATEGORY_VIDEO_ENCODER) continue;
					Com<IMFAttributes> ma;
					if (SUCCEEDED(mft->GetAttributes(&ma)) && ma) {
						wchar_t buf[256]{};
						if (SUCCEEDED(ma->GetString(MFT_FRIENDLY_NAME_Attribute, buf, 256, nullptr))) name = NarrowW(buf);
						UINT32  len = 0;
						hw = SUCCEEDED(ma->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &len)) || MFGetAttributeUINT32(ma.p, MF_TRANSFORM_ASYNC, 0) != 0;
					}
				}
			}
			{
				std::scoped_lock l(statMu);
				st.w = w, st.h = h, st.audio = withAudio, st.encoder = name, st.hardware = hw;
			}
			log::Info("record: writing {}x{} at {} fps, {:.0f} Mbit/s, encoder '{}' ({}), sound {}", w, h, fps, bitrate / 1e6, name, hw ? "hardware" : "software",
				withAudio ? "on" : "off");
			{
				std::scoped_lock l(writeMu);
				writerOpen = true;
			}
			t0 = QpcHns();  // both tracks count from the moment the encoder is ready
			writerReady = true;
			return true;
		}

		void VideoThread()
		{
			const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
			const bool mf = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
			if (!mf) Fail("Media Foundation is not available on this Windows");
			std::uint32_t vw = 0, vh = 0;
			if (mf && hintW >= 64 && hintH >= 64) {
				vw = hintW & ~1u, vh = hintH & ~1u;
				OpenWriter(vw, vh);
			}
			for (;;) {
				Item it{};
				{
					std::unique_lock l(mu);
					cv.wait(l, [&] { return !queue.empty() || stopping.load(); });
					if (queue.empty()) break;
					it = queue.front();
					queue.pop_front();
				}
				const std::uint32_t w = it.w & ~1u, h = it.h & ~1u;
				bool                ok = !failed.load() && w >= 64 && h >= 64 && (it.fmt == PixelFormat::RGBA8 || it.fmt == PixelFormat::BGRA8);
				if (ok && !writer && !vw) {
					vw = w, vh = h;
					ok = OpenWriter(w, h);
				} else if (ok && !writer) {
					ok = false;
				} else if (ok && (w != vw || h != vh)) {
					Fail(std::format("the picture changed size ({}x{} -> {}x{}): the recording ends here", vw, vh, w, h));
					ok = false;
				}
				Com<IMFMediaBuffer> buf;
				if (ok && FAILED(MFCreateMemoryBuffer(w * h * 3 / 2, &buf))) ok = false;
				double tc = 0;
				if (ok) {
					BYTE* d = nullptr;
					buf->Lock(&d, nullptr, nullptr);
					const double a = NowMs();
					ToNv12(it.data, it.pitch, w, h, it.fmt == PixelFormat::BGRA8, d, w);
					tc = NowMs() - a;
					buf->Unlock();
					buf->SetCurrentLength(w * h * 3 / 2);
				}
				it.busy->store(0);  // (the renderer may reuse the pixels from here on)
				if (!ok) continue;
				Com<IMFSample> s;
				MFCreateSample(&s);
				s->AddBuffer(buf.p);
				s->SetSampleTime(it.t);
				s->SetSampleDuration(10'000'000 / fps);
				const double  a = NowMs();
				const HRESULT hr = writer->WriteSample(vStream, s.p);
				const double  tw = NowMs() - a;
				if (FAILED(hr)) {
					Fail("the encoder refused a frame (" + Hr(hr) + ")");
					continue;
				}
				std::scoped_lock l(statMu);
				++st.frames;
				convSum += tc, writeSum += tw;
				st.convertMsMax = std::max(st.convertMsMax, tc);
				st.writeMsMax = std::max(st.writeMsMax, tw);
				st.seconds = static_cast<double>(it.t) / 1e7;
			}
			stopping = true;
			if (audio.joinable()) audio.join();
			if (writer) {
				{
					std::scoped_lock l(writeMu);
					writerOpen = false;
				}
				const HRESULT hr = writerReady.load() ? writer->Finalize() : E_FAIL;
				if (FAILED(hr) && !failed.load()) Fail("the video file could not be finished (" + Hr(hr) + ")");
				writer.Reset();
			}
			if (mf) MFShutdown();
			if (com) CoUninitialize();
			finished = true;
		}

		void WriteAudio(const std::uint8_t* pcm, std::uint32_t frames, std::int64_t& written)
		{
			static const std::vector<std::uint8_t> zeros(8000 * 16, 0);  // silence, 8000 sample frames at a time
			while (frames) {
				const std::uint32_t n = pcm ? frames : std::min<std::uint32_t>(frames, 8000);
				Com<IMFMediaBuffer> buf;
				if (FAILED(MFCreateMemoryBuffer(n * aBlock, &buf))) return;
				BYTE* d = nullptr;
				buf->Lock(&d, nullptr, nullptr);
				std::memcpy(d, pcm ? pcm : zeros.data(), static_cast<std::size_t>(n) * aBlock);
				buf->Unlock();
				buf->SetCurrentLength(n * aBlock);
				Com<IMFSample> s;
				MFCreateSample(&s);
				s->AddBuffer(buf.p);
				s->SetSampleTime(written * 10'000'000 / aRate);
				s->SetSampleDuration(static_cast<LONGLONG>(n) * 10'000'000 / aRate);
				{
					std::scoped_lock l(writeMu);
					if (!writerOpen || FAILED(writer->WriteSample(aStream, s.p))) return;
				}
				written += n;
				frames -= n;
				if (pcm) {
					float peak = 0;
					const auto* v = reinterpret_cast<const std::int16_t*>(pcm);
					std::uint64_t loud = 0;
					for (std::uint32_t i = 0; i < n * aCh; ++i) {
						peak = std::max(peak, std::abs(static_cast<float>(v[i])) / 32768.0F);
						loud += v[i] > 3 || v[i] < -3;
					}
					std::scoped_lock l(statMu);
					st.audioPeak = std::max(st.audioPeak, peak);
					st.audioLoud += loud;
					break;
				}
			}
			std::scoped_lock l(statMu);
			st.audioFrames = static_cast<std::uint64_t>(written);
		}

		void AudioThread()
		{
			const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
			if (int r = 0, c = 0; !systemAudio && tap::Format(r, c)) {  // the game's own samples, straight from its output calls
				aRate = r, aCh = c, aBlock = c * 2;
				tap::Enable(true);
				audioState = 1;
				log::Info("record: sound from the game's own output ({} Hz, {} channels)", r, c);
				std::int64_t written = -1;
				while (!stopping.load()) {
					Sleep(5);
					auto blocks = tap::Take(aRate, aCh);
					if (!writerReady.load()) continue;  // (what the game played before the video began is left out)
					const std::int64_t nowHns = QpcHns() - t0;
					for (const auto& b : blocks) {
						if (written < 0) written = 0;
						WriteAudio(b.data(), static_cast<std::uint32_t>(b.size() / static_cast<std::size_t>(aBlock)), written);
					}
					// the game stopped handing sound over (paused, output reopened): silence keeps the track in step with the clock
					const std::int64_t due = (nowHns - 3'000'000) * aRate / 10'000'000 - std::max<std::int64_t>(written, 0);
					if (due > aRate / 4 && (written >= 0 || nowHns > 5'000'000)) {
						if (written < 0) written = 0;
						WriteAudio(nullptr, static_cast<std::uint32_t>(std::min<std::int64_t>(due, aRate * 30LL)), written);
					}
				}
				tap::Enable(false);
				if (com) CoUninitialize();
				return;
			}
			Com<IAudioClient>        client;
			Com<IAudioCaptureClient> capture;
			HANDLE                   ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			std::string              why;
			if (const HRESULT hr = OpenLoopback(systemAudio, client, capture, ev); FAILED(hr)) why = Hr(hr);
			if (!why.empty()) {
				log::Info("record: the game's sound could not be captured ({}): recording without sound", why);
				audioState = -1;
			} else {
				audioState = 1;
				std::int64_t written = -1;  // sound samples written; -1 = nothing yet (the track starts with the first packet's time)
				while (!stopping.load()) {
					WaitForSingleObject(ev, 20);
					const bool   open = writerReady.load();
					std::int64_t nowHns = QpcHns() - t0;
					UINT32       packet = 0;
					while (SUCCEEDED(capture->GetNextPacketSize(&packet)) && packet > 0) {
						BYTE*  data = nullptr;
						UINT32 frames = 0;
						DWORD  flags = 0;
						UINT64 pos = 0, qpc = 0;
						if (FAILED(capture->GetBuffer(&data, &frames, &flags, &pos, &qpc))) break;
						if (open && frames) {
							// where this packet belongs: its own clock time when the device gives one, else now
							std::int64_t t = qpc ? static_cast<std::int64_t>(qpc) - t0 : nowHns - static_cast<std::int64_t>(frames) * 10'000'000 / aRate;
							if (written < 0) {
								written = 0;
								if (t > 0) WriteAudio(nullptr, static_cast<std::uint32_t>(std::min<std::int64_t>(t * aRate / 10'000'000, aRate * 30LL)), written);
							}
							const std::int64_t gap = t * aRate / 10'000'000 - written;  // (samples missing before it: nothing was playing)
							if (gap > aRate * 30 / 1000) WriteAudio(nullptr, static_cast<std::uint32_t>(std::min<std::int64_t>(gap, aRate * 30LL)), written);
							WriteAudio((flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : data, frames, written);
						}
						capture->ReleaseBuffer(frames);
					}
					// nothing playing for a while: keep the sound track going with silence, 50 ms behind the clock
					if (open && written >= 0) {
						const std::int64_t due = (nowHns - 500'000) * aRate / 10'000'000 - written;
						if (due > aRate / 10) WriteAudio(nullptr, static_cast<std::uint32_t>(std::min<std::int64_t>(due, aRate * 30LL)), written);
					} else if (open && nowHns > 2'000'000) {
						written = 0;
						WriteAudio(nullptr, static_cast<std::uint32_t>(std::min<std::int64_t>((nowHns - 500'000) * aRate / 10'000'000, aRate * 30LL)), written);
					}
				}
				client->Stop();
			}
			capture.Reset();
			client.Reset();
			CloseHandle(ev);
			if (com) CoUninitialize();
		}
	};

	std::unique_ptr<Recorder> Recorder::Start(const std::filesystem::path& a_file, int a_fps, bool a_audio, std::uint32_t a_w, std::uint32_t a_h, std::string& a_err, bool a_systemAudio)
	{
		std::error_code ec;
		std::filesystem::create_directories(a_file.parent_path(), ec);
		if (a_file.empty() || !std::filesystem::is_directory(a_file.parent_path(), ec)) {
			a_err = "the video folder does not exist";
			return nullptr;
		}
		if (!LoadLibraryW(L"mfplat.dll") || !LoadLibraryW(L"mfreadwrite.dll")) {  // (delay-loaded: Windows N editions lack them)
			a_err = "this Windows has no Media Foundation (video encoder)";
			return nullptr;
		}
		std::unique_ptr<Recorder> r(new Recorder);
		r->_i = std::make_unique<Impl>();
		auto& i = *r->_i;
		i.path = a_file;
		i.fps = std::clamp(a_fps, 10, 120);
		i.wantAudio = a_audio;
		i.systemAudio = a_systemAudio;
		i.hintW = a_w, i.hintH = a_h;
		i.t0 = QpcHns();
		if (a_audio) i.audio = std::thread([p = r->_i.get()] { p->AudioThread(); });
		else i.audioState = -1;
		i.video = std::thread([p = r->_i.get()] { p->VideoThread(); });
		log::Info("record: started, {} fps, file {}", i.fps, NarrowW(a_file.c_str()));
		return r;
	}

	Recorder::~Recorder()
	{
		Stop();
		if (_i->video.joinable()) _i->video.join();
		if (_i->audio.joinable()) _i->audio.join();
	}

	bool Recorder::WantFrame(std::int64_t& a_timeHns)
	{
		if (_i->stopping.load() || !_i->writerReady.load()) return false;
		const std::int64_t idx = (QpcHns() - _i->t0) * _i->fps / 10'000'000;
		if (idx <= _i->lastIdx) return false;
		_i->lastIdx = idx;
		a_timeHns = idx * 10'000'000 / _i->fps;
		std::scoped_lock l(_i->statMu);
		++_i->st.wanted;
		return true;
	}

	void Recorder::Frame(const std::uint8_t* a_data, std::uint32_t a_pitch, std::uint32_t a_w, std::uint32_t a_h, PixelFormat a_format, std::int64_t a_timeHns,
		std::atomic<int>* a_busy)
	{
		{
			std::scoped_lock l(_i->mu);
			if (!_i->stopping.load()) {
				_i->queue.push_back({ a_data, a_pitch, a_w, a_h, a_format, a_timeHns, a_busy });
				a_busy = nullptr;
			}
		}
		if (a_busy) a_busy->store(0);
		else _i->cv.notify_one();
	}

	void Recorder::Stop()
	{
		{
			std::scoped_lock l(_i->mu);
			_i->stopping = true;
		}
		_i->cv.notify_all();
	}

	bool Recorder::Finished() const { return _i->finished.load(); }
	bool Recorder::Ready() const { return _i->writerReady.load(); }

	Stats Recorder::GetStats() const
	{
		std::scoped_lock l(_i->statMu);
		Stats s = _i->st;
		if (s.frames) s.convertMsAvg = _i->convSum / static_cast<double>(s.frames), s.writeMsAvg = _i->writeSum / static_cast<double>(s.frames);
		return s;
	}

	const std::filesystem::path& Recorder::Path() const { return _i->path; }

	std::string OwnSessionInfo()
	{
		const bool  com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
		std::string out;
		{
			Com<IMMDeviceEnumerator>     en;
			Com<IMMDevice>               dev;
			Com<IAudioSessionManager2>   mgr;
			Com<IAudioSessionEnumerator> sessions;
			int                          n = 0;
			if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
				SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
				SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr))) &&
				SUCCEEDED(mgr->GetSessionEnumerator(&sessions)) && SUCCEEDED(sessions->GetCount(&n))) {
				for (int i = 0; i < n; ++i) {
					Com<IAudioSessionControl>  c;
					Com<IAudioSessionControl2> c2;
					DWORD                      pid = 0;
					if (FAILED(sessions->GetSession(i, &c)) || FAILED(c->QueryInterface(IID_PPV_ARGS(&c2))) || FAILED(c2->GetProcessId(&pid)) || pid != GetCurrentProcessId())
						continue;
					AudioSessionState          state = AudioSessionStateInactive;
					c->GetState(&state);
					Com<IAudioMeterInformation> meter;
					Com<ISimpleAudioVolume>     vol;
					float                       peak = -1, v = -1;
					if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&meter)))) meter->GetPeakValue(&peak);
					if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&vol)))) vol->GetMasterVolume(&v);
					out += std::format("[session state {} (1 = playing), meter peak {:.5f}, volume {:.3f}] ", static_cast<int>(state), peak, v);
				}
			}
		}
		if (com) CoUninitialize();
		return out.empty() ? "no sound session of this game on the default speakers" : out;
	}

	std::string LoopbackTest(bool a_system, int a_ms)
	{
		const bool               com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
		std::string              out;
		HANDLE                   ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		{
			Com<IAudioClient>        client;
			Com<IAudioCaptureClient> capture;
			if (const HRESULT hr = OpenLoopback(a_system, client, capture, ev); FAILED(hr)) {
				out = "could not open (" + Hr(hr) + ")";
			} else {
				std::uint64_t frames = 0, loud = 0, silentFrames = 0;
				int           peak = 0;
				const auto    end = GetTickCount64() + static_cast<ULONGLONG>(a_ms);
				while (GetTickCount64() < end) {
					WaitForSingleObject(ev, 20);
					UINT32 packet = 0;
					while (SUCCEEDED(capture->GetNextPacketSize(&packet)) && packet > 0) {
						BYTE*  data = nullptr;
						UINT32 n = 0;
						DWORD  flags = 0;
						if (FAILED(capture->GetBuffer(&data, &n, &flags, nullptr, nullptr))) break;
						frames += n;
						if (flags & AUDCLNT_BUFFERFLAGS_SILENT) silentFrames += n;
						else
							for (UINT32 i = 0; i < n * kChannels; ++i) {
								const int v = std::abs(static_cast<int>(reinterpret_cast<const std::int16_t*>(data)[i]));
								peak = std::max(peak, v);
								loud += v > 3;
							}
						capture->ReleaseBuffer(n);
					}
				}
				client->Stop();
				out = std::format("{} sample frames ({} flagged silent), peak {} of 32768, {} samples above 3", frames, silentFrames, peak, loud);
			}
		}
		CloseHandle(ev);
		if (com) CoUninitialize();
		return out;
	}

	static std::atomic<int> g_labQuiet{ -1 };  // what the lab thread keeps the game's volume at (1 quiet, 0 full); `rec mute` changes it

	void LabMuteFromEnv()
	{
		wchar_t v[8]{};
		if (!GetEnvironmentVariableW(L"PM_LAB_MUTE", v, 8) || (v[0] != L'1' && v[0] != L'0')) return;
		// (Windows remembers an app's volume: 0 puts the lab game back to full volume, for runs with the speakers themselves muted)
		g_labQuiet = v[0] == L'1';
		std::thread([] {  // the game opens its sound some time after start; stay on it for the whole run
			bool said = false;
			for (;;) {
				const bool quiet = g_labQuiet.load() != 0;
				if (MuteOwnSession(quiet) && !said) said = true, log::Info("record: lab: this game's volume is {} (PM_LAB_MUTE)", quiet ? "1 %" : "full");
				Sleep(said ? 2000 : 100);
			}
		}).detach();
	}

	bool MuteOwnSession(bool a_mute)
	{
		if (g_labQuiet.load() >= 0) g_labQuiet = a_mute;
		const bool com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
		bool       found = false;
		{
			Com<IMMDeviceEnumerator>     en;
			Com<IMMDevice>               dev;
			Com<IAudioSessionManager2>   mgr;
			Com<IAudioSessionEnumerator> sessions;
			int                          n = 0;
			if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
				SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
				SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr))) &&
				SUCCEEDED(mgr->GetSessionEnumerator(&sessions)) && SUCCEEDED(sessions->GetCount(&n))) {
				for (int i = 0; i < n; ++i) {
					Com<IAudioSessionControl>  c;
					Com<IAudioSessionControl2> c2;
					Com<ISimpleAudioVolume>    vol;
					DWORD                      pid = 0;
					if (FAILED(sessions->GetSession(i, &c)) || FAILED(c->QueryInterface(IID_PPV_ARGS(&c2))) || FAILED(c2->GetProcessId(&pid)) ||
						pid != GetCurrentProcessId() || FAILED(c->QueryInterface(IID_PPV_ARGS(&vol))))
						continue;
					found = SUCCEEDED(vol->SetMasterVolume(a_mute ? 0.01F : 1.0F, nullptr)) || found;  // (-40 dB: next to inaudible, but not digital silence)
				}
			}
		}
		if (com) CoUninitialize();
		return found;
	}
}
