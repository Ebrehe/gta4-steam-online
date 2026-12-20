// See opusvoice.h. Two threads: capture (WASAPI -> 48 kHz mono -> gate -> Opus) and render
// (talkers' jitter buffers -> mix -> WASAPI). The title's thread only moves packets.
#include "core/opusvoice.h"

#include "core/config.h"
#include "core/log.h"
#include "core/utils.h"

#if XLS_OPUS

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <propsys.h>
#include <opus.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

namespace xls {
namespace opusvoice {

namespace {

const int kRate = 48000;
const int kFrame = 960;                 // 20 ms
const int kMaxPacket = 400;
const uint8_t kMagic0 = 'X', kMagic1 = 'O', kVersion = 1;
const size_t kHeader = 5;               // magic (2), version, sequence (2, little endian)
const size_t kStartBuffer = kFrame * 3; // a talker starts playing with 60 ms queued
const size_t kMaxBuffer = kFrame * 15;  // over 300 ms queued: drop down to kTrimBuffer
const size_t kTrimBuffer = kFrame * 4;
const int kHangoverFrames = 15;         // the open mic stays open 300 ms after the voice

const PROPERTYKEY kFriendlyName = { { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14 };
const GUID kSubtypeFloat = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

std::mutex g_mutex;                     // everything below that two threads touch
Stats g_stats;
std::deque<std::vector<uint8_t>> g_outgoing;
std::wstring g_deviceId[2];             // [0] output, [1] capture
std::atomic<int> g_generation[2];       // bumped to reopen a stream

std::atomic<bool> g_captureWanted{ false };   // the capture thread runs
std::atomic<bool> g_titleWants{ false };      // the title records: frames go to g_outgoing
std::atomic<bool> g_monitorWants{ false };    // a settings window shows the level
std::atomic<bool> g_loopback{ false };
std::atomic<bool> g_muted{ false };
std::atomic<bool> g_streamOpen{ false };
std::atomic<float> g_levelDb{ -120.0f };
std::atomic<bool> g_levelSending{ false };
std::mutex g_control;                         // starting and stopping the capture thread
const uint64_t kSelfTalker = ~0ull;           // the loopback's talker
std::thread g_captureThread;
std::thread g_renderThread;
std::atomic<bool> g_renderStarted{ false };

struct Talker {
	OpusDecoder* decoder = nullptr;
	bool hasSequence = false;
	uint16_t nextSequence = 0;
	std::deque<float> samples;
	bool playing = false;
	float gain = 1.0f;       // wanted volume
	float applied = 1.0f;    // volume of the last mixed sample
	uint32_t lastPacket = 0;
	~Talker()
	{
		if (decoder) {
			opus_decoder_destroy(decoder);
		}
	}
};
std::map<uint64_t, std::unique_ptr<Talker>> g_talkers;

template<class T> void SafeRelease(T*& p)
{
	if (p) {
		p->Release();
		p = nullptr;
	}
}

// Linear resampler: in samples at rate 'from' to rate 'to', one stream at a time.
struct Resampler {
	double step = 1.0;  // input samples per output sample
	double t = 0.0;
	float prev = 0.0f;
	void Set(int from, int to) { step = (double)from / (double)to; t = 0.0; prev = 0.0f; }
	void Process(const float* in, size_t count, std::vector<float>& out)
	{
		for (size_t i = 0; i < count; i++) {
			float cur = in[i];
			while (t < 1.0) {
				out.push_back(prev + (cur - prev) * (float)t);
				t += step;
			}
			t -= 1.0;
			prev = cur;
		}
	}
};

struct Format {
	int rate = 0;
	int channels = 0;
	int bits = 0;
	bool isFloat = false;
	int blockAlign = 0;
};

Format ReadFormat(const WAVEFORMATEX* wf)
{
	Format f;
	f.rate = (int)wf->nSamplesPerSec;
	f.channels = wf->nChannels;
	f.bits = wf->wBitsPerSample;
	f.blockAlign = wf->nBlockAlign;
	f.isFloat = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
	if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
		const WAVEFORMATEXTENSIBLE* ext = (const WAVEFORMATEXTENSIBLE*)wf;
		f.isFloat = IsEqualGUID(ext->SubFormat, kSubtypeFloat) != 0;
		if (ext->Samples.wValidBitsPerSample) {
			// container size stays wBitsPerSample
		}
	}
	return f;
}

float ReadSample(const uint8_t* p, const Format& f)
{
	if (f.isFloat) {
		return *(const float*)p;
	}
	switch (f.bits) {
		case 16: return *(const int16_t*)p / 32768.0f;
		case 24: return (float)((int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8) / 8388608.0f;
		case 32: return *(const int32_t*)p / 2147483648.0f;
		default: return 0.0f;
	}
}

void WriteSample(uint8_t* p, const Format& f, float v)
{
	v = std::max(-1.0f, std::min(1.0f, v));
	if (f.isFloat) {
		*(float*)p = v;
		return;
	}
	switch (f.bits) {
		case 16: *(int16_t*)p = (int16_t)lrintf(v * 32767.0f); break;
		case 24: { int32_t s = (int32_t)lrintf(v * 8388607.0f); p[0] = (uint8_t)s; p[1] = (uint8_t)(s >> 8); p[2] = (uint8_t)(s >> 16); break; }
		case 32: *(int32_t*)p = (int32_t)llrint((double)v * 2147483647.0); break;
	}
}

std::wstring DeviceName(IMMDevice* device)
{
	std::wstring name;
	IPropertyStore* store = nullptr;
	if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store))) {
		PROPVARIANT value;
		PropVariantInit(&value);
		if (SUCCEEDED(store->GetValue(kFriendlyName, &value)) && value.vt == VT_LPWSTR && value.pwszVal) {
			name = value.pwszVal;
		}
		PropVariantClear(&value);
		store->Release();
	}
	return name;
}

std::vector<Device> EnumerateNow(bool capture)
{
	std::vector<Device> list;
	IMMDeviceEnumerator* enumerator = nullptr;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&enumerator))) {
		return list;
	}
	IMMDeviceCollection* collection = nullptr;
	if (SUCCEEDED(enumerator->EnumAudioEndpoints(capture ? eCapture : eRender, DEVICE_STATE_ACTIVE, &collection))) {
		UINT count = 0;
		collection->GetCount(&count);
		for (UINT i = 0; i < count; i++) {
			IMMDevice* device = nullptr;
			if (SUCCEEDED(collection->Item(i, &device))) {
				LPWSTR id = nullptr;
				if (SUCCEEDED(device->GetId(&id))) {
					list.push_back({ id, DeviceName(device) });
					CoTaskMemFree(id);
				}
				device->Release();
			}
		}
		collection->Release();
	}
	enumerator->Release();
	std::sort(list.begin(), list.end(), [](const Device& a, const Device& b) { return a.name < b.name; });
	return list;
}

// The configured device: an exact id, or the first whose name contains the config's text.
IMMDevice* OpenDevice(IMMDeviceEnumerator* enumerator, bool capture, const std::wstring& id)
{
	IMMDevice* device = nullptr;
	if (!id.empty() && SUCCEEDED(enumerator->GetDevice(id.c_str(), &device))) {
		return device;
	}
	const std::wstring& wanted = capture ? Cfg().voiceInputDevice : Cfg().voiceOutputDevice;
	if (id.empty() && !wanted.empty()) {
		std::wstring lower = wanted;
		std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
		for (const Device& d : EnumerateNow(capture)) {
			std::wstring name = d.name;
			std::transform(name.begin(), name.end(), name.begin(), ::towlower);
			if (name.find(lower) != std::wstring::npos && SUCCEEDED(enumerator->GetDevice(d.id.c_str(), &device))) {
				return device;
			}
		}
	}
	if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(capture ? eCapture : eRender, capture ? eCommunications : eConsole, &device))) {
		return device;
	}
	return nullptr;
}

void CountError()
{
	std::lock_guard<std::mutex> guard(g_mutex);
	g_stats.errors++;
}

// ---- capture ------------------------------------------------------------------------------

void CaptureThread()
{
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	DWORD taskIndex = 0;
	HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

	int error = 0;
	OpusEncoder* encoder = opus_encoder_create(kRate, 1, OPUS_APPLICATION_VOIP, &error);
	if (!encoder) {
		XLS_LOG_ERROR("opusvoice: encoder failed (%d).", error);
		return;
	}
	opus_encoder_ctl(encoder, OPUS_SET_BITRATE(Cfg().voiceBitrate));
	opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(8));
	opus_encoder_ctl(encoder, OPUS_SET_INBAND_FEC(1));
	opus_encoder_ctl(encoder, OPUS_SET_PACKET_LOSS_PERC(10));
	opus_encoder_ctl(encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

	uint16_t sequence = 0;
	int hangover = 0;
	std::vector<float> pending;   // 48 kHz mono waiting for a full frame
	std::vector<float> mono;

	while (g_captureWanted) {
		IMMDeviceEnumerator* enumerator = nullptr;
		IMMDevice* device = nullptr;
		IAudioClient* client = nullptr;
		IAudioCaptureClient* capture = nullptr;
		WAVEFORMATEX* mix = nullptr;
		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		int generation = g_generation[1];
		std::wstring id;
		{
			std::lock_guard<std::mutex> guard(g_mutex);
			id = g_deviceId[1];
		}
		HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
		if (SUCCEEDED(hr)) {
			device = OpenDevice(enumerator, true, id);
			hr = device ? device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client) : E_FAIL;
		}
		if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
		if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 400000, 0, mix, nullptr);
		if (SUCCEEDED(hr)) hr = client->SetEventHandle(event);
		if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioCaptureClient), (void**)&capture);
		if (SUCCEEDED(hr)) hr = client->Start();

		if (SUCCEEDED(hr)) {
			Format f = ReadFormat(mix);
			XLS_LOG_INFO("opusvoice: microphone \"%s\" open (%d Hz, %d ch, %d bit%s).", WideToUtf8(DeviceName(device).c_str()).c_str(), f.rate, f.channels, f.bits, f.isFloat ? " float" : "");
			Resampler resampler;
			resampler.Set(f.rate, kRate);
			pending.clear();
			g_streamOpen = true;
			while (g_captureWanted && generation == g_generation[1]) {
				if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0) {
					continue;
				}
				UINT32 packet = 0;
				bool lost = false;
				while (SUCCEEDED(hr = capture->GetNextPacketSize(&packet)) && packet) {
					BYTE* data = nullptr;
					UINT32 frames = 0;
					DWORD flags = 0;
					if (FAILED(hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) {
						break;
					}
					mono.resize(frames);
					for (UINT32 i = 0; i < frames; i++) {
						float sum = 0.0f;
						if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
							for (int c = 0; c < f.channels; c++) {
								sum += ReadSample(data + i * f.blockAlign + c * (f.bits / 8), f);
							}
						}
						mono[i] = sum / (float)f.channels * Cfg().voiceInputGain;
					}
					capture->ReleaseBuffer(frames);
					resampler.Process(mono.data(), mono.size(), pending);
				}
				if (FAILED(hr)) {
					lost = true;
				}

				size_t offset = 0;
				while (pending.size() - offset >= (size_t)kFrame) {
					const float* pcm = pending.data() + offset;
					offset += kFrame;
					double energy = 0.0;
					for (int i = 0; i < kFrame; i++) {
						energy += (double)pcm[i] * pcm[i];
					}
					float db = energy > 0.0 ? (float)(10.0 * log10(energy / kFrame)) : -120.0f;
					bool send;
					if (g_muted) {
						send = false;
						hangover = 0;
					}
					else if (Cfg().voicePushToTalk) {
						send = TalkKeyHeld();
					}
					else {
						if (db >= Cfg().voiceThresholdDb) {
							hangover = kHangoverFrames;
						}
						send = hangover > 0;
						if (hangover > 0) {
							hangover--;
						}
					}
					std::vector<uint8_t> frame;
					if (send) {
						uint8_t buffer[kMaxPacket];
						int bytes = opus_encode_float(encoder, pcm, kFrame, buffer, kMaxPacket);
						if (bytes > 0) {
							frame.reserve(kHeader + bytes);
							frame.push_back(kMagic0);
							frame.push_back(kMagic1);
							frame.push_back(kVersion);
							frame.push_back((uint8_t)sequence);
							frame.push_back((uint8_t)(sequence >> 8));
							frame.insert(frame.end(), buffer, buffer + bytes);
							sequence++;
						}
					}
					g_levelDb = db;
					g_levelSending = !frame.empty();
					if (!frame.empty() && g_loopback) {
						Submit(kSelfTalker, frame.data(), frame.size());
					}
					std::lock_guard<std::mutex> guard(g_mutex);
					g_stats.captured++;
					g_stats.peakDb = std::max(g_stats.peakDb, db);
					if (!frame.empty()) {
						g_stats.encoded++;
						if (g_titleWants) {
							g_outgoing.push_back(std::move(frame));
							while (g_outgoing.size() > 25) {   // the title stopped taking data: keep the last 500 ms
								g_outgoing.pop_front();
							}
						}
					}
					else {
						g_stats.gated++;
					}
				}
				pending.erase(pending.begin(), pending.begin() + offset);
				if (lost) {
					XLS_LOG_WARN("opusvoice: microphone lost (0x%08x), reopening.", (unsigned)hr);
					break;
				}
			}
			client->Stop();
			g_streamOpen = false;
			g_levelDb = -120.0f;
			g_levelSending = false;
		}
		else {
			XLS_LOG_WARN("opusvoice: no microphone (0x%08x), retrying in 2 s.", (unsigned)hr);
			CountError();
		}
		SafeRelease(capture);
		SafeRelease(client);
		SafeRelease(device);
		SafeRelease(enumerator);
		if (mix) {
			CoTaskMemFree(mix);
		}
		CloseHandle(event);
		if (FAILED(hr) && g_captureWanted) {
			for (int i = 0; i < 20 && g_captureWanted && generation == g_generation[1]; i++) {
				Sleep(100);
			}
		}
	}
	opus_encoder_destroy(encoder);
	if (task) {
		AvRevertMmThreadCharacteristics(task);
	}
	CoUninitialize();
	XLS_LOG_INFO("opusvoice: microphone closed.");
}

// ---- render -------------------------------------------------------------------------------

// count samples of every playing talker, summed, at 48 kHz mono
void Mix(float* out, size_t count)
{
	std::fill(out, out + count, 0.0f);
	std::lock_guard<std::mutex> guard(g_mutex);
	for (auto& entry : g_talkers) {
		Talker& t = *entry.second;
		if (!t.playing) {
			if (t.samples.size() >= kStartBuffer) {
				t.playing = true;
			}
			else {
				continue;
			}
		}
		size_t take = std::min(count, t.samples.size());
		float step = take ? (t.gain - t.applied) / (float)take : 0.0f;
		for (size_t i = 0; i < take; i++) {
			t.applied += step;
			out[i] += t.samples[i] * t.applied;
		}
		t.applied = t.gain;
		t.samples.erase(t.samples.begin(), t.samples.begin() + take);
		if (t.samples.empty()) {
			t.playing = false;
			if (take < count) {
				g_stats.underruns++;
			}
		}
	}
	float volume = Cfg().voiceOutputVolume;
	for (size_t i = 0; i < count; i++) {
		out[i] *= volume;
	}
}

void RenderThread()
{
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	DWORD taskIndex = 0;
	HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
	std::vector<float> mixed(kFrame / 2);
	std::vector<float> resampled;
	size_t resampledUsed = 0;

	for (;;) {
		IMMDeviceEnumerator* enumerator = nullptr;
		IMMDevice* device = nullptr;
		IAudioClient* client = nullptr;
		IAudioRenderClient* render = nullptr;
		WAVEFORMATEX* mix = nullptr;
		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		int generation = g_generation[0];
		std::wstring id;
		{
			std::lock_guard<std::mutex> guard(g_mutex);
			id = g_deviceId[0];
		}
		UINT32 bufferFrames = 0;
		HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
		if (SUCCEEDED(hr)) {
			device = OpenDevice(enumerator, false, id);
			hr = device ? device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client) : E_FAIL;
		}
		if (SUCCEEDED(hr)) hr = client->GetMixFormat(&mix);
		if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 400000, 0, mix, nullptr);
		if (SUCCEEDED(hr)) hr = client->SetEventHandle(event);
		if (SUCCEEDED(hr)) hr = client->GetBufferSize(&bufferFrames);
		if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioRenderClient), (void**)&render);
		if (SUCCEEDED(hr)) hr = client->Start();

		if (SUCCEEDED(hr)) {
			Format f = ReadFormat(mix);
			XLS_LOG_INFO("opusvoice: output \"%s\" open (%d Hz, %d ch, %d bit%s).", WideToUtf8(DeviceName(device).c_str()).c_str(), f.rate, f.channels, f.bits, f.isFloat ? " float" : "");
			Resampler resampler;
			resampler.Set(kRate, f.rate);
			resampled.clear();
			resampledUsed = 0;
			while (generation == g_generation[0]) {
				if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0) {
					continue;
				}
				UINT32 padding = 0;
				if (FAILED(hr = client->GetCurrentPadding(&padding))) {
					break;
				}
				UINT32 frames = bufferFrames - padding;
				if (!frames) {
					continue;
				}
				while (resampled.size() - resampledUsed < frames) {
					if (resampledUsed) {
						resampled.erase(resampled.begin(), resampled.begin() + resampledUsed);
						resampledUsed = 0;
					}
					Mix(mixed.data(), mixed.size());
					resampler.Process(mixed.data(), mixed.size(), resampled);
				}
				BYTE* data = nullptr;
				if (FAILED(hr = render->GetBuffer(frames, &data))) {
					break;
				}
				for (UINT32 i = 0; i < frames; i++) {
					float v = resampled[resampledUsed + i];
					for (int c = 0; c < f.channels; c++) {
						WriteSample(data + i * f.blockAlign + c * (f.bits / 8), f, v);
					}
				}
				resampledUsed += frames;
				render->ReleaseBuffer(frames, 0);
			}
			client->Stop();
			if (FAILED(hr)) {
				XLS_LOG_WARN("opusvoice: output lost (0x%08x), reopening.", (unsigned)hr);
			}
		}
		else {
			XLS_LOG_WARN("opusvoice: no output device (0x%08x), retrying in 2 s.", (unsigned)hr);
			CountError();
		}
		SafeRelease(render);
		SafeRelease(client);
		SafeRelease(device);
		SafeRelease(enumerator);
		if (mix) {
			CoTaskMemFree(mix);
		}
		CloseHandle(event);
		if (FAILED(hr)) {
			for (int i = 0; i < 20 && generation == g_generation[0]; i++) {
				Sleep(100);
			}
		}
	}
	if (task) {
		AvRevertMmThreadCharacteristics(task);
	}
}

void EnsureRender()
{
	bool expected = false;
	if (g_renderStarted.compare_exchange_strong(expected, true)) {
		g_renderThread = std::thread(RenderThread);
		g_renderThread.detach();
	}
}

void Queue(Talker& t, const float* pcm, int count)
{
	t.samples.insert(t.samples.end(), pcm, pcm + count);
	if (t.samples.size() > kMaxBuffer) {
		size_t drop = t.samples.size() - kTrimBuffer;
		t.samples.erase(t.samples.begin(), t.samples.begin() + drop);
		g_stats.dropped += (uint32_t)drop;
	}
}

}

bool Enabled()
{
	return Cfg().voiceEnabled && Cfg().voiceEngine == "opus";
}

std::vector<Device> ListDevices(bool capture)
{
	// COM on a thread of our own: the caller's apartment is the title's business
	std::vector<Device> list;
	std::thread worker([&] {
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		list = EnumerateNow(capture);
		CoUninitialize();
	});
	worker.join();
	return list;
}

void SetDevice(bool capture, const std::wstring& id)
{
	{
		std::lock_guard<std::mutex> guard(g_mutex);
		if (g_deviceId[capture ? 1 : 0] == id) {
			return;
		}
		g_deviceId[capture ? 1 : 0] = id;
	}
	g_generation[capture ? 1 : 0]++;
}

std::wstring CurrentDevice(bool capture)
{
	std::lock_guard<std::mutex> guard(g_mutex);
	return g_deviceId[capture ? 1 : 0];
}

namespace {

// Under g_control: the capture thread runs while the title or a settings window wants it
void UpdateCapture()
{
	bool want = g_titleWants || g_monitorWants;
	if (want && !g_captureWanted) {
		if (g_captureThread.joinable()) {
			g_captureThread.join();
		}
		g_captureWanted = true;
		g_captureThread = std::thread(CaptureThread);
	}
	else if (!want && g_captureWanted) {
		g_captureWanted = false;
		if (g_captureThread.joinable()) {
			g_captureThread.join();
		}
	}
}

}

void StartCapture()
{
	EnsureRender();
	std::lock_guard<std::mutex> control(g_control);
	g_titleWants = true;
	UpdateCapture();
}

void StopCapture()
{
	{
		std::lock_guard<std::mutex> control(g_control);
		g_titleWants = false;
		UpdateCapture();
	}
	std::lock_guard<std::mutex> guard(g_mutex);
	g_outgoing.clear();
}

void SetMonitor(bool on)
{
	if (on) {
		EnsureRender();
	}
	std::lock_guard<std::mutex> control(g_control);
	g_monitorWants = on;
	UpdateCapture();
}

void SetLoopback(bool on)
{
	if (on) {
		EnsureRender();
	}
	g_loopback = on;
	if (!on) {
		RemoveTalker(kSelfTalker);
	}
}

void SetMuted(bool muted)
{
	if (g_muted.exchange(muted) != muted) {
		XLS_LOG_INFO("opusvoice: microphone %s.", muted ? "muted" : "unmuted");
	}
}

bool Muted()
{
	return g_muted;
}

Level CurrentLevel()
{
	Level level;
	level.open = g_streamOpen;
	level.db = g_levelDb;
	level.sending = g_levelSending;
	return level;
}

bool PopFrame(std::vector<uint8_t>& frame)
{
	std::lock_guard<std::mutex> guard(g_mutex);
	if (g_outgoing.empty()) {
		return false;
	}
	frame = std::move(g_outgoing.front());
	g_outgoing.pop_front();
	return true;
}

bool IsFrame(const uint8_t* data, size_t size)
{
	return size > kHeader && data[0] == kMagic0 && data[1] == kMagic1 && data[2] == kVersion;
}

void Submit(uint64_t talker, const uint8_t* data, size_t size)
{
	if (!IsFrame(data, size)) {
		return;
	}
	EnsureRender();
	uint16_t sequence = (uint16_t)(data[3] | data[4] << 8);
	const uint8_t* payload = data + kHeader;
	int length = (int)(size - kHeader);
	float pcm[kFrame * 6];   // up to 120 ms per Opus packet

	std::lock_guard<std::mutex> guard(g_mutex);
	std::unique_ptr<Talker>& slot = g_talkers[talker];
	if (!slot) {
		slot = std::make_unique<Talker>();
		int error = 0;
		slot->decoder = opus_decoder_create(kRate, 1, &error);
		if (!slot->decoder) {
			g_stats.errors++;
			return;
		}
	}
	Talker& t = *slot;
	t.lastPacket = GetTickCount();
	if (t.hasSequence) {
		uint16_t gap = (uint16_t)(sequence - t.nextSequence);
		if (gap >= 0x8000) {
			g_stats.late++;    // behind, or a duplicate
			return;
		}
		if (gap > 0 && gap <= 5) {
			// Lost frames: plain concealment for all but the last, which the FEC in this packet rebuilds
			for (uint16_t i = 0; i + 1 < gap; i++) {
				int n = opus_decode_float(t.decoder, nullptr, 0, pcm, kFrame, 0);
				if (n > 0) Queue(t, pcm, n);
				g_stats.concealed++;
			}
			int n = opus_decode_float(t.decoder, payload, length, pcm, kFrame, 1);
			if (n > 0) Queue(t, pcm, n);
			g_stats.concealed++;
		}
	}
	t.hasSequence = true;
	t.nextSequence = (uint16_t)(sequence + 1);
	int n = opus_decode_float(t.decoder, payload, length, pcm, kFrame * 6, 0);
	if (n > 0) {
		Queue(t, pcm, n);
		g_stats.decoded++;
	}
	else {
		g_stats.errors++;
	}
}

void RemoveTalker(uint64_t talker)
{
	std::lock_guard<std::mutex> guard(g_mutex);
	g_talkers.erase(talker);
}

void SetTalkerGain(uint64_t talker, float gain)
{
	std::lock_guard<std::mutex> guard(g_mutex);
	auto it = g_talkers.find(talker);
	if (it != g_talkers.end()) {
		it->second->gain = std::max(0.0f, gain);
	}
}

uint32_t TalkerLastPacket(uint64_t talker)
{
	std::lock_guard<std::mutex> guard(g_mutex);
	auto it = g_talkers.find(talker);
	return it == g_talkers.end() ? 0 : it->second->lastPacket;
}

bool TalkKeyHeld()
{
	if (!Cfg().voicePushToTalk) {
		return true;
	}
	HWND foreground = GetForegroundWindow();
	DWORD pid = 0;
	if (!foreground || !GetWindowThreadProcessId(foreground, &pid) || pid != GetCurrentProcessId()) {
		return false;
	}
	return (GetAsyncKeyState(Cfg().voicePushToTalkKey) & 0x8000) != 0;
}

Stats TakeStats()
{
	std::lock_guard<std::mutex> guard(g_mutex);
	Stats s = g_stats;
	g_stats = Stats();
	return s;
}

}
}

#else

namespace xls {
namespace opusvoice {
bool Enabled() { return false; }
std::vector<Device> ListDevices(bool) { return {}; }
void SetDevice(bool, const std::wstring&) {}
std::wstring CurrentDevice(bool) { return std::wstring(); }
void StartCapture() {}
void StopCapture() {}
void SetMonitor(bool) {}
void SetLoopback(bool) {}
void SetMuted(bool) {}
bool Muted() { return false; }
Level CurrentLevel() { return Level(); }
bool PopFrame(std::vector<uint8_t>&) { return false; }
bool IsFrame(const uint8_t*, size_t) { return false; }
void Submit(uint64_t, const uint8_t*, size_t) {}
void RemoveTalker(uint64_t) {}
void SetTalkerGain(uint64_t, float) {}
uint32_t TalkerLastPacket(uint64_t) { return 0; }
bool TalkKeyHeld() { return true; }
Stats TakeStats() { return Stats(); }
}
}

#endif
