#pragma once
#include <cstdint>
#include <cstddef>

namespace SongQuickJump {
    void Draw();
    void ParsePvDbBuffer(const char* data, size_t length);
    void SetPvSelActive(bool active, void* sel = nullptr);
    // Same, for the PS4 PVsel task (PVselPS4): the jump writes the PS4
    // object's own field offsets instead of the Switch selector's.
    void SetPvSelActivePs4(bool active, void* sel = nullptr);
    bool IsVisible();
    // Geometry of the last drawn jump bar (already FT-UI-nudged), so overlays can
    // anchor to it. Used by the autoplay badge, which sits left of the ID/NAME button.
    struct BarLayout {
        float x, y, w, h;                  // the bar rect
        float nameX, nameY, nameW, nameH;  // the ID/NAME button
    };
    const BarLayout& GetBarLayout();
    // Localized PV title from the game's own pv_db text (loaded by PvLoader).
    // Returns nullptr when the id is unknown. Pointer stays valid while the
    // game runs (the table is append-only).
    const char* GetSongName(int32_t id);
}
