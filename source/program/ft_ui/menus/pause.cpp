#include "../diva_ftui.hpp"
#include "menus.hpp"
#include "logger.hpp"
#include <cstring>

extern i32 theme;

namespace pause_menu {
using namespace diva_ftui;

bool pauseMenuActive = false;
static u64 s_pauseTask = 0;

bool PauseMenuIsOpen() {
    if (!pauseMenuActive || s_pauseTask == 0) return false;
    const u8 *t = reinterpret_cast<const u8 *>(s_pauseTask);
    if (t[0x71] != 0 || t[0x70] != 0) pauseMenuActive = false;
    static int idle = 0;
    const i32 st = *reinterpret_cast<const i32 *>(t + 0x68);
    if (st == 0) {
        if (++idle > 30) { pauseMenuActive = false; idle = 0; }
    } else {
        idle = 0;
    }
    return pauseMenuActive;
}

// Itanium layout: [vptr-8] = typeinfo.
static constexpr u64 kSwitchPauseTaskVptr   = 0xcd15a8; // TaskPauseMenuSwitch
static constexpr u64 kFtPauseTaskVptr       = 0xca2ec8; // TaskPauseMenu
static constexpr u64 kFtFrameRateVptrGlobal = 0xcdf238; // -> TaskPauseMenu::PauseFrameRate vtable base
static constexpr u32 kFtFrameRateOff        = 0x78;     // FT child layout
static constexpr u32 kSwitchFrameRateOff    = 0xa8;     // NSW child layout
static constexpr u32 kFtUnitScaleOff        = 0x80;     // FT ctor writes 1.0f here

static bool IsModuleDataPtr (u64 base, u64 v) {
    // Module RW image is mapped at 0xC9D000..0xCE76D8 (ELF program header).
    return v >= base + 0xc9d000 && v < base + 0xce76d8;
}

HOOK_DEFINE_TRAMPOLINE (AddTaskSwapPauseHook) {
    static bool Callback (Task *task, const char *name) {
        result::onAddTask ((u64)task, name);
        customize::onAddTask (task, name);

        if (task != nullptr && name != nullptr && name[0] == 'P'
            && strcmp (name, "PAUSE_MENU_SWITCH") == 0) {
            u64 base = exl::util::GetMainModuleInfo ().m_Total.m_Start;
            u8 *t = reinterpret_cast<u8 *> (task);
            pauseMenuActive = true;
            s_pauseTask = reinterpret_cast<u64>(task);
            if (*reinterpret_cast<u64 *> (t) == base + kSwitchPauseTaskVptr) {
                u64 frc = *reinterpret_cast<u64 *> (base + kFtFrameRateVptrGlobal) + 0x10;
                if (IsModuleDataPtr (base, frc)) {
                    *reinterpret_cast<u64 *> (t + kFtFrameRateOff) = frc;
                    *reinterpret_cast<f32 *> (t + kFtUnitScaleOff) = 1.0f;
                } else {
                    // Keep the live Switch frame-rate object intact without clobbering +0x80.
                    memcpy (t + kFtFrameRateOff, t + kSwitchFrameRateOff, 0x10);
                }

                // Clean slate for the FT state machine.
                *reinterpret_cast<i32 *> (t + 0x68) = 0;
                *reinterpret_cast<i32 *> (t + 0x6c) = -1; // "no result yet"
                t[0x70] = 0;                              // retry/quit flag
                t[0x71] = 0;                              // close flag
                t[0x73] = 0;
                *reinterpret_cast<i32 *> (t + 0x74) = 0;
                *reinterpret_cast<i32 *> (t + 0x10c) = 0; // button cursor
                *reinterpret_cast<i32 *> (t + 0x110) = 0; // option cursor

                *reinterpret_cast<u64 *> (t) = base + kFtPauseTaskVptr;
            }
        }
        return Orig (task, name);
    }
};

i32 pauseMenuBackgroundId = 0;
bool playedOut = false;

bool PauseDestroy (u64 task) {
    (void)task;
    pauseMenuActive = false;
    s_pauseTask = 0;
    if (pauseMenuBackgroundId != 0) {
        StopAet (&pauseMenuBackgroundId);
        pauseMenuBackgroundId = 0;
    }
    return false;
}

void init () {
    AddTaskSwapPauseHook::InstallAtOffset (0x021dab0);

    taskAddition addition;
    addition.destroy = PauseDestroy;
    addTaskAddition ("PAUSE_MENU_SWITCH", addition);
}

} // namespace pause_menu
