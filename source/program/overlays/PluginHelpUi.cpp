#include "PluginHelpUi.hpp"
#include "lib.hpp"
#include "imgui/imgui.h"
#include <hid.hpp>
#include <cmath>
#include <algorithm>
#include <vector>
#include <string>

#include "../nc/diva_nc.hpp"
#include "../ft_ui/diva_ftui.hpp"
#include <nn/os.hpp>
#include "../logger.hpp"

namespace ImGui {
    extern bool g_imguiHasFocus;
}

namespace PluginHelpUi {

    static constexpr uintptr_t ADDR_MAIN_MENU_INIT = 0x00815150;
    static constexpr uintptr_t ADDR_MAIN_MENU_DEST = 0x008161b0;

    // PS4/FT main menu = the CS_MENU task (created 0x91470: malloc 0x5820 ->
    // ctor 0x90000 -> AddTask(obj, "CS_MENU"); destroyed 0x914e0: DelTask +
    // vtable[1] + clear the singleton). Hook the ctor/destroy exactly like the
    // NSW pair, so the object and its +0x64 state are tracked the same way.
    static constexpr uintptr_t ADDR_PS4_MENU_CTOR = 0x00090000;
    static constexpr uintptr_t ADDR_PS4_MENU_DEST = 0x000914e0;

    static constexpr uintptr_t OFFSET_GAME_STATE     = 0x00B2B92640;
    static constexpr uintptr_t OFFSET_GAME_SUB_STATE = 0x00B2B9265C;

    static bool s_isMainMenuActive = false;      // NSW main menu (init/dest hooks)
    static uintptr_t s_mainMenuInstance = 0;     // NSW main-menu object
    static uintptr_t s_ps4MenuInstance = 0;      // PS4/FT menu object (ctor/destroy hooks)
    static uint64_t  s_ps4GateSince    = 0;      // when the menu became "at rest"
    static uint64_t  s_ps4HideSince    = 0;      // when it left "at rest"
    static bool      s_ps4Shown        = false;  // hint currently shown

    constexpr float DialogBaseW = 780.0f;
    constexpr float DialogBaseH = 510.0f;

    constexpr float AnimSpeedIn  = 8.0f;
    constexpr float AnimSpeedOut = 9.0f;

    enum class AnimState { Closed, Opening, Open, Closing };
    static AnimState s_animState = AnimState::Closed;
    static float s_animProgress  = 0.0f;

    constexpr int TotalPages = 2;
    static int s_currentPage = 0;

    void NotifyMainMenuTask(uintptr_t instance) {
        s_ps4MenuInstance = instance;
    }

    void ClearMainMenuTask() {
        s_ps4MenuInstance = 0;
        s_animState        = AnimState::Closed;
        s_animProgress     = 0.0f;
    }

    bool IsMainMenuActive() {
        // PS4/FT: the menu object is alive (ctor/destroy hooks keep it in sync).
        // State pairs (6/47, 12/32, 6/32) and the item flags (0xa80..) are NOT
        // "menu at rest" on this build -- every attempt to refine the hide with
        // them made the hint disappear entirely. Back to the behaviour that
        // shows correctly; the hide timing stays as it was (a beat late).
        if (s_ps4MenuInstance != 0) {
            // The menu Ctrl keeps +0x64 == 2 at rest (1 enter / 2 rest / 4,5,8
            // press). Timings, in frames at 60 fps: appear 4 frames after the
            // menu settles, disappear 24 frames after it leaves the rest state.
            const bool rest = (*reinterpret_cast<int*>(s_ps4MenuInstance + 0x64) == 2);
            const uint64_t freq = (uint64_t)nn::os::GetSystemTickFrequency();
            const uint64_t now  = (uint64_t)nn::os::GetSystemTick().GetInt64Value();
            if (freq == 0 || now == 0) return s_ps4Shown;

            if (rest) {
                s_ps4HideSince = 0;
                if (s_ps4GateSince == 0) s_ps4GateSince = now;
                if (s_ps4Shown) return true;
                if (now >= s_ps4GateSince && (now - s_ps4GateSince) >= (freq * 4) / 60) {
                    s_ps4Shown = true;      // ~4 frames after settling
                    return true;
                }
                return false;
            }

            s_ps4GateSince = 0;
            if (!s_ps4Shown) return false;
            if (s_ps4HideSince == 0) s_ps4HideSince = now;
            if (now >= s_ps4HideSince && (now - s_ps4HideSince) < (freq * 24) / 60) {
                return true;                // ~24 frames after the press
            }
            s_ps4Shown     = false;
            s_ps4HideSince = 0;
            return false;
        }

        // NSW: its own rule (unchanged).
        if (!s_isMainMenuActive || s_mainMenuInstance == 0) {
            return false;
        }
        int innerState = *reinterpret_cast<int*>(s_mainMenuInstance + 0x64);
        if (innerState != 2) {
            return false;
        }
        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        int curState    = *reinterpret_cast<int*>(base + OFFSET_GAME_STATE);
        int curSubState = *reinterpret_cast<int*>(base + OFFSET_GAME_SUB_STATE);
        return curState == 9 && curSubState == 42;
    }

    bool IsOpen() {
        return s_animState != AnimState::Closed;
    }

    void Open() {
        if (s_animState == AnimState::Closed || s_animState == AnimState::Closing) {
            s_animState = AnimState::Opening;
            ImGui::g_imguiHasFocus = true;
            sound::PlaySelectSE();
        }
    }

    void Close() {
        if (s_animState == AnimState::Open || s_animState == AnimState::Opening) {
            s_animState = AnimState::Closing;
            sound::PlaySelectSE();
        }
    }

    void Toggle() {
        if (IsOpen()) Close();
        else Open();
    }

    HOOK_DEFINE_INLINE(MainMenuInitHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            s_mainMenuInstance = ctx->X[0];
            s_isMainMenuActive = true;
        }
    };

    HOOK_DEFINE_TRAMPOLINE(Ps4MenuCtorHook) {
        static void Callback(uintptr_t self) {
            NotifyMainMenuTask(self);
            Orig(self);
        }
    };

    // The CS menu singleton lives at [module + 0x4d0ee628] (create stores it,
    // destroy clears it). Two objects can pass through the same ctor (log:
    // 0x12aca74000 then 0x12acb83000), so only clear when the one being torn
    // down is the instance we track -- otherwise the help flickered on for a
    // frame and vanished again.
    static uintptr_t CsMenuSingleton() {
        return *reinterpret_cast<uintptr_t*>(
            exl::util::GetMainModuleInfo().m_Total.m_Start + 0x4d0ee628);
    }

    HOOK_DEFINE_TRAMPOLINE(Ps4MenuDestHook) {
        static void Callback(void) {
            const uintptr_t dying = CsMenuSingleton();
            if (dying == 0 || dying == s_ps4MenuInstance) {
                ClearMainMenuTask();
            }
            Orig();
        }
    };

    HOOK_DEFINE_INLINE(MainMenuDestHook) {
        static void Callback(exl::hook::InlineCtx* ctx) {
            s_mainMenuInstance = 0;
            s_isMainMenuActive = false;
            s_animState        = AnimState::Closed;
            s_animProgress     = 0.0f;
        }
    };

    void Init() {
        s_isMainMenuActive = false;
        s_animState        = AnimState::Closed;
        s_animProgress     = 0.0f;
        s_currentPage      = 0;

        // NSW pair (the menu this overlay was written for) and the PS4/FT pair.
        MainMenuInitHook::InstallAtOffset(ADDR_MAIN_MENU_INIT);
        MainMenuDestHook::InstallAtOffset(ADDR_MAIN_MENU_DEST);
        Ps4MenuCtorHook::InstallAtOffset(ADDR_PS4_MENU_CTOR);
        Ps4MenuDestHook::InstallAtOffset(ADDR_PS4_MENU_DEST);
    }

    void Update() {
        if (!IsOpen()) return;

        ImGui::g_imguiHasFocus = true;

        nn::hid::NpadHandheldState s = nn::hid::GetMergedNpadState();
        static uint64_t s_prevBtns = 0;
        uint64_t pressed = s.buttons & ~s_prevBtns;
        s_prevBtns = s.buttons;

        if (pressed & nn::hid::Button::B) {
            Close();
            return;
        }

        if (pressed & (nn::hid::Button::L | nn::hid::Button::Left)) {
            if (s_currentPage > 0) {
                s_currentPage--;
                sound::PlaySelectSE();
            }
        }
        else if (pressed & (nn::hid::Button::R | nn::hid::Button::Right)) {
            if (s_currentPage < TotalPages - 1) {
                s_currentPage++;
                sound::PlaySelectSE();
            }
        }
    }

    static void DrawBoldText(ImDrawList* drawList, ImVec2 pos, ImU32 col, const char* text) {
        drawList->AddText(pos, col, text);
        drawList->AddText(ImVec2(pos.x + 1.0f, pos.y), col, text);
        drawList->AddText(ImVec2(pos.x, pos.y + 0.5f), col, text);
    }

    struct HelpEntry {
        std::string combo;
        std::string desc;
        bool isSeparator = false;
    };

    static std::vector<HelpEntry> GetPage1Items() {
        return {
            { "Hold Plus + Minus",       "Toggle Main Debug Menu (Mot&Wind, GamestateSwitcher, SavedataBackup)" },
            { "Hold ZL + ZR",            "Toggle Mouse Focus (Game / ImGUI)" },
            { "Hold L3 + R3 / F10",      "Input Overlay (Gamepad / Keyboard)" },
            { "Hold L3 + R3 + ZR",       "Resolution Scaler & PostProcess Tuning" },
            { "Hold L3 + R3 + R",        "Volume Booster (BGM / Buttons / SE up to 500%)" },
            { "Hold L3 + R3 + L",        "Screen Dimmer (Smooth Brightness Reduction)" },
            { "Hold L3 + R3 + L + R",    "Character Scale Overlay (P1 - P6)" },
            { "Hold L3 + R3 + ZL",       "Memory Scanner (L3 to update)" },
            { "Hold L3 + R3 + Plus",     "FPS Counter Overlay" },
            { "Hold L3 + Plus",         "Take Native Screenshot" },

            { "", "", true },

            { "Song Search (ID)",        "Direct jump by numerical PV ID" },
            { "Song Search (Name)",      "Direct jump by name (fuzzy search)" },

            { "", "", true },

            { "Random: Partial",         "Swaps note types by groups (Lane Shuffle)" },
            { "Random: Full",            "Randomizes each note individually" },
            { "Random Chance",           "Per-note random chance (0% - 100%)" }
        };
    }

    static std::vector<HelpEntry> GetPage2Items() {
        return {
            { "L + R + Minus",           "Enable / Disable Camera Override" },
            { "D-Pad (All)",             "Move Forward / Backward / Left / Right" },
            { "Right Stick",             "Look in Desired Direction (Yaw / Pitch)" },
            { "B / X",                   "Move Camera Down / Up (Elevation)" },
            { "L / R",                   "Zoom Out / Zoom In (Field of View)" },
            { "Hold Y + L/R",            "Roll / Lean Camera Left / Right" },
            { "R3",                      "One/Two clicks enables boost/slow mode" },
            { "A (Single Press)",        "Freeze/Pause Scene Without In-Game Menu" },

            { "", "", true },

            { "L + R + Plus",            "Enable / Disable Debug Mode" },
            { "L3",                      "Toggle Virtual Mouse Simulation" },
            { "Left Stick / Sensor",     "Move Mouse Cursor" },
            { "ZL / 1-Finger Tap",       "Left Mouse Click" },
            { "ZR / 2-Fingers Tap",      "Right Mouse Click" },
            { "Hold Y",                  "Mouse Movement Speed Boost" },
            { "L + R + D-Pad Up",        "Jump to Test Mode State" },
            { "L + R + D-Pad Down",      "Jump to Data Test State" },
            { "L + R + D-Pad Left",      "Jump to CS Menu (Instant Crash)" },
            { "L + R + D-Pad Right",     "Jump to Menu Switch (Main Menu)" }
        };
    }

    void Draw() {
        Update();

        if (s_animState == AnimState::Closed) return;

        ImGuiIO& io = ImGui::GetIO();
        float dt = io.DeltaTime > 0.0f ? io.DeltaTime : (1.0f / 60.0f);

        if (s_animState == AnimState::Opening) {
            s_animProgress += dt * AnimSpeedIn;
            if (s_animProgress >= 1.0f) {
                s_animProgress = 1.0f;
                s_animState = AnimState::Open;
            }
        }
        else if (s_animState == AnimState::Closing) {
            s_animProgress -= dt * AnimSpeedOut;
            if (s_animProgress <= 0.0f) {
                s_animProgress = 0.0f;
                s_animState = AnimState::Closed;
                ImGui::g_imguiHasFocus = false;
                return;
            }
        }

        float s = io.DisplaySize.y / 720.0f;

        float alpha = std::clamp(s_animProgress, 0.0f, 1.0f);
        float scale = (0.88f + 0.12f * std::sin(alpha * 1.5707963f)) * s;

        float curW = DialogBaseW * scale;
        float curH = DialogBaseH * scale;
        ImVec2 center((io.DisplaySize.x - curW) * 0.5f, (io.DisplaySize.y - curH) * 0.5f);

        ImGui::SetNextWindowPos(center, ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(curW, curH), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.0f);

        ImGuiWindowFlags winFlags = ImGuiWindowFlags_NoTitleBar |
                                    ImGuiWindowFlags_NoResize |
                                    ImGuiWindowFlags_NoMove |
                                    ImGuiWindowFlags_NoScrollbar |
                                    ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_NoFocusOnAppearing;

        if (ImGui::Begin("##PluginHelpNCWindow", nullptr, winFlags)) {
            ImDrawList* drawList = ImGui::GetWindowDrawList();
            drawList->PushClipRectFullScreen();

            drawList->AddRectFilled(center, ImVec2(center.x + curW, center.y + curH), IM_COL32(245, 252, 252, (int)(248.0f * alpha)), 14.0f * s);
            drawList->AddRect(center, ImVec2(center.x + curW, center.y + curH), IM_COL32(0, 206, 209, (int)(225.0f * alpha)), 14.0f * s, 0, 2.5f * s);

            // 1. Top Header Bar (Vertically centered title)
            float topH = 38.0f * scale;
            drawList->AddRectFilled(center, ImVec2(center.x + curW, center.y + topH), IM_COL32(0, 150, 180, (int)(250.0f * alpha)), 14.0f * s, ImDrawFlags_RoundCornersTop);

            const char* topTitle = "MikuMikuSwitchPlugin Manual";
            ImGui::SetWindowFontScale(1.60f);
            ImVec2 topTextSz = ImGui::CalcTextSize(topTitle);
            float topTitleY = center.y + (topH - topTextSz.y) * 0.5f;
            DrawBoldText(drawList, ImVec2(center.x + (curW - topTextSz.x) * 0.5f, topTitleY), IM_COL32(255, 255, 255, (int)(255.0f * alpha)), topTitle);
            ImGui::SetWindowFontScale(1.0f);

            // 2. Banner Ribbon (Vertically centered text and tags)
            const char* bannerTitles[TotalPages] = { "System & Overlay Hotkeys", "Freecam & In-Game Debug" };
            float ribbonW = 320.0f * scale;
            float ribbonH = 26.0f * scale;
            ImVec2 ribbonPos(center.x + (curW - ribbonW) * 0.5f, center.y + 45.0f * s);
            drawList->AddRectFilled(ribbonPos, ImVec2(ribbonPos.x + ribbonW, ribbonPos.y + ribbonH), IM_COL32(24, 88, 160, (int)(235.0f * alpha)), 8.0f * s);

            ImGui::SetWindowFontScale(1.40f);
            ImVec2 bTextSz = ImGui::CalcTextSize(bannerTitles[s_currentPage]);
            float bTextY = ribbonPos.y + (ribbonH - bTextSz.y) * 0.5f;
            DrawBoldText(drawList, ImVec2(ribbonPos.x + (ribbonW - bTextSz.x) * 0.5f, bTextY), IM_COL32(255, 255, 255, (int)(255.0f * alpha)), bannerTitles[s_currentPage]);
            ImGui::SetWindowFontScale(1.0f);

            const char* leftTag = "Touch / Sensor / Motion Supported";
            ImVec2 leftTagSz = ImGui::CalcTextSize(leftTag);
            float tagY = ribbonPos.y + (ribbonH - leftTagSz.y) * 0.5f;
            DrawBoldText(drawList, ImVec2(center.x + 22.0f * s, tagY), IM_COL32(0, 160, 185, (int)(230.0f * alpha)), leftTag);

            const char* rightTag = "Version 13.0";
            ImVec2 rightTagSz = ImGui::CalcTextSize(rightTag);
            DrawBoldText(drawList, ImVec2(center.x + curW - 24.0f * s - rightTagSz.x, tagY), IM_COL32(0, 160, 185, (int)(230.0f * alpha)), rightTag);

            // 3. Dynamic Vertical Centering of Items List
            auto items = (s_currentPage == 0) ? GetPage1Items() : GetPage2Items();

            // Page 1 carries one more row than the original layout accounted for (the
            // screenshot entry). 14 items + 2 separators at 29/22.5 overran the ~397*s
            // space above the footer by ~19px, so rows sit a touch tighter (~21px total).
            float rowH    = (s_currentPage == 0) ? (25.5f * s) : (21.0f * s);
            float pillW   = (curW - 40.0f * s);
            float pillH   = (s_currentPage == 0) ? (20.0f * s) : (19.5f * s);
            float sepH    = (s_currentPage == 0) ? (7.0f * s)  : (8.0f * s);
            float keyColW = 210.0f * scale;

            float totalListH = 0.0f;
            for (size_t i = 0; i < items.size(); i++) {
                if (items[i].isSeparator) {
                    totalListH += sepH;
                } else {
                    totalListH += (i == items.size() - 1) ? pillH : rowH;
                }
            }

            float topContentBottom = ribbonPos.y + ribbonH + 8.0f * s;
            float footerTop        = center.y + curH - 34.0f * s;
            float availH           = footerTop - topContentBottom;

            float curY = topContentBottom;
            if (availH > totalListH) {
                curY = topContentBottom + (availH - totalListH) * 0.5f;
            }

            for (size_t i = 0; i < items.size(); i++) {
                if (items[i].isSeparator) {
                    float sepY = curY + sepH * 0.4f;
                    drawList->AddLine(ImVec2(center.x + 24.0f * s, sepY), ImVec2(center.x + curW - 24.0f * s, sepY),
                                      IM_COL32(0, 180, 200, (int)(180.0f * alpha)), 1.5f);
                    curY += sepH;
                    continue;
                }

                ImVec2 pPos(center.x + 20.0f * s, curY);

                drawList->AddRectFilled(pPos, ImVec2(pPos.x + pillW, pPos.y + pillH), IM_COL32(230, 238, 242, (int)(210.0f * alpha)), pillH * 0.4f);
                drawList->AddRect(pPos, ImVec2(pPos.x + pillW, pPos.y + pillH), IM_COL32(185, 202, 212, (int)(150.0f * alpha)), pillH * 0.4f, 0, 1.0f);

                float keyCapH = pillH - 3.0f * s;
                ImVec2 keyCapMin(pPos.x + 3.0f * s, pPos.y + 1.5f * s);
                ImVec2 keyCapMax(pPos.x + keyColW, pPos.y + pillH - 1.5f * s);
                drawList->AddRectFilled(keyCapMin, keyCapMax, IM_COL32(0, 155, 170, (int)(235.0f * alpha)), keyCapH * 0.4f);

                ImVec2 keyTextSz = ImGui::CalcTextSize(items[i].combo.c_str());
                float keyTextY = keyCapMin.y + (keyCapH - keyTextSz.y) * 0.5f;
                DrawBoldText(drawList, ImVec2(keyCapMin.x + (keyColW - 3.0f * s - keyTextSz.x) * 0.5f, keyTextY),
                             IM_COL32(255, 255, 255, (int)(255.0f * alpha)), items[i].combo.c_str());

                float descX = pPos.x + keyColW + 12.0f * s;
                ImVec2 descTextSz = ImGui::CalcTextSize(items[i].desc.c_str());
                float descTextY = pPos.y + (pillH - descTextSz.y) * 0.5f;
                drawList->AddText(ImVec2(descX, descTextY),
                                  IM_COL32(40, 55, 70, (int)(240.0f * alpha)), items[i].desc.c_str());

                curY += rowH;
            }

            // 4. Footer Bar (Vertically centered navigation)
            float footerAreaH = 34.0f * s;
            float footerCenterY = center.y + curH - footerAreaH * 0.5f;

            std::string pageStr = (s_currentPage == 0) ? "<   Page 1 / 2   >" : "<   Page 2 / 2   >";
            ImVec2 pageSz = ImGui::CalcTextSize(pageStr.c_str());
            DrawBoldText(drawList, ImVec2(center.x + (curW - pageSz.x) * 0.5f, footerCenterY - pageSz.y * 0.5f),
                         IM_COL32(0, 150, 180, (int)(255.0f * alpha)), pageStr.c_str());

            ImVec2 lSz = ImGui::CalcTextSize("[L]");
            DrawBoldText(drawList, ImVec2(center.x + 35.0f * s, footerCenterY - lSz.y * 0.5f),
                         IM_COL32(0, 130, 155, (int)(230.0f * alpha)), "[L]");

            ImVec2 rSz = ImGui::CalcTextSize("[R]");
            DrawBoldText(drawList, ImVec2(center.x + curW - 35.0f * s - rSz.x, footerCenterY - rSz.y * 0.5f),
                         IM_COL32(0, 130, 155, (int)(230.0f * alpha)), "[R]");

            drawList->PopClipRect();
        }
        ImGui::End();
    }

} // namespace PluginHelpUi
