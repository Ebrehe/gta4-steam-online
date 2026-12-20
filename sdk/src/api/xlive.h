#pragma once

#include <stdint.h>

namespace xls {

bool Initialised();
uint32_t TitleId();
uint32_t TitleVersion();

// A title module built into the dll can run its own setup once XLiveInitialize is done, on the
// title's thread (the log, the config and Steam are up). Set it before the title initialises.
using TitleInitHook = void (*)();
void SetTitleInitHook(TitleInitHook hook);

// For a hang watchdog: when the title last called XLiveRender (GetTickCount, 0 = never) and from
// which thread, and the thread that called XLiveInitialize.
uint32_t LastRenderTick();
uint32_t RenderThreadId();
uint32_t TitleThreadId();

}
