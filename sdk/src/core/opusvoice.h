// Our own voice path for the XHV engine: WASAPI capture on a chosen microphone, Opus at 48 kHz in
// 20 ms frames, one decoder and jitter buffer per talker, every talker mixed into one WASAPI stream
// on a chosen output. Only built with XLS_OPUS (libopus linked); voice.engine = "opus" selects it.
#pragma once

#include <stdint.h>
#include <string>
#include <vector>

namespace xls {
namespace opusvoice {

struct Device {
	std::wstring id;
	std::wstring name;
};

// Built with Opus and selected in the config.
bool Enabled();

// Active endpoints, sorted by name. Safe on any thread.
std::vector<Device> ListDevices(bool capture);
// "" = the system default. The stream reopens on the new device.
void SetDevice(bool capture, const std::wstring& id);
std::wstring CurrentDevice(bool capture);

// Microphone on/off (the title's local voice processing).
void StartCapture();
void StopCapture();

// A settings window: keeps the microphone open for its level meter while the title is not
// recording (nothing is queued for the title then), plays the encoded voice back locally, mutes.
void SetMonitor(bool on);
void SetLoopback(bool on);
void SetMuted(bool muted);
bool Muted();

struct Level {
	bool open = false;        // the microphone stream runs
	float db = -120.0f;       // the last 20 ms frame
	bool sending = false;     // that frame passed the gate (push-to-talk / threshold / mute)
};
Level CurrentLevel();

// A framed packet for the title to send ("XO", version, sequence, Opus data). False when none.
bool PopFrame(std::vector<uint8_t>& frame);
// One of our packets (not Steam voice).
bool IsFrame(const uint8_t* data, size_t size);
// A packet from a remote talker: decoded and queued for playback.
void Submit(uint64_t talker, const uint8_t* data, size_t size);
void RemoveTalker(uint64_t talker);
// Per-talker volume, 1 = as sent (proximity chat). Ramped over one mix block; kept until removed.
void SetTalkerGain(uint64_t talker, float gain);
// GetTickCount() of the talker's last packet, 0 when never.
uint32_t TalkerLastPacket(uint64_t talker);

// True while the push-to-talk key is held (always true without push-to-talk) and a window of the
// process has the focus.
bool TalkKeyHeld();

struct Stats {
	uint32_t captured = 0;    // 20 ms frames from the microphone
	uint32_t encoded = 0;     // frames past the gate
	uint32_t gated = 0;       // frames held back (push-to-talk up, or below the voice threshold)
	float peakDb = -120.0f;   // loudest frame
	uint32_t decoded = 0;
	uint32_t concealed = 0;   // lost frames filled by FEC or PLC
	uint32_t late = 0;        // duplicates and frames behind the sequence
	uint32_t underruns = 0;   // a talker ran dry while playing
	uint32_t dropped = 0;     // samples dropped from a talker's buffer for latency
	uint32_t errors = 0;      // device or codec errors
};
Stats TakeStats();

}
}
