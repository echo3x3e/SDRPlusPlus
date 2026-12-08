#include <gui/widgets/volume_meter.h>
#include <gui/theme_manager.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <gui/style.h>

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

namespace ImGui {
    void SNRMeter(float val, const ImVec2& size_arg = ImVec2(0, 0)) {
        ImGuiWindow* window = GetCurrentWindow();
        ImGuiStyle& style = GImGui->Style;

        ImVec2 min = window->DC.CursorPos;
        ImVec2 size = CalcItemSize(size_arg, CalcItemWidth(), 30.0f * style::uiScale);
        ImRect bb(min, min + size);

        ItemSize(size, style.FramePadding.y);
        if (!ItemAdd(bb, 0)) {
            return;
        }

        static float s_ema = 0.0f;
        static float s_peak = 0.0f;

        float raw = std::clamp<float>(val, 0.0f, 90.0f);
        s_ema = (raw > s_ema) ? (s_ema * 0.45f + raw * 0.55f) : (s_ema * 0.85f + raw * 0.15f);
        s_peak = std::max(s_peak - 0.35f, s_ema);

        float frac = std::clamp(s_ema / 75.0f, 0.0f, 1.0f);
        float peakFrac = std::clamp(s_peak / 75.0f, 0.0f, 1.0f);

        char sStr[24];
        if (s_ema <= 0.5f) {
            snprintf(sStr, sizeof(sStr), "S0");
        } else if (s_ema < 27.0f) {
            int sUnit = std::clamp(1 + (int)std::round(s_ema / 3.2f), 1, 9);
            snprintf(sStr, sizeof(sStr), "S%d", sUnit);
        } else {
            int over = std::min(60, (int)std::round(s_ema - 27.0f));
            snprintf(sStr, sizeof(sStr), "S9+%d", over);
        }

        ImDrawList* dl = window->DrawList;
        ImU32 textCol = ImGui::GetColorU32(ImGuiCol_Text);
        ImU32 borderCol = ImGui::GetColorU32(ImGuiCol_Border);
        std::string mStyle = ThemeManager::getActiveMeterStyle();

        if (mStyle == "analog_needle") {
            // Analog Transceiver / Lab Instrument S-Meter Faceplate + Needle
            float faceW = std::max(80.0f * style::uiScale, size.x - 42.0f * style::uiScale);
            float faceH = 28.0f * style::uiScale;
            ImVec2 fMin = min;
            ImVec2 fMax(min.x + faceW, min.y + faceH);
            dl->AddRectFilled(fMin, fMax, IM_COL32(18, 16, 12, 235), 3.0f * style::uiScale);
            dl->AddRect(fMin, fMax, borderCol, 3.0f * style::uiScale);

            // Pivot below bottom-center for wide sweep needle arc
            ImVec2 pivot(fMin.x + faceW * 0.5f, fMax.y + 42.0f * style::uiScale);
            float rad = 54.0f * style::uiScale;
            float aLeft = -2.18f;
            float aRight = -0.96f;
            float aS9 = aLeft + (aRight - aLeft) * 0.60f;

            // S1..S9 green/amber arc + +20..+60 red over-S9 arc
            dl->PathArcTo(pivot, rad - 3.0f * style::uiScale, aLeft, aS9, 16);
            dl->PathStroke(IM_COL32(245, 180, 65, 210), false, 1.6f * style::uiScale);
            dl->PathArcTo(pivot, rad - 3.0f * style::uiScale, aS9, aRight, 12);
            dl->PathStroke(IM_COL32(239, 68, 68, 225), false, 1.8f * style::uiScale);

            const char* ticks[] = { "1", "3", "5", "7", "9", "+20", "+40", "+60" };
            const float tPos[]  = { 0.05f, 0.20f, 0.34f, 0.47f, 0.60f, 0.74f, 0.87f, 0.98f };
            for (int i = 0; i < 8; i++) {
                float ang = aLeft + (aRight - aLeft) * tPos[i];
                ImVec2 p0(pivot.x + cosf(ang) * (rad - 5.0f * style::uiScale),
                          pivot.y + sinf(ang) * (rad - 5.0f * style::uiScale));
                ImVec2 p1(pivot.x + cosf(ang) * (rad + 1.0f * style::uiScale),
                          pivot.y + sinf(ang) * (rad + 1.0f * style::uiScale));
                dl->AddLine(p0, p1, i >= 5 ? IM_COL32(239, 68, 68, 225) : IM_COL32(245, 220, 175, 210), 1.0f);
                if (i == 0 || i == 2 || i == 4 || i == 6) {
                    ImVec2 ts = ImGui::CalcTextSize(ticks[i]);
                    dl->AddText(ImVec2(p0.x - ts.x * 0.5f, fMin.y + 1.0f),
                                i >= 5 ? IM_COL32(252, 165, 165, 230) : IM_COL32(248, 236, 200, 220), ticks[i]);
                }
            }

            // Peak-hold dot on arc
            float pAng = aLeft + (aRight - aLeft) * peakFrac;
            dl->AddCircleFilled(ImVec2(pivot.x + cosf(pAng) * (rad - 4.0f * style::uiScale),
                                       pivot.y + sinf(pAng) * (rad - 4.0f * style::uiScale)),
                                2.2f * style::uiScale, IM_COL32(250, 204, 21, 240));

            // Glowing analog needle clipped inside faceplate
            dl->PushClipRect(fMin, fMax, true);
            float nAng = aLeft + (aRight - aLeft) * frac;
            ImVec2 tip(pivot.x + cosf(nAng) * (rad + 2.0f * style::uiScale),
                       pivot.y + sinf(nAng) * (rad + 2.0f * style::uiScale));
            dl->AddLine(pivot, tip, IM_COL32(255, 115, 35, 255), 2.0f * style::uiScale);
            dl->PopClipRect();

            dl->AddText(ImVec2(fMax.x + 6.0f * style::uiScale, min.y + 6.0f * style::uiScale), textCol, sStr);
        } else {
            // Segmented LED Transceiver Bargraph (S1..S9 +10..+60)
            float barW = std::max(80.0f * style::uiScale, size.x - 42.0f * style::uiScale);
            float barH = 11.0f * style::uiScale;
            const int numSegs = 24;
            float segGap = 2.0f * style::uiScale;
            float segW = std::max(2.0f, (barW - segGap * (numSegs - 1)) / (float)numSegs);
            int litSegs = (int)std::round(frac * numSegs);
            int peakSeg = std::clamp((int)std::round(peakFrac * (numSegs - 1)), 0, numSegs - 1);

            for (int s = 0; s < numSegs; s++) {
                float sx0 = min.x + s * (segW + segGap);
                float sx1 = sx0 + segW;
                bool isLit = (s < litSegs);
                bool isPeak = (s == peakSeg && peakFrac > 0.03f);
                ImU32 segCol;
                if (s < 14) {
                    segCol = isLit ? IM_COL32(34, 211, 238, 255) : IM_COL32(30, 44, 62, 160);
                } else if (s < 19) {
                    segCol = isLit ? IM_COL32(245, 158, 11, 255) : IM_COL32(55, 42, 22, 160);
                } else {
                    segCol = isLit ? IM_COL32(239, 68, 68, 255) : IM_COL32(60, 24, 28, 160);
                }
                if (isPeak && !isLit) {
                    segCol = IM_COL32(250, 204, 21, 235);
                }
                dl->AddRectFilled(ImVec2(sx0, min.y + 2.0f), ImVec2(sx1, min.y + 2.0f + barH), segCol, 1.5f);
            }

            // Crisp S1..S9..+40 scale below segments
            const char* lbls[] = { "S1", "S5", "S9", "+20", "+40" };
            const float lPos[] = { 0.0f, 0.30f, 0.58f, 0.78f, 0.96f };
            for (int i = 0; i < 5; i++) {
                float tx = min.x + barW * lPos[i];
                ImVec2 ts = ImGui::CalcTextSize(lbls[i]);
                float adjX = (i == 4) ? (min.x + barW - ts.x) : tx;
                dl->AddText(ImVec2(adjX, min.y + barH + 4.0f * style::uiScale),
                            i >= 3 ? IM_COL32(248, 113, 113, 210) : ImGui::GetColorU32(ImGuiCol_TextDisabled), lbls[i]);
            }

            dl->AddText(ImVec2(min.x + barW + 6.0f * style::uiScale, min.y + 1.0f), textCol, sStr);
        }
    }
}