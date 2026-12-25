#include "../diva_ftui.hpp"
#include "menus.hpp"
#include "logger.hpp"
#include "../../Screenshot.hpp"
#include <string>

namespace pvWatch {
using namespace diva_ftui;

// ---------------------------------------------------------------------------
// PV-watch UI diagnosis.
//
// The PS4 build's TaskPhotoService -- the task that draws the watch overlay
// (ss_info02 hints, the photo-count plate, the ss_guide) -- is a global task
// constructed at boot (eboot 0x3bf320 -> ctor 0x78d670).  The Switch build has
// the same class (update 0x481680, display 0x481d90) but adds it on demand as
// the task "PV_WATCH" from the PV game init (0xeb090, via 0x6c81e0 -> 0x6ce060),
// gated on pvLoadData+0x19 != 0 && GetGameMode()==0.
//
// So when the hints/plate are missing the question is which of those three
// pieces is false.  These callbacks answer it: does the task exist, what state
// is it in, and did its layer plays succeed (non-zero ids)?
// ---------------------------------------------------------------------------
inline FUNCTION_PTR(i32, GetGameMode, 0x0064bb20);

// ---------------------------------------------------------------------------
// PS4 FT PV-watch overlay (the bar with the button hints + the name plate).
//
// In Future Tone these are the "ss_info" layer of AET_PS4_GAME_MAIN (scene
// 1274) -- the same scene whose "pv_info" layer the playlist path plays
// through FUN_006cd410 at 0x6cd410 -- and the ss_info_song plate that comes
// with it.  The Switch binary never plays "ss_info" (there is no code
// reference to that name anywhere in main), its own watch overlay is the
// arcade TaskPhotoService from AET_GAM_SC (set 1021 / scene 1050), which is
// exactly the wrong art.
//
// So play the PS4 layer directly for the duration of the PV game in watch
// mode (pvLoadData+0x19), mirroring the playlist's pv_info play.
// ---------------------------------------------------------------------------
static constexpr i32 kScenePs4Game = 1274; // AET_PS4_GAME_MAIN
static constexpr i32 kPs4GameSet   = 1241; // AET_PS4_GAME
static i32 s_ssInfoId    = 0;
static bool s_setRequested = false;
static bool s_playDone     = false;
static libcxx_string s_aetGameName;

// AetAction::NONE only.  Both marker actions (IN_LOOP / IN_ONCE) hard-crash
// on this layer; NONE is the only one that ever played.  The eboot's own FT
// watch class creates this exact layer (FUN_000de810(..., scene 0x4fa,
// "ss_info", 0x18, action 2) from the table at 0xbd5750, entry 0) and keeps
// it HIDDEN (SetVisible 0) until its state machine shows it -- so visibility,
// not the play action, is what controls it.
inline FUNCTION_PTR(u8 *, GetPvGameStateObj, 0x00216f90);
inline FUNCTION_PTR(void, AetSetVisible, 0x0021fb40, i32 id, bool visible);

static void PlaySsInfo() {
    if (s_ssInfoId != 0) return;
    if (!s_setRequested) {
        // The game set is not resident during a single PV watch (the playlist
        // path keeps it loaded via its own UI), so create the layer against
        // nothing and PlayAetLayer returns 0.  Load it first, exactly like
        // result_ps4.cpp does for the prompt (1241 / 3465).
        LoadAetSet(kPs4GameSet, &s_aetGameName);
        s_setRequested = true;
        /* WriteLog("[PVW] load aet set %d\n", kPs4GameSet) */;
        return;
    }
    if (LoadAetSetFinish(kPs4GameSet)) return; // still loading

    AetLayerArgs layer(kScenePs4Game, "ss_info", 0x18, AetAction::NONE);
    layer.play(&s_ssInfoId);
    s_playDone = true;
    /* WriteLog("[PVW] ss_info play -> %d\n", s_ssInfoId) */;
}

static void ShowSsInfo(bool visible) {
    if (s_ssInfoId != 0) AetSetVisible(s_ssInfoId, visible);
}

static void StopSsInfo() {
    if (s_ssInfoId != 0) {
        StopAet(&s_ssInfoId);
        /* WriteLog("[PVW] ss_info stop\n") */;
    }
    s_ssInfoId     = 0;
    s_playDone     = false;
    s_setRequested = false;
}

// FUN_000eb090: PV gameplay init (runs for both rhythm play and watch).
HOOK_DEFINE_TRAMPOLINE(PvGameInitHook) {
    static u64 Callback(u64 a1) {
        u64 r  = Orig(a1);
        u64 pv = GetPvLoadData();
        if (pv != 0 && *(u8 *)(pv + 0x19) != 0) {
            s_ssInfoId = 0;
            s_playDone = false;
        } else {
            StopSsInfo();
        }
        return r;
    }
};

// FUN_000eb860: PV gameplay per-frame update (state machine dispatch).
// State 2 is the running PV; the bar is only created and shown there, and
// hidden everywhere else (loading hand-off, retry/pause, teardown).
HOOK_DEFINE_TRAMPOLINE(PvGameUpdateHook) {
    static u32 Callback(u64 a1) {
        u64 pv = GetPvLoadData();
        if (pv != 0 && *(u8 *)(pv + 0x19) != 0) {
            u8 *stateObj = GetPvGameStateObj();
            i32 st = (stateObj != nullptr) ? *(i32 *)(stateObj + 0x18) : -1;
            static i32 lastState = -1;
            if (st != lastState) {
                lastState = st;
                /* WriteLog("[PVW] pv state=%d\n", st) */;
            }
            if (st == 2) {
                if (!s_playDone) PlaySsInfo();
                else ShowSsInfo(true);
            } else {
                ShowSsInfo(false);
            }
        } else {
            ShowSsInfo(false);
        }
        return Orig(a1);
    }
};


// FUN_000eb760: stage teardown.  It also runs when the load screen hands over
// to the PV, and it does UnloadAetSet(0x4d9) -- 0x4d9 is 1241, the very set
// our layer lives in.  So the layer dies with the set: forget the handles
// WITHOUT calling StopAet on the now-dead id, and let the running state
// re-load + re-play on the following frames.
HOOK_DEFINE_TRAMPOLINE(PvGameDestroyHook) {
    static u64 Callback(u64 a1) {
        s_ssInfoId     = 0;
        s_playDone     = false;
        s_setRequested = false;
        return Orig(a1);
    }
};

static bool s_watchTaskSeen = false;
static int  s_loopLog       = 0;

bool PVWatchInitDiag(u64 task) {
    s_watchTaskSeen = true;
    /* WriteLog("[PVW] task created: vptr=%p state=%d\n", (void *)*(u64 *)task, *(i32 *)(task + 0x15c)) */;
    return false;
}

bool PVWatchLoopDiag(u64 task) {
    if (s_loopLog < 10) {
        s_loopLog++;
        /* WriteLog("[PVW] state=%d view=%d bar=%d guide=%d r1=%d r2=%d mark=%d photos=%d\n",
            *(i32 *)(task + 0x15c), *(i32 *)(task + 0x158),
            *(i32 *)(task + 0xd4),  *(i32 *)(task + 0xd0),
            *(i32 *)(task + 0xd8),  *(i32 *)(task + 0xdc),
            *(i32 *)(task + 0xe0),  *(i32 *)(task + 0xa8)) */;
    }
    return false;
}

bool PVGameProbe(u64 task) {
    u64 pv = GetPvLoadData();
    /* WriteLog("[PVW] PVGAME init pv=%d flags18=%d flags19=%d mode=%d watchTask=%d\n",
        *(i32 *)(pv + 0x20), *(u8 *)(pv + 0x18), *(u8 *)(pv + 0x19),
        GetGameMode(), (i32)s_watchTaskSeen) */;
    return false;
}

i32 footerButtonId      = 0;
u8 previousFooter       = 0;
u8 currentFooter        = 0;
u64 repeatPlaylistData  = 0;
u64 shufflePlaylistData = 0;
InputType previousInputType;

inline FUNCTION_PTR(bool, DecoIsActive, 0x00102700);

void UpdateFooter(void *frameRateControl) {
    InputType input   = getInputType();
    previousInputType = input;

    std::string buf = "footer_button_0";
    buf += std::to_string(currentFooter > 0 ? currentFooter : previousFooter);
    buf += "_" + ((int)input < 10 ? std::string("0") : std::string("")) + std::to_string((u8)input);

    if (currentFooter > 0) {
        AetLayerArgs layer;
        if (currentFooter == 2) {
            layer.create("AET_NSWGAM_GAME_MAIN", buf.c_str(), 0x1A, AetAction::LOOP);
        } else {
            layer.create("AET_NSWGAM_GAME_MAIN", buf.c_str(), 0x1A, AetAction::IN_LOOP);
        }
        layer.frameRateControl = frameRateControl;
        layer.play(&footerButtonId);
    } else {
        AetLayerArgs layer("AET_NSWGAM_GAME_MAIN", buf.c_str(), 0x1A, AetAction::OUT_ONCE);
        layer.frameRateControl = frameRateControl;
        layer.play(&footerButtonId);
    }
    previousFooter = currentFooter;
}

HOOK_DEFINE_TRAMPOLINE(ShowRepeatPlaylistHook) {
    static void Callback(u64 a1, i32 action, bool a3) {
        repeatPlaylistData = a1;
        if (currentFooter != 3 && !DecoIsActive()) return;
        Orig(a1, action, a3);
    }
};

HOOK_DEFINE_TRAMPOLINE(ShowShufflePlaylistHook) {
    static void Callback(u64 a1, i32 action, bool a3) {
        shufflePlaylistData = a1;
        if (currentFooter != 3 && !DecoIsActive()) return;
        Orig(a1, action, a3);
    }
};

// Snapshot: save a screenshot (same path as the R3+Minus hotkey, incl. the
// shutter sound) on TRIANGLE.  The two footer funcs only *read* their own
// toggle key (SQUARE=8); we listen to a different key here, so the toggle keeps
// working untouched.  Engine ids: 7=triangle, 8=square, 9=back, 10=accept.
static constexpr i32 kSnapshotKey = (i32)diva_ftui::Button::TRIANGLE;

void PVWatchSnapshotCheck() {
    void *ist = diva_ftui::GetInputState(0);
    if (ist == nullptr) return;
    static bool prev = false;
    const bool now = diva_ftui::IsButtonTapped(ist, (diva_ftui::Button)kSnapshotKey, 2);
    if (now && !prev) {
        /* WriteLog("[SNAP] footer key=%d present=%u -> screenshot\n", kSnapshotKey,
                 Screenshot::GetPresentCount()) */;
        Screenshot::Request();
    }
    prev = now;
}

// Only the snapshot check + the game's own logic.  The PS4 footer painting that
// used to live here was disabled in this build (it is what crashed); the toggle
// key is read by the original function itself, untouched.
HOOK_DEFINE_TRAMPOLINE(UpdatePvWatchFooterHook) {
    static void Callback(u64 a1) {
        PVWatchSnapshotCheck();
        Orig(a1);
    }
};


bool PVWatchLoop(u64 a1) {
    if (DecoIsActive()) {
        currentFooter  = 0;
        previousFooter = 0;
        StopAet(&footerButtonId);
    }
    InputType input = getInputType();
    if (input != previousInputType && currentFooter > 0) {
        previousInputType = input;

        std::string buf = "footer_button_0" + std::to_string(currentFooter) + "_" + ((int)input < 10 ? std::string("0") : std::string("")) + std::to_string((u8)input);

        AetLayerArgs layer("AET_NSWGAM_GAME_MAIN", buf.c_str(), 0x1A, AetAction::LOOP);
        layer.play(&footerButtonId);
    }
    return false;
}

bool PVWatchDestroy(u64 a1) {
    StopAet(&footerButtonId);
    repeatPlaylistData  = 0;
    shufflePlaylistData = 0;
    return false;
}

// =========================================================================
// =========================================================================

void init() {
    /* WriteLog("[PVW] init (watch diag)\n") */;
    // Footer behaviour + the Snapshot trigger (see PVWatchSnapshotCheck).
    UpdatePvWatchFooterHook::InstallAtOffset(0x006caaf0);
    // 0x006cc470 is installed by mod_core (WatchPlateDrawHook); it now calls
    // pvWatch::PVWatchSnapshotCheck() itself -- one hook per address.
    // ShowRepeatPlaylistHook::InstallAtOffset(0x006cc6b0);
    // ShowShufflePlaylistHook::InstallAtOffset(0x006cd520);

    taskAddition watch;
    watch.init  = PVWatchInitDiag;
    watch.loop  = PVWatchLoopDiag;
    addTaskAddition("PV_WATCH", watch);

    taskAddition game;
    game.init = PVGameProbe;
    addTaskAddition("PVGAME", game);

    // Disabled while we log the real NSW watch layers (see mod_ft.cpp).
    // PvGameInitHook::InstallAtOffset(0x000eb090);
    // PvGameUpdateHook::InstallAtOffset(0x000eb860);
    // PvGameDestroyHook::InstallAtOffset(0x000eb760);
}

} // namespace pvWatch
