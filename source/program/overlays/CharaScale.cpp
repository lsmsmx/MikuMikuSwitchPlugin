#include "CharaScale.hpp"
#include "imgui/imgui_nvn.h"
#include <lib.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

namespace CharaScaleUi {

    bool g_showWindow = false;

    static constexpr int kMaxPerformers = 6;
    static int   s_selectedPerformer = 0; // 0..5 -> P1..P6

    static bool  s_overrideEnabled[kMaxPerformers] = {};
    static float s_targetScale[kMaxPerformers]     = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    static bool  s_hasOrigScale[kMaxPerformers]    = {};
    static float s_origScale[kMaxPerformers]       = { 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f };
    static float s_activeMaxScale                  = 1.0f;

    // Shadow offsets (verified from Shadow::init_members)
    static constexpr uintptr_t kOffShadowRange = 0x234;
    static constexpr uintptr_t kOffDepthRange  = 0x2c8;
    static constexpr uintptr_t kOffNearClip    = 0x388;
    static constexpr uintptr_t kOffFarClip     = 0x38c;
    static constexpr uintptr_t kOffEsmExponent = 0x398;
    static constexpr uintptr_t kOffGaussOffset = 0x3a0;

    static bool  s_shadowOverridden       = false;
    static float s_origShadowRange        = 1.0f;
    static float s_origDepthRange         = 9.95f;
    static float s_origNearClip           = 0.1f;
    static float s_origFarClip            = 20.0f;
    static float s_origEsmExponent        = 80.0f;
    static float s_origGaussOffset        = 0.05f;

    static float s_lastAppliedShadowRange = 1.0f;
    static float s_lastAppliedDepthRange  = 9.95f;
    static float s_lastAppliedNearClip    = 0.1f;
    static float s_lastAppliedFarClip     = 20.0f;
    static float s_lastAppliedEsmExponent = 80.0f;
    static float s_lastAppliedGaussOffset = 0.05f;

    // -------------------------------------------------------------------------
    // Eye lighting fix: normalize g_joint (render_data + 0x8fc) in set_skinning_data
    // -------------------------------------------------------------------------
    struct EyeVec4 {
        float x, y, z, w;
    };

    static inline void NormalizeXyz(EyeVec4& v) {
        float len2 = v.x * v.x + v.y * v.y + v.z * v.z;
        if (len2 > 1e-12f) {
            float invLen = 1.0f / std::sqrt(len2);
            v.x *= invLen;
            v.y *= invLen;
            v.z *= invLen;
        }
    }

    HOOK_DEFINE_TRAMPOLINE(SetSkinningDataHook) {
        static void Callback(uintptr_t renderData, uintptr_t rendDataCtx, const void* mats, uint32_t count) {
            Orig(renderData, rendDataCtx, mats, count);

            if (count == 2 && renderData) {
                auto* gJoint = reinterpret_cast<EyeVec4*>(renderData + 0x8fc);
                NormalizeXyz(gJoint[0]);
                NormalizeXyz(gJoint[1]);
                NormalizeXyz(gJoint[2]);
            }
        }
    };

    // -------------------------------------------------------------------------
    // SSS fix: compensate sss_inverse_scale (+0x60) & sss_strength (+0x64)
    // directly in sss_data::pre_proc (0x626740), feeding both apply_filter
    // and RenderMachine (FUN_00626af0 -> FUN_004e7600).
    // -------------------------------------------------------------------------
    static float CalcSssStrength(float invScale) {
        if (invScale < 0.145f) {
            return std::max(invScale - 0.02f, 0.0f) * 8.0f * 0.6f;
        }
        return 0.6f;
    }

    HOOK_DEFINE_TRAMPOLINE(SssPreProcHook) {
        static void Callback(uintptr_t sssData, uintptr_t camData) {
            Orig(sssData, camData);

            if (!sssData || s_activeMaxScale <= 1.0f)
                return;

            uintptr_t extra = *reinterpret_cast<uintptr_t*>(sssData + 0x118);
            if (!extra)
                return;

            float& invScale = *reinterpret_cast<float*>(extra + 0x60);
            float& strength = *reinterpret_cast<float*>(extra + 0x64);

            if (invScale > 0.0f) {
                const float newInvScale = std::clamp(invScale * s_activeMaxScale, 0.0f, 4.0f);
                invScale = newInvScale;
                strength = CalcSssStrength(newInvScale);
            }
        }
    };

    void InstallHooks() {
        static bool s_installed = false;
        if (!s_installed) {
            SetSkinningDataHook::InstallAtOffset(0x4e7160);
            SssPreProcHook::InstallAtOffset(0x626740);
            s_installed = true;
        }
    }

    // -------------------------------------------------------------------------
    // Helpers
    // -------------------------------------------------------------------------
    static float& ShadowField(void* shadow, uintptr_t offset) {
        return *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(shadow) + offset);
    }

    static void SyncAndScale(float& field, float& orig, float& lastApplied, float factor, bool isDiv = false) {
        if (std::fabs(field - lastApplied) > 0.001f) {
            orig = field;
        }
        lastApplied = isDiv ? (orig / factor) : (orig * factor);
        field = lastApplied;
    }

    static void RestoreField(float& field, float orig, float lastApplied) {
        if (std::fabs(field - lastApplied) <= 0.001f) {
            field = orig;
        }
    }

    static void* GetRobPtr(int32_t index) {
        if (index < 0 || index >= kMaxPerformers) return nullptr;

        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        auto getRobManagement = reinterpret_cast<void* (*)()>(base + 0x519a60);
        auto getRob           = reinterpret_cast<void* (*)(void*, int32_t)>(base + 0x519ef0);

        void* robMan = getRobManagement();
        if (!robMan) return nullptr;

        return getRob(robMan, index);
    }

    static void* GetShadowPtr() {
        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        auto getShadow = reinterpret_cast<void* (*)()>(base + 0x5e5750);
        return getShadow();
    }

    static void SetCharaScaleRaw(void* robChr, float scale) {
        if (!robChr) return;
        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        auto setCharaSize = reinterpret_cast<void (*)(void*, float)>(base + 0x5031a0);
        setCharaSize(robChr, scale);
    }

    static float ReadCharaScaleRaw(void* robChr) {
        if (!robChr) return 1.0f;
        return *reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(robChr) + 0x225c);
    }

    static void SetSlotScale(int32_t idx, float scale) {
        if (idx < 0 || idx >= kMaxPerformers) return;
        if (scale < 0.01f) scale = 0.01f;

        void* rob = GetRobPtr(idx);
        if (!s_overrideEnabled[idx] && rob) {
            s_origScale[idx]    = ReadCharaScaleRaw(rob);
            s_hasOrigScale[idx] = true;
        }
        s_targetScale[idx]     = scale;
        s_overrideEnabled[idx] = true;
        if (rob) {
            SetCharaScaleRaw(rob, scale);
        }
    }

    static void ResetSlotScale(int32_t idx) {
        if (idx < 0 || idx >= kMaxPerformers) return;

        s_overrideEnabled[idx] = false;
        void* rob = GetRobPtr(idx);
        float restore = s_hasOrigScale[idx] ? s_origScale[idx] : 1.0f;
        s_targetScale[idx]  = restore;
        s_hasOrigScale[idx] = false;
        if (rob) {
            SetCharaScaleRaw(rob, restore);
        }
    }

    static void UpdateShadowParams(float maxScale) {
        void* shadow = GetShadowPtr();
        if (!shadow) {
            s_shadowOverridden = false;
            return;
        }

        float& shadowRange = ShadowField(shadow, kOffShadowRange);
        float& depthRange  = ShadowField(shadow, kOffDepthRange);
        float& nearClip    = ShadowField(shadow, kOffNearClip);
        float& farClip     = ShadowField(shadow, kOffFarClip);
        float& esmExp      = ShadowField(shadow, kOffEsmExponent);
        float& gaussOffset = ShadowField(shadow, kOffGaussOffset);

        if (maxScale > 1.0f) {
            if (!s_shadowOverridden) {
                s_origShadowRange  = shadowRange;
                s_origDepthRange   = depthRange;
                s_origNearClip     = nearClip;
                s_origFarClip      = farClip;
                s_origEsmExponent  = esmExp;
                s_origGaussOffset  = gaussOffset;

                s_lastAppliedShadowRange = shadowRange;
                s_lastAppliedDepthRange  = depthRange;
                s_lastAppliedNearClip    = nearClip;
                s_lastAppliedFarClip     = farClip;
                s_lastAppliedEsmExponent = esmExp;
                s_lastAppliedGaussOffset = gaussOffset;
                s_shadowOverridden = true;
            }

            SyncAndScale(shadowRange, s_origShadowRange, s_lastAppliedShadowRange, maxScale);
            SyncAndScale(depthRange,  s_origDepthRange,  s_lastAppliedDepthRange,  maxScale);
            SyncAndScale(nearClip,    s_origNearClip,    s_lastAppliedNearClip,    maxScale);
            SyncAndScale(farClip,     s_origFarClip,     s_lastAppliedFarClip,     maxScale);
            SyncAndScale(esmExp,      s_origEsmExponent, s_lastAppliedEsmExponent, maxScale, true);
            SyncAndScale(gaussOffset, s_origGaussOffset, s_lastAppliedGaussOffset, maxScale);
        } else if (s_shadowOverridden) {
            RestoreField(shadowRange, s_origShadowRange, s_lastAppliedShadowRange);
            RestoreField(depthRange,  s_origDepthRange,  s_lastAppliedDepthRange);
            RestoreField(nearClip,    s_origNearClip,    s_lastAppliedNearClip);
            RestoreField(farClip,     s_origFarClip,     s_lastAppliedFarClip);
            RestoreField(esmExp,      s_origEsmExponent, s_lastAppliedEsmExponent);
            RestoreField(gaussOffset, s_origGaussOffset, s_lastAppliedGaussOffset);
            s_shadowOverridden = false;
        }
    }

    void Apply() {
        float maxScale = 1.0f;

        for (int i = 0; i < kMaxPerformers; i++) {
            void* rob = GetRobPtr(i);
            if (!rob) {
                s_hasOrigScale[i] = false;
                continue;
            }

            if (s_overrideEnabled[i]) {
                SetCharaScaleRaw(rob, s_targetScale[i]);
                if (s_targetScale[i] > maxScale) {
                    maxScale = s_targetScale[i];
                }
            }
        }

        s_activeMaxScale = maxScale;
        UpdateShadowParams(maxScale);
    }

    void DrawWindow() {
        if (!g_showWindow) return;

        ImVec2 screenSize = ImGui::GetIO().DisplaySize;
        float s = screenSize.y / 720.0f;

        ImGui::SetNextWindowPos(ImVec2(screenSize.x * 0.5f, 0.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.85f);

        ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar |
                                 ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoSavedSettings;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * s, 6.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(5.0f * s, 4.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * s);

        if (ImGui::Begin("###CharaScaleHUDOverlay", nullptr, flags)) {
            ImGui::GetWindowDrawList()->PushClipRectFullScreen();

            // Row 1: P1 .. P6
            const ImVec2 slotBtnSize(42.0f * s, 24.0f * s);
            for (int i = 0; i < kMaxPerformers; i++) {
                if (i > 0) ImGui::SameLine();

                bool selected = (s_selectedPerformer == i);
                bool spawned  = (GetRobPtr(i) != nullptr);

                if (selected) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.28f, 0.88f, 0.83f, 0.95f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
                } else if (s_overrideEnabled[i]) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.42f, 0.45f, 0.90f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                } else if (!spawned) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14f, 0.16f, 0.19f, 0.65f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.55f, 0.60f, 0.65f, 0.85f));
                }

                char label[8];
                std::snprintf(label, sizeof(label), "P%d", i + 1);
                if (ImGui::Button(label, slotBtnSize)) {
                    s_selectedPerformer = i;
                }

                if (selected || s_overrideEnabled[i] || !spawned) {
                    ImGui::PopStyleColor(2);
                }
            }

            // Row 2: Unbounded DragFloat + Reset (214 + 5 + 58 = 277)
            int activeIdx = s_selectedPerformer;
            if (activeIdx < 0 || activeIdx >= kMaxPerformers) activeIdx = 0;
            float dragVal = s_targetScale[activeIdx];

            ImGui::SetNextItemWidth(214.0f * s);
            if (ImGui::DragFloat("###CharaScaleDrag", &dragVal, 0.01f, 0.0f, 0.0f, "%.2fx")) {
                SetSlotScale(activeIdx, dragVal);
            }

            ImGui::SameLine();
            if (ImGui::Button("Reset###CharaScaleReset", ImVec2(58.0f * s, 0.0f))) {
                ResetSlotScale(activeIdx);
            }

            ImGui::GetWindowDrawList()->PopClipRect();
        }
        ImGui::End();

        ImGui::PopStyleVar(3);
    }

} // namespace CharaScaleUi
