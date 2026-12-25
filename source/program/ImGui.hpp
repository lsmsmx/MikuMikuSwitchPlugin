#pragma once
#include "lib.hpp"


namespace ImGui {
    extern bool g_isMenuOpen;
    extern bool g_imguiHasFocus;
    // True when the main debug window or a full sub-window (motion / wind) is open.
    // Set every frame in nvnImguiCalc; used to keep the game's debug input/cursor
    // out of the way when an imgui window owns the screen.
    extern bool g_isFullWindowOpen;
    void Init();
}
