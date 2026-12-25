#include "GamSkin.hpp"
#include "Config.hpp"
#include "lib.hpp"
#include "logger.hpp"

#include <cstdint>

// aet::PlayLayer(scene_id, prio, layer, action) — defined in ft_ui/diva_ftui.cpp
namespace aet { int32_t PlayLayer(uint32_t scene_id, int32_t prio, const char *layer,
                                 int32_t action, int32_t index = 0); }

namespace GamSkin {

    // Module offsets, verified against the Ghidra DB: get_function_by_address(0x612640)
    // resolves to DrawRect with the same signature as the mod's ADDR_DRAW_RECT, so
    // this address space == the mod's existing ADDR_* constants (no main_live shift).
    static constexpr uintptr_t ADDR_STATE      = 0x00b2e0e740; // skin-state singleton (FUN_003d7920)
    static constexpr uintptr_t ADDR_CONFIG_PTR = 0x00cdf1d0;   // global -> config array
    static constexpr uintptr_t OFF_SKIN_FIELD  = 0x568;        // skin id inside config[0]

    static constexpr uintptr_t ADDR_LOAD_SKIN  = 0x003d7930;   // uint64(void* state)         - AET+SPR loader
    static constexpr uintptr_t ADDR_LOAD_SPR   = 0x003d7c90;   // uint64(void* state, uint32) - LoadSprSet
    static constexpr uintptr_t ADDR_FINISH_SPR = 0x003d7db0;   // bool  (void* state, uint32) - LoadSprSetFinish
    static constexpr uintptr_t ADDR_UNLOAD_SPR = 0x003d7ec0;   // void  (void* state, uint32) - UnloadSprSet
    static constexpr uintptr_t ADDR_COUNT      = 0x003d8040;   // int   (void)                - count valid skins
    static constexpr uintptr_t ADDR_NTH        = 0x003d8140;   // uint32(void* state, int n)  - n-th valid skin
    static constexpr uintptr_t ADDR_DRAW_PLATE = 0x003d8250;   // void(float,state,uint32,float*,float*,int)
    static constexpr uintptr_t ADDR_PVLOAD     = 0x00ce14b8;   // global -> pv-load struct (+0x1b = skin-off gate)

    // AET name->set lookup (GetAetSetInfoByName): (mgr, stringRange*) -> AetSetInfo*.
    static constexpr uintptr_t ADDR_AET_BYNAME = 0x001e2580;
    static constexpr uintptr_t ADDR_AET_MGR    = 0x00cdf520;
    static constexpr uintptr_t ADDR_SPR_MGR    = 0x00cdf360;
    static constexpr uintptr_t ADDR_LOAD_AET   = 0x0021f510;   // LoadAetSet(id, out)
    static constexpr uintptr_t ADDR_LOAD_SPRDB = 0x00611fa0;   // LoadSprSet(id, out)
    static constexpr uintptr_t ADDR_UNLOAD_AET   = 0x0021f5f0; // UnloadAetSet(id)
    static constexpr uintptr_t ADDR_UNLOAD_SPRDB = 0x00612180; // UnloadSprSet(id)

    using LoadSkin_t  = uint64_t (*)(uintptr_t state);
    using Spr_t       = uint64_t (*)(uintptr_t state, uint32_t skin);
    using Finish_t    = bool     (*)(uintptr_t state, uint32_t skin);
    using Unload_t    = void     (*)(uintptr_t state, uint32_t skin);
    using Count_t     = int      (*)(void);
    using Nth_t       = uint32_t (*)(uintptr_t state, int n);
    using DrawPlate_t = void     (*)(float scale, uintptr_t state, uint32_t skin,
                                     float* pos, float* xform, int prio);

    static uintptr_t   s_base = 0;
    static LoadSkin_t  s_LoadSkin = nullptr;
    static Spr_t       s_LoadSpr = nullptr;
    static Finish_t    s_Finish  = nullptr;
    static Unload_t    s_Unload  = nullptr;
    static Count_t     s_Count   = nullptr;
    static Nth_t       s_Nth     = nullptr;
    static DrawPlate_t s_Draw    = nullptr;

    static inline uintptr_t State() { return s_base + ADDR_STATE; }

    static inline int32_t* SkinField() {
        uintptr_t cfg = *reinterpret_cast<uintptr_t*>(s_base + ADDR_CONFIG_PTR);
        return cfg ? reinterpret_cast<int32_t*>(cfg + OFF_SKIN_FIELD) : nullptr;
    }

    int  Selected()            { int32_t* f = SkinField(); return f ? *f : 0; }
    void SetSelected(int skin) { int32_t* f = SkinField(); if (f) *f = skin; }

    void ApplyFromConfig() {
        if (Config::skinId > 0) SetSelected(Config::skinId);
    }

    // The engine reloads the skin on PV load via FUN_003d7930(state); it reads the
    // selected skin from config+0x568. Re-apply our Config::skinId right before Orig
    // so the engine's own load path also targets our skin (not the game's stale value).
    HOOK_DEFINE_TRAMPOLINE(SkinLoadHook) {
        static uint64_t Callback(uintptr_t state) {
            // The random pick now happens once per SONG in PvInit (see PickRandomSkin).
            // Here we only ensure the engine's own reload uses the id chosen for this
            // song, instead of the once-per-session pick that used to live here.
            ApplyFromConfig();
            return Orig(state);
        }
    };

    // In-song score digits: FUN_001bf070 (called from the score update FUN_001be150) draws
    // the 7 place values via FUN_001bf770 -> DrawSpr at the AET layer's position + (0, dy),
    // where dy = *(float*)(score+0x1f0) * -1.5 (the score window's animated Y). We override
    // that Y for the digit draw only, so the digits enter from BELOW (dy starts at
    // +SCORE_ENTER_PX, settling to 0) instead of the engine's default slide.
    static constexpr uintptr_t ADDR_SCORE_DRAW = 0x001bf070;
    static constexpr uintptr_t OFF_SCORE_Y     = 0x1f0;   // current Y (animated by the slide SM)
    static constexpr uintptr_t OFF_SCORE_YTGT  = 0x21c;   // Y target (progress = Y/YTGT)
    static constexpr float     SCORE_ENTER_PX  = 140.0f;  // entrance travel (px); + = from below

    // Diagnostic globals: capture the score object's Y fields at draw time (safe reads;
    // logging happens from an update-phase hook, never here — this runs on the draw thread).
    static float g_scoreY = 0.0f, g_scoreYt = 0.0f, g_scoreY2 = 0.0f, g_scoreYt2 = 0.0f;
    HOOK_DEFINE_TRAMPOLINE(ScoreEnterHook) {
        static void Callback(uintptr_t score) {
            if (!Config::aftPvGameUi) {
                Orig(score);
                return;
            }

            float *pY = reinterpret_cast<float *>(score + OFF_SCORE_Y);
            float saved = *pY;                       // entrance progress source: ~58 -> 0
            float yt = *reinterpret_cast<float *>(score + 0x21c);
            g_scoreY   = saved;
            g_scoreYt  = yt;
            g_scoreY2  = *reinterpret_cast<float *>(score + 0x1e0);
            g_scoreYt2 = *reinterpret_cast<float *>(score + 0x224);
            // Two cases seen in the wild: entering from the MENU gives yt~105, entering right
            // after a restart gives yt~58 (the latter looked best). Pick per-case digits params.
            bool menuCase = (yt > 80.0f);
            const float AMP_MENU = 240.0f, AMP_REST = 130.0f;   // px from below
            const float SPD_MENU = 1.0f,   SPD_REST = 1.0f;     // >1 = rise completes earlier
            float AMP   = menuCase ? AMP_MENU : AMP_REST;
            float SPEED = menuCase ? SPD_MENU : SPD_REST;
            float t = saved / 58.0f;
            if (t < 0.0f) t = 0.0f;
            if (t > 1.2f) t = 1.2f;
            t *= SPEED;
            if (t > 1.0f) t = 1.0f;
            *pY = -(AMP * t) / 1.5f;
            Orig(score);
            *pY = saved;
        }
    };

    int  Count()       { return s_Count ? s_Count() : 0; }
    int  SkinAt(int n) { return s_Nth ? static_cast<int>(s_Nth(State(), n)) : 0; }

    bool Load(int skin) {
        if (!s_LoadSpr || skin <= 0) return false;
        s_LoadSpr(State(), static_cast<uint32_t>(skin));
        return s_Finish ? s_Finish(State(), static_cast<uint32_t>(skin)) : true;
    }

    void Unload(int skin) {
        if (s_Unload && skin > 0) s_Unload(State(), static_cast<uint32_t>(skin));
    }

    void DrawPlate(float x, float y, float scale, int skin, int prio) {
        if (!s_Draw || skin <= 0) return;
        // The engine's plate drawer (FUN_003d8250) reads pos[0..2] (the third is the
        // z offset), so pass a full 3-float pos -- a 2-float array made it read a
        // garbage z off the stack.
        float pos[3] = { x, y, 0.0f };
        float xf[4]  = { 1.0f, 1.0f, 1.0f, 0.0f };
        s_Draw(scale, State(), static_cast<uint32_t>(skin), pos, xf, prio);
    }

    // --- Rhythm-game (PV) skin -----------------------------------------------------------
    // The engine's OWN AET DB merge (FUN_001e1400) blacks out every set whose name contains
    // "_SKIN" (memchr '_' -> memcmp "_SKIN",5 -> skip), so AET_GAM_SKIN%03d never makes it
    // into the name table and the loader FUN_003d7930 bails. We NOP that skip in init(); after
    // that the set resolves normally and we load it ourselves + play its four AET layers.
    static int  s_aetId = 0;
    static int  s_sprId = 0;
    static bool s_played = false;
    static int  s_lastRandomSkin = 0;

    // randomSkin ("?"): choose a fresh skin for THIS song. PvInit/PvDest bracket one
    // song, so this is exactly one pick per song (the old code picked once per session,
    // which is why random always looked like the same skin). Skips the previous song's
    // skin when there is a choice.
    static void PickRandomSkin() {
        if (!Config::randomSkin) return;
        const int c = Count();
        if (c <= 0) return;
        const uint64_t t = svcGetSystemTick();
        int pick = SkinAt((int)(t % (uint64_t)c));
        if (c > 1 && pick == s_lastRandomSkin)
            pick = SkinAt((int)((t / (uint64_t)c + 1) % (uint64_t)c));
        if (pick > 0) {
            Config::skinId     = pick;
            s_lastRandomSkin   = pick;
            /* WriteLog("[SKIN] random -> %d (of %d)\n", pick, c) */;
        }
    }

    void PvInit() {
        PickRandomSkin();
        s_aetId = 0;
        s_sprId = 0;
        s_played = false;
        if (Config::skinId <= 0) return;

        char nm[24];
        int n = 0;
        const char *pfx = "AET_GAM_SKIN";
        while (pfx[n]) { nm[n] = pfx[n]; n++; }
        nm[n++] = char('0' + (Config::skinId / 100) % 10);
        nm[n++] = char('0' + (Config::skinId / 10) % 10);
        nm[n++] = char('0' + Config::skinId % 10);

        struct Sv { const char *b; const char *e; } range{ nm, nm + n };
        void *mgr = *reinterpret_cast<void **>(s_base + ADDR_AET_MGR);
        if (!mgr) return;

        using GetByName_t = void *(*)(void *, Sv *);
        void *si = reinterpret_cast<GetByName_t>(s_base + ADDR_AET_BYNAME)(mgr, &range);
        uint32_t aetId = si ? *reinterpret_cast<uint32_t *>(si) : 0xFFFFFFFFu;
        uint32_t sprId = si ? *reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(si) + 0x2C)
                            : 0xFFFFFFFFu;
        if (aetId == 0xFFFFFFFFu) return;

        s_aetId = (int)aetId;
        s_sprId = (int)sprId;

        char aScratch[64] __attribute__((aligned(16))) = { 0 };
        char sScratch[64] __attribute__((aligned(16))) = { 0 };
        reinterpret_cast<void (*)(uint32_t, void *)>(s_base + ADDR_LOAD_AET)(aetId, aScratch);
        if (sprId != 0xFFFFFFFFu)
            reinterpret_cast<void (*)(uint32_t, void *)>(s_base + ADDR_LOAD_SPRDB)(sprId, sScratch);
    }

    // The PV skin's AET layers are played by the engine itself (FUN_001baa70) with
    // bottom_front/top_front at prio 10 but bottom_back/top_back at prio 3 -- behind the
    // notes (shadow 7, target 8, button 9), so the skin's art ends up under them. Patch
    // the four immediate priorities in place instead of hooking the shared PlayAetLayer:
    // backs 3->10, fronts 10->11 (still below energy 15, chance frame 12 and fade 17).
    static constexpr uintptr_t SKIN_PRIO_EDIT_ADDR[4] = { 0x001baae4, 0x001bab50, 0x001bac7c, 0x001bace8 };
    static constexpr uint32_t  SKIN_PRIO_EDIT_VAL[4]  = { 0xd2800168, 0xd2800148, 0xd2800168, 0xd2800148 };

    // Same values as the four patched constants below: backs just over the notes (10),
    // fronts above the backs (11).
    static constexpr int32_t PV_SKIN_PRIO_BACK  = 10;
    static constexpr int32_t PV_SKIN_PRIO_FRONT = 11;

    void PvPump() {
        static int dbg = 0;
        static float ly = -99999.0f, lx = -99999.0f;
        if ((g_scoreY != ly || g_scoreY2 != lx) && dbg < 400) {
            ly = g_scoreY; lx = g_scoreY2;
            dbg++;
            /* WriteLog("[SCORE] y=%.1f yt=%.1f x=%.1f xt=%.1f\n",
                     g_scoreY, g_scoreYt, g_scoreY2, g_scoreYt2) */;
        }
        if (s_played || s_aetId <= 0 || s_aetId == -1) return;
        aet::PlayLayer(static_cast<uint32_t>(s_aetId), PV_SKIN_PRIO_FRONT, "bottom_front", 0);
        aet::PlayLayer(static_cast<uint32_t>(s_aetId), PV_SKIN_PRIO_BACK,  "bottom_back",  0);
        aet::PlayLayer(static_cast<uint32_t>(s_aetId), PV_SKIN_PRIO_FRONT, "top_front",    0);
        aet::PlayLayer(static_cast<uint32_t>(s_aetId), PV_SKIN_PRIO_BACK,  "top_back",     0);
        s_played = true;
    }

    void PvDest() {
        // Release this song's skin sets so only one skin is resident at a time.
        // Nothing else unloads the AET/SPR we load in PvInit, so without this every
        // different skin played would stay in memory.
        if (s_aetId > 0)
            reinterpret_cast<void (*)(int32_t)>(s_base + ADDR_UNLOAD_AET)(s_aetId);
        if (s_sprId > 0)
            reinterpret_cast<void (*)(int32_t)>(s_base + ADDR_UNLOAD_SPRDB)(s_sprId);
        s_aetId = 0;
        s_sprId = 0;
        s_played = false;
    }

    // In-song (rhythm) HUD themed layers: FUN_0064b8d0 builds "<base><theme>" where the suffix
    // = 0xcc9390[theme] ("_ft"/"_f"/"_t"). It is a SHARED builder (menu/skin/etc.), so we only
    // force FT for the 9 in-song HUD bases (those that have _f/_t/_ft in aet_gam_cmn) when
    // Config::aftPvGameUi is on. At 0x64b910 ("ldr x22,[x8,x9,lsl#3]") the base name is x21
    // (char*); forcing X[9]=0 selects the "_ft" suffix.
    static bool IsPvHudBase(const char *n) {
        if (!n) return false;
        static const char *const k[] = {
            "frame_bottom", "frame_bottom_danger", "frame_up", "frame_up_danger",
            "gam_cmn_ene_base_bg", "gam_cmn_frame_btm", "gam_cmn_frame_top",
            "song_energy_base", "song_energy_base_reach"
        };
        for (const char *b : k) {
            const char *p = n, *q = b;
            while (*p && *q && *p == *q) { p++; q++; }
            if (*q == 0 && *p == 0) return true;
        }
        return false;
    }
    static constexpr uintptr_t ADDR_PV_THEME = 0x0064b910;
    HOOK_DEFINE_INLINE(PvThemeHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            char nm[40]; nm[0] = 0;
            const char *p = reinterpret_cast<const char *>(ctx->X[21]);
            if (p) { int i = 0; for (; i < 39; i++) { char c = p[i]; if (c < 32 || c > 126) break; nm[i] = c; } nm[i] = 0; }
            bool match = IsPvHudBase(nm);
            static int n = 0;
            if (n < 50) { n++; /* WriteLog("[PVTH] '%s' m=%d f=%d x9=%d\n", nm, (int)match, (int)Config::aftPvGameUi, (int)ctx->X[9]) */; }
            if (Config::aftPvGameUi && match) ctx->X[9] = 0;
        }
    };

    void init() {
        s_base     = exl::util::GetMainModuleInfo().m_Total.m_Start;
        s_LoadSkin = reinterpret_cast<LoadSkin_t> (s_base + ADDR_LOAD_SKIN);
        s_LoadSpr  = reinterpret_cast<Spr_t>      (s_base + ADDR_LOAD_SPR);
        s_Finish   = reinterpret_cast<Finish_t>   (s_base + ADDR_FINISH_SPR);
        s_Unload   = reinterpret_cast<Unload_t>   (s_base + ADDR_UNLOAD_SPR);
        s_Count    = reinterpret_cast<Count_t>    (s_base + ADDR_COUNT);
        s_Nth      = reinterpret_cast<Nth_t>      (s_base + ADDR_NTH);
        s_Draw     = reinterpret_cast<DrawPlate_t>(s_base + ADDR_DRAW_PLATE);

        ApplyFromConfig();

        // Unlock AFT skins: the AET DB merge (FUN_001e1400) hard-codes a blacklist on the
        // substring "_SKIN" (marker @0xabb639). NOP the skip branch at 0x1e1968
        // ("cbz w0, 0x1e1980"), so a matched name falls into the re-search loop and inserts.
        exl::patch::CodePatcher(0x1e1968).Write<uint32_t>(0xd503201f);
        SkinLoadHook::InstallAtOffset(ADDR_LOAD_SKIN);
        ScoreEnterHook::InstallAtOffset(ADDR_SCORE_DRAW);
        /* WriteLog("[PVTH] init aftPvGameUi=%d\n", (int)Config::aftPvGameUi) */;
        PvThemeHook::InstallAtOffset(ADDR_PV_THEME);
        for (int i = 0; i < 4; i++)
            exl::patch::CodePatcher(SKIN_PRIO_EDIT_ADDR[i]).Write<uint32_t>(SKIN_PRIO_EDIT_VAL[i]);
    }
}
