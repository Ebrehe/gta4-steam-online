// Voice chat settings in a window of their own, opened and closed with a key (gtaiv.voice_window_key,
// F1) while the game has the focus. Microphone and output device, open mic or push-to-talk and its
// key, the open-mic threshold over a live level meter, microphone gain, output volume, mute, and a
// "hear myself" test. Every change applies at once and is saved to xlive_steamworks_voice.json next
// to the exe, which overrides the config's voice keys at the next start.
//
// Plain Win32 on a thread of its own (comctl32 v6 through gtaiv_voice.rc's manifest), so it works
// with the game windowed (-windowed / FusionFix borderless); the game gets the focus back on close.
#include "gtaiv_voice.h"

#include "core/config.h"
#include "core/json.h"
#include "core/log.h"
#include "core/opusvoice.h"
#if !XLS_GTAIV12
#include "core/users.h"
#endif
#include "core/utils.h"

#include <windows.h>
#include <commctrl.h>
#include <algorithm>
#include <string>
#include <vector>

namespace gtaiv {

namespace {

namespace voice = xls::opusvoice;

const int kManifestId = 101;          // gtaiv_voice.rc
const int kThresholdMin = -90;        // the slider's left end: always open
const int kThresholdMax = -20;
const float kMeterMin = -90.0f, kMeterMax = -10.0f;
const UINT_PTR kTimer = 1;

enum {
	IDC_MIC = 100, IDC_METER, IDC_THRESHOLD, IDC_THRESHOLD_VALUE, IDC_GAIN, IDC_GAIN_VALUE, IDC_OPEN_MIC, IDC_PTT,
	IDC_KEY, IDC_MUTE, IDC_SPEAKER, IDC_VOLUME, IDC_VOLUME_VALUE, IDC_LOOPBACK, IDC_STATUS, IDC_CLOSE, IDC_NICK, IDC_NICK_APPLY,
};

struct Settings {
	std::wstring micId, micName, speakerId, speakerName;
	bool pushToTalk = false;
	int key = VK_CAPITAL;
	float thresholdDb = -50.0f;
	float gain = 1.0f;
	float volume = 1.0f;
	bool muted = false;
	std::wstring nickname;   // "" = the Steam name
};

Settings g_settings;
int g_hotkey = VK_F1;
bool g_standalone = false;
bool g_dirty = false;
DWORD g_lastChange = 0;

HWND g_window = nullptr;
HWND g_game = nullptr;
HFONT g_font = nullptr;
int g_dpi = 96;
std::vector<voice::Device> g_devices[2];   // [0] outputs, [1] microphones, as in the combo boxes after "Default"
int g_keyCapture = 0;                      // 1: waiting for every key to be up, 2: for the new key
float g_meterDb = -120.0f;
bool g_hotkeyWasDown = false;
std::wstring g_status;
DWORD g_statusHold = 0;   // a message in the status line until then

int S(int value) { return MulDiv(value, g_dpi, 96); }

std::wstring ExeDir()
{
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, MAX_PATH);
	std::wstring dir = path;
	return dir.substr(0, dir.find_last_of(L"\\/") + 1);
}

std::wstring SettingsPath()
{
#if XLS_GTAIV12
	return ExeDir() + L"GTAIV.Steamworks.voice.json";
#else
	return ExeDir() + L"xlive_steamworks_voice.json";
#endif
}

std::string JsonString(const std::wstring& text)
{
	std::string utf8 = xls::WideToUtf8(text.c_str()), out = "\"";
	for (char c : utf8) {
		if (c == '"' || c == '\\') { out += '\\'; out += c; }
		else if ((unsigned char)c < 0x20) { char buffer[8]; sprintf_s(buffer, "\\u%04x", c); out += buffer; }
		else out += c;
	}
	return out + "\"";
}

void SaveSettings()
{
	const Settings& s = g_settings;
	char numbers[256];
	sprintf_s(numbers, "  \"push_to_talk\": %s,\n  \"push_to_talk_key\": %d,\n  \"threshold_db\": %d,\n  \"input_gain\": %d,\n  \"output_volume\": %d,\n  \"muted\": %s\n",
		s.pushToTalk ? "true" : "false", s.key, (int)s.thresholdDb, (int)(s.gain * 100.0f + 0.5f), (int)(s.volume * 100.0f + 0.5f), s.muted ? "true" : "false");
	std::string text = "{\n  \"_comment\": \"xlive-steamworks voice settings, written by the voice window (F1 in game). Overrides the voice keys of xlive_steamworks.json.\",\n";
	text += "  \"microphone\": " + JsonString(s.micId) + ",\n  \"microphone_name\": " + JsonString(s.micName) + ",\n";
	text += "  \"nickname\": " + JsonString(s.nickname) + ",\n";
	text += "  \"speakers\": " + JsonString(s.speakerId) + ",\n  \"speakers_name\": " + JsonString(s.speakerName) + ",\n";
	text += numbers;
	text += "}\n";
	if (!xls::WriteFileBytes(SettingsPath(), text.data(), text.size())) {
		XLS_LOG_WARN("gtaiv: could not write %s.", xls::WideToUtf8(SettingsPath().c_str()).c_str());
	}
	g_dirty = false;
}

void LoadSettings()
{
	const xls::Config& c = xls::Cfg();
	Settings& s = g_settings;
	s.pushToTalk = c.voicePushToTalk;
	s.key = c.voicePushToTalkKey;
	s.thresholdDb = c.voiceThresholdDb;
	s.gain = c.voiceInputGain;
	s.volume = c.voiceOutputVolume;
	std::vector<uint8_t> bytes;
	if (!xls::ReadFileBytes(SettingsPath(), bytes)) {
		return;
	}
	xls::Json root;
	std::string error;
	if (!xls::Json::Parse(std::string(bytes.begin(), bytes.end()), root, &error)) {
		XLS_LOG_WARN("gtaiv: xlive_steamworks_voice.json: %s; using the config's voice keys.", error.c_str());
		return;
	}
	s.micId = xls::Utf8ToWide(root["microphone"].GetString(std::string()).c_str());
	s.micName = xls::Utf8ToWide(root["microphone_name"].GetString(std::string()).c_str());
	s.speakerId = xls::Utf8ToWide(root["speakers"].GetString(std::string()).c_str());
	s.speakerName = xls::Utf8ToWide(root["speakers_name"].GetString(std::string()).c_str());
	s.pushToTalk = root["push_to_talk"].GetBool(s.pushToTalk);
	s.key = xls::ParseVirtualKey(root["push_to_talk_key"], s.key);
	s.thresholdDb = (float)root["threshold_db"].GetNumber(s.thresholdDb);
	s.gain = (float)root["input_gain"].GetNumber(s.gain * 100.0) / 100.0f;
	s.volume = (float)root["output_volume"].GetNumber(s.volume * 100.0) / 100.0f;
	s.muted = root["muted"].GetBool(false);
	s.nickname = xls::Utf8ToWide(root["nickname"].GetString(std::string()).c_str());
	s.gain = std::max(0.0f, std::min(4.0f, s.gain));
	s.volume = std::max(0.0f, std::min(4.0f, s.volume));
}

void Changed()
{
	g_dirty = true;
	g_lastChange = GetTickCount();
}

void ApplyLevels()
{
	const Settings& s = g_settings;
	xls::ConfigSetPushToTalk(s.pushToTalk, s.key);
	xls::ConfigSetVoiceThreshold(s.thresholdDb);
	xls::ConfigSetVoiceLevels(s.gain, s.volume);
	voice::SetMuted(s.muted);
}

// The saved device when it is connected (by id, else by name), otherwise "" (the default)
std::wstring Resolve(bool capture)
{
	const std::wstring& id = capture ? g_settings.micId : g_settings.speakerId;
	const std::wstring& name = capture ? g_settings.micName : g_settings.speakerName;
	if (id.empty()) {
		return std::wstring();
	}
	for (const voice::Device& d : g_devices[capture]) {
		if (d.id == id) return d.id;
	}
	for (const voice::Device& d : g_devices[capture]) {
		if (d.name == name) return d.id;
	}
	XLS_LOG_INFO("gtaiv: %s \"%s\" is not connected, using the default.", capture ? "microphone" : "output", xls::WideToUtf8(name.c_str()).c_str());
	return std::wstring();
}

void ApplyDevices()
{
	for (int capture = 0; capture < 2; capture++) {
		voice::SetDevice(capture != 0, Resolve(capture != 0));
	}
}

std::wstring KeyName(int vk)
{
	switch (vk) {
		case VK_RBUTTON: return L"Mouse 2 (right)";
		case VK_MBUTTON: return L"Mouse 3 (middle)";
		case VK_XBUTTON1: return L"Mouse 4";
		case VK_XBUTTON2: return L"Mouse 5";
		case VK_CAPITAL: return L"Caps Lock";
	}
	UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
	bool extended = false;
	switch (vk) {
		case VK_RCONTROL: case VK_RMENU: case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
		case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_NUMLOCK: case VK_LWIN: case VK_RWIN: case VK_APPS:
			extended = true;
	}
	wchar_t name[64] = {};
	if (scan && GetKeyNameTextW((LONG)(scan << 16 | (extended ? 1 << 24 : 0)), name, 64) > 0) {
		return name;
	}
	wchar_t buffer[32];
	swprintf_s(buffer, L"Key 0x%02X", vk);
	return buffer;
}

bool ForegroundIsOurs()
{
	HWND foreground = GetForegroundWindow();
	DWORD pid = 0;
	return foreground && GetWindowThreadProcessId(foreground, &pid) && pid == GetCurrentProcessId();
}

BOOL CALLBACK FindGameWindow(HWND hwnd, LPARAM best)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid != GetCurrentProcessId() || hwnd == g_window || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) {
		return TRUE;
	}
	RECT r, b;
	GetWindowRect(hwnd, &r);
	HWND current = *(HWND*)best;
	if (!current || (GetWindowRect(current, &b), (long long)(r.right - r.left) * (r.bottom - r.top) > (long long)(b.right - b.left) * (b.bottom - b.top))) {
		*(HWND*)best = hwnd;
	}
	return TRUE;
}

HWND Item(int id) { return GetDlgItem(g_window, id); }

void FillDevices(bool capture)
{
	g_devices[capture] = voice::ListDevices(capture);
	HWND combo = Item(capture ? IDC_MIC : IDC_SPEAKER);
	SendMessageW(combo, CB_RESETCONTENT, 0, 0);
	SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)L"Default (Windows)");
	const std::wstring& id = capture ? g_settings.micId : g_settings.speakerId;
	const std::wstring& name = capture ? g_settings.micName : g_settings.speakerName;
	int selected = 0;
	for (size_t i = 0; i < g_devices[capture].size(); i++) {
		const voice::Device& d = g_devices[capture][i];
		SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
		if (!id.empty() && (d.id == id || (!selected && d.name == name))) {
			selected = (int)i + 1;
		}
	}
	if (!id.empty() && !selected) {
		// Saved but unplugged: keep it, the default plays meanwhile
		g_devices[capture].push_back({ id, name });
		SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)(name + L" (not connected)").c_str());
		selected = (int)g_devices[capture].size();
	}
	SendMessageW(combo, CB_SETCURSEL, selected, 0);
}

void SetPercent(int id, float value)
{
	wchar_t text[16];
	swprintf_s(text, L"%d%%", (int)(value * 100.0f + 0.5f));
	SetWindowTextW(Item(id), text);
}

void ShowThreshold()
{
	wchar_t text[24];
	if (g_settings.thresholdDb <= kThresholdMin) wcscpy_s(text, L"Always on");
	else swprintf_s(text, L"%d dB", (int)g_settings.thresholdDb);
	SetWindowTextW(Item(IDC_THRESHOLD_VALUE), text);
	InvalidateRect(Item(IDC_METER), nullptr, FALSE);
}

void ShowKey()
{
	SetWindowTextW(Item(IDC_KEY), g_keyCapture ? L"Press a key or mouse button..." : KeyName(g_settings.key).c_str());
}

void LoadControls()
{
	const Settings& s = g_settings;
	FillDevices(true);
	FillDevices(false);
	SendMessageW(Item(IDC_THRESHOLD), TBM_SETPOS, TRUE, std::max(kThresholdMin, std::min(kThresholdMax, (int)s.thresholdDb)));
	SendMessageW(Item(IDC_GAIN), TBM_SETPOS, TRUE, (int)(s.gain * 100.0f + 0.5f));
	SendMessageW(Item(IDC_VOLUME), TBM_SETPOS, TRUE, (int)(s.volume * 100.0f + 0.5f));
	CheckRadioButton(g_window, IDC_OPEN_MIC, IDC_PTT, s.pushToTalk ? IDC_PTT : IDC_OPEN_MIC);
	CheckDlgButton(g_window, IDC_MUTE, s.muted ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_window, IDC_LOOPBACK, BST_UNCHECKED);
#if !XLS_GTAIV12
	SetWindowTextW(Item(IDC_NICK), xls::Utf8ToWide(xls::UserName(0)).c_str());
#endif
	ShowThreshold();
	SetPercent(IDC_GAIN_VALUE, s.gain);
	SetPercent(IDC_VOLUME_VALUE, s.volume);
	ShowKey();
	bool opus = voice::Enabled();
	for (int id : { IDC_MIC, IDC_SPEAKER, IDC_THRESHOLD, IDC_GAIN, IDC_VOLUME, IDC_MUTE, IDC_LOOPBACK }) {
		EnableWindow(Item(id), opus);
	}
}

void ShowWindowNow()
{
	g_game = nullptr;
	EnumWindows(FindGameWindow, (LPARAM)&g_game);
	LoadControls();
	RECT w, game;
	GetWindowRect(g_window, &w);
	if (g_game && GetWindowRect(g_game, &game)) {
		int x = (game.left + game.right) / 2 - (w.right - w.left) / 2;
		int y = (game.top + game.bottom) / 2 - (w.bottom - w.top) / 2;
		SetWindowPos(g_window, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE);
	}
	voice::SetMonitor(true);
	ShowWindow(g_window, SW_SHOW);
	SetForegroundWindow(g_window);
	XLS_LOG_INFO("gtaiv: voice settings window opened.");
}

void HideWindowNow()
{
	g_keyCapture = 0;
	voice::SetLoopback(false);
	voice::SetMonitor(false);
	if (g_dirty) {
		SaveSettings();
	}
	if (g_standalone) {
		DestroyWindow(g_window);
		return;
	}
	ShowWindow(g_window, SW_HIDE);
	if (g_game && IsWindow(g_game)) {
		SetForegroundWindow(g_game);
	}
}

std::wstring StatusText()
{
	if (!voice::Enabled()) {
		return L"Steam voice engine: devices and levels are set in Steam.";
	}
	voice::Level level = voice::CurrentLevel();
	if (g_settings.muted) return L"Microphone muted.";
	if (!level.open) return L"Opening the microphone...";
	if (level.sending) return L"Transmitting.";
	if (g_settings.pushToTalk) return L"Hold " + KeyName(g_settings.key) + L" to talk.";
	return L"Quiet: below the threshold, not sent.";
}

void Tick()
{
	// The hotkey, while the game or this window has the focus
	bool down = (GetAsyncKeyState(g_hotkey) & 0x8000) != 0 && ForegroundIsOurs();
	if (down && !g_hotkeyWasDown && !g_keyCapture) {
		if (IsWindowVisible(g_window)) HideWindowNow();
		else ShowWindowNow();
	}
	g_hotkeyWasDown = down;
	if (!g_window || !IsWindow(g_window) || !IsWindowVisible(g_window)) {
		return;
	}

	if (g_keyCapture) {
		bool any = false;
		for (int vk = 2; vk < 255; vk++) {
			if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == g_hotkey || !(GetAsyncKeyState(vk) & 0x8000)) {
				continue;
			}
			any = true;
			if (g_keyCapture == 2) {
				if (vk != VK_ESCAPE) {
					g_settings.key = vk;
					ApplyLevels();
					Changed();
				}
				g_keyCapture = 0;
				ShowKey();
				break;
			}
		}
		if (g_keyCapture == 1 && !any) {
			g_keyCapture = 2;
		}
	}

	voice::Level level = voice::CurrentLevel();
	float db = level.open ? level.db : -120.0f;
	g_meterDb = db > g_meterDb ? db : std::max(db, g_meterDb - 2.0f);
	InvalidateRect(Item(IDC_METER), nullptr, FALSE);
	std::wstring status = StatusText();
	if (status != g_status && (int)(GetTickCount() - g_statusHold) >= 0) {
		g_status = status;
		SetWindowTextW(Item(IDC_STATUS), status.c_str());
	}
	if (g_dirty && GetTickCount() - g_lastChange > 1000) {
		SaveSettings();
	}
}

LRESULT CALLBACK MeterProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (message == WM_ERASEBKGND) {
		return 1;
	}
	if (message != WM_PAINT) {
		return DefWindowProcW(hwnd, message, wParam, lParam);
	}
	PAINTSTRUCT ps;
	HDC dc = BeginPaint(hwnd, &ps);
	RECT r;
	GetClientRect(hwnd, &r);
	HDC mem = CreateCompatibleDC(dc);
	HBITMAP bitmap = CreateCompatibleBitmap(dc, r.right, r.bottom);
	HGDIOBJ oldBitmap = SelectObject(mem, bitmap);
	auto fill = [&](RECT area, COLORREF color) {
		HBRUSH brush = CreateSolidBrush(color);
		FillRect(mem, &area, brush);
		DeleteObject(brush);
	};
	auto at = [&](float db) {
		float t = (db - kMeterMin) / (kMeterMax - kMeterMin);
		return (int)(std::max(0.0f, std::min(1.0f, t)) * r.right);
	};
	fill(r, RGB(36, 38, 44));
	voice::Level level = voice::CurrentLevel();
	bool sending = level.open && level.sending;
	RECT bar = { 0, 0, at(g_meterDb), r.bottom };
	fill(bar, sending ? RGB(67, 181, 129) : RGB(104, 114, 130));
	if (!g_settings.pushToTalk && g_settings.thresholdDb > kThresholdMin) {
		int x = at(g_settings.thresholdDb);
		RECT line = { x - S(1), 0, x + S(1), r.bottom };
		fill(line, RGB(240, 180, 60));
	}
	if (!level.open || g_settings.muted) {
		SetBkMode(mem, TRANSPARENT);
		SetTextColor(mem, RGB(200, 200, 205));
		HGDIOBJ oldFont = SelectObject(mem, g_font);
		DrawTextW(mem, g_settings.muted ? L"muted" : L"microphone closed", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		SelectObject(mem, oldFont);
	}
	BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
	SelectObject(mem, oldBitmap);
	DeleteObject(bitmap);
	DeleteDC(mem);
	EndPaint(hwnd, &ps);
	return 0;
}

void OnScroll(HWND slider)
{
	int pos = (int)SendMessageW(slider, TBM_GETPOS, 0, 0);
	switch (GetDlgCtrlID(slider)) {
		case IDC_THRESHOLD:
			g_settings.thresholdDb = pos <= kThresholdMin ? -120.0f : (float)pos;
			ShowThreshold();
			break;
		case IDC_GAIN:
			g_settings.gain = pos / 100.0f;
			SetPercent(IDC_GAIN_VALUE, g_settings.gain);
			break;
		case IDC_VOLUME:
			g_settings.volume = pos / 100.0f;
			SetPercent(IDC_VOLUME_VALUE, g_settings.volume);
			break;
		default:
			return;
	}
	ApplyLevels();
	Changed();
}

void OnDevice(bool capture)
{
	int index = (int)SendMessageW(Item(capture ? IDC_MIC : IDC_SPEAKER), CB_GETCURSEL, 0, 0);
	std::wstring& id = capture ? g_settings.micId : g_settings.speakerId;
	std::wstring& name = capture ? g_settings.micName : g_settings.speakerName;
	if (index <= 0 || index > (int)g_devices[capture].size()) {
		id.clear();
		name.clear();
	}
	else {
		id = g_devices[capture][index - 1].id;
		name = g_devices[capture][index - 1].name;
	}
	XLS_LOG_INFO("gtaiv: %s: %s.", capture ? "microphone" : "output", id.empty() ? "default" : xls::WideToUtf8(name.c_str()).c_str());
	voice::SetDevice(capture, Resolve(capture));
	Changed();
}

// The name in the box, or the Steam name when the box is empty or holds the Steam name itself
void ApplyNickname()
{
#if XLS_GTAIV12
	return;
#else
	wchar_t text[64] = {};
	GetWindowTextW(Item(IDC_NICK), text, 64);
	std::wstring wanted = text;
	while (!wanted.empty() && wanted.back() == L' ') wanted.pop_back();
	while (!wanted.empty() && wanted.front() == L' ') wanted.erase(wanted.begin());
	std::string steamName = xls::UserSteamGamertag();
	if (xls::WideToUtf8(wanted.c_str()) == steamName) {
		wanted.clear();
	}
	g_settings.nickname = wanted;
	std::string tag = xls::UserSetNickname(xls::WideToUtf8(wanted.c_str()));
	SetWindowTextW(Item(IDC_NICK), xls::Utf8ToWide(tag.c_str()).c_str());
	g_status.clear();
	SetWindowTextW(Item(IDC_STATUS), (L"Name: " + xls::Utf8ToWide(tag.c_str()) + L" (from the next match).").c_str());
	g_statusHold = GetTickCount() + 4000;
	Changed();
#endif
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message) {
		case WM_TIMER:
			Tick();
			return 0;
		case WM_CTLCOLORSTATIC:   // labels, check boxes, radio buttons, group boxes, sliders: on the window's color
		case WM_CTLCOLORBTN:
			SetBkColor((HDC)wParam, GetSysColor(COLOR_WINDOW));
			SetTextColor((HDC)wParam, GetSysColor(COLOR_WINDOWTEXT));
			return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
		case WM_HSCROLL:
			if (lParam) OnScroll((HWND)lParam);
			return 0;
		case WM_COMMAND: {
			int id = LOWORD(wParam), code = HIWORD(wParam);
			if ((id == IDC_MIC || id == IDC_SPEAKER) && code == CBN_SELCHANGE) {
				OnDevice(id == IDC_MIC);
			}
			else if ((id == IDC_MIC || id == IDC_SPEAKER) && code == CBN_DROPDOWN) {
				FillDevices(id == IDC_MIC);   // a headset plugged in meanwhile
			}
			else if ((id == IDC_OPEN_MIC || id == IDC_PTT) && code == BN_CLICKED) {
				g_settings.pushToTalk = id == IDC_PTT;
				ApplyLevels();
				Changed();
				InvalidateRect(Item(IDC_METER), nullptr, FALSE);
			}
			else if (id == IDC_KEY && code == BN_CLICKED) {
				g_keyCapture = 1;
				ShowKey();
			}
			else if (id == IDC_MUTE && code == BN_CLICKED) {
				g_settings.muted = IsDlgButtonChecked(hwnd, IDC_MUTE) == BST_CHECKED;
				ApplyLevels();
				Changed();
			}
			else if (id == IDC_LOOPBACK && code == BN_CLICKED) {
				voice::SetLoopback(IsDlgButtonChecked(hwnd, IDC_LOOPBACK) == BST_CHECKED);
			}
			else if ((id == IDC_NICK_APPLY && code == BN_CLICKED) || id == IDOK) {
				ApplyNickname();
			}
			else if (id == IDC_CLOSE || id == IDCANCEL) {
				if (g_keyCapture) {
					g_keyCapture = 0;
					ShowKey();
				}
				else {
					HideWindowNow();
				}
			}
			return 0;
		}
		case WM_CLOSE:
			HideWindowNow();
			return 0;
		case WM_DESTROY:
			if (g_standalone) PostQuitMessage(0);
			return 0;
	}
	return DefWindowProcW(hwnd, message, wParam, lParam);
}

HWND Make(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
{
	HWND control = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_window,
		(HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
	SendMessageW(control, WM_SETFONT, (WPARAM)g_font, FALSE);
	return control;
}

HWND Slider(int id, int x, int y, int min, int max)
{
	HWND slider = Make(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, x, y, 270, 28, id);
	SendMessageW(slider, TBM_SETRANGE, TRUE, MAKELPARAM(min, max));
	SendMessageW(slider, TBM_SETPAGESIZE, 0, 5);
	return slider;
}

void Label(const wchar_t* text, int x, int y, int w = 84)
{
	Make(L"STATIC", text, SS_LEFT, x, y, w, 20, -1);
}

HMODULE ThisModule()
{
	HMODULE self = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&ThisModule, &self);
	return self;
}

bool CreateVoiceWindow()
{
	// Sharp text on scaled displays: system DPI for this thread only (the game stays as it is)
	using SetContext = void* (WINAPI*)(void*);
	using GetSystemDpi = UINT(WINAPI*)();
	HMODULE user32 = GetModuleHandleW(L"user32.dll");
	auto setContext = (SetContext)GetProcAddress(user32, "SetThreadDpiAwarenessContext");
	auto getSystemDpi = (GetSystemDpi)GetProcAddress(user32, "GetDpiForSystem");
	if (setContext && getSystemDpi) {
		setContext((void*)-2);   // DPI_AWARENESS_CONTEXT_SYSTEM_AWARE
		g_dpi = (int)getSystemDpi();
	}

	// comctl32 v6 (themed controls) through our manifest
	ACTCTXW context = { sizeof(context) };
	context.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID;
	context.hModule = ThisModule();
	context.lpResourceName = MAKEINTRESOURCEW(kManifestId);
	HANDLE actx = CreateActCtxW(&context);
	ULONG_PTR cookie = 0;
	if (actx != INVALID_HANDLE_VALUE) {
		ActivateActCtx(actx, &cookie);   // for this thread's lifetime
	}
	INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
	InitCommonControlsEx(&icc);

	HINSTANCE instance = GetModuleHandleW(nullptr);
	WNDCLASSEXW wc = { sizeof(wc) };
	wc.lpfnWndProc = MeterProc;
	wc.hInstance = instance;
	wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	wc.lpszClassName = L"XlsVoiceMeter";
	RegisterClassExW(&wc);
	wc.lpfnWndProc = WindowProc;
	wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
	wc.lpszClassName = L"XlsVoiceSettings";
	wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	RegisterClassExW(&wc);

	NONCLIENTMETRICSW metrics = { sizeof(metrics) };
	SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
	LOGFONTW font = metrics.lfMessageFont;
	font.lfHeight = -MulDiv(9, g_dpi, 72);
	g_font = CreateFontIndirectW(&font);

	DWORD style = WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
	RECT size = { 0, 0, S(470), S(492) };
	AdjustWindowRectEx(&size, style, FALSE, WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
	g_window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT, L"XlsVoiceSettings",
#if XLS_GTAIV12
		L"Voice chat settings",
#else
		L"Player and voice settings",
#endif
		
		style, CW_USEDEFAULT, CW_USEDEFAULT, size.right - size.left, size.bottom - size.top, nullptr, nullptr, instance, nullptr);
	if (!g_window) {
		XLS_LOG_WARN("gtaiv: voice settings window failed (%u).", (unsigned)GetLastError());
		return false;
	}

#if XLS_GTAIV12
	Make(L"BUTTON", L"Who hears whom", BS_GROUPBOX, 10, 6, 450, 56, -1);
	Make(L"STATIC", L"As in the game: the match's Voice option, teams and phone calls.", SS_LEFT, 24, 30, 426, 20, -1);
#else
	Make(L"BUTTON", L"Player name (shows from the next match)", BS_GROUPBOX, 10, 6, 450, 56, -1);
	Label(L"Nickname", 24, 32);
	HWND nick = Make(L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, 112, 28, 220, 24, IDC_NICK);
	SendMessageW(nick, EM_SETLIMITTEXT, 15, 0);
	Make(L"BUTTON", L"Apply", WS_TABSTOP | BS_PUSHBUTTON, 342, 27, 104, 26, IDC_NICK_APPLY);
#endif
	Make(L"BUTTON", L"Microphone", BS_GROUPBOX, 10, 68, 450, 228, -1);
	Label(L"Device", 24, 94);
	Make(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 112, 90, 334, 300, IDC_MIC);
	Label(L"Level", 24, 126);
	Make(L"XlsVoiceMeter", L"", 0, 112, 124, 334, 20, IDC_METER);
	Label(L"Threshold", 24, 158);
	Slider(IDC_THRESHOLD, 106, 152, kThresholdMin, kThresholdMax);
	Make(L"STATIC", L"", SS_LEFT, 380, 158, 70, 20, IDC_THRESHOLD_VALUE);
	Label(L"Mic volume", 24, 190);
	Slider(IDC_GAIN, 106, 184, 0, 300);
	Make(L"STATIC", L"", SS_LEFT, 380, 190, 70, 20, IDC_GAIN_VALUE);
	Label(L"Mode", 24, 224);
	Make(L"BUTTON", L"Open mic", WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON, 112, 220, 110, 24, IDC_OPEN_MIC);
	Make(L"BUTTON", L"Push to talk", BS_AUTORADIOBUTTON, 230, 220, 130, 24, IDC_PTT);
	Label(L"Talk key", 24, 260);
	Make(L"BUTTON", L"", WS_TABSTOP | WS_GROUP | BS_PUSHBUTTON, 112, 254, 190, 28, IDC_KEY);
	Make(L"BUTTON", L"Mute", WS_TABSTOP | BS_AUTOCHECKBOX, 320, 256, 120, 24, IDC_MUTE);

	Make(L"BUTTON", L"Speakers / headphones", BS_GROUPBOX, 10, 304, 450, 122, -1);
	Label(L"Device", 24, 330);
	Make(WC_COMBOBOXW, L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 112, 326, 334, 300, IDC_SPEAKER);
	Label(L"Volume", 24, 364);
	Slider(IDC_VOLUME, 106, 358, 0, 300);
	Make(L"STATIC", L"", SS_LEFT, 380, 364, 70, 20, IDC_VOLUME_VALUE);
	Make(L"BUTTON", L"Hear myself (microphone test)", WS_TABSTOP | BS_AUTOCHECKBOX, 112, 392, 300, 24, IDC_LOOPBACK);

	Make(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, 14, 440, 340, 20, IDC_STATUS);
	Make(L"BUTTON", L"Close", WS_TABSTOP | BS_DEFPUSHBUTTON, 370, 434, 90, 30, IDC_CLOSE);
	wchar_t hint[128];
	swprintf_s(hint, L"%s opens and closes this window. Changes apply and are saved at once.", KeyName(g_hotkey).c_str());
	Make(L"STATIC", hint, SS_LEFT, 14, 468, 446, 20, -1);

	SetTimer(g_window, kTimer, 33, nullptr);
	return true;
}

void MessageLoop()
{
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (!IsDialogMessageW(g_window, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
}

DWORD WINAPI WindowThread(void*)
{
	if (CreateVoiceWindow()) {
		MessageLoop();
	}
	return 0;
}

}

void VoiceSettingsInit(int hotkey)
{
	g_hotkey = hotkey;
	LoadSettings();
	g_devices[1] = voice::ListDevices(true);
	g_devices[0] = voice::ListDevices(false);
	ApplyLevels();
	ApplyDevices();
#if !XLS_GTAIV12
	if (!g_settings.nickname.empty()) {
		xls::UserSetNickname(xls::WideToUtf8(g_settings.nickname.c_str()));
	}
#endif
	XLS_LOG_INFO("gtaiv: voice: %s, key %s, threshold %.0f dB, mic %.0f%%, volume %.0f%%%s; %s opens the voice settings.",
		g_settings.pushToTalk ? "push-to-talk" : "open mic", xls::WideToUtf8(KeyName(g_settings.key).c_str()).c_str(),
		g_settings.thresholdDb, g_settings.gain * 100.0f, g_settings.volume * 100.0f, g_settings.muted ? ", muted" : "",
		xls::WideToUtf8(KeyName(hotkey).c_str()).c_str());
	CloseHandle(CreateThread(nullptr, 0, WindowThread, nullptr, 0, nullptr));
}

void RunVoiceWindow()
{
	g_standalone = true;
	LoadSettings();
	ApplyLevels();
	if (CreateVoiceWindow()) {
		ShowWindowNow();
		MessageLoop();
	}
}

}
