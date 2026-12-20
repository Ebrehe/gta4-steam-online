// Earlier builds put voice rows into FusionFix's Audio menus (update\...\frontend_menus.xml) and
// their texts into update\common\text\*FF.gxt. The voice settings are in their own window now
// (gtaiv_voice_window.cpp), so this takes them out again while the dll loads, before the game reads
// the files. A file whose only change was ours gets its "*.xls-backup" copy back byte for byte;
// otherwise (FusionFix updated since) only our parts go and the stock Microphone row is commented
// out again, as FusionFix ships it. Plain string search, no std::regex: this runs inside DllMain.
#include "gtaiv_voice.h"

#include "core/utils.h"

#include <windows.h>
#include <algorithm>
#include <string>
#include <vector>

namespace gtaiv {

std::string g_menuCleanupReport;

namespace {

const char kMarker[] = "<!-- xlive-steamworks voice rows -->";
const char kEndMarker[] = "<!-- /xlive-steamworks voice rows -->";
const char kDisplayMarker[] = "<!-- xlive-steamworks displays -->";
const char kDisplayEndMarker[] = "<!-- /xlive-steamworks displays -->";
const char kMicRow[] = "<options action=\"MENUOPT_ADJUST\" label=\"MO_VMIC\" value=\"PREF_MICROPHONE\" scaler=\"2\" displayValue=\"MENU_DISPLAY_ON_OFF\" />";
const char kIndent[] = "            ";

uint32_t GxtHash(const char* text)
{
	uint32_t h = 0;
	for (const char* p = text; *p; p++) {
		h += (uint8_t)tolower((unsigned char)*p);
		h += h << 10;
		h ^= h >> 6;
	}
	h += h << 3;
	h ^= h >> 11;
	h += h << 15;
	return h;
}

struct GxtEntry {
	uint32_t hash;
	std::wstring text;
};

// FusionFix's GXT layout: version 4, 16-bit characters, one table: "TKEY" {offset, hash}[], "TDAT" text.
bool ReadGxt(const std::vector<uint8_t>& d, std::vector<GxtEntry>& entries)
{
	if (d.size() < 12 || memcmp(d.data(), "\x04\x00\x10\x00TKEY", 8) != 0) {
		return false;
	}
	uint32_t keys = *(const uint32_t*)&d[8];
	size_t t = 12 + (size_t)keys;
	if (t + 8 > d.size() || memcmp(&d[t], "TDAT", 4) != 0) {
		return false;
	}
	uint32_t dataSize = *(const uint32_t*)&d[t + 4];
	const uint8_t* data = &d[t + 8];
	if (t + 8 + dataSize > d.size()) {
		return false;
	}
	for (uint32_t i = 0; i < keys / 8; i++) {
		GxtEntry e;
		uint32_t offset = *(const uint32_t*)&d[12 + i * 8];
		e.hash = *(const uint32_t*)&d[16 + i * 8];
		for (uint32_t o = offset; o + 1 < dataSize; o += 2) {
			wchar_t c = (wchar_t)(data[o] | data[o + 1] << 8);
			if (!c) break;
			e.text.push_back(c);
		}
		entries.push_back(e);
	}
	return true;
}

std::vector<uint8_t> WriteGxt(const std::vector<GxtEntry>& entries)
{
	std::vector<uint8_t> keys, data;
	for (const GxtEntry& e : entries) {
		uint32_t offset = (uint32_t)data.size();
		keys.insert(keys.end(), (uint8_t*)&offset, (uint8_t*)&offset + 4);
		keys.insert(keys.end(), (const uint8_t*)&e.hash, (const uint8_t*)&e.hash + 4);
		for (wchar_t c : e.text) {
			data.push_back((uint8_t)c);
			data.push_back((uint8_t)(c >> 8));
		}
		data.push_back(0);
		data.push_back(0);
	}
	std::vector<uint8_t> out = { 0x04, 0x00, 0x10, 0x00, 'T', 'K', 'E', 'Y' };
	uint32_t n = (uint32_t)keys.size();
	out.insert(out.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
	out.insert(out.end(), keys.begin(), keys.end());
	out.insert(out.end(), { 'T', 'D', 'A', 'T' });
	n = (uint32_t)data.size();
	out.insert(out.end(), (uint8_t*)&n, (uint8_t*)&n + 4);
	out.insert(out.end(), data.begin(), data.end());
	return out;
}

bool ReadText(const std::wstring& path, std::string& text)
{
	std::vector<uint8_t> bytes;
	if (!xls::ReadFileBytes(path, bytes)) {
		return false;
	}
	text.assign(bytes.begin(), bytes.end());
	return true;
}

bool Exists(const std::wstring& path)
{
	return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Every start..end block goes, with the indentation before it and the line break after it.
std::string CutLines(std::string text, const char* start, const char* end)
{
	for (;;) {
		size_t a = text.find(start);
		if (a == std::string::npos) return text;
		size_t b = text.find(end, a);
		if (b == std::string::npos) return text;
		b += strlen(end);
		while (a > 0 && (text[a - 1] == ' ' || text[a - 1] == '\t')) a--;
		if (text.compare(b, 2, "\r\n") == 0) b += 2;
		else if (b < text.size() && text[b] == '\n') b++;
		text.erase(a, b - a);
	}
}

// "patched" / "restored" / "" (nothing of ours)
std::string CleanMenu(const std::wstring& path)
{
	std::string text;
	if (!ReadText(path, text) || (text.find(kMarker) == std::string::npos && text.find(kDisplayMarker) == std::string::npos)) {
		return std::string();
	}
	text = CutLines(text, kDisplayMarker, kDisplayEndMarker);
	// The text around our rows blocks; each block took the place of the stock Microphone row
	std::vector<std::string> parts;
	size_t pos = 0;
	for (;;) {
		size_t a = text.find(kMarker, pos);
		size_t b = a == std::string::npos ? a : text.find(kEndMarker, a);
		if (b == std::string::npos) {
			parts.push_back(text.substr(pos));
			break;
		}
		size_t lineStart = a;
		while (lineStart > pos && (text[lineStart - 1] == ' ' || text[lineStart - 1] == '\t')) lineStart--;
		parts.push_back(text.substr(pos, lineStart - pos));
		pos = b + strlen(kEndMarker);
	}

	// The backup is the same file with the stock rows where our blocks are: give it back as it was
	std::wstring backup = path + L".xls-backup";
	std::string original;
	if (ReadText(backup, original) && original.compare(0, parts.front().size(), parts.front()) == 0
		&& original.size() >= parts.front().size() + parts.back().size()
		&& original.compare(original.size() - parts.back().size(), parts.back().size(), parts.back()) == 0) {
		bool inOrder = true;
		size_t at = parts.front().size();
		for (size_t i = 1; i + 1 < parts.size() && inOrder; i++) {
			size_t found = original.find(parts[i], at);
			inOrder = found != std::string::npos;
			at = inOrder ? found + parts[i].size() : at;
		}
		if (inOrder && at <= original.size() - parts.back().size()
			&& xls::WriteFileBytes(path, original.data(), original.size())) {
			DeleteFileW(backup.c_str());
			return "restored";
		}
	}
	std::string out = parts[0];
	for (size_t i = 1; i < parts.size(); i++) {
		out += std::string(kIndent) + "<!--" + kMicRow + "-->" + parts[i];
	}
	return xls::WriteFileBytes(path, out.data(), out.size()) ? "cleaned" : "write failed";
}

std::string CleanTexts(const std::wstring& path)
{
	std::vector<uint8_t> bytes;
	std::vector<GxtEntry> entries;
	if (!xls::ReadFileBytes(path, bytes) || !ReadGxt(bytes, entries)) {
		return std::string();
	}
	// Our keys: the rows' labels and values (key = text) and the numbered value keys
	std::vector<uint32_t> ours;
	for (const char* label : { "Push To Talk", "Talk Key", "Mic Sensitivity", "Mic Device", "Speaker Device", "Mic Settings", "Steam Settings",
		"Caps Lock", "Left Alt", "Left Ctrl", "B Key", "N Key", "V Key", "Mouse 4", "Mouse 5" }) {
		ours.push_back(GxtHash(label));
	}
	for (int i = 0; i < 8; i++) {
		char key[32];
		for (const char* format : { "XLSMic%d", "XLSSpk%d", "XLSSens%d", "XLS Mic %d", "XLS Spk %d", "XLS Sens %d" }) {
			sprintf_s(key, format, i);
			ours.push_back(GxtHash(key));
		}
	}
	size_t before = entries.size();
	std::vector<GxtEntry> kept;
	for (const GxtEntry& e : entries) {
		if (std::find(ours.begin(), ours.end(), e.hash) == ours.end()) {
			kept.push_back(e);
		}
	}
	if (kept.size() == before) {
		return std::string();
	}
	std::wstring backup = path + L".xls-backup";
	std::vector<uint8_t> original;
	std::vector<GxtEntry> originalEntries;
	if (xls::ReadFileBytes(backup, original) && ReadGxt(original, originalEntries) && originalEntries.size() == kept.size()) {
		bool same = true;
		for (const GxtEntry& e : originalEntries) {
			auto it = std::find_if(kept.begin(), kept.end(), [&](const GxtEntry& k) { return k.hash == e.hash; });
			same = same && it != kept.end() && it->text == e.text;
		}
		if (same && xls::WriteFileBytes(path, original.data(), original.size())) {
			DeleteFileW(backup.c_str());
			return "restored";
		}
	}
	std::vector<uint8_t> out = WriteGxt(kept);
	return xls::WriteFileBytes(path, out.data(), out.size()) ? "cleaned" : "write failed";
}

std::wstring GameDir()
{
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, MAX_PATH);
	std::wstring dir = path;
	return dir.substr(0, dir.find_last_of(L"\\/") + 1);
}

}

void RemoveMenuRows()
{
	std::wstring game = GameDir();
	std::string report;
	auto note = [&](const std::wstring& path, const std::string& result) {
		if (result.empty()) return;
		report += (report.empty() ? "" : ", ") + xls::WideToUtf8(path.substr(game.size()).c_str()) + " " + result;
	};
	for (const wchar_t* menu : { L"update\\common\\data\\frontend_menus.xml", L"update\\TLAD\\common\\data\\frontend_menus.xml",
		L"update\\TBoGT\\common\\data\\frontend_menus.xml" }) {
		note(game + menu, CleanMenu(game + menu));
	}
	std::wstring textDir = game + L"update\\common\\text\\";
	WIN32_FIND_DATAW found;
	HANDLE find = FindFirstFileW((textDir + L"*FF.gxt").c_str(), &found);
	if (find != INVALID_HANDLE_VALUE) {
		do {
			note(textDir + found.cFileName, CleanTexts(textDir + found.cFileName));
		} while (FindNextFileW(find, &found));
		FindClose(find);
	}
	// The device slots of the menu rows
	if (Exists(game + L"xlive_steamworks_audio.txt") && DeleteFileW((game + L"xlive_steamworks_audio.txt").c_str())) {
		note(game + L"xlive_steamworks_audio.txt", "deleted");
	}
	if (!report.empty()) {
		g_menuCleanupReport = "voice rows of earlier builds taken out of the Audio menu: " + report;
	}
}

}
