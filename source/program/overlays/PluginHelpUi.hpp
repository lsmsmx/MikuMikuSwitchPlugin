#pragma once

#include <stdint.h>

namespace PluginHelpUi {
    void Init();
    // Same role the NSW main-menu init/dest hooks play: the PS4/FT main menu is
    // the CMN_MENU task, so the task addition notifies us every frame it runs
    // (and on destroy), and IsMainMenuActive() then mirrors the NSW rule
    // (instance != 0 && *(int*)(instance + 0x64) == 2).
    void NotifyMainMenuTask(uintptr_t instance);
    void ClearMainMenuTask();
    bool IsMainMenuActive();
    bool IsOpen();
    void Open();
    void Close();
    void Toggle();
    void Update();
    void Draw();
}
