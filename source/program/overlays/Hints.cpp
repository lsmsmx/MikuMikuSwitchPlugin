#include "Hints.hpp"
#include "imgui/imgui.h"
#include <cmath>
#include <algorithm>

#include "../nc/diva_nc.hpp"
#include "../nc/ui/customize_sel.hpp"
#include "../AutoPlay.hpp"
#include "../Mode2DNoMV.hpp"
#include "../ChartRandomizer.hpp"
#include "Config.hpp"
#include "PluginHelpUi.hpp"
#include "SongQuickJump.hpp"
#include "hid.hpp"

namespace ImGui {
    extern bool g_imguiHasFocus;
}

// The game's generic dialog (help / confirm); set from GenericDialogPlay, works
// with or without the FT build. Declared here to avoid pulling in menus.hpp.
namespace genericDialog { bool IsUp(); }

namespace Hints {

using Mode2DNoMV::g_force2D;
using Mode2DNoMV::g_noMovie;

static bool s_isPvSelActive       = false;
static bool s_isSongConfirmActive = false;
static int32_t s_topMenuLifeTicks = 0;

static bool s_randomizerMenuOpen  = false;

static bool IsInCustomize() {
    return CustomizeSelUi::IsInCustomizeScene() || CustomizeSelUi::IsOpen();
}

static const ImU32 kDivaLightPink   = IM_COL32(255, 120, 180, 255);
static const ImU32 kDivaPinkBorder  = IM_COL32(210, 50, 125, 255);
static const ImU32 kDivaCyan        = IM_COL32(20, 220, 230, 255);
static const ImU32 kDivaCyanBorder  = IM_COL32(10, 160, 170, 255);

static void DrawSwitchTriggerZL(ImDrawList* drawList, ImFont* font, ImVec2 pos, ImVec2 size, bool highlighted = false) {
    float x = pos.x, y = pos.y, w = size.x, h = size.y;

    float topCurve = h * 0.35f;
    ImVec2 p0(x + topCurve, y);
    ImVec2 p1(x + w - 3.0f, y);
    ImVec2 p2(x + w, y + 3.0f);
    ImVec2 p3(x + w, y + h);
    ImVec2 p4(x, y + h);
    ImVec2 p5(x + 2.0f, y + h * 0.45f);

    ImVec2 pts[] = { p0, p1, p2, p3, p4, p5 };

    ImU32 fillCol   = highlighted ? kDivaLightPink : IM_COL32(200, 206, 214, 245);
    ImU32 borderCol = highlighted ? kDivaPinkBorder : IM_COL32(115, 125, 138, 255);

    drawList->AddConvexPolyFilled(pts, 6, fillCol);
    drawList->AddPolyline(pts, 6, borderCol, ImDrawFlags_Closed, 1.3f);
    drawList->AddLine(p0, p1, IM_COL32(255, 255, 255, 160), 1.0f);

    const char* txt = "ZL";
    float fontSize = h * 0.70f;
    ImVec2 txtSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, txt);
    ImVec2 txtPos(x + (w - txtSz.x) * 0.5f + 1.0f, y + (h - txtSz.y) * 0.5f);

    ImU32 textDarkCol = highlighted ? IM_COL32(35, 42, 48, 255) : IM_COL32(35, 42, 48, 255);
    drawList->AddText(font, fontSize, txtPos, textDarkCol, txt);
}

static void DrawSwitchTriggerZR(ImDrawList* drawList, ImFont* font, ImVec2 pos, ImVec2 size, bool highlighted = false) {
    float x = pos.x, y = pos.y, w = size.x, h = size.y;

    float topCurve = h * 0.35f;
    ImVec2 p0(x + 3.0f, y);
    ImVec2 p1(x + w - topCurve, y);
    ImVec2 p2(x + w - 2.0f, y + h * 0.45f);
    ImVec2 p3(x + w, y + h);
    ImVec2 p4(x, y + h);
    ImVec2 p5(x, y + 3.0f);

    ImVec2 pts[] = { p0, p1, p2, p3, p4, p5 };

    ImU32 fillCol   = highlighted ? kDivaLightPink : IM_COL32(200, 206, 214, 245);
    ImU32 borderCol = highlighted ? kDivaPinkBorder : IM_COL32(115, 125, 138, 255);

    drawList->AddConvexPolyFilled(pts, 6, fillCol);
    drawList->AddPolyline(pts, 6, borderCol, ImDrawFlags_Closed, 1.3f);
    drawList->AddLine(p0, p1, IM_COL32(255, 255, 255, 160), 1.0f);

    const char* txt = "ZR";
    float fontSize = h * 0.70f;
    ImVec2 txtSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, txt);
    ImVec2 txtPos(x + (w - txtSz.x) * 0.5f - 1.0f, y + (h - txtSz.y) * 0.5f);

    ImU32 textDarkCol = highlighted ? IM_COL32(35, 42, 48, 255) : IM_COL32(35, 42, 48, 255);
    drawList->AddText(font, fontSize, txtPos, textDarkCol, txt);
}

static void DrawSwitchBumper(ImDrawList* drawList, ImFont* font, ImVec2 pos, ImVec2 size, const char* txt, bool highlighted = false) {
    float x = pos.x, y = pos.y, w = size.x, h = size.y;

    ImVec2 pMin(x, y);
    ImVec2 pMax(x + w, y + h);
    ImU32 fillCol   = highlighted ? kDivaLightPink : IM_COL32(200, 206, 214, 245);
    ImU32 borderCol = highlighted ? kDivaPinkBorder : IM_COL32(115, 125, 138, 255);

    drawList->AddRectFilled(pMin, pMax, fillCol, h * 0.35f, ImDrawFlags_RoundCornersTop);
    drawList->AddRect(pMin, pMax, borderCol, h * 0.35f, ImDrawFlags_RoundCornersTop, 1.3f);
    drawList->AddLine(ImVec2(x + 3.0f, y + 1.0f), ImVec2(x + w - 3.0f, y + 1.0f), IM_COL32(255, 255, 255, 160), 1.0f);

    float fontSize = h * 0.72f;
    ImVec2 txtSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, txt);
    ImVec2 txtPos(x + (w - txtSz.x) * 0.5f, y + (h - txtSz.y) * 0.5f);

    drawList->AddText(font, fontSize, txtPos, IM_COL32(35, 42, 48, 255), txt);
}

static void DrawRoundButtonPlus(ImDrawList* drawList, ImVec2 center, float radius) {
    drawList->AddCircleFilled(center, radius, kDivaLightPink, 32);
    drawList->AddCircle(center, radius, kDivaPinkBorder, 32, 2.0f);

    float plusHalf = radius * 0.5f;
    ImU32 textDarkCol = IM_COL32(35, 42, 48, 255);
    drawList->AddLine(ImVec2(center.x - plusHalf, center.y), ImVec2(center.x + plusHalf, center.y), textDarkCol, 3.0f);
    drawList->AddLine(ImVec2(center.x, center.y - plusHalf), ImVec2(center.x, center.y + plusHalf), textDarkCol, 3.0f);
}

static void DrawRoundButtonMinus(ImDrawList* drawList, ImVec2 center, float radius) {
    drawList->AddCircleFilled(center, radius, kDivaCyan, 32);
    drawList->AddCircle(center, radius, kDivaCyanBorder, 32, 2.0f);

    float minusHalf = radius * 0.5f;
    ImU32 textDarkCol = IM_COL32(35, 42, 48, 255);
    drawList->AddLine(ImVec2(center.x - minusHalf, center.y), ImVec2(center.x + minusHalf, center.y), textDarkCol, 3.0f);
}

static void DrawSwitchButtonX(ImDrawList* drawList, ImFont* font, ImVec2 center, float radius) {
    drawList->AddCircleFilled(center, radius, IM_COL32(48, 54, 62, 245), 24);
    drawList->AddCircle(center, radius, IM_COL32(130, 140, 150, 255), 24, 1.4f);

    const char* txt = "X";
    float fontSize = font->FontSize * 0.95f;
    ImVec2 sz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, txt);
    drawList->AddText(font, fontSize, ImVec2(center.x - sz.x * 0.5f, center.y - sz.y * 0.5f), IM_COL32(220, 226, 232, 255), txt);
}

static void DrawStickIcon(ImDrawList* drawList, ImFont* font, ImVec2 pos, const char* txt, bool highlighted, float s) {
    float radius = 11.0f * s;
    ImVec2 center(pos.x + radius, pos.y + radius);

    ImU32 fillCol   = highlighted ? kDivaLightPink : IM_COL32(210, 216, 222, 245);
    ImU32 borderCol = highlighted ? kDivaPinkBorder : IM_COL32(125, 135, 145, 255);

    drawList->AddCircleFilled(center, radius, fillCol, 24);
    drawList->AddCircle(center, radius, borderCol, 24, 1.5f);

    float fontSize = font->FontSize * 0.95f;
    ImVec2 txtSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, txt);
    ImVec2 txtPos(center.x - txtSz.x * 0.5f, center.y - txtSz.y * 0.5f);

    ImU32 textDarkCol = highlighted ? IM_COL32(35, 42, 48, 255) : IM_COL32(40, 48, 55, 255);
    drawList->AddText(font, fontSize, txtPos, textDarkCol, txt);
}

static void DrawRandomizerConfirmHint(ImDrawList* drawList, ImFont* font, float s) {
    // Hide while the game's own help/confirm dialog (GenericDialogPlay) is up.
    if (!s_isSongConfirmActive || IsInCustomize() || genericDialog::IsUp())
        return;

    ImGuiIO& io = ImGui::GetIO();

    float minusX = 200.0f * s;
    float minusY = 536.0f * s;
    // FT UI layout nudge: 340 right / 40 down, then 50 left / 10 down.
    if (Config::enableFtUi) { minusX += 290.0f * s; minusY += 50.0f * s; }
    float radius = 14.0f * s;
    ImVec2 minusCenter(minusX + radius, minusY + radius);

    float dist = std::hypot(io.MousePos.x - minusCenter.x, io.MousePos.y - minusCenter.y);
    if (dist <= radius && ImGui::IsMouseClicked(0)) {
        s_randomizerMenuOpen = !s_randomizerMenuOpen;
    }

    DrawRoundButtonMinus(drawList, minusCenter, radius);

    if (s_randomizerMenuOpen)
    {
        float menuX  = minusX;
        float menuY  = minusY + (radius * 2.0f) + 6.0f * s;
        float menuW  = 220.0f * s;
        float rowH   = 30.0f * s;
        float totalH = rowH * 2.0f;

        ImVec2 pMin(menuX, menuY);
        ImVec2 pMax(menuX + menuW, menuY + totalH);

        drawList->AddRectFilled(pMin, pMax, IM_COL32(18, 22, 28, 240), 8.0f * s);
        drawList->AddRect(pMin, pMax, kDivaPinkBorder, 8.0f * s, 0, 1.5f);
        drawList->AddLine(ImVec2(menuX + 8.0f * s, menuY + rowH), ImVec2(menuX + menuW - 8.0f * s, menuY + rowH), IM_COL32(255, 255, 255, 30), 1.0f);

        float row1MidY = menuY + (rowH * 0.5f);
        float baseFontSize = font->FontSize;

        const char* tRandomizer = "Randomizer";
        ImVec2 tRandSz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, tRandomizer);
        drawList->AddText(font, baseFontSize, ImVec2(menuX + 12.0f * s, row1MidY - tRandSz.y * 0.5f), IM_COL32(240, 244, 248, 255), tRandomizer);

        auto mode = ChartRandomizer::GetMode();
        const char* modeTxt = (mode == ChartRandomizer::Mode_Off) ? "OFF" : (mode == ChartRandomizer::Mode_Partial ? "PARTIAL" : "FULL");
        ImU32 modeCol = (mode == ChartRandomizer::Mode_Off) ? IM_COL32(160, 170, 180, 220) : (mode == ChartRandomizer::Mode_Partial ? kDivaCyan : kDivaLightPink);

        ImVec2 modeSz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, modeTxt);

        float rightCenter1 = menuX + menuW - (58.0f * s);
        float btnRad = 9.5f * s;

        ImVec2 btnX1(rightCenter1 - modeSz.x * 0.5f - 15.0f * s, row1MidY);
        ImVec2 btnX2(rightCenter1 + modeSz.x * 0.5f + 15.0f * s, row1MidY);

        DrawSwitchButtonX(drawList, font, btnX1, btnRad);
        drawList->AddText(font, baseFontSize, ImVec2(rightCenter1 - modeSz.x * 0.5f, row1MidY - modeSz.y * 0.5f), modeCol, modeTxt);
        DrawSwitchButtonX(drawList, font, btnX2, btnRad);

        if (io.MousePos.x >= rightCenter1 - 65.0f * s && io.MousePos.x <= menuX + menuW &&
            io.MousePos.y >= menuY && io.MousePos.y <= menuY + rowH && ImGui::IsMouseClicked(0)) {
            ChartRandomizer::CycleMode();
        }

        float row2MidY = menuY + rowH + (rowH * 0.5f);

        const char* tChance = "Random chance";
        ImVec2 tChanceSz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, tChance);
        drawList->AddText(font, baseFontSize, ImVec2(menuX + 12.0f * s, row2MidY - tChanceSz.y * 0.5f), IM_COL32(240, 244, 248, 255), tChance);

        float marginRight = 12.0f * s;
        ImVec2 btnTriggerSize(26.0f * s, 17.0f * s);

        float rX = menuX + menuW - btnTriggerSize.x - marginRight;
        float rY = row2MidY - btnTriggerSize.y * 0.5f;

        char pctBuf[16];
        snprintf(pctBuf, sizeof(pctBuf), "%d%%", ChartRandomizer::GetChance());
        ImVec2 pctSz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, pctBuf);
        float pctX = rX - 8.0f * s - pctSz.x;
        float pctY = row2MidY - pctSz.y * 0.5f;

        float lX = pctX - 8.0f * s - btnTriggerSize.x;
        float lY = row2MidY - btnTriggerSize.y * 0.5f;

        DrawSwitchBumper(drawList, font, ImVec2(lX, lY), btnTriggerSize, "L", false);
        drawList->AddText(font, baseFontSize, ImVec2(pctX, pctY), IM_COL32(255, 255, 255, 255), pctBuf);
        DrawSwitchBumper(drawList, font, ImVec2(rX, rY), btnTriggerSize, "R", false);

        if (io.MousePos.x >= lX - 3.0f * s && io.MousePos.x <= lX + btnTriggerSize.x + 3.0f * s &&
            io.MousePos.y >= lY - 3.0f * s && io.MousePos.y <= lY + btnTriggerSize.y + 3.0f * s && ImGui::IsMouseClicked(0)) {
            ChartRandomizer::AdjustChance(-5);
        }
        if (io.MousePos.x >= rX - 3.0f * s && io.MousePos.x <= rX + btnTriggerSize.x + 3.0f * s &&
            io.MousePos.y >= rY - 3.0f * s && io.MousePos.y <= rY + btnTriggerSize.y + 3.0f * s && ImGui::IsMouseClicked(0)) {
            ChartRandomizer::AdjustChance(5);
        }
    }
}

static void DrawMainMenuHelpHint(ImDrawList* drawList, ImFont* font, float s) {
    if (!PluginHelpUi::IsMainMenuActive() || PluginHelpUi::IsOpen())
        return;

    ImGuiIO& io = ImGui::GetIO();
    float startX = 90.0f * s;
    // The FT/PS4 UI sits a little lower; nudge just this help plate down by 6.
    float startY = io.DisplaySize.y - (38.0f * s) + (Config::enableFtUi ? 6.0f * s : 0.0f);
    float btnRadius = 14.0f * s;
    ImVec2 btnCenter(startX + btnRadius, startY + 13.0f * s);
    DrawRoundButtonPlus(drawList, btnCenter, btnRadius);

    const char* text = "MikuMikuSwitchPlugin Help";
    float fontSize = font->FontSize * 1.7f;   // was 2.3x -- too large
    ImVec2 txtSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);
    ImVec2 textPos(startX + (btnRadius * 2.0f) + 12.0f * s, startY + (26.0f * s - txtSz.y) * 0.5f);

    drawList->AddText(font, fontSize, ImVec2(textPos.x + 1.2f, textPos.y + 1.2f), IM_COL32(0, 0, 0, 160), text);
    drawList->AddText(font, fontSize, textPos, kDivaLightPink, text);
}

static void DrawCustomizeHint(ImDrawList* drawList, ImFont* font, float s) {
    if (s_topMenuLifeTicks <= 0 || CustomizeSelUi::IsOpen())
        return;

    ImGuiIO& io = ImGui::GetIO();
    float startX = 90.0f * s;
    // Same FT/PS4 nudge as the help plate.
    float startY = io.DisplaySize.y - (38.0f * s) + (Config::enableFtUi ? 6.0f * s : 0.0f);
    ImVec2 btnSize(44.0f * s, 26.0f * s);
    DrawSwitchTriggerZL(drawList, font, ImVec2(startX, startY), btnSize, true);

    const char* text = "NC OPTIONS";
    float fontSize = font->FontSize * 1.75f;
    ImVec2 txtSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text);
    ImVec2 textPos(startX + btnSize.x + 12.0f * s, startY + (btnSize.y - txtSz.y) * 0.5f);

    drawList->AddText(font, fontSize, textPos, kDivaLightPink, text);
}

static void DrawAutoPlayBadge(ImDrawList* drawList, ImFont* font, float s) {
    if (!s_isPvSelActive || IsInCustomize())
        return;

    ImGuiIO& io = ImGui::GetIO();
    float baseFontSz = font->FontSize;

    // FT UI: one row [ AUTOPLAY | ZR | ON/OFF ], anchored to the song-search bar
    // (same width and row) but 200 left of its ID/NAME button.
    if (Config::enableFtUi) {
        // Narrow one-row strip [ AUTOPLAY | ZR | ON/OFF ] whose width ends right
        // after the label -- NOT tied to the song-search bar. Sits up by the bar,
        // 200 left of its ID/NAME button (which is at ~471*s in FT).
        const float h    = 34.0f * s;
        const float pad  = 10.0f * s;
        const float gap  = 8.0f * s;
        const float zrW  = 28.0f * s;
        const char* label = AutoPlay::g_enabled ? "ON" : "OFF";
        const ImVec2 titleSz = font->CalcTextSizeA(baseFontSz, FLT_MAX, 0.0f, "AUTOPLAY");
        const ImVec2 lblSz   = font->CalcTextSizeA(baseFontSz, FLT_MAX, 0.0f, label);
        const float w    = pad + titleSz.x + gap + zrW + gap + lblSz.x + pad;
        const float posX = 271.0f * s;   // 471 - 200
        const float posY = 2.0f * s;

        drawList->AddRectFilled(ImVec2(posX, posY), ImVec2(posX + w, posY + h), IM_COL32(18, 22, 26, 230), 8.0f * s);
        drawList->AddRect(ImVec2(posX, posY), ImVec2(posX + w, posY + h), IM_COL32(255, 255, 255, 35), 8.0f * s, 0, 1.2f);

        float tx = posX + pad;
        drawList->AddText(font, baseFontSz, ImVec2(tx, posY + (h - titleSz.y) * 0.5f), IM_COL32(255, 255, 255, 255), "AUTOPLAY");

        ImVec2 zrSize(zrW, 16.0f * s);
        float bx = tx + titleSz.x + gap;
        DrawSwitchTriggerZR(drawList, font, ImVec2(bx, posY + (h - zrSize.y) * 0.5f), zrSize, false);

        ImU32 col = AutoPlay::g_enabled ? IM_COL32(18, 205, 205, 255) : IM_COL32(165, 175, 185, 255);
        drawList->AddText(font, baseFontSz, ImVec2(bx + zrW + gap, posY + (h - lblSz.y) * 0.5f), col, label);
        return;
    }

    float w = 122.0f * s, h = 50.0f * s;
    float posX = io.DisplaySize.x - w - (24.0f * s);
    float posY = 64.0f * s;

    drawList->AddRectFilled(ImVec2(posX, posY), ImVec2(posX + w, posY + h), IM_COL32(18, 22, 26, 230), 10.0f * s);
    drawList->AddRect(ImVec2(posX, posY), ImVec2(posX + w, posY + h), IM_COL32(255, 255, 255, 35), 10.0f * s, 0, 1.2f);

    ImVec2 zrSize(28.0f * s, 15.0f * s);
    DrawSwitchTriggerZR(drawList, font, ImVec2(posX + w - 12.0f * s - zrSize.x, posY + 6.0f * s), zrSize, false);

    const char* title = "AUTOPLAY";
    ImVec2 titleSz = font->CalcTextSizeA(baseFontSz, FLT_MAX, 0.0f, title);
    drawList->AddText(font, baseFontSz, ImVec2(posX + 14.0f * s, posY + 6.0f * s + (zrSize.y - titleSz.y) * 0.5f), IM_COL32(255, 255, 255, 255), title);

    float capW = w - 24.0f * s, capH = 19.0f * s;
    ImVec2 capMin(posX + 12.0f * s, posY + 25.0f * s), capMax(capMin.x + capW, capMin.y + capH);
    ImU32 stateColor = AutoPlay::g_enabled ? IM_COL32(18, 205, 205, 255) : IM_COL32(165, 175, 185, 255);
    ImU32 stateBg    = AutoPlay::g_enabled ? IM_COL32(18, 205, 205, 40)  : IM_COL32(165, 175, 185, 40);

    drawList->AddRectFilled(capMin, capMax, stateBg, 9.5f * s);
    drawList->AddRect(capMin, capMax, AutoPlay::g_enabled ? IM_COL32(18, 205, 205, 140) : IM_COL32(165, 175, 185, 140), 9.5f * s, 0, 1.2f);

    const char* label = AutoPlay::g_enabled ? "ON" : "OFF";
    ImVec2 lblSz = font->CalcTextSizeA(baseFontSz, FLT_MAX, 0.0f, label);
    drawList->AddText(font, baseFontSz, ImVec2(capMin.x + (capW - lblSz.x) * 0.5f, capMin.y + (capH - lblSz.y) * 0.5f - 0.5f), stateColor, label);
}

static void Draw2DModeBadge(ImDrawList* drawList, ImFont* font, float s) {
    if (!s_isPvSelActive || IsInCustomize())
        return;

    ImGuiIO& io = ImGui::GetIO();
    float w = 160.0f * s, h = 34.0f * s;
    float posX = 10.0f * s;
    float posY = io.DisplaySize.y - h - (4.0f * s);
    // FT UI: right edge flush to the screen, one row above the No Movie badge.
    if (Config::enableFtUi) {
        posX = io.DisplaySize.x - w;            // right end at the screen edge
        posY = io.DisplaySize.y - 228.0f * s;   // one row above No Movie, nudged down 4
    }

    ImU32 bgCol     = g_force2D ? IM_COL32(38, 16, 30, 235)    : IM_COL32(18, 22, 26, 205);
    ImU32 borderCol = g_force2D ? kDivaLightPink               : IM_COL32(255, 255, 255, 30);
    ImU32 textCol   = g_force2D ? IM_COL32(255, 255, 255, 255) : IM_COL32(165, 175, 185, 215);

    drawList->AddRectFilled(ImVec2(posX, posY), ImVec2(posX + w, posY + h), bgCol, 7.0f * s);
    drawList->AddRect(ImVec2(posX, posY), ImVec2(posX + w, posY + h), borderCol, 7.0f * s, 0, g_force2D ? 1.6f : 1.0f);

    const char* label = "2D MODE";
    float labelFontSize = font->FontSize;
    ImVec2 lblSz = font->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, label);
    float textStartX = posX + 12.0f * s;
    drawList->AddText(font, labelFontSize, ImVec2(textStartX, posY + (h - lblSz.y) * 0.5f), textCol, label);

    float btnX = textStartX + lblSz.x + 10.0f * s;
    DrawStickIcon(drawList, font, ImVec2(btnX, posY + (h - 22.0f * s) * 0.5f), "L3", g_force2D, s);
    btnX += 28.0f * s;
    drawList->AddText(font, labelFontSize, ImVec2(btnX, posY + (h - lblSz.y) * 0.5f), textCol, "+");
    btnX += 14.0f * s;
    DrawSwitchTriggerZR(drawList, font, ImVec2(btnX, posY + (h - 18.0f * s) * 0.5f), ImVec2(28.0f * s, 18.0f * s), g_force2D);
}

static void DrawNoMovieBadge(ImDrawList* drawList, ImFont* font, float s) {
    if (!s_isPvSelActive || IsInCustomize())
        return;

    ImGuiIO& io = ImGui::GetIO();
    float w = 124.0f * s, h = 34.0f * s;   // 6px width returned
    float posX = 676.0f * s;
    float posY = 573.0f * s;
    if (Config::enableFtUi) {
        posX += 338.0f * s;                    // 330 + 8 more right
        posY = io.DisplaySize.y - 192.0f * s;  // 2 down
    }

    ImU32 bgCol     = g_noMovie ? IM_COL32(38, 16, 30, 235)    : IM_COL32(18, 22, 26, 205);
    ImU32 borderCol = g_noMovie ? kDivaLightPink               : IM_COL32(255, 255, 255, 30);
    ImU32 textCol   = g_noMovie ? IM_COL32(255, 255, 255, 255) : IM_COL32(165, 175, 185, 215);

    drawList->AddRectFilled(ImVec2(posX, posY), ImVec2(posX + w, posY + h), bgCol, 7.0f * s);
    drawList->AddRect(ImVec2(posX, posY), ImVec2(posX + w, posY + h), borderCol, 7.0f * s, 0, g_noMovie ? 1.6f : 1.0f);

    const char* label = "NO MOVIE";
    float labelFontSize = font->FontSize;
    ImVec2 lblSz = font->CalcTextSizeA(labelFontSize, FLT_MAX, 0.0f, label);
    float textStartX = posX + 8.0f * s;
    drawList->AddText(font, labelFontSize, ImVec2(textStartX, posY + (h - lblSz.y) * 0.5f), textCol, label);

    float btnX = textStartX + lblSz.x + 5.0f * s;
    DrawSwitchTriggerZR(drawList, font, ImVec2(btnX, posY + (h - 18.0f * s) * 0.5f), ImVec2(28.0f * s, 18.0f * s), g_noMovie);
    btnX += 32.0f * s;
    drawList->AddText(font, labelFontSize, ImVec2(btnX, posY + (h - lblSz.y) * 0.5f + 1.0f * s), g_noMovie ? kDivaLightPink : IM_COL32(175, 185, 195, 200), "x2");
}

bool IsVisible() {
    // The help window owns the screen while it is open (PVsel, both the NSW and
    // the PS4/FT path draw through these overlays).
    if (PluginHelpUi::IsOpen()) return false;
    if (CustomizeSelUi::IsOpen()) return false;
    // While the game's own help/confirm dialog (GenericDialogPlay, opened with "+"
    // in the song list) is on screen, it owns the PVsel screen -- hide our overlays.
    if (s_isPvSelActive && genericDialog::IsUp()) return false;
    if (PluginHelpUi::IsMainMenuActive()) return true;
    return (s_topMenuLifeTicks > 0) || s_isPvSelActive || s_isSongConfirmActive;
}

void SetPvSelActive(bool active) {
    s_isPvSelActive = active;
}

void SetSongConfirmActive(bool active) {
    s_isSongConfirmActive = active;
    if (!active) {
        s_randomizerMenuOpen = false;
    }
}

void SetCustomizeSceneActive() {
    s_topMenuLifeTicks = 2;
}

void Init() {
    s_isPvSelActive       = false;
    s_isSongConfirmActive = false;
    s_topMenuLifeTicks    = 0;
    s_randomizerMenuOpen  = false;
}

bool IsSurvivalComboDown() {
    nn::hid::NpadHandheldState s = nn::hid::GetMergedNpadState();
    return (s.buttons & nn::hid::Button::ZL) && (s.buttons & nn::hid::Button::ZR);
}

void ProcessInput() {
    nn::hid::NpadHandheldState state = nn::hid::GetMergedNpadState();
    uint64_t hid_buttons = state.buttons;

    static uint64_t s_prev_buttons = 0;
    uint64_t pressed = hid_buttons & ~s_prev_buttons;
    s_prev_buttons = hid_buttons;

    if (PluginHelpUi::IsMainMenuActive()) {
        if ((pressed & nn::hid::Button::Plus) && !(hid_buttons & nn::hid::Button::LStick)) {
            PluginHelpUi::Toggle();
        }
        return;
    }

    if (s_isSongConfirmActive && !IsInCustomize()) {
        if (pressed & nn::hid::Button::Minus) {
            s_randomizerMenuOpen = !s_randomizerMenuOpen;
            sound::PlaySelectSE();
        }

        if (s_randomizerMenuOpen) {
            if (pressed & nn::hid::Button::X) {
                ChartRandomizer::CycleMode();
                sound::PlaySelectSE();
            }
            if (pressed & nn::hid::Button::L) {
                ChartRandomizer::AdjustChance(-5);
                sound::PlaySelectSE();
            }
            if (pressed & nn::hid::Button::R) {
                ChartRandomizer::AdjustChance(5);
                sound::PlaySelectSE();
            }
        }
        return;
    }

    if (!s_isPvSelActive || IsInCustomize())
        return;

    constexpr uint64_t kStickLMask = (1ULL << 4);
    constexpr uint64_t kZLMask     = (1ULL << 8);
    constexpr uint64_t kZRMask     = (1ULL << 9);

    bool zr_down = (hid_buttons & kZRMask) != 0;
    bool l3_down = (hid_buttons & kStickLMask) != 0;

    static bool s_last_zr = false;
    static bool s_last_l3 = false;

    bool zr_pressed  = zr_down && !s_last_zr;
    bool zr_released = !zr_down && s_last_zr;
    bool l3_tapped   = l3_down && !s_last_l3;

    s_last_zr = zr_down;
    s_last_l3 = l3_down;

    static int s_tap_count = 0;
    static int s_tap_timer = 0;

    // ZR+ZL held together is the game's survival-entry hold. Our NoMovie /
    // autoplay gestures ride the same ZR trigger, so drop them for the whole
    // hold and clear the tap memory (otherwise the single-ZR release below
    // would arm the NoMovie timer on let-go).
    if ((hid_buttons & kZLMask) && (hid_buttons & kZRMask)) {
        s_tap_count = 0;
        s_tap_timer = 0;
        return;
    }

    if ((l3_down && zr_pressed) || (zr_down && l3_tapped)) {
        if (!Config::no3D) {
            g_force2D = !g_force2D;
            sound::PlaySelectSE();
        }
        s_tap_count = 0;
        s_tap_timer = 0;
        return;
    }

    if (l3_down) return;

    if (zr_pressed) {
        if (s_tap_count == 0) s_tap_count = 1;
        else if (s_tap_count == 1) {
            s_tap_count = 2;
            s_tap_timer = 0;
            if (!Config::noMV) {
                g_noMovie = !g_noMovie;
                sound::PlaySelectSE();
            }
        }
    }

    if (zr_released) {
        if (s_tap_count == 1) s_tap_timer = 18;
        else if (s_tap_count == 2) s_tap_count = 0;
    }

    if (s_tap_timer > 0) {
        s_tap_timer--;
        if (s_tap_timer <= 0 && s_tap_count == 1) {
            s_tap_count = 0;
            AutoPlay::g_enabled = !AutoPlay::g_enabled;
            sound::PlaySelectSE();
        }
    }
}

void Draw() {
    ProcessInput();

    if (!IsVisible()) {
        if (s_topMenuLifeTicks > 0) s_topMenuLifeTicks--;
        return;
    }

    float s = ImGui::GetIO().DisplaySize.y / 720.0f;

    ImDrawList* drawList = ImGui::GetBackgroundDrawList();
    drawList->PushClipRectFullScreen();

    ImFont* font = ImGui::GetFont();

    DrawMainMenuHelpHint(drawList, font, s);
    DrawCustomizeHint(drawList, font, s);
    DrawAutoPlayBadge(drawList, font, s);
    Draw2DModeBadge(drawList, font, s);
    DrawNoMovieBadge(drawList, font, s);
    DrawRandomizerConfirmHint(drawList, font, s);

    drawList->PopClipRect();

    if (s_topMenuLifeTicks > 0)
        s_topMenuLifeTicks--;
}

} // namespace Hints
