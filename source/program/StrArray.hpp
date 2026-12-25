#pragma once

// Set by the button-FX port: called for every SE name the game resolves through
// the four name call sites (btn / slide / chain-slide / slider-touch). The names
// are collected in the order the game walks its list, which is the screen's own
// row order -- the port uses them to label the rows it draws itself.
extern "C" { extern void (*g_seNameSnoop)(int src, int id, const char *name); }

namespace StrArray {
    // Mod-provided SE names, straight out of the mod's own tables
    // (str_array.toml [btn_se], keyed by SE id, and the plain string map keyed by
    // str id).  NO engine call: the game's own SE-name getter (FUN_0079f850)
    // resolves through our StrArray hooks and deadlocks when it is called from a
    // mod hook, so the port reads these tables directly.
    const char *btnSeNameById (int btnSeId);
    // SE name by category -- 0 button, 1 slide, 2 chain-slide, 3 slider-touch.
    // Each category has its own table and its own id space.
    const char *seNameById (int kind, int seId);
    const char *strById (int strId);
    // Read a string straight out of the ENGINE's own table.  The engine keeps it
    // as a plain `char*` array at global 0x4d280dc8 (its loader at 0x15d490
    // builds it: per-id offsets into one buffer, then one pointer per id), so this
    // is two memory reads -- no engine call (GetStr deadlocks from a mod hook)
    // and no copy of the table.
    const char *engineStr (int strId);
    void init();
}