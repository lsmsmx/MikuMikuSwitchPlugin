#include "TouchSlider.hpp"
#include "ImGui.hpp"
#include "DebugMode.hpp"
#include "hid.hpp"
#include <nn/os.hpp>
#include <cmath>
#include <algorithm>

namespace TouchSlider {

    struct FingerTracker {
        bool active = false;
        uint32_t fingerId = 0;
        int32_t peakX = 0, peakY = 0;
        int32_t prevX = 0, prevY = 0;
        int32_t dirX = 0, dirY = 0;
    };

    static FingerTracker s_leftSide;
    static FingerTracker s_rightSide;
    static uint64_t s_lastUpdateTick = 0;

    static void ResetTracker(FingerTracker& tr) {
        tr.active = false;
        tr.fingerId = 0;
        tr.peakX = 0;
        tr.peakY = 0;
        tr.prevX = 0;
        tr.prevY = 0;
        tr.dirX = 0;
        tr.dirY = 0;
    }

    static void UpdateTracker(FingerTracker& tr, int32_t x, int32_t y,
                              int32_t startDz, int32_t revDz, int32_t crossDz) {
        int32_t dx = x - tr.peakX;
        int32_t dy = y - tr.peakY;
        int32_t moveX = x - tr.prevX;
        int32_t moveY = y - tr.prevY;

        if (tr.dirX == 0 && tr.dirY == 0) {
            if (dx * dx + dy * dy >= startDz * startDz) {
                if (std::abs(dx) >= std::abs(dy)) {
                    tr.dirX = (dx > 0) ? 1 : -1;
                } else {
                    tr.dirY = (dy < 0) ? 1 : -1;
                }
                tr.peakX = x;
                tr.peakY = y;
            }
        } else if (tr.dirX != 0) {
            if (std::abs(moveY) < 12) {
                tr.peakY = y;
            }

            if ((tr.dirX > 0 && x > tr.peakX) || (tr.dirX < 0 && x < tr.peakX)) {
                tr.peakX = x;
            } else {
                int32_t backX = (tr.dirX > 0) ? (tr.peakX - x) : (x - tr.peakX);
                if (backX >= revDz) {
                    // Instant reversal on this very frame (input.cpp resets flick_block on dot <= 0)
                    tr.dirX = -tr.dirX;
                    tr.dirY = 0;
                    tr.peakX = x;
                    tr.peakY = y;
                } else if (std::abs(dy) >= crossDz && std::abs(moveY) >= 12) {
                    tr.dirX = 0;
                    tr.dirY = (dy < 0) ? 1 : -1;
                    tr.peakX = x;
                    tr.peakY = y;
                }
            }
        } else { // tr.dirY != 0
            if (std::abs(moveX) < 12) {
                tr.peakX = x;
            }

            if ((tr.dirY > 0 && y < tr.peakY) || (tr.dirY < 0 && y > tr.peakY)) {
                tr.peakY = y;
            } else {
                int32_t backY = (tr.dirY > 0) ? (y - tr.peakY) : (tr.peakY - y);
                if (backY >= revDz) {
                    tr.dirX = 0;
                    tr.dirY = -tr.dirY;
                    tr.peakX = x;
                    tr.peakY = y;
                } else if (std::abs(dx) >= crossDz && std::abs(moveX) >= 12) {
                    tr.dirX = (dx > 0) ? 1 : -1;
                    tr.dirY = 0;
                    tr.peakX = x;
                    tr.peakY = y;
                }
            }
        }

        tr.prevX = x;
        tr.prevY = y;
    }

    static void ApplyStick(const FingerTracker& tr, int32_t& stickX, int32_t& stickY) {
        if (!tr.active) return;
        if (tr.dirX != 0 || tr.dirY != 0) {
            stickX = (tr.dirX != 0) ? ((tr.dirX > 0) ? 32767 : -32767) : 0;
            stickY = (tr.dirY != 0) ? ((tr.dirY > 0) ? 32767 : -32767) : 0;
        }
    }

    void Update(nn::hid::NpadHandheldState* state) {
        if (ImGui::g_isMenuOpen || DebugMode::g_DebugModeEnabled) return;
        if (!nn::hid::GetTouchScreenState) return;

        // Do not advance state twice if GetNpadState* is called multiple times in one frame
        uint64_t now = nn::os::GetSystemTick().GetInt64Value();
        uint64_t freq = nn::os::GetSystemTickFrequency();
        bool sameFrame = (s_lastUpdateTick != 0 && freq > 0 && (now - s_lastUpdateTick) * 1000 < freq * 4);

        if (!sameFrame) {
            s_lastUpdateTick = now;

            nn::hid::TouchScreenState ts = {};
            nn::hid::GetTouchScreenState(&ts);

            const int32_t START_DEADZONE = 16;
            const int32_t REV_DEADZONE   = 18;
            const int32_t CROSS_DEADZONE = 26;

            int leftIdx = -1;
            int rightIdx = -1;

            for (int i = 0; i < ts.count; i++) {
                const auto& t = ts.touches[i];
                if (s_leftSide.active && t.fingerId == s_leftSide.fingerId && leftIdx < 0) {
                    leftIdx = i;
                } else if (s_rightSide.active && t.fingerId == s_rightSide.fingerId && rightIdx < 0) {
                    rightIdx = i;
                }
            }

            if (leftIdx < 0)  ResetTracker(s_leftSide);
            if (rightIdx < 0) ResetTracker(s_rightSide);

            for (int i = 0; i < ts.count; i++) {
                if (i == leftIdx || i == rightIdx) continue;
                const auto& t = ts.touches[i];
                if (t.x < 640 && !s_leftSide.active && leftIdx < 0) {
                    leftIdx = i;
                    s_leftSide.active = true;
                    s_leftSide.fingerId = t.fingerId;
                    s_leftSide.peakX = s_leftSide.prevX = (int32_t)t.x;
                    s_leftSide.peakY = s_leftSide.prevY = (int32_t)t.y;
                } else if (t.x >= 640 && !s_rightSide.active && rightIdx < 0) {
                    rightIdx = i;
                    s_rightSide.active = true;
                    s_rightSide.fingerId = t.fingerId;
                    s_rightSide.peakX = s_rightSide.prevX = (int32_t)t.x;
                    s_rightSide.peakY = s_rightSide.prevY = (int32_t)t.y;
                }
            }

            if (leftIdx >= 0) {
                const auto& t = ts.touches[leftIdx];
                UpdateTracker(s_leftSide, (int32_t)t.x, (int32_t)t.y, START_DEADZONE, REV_DEADZONE, CROSS_DEADZONE);
            }
            if (rightIdx >= 0) {
                const auto& t = ts.touches[rightIdx];
                UpdateTracker(s_rightSide, (int32_t)t.x, (int32_t)t.y, START_DEADZONE, REV_DEADZONE, CROSS_DEADZONE);
            }
        }

        ApplyStick(s_leftSide, state->analogStickL[0], state->analogStickL[1]);
        ApplyStick(s_rightSide, state->analogStickR[0], state->analogStickR[1]);
    }
}
