// Hang watchdog. The game calls XLiveRender every frame; when it has not for 5 s, the game's main
// thread (the one that called XLiveInitialize) and its render thread are stopped for a moment, their
// registers and stack copied, and the likely return addresses on the stack written out as
// module+offset (GTAIV.exe also as its preferred-base address). Up to 4 dumps per hang, 10 s apart.
//
// Written to xlive_steamworks_hang.txt with plain WriteFile (no lock shared with the game, in case
// the hang is in the log itself) and then to the log.
#include "gtaiv_voice.h"

#include "api/xlive.h"
#include "core/log.h"

#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <string>
#include <vector>

namespace gtaiv {

namespace {

struct Snapshot {
	DWORD thread = 0;
	bool ok = false;
	CONTEXT context = {};
	std::vector<DWORD> stack;
};

// The thread stopped only for the copy: nothing in here may take a lock the thread could hold
// (heap, loader, CRT), so the buffer is reserved before and only system calls run while it is stopped.
bool Capture(DWORD threadId, Snapshot& s)
{
	s.thread = threadId;
	s.stack.assign(2048, 0);
	HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, threadId);
	if (!thread) {
		return false;
	}
	if (SuspendThread(thread) == (DWORD)-1) {
		CloseHandle(thread);
		return false;
	}
	s.context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
	s.ok = GetThreadContext(thread, &s.context) != FALSE;
	size_t words = 0;
	if (s.ok) {
		uintptr_t at = s.context.Esp;
		while (words < s.stack.size()) {
			// page by page, up to the end of the stack
			size_t pageLeft = (0x1000 - (at & 0xFFF)) / 4;
			size_t take = pageLeft < s.stack.size() - words ? pageLeft : s.stack.size() - words;
			SIZE_T read = 0;
			if (!ReadProcessMemory(GetCurrentProcess(), (const void*)at, &s.stack[words], take * 4, &read) || read != take * 4) {
				break;
			}
			words += take;
			at += take * 4;
		}
	}
	ResumeThread(thread);
	CloseHandle(thread);
	s.stack.resize(words);
	return s.ok;
}

struct Module {
	uintptr_t base = 0, size = 0;
	std::string name;
};

std::vector<Module> Modules()
{
	std::vector<Module> list;
	HMODULE handles[512];
	DWORD needed = 0;
	if (!K32EnumProcessModules(GetCurrentProcess(), handles, sizeof(handles), &needed)) {
		return list;
	}
	for (DWORD i = 0; i < needed / sizeof(HMODULE) && i < 512; i++) {
		MODULEINFO info = {};
		char name[MAX_PATH] = {};
		if (K32GetModuleInformation(GetCurrentProcess(), handles[i], &info, sizeof(info))) {
			K32GetModuleBaseNameA(GetCurrentProcess(), handles[i], name, MAX_PATH);
			list.push_back({ (uintptr_t)info.lpBaseOfDll, info.SizeOfImage, name });
		}
	}
	return list;
}

bool Executable(uintptr_t address)
{
	MEMORY_BASIC_INFORMATION info = {};
	if (!VirtualQuery((const void*)address, &info, sizeof(info)) || info.State != MEM_COMMIT) {
		return false;
	}
	return (info.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

// A return address: right after a call instruction
bool AfterCall(uintptr_t address)
{
	if (address < 0x10000 || !Executable(address - 7) || !Executable(address - 1)) {
		return false;
	}
	const uint8_t* p = (const uint8_t*)address;
	if (p[-5] == 0xE8) return true;                                   // call rel32
	if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;          // call reg / [reg]
	if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;          // call [reg+disp8]
	if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;          // call [mem] / [reg+disp32]
	if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return true;          // call [reg*s+disp32]
	return false;
}

std::string Where(uintptr_t address, const std::vector<Module>& modules)
{
	char text[160];
	for (const Module& m : modules) {
		if (address >= m.base && address < m.base + m.size) {
			if (_stricmp(m.name.c_str(), "GTAIV.exe") == 0) {
				sprintf_s(text, "GTAIV.exe:%08x", (unsigned)(address - m.base + 0x400000));
			}
			else {
				sprintf_s(text, "%s+%x", m.name.c_str(), (unsigned)(address - m.base));
			}
			return text;
		}
	}
	sprintf_s(text, "%08x", (unsigned)address);
	return text;
}

std::string Describe(const char* role, const Snapshot& s, const std::vector<Module>& modules)
{
	char head[256];
	if (!s.ok) {
		sprintf_s(head, "%s thread %u: could not be read.\n", role, (unsigned)s.thread);
		return head;
	}
	const CONTEXT& c = s.context;
	sprintf_s(head, "%s thread %u: eip %s, eax %08x ebx %08x ecx %08x edx %08x esi %08x edi %08x ebp %08x esp %08x\n  stack:",
		role, (unsigned)s.thread, Where(c.Eip, modules).c_str(), (unsigned)c.Eax, (unsigned)c.Ebx, (unsigned)c.Ecx, (unsigned)c.Edx,
		(unsigned)c.Esi, (unsigned)c.Edi, (unsigned)c.Ebp, (unsigned)c.Esp);
	std::string out = head;
	int frames = 0;
	for (size_t i = 0; i < s.stack.size() && frames < 40; i++) {
		if (AfterCall(s.stack[i])) {
			char entry[200];
			sprintf_s(entry, "%s [esp+%x] %s", frames % 4 == 0 ? "\n   " : ",", (unsigned)(i * 4), Where(s.stack[i], modules).c_str());
			out += entry;
			frames++;
		}
	}
	return out + "\n";
}

void Report(const std::string& text)
{
	wchar_t path[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, path, MAX_PATH);
	std::wstring file = path;
	file = file.substr(0, file.find_last_of(L"\\/") + 1) + L"xlive_steamworks_hang.txt";
	HANDLE handle = CreateFileW(file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
	if (handle != INVALID_HANDLE_VALUE) {
		DWORD written = 0;
		WriteFile(handle, text.data(), (DWORD)text.size(), &written, nullptr);
		CloseHandle(handle);
	}
	XLS_LOG_WARN("%s", text.c_str());
}

void Dump(DWORD gap)
{
	Snapshot title, render;
	DWORD titleId = xls::TitleThreadId(), renderId = xls::RenderThreadId();
	Capture(titleId, title);
	if (renderId && renderId != titleId) {
		Capture(renderId, render);
	}
	std::vector<Module> modules = Modules();
	SYSTEMTIME now;
	GetLocalTime(&now);
	char head[160];
	sprintf_s(head, "%02u:%02u:%02u gtaiv: hang watchdog: no frame for %u ms.\n", now.wHour, now.wMinute, now.wSecond, (unsigned)gap);
	std::string text = head + Describe("main", title, modules);
	if (renderId && renderId != titleId) {
		text += Describe("render", render, modules);
	}
	Report(text);
}

DWORD WINAPI Watch(void*)
{
	bool stalled = false;
	int dumps = 0;
	DWORD stallFrom = 0;
	DWORD nextDump = 0;
	for (;;) {
		Sleep(500);
		DWORD last = xls::LastRenderTick();
		if (!last || !xls::TitleThreadId()) {
			continue;
		}
		DWORD now = GetTickCount();
		// XLiveRender may have stamped a tick after GetTickCount above: no gap then
		DWORD gap = (int)(now - last) > 0 ? now - last : 0;
		if (gap > 5000) {
			if (!stalled) {
				stalled = true;
				stallFrom = last;
				dumps = 0;
				nextDump = now;
			}
			if (dumps < 4 && (int)(now - nextDump) >= 0) {
				Dump(gap);
				dumps++;
				nextDump = now + 10000;
			}
		}
		else if (stalled) {
			stalled = false;
			XLS_LOG_INFO("gtaiv: hang watchdog: frames again after %u ms.", (unsigned)(last - stallFrom));
		}
	}
}

}

void HangWatchStart()
{
	CloseHandle(CreateThread(nullptr, 0, Watch, nullptr, 0, nullptr));
}

}
