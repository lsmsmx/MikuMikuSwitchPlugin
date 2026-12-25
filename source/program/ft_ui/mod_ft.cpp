#include "lib.hpp"
#include "diva_ftui.hpp"
#include "menus/menus.hpp"
#include "toml.hpp"
#include <set>
#include <map>
#include <string>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include "Config.hpp"
#include "ModLoader.hpp"
#include "fs.hpp"
#include <nn/os.hpp>
#include "mod_ft.hpp"
#include "logger.hpp"
#include "../overlays/PluginHelpUi.hpp"
#include "overlays/SongQuickJump.hpp"
extern volatile bool g_cfgSubClose;   // defined in menus/customize.cpp (sub-screen panel close)
namespace customize { void CfgSubValuesDraw (); }

namespace pause_menu { bool PauseMenuIsOpen(); }

// 0 = leave every mod_core patch disabled (bisect); 1 = apply them all.
#define MCORE_ENABLE_PATCHES 1

i32 theme;

i32 g_helpWinClass = 0;
i32 g_helpWinVariant = 0;

static bool g_custPreviewMode = false;

using namespace diva_ftui;

// -------------------------------------------------------------------------
// Display-style storage.
// -------------------------------------------------------------------------
static volatile bool s_pauseOpen = false;

static i32  s_themeFallback = 0;
static i32 *s_theme = &s_themeFallback;

i32 GetThemeValue () { return *s_theme; }

bool wantsToSettings = false;
bool use_ps4_gamma = true;

// =========================================================================
// =========================================================================
FUNCTION_PTR (float, GetLayerFrame, 0x0021f750, i32 id, char *layer_name);
FUNCTION_PTR (libcxx_string *, AppendLayerSuffix, 0x007262c0, void *a1, libcxx_string *base_layer_name);
FUNCTION_PTR (void, CtrlLayerReturn, 0x001de2e4);
FUNCTION_PTR (void, CtrlLayerContinue, 0x001ddb9c);

extern void result_stop_layers ();

HOOK_DEFINE_TRAMPOLINE(ChangeSubGameStateHook) {
    static void Callback(State state, SubState subState) {
        customize::charaStopAll ();
        result_stop_layers ();

        if (state == State::MENU_SWITCH) {
            state = State::CS_MENU;
        }

        Orig(state, subState);
    }
};

// Unused: the game's own getter at 0xc95b0 already returns the native
// display-style storage. Keep for reference only -- do NOT install.
HOOK_DEFINE_TRAMPOLINE(GetFtThemeHook) {
    static i32* Callback() { return s_theme; }
};

std::set<std::string> themeStrings = {"result_add_base",
                                      "option_sub_menu_eachsong",
                                      "option_sub_menu_allsong",
                                      "timing",
                                      "option_sub_menu_vibration",
                                      "option_sub_menu_bgm_volume",
                                      "option_sub_menu_button_volume",
                                      "option_sub_menu_se_volume",
                                      "option_sub_menu_back",
                                      "gam_btn_resume",
                                      "gam_btn_timing",
                                      "gam_btn_retry",
                                      "gam_btn_option",
                                      "gam_btn_back",
                                      "gam_btn_back_playlist",
                                      "nswgam_cmnbg_bg",
                                      "nswgam_adv_bg",
                                      "press_a_button",
                                      "footer_01",
                                      "option_top_menu loop",
                                      "fotter01",
                                      "fotter02",
                                      "fotter03",
                                      "fotter04",
                                      "fotter05",
                                      "fotter08",
                                      "fotter09",
                                      "setting_menu_bg_arcade_base_in",
                                      "setting_menu_bg_arcade_base_up",
                                      "setting_menu_bg_arcade_base_down",
                                      "footer_02",
                                      "footer_03",
                                      "nswgam_tshirtsedit_colorselector_bg",
                                      "nswgam_tshirtsedit_keyhelp_bg",
                                      "cmn_win_help",
                                      "btn_close",
                                      "savedata_warning_dialog",
                                      "cmn_win_m",
                                      "cmn_menu_yes",
                                      "cmn_menu_no"};

std::set<std::string> themeStringsDx = {
    "press_a_button",    "nswgam_adv_bg",  "setting_menu_bg_arcade_base_in", "setting_menu_bg_arcade_base_up", "setting_menu_bg_arcade_base_down", "option_top_menu loop", "stat_base_ft",
    "stat_base_down_ft", "stat_base_up_ft"};

void HandleLayer (AetLayer *layer) {
    if (!layer) return;
    if (layer->itemType == AetItemType::AET_ITEM_TYPE_AUDIO) layer->flags &= ~0x8000;
    else if (layer->itemType == AetItemType::AET_ITEM_TYPE_COMPOSITION && layer->item.comp)
        for (u32 i = 0; i != layer->item.comp->layersCount; i++)
            HandleLayer (&layer->item.comp->layers[i]);
}

// ---------------------------------------------------------------------------
// Scene-id remap.
// ---------------------------------------------------------------------------
struct SceneSwap {
    i32 from;
    i32 to;
    const char *layer;
};

static const SceneSwap kSceneSwap[] = {
    { 1308, 1274, nullptr }, // AET_NSWGAM_GAME_MAIN     -> AET_PS4_GAME_MAIN
    { 1313, 1276, nullptr }, // AET_NSWGAM_CMN_MAIN      -> AET_PS4_CMN_MAIN
    { 1301, 1276, nullptr }, // AET_NSWGAM_CMNBG_MAIN    -> AET_PS4_CMN_MAIN
    { 1326, 1276, nullptr }, // AET_NSWGAM_MENUBG_MAIN   -> AET_PS4_CMN_MAIN
    { 1298, 1272, nullptr }, // AET_NSWGAM_MENU_MAIN     -> AET_PS4_MENU_MAIN
    { 1305, 1279, nullptr }, // AET_NSWGAM_RESULT_MAIN   -> AET_PS4_RESULT_MAIN
    { 1314, 1275, nullptr }, // AET_NSWGAM_CUSTOM_MAIN   -> AET_PS4_CUSTOM_MAIN
    { 1315, 1287, nullptr }, // AET_NSWGAM_PLAYLIST_MAIN -> AET_PS4_PLAYLIST_MAIN
    { 1316, 1278, nullptr }, // AET_NSWGAM_GALLERY_MAIN  -> AET_PS4_GALLERY_MAIN
    { 1317, 1277, nullptr }, // AET_NSWGAM_OPTION_MAIN   -> AET_PS4_OPTION_MAIN
    { 1322, 1273, nullptr }, // AET_NSWGAM_ADV_MAIN      -> AET_PS4_ADV_MAIN
    { 1325, 1296, nullptr }, // AET_NSWGAM_STAFF_MAIN    -> AET_PS4_STAFF_MAIN
};

struct ThemeName { const char *base, *ft, *f, *t; };

static const ThemeName kThemeNames[] = {
    { "setting_menu_bg_arrow_up",   "config_arrow_up",   "config_arrow_up",   "config_arrow_up" },
    { "setting_menu_bg_arrow_down", "config_arrow_down", "config_arrow_down", "config_arrow_down" },
    { "custom_sound_se_list",     "sound_list_loop", "sound_list_loop", "sound_list_loop" },
    { "custom_sound_menu_arcade", "sound_custom", "sound_custom", "sound_custom" },
    { "custom_sound_menu_mix",    "sound_custom", "sound_custom", "sound_custom" },
    { "custom_sound_menu_01", "sound_type_01", "sound_type_01", "sound_type_01" },
    { "custom_sound_menu_02", "sound_type_02", "sound_type_02", "sound_type_02" },
    { "custom_sound_menu_03", "sound_type_03", "sound_type_03", "sound_type_03" },
    { "custom_sound_menu_04", "sound_type_04", "sound_type_04", "sound_type_04" },
};

static const char *ThemeLayerName(const char *layerName) {
    if (layerName == nullptr) return layerName;
    for (const ThemeName &n : kThemeNames) {
        if (strcmp(n.base, layerName) != 0) continue;
        if (GetThemeValue() == 1) return n.f;
        if (GetThemeValue() == 2) return n.t;
        return n.ft;
    }
    return layerName;
}

const char *ThemeLayerNameForPlay(const char *layerName) {
    return ThemeLayerName(layerName);
}

static const char *kKeepNsw[] = { "pause_win_01", "fade_black", "pv_info_song" };

static i32 RemapSceneId(i32 sceneId, const char *layerName) {
    if (layerName != nullptr) {
        for (const char *keep : kKeepNsw)
            if (strcmp(keep, layerName) == 0) return sceneId;
    }
    for (const SceneSwap &s : kSceneSwap) {
        if (s.from != sceneId) continue;
        if (s.layer != nullptr && (layerName == nullptr || strcmp(s.layer, layerName) != 0)) continue;
        return s.to;
    }
    return sceneId;
}

HOOK_DEFINE_TRAMPOLINE(HudAetSceneHook) {
    static u64 Callback(u64 a1, u64 args, u64 a3) {
        if (args != 0) {
            i32 *sceneId = reinterpret_cast<i32 *>(args);
            for (const SceneSwap &s : kSceneSwap) {
                if (s.layer == nullptr && s.from == *sceneId) {
                    *sceneId = s.to;
                    break;
                }
            }
        }
        return Orig(a1, args, a3);
    }
};

static void SyncConfigTheme () {
    i32 game = GetThemeValue();
    i32 mod  = (game == 1 || game == 2) ? game : 0;   // game 3 = FT = our 0
    if (mod != Config::ftTheme) {
        Config::ftTheme = mod;
        Config::save();
    }
}

static bool SyncThemeLoop (u64 task) {
    (void)task;
    SyncConfigTheme();
    {
        const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        using GetGpiFn = u8 *(*)();
        u8 *gpi = ((GetGpiFn)(base + 0x000c6330))();
        if (gpi != nullptr) {
            const i32 pvId = *(volatile i32 *)(gpi + 4);
            if (!(pvId >= 700 && pvId <= 709)) *(volatile i32 *)(gpi + 0x28) = 5;
        }
    }
    return false;
}

HOOK_DEFINE_INLINE(CreateAetLayerDataExSceneHook) {
    static void Callback(exl::hook::nx64::InlineCtx *ctx) {
        if ((i32)ctx->X[1] == 1313) ctx->X[1] = 1276;

        const char *name = (const char *)ctx->X[2];
        if (name != nullptr && strcmp(name, "loading_bg") == 0) {
            static const char *kBgName[] = { "bg_ft", "bg_f", "bg_t" };
            i32 t = GetThemeValue();
            if (t < 0 || t > 2) t = 0;
            name = kBgName[t];
            ctx->X[2] = (u64)name;

            SyncConfigTheme();
        }

        if (name != nullptr && strncmp(name, "bg_", 3) == 0) {
            static const char kNoMarker = '\0';
            ctx->X[4] = (u64)&kNoMarker; // start marker
            ctx->X[5] = (u64)&kNoMarker; // end marker
            ctx->X[6] = (u64)&kNoMarker; // loop marker
        }
    }
};

static u8 s_advBgStyle = 0xFF;
static u8 s_advPressStyle = 0xFF;

static AetLayerArgs s_custBgArgs;
static i32  s_custBgId   = 0;
static bool s_custBgBusy = false;

static bool IsCustomizeRowName (const char *n) {
    if (strncmp (n, "mdl_plate_", 10) == 0) return true;
    if (strncmp (n, "item_plate_", 11) == 0) return true;
    if (strncmp (n, "choice_plate_", 13) == 0) return true;
    if (strncmp (n, "menu_plate_", 11) != 0) return false;
    const char *s = n + 11;
    return strncmp (s, "mdl", 3) == 0 || strncmp (s, "hair", 4) == 0
        || strncmp (s, "item", 4) == 0 || strncmp (s, "sound", 5) == 0
        || strncmp (s, "setting", 7) == 0;
}

HOOK_DEFINE_TRAMPOLINE(CreateAetLayerDataSceneHook) {
    static void *Callback(AetLayerArgs *args, i32 sceneId, const char *layerName, i32 priority, AetAction action) {
        if (s_custBgBusy) return Orig(args, sceneId, layerName, priority, action);
        {
            i32 game = GetThemeValue();
            if ((game == 1 || game == 2) && game != Config::ftTheme) {
                Config::ftTheme = game;
                Config::save();
            }
        }

        const char *name = layerName;
        AetAction act = action;

        if (name != nullptr && sceneId == 0x4FB) {
            static const struct { const char *nsw, *ps4; } kFoot[] = {
                { "fotter01", "menu_footer"     },
                { "fotter02", "mdl01_footer"    },
                { "fotter03", "hair01_footer"   },
                { "fotter04", "item01_footer"   },
                { "fotter05", "sound_footer"    },
                { "fotter06", "game01_footer"   },
                { "fotter07", "config02_footer" },
                { "fotter08", "config03_footer" },
            };
            const bool reqFotter02 = (strcmp (name, "fotter02") == 0);
            for (const auto &f : kFoot) {
                if (strcmp(name, f.nsw) == 0) { name = f.ps4; break; }
            }
            if (reqFotter02 && g_custPreviewMode) {
                name = "mdl03_footer";
            }

            if (strncmp(name, "sub_base_bg", 11) == 0) {
                const char *d = name + 11;
                if (d[0] >= '0' && d[0] <= '9' && d[1] >= '0' && d[1] <= '9' && d[2] == 0) {
                    int n = (d[0] - '0') * 10 + (d[1] - '0');
                    if (n >= 4) {
                        static const char *const kPanel[3] = { "sub_base_bg01", "sub_base_bg02", "sub_base_bg03" };
                        name = kPanel[(n - 4) % 3];
                    }
                }
            }
        }

        if (name != nullptr) {
            if (strcmp(name, "item_plate_head") == 0) {
                name = "item_plate_zujo";
            }

            if (strcmp(name, "top_menu_list_in") == 0) {
                name = "menu_list_in";
            } else if (strcmp(name, "top_menu_list_loop") == 0) {
                name = "menu_list_loop";
            }

            if (strncmp(name, "setting_menu", 12) == 0 ||
                strncmp(name, "sound_menu_bg", 13) == 0 ||
                strncmp(name, "custom_sound", 12) == 0 ||
                strncmp(name, "sound_list",   10) == 0 ||
                strcmp (name, "mode_select") == 0 ||
                strcmp (name, "menu_plate_arcade") == 0 ||
                strcmp (name, "menu_plate_mix") == 0) {
                const char *themed = ThemeLayerName(name);
                if (themed != name) {
                    name = themed;
                }
            }
        }

        if (sceneId == 0x4FB && name != nullptr &&
            (strcmp (name, "choice_list_mdl_base_sel")  == 0 ||
             strcmp (name, "choice_list_mdl_base")      == 0 ||
             strcmp (name, "choice_list_itm_base_sel")  == 0 ||
             strcmp (name, "choice_list_itm_base")      == 0 ||
             strcmp (name, "choice_list_hair_base_sel") == 0 ||
             strcmp (name, "choice_list_hair_base")     == 0)) {
            const bool selRow = (strstr (name, "_sel") != nullptr);
            priority = 4;
            name = selRow ? "choice_list_base_sel_etc" : "choice_list_base_etc";
        }

        if (name != nullptr &&
            (strcmp(name, "cmn_win_g") == 0 || strcmp(name, "cmn_win_p") == 0 ||
             strcmp(name, "cmn_win_s") == 0 || strcmp(name, "cmn_win_m") == 0 ||
             strcmp(name, "cmn_win_sm") == 0 || strcmp(name, "cmn_win_mm") == 0)) {
            name = "help_win_m_next";
            g_helpWinClass = 1;
        }

        if (name != nullptr) {
            static const char *kWinBase[5] = { "help_win_l_next", "help_win_l_back",
                                               "help_win_m_next", "help_win_m_back", "help_win_s" };
            static const char *kStyleSfx[3] = { "ft", "f", "t" };
            for (int i = 0; i < 5; i++) {
                if (strcmp(name, kWinBase[i]) != 0) continue;
                g_helpWinVariant = i;
                i32 t = (Config::ftTheme >= 0) ? Config::ftTheme : GetThemeValue();
                if (t < 0 || t > 2) t = 0;
                static char themed[32];
                snprintf(themed, sizeof(themed), "%s_%s", name, kStyleSfx[t]);
                if (strncmp(kWinBase[i], "help_win_m_", 11) == 0) g_helpWinClass = 1;
                else if (strcmp(kWinBase[i], "help_win_s") == 0) g_helpWinClass = 2;
                else g_helpWinClass = 0;
                name = themed;
                break;
            }
        }

        if (name != nullptr && strcmp(name, "pv_info2") == 0) {
            name = "ss_info";
        }

        if (name != nullptr) {
            static const char *kStyle[3] = { "ft", "f", "t" };
            i32 t = (Config::ftTheme >= 0) ? Config::ftTheme : GetThemeValue();
            if (t < 0 || t > 2) t = 0;

            if (strcmp(name, "nswgam_adv_bg") == 0) {
                static char bg[24];
                snprintf(bg, sizeof(bg), "adv_bg_%s__f", kStyle[t]);
                name = bg;
                act = AetAction::IN_LOOP;
                s_advBgStyle = (u8)t;
            } else if (sceneId == 1273 && strcmp(name, "press_a_button") == 0) {
                static char press[24];
                snprintf(press, sizeof(press), "adv_txt_press_%s", kStyle[t]);
                name = press;
                s_advPressStyle = (u8)t;
            }
        }

        if (sceneId == 0x4FB && name != nullptr && IsCustomizeRowName (name)) {
            if (act == AetAction::IN_ONCE)   act = AetAction::OUT_ONCE;
            else if (act == AetAction::LOOP) act = AetAction::IN_LOOP;
            if (act == AetAction::NONE && strncmp (name, "choice_plate_", 13) == 0) {
                return Orig (args, sceneId, name, priority, AetAction::OUT_ONCE);
            }
        }

        if (sceneId == 0x4FB && name != nullptr &&
            strncmp(name, "sub_base_0", 10) == 0 &&
            name[10] >= '1' && name[10] <= '4' && name[11] == 0) {
            customize::CfgSubValuesDraw ();
        }
        if (sceneId == 0x4FB && name != nullptr &&
            strncmp(name, "sub_base_bg", 11) == 0 && (int)act == 4) {
            g_cfgSubClose = true;
        }

        if (name != nullptr && strncmp (name, "choice_list_recommend", 21) == 0) {
            priority = 13;
        }

        return Orig(args, sceneId, name, priority, act);
    }
};

HOOK_DEFINE_TRAMPOLINE(ModulePreviewInitHook) {
    static void Callback(void* a1, u64 a2, u64 a3, u64 a4,
                         u64 a5, u64 a6, u64 a7, u64 a8) {
        g_custPreviewMode = true;
        Orig(a1, a2, a3, a4, a5, a6, a7, a8);
    }
};
HOOK_DEFINE_TRAMPOLINE(ModuleScreenInitHook) {
    static void Callback(void* a1, u64 a2, u64 a3, u64 a4,
                         u64 a5, u64 a6, u64 a7, u64 a8) {
        g_custPreviewMode = false;
        Orig(a1, a2, a3, a4, a5, a6, a7, a8);
    }
};

static bool AdvStyleLoop(u64 task) {
    if (!task) return false;
    i32 t = GetThemeValue();
    if (t < 0 || t > 2) t = 0;

    static const char *kStyle[3] = { "ft", "f", "t" };
    using StopLayer = void (*)(i32);
    StopLayer stopLayer = (StopLayer)(exl::util::GetMainModuleInfo().m_Total.m_Start + 0x21fa90);

    if (s_advBgStyle != 0xFF && t != (i32)s_advBgStyle) {
        i32 *id = (i32 *)((u8 *)task + 0x9C);
        if (*id != 0) {
            char name[24];
            snprintf(name, sizeof(name), "adv_bg_%s__f", kStyle[t]);
            stopLayer(*id);
            *id = 0;
            AetLayerArgs args;
            args.create(1273, name, 1, AetAction::IN_LOOP);
            args.play(id);
        }
        s_advBgStyle = (u8)t;
    }

    if (s_advPressStyle != 0xFF && t != (i32)s_advPressStyle) {
        i32 *id = (i32 *)((u8 *)task + 0xA0);
        if (*id != 0) {
            char name[24];
            snprintf(name, sizeof(name), "adv_txt_press_%s", kStyle[t]);
            stopLayer(*id);
            *id = 0;
            AetLayerArgs args;
            args.create(1273, name, 1, AetAction::IN_LOOP);
            args.play(id);
        }
        s_advPressStyle = (u8)t;
    }

    return false;
}

HOOK_DEFINE_TRAMPOLINE(LoadAetFrameHHook) {
    static void Callback(void *data, i32 aetSceneId, const char *layerName, AetAction action, i32 layer, char *a6, float frame) {
        if (layerName == 0) return Orig(data, aetSceneId, layerName, action, layer, a6, frame);

        const i32 mappedScene = RemapSceneId(aetSceneId, layerName);

        if (GetThemeValue() == 3) {
            for (const auto &str : themeStringsDx) {
                if (strcmp (str.c_str (), layerName) == 0) {
                    const char *themeStr = diva_ftui::appendThemeDx (layerName);
                    return Orig(data, mappedScene, themeStr ? themeStr : layerName, action, layer, a6, frame);
                }
            }
        }

        for (const auto &str : themeStrings) {
            if (strcmp (str.c_str (), layerName) == 0) {
                const char *themeStr = diva_ftui::appendTheme (layerName);
                return Orig(data, mappedScene, themeStr ? themeStr : layerName, action, layer, a6, frame);
            }
        }

        Orig(data, mappedScene, layerName, action, layer, a6, frame);
    }
};

HOOK_DEFINE_TRAMPOLINE(PlayAetLayerHHook) {
    static i32* Callback(diva_ftui::AetLayerArgs *args, i32 id) {
        if (id != 0 && aets) {
            auto aet = aets->find (id);
            if (aet != aets->end()) {
                auto comp = aet->second.comp;
                if (comp)
                    for (u32 i = 0; i != comp->layersCount; i++)
                        HandleLayer (&comp->layers[i]);
            }
        }

        if (args == 0 || args->layerName == 0 || (u64)args->layerName == (u64)(i64)-1) return Orig(args, id);

        if (GetThemeValue() == 3 && themeStringsDx.find (std::string (args->layerName)) != themeStringsDx.end ()) {
            if (strcmp (args->layerName, "stat_base_ft") == 0) args->layerName = (char*)"stat_base_dx";
            else if (strcmp (args->layerName, "stat_base_up_ft") == 0) args->layerName = (char*)"stat_base_up_dx";
            else if (strcmp (args->layerName, "stat_base_down_ft") == 0) args->layerName = (char*)"stat_base_down_dx";
            else if (char *t = diva_ftui::appendThemeDx (args->layerName)) args->layerName = t;
        } else if (themeStrings.find (std::string (args->layerName)) != themeStrings.end ()) {
            if (strcmp (args->layerName, "gam_btn_retry") == 0 && diva_ftui::IsSurvival ()) {
                args->StartMarker = diva_ftui::string ("st_sp_02");
                args->EndMarker   = diva_ftui::string ("ed_sp_02");
            }
            if (char *t = diva_ftui::appendTheme (args->layerName)) args->layerName = t;
        }

        return Orig(args, id);
    }
};

HOOK_DEFINE_TRAMPOLINE(OpenNpCommerceHook) { static u64 Callback() { return 0; } };
HOOK_DEFINE_TRAMPOLINE(OpenCreditsHook)    { static u64 Callback() { return 0; } };

static i32 s_pvInfoLayerId = 0;
static volatile i32 s_pauseLayerId = 0;

static const bool kPvPlaySideRowFx = false;

void PvAetPlayPre(void* a) {
    if (!kPvPlaySideRowFx) return;
    auto *args = reinterpret_cast<diva_ftui::AetLayerArgs *>(a);
    if (args == nullptr || args->sceneId != 0x4FB) return;
    if (args->layerName != nullptr &&
        strncmp(args->layerName, "choice_list_recommend", 21) == 0) {
        args->priority = 13;
    }
    if (args->layerName != nullptr &&
        (strncmp(args->layerName, "choice_list_mdl_base", 20) == 0 ||
         strncmp(args->layerName, "choice_list_itm_base", 20) == 0 ||
         strncmp(args->layerName, "choice_list_hair_base", 21) == 0 ||
         strncmp(args->layerName, "choice_list_base",     16) == 0)) {
        bool sel = strstr(args->layerName, "_sel") != nullptr;
        const char *p4 = nullptr;
        if (strncmp (args->layerName, "choice_list_mdl_base_sel", 24) == 0) p4 = "choice_list_base_sel_etc";
        else if (strncmp (args->layerName, "choice_list_mdl_base", 20)  == 0) p4 = "choice_list_base_etc";
        else if (strncmp (args->layerName, "choice_list_itm_base_sel", 24) == 0) p4 = "choice_list_base_sel_etc";
        else if (strncmp (args->layerName, "choice_list_itm_base", 20)  == 0) p4 = "choice_list_base_etc";
        if (p4 != nullptr) args->layerName = (char *) p4;
        args->priority = sel ? 14 : 4;
    }
}

void PvAetPlayPost(void* a, i32 r) {
    auto *args = reinterpret_cast<diva_ftui::AetLayerArgs *>(a);
    if (args != nullptr && args->layerName != nullptr) {
        const char *n = args->layerName;
        if (strcmp(n, "pv_info") == 0 && r != 0) {
            if (r != s_pvInfoLayerId) {
                s_pvInfoLayerId = r;
            }
        }
        if (strncmp(n, "gam_add_main_base", 17) == 0 && r != 0)
            s_pauseLayerId = r;
    }
}

// -------------------------------------------------------------------------
// The playlist-watch plate's text.
// -------------------------------------------------------------------------
inline FUNCTION_PTR(void, SetArgsResMode, 0x002199a0, void *args, i32 mode);
inline FUNCTION_PTR(bool, AetIsPlaying, 0x00220010, i32 id);
inline FUNCTION_PTR(u8 *, GetPvGameStateObj, 0x00216f90);

inline FUNCTION_PTR(void, SetArgsFont, 0x00219800, void *args, void *font);
inline FUNCTION_PTR(void, DefaultFontInfo, 0x00219340, void *font);
inline FUNCTION_PTR(void *, DefaultDrawParamsRaw, 0x002197a0, void *args);

struct PlateNode {
    bool valid = false;
    f32  x = 0.0f, y = 0.0f, size = 0.0f;
    u32  color = 0xFFFFFFFF;
};

static bool s_plateDrawing = false;

static void RunPlateText(const PlateNode &node, diva_ftui::FontInfo *font, u32 flags,
                         const char *text) {
    if (!node.valid || node.size <= 0.0f || font == nullptr || text == nullptr) return;
    alignas(8) u8 args[0x180] = {0};
    DefaultDrawParamsRaw(args);
    SetArgsFont(args, font);
    *(u32 *)(args + 0x04) = node.color;
    *(u32 *)(args + 0x20) = 0x19;
    *(f32 *)(args + 0x30) = node.x;
    *(f32 *)(args + 0x34) = node.y;
    *(f32 *)(args + 0x38) = node.x;
    *(f32 *)(args + 0x3C) = node.y;
    SetArgsResMode(args, 0xe);
    s_plateDrawing = true;
    diva_ftui::DrawTextFmt(reinterpret_cast<diva_ftui::DrawParams *>(args), flags, "%s", text);
    s_plateDrawing = false;
}

static constexpr f32 kPlateTitleX    = 162.0f;
static constexpr f32 kPlateLift      = 20.0f;
static constexpr f32 kPlateTitleY    = 1053.0f - kPlateLift;
static constexpr f32 kPlateTitleSize = 28.0f;
static constexpr f32 kPlateCharW      = 0.55f;
static constexpr f32 kPlateTitleMaxW  = 460.0f;
static constexpr f32 kPlateTitleMinX  = 0.55f;

static volatile int s_watchTicks = 0;
static f32 s_textAlpha = 0.0f;
static u64 s_watchObj = 0;

static PlateNode s_titleNode = { true, 162.0f, 1053.0f, 28.0f, 0xFFFFFFFF };
static PlateNode s_numA      = { true, 162.0f, 1053.0f, 28.0f, 0xFFFFFFFF };
static PlateNode s_numB      = { true, 162.0f, 1053.0f, 28.0f, 0xFFFFFFFF };
static i32 s_nodeLayer = -1;

static void CachePlateNodes(i32 layer) {
    if (s_nodeLayer == layer) return;
    if (!AetIsPlaying(layer)) return;
    s_nodeLayer = layer;
    diva_ftui::AetComposition comp;
    diva_ftui::GetComposition(&comp, layer);
    auto fill = [&comp](const char *name, PlateNode &out) {
        auto it = comp.find(std::string(name));
        if (it == comp.end()) return;
        const u8 *p = reinterpret_cast<const u8 *>(&it->second);
        out.x = it->second.position.x;
        out.y = it->second.position.y;
        out.size = it->second.height * *reinterpret_cast<const f32 *>(p + 0x14);
        out.color = *reinterpret_cast<const u32 *>(p + 0x64);
        out.valid = true;
    };
    fill("p_pv_song_lc", s_titleNode);
    fill("p_pv_num01_c", s_numA);
    fill("p_pv_num02_c", s_numB);
}

inline FUNCTION_PTR(void, RealStopAetProbe, 0x0021fab0, i32 *id);

static u64 s_playlistObj = 0;

HOOK_DEFINE_INLINE(PlaylistWatchObjHook) {
    static void Callback(exl::hook::nx64::InlineCtx *ctx) {
        if (ctx->X[19] != 0) s_playlistObj = ctx->X[19];
    }
};

// --- Helper: safe libc++ string view (64-bit: cap@+0, size@+8, data@+16) ---
static bool ReadLibcxxString(const u8 *sp, const char **outData, u64 *outLen) {
    if (!sp || !outData || !outLen) return false;
    if (sp[0] & 1) {
        const char *p = reinterpret_cast<const char *>(*(volatile u64 *)(sp + 0x10));
        const u64   l = *(volatile u64 *)(sp + 0x08);
        if (!p) return false;
        *outData = p;
        *outLen  = l;
        return true;
    }
    *outData = reinterpret_cast<const char *>(sp + 1);
    *outLen  = sp[0] >> 1;
    return true;
}

static inline u8 *GetGpiPtr();

static bool PvNameIsTutorial(u64 obj) {
    if (obj == 0) return false;
    u64 inner = *(volatile u64 *)obj;
    if (inner == 0) return false;
    u64 entry = *(volatile u64 *)(inner + 0x2d080);
    if (entry == 0) return false;
    const char *s = nullptr;
    u64 len = 0;
    if (!ReadLibcxxString(reinterpret_cast<const u8 *>(entry + 0x180), &s, &len)) return false;
    return len >= 3 && s[0] == '7' && s[1] == '0' && s[2] == '0';
}

// File-backed melody preset (engine value 4..8).
i32 s_btnVal = -1;
static constexpr int kBtnCfgIdx = 18;
static constexpr const char *kBtnValPath       = "ExlSD:/MikuMikuSwitchPlugin/Save/btn_style.bin";
static constexpr const char *kBtnValPathLegacy = "ExlSD:/MikuMikuSwitchPlugin/Save/btn_style.cfg";
static i32 s_btnValDisk = -2;

static u8 *BtnCfg() {
    const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    using GetSaveFn = void *(*)();
    using GetCfgFn  = void *(*)(void *, i32, i32);
    void *save = ((GetSaveFn)(base + 0xC9590))();
    if (save == nullptr) return nullptr;
    return (u8 *)((GetCfgFn)(base + 0xC91A0))(save, 0, 1);
}

static void StoreBtnVal(i32 v) {
    if (v == s_btnValDisk) return;
    char b[8]; int n = 0; i32 t = v;
    if (t < 0) { b[n++] = '-'; t = -t; }
    char d[8]; int m = 0;
    do { d[m++] = (char)('0' + (t % 10)); t /= 10; } while (t != 0);
    while (m > 0) b[n++] = d[--m];
    nn::fs::CreateDirectory("ExlSD:/MikuMikuSwitchPlugin/Save");
    nn::fs::DeleteFile(kBtnValPath);
    if (R_FAILED(nn::fs::CreateFile(kBtnValPath, (u64)n))) return;
    nn::fs::FileHandle h;
    if (R_SUCCEEDED(nn::fs::OpenFile(&h, kBtnValPath, nn::fs::OpenMode_Write))) {
        Result rc = nn::fs::WriteFile(h, 0, b, (u64)n, nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush));
        nn::fs::CloseFile(h);
        if (R_SUCCEEDED(rc)) s_btnValDisk = v;
    }
}

static i32 ReadBtnValPath(const char *path) {
    nn::fs::FileHandle h;
    if (R_FAILED(nn::fs::OpenFile(&h, path, nn::fs::OpenMode_Read))) return -1;
    i64 size = 0;
    if (R_FAILED(nn::fs::GetFileSize(&size, h)) || size <= 0 || size > 7) {
        nn::fs::CloseFile(h);
        return -1;
    }
    char b[8] = { 0 };
    Result rc = nn::fs::ReadFile(h, 0, b, (u64)size);
    nn::fs::CloseFile(h);
    if (R_FAILED(rc)) return -1;
    i32 v = 0;
    for (int i = 0; i < (int)size; i++) {
        if (b[i] < '0' || b[i] > '9') return -1;
        v = v * 10 + (b[i] - '0');
    }
    return v;
}

static i32 ReadBtnVal() {
    i32 v = ReadBtnValPath(kBtnValPath);
    if (v >= 4 && v <= 8) return v;
    v = ReadBtnValPath(kBtnValPathLegacy);
    if (v >= 4 && v <= 8) {
        StoreBtnVal(v);
        nn::fs::DeleteFile(kBtnValPathLegacy);
    }
    return v;
}

static void SaveBtnVal(i32 v) {
    s_btnVal = v;
    StoreBtnVal(v);
}

static void LoadBtnVal() {
    if (s_btnVal >= 4 && s_btnVal <= 8) return;
    i32 v = ReadBtnVal();
    if (v >= 4 && v <= 8) {
        s_btnVal = v;
        s_btnValDisk = v;
        return;
    }
    u8 *cfg = BtnCfg();
    if (cfg != nullptr) {
        i32 legacy = cfg[0x18 + kBtnCfgIdx];
        if (legacy >= 0 && legacy <= 3) legacy += 4;
        else if (legacy > 8) legacy = 4;
        if (legacy >= 4 && legacy <= 8) v = legacy;
    }
    if (v < 4 || v > 8) {
        u8 *gpi = GetGpiPtr();
        const i32 g = (gpi != nullptr) ? *(volatile i32 *)(gpi + 0x28) : 4;
        v = (g >= 4 && g <= 8) ? g : 4;
    }
    s_btnVal = v;
    StoreBtnVal(v);
}

static const bool kNormalizeBtnCfg = true;
void NormalizeBtnCfg() {
    if (!kNormalizeBtnCfg) return;
    static constexpr u8 kFaceCfg[4] = { 2, 0, 3, 1 };
    u8 *cfg = BtnCfg();
    if (cfg == nullptr) return;
    for (int i = 0; i < 4; i++) {
        u8 &v = cfg[0x18 + kFaceCfg[i]];
        if (v > 0x12) v = (u8)i;
    }
}

static void ReapplyBtnVal() {
    if (s_btnVal < 4 || s_btnVal > 8) return;
    u8 *gpi = GetGpiPtr();
    if (gpi != nullptr) *(volatile i32 *)(gpi + 0x28) = s_btnVal;
}

void SyncBtnStyleToGpi() {
    if (s_btnVal < 4 || s_btnVal > 8) LoadBtnVal();
    if (s_btnVal < 4 || s_btnVal > 8) return;
    u8 *gpi = GetGpiPtr();
    if (gpi != nullptr) *(volatile i32 *)(gpi + 0x28) = s_btnVal;
}

HOOK_DEFINE_TRAMPOLINE(TutBtnSetRemapHook) {
    static u64 Callback(u64 obj) {
        const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        using GetInfoFn = u8 *(*)();
        u8 *info = ((GetInfoFn)(base + 0x1c6530))();
        const i32 pvId = (info != nullptr) ? *(volatile i32 *)(info + 0xC) : -1;
        const bool tut = (pvId >= 700 && pvId <= 709) || PvNameIsTutorial(obj);
        if (info == nullptr || !tut) return Orig(obj);

        u8 *gpi = GetGpiPtr();
        i32 dv = (s_btnVal >= 4 && s_btnVal <= 8) ? s_btnVal
               : ((gpi != nullptr) ? *(volatile i32 *)(gpi + 0x28) : 4);
        if (dv < 4 || dv > 8) dv = 4;
        const i32 raw = info[0x28];
        const i32 mapped = (dv == 4) ? 0 : dv - 4;
        info[0x28] = (u8)mapped;
        const u64 r = Orig(obj);
        info[0x28] = (u8)raw;
        return r;
    }
};

static inline u8 *GetGpiPtr() {
    const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    using GetGpiFn = u8 *(*)();
    return ((GetGpiFn)(base + 0x000c6330))();
}

HOOK_DEFINE_TRAMPOLINE(BtnStyleCycleHook) {
    static void Callback(u64 self, i32 dir) {
        if (self != 0) {
            const i32 mode = *(volatile i32 *)(self + 0x18);
            const u64 vec = *(volatile u64 *)(self + (mode ? 0x38 : 0x20));
            const i32 cur = *(volatile i32 *)(self + 0x68);
            const u32 rowType = (vec != 0 && cur >= 0 && cur < 0x400)
                              ? *(volatile u32 *)(vec + (i64)cur * 4) : 0xFFFFFFFFu;
            if (rowType == 5) {
                static u64 last = 0;
                const u64 now = nn::os::GetSystemTick().GetInt64Value();
                if (last != 0 && now - last < 1000000) return;
                last = now;
            }
        }
        u8 *gpi = GetGpiPtr();
        const i32 before = (gpi != nullptr) ? *(volatile i32 *)(gpi + 0x28) : -1;
        Orig(self, dir);
        if (gpi == nullptr || before < 0) return;
        const i32 after = *(volatile i32 *)(gpi + 0x28);
        if (after == before) return;
        i32 v = after;
        if (after < 4 || after > 8) {
            if (after == 0 && before == 8)      v = 4;
            else if (after == 3 && before == 4) v = 8;
            else                                v = (before >= 4 && before <= 8) ? before : 4;
        }
        *(volatile i32 *)(gpi + 0x28) = v;
        SaveBtnVal(v);
    }
};

HOOK_DEFINE_TRAMPOLINE(SettingsApplyBtnFixHook) {
    static void Callback(u64 self) {
        Orig(self);
        u8 *gpi = GetGpiPtr();
        if (gpi == nullptr) return;
        if (s_btnVal < 4 || s_btnVal > 8) LoadBtnVal();
        const i32 v = *(volatile i32 *)(gpi + 0x28);
        if (s_btnVal < 4 || s_btnVal > 8) s_btnVal = (v >= 4 && v <= 8) ? v : 4;
        *(volatile i32 *)(gpi + 0x28) = s_btnVal;
    }
};

namespace customize { void OnButtonConfigPass(u64 self); }

static inline i32 ButtonCfgDrawPreset(i32 v) {
    if (v >= 5 && v <= 7) return v + 1;
    if (v == 8) return 4;
    if (v == 4) return 5;
    return v;
}

HOOK_DEFINE_TRAMPOLINE(CfgPreviewHookA) {       // 0x743a30
    static void Callback(u64 self) {
        LoadBtnVal();
        u8 *gpi = GetGpiPtr();
        const bool drawShift = (gpi != nullptr && s_btnVal >= 4 && s_btnVal <= 8);
        if (drawShift) *(volatile i32 *)(gpi + 0x28) = ButtonCfgDrawPreset(s_btnVal);
        static u64 normObj = 0;
        if (self != 0 && self != normObj) { normObj = self; NormalizeBtnCfg(); }
        Orig(self);
        if (drawShift) *(volatile i32 *)(gpi + 0x28) = s_btnVal;
        customize::OnButtonConfigPass(self);
    }
};

HOOK_DEFINE_TRAMPOLINE(CfgPreviewHookB) {       // 0x7440f0
    static void Callback(u64 self) {
        u8 *gpi = GetGpiPtr();
        const bool shift = (gpi != nullptr && s_btnVal >= 4 && s_btnVal <= 8);
        if (shift) *(volatile i32 *)(gpi + 0x28) = ButtonCfgDrawPreset(s_btnVal);
        Orig(self);
        if (shift) *(volatile i32 *)(gpi + 0x28) = s_btnVal;
    }
};

static inline i32 RowOf(i32 v) {
    if (v < 4 || v > 8) v = 4;
    return (v == 4) ? 5 : (v - 4);
}
static constexpr i32 kSongIconStyle = 5;

int BtnStyleDisplayIdx() {
    if (s_btnVal < 4 || s_btnVal > 8) LoadBtnVal();
    if (s_btnVal < 4 || s_btnVal > 8) return -1;
    return RowOf(s_btnVal) - 1;
}

static bool SvEquals(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}

static void LogSetName(const char *tag, u64 sv) {
    (void)tag;
    if (sv == 0) return;
    const char *s = (const char *)*(volatile u64 *)sv;
    u64 end = *(volatile u64 *)(sv + 8);
    if (s == nullptr || end <= (u64)s) return;
    u64 len = end - (u64)s;
    if (len == 0 || len > 60) return;
    char buf[64];
    for (u64 i = 0; i < len; i++) {
        const char c = s[i];
        if (c < 0x20 || c > 0x7E) return;
        buf[i] = c;
    }
    buf[len] = 0;
    bool gamPv = false;
    // Fixed over-read: accessing buf[i..i+5] requires i + 6 <= len.
    for (u64 i = 0; i + 6 <= len; i++)
        if (buf[i] == 'G' && buf[i + 1] == 'A' && buf[i + 2] == 'M' && buf[i + 3] == '_' &&
            buf[i + 4] == 'P' && buf[i + 5] == 'V') { gamPv = true; break; }
    if (!gamPv) return;
    static char seen[64][64]; static int n = 0;
    for (int i = 0; i < n; i++) if (SvEquals(seen[i], buf)) return;
    if (n >= 64) return;
    int k = 0; for (; buf[k] != 0 && k < 63; k++) seen[n][k] = buf[k];
    seen[n][k] = 0; n++;
}

HOOK_DEFINE_TRAMPOLINE(SprSetNameProbeHook) {
    static u64 Callback(u64 db, u64 sv) { LogSetName("[SNM] ", sv); return Orig(db, sv); }
};
HOOK_DEFINE_TRAMPOLINE(AetSetNameProbeHook) {
    static u64 Callback(u64 db, u64 sv) { LogSetName("[ANM] ", sv); return Orig(db, sv); }
};

static inline u64 GetPlayObj() {
    const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    return *(volatile u64 *)(base + 0xCDF5C0);
}

static void LogOneStr(const char *tag, u64 p) {
    (void)tag;
    if (p == 0) return;
    const char *s = nullptr; u64 len = 0;
    if (!ReadLibcxxString(reinterpret_cast<const u8 *>(p), &s, &len)) return;
    if (len > 40) len = 40;
    char buf[44];
    u64 i = 0;
    for (; i < len; i++) { const char c = s[i]; buf[i] = (c >= 0x20 && c <= 0x7E) ? c : '?'; }
    buf[i] = 0;
}

HOOK_DEFINE_TRAMPOLINE(PvInitStyleProbeHook) {   // 0x1aca70
    static void Callback(u64 self) {
        if (s_btnVal < 4 || s_btnVal > 8) LoadBtnVal();
        Orig(self);
        if (self != 0) *(volatile i32 *)(self + 32) = kSongIconStyle;
    }
};

static void LogStrPtr(const char *tag, u64 p) {
    (void)tag;
    if (p == 0) return;
    const char *c = nullptr; u64 len = 0;
    if (!ReadLibcxxString(reinterpret_cast<const u8 *>(p), &c, &len)) return;
    if (len > 24) len = 24;
    char buf[28]; u64 i = 0;
    for (; i < len; i++) { const char ch = c[i]; buf[i] = (ch >= 0x20 && ch <= 0x7E) ? ch : '?'; }
    buf[i] = 0;
}

static inline int NoteColumn(i32 t) {
    if (t >= 0x12 && t <= 0x15) return t - 0x12;
    return t & 3;
}

HOOK_DEFINE_TRAMPOLINE(NoteIconSlotHook) {       // 0x1b3150
    static u64 Callback(u64 a1, u64 a2, u64 a3, u64 a4) {
        u64 obj = GetPlayObj();
        u8 *gpi = GetGpiPtr();
        if (obj == 0 || gpi == nullptr) return Orig(a1, a2, a3, a4);
        const i32 saved = (s_btnVal >= 4 && s_btnVal <= 8) ? s_btnVal : *(volatile i32 *)(gpi + 0x28);
        const i32 row = RowOf(saved);
        *(volatile i32 *)(gpi + 0x28) = row;

        i32 style = 4;
        if (a1 != 0 && row >= 1 && row <= 9) {
            const i32 t = *(volatile i32 *)(a1 + 20);
            if ((t >= 0 && t <= 7) || (t >= 0x12 && t <= 0x15)) {
                const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
                const u64 *rowp = (const u64 *)(base + 0xCA4F20 + (u64)(row - 1) * 32);
                if (rowp[NoteColumn(t)] != 0) style = kSongIconStyle;
            }
        }
        *(volatile i32 *)(obj + 32) = style;

        const u64 r = Orig(a1, a2, a3, a4);
        *(volatile i32 *)(gpi + 0x28) = saved;
        return r;
    }
};

static volatile int s_inBonusPlate = 0;
HOOK_DEFINE_TRAMPOLINE(BonusPlateHook) {         // FUN_001b5550
    static void Callback(u64 self) {
        u8 *gpi = GetGpiPtr();
        i32 old = -1;
        if (gpi != nullptr) {
            const i32 v = (s_btnVal >= 4 && s_btnVal <= 8) ? s_btnVal : 4;
            const i32 plate = (v == 4) ? 9 : (v - 4);
            old = *(volatile i32 *)(gpi + 0x28);
            *(volatile i32 *)(gpi + 0x28) = plate;
        }
        s_inBonusPlate = 1;
        Orig(self);
        s_inBonusPlate = 0;
        if (gpi != nullptr && old >= 0) *(volatile i32 *)(gpi + 0x28) = old;
    }
};

i32 PvBarStopPre(void* idp) {
    i32 *id = reinterpret_cast<i32 *>(idp);
    return (id != nullptr) ? *id : 0;
}
void PvBarStopPost(i32 stopId) {
    if (stopId != 0 && stopId == s_pvInfoLayerId) {
        s_pvInfoLayerId = 0;
        s_nodeLayer = -1;
    }
}

// Namespace bridges (keep INERT behavior on purpose -- see SFX softlock note).
namespace customize {
    i32 GetThemeValue () { return 0; }
    const char *ThemeLayerNameForPlay (const char *) { return nullptr; }
    void SyncBtnStyleToGpi () {}
    int BtnStyleDisplayIdx () { return 0; }
    int MelodyPresetValue () { LoadBtnVal (); return s_btnVal; }
}
namespace Screenshot {
    i32  PvBarStopPre  (void *idp)  { return ::PvBarStopPre (idp); }
    void PvBarStopPost (i32 stopId) { ::PvBarStopPost (stopId); }
}

inline FUNCTION_PTR(u64, GetPlaylistElement, 0x000fceb0);
inline FUNCTION_PTR(void, FreeCompNode, 0x0007cee0, void *comp, void *node);

static f32 s_fade = 0.0f;

static void DrawPlateText() {
    if (s_watchTicks <= 0) return;
    s_watchTicks--;
    if (s_pvInfoLayerId == 0 || s_watchObj == 0) return;

    u64 pv = diva_ftui::GetPvLoadData();
    const bool inWatch  = pv != 0 && *(u8 *)(pv + 0x19) != 0;
    const bool toggleOn = *(u8 *)(s_watchObj + 0x29) != 0;
    const bool barUp    = AetIsPlaying(s_pvInfoLayerId);
    const bool pauseUp  = s_pauseLayerId != 0 && AetIsPlaying(s_pauseLayerId);
    const bool visible  = inWatch && toggleOn && barUp && !pauseUp;

    if (visible) { if (s_fade < 1.0f) s_fade += 0.18f; }
    else         { if (s_fade > 0.0f) s_fade -= 0.18f; }
    if (s_fade > 1.0f) s_fade = 1.0f;
    if (s_fade <= 0.02f) return;

    // NOTE: FreeCompNode(&comp, comp.begin_node) was removed here because passing
    // begin_node on an empty libc++ tree points to stack-allocated end_node_.
    // TODO: verify whether 0x7cee0 expects tree root (__left_) or begin_node before re-enabling.
    if (barUp && s_nodeLayer != s_pvInfoLayerId) {
        s_nodeLayer = s_pvInfoLayerId;
        diva_ftui::AetComposition comp;
        diva_ftui::GetComposition(&comp, s_pvInfoLayerId);
        auto fill = [&comp](const char *name, PlateNode &out) {
            auto it = comp.find(std::string(name));
            if (it == comp.end()) return;
            const u8 *p = reinterpret_cast<const u8 *>(&it->second);
            out.x = it->second.position.x;
            out.y = it->second.position.y;
            out.size = it->second.height * *reinterpret_cast<const f32 *>(p + 0x14);
            out.color = *reinterpret_cast<const u32 *>(p + 0x64);
            out.valid = true;
        };
        fill("p_pv_num01_c", s_numA);
        fill("p_pv_num02_c", s_numB);
    }

    u32 colTitle = 0xFFFFFFFF;
    u32 colA = s_numA.color, colB = s_numB.color;
    if (barUp) {
        diva_ftui::AetComposition live;
        diva_ftui::GetComposition(&live, s_pvInfoLayerId);
        auto colOf = [&live](const char *name, u32 &out) {
            auto it = live.find(std::string(name));
            if (it == live.end()) return;
            out = *reinterpret_cast<const u32 *>(
                reinterpret_cast<const u8 *>(&it->second) + 0x64);
        };
        colOf("p_pv_song_lc", colTitle);
        colOf("p_pv_num01_c", colA);
        colOf("p_pv_num02_c", colB);
    }
    auto applyFade = [](u32 c) -> u32 {
        const u32 a = static_cast<u32>(((c >> 24) & 0xFF) * s_fade);
        return (c & 0x00FFFFFFu) | (a << 24);
    };
    colTitle = applyFade(colTitle);
    colA = applyFade(colA);
    colB = applyFade(colB);
    if (((colTitle >> 24) & 0xFF) == 0) return;

    i32 index = 0, total = 0;
    {
        const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        // TODO: verify 0x4d279820 offset against actual main.nss BSS layout.
        const u64 listObj = *(u64 *)(base + 0x4d279820);
        const u64 b = listObj ? *(u64 *)(listObj + 0x18) : 0;
        const u64 e = listObj ? *(u64 *)(listObj + 0x20) : 0;
        if (b != 0 && e > b) total = (i32)((e - b) / 0xB8);
        const u64 holder = *(u64 *)(base + 0xcdf200);
        if (holder != 0) index = (i32)*(u64 *)holder;
        if (total < 0 || total > 999) total = 0;
        if (index < 0 || index >= total) {
            if (total > 0) index = total - 1;
        }
        if (total > 0) index += 1;
    }

    if (total > 0) {
        char numIndex[8], numTotal[8];
        snprintf(numIndex, sizeof(numIndex), "%03d", index);
        snprintf(numTotal, sizeof(numTotal), "%03d", total);
        diva_ftui::FontInfo numFont;
        DefaultFontInfo(&numFont);
        diva_ftui::GetSpriteFont(&numFont, 0xb905, 0x26, 0x2e);
        if (numFont.rawfont == nullptr) diva_ftui::GetFont(&numFont, (diva_ftui::FontId)0x13);
        if (numFont.rawfont != nullptr) {
            PlateNode right = s_numA, left = s_numB;
            right.y -= kPlateLift;
            left.y -= kPlateLift;
            right.color = colA;
            left.color = colB;
            diva_ftui::SetFontSize(&numFont, right.size, right.size);
            RunPlateText(right, &numFont, 0x28, numTotal);
            diva_ftui::SetFontSize(&numFont, left.size, left.size);
            RunPlateText(left, &numFont, 0x28, numIndex);
        }
    }

    const char *title = SongQuickJump::GetSongName(*(i32 *)(pv + 0x20));
    if (title != nullptr && title[0] != 0) {
        diva_ftui::FontInfo font;
        diva_ftui::GetFont(&font, (diva_ftui::FontId)0x13);
        if (font.rawfont != nullptr) {
            f32 sizeX = kPlateTitleSize;
            const f32 est = static_cast<f32>(std::strlen(title)) * kPlateTitleSize * kPlateCharW;
            if (est > kPlateTitleMaxW) {
                sizeX = kPlateTitleSize * (kPlateTitleMaxW / est);
                const f32 minSize = kPlateTitleSize * kPlateTitleMinX;
                if (sizeX < minSize) sizeX = minSize;
            }
            diva_ftui::SetFontSize(&font, sizeX, kPlateTitleSize);
            PlateNode p = { true, kPlateTitleX, kPlateTitleY, kPlateTitleSize, colTitle };
            RunPlateText(p, &font, 0x20, title);
        }
    }
}

volatile u32 g_custValueTick = 0;
extern volatile bool g_custSubScreen;

HOOK_DEFINE_TRAMPOLINE(TextDrawProbeHook) {
    static void Callback(void *args, u32 flags, const char *text) {
        if (args != nullptr && flags == 0x28 &&
            *(i32 *)((u8 *)args + 0x28) == 0x0E) {
            g_custValueTick++;
        }

        i32 prio0 = (args != nullptr) ? *(i32 *)((u8 *)args + 0x20) : 0;
        if (args != nullptr && text != nullptr && prio0 == 0x1A) {
            if (flags == 0x10028)
                *(i32 *)((u8 *)args + 0x20) = 0x15;
        }

        if (args != nullptr && flags == 0x10028 && g_custSubScreen) {
            f32 ty = *(f32 *)((u8 *)args + 0x34);
            if (ty > 400.0f && ty < 580.0f)
                *(u32 *)((u8 *)args + 0x04) &= 0x00FFFFFFu;
        }

        Orig(args, flags, text);
    }
};

static void PlateDisplayTick() { DrawPlateText(); }

namespace pvWatch { void PVWatchSnapshotCheck(); }

HOOK_DEFINE_TRAMPOLINE(WatchPlateDrawHook) {
    static void Callback(u64 self) {
        pvWatch::PVWatchSnapshotCheck();
        Orig(self);
        s_watchObj = self;
        const bool gate = self != 0 && *(u8 *)(self + 0x14) != 0;
        if (gate && s_pvInfoLayerId != 0) CachePlateNodes(s_pvInfoLayerId);
        s_watchTicks = gate ? 2 : 0;
        if (s_watchTicks != 0) diva_ftui::DisplayTick = PlateDisplayTick;
    }
};

// -------------------------------------------------------------------------
// Practice time readout.
// -------------------------------------------------------------------------
static bool s_PrcNumCtx = false;
static int  s_PrcNumDraw = 0;
static i32  s_PrcNumSecs = 0;
static i32  s_PrcNumHundredths = 0;
static char s_PrcNumText[4];

static inline void PrcNumFromTime(float t) {
    const i32 total = static_cast<i32>(t);
    const i32 mins  = total / 60;
    s_PrcNumSecs = total - mins * 60;
    s_PrcNumHundredths = static_cast<i32>((t - static_cast<float>(total)) * 100.0f);
}

static constexpr f32 kVocalMinFactor = 0.55f;

volatile bool g_pvselDispActive = false;
volatile u64  g_pvselObj        = 0;

static constexpr f32 kPvselValueMaxW    = 160.0f;
static constexpr f32 kPvselGlyphAdvance = 0.55f;

static f32 GlyphAdvanceFrac(u32 cp) {
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6))
        return 1.0f;
    return kPvselGlyphAdvance;
}

// Bounds-checked and properly sequenced UTF-8 decoder.
static f32 RunAdvanceFrac(const u8 *text, u64 len, u64 *glyphsOut) {
    f32 sum = 0.0f;
    u64 n = 0;
    for (u64 i = 0; i < len;) {
        u32 cp = text[i++];
        if ((cp & 0xE0) == 0xC0 && i < len) {
            const u32 c1 = text[i++];
            cp = ((cp & 0x1F) << 6) | (c1 & 0x3F);
        } else if ((cp & 0xF0) == 0xE0 && i + 1 < len) {
            const u32 c1 = text[i++];
            const u32 c2 = text[i++];
            cp = ((cp & 0x0F) << 12) | ((c1 & 0x3F) << 6) | (c2 & 0x3F);
        } else if ((cp & 0xF8) == 0xF0 && i + 2 < len) {
            const u32 c1 = text[i++];
            const u32 c2 = text[i++];
            const u32 c3 = text[i++];
            cp = ((cp & 0x07) << 18) | ((c1 & 0x3F) << 12) |
                 ((c2 & 0x3F) << 6) | (c3 & 0x3F);
        }
        sum += GlyphAdvanceFrac(cp);
        ++n;
    }
    if (glyphsOut) *glyphsOut = n;
    return sum;
}

static constexpr f32 kPvselValueColX = 554.0f;

static bool IsPvselValueColumn(const void *params) {
    if (!g_pvselDispActive || params == nullptr) return false;
    const f32 x = *reinterpret_cast<const f32 *>(reinterpret_cast<const u8 *>(params) + 0x30);
    return x > kPvselValueColX - 1.0f && x < kPvselValueColX + 1.0f;
}

HOOK_DEFINE_TRAMPOLINE(PracticeTextDrawHook) {
    static void Callback(void *params, u32 flag, u8 *text, u64 len) {
        FontInfo *squeezeFont = nullptr;
        f32 squeezeW = 0.0f, squeezeH = 0.0f;
        const bool valueColumnRun = (text != nullptr && len > 0 && IsPvselValueColumn(params));

        if (!s_plateDrawing && params != nullptr && text != nullptr && valueColumnRun) {
            auto *font = *reinterpret_cast<FontInfo **>(reinterpret_cast<u8 *>(params) + 0x48);
            if (font != nullptr) {
                const f32 w0 = *reinterpret_cast<f32 *>(reinterpret_cast<u8 *>(font) + 0x30);
                const f32 h0 = *reinterpret_cast<f32 *>(reinterpret_cast<u8 *>(font) + 0x34);
                u64 glyphs = 0;
                const f32 frac = RunAdvanceFrac(text, len, &glyphs);
                if (w0 > 0.0f && glyphs > 12) {
                    const f32 natural = frac * w0;
                    if (natural > kPvselValueMaxW) {
                        f32 f = kPvselValueMaxW / natural;
                        if (f <= 0.0f) f = 0.01f;
                        SetFontSize(font, w0 * f, h0);
                        squeezeFont = font; squeezeW = w0; squeezeH = h0;
                    }
                }
            }
        }

        if (!s_PrcNumCtx) {
            Orig(params, flag, text, len);
        } else {
            const u32 f = 2;
            const int n = s_PrcNumDraw++;
            if (n == 1 || n == 3) {
                const i32 v = (n == 1) ? s_PrcNumSecs : s_PrcNumHundredths;
                s_PrcNumText[0] = static_cast<char>('0' + (v / 10) % 10);
                s_PrcNumText[1] = static_cast<char>('0' + v % 10);
                Orig(params, f, reinterpret_cast<u8 *>(s_PrcNumText), 2);
            } else if (n != 2 && n != 4) {
                Orig(params, f, text, len);
            }
        }

        if (squeezeFont) SetFontSize(squeezeFont, squeezeW, squeezeH);
    }
};

HOOK_DEFINE_TRAMPOLINE(PracticeReadoutCtxHook) {
    static void Callback(void *self) {
        if (self == nullptr) { Orig(self); return; }
        PrcNumFromTime(*reinterpret_cast<float *>(reinterpret_cast<u8 *>(self) + 0x10));
        s_PrcNumDraw = 0;
        s_PrcNumCtx = true;
        Orig(self);
        s_PrcNumCtx = false;
    }
};

HOOK_DEFINE_TRAMPOLINE(PracticeReadoutBCtxHook) {
    static void Callback(void *self) {
        if (self == nullptr) { Orig(self); return; }
        PrcNumFromTime(*reinterpret_cast<float *>(reinterpret_cast<u8 *>(self) + 0x20));
        s_PrcNumDraw = 0;
        s_PrcNumCtx = true;
        Orig(self);
        s_PrcNumCtx = false;
    }
};

HOOK_DEFINE_INLINE(CtrlLayerHook) {
    static void Callback(exl::hook::nx64::InlineFloatCtx* ctx) {
        float*    S = reinterpret_cast<float*>(ctx);
        uint64_t* X = reinterpret_cast<uint64_t*>(reinterpret_cast<uintptr_t>(ctx) + 0x200);

        const float v = S[0];
        if (v >= 1.0f || v <= -1.0f) return;

        auto* flags = reinterpret_cast<uint8_t*>(X[1]);
        if (flags == nullptr) return;

        if (flags[0x19] & 0x80) {
            S[0] = 1.0f;
        } else {
            flags[0x19] |= 0x80;
            S[0] = 0.0f;
        }
    }
};

HOOK_DEFINE_INLINE(GetBgmIndexCsMenuHook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const u64 obj  = ctx->X[19];
        const u64 slot = ctx->X[20];
        if (obj < 0x10000ull || obj >= 0x8000000000ull) return;
        if (slot < 0x10000ull || slot >= 0x8000000000ull) return;
        const u32 mode = *(volatile u32 *)(obj + 0x5D28);
        if (mode > 2) return;
        const u32 id = *(volatile u32 *)(obj + 0x5D2C);
        if (id > 0x1000000u) return;
        *(volatile u32 *)slot = id;
    }
};

namespace mod_core {

HOOK_DEFINE_TRAMPOLINE(WatchPlateGameTextHook) {
    static void Callback(u64) {}
};

static u8 s_watchPlateZeroNode[0x80] = { };

HOOK_DEFINE_INLINE(WatchPlateTextNullGuardHook) {
    static void Callback(exl::hook::nx64::InlineFloatCtx *ctx) {
        u64 *gpr = reinterpret_cast<u64 *>(reinterpret_cast<uintptr_t>(ctx) + 0x200);
        if (gpr[0] == 0) gpr[0] = reinterpret_cast<u64>(s_watchPlateZeroNode);
    }
};

void PatchString(const char* target, const char* replacement) {
    if (!target) return;
    auto module_info = exl::util::GetMainModuleInfo();
    u8* start_addr = (u8*)module_info.m_Total.m_Start;
    size_t size = module_info.m_Total.m_Size;
    size_t target_len = strlen(target);
    if (target_len == 0 || size < target_len) return;

    for (size_t i = 0; i <= size - target_len; ++i) {
        if (memcmp(start_addr + i, target, target_len) == 0) {
            exl::patch::CodePatcher p(i);

            if (replacement == nullptr) {
                p.Write<u8>(0x00);
            } else {
                size_t rep_len = strlen(replacement);
                for (size_t j = 0; j < target_len; ++j) {
                    if (j < rep_len) p.Write<u8>(replacement[j]);
                    else p.Write<u8>(0x00);
                }
            }
            break;
        }
    }
}

void preInit () {
    PatchString("pv_db_switch.txt", nullptr);
    PatchString("menu_txt_01", nullptr);
    PatchString("menu_txt_02", nullptr);
    PatchString("menu_txt_03", nullptr);
    PatchString("menu_txt_04", nullptr);
    PatchString("menu_txt_05", nullptr);
    PatchString("menu_txt_base", nullptr);

    PatchString("prc_gauge_base_mix", "prc_gauge_base");
    PatchString("prc_gauge_base_arcade", "prc_gauge_base");

    PatchString("txt_auto_save_comp", "txt_auto_save");
    PatchString("now_loading", "txt_load");
    PatchString("joycon_strap", "piapro");

    PatchString("p_prc_num_min_01_c", "p_prc_num_min_rt");
    PatchString("p_prc_num_sec_%02d_c", "p_prc_num_sec_rt");
    PatchString("p_prc_num_frm_%02d_c", "p_prc_num_frm_rt");

    PatchString("cmn_win_help_g_inout", "help_win_l_next");
    PatchString("cmn_win_help_p_inout", "help_win_l_next");
    PatchString("cmn_win_help_r_inout", "help_win_l_next");
    PatchString("cmn_win_help_y_inout", "help_win_l_next");
    PatchString("cmn_win_help_b_inout", "help_win_l_next");

    exl::patch::CodePatcher(0x720c30).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x720c9c).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x720e04).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x720fdc).Write<u32>(0x52800043);

    PatchString("p_info_vp_01_rt",   "p_info_vp01_c");
    PatchString("p_info_vp%02d_rt",  "p_info_vp%02d_c");
    PatchString("info_set_txt_01",   "info_set_txt01");
    PatchString("info_set_playlist", "info_set");
}

static constexpr const char* kBootMovieOld = "rom/movie/MEGA39sOP.mp4";
static constexpr const char* kBootMovieNew = "rom/movie/diva_adv_ft_FHD.mp4";
static constexpr const char* kBootSoundOld = "rom/sound/bgm/MEGA39sOP.ogg";
static constexpr const char* kBootSoundNew = "rom/sound/bgm/divaft_advertise.ogg";

HOOK_DEFINE_TRAMPOLINE(BootMoviePathHook) {
    static void Callback(void* mgr, libcxx_string* str, u32 flag) {
        if (str && str->c_str() && std::strcmp(str->c_str(), kBootMovieOld) == 0)
            str->assign(kBootMovieNew, std::strlen(kBootMovieNew));
        Orig(mgr, str, flag);
    }
};

HOOK_DEFINE_TRAMPOLINE(BootSoundPathHook) {
    static uint64_t Callback(uint32_t ch, const char* path, uint32_t flag) {
        if (path && std::strcmp(path, kBootSoundOld) == 0) path = kBootSoundNew;
        return Orig(ch, path, flag);
    }
};

void init () {
    BootMoviePathHook::InstallAtOffset(0x43a1c0);
    BootSoundPathHook::InstallAtOffset(0x6093d0);

    ChangeSubGameStateHook::InstallAtOffset(0x00216710);
    WatchPlateGameTextHook::InstallAtOffset(0x006cc870);
    {
        using ThemeGetter = i32 *(*)();
        i32 *native = reinterpret_cast<ThemeGetter>(
            exl::util::GetMainModuleInfo().m_Total.m_Start + 0xc95b0)();
        if (native != nullptr) s_theme = native;
    }
    CreateAetLayerDataExSceneHook::InstallAtOffset(0x001dbcc0);
    CreateAetLayerDataSceneHook::InstallAtOffset(0x001db4c0);
    {
        static taskAddition advSync;
        advSync.loop = AdvStyleLoop;
        addTaskAddition("ADV_LOGO", advSync);
        addTaskAddition("ADV_TITLE", advSync);

        static taskAddition themeSync;
        themeSync.loop = SyncThemeLoop;
        addTaskAddition("CMN_MENU", themeSync);
        addTaskAddition("PVsel", themeSync);
    }

    // Dead log-only probes removed from installation (WriteLog calls are commented out).
    // CfgCommitProbeHook / AetSetReqProbeHook / SprSetReqProbeHook.

    TutBtnSetRemapHook::InstallAtOffset(0x001900a0);
    BtnStyleCycleHook::InstallAtOffset(0x0074cb70);
    CfgPreviewHookA::InstallAtOffset(0x00743a30);
    CfgPreviewHookB::InstallAtOffset(0x007440f0);
    SettingsApplyBtnFixHook::InstallAtOffset(0x008861d0);
    PvInitStyleProbeHook::InstallAtOffset(0x001aca70);
    NoteIconSlotHook::InstallAtOffset(0x001b3150);
    BonusPlateHook::InstallAtOffset(0x001b5550);
    ModulePreviewInitHook::InstallAtOffset(0x0079b8e0);
    ModuleScreenInitHook::InstallAtOffset(0x0079a950);
    WatchPlateDrawHook::InstallAtOffset(0x006cc470);
    PlaylistWatchObjHook::InstallAtOffset(0x006cc4d4);

    TextDrawProbeHook::InstallAtOffset(0x00219cd0);
    OpenNpCommerceHook::InstallAtOffset(0x000d4630);
    OpenCreditsHook::InstallAtOffset(0x000d45f0);
    GetBgmIndexCsMenuHook::InstallAtOffset(0x00090424);

#if MCORE_ENABLE_PATCHES
    // WARNING: broad .text immediate scans below rewrite every matching MOVZ word.
    // Replace with verified per-offset patch lists when time allows.
    {
        auto& mod = exl::util::GetMainModuleInfo();
        const uintptr_t base = mod.m_Total.m_Start;
        auto *words = reinterpret_cast<u32 *>(mod.m_Text.m_Start);
        const size_t count = mod.m_Text.m_Size / 4;

        struct Site { u32 from, to; };
        static const Site sites[] = {
            { 0x5280a381u, 0x52809f41u }, // mov w1,#0x51c -> mov w1,#0x4fa
            { 0x5280a388u, 0x52809f48u }, // mov w8,#0x51c -> mov w8,#0x4fa
            { 0x5280a395u, 0x52809f55u }, // mov w21,#0x51c -> mov w21,#0x4fa
        };
        for (const Site &site : sites) {
            for (size_t i = 0; i < count; i++) {
                if (words[i] != site.from) continue;
                exl::patch::CodePatcher((mod.m_Text.m_Start + i * 4) - base).Write<u32>(site.to);
            }
        }

        static const Site cmnSites[] = {
            { 0x5280a421u, 0x52809f81u }, // mov w1,#0x521  -> mov w1,#0x4fc
            { 0x5280a424u, 0x52809f84u }, // mov w4,#0x521  -> mov w4,#0x4fc
            { 0x5280a436u, 0x52809f96u }, // mov w22,#0x521 -> mov w22,#0x4fc
        };
        for (const Site &site : cmnSites) {
            for (size_t i = 0; i < count; i++) {
                if (words[i] != site.from) continue;
                exl::patch::CodePatcher((mod.m_Text.m_Start + i * 4) - base).Write<u32>(site.to);
            }
        }

        static const struct { u32 nsw, ps4; const char *what; } kInlineScenes[] = {
            { 0x522, 0x4FB, "custom"   },
            { 0x523, 0x507, "playlist" },
            { 0x525, 0x4FD, "option"   },
        };
        static const u8 kInlineRegs[] = { 1, 2, 4, 5, 8, 9, 20, 22, 23, 24, 25, 26, 27, 28 };
        for (const auto &s : kInlineScenes) {
            for (u8 rd : kInlineRegs) {
                const u32 from = 0x52800000u | ((s.nsw & 0xFFFFu) << 5) | rd;
                const u32 to   = 0x52800000u | ((s.ps4 & 0xFFFFu) << 5) | rd;
                for (size_t i = 0; i < count; i++) {
                    if (words[i] != from) continue;
                    exl::patch::CodePatcher((mod.m_Text.m_Start + i * 4) - base).Write<u32>(to);
                }
            }
        }

        exl::patch::CodePatcher(0x0076debc).Write<u32>(0x52809B40);
        exl::patch::CodePatcher(0x00790290).Write<u32>(0x52809B40);
        exl::patch::CodePatcher(0x0079033c).Write<u32>(0x52809B40);
        exl::patch::CodePatcher(0x0076dec4).Write<u32>(0x5281D900);
        exl::patch::CodePatcher(0x00790278).Write<u32>(0x5281D900);
        exl::patch::CodePatcher(0x00790330).Write<u32>(0x5281D900);

        exl::patch::CodePatcher(0x0070be00).Write<u32>(0x528002C2);

        struct AdvSite { u32 off, from, to; };
        static const AdvSite advSites[] = {
            { 0x77b48, 0x5280A548, 0x52809F28 },
            { 0x77c50, 0x5280A556, 0x52809F36 },
            { 0x7882c, 0x5280A541, 0x52809F21 },
            { 0x7885c, 0x5280A554, 0x52809F34 },
            { 0x78950, 0x5280A541, 0x52809F21 },
            { 0x78e6c, 0x5280A541, 0x52809F21 },
        };
        for (const AdvSite &site : advSites) {
            exl::patch::CodePatcher(site.off).Write<u32>(site.to);
        }

        exl::patch::CodePatcher(0x78838).Write<u32>(0x52800044);
        exl::patch::CodePatcher(0x0071026c).Write<u32>(0x52989AAA);

        struct SpriteSwap { u32 from, to; };
        static const SpriteSwap sprites[] = {
            { 0xe040u, 0xc33du },
            { 0xe041u, 0xc33fu },
            { 0xe042u, 0xc33eu },
            { 0xe043u, 0xbcf8u },
        };
        for (size_t i = 0; i < count; i++) {
            const u32 w = words[i];
            if ((w & 0xFFE00000u) != 0x52800000u) continue;
            const u32 imm = (w >> 5) & 0xFFFFu;
            for (const SpriteSwap &s : sprites) {
                if (imm != s.from) continue;
                const u32 patched = 0x52800000u | (s.to << 5) | (w & 0x1Fu);
                exl::patch::CodePatcher((mod.m_Text.m_Start + i * 4) - base).Write<u32>(patched);
                break;
            }
        }

        exl::patch::CodePatcher(0x006c4aac).Write<u32>(0x52800389);
        exl::patch::CodePatcher(0x006c4aec).Write<u32>(0x2A1F03E4);

        PracticeReadoutCtxHook::InstallAtOffset(0x006c5300);
        PracticeReadoutBCtxHook::InstallAtOffset(0x00692300);
        PracticeTextDrawHook::InstallAtOffset(0x00219be0);
    }

    // Stop returning to ADV from main menu.
    exl::patch::CodePatcher p_adv(0x000912c8);
    for (int i = 0; i < 23; i++) p_adv.Write<u32>(0xd503201f);

    // Favourite key 0x11 -> 0x49 (Minus)
    exl::patch::CodePatcher(0x000AA808).Write<u32>(0x52800921);
    exl::patch::CodePatcher(0x000AAEDC).Write<u32>(0x52800921);
    exl::patch::CodePatcher(0x00113D78).Write<u32>(0x52800921);
    exl::patch::CodePatcher(0x000BAEE8).Write<u32>(0x52800921);

    // Fix SFX select priority
    exl::patch::CodePatcher(0x0079feb4).Write<u32>(0x52800148);

    // Reduce number of loading screens to 3
    exl::patch::CodePatcher(0x0070fb28).Write<u32>(0x52800041);

    // Properly load rights_bg02 (NOP)
    exl::patch::CodePatcher(0x0070f324).Write<u32>(0xd503201f);

    // Use Left/Right on FX select
    exl::patch::CodePatcher(0x007a0e3c).Write<u32>(0x528000a1);
    exl::patch::CodePatcher(0x007a0e78).Write<u32>(0x528000c1);

    // Autosave messages (AetAction::IN_LOOP) -- 0x00078838 already patched above.
    exl::patch::CodePatcher(0x00721e40).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x0070fd3c).Write<u32>(0x52800044);
    exl::patch::CodePatcher(0x00721f68).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x00722478).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x00721bc8).Write<u32>(0x52800043);
    exl::patch::CodePatcher(0x007211c8).Write<u32>(0x52800043);

    // Swap order of BGM layers.
    {
        const u64 mbase = exl::util::GetMainModuleInfo().m_Total.m_Start;
        exl::patch::CodePatcher(0x00ca2408).Write<u64>(mbase + 0x00adb898);
        exl::patch::CodePatcher(0x00ca24e0).Write<u64>(mbase + 0x00adb898);
        exl::patch::CodePatcher(0x00ca43c0).Write<u64>(mbase + 0x00adb898);

        exl::patch::CodePatcher(0x00ca2410).Write<u64>(mbase + 0x00ab63da);
        exl::patch::CodePatcher(0x00ca24e8).Write<u64>(mbase + 0x00ab63da);
        exl::patch::CodePatcher(0x00ca43c8).Write<u64>(mbase + 0x00ab63da);

        exl::patch::CodePatcher(0x00ca43d0).Write<u64>(mbase + 0x00abd059);
        exl::patch::CodePatcher(0x00ca43d8).Write<u64>(mbase + 0x00ac42d8);

        exl::patch::CodePatcher(0x00ca3c78).Write<u64>(mbase + 0x00ad81dd);
        exl::patch::CodePatcher(0x00ca3c80).Write<u64>(mbase + 0x00ad81dd);
    }
#endif // MCORE_ENABLE_PATCHES
}

} // namespace mod_core
