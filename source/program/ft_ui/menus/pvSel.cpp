#include "../diva_ftui.hpp"
#include "menus.hpp"
#include "../nc.hpp"
#include "../../Config.hpp"
#include "../../thirdparty/toml.h"
#include <cmath>
#include <cstdlib>
#include "lib.hpp"
#include "fs.hpp"
#include "../../logger.hpp"
#include "../../nc/save_data.hpp"
#include <unordered_map>
#include <vector>
#include <string>
#include <algorithm>

typedef void* FileHandler;

// nc layer entry points (nc/db.cpp, nc/nc_state.cpp, nc/ui/pv_sel.cpp).
// The PC build (SwitchPort/ps4/src/nc.h) declares these as function-pointer
// *typedefs*; the Switch port turned them into pointer *variables* and never
// assigned them, and their extern "C" names shadowed the real functions, so a
// call loaded the function's code as an address and jumped into nothing.
// Call the real functions.
namespace db { extern "C" { bool DbReady(); } }
namespace pvsel { extern "C" { bool CheckSongHasStyleAvailable(i32, i32, i32, i32); } }
extern "C" {
    bool SetStateSong(i32 pv, i32 difficulty, i32 edition, i32 style);
    void ResetStateSong();
}

namespace pvSel {
using namespace diva_ftui;

u64 nswgamPVSelTask = 0;

bool readSurvivalDb = false;
bool hasClicked = false;
std::unordered_map<i32, i32> survivalIndexIds;
std::unordered_map<i32, nc::GameStyle> survivalIdStyles;
std::vector<u32> pendingSprSets;

i32 pvId = 0;
std::string buttonName;
i32 selectorId = 0;
i32 keyHelpId = 0;
InputType lastInputType;
Vec4 touchArea;
Vec3 keyHelpLoc;
Vec3 txtLoc;
bool playing = true;
i32 lastCover = 0;

bool optSelectorInited = false;
i32 optSelectorId = 0;
Vec4 topButton;
Vec4 topButtonLeft;
Vec4 topButtonRight;
Vec4 middleButton;
Vec4 middleButtonLeft;
Vec4 middleButtonRight;
Vec4 bottomButton;
Vec4 bottomButtonLeft;
Vec4 bottomButtonRight;
Vec4 startButton;
Vec4 startButtonLeft;
Vec4 startButtonRight;

constexpr u64 OFF_STATE       = 0x68;
constexpr u64 OFF_SUBSTATE    = 0x64;
constexpr u64 OFF_SONG_LIST   = 0x5038;
constexpr u64 OFF_AUDIO_BASE  = 0x33458;
constexpr u64 OFF_PERF_DISP   = 0x33498;
constexpr u64 OFF_SPR_ARRAY   = 0x334B0;
constexpr u64 OFF_CUR_PV_ID    = 0x33DDC; // selected PV id (checked in CreateSortedPVList)
constexpr u64 OFF_SEL_LIST_IDX = 0x339D0; // selected index inside the sorted list
constexpr u64 OFF_COVER_IDX    = 0x33DD0; // NOT a cover index: pointer to active filter size
constexpr u64 OFF_SEL_IDX      = 0x33DF8; // sort-filter dimension index
constexpr u64 OFF_DIFF_STATE   = 0x33DFC; // edition/difficulty selector
constexpr u64 OFF_SELECTED_PV  = 0x33A70; // unverified
constexpr u64 OFF_SONG_DB_PTR  = 0x339E0; // *pointer* to vector<PvData*> (sorted list)

inline FUNCTION_PTR(void, PlayButtonOut, 0x00127ca0, u64 a1, u8 a2);
inline FUNCTION_PTR(void, UpdateButtons, 0x00127170, u64 a1, u8 a2, u8 a3, u8 a4, u8 a5);
inline FUNCTION_PTR(void, UpdateSubMenu, 0x001148d0, u64 a1, i32 a2, u64 a3, i32 a4, i32 a5, u8 a6, u8 a7, u64 a8, u64 a9, u8 a10, u8 a11);
inline FUNCTION_PTR(void, PlayMusic, 0x0012c470, void* a1, const char* file, i32 pvId, f32 sabiStartTime, f32 sabiPlayTime, f32 totalLength);
inline FUNCTION_PTR(void, FUN_000ec1c0, 0x000ec1c0, u64 a1, i32 a2, void* a3);
inline FUNCTION_PTR(void, UpdatePerformerDisplay, 0x00116690, u64 a1, u64 performerCount, u64 a3, bool a4);

// =========================================================================
// =========================================================================

u64 getSongCount() {
    if (!pvs) return 0;
    return pvs->size(); // .length() -> .size()
}

void updateButtonPrompt(InputType input) {
    buttonName = "visual_key_" + ((int)input < 10 ? std::string("0") : std::string("")) + std::to_string((u8)input);

    AetLayerArgs keyHelpData("AET_PS4_MENU_MAIN", buttonName.c_str(), 0x13, AetAction::NONE);
    keyHelpData.setPosition(keyHelpLoc);
    keyHelpData.play(&keyHelpId);
}

void initStyle(InputType input) {
    AetLayerArgs selectorData("AET_PS4_MENU_MAIN", "visual_settings", 0x12, AetAction::NONE);
    selectorData.play(&selectorId);

    AetComposition compositionData;
    GetComposition(&compositionData, selectorId);

    auto buttonPlaceholderData = compositionData.find(string("key_help_lv_tab_01"));
    if (buttonPlaceholderData != compositionData.end()) {
        keyHelpLoc = buttonPlaceholderData->second.position;
    }

    auto textPlaceholderData = compositionData.find(string("visual_settings_txt"));
    if (textPlaceholderData != compositionData.end()) {
        txtLoc = textPlaceholderData->second.position;
    }

    auto buttonTouchAreaData = compositionData.find(string("p_visual_settings_touch"));
    if (buttonTouchAreaData != compositionData.end()) {
        touchArea = getPlaceholderRect(buttonTouchAreaData->second);
    }

    updateButtonPrompt(input);
}

// =========================================================================
// =========================================================================

// 1. InitSongListNum (0x00128904)
HOOK_DEFINE_INLINE(InitSongListNumInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        if (getSongCount() > 999) {
            ctx->X[1] = (u64)"song_list_num_ex";
        } else {
            ctx->X[1] = (u64)"song_list_num";
        }
    }
};

inline void ApplySongListNumPadding(exl::hook::InlineCtx* ctx) {
    uint64_t nzcv_backup;
    __asm__ volatile ("mrs %0, nzcv" : "=r"(nzcv_backup));

    u32 maxDigits = (getSongCount() > 999) ? 4 : 3;
    u32 currentDigits = ctx->X[8] & 0xFF;

    if (currentDigits < maxDigits) {
        ctx->X[0] = maxDigits - currentDigits;
        ctx->X[8] = maxDigits;
    } else {
        ctx->X[0] = 0;
    }

    __asm__ volatile ("msr nzcv, %0" : : "r"(nzcv_backup) : "cc");
}

// 2. GetMaxSongListNumTotal (0x0011986c)
HOOK_DEFINE_INLINE(GetMaxSongListNumTotalInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        ApplySongListNumPadding(ctx);
    }
};

// 3. GetMaxSongListNumFiltered (0x0011998c)
HOOK_DEFINE_INLINE(GetMaxSongListNumFilteredInline) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        ApplySongListNumPadding(ctx);
    }
};

// =========================================================================
// =========================================================================

void initOptionsSelectTouch() {
    AetLayerArgs optSelectorData("AET_PS4_MENU_MAIN", "conf_set_touch", 0, AetAction::NONE);
    optSelectorData.play(&optSelectorId);
    AetComposition compositionData;
    GetComposition(&compositionData, optSelectorId);

    auto layer01 = compositionData.find(string("p_conf_set_base01_touch_c"));
    if (layer01 != compositionData.end()) topButton = getPlaceholderRect(layer01->second);

    auto layer02 = compositionData.find(string("p_conf_set_arrow_l01_touch_c"));
    if (layer02 != compositionData.end()) topButtonLeft = getPlaceholderRect(layer02->second);

    auto layer03 = compositionData.find(string("p_conf_set_arrow_r01_touch_c"));
    if (layer03 != compositionData.end()) topButtonRight = getPlaceholderRect(layer03->second);

    auto layer04 = compositionData.find(string("p_conf_set_base02_touch_c"));
    if (layer04 != compositionData.end()) middleButton = getPlaceholderRect(layer04->second);

    auto layer05 = compositionData.find(string("p_conf_set_arrow_l02_touch_c"));
    if (layer05 != compositionData.end()) middleButtonLeft = getPlaceholderRect(layer05->second);

    auto layer06 = compositionData.find(string("p_conf_set_arrow_r02_touch_c"));
    if (layer06 != compositionData.end()) middleButtonRight = getPlaceholderRect(layer06->second);

    auto layer07 = compositionData.find(string("p_conf_set_base03_touch_c"));
    if (layer07 != compositionData.end()) bottomButton = getPlaceholderRect(layer07->second);

    auto layer08 = compositionData.find(string("p_conf_set_arrow_l03_touch_c"));
    if (layer08 != compositionData.end()) bottomButtonLeft = getPlaceholderRect(layer08->second);

    auto layer09 = compositionData.find(string("p_conf_set_arrow_r03_touch_c"));
    if (layer09 != compositionData.end()) bottomButtonRight = getPlaceholderRect(layer09->second);

    auto layer10 = compositionData.find(string("p_conf_start_btn_touch_c"));
    if (layer10 != compositionData.end()) startButton = getPlaceholderRect(layer10->second);

    auto layer11 = compositionData.find(string("p_conf_start_arrow_l_touch_c"));
    if (layer11 != compositionData.end()) startButtonLeft = getPlaceholderRect(layer11->second);

    auto layer12 = compositionData.find(string("p_conf_start_arrow_r_touch_c"));
    if (layer12 != compositionData.end()) startButtonRight = getPlaceholderRect(layer12->second);

    StopAet(&optSelectorId);
}

void updateSelectedButton(u64 This, i32 selectedButton) {
    *(i32 *)(This + 0x70) = selectedButton;
    PlaySoundEffect("se_ft_sys_select_01", 1.0);
    UpdateButtons(This + 0x70, 0, 0, 0, 0);
}

void optionsSelectTouch(u64 This) {
    if (!optSelectorInited) {
        initOptionsSelectTouch();
        optSelectorInited = true;
    }

    void *inputState = diva_ftui::GetInputState(0);
    Vec2 clickedPos  = getClickedPos(inputState);
    if (hasClicked) return;
    if (clickedPos.x <= 0) {
        hasClicked = false;
        return;
    }
    hasClicked = true;

    i32 selectedButton   = *(i32 *)(This + 0x70);
    i32 subMenu          = *(i32 *)(This + 0x94);
    bool extraVocals     = *(bool *)(This + 0xAC);
    i32 extraVocalsCount = 0;

    if (extraVocals) {
        auto covers = (vector<CoverSong> *)(This + 0x470);
        extraVocalsCount = (i32)covers->size();
    }

    bool extraStage = *(bool *)(This + 0xAD);
    bool success    = *(bool *)(This + 0xAE);

    bool topButtonEnabled    = subMenu != 1 || success;
    bool middleButtonEnabled = subMenu != 1 || extraVocals;
    bool bottomButtonEnabled = (subMenu == 1 && extraStage) || (subMenu != 1 && (extraVocals || extraStage));

    if (startButton.contains(clickedPos) && selectedButton != 0) updateSelectedButton(This, 0);
    else if (topButton.contains(clickedPos) && selectedButton != 1 && topButtonEnabled) updateSelectedButton(This, 1);
    else if (middleButton.contains(clickedPos) && selectedButton != 2 && middleButtonEnabled) updateSelectedButton(This, 2);
    else if (bottomButton.contains(clickedPos) && selectedButton != 3 && bottomButtonEnabled) updateSelectedButton(This, 3);

    if (subMenu == 0 || subMenu == 2) {
        if (selectedButton == 1) {
            if (subMenu == 0) {
                if (topButtonLeft.contains(clickedPos) || topButtonRight.contains(clickedPos)) {
                    *(bool *)(This + 0x98) = !*(bool *)(This + 0x98);
                    PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
                    UpdateButtons(This + 0x70, 0, 0, 0, 0);
                }
            } else if (subMenu == 2) {
                float maxTime = *(float *)(This + OFF_AUDIO_BASE + 0x34) - 30.0;
                if (topButtonLeft.contains(clickedPos)) {
                    i32 startTime = *(i32 *)(This + 0xA8) - 10;
                    if (startTime < 0) startTime = std::floor((float)maxTime / 10) * 10;
                    *(i32 *)(This + 0xA8) = startTime;
                    PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
                } else if (topButtonRight.contains(clickedPos)) {
                    i32 startTime = *(i32 *)(This + 0xA8) + 10;
                    if (startTime > maxTime) startTime = 0;
                    *(i32 *)(This + 0xA8) = startTime;
                    PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
                }
            }
        } else if (selectedButton == 2) {
            if (middleButtonLeft.contains(clickedPos)) {
                i32 *modifier = (i32 *)(This + 0x9C);
                if (*modifier == 0) *modifier = 3;
                else *modifier = *modifier - 1;
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            } else if (middleButtonRight.contains(clickedPos)) {
                i32 *modifier = (i32 *)(This + 0x9C);
                if (*modifier == 3) *modifier = 0;
                else *modifier = *modifier + 1;
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            }
        } else if (selectedButton == 3) {
            if (extraVocals) {
                if (bottomButtonLeft.contains(clickedPos)) {
                    *(i32 *)(This + 0xA0) = *(i32 *)(This + 0xA0) - 1;
                    if (*(i32 *)(This + 0xA0) < 0) *(i32 *)(This + 0xA0) = extraVocalsCount - 1;
                    PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
                } else if (bottomButtonRight.contains(clickedPos)) {
                    *(i32 *)(This + 0xA0) = *(i32 *)(This + 0xA0) + 1;
                    if (*(i32 *)(This + 0xA0) >= extraVocalsCount) *(i32 *)(This + 0xA0) = 0;
                    PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
                }
            } else if (bottomButtonLeft.contains(clickedPos) || bottomButtonRight.contains(clickedPos)) {
                *(bool *)(This + 0xA4) = !*(bool *)(This + 0xA4);
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            }
        }
    } else if (subMenu == 1) {
        if (selectedButton == 1) {
            if (topButtonLeft.contains(clickedPos) || topButtonRight.contains(clickedPos)) {
                *(bool *)(This + 0xA5) = !*(bool *)(This + 0xA5);
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            }
        } else if (selectedButton == 2) {
            if (bottomButtonLeft.contains(clickedPos)) {
                *(i32 *)(This + 0xA0) = *(i32 *)(This + 0xA0) - 1;
                if (*(i32 *)(This + 0xA0) < 0) *(i32 *)(This + 0xA0) = extraVocalsCount - 1;
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            } else if (bottomButtonRight.contains(clickedPos)) {
                *(i32 *)(This + 0xA0) = *(i32 *)(This + 0xA0) + 1;
                if (*(i32 *)(This + 0xA0) >= extraVocalsCount) *(i32 *)(This + 0xA0) = 0;
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            }
        } else if (selectedButton == 3) {
            if (bottomButtonLeft.contains(clickedPos) || bottomButtonRight.contains(clickedPos)) {
                *(bool *)(This + 0xA4) = !*(bool *)(This + 0xA4);
                PlaySoundEffect("se_ft_music_selector_select_01", 1.0);
            }
        }
    }

    if (startButtonLeft.contains(clickedPos)) {
        if (subMenu == 0) subMenu = 2;
        else subMenu = subMenu - 1;

        *(i32 *)(This + 0x70) = 0;
        UpdateButtons(This + 0x70, 1, 0, 0, 0);
        PlaySoundEffect("se_ft_music_selector_select_01", 1.0);

        UpdateSubMenu(This + 0x70, subMenu, This + 0xB0, *(i32 *)(This + 0xA0), *(i32 *)(This + 0xA8), *(u8 *)(This + 0xAD), *(u8 *)(This + 0xAE), This + 0xB0, This + 0x488, 0, *(u8 *)(This + 0xAF));
        UpdateButtons(This + 0x70, 1, 0, 0, 0);
    } else if (startButtonRight.contains(clickedPos)) {
        if (subMenu == 2) subMenu = 0;
        else subMenu = subMenu + 1;

        *(i32 *)(This + 0x70) = 0;
        PlaySoundEffect("se_ft_music_selector_select_01", 1.0);

        UpdateSubMenu(This + 0x70, subMenu, This + 0xB0, *(i32 *)(This + 0xA0), *(i32 *)(This + 0xA8), *(u8 *)(This + 0xAD), *(u8 *)(This + 0xAE), This + 0xB0, This + 0x488, 0, *(u8 *)(This + 0xAF));
        UpdateButtons(This + 0x70, 0, 1, 0, 0);
    } else if (startButton.contains(clickedPos) && selectedButton == 0) {
        PlaySoundEffect("se_ft_music_selector_enter_01", 1.0);
        *(u8 *)(This + 0x91) = 1;
        *(u8 *)(This + 0x93) = 1;
        PlayButtonOut(This + 0x70, 1);
    }
}

// =========================================================================
// =========================================================================

// -----------------------------------------------------------------------------
// Survival state accessor.
// 0x00cdf3d8 is a POINTER to the state object (IsSurvival() is literally *0xcdf3d8),
// so fields need the extra load: courses at state+0x48, current index at state+0x28.
// The port used base+0xcdf3d8+0xXX -- the pointer variable itself, not the state.
// -----------------------------------------------------------------------------
static inline uintptr_t SurvivalState() {
    uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    return *reinterpret_cast<uintptr_t *>(base + 0x00cdf3d8);
}

// PC global 0xCC10480 ("UI blocked") has no known Switch address; the port
// dereferenced the raw PC image address 0x14CC10480, which is unmapped here.
static bool g_UiBlocked = false;   // TODO: derive the real Switch flag

bool PVSelLoop(u64 This) {
    if (*(i32 *)(This + OFF_STATE) == 8) {
        optionsSelectTouch(This);
    }

    if (g_UiBlocked || !playing) return false;

    // =========================================================================
    // PVselPS4CreateSortedPVList compares every entry's pvId against
    // *(int*)(This + 0x33DDC), so the selected PV id lives there. (0x33DCC is a
    // count limit and 0x33D78 is a per-filter count array -- the PC layout differed.)
    // =========================================================================
    i32 currentPvId = *(i32 *)(This + OFF_CUR_PV_ID);

    auto entry = getPvDbEntry(currentPvId);
    auto diff = *(i32 *)(This + OFF_DIFF_STATE);

    void *inputState = diva_ftui::GetInputState(0);

    // TODO: the selected vocal-cover index has no known Switch field yet. PC used 0x33DD0,
    // which here is a pointer to the active filter-size variable (reading it as i32 gave
    // half a pointer and indexed the covers vector with garbage). Default to cover 0.
    i32 currentCover = 0;
    if (currentCover != lastCover) {
        *(i32 *)(This + OFF_AUDIO_BASE) = 1;

        auto covers = (vector<CoverSong> *)(This + 0x470);
        if (currentCover < covers->size()) {
            auto& cover = covers->at(currentCover);
            PlayMusic((void *)(This + OFF_AUDIO_BASE), cover.fileName.c_str(), currentPvId, *(f32 *)(This + OFF_AUDIO_BASE + 0x2C), *(f32 *)(This + OFF_AUDIO_BASE + 0x30), *(f32 *)(This + OFF_AUDIO_BASE + 0x34));
        } else {
            PlayMusic((void *)(This + OFF_AUDIO_BASE), entry.value()->soundFile.c_str(), currentPvId, *(f32 *)(This + OFF_AUDIO_BASE + 0x2C), *(f32 *)(This + OFF_AUDIO_BASE + 0x30), *(f32 *)(This + OFF_AUDIO_BASE + 0x34));
        }
    }
    lastCover = currentCover;

    if (IsButtonDown(inputState, Button::R3, 0) && !IsButtonTapped(inputState, Button::R3, 0) && entry.has_value() && *(i32 *)((u64)GetSaveData() + 0x169410) != 3) {
        *(i32 *)((u64)GetSaveData() + 0x169410) = 3;
        auto score = FindScore(GetSaveData(), entry.value()->id);

        for (u64 i = 0; i < entry.value()->performers.size(); i++) {
            auto* performer = &entry.value()->performers.at(i);
            if (performer->fixed) continue;

            auto* finalPerformer = performer;
            if (performer->pseudo_same_id != -1) {
                finalPerformer = &entry.value()->performers.at(performer->pseudo_same_id);
            }

            auto cos = finalPerformer->pv_costume[diff];
            if (cos == -1) cos = 0;
            auto chara = finalPerformer->chara;
            if (chara == -1) chara = 0;

            ModuleData *module = nullptr;
            for (auto it = modules->begin(); it != modules->end(); ++it) {
                if (it->chara == chara && it->cos == cos) {
                    module = &(*it);
                    break;
                }
            }
            if (module == nullptr || !CheckModuleUnlocked(FindModule(GetSaveData(), module->id))) continue;

            auto save_data             = (SaveDataModule *)((u64)score + 0x10E0 + (i * sizeof(SaveDataModule)));
            save_data->moduleId        = module->id;
            save_data->accessory_head  = finalPerformer->item[0];
            save_data->accessory_face  = finalPerformer->item[1];
            save_data->accessory_chest = finalPerformer->item[2];
            save_data->accessory_back  = finalPerformer->item[3];
            save_data->hair            = -1;
        }

        // PC passed its data-segment global (0x1750890 + image base); the Switch module is
        // only 0xCE76D8, so that address does not exist here. FUN_000ec1c0 writes the
        // save/config block into param_1+0x180..0x5b0 -> it wants the PvLoadData object.
        FUN_000ec1c0(GetPvLoadData(), currentCover, nullptr);

        auto performerCount = std::count_if(entry.value()->performers.begin(), entry.value()->performers.end(), [](auto &it) { return !it.fixed; });
        UpdatePerformerDisplay(This + OFF_SONG_LIST, performerCount, This + OFF_PERF_DISP, true);

        PlaySoundEffect("se_ft_sys_enter_01", 1.0);
    }

    return false;
}

// =========================================================================
// =========================================================================

bool PvSelDisplay(u64 This) {
    if (g_UiBlocked || !playing) return false;

    if (!IsSurvival()) {
        auto songList = (AetComposition *)(This + 0x50F8);

        for (int i = 0; i <= 12; i++) {
            auto offset = *(i32 *)(This + OFF_SONG_LIST + 0x9C);
            auto pvs_ptr = (vector<PvSpriteId **> **)(This + OFF_SPR_ARRAY + 0xA0);
            if (pvs_ptr == nullptr || *pvs_ptr == nullptr) continue;

            // .at() aborts on an out-of-range index (no exceptions in this build), and the
            // index comes from a pointer chain whose offsets are unverified. This display
            // callback only became reachable after the display-dispatch fix, so check it.
            u64 idx = *(u64 *)(*(u64 *)(This + OFF_SONG_LIST + 0xB8) + 8 + ((i + offset) * 16));
            auto &pvList = **pvs_ptr;
            if (idx >= pvList.size()) continue;
            auto ppv = pvList.at(idx);
            if (ppv == nullptr || *ppv == nullptr || (*ppv)->pvData == nullptr) continue;
            auto pv = (*ppv)->pvData;
            if (!pv->HasDifficulty(3, true) || pv->id == -1) continue;

            std::string buf = "p_icon_extra";
            if (i + offset < 10) buf += "0";
            buf += std::to_string(i + offset) + "_c";

            auto pplaceholder = songList->find(string(buf.c_str()));
            if (pplaceholder != songList->end()) {
                auto& placeholder = pplaceholder->second;
                SprArgs args;
                args.mat      = placeholder.matrix;
                args.color[3] = placeholder.opacity * 255.0f;
                args.layer    = 11;
                if (i + offset == 5) args.layer = 14;
                args.resolution_mode_sprite = RESOLUTION_MODE_FHD;
                args.resolution_mode_screen = RESOLUTION_MODE_FHD;

                const char *name = "SPR_PS4_MENU_ICON_EXTRA";
                if (i + offset == 5) name = "SPR_PS4_MENU_ICON_EXTRA_SEL";
                auto str = stringRange(name);
                args.id  = *GetSpriteId(nullptr, &str);

                DrawSpr(&args);
            }
        }
    }
    return false;
}

// PC mod pvSel.cpp parity (hide/unhide were dropped in the port but the
// customize screen calls pvSel::unhide(); an UNDEFINED symbol here becomes a
// PLT slot 0 -> pc=0).
void hide () {
    playing = false;
    StopAet (&keyHelpId);
    StopAet (&selectorId);
}
void unhide () { playing = true; }

bool PvSelInit(u64 This) {
    nswgamPVSelTask = This;
    unhide();

    u64 pvLoadData = GetPvLoadData();
    if (pvLoadData) *(i32 *)(pvLoadData + 0x1D08) = -1;
    lastCover = 0;
    return false;
}

bool PvSelDestroy(u64 This) {
    nswgamPVSelTask = 0;
    hide();
    return false;
}

// Parsed with tomlc99, exactly like the PC mod (SwitchPort/ps4/src/menus/
// pvSel.cpp).  The port had switched this to toml++ (the C++ header), and that
// wedged on the nested inline tables.
static void ParseSurvivalDB(const void* data, size_t size) {
    if (data == nullptr || size == 0) return;

    // tomlc99 wants a NUL-terminated, writable buffer.
    std::string text(static_cast<const char*>(data), size);
    text.push_back('\0');

    char errbuf[256] = {};
    toml_table_t* doc = toml_parse(text.data(), errbuf, sizeof(errbuf));
    if (doc == nullptr) return;

    std::unordered_map<i32, std::vector<SurvivalSong>> courses;

    toml_array_t* tomlCourses = toml_array_in(doc, "course");
    if (tomlCourses != nullptr) {
        for (int i = 0;; i++) {
            toml_table_t* course = toml_table_at(tomlCourses, i);
            if (course == nullptr) break;

            toml_datum_t id       = toml_int_in(course, "id");
            toml_datum_t nc_style = toml_string_in(course, "nc_style");
            // `songs = [{...}]` (PC format) or `[[course.song]]` (array of tables).
            toml_array_t* songs   = toml_array_in(course, "songs");
            if (songs == nullptr) songs = toml_array_in(course, "song");

            nc::GameStyle style = nc::GameStyle_Arcade;
            if (nc_style.ok) {
                if (strcmp(nc_style.u.s, "CONSOLE") == 0) style = nc::GameStyle_Console;
                else if (strcmp(nc_style.u.s, "MIXED") == 0) style = nc::GameStyle_Mixed;
                free(nc_style.u.s);
            }

            const i32 cid = id.ok ? static_cast<i32>(id.u.i) : -1;
            if (cid == -1 || songs == nullptr || courses.find(cid) != courses.end()) continue;

            std::vector<SurvivalSong> current_course_songs;
            for (int j = 0;; j++) {
                toml_table_t* song = toml_table_at(songs, j);
                if (song == nullptr) break;

                toml_datum_t pv         = toml_int_in(song, "id");
                toml_datum_t difficulty = toml_int_in(song, "difficulty");
                toml_datum_t extra      = toml_bool_in(song, "extra");
                if (!pv.ok || !difficulty.ok) continue;

                SurvivalSong survival;
                survival.id         = static_cast<i32>(pv.u.i);
                survival.difficulty = static_cast<i32>(difficulty.u.i);
                survival.edition    = (extra.ok && extra.u.b) ? 1 : 0;

                const auto entry = getPvDbEntry(survival.id);
                if (entry.has_value() && entry.value()->HasDifficulty(survival.difficulty, survival.edition)) {
                    if (style != 0) {
                        if (pvsel::CheckSongHasStyleAvailable(survival.id, survival.difficulty, survival.edition, (int)style))
                            current_course_songs.push_back(survival);
                    } else {
                        current_course_songs.push_back(survival);
                    }
                }
            }

            if (current_course_songs.empty()) continue;

            courses[cid] = std::move(current_course_songs);
            survivalIdStyles[cid] = style;

            std::string sprName = "SPR_SURVIVAL_COURSE";
            if (cid < 10) sprName += "0";
            sprName += std::to_string(cid) + "_SEL";
            stringRange name = stringRange(sprName.c_str());

            u32 set = *GetSprSetId(nullptr, &name);
            if (set != (u32)-1) {
                stringRange emptyName = stringRange();
                LoadSprSet(set, &emptyName);
                pendingSprSets.push_back(set);
            }
        }
    }

    toml_free(doc);

    uintptr_t survival_state = SurvivalState();
    if (survival_state == 0) return;

    auto survivalCourses = (diva_ftui::vector<diva_ftui::vector<SurvivalSong>> *)(survival_state + 0x48);
    for (const auto& [course_id, song_list] : courses) {
        survivalIndexIds[survivalCourses->size()] = course_id;

        diva_ftui::vector<SurvivalSong> game_song_list;
        for (const auto& song : song_list) {
            game_song_list.push_back(song);
        }
        survivalCourses->push_back(game_song_list);
    }
}

// Survival-DB parsing (now via tomlc99, like the PC mod).  Set to 0 to park it.
#define SURVIVAL_DB_ENABLED 0

void OnPvDbRead(uint64_t task) {
#if !SURVIVAL_DB_ENABLED
    (void)task;
    return;
#endif
    for (auto it = pendingSprSets.begin(); it != pendingSprSets.end();) {
        if (LoadSprSetFinish(*it) == 0) {
            it = pendingSprSets.erase(it);
        } else {
            ++it;
        }
    }

    int32_t pv_db_state = *reinterpret_cast<int32_t*>(task + 100);

    // NB: SurvivalState() is never null -- the engine itself dereferences
    // *0xcdf3d8 with no check (IsSurvival() is just the object's first byte),
    // so it is a singleton allocated at boot.  There is no "survival off"
    // null to gate on here.
    if (pv_db_state == 0 && !readSurvivalDb && db::DbReady()) {
        readSurvivalDb = true;

        std::unordered_map<i32, std::vector<SurvivalSong>> courses;

        uintptr_t base_addr = exl::util::GetMainModuleInfo().m_Total.m_Start;
        auto* rom_dirs = *reinterpret_cast<libcxx_vector**>(base_addr + 0x00CDF7C0);
        if (!rom_dirs) return;

        auto FileCheckExists_Switch = (bool(*)(libcxx_string*, libcxx_string*))(base_addr + 0x1f4480);

        for (size_t idx = 0; idx < rom_dirs->size(); ++idx) {
            libcxx_string& root_cxx = rom_dirs->begin_[idx];
            std::string root = root_cxx.c_str() ? root_cxx.c_str() : "";

            if (root.size() >= 2 && root[0] == '.' && root[1] == '/') continue;

            std::string full_path = root + "/rom/mod_survival_db.toml";
            libcxx_string cxx_file_path;
            cxx_file_path = full_path;

            if (!FileCheckExists_Switch(&cxx_file_path, nullptr)) continue;

            nn::fs::FileHandle handle;

            if (nn::fs::OpenFile(&handle, full_path.c_str(), nn::fs::OpenMode_Read) == 0) {
                int64_t size = 0;

                // Guard the size: this build is compiled with -fno-exceptions, so a
                // bogus GetFileSize() result fed to std::string(size,'\0') calls
                // std::__throw_length_error -> abort().  Also check ReadFile instead
                // of parsing whatever the buffer happened to hold.
                if (nn::fs::GetFileSize(&size, handle) == 0 && size > 0 && size <= (16 * 1024 * 1024)) {
                    std::string toml_content(static_cast<size_t>(size), '\0');

                    if (nn::fs::ReadFile(handle, 0, toml_content.data(), static_cast<size_t>(size)) == 0)
                        ParseSurvivalDB(toml_content.data(), static_cast<size_t>(size));

                    nn::fs::CloseFile(handle);
                } else {
                    nn::fs::CloseFile(handle);
                }
            }
        }
    }
}

// =========================================================================
// =========================================================================

// FUN_004fa390(uint index) -> const char*: index < 10 ? GET_STR(nameTable[index]) : 0.
// The game returns nullptr for an out-of-range index (e.g. -1); this maps it to "NONE".
HOOK_DEFINE_TRAMPOLINE(CharaIndexGetCharaNameHook) {
    static const char* Callback(i32 index) {
        if (index == -1) return "NONE";
        else return Orig(index);
    }
};

HOOK_DEFINE_TRAMPOLINE(SetPvLoadDataHook) {
    // Ghidra: SetPvLoadData(uint*, uint*, uint) -- the 3rd arg is not a bool; forwarding
    // it as bool would truncate values like 3 -> 1 and change behaviour.
    static void Callback(u64 PvLoadData, PvLoadInfo *info, u32 a3) {
        Orig(PvLoadData, info, a3);
        if (IsSurvival() && Config::enableNewClassics) {
            // Which chart style a survival course plays.
            //
            // The PC mod reads this from the per-course `nc_style` in
            // mod_survival_db.toml (survivalIdStyles). Our toml reader is parked
            // (SURVIVAL_DB_ENABLED == 0), so those maps are empty and the old
            // path reset the state on every survival song -- which forced the
            // arcade chart even when the player had picked console charts in
            // PVsel. Fall back to the style the player actually selected
            // (`pv_sel_selected_style`, kept live by the PVsel Ctrl); a survival
            // song that has no chart in that style drops to arcade.
            i32 index = *(i32 *)(SurvivalState() + 0x28);
            int style = nc::GameStyle_Arcade;
            if (survivalIndexIds.contains(index) && survivalIdStyles.contains(survivalIndexIds[index]))
                style = (int)survivalIdStyles[survivalIndexIds[index]];
            else
                style = nc::GetSharedData().pv_sel_selected_style;

            // Play the selected non-arcade style if this song has it; otherwise
            // try the OTHER non-arcade style (a course song may ship only a
            // console chart, or only a mixed one). Only when the song has no
            // NC chart at all do we reset -- i.e. fall back to the engine's own
            // (arcade) chart, which every playable song has.
            bool ok = false;
            if (style != nc::GameStyle_Arcade) {
                ok = SetStateSong(info->pvId, info->difficulty, info->extra, style);
                if (!ok) {
                    int alt = (style == nc::GameStyle_Console)
                                  ? nc::GameStyle_Mixed : nc::GameStyle_Console;
                    ok = SetStateSong(info->pvId, info->difficulty, info->extra, alt);
                }
            }
            if (!ok)
                ResetStateSong();
            // on success: LEAVE nc_song_entry/nc_chart_entry set -- that is what
            // makes the chart, score mode and result screen follow this style.
        }
    }
};

HOOK_DEFINE_TRAMPOLINE(GetSurvivalSpriteHook) {
    static void Callback(u64 a1, u32 *dummySprId, u32 *sprId, u32 *index, i32 currentIndex, u32 offset) {
        auto survivalCourses = (vector<vector<SurvivalSong>> *)(SurvivalState() + 0x48);
        i32 realIndex        = currentIndex + offset;
        if (realIndex < 0) realIndex += survivalCourses->size();

        if (survivalIndexIds.find(realIndex) == survivalIndexIds.end()) {
            return Orig(a1, dummySprId, sprId, index, currentIndex, offset);
        }

        i32 id = survivalIndexIds[realIndex];

        std::string sprName = "SPR_SURVIVAL_COURSE";
        if (id < 10) sprName += "0";
        sprName += std::to_string(id) + "_SEL";
        stringRange name = stringRange(sprName.c_str());

        *sprId = *GetSpriteId(nullptr, &name);
        if (*sprId == (u32)-1) {
            name   = stringRange("SPR_PS4_MENU_SORT_SURVIVAL_MODDED");
            *sprId = *GetSpriteId(nullptr, &name);
        }

        std::string dummyNameStr = "SPR_PS4_MENU_SORT_SURVIVAL_DUMMY_";
        if (offset < 10) dummyNameStr += "0";
        dummyNameStr += std::to_string(offset);
        name        = stringRange(dummyNameStr.c_str());
        *dummySprId = *GetSpriteId(nullptr, &name);

        *index = realIndex;
    }
};

void init() {
    // InitSongListNumInline::InstallAtOffset(0x00128904);
    // GetMaxSongListNumTotalInline::InstallAtOffset(0x0011986c);
    // GetMaxSongListNumFilteredInline::InstallAtOffset(0x0011998c);

    CharaIndexGetCharaNameHook::InstallAtOffset(0x004fa390);
    SetPvLoadDataHook::InstallAtOffset(0x003d4a80);
    GetSurvivalSpriteHook::InstallAtOffset(0x0012af20);

    // taskAddition addition;
    // addition.init    = PvSelInit;
    // addition.loop    = PVSelLoop;
    // addition.destroy = PvSelDestroy;
    // addition.display = PvSelDisplay;
    // addTaskAddition("PVsel", addition);
}

} // namespace pvSel
