#pragma once
// Video recording from inside the game (2026-12-03, Motion milestone 1): the finished frames photomode shows go to an
// H.264 .mp4 through Windows' own Media Foundation (the graphics card's hardware encoder when there is one), with the
// game's own sound (WASAPI loopback of this process only) as AAC. Nothing to install, nothing leaves the game process.
//
// Threads: the renderer's present thread asks WantFrame() once a present and later hands the pixels over with Frame();
// a worker turns them into NV12 and feeds the encoder; a second worker captures the sound. The present thread never
// waits for either: when the encoder is behind, frames are dropped (counted), the game is not slowed.
#include "Shutter.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace pm::rec
{
	struct Stats
	{
		std::uint64_t wanted = 0;      // frames that were due
		std::uint64_t frames = 0;      // frames written
		std::uint64_t audioFrames = 0; // sound samples written (per channel)
		std::uint32_t w = 0, h = 0;
		double        convertMsAvg = 0, convertMsMax = 0;  // colour conversion per frame (worker thread)
		double        writeMsAvg = 0, writeMsMax = 0;      // handing a frame to the encoder (worker thread)
		double        seconds = 0;
		std::uint64_t audioLoud = 0;   // sound samples above the noise floor (more than 3 of 32768)
		float         audioPeak = 0;   // loudest sample seen, 0..1 (0 = silence)
		bool          audio = false;   // the file has a sound track
		bool          hardware = false;
		std::string   encoder;         // the encoder Windows picked
		std::string   error;           // why it failed, when it did
	};

	class Recorder
	{
	public:
		// a_fps: the video's frame rate (frames the game shows in between are skipped). Returns null and a_err on failure.
		// a_w, a_h: the picture's size when known (the encoder then opens at once; WantFrame says no until it is ready), else 0.
		static std::unique_ptr<Recorder> Start(const std::filesystem::path& a_file, int a_fps, bool a_audio, std::uint32_t a_w, std::uint32_t a_h, std::string& a_err,
			bool a_systemAudio = false);  // a_systemAudio: everything on the speakers instead of this game's sound only
		~Recorder();  // stops and waits for the file to be closed

		// Present thread. True when a frame is due now; a_timeHns is its place in the video (100 ns units).
		bool WantFrame(std::int64_t& a_timeHns);
		// Present thread. The pixels stay readable until the recorder sets *a_busy to 0 (it always does, also on failure).
		void Frame(const std::uint8_t* a_data, std::uint32_t a_pitch, std::uint32_t a_w, std::uint32_t a_h, PixelFormat a_format, std::int64_t a_timeHns,
			std::atomic<int>* a_busy);

		void                                       Stop();            // begins closing the file in the background
		[[nodiscard]] bool                         Ready() const;     // the encoder is open: frames are being taken
		[[nodiscard]] bool                         Finished() const;  // the file is closed (or it failed)
		[[nodiscard]] Stats                        GetStats() const;
		[[nodiscard]] const std::filesystem::path& Path() const;

		struct Impl;

	private:
		Recorder() = default;
		std::unique_ptr<Impl> _i;
	};

	// Lab only: mute / unmute this process's sound on the speakers (the recording still gets it if Windows taps the
	// stream before the session volume; that is what the lab run checks). False when no sound session was found.
	bool MuteOwnSession(bool a_mute);
	// Lab only: with the environment variable PM_LAB_MUTE=1 the game is kept muted on the speakers from its start.
	void LabMuteFromEnv();
	// World replay takes: the game's own sound kept in a WAV while a take records (false when the game's output is not known),
	// and played in place of the game's sound while the take plays (silent while paused or at another speed)
	bool          TakeAudioStart(const std::filesystem::path& a_wav);
	std::uint64_t TakeAudioStop();  // bytes of sound written
	bool          TakeAudioPlay(const std::filesystem::path& a_wav);
	void          TakeAudioSet(double a_seconds, bool a_running);  // present thread: where the replay is
	void          TakeAudioOff();
	std::string   TakeAudioInfo();
	// At load: hooks the game's waveOut calls so recordings get the game's own samples (see VideoRecorder.cpp).
	void InstallAudioTap();
	// Test: this game's sound sessions on the default speakers (state, level meter, volume).
	std::string OwnSessionInfo();
	// Test: listens for a_ms and says what arrived (a_system false: this process only; true: everything on the speakers). Blocks.
	std::string LoopbackTest(bool a_system, int a_ms);
}
