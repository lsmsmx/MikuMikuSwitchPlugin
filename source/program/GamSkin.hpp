#pragma once

// AFT UI skins (SPR_GAM_SKIN%03d + AET_GAM_SKIN%03d).
// The engine already knows how to load and draw them; this module just forces the
// selected skin from Config::skinId and exposes the native load/draw helpers so the
// customize UI (later, an ImGui window) can build a 4x3 preview grid.
namespace GamSkin {

    void init();

    // Rhythm-game (PV) skin: the skin is a set of AET layers (FUN_001baa70 plays
    // "bottom_front"/"bottom_back"/"top_front"/"top_back"). Hooked from the
    // TaskPvGame Init/Ctrl/Dest path (nc/mod.cpp), alongside its own sets.
    void PvInit();   // on TaskPvGame init  -> resolve+load the skin set
    void PvPump();   // on TaskPvGame ctrl  -> play the skin AET layers once
    void PvDest();   // on TaskPvGame dest  -> drop state

    // Push Config::skinId into the engine's selected-skin field (config+0x568).
    // 0 (or negative) leaves the game's own value untouched.
    void ApplyFromConfig();

    int  Selected();                 // current engine skin id (0 = none)
    void SetSelected(int skin);      // write engine skin id directly

    int  Count();                    // number of valid skins (SPR+AET pair present)
    int  SkinAt(int n);              // id of the n-th valid skin

    bool Load(int skin);             // load this skin's SPR set (and poll finish)
    void Unload(int skin);           // unload this skin's SPR set

    // Draw the skin's bottom plate (BOTTOM_FRONT / BOTTOM_BACK) via the engine drawer
    // FUN_003d8250 at screen position (x, y). scale is screen scale, prio the layer.
    void DrawPlate(float x, float y, float scale, int skin, int prio);
}