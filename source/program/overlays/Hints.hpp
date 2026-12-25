#pragma once

#include <cstdint>

namespace Hints {

    void Init();
    void SetPvSelActive(bool active);
    void SetSongConfirmActive(bool active);
    void SetCustomizeSceneActive();
    bool IsVisible();
    void ProcessInput();
    void Draw();

    // True while ZL and ZR are held together. That is the game's own
    // survival-entry hold (FUN_001134f0 on keys 0xd/0xe): our PVsel triggers
    // share the ZR button and must stay quiet so survival is what runs.
    bool IsSurvivalComboDown();

} // namespace Hints
