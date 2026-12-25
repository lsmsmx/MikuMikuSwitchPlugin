#include "DebugMode.hpp"
#include "Config.hpp"
#include "macros.hpp"
#include "fs.hpp"
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <algorithm>
#include <nn/os.hpp>
#include "ImGui.hpp"
#include "overlays/InputOverlay.hpp"
#include "logger.hpp"


// =========================================================
// ADDRESSES & CONSTANTS (NSO = Ghidra - 0x100)
// =========================================================
#define ADDR_CHANGE_GAME_STATE      FIX(0x00217010)
#define ADDR_CHANGE_GAME_SUB_STATE  FIX(0x00216810)
#define ADDR_ENGINE_UPDATE_TICK     FIX(0x00201010)
#define ADDR_GET_INPUT_STATE        FIX(0x001FD580)
#define ADDR_BOUNDING_BOX           FIX(0x00341BB0)

#define ADDR_PATCH_GUI_DRAW         FIX(0x00201658)
#define ADDR_PATCH_SHOW_SPRITES_1   FIX(0x0041EC10)
#define ADDR_PATCH_SHOW_SPRITES_2   FIX(0x0041EC30)
#define ADDR_PATCH_NOP_1            FIX(0x003354AC)
#define ADDR_PATCH_NOP_2            FIX(0x003354C4)

namespace DebugMode {

// The game's own "play NAME in SCENE" helper (0x21f790): DT_AET (state 3 /
// sub 15) and the rest of the DT_* family ask for sets the modded asset files
// no longer ship; FindSceneEntry answers with its DEFAULT entry (packed id at
// +0x18 == 0) and CreateLayer ABORTS the process. Guard: a not-loaded scene
// fails the play instead of killing the game. Lives HERE (not in mod_ft) so
// the debug screens work with ft_ui disabled, where mod_ft never runs.
typedef int32_t *(*FindSceneEntryAetT)(uint64_t mgr, int32_t sceneId);

static bool IsAetSceneLoaded(int32_t sceneId) {
    const uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    const uint64_t mgr  = *reinterpret_cast<const uint64_t *>(base + 0xCDF520);
    const uint64_t mgr2 = *reinterpret_cast<const uint64_t *>(base + 0xCDF700);
    if (mgr == 0 || mgr2 == 0) return false;

    auto FindSceneEntryAet = reinterpret_cast<FindSceneEntryAetT>(base + 0x001E26C0);
    int32_t *e = FindSceneEntryAet(mgr, sceneId);
    if (e == nullptr) return false;

    const uint32_t packed = *reinterpret_cast<const uint32_t *>(
        reinterpret_cast<const uint8_t *>(e) + 0x18);
    if (packed == 0) return false;

    const int32_t targetSet = static_cast<int32_t>(packed >> 16);
    const uint32_t sceneIdx = packed & 0xFFFF;

    const uintptr_t endNode = static_cast<uintptr_t>(mgr2) + 0x70;
    uintptr_t cur = *reinterpret_cast<const uintptr_t *>(endNode);
    uintptr_t cand = endNode;

    while (cur != 0) {
        const int32_t key = *reinterpret_cast<const int32_t *>(cur + 0x20);
        if (key < targetSet) {
            cur = *reinterpret_cast<const uintptr_t *>(cur + 0x08);
        } else {
            cand = cur;
            cur = *reinterpret_cast<const uintptr_t *>(cur + 0x00);
        }
    }

    if (cand == endNode) return false;
    if (*reinterpret_cast<const int32_t *>(cand + 0x20) != targetSet) return false;

    const uintptr_t setObj = cand + 0x28;
    const uintptr_t scenes = *reinterpret_cast<const uintptr_t *>(setObj + 0x10);
    const uint32_t sceneCount = *reinterpret_cast<const uint32_t *>(setObj + 0x18);
    if (scenes == 0 || sceneIdx >= sceneCount) return false;

    const uintptr_t scenePtr = *reinterpret_cast<const uintptr_t *>(
        scenes + static_cast<uint64_t>(sceneIdx) * 8);
    return scenePtr != 0;
}

HOOK_DEFINE_TRAMPOLINE(AetPlayGuardHook) {
    static uint64_t Callback(uint64_t nameStr, int32_t sceneId, uint32_t action) {
        if (!IsAetSceneLoaded(sceneId)) {
            return 0;
        }
        return Orig(nameStr, sceneId, action);
    }
};

// 0x0021f6b0 -> FUN_001dfff0 (float)
HOOK_DEFINE_TRAMPOLINE(AetGetFloat1GuardHook) {
    static float Callback(int32_t sceneId) {
        if (!IsAetSceneLoaded(sceneId)) {
            return 0.0f;
        }
        return Orig(sceneId);
    }
};

// 0x0021f6e0 -> FUN_001e0040 (float)
HOOK_DEFINE_TRAMPOLINE(AetGetFloat2GuardHook) {
    static float Callback(int32_t sceneId) {
        if (!IsAetSceneLoaded(sceneId)) {
            return 0.0f;
        }
        return Orig(sceneId);
    }
};

// 0x0021f710 -> FUN_001e0090 (float)
HOOK_DEFINE_TRAMPOLINE(AetGetLayerUnkGuardHook) {
    static float Callback(int32_t sceneId, uint64_t arg2) {
        if (!IsAetSceneLoaded(sceneId)) {
            return 0.0f;
        }
        return Orig(sceneId, arg2);
    }
};

// 0x0021f750 (GetLayerFrame) -> FUN_001e0170 (float)
HOOK_DEFINE_TRAMPOLINE(AetGetLayerFrameGuardHook) {
    static float Callback(int32_t sceneId, uint64_t arg2) {
        if (!IsAetSceneLoaded(sceneId)) {
            return -1.0f;
        }
        return Orig(sceneId, arg2);
    }
};

    bool g_DebugModeEnabled = false;

    // Safe transition queue (PC delay simulation)
    static GameState g_targetState = GameState::MAX;
    static GameSubState g_targetSubState = GameSubState::MAX;
    static int g_transitionTimer = 0;

    typedef void (*ChangeGameStateT)(int32_t state);
    typedef void (*ChangeGameSubStateT)(uint32_t state, int32_t substate);
    typedef DivaInputState* (*GetInputStateT)(uint32_t player);

    void ChangeGameState(GameState state) {
        auto func = (ChangeGameStateT)(exl::util::GetMainModuleInfo().m_Total.m_Start + ADDR_CHANGE_GAME_STATE);
        func(static_cast<int32_t>(state));
    }

    void ChangeGameSubState(GameState state, GameSubState substate) {
        auto func = (ChangeGameSubStateT)(exl::util::GetMainModuleInfo().m_Total.m_Start + ADDR_CHANGE_GAME_SUB_STATE);
        func(static_cast<uint32_t>(state), static_cast<int32_t>(substate));
    }

    void RequestStateChange(GameState state, GameSubState substate) {
        ChangeGameState(GameState::DATA_TEST);
        g_targetState = state;
        g_targetSubState = substate;
        g_transitionTimer = 15;
    }

    void ToggleDebugModePatches() {
        if (g_DebugModeEnabled) {
            exl::patch::CodePatcher(ADDR_PATCH_GUI_DRAW).Write<uint32_t>(0x2A0003F3);
            exl::patch::CodePatcher(ADDR_PATCH_SHOW_SPRITES_1).Write<uint32_t>(0x1400000B);
            exl::patch::CodePatcher(ADDR_PATCH_SHOW_SPRITES_2).Write<uint32_t>(0x14000003);
            exl::patch::CodePatcher(ADDR_PATCH_NOP_1).Write<uint32_t>(0xD503201F);
            exl::patch::CodePatcher(ADDR_PATCH_NOP_2).Write<uint32_t>(0xD503201F);
        } else {
            exl::patch::CodePatcher(ADDR_PATCH_GUI_DRAW).Write<uint32_t>(0x320007E0);
            exl::patch::CodePatcher(ADDR_PATCH_SHOW_SPRITES_1).Write<uint32_t>(0x36000160);
            exl::patch::CodePatcher(ADDR_PATCH_SHOW_SPRITES_2).Write<uint32_t>(0x36000060);
            exl::patch::CodePatcher(ADDR_PATCH_NOP_1).Write<uint32_t>(0x360000A0);
            exl::patch::CodePatcher(ADDR_PATCH_NOP_2).Write<uint32_t>(0x360000A0);
        }
    }

    void ProcessDebugInputs() {
        // Suppress the game debug cursor whenever an imgui window owns the screen.
        // Previously this only checked g_isMenuOpen, so a motion/wind sub-window left
        // open after the main window was closed (its X does not clear g_imguiHasFocus)
        // let the game cursor move together with the imgui cursor.
        if (ImGui::g_isFullWindowOpen && ImGui::g_imguiHasFocus) {
            return;
        }

        nn::hid::NpadHandheldState mergedState = nn::hid::GetMergedNpadState();
        uint64_t keysHeld = mergedState.buttons;

        static uint64_t s_prevKeys = 0;
        uint64_t keysDown = keysHeld & ~s_prevKeys;
        s_prevKeys = keysHeld;

        // Toggle debug mode (L + R + Plus)
        if ((keysHeld & nn::hid::Button::L) && (keysHeld & nn::hid::Button::R) && (keysDown & nn::hid::Button::Plus)) {
            g_DebugModeEnabled = !g_DebugModeEnabled;
            ToggleDebugModePatches();
        }

        if (!g_DebugModeEnabled) return;

        if ((keysHeld & nn::hid::Button::L) && (keysHeld & nn::hid::Button::R)) {
            if (keysDown & nn::hid::Button::Down)   { ChangeGameState(GameState::DATA_TEST); }
            if (keysDown & nn::hid::Button::Up)     { ChangeGameState(GameState::TEST_MODE); }
            if (keysDown & nn::hid::Button::Right)  { ChangeGameState(GameState::MENU_SWITCH); }
            if (keysDown & nn::hid::Button::Left)   { RequestStateChange(GameState::CS_MENU, static_cast<GameSubState>(32)); }
        }

        GetInputStateT GetInput = (GetInputStateT)(exl::util::GetMainModuleInfo().m_Total.m_Start + ADDR_GET_INPUT_STATE);
        DivaInputState* dis = GetInput(0);
        if (!dis) return;

        // Toggle mouse input
        static bool s_mouseEnabled = false;
        if (keysDown & nn::hid::Button::LStick) { s_mouseEnabled = !s_mouseEnabled; }

        if (keysHeld & nn::hid::Button::RStick) {
            dis->Key = 0x11; // VK_CONTROL

            if (!s_mouseEnabled) {
                struct SceneEntry { int32_t state; int32_t sub; };
                static const SceneEntry SCENES[] = {
                    {0, 0}, {0, 1}, {12, 2}, {12, 3}, {12, 4}, {12, 5}, {12, 6}, {12, 7},
                    {9, 8}, {3, 8}, {3, 9}, {3, 10}, {3, 11}, {3, 12}, {3, 13}, {3, 14}, {3, 15}, {3, 16},
                    {3, 17}, {3, 18}, {3, 19}, {3, 20}, {3, 21}, {3, 22}, {3, 23}, {3, 24},
                    {3, 25}, {3, 26}, {3, 27}, {3, 28}, {4, 29}, {5, 30}, {3, 31}, {12, 32},
                    {12, 33}, {12, 34}, {12, 35}, {12, 312}, {12, 37}, {12, 38}, {12, 39}, {12, 40},
                    {12, 41}, {12, 42}, {12, 43}, {12, 44}, {12, 45}, {12, 46}, {2, 47}
                };
                constexpr int SCENE_COUNT = sizeof(SCENES) / sizeof(SCENES[0]);

                static int32_t s_SelectedIdx = 9;

                if (keysDown & nn::hid::Button::Down) { s_SelectedIdx = (s_SelectedIdx + 1) % SCENE_COUNT; }
                if (keysDown & nn::hid::Button::Up)   { s_SelectedIdx = (s_SelectedIdx - 1 + SCENE_COUNT) % SCENE_COUNT; }
                if (keysDown & nn::hid::Button::A) {
                    RequestStateChange(static_cast<GameState>(SCENES[s_SelectedIdx].state),
                                       static_cast<GameSubState>(SCENES[s_SelectedIdx].sub));
                }
            }
        } else {
            dis->Key = 0;
        }

        if (s_mouseEnabled) {
            bool block = (keysHeld & nn::hid::Button::L) || (keysHeld & nn::hid::Button::R);
            bool isZL = (keysHeld & nn::hid::Button::ZL) && !block;
            bool isZR = (keysHeld & nn::hid::Button::ZR) && !block;

            // Read live engine width and height directly from memory
            uintptr_t mainBase = exl::util::GetMainModuleInfo().m_Total.m_Start;
            uint32_t engineWidth  = *(uint32_t*)(mainBase + 0x00CA896C); // 4 bytes earlier (Width)
            uint32_t engineHeight = *(uint32_t*)(mainBase + 0x00CA8970); // Current address (Height)

            // Dynamic scale factors based on actual memory values
            float scaleX = (float)engineWidth  / 1280.0f;
            float scaleY = (float)engineHeight / 720.0f;

            static uint64_t lastTick = 0;
            uint64_t currentTick = nn::os::GetSystemTick().GetInt64Value();
            float dt = 1.0f / 60.0f;
            if (lastTick != 0) {
                uint64_t freq = nn::os::GetSystemTickFrequency();
                dt = (float)(currentTick - lastTick) / (float)freq;
                if (dt <= 0.0f || dt > 0.1f) dt = 1.0f / 60.0f;
            }
            lastTick = currentTick;

            float frameComp = dt * 60.0f;

            // 1. Joystick movement
            float lx = (float)mergedState.analogStickL[0] / 32767.0f;
            float ly = (float)mergedState.analogStickL[1] / 32767.0f;
            float speed = (keysHeld & nn::hid::Button::Y) ? 12.0f : 5.0f;

            if (std::abs(lx) > 0.15f) dis->MouseX += (int32_t)(speed * lx * frameComp);
            if (std::abs(ly) > 0.15f) dis->MouseY -= (int32_t)(speed * ly * frameComp);

            // 2. USB Mouse support
            if (nn::hid::GetMouseState) {
                nn::hid::MouseState ms = {};
                nn::hid::GetMouseState(&ms);
                dis->MouseX += ms.deltaX;
                dis->MouseY += ms.deltaY;
                if (ms.buttons & 1) isZL = true;
                if (ms.buttons & 2) isZR = true;
            }

            // 3. Touch Screen with dynamic resolution mapping
            static int s_touchFrames = 0;
            static int s_maxFingersThisSession = 0;

            if (nn::hid::GetTouchScreenState) {
                nn::hid::TouchScreenState ts = {};
                nn::hid::GetTouchScreenState(&ts);

                if (ts.count > 0) {
                    // Touchscreen bezel deadzone compensation
                    // Fingers cannot physically hit raw 0 or 1279 due to finger pad radius
                    const float marginX = 35.0f; // ~5-6mm horizontal bezel offset
                    const float marginY = 25.0f; // ~4-5mm vertical bezel offset

                    // Normalize touch to 0.0 .. 1.0 with deadzone expansion
                    float normX = ((float)ts.touches[0].x - marginX) / (1280.0f - (2.0f * marginX));
                    float normY = ((float)ts.touches[0].y - marginY) / (720.0f - (2.0f * marginY));

                    // Clamp normalized values to true screen bounds
                    normX = std::clamp(normX, 0.0f, 1.0f);
                    normY = std::clamp(normY, 0.0f, 1.0f);

                    // Project directly to the active engine resolution
                    dis->MouseX = (int32_t)(normX * (float)(engineWidth - 1));
                    dis->MouseY = (int32_t)(normY * (float)(engineHeight - 1));

                    s_touchFrames++;
                    if (ts.count > s_maxFingersThisSession) {
                        s_maxFingersThisSession = ts.count;
                    }

                    if (s_touchFrames > 3) {
                        if (s_maxFingersThisSession >= 2) {
                            isZR = true;
                        } else {
                            isZL = true;
                        }
                    }
                } else {
                    s_touchFrames = 0;
                    s_maxFingersThisSession = 0;
                }
            }

            // Clamp cursor to the actual engine resolution
            dis->MouseX = std::clamp(dis->MouseX, 0, (int32_t)engineWidth - 1);
            dis->MouseY = std::clamp(dis->MouseY, 0, (int32_t)engineHeight - 1);

            // Apply bits to the engine structure
            static bool s_zlPressed = false;
            static bool s_zrPressed = false;

            if (isZL) {
                dis->SetBit(100, !s_zlPressed, DivaInputState::Type_Tapped);
                dis->SetBit(100, true, DivaInputState::Type_Down);
                dis->SetBit(100, false, DivaInputState::Type_Released);
                s_zlPressed = true;
            } else {
                dis->SetBit(100, false, DivaInputState::Type_Tapped);
                dis->SetBit(100, false, DivaInputState::Type_Down);
                dis->SetBit(100, s_zlPressed, DivaInputState::Type_Released);
                s_zlPressed = false;
            }

            if (isZR) {
                dis->SetBit(102, !s_zrPressed, DivaInputState::Type_Tapped);
                dis->SetBit(102, true, DivaInputState::Type_Down);
                dis->SetBit(102, false, DivaInputState::Type_Released);
                s_zrPressed = true;
            } else {
                dis->SetBit(102, false, DivaInputState::Type_Tapped);
                dis->SetBit(102, false, DivaInputState::Type_Down);
                dis->SetBit(102, s_zrPressed, DivaInputState::Type_Released);
                s_zrPressed = false;
            }
        }
    }

    struct BoundingBox { float x, y, w, h; };

    HOOK_DEFINE_TRAMPOLINE(DwScrollableGetBoundingBoxHook) {
        static BoundingBox Callback(void* this_ptr) {
            if (!g_DebugModeEnabled) return Orig(this_ptr);

            uintptr_t a1 = (uintptr_t)this_ptr;
            float v2_orig = *(float*)(a1 + 0x40);
            float v3_orig = *(float*)(a1 + 0x44);
            bool v4_flag = (*(uint8_t*)(a1 + 0x51) & 0x08) == 0;

            BoundingBox box = { 0.0f, 0.0f, v2_orig, v3_orig };

            if (!v4_flag) {
                box.x = 2.0f;
                box.y = 2.0f;
                box.w = v2_orig - 4.0f;
                box.h = v3_orig - 4.0f;
            }

            uint64_t v5_parent = *(uint64_t*)(a1 + 0xD8);
            if (v5_parent) {
                box.w -= *(float*)(v5_parent + 0x40);
            }
            return box;
        }
    };

    HOOK_DEFINE_TRAMPOLINE(EngineUpdateTickHook) {
        static uint64_t Callback() {
            uint64_t result = Orig();

            if (g_transitionTimer > 0) {
                g_transitionTimer--;
                if (g_transitionTimer == 0 && g_targetState != GameState::MAX) {
                    ChangeGameSubState(g_targetState, g_targetSubState);
                    g_targetState = GameState::MAX;
                    g_targetSubState = GameSubState::MAX;
                }
            } else {
                ProcessDebugInputs();
            }
            return result;
        }
    };

    void Init() {
        if (!Config::enableDebug) return;

        // DT_AET / DT_* screens must not Abort on a set the mod pack lacks --
        // installed here so it works with ft_ui disabled too.
        AetPlayGuardHook::InstallAtOffset(0x0021F790);
        AetGetFloat1GuardHook::InstallAtOffset(0x0021F6B0);
        AetGetFloat2GuardHook::InstallAtOffset(0x0021F6E0);
        AetGetLayerUnkGuardHook::InstallAtOffset(0x0021F710);
        AetGetLayerFrameGuardHook::InstallAtOffset(0x0021F750);

        EngineUpdateTickHook::InstallAtOffset(ADDR_ENGINE_UPDATE_TICK);
        DwScrollableGetBoundingBoxHook::InstallAtOffset(ADDR_BOUNDING_BOX);

        exl::patch::CodePatcher(FIX(0x002F8370)).Write<uint32_t>(0x7144011F);
        exl::patch::CodePatcher(FIX(0x0028DB18)).Write<uint32_t>(0x7144007F);
        exl::patch::CodePatcher(FIX(0x0028DB6C)).Write<uint32_t>(0x7144007F);
        exl::patch::CodePatcher(FIX(0x0028E2F4)).Write<uint32_t>(0x7144007F);
        //exl::patch::CodePatcher(FIX(0x00294D10)).Write<uint32_t>(0x7144011F); // not safe, breaks array
        exl::patch::CodePatcher(FIX(0x002FEB80)).Write<uint32_t>(0x714402DF);
        exl::patch::CodePatcher(FIX(0x003680D0)).Write<uint32_t>(0xF14402BF);
        exl::patch::CodePatcher(FIX(0x00316EB0)).Write<uint32_t>(0x92800003);
        exl::patch::CodePatcher(FIX(0x00316F4C)).Write<uint32_t>(0x92800003);
        exl::patch::CodePatcher(FIX(0x002F8504)).Write<uint32_t>(0x92800003);
    }
}
