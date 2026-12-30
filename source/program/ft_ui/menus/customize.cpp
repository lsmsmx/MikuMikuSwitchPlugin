#include "../diva_ftui.hpp"
#include "Config.hpp"
#include "menus.hpp"
#include "logger.hpp"
#include "StrArray.hpp"
#include <nn/os.hpp>   // nn::os::GetSystemTick — used to defer the cursor stop by a frame
#include <atomic>

static inline u32 FloatToBits (f32 v) { u32 b = 0; memcpy (&b, &v, sizeof (b)); return b; }
#include <string>
#include <cstring>
#include <algorithm>

// A cached game-object pointer (s_charaTask / s_cfgListObj / a BST node) points
// into freed memory once its screen is torn down -- the allocator hands the block
// to a new owner and the old field reads back as whatever was stored there (an
// int pair like 0x800000006, a small id like 0x19, ...).  Every pointer the app
// can legitimately hold -- module, heap, alias, stack -- is below 0x80_00000000,
// so anything outside that is not an object and must never be dereferenced.
// Alignment is part of the check: the garbage that reaches these guards is very
// often a text fragment read back as a pointer (e.g. 0x31305f = the bytes "1_0"),
// which is *in range* but odd.  Every real object/data pointer is >= 4-aligned
// (tree nodes must be 8: their left/right live at +0/+8).
static inline bool IsAppPtr  (u64 p) { return p > 0x10000ull && p < 0x8000000000ull && (p & 3) == 0; }
static inline bool IsAppNode (u64 p) { return IsAppPtr (p) && (p & 7) == 0; }


extern i32 theme;

// Defined in nc/diva_nc.cpp. This MUST be declared at global scope: a
// `namespace aet { ... }` written inside `namespace customize` declares
// `customize::aet::PlayLayer`, which nothing defines -- the linker leaves it
// undefined and every call silently returns 0 (identical symptom to a failed
// layer create, which is what made the customize background look impossible:
// the plays never reached the engine at all, while the game's own plays in the
// very same scene worked).
namespace aet {
    int32_t PlayLayer (uint32_t scene_id, int32_t prio, const char *layer, int32_t action, int32_t index = 0);
    int32_t PlayLayerReplacing (uint32_t scene_id, int32_t prio, const char *layer, int32_t action, int32_t replace_id);
    int32_t PlayLayerAtReplacing (uint32_t scene_id, int32_t prio, const char *layer, int32_t action,
                                  float x, float y, int32_t replace_id);
    int32_t PlayLayerAtAlpha (uint32_t scene_id, int32_t prio, const char *layer, int32_t action,
                              float x, float y, float alpha);
    int32_t PlayLayerAtAlphaReplacing (uint32_t scene_id, int32_t prio, const char *layer,
                                       int32_t action, float x, float y, float alpha,
                                       int32_t replace_id);
    int32_t PlayLayerAt (uint32_t scene_id, int32_t prio, const char *layer, int32_t action, float x, float y);
    int32_t PlayLayerAtAlpha (uint32_t scene_id, int32_t prio, const char *layer, int32_t action,
                              float x, float y, float alpha);
    int32_t PlayLayerAtStatic (uint32_t scene_id, int32_t prio, const char *layer, int32_t action,
                               float x, float y, float alpha);
    int32_t PlayLayerAtScale (uint32_t scene_id, int32_t prio, const char *layer, int32_t action,
                              float x, float y, float alpha, float scale);
    void Stop (int32_t *id);
}

// Engine input helpers (same entry points the game's own menus use). Declared
// here because diva_nc::InputState's definition is not pulled in by this TU's
// include graph, and including nc/input.hpp would redefine the engine macros
// used above.
FUNCTION_PTR (void *, Is_GetInputState, 0x1fd450, i32 index);
FUNCTION_PTR (bool,   Is_ButtonTapped, 0x1fc910, void *state, i32 key, i32 mod);
FUNCTION_PTR (bool,   Is_ButtonRepeat, 0x1fcbb0, void *state, i32 key, i32 mod);

// Text-args helpers of the engine's own 2D text routine -- the same ones
// mod_ft's RunPlateText uses for the watch plate. diva_ftui does not export
// them and the top-menu preset label below is their only extra user.
FUNCTION_PTR (void *, CustDefaultDrawParams, 0x2197a0, void *args);
FUNCTION_PTR (void,  CustSetArgsFont,        0x219800, void *args, void *font);
FUNCTION_PTR (void,  CustSetArgsResMode,     0x2199a0, void *args, i32 mode);

// Per-frame counter of the customize top menu's Current-Settings value draws
// (ft_ui/mod_ft.cpp, the DrawTextA probe). MUST stay at global scope: declared
// inside `namespace customize` it mangles to customize::g_custValueTick, which
// nothing defines -- the link succeeds with it undefined and the label silently
// reads a zero address (that is why v97 showed no label at all).
extern volatile u32 g_custValueTick;

// True while a customize SUB-screen owns the footer (settings list, button
// config, ...). Read by ft_ui/mod_ft.cpp's text probe ([TXTX]) so it only
// records text drawn on those screens, not the title/menu text at boot.
volatile bool g_custSubScreen = false;
// Set by mod_ft when the engine plays the sub-screen panel with the OUT
// action (sub-screen closing); the port's own panel must come down then.
volatile bool g_cfgSubClose = false;
// True while one of the two setting sub-screens is up (their panel is ours):
// the list's own value sprites must not hang over/under the sub-screen.
static volatile bool s_cfgSubOpen = false;
// Frames to keep the list values hidden after the sub-screen closes (the
// close animation still covers the list).
static volatile u32 s_cfgSubHold = 0;
// 1 = Extended Slide Control sub-screen, 2 = Multi-Press Assist.
static volatile i32 s_cfgSubKind = 0;
volatile i32 g_cfgSubKind = 0;
// True once the list's rows 2/3 have been swapped this visit.
static volatile bool s_cfgRowSwapped = false;
static void BcfgListSwapReset () { s_cfgRowSwapped = false; }
// Fade-in counter for the sub-screen value text (frames since it opened).
static volatile i32 s_cfgSubFade = 0;

// Defined in genericDialog.cpp at file scope (= the global symbol). Declaring
// it here inside this namespace would bind to customize::g_helpArrowsSmall and
// never see genericDialog's writes.
extern bool g_helpArrowsSmall;
namespace genericDialog {
    bool IsDialogArtId (u32 id);
    bool IsUp ();   // a generic dialog is on screen (not closing)
}
extern bool g_dlgDisplayBusy;   // genericDialog: the game's dialog display pass

// Defined in mod_ft.cpp: the play-side hooks merged into PlayAetProbeHook (0x21f930).
void PvAetPlayPre (void* args);
void PvAetPlayPost (void* args, int r);

namespace customize {
using namespace diva_ftui;

// Defined in mod_ft.cpp (file-backed melody preset, menu value 4..8).
int MelodyPresetValue ();

// =========================================================================
// =========================================================================
i32 footerButtonId = 0;
i32 optionTxt0Id   = 0;
i32 optionTxt1Id   = 0;
i32 optionTxt2Id   = 0;
i32 optionTxt3Id   = 0;
i32 optionTxt4Id   = 0;
i32 optionTxt5Id   = 0;
i32 optionTxt6Id   = 0;
i32 optionTxt7Id   = 0;
i32 optionTxt8Id   = 0;
i32 soundListInId  = 0;
i32 currentMenu    = -1;
i32 previousOption = -1;
InputType previousInputType;
i32 gameOptionsArrowsUpId   = 0;
i32 gameOptionsArrowsDownId = 0;

// ---- live-layer identity probe -------------------------------------------
// The big panel that stays on the right of the Game/Control Config screen is
// the customize screen's own "Current Settings" info panel art (compare the
// customize screenshot: same frame, same baked row bars, same icon column).
// The customize menu plays info_song/info_set/info_vp/info_custom once, INLOOP,
// prio 14, and nothing ever stops them -- so if one of them is what shows up
// over the settings screen, we can name it: remember the id each play really
// returned and then ask the live layer table for its alpha/position/scale while
// a sub-screen is up.
i32 s_probeInfoIds[4] = { 0, 0, 0, 0 };
const char *const kProbeInfoNames[4] = { "info_song", "info_set", "info_vp", "info_custom" };
int s_probeFrame   = 0;      // bumped from the settings / button-FX passes
int s_probeSubSeen = -1000;  // last frame a settings/button-FX pass ran

i32 mdlPlateIndex[10]  = {0};
i32 mdlIconIndex[8][6] = {{0}};
i32 charaListId        = 0;
i32 choiceListPackId[18] = {0};
i32 lastMoveState      = -1;

const char* characters[] = {
    "mdl_plate_mei", "mdl_plate_other", "mdl_plate_rand", "mdl_plate_mik",
    "mdl_plate_rin", "mdl_plate_len",   "mdl_plate_luk",  "mdl_plate_kai"
};
i32 characterOffsets[] = {3, 2, 1, 0, 7, 6, 5, 4};
bool inited            = false;
i32 oldChara           = 0;

struct PlayCustomizeSelFooterArgs {
    libcxx_string footerName;
    i32 screen;
};

// =========================================================================
// =========================================================================
inline libcxx_string ToLibcxxString(const char* s) {
    // BISECT BUILD: only this changed. The hand-rolled version wrote the SSO flag
    // into byte 23 (the *alternate* libc++ layout); this engine (and this class)
    // use flag-in-byte-0 / data-from-byte-1, so every key was compared one
    // character shifted and comp.find() never matched anything.
    libcxx_string res;
    if (s != nullptr) res.assign(s, strlen(s));
    return res;
}

// =========================================================================
// =========================================================================
FUNCTION_PTR (void *, light_set_get_by_id, 0x004082b0, i32 id);
FUNCTION_PTR (void, light_set_type, 0x004082d0, void *light_set, i32 type);
FUNCTION_PTR (void, light_set_ambient, 0x004082f0, void *light_set, f32 r, f32 g, f32 b, f32 a);
FUNCTION_PTR (void, light_set_diffuse, 0x00408310, void *light_set, f32 r, f32 g, f32 b, f32 a);
FUNCTION_PTR (void, light_set_specular, 0x00408330, void *light_set, f32 r, f32 g, f32 b, f32 a);
FUNCTION_PTR (void, light_set_position, 0x00408350, void *light_set, f32 x, f32 y, f32 z);
FUNCTION_PTR (void *, render_get, 0x0049bbc0);
FUNCTION_PTR (void, render_set_exposure, 0x004a0130, void *render, f32 exposure);

// =========================================================================
// =========================================================================

void playOptionText (i32 option, AetAction action) {
    const char *txtLayer = "";
    i32 *txtId           = nullptr;
    switch (option) {
    case 0: txtLayer = "game_menu_txt_button_config"; txtId = &optionTxt0Id; break;
    case 1: txtLayer = "game_menu_txt_multipress"; txtId = &optionTxt1Id; break;
    case 2: txtLayer = "game_menu_txt_ac_controller"; txtId = &optionTxt2Id; break;
    case 3: txtLayer = "game_menu_txt_vibration"; txtId = &optionTxt3Id; break;
    case 4: txtLayer = "game_menu_txt_vocal"; txtId = &optionTxt4Id; break;
    case 5: txtLayer = "game_menu_txt_icon"; txtId = &optionTxt5Id; break;
    case 6: txtLayer = "game_menu_txt_threshold"; txtId = &optionTxt6Id; break;
    case 7: txtLayer = "game_menu_txt_lag_config"; txtId = &optionTxt7Id; break;
    case 8: txtLayer = "game_menu_txt_shared_config"; txtId = &optionTxt8Id; break;
    }
    AetLayerArgs txtArgs ("AET_NSWGAM_CUSTOM_MAIN", txtLayer, 0xD, action);
    txtArgs.play (txtId);
}

void LoadChoiceListStatus (AetLayoutData *placeholder, ModuleData *module, i32 index, bool selected, i32 moveState) {
    bool centerModule = (moveState == 1) ? index == 9 : index == 8;
    const char *name;
    if (selected) {
        if ((module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone) ||
            (module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == 0) {
            name = centerModule ? "choice_list_status_set_sel_etc" : "choice_list_status_set_etc";
        } else if (module->attr & ModuleAttr::FutureSound) {
            name = centerModule ? "choice_list_status_set_sel_f" : "choice_list_status_set_f";
        } else {
            name = centerModule ? "choice_list_status_set_sel_t" : "choice_list_status_set_t";
        }
    } else if (module->id < 0) {
        if ((moveState == 1) ? index != 9 : index != 8) {
            StopAet (&choiceListPackId[index]);
            return;
        }
        name = "choice_list_status_unset_sel_etc";
    } else if (CheckModuleUnlocked (FindModule (GetSaveData (), module->id))) {
        if ((module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone) ||
            (module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == 0) {
            name = centerModule ? "choice_list_status_have_sel_etc" : "choice_list_status_have_etc";
        } else if (module->attr & ModuleAttr::FutureSound) {
            name = centerModule ? "choice_list_status_have_sel_f" : "choice_list_status_have_f";
        } else {
            name = centerModule ? "choice_list_status_have_sel_t" : "choice_list_status_have_t";
        }
    } else if ((module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone) ||
               (module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == 0) {
        name = centerModule ? "choice_list_status_none_sel_etc" : "choice_list_status_none_etc";
    } else if (module->attr & ModuleAttr::FutureSound) {
        name = centerModule ? "choice_list_status_none_sel_f" : "choice_list_status_none_f";
    } else {
        name = centerModule ? "choice_list_status_none_sel_t" : "choice_list_status_none_t";
    }

    AetLayerArgs args;
    if (moveState == 1 || moveState == 2) index -= 1;
    auto priority = ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5;
    if (moveState == 1 || moveState == 2) index += 1;

    args.create ("AET_NSWGAM_CUSTOM_MAIN", name, priority, AetAction::NONE);
    args.position = placeholder->position;
    args.scale.x  = placeholder->matrix.x.x;
    args.scale.y  = placeholder->matrix.y.y;
    args.color.w  = placeholder->opacity;
    args.play (&choiceListPackId[index]);
}

// Defined with the card-capture globals below; used by the three row builders
// (they are the code that already decides owned/worn for the screen's own
// status layers -- the plate sprite draws the same state).
static void CardSetState (i32 index, bool selected, bool owned);

const char *
realLoadModuleChoiceList (u64 This, i32 moduleId, i32 index) {
    i32 moveState = *(i32 *)(This + 0x1BC);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState     = moveState;
    bool centerModule = (moveState == 1) ? index == 9 : index == 8;

    if (moduleId == -1) {
        StopAet (&choiceListPackId[index]);
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    }

    auto modules = (vector<ModuleData *> *)(This + 0x70);
    ModuleData* module = modules->at(moduleId);

    if (module != nullptr) {
        // Exactly the state LoadChoiceListStatus below decides for this row.
        CardSetState (index, *(i32 *)(This + 0x2C) == moduleId,
                      module->id >= 0 && CheckModuleUnlocked (FindModule (GetSaveData (), module->id)));
    }

    if (module == nullptr) {
        StopAet (&choiceListPackId[index]);
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    }

    std::string buf = "p_choice_status";
    i32 idx = (moveState == 2 || moveState == 1) ? index : index + 1;
    if (idx < 10) buf += "0";
    buf += std::to_string(idx) + "_c";

    auto comp = (AetComposition *)(This + 0x1D0);
    auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
    if (placeholder != comp->end()) {
        LoadChoiceListStatus (&placeholder->second, module, index, *(i32 *)(This + 0x2C) == moduleId, moveState);
    }

    if ((module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone))
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    else if (module->attr & ModuleAttr::FutureSound) return centerModule ? "choice_list_mdl_base_f_sel" : "choice_list_mdl_base_f";
    else if (module->attr & ModuleAttr::ColorfulTone) return centerModule ? "choice_list_mdl_base_t_sel" : "choice_list_mdl_base_t";
    else return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
}

const char *
realLoadHairstyleChoiceList (u64 This, i32 hairstyleId, i32 index, bool selected) {
    i32 moveState = *(i32 *)(This + 0x1E4);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState     = moveState;
    bool centerModule = (moveState == 1) ? index == 9 : index == 8;

    if (hairstyleId == -1) {
        StopAet (&choiceListPackId[index]);
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    }
    auto taskData = *(u64 *)(exl::util::GetMainModuleInfo().m_Total.m_Start + 0xCE1B78);
    auto modules  = (vector<ModuleData> *)(taskData + 0x1A0);

    auto hairstyles = (vector<CustomizeItemData *> *)(This + 0x108);
    CustomizeItemData* hairstyle = hairstyles->at(hairstyleId);

    if (hairstyle == nullptr) {
        StopAet (&choiceListPackId[index]);
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    }

    std::string buf = "p_choice_status";
    i32 idx = (moveState == 2 || moveState == 1) ? index : index + 1;
    if (idx < 10) buf += "0";
    buf += std::to_string(idx) + "_c";

    auto comp = (AetComposition *)(This + 0x1F8);

    {
        static int hn = 0;
        if (hn < 24) {
            hn++;
            /* WriteLog ("[HST] i=%d id=%d bind=%d sel=%d\n", hairstyleId, hairstyle->id,
                      hairstyle->bind_module,
                      (int) selected) */;
        }
    }

    if (hairstyle->bind_module == -1) {
        // Rows with no bound module. The pseudo rows -- Match module and Random
        // -- are exactly the ones whose item id is negative; they are not items,
        // so they carry NO status ("SELECTED"/"SET" must not be written on them).
        // A real hair that just has no bound module keeps its status.
        if (hairstyle->id < 0) {
            CardSetState (index, false, false);
            StopAet (&choiceListPackId[index]);
            return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
        }
        auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
        if (placeholder != comp->end()) {
            const char *name;
            if (selected) {
                name = centerModule ? "choice_list_status_set_sel_etc" : "choice_list_status_set_etc";
            } else {
                if (index != 8) {
                    StopAet (&choiceListPackId[index]);
                    return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
                }
                name = "choice_list_status_unset_sel_etc";
            }

            AetLayerArgs args;
            if (moveState == 1 || moveState == 2) index -= 1;
            auto priority = ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5;
            if (moveState == 1 || moveState == 2) index += 1;

            args.create ("AET_NSWGAM_CUSTOM_MAIN", name, priority, AetAction::NONE);
            args.position = placeholder->second.position;
            args.scale.x  = placeholder->second.matrix.x.x;
            args.scale.y  = placeholder->second.matrix.y.y;
            args.color.w  = placeholder->second.opacity;
            args.play (&choiceListPackId[index]);
        }

        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    }

    ModuleData *module = nullptr;
    for (auto it = modules->begin (); it != modules->end (); ++it) {
        if (it->id == hairstyle->bind_module) {
            module = &(*it);
            break;
        }
    }

    if (module == nullptr) {
        StopAet (&choiceListPackId[index]);
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    }

    CardSetState (index, selected,
                  module->id >= 0 && CheckModuleUnlocked (FindModule (GetSaveData (), module->id)));

    auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
    if (placeholder != comp->end()) {
        LoadChoiceListStatus (&placeholder->second, module, index, selected, moveState);
    }

    if ((module->attr & (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone)) == (ModuleAttr::FutureSound | ModuleAttr::ColorfulTone))
        return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
    else if (module->attr & ModuleAttr::FutureSound) return centerModule ? "choice_list_mdl_base_f_sel" : "choice_list_mdl_base_f";
    else if (module->attr & ModuleAttr::ColorfulTone) return centerModule ? "choice_list_mdl_base_t_sel" : "choice_list_mdl_base_t";
    else return centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc";
}

const char *
realLoadItemChoiceList (u64 This, i32 itemId, i32 index) {
    i32 moveState = *(i32 *)(This + 0x124);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState     = moveState;
    bool centerModule = (moveState == 1) ? index == 9 : index == 8;

    auto items = (vector<CustomizeItemData *> *)(This + 0x48);
    CustomizeItemData* item = items->at(itemId);

    if (item == nullptr) {
        StopAet (&choiceListPackId[index]);
        return centerModule ? "choice_list_itm_base_sel" : "choice_list_itm_base";
    }

    std::string buf = "p_choice_status";
    i32 idx = (moveState == 2 || moveState == 1) ? index : index + 1;
    if (idx < 10) buf += "0";
    buf += std::to_string(idx) + "_c";

    auto comp = (AetComposition *)(This + 0x138);
    {
        void *ent = (item->id >= 0) ? FindCstmItem (GetSaveData (), item->id) : nullptr;
        bool own = ent != nullptr && CheckModuleUnlocked (ent);
        static int on = 0;
        if (on < 12) {
            on++;
            /* WriteLog ("[OWNI] idx=%d itemId=%d item=%p item->id=%d ent=%p own=%d sel=%d\n",
                      index, itemId, (void *) item, item->id, ent, (int) own,
                      (int) (*(i32 *)(This + 0x34) == itemId)) */;
        }
        CardSetState (index, *(i32 *)(This + 0x34) == itemId, own);
    }
    auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
    if (placeholder != comp->end()) {
        const char *name;
        if (*(i32 *)(This + 0x34) == itemId) name = (centerModule ? "choice_list_status_set_sel_etc" : "choice_list_status_set_etc");
        else if (CheckModuleUnlocked (FindCstmItem (GetSaveData (), item->id))) name = (centerModule ? "choice_list_status_have_sel_etc" : "choice_list_status_have_etc");
        else name = (centerModule ? "choice_list_status_none_sel_etc" : "choice_list_status_none_etc");

        AetLayerArgs args;
        if (moveState == 1 || moveState == 2) index -= 1;
        auto priority = ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5;
        if (moveState == 1 || moveState == 2) index += 1;

        args.create ("AET_NSWGAM_CUSTOM_MAIN", name, priority, AetAction::NONE);
        args.position = placeholder->second.position;
        args.scale.x  = placeholder->second.matrix.x.x;
        args.scale.y  = placeholder->second.matrix.y.y;
        args.color.w  = placeholder->second.opacity;
        args.play (&choiceListPackId[index]);
    }

    return centerModule ? "choice_list_itm_base_sel" : "choice_list_itm_base";
}

const char *
realLoadReccomendChoiceList (u64 This, i32 index) {
    i32 moveState = *(i32 *)(This + 0x1BC);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState     = moveState;
    bool centerModule = (moveState == 1) ? index == 9 : index == 8;

    return centerModule ? "choice_list_recommend_sel" : "choice_list_recommend";
}

void
realSetModuleSprArgs (u64 This, SprArgs *args, i32 index) {
    i32 moveState = *(i32 *)(This + 0x1BC);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState = moveState;
    if (moveState == 1 || moveState == 2) index -= 1;
    args->layer = ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5;

    auto comp = (AetComposition *)(This + 0x1D0);

    std::string buf = "p_choice_pic";
    if (index + 1 < 10) buf += "0";
    buf += std::to_string(index + 1) + "_c";

    auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
    if (placeholder != comp->end()) {
        args->trans    = placeholder->second.position;
        args->scale.x  = placeholder->second.matrix.x.x;
        args->scale.y  = placeholder->second.matrix.y.y;
        args->color[3] = placeholder->second.opacity * 255.0f;
    }
}

void
realSetHairstyleSprArgs (u64 This, SprArgs *args, i32 index) {
    i32 moveState = *(i32 *)(This + 0x1E4);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState = moveState;
    if (moveState == 1 || moveState == 2) index -= 1;
    args->layer = ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5;

    auto comp = (AetComposition *)(This + 0x1F8);

    std::string buf = "p_choice_pic";
    if (index + 1 < 10) buf += "0";
    buf += std::to_string(index + 1) + "_c";

    auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
    if (placeholder != comp->end()) {
        args->trans    = placeholder->second.position;
        args->scale.x  = placeholder->second.matrix.x.x;
        args->scale.y  = placeholder->second.matrix.y.y;
        args->color[3] = placeholder->second.opacity * 255.0f;
    }
}

void
realSetItemSprArgs (u64 This, SprArgs *args, i32 index) {
    i32 moveState = *(i32 *)(This + 0x124);
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState = moveState;
    if (moveState == 1 || moveState == 2) index -= 1;
    args->layer = ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5;

    auto comp = (AetComposition *)(This + 0x138);

    std::string buf = "p_choice_pic";
    if (index + 1 < 10) buf += "0";
    buf += std::to_string(index + 1) + "_c";

    auto placeholder = comp->find (ToLibcxxString(buf.c_str()));
    if (placeholder != comp->end()) {
        args->trans    = placeholder->second.position;
        args->scale.x  = placeholder->second.matrix.x.x;
        args->scale.y  = placeholder->second.matrix.y.y;
        args->color[3] = placeholder->second.opacity * 255.0f;
    }
}

i32
realSetChoiceListPriority (i32 moveState, i32 index) {
    if (moveState == 0) moveState = lastMoveState;
    lastMoveState = moveState;
    if (moveState == 1 || moveState == 2) index -= 1;
    return ((index > (moveState == 2 ? 7 : 8) ? (index * -1) + 17 : (index + 2)) * 2) + 5 - 1;
}

// The list-base names the NSW code hands to its caller are not the ones the
// PS4 section of the pack carries:
//   NSW  choice_list_mdl_base_<etc|f|t>[_sel]   -> PS4 choice_list_base_[sel_]<etc|f|t>
//   NSW  choice_list_itm_base[_sel]             -> PS4 choice_list_base[_sel_etc]
// (checked against the shipped aet_ps4_custom.bin layer list; the old names
// simply return 0 from the play and the list draws empty).
static const char *
Ps4ChoiceListName (const char *n) {
    if (n == nullptr) return n;
    if (strcmp (n, "choice_list_mdl_base_etc")     == 0) return "choice_list_base_etc";
    if (strcmp (n, "choice_list_mdl_base_etc_sel") == 0) return "choice_list_base_sel_etc";
    if (strcmp (n, "choice_list_mdl_base_f")       == 0) return "choice_list_base_f";
    if (strcmp (n, "choice_list_mdl_base_f_sel")   == 0) return "choice_list_base_sel_f";
    if (strcmp (n, "choice_list_mdl_base_t")       == 0) return "choice_list_base_t";
    if (strcmp (n, "choice_list_mdl_base_t_sel")   == 0) return "choice_list_base_sel_t";
    if (strcmp (n, "choice_list_itm_base")         == 0) return "choice_list_base_etc";
    if (strcmp (n, "choice_list_itm_base_sel")     == 0) return "choice_list_base_sel_etc";
    return n;
}

// =========================================================================
// =========================================================================

// =========================================================================
// MISSING-ANCHOR SYNTHESIS
//
// FUN_0071c8f0(comp, key) is the composition lookup this screen uses for its
// placement anchors (e.g. "p_info_set_c"). The Switch build asks for names the
// FT PS4 customize set does not have -- and when the lookup returns 0 the caller
// skips drawing outright, which is why the "Current Settings" rows and the plate
// texts were empty. While the customize task is alive, answer a failed lookup
// with a zero-position layout: the PS4 layers are authored in place, so an
// offset of 0 lands them exactly where they belong.
// =========================================================================
static AetLayoutData s_fakeAnchor;

// The entry NAME layout. The NSW list asks for `p_item_name_c`; the PS4 pack's
// counterpart `p_choice_name_c` lives in `item_region_list_loop`, a comp the
// Switch list never plays, so both the name and its alias miss and the engine
// skips the whole draw (`cbz x26` right after the lookup in FUN_00796450).
// Answering the miss with this layout makes the engine draw its own name text
// (with the port's font-size patch) at this position. Kept SEPARATE from
// s_fakeAnchor: that one is shared with the Current-Settings rows and must keep
// its zero position.
static AetLayoutData s_fakeNameAnchor;
// v168: at (960,660) the engine's own name draw landed at the character's head
// and came out small. The name plate on PS4 sits at the BOTTOM of the preview,
// so the y goes near the bottom edge of the 1080-high layout and the size (the
// caller reads +0x58 as the text size) is raised to match the PS4 plate.
static const f32 kEntryNameX = 960.0f;   // 1920x1080 layout space (PS4 pack)
static const f32 kEntryNameY = 940.0f;
// 40 -> 64 changed nothing, so +0x58 is not a font size: the engine treats it
// as a WIDTH BUDGET and squeezes the string into it (hence "microscopic and
// squashed"). 900 was "draw at own size"; now it is the NAME PLATE's usable
// width, so a long module name compresses into the plate exactly like the SFX
// screen's names do (kSndRowMaxW/kSndCharW there, same idea).
static const f32 kEntryNameSize = 270.0f;

// FT customize background. The task-addition route never fired (the customize
// task's name is evidently not "CustomizeSel"), so this is driven from the row
// drawer's inline hook instead -- that function only runs while the screen is up.
extern i32 GetThemeValue();
// mod_ft.cpp's theme rename table, exposed for the AET-core path (see
// AetCoreProbeHook): the NSWS-only names it maps never reach this file's
// creator hook when a screen hands its args straight to the manager.
extern const char *ThemeLayerNameForPlay(const char *layerName);
static i32 s_bgId = 0;

// --- screen footers ---------------------------------------------------------
// Every menu screen (main menu, song list, playlist, and each customize
// sub-screen) plays its own footer layer and NOTHING ever stops them: they pile
// up, so the main menu's / song list's / playlist's footer stays visible under
// the customize one. The AET core hook below therefore keeps exactly one
// customize footer alive (the newest) and *hides* -- not stops -- the footers
// that belong to the other screens while customize is up, restoring them when
// customize is destroyed, so those screens keep their own footer on return.
inline FUNCTION_PTR (void, AetSetVisible, 0x0021fb40, i32 id, bool visible);
static FUNCTION_PTR (void, AetSetPlay, 0x21fb20, int32_t id, bool play);

static bool s_custFooterActive = false;
static i32  s_prevCustomFooter = 0;
// The module screen object, filled by the module list pass (0x795c20).
static u64  s_mdlScreen = 0;
// The mode the pass was called with: 1/2 = list, 3 = PREVIEW (the screen's own
// tick passes 3 while the preview is open; FUN_007947e0 stores it at +0x20).
static i32  s_mdlMode = 0;
// Foreign chrome ids (main menu / song list / playlist header+footer). They are
// played ONCE and never stopped by the game, so the list has to survive across
// customize visits: clearing it on exit made the boot-time main-menu chrome
// (scene 0x4620000, played once at ids 8/9) reappear under every later visit.
// Ring of 64: eviction only after a whole session's worth of foreign chrome.
static i32  s_foreignFooters[64] = { 0 };
static int  s_foreignFooterN = 0;
static int  s_foreignFooterNext = 0;
static void RememberForeign (i32 id) {
    if (id == 0) return;
    for (int i = 0; i < s_foreignFooterN; i++) if (s_foreignFooters[i] == id) return;
    if (s_foreignFooterN < 64) { s_foreignFooters[s_foreignFooterN++] = id; return; }
    s_foreignFooters[s_foreignFooterNext] = id;
    s_foreignFooterNext = (s_foreignFooterNext + 1) % 64;
}

// Per-SCREEN footer/header of the customize sub-screens.
//   The top menu's chrome footer (fotter01 -> menu_footer) is re-requested while
//   a sub-screen is open (the tab bar redraws) and, with a plain "newest wins"
//   rule, that replay replaced the sub-screen's own footer -- which is why the
//   settings / button-config screens showed the generic one. A sub-screen footer
//   therefore wins until the screen has been quiet for a while (top menu is back).
//   The PS4 pack also has a per-screen HEADER (<base>_header_<style>) and this
//   build only ever plays its generic menu_header_<style>, so the matching header
//   is played here together with the sub-screen footer.
static i32 s_subFooterId   = 0;
// ONE header layer for the whole customize screen. The PS4 chrome helper never
// stops the old header: it plays the new comp with the id it stored on the last
// screen (FUN_001722e0(args, oldId) in the eboot's 0x65bc40), so the engine swaps
// the layer in place -- that is the "one neatly changes into the other" the port
// was missing. Creating a fresh layer and stopping the old one is what left a
// one-frame hole (the blink) when the header art actually changed.
static i32  s_headerId = 0;
static char s_headerName[48] = { 0 };
static bool s_footReqTop   = false; // last footer request was the top menu's
static int s_frm           = 0;     // frame counter for the [BLF] probe
// Entry animation state for the Game/Control Config list. The plates run their
// own in segment (main_base: st_in=0..ed_in=15, loop 20..84) and our value
// sprites / arrows fade in with them. Armed by the pass's ENTER mode (1), so it
// replays on every visit -- from the customize top menu or from Button Config.
static volatile u32 s_cfgEnterAt = 0;
static volatile i32 s_cfgPlGen = 0;     // bumped on every captured row play
static u32 s_cfgArmGen = 0;             // s_cfgPlGen at the last entry arm
static volatile u32 s_cfgLastPlFrm = 0xFFFFFFFFu;  // s_frm of the last captured row play
static volatile bool s_cfgOnGame01 = false;  // Game/Control footer currently up
static volatile bool s_cfgPendingEntry = false;  // next row play starts the intro
static volatile i32  g_cfgCursorId = 0;          // our _sel highlight layer
static const char   *g_cfgCursorNm = nullptr;    // its literal name
static volatile bool s_cfgForceCursor = false;   // replay the highlight on entry
static volatile bool s_cfgSelfPlay = false;      // inside our own Play* calls
static volatile bool s_cfgCaptureOn = false;     // only the entry pass may capture
static constexpr u32 kCfgFadeFrm = 12;
static constexpr u32 kCfgSlideWinEnd = 14;   // swap intro -> loop before ed_in (15)
// Live row plates of this visit (captured from the play probe). The entry fade
// is applied to THEM so the plates brighten together with our sprites.
static i32 s_cfgListPlId[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static const char *s_cfgListPlNm[8] = { nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
static i32 s_cfgListPlPrio[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static i32 s_cfgDescId  = 0;    // live description panel comp (list screen)
static i32 s_cfgDescRow = -1;
static i32 s_cfgLogoId  = 0;    // live logo_all play
static f32 CfgEnterFade () {
    if (s_cfgEnterAt == 0) return 1.0f;
    const u32 f = s_frm - s_cfgEnterAt;
    if (f >= kCfgFadeFrm) return 1.0f;
    return (f32)f / (f32)kCfgFadeFrm;
}
// Same rise, but starting `delay` frames later (the 7th row trails the rest).
static f32 CfgEnterFadeDelay (u32 delay) {
    if (s_cfgEnterAt == 0) return 1.0f;
    const u32 f = s_frm - s_cfgEnterAt;
    if (f <= delay) return 0.0f;
    const u32 g = f - delay;
    if (g >= kCfgFadeFrm) return 1.0f;
    return (f32)g / (f32)kCfgFadeFrm;
}
// The frame timing shows the swap is issued in one call, yet a hole is seen:
// the AET play is only drawn from the next frame while StopAet takes the old
// layer out at once. One frame of overlap was not enough -- the hole was still
// visible -- so the previous layer is kept for two update ticks and stopped
// from CustomizeUpdate, when the replacement has certainly been drawn.
// Four slots: at most a footer + a header (top or sub) can be pending at once.
static i32 s_deferredStop[4] = { 0, 0, 0, 0 };
static int s_deferredLeft[4] = { 0, 0, 0, 0 };

static void DelayedStop (i32 id, int frames) {
    if (id == 0) return;
    for (int i = 0; i < 4; i++) {
        if (s_deferredStop[i] == id) {
            if (s_deferredLeft[i] < frames) s_deferredLeft[i] = frames;
            return;
        }
    }
    int slot = -1;
    for (int i = 0; i < 4; i++) if (s_deferredStop[i] == 0) { slot = i; break; }
    if (slot < 0) {
        slot = 0;
        for (int i = 1; i < 4; i++) if (s_deferredLeft[i] < s_deferredLeft[slot]) slot = i;
        StopAet (&s_deferredStop[slot]);
    }
    s_deferredStop[slot] = id;
    s_deferredLeft[slot] = frames;
}
static void TickDelayedStops () {
    for (int i = 0; i < 4; i++) {
        if (s_deferredStop[i] == 0) continue;
        if (--s_deferredLeft[i] <= 0) {
            StopAet (&s_deferredStop[i]);
            s_deferredLeft[i] = 0;
        }
    }
}
static void FlushDelayedStops () {
    for (int i = 0; i < 4; i++) {
        if (s_deferredStop[i] != 0) { StopAet (&s_deferredStop[i]); s_deferredLeft[i] = 0; }
    }
}
// Name of the live customize footer; a fresh play of the SAME footer is a
// restart of the layer (frame 0 -> one-frame blink) and is dropped.
static char s_curFooterName[32] = { 0 };

// genericDialog needs the screen context: the NSW build hands BOTH customize
// config screens the same help set, so the page set has to be chosen by which
// sub-screen is up (game01 = game settings, config02 = button config).
const char *CustCurrentFooter () { return s_curFooterName; }

// Live module-screen PREVIEW state: the same fields the screen's own tick reads
// (FUN_0079a950): `*(char*)(screen+0x26) != 0 || *(int*)(*(screen+0x308)+0x24) == 4`.
// s_mdlScreen is the object the module list pass (0x795c20) hands us.
bool CustModulePreviewNow () {
    if (s_mdlScreen == 0) return false;
    return s_mdlMode == 3;
}

// While a help dialog is open over a customize screen, the screen's own footer
// would sit on top of the CMN help footer (the customize scene draws after the
// CMN one, whatever the priority) -- hide it for the dialog's lifetime.
static i32 s_hiddenScreenFooter = 0;
void CustHideScreenFooter () {
    if (s_hiddenScreenFooter != 0) return;
    if (s_prevCustomFooter != 0) {
        AetSetVisible (s_prevCustomFooter, false);
        s_hiddenScreenFooter = s_prevCustomFooter;
        /* WriteLog ("[DLG] hide screen footer id=%d\n", (int) s_hiddenScreenFooter) */;
    }
}
void CustShowScreenFooter () {
    if (s_hiddenScreenFooter == 0) return;
    if (s_prevCustomFooter == s_hiddenScreenFooter) {
        AetSetVisible (s_hiddenScreenFooter, true);
        /* WriteLog ("[DLG] show screen footer id=%d\n", (int) s_hiddenScreenFooter) */;
    }
    s_hiddenScreenFooter = 0;
}
// 0 = not a customize sub-screen, 1 = the settings list (game01), 2 = the button
// config (config02). genericDialog picks the help page set with this: the NSW
// build hands BOTH config screens the same dialog id and page set.
i32 CustCurrentScreen () {
    if (strcmp (s_curFooterName, "config02_footer") == 0) return 2;
    if (strcmp (s_curFooterName, "game01_footer")   == 0) return 1;
    return 0;
}

static void RetireFooter (i32 id) {
    DelayedStop (id, 2);
}


static int CustomizeStyleIdx () {
    // The game's LIVE storage is not trustworthy on every screen: on the title
    // screen and on the customize set it still holds its FT default (3) while
    // the save is not applied, and the customize screen resets it again -- which
    // is exactly why the chrome header and the logo stayed "Future Tone" after
    // the player picked another display style. Config::ftTheme is the value
    // SyncConfigTheme keeps in step with the game's SAVED setting (1 = F,
    // 2 = T, anything else = FT), so prefer it as soon as it has been learned.
    i32 t = (Config::ftTheme >= 0) ? Config::ftTheme : GetThemeValue ();
    if (t < 0 || t > 2) t = 0;
    return (int)t;
}

static bool IsSubScreenFooter (const char *n) {
    return strcmp (n, "mdl01_footer")    == 0 || strcmp (n, "hair01_footer")   == 0
        || strcmp (n, "item01_footer")   == 0 || strcmp (n, "sound_footer")    == 0
        || strcmp (n, "config01_footer") == 0 || strcmp (n, "config02_footer") == 0
        || strcmp (n, "config03_footer") == 0
        // game01/game02 = the game-settings footer set. It was missing here, so
        // on the button-config screen the footer was dropped on arrival and no
        // header was ever played (the previous screen's header stayed up).
        || strcmp (n, "game01_footer")   == 0 || strcmp (n, "game02_footer")   == 0
        // The module screen's other two states. mdl03_footer is the PREVIEW
        // window's bar: without it here the preview footer fell into the
        // "top-menu chrome redraw while a sub-screen owns the footer" branch and
        // was STOPPED by our own code on the same frame it played -- which is
        // why the preview never had a bar at all (the play itself succeeds).
        || strcmp (n, "mdl02_footer")    == 0 || strcmp (n, "mdl03_footer")    == 0;
}

// The ONE header for the customize screen. Shows `name`, replacing whatever was
// up in the same engine layer slot (in place, no stop -> no hole). A request for
// the header that is already up is ignored: re-playing it would restart the comp
// (the top-menu chrome re-requests its footer/header on every tab redraw).
static void PlayHeader (const char *name) {
    if (name == nullptr || name[0] == 0) return;
    if (s_headerId != 0 && strcmp (name, s_headerName) == 0) return;
    i32 prev = s_headerId;
    i32 r = (prev != 0)
          ? aet::PlayLayerReplacing (0x4FB, 0xE, name, 0, prev)
          : aet::PlayLayer (0x4FB, 0xE, name, 0);
    if (r == 0 && prev != 0) {
        // Engine refused the swap (stale slot id): fall back to a fresh layer.
        DelayedStop (prev, 2);
        r = aet::PlayLayer (0x4FB, 0xE, name, 0);
    }
    if (r != 0) {
        s_headerId = r;
        snprintf (s_headerName, sizeof s_headerName, "%s", name);
    }
    {
        static int nb = 0;
        if (nb < 32) { nb++; /* WriteLog ("[BLF] f=%d HDR %s id=%d prev=%d\n", s_frm, name, (int)r, (int)prev) */; }
    }
}

// "<base>_footer" -> "<base>_header_<style>" (the PS4 per-screen header).
static void PlaySubScreenHeader (const char *footerName) {
    if (footerName == nullptr) return;
    int n = 0;
    while (footerName[n] != 0 && n < 24) n++;
    if (n <= 7 || strcmp (footerName + n - 7, "_footer") != 0) return;
    static const char *kStyle[3] = { "ft", "f", "t" };
    char buf[48];
    for (int i = 0; i < n - 7; i++) buf[i] = footerName[i];
    snprintf (buf + (n - 7), sizeof buf - (n - 7), "_header_%s", kStyle[CustomizeStyleIdx ()]);
    PlayHeader (buf);
}

static bool IsScreenFooter (const char *n) {
    if (n == nullptr) return false;
    if (strstr (n, "back") != nullptr || strstr (n, "button") != nullptr) return false;
    // Headers travel with their screen's footer: the main menu / song list /
    // playlist headers stay alive exactly like the footers and were showing
    // under the customize headers.
    return strstr (n, "footer") != nullptr || strncmp (n, "fotter", 6) == 0
        || strstr (n, "header") != nullptr;
}

// Only footers participate in the "which screen's chrome" decision.
static bool IsOnlyFooterName (const char *n) {
    return strstr (n, "footer") != nullptr || strncmp (n, "fotter", 6) == 0;
}

static void PlayCustomizeBgOnce() {
    if (s_bgId != 0) return;
    // The PS4 customize table asks for the BASE name ("bg01", "cmn_bg01") and the
    // ENGINE appends the style suffix -- bgt01/cmn_bg01 are on its fixed suffix
    // list, so passing "bg01_ft" would make it look for "bg01_ft_ft" and fail
    // (that is why the play kept returning 0).
    i32 id = aet::PlayLayer(0x4FB, 0x1, "bg01", 2); // AET_PS4_CUSTOM_MAIN, IN_LOOP
    if (id != 0) {
        s_bgId = id;
        /* WriteLog("[CUST] bg bg01 -> %d\n", id) */;
    }
}

// The "Current Settings" row drawer is FUN_0076b330. It looks up its placement
// anchor by name (0x76b414 calls FUN_0071c8f0 with "p_info_set_c") and bails out
// of the whole row when the lookup returns 0 -- and the FT PS4 customize set has
// no such anchor, which is why the rows were empty. Hooking that shared lookup
// (FUN_0071c8f0) crashed the AET loading path, so instead we substitute the
// result at THIS call site only: the instruction after the call puts it in x21,
// and the following check is `cbz x21`. The PS4 row layers (info_set_txt01..05)
// are authored in place, so a zero offset is exactly right.
HOOK_DEFINE_INLINE(RowAnchorInlineHook) {
    static void Callback(exl::hook::InlineCtx *ctx) {
        if (ctx->X[0] == 0) ctx->X[0] = (u64)&s_fakeAnchor;
        PlayCustomizeBgOnce();   // this function only runs on this screen
    }
};


HOOK_DEFINE_TRAMPOLINE(CustomizeSelInitHook) {
    static bool Callback(u64 This) {
        auto cmnMenu       = (Task *)(exl::util::GetMainModuleInfo().m_Total.m_Start + 0x4d0ed0a8);
        cmnMenu->state     = TaskState::HIDDEN;
        cmnMenu->nextState = TaskState::HIDDEN;

        auto layer6C = aets->find(*(i32 *)((u64)cmnMenu + 0x6C));
        if (layer6C != aets->end()) layer6C->second.color.w = 0.0f;
        auto layer70 = aets->find(*(i32 *)((u64)cmnMenu + 0x70));
        if (layer70 != aets->end()) layer70->second.color.w = 0.0f;

        pvSel::hide();
        return Orig(This);
    }
};

HOOK_DEFINE_TRAMPOLINE(CustomizeSelIsLoadedHook) {
    static bool Callback() {
        u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        if (*(i32 *)(base + 0xCE1B90) == 1) {
            if (CustomizeSelInitHook::Callback(base + 0xCE1B78)) {
                *(i32 *)(base + 0xCE1B90) = 2;
                *(i32 *)(base + 0xCE1B9C) = 2;
            }
        }
        return Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(PlayCustomizeSelFooterHook) {
    static void Callback(void *a1, PlayCustomizeSelFooterArgs *args) {
        std::string buf = "footer_button_";
        if (args->screen + 1 < 10) buf += "0";
        buf += std::to_string(args->screen + 1) + "_";
        if ((i32)getInputType() < 10) buf += "0";
        buf += std::to_string((u8)getInputType());

        AetLayerArgs layer ("AET_NSWGAM_CUSTOM_MAIN", buf.c_str(), 26, AetAction::NONE);
        layer.play (&footerButtonId);
        currentMenu       = args->screen;
        previousInputType = getInputType ();
        Orig(a1, args);
    }
};

HOOK_DEFINE_TRAMPOLINE(StopCustomizeSelFooterHook) {
    static void Callback(void *a1) {
        StopAet (&footerButtonId);
        Orig(a1);
    }
};

HOOK_DEFINE_TRAMPOLINE(PlayTshirtEditFooterHook) {
    static void Callback(void *a1, i32 index) {
        i32 realIndex = 0;
        if (index == 0) realIndex = 3;
        else if (index == 1) realIndex = 4;
        else if (index == 2) realIndex = 7;

        std::string buf = "footer_button_";
        if (realIndex + 1 < 10) buf += "0";
        buf += std::to_string(realIndex + 1) + "_";
        if ((i32)getInputType() < 10) buf += "0";
        buf += std::to_string((u8)getInputType());

        AetLayerArgs layer ("AET_NSWGAM_CUSTOM_MAIN", buf.c_str(), 0x11, AetAction::NONE);
        layer.play (&footerButtonId);
        currentMenu       = realIndex;
        previousInputType = getInputType ();

        Orig(a1, index);
    }
};

HOOK_DEFINE_TRAMPOLINE(ButtonFxListInHook) {
    static void Callback(u64 a1) {
        AetLayerArgs soundListInArgs ("AET_NSWGAM_CUSTOM_MAIN", "sound_list_in", 0xD, AetAction::NONE);
        soundListInArgs.play (&soundListInId);
        Orig(a1);
    }
};

// ---------------------------------------------------------------------------
// Probe: the button-FX row pass (0x79de20). It is the one that draws the row
// plates from p_custom_sound_menu%02d_c and picks between the two style names
// (custom_sound_menu_arcade = 24 chars, custom_sound_menu_mix = 21) off
// obj+0x40 -- that is the "invisible style selection" the user hits first.
// Field map so far: obj+0x14 = mode, obj+0x40 = style (0 arcade / 1 mix),
// obj+0x60 = cursor index, obj+0x68..0x70 = the row id vector, obj+0x150 =
// the per-row layer-id array. Log only; nothing is changed here yet.
// Declared here because the sound-screen list is played/rolled over below.
static FUNCTION_PTR (bool, AetGetEnded, 0x220050, int32_t id);

// PS4-style pieces drawn by us (the pass's inline plays are rejected by the
// engine: device log sfx4 -> `se_list -> sound_list_loop id=0`).
//   tabs : sound_type_01..04, authored top positions, active prio 13 /
//          action 3 (loop), inactive prio 12 / action 4 (out) -- exactly the
//          eboot's FUN_00676270.
//   list : `sound_plate` (comp 146) on the authored anchors, alpha-faded at
//          the window edges like the eboot's partial rows.
//
// The engine's own handlers are REWRITTEN instead of poked from a draw pass:
//   FUN_007a0de0  chooser key handler: replaces the "press A" check
//   FUN_007a19a0  list key handler:    adds L1/R1 category change, A preview
// Both run in their normal per-frame context, so the state machine sees the
// same call order as with a real pad. (Calling 0x79e380 from the draw pass
// froze the game: pass mode 0 arrived on a half-rebuilt object.)
static i32 s_sndTabId[4] = { 0, 0, 0, 0 };
static int s_sndCat = 0;
static bool s_sndLive = false;
static i32  s_sndListId = 0;   // the played sound_list_loop layer (its comp holds the row anchors)
// SE names the game itself resolved, in its list order.  Kept per source: the
// four SE-name call sites (btn / slide / chain-slide / slider-touch) all fire on
// this screen family, and their id spaces overlap, so mixing them would pair a
// row with another tab's name.
static char s_sndSeName[4][64][40];
static i32  s_sndSeId[4][64];
static int  s_sndSeCount[4] = { 0, 0, 0, 0 };
static int  s_sndSeSrc = -1;      // the source the rows are labelled from
// Declared in StrArray: fires for every SE name the game resolves.
extern "C" { extern void (*g_seNameSnoop)(int src, int id, const char *name); }
// The button-FX list layer (mapped to the PS4 `sound_list_loop`) is pushed by
// the screen's pass on every frame. One play per visit is what builds the row
// display; the repeats are dropped (see the AET core hook).
static bool s_seListPlaced = false;
static bool s_sndGuardLogged = false;   // one [SNDX] line per visit
static bool s_sndDispLogged  = false;   // one [SNDX] line for the display entry

// Bumped by AnchorAliasLookupHook while the customize top menu's info panel
// draws (it asks the Current-Settings value anchors every frame). The preset
// label is armed off it, so it needs no AET id at all.
static volatile u32 s_topMenuTick = 0;

// Top-right preset label layer. File scope on purpose: the customize destroy
// hook has to stop it, and a function-local static is invisible there -- which is
// why the label used to hang on screen after leaving customization.
static i32  s_plateTxtId    = 0;
static bool s_plateTxtDrawn = false;
static int s_plateTxtSlot = -1;
static bool s_sndWantConfirm = false;
// SFX names resolved in the UPDATE phase (where the engine's own screen resolves
// them) and only DRAWN in the display pass -- calling the engine getter from the
// display pass is what wedged the screen in v129.
static char s_panelName[4][40];
static char s_rowName[64][40];
static u8   s_rowNameOk[64] = { 0 };
static int  s_rowNameCat = -1;
static bool s_prevL = false, s_prevR = false, s_prevA = false, s_prevB = false;
// R3 (game key 16) is the "shared slot" action on the button-FX screen:
// FUN_00771430 cycles save+0x151e08 (0..2, the preset slot) and FUN_0079ea80,
// reached from both the chooser (0x7a0ec8) and the list (0x7a1a28), writes the
// values, refreshes the rows and CLOSES the list through FUN_00728b80. The port
// did not rebuild the screen for that, so it froze with no list and dead tabs.
// The PS4 handler (eboot FUN_000be4b0) instead reloads the preset and replays
// the tabs (sound_type_01..04) + the sound_custom plate, without leaving.
// So: let the game cycle the slot ONCE (edge only -- it is a level test), then
// rebuild our tabs/panel and hand the chooser back.
static bool s_prevR3 = false;
static bool s_r3Acted = false;
static bool s_sndExitPending = false;
static int s_sndChooserFrames = 0;   // chooser frames elapsed since entry (delay the auto-confirm)

// --- PS4 list = a 13-slot drum ---------------------------------------------
// Authored in aet_ps4_custom comp 150: the row anchors are
//   p_sound_list_base%02d_c : pos = (330 + 20*s, -78 + 103*s), anchor (400,100)
// with per-slot opacity 0/.3/.4/.8/1/1/1/1/1/1/.8/.6/.4 and the selected
// item pinned to slot 6 (y=540, the middle of the screen). The eboot
// (FUN_00675aa0) plays one `sound_plate` per slot every frame and lets the
// scroll widget move the entries under the slots; the cursor never moves on
// screen, the rows slide through it. We reproduce exactly that: 13 layers,
// one per slot, slid with aet::SetPosition/SetOpacity every frame.
static constexpr int   kSndSlots   = 13;
static constexpr int   kSndSelSlot = 6;
static constexpr float kSndSlotX   = 330.0f, kSndSlotY = -78.0f;
static constexpr float kSndStepX   = 20.0f,  kSndStepY = 103.0f;
// Name text tunables.  The slot geometry above is the row ANCHOR (the plate's
// centre for the selected slot it is the screen's middle line, y=540), the engine
// draws left-aligned from x and hangs the glyphs below y, so the name needs the
// plate's half width off x and about half a glyph off y.
// The four SE categories have their own tables AND their own block of the
// engine's string table: the ids are dense per category, in this order, with the
// row counts the screen reports (25 / 7 / 18 / 2).  Using the Button block for
// every tab is what put Button FX names on Slide FX and the rest.
// Block ORDER in the engine table is button(25) -> CHAIN-SLIDE(18) -> slide(7) ->
// slider-touch(2) -- device: id 131 (what a naive 25+7 layout calls "slide")
// already returns chain-slide names.  Total 52 = the four row counts the screen
// reports (25 / 7 / 18 / 2).
static constexpr i32 kSeStrBase[4] = {
    0x6A,               // 0: Button FX         (25)
    0x6A + 25 + 18,     // 1: Slide FX          (7)   after the chain block
    0x6A + 25,          // 2: Chain Slide FX    (18)
    0x6A + 25 + 18 + 7, // 3: Slider Touch FX   (2)
};
// Long SE names ("Woodblock (2nd)") have to be squeezed into the plate instead of
// running past its right edge.  There is no measuring API in use here, so the
// width is estimated from the character count and the result is scaled down to
// fit: kSndRowMaxW is the plate's usable width, kSndCharW the advance per glyph
// as a fraction of the font size (tuned against the DIVA face).
static constexpr float kSndCharW    = 0.55f;
static constexpr float kSndRowMaxW  = 240.0f;
static constexpr float kSndRowSize    = 34.0f;
static constexpr float kSndRowLeft    = 245.0f;  // 190 + 35 + 20: further left
static constexpr float kSndRowLift    = kSndRowSize * 0.55f;   // half a glyph up = middle of the row
// The selected row's plate is the wider/highlighted animation: its LEFT edge moves
// further left than the small plate's, so the name must travel with that edge --
// same glyph size, just shifted left by the extra width.  (Growing the text
// instead was wrong: it has to keep its offset from the plate's edge.)
static constexpr float kSndSelLeftShift = 65.0f;   // 35 + 30: the selected row's plate edge
static constexpr float kSndRowDrop      = 2.0f;    // all rows: 3px back up from 5
static constexpr float kSndPanelSize  = 28.0f;
static constexpr float kSndSlotAlpha[kSndSlots] = {
    0.0f, 0.3f, 0.4f, 0.8f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.8f, 0.6f, 0.4f };

static i32   s_sndRowId[kSndSlots] = { 0 };
static u8    s_sndRowKind[kSndSlots] = { 0 };  // 0 none, 1 item, 2 selected item, 3 blank
static i32   s_sndPrevCur   = -1;          // cursor on the previous frame (wrap detect)
static float s_sndAnim      = 0.0f;        // animated window start (target = cur - 6)
static float s_sndAppear    = 1.0f;        // 0..1 list open animation
static bool  s_sndSnap      = false;       // snap the window on the next update
static bool  s_sndStartAppear = false;     // (re)start the entrance on the next row update
// Category animation: the generic list transition family, NOT tied to the row
// plates. Identical layers exist in aet_ps4_custom (root comp 375, L126..130)
// and aet_ps4_menu (comp 460, L59..63 -- PVsel/menus), same names and frames:
//   menu_list_in02 (0..16), menu_list_in (0..16), menu_list_loop (0..121),
//   menu_list_up (0..5), menu_list_down (0..5)
// Played on category open and on every L1/R1 switch, never per row.
static i32 s_sndListInId   = 0;            // sound_list_in (sound-specific entrance)

static int s_sndBreath     = 0;            // selected plate glow phase

struct SndVec3 { float x, y, z; };
FUNCTION_PTR (void, AetSetPosition, 0x21fc00, i32 id, const SndVec3 *pos);
FUNCTION_PTR (void, AetSetOpacity,  0x21fc60, i32 id, float opacity);
FUNCTION_PTR (void, SndSetFrame,    0x21ffa0, i32 id, float frame);
FUNCTION_PTR (void, AetSetScale,    0x21fc20, i32 id, const SndVec3 *scale);
FUNCTION_PTR (float, SndGetFrame,   0x220030, i32 id);

// Preview, done the way FUN_0079e6c0 does it -- build the cue name with
// FUN_0079e840 (Button SE table / "se_ft_option_preview_*" string) and play it
// with PlaySoundEffect(3, name). Disassembly of PlaySoundEffect (0x607dc0)
// shows it rejects a name that is already registered in the same queue (the
// 0x20-byte name table at 0xbe351d38): pressing A on a value whose preview is
// still on record returned 0 and produced nothing. Falling back to queue 1
// (the cue pool the menus use) always re-triggers it.
static FUNCTION_PTR (i32, SndBuildPreviewName, 0x79e840, u64 obj, u32 cat, u32 value, void *buf);
static FUNCTION_PTR (i32, SndPlayCue,          0x607dc0, i32 queue, const char *name, float volume);
static FUNCTION_PTR (void, SndStopLayerFamily, 0x608f50, i32 id);
static FUNCTION_PTR (i32, SndPreviewCue, 0x79e6c0, u64 obj);           // engine preview (has the default-SE fallback)
static u64 s_sndPreviewName[3] = { 0, 0, 0 };   // empty libc++ string (SSO)
static i32 s_sndPanelId = 0;                    // "Current Config" panel we keep up
static bool s_sndSePlayed = false;              // an SE actually started this frame
static bool s_sndPrevPending = false;           // preview queued for next frame
static int  s_sndPrevTries = 0;
static bool s_sndPrevFallback = false;          // "Song Defaults": use the PV default SE
static u64  s_sndPrevObj = 0;
static char s_sndPrevCue[64] = { 0 };

// Queue the preview. It cannot be started in the same frame: the item preview
// from the last cursor move is still a live voice, and PlaySoundEffect refuses
// to restart a cue that is already playing (returns 0). Stop the preview
// families now and let the list handler play it on the following frame(s).
static void SoundPreview (u64 obj) {
    // A already makes the engine's own commit branch run (FUN_007a19a0 ->
    // FUN_0079e6c0), and the probe shows it starts the item preview: 05_button5
    // -> 10/11/12 on every press. Our call would just be rejected as a
    // duplicate of the cue that started in this same frame.
    if (s_sndSePlayed) return;
    u64 w = obj + 0x80;
    i32 sel = *(i32 *)(obj + 0x60);             // category index
    u64 vec = *(u64 *)(obj + 0x68);             // category-id vector
    if (vec < 0x1000000ull || vec > 0x8000000000ull) return;
    u32 catId = *(u32 *)(vec + (u64)(u32)sel * 4);
    u32 value = *(u32 *)(w + 0x00);
    // FUN_0079e6c0 has a fallback BEFORE the per-category name table: for
    // Button FX value 0 ("Song Defaults") it plays the PV's own default button
    // SE. The name table maps that value to the literal "dummy", so building
    // the name ourselves never produces a sound -- use the engine call there.
    s_sndPrevFallback = (catId == 0 && value == 0);
    s_sndPrevObj = obj;
    s_sndPrevCue[0] = 0;
    if (!s_sndPrevFallback) {
        if ((SndBuildPreviewName (obj, catId, value, s_sndPreviewName) & 1) == 0) return;
        const u8 *sp = reinterpret_cast<const u8 *>(s_sndPreviewName);
        const char *nm = ((sp[0] & 1) != 0)
            ? *(const char **)(sp + 0x10)
            : (const char *)(sp + 1);
        if (nm == nullptr) return;
        int i = 0;
        for (; nm[i] != 0 && i < (int)sizeof (s_sndPrevCue) - 1; i++) s_sndPrevCue[i] = nm[i];
        s_sndPrevCue[i] = 0;
    }
    SndStopLayerFamily (3);
    SndStopLayerFamily (1);
    s_sndPrevPending = true;
    s_sndPrevTries = 0;
    /* WriteLog ("[SNDT] preview queued '%s'\n", s_sndPrevFallback ? "<default>" : s_sndPrevCue) */;
}

// Called once per list frame, after the game's own handler.
static void SoundServicePreview () {
    if (!s_sndPrevPending) return;
    i32 r = 0;
    if (s_sndPrevFallback) {
        r = SndPreviewCue (s_sndPrevObj);       // engine does stop + default-SE lookup
    } else {
        r = SndPlayCue (3, s_sndPrevCue, 1.0f);
        if (r == 0) r = SndPlayCue (1, s_sndPrevCue, 1.0f);
    }
    s_sndPrevTries++;
    if (r != 0 || s_sndPrevTries >= 4) {
        s_sndPrevPending = false;
        /* WriteLog ("[SNDT] preview '%s' -> %d (%d try)\n",
                  s_sndPrevFallback ? "<default>" : s_sndPrevCue, r, s_sndPrevTries) */;
    }
}

static float SndSlotAlphaAt (float p) {
    if (p <= 0.0f) return kSndSlotAlpha[0];
    if (p >= (float)(kSndSlots - 1)) return kSndSlotAlpha[kSndSlots - 1];
    int i = (int)p;
    float f = p - (float)i;
    return kSndSlotAlpha[i] + (kSndSlotAlpha[i + 1] - kSndSlotAlpha[i]) * f;
}

// FUN_0079e380 = pass(mode 3) + the prompt's confirm SE. We want the pass
// transition (tiles/panel) but not the beep of a prompt that does not exist.
static FUNCTION_PTR (i32,  SndPassMode, 0x79de20, u64 obj, i32 mode);
static FUNCTION_PTR (void, SndSwitchInterface, 0x728b80, u64 mgr, i32 idx);
static FUNCTION_PTR (void, SndBuildList, 0x79f650, u64 obj, u32 a2);  // refill widget (FUN_007a18a0)
static FUNCTION_PTR (int, SndWidgetCount, 0x14c680, u64 widget);
FUNCTION_PTR (void, PlaySeWrapped, 0x607db0, const char *name, float volume);

static void SoundPlayTabs (int active) {
    static const char *const kTabs[4] = {
        "sound_type_01", "sound_type_02", "sound_type_03", "sound_type_04" };
    for (int i = 0; i < 4; i++) {
        if (s_sndTabId[i] != 0) StopAet (&s_sndTabId[i]);
        s_sndTabId[i] = aet::PlayLayer (0x4FB, i == active ? 13 : 12, kTabs[i],
                                        i == active ? 3 : 4);
    }
    static int n = 0;
    if (n < 4) { n++; /* WriteLog ("[SNDT] tabs cat=%d ids=%d,%d,%d,%d\n", active,
                                s_sndTabId[0], s_sndTabId[1], s_sndTabId[2], s_sndTabId[3]) */; }
}

static void SoundStopRows () {
    for (int i = 0; i < kSndSlots; i++) {
        StopAet (&s_sndRowId[i]);
        s_sndRowKind[i] = 0;
    }
    s_sndPrevCur = -1;
}

// 13 plates, one per slot, exactly on the authored anchors. The selected item
// is pinned to slot 6; the window start animates towards `cur - 6` so the
// whole stack slides a row per press (the drum). Layers are NOT recreated per
// frame: they are played once per window and then moved with SetPosition /
// SetOpacity, which is what makes the slide smooth and what stops the AET
// manager from dropping rows under a flood of stop+play calls.
//
// Slot content: item = windowBase + slot. Slots outside [0,total) are empty.
// Slot 6 always holds the selected item (actions 3 = glowing loop at prio 11,
// everything else action 4 = plain plate at prio 10, like the eboot).
static void SndDumpProbe (u64 obj);   // one-shot SFX diagnostic (bounded)
static void SoundDrawPanelNames (u64 obj);
static void SndPanelTick ();
static void SndResolveNames (u64 obj, int base, int total);
static u64   s_sndTickObj = 0;
static int   s_sndTickBase = 0, s_sndTickTotal = 0;
static float s_sndTickFrac = 0.0f, s_sndTickEase = 1.0f;
static float s_sndTickOffX = 0.0f, s_sndTickOffY = 0.0f;
static void SndDrawText (const char *txt, float x, float y, float size, u32 colour, u32 prio, u32 flags, u32 fontId, float maxW);
static const char *SndSeNameForRow (int idx);

static void SoundDrawRows (u64 obj) {
    u64 w = obj + 0x80;
    i32 cur   = *(i32 *)(w + 0x00);   // cursor index (0..total-1)
    i32 total = *(i32 *)(w + 0x0C);   // item count
    if (total <= 0) { SoundStopRows (); return; }
    SndDumpProbe (obj);
    // SoundDrawPanelNames (obj);   // OFF (bisect): key fix only, no name draws

    // Opening animation (list open / category change). Authored in the PS4
    // pack: the in-pose of the list (comp 149) sits 40px to the right of the
    // idle pose (x=370 vs 330) at opacity 0, over 30 frames -- so the list
    // slides in from the right and fades. Started on the first row update,
    // i.e. the frame the list actually appears.
    if (s_sndStartAppear) {
        s_sndStartAppear = false;
        s_sndAppear = 0.0f;
        s_sndBreath = 0;
        StopAet (&s_sndListInId);
        // FUN_00675aa0 (mode 0) on both entry and every L1/R1 switch:
        //   FUN_00146880(args, 0x4fb, "sound_list_in", 0xb, 0)
        // action 0 = whole timeline; its 0..30 segment holds eff_ptcl (the
        // particle burst also used by the PV list). Action 1 returned 0 --
        // the comp has no st_in/ed_in markers.
        s_sndListInId = aet::PlayLayer (0x4FB, 0x0B, "sound_list_in", 0);
        /* WriteLog ("[SNDT] list_in act0 -> %d\n", s_sndListInId) */;
    }
    if (s_sndAppear < 1.0f) {
        s_sndAppear += 1.0f / 30.0f;
        if (s_sndAppear > 1.0f) s_sndAppear = 1.0f;
    }
    float ease  = s_sndAppear * s_sndAppear * (3.0f - 2.0f * s_sndAppear);
    // Authored in-pose (comp 149): +40 px right and +206 px (two slots down),
    // opacity 0 -- the list rises into place while fading in over 30 frames.
    float offX  = (1.0f - ease) * 40.0f;
    float offY  = (1.0f - ease) * 206.0f;

    // The window start is always cur-6: the selected row sits on slot 6 and
    // the slots around it show cur-6..cur+6 of the item list. Slots past the
    // ends are BLANK (`sound_plate_blank`), not repeats: the eboot's row
    // builder (FUN_00675aa0) picks the plate by whether the widget returned a
    // valid entry for the slot (`cmovns` -> sound_plate, else
    // sound_plate_blank), so the number of non-blank plates is the item count.
    // Navigation is still a loop: the widget wraps the cursor at the ends
    // (FUN_0014c1b0), and the eboot redraws the whole strip that frame -- so a
    // wrap is a jump, never a slide through the other end.
    if (s_sndPrevCur >= 0 && cur != s_sndPrevCur) {
        int dcur = cur - s_sndPrevCur;
        if (dcur < 0) dcur = -dcur;
        if (dcur != 1) s_sndSnap = true;   // first <-> last: land immediately
    }
    s_sndPrevCur = cur;

    float target = (float)(cur - kSndSelSlot);
    if (s_sndSnap) { s_sndAnim = target; s_sndSnap = false; }
    float d = target - s_sndAnim;
    if (d > 0.001f || d < -0.001f) {
        float step = d * 0.35f;
        if (step >  0.5f) step =  0.5f;
        if (step < -0.5f) step = -0.5f;
        s_sndAnim += step;
        d = target - s_sndAnim;
        if (d < 0.02f && d > -0.02f) s_sndAnim = target;
    }

    int   base = (int)(s_sndAnim >= 0.0f ? s_sndAnim + 0.5f : s_sndAnim - 0.5f);
    float frac = (float)base - s_sndAnim;   // [-0.5, 0.5]

    // Every frame: give each slot the plate its content needs. A slot only
    // gets a new layer when its kind changes (item window boundary crossed),
    // everything else slides with SetPosition/SetOpacity.
    for (int s = 0; s < kSndSlots; s++) {
        int idx  = base + s;
        int kind = (idx < 0 || idx >= total) ? 3 : (s == kSndSelSlot ? 2 : 1);
        float p  = (float)s + frac;
        float ax = kSndSlotX + kSndStepX * p + offX;
        float ay = kSndSlotY + kSndStepY * p + offY;
        float a  = SndSlotAlphaAt (p) * ease;
        if (kind != s_sndRowKind[s] || s_sndRowId[s] == 0) {
            if (s_sndRowId[s] != 0) StopAet (&s_sndRowId[s]);
            s_sndRowKind[s] = (u8)kind;
            // Marker modes (CreateAetLayerData switch): 2 = InLoop
            // (flags 0x410000: start at st_in, loop the loop segment), 3 = Loop
            // (flags 0x10000: start at st_lp but NO loop flag -> it just runs to
            // the end). Selected = action 3 at prio 11, everything else
            // (items and blanks) action 4 at prio 10, like the eboot.
            s_sndRowId[s] = aet::PlayLayerAtStatic (0x4FB, kind == 2 ? 11 : 10,
                                                    kind == 3 ? "sound_plate_blank" : "sound_plate",
                                                    kind == 2 ? 3 : 4, ax, ay, a);
        }
    }

    // Every frame: slide the whole stack by the fractional part and fade the
    // slots with the authored PS4 opacity curve.
    for (int s = 0; s < kSndSlots; s++) {
        if (s_sndRowId[s] == 0) continue;
        float p = (float)s + frac;
        SndVec3 pos = { kSndSlotX + kSndStepX * p + offX,
                        kSndSlotY + kSndStepY * p + offY, 0.0f };
        AetSetPosition (s_sndRowId[s], &pos);
        AetSetOpacity  (s_sndRowId[s], SndSlotAlphaAt (p) * ease);
    }


    // Row names, drawn on top of the plate they belong to: same x/y and the
    // same alpha curve, recomputed from the same p every frame -- so they travel
    // and fade exactly with the plate (including the open/close animation).
    // (row names are drawn by the display-pass tick below)

    // Everything the display-pass tick needs; the geometry above is local to
    // this frame, so hand it over through statics.
    s_sndTickObj   = obj;
    s_sndTickBase  = base;
    s_sndTickTotal = total;
    s_sndTickFrac  = frac;
    s_sndTickEase  = ease;
    s_sndTickOffX  = offX;
    s_sndTickOffY  = offY;
    SndResolveNames (obj, base, total);   // update phase: getter is safe here
    diva_ftui::DisplayTick = SndPanelTick;

    // Probe: do the engine's own timelines advance at all?
    static int s_logTick = 0;
    if (((++s_logTick) % 30) == 0) {
        i32 tid = s_sndTabId[(s_sndCat >= 0 && s_sndCat < 4) ? s_sndCat : 0];
        /* WriteLog ("[SNDF] sel id=%d f=%.2f | tab id=%d f=%.2f\n",
                  s_sndRowId[kSndSelSlot], SndGetFrame (s_sndRowId[kSndSelSlot]),
                  tid, tid ? SndGetFrame (tid) : -1.0f) */;
    }
}

static void SoundStopAll () {
    for (int i = 0; i < 4; i++) if (s_sndTabId[i] != 0) StopAet (&s_sndTabId[i]);
    if (s_sndPanelId != 0) StopAet (&s_sndPanelId);
    if (s_sndListInId != 0) StopAet (&s_sndListInId);
    SoundStopRows ();
    s_sndLive = false;
    s_seListPlaced = false;   // next visit places the list again
    s_sndGuardLogged = false;
    s_sndDispLogged = false;
    s_sndWantConfirm = false;
    s_sndExitPending = false;
    s_sndAppear = 1.0f;
    s_sndStartAppear = false;
    s_sndPrevPending = false;
    s_sndPrevTries = 0;
    s_sndChooserFrames = 0;
}

// After the game's own R3 (shared-slot cycle) has run: rebuild the tabs and the
// "Current Config" plate the way the PS4 handler does (sound_type_01..04 plus
// sound_custom) and hand the chooser back instead of the dead half-closed list.
static void SoundRebuildAfterR3 () {
    SoundStopRows ();
    SoundPlayTabs (s_sndCat);
    if (s_sndPanelId != 0) StopAet (&s_sndPanelId);
    s_sndPanelId = aet::PlayLayer (0x4FB, 6, "sound_custom", 1);
    s_sndStartAppear  = true;
    s_sndSnap         = true;
    // The game's R3 closes the list and drops us into the chooser, which this
    // port keeps invisible -- that is the "invisible prompt" the player had to
    // press A on. Confirm it ourselves, exactly like the screen entry does, so
    // the list reopens straight away on the new preset.
    s_sndWantConfirm  = true;
    s_sndExitPending  = false;
    s_sndChooserFrames = 0;
    /* WriteLog ("[SNDT] R3 shared-slot applied (reopening list)\n") */;
}

// The chooser's own key-9 (B) exit path, verbatim from FUN_007a0de0:
// interface at *(*(obj+8)+0x938), vtable +0x38(iface,1), obj+0x1d = 1, SE.
static void soundChooserExit (u64 obj) {
    u64 owner = *(u64 *)(obj + 8);
    if (owner > 0x1000000ull && owner < 0x8000000000ull) {
        u64 iface = *(u64 *)(owner + 0x938);
        if (iface > 0x1000000ull && iface < 0x8000000000ull) {
            u64 vt = *(u64 *)iface;
            if (vt > 0x1000000ull && vt < 0x8000000000ull) {
                void (*closeFn) (u64, i32) = *(void (**) (u64, i32)) (vt + 0x38);
                if (closeFn) closeFn (iface, 1);
            }
        }
    }
    *(u8 *)(obj + 0x1d) = 1;
    PlaySeWrapped ("se_ft_sys_cansel_01", 1.0f);
    /* WriteLog ("[SNDT] chooser exit (B)\n") */;
}

// The chooser pass (0x79de20) marks the screen as up. Its mode 0 is a rebuild
// and must NOT tear our rows down (that was the freeze path); only mode 4 ends
// the screen, plus the explicit unload hook.
HOOK_DEFINE_TRAMPOLINE(SoundMenuPassHook) {
    static void Callback (u64 a1, i32 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7, u64 a8) {
        s_probeFrame++;
        s_probeSubSeen = s_probeFrame;
        if (a1 > 0x1000000ull) {
            if (a2 == 1 || a2 == 2) {
                if (!s_sndLive) {
                    s_sndLive = true;
                    s_sndCat = 0;
                    s_sndWantConfirm = true;
                    s_sndChooserFrames = 0;
                    s_sndStartAppear = true;
                    s_sndSnap = true;
                    // In this pass a1 is the sound object itself (the pass call
                    // sites hand it x0 = *(wrapper+8)), not a task wrapper.
                    if (a1 >= 0x1000000ull && a1 < 0x8000000000ull) {
                        *(i32 *)(a1 + 0x10) = 0;   // chooser state: never inherit 1
                        *(i32 *)(a1 + 0x14) = 0;   // pass mode bookkeeping too
                        *(u8 *) (a1 + 0x1f) = 0;
                    }
                    for (int k = 0; k < 4; k++) s_sndSeCount[k] = 0;   // rows are rebuilt
                    s_sndSeSrc = -1;
                    SoundPlayTabs (s_sndCat);
                    // WHY THE SE NAMES NEVER APPEAR -- the engine's own display
                    // for this screen is FUN_0079f230, and it bails before
                    // drawing ANY name unless all of these hold:
                    //   * *(this+8)+0x8f8  (the manager) is non-null
                    //   * this+0x14 != 1
                    //   * the row vector this+0x68..0x70 is NOT empty
                    //     (`ldp x8,x9,[x19,#104]; cmp x9,x8; b.eq bail`)
                    // then it walks that vector, builds
                    // p_custom_sound_menu_%02d_c + p_sound_name_txt_01/02_c per
                    // entry and draws with GetLangFont(0x12). Our port drives the
                    // sound object's own widget (obj+0x80) instead, so if the
                    // vector is empty the engine draws nothing at all and only our
                    // plates are on screen -- exactly what we see. One line, once
                    // per visit, so the next run says which guard it is.
                    if (!s_sndGuardLogged) {
                        s_sndGuardLogged = true;
                        u64 mgr = *(u64 *)(a1 + 8);
                        // a1+0x140 is the std::string the display hands to the
                        // comp resolver (`bl 0x71c870`) -- if it still holds the
                        // NSW name, the display resolves nothing and draws no
                        // row names at all, no matter what the guards say.
                        const u8 *s = (const u8 *)(a1 + 0x140);
                        char nameBuf[40] = { 0 };
                        if ((s[0] & 1) == 0) {
                            int len = s[0] >> 1;
                            if (len > 0 && len < 32) memcpy (nameBuf, s + 1, (size_t)len);
                        } else {
                            u64 p = *(u64 *)(s + 16);
                            if (p >= 0x1000000ull && p < 0x8000000000ull) {
                                const char *q = (const char *)p;
                                for (int i = 0; i < 32 && q[i]; i++) nameBuf[i] = q[i];
                            }
                        }
                        /* WriteLog ("[SNDX] disp: mgr=%p m8f8=%p vec=%p..%p mode14=%d lst='%s' widgetN=%u\n",
                                  (void *)mgr,
                                  (void *)(mgr != 0 ? *(u64 *)(mgr + 0x8f8) : 0),
                                  (void *)*(u64 *)(a1 + 0x68), (void *)*(u64 *)(a1 + 0x70),
                                  *(i32 *)(a1 + 0x14), nameBuf,
                                  (unsigned)SndWidgetCount (a1 + 0x80)) */;
                    }
                    // "Current Config" panel (the four set plates). The engine
                    // normally plays it from the pass mode block as
                    // custom_sound_menu_arcade/_mix; on a re-entry that play can
                    // be skipped, leaving the right side empty. Play the PS4
                    // comp ourselves so it is there every time.
                    if (s_sndPanelId != 0) StopAet (&s_sndPanelId);
                    s_sndPanelId = aet::PlayLayer (0x4FB, 6, "sound_custom", 1);
                    /* WriteLog ("[SNDT] sound screen up, confirm queued\n") */;
                }
            } else if (a2 == 4) {
                if (s_sndLive) SoundStopAll ();
            }
        }
        Orig (a1, a2, a3, a4, a5, a6, a7, a8);
    }
};

// The button-FX screen's OWN display (FUN_0079F230). Nothing hooks it today, and
// it is the only place that draws the SE names: per entry of the vector at
// this+0x68 it builds `p_custom_sound_menu_%02d_c`, picks
// `p_sound_name_txt_01_c` (unselected) or `_02_c` (selected) by comparing the
// entry with [this+0x150], then GetLangFont(0x12, lang) + flags 0x28 + res 0xE +
// prio 0xC + DrawTextA. Its per-entry helper FUN_0079F590 always returns 1, so
// once it is entered the draws happen -- unless it bails first:
//     *(this+8)+0x8f8 == 0        -> return
//     *(this+0x14) == 1           -> return
//     this+0x68 .. this+0x70 empty-> return
// The probe inside the pass showed all three passing at ENTRY time, yet no
// `[GOPT] anchor p_custom_sound_menu_..` ever appears, so the display is either
// never called or sees a different this/mode on the frames that matter. This
// hook is here to answer exactly that, once per visit.
// The four SE names of the button-FX screen, drawn by us.
//
// The engine's own display (0x79F230) runs and every guard passes -- its loop
// walks the four categories with valid arguments (probed: entries 0,1,2,3 and
// four builder calls per frame) -- yet nothing appears. Its draw goes through
// GetLangFont(font, 0x12, langSpecific = true), and that language-specific face
// is plainly not loaded while the customize screen is up, so the run goes
// nowhere. Its two anchors are already aliased onto the pack's own
// p_sound_set01..04_c by the anchor hooks.
//
// So take the strings from the game's own per-category builder -- the very
// function that display calls (FUN_0079F590) -- and draw with the faces that ARE
// loaded, at the p_sound_set%02d_c nodes of the panel comp we play.
static const char *SsData (u64 p);   // reads a libc++ string (defined below)

// The engine's own text runs -- the button-FX display's four SE names among them
// -- ask for the LANGUAGE face (GetLangFont(font, 0x12, true)), and while the
// customize screen is up that face comes back with rawfont == 0, so the run
// draws nothing at all. SetArgsFont (0x219800) is the one funnel every text run
// goes through, so swap in a loaded face there and let the engine keep its own
// positions, strings, flags and colours.
HOOK_DEFINE_TRAMPOLINE (SetArgsFontFixHook) {
    static void Callback (void *args, void *font) {
        if (font != nullptr && *(void **)((u8 *)font + 8) == nullptr) {
            static FontInfo s_fix;
            static bool s_fixOk = false;
            if (!s_fixOk) {
                s_fixOk = true;
                diva_ftui::GetFont (&s_fix, (diva_ftui::FontId)0x12);
                if (s_fix.rawfont == nullptr) diva_ftui::GetFont (&s_fix, (diva_ftui::FontId)0x13);
            }
            if (s_fix.rawfont != nullptr) {
                static int n = 0;
                if (n < 4) { n++; /* WriteLog ("[SNDX] font fix: the lang face had no rawfont\n") */; }
                font = &s_fix;
            }
        }
        Orig ((void *)args, font);
    }
};
inline FUNCTION_PTR (bool, AetAlive,        0x220010, i32);

// Fired from StrArray for every SE name the game resolves (the four SE-name call
// sites: btn / slide / chain-slide / slider-touch). Collected in the order the
// game walks its list -- which is the row order of this screen -- and keyed by
// the SE id so a re-ask for a row we already have is dropped.
extern "C" void SndSeNameSnoop (int src, int id, const char *name) {
    if (!s_sndLive || src < 0 || src > 3) return;
    if (name == nullptr || name[0] == 0) return;
    int &n = s_sndSeCount[src];
    for (int i = 0; i < n; i++)
        if (s_sndSeId[src][i] == id) return;
    if (n >= 64) return;
    s_sndSeId[src][n] = id;
    strncpy (s_sndSeName[src][n], name, 39);
    s_sndSeName[src][n][39] = 0;
    if (n < 8) /* WriteLog ("[SFN] src=%d row %d id=%d '%s'\n", src, n, id, name) */;
    n++;
}

// The active tab is whichever source the game actually enumerated; the four are
// never all populated for one visit.
static const char *SndSeNameForRow (int idx) {
    if (idx < 0) return nullptr;
    if (s_sndSeSrc < 0 || s_sndSeCount[s_sndSeSrc] <= idx) {
        int best = -1;
        for (int k = 0; k < 4; k++)
            if (s_sndSeCount[k] > 0 && (best < 0 || s_sndSeCount[k] > s_sndSeCount[best])) best = k;
        if (best != s_sndSeSrc) {
            s_sndSeSrc = best;
            if (best >= 0)
                /* WriteLog ("[SFN] rows labelled from src=%d (%d names)\n", best, s_sndSeCount[best]) */;
        }
    }
    if (s_sndSeSrc < 0 || idx >= s_sndSeCount[s_sndSeSrc]) return nullptr;
    return s_sndSeName[s_sndSeSrc][idx];
}

// One text run with the arg block this screen's own draws use (the same shape
// the info-panel value rows use).
static void SndDrawText (const char *txt, float x, float y, float size,
                         u32 colour, u32 prio, u32 flags, u32 fontId, float maxW) {
    if (txt == nullptr || txt[0] == 0 || txt[0] == '?') return;
    // Squeeze WIDTH only: the height stays, the glyphs compress until the name
    // fits the plate (that is what the game's own names look like on long SEs).
    float sizeX = size, sizeY = size;
    if (maxW > 10.0f) {
        float est = (float)strlen (txt) * size * kSndCharW;
        if (est > maxW) {
            sizeX = size * (maxW / est);
            if (sizeX < size * 0.55f) sizeX = size * 0.55f;   // don't squash into mush
        }
    }
    FontInfo face;
    diva_ftui::GetLangFont (&face, (diva_ftui::FontId)fontId, true);
    if (face.rawfont == nullptr) diva_ftui::GetLangFont (&face, (diva_ftui::FontId)0x12, true);
    if (face.rawfont == nullptr) return;
    if (!(size >= 6.0f && size <= 140.0f)) { sizeX = sizeY = 24.0f; }   // also rejects NaN
    diva_ftui::SetFontSize (&face, sizeX, sizeY);

    alignas(8) u8 args[0x180] = { 0 };
    CustDefaultDrawParams (args);
    CustSetArgsFont (args, &face);
    *(u32 *)(args + 0x04) = colour;
    *(u32 *)(args + 0x20) = prio;
    *(f32 *)(args + 0x30) = x;  *(f32 *)(args + 0x34) = y;
    *(f32 *)(args + 0x38) = x;  *(f32 *)(args + 0x3C) = y;
    CustSetArgsResMode (args, 0xe);
    diva_ftui::DrawTextFmt (reinterpret_cast<DrawParams *>(args), flags, "%s", txt);
}

// Names are resolved here, in the update phase: the engine's own SFX screen does
// exactly this in its update (its getter formats a string-table key and looks it
// up), and doing it from the display pass wedged the screen.
//
//   panel: entry comes from the four-row vector at obj+0x68, the id from the
//          table at obj+0x48 -- the same two reads the engine's own panel loop
//          (0x79f598) makes.
//   rows:  the item index within the current category is the SE id.
static void SndResolveNames (u64 obj, int base, int total) {
    // Names come from the MOD's own tables -- the same place this screen takes
    // them from (str_array.toml [btn_se], keyed by SE id, with the plain string
    // map keyed by str id = seId + 0x6A as the fallback).  The engine's own
    // getter (FUN_0079f850) cannot be used: its resolver runs through our
    // StrArray hooks and deadlocks when invoked from a mod hook -- proven on
    // device (the [SFN2] line printed, the getName line after it never did).
    static int missLog = 0;

    // Panel: the four selected SE ids, from the table at obj+0x48.  Device log:
    // tab = 24,1,8,0 for categories with 25/7/18/2 items -- real ids.
    u64 tabp = *(u64 *)(obj + 0x48);
    if (tabp >= 0x1000000ull && tabp < 0x8000000000ull) {
        const i32 *tab = (const i32 *)tabp;
        for (int i = 0; i < 4; i++) {
            s_panelName[i][0] = 0;
            i32 id = tab[i];
            const char *nm = StrArray::seNameById (i, id);
            if (nm == nullptr) nm = StrArray::strById (kSeStrBase[i] + id);
            if (nm == nullptr) nm = StrArray::engineStr (kSeStrBase[i] + id);   // engine table, direct read
            if (nm != nullptr && nm[0] != 0) {
                strncpy (s_panelName[i], nm, 39);
                s_panelName[i][39] = 0;
            } else if (missLog < 8) {
                missLog++;
                /* WriteLog ("[SFN3] panel %d: no name for seId=%d (str %d)\n", i, id, id + 0x6A) */;
            }
        }
    }

    // Rows: the item index inside a category is the SE id.
    if (s_rowNameCat != s_sndCat) {
        for (int i = 0; i < 64; i++) s_rowNameOk[i] = 0;
        s_rowNameCat = s_sndCat;
    }
    for (int sl = 0; sl < kSndSlots; sl++) {
        int idx = base + sl;
        if (idx < 0 || idx >= total || idx >= 64 || s_rowNameOk[idx]) continue;
        const char *nm = StrArray::seNameById (s_sndCat, idx);
        if (nm == nullptr) nm = StrArray::strById (kSeStrBase[s_sndCat] + idx);
        if (nm == nullptr) nm = StrArray::engineStr (kSeStrBase[s_sndCat] + idx);   // engine table, direct read
        if (nm != nullptr && nm[0] != 0) {
            if (missLog < 12) {
                missLog++;
                /* WriteLog ("[SFN4] row idx=%d seId=%d str=%d -> '%s'\n", idx, idx, idx + 0x6A, nm) */;
            }
            strncpy (s_rowName[idx], nm, 39);
            s_rowName[idx][39] = 0;
            s_rowNameOk[idx] = 1;
        }
    }
}

// Display-pass entry for the panel names (same slot the top menu's preset plate
// uses).  NOTHING in here may log: DrawPresetPlateText -- which works on device
// -- never does, and logging from inside a draw pass is what wedged the screen
// in v125/v126.
static void SndPanelTick () {
    SoundDrawPanelNames (s_sndTickObj);

    // Row names, on the plates: same geometry and alpha as the plate they belong
    // to, so they slide and fade with it.
    for (int s = 0; s < kSndSlots; s++) {
        int idx = s_sndTickBase + s;
        if (idx < 0 || idx >= s_sndTickTotal || idx >= 64 || !s_rowNameOk[idx]) continue;
        float p = (float)s + s_sndTickFrac;
        float a = SndSlotAlphaAt (p) * s_sndTickEase;
        if (a <= 0.01f) continue;
        u32 alpha = (u32)(a * 255.0f);
        if (alpha > 255) alpha = 255;
        // Same glyph size on every row; the selected row only travels left, with
        // the wider edge of its highlighted plate.
        const bool  sel = (s == kSndSelSlot);
        SndDrawText (s_rowName[idx],
                     kSndSlotX + kSndStepX * p + s_sndTickOffX - kSndRowLeft
                         - (sel ? kSndSelLeftShift : 0.0f),
                     kSndSlotY + kSndStepY * p + s_sndTickOffY - kSndRowSize * 0.55f + kSndRowDrop,
                     kSndRowSize, (alpha << 24) | 0x00FFFFFFu, 0x0C, 0x01, 0x13,
                     kSndRowMaxW);
    }
}

// The four "Current Config" rows.  The engine draws them itself, but only via
// the hash-keyed lookups 0x71cc80/0x71cbb0, which the alias hooks in this file
// never see -- so it bails and the rows stay empty.  Position and size come from
// the plates themselves (p_sound_set01..04_c of the sound_custom comp, h 34);
// the id per row is table[row] at obj+0x48 -- exactly what the engine's own loop
// at 0x79f598 reads -- and the name from the engine's getter FUN_0079f850.
static void SoundDrawPanelNames (u64 obj) {
    if (obj < 0x1000000ull || s_sndPanelId == 0 || !AetAlive (s_sndPanelId)) return;
    // BISECT: the id table is not read in this build -- whether obj+0x48 is even
    // the id table is one of the things still unproven, and it must not gate the
    // draw test.  (It is read again next build, via the getter.)

    AetComposition comp;
    GetComposition (&comp, s_sndPanelId);

    for (int i = 0; i < 4; i++) {
        char key[24];
        snprintf (key, sizeof key, "p_sound_set%02d_c", i + 1);
        auto it = comp.find (ToLibcxxString (key));
        if (it == comp.end ()) continue;
        const AetLayoutData &n = it->second;

        static const char *const kProbe[4] = { "1", "2", "3", "4" };
        const char *txt = (s_panelName[i][0] != 0) ? s_panelName[i] : kProbe[i];
        // Right-hand rows: the position the port always used -- the node's own
        // position, untouched.  (Only the font got bolder/bigger.)
        float maxW = (n.width > 60.0f && n.width < 1200.0f) ? n.width - 24.0f : 0.0f;
        SndDrawText (txt, n.position.x, n.position.y,
                     kSndPanelSize, 0xFFFFFFFF, 0x0C, 0x28, 0x13, maxW);
    }
}

// ---------------------------------------------------------------------------
// One-shot SFX diagnostic (v120). Bounded: a handful of lines, once per visit.
// Answers, in one screen visit, the three things the port still guesses at:
//   * what the engine's list widget (obj+0x80) actually holds -- cursor, count,
//     and the vector at +0x10, which is where the per-row ids must live;
//   * which nodes the "Current Config" panel comp really has (the PS4 pack puts
//     p_sound_set01..04_c there -- the eboot reads its row positions from them),
//     and where they sit;
//   * which node names the played list comp (sound_list_loop) carries and at what
//     positions -- the eboot binds the row text to p_sound_name%02d_lt.
static void SndDumpProbe (u64 obj) {
    static bool done = false;
    if (done) return;
    done = true;

    u64 w = obj + 0x80;
    /* WriteLog ("[SFD] obj=%p panel=%d list=%d cur=%d total=%d\n",
              (void *)obj, s_sndPanelId, s_sndListId,
              *(i32 *)(w), *(i32 *)(w + 0x0C)) */;
    for (int i = 0; i < 14; i++)
        /* WriteLog ("[SFD] w+%02X = %08llx\n", i * 8, (unsigned long long)*(u64 *)(w + i * 8)) */;
    u64 v = *(u64 *)(w + 0x10);
    if (v > 0x1000000ull && v < 0x8000000000ull) {
        char b[200]; int bp = 0;
        for (int i = 0; i < 10 && bp < 150; i++)
            bp += snprintf (b + bp, sizeof b - bp, "%08x ", *(u32 *)(v + i * 4));
        /* WriteLog ("[SFD] vec@%p: %s\n", (void *)v, b) */;
    }

    const i32 ids[2] = { s_sndPanelId, s_sndListId };
    const char *tags[2] = { "panel", "list" };
    for (int k = 0; k < 2; k++) {
        if (ids[k] == 0 || !AetAlive (ids[k])) continue;
        AetComposition c;
        GetComposition (&c, ids[k]);
        int n = 0;
        for (auto it = c.begin (); it != c.end () && n < 18; ++it, ++n)
            /* WriteLog ("[SFD] %s[%02d] '%s' x=%.0f y=%.0f h=%.0f\n", tags[k], n,
                      it->first.c_str (),
                      it->second.position.x, it->second.position.y, it->second.height) */;
    }
    // SoundDrawPanelNames (obj);   // OFF (bisect)
}

HOOK_DEFINE_TRAMPOLINE (SoundDisplayProbeHook) {
    static void Callback (u64 a1) {
        // Device log: `[SNDX] disp enter: ... grd2=1 ...` -- the display IS
        // called, the manager and the four-entry vector are fine, and it bails
        // only on the mode word (`ldr w8,[x0,#20]; cmp w8,#1; b.eq <epilogue>`,
        // epilogue confirmed at 0x79F4A0). The function never writes that word
        // (no store to +0x10/+0x14/+0x18 in 0x79F230..0x79F4C0), so hand it a 0
        // for the call and put the engine's value straight back.
        if (s_sndLive && a1 >= 0x1000000ull) {
            if (!s_sndDispLogged) {
                s_sndDispLogged = true;
                i32 *v = (i32 *)*(u64 *)(a1 + 0x68);
                u64 e = *(u64 *)(a1 + 0x70);
                int n = (v != nullptr && (u64)v < e) ? (int)((e - (u64)v) >> 2) : 0;
                /* WriteLog ("[SNDX] disp: mode14=%d n=%d e=%d,%d,%d,%d tab=%p sel150=%d\n",
                          *(i32 *)(a1 + 0x14), n,
                          n > 0 ? v[0] : -1, n > 1 ? v[1] : -1,
                          n > 2 ? v[2] : -1, n > 3 ? v[3] : -1,
                          (void *)*(u64 *)(a1 + 0x48), *(i32 *)(a1 + 0x150)) */;
            }
            if (*(i32 *)(a1 + 0x14) == 1) {
                *(i32 *)(a1 + 0x14) = 0;
                Orig (a1);
                *(i32 *)(a1 + 0x14) = 1;
                return;
            }
        }
        Orig (a1);
        // The engine's own draw of the four names is the one to rely on: its
        // anchors (`p_sound_name_txt_0N_c`) are aliased onto the pack's
        // `p_sound_set0N_c`, which resolve in the scene's anchor map, and its
        // font has a rawfont. Our own draw cannot work anyway -- the nodes are
        // not in the comp of the panel layer we play (`[SNDN] node .. NOT in the
        // panel comp`).
    }
};

// NOTE: the probe that used to sit on FUN_0079F590 is gone on purpose. The
// display reads THAT function's return value and skips the entry when it is 0
// (`tbz w0,#0, 0x79f468`), and the wrapper came back 0 for every entry -- so the
// loop logged its arguments (the tell-tale `nameArgs` lines) and then skipped
// every draw, which is why not one `p_custom_sound_menu_..` lookup ever showed
// up. Wrapping a value-returning engine function to "just log" is not safe here;
// it has to pass the result through exactly, and the ABI of `(u64,i32,i32,u64)`
// returning i32 does not survive the trampoline.

// FUN_007a0de0 rewritten: the game sits here waiting for key 10 (A) before it
// opens the category's list -- the invisible prompt. We perform that press
// ourselves, in this handler's own context and order:
//     IsButtonDown(10) -> FUN_0079e380(obj); obj+0x10 = 1;
// and then skip Orig for that frame, exactly like the game's own branch.
HOOK_DEFINE_TRAMPOLINE(SoundChooserInputHook) {
    static void Callback (u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7, u64 a8) {
        if (a1 > 0x1000000ull && a1 < 0x8000000000ull) {
            u64 obj = *(u64 *)(a1 + 8);
            // R3 (key 16): the game's shared-slot action, handled further down
            // this same function. Swallow it so the screen cannot be left in the
            // half-switched state our port does not rebuild.
            // R3: act on the EDGE only (the game tests it as a level, so a held
            // button would cycle the slot every frame). On the edge frame the
            // game's own handler runs and cycles the slot; after Orig we rebuild
            // the tabs/panel. While held, swallow so nothing repeats.
            void *isR3 = Is_GetInputState (0);
            bool r3 = isR3 != nullptr && Is_ButtonTapped (isR3, 16, 0);
            bool r3Edge = r3 && !s_prevR3;
            s_prevR3 = r3;
            if (r3 && !r3Edge) return;
            if (r3Edge) s_r3Acted = true;
            if (s_sndLive && obj >= 0x1000000ull && *(i32 *)(obj + 0x10) == 0)
                SoundStopRows ();       // chooser is up: the list is closed
            if (s_sndLive && s_sndExitPending && obj >= 0x1000000ull &&
                *(i32 *)(obj + 0x10) == 0) {
                soundChooserExit (obj);
                s_sndExitPending = false;
                return;
            }
            if (s_sndLive && obj >= 0x1000000ull && *(i32 *)(obj + 0x10) == 0) {
                if (s_sndChooserFrames < 1000) s_sndChooserFrames++;
                // Let the chooser pass run a few frames first: it is what plays
                // the four config tiles (the "Current Config" panel). Confirming
                // on the very first frame left them unplayed after a re-entry.
                if (s_sndWantConfirm && s_sndChooserFrames >= 3) {
                    *(i32 *)(obj + 0x60) = s_sndCat;   // chooser cursor = category
                    // Exactly the game's own key-10 branch (FUN_007a0de0):
                    // FUN_0079e380 = pass mode 3 (the tile-out animation) + SE,
                    // then the state flag. The engine opens the list once the
                    // tile animation ends; skipping mode 3 is what made the
                    // re-entry lose the right-hand panel.
                    SndPassMode (obj, 3);
                    *(i32 *)(obj + 0x10) = 1;
                    s_sndWantConfirm = false;
                    s_sndStartAppear = true;
                    s_sndSnap = true;
                    // The eboot's list-open path (FUN_00675aa0, mode 0) plays
                    // this wipe right before the rows are built.
                    PlaySeWrapped ("sel_wipe04", 1.0f);
                    /* WriteLog ("[SNDT] confirm cat=%d (chooser rewritten)\n", s_sndCat) */;
                    return;
                }
            }
        }
        Orig (a1, a2, a3, a4, a5, a6, a7, a8);
        if (s_r3Acted) { s_r3Acted = false; SoundRebuildAfterR3 (); }
    }
};

// FUN_007a19a0 rewritten: the list's key handler. L1/R1 (game keys 11/12)
// leave the list the same way key 9 (B) does -- FUN_00728b80(obj+0x190, 0)
// switches the interface back to the chooser, FUN_00608f50(3) drops the row
// layer family -- and the chooser hook then confirms the new category. A
// (key 10) replays the preview. Up/down, commit, save and B stay the game's.
// Diagnostic: log every engine SE call while the sound screen is up, with its
// result. This is what tells us why a preview returns 0.
static int s_sndSeLog = 0;
HOOK_DEFINE_TRAMPOLINE(SndSeLogHook) {
    static i32 Callback (i32 queue, const char *name, float volume) {
        i32 r = Orig (queue, name, volume);
        if (r != 0) s_sndSePlayed = true;
        if (s_sndLive && s_sndSeLog < 80) {
            s_sndSeLog++;
            /* WriteLog ("[SNDSE] q=%d '%s' v=%.2f -> %d\n", queue,
                      name ? name : "(null)", volume, r) */;
        }
        return r;
    }
};

HOOK_DEFINE_TRAMPOLINE(SoundListInputHook) {
    static void Callback (u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6, u64 a7, u64 a8) {
        u64 obj = 0;
        bool aTap = false;
        if (a1 > 0x1000000ull && a1 < 0x8000000000ull) {
            obj = *(u64 *)(a1 + 8);
            if (s_sndLive && obj >= 0x1000000ull) {
                s_probeSubSeen = ++s_probeFrame;   // the screen is alive
                s_sndSePlayed = false;             // per-frame SE probe
                u64 w = obj + 0x80;
                u32 vis = *(u32 *)(w + 0x80);
                i32 anim = *(i32 *)(w + 0x94);
                // The scroll widget plays its own cue on every cursor move
                // (FUN_0014c1b0 -> PlaySoundEffect(1, ...)) on top of the item
                // preview -- that is the second sound. widget+0x58: bit0 = use
                // the external string at widget+0x60, bit1 = play the built-in
                // one. Silence both; the item preview is the only sound.
                u8 seFlags = *(u8 *)(w + 0x58);
                if (seFlags & 2) *(u8 *)(w + 0x58) = seFlags & (u8)~2;
                if (seFlags & 1) *(u64 *)(w + 0x60) = 0;
                void *is = Is_GetInputState (0);
                if (is != nullptr && vis > 0 && anim == -1) {
                    // Edge detection on the game's own key levels: one step per
                    // press, no repeat while held.
                    // Categories on the D-pad left/right (game keys 5/6), not L1/R1.
                    bool lDown = Is_ButtonTapped (is, 5, 0);
                    bool rDown = Is_ButtonTapped (is, 6, 0);
                    bool aDown = Is_ButtonTapped (is, 10, 0);
                    bool left  = lDown && !s_prevL;
                    bool right = rDown && !s_prevR;
                    aTap = aDown && !s_prevA;
                    s_prevL = lDown; s_prevR = rDown; s_prevA = aDown;
                    bool bDown = Is_ButtonTapped (is, 9, 0);
                    bool bEdge = bDown && !s_prevB;
                    s_prevB = bDown;
                    // R3 (key 16) = the game's shared-slot action: FUN_0079ea80
                    // applies the slot and CLOSES the list (FUN_00728b80), which
                    // the port does not rebuild -- the list vanished and the tabs
                    // stayed. Swallow it here like the other keys we own.
                    bool r3Down = Is_ButtonTapped (is, 16, 0);
                    bool r3Edge = r3Down && !s_prevR3;
                    s_prevR3 = r3Down;
                    if (r3Down && !r3Edge) return;  // held: already acted
                    if (r3Edge) s_r3Acted = true;   // game cycles the slot in Orig
                    if (left || right) {
                        int c = (s_sndCat + (right ? 1 : -1) + 4) & 3;
                        s_sndCat = c;
                        for (int k = 0; k < 4; k++) s_sndSeCount[k] = 0;   // new tab, new list
                        s_sndSeSrc = -1;
                        *(i32 *)(obj + 0x60) = c;         // category the list filler reads
                        // FUN_0079f650 is what the game itself calls when the
                        // list opens (FUN_007a18a0): refills the scroll widget
                        // for the category and previews it. No interface
                        // switching, so the screen cannot disappear.
                        SndBuildList (obj, 1);
                        SoundPlayTabs (c);
                        SoundStopRows ();
                        s_sndStartAppear = true;  // same entrance as on open
                        s_sndSnap = true;         // start the drum at the saved row
                        // FUN_00675aa0 mode 0 (the rows rebuild the L1/R1 branch
                        // calls) ends with PlaySoundEffect(1, "sel_wipe04", 1.0)
                        // -- the same wipe the entry confirm plays. That is the
                        // category-switch sound; se_ft_sys_select_01 is not in
                        // this game's loaded SE bank (accepted but silent).
                        PlaySeWrapped ("sel_wipe04", 1.0f);
                        /* WriteLog ("[SNDT] dpad L/R -> cat %d (entries=%d, rows=%d)\n", c,
                                  SndWidgetCount (obj + 0x80), *(i32 *)(w + 0x0C)) */;
                        return;
                    }
                    if (bEdge) {
                        // One B leaves the whole screen. The game's own
                        // list-back only returns to the (invisible) category
                        // chooser, so do the chooser's exit branch here:
                        // close the sound-screen interface and mark the task.
                        *(i32 *)(obj + 0x10) = 0;
                        soundChooserExit (obj);
                        SoundStopAll ();
                        /* WriteLog ("[SNDT] B in list -> screen closed\n") */;
                        return;
                    }
                }
                // Our own 13 plates used to be played here because the NSW list
                // comp resolved to nothing. Now that `custom_sound_se_list` is
                // force-renamed to the pack's own `sound_list_loop` (log:
                // `se_list -> sound_list_loop id=418`) that comp draws the rows
                // ITSELF -- 13 row bases plus 13 baked name layers
                // (p_sound_list_baseNN_c / p_sound_nameNN_lt) -- at prio 9.
                // Our plates sit at prio 10/11, i.e. exactly ON TOP of it, so
                // they covered the names and the screen read as bare, nameless
                // pills. Leave the row art to the engine; SoundDrawRows stays
                // below, unreferenced, in case the comp ever fails to resolve.
                SoundDrawRows (obj);   // the engine's list comp alone draws nothing
            }
        }
        // A queues the preview; SoundServicePreview starts it on the next
        // frame, once the game's own handler has released the previous cue
        // (PlaySoundEffect refuses to restart a cue that is still playing).
        Orig (a1, a2, a3, a4, a5, a6, a7, a8);
        if (s_r3Acted) { s_r3Acted = false; SoundRebuildAfterR3 (); }
        if (aTap) SoundPreview (obj);
        if (s_sndLive && obj >= 0x1000000ull) SoundServicePreview ();
    }
};

// Leaving the sound screen (the game's own unload/state-reset): drop every
// plate and tab we own so nothing is left floating over the customize menu.
HOOK_DEFINE_TRAMPOLINE(ButtonFxUnloadHook) {
    static void Callback(u64 a1) {
        StopAet (&soundListInId);
        Orig(a1);
        SoundStopRows ();      // rows only: this also runs on state changes
    }
};

HOOK_DEFINE_TRAMPOLINE(DestroyModuleSelectHook) {
    static void Callback(u64 This) {
        for (size_t i = 0; i < 18; i++) StopAet (&choiceListPackId[i]);
        Orig(This);
    }
};

HOOK_DEFINE_TRAMPOLINE(DestroyHairstyleSelectHook) {
    static void Callback(u64 This) {
        for (size_t i = 0; i < 18; i++) StopAet (&choiceListPackId[i]);
        Orig(This);
    }
};

HOOK_DEFINE_TRAMPOLINE(DestroyItemSelectHook) {
    static void Callback(u64 This) {
        for (size_t i = 0; i < 18; i++) StopAet (&choiceListPackId[i]);
        Orig(This);
    }
};

HOOK_DEFINE_TRAMPOLINE(ModulePreviewInitHook) {
    static u64 Callback(u64 a1) {
        for (size_t i = 0; i < 18; i++) StopAet (&choiceListPackId[i]);
        for (i32 i = 0; i < 10; i++) StopAet (&mdlPlateIndex[i]);
        for (i32 i = 0; i < 8; i++)
            for (i32 j = 0; j < 6; j++)
                StopAet (&mdlIconIndex[i][j]);
        StopAet (&charaListId);
        return Orig(a1);
    }
};

HOOK_DEFINE_TRAMPOLINE(HairstylePreviewInitHook) {
    static u64 Callback(u64 a1) {
        for (size_t i = 0; i < 18; i++) StopAet (&choiceListPackId[i]);
        return Orig(a1);
    }
};

HOOK_DEFINE_TRAMPOLINE(ItemPreviewInitHook) {
    static u64 Callback(u64 a1) {
        for (size_t i = 0; i < 18; i++) StopAet (&choiceListPackId[i]);
        return Orig(a1);
    }
};

HOOK_DEFINE_TRAMPOLINE(CustomizeSetLightingInfoHook) {
    static void Callback() {
        Orig();

        void *set  = light_set_get_by_id (0);
        void *rend = render_get ();

        light_set_type (set, 1);
        light_set_position (set, -0.2f, 0.39272901f, 0.70158201f);

        light_set_ambient (set, 0.07f, 0.07f, 0.07f, 1.0f);
        light_set_diffuse (set, 0.65f, 0.65f, 0.65f, 1.0f);
        light_set_specular (set, 0.8f, 0.8f, 0.8f, 0.8f);
        render_set_exposure (rend, 2.5f);
    }
};

bool CustomizeSelDestroy (u64 task) {
    StopAet (&footerButtonId);
    currentMenu  = -1;
    auto cmnMenu = (Task *)(exl::util::GetMainModuleInfo().m_Total.m_Start + 0x4d0ed0a8);
    if (cmnMenu->state != TaskState::RUNNING) {
        cmnMenu->request = TaskRequest::RUN;
        auto layer6C = aets->find(*(i32 *)((u64)cmnMenu + 0x6C));
        if (layer6C != aets->end()) layer6C->second.color.w = 1.0f;
        auto layer70 = aets->find(*(i32 *)((u64)cmnMenu + 0x70));
        if (layer70 != aets->end()) layer70->second.color.w = 1.0f;
    }
    u64 pvLoadData                = GetPvLoadData ();
    *(i32 *)(pvLoadData + 0x1D08) = -1;
    pvSel::unhide ();
    return false;
}

bool CustomizeSelLoop (u64 task) {
    InputType input = getInputType ();
    if (currentMenu != -1 && input != previousInputType) {
        previousInputType = input;

        std::string buf = "footer_button_";
        if (currentMenu + 1 < 10) buf += "0";
        buf += std::to_string(currentMenu + 1) + "_";
        if ((i32)input < 10) buf += "0";
        buf += std::to_string((u8)input);

        AetLayerArgs layer ("AET_NSWGAM_CUSTOM_MAIN", buf.c_str(), 26, AetAction::NONE);
        layer.play (&footerButtonId);
    }
    return false;
}

HOOK_DEFINE_TRAMPOLINE(GameOptionsLoopHook) {
    static void* Callback(u64 a1, i32 a2, bool a3) {
        if (a2 == 0) {
            StopAet (&optionTxt0Id);
            StopAet (&optionTxt1Id);
            StopAet (&optionTxt2Id);
            StopAet (&optionTxt3Id);
            StopAet (&optionTxt4Id);
            StopAet (&optionTxt5Id);
            StopAet (&optionTxt6Id);
            StopAet (&optionTxt7Id);
            StopAet (&optionTxt8Id);
            StopAet (&gameOptionsArrowsUpId);
            StopAet (&gameOptionsArrowsDownId);
            previousOption = -1;
        } else if (a2 == 1) {
            AetLayerArgs args ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_up", 0x10, AetAction::IN_LOOP);
            args.play (&gameOptionsArrowsUpId);
            AetLayerArgs bottomArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_down", 0x10, AetAction::IN_LOOP);
            bottomArgs.play (&gameOptionsArrowsDownId);
        } else {
            i32 selectedOption = *(i32 *)(a1 + 0x60);
            if (selectedOption != previousOption) {
                if (previousOption != -1) playOptionText (previousOption, AetAction::OUT_ONCE);
                playOptionText (selectedOption, AetAction::IN_LOOP);

                if (previousOption != -1) {
                    if (selectedOption == 0) {
                        auto layer = aets->find (gameOptionsArrowsUpId);
                        if (layer != aets->end()) {
                            AetLayerArgs topArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_up", 0x10, AetAction::IN_ONCE);
                            topArgs.play (&gameOptionsArrowsUpId);
                            AetLayerArgs bottomArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_down", 0x10, AetAction::SPECIAL_LOOP);
                            bottomArgs.play (&gameOptionsArrowsDownId);
                        }
                    } else if (selectedOption == 8) {
                        auto layer = aets->find (gameOptionsArrowsDownId);
                        if (layer != aets->end()) {
                            AetLayerArgs topArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_up", 0x10, AetAction::SPECIAL_LOOP);
                            topArgs.play (&gameOptionsArrowsUpId);
                            AetLayerArgs bottomArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_down", 0x10, AetAction::IN_ONCE);
                            bottomArgs.play (&gameOptionsArrowsDownId);
                        }
                    } else if (previousOption > selectedOption) {
                        AetLayerArgs topArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_up", 0x10, AetAction::SPECIAL_LOOP);
                        topArgs.play (&gameOptionsArrowsUpId);
                        AetLayerArgs bottomArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_down", 0x10, AetAction::LOOP);
                        bottomArgs.play (&gameOptionsArrowsDownId);
                    } else {
                        AetLayerArgs topArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_up", 0x10, AetAction::LOOP);
                        topArgs.play (&gameOptionsArrowsUpId);
                        AetLayerArgs bottomArgs ("AET_NSWGAM_CUSTOM_MAIN", "setting_menu_bg_arrow_down", 0x10, AetAction::SPECIAL_LOOP);
                        bottomArgs.play (&gameOptionsArrowsDownId);
                    }
                }

                previousOption = selectedOption;
            }
        }
        return Orig(a1, a2, a3);
    }
};

// Second anchor resolver (0x71c8f0(map, nameArg, nameArg)) used by the settings
// screen's row pass to place each row: the row plate is positioned at the slot
// the composition's anchor table gives for the name it is handed.
//
// This used to REWRITE that name from the NSW spelling (p_config_menu_01_c) to
// the PS4 one (p_config_list01_c) before the lookup. That was wrong and is the
// concrete cause of the rows not holding still: both arguments are the SAME
// std::string, so the rewrite also changed the name the resolver looks UP --
// and against the NSW component's own anchor table the PS4 spelling misses
// (device log 2026-11-22: every rewritten lookup came back res=0, MISS). A
// missed anchor means the row gets no position at all, which is why rows
// appeared for a frame and then went away and why the cursor moved without a
// row under it. The rewrite is gone; this hook is now log-only, so the next log
// says whether the NSW spelling itself resolves.
// Forward declaration: the alias table itself lives further down (it is shared
// by both anchor lookups -- see AnchorAliasLookupHook).
static void BuildAnchorAlias (const char *name, char *out, int cap);

// Button-config composites (defined further down, next to the play probe).
// The anchor resolver below needs the live ctrl_02 id: the controller's
// p_cnt_eff_* / p_cnt_img_line_c anchors are authored INSIDE ctrl_02 in the
// PS4 pack, while MEGA39's pass looks them up in config_ctrl's map and misses.
extern volatile i32 s_cfgCtrl02Id;

// The row-list object of the Game/Control list screen. FUN_00743a30 (the
// value pass) never runs on that screen, but the row-list INPUT handler
// (FUN_007432c0) does -- same object family, same +0x18 row BST. Captured
// there so the port can read each row's setting index.
static volatile u64 s_cfgListObj     = 0;
// Per-row anchor slot resolved by the engine's own row pass (the alias of
// p_config_menu_NN_c -> p_config_listNN_c). +0x40/+0x44 = x,y, +0x60 = scale.
static f32 s_cfgvX[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static f32 s_cfgvY[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static f32 s_cfgvS[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static volatile bool s_cfgvHave[8] = { false, false, false, false, false, false, false, false };

HOOK_DEFINE_TRAMPOLINE (ConfigAnchorLookupHook) {
    static u64 Callback (u64 map, u64 keyPtr, u64 strPtr) {
        // Alias here as well. This is the lookup the button-FX display uses for
        // the TEXT NODE it draws into (`bl 0x71c8f0` at 0x79F398 with the key
        // `p_sound_name_txt_01_c` / `_02_c`), and nothing else rewrote it: the
        // node missed, and the display then skips the draw outright (`cbz x25`
        // right after the call) -- which is why the names never appeared even
        // though the tile anchors resolved and the loop ran.
        if (strPtr != 0) {
            u8 *k0 = (u8 *)strPtr;
            const char *s0 = nullptr; int len0 = 0;
            if ((k0[0] & 1) == 0) { s0 = (const char *)(k0 + 1); len0 = k0[0] >> 1; }
            else {
                u64 q = *(u64 *)(k0 + 16);
                if (q >= 0x1000000ull && q < 0x8000000000ull) {
                    s0 = (const char *)q; len0 = (int)*(u64 *)(k0 + 8);
                }
            }
            if (s0 != nullptr && len0 > 0 && len0 < 40) {
                char nm0[40];
                memcpy (nm0, s0, (size_t)len0);
                nm0[len0] = 0;
                char al0[24];
                BuildAnchorAlias (nm0, al0, sizeof al0);
                if (al0[0] != 0) {
                    u8 lc[32] = { 0 };
                    int an = (int)strlen (al0);
                    lc[0] = (u8)(an << 1);
                    memcpy (lc + 1, al0, (size_t)an);
                    u64 r0 = Orig (map, keyPtr, (u64)lc);
                    static int na2 = 0;
                    if (na2 < 12) { na2++; /* WriteLog ("[GOPT] alias %s -> %s %s (cfg)\n", nm0, al0, r0 ? "HIT" : "MISS") */; }
                    // Row slot of the Game/Control list: `p_config_menu_NN_c`
                    // resolves to the PS4 row anchor. Keep its position/scale
                    // for the value draw (BcfgDrawValues).
                    if (r0 != 0 && strncmp (nm0, "p_config_menu_", 14) == 0 &&
                        nm0[14] >= '0' && nm0[14] <= '9' &&
                        nm0[15] >= '0' && nm0[15] <= '9') {
                        const i32 slot = (nm0[14] - '0') * 10 + (nm0[15] - '0');
                        const i32 row = (slot >= 1 && slot <= 8) ? slot - 1 : -1;
                        if (row >= 0) {
                            s_cfgvX[row] = *(volatile f32 *)(r0 + 0x40);
                            s_cfgvY[row] = *(volatile f32 *)(r0 + 0x44);
                            const f32 ns = *(volatile f32 *)(r0 + 0x60);
                            s_cfgvS[row] = (ns > 0.01f && ns < 8.0f) ? ns : 1.0f;
                            s_cfgvHave[row] = true;
                        }
                    }
                    if (r0 != 0) return r0;
                }
            }
        }
        u64 res = Orig (map, keyPtr, strPtr);
        // The controller's own anchors (p_cnt_eff_1..16, p_cnt_img_line_c) are
        // authored INSIDE ctrl_02 in the PS4 pack, but the button-config pass
        // looks them up with the row layer's key -- an NSW-only name whose play
        // fails, so every one of them MISSES and the controller never gets its
        // effect icons / connector line. Retry the same lookup against the live
        // ctrl_02 layer id (captured from the engine's own play).
        if (res == 0 && strPtr != 0 && s_cfgCtrl02Id != 0) {
            const u8 *k = (const u8 *)strPtr;
            const char *s = nullptr; int len = 0;
            if ((k[0] & 1) == 0) { s = (const char *)(k + 1); len = k[0] >> 1; }
            else {
                u64 q = *(const u64 *)(k + 16);
                if (q >= 0x1000000ull && q < 0x8000000000ull) {
                    s = (const char *)q; len = (int)*(const u64 *)(k + 8);
                }
            }
            if (s != nullptr && len > 8 &&
                (strncmp (s, "p_cnt_eff_", 10) == 0 ||
                 (len == 16 && strncmp (s, "p_cnt_img_line_c", 16) == 0))) {
                u64 r2 = Orig (map, (u64)(unsigned long long)(uintptr_t)&s_cfgCtrl02Id, strPtr);
                static int nq = 0;
                if (nq < 24) { nq++; /* WriteLog ("[GOPT] %.*s retry ctrl02 -> %llx\n",
                                               len, s, (unsigned long long)r2) */; }
                if (r2 != 0) return r2;
            }
        }
        if (strPtr != 0) {
            u8 *k = (u8 *)strPtr;
            if ((k[0] & 1) == 0) {                 // libc++ short string
                char *s = (char *)(k + 1);
                int len = k[0] >> 1;
                if (len > 0 && len < 24 && s[0] == 'p') {
                    // One line per UNIQUE anchor name: the info panel alone asks
                    // the same eight names every frame and used to eat the whole
                    // budget before the SFX/config screens were reached.
                    static char seen[160][24];
                    static int  seenN = 0;
                    bool dup = false;
                    for (int i = 0; i < seenN; i++)
                        if (strncmp (seen[i], s, (size_t)len) == 0 && seen[i][len] == 0) { dup = true; break; }
                    if (!dup && seenN < 160) {
                        memcpy (seen[seenN], s, (size_t)len);
                        seen[seenN][len] = 0;
                        seenN++;
                        // LR = the call site of the resolver: which UI element
                        // asks for this anchor (the hook is a bare jump, so x30
                        // still holds the game's return address).
                        u64 lr = 0;
                        __asm__ volatile ("mov %0, x30" : "=r" (lr));
                        u64 base = exl::util::GetMainModuleInfo ().m_Total.m_Start;
                        // map = the layer-composition map the lookup ran in:
                        // two anchors asking the same element live in different
                        // layers, so this tells us which layer object the
                        // button-config pass actually holds (p_cnt_eff_* are
                        // authored INSIDE ctrl_02, p_config_ctrl*_rc inside
                        // config_ctrl).
                        /* WriteLog ("[GOPT] anchor %s %s res=%llx map=%llx lr=%x\n", seen[seenN - 1],
                                  res ? "HIT " : "MISS", (unsigned long long)res,
                                  (unsigned long long)map, (unsigned)(lr - base)) */;
                    }
                }
            }
        }
        return res;
    }
};

// Anchor-name aliases. Every anchor lookup ends in FUN_00220650(map, string) --
// a std::map<std::string, layout> find, so the *name* can be rewritten there.
// The NSW build asks for names the FT PS4 customize pack does not have under
// that spelling, while the PS4 eboot draws the same elements with the pack's
// names (FUN_000c0550 / FUN_000c0e00):
//   "p_item_name%02d_c"  <- NSW  |  PS4 "p_custom%02d_c"   (Current Settings values)
//   "p_vp_num_%07d_c"    <- NSW  |  PS4 "p_info_vp%02d_c"  (Current VP digits)
// Only these exact families are rewritten; everything else passes through.
// Button-FX (sound) screen. MEGA39 draws the SE names itself, with the language
// font (`GetLangFont(font, 0x12, true)`, flags 0x28, res 0xE) -- but only when
// the anchor lookup succeeds; the `cbz` right after the lookup is what throws
// the draw away. The names come from the game's own GetStr(seId + 0x6A), so
// only the anchors have to be answered:
//   p_custom_sound_se_list_%02d_c   |  p_sound_name%02d_lt  (one per list row)
//   p_sound_name_txt_01_c / _02_c   |  p_sound_set01_c / p_sound_set02_c
//   p_custom_se_name_txt_c / _sel_c |  p_sound_set03_c / p_sound_set04_c
// (p_sound_set01..04_c is what the PS4 panel draw FUN_000c10c0 uses, same font,
// same flags 0x28.) Resolved out of the live binary with the file<-module bias
// of 0x2C0, over 0x740000..0x7D0000.
static void BuildAnchorAlias (const char *name, char *out, int cap) {
    out[0] = 0;
    if (strncmp (name, "p_custom_sound_se_list_", 23) == 0) {
        const char *p = name + 23;                 // "00_c"
        if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' &&
            strcmp (p + 2, "_c") == 0) {
            snprintf (out, cap, "p_sound_name%c%c_lt", p[0], p[1]);
        }
    } else if (strcmp (name, "p_sound_name_txt_01_c") == 0) {
        snprintf (out, cap, "p_sound_set01_c");
    } else if (strcmp (name, "p_sound_name_txt_02_c") == 0) {
        snprintf (out, cap, "p_sound_set02_c");
    } else if (strcmp (name, "p_custom_se_name_txt_c") == 0) {
        snprintf (out, cap, "p_sound_set03_c");
    } else if (strcmp (name, "p_custom_se_name_txt_sel_c") == 0) {
        snprintf (out, cap, "p_sound_set04_c");
    } else if (strncmp (name, "p_item_name_", 12) == 0) {
        const char *p = name + 12;                 // "01_c"
        if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' &&
            strcmp (p + 2, "_c") == 0) {
            snprintf (out, cap, "p_custom%c%c_c", p[0], p[1]);
        }
    } else if (strncmp (name, "p_config_menu_", 14) == 0) {
        // Settings-list ROW anchors. The NSW pack ships p_config_menu_01..09_c
        // (inside its own list comp); the PS4 custom pack has no p_config_menu
        // at all -- its ladder is p_config_list01..20_c, which the port already
        // uses for the same rows in the other resolver (AnchorLookupHook).
        // Device log [GOPT]: all eight lookups MISS, so the row text/value has
        // no anchor to land on.
        const char *p = name + 14;                 // "01_c"
        if (p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' &&
            strcmp (p + 2, "_c") == 0) {
            snprintf (out, cap, "p_config_list%c%c_c", p[0], p[1]);
        }
    } else if (strncmp (name, "p_vp_num_", 9) == 0) {
        // The number in the NSW name is the DECIMAL WEIGHT of the digit slot
        // (1, 10, 100, ... 1000000), not a slot index: the log shows
        // p_vp_num_0000001_c then p_vp_num_0000010_c for the same number.
        // PS4 slot 01 = units (rightmost), 02 = tens, ... (FUN_000c0550 draws
        // the last digit into p_info_vp01_c and walks left).
        const char *p = name + 9;                  // "0000010_c"
        int n = 0, digits = 0;
        while (p[digits] >= '0' && p[digits] <= '9' && digits < 9) {
            n = n * 10 + (p[digits] - '0');
            digits++;
        }
        if (digits == 7 && strcmp (p + 7, "_c") == 0) {
            int slot = 0, weight = 1;
            for (int v = n; v > 1; v /= 10) { weight *= 10; slot++; }
            if (n >= 1 && n <= 1000000 && weight == n && slot < 7) {
                snprintf (out, cap, "p_info_vp%02d_c", slot + 1);
            }
        }
    }
}

HOOK_DEFINE_TRAMPOLINE (AnchorAliasLookupHook) {
    static u64 Callback (u64 map, u64 strObj) {
        if (strObj == 0) return Orig (map, strObj);
        u8 *k = (u8 *)strObj;
        // libc++ string: short (SSO) or long. Long names matter here --
        // "p_custom_se_name_txt_c" is 23 chars and used to be skipped.
        int sLen = 0;
        const char *sSrc = nullptr;
        if ((k[0] & 1) == 0) {
            sLen = k[0] >> 1;
            sSrc = (const char *)(k + 1);
        } else {
            u64 p = *(u64 *)(k + 16);
            if (p >= 0x1000000ull && p < 0x8000000000ull) {
                sLen = (int)*(u64 *)(k + 8);
                sSrc = (const char *)p;
            }
        }
        if (sSrc != nullptr) {
            if (sLen > 0 && sLen < 40) {
                char name[40];
                memcpy (name, sSrc, (size_t)sLen);
                name[sLen] = 0;
                // Liveness tick for the top menu: the info panel asks for the
                // Current-Settings value anchors on every frame it draws, and it
                // draws only on the top menu. The preset label uses this to know
                // when it is allowed on screen (no AET id is ever queried).
                if (strncmp (name, "p_item_name_0", 13) == 0) s_topMenuTick++;
                char alias[24];
                BuildAnchorAlias (name, alias, sizeof alias);
                if (alias[0] != 0) {
                    u8 local[32] = { 0 };
                    int alen = (int)strlen (alias);
                    local[0] = (u8)(alen << 1);
                    memcpy (local + 1, alias, (size_t)alen);
                    u64 r = Orig (map, (u64)local);
                    if (r != 0) {
                        static int n = 0;
                        if (n < 16) { n++; /* WriteLog ("[GOPT] alias %s -> %s HIT\n", name, alias) */; }
                        // Row slot of the settings list: keep the resolved
                        // layout's position for the value draw.
                        if (strncmp (name, "p_config_menu_", 14) == 0 &&
                            name[14] >= '0' && name[14] <= '9' &&
                            name[15] >= '0' && name[15] <= '9') {
                            // The anchor vector is p_config_menu_01..08_c, i.e.
                            // slot N = the Nth VISIBLE row (not the plate no).
                            const i32 slot = (name[14] - '0') * 10 + (name[15] - '0');
                            if (slot >= 1 && slot <= 8) {
                                const i32 row = slot - 1;
                                f32 px = *(volatile f32 *)(r + 0x40);
                                f32 py = *(volatile f32 *)(r + 0x44);
                                // AetLayout keeps the composed transform in the
                                // matrix; position is often only there.
                                if (px == 0.0f && py == 0.0f) {
                                    px = *(volatile f32 *)(r + 0x30);
                                    py = *(volatile f32 *)(r + 0x34);
                                }
                                s_cfgvX[row] = px;
                                s_cfgvY[row] = py;
                                s_cfgvS[row] = 1.0f;
                                s_cfgvHave[row] = true;
                            }
                        }
                        return r;
                    }
                }
                // Lookup census for the settings list: every distinct anchor the
                // screen asks for and whether the PS4 pack answers it. This is
                // how the missing VALUE anchors are identified.
                {
                    static char seen[48][40];
                    static int ns = 0;
                    if (strcmp (s_curFooterName, "game01_footer") == 0 &&
                        strncmp (name, "p_", 2) == 0 && ns < 48) {
                        bool dup = false;
                        for (int i = 0; i < ns; i++) if (strcmp (seen[i], name) == 0) { dup = true; break; }
                        if (!dup) {
                            strncpy (seen[ns], name, 39); seen[ns][39] = 0; ns++;
                            u64 r = Orig (map, strObj);
                            /* WriteLog ("[GOPT] look %s %s\n", name, r ? "HIT" : "MISS") */;
                            return r;
                        } else {
                            return Orig (map, strObj);
                        }
                    }
                }
                // Names the FT pack has no equivalent for at all: answer with a
                // zero-offset layout (identity matrix, opacity 1, FHD) so the
                // caller still draws. PS4 layers are authored in place and the
                // scroll widget positions each row itself, so a zero offset is
                // the row's own origin. Same trick as RowAnchorInlineHook.
                if ((strcmp (name, "p_custom_se_name_txt_c") == 0 ||
                     strcmp (name, "p_custom_se_name_txt_sel_c") == 0)) {
                    u64 r0 = Orig (map, strObj);
                    if (r0 == 0) {
                        static int nz = 0;
                        if (nz < 8) { nz++; /* WriteLog ("[GOPT] %s -> zero layout\n", name) */; }
                        return (u64)&s_fakeAnchor;
                    }
                    return r0;
                }
            }
        }
        return Orig (map, strObj);
    }
};

// The settings screen's row-list pass (0x74c060), reconstructed from the
// disassembly (2026-11-22). What the pass reads off the task:
//
//   +0x18        selects list A / art page A (0) or list B / page B (1)
//   +0x20/+0x28  list A begin/end -- std::vector<i32> of row indices
//   +0x38/+0x40  list B
//   +0x50        map<int, row> built in 0x749420: row index -> a four-string
//                entry {nameA, anchorA, nameB, anchorB} + a label id. The name
//                is the row PLATE (main_base_01..19), the page is picked by
//                +0x18. Rows 0..11 -> main_base_01..12, rows 12,13 -> 18,19;
//                rows 9..11 only have page B (main_base_15..17).
//   +0x70        vector of the per-slot ANCHOR names (p_config_menu_01_c..),
//                passed to the anchor resolver 0x71c8f0 once per drawn slot;
//                the resolver's record names the plate that goes there.
//   +0xC4        the cursor / scroll index; the pass draws a window of
//                (list + 7) rows around it and gives the last slot prio 12 +
//                action 3 = the highlighted row.
//
// On device (2026-11-22) list A was [0,1,12,13,3,4,5,6,7,8] -> plates
// main_base_01,02,18,19,04,05,06,07,08,09. That is the NSW list, and four of
// its entries have no PS4 art at all (18/19 = Arcade Controller Settings / Tap
// Play, 08/09 = Lag / Shared Lag), so the cursor walked over four rows that
// never drew anything while the rows that did draw came out in the NSW order.
//
// The fix is NOT here: the rows are drawn by a *second* pass (a hand-built
// inline block per row, no anchors, played once when the screen opens) as well
// as by this one, and both take the plate name out of the same map -- so the
// list is left exactly as the game built it and the NSW plate names are mapped
// onto the PS4 ones in the AET core instead (see the main_base_ table there).
// That keeps the two passes consistent, which rewriting this list did not: the
// entry pass had already drawn the old names by the time this hook ran, and the
// two sets of rows then fought over the same slots.
static void AetStrText (const u8 *f, char *out, int cap);  // defined with the AET helpers below

// The engine's own cursor index, read straight off the task by CursorMoveHook.
// -1 = not known yet.
static volatile i32 s_engineSel = -1;
// Set when a row-name play reaches the AET core, cleared right after Orig so the
// layer id it produced can be logged next to the name.
static volatile i32 s_rowPlayPending = 0;
// Screen position of each settings row, captured from the engine's own row plays
// (args+0x8C), indexed in display order 0..7.
static f32 s_rowX[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
static f32 s_rowY[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
// Settings task and its per-slot key vector base (+0x120), for RowKeyProbe.
static u64 s_rowKeyBase = 0;
// True once bg_image_01 has been drawn for this entry (see the core hook).
static volatile bool s_bgPlayed = false;
// Set by the row pass while the settings list is open. Read by KeyStopProbe and
// by the play-by-key hook (RowKeyProbe).
static volatile bool s_listLive = false;
// Keys already played through 0x71c6d0 for this visit to the list; a repeat of
// one of them is dropped (that is the fix for the one-frame blink). Cleared when
// the list is left, so the next entry draws the rows again.
static u64 s_playedKeys[24];
static int s_playedN = 0;
static u64 s_rowTask = 0;

// Manager's show-by-key: 0x71c540(mgr, keyPtr) -> SetPlay(id,1); SetVisible(id,1).
// This is the call GameOptionsLoop makes for every slot on its idle path; it is
// used here to re-show the rows on a move pass (see GameOptionsLoopProbe).
FUNCTION_PTR (void, RowKeyShow, 0x71c540, u64 mgr, u64 keyPtr);

// Probe on 0x71c540, which is the manager's SHOW-by-key (SetPlay 1 +
// SetVisible 1), not a stop. The row pass calls it for each slot on its idle
// path; the stop-by-key is 0x71c590 (SetPlay 0 + SetVisible 0), which no probe
// covered. See GameOptionsLoopProbe for how the two produce the blink.
HOOK_DEFINE_TRAMPOLINE (KeyStopProbe) {
    static void Callback (u64 mgr, u64 keyPtr) {
        if (s_rowKeyBase != 0 && keyPtr >= s_rowKeyBase && keyPtr < s_rowKeyBase + 0x80) {
            // Suppress the stops too, TOGETHER with the repeat-play suppression in
            // RowKeyProbe. Each alone failed for a reason the device logs showed:
            //   stops only  -> one row left (the plays need their own stop to
            //                  succeed, so the rows are never re-created);
            //   plays only  -> still blinks (the stops blank rows that are no
            //                  longer re-drawn).
            // Both together: the rows drawn at entry are neither stopped nor
            // re-played while the list is up, so nothing is left to blink. On
            // leaving (mode 0) s_listLive is false and stops pass through again.
            static int n2 = 0;
            if (n2 < 0) { n2++; /* WriteLog ("[KEYSTOP] slot=%d\n", (int)((keyPtr - s_rowKeyBase) / 8)) */; }
        }
        Orig (mgr, keyPtr);
    }
};

// The row pass does not go through CreateAetLayerData when it plays: it builds
// the args and then calls the manager's play-by-key 0x71c6d0(mgr, keyPtr, args).
// That is why no row play ever appeared in the [CORE]/[AETF] logs, and it is
// also the call that re-plays the rows on every pass -- the one-frame blink.
// Probe only for now: log the first calls that come from the row key vector so
// the next log tells us how to recognise (and skip) the row re-plays.
HOOK_DEFINE_TRAMPOLINE (RowKeyProbe) {
    static u64 Callback (u64 mgr, u64 keyPtr, u64 args) {
        // THE FIX. 0x71c6d0 is the manager's play-by-key and the row pass calls
        // it for every slot on every pass -- device log: the same prio-10 keys
        // (12ad1a7880, ...888, ...890 ...) come back on each pass, while the
        // stop-by-key uses a different vector. Re-playing a layer every frame is
        // what blinks it: stop -> play -> stop -> play.
        //
        // While the settings list is live (s_listLive, set by the pass itself),
        // a key that has already been played is NOT played again: the rows are
        // created on the first pass and then left alone, so there is nothing left
        // to blink. Leaving the list (mode 0) clears the table so the next entry
        // draws them fresh.
        if (false && s_listLive && args != 0) {   // OFF: suppressing these removes rows
            i32 pk = *(i32 *)((u8 *)args + 0x6C);
            if (pk >= 10 && pk <= 12) {
            for (int i = 0; i < s_playedN; i++) {
                if (s_playedKeys[i] == keyPtr) {
                    static int nr = 0;
                    if (nr < 6) { nr++; /* WriteLog ("[PLAYKEY] repeat suppressed key=%llx\n", (unsigned long long)keyPtr) */; }
                    return 0;                    // already on screen: do not re-create
                }
            }
            if (s_playedN < 24) s_playedKeys[s_playedN++] = keyPtr;
            }
        }
        // Return value = the layer id the play produced. Same id on each pass =>
        // the engine is re-playing ONE layer (and our blink is our marker patch
        // making it end). New id on each pass => the engine really re-creates it,
        // and the original game must not (that difference is the answer).
        u64 r = Orig (mgr, keyPtr, args);
        if (s_listLive && args != 0) {
            i32 pk = *(i32 *)((u8 *)args + 0x6C);
            if (pk >= 10 && pk <= 12) {
                static int n = 0;
                if (n < 0) { n++; /* WriteLog ("[PLAYKEY] key=%llx prio=%d -> %llu\n",
                                             (unsigned long long)keyPtr, pk, (unsigned long long)r) */; }
            }
        }
        return r;
    }
};

// FUN_0074c610(task, dir) -- the engine's CURSOR MOVE. This is the function the
// screen actually runs when the player scrolls; it also plays the scroll sound,
// which is how it was found. Disassembly:
//
//   ldr w8,  [x0,#24]      ; list A (+0x20) or list B (+0x38)
//   ldr w10, [x0,#104]     ; <-- THE CURSOR at task+0x68
//   add w11, w10, w1       ; + dir (the argument)
//   str w11, [x0,#104]     ; store it back
//   ... wrap against the list length ...
//   cmp w10, w11 ; b.eq -> return            (no move, so no sound)
//   ldr w10, [x19,#192] / str w8, [x19,#196] ; scroll window +0xC0 / +0xC4
//   bl 0x74b690(t, mode, 1)
//   bl 0x74c060(t, mode, 1) ; the row pass, mode 3/4 = the direction
//   bl 0x74c7c0(t, 2, 1)
//   b  0x607db0("se_...")
//
// So the engine's selection is task+0x68 (NOT +0xC4 -- that one is the scroll
// window, which is why probing it always read 0), and this single call both
// moves it and sounds it. Reading +0x68 after Orig is therefore exactly
// following the engine: same index, same moment, no guessing and no drift.
HOOK_DEFINE_TRAMPOLINE (CursorMoveHook) {
    static void Callback (u64 task, i32 dir) {
        Orig (task, dir);
        if (task >= 0x1000000ull && task < 0x8000000000ull) {
            i32 sel = *(i32 *)(task + 0x68);
            if (sel < 0) sel = 0;
            if (sel > 7) sel = 7;
            if (sel != s_engineSel) {
                s_engineSel = sel;
                static int nc = 0;
                if (nc < 0) { nc++; /* WriteLog ("[CUST] engine cursor -> %d (dir=%d)\n", sel, dir) */; }
            }
        }
    }
};

// The customize screen's MIX/ARCADE step. When the player opens the settings
// from Customization, the game shows a two-entry style selector first
// (`mode_select`, dpad left/right, then a confirm press). FUN_007acc50(0x7acc50)
// is its controller: it stores the new state at +0x14, plays `mode_select`, then
// resets the selection at +0x38 to 0. That is the step you have to press through
// even though nothing is drawn (no PS4 pack ships the layer).
//
// The style selection is pinned to entry 0. Note this does NOT remove the step:
// its state comes from the customize task, not from here -- 0x7a9fc0 maps the
// task state to the element state (task 6 -> 1, task 7 -> 2) and calls this
// controller, so the screen can still sit on the step waiting for a press. The
// position of the step is the *task* state, and that is what has to be skipped.
// Keeping the default at 0 at least guarantees the committed style is the one
// the rest of this port is built against.
// Why it kept asking even after the default was pinned: the step ADVANCES only
// when the element reports "not playing" -- 0x7aa020 (the per-frame update)
// calls 0x7accc0, which is literally `return obj[+8] == 0`, and only then moves
// the task on. FUN_007acc50 sets +8 = 1 when it starts `mode_select`; the layer
// does not exist in any PS4 pack, so the play returns 0 and the element never
// finishes, so +8 stays 1 and the screen sits on the step until the player
// presses something. Clearing +8 here (right after the controller sets it) is
// what actually skips the step: the next frame's update sees "finished" and
// advances on its own, with the style pinned to entry 0.
HOOK_DEFINE_TRAMPOLINE (ModeSelectDefaultHook) {
    static void Callback (u64 obj, i32 state) {
        Orig (obj, state);
        if (obj >= 0x1000000ull && obj < 0x8000000000ull) {
            i32 before = *(i32 *)(obj + 0x38);
            *(i32 *)(obj + 0x38) = 0;      // committed style = entry 0
            *(i32 *)(obj + 0x08) = 0;      // "finished" -> the update auto-advances
            static int n = 0;
            if (n < 4) { n++; /* WriteLog ("[CUST] style step skipped (default %d -> 0, state=%d)\n", before, state) */; }
        }
    }
};

// The invisible MIX/ARCADE step, forced out of the state machine.
//
// FUN_007aa020(task) is the per-frame step the customize sub-screens run: it
// ticks the style element at task[+8]+0x158 (FUN_007ac230) and then advances
// only when FUN_007accc0(el) -- literally `el+8 == 0` -- says the element is
// finished. The element finishes only after the player confirms the
// `mode_select` selector, and no PS4 pack ships that layer, so the step is a
// blank screen that eats a button press (and the screen behind it is already
// drawn, which is why the tiles "appear during the prompt").
//
// Clearing the finished flag BEFORE Orig runs its check makes the element look
// finished on the very first tick: FUN_007ac230 is then a no-op for state 0,
// FUN_007accc0 returns true and the task advances in the same frame. Gated on
// task[+8]+0x14 == 1 (the style step) so the real sub-screen (state 2) is not
// touched. This replaces the old "clear +8 after FUN_007acc50" attempt, which
// ran before FUN_007ac650 re-latched the state back to 2.
HOOK_DEFINE_TRAMPOLINE (StyleStepSkipHook) {
    static void Callback (u64 task) {
        if (task >= 0x1000000ull && task < 0x8000000000ull) {
            u64 w = *(u64 *)(task + 8);
            if (w >= 0x1000000ull && w < 0x8000000000ull && *(i32 *)(w + 0x14) == 1) {
                u64 el = *(u64 *)(w + 0x158);
                if (el >= 0x1000000ull && el < 0x8000000000ull) {
                    *(i32 *)(el + 8) = 0;          // "finished" before Orig's check
                    static int n = 0;
                    if (n < 4) { n++; /* WriteLog ("[CUST] style element forced finished (no art)\n") */; }
                }
            }
        }
        Orig (task);
    }
};

// State probe for the customize task's two per-frame vtable methods
// (vtable at 0xa7c860: ... 0x7a9fc0, 0x7aa020, 0x7aa0a0, 0x7aa0c0).
// 0x7a9fc0 maps world->+0x14 to the style element's param (6 -> 0 = off,
// 7 -> 3, anything else -> 1) and calls FUN_007acc50 every frame; 0x7aa020
// ticks the element (FUN_007ac230) and advances only when el+8 == 0.
// Log the state VALUES (the earlier skip gated on the wrong one).
HOOK_DEFINE_TRAMPOLINE (StyleCtrlProbe) {
    static void Callback (u64 a0) {
        if (a0 >= 0x1000000ull && a0 < 0x8000000000ull) {
            u64 w = *(u64 *)(a0 + 8);
            if (w >= 0x1000000ull && w < 0x8000000000ull) {
                i32 st = *(i32 *)(w + 0x14);
                static i32 last = -999; static int n = 0;
                if (st != last && n < 24) { last = st; n++; /* WriteLog ("[SM] ctrl w14=%d\n", st) */; }
            }
        }
        Orig (a0);
    }
};

HOOK_DEFINE_TRAMPOLINE (StyleTickProbe) {
    static void Callback (u64 t) {
        if (t >= 0x1000000ull && t < 0x8000000000ull) {
            u64 w = *(u64 *)(t + 8);
            if (w >= 0x1000000ull && w < 0x8000000000ull) {
                u64 el = *(u64 *)(w + 0x158);
                i32 st = *(i32 *)(w + 0x14);
                i32 e8 = (el >= 0x1000000ull && el < 0x8000000000ull) ? *(i32 *)(el + 8) : -1;
                static i32 ls = -999, le = -999; static int n = 0;
                if ((st != ls || e8 != le) && n < 32) {
                    ls = st; le = e8; n++;
                    /* WriteLog ("[SM] tick w14=%d el8=%d\n", st, e8) */;
                }
            }
        }
        Orig (t);
    }
};

// FUN_0074c7c0(task, mode, force) is the SCROLLBAR handler: it stops two keys
// (task+0x138 / +0x140) through 0x71c590 and then plays `menulist_scrl_bar`
// (prio 11) and `menulist_scrl_bar_base` (prio 10) -- both of which no PS4 pack
// ships, so the plays always fail. The stops are the interesting part: they run
// on every move and my earlier probes never covered 0x71c590, only 0x71c540.
// If one of those keys is the layer holding the row list, each move blanks it
// for a frame -- the blink. Skip the whole function while the list is live: the
// only thing lost is a scrollbar that never had art anyway.
HOOK_DEFINE_TRAMPOLINE (ScrollBarHook) {
    static void Callback (u64 task, i32 mode, i32 force) {
        Orig (task, mode, force);   // skip attempt did NOT remove the blink - reverted
    }
};

HOOK_DEFINE_TRAMPOLINE (GameOptionsLoopProbe) {
    static void Callback (u64 a1, i32 a2, i32 a3) {
        // Scene init hard-resets GPI+0x28 to its built-in default on every
        // scene change, so right after a boot/restart the settings list can
        // still hold the DEFAULT value while the row shows the saved preset.
        // The first scroll then starts from that default and looks like it
        // jumps back to the first preset. Re-assert the saved value every
        // frame this list runs, before the engine reads it.
        if (a1 != 0 && strcmp (s_curFooterName, "game01_footer") == 0) {
            const int v = MelodyPresetValue ();
            if (v >= 4 && v <= 8) {
                const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
                using GetGpiFn = u8 *(*)();
                u8 *gpi = ((GetGpiFn)(base + 0x000c6330))();
                if (gpi != nullptr) *(volatile i32 *)(gpi + 0x28) = v;
            }
        }
        s_listLive = (a2 != 0);
        if (a2 == 0) s_playedN = 0;      // list left: next entry draws the rows again
        // TEST: swallow the pass on MOVE frames. The one-frame blink survives
        // with the cursor disabled, so it is the engine's own row pass: on a move
        // FUN_0074c610 calls GameOptionsLoop(task, 2|3|4, force=1), which
        // re-plays / stops the row layers (it goes through the manager's
        // play-by-key 0x71c6d0, which is why no row play ever showed in the core
        // log). The rows are drawn once by the entry pass (mode 1) and positioned
        // from the task, so skipping the move frames leaves the list untouched:
        //   mode 0 = leave, 1 = enter, 5 = leave anim  -> still run
        //   2 = idle, 3/4 = the two move directions    -> skipped
        // OFF: skipping the move pass leaves the list EMPTY (device test), so the
        // pass is what draws the rows on every call, not just at entry. The
        // blink is therefore its re-play of the row layers through the manager's
        // play-by-key 0x71c6d0 -- see RowKeyProbe below.
        static const bool kSkipMovePass = false;
        if (a2 == 0) s_bgPlayed = false;        // list left: allow the bg again next entry
        if (kSkipMovePass && (a2 == 2 || a2 == 3 || a2 == 4)) {
            static int nsk = 0;
            if (nsk < 3) { nsk++; /* WriteLog ("[GOPT] move pass skipped (mode=%d)\n", a2) */; }
            return;
        }
        // Record the task's per-slot key vector (+0x120) so RowKeyProbe can tell a
        // row play apart from every other play-by-key in the game.
        if (a1 != 0) {
            u64 kb = *(u64 *)(a1 + 0x120);
            if (kb >= 0x1000000ull && kb < 0x8000000000ull) {
                if (s_rowKeyBase != kb) {
                    s_rowKeyBase = kb; s_rowTask = a1;
                    static int nk = 0;
                    if (nk < 4) { nk++; /* WriteLog ("[GOPT] slot key vector = %llx\n", (unsigned long long)kb) */; }
                }
            }
        }
        if (a1 != 0) {
            // No style step: the pass picks list A / art page A when the flag at
            // +0x18 is 0, and the ctor clears that field, so this only reports
            // (and cannot change) the screen's behaviour -- it is here so that a
            // log line shows up if the flag ever does become non-zero (which
            // would mean the game really does run a style select on this
            // screen, and page B would have to be covered too).
            i32 flag = *(i32 *)(a1 + 0x18);
            if (flag != 0) {
                static int nf = 0;
                if (nf < 4) { nf++; /* WriteLog ("[GOPT] style flag=%d -> 0 (list A)\n", flag) */; }
                *(i32 *)(a1 + 0x18) = 0;
            }
            // One-shot: dump the row map at task+0x50 -- row index -> row entry
            // (four strings + label id). The label id is what the value draw
            // needs (it indexes the settings byte), and the strings name the
            // row plates. Key at node+0x20, entry at node+0x28.
            {
                static bool rowmDump = false;
                if (!rowmDump) {
                    rowmDump = true;
                    const u64 root = *(u64 *)(a1 + 0x58);
                    /* WriteLog ("[ROWM] root=%llx size=%llu\n",
                              (unsigned long long)root,
                              (unsigned long long)*(u64 *)(a1 + 0x60)) */;
                    u64 stk[32]; int sp = 0, cnt = 0;
                    if (root != 0) stk[sp++] = root;
                    while (sp > 0 && cnt < 12) {
                        const u64 nd = stk[--sp];
                        const i32 key = *(i32 *)(nd + 0x20);
                        const u8 *v = (const u8 *)(nd + 0x28);
                        /* WriteLog ("[ROWM] k=%d u=%08X %08X %08X %08X | %08X %08X %08X %08X\n",
                                  key,
                                  *(u32 *)(v + 0x80), *(u32 *)(v + 0x84),
                                  *(u32 *)(v + 0x88), *(u32 *)(v + 0x8C),
                                  *(u32 *)(v + 0x90), *(u32 *)(v + 0x94),
                                  *(u32 *)(v + 0x98), *(u32 *)(v + 0x9C)) */;
                        cnt++;
                        const u64 l = *(u64 *)(nd + 0);
                        const u64 r = *(u64 *)(nd + 8);
                        if (l != 0 && sp < 31) stk[sp++] = l;
                        if (r != 0 && sp < 31) stk[sp++] = r;
                    }
                }
            }
            // Trim list A to the PS4 screen's 8 rows. The game's list is
            // [0,1,12,13,3,4,5,6,7,8] -- the last two entries are the NSW Lag /
            // Shared Lag rows, which land on the pack's JP-only plates (that is
            // the jp art that showed up after the 8th row). Dropping the tail
            // here means the cursor walks 8 slots and a scroll can never reach
            // them; the entry pass has already played the full list, so the two
            // plates are also refused by name in the AET core.
            {
                u64 *beg = (u64 *)(a1 + 0x20), *end = (u64 *)(a1 + 0x28);
                u64 b = *beg, e = *end;
                if (b >= 0x1000000ull && b < 0x8000000000ull && e >= b &&
                    ((e - b) & 3) == 0 && (e - b) >= 10 * 4 && (e - b) <= 0x400) {
                    if ((e - b) != 8 * 4) {
                        *end = b + 8 * 4;      // shrink only; storage untouched
                        static bool once = false;
                        if (!once) { once = true; /* WriteLog ("[GOPT] row list trimmed to 8 (PS4 rows)\n") */; }
                    }
                }
            }
            // Window: 7 -> 9 slots, so all 8 PS4 rows are on screen at once.
            // The pass draws one row per entry of the per-slot ANCHOR vector at
            // +0x70 (std::vector<std::string>, stride 0x18); it holds 7
            // (p_config_menu_01_c..07_c), which is why one row is always off the
            // end. The pack also has p_config_menu_08_c / _09_c (the ctor pushes
            // nine anchor ids), so appending those two makes the window big
            // enough for the 8 rows. Only done when the vector's own storage has
            // room for them (libc++ vector: begin/end/cap at +0x70/+0x78/+0x80),
            // so no allocation is ever attempted from here.
            {
                u64 vb = *(u64 *)(a1 + 0x70), ve = *(u64 *)(a1 + 0x78), vc = *(u64 *)(a1 + 0x80);
                if (vb >= 0x1000000ull && vb < 0x8000000000ull && ve >= vb && vc >= ve &&
                    ((ve - vb) % 24) == 0) {
                    int nslots = (int)((ve - vb) / 24);
                    int spare  = (int)((vc - ve) / 24);
                    // One spare slot is enough: the pass draws one slot per
                    // entry, and 7+1 = 8 = every PS4 row. (It also adds one more
                    // slot on dpad frames, which is why mode 3/4 showed 8 before
                    // the window grew.) So append just p_config_menu_08_c.
                    if (nslots == 7 && spare >= 1) {
                        u8 *el = (u8 *)ve;
                        memset (el, 0, 24);
                        const char *extra = "p_config_menu_08_c";
                        size_t len = strlen (extra);
                        el[0] = (u8)(len << 1);              // libc++ short string
                        memcpy (el + 1, extra, len);
                        *(u64 *)(a1 + 0x78) = ve + 24;
                        static bool once2 = false;
                        if (!once2) { once2 = true; /* WriteLog ("[GOPT] window 7 -> 8 slots (all 8 rows)\n") */; }
                    } else if (nslots == 7) {
                        static bool once3 = false;
                        if (!once3) { once3 = true; /* WriteLog ("[GOPT] window needs 1 slot, spare=%d\n", spare) */; }
                    }
                }
            }
        }
        // ---- cursor: the engine's index, drawn by us -----------------------
        // The row pass itself never plays the highlighted row (no prio-12
        // `main_base` play appears in any device log, on any mode), and its
        // +0xC4 field is the SCROLL WINDOW, not the selection -- that is why
        // probing it always read 0. The real selection is task+0x68, written by
        // FUN_0074c610 (CursorMoveHook), which is also the code that plays
        // `se_ft_sys_select_01`. So the engine's index is read, not guessed, and
        // the cursor layer is just the pack's `main_base_NN_sel` art (present
        // for 01..11) played at prio 13 over that row. index 0..7 = the eight
        // rows as shown, main_base_01..08_sel.
        // TEST BUILD: cursor disabled. The screen has no cursor layer of its own,
        // and every way of putting one on a row costs either a create+stop per
        // move (one frame of churn = the blink) or a layer-map toggle (crashes).
        // With this off the list behaves exactly like the engine's own, so any
        // remaining flicker cannot be ours. Flip to true to get the cursor back.
        static const bool kCursorEnabled = true;   // restored per request
        if (kCursorEnabled && a1 != 0) {
            static const char *const kSelNames[8] = {
                "main_base_01_sel", "main_base_02_sel", "main_base_03_sel", "main_base_04_sel",
                "main_base_05_sel", "main_base_06_sel", "main_base_07_sel", "main_base_08_sel",
            };
            // Draw the cursor for the ENGINE's index (task+0x68, maintained by
            // FUN_0074c610 and captured in CursorMoveHook).
            //
            // One cursor layer, as in the build that ran clean. The flicker is
            // fixed by DELAYING the stop by one pass call instead of doing it in
            // the same frame: the new cursor is already playing when the old one
            // goes away, so there is never a frame with no cursor. Costs one
            // frame of two rows looking selected (far less visible than eight
            // rows looking unselected), and needs no layer-map access at all --
            // the map read is what the crashing build added, so it is gone.
            // NOTE on the flicker: the device log shows that after the entry pass
            // the ONLY layers created or stopped on a move are these cursor
            // layers, i.e. the blink is this create+stop churn, not the engine and
            // not the rows. Two ways to remove it were tried and BOTH CRASH:
            // pre-creating the eight `_sel` layers and moving the cursor by
            // toggling `AetData.color.w` (needs the layer map, and a burst of
            // plays). So the cursor is kept on the create/stop scheme, which is
            // stable, until one of these is done properly:
            //   * find each row slot's position so ONE cursor layer can be moved
            //     with PlayLayerAt (no churn at all), or
            //   * a visibility toggle that does not touch the layer map.
            // The one thing that IS fixed here: retiring the previous cursor only
            // after it has had ~1.5 frames on screen, and keeping a ring of them
            // so a held dpad cannot lose a retirement (that was a real bug: a
            // single pending slot got overwritten on every fast move and the
            // cursors piled up).
            static i32 sSelId = 0, sDrawn = -1;
            struct Retired { i32 id; u64 tick; };
            static Retired sRet[16];
            static int sRetN = 0;
            u64 nowTick = nn::os::GetSystemTick().GetInt64Value();
            for (int i = 0; i < sRetN; ) {
                if (nowTick - sRet[i].tick > 480000) {      // ~1.5 frames at 60 Hz
                    i32 dead = sRet[i].id;
                    if (dead != 0) StopAet (&dead);
                    sRet[i] = sRet[--sRetN];
                } else i++;
            }
            if (a2 == 0) {                          // list left: drop the cursor
                if (sSelId != 0) { StopAet (&sSelId); }
                sSelId = 0; sDrawn = -1;
                g_cfgCursorId = 0;
                for (int i = 0; i < sRetN; i++) { i32 dead = sRet[i].id; if (dead) StopAet (&dead); }
                sRetN = 0;
            } else {
                i32 sel = *(i32 *)(a1 + 0x68);      // the ENGINE's index, read live
                if (sel < 0 || sel > 7) sel = 0;
                if (s_cfgForceCursor) {
                    // Fresh visit: the old highlight layer is still alive from
                    // the previous one (sDrawn == sel, so it would never be
                    // re-played and drew instantly while the plate under it
                    // animated). Force the replay so it slides in too.
                    s_cfgForceCursor = false;
                    sDrawn = -1;
                }
                if (sel != sDrawn) {
                    i32 old = sSelId;
                    // One layer per row again (PlayLayerAt on a live name returns
                    // 0, so a single moved layer cannot work).
                    // During the entry window the highlight plays the INTRO
                    // segment like the plates; the tick swaps it to the loop at
                    // kCfgSlideWinEnd.
                    const int cAct = (s_cfgEnterAt != 0 &&
                                      (s_frm - s_cfgEnterAt) < kCfgSlideWinEnd) ? 1 : 3;
                    i32 id = aet::PlayLayer (0x4FB, 13, kSelNames[sel], cAct);
                    if (id != 0) {
                        sSelId = id;
                        g_cfgCursorId = id;
                        g_cfgCursorNm = kSelNames[sel];
                        if (old != 0 && old != id) {
                            if (sRetN < 16) sRet[sRetN++] = { old, nowTick };
                            else { i32 dead = old; StopAet (&dead); }
                        }
                        sDrawn = sel;
                        static int nc = 0;
                        if (nc < 0) { nc++; /* WriteLog ("[CUST] cursor -> %s id=%d (engine sel=%d)\n", kSelNames[sel], id, sel) */; }
                    }
                }
            }
        }
        // Frame base for the sprite probe only. The live-layer dump that used to
        // live here is REMOVED: it dereferenced AetData::layer (a struct layout
        // we only ever guessed at) once per second on the settings screen, and
        // the build that first ran it crashed on customize entry. The panel it
        // was meant to identify is already named (see the kThemeNames note).
        s_probeFrame++;
        s_probeSubSeen = s_probeFrame;
        if (a1 != 0) {
            // Log every mode CHANGE (not a fixed count): the interesting frames
            // are the dpad ones (mode 3/4), which a 12-line budget never reached
            // because idle frames (mode 2) are replayed every frame.
            static int lastMode = -1, n = 0;
            if (false && a2 != lastMode && n < 40) {
                lastMode = a2; n++;
                /* WriteLog ("[GOPT] mode=%d force=%d sel=%d cur=%d rows=%d\n",
                          a2, a3, *(i32 *)(a1 + 0x60), *(i32 *)(a1 + 0xC4),
                          (int)((*(u64 *)(a1 + 0x28) - *(u64 *)(a1 + 0x20)) / 4)) */;
            }
        }
        // The engine's selection lives at task+0x68 and CursorMoveHook only
        // publishes it on a MOVE -- at entry it is stale, so the description
        // panel (and the arrows) waited for the first scroll. Sample it here,
        // every pass call, exactly like the engine reads it.
        if (a1 != 0) {
            const i32 ecur = *(i32 *)(a1 + 0x68);
            if (ecur >= 0 && ecur < 8) s_engineSel = ecur;
        }

        // Entry (mode 1) / leave (mode 0) of the list pass. This call IS the
        // frame the rows are played, so arming the entry animation here makes
        // it replay on every visit -- from the customize top menu or from
        // Button Config. mode 2/3/4 are the idle / move passes (they re-play
        // the rows through the manager's play-by-key and never get st_in).
        if (a2 == 1) {
            s_cfgEnterAt = s_frm;
            s_cfgCaptureOn = true;
            static u32 lastArm = 0xFFFFFFFFu;
            if (lastArm != s_frm) { lastArm = s_frm;
                /* WriteLog ("[CUST] row pass entered -> entry armed at %u\n", s_frm) */; }
        }
        else if (a2 == 0) s_cfgEnterAt = 0;
        Orig (a1, a2, a3);

        // ---- the one-frame blink on every move -------------------------
        // GameOptionsLoop hides EVERY slot key at the top of every call:
        //     0x71c590(key) = SetPlay(id,0) + SetVisible(id,0)
        // It then re-shows them with 0x71c540(key) (= SetPlay 1 + SetVisible 1)
        // in the per-slot loop -- but only on the path it takes when the mode
        // did NOT change and force is 0 (an idle frame). On a move the pass is
        // called with mode 3/4 and force=1, and that path calls 0x71c6d0
        // (apply args + PlayAetLayer restart) instead and never runs the show
        // loop. So on the move frame all eight rows are left hidden and only
        // come back on the next idle call: exactly one frame of a blank list,
        // seven rows' worth when our cursor still marks the selected one.
        // That is the whole blink -- it survives with the cursor off and with
        // audio muted because it is the game's own pass, not our cursor and
        // not the row art.
        //
        // Re-assert the same show the idle path would, in the same call, for
        // every slot key. Nothing new is created or stopped: these are the
        // engine's own SetPlay/SetVisible calls on keys it already bound.
        if (a1 != 0 && (a2 == 2 || a2 == 3 || a2 == 4)) {
            u64 kb  = *(u64 *)(a1 + 0x120);
            u64 ke  = *(u64 *)(a1 + 0x128);
            u64 mgr = *(u64 *)(a1 + 0x180);
            if (mgr >= 0x1000000ull && mgr < 0x8000000000ull &&
                kb >= 0x1000000ull && kb < 0x8000000000ull &&
                ke >= kb && (ke - kb) <= 0x100 && ((ke - kb) & 7) == 0) {
                for (u64 p = kb; p < ke; p += 8) RowKeyShow (mgr, p);
            }
        }
    }
};

// =========================================================================
// =========================================================================


// ---- Choice-list row anchors: p_choice_picNN_c, resolved exactly the way the
// engine itself resolves them inside FUN_00796450 (0x796634..0x7967f8):
//
//   mgr  = [[This + 8] + 0x8F8]
//   comp = This + 0x90
//   list = { begin = &list[1], 0 }        <- filled by 0x71c870(mgr, comp, list)
//   node = 0x71c9c0(mgr, comp, list, key) <- returns AetLayoutData*, 0 on miss
//
// `key` is the 24-byte libc++ short string this port's own AnchorLookupHook
// already decodes (k[0] = len<<1, characters at k+1, long form at k+16).
// 0x71c9c0 is called through its real address, i.e. through the port's
// existing hook -- that hook only rewrites the names it knows and passes the
// rest to the original -- so NO new inline hook is installed anywhere.
//
// The values are cached once: the pack's anchors are static data, and the hot
// path (17 rows per frame) then only reads memory.
struct ChoiceRowAnchor { f32 x, y, sx, sy, op; bool ok; };
static ChoiceRowAnchor s_choiceAnchor[17];
// The pack's OWN status-badge anchors, p_choice_statusNN_c -- the nodes the PS4
// list puts its badges on. Same comp as the card anchors above, so they follow
// the ring's arc and per-row scale by themselves: that is why a hand-tuned
// constant kept drifting worse with every card away from the cursor.
static ChoiceRowAnchor s_statusAnchor[17];
static ChoiceRowAnchor s_digitAnchor[6];    // p_choice_cost_numNN_c (the stock price digits)
// The same cards as they are actually DRAWN this frame (the anchor values are
// static, the ring slides). Filled by the module sprite hook:
//   x,y   = the card's centre on screen
//   sy    = its scale (1.0 for the entry under the cursor, less for the sides)
//   cur   = the engine's own cursor flag (it gives that row priority 14)
// The status badge of the PS4 screen sits right under each card, so this is the
// only data that can place it: badge y = card bottom = y + cardH * sy * 0.5.
static f32  s_cardX[24] = { 0 }, s_cardY[24] = { 0 }, s_cardS[24] = { 0 };
static u8   s_cardA[24] = { 0 };   // the card's alpha -- the plate rides it too
static i32  s_cardP[24] = { 0 };   // the priority the icon is drawn at
static i32  s_cardStamp[24] = { 0 };
static i32  s_cardCurStamp[24] = { -1 };   // the frame this card was the cursor in
// Per-card state, decided by the SAME code the screen's own row builders use
// (realLoadModule/Hairstyle/ItemChoiceList below): 0 = not owned, 1 = owned,
// 2 = owned and worn. The plate sprite carries the state in its art, so the id
// must be swapped per card:
//   0xB895 / 0xB89D  NONE  (not owned)
//   0xB894 / 0xB89C  HAVE  (owned)   <- what was drawn for every card so far
//   0xB891 / 0xB899  SET   (worn)
// (second id of each pair = the card under the cursor)
static i32  s_cardState[24] = { 0 };
static u64  s_cardRec[24] = { 0 };   // the engine's row record for that card
static u64  s_cardReg21 = 0, s_cardReg22 = 0, s_cardReg26 = 0, s_cardReg0 = 0;
static i32  s_cardId[24] = { -1 };   // the row's LIST SLOT (record +0x00)
static u64  s_cardThis[24] = { 0 };  // the list object the row belongs to
static i32  s_ringKind = 0;          // 1 module, 2 item, 3 hair (this frame)
static i32  s_ringKindStamp = -1;   // the row's module/item id (record +0x00)
static u32  s_hookCalls = 0;   // how many ring rows the sprite hook has seen
static bool s_cursorMoving = false;   // the cursor card is still sliding
static void CardSetState (i32 index, bool selected, bool owned) {
    if (index < 0 || index >= 24) return;
    s_cardState[index] = selected ? 2 : (owned ? 1 : 0);
}
static bool s_cardCur[24] = { false }, s_cardOk[24] = { false };
static bool s_cardEq[24] = { false };   // this row is the WORN one (engine test: row item index == *(screen+0x2C))
static bool s_cardEq2[24] = { false };  // same, measured at the row-plate site (reliable for the hair ring)
// The worn HAIR row, identified by its RECORD pointer (slot indices differ
// between the ring pass and the plate pass, which is why the hair SET badge
// only appeared after scrolling).
static volatile u64 s_hairWornRec = 0;
static volatile i32 s_hairWornStamp = -1000;
static volatile u32 s_curId = 0xFFFFFFFFu;      // cursor row's sprite id (last flagged)
static volatile u32 s_curIdFrm = 0xFFFFFFFFu;   // the frame it was flagged in
static i32  s_cardCursorIdx = -1;   // the card the engine gives priority 14
// Height of the card art in layout units (the hexagon). Only used to find the
// card's bottom edge for the badge; not a scale of anything.
static const f32 kCardH = 132.0f;

// Pack of the card at slot i, in the same bits the row plate reads:
// 8 = Future Sound, 4 = Colorful Tone, 0 = neither. A module carries the attr
// on its own row record (+0xB0); a hairstyle inherits it from the bound module
// (record +0x54 is the id the ring's own cost drawer fetches from the DB).
static u32 CardPackBits (i32 i) {
    if (i < 0 || i >= 24) return 0;
    const u64 rec = s_cardRec[i];
    if (rec == 0) return 0;
    if (s_ringKind == 1) return *(const u32 *) ((const u8 *) rec + 0xB0) & 0xC;
    if (s_ringKind >= 3) {
        const i32 did = *(const i32 *) ((const u8 *) rec + 0x54);
        if (did < 0) return 0;
        static u8 dbBuf[0x1A0];
        void *mgr = DivaDbMgr ();
        if (mgr == nullptr) return 0;
        memset (dbBuf, 0, sizeof dbBuf);
        DivaDbLookup (mgr, (u32) did, dbBuf);
        return *(const u32 *) (dbBuf + 0xB0) & 0xC;
    }
    return 0;
}

static i32 s_choiceAnchorCount = 0;
static i32 s_choiceAnchorCooldown = 0;

FUNCTION_PTR (u64,  ChoiceLookupAnchor, 0x71c9c0, u64 mgr, u64 comp, u64 list, u64 key);
FUNCTION_PTR (void, ChoiceCollectNames, 0x71c870, u64 mgr, u64 comp, u64 list);

static bool ResolveChoiceAnchors (u64 This) {
    if (This == 0) return false;
    u64 t = *(u64 *)(This + 8);
    if (t == 0) return false;
    u64 mgr = *(u64 *)(t + 0x8F8);
    if (mgr == 0) return false;

    u64 list[8] = { 0 };
    list[0] = (u64) &list[1];
    ChoiceCollectNames (mgr, This + 0x90, (u64) list);

    i32 found = 0, foundStatus = 0;
    for (int i = 0; i < 17; i++) {
        char nm[24];
        int len = snprintf (nm, sizeof nm, "p_choice_pic%02d_c", i + 1);
        u8 key[24] = { 0 };
        key[0] = (u8) (len << 1);
        memcpy (key + 1, nm, len + 1);
        u64 node = ChoiceLookupAnchor (mgr, This + 0x90, (u64) list, (u64) key);
        if (node == 0) continue;
        const AetLayoutData *l = (const AetLayoutData *) node;
        f32 sx = l->matrix.x.x, sy = l->matrix.y.y;
        if (sx <= 0.05f || sx >= 8.0f || sy <= 0.05f || sy >= 8.0f) continue;
        s_choiceAnchor[i] = { l->position.x, l->position.y, sx, sy, l->opacity, true };
        found++;

        // Same row's status-badge node (the name the PS4 list uses for the
        // badge under the plate). Resolved with the same key so it lands on the
        // same row; a miss just leaves the fallback constants in charge.
        int len2 = snprintf (nm, sizeof nm, "p_choice_status%02d_c", i + 1);
        u8 key2[24] = { 0 };
        key2[0] = (u8) (len2 << 1);
        memcpy (key2 + 1, nm, len2 + 1);
        u64 node2 = ChoiceLookupAnchor (mgr, This + 0x90, (u64) list, (u64) key2);
        if (node2 == 0) continue;
        const AetLayoutData *l2 = (const AetLayoutData *) node2;
        f32 sx2 = l2->matrix.x.x, sy2 = l2->matrix.y.y;
        if (sx2 <= 0.05f || sx2 >= 8.0f || sy2 <= 0.05f || sy2 >= 8.0f) continue;
        s_statusAnchor[i] = { l2->position.x, l2->position.y, sx2, sy2, l2->opacity, true };
        foundStatus++;
    }

    // The stock cost drawer places each price digit on its OWN anchor,
    // "p_choice_cost_num%02d_c" (0xac413f in main). Resolve the same nodes so
    // the digits land where the AET puts them instead of a hand-tuned offset.
    int foundDigits = 0;
    for (int i = 0; i < 6; i++) {
        char nm3[32];
        int len3 = snprintf (nm3, sizeof nm3, "p_choice_cost_num%02d_c", i + 1);
        u8 key3[32] = { 0 };
        key3[0] = (u8) (len3 << 1);
        memcpy (key3 + 1, nm3, len3 + 1);
        u64 node3 = ChoiceLookupAnchor (mgr, This + 0x90, (u64) list, (u64) key3);
        if (node3 == 0) continue;
        const AetLayoutData *l3 = (const AetLayoutData *) node3;
        s_digitAnchor[i] = { l3->position.x, l3->position.y, l3->matrix.x.x, l3->matrix.y.y, l3->opacity, true };
        foundDigits++;
    }
    /* WriteLog ("[CANA] digit anchors %d/6\n", foundDigits) */;
    s_choiceAnchorCount = found;
    /* WriteLog ("[CANA] resolved %d/17 cards, %d status badges\n", found, foundStatus) */;
    return found > 0;
}

static i32 s_anchorHits = 0;
// The args block of the module ring rows, remembered so the DRAW hook can tell
// them apart from every other sprite in the game (scaling by priority alone
// wrecked half the interface).
static SprArgs *volatile s_ringBlock = nullptr;
// The ring's icon ids, indexed by ring slot: the DRAW receives a heap copy of
// the args (device log [DRW]: blk=0x236c00.., not the stack block), so the
// only dependable identity at the draw is the sprite id itself.
static volatile i32 s_ringIds[48] = { 0 };
static f32 s_cursorScale = 1.0f;   // cursor row's engine scale, learned per frame
// Probe: a sprite drawn with a ring-like priority/scale that is NOT our block.
// Written on the render thread (memory only, no logging there), reported once
// from the module sprite hook, which runs on the main thread.
static SprArgs *volatile s_drwBlk = nullptr;
static volatile i32 s_drwPrio = -1;
static volatile i32 s_drwId   = -1;
static volatile u32 s_drwSc   = 0;   // rows whose anchor transform was applied

static bool s_charaDead = true;    // set by every leave event, cleared on entering customize
// The drum's rows are SPRITES (the AET prio 10/11 plays are only the pills), and
// only the sprite carries the cursor row's drift -- the anchors never do. Their
// live positions are collected in the sprite pass and sorted by y each frame.
static f32 s_sprRowX[8] = { 0 }, s_sprRowY[8] = { 0 };
static int s_sprRowN = 0;
// The ITEM and HAIR rings are drawn by DIFFERENT engine functions with the
// same sprite-block layout (verified in the disassembly):
//   items: FUN_00787f80, block built at sp+0x28 (= X[29]-0x298), row index W28,
//          block writes end at 0x7882b4 -> hook at 0x7882b8
//   hair : FUN_0077d8b0, block at   sp+0x50 (= X[29]-0x350), row index W26,
//          block writes end at 0x77dd40 -> hook at 0x77dd44
// Capture ONLY (no writes): the module hook's priority/anchor work is specific
// to that list, and touching another screen's args blind is how a build crashes.
static void CaptureForeignCard (u64 rec, u32 priority, i32 index, i32 kind, u64 This) {
    if (rec == 0 || index < 0 || index >= 24) return;
    // Entering a different ring: the SET flags are keyed by SLOT, and slots are
    // reused between rings, so a ring must not inherit the previous one's bits.
    // That stale carry-over is the "every item in the middle looks SELECTED at
    // first, until the hair ring refreshes it" glitch.
    if (s_ringKind != kind) {
        for (int j = 0; j < 24; j++) { s_cardEq[j] = false; s_cardEq2[j] = false; }
        s_hairWornRec = 0; s_hairWornStamp = -1000;
    }
    s_hookCalls++;
    s_cardOk[index]    = true;
    s_cardCur[index]   = (priority == 14);
    s_cardStamp[index] = s_frm;
    if (priority == 14) s_cardCurStamp[index] = s_frm;
    s_cardRec[index]   = rec;
    s_cardId[index]    = (i32) *(const u32 *) rec;
    s_cardThis[index]  = This;
    s_ringKind = kind; s_ringKindStamp = s_frm;
    if (priority == 14) s_cardCursorIdx = index;
}

// DrawMdlPlate (0x793FD0) draws the HEXAGON of each slot and picks its
// priority as 10/11 at 0x7940A0 (`cinc w26,w8,eq`), used two instructions later
// by the args builder. Keep the same ladder the icons use, one step down, so:
//   hexagon(slot) = icon(slot) - 1  ->  every further sprite is cut by the
//   nearer slot's hexagon, and a slot's own hexagon never covers its icon.
HOOK_DEFINE_INLINE(PlatePrioInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        i32 slot = (i32) ctx->X[24];
        i32 d = slot - s_cardCursorIdx;
        if (d < 0) d = -d;
        // TEST: force 0. If the backdrops do NOT change on device, this hook
        // never reaches the priority the plate is actually drawn with.
        (void) d;
        i32 p = 0;
        if (p < 0) p = 0;
        ctx->X[26] = (u64) (u32) p;
    }
};

HOOK_DEFINE_INLINE(SetModuleSprArgsInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        // Installed at 0x796784 -- AFTER the engine's own writes into this block
        // (id +4, attr +0x0C, priority +0x1C at 0x79677c, trans +0x34..). An
        // inline hook replays the replaced instruction AFTER the callback
        // (see nx64/inline_impl.cpp: cb entry = callback, then branch to the
        // trampoline), so hooking the earlier site (0x796750, the port's
        // address) meant the engine's own writes landed on top of ours -- which
        // is why v178 changed nothing.
        //
        // The engine gives every row just two priorities (14 for the centre
        // entry, 10 for the rest, 0x796768), so the whole ring sits in two
        // layers and the draw order inside them is whatever order the sprites
        // happened to be submitted in. The PS4 mod instead derives the number
        // from the ring index -- centre highest, entries past the ring pushed
        // below the visible range. X[0] = the SprArgs block, X[28] = the index.
        // X[0] is NOT the args block here. The block is built at sp+0x28 and
        // passed to the aggregate constructor at 0x615240, whose *return* value
        // is not the block: that function ends on `mov x0, x21` + `bl 0x73990`
        // and falls into its epilogue (0x61530c..0x61534c), so x0 on the way out
        // is whatever that last call left there. Reading the block through X[0]
        // read a field of some unrelated object (it came back as 0 in the device
        // log -- see [SPRA] engine=0), so every priority this hook ever "set"
        // went into that same unrelated object and the ring never moved.
        //
        // The block is a stack local of FUN_00796450: prologue `str d14,[sp,#-160]!`
        // moves sp by 0xA0, `add x29, sp, #0x90` and then `sub sp, sp, #0x230`, so
        // x29 = sp + 0x2C0 and the block at sp+0x28 = X[29] - 0x298. That also
        // matches the engine's own x29-relative use of it (`stur x8, [x29, #-136]`
        // at 0x79665c stores the block's end pointer, sp+0x28+0x140).
        auto *args = reinterpret_cast<SprArgs *>(ctx->X[29] - 0x298);

        // Sanity gate: the engine stamps the block right before this site with
        // `mov x8,#0xe0000000e; str x8,[sp,#72]` (0x796750) -- that 64-bit
        // immediate is 0x0000000E0000000E, i.e. BOTH resolution fields become
        // 0x0E (they show up as `res=14` in the text probe). v187/v188 gated on
        // 0xE0000000 because I split that hex constant wrong, so the gate never
        // passed and nothing was ever written. [SPRD] from the device log proved
        // the frame-derived pointer is the right one: fp8=0000000e and
        // fpPrio=10, the engine's own non-cursor priority.
        bool valid = (reinterpret_cast<u32 *>(args)[8] == 0x0Eu &&
                      reinterpret_cast<u32 *>(args)[9] == 0x0Eu);
        if (valid) {
            // The row SLOT is the submission order, not X[28]: the [HSLOT]
            // probe shows the ring's 17 backdrops arriving in order 0..16 with
            // the cursor at 13, while X[28] says 8 for the same frame. Keying
            // our captures on X[28] put the whole priority ladder on the wrong
            // slot, which is why the far end kept ordering itself wrongly.
            static i32 s_rowOrd = 0, s_rowFrame = -1;
            if (s_rowFrame != (i32) s_frm) { s_rowFrame = (i32) s_frm; s_rowOrd = 0; }
            i32 slot = s_rowOrd++;
            if (slot > 23) slot = 23;
            i32 index = slot;

            // The engine's own cursor flag. It writes this row's priority at
            // 0x796768 as `csel w9, #14, #10` -- 14 when the row's item index
            // equals the widget's cursor (`0x14c800`, read at 0x79675c). This
            // hook is at 0x796784, i.e. AFTER that store, so the value sitting
            // in the block is the engine telling us exactly which row is the one
            // under the cursor.
            i32 engine = args->priority;
            s_ringBlock = args;
            if (index >= 0 && index < 24) s_ringIds[index] = args->id;

            // Remember where the cursor actually is. It is NOT a fixed slot: the
            // ring is not snapped, so as the list scrolls the cursor item sits at
            // a different index every frame -- which is why a fixed "centre = 8"
            // ladder (the PS4 formula, which assumes a settled list) handed the
            // row under the cursor a different priority on every step, and the
            // row ended up in front on one frame and behind the neighbours, the
            // model or the name plate on the next.
            static i32 s_cursor = 8;
            if (engine == 14) s_cursor = index;

            // Per-card live geometry for the status badges (see s_cardX above).
            if (index >= 0 && index < 24) {
                s_hookCalls++;
                s_cardOk[index]    = true;
                s_cardCur[index]   = (engine == 14);
                if (engine == 14) s_cardCurStamp[index] = s_frm;
                s_cardStamp[index] = s_frm;
                s_cardRec[index]   = ctx->X[22];
                s_cardThis[index]  = ctx->X[19];
                if (s_ringKind != 1) {   // entering the module ring: drop stale slot bits
                    for (int j = 0; j < 24; j++) { s_cardEq[j] = false; s_cardEq2[j] = false; }
                    s_hairWornRec = 0; s_hairWornStamp = -1000;
                }
                s_ringKind = 1; s_ringKindStamp = s_frm;
                s_cardId[index]    = (ctx->X[22] != 0) ? (i32) *(const u32 *)(ctx->X[22]) : -1;   // the row record the engine draws this card from
                if (engine == 14) {
                    s_cardReg21 = ctx->X[21]; s_cardReg22 = ctx->X[22];
                    s_cardReg26 = ctx->X[26]; s_cardReg0  = ctx->X[0];
                }
                if (engine == 14) s_cardCursorIdx = index;
                // The engine's own SET test (FUN_00795c20):
                //   row item index == *(screen + 0x2C)
                {
                    const i32 worn = *(const i32 *) ((const u8 *) ctx->X[19] + 0x2C);
                    s_cardEq[index] = ((i32) ctx->X[26] == worn);
                }
            }

            // Fan depth from the cursor row, the PS4 ladder's shape
            // ((index > 8 ? -index + 17 : index + 2) * 2 + 5) but measured from
            // the live cursor instead of a fixed slot, and with its top at 21
            // instead of 25: the FT help window sits at 0x16 (22) in this pack
            // (genericDialog.cpp), and a ring entry has to stay under a dialog
            // that covers the middle of the screen -- at 25 the middle entry
            // painted over the help window. The floor keeps the tail above the
            // row plates, which sit at 4.
            // Ring order ladder: the engine only has 14/10, so the port gives
            // every slot its own step. The HEXAGON of the same slot is put one
            // below it by PlatePrioInline (0x7940A4), so each hexagon sits under
            // its own sprite and every further sprite is cut by the nearer one.
            i32 d = index - s_cursor; if (d < 0) d = -d;
            i32 prio = 15 - d * 2; if (prio < 5) prio = 5;
            args->priority = prio;

            // ---- The PS4 way: a row's position, SIZE and alpha are AET anchor data,
            // not code. The reference mod does exactly this in SetModuleSprArgs
            // (PS4 0x140692C73):
            //
            //     sprintf(buf, "p_choice_mdl_pic%02d_c", index + 1);
            //     if (auto ph = comp->find(buf)) {
            //         args->trans    = ph->position;
            //         args->scale.x  = ph->matrix.x.x;
            //         args->scale.y  = ph->matrix.y.y;
            //         args->color[3] = ph->opacity * 255.0f;
            //     }
            //
            // That is why the centre entry is bigger there and the side ones are
            // smaller -- and why that mod never multiplies a scale by hand. The
            // ring transform this port gets from the Switch widget is one size
            // for every slot, so without this every icon has the centre's size.
            //
            // This pack spells the same anchors without "mdl" --
            // `p_choice_pic%02d_c`, 19 of them, inside item_region_list_loop
            // (COMP[200]) -- so the name is built the same way and the values
            // are taken from the node.
            // The row's position, SIZE and alpha come from the pack's own
            // anchor p_choice_picNN_c -- that is how PS4 does it (the reference
            // mod reads the same four values off p_choice_mdl_picNN_c), and it
            // is why the centre entry there is bigger and the sides smaller
            // without anyone multiplying a scale. Resolved once, gated by a
            // cooldown so a miss cannot spin the engine's lookup every frame.
            if (s_choiceAnchorCount == 0) {
                if (s_choiceAnchorCooldown > 0) s_choiceAnchorCooldown--;
                else { s_choiceAnchorCooldown = 120; ResolveChoiceAnchors (ctx->X[19]); }
            }
            if (index >= 0 && index < 17 && s_choiceAnchor[index].ok) {
                const ChoiceRowAnchor &ra = s_choiceAnchor[index];
                args->trans.x  = ra.x;
                args->trans.y  = ra.y;
                args->scale.x  = ra.sx;
                args->scale.y  = ra.sy;
                args->color[3] = static_cast<u8>(ra.op * 255.0f);
                s_anchorHits++;
            }

            // Live geometry for the status badges: taken AFTER the anchor block
            // above so it is the final transform the card will be drawn with.
            if (index >= 0 && index < 24) {
                s_cardX[index] = args->trans.x;
                s_cardY[index] = args->trans.y;
                s_cardS[index] = args->scale.y;
                s_cardA[index] = args->color[3];   // the card's own alpha this frame
                s_cardP[index] = prio;             // the priority the icon draws at
            }

            // Size: every row gets 1.00 from the engine; the row that is not the
            // cursor is brought down. Safe here because the two `stp`s that
            // write scale.X/. Y have already executed (see the install offset).
            if (engine == 14) {
            s_cursorScale = args->scale.x;
        } else if (s_cursorScale > 0.01f && s_cursorScale < 8.0f) {
            args->scale.x = s_cursorScale * 0.75f;
            args->scale.y = s_cursorScale * 0.75f;
        }
            // Chara drum rows: prio 10 is an ordinary row, 11 the cursor row (which
            // drifts as the drum turns). Collected here so the Vocal/Guest plates can
            // sit on the LIVE row, cursor included.
            // NOTE: no `!s_charaDead` here: this capture is the LIVE-NESS test the row
            // plates use ("the pills are still being drawn"), and the flag stays set
            // after a preview until the footer replays.
            if ((prio == 10 || prio == 11) && s_sprRowN < 8) {
                s_sprRowX[s_sprRowN] = args->trans.x;
                s_sprRowY[s_sprRowN] = args->trans.y;
                s_sprRowN++;
            }
            static int n = 0;
            if (n < 24) { n++; /* WriteLog ("[SPRA] idx=%d engine=%d cur=%d prio=%d id=%X sc=%.2f,%.2f hits=%d\n", index, engine, s_cursor, prio, args->id, args->scale.x, args->scale.y, s_anchorHits) */; }
            static bool drw = false;
            if (!drw && s_drwBlk != nullptr) {
                drw = true;
                /* WriteLog ("[DRW] id=%X prio=%d sc=%08x blk=%p\n", (u32) s_drwId, (i32) s_drwPrio, (u32) s_drwSc, (void *) s_drwBlk) */;
            }
        }
    }
};

// ---------------------------------------------------------------------------
// PROBE: the module list's per-frame builder FUN_00795c20 (this, mode).
//
// This is the module screen's per-frame pass -- the same role SoundMenuPassHook
// (0x79de20) plays for the button-FX screen: an ordinary function called from
// the game's update, NOT the AET play/core/display path and NOT an inline site,
// so it is the safe place to issue the plays the PS4 screen makes (cards,
// hexagons, name plates, price). The inline-site play at 0x796790 wedged the
// screen (2026-11-25), so this site has to be PROVEN first.
//
// LOG ONLY for this build: no plays, no writes.
// ---------------------------------------------------------------------------
static bool s_charaPreview = false;   // the customize screen is in PREVIEW state
static bool s_charaSelfPlay = false;  // inside our own badge re-play (ignore it)
static i32 s_charaMidSubCard = 0;     // the "sub" plate shown when a guest is in the middle
static int s_charaMidType = -99;      // the middle character's part type it was chosen for
static i32 s_ownId[3][4]   = { {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0} };   // OUR badge layers (part, number, hair, cos)
static int s_ownKind[3][4] = { {-1, -1, -1, -1}, {-1, -1, -1, -1}, {-1, -1, -1, -1} };  // what each one currently shows
static char s_ownHairNm[3][24];   // the hair-info layer name currently up per slot
static i32 s_ownCard[3]     = { 0, 0, 0 };   // OUR plate per slot
static int s_ownCardKind[3] = { -1, -1, -1 };  // 1 = guest plate, 2 = vocal plate

// (s_mdlScreen is defined near the footer state above; the module list pass
// fills it every frame.)

HOOK_DEFINE_TRAMPOLINE(ModuleListPassProbe) {
    static void Callback(u64 a1, i32 a2) {
        if (a1 != 0) s_mdlScreen = a1;   // the object the chara list hangs off
        s_mdlMode = a2;                  // 1/2 list, 3 preview (drives mdl03_footer)
        static int n = 0;
        if (n < 20) { n++; /* WriteLog ("[MDP] pass this=%p mode=%d\n", (void *) a1, a2) */; }
        // PREVIEW state, computed exactly the way this screen's own tick does it
        // (FUN_0079a950):
        //   preview = *(char*)(screen + 0x26) != 0 || *(int*)(*(screen+0x308)+0x24) == 4
        // The eboot draws no chara badges in preview, so the badge tick needs it.
        if (a1 != 0) {
            u64 w = *(u64 *) (a1 + 0x308);
            bool pv = (*(char *) (a1 + 0x26) != 0) ||
                      (w != 0 && *(i32 *) (w + 0x24) == 4);
            static bool last = false;
            if (pv != last) { last = pv; /* WriteLog ("[MDP] preview=%d\n", (int) pv) */; }
            s_charaPreview = pv;
        }
        Orig (a1, a2);
    }
};

// =========================================================================
// =========================================================================

// Pack-styled row plate, exactly as the PS4 screen picks it (eboot FUN_00674ab0:
// the row's suffix comes from the MODULE's attr, not from the list --
// `(attr & 0xC) == 8` -> "_f", `== 4` -> "_t", anything else -> "_etc"; the
// cursor row swaps the base name for its `_sel` variant). The AET pack carries
// all six layers (choice_list_base[_sel]_{etc,f,t}, checked in
// aet_ps4_custom.bin), so the name alone decides the art.
//
// The row's record is the same ModuleData the engine draws the row from:
// vector at This+0x2B0 (pointer elements, 8 bytes), id at +0x00 and shop price
// at +0x98 (FUN_00796990 reads that field at 0x7968c4). The record layout is
// the PS4 one, so attr sits at +0xB0; range-checked, a miss keeps the neutral
// plate instead of guessing.
static const char *PackRowPlateName (u64 This, i32 rowItem, bool sel) {
    bool fs = false, ct = false;
    if (IsAppPtr (This) && rowItem >= 0) {
        const u64 vec = *(const u64 *) (This + 0x2B0);
        if (IsAppPtr (vec)) {
            const u64 base = *(const u64 *) vec;
            const u64 end  = *(const u64 *) (vec + 8);
            if (IsAppPtr (base) && end > base && (u64) rowItem < ((end - base) >> 3)) {
                const u64 rec = *(const u64 *) (base + (u64) rowItem * 8);
                if (IsAppPtr (rec)) {
                    const u32 attr = *(const u32 *) (rec + 0xB0);
                    fs = (attr & 0xC) == 8;
                    ct = (attr & 0xC) == 4;
                }
            }
        }
    }
    if (fs) return sel ? "choice_list_base_sel_f" : "choice_list_base_f";
    if (ct) return sel ? "choice_list_base_sel_t" : "choice_list_base_t";
    return sel ? "choice_list_base_sel_etc" : "choice_list_base_etc";
}

HOOK_DEFINE_INLINE(ChoiceListRowPlateInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        // Installed at 0x795e08 (`mov w4, wzr`, the action argument) inside
        // FUN_00795c20 -- the module list's per-row builder, one iteration per
        // ring slot (loop head 0x795d00, back edge 0x79625c). By that point:
        //
        //   X[22] = This+0x110, the list widget -- stored once at 0x795c90 and
        //           only read afterwards anywhere in the function;
        //   X[23] = the row's item index, `0x14c7e0(widget, ringSlot)`;
        //   X[2]  = the plate name the engine wants;  X[3] = its priority (9).
        //
        // The widget's cursor is its first word: 0x14c800 is literally
        // `ldr w0,[x0]; ret` and the engine compares exactly that field against
        // the row's item index at 0x79675a to decide which row is the selected
        // one. It has to be compared here because the name the engine hands us
        // is "choice_list_mdl_base_sel" for EVERY row (its `_sel` means "row of
        // the focused list", see the note in mod_ft.cpp) -- the name alone can
        // never tell us which row is under the cursor.
        //
        // So this is the PS4 mod's own LoadModuleChoiceList choice
        // (`centerModule ? "choice_list_mdl_base_etc_sel" : "choice_list_mdl_base_etc"`),
        // done on the row the engine itself considers selected: the pack's
        // SELECTED plate (bigger, carries the selection animation) for that row,
        // the plain plate for all the others.
        u64 widget  = ctx->X[22];
        if (!IsAppPtr (widget) || widget < 0x110) return;
        i32 rowItem = static_cast<i32>(ctx->X[23]);
        i32 slot    = static_cast<i32>(ctx->X[25]);
        i32 cursor  = *reinterpret_cast<i32 *>(widget);
        bool isCursor = (rowItem == cursor);

        const char *plate = PackRowPlateName (widget - 0x110, rowItem, isCursor);
        ctx->X[2] = reinterpret_cast<u64>(plate);

        // Ordinary rows keep the flat 4 -- under that value the plates sit
        // correctly below the icon sprites and that behaviour is confirmed
        // working, so they are not fanned out. The row under the cursor is the
        // one that was wrong: with a flat 4 its plate had no top rung, so it
        // slid under the icons, vanished or sat over the model depending on
        // where the row was in the ring. It gets 14 -- above every ordinary
        // plate and just below its own icon (the sprite ladder tops at 15).
        ctx->X[3] = isCursor ? 14 : 4;

        static int n = 0;
        if (n < 12) { n++; /* WriteLog ("[CLP] item=%d cur=%d sel=%d slot=%d plate=%s\n", rowItem, cursor, (int)isCursor, slot, plate) */; }
    }
};

// ---- Hair and item row plates: the same per-row choice as the module list,
// at the create call of each screen's own builder.
//   hair 0x77D31C (name in x2, prio w3, act w4=0; the engine's own cursor test
//                 is the `cmp w23, w24` right after the call);
//   item 0x7879F4 (same shape as the module builder; `cmp w28, w23` after it).
static void HairPackRemember (u32 spriteId, u8 pack);   // defined with the badge helpers below

// The ring's row -> item value (`0x14c7e0(widget, slot)`).
FUNCTION_PTR (i32, ChoiceRowItem, 0x14C7E0, u64 widget, i32 slot);

HOOK_DEFINE_INLINE(HairRowPlateInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        // The engine's own cursor test at this site (the `cmp w23, w24` right
        // after the create call): X[23] is the row's item index, X[24] the
        // widget's cursor. This is what the module rows use and what the pack's
        // `_sel` plate (the SELECTED row) is keyed on.
        const i32 rowItem = static_cast<i32>(ctx->X[23]);
        const i32 cursor  = static_cast<i32>(ctx->X[24]);
        const bool sel = (rowItem == cursor);
        // Hairstyles are tied to modules, so their plate follows the BOUND
        // module's pack exactly like the module rows do. The hair row record is
        // at sp+0x70 (X[0] is the args block at sp+0x810 -> offset 0x7A0) and
        // the bound module id is the field the ring's own cost drawer feeds to
        // DivaDbLookup (0x77d508: `ldr w1,[x26,#84]`). That lookup's entry
        // carries the same +0xB0 attr field the module records have.
        u32 attr = 0;
        if (ctx->X[0] >= 0x7A0 && IsAppPtr (ctx->X[0] - 0x7A0)) {
            const u64 rec = *(const u64 *) (ctx->X[0] - 0x7A0);
            if (IsAppPtr (rec)) {
                const i32 did = *(const i32 *) ((const u8 *) rec + 0x54);
                if (did >= 0) {
                    static u8 dbBuf[0x1A0];
                    void *mgr = DivaDbMgr ();
                    if (mgr != nullptr) {
                        memset (dbBuf, 0, sizeof dbBuf);
                        DivaDbLookup (mgr, (u32) did, dbBuf);
                        attr = *(const u32 *) (dbBuf + 0xB0);
                    }
                }
                const bool fs0 = (attr & 0xC) == 8;
                const bool ct0 = (attr & 0xC) == 4;
                HairPackRemember (*(const u32 *) ((const u8 *) rec + 0x30),
                                  fs0 ? 1 : ct0 ? 2 : 0);
            }
        }
        const bool fs = (attr & 0xC) == 8;
        const bool ct = (attr & 0xC) == 4;
        const char *plate = fs ? (sel ? "choice_list_base_sel_f" : "choice_list_base_f")
                          : ct ? (sel ? "choice_list_base_sel_t" : "choice_list_base_t")
                               : (sel ? "choice_list_base_sel_etc" : "choice_list_base_etc");
        ctx->X[2] = reinterpret_cast<u64>(plate);
        ctx->X[3] = sel ? 14 : 4;
        // ---- STATUS source for the hair ring ----------------------------
        // This site IS the hair ring's own status pass: the engine plays
        // choice_list_status_itm_seticn_sel for the worn row from HERE, and its
        // test is two instructions before our hook site:
        //     0x77d568  ldr  w8, [x20, #0x2C]   ; the screen's worn-row slot
        //     0x77d56c  cmp  w23, w8           ; w23 = this row's slot
        // X[20] is the SCREEN here. The sprite pass's X[19] does NOT hold the
        // screen: FUN_0077d8b0 saves it to sp+32 and the sprite loop loads a
        // STACK TEMP into x19 (0x77dc74), so reading screen+0x2C through X[19]
        // (as the sprite hook did) read stack garbage -- that is the "fake"
        // status. X[26] is the row's on-screen index (0..16) in BOTH loops and
        // is the key the badge loop uses.
        // Only the status BIT is published here; the "row is on screen" stamps
        // stay with the sprite pass, so the badge appears together with the
        // sprite, exactly as in the module and item rings.
        {
            const i32 key  = static_cast<i32>(ctx->X[26]);
            const i32 slot = static_cast<i32>(ctx->X[23]);
            const i32 worn = IsAppPtr (ctx->X[20])
                                 ? *(const i32 *) ((const u8 *) ctx->X[20] + 0x2C) : -1;
            const bool eq = (slot >= 0 && slot == worn);
            if (key >= 0 && key < 24) { s_cardEq[key] = eq; s_cardEq2[key] = eq; }
        }
        // NOTE: this hook does NOT publish card geometry / on-screen stamps. This site is the
        // PLATE loop of FUN_0077d8b0 (w23 = the row's vector slot, w24 = the
        // cursor index, w26 = the row's list index) -- a different loop, with a
        // different row numbering, than the sprite pass at 0x77dd44 (slot = w28,
        // list index = w26, record = x22). An earlier build wrote s_cardEq /
        // s_cardStamp / s_cardOk from here: the status landed on the wrong row's
        // slot and the rows were marked "on screen" one pass before the sprites
        // existed, so the badges drew for one frame and then vanished. The item
        // ring has no such bug because ItemRowPlateInline is a pure rename --
        // hair now matches it; the status comes only from the sprite pass.
        static i32 lr[24]; static i32 lc[24];
        static bool init = false;
        if (!init) { init = true; for (int i = 0; i < 24; i++) { lr[i] = -999; lc[i] = -999; } }
        const i32 slot = static_cast<i32>(ctx->X[26]);
        if (slot >= 0 && slot < 24 && (lr[slot] != rowItem || lc[slot] != cursor)) {
            lr[slot] = rowItem; lc[slot] = cursor;
            /* WriteLog ("[HLP] slot=%d row=%d cur=%d sel=%d attr=%X plate=%s\n",
                      slot, rowItem, cursor, (int) sel, attr, plate) */;
        }
    }
};

HOOK_DEFINE_INLINE(ItemRowPlateInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        bool sel = (static_cast<i32>(ctx->X[23]) == static_cast<i32>(ctx->X[28]));
        ctx->X[2] = reinterpret_cast<u64>(sel ? "choice_list_base_sel_etc"
                                               : "choice_list_base_etc");
        ctx->X[3] = sel ? 14 : 4;
        static int n = 0;
        if (n < 8) { n++; /* WriteLog ("[ILP] sel=%d\n", (int) sel) */; }
    }
};

// Hair / item icon size, same rule as the module list: the engine hands every
// slot scale 1.00, so the rows that are not the cursor are brought down. The
// block is taken from the frame and gated by the engine's 0x0E stamp, so a
// wrong offset can never scribble a random object (that is what crashed the
// module version when it trusted X[0]).
// Is this sprite id actually in the loaded sprite DB? The engine draws a row's
// thumbnail id blindly (DrawSpr only checks the SET loader, not the id), so an
// id from art this pack does not carry paints nothing while the row's plate,
// name and status all still show. GetSpriteInfoById/lookup mirror the engine's
// own two-step (see ThumbnailLoader.cpp: 0x61DA50 + OFFSET_SPR_DB_PTR).
FUNCTION_PTR (void *, SprDbInfoById, 0x61DA50, void *db, i32 id);

// ---- Random-module preview: NSW rand silhouettes -> the pack's PS4 twins ---
// FUN_001508e0 is the engine's random-preview draw -- the NS copy of eboot
// FUN_00116d30: for module pseudo ids -2..-12 it reads the per-character id
// tables at 0xB11b18 (char map), 0xB11b40 (RND_ALL) and 0xB11b6c (RND_ONLY),
// which hold the NS ids 0xD895..0xD8A8, and resolves each through
// GetSpriteInfoById (0x61DA50) before taking info[6] as the texture.
// Those sprites live in the NS custom set, which this port replaces with the
// PS4 one, so the texture lookup comes back wrong and the engine paints its
// giant grey DUMMY placeholder. The two games' tables agree element for
// element, so the PS4 twin of an NS random id is simply id-0x1147
// (0xC74E..0xC761 = SPR_PS4_CUSTOM_RND_*); hand that SpriteInfo back instead.
// 0xE3AA (NS RND_INFO) -> 0xC738 (PS4 RND_INFO_01).
static volatile u32 s_missRing[32];
static std::atomic<int> s_missN{0};
static volatile u32 s_rndRing[16];
static std::atomic<int> s_rndN{0};
// Config VALUE glyph draws seen by the renderer (SprDrawProbeHook). Written on
// the render thread, read/logged from the update tick.
static volatile u32 s_cfgGType[32];   // original NSW id
static volatile u32 s_cfgGTwin[32];   // id after our twin remap
static volatile f32 s_cfgGX[32], s_cfgGY[32], s_cfgGS[32];
static volatile i32 s_cfgGP[32];
static std::atomic<int> s_cfgGN{0};

HOOK_DEFINE_TRAMPOLINE(GetSprInfoSwapHook) {
    static void *Callback(void *db, i32 id) {
        void *r = Orig(db, id);
        const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        void **def = (void **) (base + 0xCE23A8);
        const bool isDef = (r == nullptr) ||
                           (def != nullptr && *def != nullptr && r == *def);
        if (s_custFooterActive) {
            const u32 uid = (u32) id;
            if ((uid >= 0xD895u && uid <= 0xD8A8u) || uid == 0xE3AAu) {
                int n = s_rndN.load(std::memory_order_relaxed);
                if (n < 16) { s_rndRing[n] = uid; s_rndN.store(n + 1, std::memory_order_release); }
                const u32 twin = (uid == 0xE3AAu) ? 0xC738u : (uid - 0x1147u);
                void *r2 = Orig (db, (i32) twin);
                if (r2 != nullptr &&
                    !(def != nullptr && *def != nullptr && r2 == *def))
                    return r2;
            }
            // Config row VALUE glyphs. The engine maps each option value to a
            // glyph index (FUN_00745be0) and resolves it to a sprite in the
            // screen's own tree -- which holds the NSW CUSTOM_CONFIG_ICON ids
            // (the face-button / arrow / slide icons). The PS4 pack ships 14 of
            // those icons under different ids, so every value painted nothing
            // (the right half of each plate stayed an empty hexagon). Twin them
            // by NAME (spr_db_ns/spr_db_pc):
            //   0xD87C..0xD887 ICON_00..11 -> 0xBF32..0xBF3D (id - 0x194A)
            //   0xD888 ICON_12 -> 0xC505, 0xD889 ICON_13 -> 0xC506
            //   PLUS_ICON02..04 (0xD892..0xD894, the "+" separators between a
            //   multi-icon value) -> 0xC4F9..0xC4FB.
            u32 cfgTwin = 0;
            if (uid >= 0xD87Cu && uid <= 0xD887u) cfgTwin = uid - 0x194Au;      // ICON_00..11
            else if (uid == 0xD888u)               cfgTwin = 0xC505u;            // ICON_12
            else if (uid == 0xD889u)               cfgTwin = 0xC506u;            // ICON_13
            else if (uid >= 0xD892u && uid <= 0xD894u) cfgTwin = uid - 0x1399u;  // PLUS_ICON02..04 -> 0xC4F9..0xC4FB
            // ICON_14..21 (0xD88A..0xD891) are the second-style copies of the
            // 8 button/arrow glyphs (△□✕○↑←↓→) -- the device [VGT] glyph trees
            // reference them for characters whose melody-icon row uses that
            // style. PS4 ships only the base copies (ICON_02..09), so map by
            // shape/order: 0xD88A..0xD891 -> 0xBF34..0xBF3B (id - 0x1956).
            else if (uid >= 0xD88Au && uid <= 0xD891u) cfgTwin = uid - 0x1956u;
            if (cfgTwin != 0) {
                void *r2 = Orig (db, (i32) cfgTwin);
                if (r2 != nullptr &&
                    !(def != nullptr && *def != nullptr && r2 == *def)) {
                    static int nci = 0;
                    if (nci < 16) { nci++; /* WriteLog ("[CIC] %X -> %X\n", uid, cfgTwin) */; }
                    return r2;
                }
            }
            // Item-ring "default item" row icon (the INFO category icon shown in
            // the item info panel): the NSW INFO_ITEM_ICON_* set -> the PS4
            // ITEM_ITEM_ICON_* set, matched by name (HEAD = 頭 = ZUJO).
            //   NSW 0xD715 FACE -> 0xBA6D   NSW 0xD717 HEAD -> 0xBA70 (ZUJO)
            //   NSW 0xD719 NECK -> 0xBA73   NSW 0xD718 BACK -> 0xBA75
            u32 itemIconTwin = 0;
            if      (uid == 0xD8F3u) itemIconTwin = 0xBA6Au;   // FACE
            else if (uid == 0xD8F2u) itemIconTwin = 0xBA6Cu;   // HEAD -> ZUJO
            else if (uid == 0xD8F1u) itemIconTwin = 0xBA6Bu;   // NECK
            else if (uid == 0xD8F4u) itemIconTwin = 0xBA69u;   // BACK
            if (itemIconTwin != 0) {
                void *r2 = Orig (db, (i32) itemIconTwin);
                if (r2 != nullptr &&
                    !(def != nullptr && *def != nullptr && r2 == *def))
                    return r2;
            }
            if (isDef && id != -1) {
                int n = s_missN.load(std::memory_order_relaxed);
                if (n < 32) {
                    bool dup = false;
                    for (int i = 0; i < n; i++) if (s_missRing[i] == (u32) id) { dup = true; break; }
                    if (!dup) { s_missRing[n] = (u32) id; s_missN.store(n + 1, std::memory_order_release); }
                }
            }
        }
        return r;
    }
};

// The game's hair-row records already carry the RANDOM hairstyle's thumbnail as
// an NSW id (device log [HID]: the Random row is id=D71F, set=-1, ch=0 -- a
// 0xD71F is LIST_HAIR_THUMB_RLUK). The row only fails to paint because the
// engine's set gate feeds -1 to the loader, never because of the id. These are
// the PS4 twins, matched by sprite NAME (see spr_db_ns/spr_db_pc):
//   0xD71B RALL -> 0xC763, RMIK->0xC764, RRIN->0xC765, RLEN->0xC766,
//   RLUK->0xC767, RKAI->0xC768, RMEI->0xC769, RNER->0xC76A, RHAK->0xC76B,
//   RSAK->0xC76C, RTET->0xC76D, and the "Match Module" row (the plain hair
//   silhouette, NOT a per-character random): 0xDC2E RFIT -> 0xC762. RFIT sits
//   in the NSW set at its own id (0xDC2E, not next to RALL), so without this
//   case the row fell into the per-character fallback below and painted the
//   Miku random thumb.
static u32 Ps4RandomHairThumb (u32 nsId) {
    switch (nsId) {
    case 0xDC2Eu: return 0xC762u;   // RFIT (Match Module)
    case 0xD71Bu: return 0xC763u;   // RALL
    case 0xD71Cu: return 0xC764u;   // RMIK
    case 0xD71Du: return 0xC765u;   // RRIN
    case 0xD71Eu: return 0xC766u;   // RLEN
    case 0xD71Fu: return 0xC767u;   // RLUK
    case 0xD720u: return 0xC768u;   // RKAI
    case 0xD721u: return 0xC769u;   // RMEI
    case 0xD722u: return 0xC76Au;   // RNER
    case 0xD723u: return 0xC76Bu;   // RHAK
    case 0xD724u: return 0xC76Cu;   // RSAK
    case 0xD725u: return 0xC76Du;   // RTET
    }
    return 0;
}

static bool SpriteIdMissing (u32 id) {
    if (id == 0xFFFFFFFFu) return true;
    const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    void *db = *(void **) (base + 0xCDF360);
    void **def = (void **) (base + 0xCE23A8);
    if (db == nullptr) return true;
    void *info = SprDbInfoById (db, (i32) id);
    if (info == nullptr) return true;
    if (def != nullptr && *def != nullptr && info == *def) return true;
    return false;
}

HOOK_DEFINE_INLINE(SetHairstyleSprArgsInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        // Same rules as the module ring: the block is the frame's SprArgs at
        // x29-0x298 (validated by its resolution mode), the engine's own cursor
        // flag is the 14 it writes into the priority, and the sprite id is
        // registered so the DRAW hook can identify the row (it receives a heap
        // copy and cannot be matched by pointer).
        // Hairstyle list: this function's prologue is `add x29,sp,#0x90` +
        // `sub sp,sp,#0x310`, so x29 = sp + 0x3A0, and its args block is built
        // at sp+0x50 (`add x0, sp, #0x50` at 0x77DD04) -> x29-0x350.
        auto *args = reinterpret_cast<SprArgs *>(ctx->X[29] - 0x350);
        u32 res = reinterpret_cast<u32 *>(args)[8];
        if (res != 0x0Eu && res != 0x0Du) return;
        i32 index = static_cast<i32>(ctx->X[26]);
        i32 engine = args->priority;
        static i32 s_cursor = 8;
        static f32 s_ringScale = 1.0f;   // THIS ring's own base scale
        if (engine == 14) {
            s_cursor = index;
            s_ringScale = args->scale.x;
            s_cursorScale = args->scale.x;
            // The cursor's SPRITE ID, for the draw hook: on a landing frame the
            // engine flags TWO rows as cursor (old and new), and this id (the
            // last one flagged in the frame) is the one that stays the cursor.
            s_curId = (u32) args->id;
            s_curIdFrm = s_frm;
        }
        i32 d = index - s_cursor; if (d < 0) d = -d;
        i32 prio = 15 - d * 2; if (prio < 5) prio = 5;
        args->priority = prio;
        // NO size writes here: the engine gives every row its own size and the
        // draw hook brings non-cursor rows down -- by ID, see 0x612310.
        if (index >= 0 && index < 24) s_ringIds[24 + index] = args->id;
        // Live geometry for the plates (same capture as the module/item rings).
        if (index >= 0 && index < 24) {
            s_cardX[index] = args->trans.x; s_cardY[index] = args->trans.y;
            s_cardS[index] = args->scale.y; s_cardA[index] = args->color[3];
            s_cardP[index] = prio;
            // x21 = screen + 0x130 in this loop (X[19] is a stack temp here, see
            // the plate hook above), so recover the screen from it.
            const u64 hairScreen = (ctx->X[21] >= 0x130) ? (ctx->X[21] - 0x130) : 0;
            CaptureForeignCard (ctx->X[22], (u32) engine, index, 3, hairScreen);
            // Same test as the plate pass, evaluated here as well: the plate pass
            // does not run during the ring's in-animation (device [HQB]: entry
            // frames had every row stamped by THIS pass and eq=0 everywhere),
            // which is why the status only appeared after the first scroll.
            // Slot (X[28], the same 0x14c7e0 value the plate pass calls w23)
            // against the screen's worn slot (+0x2C), identical to 0x77d568.
            if (index >= 0 && index < 24 && hairScreen != 0) {
                const i32 worn = *(const i32 *) ((const u8 *) hairScreen + 0x2C);
                s_cardEq[index]  = ((i32) ctx->X[28] == worn);
                s_cardEq2[index] = s_cardEq[index];
            }
        }
        // ---- Random hairstyle row: the engine has no thumbnail for it ------
        // FUN_0077D8B0 builds every row's thumbnail from the row record's
        // +0x30 and then draws it through this gate (0x77DD44):
        //     ldr  w8,[record,#0x30]
        //     cmn  w8,#1            ; id == -1 -> skip the whole draw
        //     ldr  w1,[record,#0x50] ; the row's sprite-set id
        //     bl   FUN_000D87F0      ; set loaded? (queues it otherwise)
        //     bl   DrawSpr
        // The Random hairstyle's record carries -1, so only its backing paints.
        // The pack's own random thumbnail (LIST_HAIR_THUMB_RALL) is drawn here
        // with the row's live transform instead; the engine still skips its own
        // draw for that row, so there is no double image.
        {
            const u64 rec = ctx->X[22];
            const u32 sid = (u32) args->id;
            const u32 set = (rec != 0) ? *(const u32 *) ((const u8 *) rec + 0x50) : 0xFFFFFFFFu;
            // The engine skips its own draw when the record's sprite id is -1
            // or when its set gate rejects the set id. The RANDOM hairstyle row
            // has a real sprite id but set = -1 (log [HID]: id=D71F set=FFFFFFFF
            // at idx=8), so it is skipped and only its plate/name show.
            const bool skipped = (args->id == -1) || (set == 0xFFFFFFFFu) || SpriteIdMissing (sid);
            if (skipped) {
                // Prefer the row's OWN random thumb (it already names the right
                // character for this list); fall back to the per-character
                // table (game table 0xB33508, file 0xB33248), then RALL.
                static const u32 kHairRandThumb[10] = {
                    0xC764u, 0xC765u, 0xC766u, 0xC767u, 0xC768u,
                    0xC769u, 0xC76Au, 0xC76Bu, 0xC76Cu, 0xC76Du,
                };
                u32 tid = Ps4RandomHairThumb (sid);
                if (tid == 0) {
                    const i32 ch = (rec != 0) ? *(const i32 *) ((const u8 *) rec + 0x28) : -1;
                    tid = (ch >= 0 && ch < 10) ? kHairRandThumb[ch] : 0xC763u;
                }
                // The draw hook's cursor test matches by SPRITE ID, but we paint
                // the PS4 twin here while s_curId still holds the engine's
                // original (NSW) id -- so the cursored Random/Match row looked
                // like a side row and got shrunk instead of enlarged. Re-point
                // s_curId at the twin we are about to draw.
                if (engine == 14) { s_curId = tid; s_curIdFrm = s_frm; }
                diva_ftui::SprArgs r = *args;
                r.id   = tid;
                r.attr = 0x400000;   // the engine's own attr for the row thumbs
                // The side-row shrink lives in our draw hook (0x612310): it
                // only shrinks sprites whose id is registered as this ring
                // row's id. This row is skipped by the engine, so register the
                // id we are about to draw or it stays at cursor size.
                if (index >= 0 && index < 24) s_ringIds[24 + index] = (i32) tid;
                diva_ftui::DrawSpr (&r);
            }
        }
        static int n = 0;
        if (n < 6) { n++; /* WriteLog ("[HSP] idx=%d engine=%d prio=%d sc=%.2f\n", index, engine, prio, args->scale.x) */; }
    }
};

HOOK_DEFINE_INLINE(SetItemSprArgsInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        // Same rules as the module ring: the block is the frame's SprArgs at
        // x29-0x298 (validated by its resolution mode), the engine's own cursor
        // flag is the 14 it writes into the priority, and the sprite id is
        // registered so the DRAW hook can identify the row (it receives a heap
        // copy and cannot be matched by pointer).
        auto *args = reinterpret_cast<SprArgs *>(ctx->X[29] - 0x298);
        u32 res = reinterpret_cast<u32 *>(args)[8];
        if (res != 0x0Eu && res != 0x0Du) return;
        // The item loop keeps the ring slot in w28 (the widget calls use
        // `mov w1, w28`), while w26 is the row's item index and w27 the cursor.
        i32 index = static_cast<i32>(ctx->X[28]);
        i32 engine = args->priority;
        static i32 s_cursor = 8;
        static f32 s_ringScale = 1.0f;   // THIS ring's own base scale
        if (engine == 14) {
            s_cursor = index;
            s_ringScale = args->scale.x;
            s_cursorScale = args->scale.x;
            // The cursor's SPRITE ID, for the draw hook: on a landing frame the
            // engine flags TWO rows as cursor (old and new), and this id (the
            // last one flagged in the frame) is the one that stays the cursor.
            s_curId = (u32) args->id;
            s_curIdFrm = s_frm;
        }
        i32 d = index - s_cursor; if (d < 0) d = -d;
        i32 prio = 15 - d * 2; if (prio < 5) prio = 5;
        args->priority = prio;
        // NO size writes here: the engine gives every row its own size and the
        // draw hook brings non-cursor rows down -- by ID, see 0x612310.
        if (index >= 0 && index < 24) s_ringIds[24 + index] = args->id;
        // Live geometry for the plates -- the item ring lives in ITS OWN engine
        // function, so it needs the same capture the module ring already does.
        if (index >= 0 && index < 24) {
            s_cardX[index] = args->trans.x; s_cardY[index] = args->trans.y;
            s_cardS[index] = args->scale.y; s_cardA[index] = args->color[3];
            s_cardP[index] = prio;
            CaptureForeignCard (ctx->X[22], (u32) engine, index, 2, ctx->X[19]);
            if (index >= 0 && index < 24) {
                // ITEMS keep the worn value at +0x34: that is the field the
                // port's own item row helper compares (CardSetState(...,
                // *(int*)(This + 0x34) == itemId, ...)).
                const i32 worn = *(const i32 *) ((const u8 *) ctx->X[19] + 0x34);
                s_cardEq[index] = ((i32) ctx->X[26] == worn);
            }
        }
        static int n = 0;
        if (n < 6) { n++; /* WriteLog ("[ISP] idx=%d engine=%d prio=%d sc=%.2f\n", index, engine, prio, args->scale.x) */; }
    }
};

// =========================================================================
// =========================================================================

HOOK_DEFINE_INLINE(SetModuleChoiceListPriorityInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        // Verified in main_live.bin: at 0x795e04 the engine is one instruction
        // away from `bl 0x1db4c0` (our create funnel) for one module-list row --
        // x0 = the args block, w1 = scene 0x522, x2 = the row name, w3 = the
        // PRIORITY, w4 = the action. The port wrote the priority into X[0], the
        // register that holds the args block, which is why the hook did nothing.
        // X[19] = row index, X[20] = the list task.
        i32 moveState = *(i32 *)(ctx->X[20] + 0x1BC);
        i32 index = static_cast<i32>(ctx->X[19]);
        i32 prio = realSetChoiceListPriority(moveState, index);
        ctx->X[3] = (u64)(u32)prio;
        static int n = 0;
        if (n < 8) { n++; /* WriteLog ("[CLP] row idx=%d move=%d prio=%d\n", index, moveState, prio) */; }
    }
};

HOOK_DEFINE_INLINE(SetHairstyleChoiceListPriorityInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        i32 moveState = *(i32 *)(ctx->X[20] + 0x1E4);
        i32 index = static_cast<i32>(ctx->X[19]);
        ctx->X[0] = realSetChoiceListPriority(moveState, index);
    }
};

HOOK_DEFINE_INLINE(SetItemChoiceListPriorityInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        i32 moveState = *(i32 *)(ctx->X[20] + 0x124);
        i32 index = static_cast<i32>(ctx->X[24]);
        ctx->X[0] = realSetChoiceListPriority(moveState, index);
    }
};

// =========================================================================
// =========================================================================

HOOK_DEFINE_INLINE(LoadModuleChoiceListInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        u64 This = ctx->X[20];
        i32 moduleId = *(i32 *)(This + 0x2C);
        i32 index = static_cast<i32>(ctx->X[19]);

        const char* res = realLoadModuleChoiceList(This, moduleId, index);
        ctx->X[11] = reinterpret_cast<u64>(Ps4ChoiceListName(res));
    }
};

HOOK_DEFINE_INLINE(LoadHairstyleChoiceListInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        u64 This = ctx->X[20];
        i32 index = static_cast<i32>(ctx->X[19]);
        // The engine's own "row is equipped" test (FUN_0077d080): the row's
        // record index (0x14c7e0(widget, slot), widget = screen+0x130) against
        // the screen's equipped value at This+0x2C.
        i32 rowRec = (This != 0) ? ChoiceRowItem (This + 0x130, index) : -1;
        bool selected = (rowRec >= 0 && rowRec == *(i32 *)(This + 0x2C));

        const char* res = realLoadHairstyleChoiceList(This, rowRec, index, selected);
        ctx->X[9] = reinterpret_cast<u64>(Ps4ChoiceListName(res));
    }
};

HOOK_DEFINE_INLINE(LoadItemChoiceListInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        u64 This = ctx->X[20];
        i32 itemId = *(i32 *)(This + 0x34);
        i32 index = static_cast<i32>(ctx->X[24]);

        const char* res = realLoadItemChoiceList(This, itemId, index);
        ctx->X[9] = reinterpret_cast<u64>(Ps4ChoiceListName(res));
    }
};

HOOK_DEFINE_INLINE(LoadReccomendChoiceListInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        u64 This = ctx->X[20];
        i32 index = static_cast<i32>(ctx->X[19]);

        const char* res = realLoadReccomendChoiceList(This, index);
        ctx->X[8] = reinterpret_cast<u64>(Ps4ChoiceListName(res));
    }
};

// =========================================================================
// =========================================================================

HOOK_DEFINE_TRAMPOLINE(DrawMdlPlateHook) {
    static void Callback(u64 a1, i32 a2, u8 isIn) {
        if (!isIn) {
            for (i32 i = 0; i < 10; i++) StopAet (&mdlPlateIndex[i]);
            StopAet (&charaListId);
            return;
        }

        if (a1 == 0) return;
        auto data = *(u64 *)(a1 + 0x08);
        if (data == 0) return;
        i32 selectedChara = *(i32 *)(data + 0x40);

        const char *layerName;
        if (oldChara == 7 && selectedChara == 0) layerName = "mdl_chara_list_up";
        else if (oldChara == 0 && selectedChara == 7) layerName = "mdl_chara_list_down";
        else if (oldChara < selectedChara) layerName = "mdl_chara_list_up";
        else if (oldChara > selectedChara) layerName = "mdl_chara_list_down";
        else if (*(i32 *)(a1 + 0x20) == 0) layerName = "mdl_chara_list_in";
        else layerName = "mdl_chara_list_loop";

        AetLayerArgs args ("AET_NSWGAM_CUSTOM_MAIN", layerName, 14, AetAction::NONE);
        args.play (&charaListId);

        oldChara = selectedChara;

        AetComposition comp;
        GetComposition (&comp, charaListId);

        if (oldChara != selectedChara) {
            auto layout00 = comp.find (ToLibcxxString("p_chara_list00_c"));
            if (layout00 != comp.end()) {
                auto charaIndex = -selectedChara + 7;
                AetLayerArgs plateArgs ("AET_NSWGAM_CUSTOM_MAIN", characters[charaIndex], 14, AetAction::IN_ONCE);
                plateArgs.position = layout00->second.position;
                plateArgs.color.w  = layout00->second.opacity;
                plateArgs.play (&mdlPlateIndex[0]);
            }
            auto layout09 = comp.find (ToLibcxxString("p_chara_list08_c"));
            if (layout09 != comp.end()) {
                auto charaIndex = selectedChara + 8;
                while (charaIndex > 7) charaIndex -= 8;
                AetLayerArgs plateArgs ("AET_NSWGAM_CUSTOM_MAIN", characters[charaIndex], 14, AetAction::IN_ONCE);
                plateArgs.position = layout09->second.position;
                plateArgs.color.w  = layout09->second.opacity;
                plateArgs.play (&mdlPlateIndex[9]);
            }
        }

        inited = true;

        i32 charaIndex = selectedChara;
        for (i32 i = 0; i < 8; i++) {
            if (charaIndex > 7) charaIndex = 0;

            std::string ph_name = "p_chara_list";
            if (i + 1 < 10) ph_name += "0";
            ph_name += std::to_string(i + 1) + "_c";

            auto layout = comp.find (ToLibcxxString(ph_name.c_str()));
            if (layout != comp.end()) {
                AetLayerArgs plateArgs ("AET_NSWGAM_CUSTOM_MAIN", characters[charaIndex], i == 3 ? 15 : 14, i == 3 ? AetAction::LOOP : AetAction::IN_ONCE);
                plateArgs.position = layout->second.position;
                plateArgs.color.w  = layout->second.opacity;
                plateArgs.play (&mdlPlateIndex[i + 1]);
            }
            charaIndex++;
        }
    }
};

HOOK_DEFINE_TRAMPOLINE(DrawMdlIconHook) {
    static void Callback(u64 a1, i32 a2, u8 isIn) {
        for (i32 i = 0; i < 8; i++)
            for (i32 j = 0; j < 6; j++)
                StopAet (&mdlIconIndex[i][j]);
        if (!isIn) {
            inited = false;
            return;
        }

        if (a1 == 0) return;
        auto data = *(u64 *)(a1 + 0x08);
        if (data == 0) return;
        i32 selectedChara = *(i32 *)(data + 0x40);

        AetComposition comp;
        GetComposition (&comp, charaListId);

        auto pvId = *(i32 *)(data + 0x18);
        auto entry = getPvDbEntry (pvId);
        if (entry.has_value()) {
            auto charaGuest = (i32 *)(data + 0xB0);
            auto charaNo    = (i32 *)(data + 0xC8);
            for (size_t i = 0; i < entry.value ()->performers.size(); i++) {
                auto& performer = entry.value ()->performers.at (i);
                if (performer.type != 0 && performer.type != 6) continue;
                auto charaListIndex = performer.chara;
                if (charaListIndex == -1) charaListIndex = 0;
                if (charaListIndex > 5) charaListIndex -= 2;
                charaListIndex += characterOffsets[selectedChara];
                while (charaListIndex > 7) charaListIndex -= 8;
                bool isGuest = charaGuest[i] == 1;

                std::string ph_name = "p_chara_list";
                if (charaListIndex + 1 < 10) ph_name += "0";
                ph_name += std::to_string(charaListIndex + 1) + "_c";

                auto layout = comp.find (ToLibcxxString(ph_name.c_str()));
                if (layout != comp.end()) {
                    AetComposition offsetComp;
                    GetComposition (&offsetComp, mdlPlateIndex[charaListIndex + 1]);
                    auto layoutOffset = offsetComp.find (ToLibcxxString("p_chara_list_part_c"));
                    if (layoutOffset != offsetComp.end()) {

                        std::string buf = "mdl_icon_part_";
                        buf += (isGuest ? "g" : "v");
                        if (charaNo[i] < 10) buf += "0";
                        buf += std::to_string(charaNo[i]);

                        i32 j = 0;
                        for (; j < 6; j++)
                            if (mdlIconIndex[charaListIndex][j] == 0) break;

                        AetLayerArgs iconArgs ("AET_NSWGAM_CUSTOM_MAIN", buf.c_str(), 16, AetAction::NONE);
                        iconArgs.position.x = layout->second.position.x + layoutOffset->second.position.x + (layoutOffset->second.width / 1.5f * j);
                        iconArgs.position.y = layout->second.position.y + layoutOffset->second.position.y;
                        iconArgs.color.w    = layout->second.opacity;
                        iconArgs.play (&mdlIconIndex[charaListIndex][j]);
                    }
                }
            }
        }
    }
};

HOOK_DEFINE_TRAMPOLINE(DisplayMdlHook) {
    static void Callback(u64 a1) {
        if (a1 == 0) return;

        auto aet = aets->find (charaListId);
        if (aet != aets->end()) {
            if (aet->second.currentFrame >= aet->second.layer->endTime - 1 && strcmp (aet->second.layer->name, "mdl_chara_list_loop") != 0) {
                AetLayerArgs args ("AET_NSWGAM_CUSTOM_MAIN", "mdl_chara_list_loop", 14, AetAction::NONE);
                args.play (&charaListId);
            }
        }

        auto data = *(u64 *)(a1 + 0x08);
        if (data == 0) return;
        i32 selectedChara = *(i32 *)(data + 0x40);

        AetComposition comp;
        GetComposition (&comp, charaListId);

        for (i32 i = 0; i < 10; i++) {
            std::string ph_name = "p_chara_list";
            if (i < 10) ph_name += "0";
            ph_name += std::to_string(i) + "_c";

            auto layer = aets->find (mdlPlateIndex[i]);
            if (layer != aets->end()) {
                auto layout = comp.find (ToLibcxxString(ph_name.c_str()));
                if (layout != comp.end()) {
                    layer->second.position = layout->second.position;
                    layer->second.color.w  = layout->second.opacity;
                }
            }
        }

        auto pvId = *(i32 *)(data + 0x18);
        auto entry = getPvDbEntry (pvId);
        if (entry.has_value()) {
            for (size_t i = 0; i < entry.value ()->performers.size(); i++) {
                auto charaListIndex = entry.value ()->performers.at (i).chara;
                if (charaListIndex == -1) charaListIndex = 0;
                if (charaListIndex > 5) charaListIndex -= 2;
                charaListIndex += characterOffsets[selectedChara];
                while (charaListIndex > 7) charaListIndex -= 8;

                std::string ph_name = "p_chara_list";
                if (charaListIndex + 1 < 10) ph_name += "0";
                ph_name += std::to_string(charaListIndex + 1) + "_c";

                for (auto j = 0; j < 6; j++) {
                    if (mdlIconIndex[charaListIndex][j] == 0) break;
                    auto layer = aets->find (mdlIconIndex[charaListIndex][j]);
                    if (layer != aets->end()) {
                        auto layout = comp.find (ToLibcxxString(ph_name.c_str()));
                        if (layout != comp.end()) {
                            AetComposition offsetComp;
                            GetComposition (&offsetComp, mdlPlateIndex[charaListIndex + 1]);
                            auto layoutOffset = offsetComp.find (ToLibcxxString("p_chara_list_part_c"));
                            if (layoutOffset != offsetComp.end()) {
                                layer->second.position.x = layout->second.position.x + layoutOffset->second.position.x + (layoutOffset->second.width / 1.5f * j);
                                layer->second.position.y = layout->second.position.y + layoutOffset->second.position.y;
                                layer->second.color.w    = layout->second.opacity;
                            }
                        }
                    }
                }
            }
        }
    }
};

// =========================================================================
// =========================================================================

// Called from the shared AddTask hook (pause.cpp). Bounded: only names that can
// belong to the customize screen, and only a handful of lines -- this runs for
// every task the game creates.

// ---------------------------------------------------------------------------
// FT customize background, drawn as a SPRITE.
//
// The AET route is a dead end on this screen: the customize scene (1275) is
// composited BEHIND the main-menu scene, so a bg layer played in it is hidden by
// the menu backdrop -- "it just shows the main menu bg". Sprites are not tied to
// a scene, so they land wherever their priority puts them. This runs from a
// display addition on the CustomizeSel task (confirmed task name at runtime).
// ---------------------------------------------------------------------------
static constexpr u32 kBgsSpr[3] = { 0xB8D8u, 0xBBB4u, 0xBBB5u }; // BG_GRAD_FT / _F / _T
static bool s_bgSpriteReady = false;
static Vec2 s_bgSpriteSize = { 0.0f, 0.0f };

static i32 s_expIds[5] = { 0, 0, 0, 0, 0 };

// ===========================================================================
// THE PS4 CUSTOMIZE SCREEN, AS THE EBOOT BUILDS IT
//
// eboot FUN_000b8390, state 0 (the screen's "loading done" wait):
//     if (!FUN_00506dc0(0xEC8)          // SPR_PS4_CUSTOM   3784 loaded
//      && !FUN_00172050(0x4DA)          // AET_PS4_CUSTOM   1242 loaded
//      && !FUN_00506dc0(10) && !FUN_0039ac40(0x7F5) && !FUN_001c54c0()) {
//         FUN_00673210(this);           // play the screen's layers
//         FUN_00073980(0x4FB, "menu");  // play the chrome
//     }
// FUN_00172050 is LoadAetSet (GetAetSetEntry + load file by entry+0x28), so the
// screen itself LOADS set 1242 and only plays once it has finished.  That is the
// step the port never had: the Switch customize only ever *unloads* 0x4F9/0x501
// (see FUN_0076dd10), its loads come from the data-driven ADP preloader with the
// NSW ids -- so scene 0x4FB was never instantiated and every play returned 0.
//
// FUN_00673210 then plays, all with DefaultAetArgs + priority 8 + action 2:
//     scene 0x4F8 "cmn_bg01"   (base + style suffix + "__f")
//     scene 0x4FB "bg01"       -> bg01_<style>          (in the pack: bg01_ft)
//     scene 0x4F8 "cmn_bg02"   (+ hide)
//     scene 0x4FB "bg02"
//     scene 0x4FB "info_song" / "info_set" / "info_set_txtNN" / "info_vp"
// and FUN_00073980 -> FUN_0065bc40 plays the chrome in scene 0x4FB:
//     "<name>_header" + style   -> menu_header_ft   priority 0xE, action 0
//     "<name>_footer" (bare)    -> menu_footer      priority 0xE, action 0
// ===========================================================================

// --- diagnostics: plates, markers, frames ----------------------------------
// The plate layers the placement pass replays. Captured from the play hook so
// the per-frame task can report their animation frame: if the unselected ones
// (action 1, st_in..ed_in) are really ending at the grey idle frame, their
// GetFrame values will settle and differ from the selected loop (st_lp..ed_lp).
static i32 s_plateIds[6] = { 0, 0, 0, 0, 0, 0 };
static const char *const kPlateNames[6] = {
    "menu_plate_mdl", "menu_plate_hair", "menu_plate_item",
    "menu_plate_tshirt", "menu_plate_sound", "menu_plate_setting"
};

static FUNCTION_PTR (float, AetGetFrame, 0x220030, int32_t id);
static FUNCTION_PTR (void,  AetSetFrame, 0x21ffa0, int32_t id, float frame);
// (AetSetPlay is declared above, next to AetSetVisible.)

static const char *SsData (u64 p) {
    if (p < 0x1000000ull || p >= 0x8000000000ull) return "?";
    const u8 *k = (const u8 *)p;
    if (k[0] & 1) {
        u64 q = *(const u64 *)(k + 16);
        if (q < 0x1000000ull || q >= 0x8000000000ull) return "?";
        return (const char *)q;
    }
    return (const char *)(k + 1);
}

// --- Button Config composites ----------------------------------------------
// The NS button-config screen builds the PS4-compatible composites
// ctrl_02 / config_ctrl / config_ctrl_cursor / config_list and then STOPS each
// one right after creating it (manager stop-by-key 0x71c590 -> SetPlay(0) +
// SetVisible(0), see FUN_007452b0). The PS4 screen keeps the controller and
// its rows up for as long as it is in front (eboot FUN_00678c60 plays
// ctrl_02 + config_ctrl on entry), so on this port those layers exist but are
// hidden and the screen shows nothing. Re-assert them while the config02
// footer owns the screen. The ids are captured from the engine's own plays
// (the result of PlayAetLayer) -- nothing is created here, so the pack's own
// priorities and animation/positions stay in charge.
static volatile i32 s_cfgCtrl01Id     = 0;   // controller art: CNT_LINE02 + CNT_BASE
volatile i32 s_cfgCtrl02Id            = 0;   // (extern-visible: anchor resolver retry)
static volatile i32 s_cfgConfigCtrlId = 0;
static volatile i32 s_cfgCursorId     = 0;
static volatile i32 s_cfgListId       = 0;
// The three button plates at the left of the PS4 button-config screen
// (config_plate_01..03; eboot FUN_00678ea0 plays the trio at prio 10, the
// current one at 11 with its _sel art). MEGA39's variant asks for the NSW
// sub_menu_* containers instead, which the PS4 pack does not ship.
static volatile i32 s_cfgPlateId[3] = { 0, 0, 0 };
// The screen object and its row cursor. The button-config draw pass
// (FUN_00743a30) compares `[obj+0xa0]` against every row descriptor's key to
// find the highlighted row (0x744668..0x744674); that is the index the whole
// screen navigates by. Captured here so the port can place the cursor itself.
static volatile u64 s_bcfgPassObj    = 0;
static volatile i32 s_bcfgCursorIdx  = -1;

// FUN_00743700(task) is the Game/Control list's own state handler (state 4);
// FUN_007432a0 dispatches to it every frame on this screen, and the object is
// the same one that owns the button-config state. The list's left column is a vector of row ids
// at task+0xB0, and the row BST at task+0x18 holds each row record, whose
// +0xB0 is the CONFIG INDEX. FUN_00745120 writes a setting as
// GetConfigSet(save,0,1)[0x18 + record[+0xB0]] = valueRecord[+0x58], so that
// is exactly where the value is read from here.
// FUN_007553e0 runs EVERY frame on the settings screen and fetches the task
// at *(*(self+8)+0x88). Capturing it here (not only in the per-state input
// handlers, which run on input) makes the values source available from the
// first frame of the Game/Control list.
// GPI (GetGlobalPVInfo) +0x28 is the live button-icon preset. The NS pack has
// nine (0..8) but 0..3 are Switch ABXY layouts that PS4 never had -- only 4..8
// are real presets. Re-seat an out-of-range value from an old save at 5 before
// the screen draws its preview; a valid choice (4..8) is left as picked, so
// the preview and the song always agree.
FUNCTION_PTR (void *, GpiInfo, 0x000c6330);
// mod_ft.cpp: write the player's saved preset back into GPI+0x28 (the engine
// resets it to 5 each scene change, which made the list always show the 5th
// even when a different preset was saved and playing).
extern void SyncBtnStyleToGpi ();
// mod_ft.cpp: 0..4 = the five PS4 presets as the settings list shows them
// (PT01..PT05), -1 = nothing chosen yet.
extern int BtnStyleDisplayIdx ();

// PT01..PT05 index for the settings list. The preset lives in the mod's own
// save file (mod_ft.cpp: MelodyPresetValue) -- it used to sit in the game's
// config blob byte 18, which the ported Button Config screen owns. Map:
// engine 4 (all symbols) -> PT05, 5..8 -> PT01..04.
extern int MelodyPresetValue ();
static int SavedPresetIdx () {
    const int v = MelodyPresetValue ();
    if (v < 4 || v > 8) return -1;
    return (v == 4) ? 4 : (v - 5);
}
static void FixCfgBtnStyle () {
    SyncBtnStyleToGpi ();
    u8 *gpi = (u8 *)GpiInfo ();
    if (gpi == nullptr) return;
    // Engine value = PS4 preset 1..5 as 5..9. Lift anything else (a translated
    // save can carry the Switch 0..4 range) to 5.
    const i32 v = *(volatile i32 *)(gpi + 0x28);
    if (v < 4 || v > 8) *(volatile i32 *)(gpi + 0x28) = 4;
}


HOOK_DEFINE_TRAMPOLINE (CfgFrameHook) {
    static i32 Callback (u64 self) {
        FixCfgBtnStyle ();
        if (self != 0) {
            const u64 p = *(volatile u64 *)(self + 8);
            if (p != 0) {
                const u64 t = *(volatile u64 *)(p + 0x88);
                if (t != 0) s_cfgListObj = t;
            }
        }
        return Orig (self);
    }
};

// The settings SUB-screen task object. FUN_00759250 returns a 16-byte value
// (two registers), so the trampoline must keep that signature -- declaring it
// void drops the second register and corrupts the caller.
struct CfgU16 { u64 a, b; };
static volatile u64 s_cfgSubObj = 0;
HOOK_DEFINE_TRAMPOLINE (SubScreenObjHook) {
    static CfgU16 Callback (u64 self, u64 v) {
        static int n = 0;
        if (self != 0) {
            s_cfgSubObj = self;
            if (n < 4) { n++; /* WriteLog ("[SUBS2] obj=%llx v=%llx\n",
                                        (unsigned long long)self, (unsigned long long)v) */; }
        }
        return Orig (self, v);
    }
};

HOOK_DEFINE_TRAMPOLINE (CfgTaskHook) {
    static void Callback (int *task) {
        if (task != nullptr) s_cfgListObj = (u64)task;
        Orig (task);
    }
};

// Called by mod_core's CfgPreviewHookA (0x743a30) right after its Orig -- the
// two hooks that used to share this address are merged into that one.
void OnButtonConfigPass (u64 self) {
    if (self != 0) {
        s_bcfgPassObj = self;
        const i32 idx = *(volatile i32 *)(self + 0xa0);
        if (idx >= 0 && idx < 64) s_bcfgCursorIdx = idx;
    }
}

// ---------------------------------------------------------------------------
// Game/Control Config row VALUES (the right half of each plate).
//
// The NSW value pass (FUN_00743a30) resolves each row's anchor with the row
// record's own name -- `p_config_ctrlNN_rc/lc`, which are the CONTROLLER's
// button slots, not the plate cells. In the PS4 pack the plate comp carries
// the value anchor `p_opt_txt_%02d_c` (eboot FUN_000c4140) and the value is a
// pre-rendered TEXT SPRITE from the per-row tables (ON/OFF, TXT_06_01/02,
// BTNSETTING_PT01..05, TXT_08_01..03). The NSW names do not exist inside the
// PS4 plate comps, so every engine lookup missed and the cells stayed empty.
//
// These are the eboot tables, read straight out of the executable:
//   default (rows 3,4) DAT_008c0d40 = OFF, ON
//   row 5 (Vocals)     DAT_008c0d38 = TXT_06_01, TXT_06_02
//   row 6 (Melody)     DAT_00854fa0 = BTNSETTING_PT01..05
//   row 7 (Clear)      DAT_008bfe70 = OFF, TXT_08_01..03
// Rows 0/1 (Button Config / Extended) have no p_opt_txt anchor in the pack
// (the eboot falls back to p_cstm_txt_btnset_*) and row 2 (Multi-Press) takes
// the eboot's special text path -- all three are skipped here.
static const u32 s_cfgValOnOff[2]  = { 0xBB70u, 0xBB72u };
static const u32 s_cfgValVocals[2] = { 0xBF55u, 0xBF56u };
// The five preset preview sprites ordered by the picture each one ACTUALLY
// renders in the shipped pack (measured on device): BB6E=1, C15E=2, C15F=3,
// BB6F=4, BB6D=5. The sprite-DB names (PT01=BB6D...) do NOT hold for this
// pack -- the ids were re-assigned when it was converted, so do not reorder
// these from the XML. Index 0..4 lines up with engine value 5,6,7,8,4.
static const u32 s_cfgValMelody[5] = { 0xBB6Eu, 0xC15Eu, 0xC15Fu, 0xBB6Fu, 0xBB6Du };
static const u32 s_cfgValClear[4]  = { 0xBB70u, 0xBF57u, 0xBF58u, 0xBF59u };
// Row 0 (Button Config): the preset name sprites (BTNSETTING_PT01..05).
static const u32 s_cfgValBtnSet[5] = { 0xBB6Eu, 0xC15Eu, 0xC15Fu, 0xBB6Fu, 0xBB6Du };

// The engine's row pass positions each row with `p_config_menu_NN_c`; the
// port aliases it to the PS4 `p_config_listNN_c` and the alias resolves, so
// the node handed back to the engine (+0x40 x, +0x44 y, +0x60 scale) is the
// row's real slot on screen. That is captured per row in the anchor hook and
// the value sprite is drawn at the same slot (the eboot reads exactly these
// fields off its own row anchor in FUN_000c4140).
static const i32 s_cfgvRowOfSlot[21] = {
    -1, 0, 1, -1, 4, 5, 6, 7, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 2, 3, -1 };

// ---------------------------------------------------------------------------
// The row arrows. The PS4 build does NOT draw a static arrow sprite: eboot
// FUN_00676ab0 looks up the per-row anchor `p_opt_arrow_l/r_%s_c` inside the
// plate comp, copies its position/scale into fresh AET args and plays the
// dedicated ANIMATED layers `sel_arrow_l` / `sel_arrow_r` of scene 0x4FB:
//   - row under the cursor : action 3 (st_lp..ed_lp, loops), priority 0xB
//   - every other row      : action 1 (st_in..ed_in, rests visible), prio 0xA
// Replaying the row with a different action is how the engine switches a row
// between "looping" and "resting" (FUN_001724a0 stops the previous play).
struct CfgArrows {
    volatile i32 id[8][2];
    volatile i32 act[8];      // action+1 of the live play, 0 = none
    volatile i32 lastV[8];    // value last seen on the row (bump detection)
    volatile i32 dip[8][2];   // press-dip frames left, per arrow (manual bounce)
};

static CfgArrows s_cfgArrowsList;   // Game/Control list (game01_footer)
static CfgArrows s_cfgArrowsBcfg;   // Button Config rows (config02_footer)
static CfgArrows s_cfgArrowsSub;    // setting sub-screens

static void CfgArrowsClear (CfgArrows &s) {
    for (int r = 0; r < 8; r++) {
        for (int k = 0; k < 2; k++)
            if (s.id[r][k] != 0) { i32 v = s.id[r][k]; aet::Stop (&v); s.id[r][k] = 0; }
        s.act[r] = 0;
        s.lastV[r] = -999;
        s.dip[r][0] = 0;
        s.dip[r][1] = 0;
    }
}

// `v` is the value the row currently shows. When it changes the layer is
// replayed from frame 0 -- that replay IS the press "dip" the PS4 build does on
// every scroll (FUN_00676ab0 stops and re-plays all arrows on each event), so
// it lands together with the scroll sound.
// The press "dip": the pack's sel_arrow comp only has the in/loop/out segments
// (markers ed_in=9, st_lp=10, ed_lp=64, st_out=65, ed_out=70) -- there is no
// authored downward bounce to replay, which is why re-playing the action just
// snapped back to the animation start. So the bounce is driven here: on every
// value change both arrows drop a few px and come back over 6 frames, in step
// with the scroll SE. The AET layers keep looping underneath (action 3 on the
// cursor row, action 1 resting on the others); only their position moves.
static constexpr i32 kArrowDipFrames = 6;
static constexpr f32 kArrowDipPx     = 10.0f;

// mask bit 0 = left arrow dips, bit 1 = right arrow: only the arrow the
// player pressed drops, like the PS4 screen (press Right -> the right chevron
// bobs, the left one stays put).
static f32 CfgArrowDipStep (volatile i32 &left) {
    if (left <= 0) return 0.0f;
    const i32 t = kArrowDipFrames - left;      // 0..5
    const i32 half = kArrowDipFrames / 2;
    const f32 dy = (t < half) ? (f32)t * (kArrowDipPx / (f32)half)
                              : (f32)(kArrowDipFrames - 1 - t) * (kArrowDipPx / (f32)half);
    left--;
    return dy;
}

static void CfgArrowRow (CfgArrows &s, i32 r, f32 xl, f32 xr, f32 y, bool sel, i32 v, i32 prio, i32 mask, f32 alpha) {
    if (r < 0 || r >= 8) return;
    const bool bump = (s.lastV[r] != v);
    s.lastV[r] = v;
    const i32 act   = sel ? 3 : 1;
    const i32 state = act + 1;
    if (s.id[r][0] == 0 || s.act[r] != state) {
        for (int k = 0; k < 2; k++)
            if (s.id[r][k] != 0) { i32 vv = s.id[r][k]; aet::Stop (&vv); s.id[r][k] = 0; }
        s.act[r] = state;
        s.id[r][0] = aet::PlayLayerAt (0x4FB, prio, "sel_arrow_l", act, xl, y);
        s.id[r][1] = aet::PlayLayerAt (0x4FB, prio, "sel_arrow_r", act, xr, y);
    }
    if (bump) {
        if (mask & 1) s.dip[r][0] = kArrowDipFrames;
        if (mask & 2) s.dip[r][1] = kArrowDipFrames;
    }
    const f32 dl = CfgArrowDipStep (s.dip[r][0]);
    const f32 dr = CfgArrowDipStep (s.dip[r][1]);
    if (s.id[r][0] != 0) {
        SndVec3 p = { xl, y + dl, 0.0f }; AetSetPosition (s.id[r][0], &p);
        AetSetOpacity (s.id[r][0], alpha);
    }
    if (s.id[r][1] != 0) {
        SndVec3 p = { xr, y + dr, 0.0f }; AetSetPosition (s.id[r][1], &p);
        AetSetOpacity (s.id[r][1], alpha);
    }
}

static void BcfgDrawValues () {
    const u64 obj = s_cfgListObj;
    static int cfvDiag = 0;
    if (!IsAppPtr (obj)) {          // stale cache (screen torn down): drop it
        s_cfgListObj = 0;
        if (cfvDiag < 1) { cfvDiag = 1; /* WriteLog ("[CFV] list obj=0\n") */; }
        return;
    }
    const u64 root = *(volatile u64 *)(obj + 0x18);
    if (!IsAppNode (root)) return;

    // In-order walk of the row BST: the engine stacks the rows in node-key
    // order, so index r here is the row as the player sees it, top to bottom.
    // Every link is validated: on a reused/torn-down object a "child" can be
    // any 64-bit value (0x800000006 took the screen down before this guard).
    u64 nodes[24]; int n = 0;
    u64 stk[32]; int sp = 0; u64 cur = root;
    while ((cur != 0 || sp > 0) && n < 24) {
        while (cur != 0 && sp < 31) {
            if (!IsAppNode (cur)) { cur = 0; break; }
            stk[sp++] = cur; cur = *(volatile u64 *)(cur + 0);
        }
        if (sp == 0) break;
        cur = stk[--sp];
        nodes[n++] = cur;
        cur = *(volatile u64 *)(cur + 8);
        if (cur != 0 && !IsAppNode (cur)) cur = 0;
    }
    if (cfvDiag < 2) {
        cfvDiag = 2;
        /* WriteLog ("[CFV] obj=%llX root=%llX n=%d have=%d%d%d%d%d%d%d%d p3=%.1f,%.1f p7=%.1f,%.1f\n",
                  (unsigned long long)obj, (unsigned long long)root, n,
                  (int)s_cfgvHave[0], (int)s_cfgvHave[1], (int)s_cfgvHave[2], (int)s_cfgvHave[3],
                  (int)s_cfgvHave[4], (int)s_cfgvHave[5], (int)s_cfgvHave[6], (int)s_cfgvHave[7],
                  s_cfgvX[3], s_cfgvY[3], s_cfgvX[7], s_cfgvY[7]) */;
        for (int r = 0; r < n && r < 12; r++)
            /* WriteLog ("[CFV] r=%d key=%d cfg=%d\n", r,
                      *(volatile i32 *)(nodes[r] + 0x20), *(volatile i32 *)(nodes[r] + 0xB0)) */;
    }
    // The list screen has 8 rows; the button-config sub-screen uses the same
    // input object but a 15+ row BST (its values live on the controller).
    if (n < 3 || n > 10) return;

    const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    using GetSaveFn = void *(*)(void);
    using GetCfgFn  = void *(*)(void *, i32, i32);
    void *save = ((GetSaveFn)(base + 0xC9590))();
    const u8 *cfg = save ? (const u8 *)((GetCfgFn)(base + 0xC91A0))(save, 0, 1) : nullptr;
    if (cfg == nullptr) return;

    for (int r = 0; r < 8 && r < n; r++) {
        const u32 *tab = nullptr; int tn = 0;
        if (r == 3 || r == 4)      { tab = s_cfgValOnOff;  tn = 2; }
        else if (r == 5)           { tab = s_cfgValVocals; tn = 2; }
        else if (r == 6)           { tab = s_cfgValMelody; tn = 5; }
        else if (r == 7)           { tab = s_cfgValClear;  tn = 4; }
        if (tab == nullptr || !s_cfgvHave[r]) continue;

        const i32 cfgIdx = *(volatile i32 *)(nodes[r] + 0xB0);
        if (cfgIdx < 0 || cfgIdx > 0x100) continue;

        f32 sc = s_cfgvS[r];
        if (!(sc > 0.01f && sc < 8.0f)) sc = 1.0f;

        i32 v = (i32)*(const u8 *)(cfg + 0x18 + cfgIdx);
        // Row 6 (Melody / button icons): the game's handler never writes this
        // row's config byte, so it always read the default. Show the preset the
        // player actually saved/plays instead (0..4 -> PT01..PT05).
        if (r == 6) { const int bi = SavedPresetIdx (); if (bi >= 0) v = bi; }
        if (v < 0) v = 0;
        if (v >= tn) v = tn - 1;

        static int cfvRow = 0;
        if (cfvRow < 8) {
            cfvRow++;
            /* WriteLog ("[CFV] draw r=%d cfg=%d val=%d spr=%X at %.1f,%.1f sc=%.2f\n",
                      r, cfgIdx, v, tab[v], s_cfgvX[r], s_cfgvY[r], sc) */;
        }

        diva_ftui::SprArgs a;
        a.id     = (i32)tab[v];
        a.trans  = { s_cfgvX[r], s_cfgvY[r], 0.0f };
        a.scale  = { sc, sc, 1.0f };
        a.color[0] = a.color[1] = a.color[2] = a.color[3] = 0xFF;
        a.priority = 14;   // eboot local_170/16c = 0xe, above the prio-10/12 plates
        a.resolution_mode_screen = diva_ftui::RESOLUTION_MODE_FHD;
        a.resolution_mode_sprite = diva_ftui::RESOLUTION_MODE_FHD;
        diva_ftui::DrawSpr (&a);

        // Animated arrows: the PS4 layer pair, played at the value cell (see
        // CfgArrowRow -- row under the cursor loops, the others rest).
        {
            const bool sel = (r == s_engineSel);
            CfgArrowRow (s_cfgArrowsBcfg, r, a.trans.x - 50.0f, a.trans.x + 74.0f,
                         a.trans.y, sel, v, sel ? 15 : 13, 3, 1.0f);
        }
    }
}

// Game/Control LIST screen (footer game01_footer). The engine draws no values
// there at all, so the port draws them from the row anchor slots captured in
// the alias hook. Trial value source: the game's global config block (0,0) at
// +0x18 + row, one line dumped once so the correct section is identified.

static void BcfgListValues () {
    // Stop with the row pass (no hanging values during the close animation).
    // Same moment the arrows go: a sub-screen over the list, the 16-frame
    // hold after it closes, and the list's own close animation all take them
    // down instead of leaving them hanging until the footer changes.
    if (!s_listLive || s_cfgSubOpen || s_frm < s_cfgSubHold) {
        CfgArrowsClear (s_cfgArrowsList);
        return;
    }

    static const u32 *const kTab[8] = { nullptr, nullptr, nullptr,
                                        s_cfgValOnOff, s_cfgValOnOff, s_cfgValVocals,
                                        s_cfgValMelody, s_cfgValClear };
    static const int kTn[8] = { 0, 0, 0, 2, 2, 2, 5, 4 };

    // Displayed index per row. Seeded to the game's defaults seen on the
    // screen, then advanced in lock-step with the engine's own value changes:
    // the change keys REPEAT (IsButtonRepeat, mod 2), exactly like the game's
    // handler, so holding the key does not desynchronise.
    static i32 s_sel[8] = { 0, 0, 0, 1, 1, 1, 0, 3 };

    i32 aMask = 3;   // which arrow dips on this change (1 = left, 2 = right)
    void *is = Is_GetInputState (0);
    if (is != nullptr) {
        i32 cur = s_engineSel;
        if (cur >= 0 && cur < 8 && kTab[cur] != nullptr) {
            const bool l  = Is_ButtonRepeat (is, 5, 2);
            const bool rr = Is_ButtonRepeat (is, 6, 2);
            const bool x  = Is_ButtonRepeat (is, 11, 2);
            const bool y  = Is_ButtonRepeat (is, 12, 2);
            if (l) {
                i32 v = s_sel[cur] - 1; if (v < 0) v = kTn[cur] - 1; s_sel[cur] = v;
                aMask = 1;
            } else if (rr || x || y) {
                i32 v = s_sel[cur] + 1; if (v >= kTn[cur]) v = 0; s_sel[cur] = v;
                aMask = 2;
            }
        }
    }

    // Row slots measured off the screen (game coords are 1:1 with 1080p): the
    // eight plates are centred at y = 134 + 115*r, the value cell at x = 745.
    static const f32 kRowDx[8] = { 0.0f, 0.0f, 0.0f, -114.0f, -114.0f, -72.0f, -110.0f, -102.0f };
    static const f32 kRowDy[8] = { 0.0f, 0.0f, 0.0f, -27.0f, -27.0f, -23.0f, -23.0f, -23.0f };
    for (int r = 0; r < 8; r++) {
        if (kTab[r] == nullptr) continue;
        diva_ftui::SprArgs a;
        // Row 6 (button icons): mirror the value the player actually uses
        // instead of the local seed, so this tab agrees with the setting.
        int vi = s_sel[r];
        if (r == 6) { const int bi = SavedPresetIdx (); if (bi >= 0) { vi = bi; s_sel[r] = bi; } }
        if (vi < 0) vi = 0;
        if (vi >= kTn[r]) vi = kTn[r] - 1;
        a.id     = (i32)kTab[r][vi];
        // The OFF sprite is authored off-centre relative to the ON one, and
        // rows 4/5 (Tap Play / Rumble behind the PS4 labels) sit a bit lower
        // and further right than the rest.
        f32 offDx = 0.0f, offDy = 0.0f;
        if (a.id == 0xBB70) {
            if (r == 3 || r == 4) { offDx = -2.0f; offDy = 1.0f; }
            else                  { offDx = -10.0f; offDy = -4.0f; }
        }
        a.trans  = { 745.0f + kRowDx[r] + offDx, 134.0f + 115.0f * (f32)r + kRowDy[r] + offDy, 0.0f };
        a.scale  = { 1.0f, 1.0f, 1.0f };
        a.color[0] = a.color[1] = a.color[2] = 0xFF;
        // The values/arrows trail the plates: on device they appeared a few
        // frames BEFORE the plates slid in. 8-frame delay for the list, the 7th
        // row a bit later still.
        const f32 rowFade = (r == 6) ? CfgEnterFadeDelay (12) : CfgEnterFadeDelay (8);
        a.color[3] = (u8)(rowFade * 255.0f);
        a.priority = (r == 6) ? 15 : 14;   // row 6 on top (engine may draw its own value)
        a.resolution_mode_screen = diva_ftui::RESOLUTION_MODE_FHD;
        a.resolution_mode_sprite = diva_ftui::RESOLUTION_MODE_FHD;
        diva_ftui::DrawSpr (&a);

        // Animated arrows around the value cell, same as the PS4 list (see
        // CfgArrowRow): every row gets the resting pose, the row under the
        // cursor loops.
        {
            // Measured on device: the value capsules sit at x ~656..835 for
            // the two ON/OFF rows and ~623..873 for the wide icon rows, so the
            // arrows have to spread with the capsule, not a fixed pitch.
            static const f32 kAXl[8] = { 0, 0, 0, 624.0f, 622.0f, 624.0f, 595.0f, 590.0f };
            static const f32 kAXr[8] = { 0, 0, 0, 868.0f, 868.0f, 868.0f, 895.0f, 900.0f };
            const bool sel = (r == s_engineSel);
            const f32 ay = 134.0f + 115.0f * (f32)r;
            CfgArrowRow (s_cfgArrowsList, r, kAXl[r], kAXr[r], ay, sel, s_sel[r], sel ? 15 : 13, aMask,
                         rowFade);
        }
    }

    // PS4 right column: the selected setting's description. It is an AET
    // composition, not a loose text sprite: aet_ps4_custom's menu_txt_01..11
    // each carry ps4_custom_menu_txt_00 (panel) + ps4_custom_menu_txt_disc_NN
    // (the text) + ps4_custom_main_txt_base_00 (the form) + main_txt_base_01/02
    // (the pointer that sits by the selected plate). Playing the comp gives the
    // whole panel, form and pointer included.
    {
        static const char *const kDescComp[8] = {
            "menu_txt_01", "menu_txt_02", "menu_txt_03", "menu_txt_04",
            "menu_txt_05", "menu_txt_06", "menu_txt_07", "menu_txt_08",
        };
        if (s_engineSel >= 0 && s_engineSel < 8 && s_engineSel != s_cfgDescRow) {
            if (s_cfgDescId != 0) { i32 v = s_cfgDescId; aet::Stop (&v); s_cfgDescId = 0; }
            s_cfgDescId  = aet::PlayLayer (0x4FB, 14, kDescComp[s_engineSel], 3);
            s_cfgDescRow = s_engineSel;
            static int nd = 0;
            if (nd < 12) { nd++; /* WriteLog ("[CUST] desc %s -> %d\n", kDescComp[s_engineSel], s_cfgDescId) */; }
        }
        if (s_cfgDescId != 0)
            AetSetOpacity (s_cfgDescId, CfgEnterFadeDelay (8));
    }
}

// ---------------------------------------------------------------------------
// The two settings SUB-screens (Extended Slide Control = touch pad + motion
// sensor; Multi-Press Assist). Their value draw is broken/absent in this
// build, so the port draws both rows itself, reading the game's own storage.
//
// Task layout (0x74xxx, the same object as the list; verified in the ebisu
// decompile of FUN_00743700 / FUN_00745120):
//   +0xB0/+0xB8  left column vector (row ids)
//   +0xC0        map<int,row>: node +0x20 = id, row record, +0xB0 = config idx
//   +0xE0/+0xE8  right column vector (value ids)
//   +0x240       map<int,value>: node +0x58 = the value byte written to cfg
//   +0xA0/+0xA4  row / value cursors
// FUN_00745120 commits cfg[0x18 + row[+0xB0]] = value[+0x58].
static u64 CfgFindNode (u64 root, i32 key) {
    u64 cur = root;
    while (cur != 0) {
        const i32 k = *(volatile i32 *)(cur + 0x20);
        if (key < k) cur = *(volatile u64 *)(cur + 0);
        else if (key > k) cur = *(volatile u64 *)(cur + 8);
        else return cur;
    }
    return 0;
}

static void BcfgSubValues () {
    static u32 svFrame = 0xFFFFFFFFu;
    if (svFrame == s_frm) return;
    svFrame = s_frm;
    // Arrows live exactly as long as the sub-screen: drop the plays when it
    // closes and re-arm them fresh on the next open (new scene ids).
    static bool svWasOpen = false;
    if (!s_cfgSubOpen) {
        if (svWasOpen) { CfgArrowsClear (s_cfgArrowsSub); svWasOpen = false; }
        return;
    }
    if (!svWasOpen) { CfgArrowsClear (s_cfgArrowsSub); svWasOpen = true; }
    // Window is playing its OUT segment: the arrows must leave WITH it.
    if (g_cfgSubClose) CfgArrowsClear (s_cfgArrowsSub);
    // A limit message dialog locks the list: freeze the row cursor while it is
    // up, otherwise up/down keeps scrolling behind the message.
    {
        static i32 holdCur = -1;
        const u64 ob = s_cfgSubObj;
        if (ob != 0) {
            if (genericDialog::IsUp ()) {
                if (holdCur < 0) holdCur = *(volatile i32 *)(ob + 0x4C);
                else *(volatile i32 *)(ob + 0x4C) = holdCur;
            } else {
                holdCur = -1;
            }
        }
    }
    // Keep the list's own sprites hidden for 10 frames after the sub-screen
    // closes, whatever path closes it.
    s_cfgSubHold = s_frm + 16;
    const u64 obj = s_cfgSubObj;
    if (!IsAppPtr (obj)) { s_cfgSubObj = 0; return; }

    // FUN_00759870 walks the row TYPE vector at obj+0x50/+0x58 and calls one
    // draw helper per type; each helper prints a fixed pair of engine strings
    // chosen by one flag byte (that flag IS the setting), or a number:
    //   type 0 -> GlobalPVInfo[0x2D] ? str 0xAC : str 0xAD
    //   type 1 -> GlobalPVInfo[0x2C] ? str 0xAC : str 0xAD
    //   type 2 -> *(*(0xc9710)+3)    ? str 0xAC : str 0xAD
    //   type 3 -> the int at GlobalPVInfo+0x20, printed as a number
    const u64 vb = *(volatile u64 *)(obj + 0x50);
    const u64 ve = *(volatile u64 *)(obj + 0x58);
    if (!IsAppPtr (vb) || !IsAppPtr (ve) || ve <= vb) return;
    const int n = (int)((ve - vb) >> 2);
    if (n < 1 || n > 8) return;

    if (s_cfgSubFade < 64) s_cfgSubFade++;
    const i32 fd = s_cfgSubFade - 2;
    f32 af = (fd <= 0) ? 0.0f : (f32)fd / 8.0f;
    if (af > 1.0f) af = 1.0f;
    const u32 alpha = (u32)(af * 255.0f);
    const u32 colour = (alpha << 24) | 0x00FFFFFFu;

    const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    using GetGpiFn = void *(*)(void);
    using GetShFn  = void *(*)(void);
    void *gpi = ((GetGpiFn)(base + 0xC6330))();
    void *sh  = ((GetShFn)(base + 0xC9710))();

    static bool svf = false;
    i32 aMask = 3;
    for (int r = 0; r < n && r < 2; r++) {
        // SWAP per the screen: the real per-type values belong to Multi-Press
        // Assist; Extended Slide Control gets placeholders instead (its Touch
        // Pad / Motion Sensor settings have no PS4-portable value).
        // Draw each screen's OWN rows, so the values always track what that
        // screen edits: types 0/1 = Button Help Display / Detection Assist
        // (GlobalPVInfo +0x2D / +0x2C); type 2 = the Arcade Controller toggle
        // (0xc9710 byte 3); type 3 = Lag Config, the number at GPI+0x20.
        const i32 t0 = (n > 0) ? *(volatile i32 *)(vb + 0) : -1;
        char b[48] = { 0 };
        i32 vval = -1;   // the number/flag the row currently shows (arrow bump)
        if (s_cfgSubKind == 2 && gpi != nullptr) {
            // The two Multi-Press toggles (Button Help Display / Detection
            // Assist) ARE the engine's own flags at GPI+0x2D / +0x2C. Toggle
            // those (not a local copy) so the state is the engine's, and the
            // engine's own sounds/limits stay in sync with what is shown.
            if (r == 0) {
                void *is = Is_GetInputState (0);
                i32 cur = *(volatile i32 *)(obj + 0x4C);
                if (is != nullptr && cur >= 0 && cur < 2) {
                    const bool lft = Is_ButtonRepeat (is, 5, 2);
                    const bool rgt = Is_ButtonRepeat (is, 6, 2) ||
                                     Is_ButtonTapped (is, 11, 2) ||
                                     Is_ButtonTapped (is, 12, 2);
                    if (lft || rgt) {
                        u8 *fl = (u8 *)((u8 *)gpi + (cur == 0 ? 0x2D : 0x2C));
                        *fl ^= 1;
                        aMask = lft ? 1 : 2;
                    }
                }
            }
            const u8 flv = *(const u8 *)((const u8 *)gpi + (r == 0 ? 0x2D : 0x2C));
            vval = (i32)flv;
            char *dummyv = nullptr; (void)dummyv;
            const char *t = StrArray::engineStr(flv ? 0xAC : 0xAD);
            if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) b[k] = t[k]; b[k] = 0; }
            if (b[0] == 0) continue;
            SndDrawText (b, 1163.0f, 429.0f + 120.0f * (f32)r, 28.0f, colour, 20, 0x10028, 0x12, 0.0f);
            if (!g_cfgSubClose && af >= 1.0f)   // the window fades in first; arrows follow it
                CfgArrowRow (s_cfgArrowsSub, r, 1062.0f, 1262.0f, 429.0f + 120.0f * (f32)r,
                             r == *(volatile i32 *)(obj + 0x4C), vval, 21, aMask, 1.0f);
            continue;
        }
        if (s_cfgSubKind == 1) {
            // Extended Slide Control: row 0 = Touch Pad, row 1 = Motion Sensor.
            // Both are OUR features (TouchSlider / MotionSlider), so the shown
            // and edited value is the mod's own Config bool (persisted to toml).
            bool *flag = (r == 0) ? &Config::enableTouch : &Config::enableMotion;
            void *is = Is_GetInputState (0);
            const i32 cur = *(volatile i32 *)(obj + 0x4C);
            if (is != nullptr && cur == r) {
                const bool lft = Is_ButtonTapped (is, 5, 2);
                const bool rgt = Is_ButtonTapped (is, 6, 2);
                if (lft || rgt) { *flag = !*flag; aMask = lft ? 1 : 2; Config::save (); }
            }
            vval = *flag ? 1 : 0;
            const char *t = StrArray::engineStr (vval ? 0xAC : 0xAD);
            if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) b[k] = t[k]; b[k] = 0; }
            if (b[0] == 0) continue;
            SndDrawText (b, 1163.0f, 429.0f + 120.0f * (f32)r, 28.0f, colour, 20, 0x10028, 0x12, 0.0f);
            if (!g_cfgSubClose && af >= 1.0f)
                CfgArrowRow (s_cfgArrowsSub, r, 1062.0f, 1262.0f, 429.0f + 120.0f * (f32)r,
                             r == cur, vval, 21, aMask, 1.0f);
            continue;
        }
        if (t0 == 0 || t0 == 1) {
            if (gpi == nullptr) continue;
            const i32 type = *(volatile i32 *)(vb + (u64)r * 4);
            const u8 fl = *(const u8 *)((const u8 *)gpi + ((type == 0) ? 0x2D : 0x2C));
            vval = (i32)fl;
            const char *t = StrArray::engineStr(fl ? 0xAC : 0xAD);
            if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) b[k] = t[k]; b[k] = 0; }
        } else {
            const i32 type = *(volatile i32 *)(vb + (u64)r * 4);
            if (type == 2 && sh != nullptr) {
                const u8 fl = *(const u8 *)((const u8 *)sh + 3);
                vval = (i32)fl;
                const char *t = StrArray::engineStr(fl ? 0xAC : 0xAD);
                if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) b[k] = t[k]; b[k] = 0; }
            } else if (type == 3 && gpi != nullptr) {
                const i32 v = *(const i32 *)((const u8 *)gpi + 0x20);
                vval = v;
                if (v == 0 || v == 1) {
                    const char *t = StrArray::engineStr(v ? 0xAC : 0xAD);
                    if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) b[k] = t[k]; b[k] = 0; }
                } else {
                    snprintf (b, sizeof b, "%d", (int)v);
                }
            }
        }
        if (b[0] == 0) continue;
        SndDrawText (b, 1163.0f, 429.0f + 120.0f * (f32)r, 28.0f, colour, 20, 0x10028, 0x12, 0.0f);
        if (!g_cfgSubClose && af >= 1.0f)
            CfgArrowRow (s_cfgArrowsSub, r, 1062.0f, 1262.0f, 429.0f + 120.0f * (f32)r,
                         r == *(volatile i32 *)(obj + 0x4C), vval, 21, aMask, 1.0f);
        continue;
        const int ri = r;
        if (ri >= n) continue;
        const i32 type = *(volatile i32 *)(vb + (u64)ri * 4);
        char vtxt[48] = { 0 };
        if (type == 0 && gpi != nullptr) {
            const u8 fl = *(const u8 *)((const u8 *)gpi + 0x2D);
            const char *t = StrArray::engineStr(fl ? 0xAC : 0xAD);
            if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) vtxt[k] = t[k]; vtxt[k] = 0; }
        } else if (type == 1 && gpi != nullptr) {
            const u8 fl = *(const u8 *)((const u8 *)gpi + 0x2C);
            const char *t = StrArray::engineStr(fl ? 0xAC : 0xAD);
            if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) vtxt[k] = t[k]; vtxt[k] = 0; }
        } else if (type == 2 && sh != nullptr) {
            const u8 fl = *(const u8 *)((const u8 *)sh + 3);
            const char *t = StrArray::engineStr(fl ? 0xAC : 0xAD);
            if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) vtxt[k] = t[k]; vtxt[k] = 0; }
        } else if (type == 3 && gpi != nullptr) {
            const i32 v = *(const i32 *)((const u8 *)gpi + 0x20);
            if (v == 0 || v == 1) {
                const char *t = StrArray::engineStr(v ? 0xAC : 0xAD);
                if (t != nullptr) { int k = 0; for (; t[k] && k < 44; k++) vtxt[k] = t[k]; vtxt[k] = 0; }
            } else {
                snprintf(vtxt, sizeof vtxt, "%d", (int)v);
            }
        }
        if (svf == false) { svf = true; /* WriteLog ("[SVF] r=%d type=%d '%s'\n", r, type, vtxt) */; }
        if (vtxt[0] == 0) continue;
        const f32 y = 429.0f + 120.0f * (f32)r;
        SndDrawText (vtxt, 1163.0f, y, 28.0f, colour, 20, 0x10028, 0x12, 0.0f);
    }
}

// mod_ft.cpp's AET-core probe (scene 0x4FB, sub_base_01..04) calls this to draw
// the settings sub-screen's own row values; the body is the static helper just
// above. Exposed under the module-side name so that call binds (otherwise it is
// UND -> PLT -> GOT 0 -> pc=0).
void CfgSubValuesDraw () { BcfgSubValues (); }

// ---------------------------------------------------------------------------
// Button Config exit confirm (Restore Defaults / Back) -- ours, in full.
//
// AET truth (aet_ps4_custom.bin):
//   sub_base_bg02 (COMP234) = bare panel, NO text
//   sub_base_bg03 (COMP239) = ps4_custom_txt_11 (the RESTORE question) + panel
//   config_cancel_yesno (298) = ps4_custom_config_cancel_txt_bg (BACK question)
//   config_cancel_yes/no (+_sel) = the two buttons / the highlighted one
//
// MEGA39 opens the popup with sub_menu_01/02 (Restore) or sub_menu_03/02
// (Back), names no PS4 pack ships (they resolve to 0), then plays the window
// sub_base_bg02/03. Its row-list input handler (FUN_007432c0) keeps running in
// the confirm state too, so every A press re-plays the popup and left/right
// move the ROW cursor -- that is the blinking and the softlock. So while OUR
// dialog is up we (a) swallow the row-list input handler, (b) draw the correct
// window + both buttons + a highlight overlay once, and (c) toggle only the
// overlay on nav (no re-creation -> no blink). Close on A/B and hand the row
// list back.
static volatile bool s_dlgOn       = false;
static volatile bool s_dlgArm      = false;   // a sub_menu_* play asked for the popup
static volatile i32  s_dlgRow      = 0;       // 0 = Restore Defaults, 2 = Back
static volatile i32  s_dlgSel      = 0;       // 0 = Yes highlighted, 1 = No
static volatile i32  s_dlgId[4]    = { 0, 0, 0, 0 }; // yes, no, yes_sel, no_sel
static volatile i32  s_dlgWinId    = 0;       // our question window
static volatile i32  s_dlgAge      = 0;       // frames since the dialog opened
static volatile i32  s_dlgCooldown = 0;       // frames to keep ignoring the list input
static volatile i32  s_dlgClosing  = 0;       // frames left of the press animation

static void BcfgDialogStop () {
    for (int i = 0; i < 4; i++)
        if (s_dlgId[i] != 0) { i32 v = s_dlgId[i]; aet::Stop (&v); s_dlgId[i] = 0; }
    if (s_dlgWinId != 0) { i32 v = s_dlgWinId; aet::Stop (&v); s_dlgWinId = 0; }
    s_dlgOn = false;
    s_dlgAge = 0;
    s_dlgClosing = 0;
}

// Per-frame update of the exit-confirm dialog. It used to live inside the
// layer-play probe (it only ran when the screen happened to play something,
// and the moment the screen left, the tick stopped -- the press animation was
// cut off and the dialog could hang). Now it runs from the frame tick.
static void BcfgDialogTick () {
            // ---- Exit-confirm dialog: draw once, then only toggle the
            // highlight. No per-nav re-creation -> no blinking.
            if (s_dlgCooldown > 0) s_dlgCooldown--;
            if (s_dlgOn) {
                if (s_dlgWinId == 0 && s_dlgId[0] == 0) {
                    const char *win = (s_dlgRow == 2) ? "config_cancel_yesno"
                                                      : "sub_base_bg03";
                    s_dlgWinId = aet::PlayLayer (0x4FB, 16, win, 2);
                    s_dlgId[0] = aet::PlayLayer (0x4FB, 17, "config_cancel_yes",     2);
                    s_dlgId[1] = aet::PlayLayer (0x4FB, 17, "config_cancel_no",      2);
                    s_dlgId[2] = aet::PlayLayer (0x4FB, 18, "config_cancel_yes_sel", 2);
                    s_dlgId[3] = aet::PlayLayer (0x4FB, 18, "config_cancel_no_sel",  2);
                    /* WriteLog ("[DLG] open row=%d win=%d yes=%d no=%d ysel=%d nsel=%d\n",
                              (int)s_dlgRow, (int)s_dlgWinId,
                              (int)s_dlgId[0], (int)s_dlgId[1],
                              (int)s_dlgId[2], (int)s_dlgId[3]) */;
                }
                if (s_dlgAge < 999) s_dlgAge++;
                if (s_dlgId[2] != 0) AetSetVisible (s_dlgId[2], s_dlgSel == 0);
                if (s_dlgId[3] != 0) AetSetVisible (s_dlgId[3], s_dlgSel == 1);
                if (s_dlgAge > 3) {
                    void *is = Is_GetInputState (0);
                    if (is != nullptr) {
                        if (s_dlgClosing == 0) {
                            const bool nav = Is_ButtonTapped (is, 5, 0) || Is_ButtonTapped (is, 3, 0) ||
                                             Is_ButtonTapped (is, 6, 0) || Is_ButtonTapped (is, 4, 0);
                            if (nav) s_dlgSel ^= 1;
                            if (Is_ButtonTapped (is, 10, 0) || Is_ButtonTapped (is, 9, 0)) {
                                // Press animation: the button comp carries an
                                // st_sp..ed_sp segment (83..97) and action 6
                                // ("special") plays exactly it. The dialog --
                                // window and both buttons -- stays on screen
                                // until that animation has run, then goes.
                                const i32 slot = (s_dlgSel == 0) ? 2 : 3;
                                const char *btn = (s_dlgSel == 0)
                                    ? "config_cancel_yes_sel" : "config_cancel_no_sel";
                                if (s_dlgId[slot] != 0)
                                    s_dlgId[slot] = aet::PlayLayerReplacing (0x4FB, 18, btn, 6, s_dlgId[slot]);
                                s_dlgClosing = 22;
                                /* WriteLog ("[DLG] press sel=%d btn=%s id=%d\n",
                                          (int)s_dlgSel, btn, (int)s_dlgId[slot]) */;
                            }
                        }
                    }
                }
                if (s_dlgClosing > 0) {
                    if (--s_dlgClosing == 0) {
                        /* WriteLog ("[DLG] close after press\n") */;
                        BcfgDialogStop ();
                        s_dlgCooldown = 8;
                        // The game's driver sits in its confirm state waiting on
                        // a popup key that never fires in this pack; hand the row
                        // list back.
                        if (IsAppPtr (s_bcfgPassObj))
                            *(volatile i32 *)(u64)s_bcfgPassObj = 1;
                    }
                }
            }
}


// The row-list input handler (FUN_007432c0). While our dialog owns the screen
// (or for a few frames after it closes, so the closing press is not read again)
// swallow it -- this is what stops the per-press popup replays and the row
// cursor from moving under the dialog.
HOOK_DEFINE_TRAMPOLINE (ButtonConfigInputHook) {
    static u64 Callback (int *obj) {
        // Remember the row-list object (the value pass never runs on the list
        // screen, this handler does -- see BcfgDrawValues).
        if (obj != nullptr) s_cfgListObj = (u64)obj;
        if (s_dlgOn || s_dlgCooldown > 0) return 0;
        return Orig (obj);
    }
};

// The engine stops every layer it creates straight after the create call
// (stop-by-key 0x71c590 -> SetPlay(0)+SetVisible(0), see FUN_007452b0). While
// the button-config screen owns the footer those stops are what made the panel
// "open and close by itself": the layer was created, our re-show raised it for
// the frame, and the next frame's stop blanked it again. Swallow the stop for
// exactly the composites this port owns; every other layer's stop passes
// through untouched, and leaving the screen (footer changed) re-enables them.
HOOK_DEFINE_TRAMPOLINE (CfgStopGuardHook) {
    static void Callback (u64 mgr, u64 keyPtr) {
        if (keyPtr != 0 && strcmp (s_curFooterName, "config02_footer") == 0) {
            const i32 id = *(const i32 *) keyPtr;
            if ((id != 0) && (id == s_cfgCtrl02Id || id == s_cfgConfigCtrlId ||
                              id == s_cfgCursorId || id == s_cfgListId)) {
                static int ng = 0;
                if (ng < 8) { ng++; /* WriteLog ("[BCG] stop suppressed id=%d\n", id) */; }
                return;
            }
        }
        Orig (mgr, keyPtr);
    }
};

// Probe hook on PlayAetLayer itself: the only place that sees the RESULT of a
// play. args[0] is still the raw scene id on entry (PlayAetLayer overwrites it
// with the packed value from the scene table). Bounded to our scenes.
// Probe: which digit/sprite fonts the customize screen builds. The Current VP
// number is drawn as SPRITE digits (PS4 uses the 10-id table 0xb8fa..0xb903),
// while the current-settings values are plain text; if the VP draw asks for NSW
// sprite ids that the swapped PS4 sprite set does not have, that is why the
// number stays blank. Reads only, update thread, deduped and bounded.
HOOK_DEFINE_TRAMPOLINE (SpriteFontProbeHook) {
    static void Callback (u64 font, i32 spr, i32 w, i32 h) {
        if (s_custFooterActive && spr != 0) {
            static i32 seen[40];
            static int n = 0;
            bool dup = false;
            for (int i = 0; i < n; i++) if (seen[i] == spr) { dup = true; break; }
            if (!dup && n < 40) {
                seen[n++] = spr;
                /* WriteLog ("[SFNT] spr=0x%X w=%d h=%d\n", spr, w, h) */;
            }
        }
        Orig (font, spr, w, h);
    }
};

// Character badge anchors -- the eboot's own data (FUN_00671b00:
// `p_chara_partNN_c` inside the card comp, x = node+0x40, y = node+0x44), taken
// from aet_ps4_custom.bin COMP[124]=slot1, [123]=slot2 (main), [122]=slot3.
// They are written straight into the play args below -- the same in-place patch
// that makes the plate renames/priorities work. No aets->find, no new play.
struct CharaAnchorSet { f32 partX, partY, numX, numY, hairX, hairY, cosX, cosY; };
static const CharaAnchorSet kCharaAnchor[3] = {
    {  602, 681,  680, 681,  585, 653,  680, 727 },   // slot 1: COMP[124]
    { 1034, 601, 1112, 601, 1017, 573, 1112, 647 },   // slot 2: COMP[123] (main)
    { 1315, 681, 1393, 681, 1298, 653, 1393, 727 },   // slot 3: COMP[122]
};
// The hair badge layer follows the HAIR's pack, exactly like the eboot does:
// FUN_00671b00 picks `chara_hair_info_f/_t/_etc` from the hair style's +0xB0
// attr (the same field the module and hair ROW plates use). A pseudo hair
// (Random, negative id) has no pack, so it stays _etc.
// Hair sprite id -> pack, learned from the hair LIST rows: the record the row
// builder feeds us carries both its thumbnail sprite id (+0x30) and the bound
// module's DB id (+0x54, the one our plate hook already resolves to an attr).
// The badge's icon is an ITEM-thumbnail sprite id (shared between both games:
// 47138 = SPR_CMNITM_THMB810_ITM_IMG), so the pack cannot be read off the id.
static u32 s_hairPackId[64];
static u8  s_hairPackVal[64];
static int s_hairPackN = 0;

static void HairPackRemember (u32 spriteId, u8 pack) {
    if (spriteId == 0 || spriteId == 0xFFFFFFFFu) return;
    for (int i = 0; i < s_hairPackN; i++)
        if (s_hairPackId[i] == spriteId) { s_hairPackVal[i] = pack; return; }
    if (s_hairPackN < 64) {
        s_hairPackId[s_hairPackN] = spriteId;
        s_hairPackVal[s_hairPackN] = pack;
        s_hairPackN++;
    }
}

static const char *HairInfoLayer (i32 hairId) {
    if (hairId < 0) return "chara_hair_info_etc";
    int pack = -1;
    for (int i = 0; i < s_hairPackN; i++)
        if (s_hairPackId[i] == (u32) hairId) { pack = (int) s_hairPackVal[i]; break; }
    if (pack < 0) {
        u32 attr = 0;
        static u8 dbBuf[0x1A0];
        void *mgr = DivaDbMgr ();
        if (mgr != nullptr) {
            memset (dbBuf, 0, sizeof dbBuf);
            DivaDbLookup (mgr, (u32) hairId, dbBuf);
            attr = *(const u32 *) (dbBuf + 0xB0);
        }
        pack = (attr & 0xC) == 8 ? 1 : (attr & 0xC) == 4 ? 2 : 0;
    }
    {
        static i32 lastHid = -12345;
        static int lastPack = -1;
        if (hairId != lastHid || pack != lastPack) {
            lastHid = hairId; lastPack = pack;
            /* WriteLog ("[HAIR] id=%d pack=%d\n", hairId, pack) */;
        }
    }
    if (pack == 1) return "chara_hair_info_f";
    if (pack == 2) return "chara_hair_info_t";
    return "chara_hair_info_etc";
}

// Live chara-card anchors (p_chara_part_0N_c / p_chara_num01_c). `B` is the first
// value seen after entering the MODULE list -- the screen kCharaAnchor was made for.
static f32  s_partAX[3] = {0}, s_partAY[3] = {0};
static f32  s_partBX[3] = {0}, s_partBY[3] = {0};
static bool s_partBSet[3] = { false, false, false };
static f32  s_numAX = 0, s_numAY = 0, s_numBX = 0, s_numBY = 0;
static f32  s_nameAX = 0, s_nameAY = 0, s_nameAW = 0, s_nameAH = 0;
static bool s_nameSet = false;

static bool s_numBSet = false;
static i32 s_charaSlot = -1;
static i32 s_charaDbgId = 0;   // diagnostic: the first chara_vocal layer id
static i32 s_charaIds[3][4];   // engine chara badge ids [slot][0 part,1 num,2 hair,3 cos]
static i32 s_charaLastK = -1;  // last chara layer kind seen (part=0 .. cos=3)
static i32 s_charaRevived[3][4]; // id we already revived (so we do it ONCE, not every frame)
static i32 s_charaCardId = 0;      // chara_part_pos -> chara_02 (the plate) layer id
static i32 s_charaCardRevived = 0;
static bool s_charaCardsDone = false;      // we played chara_01 / chara_03 ourselves
static i32 s_charaCardIds2[2] = { 0, 0 };
static i32 s_charaCardRev2[2] = { 0, 0 };

// The engine's per-frame show/hide controller for the chara cards:
// FUN_00776a00(this, mode, force) hides every slot (0x71c590) and then shows the
// ones its slot conditions accept (0x71c540). Those conditions read the Switch's
// own chara slots and miss ours, so the cards vanish a frame after they build.
// Re-show the chara keys with the engine's OWN show call after it runs (the same
// call the port already uses to stop the row blink), and only while the caller
// actually wants them shown (mode != 0).
FUNCTION_PTR (void, AetShowKey, 0x71c540, u64 mgr, u64 key);

// The chara task's builder is FUN_007763c0(this, mode): it runs every frame and on
// the first call builds cards + badges. Capture `this` there, BEFORE the builder's
// plays, so the play hook can read the chara table and choose the per-slot name
// (the eboot's charaIdx -> partType / number).
static u64 s_charaTask = 0;
static bool s_charaLive = false;   // the chara task ticked since our last display tick
// Left list (vocalist drum) row anchors, captured from the engine's own lookups:
// `p_chara_list%02d_c`, index 01..08 = the rows, and the row index matches the
// character index in the engine's own badge builder (FUN_00796fb0).
static f32 s_drumX[12] = { 0 }, s_drumY[12] = { 0 };
static i32 s_rowBadgeId[7] = { 0, 0, 0, 0, 0, 0, 0 };   // the small plate per list row
static int s_rowBadgeKind[7] = { -1, -1, -1, -1, -1, -1, -1 };
static char s_rowBadgeNm[7][24] = { {0},{0},{0},{0},{0},{0},{0} };
static int  s_rowWant[7] = { 0, 0, 0, 0, 0, 0, 0 };
static i32  s_nameBarId[7] = { 0, 0, 0, 0, 0, 0, 0 };   // the row's name plate   // per-row badge kind this frame
// The plate under the module NAME (the middle of the screen). One layer, played
// on the pack's own name box -- see the play site.
static i32  s_namePlateId = 0;
static f32  s_namePlateX = 0, s_namePlateY = 0, s_namePlateA = 0;
static char s_namePlateNm[48] = { 0 };
static bool s_namePlateDead = false;   // the play answered 0: give up, do not spin
// The status layer of every module card (the small badge under the hexagon).
static i32  s_cardBadgeId[24] = { 0 };
static char s_cardBadgeNm[24][48] = { {0} };
// Which of the three states a card is in. The PS4 rule (from the screen):
//   NOT owned -> NONE (the VP form), owned -> HAVE (OWNED), worn -> SET (SELECTED)
// Until the port knows owned/worn per module (the eboot reads them from
// `module_entry[0] & 4` and its "current row" index), every card reports OWNED,
// and the entry the module list opens on is the worn one only when the game says
// so -- which it does for the SET case via the engine's own cursor priority.
enum CardState { CS_NONE = 0, CS_HAVE = 1, CS_SET = 2 };
static const char *CardStatusLayer (CardState st, bool sel) {
    static const char *kSel[3]  = { "PS4_CUSTOM_LIST_BASE_ST_SEL_NONE",
                                    "PS4_CUSTOM_LIST_BASE_ST_SEL_HAVE",
                                    "PS4_CUSTOM_LIST_BASE_ST_SEL_SET" };
    static const char *kPlain[3] = { "PS4_CUSTOM_LIST_BASE_ST_NONE",
                                     "PS4_CUSTOM_LIST_BASE_ST_HAVE",
                                     "PS4_CUSTOM_LIST_BASE_ST_SET" };
    if (st < CS_NONE || st > CS_SET) st = CS_HAVE;
    return sel ? kSel[st] : kPlain[st];
}
static char s_rowNm[7][24] = { {0},{0},{0},{0},{0},{0},{0} };   // per-row badge layer
static int  s_rowDbgK[7] = {0}, s_rowDbgType[7] = {0}, s_rowDbgCh[7] = {0};
static u32  s_rowDbgSig = 0;
static bool s_rowOn = true;    // the MODULE screen's footer is the live one
static bool s_midOnly = false;  // hair/item screen: only the CENTRE card (no side ones)
static f32  s_rowBadgeX[7] = { 0 }, s_rowBadgeY[7] = { 0 };
static f32  s_rowBadgeA[7] = { 0, 0, 0, 0, 0, 0, 0 };   // 0..1 fade, per row
static int  s_rowBadgeDelay[7] = { 0, 0, 0, 0, 0, 0, 0 };   // per-row start delay (the cascade)
static u64 s_drumSeen = 0;         // s_frm of the last chara-list row lookup
static bool s_drumLatch = false;   // the row list has been seen and has not been left
static bool s_topMenuUp = false;   // the port's own "the customize TOP menu is up"
// The pack's OWN badge anchors: `p_chara_list_part0{A}_{XX}_c` -- one per TYPE
// (01/02 = vocal/guest) and per CHARACTER (XX = the character index, NOT the row
// number). That is how the PS4 places the row plate, so no sort order is needed:
// the anchor already sits on the right row.
static f32 s_partX[3][10] = { {0} }, s_partY[3][10] = { {0} };
static u32 s_charaPulse = 0;       // ++ on every engine chara tick (the screen's tick)
static int s_pulseAge = 999;       // display ticks since that tick last ran
FUNCTION_PTR (void *, GetCharaSlots, 0x14d690);
FUNCTION_PTR (void, AetHideKey, 0x71c590, u64 mgr, u64 key);

// The left-list plates only, and ONLY theirs: the screen they belong to is the one
// whose footer is playing, and the footer changes on the very frame the screen
// starts leaving -- long before the list stops animating out. That is the fast
// signal (the rows themselves keep being laid out all through the out-animation,
// so waiting for them is exactly the visible slow fade-out).
static void RowStopNow () {
    for (int i = 0; i < 7; i++) if (s_nameBarId[i] != 0) aet::Stop (&s_nameBarId[i]);
    if (s_namePlateId != 0) aet::Stop (&s_namePlateId);
    s_namePlateA = 0.0f;
    s_namePlateNm[0] = 0;
    for (int i = 0; i < 7; i++) {
        if (s_rowBadgeId[i] != 0) aet::Stop (&s_rowBadgeId[i]);
        s_rowBadgeKind[i] = -1;
        s_rowBadgeA[i] = 0.0f;
        s_rowWant[i] = 0;
    }
}

// Take every chara-badge layer we made down. Called from the leave paths (the
// eboot destroys its handles on every transition: FUN_001724a0).
// `rowsToo = false` keeps the left-list plates: the PREVIEW raises its own task
// (AddTask sees it) while the module list is still on screen underneath, and
// killing the plates there made them replay their open animation on the way back.
static void CharaStopAll (bool rowsToo = true) {
    // Block the rebuild too. The badges are redrawn from the display tick every
    // frame, so a stop on its own was undone on the very next line -- that is the
    // one thing the port's header/footer do NOT do, and why they never hung. The
    // flag is cleared when the customize screen plays its footer again (the port's
    // own "we are up" event).
    s_charaDead = true;
    for (int s = 0; s < 3; s++)
        for (int k = 0; k < 4; k++) {
            if (s_ownId[s][k] != 0) aet::Stop (&s_ownId[s][k]);
            s_ownKind[s][k] = -1;
            s_ownHairNm[s][0] = 0;
        }
    for (int i = 0; i < 2; i++)
        if (s_charaCardIds2[i] != 0) aet::Stop (&s_charaCardIds2[i]);
    for (int s = 0; s < 3; s++) {
        if (s_ownCard[s] != 0) aet::Stop (&s_ownCard[s]);
        s_ownCardKind[s] = -1;
    }
    // Row plates go at once -- that is the requested behaviour (they may not
    // linger a single frame past the screen). Not when a WINDOW/PREVIEW opened:
    // the list is still up there and the plates must stay as they are.
    if (rowsToo) {
        for (int i = 0; i < 6; i++) {
            if (s_rowBadgeId[i] != 0) aet::Stop (&s_rowBadgeId[i]);
            s_rowBadgeKind[i] = -1;
            s_rowBadgeA[i] = 0.0f;
        }
        if (s_rowBadgeId[6] != 0) aet::Stop (&s_rowBadgeId[6]);   // the Extra row
        s_rowBadgeKind[6] = -1;
        s_rowBadgeA[6] = 0.0f;
        s_mdlScreen = 0;   // rows down -> the module-list object is gone
    }
    s_drumSeen = 0;
    s_drumLatch = false;
    if (s_charaMidSubCard != 0) aet::Stop (&s_charaMidSubCard);
    s_charaMidType = -99;
    if (s_charaCardId != 0) { AetSetVisible (s_charaCardId, false); s_charaCardId = 0; }
    for (int s = 0; s < 3; s++)
        for (int k = 0; k < 4; k++)
            if (s_charaIds[s][k] != 0) AetSetVisible (s_charaIds[s][k], false);
    memset (s_charaIds, 0, sizeof s_charaIds);
    s_charaCardsDone = false;
}

HOOK_DEFINE_TRAMPOLINE (CharaTaskHook) {
    static void Callback (u64 a1, u8 a2) {
        if (a1 != 0) { s_charaTask = a1; s_charaLive = true; s_charaPulse++; }
        Orig (a1, a2);
    }
};

HOOK_DEFINE_TRAMPOLINE (CharaShowHook) {
    static void Callback (u64 a1, i32 a2, u32 a3) {
        // The MODE the engine is in: 1 = the normal list screen (FUN_007763c0
        // calls it every frame), 3 = PREVIEW (the only caller with 3 is
        // FUN_00777310, reached from ModulePreviewInit / HairstylePreviewInit /
        // ItemPreviewInit), 0 = hide everything. The eboot draws no badges in
        // preview, so the badge tick needs this.
        {
            // Mode 3 = preview: the only caller with 3 is FUN_00777310, reached
            // from ModulePreviewInit / HairstylePreviewInit / ItemPreviewInit.
            // Mode 1 = the normal list, 0 = take everything down.
            s_charaPreview = (a2 == 3);
            static i32 lastMode = -1;
            if (a2 != lastMode) { lastMode = a2; /* WriteLog ("[CHM] mode=%d\n", a2) */; }
        }
        Orig (a1, a2, a3);

        // The engine's controller just (re)created and SHOWED its own four layers
        // per slot. We draw the badges ourselves now (they have to follow the
        // drum, which the engine's one-shot build cannot), so its layers must never
        // show through -- hide every key of every slot right after it runs.
        u64 mgr  = *(u64 *) (a1 + 0x58);
        u64 base = *(u64 *) (a1 + 0x40);
        u64 end  = *(u64 *) (a1 + 0x48);
        if (mgr != 0 && base != 0) {
            for (u64 k = base; k != end && k != 0; k += 0x38) {
                AetHideKey (mgr, k);
                AetHideKey (mgr, k + 8);
                AetHideKey (mgr, k + 0x10);
                AetHideKey (mgr, k + 0x18);
            }
        }
    }
};

HOOK_DEFINE_TRAMPOLINE (PlayAetProbeHook) {
    static u32 Callback (void *args, u32 id) {
        PvAetPlayPre (args);
        u32 scene = args != nullptr ? *(u32 *)args : 0;
        // args+8 is the layer name pointer the creation funnel stored. Read it
        // defensively: only from a plausible pointer range and only if it is a
        // plain ASCII string, otherwise fall back to printing the raw value.
        u64 namePtr = args != nullptr ? *(u64 *)((u8 *)args + 8) : 0;
        char nm[40];
        int nlen = 0;
        if (namePtr >= 0x1000000ull && namePtr < 0x8000000000ull) {
            const char *p = (const char *)namePtr;
            for (; nlen < 32; nlen++) {
                char c = p[nlen];
                if (c == 0) break;
                if (c < 0x20 || c > 0x7E) { nlen = 0; break; }
                nm[nlen] = c;
            }
        }
        nm[nlen] = 0;

        // Safety net for the exit-confirm dialog: its layers are OURS, and the
        // per-frame update that normally tears them down does not necessarily
        // run once the screen is gone. The first AET play of any other screen
        // (footer no longer config02_footer) is the cue -- drop them here so a
        // stray window/button never hangs over the customize rings.
        if (strcmp (s_curFooterName, "config02_footer") != 0 && s_dlgClosing == 0 &&
            (s_dlgOn || s_dlgArm || s_dlgCooldown > 0)) {
            BcfgDialogStop ();
            s_dlgArm = false;
            s_dlgCooldown = 0;
        }

        // The customize SUB-screens (settings list, button config, timing
        // adjust) build their play args inline and hand the play call the NSW
        // scene id 0x522 directly -- the CreateAetLayerData funnel's scene
        // swap never runs for them. The NSW custom set is NOT loaded in this
        // port (the PS4 set replaced it), so every one of those plays fails
        // and the screen stays empty: that is the blank Game/Control Config
        // and Button Config. Rewrite the scene word HERE, at the one call all
        // plays pass through. 0x522 (AET_NSWGAM_CUSTOM_MAIN) -> 0x4FB
        // (AET_PS4_CUSTOM_MAIN), the same pair kSceneSwap uses.
        if (args != nullptr && scene == 0x522) {
            *(u32 *)args = 0x4FB;
            scene = 0x4FB;
            static int n522 = 0;
            if (n522 < 24) {
                n522++;
                /* WriteLog ("[SMS] inline play scene 522 -> 4FB name=%s\n",
                          nlen ? nm : "?") */;
            }
        }

        // 0x522 included on purpose: the customize screens build their args inline
        // and play through the AET-manager vtable slot; wherever the scene-id
        // word patch misses a site the play still says 0x522, and that is what
        // we are looking for (it fails silently against the PS4 set).
        bool interesting = (scene == 0x4FB || scene == 0x4F9 || scene == 0x4FA || scene == 0x522);
        // prio at +0x6C, flags at +0x60 (see AetArgs); action is decoded from
        // the flag bits CreateAetLayerData ORs in.
        i32 prio = args != nullptr ? *(i32 *)((u8 *)args + 0x6C) : -1;
        i32 flags = args != nullptr ? *(i32 *)((u8 *)args + 0x60) : 0;
        const char *act = (flags & 0x400000) ? "INLOOP" : ((flags & 0x10000) ? "LOOP" : "IN");

        // ---- THIS is the play the engine renders from, and the priority it
        // keeps lives at +0x6C of this struct (see the [CUSTP] lines: they read
        // 9 here). The port's diva_ftui::AetLayerArgs is a different API, so
        // every priority written there changed nothing on screen.
        //   row plates  : the selected row above the ordinary ones (4 is the
        //                 confirmed-correct value for those) and below its own
        //                 icon (the sprite ladder tops at 15);
        //   recommended : between the two, 13.
        // PRICE PROBE: the shop draws the module price on its own layer /
        // anchor. Log every play whose name mentions price, with the scene and
        // the text-ish fields, so the source of the number becomes visible.
        if (nlen > 0 && strstr (nm, "price") != nullptr) {
            static int pp = 0;
            if (pp < 40) {
                pp++;
                /* WriteLog ("[PPRICE] scene=%X prio=%d act=%s name=%s pos=%.0f,%.0f txt0=%d txt1=%d\n",
                          scene, (int) prio, act, nm,
                          args ? *(f32 *)((u8 *)args + 0x74) : 0.0f,
                          args ? *(f32 *)((u8 *)args + 0x78) : 0.0f,
                          args ? *(i32 *)((u8 *)args + 0xB8) : 0,
                          args ? *(i32 *)((u8 *)args + 0xBC) : 0) */;
            }
        }
        if (nlen > 0) {
            if (strncmp (nm, "choice_list_mdl_base", 20) == 0 ||
                strncmp (nm, "choice_list_itm_base", 20) == 0 ||
                strncmp (nm, "choice_list_hair_base", 21) == 0 ||
                strncmp (nm, "choice_list_base",     16) == 0) {
                bool sel = (strstr (nm, "_sel") != nullptr);
                // 14: over every ordinary plate (4, which is what stopped it
                // jumping) and over the neighbouring module sprites too -- on
                // request, the big selected plate is the front-most thing in
                // the ring.
                i32 np = sel ? 14 : 4;
                if (args != nullptr) *(i32 *)((u8 *)args + 0x6C) = np;
                prio = np;
                // WHERE does this plate land, and with what transform? The play
                // returning a live id and painting nothing is the whole problem,
                // and the only fields the engine can use to hide it are the
                // position / scale / frame range. Bounded, once each.
                if (args != nullptr) {
                    static int pn = 0;
                    if (pn < 8) {
                        pn++;
                        /* WriteLog ("[PLT] %s pos=%.1f,%.1f z=%.1f rot=%.1f scale=%.2f,%.2f,%.2f "
                                  "t=%.1f..%.1f res=%d\n",
                                  nm,
                                  *(f32 *)((u8 *)args + 0x74), *(f32 *)((u8 *)args + 0x78),
                                  *(f32 *)((u8 *)args + 0x7C),
                                  *(f32 *)((u8 *)args + 0x80),
                                  *(f32 *)((u8 *)args + 0x8C), *(f32 *)((u8 *)args + 0x90),
                                  *(f32 *)((u8 *)args + 0x94),
                                  *(f32 *)((u8 *)args + 0x58), *(f32 *)((u8 *)args + 0x5C),
                                  *(i32 *)((u8 *)args + 0x70)) */;
                        /* WriteLog ("[PLTA] %s colour=%.2f,%.2f,%.2f,%.2f anchor=%.1f,%.1f\n",
                                  nm,
                                  *(f32 *)((u8 *)args + 0xA8), *(f32 *)((u8 *)args + 0xAC),
                                  *(f32 *)((u8 *)args + 0xB0), *(f32 *)((u8 *)args + 0xB4),
                                  *(f32 *)((u8 *)args + 0x98), *(f32 *)((u8 *)args + 0x9C)) */;
                    }
                }
                // +0x8C of this struct is the PLATE's own scale, not the
                // module icon's -- scaling it here shrank the plates (confirmed
                // on device). The icon scale lives in the sprite block hooked at
                // 0x796784.
            } else if (strncmp (nm, "choice_list_recommend", 21) == 0) {
                // Above the icon ladder (whose top is 15) -- under it the badge
                // sat beneath both the plate and the module sprite.
                if (args != nullptr) *(i32 *)((u8 *)args + 0x6C) = 16;
                prio = 16;
            }
        }

        
        // Character part badge + hair info. The engine plays the NSW names
        // `chara_vocal` / `chara_hair_info`, and no PS4 pack carries either, so
        // both come back 0 and the badge never appears (device log 2026-11-25,
        // scene 4FB, three vocal slots):
        //     prio=8 chara_vocal     -> 0     <- this swap
        //     prio=9 chara_num_01    -> 160   (already resolves)
        //     prio=6 chara_hair_info -> 0     <- this swap
        //     prio=8 chara_cos_main  -> 161   (already resolves)
        // AetLayerArgs keeps the layer name as a plain `const char *` at +8, so
        // the fix is a pointer swap before the play -- no string layout is touched.
        if (scene == 0x4FB && args != nullptr) {
            if (strcmp (nm, "chara_vocal") == 0)
                *(const char **)((u8 *)args + 8) = "chara_part_vocal";
            else if (strcmp (nm, "chara_guest_01") == 0)
                *(const char **)((u8 *)args + 8) = "chara_part_guest";
            // NOTE: `chara_hair_info` is deliberately NOT renamed any more. The
            // hair badge is drawn by us now (hexagon + the equipped hair's own
            // icon, see the display tick), and this engine play kept painting its
            // own generic hexagon on top -- that was the "badge shows for a
            // Random hairstyle too" report. Left alone the name resolves to
            // nothing in the pack, so the engine's play draws nothing.
            // (Status-name renames were tried here and painted junk -- removed.
            // The row status is NOT a rename away: see the row-plate hooks.)
            // The PS4 plays all four badge layers with action 0 -- the WHOLE
            // timeline (FUN_00671b00: FUN_00146880(args, 0x4fb, name, prio, 0)).
            // The Switch hands them the st_in..ed_in segment instead, and the
            // comp's art only exists over its own frames. An empty marker pair
            // is action 0, so the AET's authored frames are what draw.
            if (strcmp (nm, "chara_vocal")        == 0 ||
                strcmp (nm, "chara_hair_info")    == 0 ||
                strcmp (nm, "chara_num_01")       == 0 ||
                strcmp (nm, "chara_cos_main")     == 0 ||
                strcmp (nm, "chara_cos_sub")      == 0) {
                memset ((u8 *)args + 0x10, 0, 24);   // start marker std::string
                memset ((u8 *)args + 0x28, 0, 24);   // end   marker std::string
            }
        }

        // The position carrier `chara_part_pos` is NSW-only. The PS4 pack's
        // plate BEHIND the badges is the card comp `chara_02`
        // (ps4_custom_chara_base_main.pic, COMP[123], authored at the badge spot
        // 1064,601). Point the engine's own play at it instead -- no new play.
        if (scene == 0x4FB && args != nullptr && strcmp (nm, "chara_part_pos") == 0) {
            *(const char **)((u8 *)args + 8) = "chara_02";
            *(i32 *)((u8 *)args + 0x6C) = 8;   // was 2: lift over the backdrop
            // The eboot plays its card layers with ACTION 3 = LOOP
            // (FUN_00671b00: FUN_00146880(args, 0x4fb, chara_0X, 8, 3)), and the
            // Switch hands this one the in-segment instead -- so it played once
            // and then vanished. Point the two markers at the loop segment; they
            // are 24-byte SSO strings, so the write is in place (no allocation).
            {
                u8 *sf = (u8 *) args + 0x10;
                u8 *ef = (u8 *) args + 0x28;
                memset (sf, 0, 24); sf[0] = (u8) (5 << 1); memcpy (sf + 1, "st_lp", 5);
                memset (ef, 0, 24); ef[0] = (u8) (5 << 1); memcpy (ef + 1, "ed_lp", 5);
                *(u32 *)((u8 *) args + 0x60) |= 0x30000;   // the loop flags
            }
            /* WriteLog ("[CPP] chara_part_pos -> chara_02 + st_lp/ed_lp (card/plate)\n") */;
        }

        // Character badges: the engine plays them with position 0 (the PS4 pack
        // has no `chara_part_pos`, so nothing carries the card anchor). Write the
        // pack's anchor x/y straight into the play args BEFORE the engine's own
        // play -- the same in-place patch that makes the plate renames/priorities
        // work. AetArgs: pos at +0x74/+0x78 (its scale at +0x8C matches the port's
        // known offset, so the layout is confirmed). No aets->find, no new play.
        // The chara-list ROWS: the engine plays them at prio 10 (ordinary) / 11
        // (the selected one) in this very scene. Their order and position is the
        // ground truth for where each plate belongs.
        if (scene == 0x4FB && args != nullptr && (prio == 10 || prio == 11)) {
            static int nr = 0;
            if (nr < 80) {
                nr++;
                /* WriteLog ("[ROWR] prio=%d name=%s pos=%.0f,%.0f\n", prio, nm,
                          *(f32 *)((u8 *)args + 0x74), *(f32 *)((u8 *)args + 0x78)) */;
            }
        }
        if (scene == 0x4FB && args != nullptr && !s_charaSelfPlay) {
            int k = -1;
            if (strcmp (nm, "chara_vocal") == 0 ||
                strcmp (nm, "chara_guest_01") == 0) {
                k = 0;
                // A slot group runs part -> number -> hair -> cos, and the part
                // layer is what starts one. Guarding on the previous layer keeps
                // the counter right even when the engine hands the part play
                // twice in a row (its builder and its own data-driven controller
                // both do); an unguarded `+1` was rotating the slots and printing
                // 1/2/3 on whatever play happened to land in the middle.
                if (s_charaLastK == 3 || s_charaLastK < 0)
                    s_charaSlot = (s_charaSlot + 1) % 3;
            }
            else if (strcmp (nm, "chara_num_01") == 0) k = 1;
            else if (strcmp (nm, "chara_hair_info") == 0) k = 2;
            else if (strcmp (nm, "chara_cos_main") == 0 ||
                     strcmp (nm, "chara_cos_sub")  == 0) k = 3;
            if (k >= 0) s_charaLastK = k;
            if (k >= 0 && s_charaSlot >= 0) {
                const CharaAnchorSet &a = kCharaAnchor[s_charaSlot];
                const bool hasPart = (k == 0 || k == 1);
                f32 x = (k == 0) ? a.partX : (k == 1) ? a.numX : (k == 2) ? a.hairX : a.cosX;
                f32 y = (k == 0) ? a.partY : (k == 1) ? a.numY : (k == 2) ? a.hairY : a.cosY;
                // The slot's OWN record in the engine's chara table: +0x00 type,
                // +0x04 number, +0x10 hair flag, +0x11 cos flag -- the fields
                // FUN_00776a00 itself reads. `s_charaSlot` picks which index that
                // is: vocal 1, the current chara, vocal 2.
                // The engine's own per-character tables, reached exactly as its
                // code does (FUN_00776420 / FUN_00771290 / FUN_007712f0):
                //   o      = the chara-list object
                //   o+0x30 = how many characters, o+0x34 = the current one
                //   o+0xA8[i] : part type -- `FUN_00771290` is `== 1` = GUEST,
                //               so 2/3 = vocal, 0 = no badge
                //   o+0xC0[i] : the number, which the engine builds as
                //               `snprintf("mdl_icon_part_%c%02d", 'v' or 'g', it)`
                // NOTE: the record vector at task+8 is NOT usable here -- the
                // engine only fills it in the frame AFTER the build, so at play
                // time it is still empty.
                int ptype = -1, pnum = -1, idx = -1, cnt = 0;
                if (IsAppPtr (s_charaTask)) {
                    u64 o = *(u64 *) (s_charaTask + 0x60);
                    if (!IsAppPtr (o)) o = 0;
                    u64 v = (u64) GetCharaSlots ();
                    if (!IsAppPtr (v)) v = 0;
                    cnt = o ? *(i32 *) (o + 0x30) : 0;
                    idx = (s_charaSlot == 0) ? (v ? *(i32 *) (v + 0x700) : -1)
                        : (s_charaSlot == 2) ? (v ? *(i32 *) (v + 0x704) : -1)
                                             : (o ? *(i32 *) (o + 0x34) : -1);
                    if (o != 0 && idx >= 0 && idx < 6) {
                        ptype = *(const i32 *) (o + 0xA8 + (u64) idx * 4);
                        pnum  = *(const i32 *) (o + 0xC0 + (u64) idx * 4);
                    }
                    static int dumped = 0;
                    if (!dumped && o != 0 && k == 0) {
                        dumped = 1;
                        /* WriteLog ("[CHCT] v1=%d cur=%d v2=%d cnt=%d\n",
                                  v ? *(i32 *) (v + 0x700) : -99,
                                  o ? *(i32 *) (o + 0x34) : -99,
                                  v ? *(i32 *) (v + 0x704) : -99, cnt) */;
                        for (int i = 0; i < 6; i++)
                            /* WriteLog ("[CHCT]  c%d type=%d num=%d\n", i,
                                      *(const i32 *) (o + 0xA8 + (u64) i * 4),
                                      *(const i32 *) (o + 0xC0 + (u64) i * 4)) */;
                    }
                    // The vocalist drum: `v1/cur/v2` walk the six characters, so
                    // logging every time the window moves also proves the plays
                    // re-fire while scrolling (the layer names can only be set when
                    // a play comes through here).
                    {
                        static int lv1 = -99, lcu = -99, lv2 = -99;
                        int v1 = v ? *(i32 *) (v + 0x700) : -1;
                        int v2 = v ? *(i32 *) (v + 0x704) : -1;
                        int cu = o ? *(i32 *) (o + 0x34) : -1;
                        if (v1 != lv1 || cu != lcu || v2 != lv2) {
                            lv1 = v1; lcu = cu; lv2 = v2;
                            /* WriteLog ("[CHCW] drum v1=%d cur=%d v2=%d\n", v1, cu, v2) */;
                        }
                    }
                }
                const bool slotUsed = (idx >= 0 && idx < cnt);
                if (!slotUsed) {
                    // The slot holds no character: point the layer at a name no
                    // pack carries, so the play fails and nothing is created --
                    // no ghost and no invented number.
                    *(const char **)((u8 *) args + 8) = "chara_part_none";
                } else {
                    *(f32 *)((u8 *)args + 0x74) = x;
                    *(f32 *)((u8 *)args + 0x78) = y - 32.0f;   // badge text sits below the anchor
                    // Priority: the badges have to sit ABOVE their card (8) or the
                    // plate draws over the text -- that was the "text under the
                    // plate" flicker. It must also be DIFFERENT per slot: the engine
                    // keys its layer table on name+priority, so two slots asking for
                    // the same name (`chara_num_01` for two characters numbered 1)
                    // collapsed into ONE layer, which is why a number went missing
                    // and the drum replayed into the same id twice.
                    *(i32 *)((u8 *)args + 0x6C) = (hasPart ? 10 : 11) + s_charaSlot;
                    if (k == 0) {
                        // type 1 = guest, 2/3 = vocal, 0 = the engine itself
                        // draws no part layer (FUN_00776a00: `cbz w8`).
                        *(const char **)((u8 *) args + 8) =
                            (ptype == 1) ? "chara_part_guest"
                                         : (ptype == 0) ? "chara_part_none"
                                                        : "chara_part_vocal";
                    } else if (k == 1) {
                        static char nb[3][16];
                        if (pnum > 0 && pnum < 100) {
                            snprintf (nb[s_charaSlot], sizeof nb[0],
                                      "chara_num_%02d", pnum);
                            *(const char **)((u8 *) args + 8) = nb[s_charaSlot];
                        } else {
                            // No number for this character -- `chara_num_01`
                            // would print a "1" on every one of them.
                            *(const char **)((u8 *) args + 8) = "chara_num_none";
                        }
                    } else if (k == 2) {
                        // Hair info: only for a character that has one. The
                        // Switch record's flag lives in the vector the engine
                        // fills after the build, so gate it at display time
                        // (CustomizeUpdate) instead; here it just gets the real
                        // name so it CAN appear.
                        *(const char **)((u8 *) args + 8) = "chara_hair_info_etc";
                    } else if (k == 3) {
                        *(const char **)((u8 *) args + 8) =
                            (ptype == 3) ? "chara_cos_main" : "chara_cos_sub";
                    }
                    /* WriteLog ("[CPP] %s slot=%d k=%d idx=%d type=%d num=%d pos=(%.0f,%.0f)\n",
                              nm, s_charaSlot, k, idx, ptype, pnum, x, y) */;
                }
            }
        }

        // Button Config exit confirm. Device log (this hook, prio 17):
        //   Restore: sub_menu_01, sub_menu_02 -> 0 ; sub_base_bg02 prio=16 -> live
        //   Back   : sub_menu_03, sub_menu_02 -> 0 ; sub_base_bg03 prio=16 -> live
        //
        // AET dump (aet_ps4_custom.bin) sprite->comp truth:
        //   sub_base_bg02 (COMP234) = bare panel, NO text
        //   sub_base_bg03 (COMP239) = ps4_custom_txt_11 (the RESTORE question) + panel
        //   config_cancel_yesno (COMP298) = ps4_custom_config_cancel_txt_bg
        //                                   (the BACK question) + panel
        //   config_cancel_yes/no (+_sel) = the YES/NO button comps
        // So the game plays the RESTORE-text window on Back and a bare panel on
        // Restore. Rename at args+8 BEFORE Orig (same trick as chara_*):
        //   window  : sub_base_bg02 -> sub_base_bg03 (Restore, the txt_11 question)
        //             sub_base_bg03 -> config_cancel_yesno (Back question)
        //   buttons : sub_menu_02 -> config_cancel_yes ; sub_menu_01/03 -> config_cancel_no
        if (scene == 0x4FB && args != nullptr &&
            strcmp (s_curFooterName, "config02_footer") == 0 && nlen > 0) {
            if (strncmp (nm, "sub_menu_0", 10) == 0) {
                // MEGA39's popup-open signal (sub_menu_01/02 Restore,
                // sub_menu_03/02 Back). No PS4 pack ships these names; the
                // row-list handler replays them on every press. Arm our dialog
                // and swallow the game's own play.
                if (!s_dlgOn) s_dlgArm = true;
                *(const char **)((u8 *) args + 8) = "";
            } else if (s_dlgArm &&
                       (strcmp (nm, "sub_base_bg02") == 0 ||
                        strcmp (nm, "sub_base_bg03") == 0)) {
                // The popup's window. NOT played by the game: bg02 is a bare
                // panel (no text), bg03 carries the RESTORE question but the
                // game wants it for Back. Suppress it and let the update tick
                // draw the correct one.
                s_dlgRow = (strcmp (nm, "sub_base_bg03") == 0) ? 2 : 0;
                s_dlgArm = false;
                s_dlgOn  = true;
                s_dlgSel = 0;
                s_dlgAge = 0;
                *(const char **)((u8 *) args + 8) = "";
            }
        }

        // The play this hook wraps (0x21f930) calls CreateLayer (0x1df940)
        // without any "is the scene loaded?" check, and CreateLayer ABORTS the
        // process when FindSceneEntry answered with its default entry (packed
        // id at +0x18 == 0).  AetPlayGuardHook covers the sibling entry at
        // 0x21f790, but nothing on THIS path passes through it -- so a play the
        // mod pack cannot satisfy killed the game here.  Fail it instead.
        {
            const uint64_t base = exl::util::GetMainModuleInfo ().m_Total.m_Start;
            const uint64_t mgr  = *reinterpret_cast<const uint64_t *> (base + 0xCDF520);
            const u32 sceneNow  = (args != nullptr) ? *(const u32 *) args : 0;
            auto FindSceneEntryAet =
                reinterpret_cast<int32_t * (*) (uint64_t, int32_t)> (base + 0x001e26c0);
            int32_t *e = (mgr != 0) ? FindSceneEntryAet (mgr, (int32_t) sceneNow) : nullptr;
            const uint32_t packed = (e != nullptr) ? *reinterpret_cast<const uint32_t *> (
                                                     reinterpret_cast<const uint8_t *> (e) + 0x18) : 0;
            // Do NOT fail the customize/SFX scene: all its plates
            // (choice_list_*, sound_plate*, sound_type_* and the engine's own
            // `custom_sound_se_list` row comp) are played through this very
            // hook, and the guard was cancelling them -> no plates, the screen
            // never advances -> softlock. Only the OTHER scenes need the abort
            // protection.
            //
            // The engine's own custom-screen plays do NOT carry the plain
            // 0x4FB: they push the PACKED scene word 0x45Fxxxx (the fmt the
            // `custom_sound_se_list` branch below matches with
            // `*(u32*)args >> 16 == 0x45F`). FindSceneEntry does not know that
            // form, so it answered "missing" (packed 0) and every one of those
            // plays was failed -- that is what emptied the SFX screen and left
            // it unable to advance. Treat the packed form as the same scene.
            const bool customScene =
                (sceneNow == 0x4FB) || ((sceneNow >> 16) == 0x45Fu);
            if (!customScene && (e == nullptr || packed == 0)) {
                PvAetPlayPost (args, 0);
                return 0;
            }
        }

        u32 r = Orig (args, id);
        // Game/Control list rows: remember the live play of this visit (the fade
        // in the tick drives their opacity, so the plates light up with our
        // sprites no matter how the engine re-played them).
        if (r != 0 && args != nullptr && !s_cfgSelfPlay && s_cfgCaptureOn) {
            const char *pnm = *(const char **)((u8 *)args + 8);
            if (pnm != nullptr && strncmp (pnm, "main_base_", 10) == 0 &&
                pnm[10] >= '0' && pnm[10] <= '9' && pnm[11] >= '0' && pnm[11] <= '9' &&
                // Plain plates ONLY: the `_sel` cursor layer is OURS (played at
                // prio 13 by the row-pass cursor code), and capturing it would
                // overwrite the row's plain id with the highlight layer.
                pnm[12] == 0 &&
                // This hook (0x21f930) sees the INLINE plays, whose scene word is
                // the plain 0x4FB -- the packed 0x45F0000 form only exists in the
                // core hook. Gating on the packed form here meant this capture
                // NEVER ran (device log f=239: ids=0, nm=(null)), which is why
                // every revisit's self-replay loop skipped every row.
                ((*(u32 *)args >> 16) == 0x45Fu || *(u32 *)args == 0x4FBu)) {
                // The play still carries the NSW name (the rename table runs in
                // the CORE hook, not on this args copy): main_base_18/19/04..07.
                // Storing those meant rows 3/8 were never captured (slots 17/18
                // were out of range) and the replays of 04..07 were renamed a
                // second time (04 -> 05 ...), restarting the WRONG plates. Map to
                // the PS4 name here and key everything on it.
                // Store the RAW name: the core hook (0x1df940) renames it to the
                // PS4 layer on the way (18->03, 19->04, 04->05 ...) and that is
                // also the name the engine uses. Storing the POST-rename name
                // made our replays run through that same table a second time
                // (04 -> 05 ...) so every replay loaded the NEXT row's plate, and
                // main_base_08 hit the "past the PS4 list" drop -> replace
                // returned 0 (8th row never animated on a revisit).
                static const char *const kRawNm[8] = {
                    "main_base_01", "main_base_02", "main_base_18", "main_base_19",
                    "main_base_04", "main_base_05", "main_base_06", "main_base_07",
                };
                const i32 raw = (pnm[10] - '0') * 10 + (pnm[11] - '0');
                // DISPLAY index per raw NSW row (kOrder): 01,02,18,19,04,05,06,07.
                // Raw 04..07 sit at display 4..7 (their index EQUALS the row
                // number); the old raw-1 mapping shifted everything below row 4
                // by one and left slot 7 never captured -- that is what made the
                // 8th plate vanish.
                i32 slot = -1;
                if      (raw == 18) slot = 2;
                else if (raw == 19) slot = 3;
                else if (raw >= 4 && raw <= 7) slot = raw;
                else if (raw == 1) slot = 0;
                else if (raw == 2) slot = 1;
                if (slot >= 0 && slot < 8) {
                    s_cfgListPlId[slot]   = (i32)r;
                    s_cfgListPlNm[slot]   = kRawNm[slot];  // raw literal
                    s_cfgListPlPrio[slot] = (i32)prio;
                    s_cfgPlGen++;
                    s_cfgLastPlFrm = s_frm;
                    static int ncap = 0;
                    if (ncap < 16) { ncap++;
                        /* WriteLog ("[PLE] capture raw %s -> slot %d r=%u prio=%d\n",
                                  pnm, slot, r, prio) */; }
                }
            }
        }
        // Button Config: remember the composites' live ids (the [ROWR] probe
        // only logged prio 10/11, so these plays were invisible in the log),
        // and print every config-family play with its result. The [BCF] block
        // in CustomizeUpdate re-shows what the screen stopped.
        if (scene == 0x4FB && nlen > 0) {
            if (r != 0) {
                if      (strcmp (nm, "ctrl_02") == 0)            s_cfgCtrl02Id     = (i32)r;
                else if (strcmp (nm, "config_ctrl") == 0)        s_cfgConfigCtrlId = (i32)r;
                else if (strcmp (nm, "config_ctrl_cursor") == 0) s_cfgCursorId     = (i32)r;
                else if (strcmp (nm, "config_list") == 0)        s_cfgListId       = (i32)r;
            }
            if (strncmp (nm, "config", 6) == 0 || strcmp (nm, "ctrl_02") == 0 ||
                strncmp (nm, "custom_cnt", 10) == 0 || strncmp (nm, "sub_menu", 8) == 0) {
                static int ncfg = 0;
                if (ncfg < 160) {
                    ncfg++;
                    /* WriteLog ("[CFGP] %s prio=%d act=%s -> %u\n", nm, prio, act, r) */;
                }
            }
        }
        // Broad AET-play log for the Button Config screen: print EVERY layer the
        // game plays here (name + priority + result), so we can see exactly
        // which layer(s) build the exit-confirm window. Bounded.
        if (scene == 0x4FB && nlen > 0 &&
            strcmp (s_curFooterName, "config02_footer") == 0) {
            static int naet = 0;
            if (naet < 400) { naet++; /* WriteLog ("[AETP] %s prio=%d -> %u\n", nm, prio, r) */; }
        }
        if (nlen > 0 && r != 0 && scene == 0x4FB && strcmp (nm, "sound_list_loop") == 0)
            s_sndListId = (i32)r;
        // Diagnostic: remember the first chara_vocal layer so the display tick
        // can ask the engine whether it is alive (AetGetFrame/Ended).
        // `!s_charaSelfPlay`: our OWN badge plays reuse the pack names, and
        // `chara_num_01` matched here -- so our number layer was captured as an
        // "engine layer" and then hidden by the tick. That is what made a single
        // digit vanish (whichever slot our play happened to land on).
        if (scene == 0x4FB && r != 0 && s_charaSlot >= 0 && !s_charaSelfPlay) {
            int k = -1;
            if (strcmp (nm, "chara_vocal") == 0 ||
                strcmp (nm, "chara_guest_01") == 0) k = 0;   // slot already advanced above
            else if (strcmp (nm, "chara_num_01") == 0) k = 1;
            else if (strcmp (nm, "chara_hair_info") == 0) k = 2;
            else if (strcmp (nm, "chara_cos_main") == 0 ||
                     strcmp (nm, "chara_cos_sub")  == 0) k = 3;
            if (k >= 0) {
                s_charaIds[s_charaSlot][k] = (i32) r;
                if (k == 0 && s_charaDbgId == 0) s_charaDbgId = (i32) r;
            }
        }
        if (scene == 0x4FB && r != 0 && strcmp (nm, "chara_part_pos") == 0)
            s_charaCardId = (i32) r;

        // Identity capture for the info panels (uncapped: this screen plays a
        // handful of these, and the id is what the live-layer dump needs).
        if (nlen > 0) {
            for (int i = 0; i < 4; i++)
                if (strcmp (nm, kProbeInfoNames[i]) == 0 && r != 0) s_probeInfoIds[i] = (i32)r;
            if (strncmp (nm, "info_", 5) == 0) {
                static int nii = 0;
                if (nii < 80) {
                    nii++;
                    /* WriteLog ("[INFO] play %s scene=%X prio=%d -> %u\n", nm, scene, prio, r) */;
                }
            }
        }

        if (s_sndLive && scene == 0x4FB) {
            static int sn = 0;
            if (sn < 220) {
                sn++;
                /* WriteLog ("[SNDP] %s prio=%d %s idx=%d -> %u\n",
                          nlen ? nm : "?", prio, act,
                          args ? *(i32 *)((u8 *)args + 0x64) : -1, r) */;
            }
        }
        if (s_sndLive && scene == 0x4FB) {
            static int sn = 0;
            if (sn < 220) {
                sn++;
                /* WriteLog ("[SNDP] %s prio=%d %s idx=%d -> %u\n",
                          nlen ? nm : "?", prio, act,
                          args ? *(i32 *)((u8 *)args + 0x64) : -1, r) */;
            }
        }
        if (interesting) {
            static int n = 0;
            if (n < 90) {
                n++;
                if (nlen == 0) /* WriteLog ("[CUSTP] scene=%X prio=%d %s name=%p -> %u\n", scene, prio, act, (void *)namePtr, r) */;
                else           /* WriteLog ("[CUSTP] scene=%X prio=%d %s name=%s -> %u\n", scene, prio, act, nm, r) */;
            }
        }

        // Plate state: remember the live id per row and once dump the marker
        // pair each play actually got. This is the eboot's FUN_00146880 action
        // switch made visible: 1 = st_in..ed_in (idle), 3 = st_lp..ed_lp (loop).
        if (scene == 0x4FB && nlen > 10 && strncmp (nm, "menu_plate", 10) == 0) {
            for (int i = 0; i < 6; i++)
                if (strcmp (nm, kPlateNames[i]) == 0) s_plateIds[i] = (i32)r;
            static int pn = 0;
            if (pn < 18) {
                pn++;
                /* WriteLog ("[CUST] plate %s act=%s start='%s' end='%s' idx=%d -> %u\n",
                          nm, act,
                          args ? SsData (*(u64 *)((u8 *)args + 0x10)) : "?",
                          args ? SsData (*(u64 *)((u8 *)args + 0x28)) : "?",
                          args ? *(i32 *)((u8 *)args + 0x64) : -1, r) */;
            }
        }
        PvAetPlayPost (args, (int) r);
        return r;
    }
};

// Sprite-draw probe. Second candidate for the right-side panel: the PS4-era
// config page (0x743a58 and friends) draws its rows as SPRITES whose ids come
// from a code-side map, and the whole page is reachable from the settings
// task's states. If the panel is sprite art, these lines name the ids and the
// rect they are drawn into. Only while a sub-screen pass has run in the last
// few frames, and hard-capped.
// NOTE: this hook runs on the RENDER thread, so it must never WriteLog (the
// multithreaded WriteLog trap) -- it only records unique sprite ids into a
// small ring; CustomizeUpdate (update thread) prints them.
static volatile u32 s_sprRing[96];
static volatile u32 s_sprRingW[96], s_sprRingH[96];
static volatile u32 s_sprRingX[96];   // float bits of the draw position
static volatile u32 s_sprRingY[96];
static volatile u32 s_sprRingP[96];   // priority the id first drew at
static volatile u32 s_sprRingS[96];   // float bits of scale.x at first sight
static std::atomic<int> s_sprRingN{0};
// Invalid-id draws (0 / 0xFFFFFFFF): the missing-texture "DUMMY" placeholder is
// drawn for these, so record the first few with their priority/scale too.
static volatile u32 s_badId[8], s_badP[8], s_badS[8];
static std::atomic<int> s_badN{0};
// Big-draw probe: the module preview's RANDOM placeholder paints a huge sprite.
// Render thread only records (id/rect/scale); the update thread prints it.
static volatile u32 s_bigId[16], s_bigX[16], s_bigY[16], s_bigW[16], s_bigH[16], s_bigSc[16];
static std::atomic<int> s_bigN{0};

static char sRndSetName[] = "SPR_NSWGAM_CUSTOM";   // 17 chars, set 4098 (RND_* art)
static volatile u32 s_setRing[32];
static std::atomic<int> s_setN{0};

HOOK_DEFINE_TRAMPOLINE(GetSprSetIdHook) {
    static u64 Callback(u64 db, u64 nameView) {
        const char *s = *(const char **) nameView;
        const char *e = *(const char **) (nameView + 8);
        i32 mod = 0;
        bool rnd = false;
        if (s != nullptr && e > s && (e - s) >= 13 &&
            memcmp (s, "SPR_SEL_MD", 10) == 0 && s[10] == '-' &&
            s[11] >= '0' && s[11] <= '9' && s[12] >= '0' && s[12] <= '9') {
            mod = -((s[11] - '0') * 10 + (s[12] - '0'));
            rnd = (mod <= -2 && mod >= -12);
        }
        u64 r = Orig (db, nameView);
        if (rnd) {
            struct { const char *b; const char *e; } view = { sRndSetName, sRndSetName + 17 };
            u64 r2 = Orig (db, (u64) &view);
            if (r2 != 0) r = r2;
            int n = s_setN.load(std::memory_order_relaxed);
            if (r != 0 && n < 32) {
                s_setRing[n] = ((u32) mod << 16) | (u32) (*(const u32 *) r & 0xFFFFu);
                s_setN.store(n + 1, std::memory_order_release);
            }
        }
        return r;
    }
};

HOOK_DEFINE_TRAMPOLINE (SprDrawProbeHook) {
    static SprArgs *Callback (SprArgs *args) {
        // The help-window arrows are our sprites (0x1C3F7 = the L-arrow, 0xBEA8
        // = the M-arrow drawn for both sides of the M/S windows) and the
        // args-path size does not stick for them; force the size on the copy
        // the renderer actually consumes. M/S windows use 26x44 (20x32 read
        // almost invisible), the L window keeps the authored size.
        // The game's dialog display draws the page sprite from the dialog's
        // (never-cleared) page vector plus two static page/title tables, all at
        // prio 0x19 attr 0x400000 -- that is how the previous window's content
        // ended up painted inside the small message windows. Our port draws the
        // real content at prio 0x17; blank the game's copies.
        // TEMP DIAGNOSTIC: only what the GAME's dialog display pass draws
        // (the port's own draws are prio 0x17/0x1A and are known).
        if (args != nullptr && g_dlgDisplayBusy) {
            static int dlgSprN = 0;
            if (dlgSprN < 60) {
                dlgSprN++;
                /* WriteLog ("[DLGX] gspr id=%X attr=%X prio=%X t=%.0f,%.0f sc=%.2f\n",
                          (u32) args->id, (u32) args->attr, (u32) args->priority,
                          args->trans.x, args->trans.y, args->scale.x) */;
            }
        }
        if (args != nullptr && args->priority == 0x19 && args->attr == 0x400000 &&
            genericDialog::IsUp () && genericDialog::IsDialogArtId ((u32) args->id)) {
            args->color[3] = 0;
            static u32 lgSupp = 0;
            if (lgSupp != (u32) args->id) {
                lgSupp = (u32) args->id;
                /* WriteLog ("[DLG] suppressed game content spr %X\n", lgSupp) */;
            }
        }
        if (args != nullptr && ((u32) args->id == 0xBEA8u || (u32) args->id == 0x1C3F7u)) {
            if (g_helpArrowsSmall) {
                // The M/S arrows draw on the anchor MATRIX, where sprite_size is
                // ignored -- the engine sizes them as native x matrix scale (the
                // authored matrix gives 18x36, a touch small). Scale the basis
                // instead (positive factor: the RIGHT arrow's mirror lives in
                // the basis signs) and nudge 5px down.
                const float k = 1.2f;
                args->mat.x.x *= k; args->mat.x.y *= k; args->mat.x.z *= k;
                args->mat.y.x *= k; args->mat.y.y *= k; args->mat.y.z *= k;
                args->mat.y.w += 5.0f;
            }
        }
        // THE DRAW. This is the copy the renderer consumes -- our writes into
        // the block earlier in the frame were visible in the log yet never
        // changed the icon size, so the size is applied here instead.
        // Ring rows sit at the ladder values (5..14 for the non-cursor rows,
        // 15 for the cursor one); the engine hands them all scale 1.00.
        // No logging here on purpose: this runs on the render thread.
        bool isRing = false;
        int ringSlot = -1;
        if (args != nullptr && s_plateTxtId > 0) {
            for (int i = 0; i < 48; i++)
                if (s_ringIds[i] != 0 && args->id == s_ringIds[i]) { isRing = true; ringSlot = i; break; }
        }
        // The hexagon plate icon next to the character reuses a hair row's
        // sprite ID, so isRing matched it too and the ring scale was applied on
        // top: its own 0.26 ballooned to s_cursorScale*0.75 (~0.75). Ring rows
        // sit at priorities 5..15; the plate icon at 20+. Gate on that range.
        if (args != nullptr && isRing && args->priority >= 5 && args->priority <= 18 &&
            s_cursorScale > 0.01f && s_cursorScale < 8.0f) {
            bool shrink;
            if (ringSlot >= 24) {
                // Hair / item rows: decide by SPRITE ID. The priority test let
                // the stale cursor row (the engine flags TWO rows as cursor on a
                // landing frame) keep the centre size for one frame -- the blink
                // on a right step. The spr-args hook records the LAST flagged
                // id of the frame, which is the row that stays the cursor.
                const bool isCur = (s_curIdFrm == s_frm) && ((u32) args->id == s_curId);
                shrink = !isCur;
            } else {
                shrink = (args->priority >= 5 && args->priority <= 14);
            }
            if (shrink) {
                args->scale.x = s_cursorScale * 0.75f;
                args->scale.y = s_cursorScale * 0.75f;
            }
        }
        if (args != nullptr && s_drwBlk == nullptr && args != s_ringBlock &&
            args->priority >= 5 && args->priority <= 14 &&
            args->scale.x > 0.90f && args->scale.x < 1.10f) {
            s_drwId   = args->id;
            s_drwPrio = args->priority;
            s_drwSc   = FloatToBits (args->scale.x);
            s_drwBlk  = args;
        }
        if (args != nullptr && s_custFooterActive) {
            u32 id = (u32)args->id;
            if (id != 0 && id != 0xFFFFFFFFu) {
                int n = s_sprRingN.load(std::memory_order_relaxed);
                bool dup = false;
                for (int i = 0; i < n; i++) if (s_sprRing[i] == id) { dup = true; break; }
                if (!dup && n < 96) {
                    s_sprRing[n] = id;
                    s_sprRingX[n] = 0; s_sprRingY[n] = 0;   // filled AFTER Orig below
                    s_sprRingP[n] = (u32) (i32) args->priority;
                    s_sprRingS[n] = FloatToBits (args->scale.x);
                    s_sprRingN.store(n + 1, std::memory_order_release);
                }
            } else {
                int b = s_badN.load(std::memory_order_relaxed);
                if (b < 8) {
                    s_badId[b] = id;
                    s_badP[b]  = (u32) (i32) args->priority;
                    s_badS[b]  = FloatToBits (args->scale.x);
                    s_badN.store(b + 1, std::memory_order_release);
                }
            }
            // Current VP digits: the NSW build draws them as sprites 0xD8E7 + digit
            // (the log shows exactly 0xD8E7 and 0xD8EE at the panel, for "70").
            // Those indices do not exist in the loaded PS4 sprite set, so the
            // number draws nothing. The PS4 digit table is 0xB8FA..0xB903
            // (eboot DAT_00854ee0, used by the same info panel), so map it.
            // Only while customize is up; other screens keep their own ids.
            if (id >= 0xD8E7u && id <= 0xD8F0u) {
                args->id = (i32)(0xB8FAu + (id - 0xD8E7u));
            }
            // Settings list / button config VALUE ICONS. The NSW screen draws
            // them with the NSW config art ids (SPR_NSWGAM_CUSTOM_CONFIG_ICON_xx
            // / PLUS_ICONxx), which live in the NSW sprite set this port
            // replaced -- so the engine still submits the draw but it resolves
            // to a texture set that is not loaded and paints nothing (device
            // log [SPRID] 0xD87E..0xD894 at prio 11 = exactly the settings
            // rows' value cells). Their PS4 twins, matched by sprite NAME in
            // spr_db_ns/spr_db_pc (same ids, both families shipped):
            //   ICON_00..09 0xD87C..0xD885 -> 0xBF32..0xBF3B
            //   ICON_10 0xD886 -> 0xBF3C   ICON_11 0xD887 -> 0xBF3D
            //   ICON_12 0xD888 -> 0xC505   ICON_13 0xD889 -> 0xC506
            //   PLUS_ICON02/03/04 0xD892..0xD894 -> 0xC4F9..0xC4FB
            {
                bool cfgIcon = true;
                if (id >= 0xD87Cu && id <= 0xD885u) {
                    args->id = (i32)(0xBF32u + (id - 0xD87Cu));
                } else if (id == 0xD886u) {
                    args->id = 0xBF3C;
                } else if (id == 0xD887u) {
                    args->id = 0xBF3D;
                } else if (id == 0xD888u) {
                    args->id = 0xC505;
                } else if (id == 0xD889u) {
                    args->id = 0xC506;
                } else if (id >= 0xD88Au && id <= 0xD891u) {
                    // ICON_14..21: the second-style copies of the 8 face/arrow
                    // glyphs (device [VGT] shows the value trees use them). PS4
                    // ships only the base ICON_02..09, so map by shape/order.
                    args->id = (i32)(0xBF34u + (id - 0xD88Au));
                } else if (id >= 0xD892u && id <= 0xD894u) {
                    args->id = (i32)(0xC4F9u + (id - 0xD892u));
                } else {
                    cfgIcon = false;
                }
                // The settings rows play their plates at prio 13 (the port's
                // selected-row ladder), and the NSW build submits these icons at
                // prio 11 -- i.e. UNDER the plate, which is why the cells stayed
                // empty even once the ids resolved to the PS4 twins. Lift them
                // above the plates (13) but keep them under the header/footer
                // chrome (14/16) and the on-screen text (17).
                if (cfgIcon) {
                    // The Button Config preview rows read their icons from
                    // saved config bytes (FUN_00743a30 -> FUN_00745be0). The
                    // port corrects those bytes instead of the sprites -- see
                    // NormalizeBtnCfg in mod_ft.cpp -- so this stays a pure
                    // id remap and lift above the plates.
                    args->priority = 15;
                    // Renderer-side record: what id/pos/prio the value glyph is
                    // actually submitted with after the twin remap.
                    int n = s_cfgGN.load(std::memory_order_relaxed);
                    if (n < 32) {
                        s_cfgGType[n] = id;
                        s_cfgGTwin[n] = (u32)args->id;
                        s_cfgGX[n] = args->trans.x;
                        s_cfgGY[n] = args->trans.y;
                        s_cfgGS[n] = args->scale.x;
                        s_cfgGP[n] = (i32)args->priority;
                        s_cfgGN.store(n + 1, std::memory_order_release);
                    }
                }
            }
        }
        SprArgs *ret = Orig (args);
        // SLOT PROBE for the ring backdrops (sprite 0xB896 side / 0xB89E cursor).
        // Position comes from the matrix (the engine fills it during the draw),
        // plus the order they are submitted in this frame -- that is what maps a
        // line to a drum slot.
        if (args != nullptr && s_custFooterActive) {
            const u32 hid = (u32) args->id;
            if (hid == 0xB896u || hid == 0xB89Eu) {
                static i32 hf = -1, hn = 0;
                static int hl = 0;
                if (hf != (i32) s_frm) { hf = (i32) s_frm; hn = 0; }
                const f32 *m = (const f32 *) &args->mat;
                const f32 hx = m[12], hy = m[13];
                if (hl < 60) {
                    hl++;
                    /* WriteLog ("[HSLOT] frm=%d ord=%d id=%X prio=%d pos=%.0f,%.0f sc=%.2f\n",
                              (int) s_frm, hn, hid, (i32) args->priority, hx, hy, args->scale.x) */;
                }
                hn++;
            }
        }
        // The engine fills the position inside the draw, so the block only knows
        // x/y AFTER it. Needed to tell which sprite is the row's name plate.
        if (args != nullptr) {
            const u32 id2 = (u32) args->id;
            const int srN = s_sprRingN.load(std::memory_order_acquire);
            for (int i = 0; i < srN; i++)
                if (s_sprRing[i] == id2) {
                    if (s_sprRingX[i] == 0 && s_sprRingY[i] == 0) {
                        const f32 *m = (const f32 *) &args->mat;
                        s_sprRingX[i] = FloatToBits (m[12]);
                        s_sprRingY[i] = FloatToBits (m[13]);
                        s_sprRingW[i] = FloatToBits (args->sprite_size.x);
                        s_sprRingH[i] = FloatToBits (args->sprite_size.y);
                    }
                    break;
                }
        }
        if (args != nullptr && (args->scale.x > 1.5f || args->scale.y > 1.5f)) {
            int n = s_bigN.load(std::memory_order_relaxed);
            if (n < 16) {
                const f32 *m = (const f32 *) &args->mat;
                s_bigId[n]  = (u32) args->id;
                s_bigX[n]   = FloatToBits (m[12]);
                s_bigY[n]   = FloatToBits (m[13]);
                s_bigW[n]   = FloatToBits (args->sprite_size.x);
                s_bigH[n]   = FloatToBits (args->sprite_size.y);
                s_bigSc[n]  = FloatToBits (args->scale.x);
                s_bigN.store(n + 1, std::memory_order_release);
            }
        }
        return ret;
    }
};

// Called from the update thread: print the ids the render probe collected.
static void DumpSpriteRing () {
    static int dumped = 0;
    int n = s_sprRingN.load(std::memory_order_acquire);
    for (; dumped < n && dumped < 96; dumped++) {
        u32 xb = s_sprRingX[dumped], yb = s_sprRingY[dumped];
        u32 wb = s_sprRingW[dumped], hb = s_sprRingH[dumped];
        (void)xb; (void)yb; (void)wb; (void)hb;
    }
    static int bdd = 0;
    int bnn = s_badN.load(std::memory_order_acquire);
    for (; bdd < bnn && bdd < 8; bdd++) {}
    static int sd = 0;
    int sn = s_setN.load(std::memory_order_acquire);
    for (; sd < sn && sd < 32; sd++) {}
    static int md = 0;
    int mn = s_missN.load(std::memory_order_acquire);
    for (; md < mn && md < 32; md++) {}
    static int rd = 0;
    int rn = s_rndN.load(std::memory_order_acquire);
    for (; rd < rn && rd < 16; rd++) {}
    static int bd = 0;
    int bn = s_bigN.load(std::memory_order_acquire);
    for (; bd < bn && bd < 16; bd++) {
        /* WriteLog ("[BIGD] id=%X pos=%.0f,%.0f tex=%.0fx%.0f sc=%.2f\n",
                  (unsigned)s_bigId[bd],
                  *(float *)&s_bigX[bd], *(float *)&s_bigY[bd],
                  *(float *)&s_bigW[bd], *(float *)&s_bigH[bd],
                  *(float *)&s_bigSc[bd]) */;
    }
}

// =========================================================================
// LEFT TOP-MENU ANCHOR NAME FIX  <- why the category pills never appeared
// =========================================================================
// FUN_007a5fd0 (the placement pass that runs right after FUN_007a5a00) builds
// the anchor key with the string helper 0x58f90:
//
//     FUN_00058f90(dst, "p_top_menu_list%02d_c", i + 1)
//     FUN_0071c9c0(manager, comp, ..., key)      ; layout lookup
//     if (layout) { CreateAetLayerData(args, 0x522, plate[i], prio, act);
//                   FUN_0071c6d0(manager, &id[i], args);   // apply position
//                   FUN_0071c540(manager, &id[i]); }       // show
//
// The PS4 customize set (aet_ps4_custom.bin) has NO p_top_menu_list* layers --
// it has p_menu_list00_c .. p_menu_list06_c. So every lookup returns 0, the
// block is skipped, and the plates stay hidden (FUN_0071c590 -> FUN_0071dc50
// does SetPlay(0)+SetVisible(0) right after the initial play in FUN_007a5a00).
//
// Fix: at each of the seven key-format call sites in the customize selector
// code, swap the literal (vaddr 0xabc3d5) for the pack's own format.
static const char kMenuListAnchorFmt[] = "p_menu_list%02d_c";

// The literals are module-relative: at runtime x0 is base+0xabc3d5, so the
// comparison must add the module load base (the first run compared against the
// bare offset and never matched).
#define ANCHOR_FMT_FIX(NAME) \
HOOK_DEFINE_INLINE (NAME) { \
    static void Callback (exl::hook::InlineCtx *ctx) { \
        u64 lit = exl::util::GetMainModuleInfo ().m_Total.m_Start + 0xabc3d5ull; \
        if (ctx->X[0] == lit) { \
            ctx->X[0] = (u64)kMenuListAnchorFmt; \
            static int n = 0; \
            if (n < 3) { n++; /* WriteLog ("[CUST] anchor fmt fixed #%d\n", n) */; } \
        } \
    } \
};

// Diagnostics for the placement pass and the anchor lookup, to see whether the
// plates reach it and what key it is given.
HOOK_DEFINE_TRAMPOLINE (PlacementPassHook) {
    static void Callback (u64 a0, i32 state, u32 flags, void *a3, u64 a4, u64 a5, u64 a6, u64 a7) {
        s_probeFrame++;   // frame base for the sub-screen probes
        // Watchdog: the sound screen's own passes have not run for a while, so
        // it was left. Nothing of ours may stay on screen then.
        if (s_sndLive && (s_probeFrame - s_probeSubSeen) > 30) SoundStopAll ();
        static int n = 0;
        if (n < 12) {
            n++;
            /* WriteLog ("[CUST] placement pass#%d this=%p state=%d flags=%X sel=%u cur=%u\n",
                      n, (void *)a0, state, flags,
                      *(u32 *)(a0 + 0x28), *(u32 *)(a0 + 0x24)) */;
        }

        // T-shirt row: the engine's top menu has six rows (mdl, hair, item,
        // tshirt, sound, setting -- see the name table the pass indexes), and
        // row 3 is the T-shirt editor, which the PS4 pack has no art for, so it
        // draws nothing. The PS4 game has no such row at all, so keep the
        // cursor off it: the input handler already moved it here, so step one
        // more cell in the same direction. Row 4 stays "button FX" and row 5
        // "game/control config" -- the two rows under the five visible pills.
        {
            static u32 s_lastSel = 0;
            u32 *sel = (u32 *)(a0 + 0x28);
            if (*sel == 3) {
                *sel = (s_lastSel > 3) ? 2 : 4;
                static int m = 0;
                if (m < 6) { m++; /* WriteLog ("[CUST] tshirt row skipped -> sel=%u\n", *sel) */; }
            }
            if (*sel != 3) s_lastSel = *sel;
        }

        Orig (a0, state, flags, a3, a4, a5, a6, a7);
    }
};

static void AnchorRemember (int idx, f32 x);
static bool FixAnchorX (int idx, f32 *x);
static bool RepairFamilyX (int fam, int idx, f32 *x);

HOOK_DEFINE_TRAMPOLINE (AnchorLookupHook) {
    static u64 Callback (u64 mgr, u64 comp, u64 a3, u64 keyPtr) {
        // T-Shirt Editor is ditchable: no menu_plate_tshirt art exists in ANY
        // shipped PS4 AET bin, so slot 4 is always an empty hole while slots
        // 5/6 sit on anchors 5/6. Slide the last two slots up one anchor so the
        // five real pills are contiguous ("ditch it", per the reference check).
        if (keyPtr != 0) {
            const u8 *k = (const u8 *)keyPtr;
            const char *s = (k[0] & 1) ? (const char *)*(u64 *)(k + 16) : (const char *)(k + 1);
            int len = k[0] >> 1;

            // The entry NAME anchor. The NSW build asks for `p_item_name_c` and
            // the PS4 customize set has no such layer -- grepping
            // aet_ps4_custom.bin for it finds nothing, and the only name anchor
            // the pack does ship is `p_choice_name_c`. So every entry-name
            // lookup fails, and that is the hole in the middle of the row:
            //
            //   module list  FUN_00796450: skips the text and carries on;
            //   hairstyle    FUN_0077d8b0: `if (anchor == 0) iVar7 = 1;` then
            //                              `if (iVar7 != 7 && iVar7 != 0) break;`
            //
            // -- the ring loop ABORTS at the selected entry, so everything
            // drawn after it never appears (the module list is the one copy
            // without that break, which is exactly what the screen shows).
            // Redirect the key to the anchor that exists. Same shape as the
            // p_menu_list shift below: a short libc++ string in a static buffer.
            // Probe: the two sub-screens' anchor families. Button FX asks for
            // p_custom_sound_menu%02d_c / p_sound_name_txt_0N_c, the settings
            // screen for p_setting_txt...; none of those exist in the PS4 pack,
            // so each miss is a row that cannot place itself.
            // The sub-screens' anchors exist only in the NSW art, so every row
            // lookup misses and the row has no position to be placed at (it
            // drifts, then the out action fades it). Point them at the PS4
            // pack's own list anchors instead: p_config_list01_c .. 17_c.
            if (s != nullptr && len > 10) {
                const char *alt = nullptr;
                char altbuf[24];
                if (len == 24 && memcmp (s, "p_custom_sound_menu_", 20) == 0 &&
                    s[22] == '_' && s[23] == 'c') {
                    // The button-FX row anchors belong to the SET PLATE the pass
                    // bound at entry (custom_sound_menu_arcade/_mix, which is the
                    // PS4 `sound_custom` comp once the play is renamed). That comp
                    // carries p_sound_set01..04_c at exactly the four tile
                    // positions -- the NSW p_custom_sound_menu_NN_c are its
                    // counterparts. (The old p_config_list mapping pointed at the
                    // settings-list anchors, so the tiles sat in the wrong place.)
                    snprintf (altbuf, sizeof altbuf, "p_sound_set%c%c_c", s[20], s[21]);
                    alt = altbuf;
                } else if (len == 21 && memcmp (s, "p_sound_name_txt_", 17) == 0) {
                    alt = (s[18] == '2') ? "p_config_list02_c" : "p_config_list01_c";
                } else if (len == 16 && memcmp (s, "p_setting_txt_c", 15) == 0) {
                    alt = "p_config_list01_c";
                } else if (len == 20 && memcmp (s, "p_setting_txt_sel_c", 19) == 0) {
                    alt = "p_config_list02_c";
                } else if (len == 18 && memcmp (s, "p_config_menu_", 14) == 0 &&
                           s[14] >= '0' && s[14] <= '9' && s[15] >= '0' && s[15] <= '9' &&
                           s[16] == '_' && s[17] == 'c') {
                    // The Switch settings screen's own row anchors. They are
                    // built into the task at 0x749420 (p_config_menu_01_c ..
                    // p_config_menu_09_c); the PS4 pack ships the very same
                    // ladder as p_config_list01_c .. p_config_list20_c.
                    snprintf (altbuf, sizeof altbuf, "p_config_list%c%c_c", s[14], s[15]);
                    alt = altbuf;
                }
                if (alt != nullptr) {
                    static u8 ab[24] __attribute__((aligned(8)));
                    int an = (int)strlen (alt);
                    ab[0] = (u8)(an << 1);
                    memcpy (ab + 1, alt, an);
                    ab[1 + an] = 0;
                    u64 res = Orig (mgr, comp, a3, (u64)ab);
                    static int na = 0;
                    bool sfxName = (len == 24 && memcmp (s, "p_custom_sound_menu_", 20) == 0);
                    static int ns = 0;
                    if (na < 30 || (sfxName && ns < 12)) {
                        if (sfxName) ns++;
                        na++;
                        /* WriteLog ("[CUST] anchor %.*s -> %s (%s) x=%.0f y=%.0f\n", len, s,
                                  alt, res ? "hit" : "MISS",
                                  res ? *(f32 *)(res + 0x40) : 0.0f,
                                  res ? *(f32 *)(res + 0x44) : 0.0f) */;
                    }
                    return res;
                }
            }
            // p_opt_* is the settings screen's VALUE-side anchor family (the
            // NSW pack ships p_opt_txt_03_c; the PS4 pack does not). Logged
            // here so a MISS is visible: a value whose anchor is missing is a
            // value the game simply never draws.
            if (s != nullptr && len > 3 &&
                (memcmp (s, "p_config", 8) == 0 || memcmp (s, "p_cnt", 5) == 0 ||
                 memcmp (s, "p_opt", 5) == 0)) {
                u64 res = Orig (mgr, comp, a3, keyPtr);
                static int np = 0;
                if (np < 20) {
                    np++;
                    /* WriteLog ("[CUST] anchor %.*s -> %s x=%.0f y=%.0f\n", len, s,
                              res ? "hit" : "MISS",
                              res ? *(f32 *)(res + 0x40) : 0.0f,
                              res ? *(f32 *)(res + 0x44) : 0.0f) */;
                }
                return res;
            }

            if (s != nullptr && len == 13 && memcmp (s, "p_item_name_c", 13) == 0) {
                static u8 buf[24] __attribute__((aligned(8)));
                const char *alt = "p_choice_name_c";
                buf[0] = (u8)(15 << 1);
                memcpy (buf + 1, alt, 15);
                buf[16] = 0;
                u64 res = Orig (mgr, comp, a3, (u64)buf);
                static int n = 0;
                if (n < 8) {
                    n++;
                    /* WriteLog ("[CUST] p_item_name_c -> p_choice_name_c (%s) x=%.0f y=%.0f\n",
                              res ? "hit" : "MISS -> fake", kEntryNameX, kEntryNameY) */;
                }
                return res != 0 ? res : (u64)&s_fakeNameAnchor;
            }

            if (s != nullptr && len == 15 &&
                memcmp (s, "p_menu_list", 11) == 0 && s[13] == '_' && s[14] == 'c') {

                static int n = 0;
                int idx = (s[11] - '0') * 10 + (s[12] - '0');
                int resIdx = idx;
                u64 res;
                if (!(k[0] & 1) && (s[12] == '5' || s[12] == '6')) {
                    static u8 buf[24] __attribute__((aligned(8)));
                    buf[0] = (u8)(len << 1);
                    memcpy (buf + 1, s, 15);
                    buf[1 + 12] = (u8)(s[12] - 1);
                    buf[1 + 15] = 0;
                    resIdx = idx - 1;
                    if (n < 8) { n++; /* WriteLog ("[CUST] anchor shift '%.*s' -> '%.*s'\n", len, s, len, (char *)(buf + 1)) */; }
                    res = Orig (mgr, comp, a3, (u64)buf);
                } else {
                    res = Orig (mgr, comp, a3, keyPtr);
                }
                // Repair the one bogus anchor position (see FixAnchorX).
                if (res != 0) {
                    /* the anchor the pass asked for, and the one it actually
                       resolved to after the T-shirt shift */
                    f32 *px = (f32 *)(res + 0x40);
                    FixAnchorX (resIdx, px);
                    AnchorRemember (idx, *px);
                    if (idx >= 1 && idx <= 5) {
                        static bool seen[8];
                        if (!seen[idx]) {
                            seen[idx] = true;
                            /* WriteLog ("[CUST] anchor %.*s -> x=%.1f y=%.1f\n",
                                      len, s, px[0], px[1]) */;
                        }
                    }
                }
                if (n < 8) {
                    n++;
                    if (res != 0)
                        /* WriteLog ("[CUST] anchor %.*s -> pos=(%.1f,%.1f,%.1f) a=%.2f\n", len, s,
                                  *(f32 *)(res + 0x40), *(f32 *)(res + 0x44), *(f32 *)(res + 0x48),
                                  *(f32 *)(res + 0x60)) */;
                    else
                        /* WriteLog ("[CUST] anchor %.*s -> null\n", len, s) */;
                }
                return res;
            }

            // Accessories (item) and vocalist drum (chara: the engine places
            // those rows itself, DrawMdlPlate 0x793fd0, one p_chara_list%02d_c
            // per row). Both are ladders with the top menu's defect in them:
            // one row reads a value from far down its family, so that pill sits
            // off the diagonal. The item ladder is +15 x per +65 y
            // (01=195, 03=225, 04=240) and row 02 reads 270 -- row 06's x --
            // while the PS4 reference drifts exactly like the ladder, so the odd
            // row is rebuilt from its neighbours here rather than trusted.
            // The two families have different name lengths and that is the whole
            // reason the drum was never repaired: p_item_list%02d_c is 15 chars,
            // p_chara_list%02d_c is 16, so the single `len == 15` test that used
            // to guard both silently rejected every p_chara_list lookup. The
            // accessory ladder got fixed, the drum did not.
            // p_chara_list_part0{A}_{XX}_c : the per-character, per-type badge spot.
            if (s != nullptr && len == 24 && memcmp (s, "p_chara_list_part0", 18) == 0 &&
                s[19] == '_' && s[22] == '_' && s[23] == 'c') {
                const int a2 = s[18] - '0';
                const int xx = (s[20] - '0') * 10 + (s[21] - '0');
                if (a2 >= 1 && a2 <= 2 && xx >= 0 && xx < 10) {
                    u64 res = Orig (mgr, comp, a3, keyPtr);
                    if (res != 0) {
                        s_partX[a2][xx] = *(f32 *) (res + 0x40);
                        s_partY[a2][xx] = *(f32 *) (res + 0x44);
                        static int np = 0;
                        if (np < 20) { np++; /* WriteLog ("[PART] a=%d xx=%d pos=%.0f,%.0f\n", a2, xx, s_partX[a2][xx], s_partY[a2][xx]) */; }
                    }
                    return res;
                }
            }
            if (s != nullptr) {
                int fam = -1, d0 = 0;
                if (len == 15 && s[13] == '_' && s[14] == 'c' &&
                    memcmp (s, "p_item_list", 11) == 0) {
                    fam = 0; d0 = 11;
                } else if (len == 16 && s[14] == '_' && s[15] == 'c' &&
                           memcmp (s, "p_chara_list", 12) == 0) {
                    fam = 1; d0 = 12;
                } else if (len == 17 && memcmp (s, "p_chara_part_", 13) == 0 &&
                           s[15] == '_' && s[16] == 'c') {
                    fam = 2; d0 = 13;          // p_chara_part_0N_c
                } else if (len == 15 && memcmp (s, "p_chara_num", 11) == 0 &&
                           s[13] == '_' && s[14] == 'c') {
                    fam = 3; d0 = 11;          // p_chara_num01_c
                } else if (len == 15 && memcmp (s, "p_choice_name_c", 15) == 0) {
                    fam = 4; d0 = 0;           // the row NAME's own anchor
                }
                if (fam >= 0) {
                    u64 res = Orig (mgr, comp, a3, keyPtr);
                    if (res != 0) {
                        int idx = (s[d0] - '0') * 10 + (s[d0 + 1] - '0');
                        if (idx >= 0 && idx < 12) {
                            f32 *px    = (f32 *)(res + 0x40);
                            f32 before = px[0];
                            bool fixed = RepairFamilyX (fam, idx, px);
                            // Remember the drum rows: the left-list Vocal/Guest
                            // badge is drawn from them (the engine's own builder
                            // never runs on this build).
                            if (fam == 2 && idx >= 1 && idx <= 3) {
                                // The card's own anchor on THIS screen. The module
                                // screen's value is the one our table was calibrated
                                // with, so only the difference is applied.
                                const int sl = idx - 1;
                                s_partAX[sl] = px[0];
                                s_partAY[sl] = px[1];
                                if (!s_partBSet[sl]) {
                                    s_partBX[sl] = px[0];
                                    s_partBY[sl] = px[1];
                                    s_partBSet[sl] = true;
                                }
                            } else if (fam == 4) {
                                s_nameAX = px[0];
                                s_nameAY = px[1];
                                s_nameAW = *(f32 *) (res + 0x58);
                                s_nameAH = *(f32 *) (res + 0x5c);
                                s_nameSet = true;
                            } else if (fam == 3) {
                                s_numAX = px[0];
                                s_numAY = px[1];
                                if (!s_numBSet) { s_numBX = px[0]; s_numBY = px[1]; s_numBSet = true; }
                            }
                            if (fam == 1 && idx >= 0 && idx < 12) {
                                s_drumX[idx] = px[0];
                                s_drumY[idx] = px[1];
                                s_drumSeen = s_frm;   // the drum rows are being drawn now
                                s_drumLatch = true;   // ...and stay "up" until we leave
                            }
                            static int seen[4] = { 0, 0, 0, 0 };   // fam 0..3 (2 = part, 3 = num)
                            if (seen[fam] < 12) {
                                seen[fam]++;
                                /* WriteLog ("[CUST] family%d %.*s x=%.1f y=%.1f%s%.1f\n",
                                          fam, len, s, before, px[1], fixed ? " -> " : "", px[0]) */;
                            }
                        }
                    }
                    return res;
                }
            }
        }
        return Orig (mgr, comp, a3, keyPtr);
    }
};

// --- anchor x repair, no extra engine calls --------------------------------
// The pack's p_menu_listNN_c anchors sit on a diagonal: +20 in x for every +112
// in y (the PS4 reference measures the same slope -- five rows stepping right
// ~15 screenshot px while the row pitch is ~81 px). Index 03 breaks it: it
// reads 391, i.e. index 06's value, while 02 is 311 and 04 is 351 -- which is
// exactly the pill the user sees jump right.
//
// The pass asks for 01,02,03,04,05 in that order, so the row above is already
// in hand when the broken one arrives: remember each x as it comes in and
// rebuild index 03 from index 02 + 20. Deliberately NO extra calls into the
// lookup: re-entering it (an earlier attempt called it for every key, and
// again for a seven-anchor dump) is what crashed/hung the customize screen
// while it was still on its loading screen.
static f32 s_anchorX[8];

static void AnchorRemember (int idx, f32 x) {
    if (idx == 1) { for (int i = 0; i < 8; i++) s_anchorX[i] = 0.0f; }  // new pass
    if (idx >= 0 && idx < 8) s_anchorX[idx] = x;
}

static bool FixAnchorX (int idx, f32 *x) {
    if (idx != 3 || *x == 0.0f || s_anchorX[2] == 0.0f) return false;
    f32 expected = s_anchorX[2] + 20.0f;
    if (expected > *x + 40.0f || expected < *x - 40.0f) {
        /* WriteLog ("[CUST] anchor #3 x %.1f -> %.1f (row 2 = %.1f)\n", *x, expected, s_anchorX[2]) */;
        *x = expected;
        return true;
    }
    return false;
}

// --- the item / chara families ---------------------------------------------
// Same defect as the top menu's index 03, one row per family: the pack stores,
// for that row, the x of the family's LAST entry (item row 02 reads 270, which
// is row 06's x in a +15 ladder; the ladder itself is 195/210/225/240 and the
// PS4 reference screenshot drifts exactly like it). The row's y is correct, so
// only x is rewritten -- in the node the engine just handed back, which is the
// one thing we can do without another call into the lookup.
//
// The pass walks a family in order (01, 02, 03 ...), so when the broken row
// arrives its neighbour above is this pass's and its neighbour below is the
// previous pass's (the values are static). Rebuild from their midpoint when the
// row is off by more than a step -- a margin wide enough to leave a genuinely
// curved or staged layout alone, and it never fires on a healthy family.
static f32 s_famX[2][12];

static bool RepairFamilyX (int fam, int idx, f32 *x) {
    if (fam < 0 || fam > 1 || idx < 1 || idx > 10) return false;

    f32 cur = *x;
    f32 a   = s_famX[fam][idx - 1];
    f32 b   = s_famX[fam][idx + 1];
    s_famX[fam][idx] = cur;
    if (cur == 0.0f || a == 0.0f || b == 0.0f) return false;   // no two-sided context yet

    f32 mid  = 0.5f * (a + b);
    f32 dev  = cur - mid; if (dev  < 0.0f) dev  = -dev;
    f32 step = b   - a;   if (step < 0.0f) step = -step;
    // A row that reads the family's LAST x sits ~5 rows off, i.e. dev ~ 5x the
    // per-row step, so the relative test alone catches it for any ladder steeper
    // than ~5 units. The absolute floor is small on purpose: the drum's fan has
    // narrower steps than the item ladder (15) and must not be filtered out here.
    if (dev <= 15.0f || dev <= 0.75f * step + 15.0f) return false;

    static int logged = 0;
    if (logged < 8) {
        logged++;
        /* WriteLog ("[CUST] family%d row %d x %.1f -> %.1f (neighbours %.1f / %.1f)\n",
                  fam, idx, cur, mid, a, b) */;
    }
    *x = mid;
    s_famX[fam][idx] = mid;
    return true;
}

ANCHOR_FMT_FIX (AnchorFmtFix0)   // 0x7a60b8  FUN_007a5fd0
ANCHOR_FMT_FIX (AnchorFmtFix1)   // 0x7a633c
ANCHOR_FMT_FIX (AnchorFmtFix2)   // 0x7a63c8
ANCHOR_FMT_FIX (AnchorFmtFix3)   // 0x7a645c
ANCHOR_FMT_FIX (AnchorFmtFix4)   // 0x7a64f0
ANCHOR_FMT_FIX (AnchorFmtFix5)   // 0x7a6584
ANCHOR_FMT_FIX (AnchorFmtFix6)   // 0x7a6618

// --- the customize choice window (Wear / Preview) --------------------------
// This screen's layers never pass through CreateAetLayerData: it builds the
// AetLayerArgs block inline on its own frame and hands it straight to this same
// core slot, so the action remap in the funnel (mod_ft.cpp, 0x1db4c0) never sees
// them. That is the whole reason the window behaved unlike every other row on
// the screen. The block is fully populated though, and the action lives in
// fields we can both read and rewrite in place -- measured out of the creator
// (0x1db4c0), which writes exactly these:
//
//     start marker  args+0x10   (libc++ std::string, SSO)
//     end   marker  args+0x28
//     flags         args+0x60
//     scene         args+0x00   (name pointer at +0x08)
//
//     case 1  st_in /ed_in     flags 0x20000
//     case 2  st_in + loop     flags 0x430000
//     case 3  st_lp /ed_lp     flags 0x30000
//     case 4  st_out/ed_out    flags 0x20000
//     case 5  st_sp /ed_sp     flags 0x20000
//     case 7  ed_in /st_in     flags 0x2
//
// Note that flags alone cannot tell these apart: 1, 4 and 5 all end up 0x20000.
// Only the marker strings differ, which is why the funnel's action swap (which
// works on the action argument) is not enough here and this has to read them.
//
// The PS4 builder FUN_0067e830 gives every NON-cursor entry action 4 (out) and
// reserves the lit actions for the cursor (3 when idle, 5 while the window
// opens). The NSW build instead hands the non-cursor the *in* segment, which is
// the same defect the left lists had: st_in..ed_in ends held on the lit pose, so
// both buttons of the window sat there looking selected. Rewrite those to the out
// segment. All marker strings are short, so the rewrite is pure SSO and never
// allocates or frees -- the args belong to the caller and are dead after this
// call.
static bool AetStrIs (const u8 *f, const char *txt) {
    const char *s = (f[0] & 1) ? (const char *)*(const u64 *)(f + 0x10) : (const char *)(f + 1);
    int len = f[0] >> 1;
    if (s == nullptr || len != (int)strlen (txt)) return false;
    return memcmp (s, txt, len) == 0;
}

static void AetStrSet (u8 *f, const char *txt) {
    size_t n = strlen (txt);
    if (n > 22) n = 22;                    // SSO holds 23 bytes; every marker is far shorter
    memset (f, 0, 24);
    f[0] = (u8)(n << 1);                   // short string: size in the high bits
    memcpy (f + 1, txt, n);
}

static void AetStrText (const u8 *f, char *out, int cap) {
    out[0] = 0;
    int len = f[0] >> 1;
    const char *s;
    if (f[0] & 1) {
        u64 p = *(const u64 *)(f + 0x10);
        if (p < 0x1000000ull || p >= 0x8000000000ull) { snprintf (out, cap, "(long?)"); return; }
        s = (const char *)p;
    } else {
        s = (const char *)(f + 1);
    }
    if (len < 0 || len > cap - 1) len = cap - 1;
    memcpy (out, s, len);
    out[len] = 0;
    for (int i = 0; i < len; i++)
        if ((u8)out[i] < 0x20 || (u8)out[i] > 0x7E) out[i] = '.';
}

// Probe hook on the AET *core* play (0x1df940(mgr, args, packedId)). Every
// layer play converges here no matter which entry point built the args --
// including the screens that hand an inline arg block straight to the
// AET-manager vtable slot (`ldr x8,[x0]; ldr x8,[x8,#0x20]; blr x8`), which is
// the path the top-menu list uses and which PlayAetProbeHook (0x21f930) never
// sees. Filtered to the list-family names so the log stays readable.
static i32 s_subPanelId = 0, s_subArtId = 0, s_subKind = 0;
static void StopSubPanel () {
    if (s_subPanelId) { i32 v = s_subPanelId; aet::Stop (&v); s_subPanelId = 0; }
    if (s_subArtId)   { i32 v = s_subArtId;   aet::Stop (&v); s_subArtId = 0; }
    s_subKind = 0; s_cfgSubOpen = false; s_cfgSubKind = 0; g_cfgSubKind = 0;
}

HOOK_DEFINE_TRAMPOLINE (AetCoreProbeHook) {
    static u32 Callback (void *mgr, void *args, u32 packed) {
        if (!args) return Orig (mgr, args, packed);
        u64 namePtr = *(u64 *)((u8 *)args + 8);
        char nm[40];
        int nlen = 0;
        if (namePtr >= 0x1000000ull && namePtr < 0x8000000000ull) {
            const char *p = (const char *)namePtr;
            for (; nlen < 32; nlen++) {
                char c = p[nlen];
                if (c == 0) break;
                if (c < 0x20 || c > 0x7E) { nlen = 0; break; }
                nm[nlen] = c;
            }
        }
        nm[nlen] = 0;

        static u32 total = 0;
        total++;
        i32 prio  = *(i32 *)((u8 *)args + 0x6C);
        i32 flags = *(i32 *)((u8 *)args + 0x60);

        // PS4 customize logo. The NSW screen plays its own "39s_logo" in the
        // same adv scene (0x4F9) slot and the PS4 adv pack has no such layer
        // (device log: 39s_logo -> 0). The PS4 logo is the logo_all composition
        // -- the eboot's logo task plays it with st_lp..ed_lp (FUN_0006e520).
        if (nlen > 0 && args != nullptr && (*(u32 *)args & 0xFFFFu) == 0x4F9u &&
            strcmp (nm, "39s_logo") == 0) {
            *(const char **)((u8 *)args + 8) = "logo_all";
            u8 *sf = (u8 *)args + 0x10;
            u8 *ef = (u8 *)args + 0x28;
            memset (sf, 0, 24); sf[0] = (u8) (5 << 1); memcpy (sf + 1, "st_lp", 5);
            memset (ef, 0, 24); ef[0] = (u8) (5 << 1); memcpy (ef + 1, "ed_lp", 5);
            *(u32 *)((u8 *)args + 0x60) |= 0x30000;
            static int nlogo = 0;
            if (nlogo < 4) { nlogo++; /* WriteLog ("[CUST] logo 39s_logo -> logo_all (scene 4F9)\n") */; }
        }

        // `mode_select` is NOT suppressed. It was dropped here for a build and
        // that broke the MAIN MENU: the main menu's MIX/ARCADE screen builds a
        // layer of exactly this name too (FUN_007c05d0: `mode_select` +
        // `menu_plate_arcade` + `menu_plate_mix`, scene 0x524, cursor at +0x574),
        // and a play that returns 0 there leaves the screen waiting on a layer
        // that never exists. The customize screen's own `mode_select` element
        // draws nothing anyway (no PS4 pack ships the layer), so there is
        // nothing to gain by touching it. If it ever needs to go, it has to be
        // scoped to the customize scene AND its layer id left valid.

        // Screens that hand-build their play blocks (the button-FX screen: row
        // plates custom_sound_menu_01..04, the SE list custom_sound_se_list,
        // and the sound_menu_bg_* backdrop) push them straight at the AET
        // manager's vtable slot. They never pass CreateAetLayerData, so the
        // rename table in mod_ft.cpp -- which runs in that funnel -- never saw
        // them and the engine got NSW-only names that no PS4 pack carries.
        // That is the concrete reason the SFX screen stayed empty.
        // AetLayerArgs holds the layer name as a plain `const char *` at +8
        // (CreateAetLayerData stores it there), so the fix is a pointer swap to
        // the mapped literal -- no string layout is touched.
        // Settings sub-screens (Extended Slide Control = sub_base_01/02,
        // Multi-Press Assist = sub_base_03/04). The screen only plays its
        // panel (sub_base_bg*) when CLOSING -- so the pink backdrop and the
        // explanation art are missing while the sub-screen is up. Play them
        // ourselves on entry: bg01 + the txt02 panel for Extended, bg02 + the
        // txt panel for Multi-Press, at prio 14/15 (under the plates at 16/18).
        {
            const bool isSubPlate = (nlen > 0 &&
                                     (*(u32 *)args >> 16) == 0x45Fu);
            if (g_cfgSubClose) {
                g_cfgSubClose = false;
                if (s_subPanelId) { i32 v = s_subPanelId; aet::Stop (&v); s_subPanelId = 0; }
                if (s_subArtId)   { i32 v = s_subArtId;   aet::Stop (&v); s_subArtId = 0; }
                s_subKind = 0; s_cfgSubOpen = false;
            }
            if (isSubPlate && prio == 16 &&
                (strcmp (nm, "sub_base_01") == 0 || strcmp (nm, "sub_base_02") == 0) &&
                s_subKind != 1) {
                if (s_subPanelId) { i32 v = s_subPanelId; aet::Stop (&v); s_subPanelId = 0; }
                if (s_subArtId)   { i32 v = s_subArtId;   aet::Stop (&v); s_subArtId = 0; }
                s_subPanelId = aet::PlayLayer (0x4FB, 14, "sub_base_bg01", 2);
                s_subArtId   = aet::PlayLayer (0x4FB, 15, "sub_base_bg01_txt02", 2);
                s_subKind = 1; s_cfgSubOpen = true; s_cfgSubKind = 1; g_cfgSubKind = 1; s_cfgSubFade = 0;
                /* WriteLog ("[SUBS] extended panel=%d art=%d\n", (int)s_subPanelId, (int)s_subArtId) */;
            } else if (isSubPlate && prio == 16 &&
                       (strcmp (nm, "sub_base_03") == 0 || strcmp (nm, "sub_base_04") == 0) &&
                       s_subKind != 2) {
                if (s_subPanelId) { i32 v = s_subPanelId; aet::Stop (&v); s_subPanelId = 0; }
                if (s_subArtId)   { i32 v = s_subArtId;   aet::Stop (&v); s_subArtId = 0; }
                s_subPanelId = aet::PlayLayer (0x4FB, 14, "sub_base_bg02", 2);
                s_subArtId   = aet::PlayLayer (0x4FB, 15, "sub_base_bg01_txt", 2);
                s_subKind = 2; s_cfgSubOpen = true; s_cfgSubKind = 2; g_cfgSubKind = 2; s_cfgSubFade = 0;
                /* WriteLog ("[SUBS] multipress panel=%d art=%d\n", (int)s_subPanelId, (int)s_subArtId) */;
            } else if (nlen > 0 && strncmp (nm, "main_base_", 10) == 0 && s_subKind != 0) {
                // Back on the list: take the sub-screen panel down.
                if (s_subPanelId) { i32 v = s_subPanelId; aet::Stop (&v); s_subPanelId = 0; }
                if (s_subArtId)   { i32 v = s_subArtId;   aet::Stop (&v); s_subArtId = 0; }
                s_subKind = 0; s_cfgSubOpen = false; s_cfgSubKind = 0; g_cfgSubKind = 0; s_cfgSubHold = s_frm + 10;
            }
        }

        if (nlen > 0 && args != nullptr) {
            const char *alt = ThemeLayerNameForPlay (nm);
            if (alt != nullptr && alt != nm) {
                *(const char **)((u8 *)args + 8) = alt;
                static int nd = 0;
                if (nd < 12) { nd++; /* WriteLog ("[CUST] inline name %s -> %s\n", nm, alt) */; }
            }
            // Device log (sfx3): the SE list still reached the core under its
            // NSW name and the play returned 0 -- this inline path does not go
            // through the rename above reliably, so pin the one name we know.
            // The button-FX SE list is now OURS: SoundMenuPassHook plays
// sound_list_loop once per visit at an authored position. The pass pushes
// this same layer inline on EVERY frame (and, once renamed, every call
// created a fresh play -- ids 183,184,185... in the sfx6 log), so swallow it.
            if (strcmp (nm, "custom_sound_se_list") == 0 &&
                args != nullptr && (*(u32 *)args >> 16) == 0x45Fu) {
                // Let the FIRST one through and swallow only the repeats. The
                // row display hangs off this play: it is what resolves
                // p_custom_sound_se_list_%02d_c per row and draws the SE names,
                // which the game itself takes from its string array (GetStr) or
                // from the mod's str_array.toml [btn_se] table. Swallowing every
                // one (as before) left that whole path dead. The repeats have to
                // stay swallowed -- each one used to build another 13-row comp.
                if (!s_seListPlaced) {
                    s_seListPlaced = true;
                    // Force the PS4 name here instead of trusting the theme
                    // remap: the device log shows the play still carrying the NSW
                    // name (`[SNDX] se_list -> custom_sound_se_list id=0`), which
                    // is why the layer never resolved and the engine's own row
                    // display had nothing to hang the names off. `sound_list_loop`
                    // is the PS4 comp that holds the 13 baked name layers.
                    *(const char **)((u8 *)args + 8) = "sound_list_loop";
                    /* WriteLog ("[SNDZ] se_list forced to sound_list_loop\n") */;
                } else {
                    // Every later frame re-pushes the same layer; each of those
                    // used to build another 13-row comp, so they stay dropped.
                    static int nz = 0;
                    if (nz < 4) { nz++; /* WriteLog ("[SNDZ] se_list repeat swallowed\n") */; }
                    return 0;
                }
            }
        }
        // Game Settings rows. Two separate things are done here:
        //
        //  1. The NSW row list asks for plates by ROW POSITION, and the NSW and
        //     PS4 screens do not agree on which setting sits at which position,
        //     so the labels come out wrong and four rows have no PS4 art at all.
        //     Compare the two lists (PS4: the eboot config screen / the video
        //     capture; NSW: the arcade-mode key-config screen):
        //
        //       NSW  position 1..10: Key Config, Multi-Press Assist, Arcade
        //            Controller Settings, Tap Play, Rumble Feature, Vocals on
        //            Miss, Melody Icon, Clear Threshold, Lag Config, Shared Lag
        //       NSW  plate asked for: 01, 02, 18, 19, 04, 05, 06, 07, 08, 09
        //       PS4  01..10        : Button Config, Extended Slide Control,
        //            Multi-Press Assist, Controller Vibration, Controller
        //            Speaker, Vocals on Miss, Melody Icon, Clear Threshold, ...
        //
        //     aet_ps4_custom.bin ships main_base_01..13, so 18/19 (and the
        //     second art page 14..17) have no layer at all -- that is the four
        //     rows the cursor could walk over that never drew, and the reason
        //     some rows appeared and others never did. Shift the NSW plates onto
        //     the PS4 ladder by position, which makes the ten rows read as the
        //     PS4 list in the PS4 order:
        //
        //       01->01  02->02  18->03  19->04  04->05
        //       05->06  06->07  07->08  08->09  09->10
        //
        //     (The old table slid only 02/05/06/07 to try to keep label and
        //     setting together, but that left 18/19 and 08/09 blank and the list
        //     in NSW order. Position wins: what is on screen must be the PS4
        //     screen.)
        //  2. The rows are hand-built inline with NO markers = action NONE =
        //     "play the whole timeline", so each plate runs its built-in fade
        //     and is gone after a couple of seconds -- that is the other half of
        //     "they appear and disappear". Hold every row on the loop segment so
        //     the list stays put.
        // Gated on the customize scene (0x45F): the same plate family exists in
        // other packs (the customize top menu's own category list uses
        // main_base_01..06) and must not be shifted there. Either the entry pass
        // or the scroll pass plays every one of these rows with scene 45F0000,
        // so this covers both.
        //
        // The scene lives in the ARGS (+0), not in `packed`: these inline blocks
        // arrive with packed == 0 (see `[CORE] snd ... scene=45F0000 ... packed=0`
        // in the device log). Gating on packed made this whole block dead -- the
        // rows kept empty markers (whole timeline -> fade) and kept the NSW
        // plates, with no `[CUST] row ... -> ...` line at all.
        if (nlen > 0 && strncmp (nm, "main_base_", 10) == 0 &&
            args != nullptr && (*(u32 *)args >> 16) == 0x45Fu) {
            // The row plays of a visit can arrive BEFORE its footer play (the
            // pass runs first), so the footer only OPENS the window; the first
            // row play after it pins s_cfgEnterAt. Without this, the stale
            // s_cfgEnterAt from the previous visit made every revisit's plays
            // fall outside the window -- the "animation only on the first visit"
            // bug.
            if (s_cfgPendingEntry) { s_cfgPendingEntry = false; s_cfgEnterAt = s_frm; }
            else if (s_cfgEnterAt == 0) s_cfgEnterAt = s_frm;
            // The PS4 screen's list ends at "Clear Threshold Display" (its 8th
            // row); plates 09/10 in the pack are the JP-only rows below it, which
            // is exactly the "jp garbage" that appears once you scroll past the
            // 8th row. Drop those two requests outright and shrink the row list
            // in the pass hook, so neither the cursor nor a scroll can ever reach
            // them.
            if (strcmp (nm, "main_base_08") == 0 || strcmp (nm, "main_base_09") == 0) {
                static int nd = 0;
                if (nd < 4) { nd++; /* WriteLog ("[CUST] row %s dropped (past the PS4 list)\n", nm) */; }
                return 0;
            }
            // Row positions, captured for reference (args+0x8C = the Vec3 the row
            // pass writes from the anchor record). Not used for the cursor: the
            // "move one layer with PlayLayerAt" attempt did not work -- playing
            // an already-playing name returns 0, so the layer never moved. Kept
            // only as a log, it is the pitch of the list.
            {
                struct RowIdx { const char *name; int idx; };
                static const RowIdx kOrder[8] = {
                    { "main_base_01", 0 }, { "main_base_02", 1 }, { "main_base_18", 2 }, { "main_base_19", 3 },
                    { "main_base_04", 4 }, { "main_base_05", 5 }, { "main_base_06", 6 }, { "main_base_07", 7 },
                };
                if (prio == 10) {
                    for (const RowIdx &r : kOrder) {
                        if (strcmp (nm, r.name) != 0) continue;
                        s_rowX[r.idx] = *(f32 *)((u8 *)args + 0x8C);
                        s_rowY[r.idx] = *(f32 *)((u8 *)args + 0x90);
                        static int np = 0;
                        if (np < 12) { np++; /* WriteLog ("[CUST] row pos %s = %.1f,%.1f\n",
                                                       nm, s_rowX[r.idx], s_rowY[r.idx]) */; }
                        break;
                    }
                }
            }
            struct RowMap { const char *from; const char *to; };
            static const RowMap kRows[] = {
                { "main_base_18", "main_base_03" },   // Arcade Controller Settings
                { "main_base_19", "main_base_04" },   // Tap Play
                { "main_base_04", "main_base_05" },   // Rumble Feature
                { "main_base_05", "main_base_06" },   // Vocals on Miss
                { "main_base_06", "main_base_07" },   // Melody Icon
                { "main_base_07", "main_base_08" },   // Clear Threshold
                { "main_base_08", "main_base_09" },   // Lag Config
                { "main_base_09", "main_base_10" },   // Shared Lag Config
                // Page B (only used if the style flag at +0x18 is ever non-zero;
                // the pack has 11..13 of these).
                { "main_base_17", "main_base_13" },
                { "main_base_16", "main_base_13" },
                { "main_base_15", "main_base_12" },
                { "main_base_14", "main_base_11" },
                { "main_base_13", "main_base_13" },
            };
            for (const RowMap &r : kRows) {
                if (strcmp (nm, r.from) != 0) continue;
                static int nf2 = 0;
                if (nf2 < 20) { nf2++; /* WriteLog ("[CUST] row %s -> %s\n", nm, r.to) */; }
                *(const char **)((u8 *)args + 8) = r.to;
                break;
            }
            // The cursor is a SEPARATE layer in this pack: every row plate has a
            // `main_base_NN_sel` sibling (checked in aet_ps4_custom.bin:
            // main_base_01..11_sel, plus _locked). The row pass plays the
            // highlighted row at prio 12 while the rest go at prio 10, so a
            // prio-12 play of a row plate IS the cursor -- point it at the _sel
            // art. (The plain layer has no highlight frame, which is why
            // holding it at LOOP never showed a cursor.)
            if (prio >= 12) {
                const char *cur = *(const char **)((u8 *)args + 8);
                if (cur != nullptr && strncmp (cur, "main_base_", 10) == 0 &&
                    cur[10] >= '0' && cur[10] <= '9' && cur[11] >= '0' && cur[11] <= '9' &&
                    cur[12] == 0) {
                    // Literals, not a formatted buffer: the engine may keep the
                    // name pointer past this call, and a shared static buffer
                    // would then be the name of whatever played last.
                    static const char *const kSel[21] = {
                        nullptr,
                        "main_base_01_sel", "main_base_02_sel", "main_base_03_sel", "main_base_04_sel",
                        "main_base_05_sel", "main_base_06_sel", "main_base_07_sel", "main_base_08_sel",
                        "main_base_09_sel", "main_base_10_sel", "main_base_11_sel", "main_base_12_sel",
                        "main_base_13_sel", "main_base_14_sel", "main_base_15_sel", "main_base_16_sel",
                        "main_base_17_sel", "main_base_18_sel", "main_base_19_sel", "main_base_20_sel",
                    };
                    int idx = (cur[10] - '0') * 10 + (cur[11] - '0');
                    if (idx >= 1 && idx <= 20) {
                        *(const char **)((u8 *)args + 8) = kSel[idx];
                        static int ns = 0;
                        if (ns < 8) { ns++; /* WriteLog ("[CUST] cursor layer %s -> %s\n", cur, kSel[idx]) */; }
                    }
                }
            }
            u8 *sm = (u8 *)args + 0x10;
            u8 *em = (u8 *)args + 0x28;
            u32 *fl = (u32 *)((u8 *)args + 0x60);
            if ((sm[0] & 1) == 0 && sm[0] == 0 && (em[0] & 1) == 0 && em[0] == 0) {
                // main_base in segment = st_in(0)..ed_in(15), loop 20..84. The
                // very first plays of a visit run st_in..ed_lp (float in from
                // the left, then loop); every later play just restarts the loop,
                // which is what the eboot does on a cursor move (action 3).
                const bool entrySlide = (s_cfgEnterAt != 0 && (s_frm - s_cfgEnterAt) < 15);
                if (entrySlide) {
                    // Intro ONLY (st_in..ed_in, no loop bits): the engine plays
                    // the slide once. The tick swaps every row onto the pure
                    // st_lp..ed_lp loop at kCfgSlideWinEnd, so the intro can
                    // never come back on its own.
                    AetStrSet (sm, "st_in");
                    AetStrSet (em, "ed_in");
                    *fl = (*fl & ~(0x400000u | 0x800000u | 0x10000u | 2u)) | 0x20000u;
                } else {
                    AetStrSet (sm, "st_lp");
                    AetStrSet (em, "ed_lp");
                    *fl = (*fl & ~(0x400000u | 0x800000u | 0x10000u | 2u)) | 0x30000u;
                }
                static int nl = 0;
                if (nl < 30) { nl++; /* WriteLog ("[CUST] row %s: whole timeline -> loop\n", nm) */; }
            }
        }

        // Button-FX screen: the PS4 counterparts of the NSW row tiles are
        // sound_type_01..04 and the set plate is sound_custom (see kThemeNames).
        // The pass hand-builds these plays with NO markers = "play the whole
        // timeline", exactly like the settings rows, so the plate and the four
        // tiles run their in animation and are gone. Hold them on the loop
        // segment (same patch the main_base rows use).
        // NOTE: the name in `args+8` is the POST-rename one (the table above swaps
    // the pointer), while `nm` still holds the NSW string -- test the pointer.
        const char *sndName = args != nullptr ? *(const char **)((u8 *)args + 8) : nullptr;
        // sound_list_loop deliberately NOT in this hold: its comp rejects the
        // st_lp/ed_lp segment (device log sfx5: every play, inline or direct,
        // returned 0). The other sound comps accept it.
        if (nlen > 0 && args != nullptr && (*(u32 *)args >> 16) == 0x45Fu && sndName != nullptr &&
            (strcmp (sndName, "sound_custom") == 0 || strncmp (sndName, "sound_type_0", 12) == 0)) {
            u8 *sm2 = (u8 *)args + 0x10;
            u8 *em2 = (u8 *)args + 0x28;
            u32 *fl2 = (u32 *)((u8 *)args + 0x60);
            if ((sm2[0] & 1) == 0 && sm2[0] == 0 && (em2[0] & 1) == 0 && em2[0] == 0) {
                AetStrSet (sm2, "st_lp");
                AetStrSet (em2, "ed_lp");
                *fl2 = (*fl2 & ~(0x400000u | 0x800000u | 0x10000u | 2u)) | 0x30000u;
                static int ns2 = 0;
                if (ns2 < 8) { ns2++; /* WriteLog ("[CUST] sound %s: whole timeline -> loop\n", sndName) */; }
            }
        }

        // The choice window gets its own counter: a shared budget is useless
        // here, because the main menu replays menu_plate_* at boot and eats it
        // long before the player ever opens the window.
        if (nlen > 0 && strncmp (nm, "choice_plate", 12) == 0) {
            u8 *sm = (u8 *)args + 0x10;                 // start marker
            u8 *em = (u8 *)args + 0x28;                 // end marker
            u32 *fl = (u32 *)((u8 *)args + 0x60);
            char st[24], en[24];
            AetStrText (sm, st, sizeof st);
            AetStrText (em, en, sizeof en);
            static int nc = 0;
            if (nc < 80) {
                nc++;
                /* WriteLog ("[CORE] choice %s scene=%X flags=%X packed=%X %s..%s total=%u\n",
                          nm, *(u32 *)args, *fl, packed, st, en, total) */;
            }
            if (AetStrIs (sm, "st_in") && AetStrIs (em, "ed_in")) {
                AetStrSet (sm, "st_out");
                AetStrSet (em, "ed_out");
                *fl = (*fl & ~(0x410000u | 0x10000u | 0x800000u | 2u)) | 0x20000u;
                static int ncv = 0;
                if (ncv < 12) { ncv++; /* WriteLog ("[CUST] choice %s: in -> out\n", nm) */; }
            }
        }
        // Background flash. On EVERY dpad move the settings screen's state
        // handler re-plays `bg_image_01` with act 1 (its in-animation): the
        // device log shows `[AETF] scene=4FB prio=5 act=1 name=bg_image_01`
        // next to every move. `bg_image_01` is the screen background (prio 5),
        // so re-running its in-animation flashes the whole screen for a frame --
        // which is why the blink survived disabling the cursor and every other
        // experiment (the row ids never change, and nothing goes through the
        // play-by-key). Keep the FIRST play and swallow the repeats until the
        // list is closed; the pass hook (mode 0) clears the flag.
        if (nlen > 0 && args != nullptr && (*(u32 *)args >> 16) == 0x45Fu &&
            strcmp (nm, "bg_image_01") == 0) {
            u8 *sm = (u8 *)args + 0x10;
            u8 *em = (u8 *)args + 0x28;
            if (AetStrIs (sm, "st_in") && AetStrIs (em, "ed_in")) {
                if (s_bgPlayed) {
                    static int nbg = 0;
                    if (nbg < 6) { nbg++; /* WriteLog ("[CUST] bg_image_01 re-play suppressed\n") */; }
                    return 0;
                }
                s_bgPlayed = true;
            }
        }

        // Selection cursors. The settings screen also runs the PS4-era config
        // page's own cursor layers (device log 2026-11-22:
        //   `config_list_cursor01` prio 10, `config_ctrl_cursor` prio 10
        // -- played together with `config_ctrl`/`config_list` prio 7 and six
        // `config_list_none` row plates, i.e. the value-editor column). They are
        // hand-built with EMPTY markers = "play the whole timeline", so each
        // cursor runs through its animation and ends gone: that is the missing
        // selection cursor and the "invisible selection" -- the game does move a
        // cursor, we just never leave it on screen.
        //
        // Hold them on their loop segment instead. Only the two cursor layers
        // are touched: `config_list` / `config_ctrl` are the PAGE art (the big
        // panel that must not come back), so their plays are left as they are.
        if (nlen > 0 && args != nullptr && (*(u32 *)args >> 16) == 0x45Fu &&
            (strcmp (nm, "config_list_cursor01") == 0 || strcmp (nm, "config_ctrl_cursor") == 0)) {
            u8 *sm = (u8 *)args + 0x10;
            u8 *em = (u8 *)args + 0x28;
            u32 *fl = (u32 *)((u8 *)args + 0x60);
            if (sm[0] == 0 && em[0] == 0) {
                AetStrSet (sm, "st_lp");
                AetStrSet (em, "ed_lp");
                *fl = (*fl & ~(0x400000u | 0x800000u | 0x10000u | 2u)) | 0x30000u;
                static int nc2 = 0;
                if (nc2 < 6) { nc2++; /* WriteLog ("[CUST] cursor %s: whole timeline -> hold\n", nm) */; }
            }
        }

        // Probe: the button-FX / settings sub-screens. These build their args
        // inline (they never reach CreateAetLayerData), so this is the only
        // place that sees what they actually play.
        if (nlen > 0 && (strncmp (nm, "custom_sound", 12) == 0 ||
                         strncmp (nm, "setting_menu", 12) == 0 ||
                         strncmp (nm, "sound_list", 10) == 0)) {
            u8 *sm = (u8 *)args + 0x10;
            u8 *em = (u8 *)args + 0x28;
            u32 *fl = (u32 *)((u8 *)args + 0x60);
            static int n3 = 0;
            if (n3 < 90) {
                n3++;
                /* WriteLog ("[CORE] snd %s scene=%X flags=%X packed=%X prio=%d\n",
                          nm, *(u32 *)args, flags, packed, prio) */;
            }
            // Rows must not play themselves away: an out segment on these
            // names turns into the loop hold so the plate stays up. (Rebuilding
            // the whole args block through the creator was tried and crashes on
            // screen entry -- their blocks are not plain AetLayerArgs.)
            if (AetStrIs (sm, "st_out") && AetStrIs (em, "ed_out")) {
                AetStrSet (sm, "st_lp");
                AetStrSet (em, "ed_lp");
                *fl = (*fl & ~(0x400000u | 0x800000u | 0x10000u | 2u)) | 0x30000u;
                static int nh = 0;
                if (nh < 10) { nh++; /* WriteLog ("[CUST] %s: out -> hold\n", nm) */; }
            }
        }

        // Settings-row lifecycle: the row plates themselves. Logged separately from
// the main-menu plates (whose budget is long gone by the time the player opens
// Game Settings), with the marker segment so IN vs OUT is visible.
        if (nlen > 0 && (strncmp (nm, "main_base", 9) == 0 ||
                         strncmp (nm, "config_", 7) == 0)) {
            u8 *sm = (u8 *)args + 0x10;
            u8 *em = (u8 *)args + 0x28;
            char st[16], en[16];
            AetStrText (sm, st, sizeof st);
            AetStrText (em, en, sizeof en);
            static int nf = 0;
            if (false && nf < 240) {
                nf++;
                /* WriteLog ("[CORE] row %s scene=%X prio=%d flags=%X %s..%s\n",
                          nm, *(u32 *)args, prio, flags, st, en) */;
            }
            s_rowPlayPending = 1;   // logged with its id after Orig below
        }

        bool interesting = nlen > 0 && (
            strncmp (nm, "main_base",  9) == 0 ||
            strncmp (nm, "sub_base",   8) == 0 ||
            strncmp (nm, "menu_plate", 10) == 0 ||
            strncmp (nm, "info_",      5) == 0 ||
            strncmp (nm, "chara_",     6) == 0);
        if (interesting) {
            static int n = 0;
            if (n < 80) {
                n++;
                /* WriteLog ("[CORE] packed=%X prio=%d flags=%X name=%s (total=%u)\n",
                          packed, prio, flags, nm, total) */;
            }
        }

        {
            // Row plays, with the layer id they produced. If the list really is
            // re-created on every dpad move, new ids appear for the same names
            // and that is what shows up as a one-frame blink.
            i32 pend = s_rowPlayPending;
            if (pend) s_rowPlayPending = 0;
            bool seList = (nlen > 0 && strcmp (nm, "custom_sound_se_list") == 0);
            u32 r = Orig (mgr, args, packed);
            // Footer bookkeeping. The customize screens play their footers but
            // never stop the previous one: the TOP MENU's footer is re-played
            // every time the tab bar redraws, and the settings / button-config
            // screens each play theirs in turn -- so several stayed stacked (the
            // "same footer on both config screens" and the "menu footer under
            // every screen" are the same bug). Keep exactly ONE customize footer
            // alive: the newest. footer_back (prio 12) is the game's own and is
            // not in this set.
            if (nlen > 0) {
                const char *after = args != nullptr ? *(const char **)((u8 *)args + 8) : nullptr;
                const char *fin = (after != nullptr && after[0] != 0) ? after : nm;
                u32 scene = args != nullptr ? *(u32 *)args : 0;
                // THE event that decides whether the chara badge may live: a screen
                // footer's own scene. The customize screen plays its chrome in
                // 0x45F0000; the top menu / song list play theirs in 0x4620000. So
                // one footer play of the other screen == "we left customize" (this
                // fires on every exit, TRIANGLE out of PVsel / the playlist
                // included), and one of ours == "we are on customize".
                if (IsScreenFooter (fin)) {
                    const bool custScene = (scene == 0x45F0000 || (scene >> 16) == 0x45F ||
                                            scene == 0x4FB || scene == 0x522);
                    if (custScene) {
                        s_charaDead = false;
                    } else {
                        CharaStopAll ();
                    }
                    // The plates are the MODULE screen's: the module list is the only
                    // one whose rows are the song's cast list. Any other footer --
                    // hair01 / item01 / menu / song list -- takes them down on this
                    // frame, and they are bound to `mdl01_footer` while it is up.
                    // Any other footer IS the screen change, so the plates go on this
                    // frame -- not when the list finishes animating out.
                }
                // Screen decision -- FOOTERS ONLY. The matching `<screen>_header_*`
                // plays right AFTER the footer on the same frame, and reacting to it
                // as well reset this decision on every entry (the plates then never
                // drew until the next footer, and on hair the side badges stayed).
                if (IsOnlyFooterName (fin)) {
                    const bool moduleScreen = (strncmp (fin, "mdl01_footer", 12) == 0);
                    const bool listScreen  = moduleScreen ||
                                             (strncmp (fin, "hair01_footer", 13) == 0) ||
                                             (strncmp (fin, "item01_footer", 13) == 0);
                    s_rowOn   = moduleScreen;
                    // The hair/item lists have no per-row Vocal/Guest plate (they show
                    // a single name plate on top), so on those only the CENTRE card of
                    // the 3-D badge survives -- never the two side ones.
                    s_midOnly = listScreen && !moduleScreen;
                    if (!moduleScreen) { RowStopNow (); s_mdlScreen = 0; }   // left the module list
                }
                if (IsScreenFooter (fin)) {
                    // Previde footer: the preview init's play leaves mdl03_footer
                    // paused / alpha-0 (same as the help window's footer), while
                    // the list footer is shown by its own screen code. Force the
                    // pair the engine itself issues after playing a layer
                    // (FUN_0071de70) -- without it the layer "plays" and never draws.
                    if (r != 0 && strcmp (fin, "mdl03_footer") == 0) {
                        AetSetPlay ((i32) r, true);
                        AetSetVisible ((i32) r, true);
                    }
                    static int nfl = 0;
                    if (nfl < 24) {
                        nfl++;
                        // Raw name (before the rename) + final + who asked
                        // (LR is the caller of the AET core; the hook is a bare
                        // jump, so it still holds the game's return address).
                        u64 lr = 0;
                        __asm__ volatile ("mov %0, x30" : "=r" (lr));
                        u64 base = exl::util::GetMainModuleInfo ().m_Total.m_Start;
                        /* WriteLog ("[FOOT] scene=%X raw=%s fin=%s -> %u lr=%x\n",
                                  scene, nm, fin, r, (unsigned)(lr - base)) */;
                    }
                    // The core hook sees a PACKED scene value, not the plain id:
                    // every customize play arrives as 0x45F0000 (0x45F << 16,
                    // logged for sound_list_in / custom_sound_menu_arcade /
                    // fotter0X), while the main menu's own chrome is 0x4620000
                    // and the plain 0x4FB never appears here. Gating on 0x4FB was
                    // why this whole block never ran.
                    if (scene == 0x45F0000 || (scene >> 16) == 0x45F || scene == 0x4FB) {
                        // Which footer was REQUESTED. The game asks twice: first
                        // with the NSW name through its inline path (that play
                        // fails), then through the CreateAetLayerData funnel where
                        // mod_ft's rename applies (that one succeeds). The failed
                        // request is the reliable signal of who is asking:
                        // "fotter01" = the top menu's chrome, fotter0X = a
                        // sub-screen. The chrome also gets RE-requested while a
                        // sub-screen is open; those come without a fresh fotter01
                        // request and must not replace the sub-screen footer.
                        if (r == 0 && strncmp (nm, "fotter", 6) == 0) {
                            s_footReqTop = (strcmp (nm, "fotter01") == 0);
                        }
                        if (!s_custFooterActive) {
                            s_custFooterActive = true;
                            s_charaDead = false;   // customize is up: the badge may live
                            for (int i = 0; i < s_foreignFooterN; i++) {
                                if (s_foreignFooters[i] != 0) {
                                    AetSetVisible (s_foreignFooters[i], false);
                                    if (nfl < 14) { nfl++; /* WriteLog ("[FOOT] hide %d\n", s_foreignFooters[i]) */; }
                                }
                            }
                        }
                        if (r != 0 && IsOnlyFooterName (fin)) {
                            // The same footer re-requested while it is already
                            // up (the game replays its chrome on some redraws).
                            // A same-name replay used to be swallowed to avoid its
                            // one-frame restart, but the game also STOPS the footer
                            // around the SFX screen / previews and then replays the
                            // same name -- the swallow then ate the only live play
                            // and the footer vanished for good. So every play is
                            // kept: a redundant replay merely restarts the layer
                            // (the known one-frame blink), it can never leave the
                            // screen without a footer.
                            snprintf (s_curFooterName, sizeof s_curFooterName, "%s", fin);
                            // Entry signal for the Game/Control list: bind to the
                            // PLAY, not the name. On a revisit the game replays
                            // game01_footer with the SAME string, so the old
                            // name-change edge never fired again -- that was the
                            // whole "animation only on the first visit" bug.
                            if (strcmp (fin, "game01_footer") == 0) {
                                if (!s_cfgOnGame01) {
                                    s_cfgOnGame01 = true;
                                    s_cfgPendingEntry = true;
                                    s_cfgForceCursor = true;
                                    s_cfgCaptureOn = true;
                                    s_cfgEnterAt  = s_frm;
                                    // The row plates PERSIST across visits (the
                                    // engine only re-shows its cached keys; the
                                    // funnel log proves no main_base plays on a
                                    // revisit). Keep the live ids: the intro
                                    // replay must REPLACE them -- a fresh play of
                                    // an already-playing name returns 0, which is
                                    // exactly why the self-replay silently did
                                    // nothing.
                                    /* WriteLog ("[CUST] game01 footer played -> entry armed at %u (plates %d/%d)\n",
                                              s_frm, s_cfgListPlId[0], s_cfgListPlId[1]) */;
                                }
                            } else {
                                s_cfgOnGame01 = false;
                                s_cfgPendingEntry = false;
                                s_cfgCaptureOn = false;
                                s_cfgEnterAt = 0;
                            }
                            if (IsSubScreenFooter (fin)) {
                                // Sub-screen: its own footer and its own header.
                                // The engine's play is visible on this very frame,
                                // so stopping the old one here leaves no
                                // footer-less frame (confirmed on the settings ->
                                // button-config switch, which never blinks).
                                {
                                    static int nb = 0;
                                    if (nb < 24) { nb++; /* WriteLog ("[BLF] f=%d SUB %s id=%u prev=%d\n", s_frm, fin, r, (int)s_prevCustomFooter) */; }
                                }
                                RetireFooter (s_prevCustomFooter);
                                s_prevCustomFooter = (i32)r;
                                s_subFooterId  = (i32)r;
                                PlaySubScreenHeader (fin);
                            } else if (!s_footReqTop && s_subFooterId != 0) {
                                // Top menu's chrome redraw while a sub-screen owns
                                // the footer: drop it.
                                i32 id = (i32)r;
                                StopAet (&id);
                            } else {
                                // The top menu is (back). Its generic header too.
                                // Shown at once (same atomic swap as above). The
                                // old "hide it for two frames" parking was itself
                                // the one-frame blink: nothing plays the chrome
                                // during a sub-screen switch, so there was never
                                // anything to protect it from.
                                {
                                    static int nb = 0;
                                    if (nb < 24) { nb++; /* WriteLog ("[BLF] f=%d CHR %s id=%u prev=%d\n", s_frm, fin, r, (int)s_prevCustomFooter) */; }
                                }
                                RetireFooter (s_prevCustomFooter);
                                s_prevCustomFooter = (i32)r;
                                s_subFooterId = 0;
                                {
                                    static const char *kStyle[3] = { "ft", "f", "t" };
                                    char buf[24];
                                    snprintf (buf, sizeof buf, "menu_header_%s",
                                              kStyle[CustomizeStyleIdx ()]);
                                    PlayHeader (buf);   // swapped in place
                                }
                            }
                        }
                    } else {
                        // Another screen's footer (main menu / song list /
                        // playlist). Hide it now if customize is up; remember it
                        // either way so the next customize visit can hide it.
                        if (s_custFooterActive && r != 0) {
                            AetSetVisible ((i32)r, false);
                        }
                        if (r != 0) {
                            RememberForeign ((i32)r);
                        }
                    }
                }
            }
            if (seList) {
                const char *cur = args != nullptr ? *(const char **)((u8 *)args + 8) : nullptr;
                static int nx = 0;
                if (nx < 8) { nx++; /* WriteLog ("[SNDX] se_list -> %s id=%u\n", cur ? cur : "?", r) */; }
            }
            if (pend) {
                static int n2 = 0;
                if (n2 < 0) { n2++; /* WriteLog ("[CORE] row id %s prio=%d -> %u\n", nm, prio, r) */; }
            }
            return r;
        }
    }
};

// Walk the layer manager's scene tree and report the nodes for the file ids of
// our scenes (0x45D..0x463 = 1117..1123: 0x4F9/0x4FA/0x4FB/0x4FC/0x4F8). A node
// that is missing or not ready is the reason a play returns 0.
static void DumpTreeRange (u64 node, u32 lo, u32 hi, int *visited, int *found) {
    if (node == 0 || *visited > 4000) return;
    DumpTreeRange (*(u64 *)(node + 0x00), lo, hi, visited, found);
    (*visited)++;
    u32 k = *(u32 *)(node + 0x20);
    if (k >= lo && k <= hi) {
        (*found)++;
        /* WriteLog ("[CUSTT] key=%X id=%d ready=%d layers=%d\n",
                  k, *(u32 *)(node + 0x30), (int)*(u8 *)(node + 0x50),
                  *(u32 *)(node + 0x40)) */;
    }
    DumpTreeRange (*(u64 *)(node + 0x08), lo, hi, visited, found);
}

// Engine scene-id -> aet entry table lookup (FUN_001e26c0). Returns the entry
// pointer (int* into the vector, i.e. entry+8 bytes) or the default entry; the
// play path reads entry[6] (= entry+0x20), the packed "file<<16|index".
FUNCTION_PTR (i32 *, FindSceneEntryRaw, 0x1e26c0, u64 mgr, i32 sceneId);

static libcxx_string s_custAetName;
static stringRange    s_custSprName;
static int  s_loadPhase = 0;
static int  s_loadTicks = 0;
static i32  s_bgPlayId = 0, s_bg2Id = 0, s_hdrId = 0, s_ftrId = 0;
// Left category list (main_base_01..06) and its selected overlay.
static i32  s_catIds[6] = { 0, 0, 0, 0, 0, 0 };
static char s_catNames[6][20];
static i32  s_catSelId = 0;

// ---------------------------------------------------------------------------
// Top-right preset plate: "Song Specific" / "Shared Slot A/B/C".
//
// In the eboot this label is AET art: FUN_00673210 plays the info layers at
// prio 8 (`info_song` +0x116c, `info_set` +0x1170 -- the plate -- , `info_set_txt%02d`
// +0x1174, `info_vp` +0x1178) and FUN_00676450 plays the row labels as separate
// layers (`menu_txt_%02d`, +0x1370). Neither the plate nor its label is ever
// drawn by code, and the FT pack we run carries the plate art without the text
// (the info panel's other two captions, `ps4_custom_info_base_vp` and
// `..._base_custom`, DO carry theirs). So this one line is drawn here, with the
// screen's own value font and at the value column's own anchor, exactly the way
// the value rows are drawn (same font id, flags 0x28, res_mode 0xE).
//
// Armed by s_topMenuTick: the info panel asks the Current-Settings value anchors
// every frame while the TOP menu is up, so the counter keeps moving only there.
// No AET id is ever looked up -- a stale id is what crashed earlier builds.
static u32 s_topMenuSeen = 0;
static int s_topMenuStale = 99;

static void DrawPresetPlateText () {
    // No staleness gate: the label belongs on the plate for the whole customize
    // screen (the game never stops the info panel), so it must not blink out on
    // a sub-menu or lag behind on the way out.
    // Our own FontInfo via GetFont -- never a copy of the game's live object:
    // diva_ftui::FontInfo carries fields past +0x2C that the engine's does not,
    // so a straight copy leaves that tail holding whatever sat next to it in the
    // font table, and the renderer reads it. GetFont fills every field.
    // The pack's own plate caption is a BOLD face: the PS4 reference shows
    // "Song Specific" visibly heavier than the "Current VP" caption next to it,
    // so use the bold DIVA face in its language-correct variant.
    FontInfo font;
    diva_ftui::GetLangFont (&font, (diva_ftui::FontId)0x13, true);   // BOLD36_DIVA_36_38
    if (font.rawfont == nullptr) diva_ftui::GetFont (&font, (diva_ftui::FontId)0x13);
    if (font.rawfont == nullptr) diva_ftui::GetLangFont (&font, (diva_ftui::FontId)0x12, true);
    if (font.rawfont == nullptr) diva_ftui::GetFont (&font, (diva_ftui::FontId)0x12);
    if (font.rawfont == nullptr) return;
    // 26px: the plate's inner height is 67px (the captions baked into the
    // pack art are ~24px tall). 30 rendered visibly too wide/heavy.
    diva_ftui::SetFontSize (&font, 26.0f, 26.0f);

    int mode = 0;
    u8 *save = (u8 *)diva_ftui::GetSaveData ();
    if (save != nullptr) {
        int v = *(i32 *)(save + 0x151e08);   // FUN_00771430 cycles this 0..3
        if (v >= 0 && v <= 3) mode = v;
    }
    static const char *const kMode[4] = {
        "Song Specific", "Shared Slot A", "Shared Slot B", "Shared Slot C" };

    alignas(8) u8 args[0x180] = { 0 };
    CustDefaultDrawParams (args);
    CustSetArgsFont (args, &font);
    *(u32 *)(args + 0x04) = 0xFFFFFFFF;   // print_work.color (the plate is magenta)
    *(u32 *)(args + 0x20) = 0x19;         // prio: over the info panel (0xE / 0xF)
    *(f32 *)(args + 0x30) = 1672.0f;      // plate centre is 1678 (1493..1864)
    *(f32 *)(args + 0x34) = 188.0f;       // the plate's centre line
    *(f32 *)(args + 0x38) = 1672.0f;
    *(f32 *)(args + 0x3C) = 188.0f;
    CustSetArgsResMode (args, 0xe);
    diva_ftui::DrawTextFmt (reinterpret_cast<DrawParams *>(args), 0x28, "%s", kMode[mode]);
}

static bool CustomizeUpdate (u64 This) {
    s_frm++;
    s_sprRowN = 0;   // the sprite pass refills the drum-row positions every frame
    // NOTE: the card flags are NOT cleared here. This display callback can run
    // BEFORE the engine's sprite pass in a frame, so clearing them at the top
    // wiped exactly what the plate loop below reads -- the loop then found
    // no card and the plates never appeared. Each card carries the frame it was
    // last seen on instead (s_cardStamp), and the loop accepts a card seen this
    // frame or the previous one.
    // s_cardCursorIdx is NOT reset either: this callback can run before the
    // sprite pass, and clearing it took the cursor card's plate off screen on
    // those frames (the centre plate "disappeared"). The sprite pass overwrites
    // it whenever the engine marks a row 14.
    TickDelayedStops ();   // replacement has been drawn by now
    DumpSpriteRing ();     // ids collected by the render-thread sprite probe

    // ---- Display-style watch ----------------------------------------------
    // The style can change while the screen is up (the options are reachable
    // from the customize top menu). The logo re-reads the style every frame, but
    // the AET chrome header only swaps when something requests it -- so request
    // it here whenever the style actually changed. Sub-screens own their own
    // header (mdl01_header_<style>, ...), so only the top menu is handled.
    {
        static int s_hdrStyle = -1;
        const int st = CustomizeStyleIdx ();
        if (st != s_hdrStyle) {
            s_hdrStyle = st;
            if (s_subFooterId == 0) {
                static const char *kStyle[3] = { "ft", "f", "t" };
                char buf[24];
                snprintf (buf, sizeof buf, "menu_header_%s", kStyle[st]);
                PlayHeader (buf);
                /* WriteLog ("[THM] header -> %s (st=%d)\n", buf, st) */;
            }
        }
    }
    // ---- Chara part badge (vocal / guest) -----------------------------------
    // The eboot draws EXACTLY the slots that carry a real character -- the
    // current chara always, vocal 1 / vocal 2 only when their index resolves
    // (FUN_00671b00 builds one `chara_0X` + part + number + cos + hair set per
    // slot and skips the rest). The Switch engine builds all three slots
    // unconditionally and then hides the empty ones itself (FUN_00776a00), but
    // it does that on the NSW layer NAMES -- and we have replaced those names
    // with the PS4 pack's, so the engine's own hide list no longer matches what
    // we made visible. Enforce the same decision here, every tick:
    //   valid   -> visible (and playing), so a re-built id cannot blink out
    //   invalid -> hidden, so a stale ghost cannot linger
    // AetSetVisible / AetSetPlay are already used on this screen (the plates).
    // The customize chara card is driven by its own engine tick (FUN_007763c0) and
    // that tick is the only thing that means "this screen is still up". When it
    // stops -- any exit, including the ones that change no game state at all
    // (PVsel / playlist -> song list) -- everything we own goes. While it runs the
    // badges are (re)built below, so a stale frame is just a rebuild.
// NO timers here: the badge lives exactly as long as the customize screen does,
    // and that is decided by EVENTS -- the game's own AddTask (the customize screen
    // adds "CustomizeSel", anything else means a different screen), the game-state
    // hook and onLeave. All three call CharaStopAll and set s_charaDead, which also
    // stops the rebuild: the stale chara task object keeps reading as a valid window
    // for a while, and rebuilding it was what left the badge hanging for ever.
    // ---- Chara part badge (vocal / guest) -- WE own these layers ------------
    // The engine's badge plays fire ONCE (when it builds the chara card) and its
    // per-frame controller keeps re-creating its own layers, so renaming or
    // replacing THOSE can never follow the vocalist drum. Instead we create our own
    // part + number layer per slot from this display tick (the play path the plates
    // already use here) and swap the content into OUR ids whenever the window
    // moves. Every value comes from the engine's own tables, read exactly as its
    // code reads them:
    //   o = *(charaTask + 0x60);  o+0x30 = count, o+0x34 = current
    //   o+0xA8[i] = part type (FUN_00771290: == 1 -> GUEST, 2/3 -> vocal, 0 none)
    //   o+0xC0[i] = the number
    //   i = { GetCharaSlots()+0x700, o+0x34, GetCharaSlots()+0x704 }
    // The engine's own badge layers are forced invisible every tick so nothing
    // static shows through them.
    {
        i32 (&ownId)[3][4]   = s_ownId;
        int (&ownKind)[3][4] = s_ownKind;
        // s_charaTask is captured once and never invalidated: after the screen
        // is destroyed the allocator reuses the block, so +0x60 no longer holds
        // the chara-list object (an int like 0x19 crashed on re-entry).  Only
        // touch it while it still looks like an object, and validate the
        // object it yields too.
        const bool chTaskOk = IsAppPtr (s_charaTask);
        u64 o    = chTaskOk ? *(u64 *) (s_charaTask + 0x60) : 0;
        // The per-character records the engine's own badge builder reads
        // (FUN_00776a00: `lVar9 = *(long*)(param_1 + 8)`, stride 0x14):
        //   +0x00 type, +0x04 number, +0x0c hair id, +0x10 hair flag, +0x11 cos flag
        u64 recs = chTaskOk ? *(u64 *) (s_charaTask + 8) : 0;
        if (!IsAppPtr (o))    o = 0;
        if (!IsAppPtr (recs)) recs = 0;
        u64 v = (u64) GetCharaSlots ();
        if (!IsAppPtr (v)) v = 0;
        int cnt = o ? *(i32 *) (o + 0x30) : 0;
        if (cnt > 6) cnt = 6;
        const int idx[3] = {
            v ? *(i32 *) (v + 0x700) : -1,   // vocal 1
            o ? *(i32 *) (o + 0x34) : -1,    // current chara
            v ? *(i32 *) (v + 0x704) : -1,   // vocal 2
        };
        {
            // Log a slot's record whenever it changes (the array is filled after
            // the screen builds, so a once-only dump read it empty).
            static i64 lv[3] = { -1, -1, -1 };
            const int rn = o ? *(i32 *) (o + 0x30) : 0;
            for (int s = 0; s < 3; s++) {
                const int i = idx[s];
                const u8 *rec = (recs && i >= 0 && i < rn && i < 6)
                              ? (const u8 *) (recs + (u64) i * 0x14) : nullptr;
                const i64 key = rec ? ((i64) i << 40) ^ ((i64) *(const i32 *) rec << 32) ^
                                      ((i64) *(const i32 *) (rec + 4) << 22) ^
                                      ((i64) *(const i32 *) (rec + 0xc) << 8) ^
                                      ((i64) rec[0x10] << 4) ^ (i64) rec[0x11]
                                    : -1;
                if (key != lv[s]) {
                    lv[s] = key;
                    if (rec != nullptr)
                        /* WriteLog ("[CHRD] s=%d i=%d type=%d num=%d hid=%d hf=%d cf=%d w8=%d w12=%X\n",
                                  s, i, *(const i32 *) rec, *(const i32 *) (rec + 4),
                                  *(const i32 *) (rec + 0xc), rec[0x10], rec[0x11],
                                  *(const i32 *) (rec + 8), *(const u32 *) (rec + 0x10)) */;
                    else
                        /* WriteLog ("[CHRD] s=%d i=%d <none>\n", s, i) */;
                }
            }
        }
        s_charaSelfPlay = true;   // our own plays must not be taken for the engine's
        for (int s = 0; s < 3; s++) {
            int i = idx[s];
            const bool used = (!s_charaDead && !s_charaPreview && (!s_midOnly || s == 1) &&
                                o != 0 && i >= 0 && i < cnt);
            int wantPart = 0, wantNum = 0, wantHair = 0, wantCos = 0;
            i32 hairIcon = -1;   // the equipped hair's own thumbnail sprite id
            const char *hairName = nullptr, *cosName = nullptr;
            if (used) {
                int t = *(const i32 *) (o + 0xA8 + (u64) i * 4);
                int n = *(const i32 *) (o + 0xC0 + (u64) i * 4);
                wantPart = (t == 1) ? 1 : (t >= 2 ? 2 : 0);
                wantNum  = (n > 0 && n < 100) ? n : 0;
                // Hair (only for a character that has one -- the engine's own gate
                // is the record's +0x10 flag plus a real hair id) and the main/sub
                // outfit badge (its +0x11 flag; type 3 = MAIN, else SUB, the very
                // rule FUN_00776a00 uses -- note this is the reverse of the PS4
                // encoding, whose types are shifted by one).
                if (recs != 0 && i >= 0 && i < cnt) {
                    const u8 *rec = (const u8 *) (recs + (u64) i * 0x14);
                    const i32 hid = *(const i32 *) (rec + 0x0c);
                    if (rec[0x10] != 0 && hid != -1) {
                        hairName = HairInfoLayer (hid);
                        // The record's id is either a shared item-thumbnail sprite
                        // (a real hair: 47138 = SPR_CMNITM_THMB810_ITM_IMG, same
                        // id in both games) or an NSW LIST_HAIR_THUMB_R* id -- the
                        // Random row (0xD71B..0xD725) or Match-module (0xDC2E).
                        // Those live in the NSW custom set, so hand the pack's PS4
                        // twin to the draw (0xC763..0xC76D / 0xC762).
                        {
                            const u32 twin = Ps4RandomHairThumb ((u32) hid);
                            hairIcon = (twin != 0) ? (i32) twin : hid;
                        }
                        wantHair = 1;
                    }
                    if (rec[0x11] != 0) {
                        cosName = (t == 3) ? "chara_cos_main" : "chara_cos_sub";
                        wantCos = (t == 3) ? 3 : 2;
                    }
                }
            }
            {
                i32 &id = ownId[s][0];
                if (wantPart == 0) {
                    if (id != 0) aet::Stop (&id);
                    ownKind[s][0] = -1;
                } else if (ownKind[s][0] != wantPart) {
                    const char *nm = (wantPart == 1) ? "chara_part_guest" : "chara_part_vocal";
                    f32 x = kCharaAnchor[s].partX, y = kCharaAnchor[s].partY - 32.0f;
                    i32 r = (id != 0)
                          ? aet::PlayLayerAtReplacing (0x4FB, 10 + s, nm, 0, x, y, id)
                          : aet::PlayLayerAt (0x4FB, 10 + s, nm, 0, x, y);
                    if (r != 0) { id = r; ownKind[s][0] = wantPart; }
                    /* WriteLog ("[CHCB] s=%d part %s -> %d\n", s, nm, id) */;
                }
                if (id != 0) { AetSetVisible (id, true); AetSetPlay (id, true); }
            }
            {
                i32 &id = ownId[s][1];
                if (wantNum == 0) {
                    if (id != 0) aet::Stop (&id);
                    ownKind[s][1] = -1;
                } else if (ownKind[s][1] != wantNum) {
                    static char nb[3][16];
                    snprintf (nb[s], sizeof nb[0], "chara_num_%02d", wantNum);
                    f32 x = kCharaAnchor[s].numX, y = kCharaAnchor[s].numY - 32.0f;
                    i32 r = (id != 0)
                          ? aet::PlayLayerAtReplacing (0x4FB, 11 + s, nb[s], 0, x, y, id)
                          : aet::PlayLayerAt (0x4FB, 11 + s, nb[s], 0, x, y);
                    if (r != 0) { id = r; ownKind[s][1] = wantNum; }
                    /* WriteLog ("[CHCB] s=%d num %s -> %d\n", s, nb[s], id) */;
                }
                if (id != 0) { AetSetVisible (id, true); AetSetPlay (id, true); }
            }
            {
                // ---- hair badge: chara_hair_info_{f|t|etc} -------------------
                i32 &id = ownId[s][2];
                const bool same = (id != 0 && hairName != nullptr &&
                                   strcmp (s_ownHairNm[s], hairName) == 0);
                if (wantHair == 0) {
                    if (id != 0) aet::Stop (&id);
                    ownKind[s][2] = -1;
                    s_ownHairNm[s][0] = 0;
                } else if (!same) {
                    const f32 x = kCharaAnchor[s].hairX, y = kCharaAnchor[s].hairY - 32.0f;
                    i32 r = (id != 0)
                          ? aet::PlayLayerAtReplacing (0x4FB, 12 + s, hairName, 0, x, y, id)
                          : aet::PlayLayerAt (0x4FB, 12 + s, hairName, 0, x, y);
                    if (r != 0) {
                        id = r;
                        ownKind[s][2] = 1;
                        snprintf (s_ownHairNm[s], sizeof s_ownHairNm[s], "%s", hairName);
                    }
                    /* WriteLog ("[CHCB] s=%d hair %s -> %d\n", s, hairName, id) */;
                }
                if (id != 0) { AetSetVisible (id, true); AetSetPlay (id, true); }
                // The icon INSIDE the hexagon: the equipped hair's own thumbnail.
                // The engine stores it as a sprite id in the record (+0x0c); it
                // names a shared item-thumbnail sprite (both games' DBs agree on
                // the ids, e.g. 47138 = SPR_CMNITM_THMB810_ITM_IMG), so it draws
                // as-is. Redrawn every tick, like the card badges.
                if (wantHair && hairIcon >= 0) {
                    diva_ftui::SprArgs ic;
                    ic.id   = hairIcon;
                    ic.attr = 0x400000;
                    ic.scale = { 0.26f, 0.26f, 1.0f };
                    // Icon placement: the raw anchor plus the moved offset the
                    // device pass asked for (300 px left, 200 px further up).
                    f32 ix = kCharaAnchor[s].hairX * (2.0f / 3.0f) + 28.0f;
                    f32 iy = kCharaAnchor[s].hairY * (2.0f / 3.0f) - 41.0f;
                    ic.trans = { ix, iy, 0.0f };
                    ic.priority = 15 + s;
                    ic.color[0] = ic.color[1] = ic.color[2] = 0xFF;
                    ic.color[3] = 0xFF;
                    diva_ftui::DrawSpr (&ic);
                }
            }
            {
                // ---- main / sub outfit badge --------------------------------
                i32 &id = ownId[s][3];
                if (wantCos == 0) {
                    if (id != 0) aet::Stop (&id);
                    ownKind[s][3] = -1;
                } else if (ownKind[s][3] != wantCos) {
                    const f32 x = kCharaAnchor[s].cosX, y = kCharaAnchor[s].cosY - 32.0f;
                    i32 r = (id != 0)
                          ? aet::PlayLayerAtReplacing (0x4FB, 13 + s, cosName, 0, x, y, id)
                          : aet::PlayLayerAt (0x4FB, 13 + s, cosName, 0, x, y);
                    if (r != 0) { id = r; ownKind[s][3] = wantCos; }
                    /* WriteLog ("[CHCB] s=%d cos %s -> %d\n", s, cosName, id) */;
                }
                if (id != 0) { AetSetVisible (id, true); AetSetPlay (id, true); }
            }
        }
        // ---- the PLATE: same rule as the text -- it follows the character type.
        // The pack's cards are authored over the slots (`chara_01` over the left
        // one, `chara_02` over the middle), so a plate drawn in another slot is
        // moved by the anchor delta. guest -> the left card, vocal -> the middle
        // one (the PS4 chrome: the current singer is always the "main" card).
        for (int s = 0; s < 3; s++) {
            int i = idx[s];
            const bool used = (!s_charaDead && !s_charaPreview && (!s_midOnly || s == 1) &&
                                o != 0 && i >= 0 && i < cnt);
            int want = 0;
            if (used) {
                const int t = *(const i32 *) (o + 0xA8 + (u64) i * 4);
                want = (t == 1 || t == 0) ? 1 : 2;
            }
            i32 &id = s_ownCard[s];
            if (want == 0) {
                if (id != 0) aet::Stop (&id);
                s_ownCardKind[s] = -1;
            } else if (s_ownCardKind[s] != want) {
                const char *nm  = (want == 1) ? "chara_01" : "chara_02";
                const int   src = (want == 1) ? 0 : 1;   // slot the card is authored over
                f32 x = kCharaAnchor[s].partX - kCharaAnchor[src].partX;
                f32 y = kCharaAnchor[s].partY - kCharaAnchor[src].partY;
                // A different NAME is a different layer: swap it by playing the new
                // art into the SAME place and retiring the old layer, instead of
                // re-pointing the live id (the engine relocates a re-pointed layer
                // to the new name's authored spot -- the plate visibly jumped).
                const i32 old = id;
                i32 r = aet::PlayLayerAt (0x4FB, 8 + s, nm, 3, x, y);
                if (r != 0) {
                    id = r;
                    s_ownCardKind[s] = want;
                    if (old != 0) DelayedStop (old, 2);   // same spot, so no seam
                }
                /* WriteLog ("[CHCC] s=%d card %s at %.0f,%.0f -> %d\n", s, nm, x, y, id) */;
            }
            if (id != 0) { AetSetVisible (id, true); AetSetPlay (id, true); }
        }
        // ---- the left list's own plates -------------------------------------
        // One small plate per CHARACTER row, each with ITS OWN type and number --
        // exactly what the eboot does: FUN_00796fb0 loops the character list and
        // plays `mdl_icon_part_%c%02d` per row (art: aet_ps4_custom.bin, v01..v03
        // / g01..g05). That engine builder never runs on this build (zero plays in
        // the log), so the play is ours.
        // Row index == character index (the engine's own getters are called with
        // the list index) and the row anchor `p_chara_list%02d_c` is 00-based, so
        // row 0 is the FIRST row on screen.
        {
            // The rows are looked up on every frame the drum is drawn, so a fresh
            // lookup IS "the list is on screen" -- no timer involved. One frame of
            // tolerance only: the plates must go the moment the rows do.
            // LATCH, not a timer: once the drum rows have been seen on this screen
            // the plates stay up until we LEAVE it (CharaStopAll). A window was
            // wrong in both directions -- tight windows dropped them while the drum
            // was still drawn (a Y/N dialog or the preview stops refreshing the row
            // anchors), and wide ones made them hang.
            // Sort this frame's row sprites by y (top row first) -- that is the
            // order the characters sit in the list.
            {
                int n = s_sprRowN;
                if (n > 8) n = 8;
                for (int a = 0; a < n; a++)
                    for (int b2 = a + 1; b2 < n; b2++)
                        if (s_sprRowY[b2] < s_sprRowY[a]) {
                            f32 t = s_sprRowY[a]; s_sprRowY[a] = s_sprRowY[b2]; s_sprRowY[b2] = t;
                            t = s_sprRowX[a]; s_sprRowX[a] = s_sprRowX[b2]; s_sprRowX[b2] = t;
                        }
                s_sprRowN = n;
            }
            // ---- which row carries which badge ------------------------------
            // The engine's own rule, `FUN_00796fb0`: for every PERFORMER record of
            // the PV DB (vector at list+0x80, stride 0x44) it takes
            //   row   = record[+0x04]   (0 = mik .. 5 = mei, anything else = Extra)
            //   guest = FUN_00771290(o,i) -> `*(i32*)(o + 0xA8 + i*4) == 1`
            //   num   = FUN_007712f0(o,i) -> `*(i32*)(o + 0xC0 + i*4)`
            // and plays `mdl_icon_part_%c%02d`, 'g' for a guest, 'v' for a vocal.
            // Same gate as the engine: `FUN_004bf610` returns true when the record's
            // first field is 1..5, and the badge is drawn only when it is NOT.
            // i indexes the performer list, the ROW comes from the record -- those
            // are two different spaces (that is why the plate lands on the wrong
            // character when they are conflated).
            //
            // The cast comes from the PV DB's performer list, whose own text form
            // (rom/pv_db.txt, `TaskPvDBParseEntry`) is
            //     pv_XXX.performer.K.chara = KAI | MIK | LUK | ...
            //     pv_XXX.performer.K.type  = VOCAL | GUEST | PSEUDO_SAME
            //     pv_XXX.performer.num     = <how many performers>
            // parsed into the list's record array (stride 0x44):
            //     +0x00 = type   (0 = VOCAL, 1 = GUEST)
            //     +0x04 = chara  (character id)
            //     +0x08 = costume
            // The label is the RECORD INDEX, counted per kind: the k-th VOCAL is
            // "Vocal k", the k-th GUEST "Guest k" (ACUTE = KAI, MIK, LUK all VOCAL
            // -> Vocal 1 / Vocal 2 / Vocal 3, on the Kaito, Miku and Luka rows).
            // The ROW is the record's `chara`, so the badge follows the singer, not
            // the position in the list; a chara outside 0..5 sits on the "Extra" row.
            for (int r = 0; r < 7; r++) { s_rowWant[r] = 0; s_rowNm[r][0] = 0; }
            if (o != 0 && s_rowOn) {
                // s_mdlScreen caches the module-list object; if that screen was
                // torn down (left to the top menu / hair / items / settings)
                // WITHOUT CustomizeBgDestroyTask/onLeave running, its fields read
                // as reused memory (a float like 0x3f800000) and `*(scr+8)` here
                // faulted on the next customize frame.  Gate on the module screen
                // and validate every link.
                u64 scr  = s_mdlScreen;
                if (!IsAppPtr (scr)) { s_mdlScreen = 0; scr = 0; }
                u64 lv5  = scr ? *(u64 *) (scr + 8) : 0;
                if (!IsAppPtr (lv5)) lv5 = 0;
                u64 list = lv5 ? *(u64 *) (lv5 + 0x18) : 0;
                if (!IsAppPtr (list)) list = 0;
                u64 vec  = list ? *(u64 *) (list + 0x80) : 0;
                if (!IsAppPtr (vec)) vec = 0;
                u64 endv = list ? *(u64 *) (list + 0x88) : 0;
                if (!IsAppPtr (endv)) endv = 0;
                int pcount = (vec != 0 && endv > vec) ? (int) ((endv - vec) / 0x44) : 0;
                if (pcount > 8) pcount = 8;
                // one line per distinct cast (never per frame)
                u32 sig = (u32) pcount * 0x9E3779B1u;
                for (int k = 0; k < pcount; k++) {
                    sig = sig * 31u + *(const u32 *) (vec + (u64) k * 0x44);
                    sig = sig * 31u + *(const u32 *) (vec + (u64) k * 0x44 + 4);
                }
                if (sig != s_rowDbgSig) {
                    s_rowDbgSig = sig;
                    char dl[220];
                    int off = snprintf (dl, sizeof dl, "[CHCD] n=%d", pcount);
                    for (int k = 0; k < pcount && off < 180; k++)
                        off += snprintf (dl + off, sizeof dl - (u64) off, " k%d:t%d/c%d",
                                         k, *(const i32 *) (vec + (u64) k * 0x44),
                                         *(const i32 *) (vec + (u64) k * 0x44 + 4));
                    /* WriteLog ("%s\n", dl) */;
                }
                int vn = 0, gn = 0;
                for (int k = 0; k < pcount; k++) {
                    const u64 rec  = vec + (u64) k * 0x44;
                    const int type = *(const i32 *) (rec + 0x00);
                    if (type != 0 && type != 6) continue;   // 0 = VOCAL, 6 = GUEST
                    // `chara` is the character's own id, and that id space is NOT
                    // the drum row order: measured on the device, MIK/RIN/LEN/LUK
                    // are 0..3 but KAITO is 6 and MEIKO is 7. The rows are
                    // Miku, Rin, Len, Luka, Kaito, Meiko, Extra, Random.
                    static const int kCharaRow[8] = { 0, 1, 2, 3, -1, -1, 4, 5 };
                    const int ch  = *(const i32 *) (rec + 0x04);
                    const int row = (ch >= 0 && ch < 8 && kCharaRow[ch] >= 0) ? kCharaRow[ch] : 6;
                    // PSEUDO_SAME is the SAME character again (a second module in
                    // one PV): one row, one badge -- the first record wins.
                    if (s_rowWant[row] != 0) continue;
                    char c;
                    int num;
                    if (type == 6) { gn++; c = 'g'; num = gn; }
                    else           { vn++; c = 'v'; num = vn; }
                    snprintf (s_rowNm[row], sizeof s_rowNm[row], "mdl_icon_part_%c%02d", c, num);
                    s_rowWant[row] = (c == 'g' ? 100 : 200) + num;
                    s_rowDbgK[row] = k;
                    s_rowDbgType[row] = type;
                    s_rowDbgCh[row] = ch;
                }
            }
            for (int i = 0; i < 7; i++) {
                int want = 0;
                char nm[24] = { 0 };
                f32 x = 0, y = 0;
                // Anchor 1 IS the first row (there is no 00), so character i sits
                // on anchor i+1. Extrapolating a row above it put the plate on a row
                // that does not exist.
                // The engine's own cursor ROW (DrawMdlPlate: `*(u32*)(obj+0x38)`),
                // not the current character: the list is sorted, so those differ.
                const int cur = o ? *(const i32 *) (o + 0x38) : -1;
                f32 ax = s_drumX[i + 1], ay = s_drumY[i + 1];
                // The live row (sprite pass) wins: it includes the cursor row's drift.
                if (i < s_sprRowN && s_sprRowY[i] != 0.0f) {
                    ax = s_sprRowX[i];
                    ay = s_sprRowY[i];
                }
                // Lifetime = the SAME gate the 3-D badge uses (the customize screen's
                // own events). No timers and no ticks of mine: the eboot stops these
                // plates through the screen's transitions, and that is exactly what
                // `s_charaDead` already is.
                // Hide ONLY on the customize TOP menu. That is the port's own flag:
                // the chrome request `fotter01` is the top menu's, `fotter0X` a
                // sub-screen (see the footer bookkeeping), so nothing here is a timer
                // and nothing here touches the drawing itself.
                // The PV DB performer list IS the vocal cast: a character that appears
                // in it is a VOCAL and its number is its slot (performer.0 -> Vocal 1),
                // every other character is a GUEST with its own number. The records
                // (`TaskPvDBParseEntry`): vector at list+0x80, stride 0x44, `+0x04` =
                // the character; `+0x00` is NOT the type (it reads 0 for the vocals).
                // Vocal slot k (`GetCharaSlots()+0x700/704/708`) holds the RECORD
                // index of vocal k+1; the record's `+0x04` is the drum ROW (0 = mik,
                // 3 = luk, 6 = the "other" row). Everyone else is a Guest and prints
                // its own number (mik..mei = -, 1, 2, 3, 5, 4).
                if (i < 7) {
                    want = s_rowWant[i];
                    if (want != 0) {
                        snprintf (nm, sizeof nm, "%s", s_rowNm[i]);
                        x = ax + 122.0f + ((i == cur) ? 22.0f : 0.0f);
                        y = ay - 18.0f - ((i == cur) ? 5.0f : 0.0f);
                    }
                }
                const bool topUp = s_topMenuUp || s_footReqTop;
                // NOTE: `o + 0x30` (cnt) is the size of the SONG'S CAST, not the
                // number of drum rows -- gating the row loop with it cut every badge
                // below the cast size (ACUTE = 3 performers -> Kaito on the 5th row
                // and Luka on the 4th never drew, only Miku on row 0 did).
                // NOTE: no "rows stopped being laid out" test here. The preview and the
                // Y/N dialogs stop the row layout while their window is up, and that
                // test killed the plates there (they must stay). Leaving is the
                // FOOTER's job (RowStopNow on the frame the chrome changes).
                // Preview and windows keep the plates: the list is still there (and the
                // eboot keeps its badges in both). So `s_charaDead` is NOT a gate
                // here -- the preview raises a task, which sets it, and that alone
                // used to freeze/stop these plates. A real screen change ends them:
                // RowStopNow (footer) and CharaStopAll(rowsToo=true) on leave.
                if (topUp || !s_rowOn || o == 0 || ay == 0.0f) want = 0;
                if (want != 0 && s_rowBadgeKind[i] != want) {
                    const i32 old = s_rowBadgeId[i];
                    const i32 r = aet::PlayLayerAtAlpha (0x4FB, 15, nm, 0, x, y, 0.0f);
                    if (r != 0) {
                        s_rowBadgeId[i] = r;
                        s_rowBadgeKind[i] = want;
                        s_rowBadgeA[i] = 0.0f;
                        // Each plate has its OWN alpha and its own start, tied to its
                        // own row: they cascade in from the top, one row after the
                        // other, instead of all six fading at once.
                        s_rowBadgeDelay[i] = i;
                        snprintf (s_rowBadgeNm[i], sizeof s_rowBadgeNm[i], "%s", nm);
                        s_rowBadgeX[i] = x;
                        s_rowBadgeY[i] = y;
                        if (old != 0 && old != r) DelayedStop (old, 2);
                    }
                    /* WriteLog ("[CHCR] row %d %s at %.0f,%.0f -> %d (k=%d type=%d chara=%d)\n",
                              i, nm, x, y, s_rowBadgeId[i],
                              s_rowDbgK[i], s_rowDbgType[i], s_rowDbgCh[i]) */;
                }
                // Fade like the pills do. The plate's ART has no IN/OUT segments
                // (playing action 1 comes back 0), so the transition is done with
                // ALPHA on the layer we already own -- no timeline restart, no
                // blink, and it rides the same appear/disappear event as the rows.
                // Disappear INSTANTLY (as asked). Only the appearance fades and the
                // plate rides its row.
                if (want == 0) {
                    // NO stop here. A Y/N window or the preview blanks `want` for
                    // a frame or two (the row layout pauses), and stopping the layer
                    // made the next frame re-play it -- that was the "opening"
                    // animation you saw on every window. The layer is simply left as
                    // it is; a real screen change is RowStopNow's job.
                    if (s_rowBadgeId[i] != 0 && s_rowBadgeA[i] < 1.0f) s_rowBadgeA[i] = 1.0f;
                } else if (s_rowBadgeId[i] != 0) {
                    const f32 tgt = 1.0f;
                    f32 a2 = s_rowBadgeA[i];
                    if (s_rowBadgeDelay[i] > 0) {
                        s_rowBadgeDelay[i]--;   // this row's turn has not come yet
                        a2 = 0.0f;
                    } else if (a2 < tgt) {
                        a2 += 0.25f;
                        if (a2 > tgt) a2 = tgt;
                    }
                    // The drum SLIDES, so the plate has to ride its row: when the
                    // anchor has moved, re-play at the new spot into the SAME id
                    // (position + alpha, no restart, no blink). That is what the PS4
                    // shows -- the plate moves with the drum and fades in.
                    bool moved = false;
                    if (tgt != 0.0f) {
                        f32 dx = x - s_rowBadgeX[i], dy = y - s_rowBadgeY[i];
                        if (dx < 0) dx = -dx;
                        if (dy < 0) dy = -dy;
                        moved = (dx > 0.5f || dy > 0.5f);
                        if (moved) { s_rowBadgeX[i] = x; s_rowBadgeY[i] = y; }
                    }
                    if (a2 != s_rowBadgeA[i] || moved) {
                        s_rowBadgeA[i] = a2;
                        aet::PlayLayerAtAlphaReplacing (0x4FB, 15, s_rowBadgeNm[i], 0,
                                                        s_rowBadgeX[i], s_rowBadgeY[i], a2,
                                                        s_rowBadgeId[i]);
                    }
                }
            }

            // ---- the plate under the module NAME (the one in the middle) --------
            // NOT on the left list rows: the PS4 shows a row's name in the MIDDLE
            // of the screen, on the pack's `p_choice_name_c` box, and it is TEXT --
            // eboot FUN_000c19e0: `FUN_0016a850(&args, 0x10028, name)` with the box
            // position/size taken from that node (`+0x40/+0x44`, `+0x58/+0x5c`).
            // The plate under it is the custom set's own list-base picture, the one
            // whose four status forms the pack ships as
            //   LIST_BASE_ST_SEL_UNSET / _SET / _NONE / _HAVE
            // (plate + the status badge under it: nothing set / SELECTED / not owned
            // / OWNED). They exist as LAYERS of the PS4 custom AET pack
            // (`PS4_CUSTOM_LIST_BASE_ST_SEL_*`), so they are PLAYED, exactly like the
            // eboot plays its row bases (`FUN_00146880(args, 0x4fb, name, 9, 0)`).
            // The Switch build ships the same pack, so nothing is loaded or replaced.
            //
            // `p_choice_name_c` is the box the port already resolves (fam 4 ->
            // s_nameAX/AY + s_nameAW/AH); the pack authors it in the middle, right
            // under the module name, and that is where the plate has to go.
            {
                // Which of the four forms (the rule, from the PS4 screen):
                //   not purchased            -> LIST_BASE_ST_SEL_NONE  (the VP/price form)
                //   purchased                -> LIST_BASE_ST_SEL_HAVE  (OWNED)
                //   purchased and equipped   -> LIST_BASE_ST_SEL_SET   (SELECTED)
                //   LIST_BASE_ST_SEL_UNSET   is the empty one (never seen in game)
                // All four are the plate WITH the name slot and the status under it,
                // which is exactly this centre name; the plain `LIST_BASE_ST_*`
                // forms are the small badges under the hexagon cards (no plate).
                // Until the port knows owned/equipped per module it uses the
                // common one, OWNED.
                static CardState kNamePlateState = CS_HAVE;
                const char *kNamePlate = CardStatusLayer (kNamePlateState, true);
                static const f32 kNamePlateScale = 1.0f;
                const bool npTop = s_topMenuUp || s_footReqTop;
                const bool npOn = !npTop && s_rowOn;
                // The engine draws the name text on the port's fake anchor
                // (kEntryNameX/Y) because the pack node lives in a comp this build
                // never plays; use the resolved box when there is one, the fake
                // anchor otherwise -- that is where the text actually is.
                const f32 nx = (s_nameSet && s_nameAX > 1.0f) ? s_nameAX : kEntryNameX;
                const f32 ny = (s_nameSet && s_nameAY > 1.0f) ? s_nameAY : kEntryNameY;
                if (!npOn) {
                    if (npTop && s_namePlateId != 0) {
                        aet::Stop (&s_namePlateId);
                        s_namePlateNm[0] = 0;
                        s_namePlateA = 0.0f;
                    }
                } else if (s_namePlateDead) {
                    // already answered 0 once -- the name is not a layer of any
                    // loaded pack, so do not ask again (a failed play per frame is
                    // how this loop used to spin).
                } else if (s_namePlateId == 0 || strcmp (s_namePlateNm, kNamePlate) != 0) {
                    const i32 old = s_namePlateId;
                    const i32 r = aet::PlayLayerAtScale (0x4FB, 9, kNamePlate, 0,
                                                        nx, ny, 1.0f, kNamePlateScale);
                    if (r != 0) {
                        s_namePlateId = r;
                        s_namePlateX = nx;
                        s_namePlateY = ny;
                        s_namePlateA = 1.0f;
                        snprintf (s_namePlateNm, sizeof s_namePlateNm, "%s", kNamePlate);
                        if (old != 0 && old != r) DelayedStop (old, 2);
                    } else {
                        s_namePlateDead = true;
                    }
                    /* WriteLog ("[CHNM] %s -> %d at %.0f,%.0f (nameSet=%d box %.0f,%.0f)\n",
                              kNamePlate, s_namePlateId, nx, ny, (int) s_nameSet,
                              s_nameAW, s_nameAH) */;
                }
                // (No re-play on movement: this plate sits on the CENTRE name, it
                // does not ride a row, and PlayLayerAtScale has no replace form --
                // calling it per frame would stack layers.)

                // ---- the status badge of the module cards ---------------------
                // NOT DRAWN YET. The pack names `PS4_CUSTOM_LIST_BASE_ST_*` come
                // back 0 from every play (the log: [AETF] ... -> 0), i.e. those
                // pictures are NOT layers of the loaded AET pack -- they are
                // SPRITES of the custom sprite set (the DB calls them
                // SPR_PS4_CUSTOM_LIST_BASE_ST_SEL_*), and a sprite can only be
                // drawn through DrawSpr, which is what crashed this build before.
                // The status of a card is therefore taken from the game's own row
                // layer instead: `choice_list_status_mdl_seticn[_sel]`, aliased in
                // mod_ft.cpp to the pack's `choice_list_status_set[_sel]_etc`.
                // (The three states -- not owned / owned / worn -- are decided by
                // the module entry's flag bit 2 and the list's current-row index on
                // PS4; the port does not read those yet.)
            }
        }

        s_charaSelfPlay = false;
        // Nothing static may show through: the engine's own badge layers and its
        // plate carrier (we draw all three plates ourselves now).
        for (int s = 0; s < 3; s++)
            for (int k = 0; k < 4; k++)
                if (s_charaIds[s][k] != 0) AetSetVisible (s_charaIds[s][k], false);
    }
    // The engine's plate carrier (`chara_part_pos`, re-pointed at `chara_02`) is
    // not used any more: all three plates are played by us (see [CHCC]) so they
    // can follow the character type.
    if (s_charaCardId != 0) AetSetVisible (s_charaCardId, false);

    // Plate animation probe: once a second for six seconds, print the live
    // frame/ended state of each row. Motion here is what separates "the art is
    // stuck on the highlighted frame" from "the markers end on that frame".
    {
        static int fdiag = 0;
        fdiag++;
        if (s_loadPhase >= 2 && s_plateIds[0] != 0 && (fdiag % 60) == 0 && fdiag <= 600) {
            for (int i = 0; i < 6; i++) {
                if (s_plateIds[i] != 0) {
                    int id = s_plateIds[i];
                    /* WriteLog ("[CUST] frame %s id=%d f=%.2f ended=%d\n",
                              kPlateNames[i], id, AetGetFrame (id),
                              (int)AetGetEnded (id)) */;
                }
            }
        }
        // (frame sweep removed: it moved the pills, which confounded the
        // alignment check; the idle/highlight question is answered by the
        // action change at the creator funnel, not by frame poking)
        if (false && s_loadPhase >= 2 && s_plateIds[0] != 0 && (fdiag % 30) == 0) {
            for (int i = 0; i < 6; i++) {
                if (s_plateIds[i] == 0) continue;
                AetSetPlay  (s_plateIds[i], false);
                AetSetFrame (s_plateIds[i], (f32)(i * 10));
            }
            static int n = 0;
            if (n < 6) {
                n++;
                for (int i = 0; i < 6; i++)
                    if (s_plateIds[i] != 0)
                        /* WriteLog ("[CUST] sweep %s id=%d want=%.1f now=%.1f\n",
                                  kPlateNames[i], s_plateIds[i], (f32)(i * 10),
                                  AetGetFrame (s_plateIds[i])) */;
            }
        }
    }

    if (s_loadPhase < 2) {
        // Same order as the eboot: ask for both sets every frame until done.
        // NOTE the engine polarity: LoadAetSetFinish / LoadSprSetFinish return
        // 1 while the load is STILL RUNNING and 0 once it is usable (see
        // pvWatch.cpp and pvSel.cpp). Waiting for 1 put us in the play phase on
        // the same tick the load started -- that was the all-zero play line.
        LoadAetSet (1242, &s_custAetName);   // AET_PS4_CUSTOM
        LoadSprSet (3784, &s_custSprName);   // SPR_PS4_CUSTOM
        s_loadTicks++;
        bool aetLoading = LoadAetSetFinish (1242) != 0;
        bool sprLoading = LoadSprSetFinish (3784) != 0;
        if (s_loadTicks == 1 || s_loadTicks % 120 == 0) {
            /* WriteLog ("[CUST] load aetLoading=%d sprLoading=%d tick=%d\n",
                      (int)aetLoading, (int)sprLoading, s_loadTicks) */;
        }
        if (aetLoading || sprLoading) return false;
        s_loadPhase = 2;
        /* WriteLog ("[CUST] sets ready (tick %d)\n", s_loadTicks) */;

        // Which scene ids does the engine's own scene->set table actually know?
        // FUN_001e26c0(manager, sceneId) runs a binary search over it and hands
        // back either the real entry or `defaultSprSetEntry`; the field the play
        // path uses is entry+0x20 (the packed "file<<16|index"). A zero there is
        // exactly what makes FUN_001dea50 fail and PlayAetLayer return 0.
        {
            u64 base = exl::util::GetMainModuleInfo ().m_Total.m_Start;
            u64 mgr  = *(u64 *)(base + 0xCDF520);
            static const i32 kIds[] = { 0x4F8, 0x4F9, 0x4FA, 0x4FB, 0x4FC };
            for (i32 id : kIds) {
                i32 *e = FindSceneEntryRaw (mgr, id);
                if (e == nullptr) {
                    /* WriteLog ("[CUSTE] scene=%X entry=null\n", id) */;
                } else {
                    /* WriteLog ("[CUSTE] scene=%X entry=%p id0=%d packed=%08X\n",
                              id, (void *)e, *(i32 *)((u8 *)e - 8),
                              *(u32 *)((u8 *)e + 0x18)) */;
                }
            }
            // Second manager (DAT_00CDF700, the one PlayAetLayer resolves the
            // packed file id against): is there a live node for file 0x45F?
            u64 lm = *(u64 *)(base + 0xCDF700);
            int visited = 0, found = 0;
            /* WriteLog ("[CUSTT] lmMgr=%p root=%p\n", (void *)lm,
                      lm != 0 ? (void *)*(u64 *)(lm + 0x70) : nullptr) */;
            if (lm != 0) DumpTreeRange (*(u64 *)(lm + 0x70), 0x450, 0x470, &visited, &found);
            /* WriteLog ("[CUSTT] visited=%d found=%d\n", visited, found) */;
        }
    }

    if (s_loadPhase == 2) {
        // AET layering on this engine is decided by priority: 4 draws behind
        // the menu's 3D, 7/8 draw in front of it. That is the whole reason the
        // main menu's backdrop (FUN_0007cab0: prio 4, action 3, index 2) shows
        // Miku on top while every backdrop we played at 7/8 buried her.
        //
        // So: the customize backdrop (cmn_bg01 + style + "__f", the layer
        // FUN_0009abf0 uses) played with the *main menu's* parameters --
        // priority 4, action 3 (Loop), index 2. Same slot relative to 3D,
        // customize art.
        //
        // Chrome is the same call FUN_00073980("menu") makes:
        //   "menu_header" + style  prio 0xE, bare "menu_footer" prio 0xE.
        static const char *kStyle[3] = { "ft", "f", "t" };
        i32 t = (Config::ftTheme >= 0) ? Config::ftTheme : GetThemeValue ();
        if (t < 0 || t > 2) t = 0;
        static char bgName[24], hdrName[24];
        snprintf (bgName,  sizeof bgName,  "cmn_bg01_%s__f", kStyle[t]);
        snprintf (hdrName, sizeof hdrName, "menu_header_%s", kStyle[t]);

        // prio 1: still behind the screen's 3D (the model slot sits above 4 --
        // that band is why 7/8 buried it), but below the game's own menu
        // layers: the customize top-menu list is created at prio 2, so a
        // backdrop at 4 hid the category pills as well.
        if (s_bgPlayId == 0) s_bgPlayId = aet::PlayLayer (0x4F8, 0x4, bgName, 3, 2); // Loop, idx 2
        if (s_hdrId == 0) {
            PlayHeader (hdrName);      // becomes the slot every later header swaps into
            s_hdrId = s_headerId;
        }
        // NO footer here. The screen's own footer is the game's: each customize
        // sub-screen asks for its own footer name, which mod_ft maps onto the
        // PS4 pack's per-screen footers (mdl01_footer / hair01_footer / ...).
        // Playing the main menu's "menu_footer" here as well drew a SECOND,
        // identical footer under the real one.

        static int playTicks = 0;
        playTicks++;
        if (playTicks == 1 || playTicks % 60 == 0) {
            /* WriteLog ("[CUST] play bg=%d hdr=%d theme=%d (t=%d)\n",
                      s_bgPlayId, s_hdrId, (int)t, playTicks) */;
        }
        if (s_bgPlayId != 0 && s_hdrId != 0) s_loadPhase = 3;
    }

    // Top-right preset label: armed only while the top menu's info panel is
    // drawing its value rows (see DrawPresetPlateText).
    {
        u32 t = g_custValueTick;
        if (t != s_topMenuSeen) { s_topMenuSeen = t; s_topMenuStale = 0; }
        else if (s_topMenuStale < 99) s_topMenuStale++;

        const bool topMenu = (s_topMenuStale <= 1);
        s_topMenuUp = topMenu;

        // The preset word on the info plate ("Song Specific" / "Shared Slot
        // A..C") is OUR play, so the engine never hides it when a sub-screen
        // (settings list, button config, ...) replaces the top menu -- that is
        // the "Shared Set A" label that hangs over the settings screen. Show it
        // only while the TOP menu owns the chrome: the footer hook keeps
        // `s_subFooterId` non-zero for exactly as long as a sub-screen
        // (settings list = game01_footer, button config = config02_footer, ...)
        // is in front, and zero again once the top menu's chrome comes back.
        // Hide it only where it must not hang over the settings chrome: the
        // Game/Control list and the Button Config sub-screen. The module /
        // hair / item / SFX screens keep it (the shared-slot indicator belongs
        // there).
        const bool cfgChrome = (strcmp (s_curFooterName, "game01_footer") == 0 ||
                                strcmp (s_curFooterName, "config02_footer") == 0);
        if (s_plateTxtId > 0) AetSetVisible (s_plateTxtId, !cfgChrome);
        // Liveness flag for mod_ft's sub-screen text probe (see its [TXTX]).
        g_custSubScreen = (s_subFooterId != 0) ||
                          strcmp (s_curFooterName, "game01_footer") == 0 ||
                          strcmp (s_curFooterName, "config02_footer") == 0 ||
                          strcmp (s_curFooterName, "config01_footer") == 0;

        // Button Config: the screen creates ctrl_02 / config_ctrl / config_list
        // and stops them one call later (see the s_cfg* block above), so the
        // controller and its row grid never draw. While the config02 footer is
        // up, re-assert the composites the engine itself played. If the screen
        // never played the controller at all, fall back to the pack's own
        // config_ctrl comp (the DualShock base + its line) once the screen has
        // been up for a moment.
        // The Game/Control LIST screen (game01_footer): draw the plate values.
        if (strcmp (s_curFooterName, "game01_footer") == 0) {
            // PS4 logo: the NSW screen never plays its logo layer on this
            // sub-screen (39s_logo appears once, on the customize entry), so the
            // rename above never fires here. Play the PS4 logo_all itself (scene
            // 0x4F9 = the PS4 adv pack, which is the one loaded -- device log:
            // adv_bg_f__f -> 2 while the NSW-only names return 0).
            // The screen's logo is the TITLE logo sprite (the big coloured one
            // on the right), NOT the logo_all composition -- that one is the
            // full-screen boot sequence of SEGA/Crypton/Piapro logos. One sprite
            // per display style (the same 0..2 the headers use).
            {
                static const i32 kTitleSpr[3] = {
                    0xC052,   // SPR_PS4_MENU_CMN_BG_TITLE_FT  (style "ft")
                    0xC054,   // SPR_PS4_MENU_CMN_BG_TITLE_F   (style "f")
                    0xC056,   // SPR_PS4_MENU_CMN_BG_TITLE_T   (style "t")
                };
                int st = CustomizeStyleIdx ();
                if (st < 0 || st > 2) st = 0;
                // TEMP [THM]: what the style looks like at the moment this logo
                // is drawn (the device log shows the value flipping to the FT
                // default after the screen loads, which turns the logo FT).
                if ((s_frm % 60u) == 0u) {
                    /* WriteLog ("[THM] f=%u st=%d game=%d cfg=%d\n",
                              s_frm, st, (int) GetThemeValue (), (int) Config::ftTheme) */;
                }
                diva_ftui::SprArgs l;
                l.id = kTitleSpr[st];
                l.trans = { 1020.0f, 184.0f, 0.0f };
                l.scale = { 0.95f, 0.95f, 1.0f };
                l.color[0] = l.color[1] = l.color[2] = 0xFF;
                l.color[3] = (u8)(CfgEnterFadeDelay (8) * 255.0f);
                l.priority = 2;
                l.resolution_mode_screen = diva_ftui::RESOLUTION_MODE_FHD;
                l.resolution_mode_sprite = diva_ftui::RESOLUTION_MODE_FHD;
                diva_ftui::DrawSpr (&l);
            }

            // The engine does not re-play the row plates on a revisit: it keeps
            // the previous visit's plays alive (the row pass only re-plays on
            // its mode-1 pass, which the cached task skips). If no row play
            // arrived since the arm, drive the intro ourselves -- same names,
            // prios and positions the pass used on the first visit.
            const u32 sincePl = (s_cfgLastPlFrm == 0xFFFFFFFFu) ? 999u
                                                              : ((u32)s_frm - s_cfgLastPlFrm);
            {
                static u32 lastDbg = 0xFFFFFFFFu;
                const u32 df = s_cfgEnterAt != 0 ? (s_frm - s_cfgEnterAt) : 999u;
                if (df <= 2 && lastDbg != s_frm) {
                    lastDbg = s_frm;
                    /* WriteLog ("[PLE] f=%u enterAt=%u df=%u sincePl=%u ids=%d,%d,%d,%d nm=%s\n",
                              s_frm, s_cfgEnterAt, df, sincePl,
                              s_cfgListPlId[0], s_cfgListPlId[1], s_cfgListPlId[2], s_cfgListPlId[3],
                              s_cfgListPlNm[0] ? s_cfgListPlNm[0] : "(null)") */;
                }
            }
            if (s_cfgEnterAt != 0 && (s_frm - s_cfgEnterAt) == 1 && sincePl <= 1) {
                /* WriteLog ("[PLE] self-replay SKIPPED (rows played sincePl=%u)\n", sincePl) */;
            }
            if (s_cfgEnterAt != 0 && (s_frm - s_cfgEnterAt) == 1 && sincePl > 1) {
                s_cfgSelfPlay = true;
                for (int i = 0; i < 8; i++) {
                    if (s_cfgListPlNm[i] == nullptr) continue;
                    const i32 pr = s_cfgListPlPrio[i] != 0 ? s_cfgListPlPrio[i] : 10;
                    const i32 oldId = s_cfgListPlId[i];
                    i32 nid = aet::PlayLayerAtReplacing (0x4FB, pr, s_cfgListPlNm[i], 1 /* st_in..ed_in */,
                                                         s_rowX[i], s_rowY[i], oldId);
                    if (nid == 0) {
                        // No live play to replace (scene was rebuilt): fresh play.
                        nid = aet::PlayLayer (0x4FB, pr, s_cfgListPlNm[i], 1, 0);
                    }
                    /* WriteLog ("[PLE] replay row %d %s prio=%d old=%d -> %d\n",
                              i, s_cfgListPlNm[i], pr, oldId, nid) */;
                    if (nid != 0) s_cfgListPlId[i] = nid;
                    else          s_cfgListPlId[i] = oldId;
                }
                s_cfgSelfPlay = false;
                /* WriteLog ("[CUST] entry: rows self-replayed at %u\n", s_frm) */;
            }
            // The entry plays run the INTRO segment (st_in..ed_in, no loop), so
            // they end on their own ~15 frames in. Swap every row onto the pure
            // st_lp..ed_lp loop before the intro play dies: one slide-in per
            // visit, then the steady list (the earlier st_in..ed_lp + IN_LOOP
            // play looped the intro forever).
            if (s_cfgEnterAt != 0 && (s_frm - s_cfgEnterAt) >= kCfgSlideWinEnd)
                s_cfgCaptureOn = false;   // entry pass is over; scroll plays reuse ids
            if (s_cfgEnterAt != 0 && (s_frm - s_cfgEnterAt) == kCfgSlideWinEnd) {
                s_cfgSelfPlay = true;
                for (int i = 0; i < 8; i++) {
                    if (s_cfgListPlId[i] == 0 || s_cfgListPlNm[i] == nullptr) continue;
                    const i32 old = s_cfgListPlId[i];
                    const i32 nid = aet::PlayLayerReplacing (0x4FB, s_cfgListPlPrio[i],
                                                             s_cfgListPlNm[i], 3, old);
                    if (nid != 0) s_cfgListPlId[i] = nid;
                    /* WriteLog ("[PLE] swap row %d %s old=%d -> %d\n", i, s_cfgListPlNm[i], old, nid) */;
                }
                if (g_cfgCursorId != 0 && g_cfgCursorNm != nullptr) {
                    const i32 old = g_cfgCursorId;
                    g_cfgCursorId = aet::PlayLayerReplacing (0x4FB, 13, g_cfgCursorNm, 3, old);
                    /* WriteLog ("[PLE] swap cursor %s old=%d -> %d\n", g_cfgCursorNm, old, g_cfgCursorId) */;
                }
                s_cfgSelfPlay = false;
            }
            BcfgListValues ();
        } else {
            // Leaving the list: allow the next visit to swap again. Does NOT
            // touch s_cfgEnterAt / the captured play ids -- the footer edge
            // above owns those (clearing here stomped the arm on the entry frame).
            BcfgListSwapReset ();
            CfgArrowsClear (s_cfgArrowsList);
            if (s_cfgDescId != 0) { i32 v = s_cfgDescId; aet::Stop (&v); s_cfgDescId = 0; s_cfgDescRow = -1; }
            if (s_cfgLogoId != 0) { i32 v = s_cfgLogoId; aet::Stop (&v); s_cfgLogoId = 0; }
        }
        BcfgDialogTick ();
        // Self-gated on s_cfgSubOpen: the sub-screens' footer may differ.
        BcfgSubValues ();
        {
            const bool bcfg = (strcmp (s_curFooterName, "config02_footer") == 0);
            static int bcfgTicks = 0;
            static bool bcfgWas = false;
            static bool bcfgReloped = false;
            static bool c01Aligned = false;
            static SndVec3 c01Delta = { 0.0f, 0.0f, 0.0f };
            // Manual placement offset found on device (up/left of the node
            // alignment); applied on top of the live body-to-body delta.
            static constexpr f32 kCtrl01NudgeX = 0.0f, kCtrl01NudgeY = 0.0f;
            static bool anchorsDumped = false;
            static i32 cxLast = -2;       // last row index the cursor was placed for
            static i32 plateSelId = 0;    // config_plate_0N_sel of the selected side button
            if (bcfg) {
                bcfgTicks++;
                // FUN_00743a30 (the value-glyph draw) is wrapped in
                // `if (*(long*)(obj+0x1E0) != 0 && *(int*)(obj+4) != 0)`.
                // That field is the screen's "values changed" pulse; if nothing
                // in our flow sets it, the whole value pass never runs and the
                // right half of every plate stays empty. Assert it while the
                // screen is up so the pass draws the glyphs (our PS4 twins).
                if (s_bcfgPassObj != 0) {
                    static int vgdl = 0;
                    if (vgdl < 6) { vgdl++; /* WriteLog ("[VGD] pulse was %d\n",
                                                     *(volatile i32 *)(s_bcfgPassObj + 4)) */; }
                    *(volatile i32 *)(s_bcfgPassObj + 4) = 1;
                }
                // The plate VALUES: PS4 text sprites at the p_opt_txt_NN_c
                // anchors inside the row comps (see BcfgDrawValues above).
                BcfgDrawValues ();
                if (bcfgTicks == 1) {
                    // Left-hand button plates. The PS4 screen shows the three
                    // all the time (eboot FUN_00678ea0: config_plate_%02d at
                    // prio 10, the current one 11 with its _sel art). MEGA39's
                    // variant asks for the NSW sub_menu_* containers, which no
                    // PS4 pack ships -- so play the pack's own trio here.
                    static const char *const kPlates[3] = {
                        "config_plate_01", "config_plate_02", "config_plate_03" };
                    for (int i = 0; i < 3; i++)
                        s_cfgPlateId[i] = aet::PlayLayer (0x4FB, 10, kPlates[i], 2);
                    // The controller DRAWING. In the PS4 pack the DualShock art
                    // is split: ctrl_01 = ps4_custom_cnt_line02.pic +
                    // ps4_custom_cnt_base.pic (the line texture + body), ctrl_02
                    // = the same body plus the p_cnt_eff anchor grid. MEGA39's
                    // variant only asks for ctrl_02, so the body draws and the
                    // line texture is missing. Play ctrl_01 under it (prio 6,
                    // IN_LOOP like the eboot's own ctrl plays).
                    s_cfgCtrl01Id = aet::PlayLayer (0x4FB, 6, "ctrl_01", 2);
                    /* WriteLog ("[BCF] entry: ctrl01=%d ctrl02=%d config_ctrl=%d cursor=%d list=%d plates=%d/%d/%d\n",
                              (int)s_cfgCtrl01Id, (int)s_cfgCtrl02Id, (int)s_cfgConfigCtrlId,
                              (int)s_cfgCursorId, (int)s_cfgListId,
                              (int)s_cfgPlateId[0], (int)s_cfgPlateId[1], (int)s_cfgPlateId[2]) */;
                }
                if (bcfgTicks == 20 && s_cfgCtrl02Id == 0 && s_cfgConfigCtrlId == 0) {
                    s_cfgConfigCtrlId = aet::PlayLayer (0x4FB, 7, "config_ctrl", 0);
                    /* WriteLog ("[BCF] fallback config_ctrl -> %d\n", (int)s_cfgConfigCtrlId) */;
                }
                // THE SELF-CLOSE. The screen's own inline create hands the
                // engine action NONE (no markers) for ctrl_02 / config_ctrl /
                // config_ctrl_cursor, so the whole panel timeline plays --
                // intro ... and the closing segment at the end. A couple of
                // seconds in the closed frame is what the player sees. The
                // eboot plays these same layers with action 2 (IN_LOOP:
                // st_in -> ed_lp, then loop the open pose), so re-play them
                // through the engine with that action, replacing the instance
                // in place (the anchor map the screen looks into stays the
                // same layer name, so the rows/cursor keep resolving).
                if (!bcfgReloped && s_cfgCtrl02Id != 0 && s_cfgConfigCtrlId != 0) {
                    bcfgReloped = true;
                    const i32 o1 = s_cfgCtrl02Id, o2 = s_cfgConfigCtrlId, o3 = s_cfgCursorId;
                    s_cfgCtrl02Id     = aet::PlayLayerReplacing (0x4FB, 6,  "ctrl_02",            2, o1);
                    s_cfgConfigCtrlId = aet::PlayLayerReplacing (0x4FB, 7,  "config_ctrl",        2, o2);
                    if (o3 != 0)
                        s_cfgCursorId = aet::PlayLayerReplacing (0x4FB, 10, "config_ctrl_cursor", 2, o3);
                    if (s_cfgCtrl02Id == 0)     s_cfgCtrl02Id     = o1;
                    if (s_cfgConfigCtrlId == 0) s_cfgConfigCtrlId = o2;
                    if (s_cfgCursorId == 0)     s_cfgCursorId     = o3;
                    /* WriteLog ("[BCF] relooped ctrl02=%d config_ctrl=%d cursor=%d\n",
                              (int)s_cfgCtrl02Id, (int)s_cfgConfigCtrlId, (int)s_cfgCursorId) */;
                }
                // ctrl_01 carries the controller's line texture, but the pack
                // authors it at the spot of ANOTHER screen (bottom-left in this
                // build). Move the whole layer so its body node
                // ("ps4_custom_cnt_base.pic 2") lands exactly on ctrl_02's body
                // node ("ps4_custom_cnt_base.pic") -- both are the same
                // controller, so the line art then sits on the silhouette.
                if (!c01Aligned && s_cfgCtrl01Id != 0 && s_cfgCtrl02Id != 0) {
                    diva_ftui::AetComposition c02, c01;
                    GetComposition (&c02, (i32)s_cfgCtrl02Id);
                    GetComposition (&c01, (i32)s_cfgCtrl01Id);
                    auto b02 = c02.find (ToLibcxxString ("ps4_custom_cnt_base.pic"));
                    auto b01 = c01.find (ToLibcxxString ("ps4_custom_cnt_base.pic 2"));
                    if (b02 != c02.end () && b01 != c01.end ()) {
                        // Device check (image 65): after the node-based delta the
                        // line art is still a little right/down of the body.
                        // Nudge up-left; both constants are in the 1920x1080
                        // anchor space the pack is authored in.
                        SndVec3 d = { b02->second.position.x - b01->second.position.x + kCtrl01NudgeX,
                                      b02->second.position.y - b01->second.position.y + kCtrl01NudgeY, 0.0f };
                        AetSetPosition ((i32)s_cfgCtrl01Id, &d);
                        c01Delta = d;      // re-applied every frame (see below)
                        c01Aligned = true;
                        /* WriteLog ("[BCF] ctrl_01 aligned by %.1f,%.1f (nodes %.1f,%.1f)\n",
                                  d.x, d.y,
                                  b02->second.position.x - b01->second.position.x,
                                  b02->second.position.y - b01->second.position.y) */;
                    } else {
                        /* WriteLog ("[BCF] ctrl_01 align MISS (%d/%d nodes)\n",
                                  (int)c02.size, (int)c01.size) */;
                    }
                }
                if (s_cfgCtrl01Id     != 0) {
                    AetSetPlay (s_cfgCtrl01Id, true);
                    AetSetVisible (s_cfgCtrl01Id, true);
                    // Ride the backdrop's OPEN animation. config_ctrl slides
                    // into place on entry; a one-shot placement left the line
                    // texture behind (device: the backdrop glides, the
                    // controller does not). Recompute the body-to-body delta
                    // from the LIVE node positions every frame, so the line art
                    // moves exactly with the backdrop and both arrive together.
                    if (s_cfgCtrl02Id != 0) {
                        diva_ftui::AetComposition c02, c01;
                        GetComposition (&c02, (i32)s_cfgCtrl02Id);
                        GetComposition (&c01, (i32)s_cfgCtrl01Id);
                        auto b02 = c02.find (ToLibcxxString ("ps4_custom_cnt_base.pic"));
                        auto b01 = c01.find (ToLibcxxString ("ps4_custom_cnt_base.pic 2"));
                        if (b02 != c02.end () && b01 != c01.end ()) {
                            SndVec3 d = {
                                b02->second.position.x - b01->second.position.x + kCtrl01NudgeX,
                                b02->second.position.y - b01->second.position.y + kCtrl01NudgeY,
                                0.0f };
                            AetSetPosition ((i32)s_cfgCtrl01Id, &d);
                        } else if (c01Aligned) {
                            AetSetPosition ((i32)s_cfgCtrl01Id, &c01Delta);
                        }
                    } else if (c01Aligned) {
                        AetSetPosition ((i32)s_cfgCtrl01Id, &c01Delta);
                    }
                }
                if (s_cfgCtrl02Id     != 0) { AetSetPlay (s_cfgCtrl02Id, true);     AetSetVisible (s_cfgCtrl02Id, true); }
                if (s_cfgConfigCtrlId != 0) { AetSetPlay (s_cfgConfigCtrlId, true); AetSetVisible (s_cfgConfigCtrlId, true); }
                for (int i = 0; i < 3; i++)
                    if (s_cfgPlateId[i] != 0) AetSetVisible (s_cfgPlateId[i], true);

                // One-shot anchor table dump: positions of every cursor and plate node
                // in config_ctrl, so the row-index -> anchor mapping can be
                // checked against the device.
                if (!anchorsDumped && s_cfgConfigCtrlId != 0) {
                    anchorsDumped = true;
                    diva_ftui::AetComposition dc;
                    GetComposition (&dc, (i32)s_cfgConfigCtrlId);
                    for (int i = 1; i <= 20; i++) {
                        char n[40];
                        snprintf (n, sizeof n, "p_config_ctrl_cursor%02d_c", i);
                        auto it = dc.find (ToLibcxxString (n));
                        if (it != dc.end ())
                            /* WriteLog ("[BCFX] %s = %.1f,%.1f\n", n,
                                      it->second.position.x, it->second.position.y) */;
                        else
                            /* WriteLog ("[BCFX] %s MISS\n", n) */;
                    }
                    for (int i = 1; i <= 16; i++) {
                        char n[40];
                        snprintf (n, sizeof n, "p_config_ctrl%02d_%s", i, i <= 8 ? "rc" : "lc");
                        auto it = dc.find (ToLibcxxString (n));
                        if (it != dc.end ())
                            /* WriteLog ("[BCFX] %s = %.1f,%.1f\n", n,
                                      it->second.position.x, it->second.position.y) */;
                    }
                    /* WriteLog ("[BCFX] config_ctrl nodes=%d\n", (int)dc.size) */;
                }

                // Cursor. The NSW pass moves config_ctrl_cursor by resolving
                // `p_config_ctrl_cursorNN_c` inside the row's own layer, and
                // that layer is an NSW-only name whose play fails -- so the
                // lookup is skipped and the cursor stays wherever it was
                // created ("floats"). The anchors themselves ship in the PS4
                // pack, inside config_ctrl, so resolve them there and move the
                // layer with the engine's own SetPosition.
                if (s_cfgCursorId != 0 && s_cfgConfigCtrlId != 0 && s_bcfgCursorIdx >= 0) {
                    const bool changed = (s_bcfgCursorIdx != cxLast);
                    if (changed) {
                        cxLast = s_bcfgCursorIdx;
                        if (plateSelId != 0) { aet::Stop (&plateSelId); plateSelId = 0; }
                        if (s_bcfgCursorIdx <= 2) {
                            // The three LEFT plates come first in the screen's
                            // row order (NSW sub_menu_Initialize/_comp/_return;
                            // eboot handles indices 0..2 in FUN_00678ea0). PS4
                            // does not use a cursor layer for them -- the plate
                            // itself is re-played with its _sel art at prio 11.
                            char pnm[32];
                            snprintf (pnm, sizeof pnm, "config_plate_%02d_sel",
                                      (int)s_bcfgCursorIdx + 1);
                            plateSelId = aet::PlayLayer (0x4FB, 11, pnm, 2);
                            /* WriteLog ("[BCX] idx=%d plate %s -> %d\n",
                                      (int)s_bcfgCursorIdx, pnm, (int)plateSelId) */;
                        }
                    }
                    if (s_bcfgCursorIdx <= 2) {
                        AetSetVisible ((i32)s_cfgCursorId, false);
                    } else {
                        // Position is re-asserted EVERY frame, not only on a row
                        // change: the screen's own row pass writes the cursor
                        // transform again each frame (from ITS anchor, which for
                        // the last rows sits two rows up), so a one-shot
                        // placement was overwritten for a frame -- that is the
                        // "blink two buttons back".
                        AetSetVisible ((i32)s_cfgCursorId, true);
                        diva_ftui::AetComposition comp;
                        diva_ftui::GetComposition (&comp, (i32)s_cfgConfigCtrlId);
                        char cnm[40], rnm[40];
                        // The pack numbers its cursor anchors 01..20, one per
                        // controller row (p_config_ctrlNN_rc/lc); the NS table
                        // was authored for the NSW pack, whose cursors stop at
                        // 12 and are re-used for the right-hand rows. The ROW's
                        // own number is the reliable key.
                        static const int kRowToCursor[] = {
                            0, 0, 0,    // 0..2 = the three side plates
                            1, 2,       // 3,4   L2, L1
                            3, 4, 5, 6, // 5..8  left column
                            9, 10,      // 9,10  R2, R1
                            11, 12, 13, 14,
                        };
                        int cn = (s_bcfgCursorIdx < 15)
                                     ? kRowToCursor[s_bcfgCursorIdx] : -1;
                        if (cn <= 0) cn = (int)s_bcfgCursorIdx - 2;
                        snprintf (cnm, sizeof cnm, "p_config_ctrl_cursor%02d_c", cn);
                        snprintf (rnm, sizeof rnm, "p_config_ctrl%02d_%s", cn,
                                  cn <= 8 ? "rc" : "lc");
                        auto it = comp.find (ToLibcxxString (cnm));
                        auto ir = comp.find (ToLibcxxString (rnm));
                        // Accept the cursor anchor only when it sits on its own
                        // row (same Y, X within the column); otherwise place the
                        // cursor on the row's plate anchor with the column's
                        // fixed X offset (left column -80, right column +80).
                        bool ok = (it != comp.end ());
                        if (ok && ir != comp.end ()) {
                            const f32 dx = it->second.position.x - ir->second.position.x;
                            const f32 dy = it->second.position.y - ir->second.position.y;
                            if (dy * dy > 60.0f * 60.0f || dx * dx > 200.0f * 200.0f) ok = false;
                        }
                        SndVec3 p = { 0.0f, 0.0f, 0.0f };
                        const char *via = nullptr;
                        if (ok) {
                            p.x = it->second.position.x; p.y = it->second.position.y;
                            via = cnm;
                        } else if (ir != comp.end ()) {
                            const f32 side = (ir->second.position.x < 1000.0f) ? -80.0f : 80.0f;
                            p.x = ir->second.position.x + side; p.y = ir->second.position.y;
                            via = rnm;
                        }
                        if (via != nullptr) {
                            AetSetPosition ((i32)s_cfgCursorId, &p);
                            if (changed)
                                /* WriteLog ("[BCX] idx=%d %s -> %.1f,%.1f\n",
                                          (int)s_bcfgCursorIdx, via, p.x, p.y) */;
                        } else if (changed) {
                            /* WriteLog ("[BCX] idx=%d %s/%s MISS (nodes=%d)\n",
                                      (int)s_bcfgCursorIdx, cnm, rnm, (int)comp.size) */;
                        }
                    }
                }
                // config_list is deliberately NOT re-shown: it is the bottom
                // plate the screen opens once a button is being configured, and
                // forcing it put it on the initial screen as well.

            } else {
                if (s_dlgOn) BcfgDialogStop ();
                s_dlgArm = false;
                s_dlgCooldown = 0;
                CfgArrowsClear (s_cfgArrowsBcfg);
                if (bcfgWas) {
                    for (int i = 0; i < 3; i++)
                        if (s_cfgPlateId[i] != 0) AetSetVisible (s_cfgPlateId[i], false);
                    s_cfgPlateId[0] = s_cfgPlateId[1] = s_cfgPlateId[2] = 0;
                    if (s_cfgCtrl01Id != 0) { AetSetVisible (s_cfgCtrl01Id, false); s_cfgCtrl01Id = 0; }
                    // Drop the ctrl_02 / config_ctrl / cursor handles too.  They
                    // are the ones the entry "relope" (PlayLayerReplacing) uses,
                    // and it fires the moment both are non-zero -- so a stale
                    // value left over from the previous visit made the *second*
                    // entry replace a dead handle on frame 1 and the engine
                    // aborted (User Break).  Zero them here so the screen's own
                    // inline create re-plays them fresh and relope waits for it.
                    s_cfgCtrl02Id     = 0;
                    s_cfgConfigCtrlId = 0;
                    s_cfgCursorId     = 0;
                }
                bcfgTicks = 0;
                bcfgReloped = false;
                c01Aligned = false;
                anchorsDumped = false;
                if (plateSelId != 0) { aet::Stop (&plateSelId); plateSelId = 0; }
                cxLast = -2;
            }
            bcfgWas = bcfg;
        }

        // Pack ART again (no drawn text). Index = slot + 2, which is what the
        // screen showed when the plate read "Settings / Song Specific / B / C"
        // for the four states -- i.e. every state except the per-song one was
        // right, and the per-song layer is the one to move.
        //
        // The log prints, on entry, the five layer names, and then one line per
        // slot change with the index that was played -- so the word on screen can
        // be matched to a layer number directly:
        //     [PLATE] layers: info_set_txt01 .. info_set_txt05
        //     [PLATE] slot=0 -> info_set_txt02 id=123
        (void)g_custValueTick;
        (void)topMenu;
        static bool s_plateListed = false;
        if (!s_plateListed) {
            s_plateListed = true;
            /* WriteLog ("[PLATE] layers: info_set_txt01(01) info_set_txt02(02) info_set_txt03(03) "
                      "info_set_txt04(04) info_set_txt05(05)\n") */;
        }
        int slot = 0;
        u8 *save = (u8 *)diva_ftui::GetSaveData ();
        if (save != nullptr) {
            int v = *(i32 *)(save + 0x151e08);
            if (v >= 0 && v <= 3) slot = v;
        }
        s_plateTxtDrawn = false;
        if (slot != s_plateTxtSlot) {
            s_plateTxtSlot = slot;
            if (s_plateTxtId != 0) { aet::Stop (&s_plateTxtId); s_plateTxtId = 0; }
            // PS4 eboot FUN_00673210 owns this: the three shared slots are
            // info_set_txt02/03/04 (`state + 2`) and the per-song preset takes a
            // separate branch that plays info_set_txt05.  info_set_txt01 is the
            // eboot's own fourth state (its "Settings" plate) and is not reachable
            // from this menu, so it must never be played here.
            static const char *kPlateWord[4] = { "SongSpecific", "SlotA", "SlotB", "SlotC" };
            // Back to what the screen had: slots 0/1/2 keep their previous arts
            // (info_set_txt02/03/04) and ONLY slot 3 moves -- to info_set_txt01,
            // which is exactly what the PS4 eboot does for its last state
            // (state >= 3 -> "info_set_txt01" in FUN_00673210).
            int idx = (slot < 3) ? slot + 2 : 1;
            char nm[24];
            snprintf (nm, sizeof nm, "info_set_txt%02d", idx);
            s_plateTxtId = aet::PlayLayer (0x4FB, 0x10, nm, 2);   // IN_LOOP
            /* WriteLog ("[PLATE] slot=%d (%s) -> %s id=%d\n", slot, kPlateWord[slot], nm, s_plateTxtId) */;
        }
    }

    // ---- the plate under every module card's NAME --------------------------
    // Sprites, and that is the eboot's own path: PS4 FUN_000c19e0 draws one
    // plate sprite per row (id from the row record, prio 9, position/scale from
    // the list widget) and the engine on THIS screen already draws the card
    // backings the same way (device log: [SPRID] 0xB896 / 0xB89E =
    // SPR_PS4_CUSTOM_LIST_BASE_BG_ETC / _SEL_ETC). The AET pack has no layer for
    // these plates -- only their .pic textures -- so a sprite is the only path.
    // One per card, with the card's OWN live transform and alpha, so it moves,
    // scales and fades exactly with the ring: (s_cardX/Y/S/A are captured from
    // the engine's sprite block every frame).
    //   SPR_PS4_CUSTOM_LIST_BASE_ST_HAVE     = 0xB894  (plate + OWNED)
    //   SPR_PS4_CUSTOM_LIST_BASE_ST_SEL_HAVE = 0xB89C  (same, cursor card)
    // Status is HAVE everywhere for now; NONE/SET come with the owned/equipped
    // read (the eboot's FUN_000b42d0 / task+0x1148).
    if (s_loadPhase >= 2) {
        // Settle test for the CURSOR card, computed before anything is drawn:
        // the named plate AND the engine's name text (the fake name anchor,
        // whose opacity we drive below) only show once it stops moving.
        {
            int ci = s_cardCursorIdx;
            static f32 lx = -1e9f, ly = -1e9f;
            if (ci >= 0 && ci < 24 && s_cardStamp[ci] >= s_frm - 1) {
                f32 x = s_cardX[ci], y = s_cardY[ci];
                s_cursorMoving = (lx > -1e8f) && ((x - lx > 1.5f) || (lx - x > 1.5f) ||
                                                   (y - ly > 1.5f) || (ly - y > 1.5f));
                lx = x; ly = y;
            } else {
                s_cursorMoving = true;   // no cursor data -> nothing to show yet
            }
        }
        int drawn = 0;
        for (int i = 0; i < 24; i++) {
            if (!s_cardOk[i] || s_cardA[i] == 0) continue;
            if (s_cardStamp[i] < s_frm - 1) continue;   // this card is not on screen
            // Statuses only for the cards 1..5 from the centre; the ring size is
            // measured per frame because the Extra Character / Random categories
            // hold fewer than 17 cards.
            {
                const int ci0 = s_cardCursorIdx;
                if (ci0 >= 0) {
                    int live = 0;
                    for (int k = 0; k < 24; k++)
                        if (s_cardOk[k] && s_cardStamp[k] == (i32) s_frm) live++;
                    const int N = (live >= 3 && live <= 24) ? live : 17;
                    int dd;
                    if (s_ringKind >= 2) { dd = i - ci0; if (dd < 0) dd = -dd; }
                    else {
                        const int si = (i <= 4) ? i : (N + 4 - i);
                        const int sc2 = (ci0 <= 4) ? ci0 : (N + 4 - ci0);
                        dd = si - sc2; if (dd < 0) dd = -dd;
                        const int wr = N - dd; if (wr < dd) dd = wr;
                    }
                    if (dd > 5) continue;
                }
            }
            diva_ftui::SprArgs a;
            // The plate is drawn ONLY for the card the engine marks as cursor
            // (ST_SEL) or for real side cards (ST). Anything else -- a stale
            // slot, or a second entry landing on the cursor -- gets nothing,
            // which is what put a SECOND plate on the selected card.
            // Only the index the engine marks as cursor gets the named plate.
            // (The old `s_cardCur[i]` skip kept a card OUT for ever once it had
            // been the cursor -- that was the flicker when scrolling right.)
            // `cur` must come from the SAME frame as the geometry: the old
            // comparison against s_cardCursorIdx was a frame stale when the
            // display callback ran before the sprite pass, so while scrolling
            // RIGHT the named plate hopped between two cards (flicker); left
            // happened to land on a settled index.
            const bool cur = (s_cardCurStamp[i] == s_cardStamp[i]);
            // The state is the screen's own (CardSetState, fed by the row
            // builders): 0 NONE / 1 HAVE / 2 SET, with a separate id per form.
            // HAVE for now: the ownership read is not trustworthy yet (device
            // showed NONE for cards that are plainly owned). Verified ids:
            //   ST_HAVE 0xB894 / SEL 0xB89C, ST_NONE 0xB895 / SEL 0xB89D,
            //   ST_SET  0xB891 / SEL 0xB899   (AET pack name->id table).
            // OWNED comes straight from the save for the row's id (record +0x00
            // = the module/item id, see [REC]): the engine's own unlock test,
            // FUN_000c8670, is the same one the rest of the port uses. The ids
            // are the pack's own: ST_HAVE 0xB894 / ST_NONE 0xB895, cursor
            // 0xB89C / 0xB89D.
            // Record +0x00 is the row's SLOT in the screen's own vector, not a
            // DB id ([REC] showed 0x2A = 42 for "Megurine Luka", which is an
            // index). Resolve slot -> entry -> DB id -> save, exactly the way
            // the screen's own row builders do it.
            // The row's DB id is record +0x6C ([REC] dump: 0x24D for
            // "Megurine Luka" = 589, 0x574 = 1396 for the item row), NOT +0x00
            // (that is the list slot) and not +0x74 (the icon sprite).
            bool owned = false;
            i32 price = 0;
            {
                u64 rec = s_cardRec[i];
                if (rec != 0) {
                    // Each ring keeps its OWN id and its OWN save table, the same
                    // pair its own engine builder uses:
                    //   module  id +0x00 -> FindModule      (0xc8c30)
                    //   item    id +0x00 -> FindCstmItem    (0xc8870)
                    //   hair    id +0x54 -> FindHairstyle   (0xc8850)
                    const i32 id = (s_ringKind >= 3)
                                       ? *(const i32 *)((const u8 *) rec + 0x54)
                                       : *(const i32 *)((const u8 *) rec + 0x00);
                    if (id >= 0) {
                        void *save = GetSaveData ();
                        void *ent;
                        if (s_ringKind >= 3)      ent = FindHairstyle (save, (u32) id);
                        else if (s_ringKind == 2) ent = FindCstmItem (save, (u32) id);
                        else                      ent = FindModule (save, (u32) id);
                        if (ent != nullptr && CheckModuleUnlocked (ent)) owned = true;
                        // The PRICE lives in the row entry at +0x98: the icon
                        // pass FUN_00796450 calls the stock cost drawer
                        // FUN_00796990(screen, *(int*)(row + 0x98), ...) and
                        // that drawer's first act is clamp(price, 0..9999)
                        // (0x7969cc: movz w8,#0x270f). +0x32C was the cursor
                        // index, not money.
                        // Price exists for MODULES only. The hair ring hands its
                        // own cost drawer a literal 0 (`str wzr,[sp,#560]` at
                        // 0x77dc14/0x77dc7c before `ldr w1,[sp,#560]`), so there
                        // is no hair price in this build; +0x98 there is a flag
                        // (that is the "1" that used to show). Items have no
                        // module price either.
                        if (s_ringKind <= 2) {
                            // Modules AND items keep the price in the row entry's
                            // +0x98 (it read right for items already).
                            const i32 sp = *(const i32 *)((const u8 *) rec + 0x98);
                            if (sp > 0 && sp < 10000) price = sp;
                        } else {
                            // Hair/items: the price is the `+0x98` field of the
                            // DB entry the ring's own code resolves with
                            // DivaDbLookup(dbMgr, *(int*)(row+0x54), out) -- see
                            // 0x77dcac..0x77dcb0 and the drawer's sp+560 =
                            // 0x198(buf) + 0x98.
                            const i32 did = *(const i32 *)((const u8 *) rec + 0x54);
                            if (did >= 0) {
                                static u8 dbBuf[0x1A0];
                                void *mgr = DivaDbMgr ();
                                if (mgr != nullptr) {
                                    memset (dbBuf, 0, sizeof dbBuf);
                                    DivaDbLookup (mgr, (u32) did, dbBuf);
                                    const i32 sp = *(const i32 *) (dbBuf + 0x98);
                                    if (sp > 0 && sp < 10000) price = sp;
                                }
                            }
                        }
                    }
                }
            }
            auto matchPseudoName = [] (const u8 *b, int len) -> bool {
                if (!b || len <= 0) return false;
                for (int k = 0; k + 6 <= len; k++) {
                    const char *q = (const char *)(b + k);
                    if (((q[0] == 'R' || q[0] == 'r') && (q[1] == 'a' || q[1] == 'A') &&
                         (q[2] == 'n' || q[2] == 'N') && (q[3] == 'd' || q[3] == 'D') &&
                         (q[4] == 'o' || q[4] == 'O') && (q[5] == 'm' || q[5] == 'M')) ||
                        ((q[0] == 'D' || q[0] == 'd') && (q[1] == 'e' || q[1] == 'E') &&
                         (q[2] == 'f' || q[2] == 'F') && (q[3] == 'a' || q[3] == 'A') &&
                         (q[4] == 'u' || q[4] == 'U') && (q[5] == 'l' || q[5] == 'L')))
                        return true;
                    // JP: はずす (Remove, 9 bytes)
                    if (k + 9 <= len &&
                        b[k] == 0xE3 && b[k+1] == 0x81 && b[k+2] == 0xAF &&
                        b[k+3] == 0xE3 && b[k+4] == 0x81 && b[k+5] == 0x9A &&
                        b[k+6] == 0xE3 && b[k+7] == 0x81 && b[k+8] == 0x99) return true;
                    // JP: ランダム (Random, 12 bytes)
                    if (k + 12 <= len &&
                        b[k] == 0xE3 && b[k+1] == 0x83 && b[k+2] == 0xA9 &&
                        b[k+3] == 0xE3 && b[k+4] == 0x83 && b[k+5] == 0xB3 &&
                        b[k+6] == 0xE3 && b[k+7] == 0x83 && b[k+8] == 0x80 &&
                        b[k+9] == 0xE3 && b[k+10] == 0x83 && b[k+11] == 0xA0) return true;
                    // JP: おまかせ (12 bytes)
                    if (k + 12 <= len &&
                        b[k] == 0xE3 && b[k+1] == 0x81 && b[k+2] == 0x8A &&
                        b[k+3] == 0xE3 && b[k+4] == 0x81 && b[k+5] == 0xBE &&
                        b[k+6] == 0xE3 && b[k+7] == 0x81 && b[k+8] == 0x8B &&
                        b[k+9] == 0xE3 && b[k+10] == 0x81 && b[k+11] == 0x9B) return true;
                    // JP: デフォルト (Default, 15 bytes)
                    if (k + 15 <= len &&
                        b[k] == 0xE3 && b[k+1] == 0x83 && b[k+2] == 0x87 &&
                        b[k+3] == 0xE3 && b[k+4] == 0x83 && b[k+5] == 0x95 &&
                        b[k+6] == 0xE3 && b[k+7] == 0x82 && b[k+8] == 0xA9 &&
                        b[k+9] == 0xE3 && b[k+10] == 0x83 && b[k+11] == 0xAB &&
                        b[k+12] == 0xE3 && b[k+13] == 0x83 && b[k+14] == 0x88) return true;
                    // JP: に合わせる (15 bytes)
                    if (k + 15 <= len &&
                        b[k] == 0xE3 && b[k+1] == 0x81 && b[k+2] == 0xAB &&
                        b[k+3] == 0xE5 && b[k+4] == 0x90 && b[k+5] == 0x88 &&
                        b[k+6] == 0xE3 && b[k+7] == 0x82 && b[k+8] == 0x8F &&
                        b[k+9] == 0xE3 && b[k+10] == 0x81 && b[k+11] == 0x9B &&
                        b[k+12] == 0xE3 && b[k+13] == 0x82 && b[k+14] == 0x8B) return true;
                }
                return false;
            };
            bool isRnd = false;
            if (IsAppPtr (s_cardRec[i])) {
                const u8 *rb = (const u8 *) s_cardRec[i];
                const i32 rawId = *(const i32 *) rb;
                const i32 dbId  = (s_ringKind >= 3)
                                      ? *(const i32 *) (rb + 0x54)
                                      : rawId;
                void *ent = nullptr;
                if (dbId >= 0) {
                    void *save = GetSaveData ();
                    if (s_ringKind >= 3)      ent = FindHairstyle (save, (u32) dbId);
                    else if (s_ringKind == 2) ent = FindCstmItem  (save, (u32) dbId);
                    else                      ent = FindModule    (save, (u32) dbId);
                }

                if (rawId < 0 || dbId < 0 || ent == nullptr) {
                    isRnd = true;
                } else if (s_ringKind >= 3) {
                    const u32 set = *(const u32 *) (rb + 0x50);
                    const u32 sid = *(const u32 *) (rb + 0x30);
                    if (set == 0xFFFFFFFFu || Ps4RandomHairThumb (sid) != 0)
                        isRnd = true;
                }
            }
            if (isRnd && !cur) continue;
            // Three states, exactly like the row helpers' CardSetState:
            //   2 = SET  (this row is what is currently WORN)  -> ST_SET / SEL_SET
            //   1 = HAVE (owned)                               -> ST_HAVE / SEL_HAVE
            //   0 = NONE (locked)                              -> ST_NONE / SEL_NONE
            // The worn id lives on the screen: modules at +0x2C, hair and
            // items at +0x34 (that is where the port's own helpers compare).
            {
                // Equipped is decided by each ring's own hook, with the engine's
                // test (row item index == *(screen+0x2C)) -- comparing record ids
                // never matched, which is why SET never appeared.
                //
                // s_cardEq2 is filled ONLY by the hair plate hook (its screen
                // keeps the worn index at a different offset). It is keyed by
                // ring SLOT, not row, and the ring's centre slot is reused by
                // every row as the list scrolls -- OR-ing it into the module and
                // item rings made whatever sat in that slot look SELECTED. So it
                // is trusted for the hair ring only.
                const bool equipped = s_cardEq[i];
                const int st = equipped ? 2 : (owned ? 1 : 0);
                s_cardState[i] = st;
                a.id = cur ? (st == 2 ? 0xB899u : st == 1 ? 0xB89Cu : 0xB89Du)
                           : (st == 2 ? 0xB891u : st == 1 ? 0xB894u : 0xB895u);
            }
            if (isRnd) a.id = 0xC76Eu;   // UNSET plate under the cursor
            // The cursor plate (312x96 at scale 1) is anchored on its LEFT edge:
            // -156 centres it on the card. Every SIDE badge is placed by the
            // pack's own p_choice_statusNN_c anchor instead of a tuned constant:
            // those nodes live in the same comp as the card anchors (which are
            // what put the ring where it is), so they follow the arc and the
            // per-row scale exactly -- the reason a hand-tuned offset kept
            // drifting worse with every card away from the cursor.
            // Fallback (anchor missing): the last device-tuned constants.
            f32 px, py, ps;
            if (cur) {
                px = s_cardX[i] - 156.0f;
                py = s_cardY[i] + 96.0f * s_cardS[i];
                ps = s_cardS[i];
            } else if (i < 17 && s_statusAnchor[i].ok) {
                px = s_statusAnchor[i].x;
                py = s_statusAnchor[i].y;
                ps = s_statusAnchor[i].sx;
            } else {
                // Pure scale-proportional offset. Calibrated from the last good
                // read: with the OLD formula (-156*s+111, 96*s-37) the near
                // cards were right -- and their live scale is ~0.9, not 0.75.
                // So the whole vector is re-expressed per unit of scale:
                //     x = -33*s - 2   (the -2 is the last left nudge)
                //     y = +55*s
                // Every card then keeps the same placement relative to its own
                // icon, which is what the far ones were losing.
                // Module ring: follow the card's own scale (it reads right).
                // Items/hair draw their icons at a much smaller uniform scale,
                // so their badges get the module-size multiplier and a deeper
                // drop instead of the icon-tailored numbers.
                ps = s_cardS[i];
                f32 yo = 55.0f, xo = -33.0f;
                if (s_ringKind >= 2) { ps *= 1.0f; }   // was 1.25
                px = s_cardX[i] + xo * ps - 13.0f;
                py = s_cardY[i] + yo * ps + 2.0f;
            }
            // The named plate belongs to a SETTLED cursor only: until the ring
            // stops on the centre entry, no name text and no named plate.
            // NOTHING is drawn for the cursor card until the ring settles --
            // no named plate AND no plain badge (as asked).
            if (cur && s_cursorMoving) continue;
            a.trans = { px, py, 0.0f };
            a.scale = { ps, ps, 1.0f };
            a.color[0] = a.color[1] = a.color[2] = 0xFF;
            a.color[3] = s_cardA[i];
            // The icons form a ladder by ring distance (15 at the cursor, -2 a
            // step), so the pl8tes must ride the SAME ladder: a flat band left
            // the far ones under their own sprite. Side badge = its own icon +1;
            // the cursor plate = 15, i.e. level with its icon and submitted
            // after it, which puts it over the icon and over the name text (0xE).
            // Ladder as before (its own icon + 1); only the cards at the FAR
            // end -- 4 or more from the cursor -- dive under the neighbour
            // hexagon plates, which is what was asked.
            // Match the ENGINE's own banding instead of inventing numbers:
            // the ring draws every card at just two priorities (14 cursor, 10
            // the rest) -- the hexagons and the icons that read correctly.
            // A badge therefore takes its OWN card's band (s_cardP, which our
            // hooks keep as the ladder), so it can never climb over a
            // neighbour's hexagon/icon; the cursor's named plate sits one step
            // above its icon (the name text is engine-drawn in the same pass).
            // icon+1 per drum step, but WITHOUT the icon ladder's floor: at
            // 6..8 slots out the icons all sit on the floor (5) and their
            // badges collapsed onto one priority and painted over each other.
            // Straight from the distance each badge keeps its own step.
            // The centre and the first three slots keep the icon+1 rule (that
            // is the part that read right); only the far end -- 4 or more from
            // the cursor -- drops into the thin band above the backdrop band,
            // so there the neighbours' hexagons cover the status instead of it
            // sticking out over them.
            // 17:31 rule: badge = its own icon + 1.
            a.priority = s_cardP[i] + 1;
            a.resolution_mode_screen = diva_ftui::RESOLUTION_MODE_FHD;
            a.resolution_mode_sprite = diva_ftui::RESOLUTION_MODE_FHD;
            diva_ftui::DrawSpr (&a);
            drawn++;

            // ---- Pack badge (Future Sound / Colorful Tone) over the card ----
            // The pack's own emblem sprites, on the same band as the status
            // badge so it sits in front of the module/hair card: PACK_F
            // 0xB892 / PACK_T 0xB893, the cursor card's SEL forms 0xB89A /
            // 0xB89B. Only the two rings that have packs (modules and the
            // hairstyles bound to them) draw it; items stay neutral.
            if (s_ringKind == 1 || s_ringKind >= 3) {
                const u32 pk = CardPackBits (i);
                if (pk == 8 || pk == 4) {
                    diva_ftui::SprArgs b;
                    b.id = cur ? (pk == 8 ? 0xB89Au : 0xB89Bu)
                               : (pk == 8 ? 0xB892u : 0xB893u);
                    // Aligned with the status/name plate, then nudged by eye on device:
                    // the selected card's emblem 74 px left / 34 px up from that
                    // line, the side cards' 34 px left / 22 px up.
                    const f32 nx = cur ? 74.0f : 34.0f;
                    const f32 ny = cur ? 34.0f : 22.0f;
                    b.trans = { s_cardX[i] - 42.0f * ps - nx, py - 8.0f * ps - ny, 0.0f };
                    b.scale = { ps, ps, 1.0f };
                    b.color[0] = b.color[1] = b.color[2] = 0xFF;
                    b.color[3] = s_cardA[i];
                    b.priority = a.priority;
                    b.resolution_mode_screen = diva_ftui::RESOLUTION_MODE_FHD;
                    b.resolution_mode_sprite = diva_ftui::RESOLUTION_MODE_FHD;
                    diva_ftui::DrawSpr (&b);
                    static int pb = 0;
                    if (pb < 12) { pb++; /* WriteLog ("[PKB] i=%d cur=%d pk=%u pos=%.0f,%.0f sc=%.2f\n",
                                                   i, (int) cur, pk, b.trans.x, b.trans.y, b.scale.x) */; }
                }
            }

            // ---- PRICE DIGITS on the NONE form ---------------------------
            // The eboot (FUN_000c3a50) draws the price for the row under the
            // cursor when it is not owned: one SPRITE per digit, ids
            // 0xB8F0+digit (table DAT_00854f70), anchors p_choice_numNN_c,
            // prio 0xB. That pack uses 10 digit sprites; here they are drawn
            // relative to the plate, since this build resolves none of the
            // p_choice_numNN_c anchors ([CANA] 0/17).
            if (cur) {
                static int plg = 0;
                if (plg < 40) {
                    plg++;
                    /* WriteLog ("[PRICE] i=%d st=%d price=%d d0=%d d1=%d d2=%d pos0=%.0f,%.0f sc0=%.2f\n",
                              i, (int) s_cardState[i], price,
                              s_digitAnchor[0].ok, s_digitAnchor[1].ok, s_digitAnchor[2].ok,
                              s_digitAnchor[0].x, s_digitAnchor[0].y, s_digitAnchor[0].sx) */;
                }
            }
            if (cur && s_cardState[i] == 0 && !isRnd) {   // Random/Default rows have no price
                if (price > 9999 || price < 0) price = 0;   // the stock drawer clamps at 9999
                if (price > 0) {
                    char dg[8];
                    int nd = 0;
                    do { dg[nd++] = (char)('0' + price % 10); price /= 10; } while (price > 0);
                    f32 dx0 = px + 120.0f * ps;   // fallback start of the number
                    const f32 xsh = (nd > 3) ? 34.0f : 0.0f;   // 4+ digits: one digit width left
                    for (int k = 0; k < nd; k++) {
                        diva_ftui::SprArgs d2;
                        d2.id    = (u32)(0xB8F0 + (dg[nd - 1 - k] - '0'));
                        // The AET nodes the stock drawer uses, per digit; the
                        // hand-tuned line is only for the (rare) miss.
                        if (k < 6 && s_digitAnchor[k].ok) {
                            d2.trans = { s_digitAnchor[k].x, s_digitAnchor[k].y, 0.0f };
                            d2.scale = { s_digitAnchor[k].sx, s_digitAnchor[k].sy, 1.0f };
                            d2.color[3] = (u8) (s_digitAnchor[k].op * 255.0f);
                        } else {
                            // Device-tuned: X back to the plate's own line,
                            // 40 px lower; priority one step above the plate.
                            // Digit is 34x44: an extra digit slides the number 6 px left.
                            d2.trans = { dx0 + (f32) k * 34.0f * ps - xsh, py + 2.0f * ps + 69.0f, 0.0f };
                            d2.scale = { ps, ps, 1.0f };
                            d2.color[3] = s_cardA[i];
                        }
                        d2.attr = 0x200000;   // the eboot's price digits (FUN_000c3a50: local_154 = 0x200000)
                        d2.color[0] = d2.color[1] = d2.color[2] = 0xFF;
                        // One step ABOVE the badge/plate (which is at a.priority)
                        // so nothing of the plate can cover the number.
                        d2.priority = a.priority + 1;
                        d2.resolution_mode_screen = diva_ftui::RESOLUTION_MODE_FHD;
                        d2.resolution_mode_sprite = diva_ftui::RESOLUTION_MODE_FHD;
                        diva_ftui::DrawSpr (&d2);
                    }
                }
            }
        }
        // The engine draws the module/chara NAME as text on the fake anchor;
        // hide it until the ring settles (same gate as the named plate).
        s_fakeNameAnchor.opacity = s_cursorMoving ? 0.0f : 1.0f;
        static int plog = 0;
        {
            // Screen probe: is our ring hook even RUNNING on this list? The
            // module ring and the hair/item rings are different engine
            // functions, and only the module one is hooked so far.
            static u32 lastCalls = 0;
            static int f60 = 0;
            if (++f60 >= 60) {
                f60 = 0;
                /* WriteLog ("[HOOK] calls=%u (+%u in 60f) drawn=%d cur=%d rec=%p st8=%d st9=%d\n",
                          s_hookCalls, s_hookCalls - lastCalls, drawn,
                          (int) s_cardCursorIdx,
                          (void *) (s_cardCursorIdx >= 0 && s_cardCursorIdx < 24 ? s_cardRec[s_cardCursorIdx] : 0),
                          s_cardState[8], s_cardState[9]) */;
                {
                    static int rd = 0;
                    int ci3 = s_cardCursorIdx;
                    if (rd < 2 && ci3 >= 0 && ci3 < 24 && s_cardRec[ci3] != 0) {
                        rd++;
                        const u32 *r = (const u32 *) s_cardRec[ci3];
                        for (int w = 0; w < 0x118 / 4; w += 8) {
                            /* WriteLog ("[REC] %02X: %08X %08X %08X %08X %08X %08X %08X %08X\n",
                                      w * 4, r[w], r[w+1], r[w+2], r[w+3],
                                      r[w+4], r[w+5], r[w+6], r[w+7]) */;
                        }
                    }
                }
                int ci2 = s_cardCursorIdx;
                if (ci2 >= 0 && ci2 < 24 && s_cardRec[ci2] != 0) {
                    const u8 *r = (const u8 *) s_cardRec[ci2];
                    /* WriteLog ("[PRICE] rec=%p c40=%d c48=%d cA8=%d cB0=%d cur=%d\n",
                              (void *) s_cardRec[ci2],
                              *(const i32 *)(r + 0x40), *(const i32 *)(r + 0x48),
                              *(const i32 *)(r + 0xA8), *(const i32 *)(r + 0xB0),
                              (int) s_cardCurStamp[ci2]) */;
                }
                lastCalls = s_hookCalls;
            }
        }
        if (plog < 8 && drawn > 0) {
            plog++;
            /* WriteLog ("[PLSP] %d plates drawn (frm=%d cur=%d) st8=%d st7=%d st9=%d\n",
                      drawn, (int) s_frm, (int) s_cardCursorIdx,
                      s_cardState[8], s_cardState[7], s_cardState[9]) */;
            // PRICE PROBE: the PS4 draws the price from a row-record field
            // (+0x48 modules, +0xA8 items) with sprites 0xB8F0..0xB8F9. Find
            // the matching field in THIS record before drawing anything.
            int ci = s_cardCursorIdx;
            if (ci >= 0 && ci < 24 && s_cardRec[ci] != 0) {
                const u32 *r = (const u32 *) s_cardRec[ci];
                /* WriteLog ("[PRIC] rec=%p 40:%d 44:%d 48:%d 4c:%d 50:%d 54:%d 58:%d 5c:%d\n",
                          (void *) s_cardRec[ci], r[0x10], r[0x11], r[0x12], r[0x13],
                          r[0x14], r[0x15], r[0x16], r[0x17]) */;
                /* WriteLog ("[PRIC] a0:%d a4:%d a8:%d ac:%d b0:%d b4:%d\n",
                          r[0x28], r[0x29], r[0x2a], r[0x2b], r[0x2c], r[0x2d]) */;
            }
            {
                static int rp = 0;
                if (rp < 4 && s_ringBlock != nullptr) {
                    rp++;
                    /* WriteLog ("[PRICR] x21=%p x22=%p x26=%p x0=%p blk=%p\n",
                              (void *) s_cardReg21, (void *) s_cardReg22,
                              (void *) s_cardReg26, (void *) s_cardReg0,
                              (void *) s_ringBlock) */;
                }
            }
        }
    }

    return false;
}

// ---------------------------------------------------------------------------
// FT customize background. Driven from the layer-creation funnel (mod_ft) --
// that is the only place we have proof runs on this screen. The layer is
// stopped from the CustomizeSel destroy callback; leaving it alive crashes when
// the customize set unloads (the layer id then points into freed scene data).
// ---------------------------------------------------------------------------
extern i32 GetThemeValue();
static i32 s_custBgId = 0;

void EnsureCustomizeBg (int sceneId) {
    if (s_custBgId != 0) return;
    if (sceneId != 0x522 && sceneId != 0x4FB) return;
    static const char* kBgs[3] = { "bg01_ft", "bg01_f", "bg01_t" };
    i32 t = GetThemeValue();
    if (t < 0 || t > 2) t = 0;
    // 0x12: behind the screen's own layers (which start at 0x15) but above the
    // background the game draws itself -- 0x10 was created fine (id 151) yet
    // stayed hidden behind it.
    i32 id = aet::PlayLayer(0x4FB, 0x14, kBgs[t], 2); // IN_LOOP
    if (id != 0) {
        s_custBgId = id;
        /* WriteLog("[CUST] bg %s prio14 -> %d\n", kBgs[t], id) */;
    } else {
        static bool once = false;
        if (!once) { once = true; /* WriteLog("[CUST] bg %s failed\n", kBgs[t]) */; }
    }
}

static bool CustomizeBgDestroyTask (u64 task) {
    // Stop our layers BEFORE the screen's destroy unloads set 1242 (this runs
    // from the task-addition, ahead of the task's own destroy op) -- a live id
    // into an unloaded scene is what crashed the earlier port.
    if (s_plateTxtId != 0) { aet::Stop (&s_plateTxtId); s_plateTxtSlot = -1; }
    if (s_bgPlayId != 0) { aet::Stop (&s_bgPlayId); }
    if (s_bg2Id    != 0) { aet::Stop (&s_bg2Id);    }
    if (s_hdrId != 0) { aet::Stop (&s_hdrId); }
    // One header slot for the whole screen; it was never stopped here once, which
    // is why it stayed on screen even after leaving customize (it hung over
    // songs too) -- so it is stopped here explicitly and the slot is cleared.
    if (s_headerId != 0) { aet::Stop (&s_headerId); }
    s_headerName[0] = 0;
    s_subFooterId  = 0;
    if (s_ftrId != 0) { aet::Stop (&s_ftrId); }
    s_loadPhase = 0;
    s_loadTicks = 0;
    for (int i = 0; i < 6; i++) s_plateIds[i] = 0;   // scene unload -> stale ids
    // Same reason for the button-config (config02_footer) handles: the entry
    // "relope" replaces ctrl_02/config_ctrl/cursor by cached id, so any handle
    // surviving a teardown made the NEXT visit replace a dead one on frame 1
    // and the engine aborted (User Break).  (Ids only -- the scene is unloading.)
    s_cfgCtrl01Id = s_cfgCtrl02Id = s_cfgConfigCtrlId = s_cfgCursorId = 0;
    for (int i = 0; i < 6; i++) if (s_catIds[i] != 0) aet::Stop (&s_catIds[i]);
    if (s_catSelId != 0) aet::Stop (&s_catSelId);
    for (int i = 0; i < 5; i++) if (s_expIds[i] != 0) aet::Stop (&s_expIds[i]);
    if (s_custBgId != 0) {
        aet::Stop(&s_custBgId);
        /* WriteLog("[CUST] bg stopped\n") */;
    }
    if (s_bgId != 0) {
        aet::Stop(&s_bgId);
    }
    // Take the chara badges / row plates down HERE, while the scene is still
    // alive, so their ids are zeroed by aet::Stop.  Without this they survive the
    // teardown with non-zero ids; the next ChangeSubGameStateHook calls
    // charaStopAll() -> CharaStopAll() -> the engine's StopAet on a handle whose
    // scene is already unloaded, which aborts (the result->PVsel and
    // PVsel->customize crashes).
    CharaStopAll ();
    StopSubPanel ();
    BcfgDialogStop ();
    SoundStopAll ();
    CfgArrowsClear (s_cfgArrowsList);
    CfgArrowsClear (s_cfgArrowsBcfg);
    CfgArrowsClear (s_cfgArrowsSub);
    if (s_cfgDescId != 0) { i32 v = s_cfgDescId; aet::Stop (&v); s_cfgDescId = 0; s_cfgDescRow = -1; }
    if (s_cfgLogoId != 0) { i32 v = s_cfgLogoId; aet::Stop (&v); s_cfgLogoId = 0; }
    // Drop the chara TASK pointer too.
    s_charaTask = 0;
    s_charaLive = false;
    s_mdlScreen = 0;   // stale on re-entry -> *(s_mdlScreen+8) is a float (crash at 8313)
    s_cfgSubObj = 0;
    s_bcfgPassObj = 0;
    s_cfgListObj = 0;
    s_rowKeyBase = 0;
    s_rowTask = 0;
    for (int i = 0; i < 24; i++) { s_cardRec[i] = 0; s_cardOk[i] = false; s_cardThis[i] = 0; }
    // Leave the other screens' footers as we found them (they were only hidden
    // while customize was up), and drop the customize one.
    for (int i = 0; i < s_foreignFooterN; i++) {
        if (s_foreignFooters[i] != 0) AetSetVisible (s_foreignFooters[i], true);
    }
    // The list itself is NOT cleared: these layers are played once and never
    // stopped, so the next visit has to know about them (see RememberForeign).
    s_custFooterActive = false;
    s_curFooterName[0] = 0;
    if (s_prevCustomFooter != 0) StopAet (&s_prevCustomFooter);
    FlushDelayedStops ();
    {
        static int nd = 0;
        if (nd < 6) { nd++; /* WriteLog ("[BLF] f=%d DESTROY prev=%d top=%d sub=%d n=%d\n",
                                      s_frm, (int)s_prevCustomFooter, (int)s_headerId, (int)s_subFooterId, s_foreignFooterN) */; }
    }
    return false;
}

// --- exit path (#7) ---------------------------------------------------------
// Leaving customize adds the task "MAINMENU_SWITCH", which puts the player back
// in the NSW main menu; the FT flow should land in the song list instead.
//
// The task-name strings are reached through tables that only exist after the
// module relocations run (scanning the file finds no reference to them at all),
// so the request site cannot be patched directly. What we CAN do is own the
// transition at the task layer: the game hands us every AddTask, so we remember
// the game's own "PVsel" task object the first time it adds it, and when the
// exit task appears we raise the song list ourselves with that very object --
// the same object, the same name, no invented state.
// Called from ChangeSubGameStateHook on MENU_SWITCH -- the moment the game
// leaves customize. The main menu replays its own chrome right after this, and
// while the "customize owns the footer" flag is still set the hook hides that
// fresh footer; restoring remembered ids afterwards then hits reused ids. Hand
// the screens back here instead, before their chrome is played.
void charaStopAll () {
    CharaStopAll ();
}

void onLeave () {
    FlushDelayedStops ();
    // Everything the chara badge made goes away -- really destroyed, the way the
    // eboot releases its handles (FUN_001724a0) on every transition.
    CharaStopAll ();
    if (s_bgId != 0) {
        aet::Stop(&s_bgId);
    }
    s_charaSlot = -1;   // reset the chara badge slot counter for the next entry
    s_charaLastK = -1;
    s_charaDbgId = 0;
    // Button-config (config02_footer) handles: drop them on leaving customize so
    // a later visit never runs the entry "relope" against a dead handle.
    s_cfgCtrl01Id = s_cfgCtrl02Id = s_cfgConfigCtrlId = s_cfgCursorId = 0;
    StopSubPanel ();
    BcfgDialogStop ();
    SoundStopAll ();
    CfgArrowsClear (s_cfgArrowsList);
    CfgArrowsClear (s_cfgArrowsBcfg);
    CfgArrowsClear (s_cfgArrowsSub);
    if (s_cfgDescId != 0) { i32 v = s_cfgDescId; aet::Stop (&v); s_cfgDescId = 0; s_cfgDescRow = -1; }
    if (s_cfgLogoId != 0) { i32 v = s_cfgLogoId; aet::Stop (&v); s_cfgLogoId = 0; }
    // Chara task pointer: same reason -- never let it survive the visit.
    s_charaTask = 0;
    s_charaLive = false;
    s_mdlScreen = 0;   // stale on re-entry -> *(s_mdlScreen+8) is a float (crash at 8313)
    s_cfgSubObj = 0;
    s_bcfgPassObj = 0;
    s_cfgListObj = 0;
    s_rowKeyBase = 0;
    s_rowTask = 0;
    for (int i = 0; i < 24; i++) { s_cardRec[i] = 0; s_cardOk[i] = false; s_cardThis[i] = 0; }
    s_charaCardRevived = 0;
    memset (s_charaRevived, 0, sizeof s_charaRevived);
    static int nl = 0;
    if (nl < 6) { nl++; /* WriteLog ("[BLF] f=%d LEAVE active=%d n=%d\n", s_frm, (int)s_custFooterActive, s_foreignFooterN) */; }
    for (int i = 0; i < s_foreignFooterN; i++) {
        if (s_foreignFooters[i] != 0) AetSetVisible (s_foreignFooters[i], true);
    }
    s_custFooterActive = false;
}

void onAddTask (void *task, const char *name) {
    if (task == nullptr || name == nullptr) return;
    // This hook sees EVERY AddTask in the game. Any task that is not one of the
    // screens the customize HUD lives on means that screen is gone, and the chara
    // badge must not outlive it. This is the only signal that fires on the exits
    // which change neither the game state nor create a menu task -- TRIANGLE ->
    // song list out of PVsel / the playlist left the badges hanging.
    // Any task that is not one of the screens the customize HUD lives on means
    // that screen is gone: take the badge down (this is the event that fires on
    // the exits which change neither the game state nor add a menu task).
    if (strcmp (name, "CustomizeSel") != 0 && strcmp (name, "CMN_MENU") != 0 &&
        strcmp (name, "CS_MENU") != 0) {
        static int nt = 0;
        if (nt < 40) { nt++; /* WriteLog ("[CHCT] task %s -> chara stop\n", name) */; }
        // NOT the row plates: a preview / window task comes up while the module
        // list is still the screen underneath. Rows end with the footer only.
        CharaStopAll (false);
    }
    // The task raised on the way out of customize. Which MENU it turns into is
    // decided by the game state, not here: ChangeSubGameStateHook rewrites the
    // state MENU_SWITCH into CS_MENU (the FT menu) in mod_ft.cpp.
    if (strcmp (name, "MAINMENU_SWITCH") == 0) {
        pvSel::unhide ();
        /* WriteLog ("[CUST] MAINMENU_SWITCH -> pvSel::unhide\n") */;
    }

    if (strcmp (name, "CMN_MENU") == 0 || strcmp (name, "CS_MENU") == 0) {
        if (s_custBgId != 0) { aet::Stop(&s_custBgId); /* WriteLog("[CUST] bg stopped (menu task)\n") */; }
        if (s_bgId != 0) aet::Stop(&s_bgId);
            // A menu task coming up is the customize screen going away for sure --
        // take the chara badge down here too, in case onLeave never ran.
        CharaStopAll ();
        /* WriteLog ("[CHCW] menu task -- chara layers destroyed\n") */;
    }
    static int n = 0;
    if (n < 10 && (strstr (name, "ustom") != nullptr || strstr (name, "CUSTOM") != nullptr
                   || strcmp (name, "CS_MENU") == 0 || strstr (name, "MENU") != nullptr)) {
        n++;
        /* WriteLog ("[CUST] task %s\n", name) */;
    }
}

void init () {
    // Zero-position layout handed out for anchors the PS4 set does not name.
    for (int i = 0; i < (int)sizeof(s_fakeAnchor); i++) ((u8 *)&s_fakeAnchor)[i] = 0;
    s_fakeAnchor.matrix.x.x = 1.0f; s_fakeAnchor.matrix.y.y = 1.0f;
    s_fakeAnchor.matrix.z.z = 1.0f; s_fakeAnchor.matrix.w.w = 1.0f;
    s_fakeAnchor.opacity    = 1.0f;
    s_fakeAnchor.resolutionMode = 0x0E;   // FHD, like every other play we make
    s_fakeAnchor.width      = 1.0f;
    s_fakeAnchor.height     = 1.0f;

    for (int i = 0; i < (int)sizeof(s_fakeNameAnchor); i++) ((u8 *)&s_fakeNameAnchor)[i] = 0;
    s_fakeNameAnchor.matrix.x.x = 1.0f; s_fakeNameAnchor.matrix.y.y = 1.0f;
    s_fakeNameAnchor.matrix.z.z = 1.0f; s_fakeNameAnchor.matrix.w.w = 1.0f;
    s_fakeNameAnchor.position.x = kEntryNameX;
    s_fakeNameAnchor.position.y = kEntryNameY;
    s_fakeNameAnchor.width      = kEntryNameSize;   // WIDTH BUDGET (the squeeze)
    s_fakeNameAnchor.height     = 900.0f;           // stays roomy: vertical size unchanged
    s_fakeNameAnchor.opacity    = 1.0f;
    s_fakeNameAnchor.unk_64     = 0xFFFFFFFF; // white (R..A live in +0x64/+0x66)
    s_fakeNameAnchor.resolutionMode = 0x0E;
    RowAnchorInlineHook::InstallAtOffset(0x0076b418);
    PlayAetProbeHook::InstallAtOffset(0x0021f930);
    AetCoreProbeHook::InstallAtOffset(0x001df940);
    AnchorFmtFix0::InstallAtOffset(0x007a60b8);
    AnchorFmtFix1::InstallAtOffset(0x007a633c);
    AnchorFmtFix2::InstallAtOffset(0x007a63c8);
    AnchorFmtFix3::InstallAtOffset(0x007a645c);
    AnchorFmtFix4::InstallAtOffset(0x007a64f0);
    AnchorFmtFix5::InstallAtOffset(0x007a6584);
    AnchorFmtFix6::InstallAtOffset(0x007a6618);
    PlacementPassHook::InstallAtOffset(0x007a5fd0);
    AnchorLookupHook::InstallAtOffset(0x0071c9c0);
    ConfigAnchorLookupHook::InstallAtOffset(0x0071c8f0);  // settings row anchors
    AnchorAliasLookupHook::InstallAtOffset(0x00220650);   // NSW anchor name -> PS4 name
    SndSeLogHook::InstallAtOffset(0x00607dc0);           // SE call probe (?sound screen)
    SoundMenuPassHook::InstallAtOffset(0x0079de20);      // button-FX chooser pass
    SoundChooserInputHook::InstallAtOffset(0x007a0de0);  // rewritten: no A-prompt
    SoundListInputHook::InstallAtOffset(0x007a19a0);   // rewritten: L1/R1 categories
    SoundDisplayProbeHook::InstallAtOffset(0x0079f230);  // the screen's own name draw
    g_seNameSnoop = &SndSeNameSnoop;                    // collect the SE names the game resolves
    SetArgsFontFixHook::InstallAtOffset(0x00219800);     // loaded face instead of an empty lang one

    // Entry-name anchor is NSW-only (see AnchorLookupHook): the pack has no
    // p_item_name_c, so the lookup fails on every entry. The three row-draw
    // copies react differently to that -- the module one skips the text and
    // carries on, the hairstyle and item ones ABORT their ring loop, which is
    // why those two rows stop part-way (the gap mid-ring). Point each abort at
    // the loop's own "continue" path instead of at the function exit; a NOP
    // would fall through into the name call with a null anchor.
    exl::patch::CodePatcher(0x0077dec0).Write<u32>(0x17FFFF1F); // b 0x77db3c (was b 0x77def4)
    exl::patch::CodePatcher(0x0078833c).Write<u32>(0xB400053A); // cbz x26, 0x7883e0 (was 0x7883ec)

    // CustomizeSelInitHook::InstallAtOffset(0x00778930);
    // CustomizeSelIsLoadedHook::InstallAtOffset(0x007787b0);
    // PlayCustomizeSelFooterHook::InstallAtOffset(0x007735e0);
    // StopCustomizeSelFooterHook::InstallAtOffset(0x00773480);
    // PlayTshirtEditFooterHook::InstallAtOffset(0x008f3920);
    GameOptionsLoopProbe::InstallAtOffset(0x0074c060);  // settings row pass probe (logs; trims the list to 8)
    ModeSelectDefaultHook::InstallAtOffset(0x007acc50);  // MIX/ARCADE step: default entry 0 + auto-advance
    // StyleStepSkipHook // OFF: gated on the wrong state value (w14==1); the probe build reads the real ones first.
    StyleCtrlProbe::InstallAtOffset(0x007a9fc0);         // probe: world state -> style param
    StyleTickProbe::InstallAtOffset(0x007aa020);         // probe: tick state = (w14, el8)
    CursorMoveHook::InstallAtOffset(0x0074c610);         // engine cursor: read task+0x68
    RowKeyProbe::InstallAtOffset(0x0071c6d0);            // probe: the pass's play-by-key
    KeyStopProbe::InstallAtOffset(0x0071c540);           // probe: the pass's stop-by-key
    CfgStopGuardHook::InstallAtOffset(0x0071c590);       // button config: keep the composites alive
    // 0x00743a30 is installed by mod_core (CfgPreviewHookA); it calls
    // customize::OnButtonConfigPass() after its Orig -- one hook per address.
    CfgTaskHook::InstallAtOffset(0x00743700);             // settings list state (values source)
    CfgFrameHook::InstallAtOffset(0x007553e0);            // per-frame task capture (values source)
    SubScreenObjHook::InstallAtOffset(0x00759250);        // settings sub-screen object
    ButtonConfigInputHook::InstallAtOffset(0x007432c0);  // button config: dialog owns input while open
    ScrollBarHook::InstallAtOffset(0x0074c7c0);          // scrollbar pass: skipped while the list is live
    SprDrawProbeHook::InstallAtOffset(0x00612310);     // probe: unique sprite ids on the customize screen
    GetSprSetIdHook::InstallAtOffset(0x0061D910);      // random-module preview image set swap
    GetSprInfoSwapHook::InstallAtOffset(0x0061DA50);  // NSW RND ids -> PS4 RND twins (random module preview)
    // sub-screens -- off: it writes the log from the render thread on every
    // draw (the WriteLog multithread trap) and its question is already answered
    // (all sub-screen sprite draws are empty quads). Re-enable only if a NEW
    // sprite hunt is needed.
    // GameOptionsLoopHook::InstallAtOffset(0x0074c060);
    // ButtonFxListInHook::InstallAtOffset(0x0079f690);
    ButtonFxUnloadHook::InstallAtOffset(0x007a0bc0);
    //
    // DestroyModuleSelectHook::InstallAtOffset(0x0077bbd0);
    // DestroyHairstyleSelectHook::InstallAtOffset(0x00793c40);
    // DestroyItemSelectHook::InstallAtOffset(0x007865b0);
    // ModulePreviewInitHook::InstallAtOffset(0x0079a950);
    // HairstylePreviewInitHook::InstallAtOffset(0x00783aa0);
    // ItemPreviewInitHook::InstallAtOffset(0x0078b1b0);
    //
    // CustomizeSetLightingInfoHook::InstallAtOffset(0x00578140);
    //
    // DrawMdlPlateHook::InstallAtOffset(0x00793fd0);
    // DrawMdlIconHook::InstallAtOffset(0x007942c0);
    // DisplayMdlHook::InstallAtOffset(0x007971e0);
    //
    // THE MODULE LIST ONLY: this is the eboot's own path. The register the
    // engine reads the row layer name from (X[11]) is replaced with the PS4 name
    // of the same row -- the plate with the right style (`_etc/_f/_t`) and the
    // `_sel` for the card under the cursor -- and the status of that card is
    // played by LoadChoiceListStatus on the pack's `p_choice_statusNN_c`
    // placeholder (position/scale/opacity from the pack, PS4 priority ladder).
    // Nothing is drawn by us: the engine's own play carries the layer, exactly
    // like the VP digits are drawn by remapping their sprite id.
    // LoadModuleChoiceListInline::InstallAtOffset(0x00795ce4);
    // Hair / item are deliberately off for now: one screen at a time.
    // LoadHairstyleChoiceListInline::InstallAtOffset(0x0077d168);
    // LoadItemChoiceListInline::InstallAtOffset(0x007878d0);
    // LoadReccomendChoiceListInline::InstallAtOffset(0x00796160);
    //
    // 0x796790, NOT 0x796784: the hook replays the replaced instruction AFTER
    // the callback, and the instruction at 0x796784 (`stp s10,s12,[sp,#100]`)
    // plus 0x796788 (`stp s13,s11,[sp,#108]`) write scale.X and scale.Y -- they
    // overwrote every scale this hook set. 0x796790 is past both of them.
    // PlatePrioInline::InstallAtOffset(0x007940A4);   // experiment: no effect on device, disabled
    SetModuleSprArgsInline::InstallAtOffset(0x00796790);   // after the engine's own writes
    ChoiceListRowPlateInline::InstallAtOffset(0x00795E08); // row plate name, per row
    ModuleListPassProbe::InstallAtOffset(0x00795C20);      // probe: module per-frame pass (log only)
    CharaShowHook::InstallAtOffset(0x00776A00);            // chara cards: engine show/hide controller
    CharaTaskHook::InstallAtOffset(0x007763C0);
    // (no DrawMdlPlate hook: the top-menu gate uses the port's own s_topMenuStale)            // chara task: capture `this` before the builder
    HairRowPlateInline::InstallAtOffset(0x0077D318);  // hair row plate, per row
    ItemRowPlateInline::InstallAtOffset(0x007879F4);  // item row plate, per row
    SetHairstyleSprArgsInline::InstallAtOffset(0x0077DD44);  // past the block's scale stores
    SetItemSprArgsInline::InstallAtOffset(0x007882C0);  // past the block's scale stores
    //
    // Only the priority ladder is register-verified. The row NAME hook
    // (0x795ce4) sits on a libcxx-string copy (it would need a whole string
    // substitute, not a pointer) and the sprite-args hook (0x796750) is on the
    // name-text block, not a SprArgs -- that is what locked v171.
    // OFF as of v177: measured to fire on a DIFFERENT row set (scene 0x522) than
    // the plates on screen (scene 0x4FB, prio 9), and the engine passes
    // moveState = 18 where the port's formula expects 0/1/2 -- the ladder came
    // out as 8,10..22 on rows nobody sees.
    // SetModuleChoiceListPriorityInline::InstallAtOffset(0x00795e04);
    // SetHairstyleChoiceListPriorityInline::InstallAtOffset(0x0077d1dc);
    // SetItemChoiceListPriorityInline::InstallAtOffset(0x00787a4c);

    // ---------------------------------------------------------------------
    // MINIMAL SET for the FT look (VP + Current Settings). The rest of this
    // file's hooks belong to the list/plate drawing that is still being ported;
    // several of them crashed on their own, so they stay off until wired in one
    // at a time.
    //
    //  - CustomizeSelInitHook only flips s_customActive on (the anchor
    //    synthesis above is a no-op without it) and hides the NSW menu layers.
    //  - the task addition is registered with destroy only: no loop, no footer
    //    drawing, just clearing the flag again.
    // ---------------------------------------------------------------------
    // CustomizeSelInitHook::InstallAtOffset(0x00778930);

    // =========================================================================
    // =========================================================================

    exl::patch::CodePatcher(0x0079649c).Write<u32>(0x52800201); // Modules
    exl::patch::CodePatcher(0x0077d8fc).Write<u32>(0x52800201); // Hairstyles
    exl::patch::CodePatcher(0x00787fcc).Write<u32>(0x52800201); // Accessories
    //
    exl::patch::CodePatcher(0x00796844).Write<u32>(0x52800348); // Module name
    exl::patch::CodePatcher(0x0077de10).Write<u32>(0x52800348); // Hairstyle name
    exl::patch::CodePatcher(0x00788370).Write<u32>(0x52800348); // Item name
    exl::patch::CodePatcher(0x00796c20).Write<u32>(0x52800348); // Module VP
    exl::patch::CodePatcher(0x0077e2b0).Write<u32>(0x52800348); // Hairstyle VP
    exl::patch::CodePatcher(0x00788750).Write<u32>(0x52800348); // Item VP
    //
    exl::patch::CodePatcher(0x0079618c).Write<u32>(0x52800348); // Reccomended module
    //
    exl::patch::CodePatcher(0x0075d434).Write<u32>(0xd2800348); // Choice_conf
    exl::patch::CodePatcher(0x0075d2ac).Write<u32>(0x5280037a); // Choice_conf button
    //
    exl::patch::CodePatcher(0x00720d30).Write<u32>(0x528002c2); // Not enough VP
    exl::patch::CodePatcher(0x00720cd8).Write<u32>(0x528002c2); // Cannot change hairstyle
    //
    exl::patch::CodePatcher(0x0079c92c).Write<u32>(0xd503201f);
    //
    exl::patch::CodePatcher(0x00795370).Write<u32>(0x5280022b); // Modules (mov w11, #17)
    exl::patch::CodePatcher(0x00787174).Write<u32>(0x52800229); // Hairstyles (mov w9, #17)
    exl::patch::CodePatcher(0x0077ca14).Write<u32>(0x52800229); // Items (mov w9, #17)
    //
    exl::patch::CodePatcher(0x00796190).Write<u32>(0xd503201f);
    exl::patch::CodePatcher(0x00796084).Write<u32>(0xd503201f);
    exl::patch::CodePatcher(0x0077d5b4).Write<u32>(0xd503201f);
    //
    exl::patch::CodePatcher(0x00795e4c).Write<u32>(0xd503201f);
    exl::patch::CodePatcher(0x0077d358).Write<u32>(0xd503201f);
    exl::patch::CodePatcher(0x00787a34).Write<u32>(0xd503201f);

    // The task IS "CustomizeSel" (seen at runtime): display pass draws the FT
    // background sprite; destroy stops the old AET bg id if one is still alive.
    taskAddition custAddition;
    custAddition.display = CustomizeUpdate;
    custAddition.destroy = CustomizeBgDestroyTask;
    addTaskAddition ("CustomizeSel", custAddition);
}
} // namespace customize

// genericDialog.cpp declares these at GLOBAL scope (see the note at its top):
// the in-namespace definitions below became customize::-qualified symbols that
// its references never reached (CustCurrentScreen read as garbage, so dialog 9
// always took the game-pages branch and the footer context logged as null).
const char *CustCurrentFooter () { return customize::CustCurrentFooter (); }
i32 CustCurrentScreen () { return customize::CustCurrentScreen (); }
bool CustModulePreviewNow () { return customize::CustModulePreviewNow (); }
void CustHideScreenFooter () { customize::CustHideScreenFooter (); }
void CustShowScreenFooter () { customize::CustShowScreenFooter (); }
