// Offline check of the Opus voice path: microphone -> encoder -> packets -> decoder -> output,
// with this process as both talker and listener. Reads xlive_steamworks.json next to the exe.
//   opus_loopback.exe [seconds] [--list] [--window] [--remove-menu]
#include "core/config.h"
#include "core/log.h"
#include "core/opusvoice.h"
#include "core/utils.h"
#include "core/users.h"
#include "gtaiv_voice.h"

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <vector>

using namespace xls;

// config.cpp asks these of the title extension API (api/xls_ext.cpp), not linked here
namespace xls {
bool ExtAchievementName(unsigned int, std::string*) { return false; }
bool ExtLeaderboardName(unsigned int, std::string*) { return false; }
// The voice window's nickname box, without Steam
std::string UserSteamGamertag() { return "Tester"; }
static std::string g_testName = "Tester";
const char* UserName(DWORD) { return g_testName.c_str(); }
std::string UserSetNickname(const std::string& name) { g_testName = name.empty() ? "Tester" : name.substr(0, 15); return g_testName; }
}

int main(int argc, char** argv)
{
	int seconds = 5;
	bool listOnly = false;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--list")) listOnly = true;
		else if (!strcmp(argv[i], "--window")) { ConfigLoad(); gtaiv::RunVoiceWindow(); return 0; }
		else if (!strcmp(argv[i], "--remove-menu")) { gtaiv::RemoveMenuRows(); printf("%s\n", gtaiv::g_menuCleanupReport.empty() ? "nothing to remove" : gtaiv::g_menuCleanupReport.c_str()); return 0; }
		else seconds = atoi(argv[i]);
	}
	ConfigLoad();
	printf("engine %s, push-to-talk %d, threshold %.0f dB, bitrate %d, volume %.2f\n", Cfg().voiceEngine.c_str(),
		Cfg().voicePushToTalk, Cfg().voiceThresholdDb, Cfg().voiceBitrate, Cfg().voiceOutputVolume);
	for (int capture = 1; capture >= 0; capture--) {
		auto list = opusvoice::ListDevices(capture != 0);
		printf("%s devices: %u\n", capture ? "capture" : "render", (unsigned)list.size());
		for (auto& d : list) {
			printf("  %s\n", WideToUtf8(d.name.c_str()).c_str());
		}
	}
	if (listOnly) {
		return 0;
	}
	opusvoice::StartCapture();
	uint32_t packets = 0, bytes = 0, maxPacket = 0;
	DWORD end = GetTickCount() + seconds * 1000;
	while (GetTickCount() < end) {
		std::vector<uint8_t> frame;
		while (opusvoice::PopFrame(frame)) {
			if (!opusvoice::IsFrame(frame.data(), frame.size())) {
				printf("bad frame\n");
				return 1;
			}
			packets++;
			bytes += (uint32_t)frame.size();
			if (frame.size() > maxPacket) maxPacket = (uint32_t)frame.size();
			opusvoice::Submit(1, frame.data(), frame.size());
		}
		Sleep(10);
	}
	opusvoice::StopCapture();
	Sleep(300);
	opusvoice::Stats s = opusvoice::TakeStats();
	printf("captured %u frames (peak %.1f dB), encoded %u, gated %u; packets %u, %u B (avg %.1f, max %u)\n",
		s.captured, s.peakDb, s.encoded, s.gated, packets, bytes, packets ? (double)bytes / packets : 0.0, maxPacket);
	printf("decoded %u, concealed %u, late %u, underruns %u, dropped %u, errors %u\n",
		s.decoded, s.concealed, s.late, s.underruns, s.dropped, s.errors);
	bool ok = s.captured > (uint32_t)(seconds * 40) && s.errors == 0 && s.decoded == packets;
	printf(ok ? "PASS\n" : "FAIL\n");
	return ok ? 0 : 1;
}
