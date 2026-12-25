#pragma once

#include <nvn/nvn.h>

// Full-quality frame capture (NVN swapchain -> BMP) + an ImGui toast.
namespace Screenshot {
    void init();

    // Queue a capture; it happens on the next present, before the UI overlay.
    void Request();

    // Diagnostic: how many frames have been presented so far (logged with the
    // [SNAP] trigger so a late capture can be spotted in hook_log.txt).
    unsigned GetPresentCount();

    // Present-time entry (installed through nvn_hooks' always-on callback, so it
    // runs even when the ImGui menu is disabled). Polls the hotkey and captures.
    void OnPresent(NVNqueue* nvnQueue, NVNwindow* nvnWindow, int textureIndex);

    // Toast state for ImGui.cpp.
    bool IsToastActive();
    void DrawToast();
}