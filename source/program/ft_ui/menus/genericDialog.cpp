#include "../diva_ftui.hpp"
#include "menus.hpp"
#include "logger.hpp"

namespace aet {
    int32_t PlayLayer(uint32_t scene_id, int32_t prio, const char* layer, int32_t action);
    void Stop(int32_t* id);
}

// Cross-TU globals must stay at global scope (mod_ft.cpp / customize.cpp).
extern i32 g_helpWinClass;     // mod_ft: 0 L, 1 M, 2 S
extern i32 g_helpWinVariant;   // mod_ft: 0 l_next, 1 l_back, 2 m_next, 3 m_back, 4 s
extern const char *CustCurrentFooter ();
extern bool CustModulePreviewNow ();
extern void CustHideScreenFooter ();
extern void CustShowScreenFooter ();
extern i32 CustCurrentScreen ();   // 0 none, 1 settings list, 2 button config

bool g_helpArrowsSmall = false;
bool g_dlgDisplayBusy = false;

namespace genericDialog {
using namespace diva_ftui;

inline FUNCTION_PTR(i32, AetIdFromArgs, 0x0071e2e0, void *args);
inline FUNCTION_PTR(void, GetComposition, 0x002201c0, AetComposition *comp, i32 id);
inline FUNCTION_PTR(void, AetSetVisible, 0x0021fb40, i32 id, bool visible);
inline FUNCTION_PTR(void, AetSetPosition, 0x0021fc00, i32 id, const void *pos);
inline FUNCTION_PTR(void, AetSetPlay, 0x0021fb20, i32 id, bool playing);
inline FUNCTION_PTR(void *, DefaultDrawParamsRaw, 0x002197a0, void *args);
inline FUNCTION_PTR(void, SetArgsFont, 0x00219800, void *args, void *font);
inline FUNCTION_PTR(void, SetArgsResMode, 0x002199a0, void *args, i32 mode);
inline FUNCTION_PTR(void, DefaultFontInfo, 0x00219340, void *font);
inline FUNCTION_PTR(bool, IsButtonTapped, 0x001fc910, void *state, i32 key, i32 mod);
inline FUNCTION_PTR(void, VecPushU32, 0x00723580, u64 vecBeginAddr, const u32 *value);

static const char *const kFooterFor[5] = {
    "help_01_footer", "help_02_footer",
    "help_m01_footer", "help_m02_footer", "help_info_01_footer"
};

static const u32 kOvrGame[2]   = { 0xBEE9, 0xBEEA };   // CUSTOM_GAME01/02
static const u32 kOvrRhythm[2] = { 0xBEF0, 0xBEF1 };   // CUSTOM_RHYTHM01/02
static const u32 kOvrOption[2] = { 0xBF05, 0xBF06 };   // OPTION_MENU01/02
static u32 s_ovrPs4[4] = { 0, 0, 0, 0 };
static u32 s_ovrCount  = 0;
static u32 s_ovrPage   = 0;
static u32 s_ovrTitle  = 0;
static i32 s_ovrId     = -1;
static bool s_ovrLogged = false;
static bool s_closing = false;

static constexpr u32 kColBlk = 0xBEB5;

struct WinPage { u32 nsw; u32 ps4; u32 title; };
static const WinPage kWinPage[] = {
    { 0xDF8A, 0xBEE9, 0xBEC9 }, // CUSTOM_GAME_ARCADE01 -> CUSTOM_GAME01
    { 0xDF8B, 0xBEEA, 0xBEC9 }, // CUSTOM_GAME_ARCADE02 -> CUSTOM_GAME02
    { 0xDF8C, 0xC153, 0xBEC9 }, // CUSTOM_GAME_ARCADE03 -> CUSTOM_GAME03
    { 0xDF8D, 0xBEF0, 0xBECC }, // CUSTOM_GAME_MIX01 -> CUSTOM_RHYTHM01
    { 0xDF8E, 0xBEF1, 0xBECC }, // CUSTOM_GAME_MIX02 -> CUSTOM_RHYTHM02
    { 0xDF8F, 0xBEEB, 0xBECA }, // CUSTOM_ITEM01
    { 0xDF90, 0xBEEC, 0xBECA }, // CUSTOM_ITEM02
    { 0xDF91, 0xBEED, 0xBECA }, // CUSTOM_ITEM03
    { 0xDF92, 0xBEEE, 0xBECB }, // CUSTOM_MENU01
    { 0xDF93, 0xBEEF, 0xBECB }, // CUSTOM_MENU02
    { 0xDF94, 0xBEF0, 0xBECC }, // CUSTOM_RHYTHM01
    { 0xDF95, 0xBEF1, 0xBECC }, // CUSTOM_RHYTHM02
    { 0xDF96, 0xC154, 0xBECC }, // CUSTOM_RHYTHM03
    { 0xDF97, 0xC155, 0xBECC }, // CUSTOM_RHYTHM04
    { 0xDF98, 0xBEF3, 0xBECE }, // GALLERY_MENU01
    { 0xDF99, 0xBEF4, 0xBECE }, // GALLERY_MENU02
    { 0xDF9A, 0xBEF5, 0xBECF }, // GALLERY_RANKING01
    { 0xDF9B, 0xBEF6, 0xBECF }, // GALLERY_RANKING02
    { 0xDF9C, 0xBEF7, 0xBECF }, // GALLERY_RANKING03
    { 0xDF9D, 0xBEF8, 0xBED0 }, // GALLERY_RECORD01
    { 0xDF9E, 0xBEF9, 0xBED0 }, // GALLERY_RECORD02
    { 0xDF9F, 0xBEFA, 0xBED0 }, // GALLERY_RECORD03
    { 0xDFA0, 0xBEFB, 0xBED1 }, // GALLERY_THEATER01
    { 0xDFA1, 0xBEFC, 0xBED2 }, // MENU_GAME01
    { 0xDFA2, 0xBEFD, 0xBED2 }, // MENU_GAME02
    { 0xDFA3, 0xBEFE, 0xBED2 }, // MENU_GAME03
    { 0xDFA4, 0xBF01, 0xBED4 }, // MENU_START01
    { 0xDFA5, 0xBF02, 0xBED4 }, // MENU_START02
    { 0xDFA6, 0xBF03, 0xBED4 }, // MENU_START03
    { 0xDFA7, 0xC448, 0xC44B }, // MENU_SURVIVAL01
    { 0xDFA8, 0xC449, 0xC44B }, // MENU_SURVIVAL02
    { 0xDFA9, 0xC44A, 0xC44B }, // MENU_SURVIVAL03
    { 0xDFAA, 0xBF05, 0xBED5 }, // OPTION_MENU01
    { 0xDFAB, 0xBF06, 0xBED5 }, // OPTION_MENU02
    { 0xDFAC, 0xC156, 0xBED5 }, // OPTION_MENU03
    { 0xDFAD, 0xC805, 0xC807 }, // PLAYLIST_MENU01
    { 0xDFAE, 0xC806, 0xC807 }, // PLAYLIST_MENU02
    { 0xDFAF, 0xC809, 0xC807 }, // PLAYLIST_MENU03
};

static i32 PageDialogOf (u32 nsw) {
    if (nsw == 0xDF92) return 6;
    if (nsw >= 0xDF8F && nsw <= 0xDF91) return 7;
    if (nsw >= 0xDF8A && nsw <= 0xDF8C) return 9;
    if (nsw == 0xDF8D || nsw == 0xDF8E) return 10;
    if (nsw == 0xDFAA) return 0x19;
    if (nsw >= 0xDFA1 && nsw <= 0xDFA3) return 0x1E;
    if (nsw >= 0xDFB0 && nsw <= 0xDFB3) return 0x20;
    if (nsw >= 0xDFAD && nsw <= 0xDFAF) return 0x1A;
    if (nsw >= 0xDF94 && nsw <= 0xDF97) return 8;
    if (nsw == 0xDF9A || nsw == 0xDF9B || nsw == 0xDF9C) return 0x11; // ranking
    if (nsw >= 0xDF9D && nsw <= 0xDF9F) return 0x10;                  // records
    return -1;
}

static const WinPage* FindPage(u32 nsw) {
    for (auto &e : kWinPage) if (e.nsw == nsw) return &e;
    return nullptr;
}

bool IsDialogArtId (u32 id) {
    for (auto &e : kWinPage)
        if (e.nsw == id || e.ps4 == id || e.title == id) return true;
    for (u32 v : kOvrGame)   if (v == id) return true;
    for (u32 v : kOvrRhythm) if (v == id) return true;
    for (u32 v : kOvrOption) if (v == id) return true;
    if (id >= 0xDF80u && id < 0xDFC0u && !(id >= 0xDFB0u && id <= 0xDFB3u)) return true;
    return false;
}

static void Spr(u32 id, float x, float y, i32 attr, i32 prio, u8 alpha = 255, float sy = 1.0f) {
    SprArgs a;
    a.id = id;
    a.attr = attr;
    a.trans = { x, y, 0.0f };
    a.scale = { 1.0f, sy, 1.0f };
    a.color[0] = a.color[1] = a.color[2] = 0xFF;
    a.color[3] = alpha;
    a.priority = prio;
    a.resolution_mode_screen = RESOLUTION_MODE_FHD;
    a.resolution_mode_sprite = RESOLUTION_MODE_FHD;
    DrawSpr(&a);
}

static void* s_obj = nullptr;
static i32   s_id = -1;

bool IsUp () { return s_id >= 0 && !s_closing; }

static u8    s_lastPage = 0xFF;
static float s_anim = 0.0f;
static u8    s_shownPage = 0xFF;
static u8    s_candPage = 0xFF;
static u8    s_candCount = 0;

static u32   s_nsw = 0xFFFFFFFF;
static float s_imgX = 1040.0f, s_imgY = 540.0f, s_titX = 251.0f, s_titY = 97.0f;

static i32 s_bgId = 0;
static i32 s_footerId = 0;
static i32 s_footerVar = -1;
static AetLayerArgs s_bgArgs, s_footerArgs;
static bool s_bgArgsMade = false, s_footerArgsMade = false;
static bool s_outPlayed = false;
static u32 s_pageCount = 0;
static bool s_visL = false, s_visR = false;

static inline u32 ArrowSprite() { return g_helpWinClass == 0 ? 0x1C3F7 : 0xBEA8; }
static mat4  s_aLm, s_aRm;
static float s_aLx = 0.0f, s_aLy = 0.0f, s_aRx = 0.0f, s_aRy = 0.0f;
static bool  s_haveAL = false, s_haveAR = false;
static bool  s_arrowLogged = false;
static int   s_drawTrace = 0;

static float s_numNx = 0.0f, s_numNy = 0.0f, s_numDx = 0.0f, s_numDy = 0.0f;
static bool  s_haveNumN = false, s_haveNumD = false;
static FontInfo s_numFont;
static bool  s_numFontReady = false;
static bool  s_numLogged = false;
static bool  s_compDumped = false;

static u32   s_dbgId = 0;
static float s_dbgX = -99999.0f, s_dbgY = -99999.0f;
static u8    s_dbgA = 0;
static bool  s_dbgValid = false;
static u32   s_frames = 0;

static void ApplyOverrideToVector (u8 *b) {
    u32 *vb = *reinterpret_cast<u32 **> (b + 0x3F8);
    u32 *ve = *reinterpret_cast<u32 **> (b + 0x400);
    u32 ids[3] = { 0, 0, 0 };
    u32 title = 0, n = 0;
    if (s_id == 9) {
        if (CustCurrentScreen () == 2) {
            ids[0] = kOvrRhythm[0]; ids[1] = kOvrRhythm[1]; title = 0xBECC;
        } else {
            ids[0] = kOvrGame[0]; ids[1] = kOvrGame[1]; title = 0xBEC9;
        }
        n = 2;
    } else if (s_id == 0x1E && IsSurvival ()) {
        ids[0] = 0xC448u; title = 0xC44Bu; n = 1;
    } else if (s_id == 0x19) {
        ids[0] = kOvrOption[0]; ids[1] = kOvrOption[1]; title = 0xBED5;
        n = 2;
    }
    if (n == 0 || vb == nullptr) return;
    const u32 have = (ve != nullptr && ve >= vb && (ve - vb) <= 64)
                         ? (u32) (ve - vb) : 0;
    u64 vecAddr = reinterpret_cast<u64> (b + 0x3F8);
    for (u32 q = 0; q < have && q < n; q++) vb[q] = ids[q];
    for (u32 q = have; q < n; q++) {
        u32 v = ids[q];
        VecPushU32 (vecAddr, &v);
    }
    if (have > n) *reinterpret_cast<u32 **> (b + 0x400) = vb + n;
    b[0x3C8] = (u8) n;
    if ((u32) b[0x3C9] >= n) b[0x3C9] = (u8) (n - 1);
    s_ovrCount = n; s_ovrTitle = title;
    for (u32 q = 0; q < n; q++) s_ovrPs4[q] = ids[q];
    s_ovrPage = (u32) b[0x3C9];
}

HOOK_DEFINE_TRAMPOLINE(GenericDialogPlay) {
    static void Callback(void* a1, i32 dialogId) {
        if (a1 == nullptr) {
            Orig(a1, dialogId);
            return;
        }

        if (a1 != s_obj || dialogId != s_id) {
            s_obj = a1; s_id = dialogId; s_lastPage = 0xFF; s_closing = false;
            s_anim = 0.0f;
            s_shownPage = 0xFF; s_candPage = 0xFF; s_candCount = 0;
            s_nsw = 0xFFFFFFFF;
            s_imgX = 1040.0f; s_imgY = 540.0f; s_titX = 251.0f; s_titY = 97.0f;
            s_dbgValid = false; s_frames = 0;
            s_compDumped = false; s_pageCount = 0; s_visL = s_visR = false;
            s_haveNumN = s_haveNumD = false; s_numLogged = false;
            s_ovrCount = 0; s_ovrPage = 0; s_ovrTitle = 0; s_ovrId = -1;
            s_ovrLogged = false;
            s_footerVar = -1;
            const char *cf = CustCurrentFooter ();
            if (cf != nullptr && cf[0] != 0) {
                CustHideScreenFooter ();
            }
        }
        Orig(a1, dialogId);

        ApplyOverrideToVector (reinterpret_cast<u8 *> (a1));

        if (AetIdFromArgs(reinterpret_cast<u8*>(a1) + 0x10) != 0 && !s_closing) {
            if (s_bgId == 0) {
                s_bgArgs.create(0x4FC, "help_win_bg", 0x14, AetAction::IN_LOOP);
                s_bgArgsMade = true;
                s_bgArgs.play(&s_bgId);
            }
            i32 v = g_helpWinVariant;
            if (v < 0 || v > 4) v = 0;
            if (s_footerVar != v && s_footerId != 0) { aet::Stop (&s_footerId); }
            if (s_footerId == 0) {
                s_footerVar = v;
                const char *cf = CustCurrentFooter ();
                const bool custCtx = (cf != nullptr && cf[0] != 0);
                s_footerArgs.create(0x4FC,
                                    kFooterFor[v],
                                    custCtx ? 0x18 : 0x16, AetAction::NONE);
                s_footerArgsMade = true;
                s_footerArgs.play(&s_footerId);
                if (s_footerId != 0) {
                    AetSetPlay (s_footerId, true);
                    AetSetVisible (s_footerId, true);
                }
            }
        }
    }
};

inline FUNCTION_PTR(void, GameDialogDisplayInner, 0x00722d20,
                    void *, u64, u64, u64, u64, u64, u64, u64);
HOOK_DEFINE_REPLACE(GameDialogDisplay) {
    static void Callback(void* a1, u64 a2, u64 a3, u64 a4,
                         u64 a5, u64 a6, u64 a7, u64 a8) {
        g_dlgDisplayBusy = true;
        GameDialogDisplayInner(reinterpret_cast<void *>(reinterpret_cast<u8 *>(a1) + 0x68),
                               a2, a3, a4, a5, a6, a7, a8);
        g_dlgDisplayBusy = false;
    }
};

HOOK_DEFINE_TRAMPOLINE(DestroyDialog) {
    static u64 Callback() {
        s_id = -1;
        aet::Stop(&s_bgId);
        aet::Stop(&s_footerId);
        CustShowScreenFooter ();
        s_outPlayed = false;
        s_footerVar = -1;
        s_visL = s_visR = false; s_arrowLogged = false; s_drawTrace = 0;
        s_obj = nullptr; s_closing = true;
        return Orig();
    }
};

static bool Sane(float x, float y) {
    return x > -2000.0f && x < 4000.0f && y > -2000.0f && y < 4000.0f;
}

static mat4 MirrorX(const mat4& m, float px) {
    mat4 r = m;
    r.x.x = -m.x.x; r.y.x = -m.y.x; r.z.x = -m.z.x; r.w.x = -m.w.x;
    r.x.w = 2.0f * px - m.x.w;
    return r;
}

static bool DialogDisplay(u64 This) {
    (void)This;
    if (s_obj == nullptr) return false;
    u8* b = reinterpret_cast<u8*>(s_obj);
    u8 page = b[0x3C9];

    u32 phase = *reinterpret_cast<u32*>(b + 0x08);
    if (phase >= 2 && !s_closing) {
        s_closing = true;
        if (s_bgId != 0) {
            s_bgArgs.create(0x4FC, "help_win_bg", 0x14, AetAction::OUT_ONCE);
            s_bgArgs.play(&s_bgId);
        }
        if (s_footerId != 0) {
            i32 fv = (s_footerVar >= 0 && s_footerVar <= 4) ? s_footerVar : 0;
            s_footerArgs.create(0x4FC, kFooterFor[fv], 0x16, AetAction::OUT_ONCE);
            s_footerArgs.play(&s_footerId);
        }
        s_outPlayed = true;
    }

    if (s_shownPage == 0xFF) {
        s_shownPage = page;
    } else if (page != s_shownPage) {
        if (page == s_candPage) {
            if (++s_candCount >= 2) {
                s_shownPage = page; s_candPage = 0xFF; s_candCount = 0;
            }
        } else {
            s_candPage = page; s_candCount = 1;
        }
    }

    u32* pvBegin = *reinterpret_cast<u32**>(b + 0x3F8);
    u32* pvEnd   = *reinterpret_cast<u32**>(b + 0x400);
    s_ovrCount = 0;
    if (pvBegin != nullptr && pvEnd != nullptr && pvEnd >= pvBegin &&
        (reinterpret_cast<uintptr_t>(pvEnd) - reinterpret_cast<uintptr_t>(pvBegin)) <= 0x100) {
        u32 count = (u32)(reinterpret_cast<uintptr_t>(pvEnd) - reinterpret_cast<uintptr_t>(pvBegin)) / 4;
        if (s_shownPage != s_lastPage) {
            s_lastPage = s_shownPage;
        }
        if (s_shownPage < count) s_nsw = pvBegin[s_shownPage];
        s_pageCount = count;

        if (s_id == 9) {
            if (CustCurrentScreen () == 2) {
                s_ovrPs4[0] = kOvrRhythm[0]; s_ovrPs4[1] = kOvrRhythm[1];
                s_ovrTitle = 0xBECC;
            } else {
                s_ovrPs4[0] = kOvrGame[0];   s_ovrPs4[1] = kOvrGame[1];
                s_ovrTitle = 0xBEC9;
            }
            s_ovrCount = 2;
        } else if (s_id == 0x1E && IsSurvival ()) {
            s_ovrPs4[0] = 0xC448u;
            s_ovrPs4[1] = 0u;
            s_ovrPs4[2] = 0u;
            s_ovrTitle  = 0xC44Bu;
            s_ovrCount  = 1;
        } else if (s_id == 0x19) {
            s_ovrPs4[0] = kOvrOption[0]; s_ovrPs4[1] = kOvrOption[1];
            s_ovrTitle = 0xBED5;
            s_ovrCount = 2;
        }
        if (s_ovrCount != 0) {
            if (s_ovrId != s_id) { s_ovrId = s_id; s_ovrLogged = false; }
            u32 *vb = pvBegin;
            u32 *vc = *(u32 **) (b + 0x408);
            const u32 vCount = (u32) (pvEnd - vb);
            const u32 vCap   = (vc >= vb && (vc - vb) <= 64) ? (u32) (vc - vb) : 0;
            if (vCap >= s_ovrCount && vCount <= 64u) {
                for (u32 q = 0; q < s_ovrCount; q++) vb[q] = s_ovrPs4[q];
                *(u32 **) (b + 0x400) = vb + s_ovrCount;
                b[0x3C8] = (u8) s_ovrCount;
                if ((u32) b[0x3C9] >= s_ovrCount) b[0x3C9] = (u8) (s_ovrCount - 1);
            }
            const u32 gp = (u32) b[0x3C9];
            s_ovrPage = (gp < s_ovrCount) ? gp : (s_ovrCount - 1);
            s_shownPage = (u8) s_ovrPage;
            s_pageCount = s_ovrCount;
            s_ovrLogged = true;
        }
    }

    u32 nsw = s_nsw;

    if (s_closing) {
        s_anim -= 0.10f;
        if (s_anim < 0.0f) s_anim = 0.0f;
    } else if (s_anim < 1.0f) {
        s_anim += 0.07f;
        if (s_anim > 1.0f) s_anim = 1.0f;
    }
    if (s_closing && s_anim <= 0.0f) return false;
    u8 a = (u8)(255.0f * s_anim);

    ++s_frames;
    i32 id = AetIdFromArgs(reinterpret_cast<u8*>(s_obj) + 0x10);
    if (id != 0) {
        AetComposition comp;
        GetComposition(&comp, id);
        for (auto it = comp.begin(); it != comp.end(); ++it) {
            const char* nm = it->first.c_str();
            if (!nm) continue;
            if (strcmp(nm, "p_win_img_c") == 0 && Sane(it->second.position.x, it->second.position.y)) {
                s_imgX = it->second.position.x; s_imgY = it->second.position.y;
            }
            if (strcmp(nm, "p_win_tit_lt") == 0 && Sane(it->second.position.x, it->second.position.y)) {
                s_titX = it->second.position.x; s_titY = it->second.position.y;
            }
            if ((strcmp(nm, "p_help_l_arrow_l_c") == 0 || strcmp(nm, "p_help_m_arrow_l_c") == 0) &&
                Sane(it->second.position.x, it->second.position.y)) {
                s_aLm = it->second.matrix;
                s_aLx = it->second.position.x; s_aLy = it->second.position.y;
                s_haveAL = true;
            }
            if (strcmp(nm, "p_num_n_c") == 0 && Sane(it->second.position.x, it->second.position.y)) {
                s_numNx = it->second.position.x; s_numNy = it->second.position.y;
                s_haveNumN = true;
            }
            if (strcmp(nm, "p_num_d_c") == 0 && Sane(it->second.position.x, it->second.position.y)) {
                s_numDx = it->second.position.x; s_numDy = it->second.position.y;
                s_haveNumD = true;
            }
            if ((strcmp(nm, "p_help_l_arrow_r_c") == 0 || strcmp(nm, "p_help_m_arrow_r_c") == 0) &&
                Sane(it->second.position.x, it->second.position.y)) {
                s_aRm = it->second.matrix;
                s_aRx = it->second.position.x; s_aRy = it->second.position.y;
                s_haveAR = true;
            }
        }

        const bool hasText = (s_id == 1 || s_id == 2 || s_id == 0x0E ||
                              s_id == 0x18 || s_id == 0x21);
        if (hasText) {
            auto *vb = reinterpret_cast<libcxx_string *> (*(u64 *) (b + 0x410));
            auto *ve = reinterpret_cast<libcxx_string *> (*(u64 *) (b + 0x418));
            if (vb != nullptr && ve != nullptr && ve > vb && (u64) (ve - vb) <= 32u) {
                FontInfo tf;
                GetLangFont (&tf, (FontId) 0x12, true);
                if (tf.rawfont == nullptr) GetFont (&tf, (FontId) 0x12);
                if (tf.rawfont != nullptr) {
                    SetFontSize (&tf, 26.0f, 30.0f);
                    const u64 n = (u64) (ve - vb);
                    for (u64 i = 0; i < n && i < 10; i++) {
                        const char *txt = vb[i].c_str ();
                        if (txt == nullptr || txt[0] == 0) continue;
                        char an[32];
                        snprintf (an, sizeof an, "p_win_msg_%02llu_ct", (unsigned long long) (i + 1));
                        auto it = comp.find (string (an));
                        if (it == comp.end ()) {
                            snprintf (an, sizeof an, "p_win_msg_s_%02llu_ct", (unsigned long long) (i + 1));
                            it = comp.find (string (an));
                        }
                        if (it == comp.end ()) continue;
                        alignas(8) u8 args[0x180] = { 0 };
                        DefaultDrawParamsRaw (args);
                        SetArgsFont (args, &tf);
                        *(u32 *) (args + 0x04) = ((u32) a << 24);
                        *(u32 *) (args + 0x20) = 0x1A;
                        *(f32 *) (args + 0x30) = it->second.position.x;
                        *(f32 *) (args + 0x34) = it->second.position.y;
                        *(f32 *) (args + 0x38) = it->second.position.x;
                        *(f32 *) (args + 0x3C) = it->second.position.y;
                        SetArgsResMode (args, 0xe);
                        DrawTextFmt (reinterpret_cast<DrawParams *> (args), 0x28, "%s", txt);
                    }
                }
            }
        }
    }

    auto drawArrow = [&](const mat4& m, u8 alpha) {
        SprArgs sa;
        sa.id  = ArrowSprite();
        sa.mat = m;
        sa.color[0] = sa.color[1] = sa.color[2] = 0xFF;
        sa.color[3] = alpha;
        sa.priority = 0x17;
        sa.resolution_mode_screen = RESOLUTION_MODE_FHD;
        sa.resolution_mode_sprite = RESOLUTION_MODE_FHD;
        DrawSpr(&sa);
    };

    g_helpArrowsSmall = (g_helpWinClass != 0);
    bool wantL = s_shownPage != 0xFF && s_shownPage > 0;
    bool wantR = s_shownPage != 0xFF && s_pageCount > 0 && s_shownPage + 1 < s_pageCount;
    s_visL = wantL; s_visR = wantR;
    // Both arrows stay visible; unavailable direction is drawn dimmed.
    const u8 alphaL = wantL ? a : (u8)(a / 3);
    const u8 alphaR = wantR ? a : (u8)(a / 3);
    if (s_haveAL) drawArrow(s_aLm, alphaL);
    if (s_haveAR) drawArrow(MirrorX(s_aRm, s_aRx), alphaR);

    if (s_haveNumN || s_haveNumD) {
        if (!s_numFontReady) {
            DefaultFontInfo(&s_numFont);
            GetSpriteFont(&s_numFont, 0xBEB8, 36, 36); // SPR_PS4_CMN_HELP_NUM36X36
            if (s_numFont.rawfont != nullptr) {
                s_numFontReady = true;
            }
        } else if (s_pageCount > 0) {
            char buf[16];
            auto drawNum = [&](float x, float y, int value) {
                alignas(8) u8 args[0x180] = { 0 };
                DefaultDrawParamsRaw(args);
                SetArgsFont(args, &s_numFont);
                *(u32 *)(args + 0x04) = 0x00FFFFFFu | ((u32)a << 24);
                *(u32 *)(args + 0x20) = 0x1A;
                *(f32 *)(args + 0x30) = x; *(f32 *)(args + 0x34) = y;
                *(f32 *)(args + 0x38) = x; *(f32 *)(args + 0x3C) = y;
                SetArgsResMode(args, 0xe);
                snprintf(buf, sizeof(buf), "%d", value);
                DrawTextFmt(reinterpret_cast<DrawParams *>(args), 0x28, "%s", buf);
            };
            if (s_haveNumN) drawNum(s_numNx, s_numNy, s_shownPage + 1);
            if (s_haveNumD) drawNum(s_numDx, s_numDy, (int)s_pageCount);
        }
    }

    const WinPage* wp = (s_ovrCount == 0 && (s_id == PageDialogOf(nsw) || PageDialogOf(nsw) == -1))
                            ? FindPage(nsw) : nullptr;
    if (wp != nullptr) {
        Spr(wp->ps4, s_imgX, s_imgY, 0x400000, 0x17, a);
        Spr(wp->title, s_titX, s_titY, 0x40000, 0x17, a);
    }
    if (s_ovrCount != 0) {
        const u32 q = (s_ovrPage < s_ovrCount) ? s_ovrPage : 0;
        Spr(s_ovrPs4[q], s_imgX, s_imgY, 0x400000, 0x17, a);
        Spr(s_ovrTitle, s_titX, s_titY, 0x40000, 0x17, a);
    }
    return false;
}

HOOK_DEFINE_TRAMPOLINE(DetectionPlay) {
    static void Callback(void* a1, i32 dialogId) {
        s_obj = a1; s_id = dialogId; s_closing = false;
        Orig(a1, dialogId);
    }
};
HOOK_DEFINE_TRAMPOLINE(DetectionDest) {
    static u64 Callback() {
        s_obj = nullptr; s_id = -1; s_closing = true;
        return Orig();
    }
};

void InstallDetectionOnly() {
    DetectionPlay::InstallAtOffset(0x00720ba0);
    DetectionDest::InstallAtOffset(0x00089b20);
}

void init() {
    GenericDialogPlay::InstallAtOffset(0x00720ba0);
    DestroyDialog::InstallAtOffset(0x00089b20);
    GameDialogDisplay::InstallAtOffset(0x00089a80);

    taskAddition addition;
    addition.display = DialogDisplay;
    addTaskAddition("GENERIC_DIALOG_SWITCH", addition);
}

} // namespace genericDialog
