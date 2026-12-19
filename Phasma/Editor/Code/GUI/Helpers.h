#pragma once

#include "GUI/GUIState.h"
#include "imgui/imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>

// ========================= UI Utils =========================
namespace pe::ui
{
    // ---------- small helpers ----------
    inline ImU32 U32(const ImVec4 &c)
    {
        return ImGui::GetColorU32(c);
    }
    inline float Clamp01(float x)
    {
        return x < 0.f ? 0.f : (x > 1.f ? 1.f : x);
    }

    // A script value's label: its words split at '_', each starting upper case, the rest kept
    // (cas_sharpness -> "Cas Sharpness", IBL_intensity -> "IBL Intensity").
    inline std::string ExposedLabel(std::string_view name)
    {
        std::string label;
        bool wordStart = true;
        for (const char c : name)
        {
            if (c == '_')
            {
                label += ' ';
                wordStart = true;
                continue;
            }
            label += wordStart ? static_cast<char>(std::toupper(static_cast<unsigned char>(c))) : c;
            wordStart = false;
        }
        return label;
    }

    inline std::string FormatBytes(uint64_t b)
    {
        const double KB = 1024.0, MB = KB * KB, GB = KB * KB * KB;
        char buf[64];
        if (b >= (uint64_t)GB)
            snprintf(buf, sizeof(buf), "%.2f GB", b / GB);
        else if (b >= (uint64_t)MB)
            snprintf(buf, sizeof(buf), "%.2f MB", b / MB);
        else
            snprintf(buf, sizeof(buf), "%.0f KB", b / KB);
        return buf;
    }

    inline void TooltipText(const char *text)
    {
        if (!text || !text[0])
            return;

        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    // Square icon button. The glyph is centred on its own bounding box, not on CalcTextSize: the icon font
    // is merged with GlyphMinAdvanceX, which pads the advance without moving the glyph, so centring on the
    // advance leans every icon left.
    inline bool CenteredIconButton(const char *id, const char *icon, const ImVec2 &size)
    {
        const bool clicked = ImGui::InvisibleButton(id, size);
        const ImU32 buttonColor = ImGui::GetColorU32(ImGui::IsItemActive()    ? ImGuiCol_ButtonActive
                                                     : ImGui::IsItemHovered() ? ImGuiCol_ButtonHovered
                                                                              : ImGuiCol_Button);
        const ImVec2 min = ImGui::GetItemRectMin();
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled(min, ImGui::GetItemRectMax(), buttonColor, ImGui::GetStyle().FrameRounding);

        ImFont *font = ImGui::GetFont();
        unsigned int codepoint = 0;
        ImTextCharFromUtf8(&codepoint, icon, icon + strlen(icon));
        const ImFontGlyph *glyph = codepoint ? font->FindGlyph(static_cast<ImWchar>(codepoint)) : nullptr;

        ImVec2 pos;
        if (glyph)
        {
            const float s = ImGui::GetFontSize() / font->FontSize;
            pos = ImVec2(min.x + (size.x - (glyph->X1 - glyph->X0) * s) * 0.5f - glyph->X0 * s,
                         min.y + (size.y - (glyph->Y1 - glyph->Y0) * s) * 0.5f - glyph->Y0 * s);
        }
        else
        {
            const ImVec2 textSize = ImGui::CalcTextSize(icon);
            pos = ImVec2(min.x + (size.x - textSize.x) * 0.5f, min.y + (size.y - textSize.y) * 0.5f);
        }
        drawList->AddText(pos, ImGui::GetColorU32(ImGuiCol_Text), icon);
        return clicked;
    }

    inline void ItemTooltip(const char *text, ImGuiHoveredFlags flags = ImGuiHoveredFlags_DelayShort)
    {
        if (ImGui::IsItemHovered(flags))
            TooltipText(text);
    }

    // ---------- wrapping toolbars ----------
    // Widths of the item about to be submitted, so a row can decide whether it still fits.
    inline float ButtonWidth(const char *label)
    {
        return ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.f;
    }

    // Uniform dialog buttons: at least minEm font-heights wide, never narrower than the label.
    inline ImVec2 DialogButtonSize(const char *label, float minEm = 6.f)
    {
        return ImVec2(std::max(ImGui::GetFontSize() * minEm, ButtonWidth(label)), 0.f);
    }

    // Right-align a dialog's action row, then draw each button with DialogButtonSize(label, minEm) and SameLine.
    // Call it once with every label in the row, before the first button.
    inline void DialogButtonRow(std::initializer_list<const char *> labels, float minEm = 6.f)
    {
        float width = ImGui::GetStyle().ItemSpacing.x * std::max<int>(static_cast<int>(labels.size()) - 1, 0);
        for (const char *label : labels)
            width += DialogButtonSize(label, minEm).x;
        const float avail = ImGui::GetContentRegionAvail().x;
        if (avail > width)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - width);
    }

    inline float CheckboxWidth(const char *label)
    {
        return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(label, nullptr, true).x;
    }

    // Item width set by SetNextItemWidth, plus the label ImGui draws to its right.
    inline float LabelledItemWidth(float itemWidth, const char *label)
    {
        const float text = ImGui::CalcTextSize(label, nullptr, true).x;
        return itemWidth + (text > 0.f ? ImGui::GetStyle().ItemInnerSpacing.x + text : 0.f);
    }

    // Editor controls put their label on its own line above them, not to the right. Draws the visible part of
    // label and returns a hidden "##label" id for the control; pass it straight in, the buffer is reused:
    // ImGui::SliderFloat(ui::LabelAbove("Radius##SSAO"), ...). A width set with SetNextItemWidth before the call
    // is kept; otherwise the control spans the full width, except in auto-sizing windows (popups), where that
    // would collapse it, so it keeps the default width. A hidden ("##id") label passes through untouched.
    inline const char *LabelAbove(const char *label)
    {
        const char *end = ImGui::FindRenderedTextEnd(label);
        if (end == label)
            return label;
        ImGuiContext &g = *GImGui;
        const bool hasWidth = (g.NextItemData.HasFlags & ImGuiNextItemDataFlags_HasWidth) != 0;
        const float width = g.NextItemData.Width;
        ImGui::TextUnformatted(label, end); // consumes the pending SetNextItemWidth
        if (hasWidth)
            ImGui::SetNextItemWidth(width);
        else if (!(ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_AlwaysAutoResize))
            ImGui::SetNextItemWidth(-FLT_MIN);
        static char hidden[256];
        snprintf(hidden, sizeof(hidden), "##%s", label);
        return hidden;
    }

    // Dense settings lists: the label sits left of the control on one row, and the control is right-aligned and
    // widthEm font sizes wide, so it stays compact under every theme and font scale. Same contract as LabelAbove.
    inline const char *LabelLeft(const char *label, float widthEm = 6.f)
    {
        const char *end = ImGui::FindRenderedTextEnd(label);
        if (end == label)
            return label;

        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label, end);
        ImGui::SameLine();

        const float avail = ImGui::GetContentRegionAvail().x;
        const float width = std::max(1.f, std::min(avail, ImGui::GetFontSize() * widthEm));
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - width);
        ImGui::SetNextItemWidth(width);

        static char hidden[256];
        snprintf(hidden, sizeof(hidden), "##%s", label);
        return hidden;
    }

    // Scope for the values a checkbox reveals: indents them under the checkbox's label and draws a guide line down
    // from the checkbox, so they read as its children. { const ui::ChildValues nested; ...controls... }
    struct ChildValues
    {
        ChildValues()
            : indent(ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x)
        {
            const ImVec2 cursor = ImGui::GetCursorScreenPos();
            top = ImVec2(cursor.x + ImGui::GetFrameHeight() * 0.5f, cursor.y);
            ImGui::Indent(indent);
        }
        ~ChildValues()
        {
            ImGui::Unindent(indent);

            const float bottom = ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y;
            ImGui::GetWindowDrawList()->AddLine(top, ImVec2(top.x, bottom), ImGui::GetColorU32(ImGuiCol_TextDisabled));
        }
        ChildValues(const ChildValues &) = delete;
        ChildValues &operator=(const ChildValues &) = delete;
        float indent;
        ImVec2 top;
    };

    // LabelAbove for a control inside a SameLine row: label and control share one group, so the next SameLine
    // item sits beside the pair rather than beside the control. Scope it around the control:
    // { ui::LabelAboveInRow f("Width", 90.f); ImGui::DragInt(f.id, ...); } ImGui::SameLine(); ...
    struct LabelAboveInRow
    {
        LabelAboveInRow(const char *label, float width)
        {
            ImGui::BeginGroup();
            ImGui::SetNextItemWidth(width);
            id = LabelAbove(label);
        }
        ~LabelAboveInRow() { ImGui::EndGroup(); }
        LabelAboveInRow(const LabelAboveInRow &) = delete;
        LabelAboveInRow &operator=(const LabelAboveInRow &) = delete;
        const char *id;
    };

    // SameLine only while the next item still fits the row; otherwise it falls to the next line.
    // Toolbars built this way reflow instead of clipping when the editor font is scaled up.
    inline void SameLineIfFits(float nextItemWidth, float spacing = -1.f)
    {
        const float gap = spacing >= 0.f ? spacing : ImGui::GetStyle().ItemSpacing.x;
        const float right = ImGui::GetWindowPos().x + ImGui::GetWindowContentRegionMax().x;
        if (ImGui::GetItemRectMax().x + gap + nextItemWidth <= right)
            ImGui::SameLine(0.f, spacing);
    }

    // Vertical drag bar between two side-by-side children: call between them (SameLine(0,0) on both sides),
    // it moves leftWidth by the mouse delta and keeps both panes at least min wide.
    inline void SplitterV(const char *id, float &leftWidth, float minLeft, float minRight, float totalWidth,
                          float height, float thickness = 6.f)
    {
        ImGui::InvisibleButton(id, ImVec2(thickness, height));
        if (ImGui::IsItemHovered() || ImGui::IsItemActive())
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (ImGui::IsItemActive())
            leftWidth += ImGui::GetIO().MouseDelta.x;
        leftWidth = std::clamp(leftWidth, minLeft, std::max(minLeft, totalWidth - thickness - minRight));
        const ImVec2 min = ImGui::GetItemRectMin(), max = ImGui::GetItemRectMax();
        const float x = (min.x + max.x) * 0.5f;
        ImGui::GetWindowDrawList()->AddLine(ImVec2(x, min.y), ImVec2(x, max.y),
                                            ImGui::GetColorU32(ImGui::IsItemActive()    ? ImGuiCol_SeparatorActive
                                                               : ImGui::IsItemHovered() ? ImGuiCol_SeparatorHovered
                                                                                        : ImGuiCol_Separator));
    }

    // Compact tree rows (the Hierarchy's density) for bone trees; pair with PopCompactTree.
    inline void PushCompactTree()
    {
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.f, 1.f));
        ImGui::PushStyleVar(ImGuiStyleVar_IndentSpacing, ImGui::GetFontSize() * 0.9f);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.f, 1.f));
    }
    inline void PopCompactTree()
    {
        ImGui::PopStyleVar(3);
    }

    inline ImVec4 Heat(float f) // 0..1 -> green->yellow->red
    {
        f = Clamp01(f);
        ImVec4 g(0.20f, 0.80f, 0.25f, 1.0f), y(0.95f, 0.80f, 0.25f, 1.0f), r(0.85f, 0.25f, 0.25f, 1.0f);
        return (f < 0.5f)
                   ? ImVec4(g.x + (y.x - g.x) * (f / 0.5f), g.y + (y.y - g.y) * (f / 0.5f), g.z + (y.z - g.z) * (f / 0.5f), 1.0f)
                   : ImVec4(y.x + (r.x - y.x) * ((f - 0.5f) / 0.5f), y.y + (r.y - y.y) * ((f - 0.5f) / 0.5f), y.z + (r.z - y.z) * ((f - 0.5f) / 0.5f), 1.0f);
    }

    // ---------- bar chrome ----------
    inline void DrawBarBackground(const ImVec2 &p0, const ImVec2 &p1, ImDrawList *dl)
    {
        const ImU32 bg = U32(ImGui::GetStyle().Colors[ImGuiCol_FrameBg]);
        const ImU32 brdr = U32(ImVec4(1, 1, 1, 0.18f));
        const float r = 6.0f;

        // subtle shadow
        dl->AddRectFilled(ImVec2(p0.x, p0.y + 1), ImVec2(p1.x, p1.y + 2), IM_COL32(0, 0, 0, 45), r);
        // bg + border
        dl->AddRectFilled(p0, p1, bg, r);
        dl->AddRect(p0, p1, brdr, r);

        // ticks 25/50/75
        const float W = p1.x - p0.x, H = p1.y - p0.y;
        for (int i : {25, 50, 75})
        {
            float x = p0.x + (i / 100.f) * W;
            dl->AddLine(ImVec2(x, p0.y), ImVec2(x, p0.y + H), IM_COL32(255, 255, 255, 30), 1.0f);
        }
        // top hairline
        dl->AddLine(ImVec2(p0.x + 1, p0.y + 1), ImVec2(p1.x - 1, p0.y + 1), IM_COL32(255, 255, 255, 35), 1.0f);
    }

    // ---------- centered badge (glass pill) ----------
    inline void ComputeBadgeGeometry(const ImVec2 &p0, const ImVec2 &p1, const char *text,
                                     ImVec2 &b0, ImVec2 &b1, ImVec2 &tp,
                                     float padX = 6.f, float padY = 2.f)
    {
        ImVec2 ts = ImGui::CalcTextSize(text ? text : "");
        tp = ImVec2(p0.x + (p1.x - p0.x - ts.x) * 0.5f,
                    p0.y + (p1.y - p0.y - ts.y) * 0.5f);
        b0 = ImVec2(tp.x - padX, tp.y - padY);
        b1 = ImVec2(tp.x + ts.x + padX, tp.y + ts.y + padY);
    }

    // alpha scales badge visuals; 0..1 (0 = invisible, 1 = current look)
    inline int ScaledA(int base, float a)
    {
        a = std::clamp(a, 0.0f, 1.0f);
        return (int)std::round(base * a);
    }

    inline void DrawCenterBadgeBg(ImDrawList *dl, const ImVec2 &p0, const ImVec2 &p1,
                                  const char *text, float alpha = 0.45f)
    {
        if (!text || !text[0])
            return;
        ImVec2 b0, b1, tp;
        ComputeBadgeGeometry(p0, p1, text, b0, b1, tp);

        const float r = 8.0f;
        const ImU32 shadow = IM_COL32(0, 0, 0, ScaledA(45, alpha));
        const ImU32 bg = IM_COL32(20, 20, 26, ScaledA(180, alpha)); // main “glass”
        const ImU32 brdr = IM_COL32(255, 255, 255, ScaledA(35, alpha));
        const ImU32 shine = IM_COL32(255, 255, 255, ScaledA(40, alpha));

        dl->AddRectFilled(ImVec2(b0.x, b0.y + 1), ImVec2(b1.x, b1.y + 2), shadow, r);
        dl->AddRectFilled(b0, b1, bg, r);
        dl->AddRect(b0, b1, brdr, r);
        dl->AddLine(ImVec2(b0.x + 1, b0.y + 1), ImVec2(b1.x - 1, b0.y + 1), shine, 1.0f);
    }

    inline void DrawCenterBadgeText(ImDrawList *dl, const ImVec2 &p0, const ImVec2 &p1,
                                    const char *text, float alpha = 1.0f)
    {
        if (!text || !text[0])
            return;
        ImVec2 b0, b1, tp;
        ComputeBadgeGeometry(p0, p1, text, b0, b1, tp);

        ImVec4 txt = ImGui::GetStyle().Colors[ImGuiCol_Text];
        txt.w *= std::clamp(alpha, 0.0f, 1.0f); // optionally fade text too
        dl->AddText(tp, ImGui::GetColorU32(txt), text);
    }

    // convenience: bg then text, sharing alpha
    inline void DrawCenterBadge(ImDrawList *dl, const ImVec2 &p0, const ImVec2 &p1,
                                const char *text, float alpha = 0.45f)
    {
        DrawCenterBadgeBg(dl, p0, p1, text, alpha);
        DrawCenterBadgeText(dl, p0, p1, text, alpha);
    }

    // centered overlay text only (no background), with alpha fades the text
    inline void DrawCenterLabel(ImDrawList *dl, const ImVec2 &p0, const ImVec2 &p1,
                                const char *text, float alpha = 1.0f)
    {
        if (!text || !text[0])
            return;

        ImVec2 ts = ImGui::CalcTextSize(text);
        ImVec2 tp = ImVec2(
            p0.x + (p1.x - p0.x - ts.x) * 0.5f,
            p0.y + (p1.y - p0.y - ts.y) * 0.5f);

        ImVec4 col = ImGui::GetStyle().Colors[ImGuiCol_Text];
        col.w *= std::clamp(alpha, 0.0f, 1.0f);
        dl->AddText(tp, ImGui::GetColorU32(col), text);
    }

    // ---------- tiny relative bar (tables) ----------
    inline void TinyBar(float frac, float height = 12.f)
    {
        frac = Clamp01(frac);
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImVec2 p1 = ImVec2(p0.x + ImGui::GetContentRegionAvail().x, p0.y + height);
        ImDrawList *dl = ImGui::GetWindowDrawList();

        const float r = 4.0f;
        const ImU32 bg = U32(ImVec4(1, 1, 1, 0.08f));
        const ImU32 br = U32(ImVec4(1, 1, 1, 0.20f));

        dl->AddRectFilled(p0, p1, bg, r);
        dl->AddRect(p0, p1, br, r);

        ImVec2 f1 = ImVec2(p0.x + frac * (p1.x - p0.x), p1.y);
        dl->AddRectFilled(p0, f1, U32(Heat(frac)), r);

        ImGui::Dummy(ImVec2(0, height));
    }

    // ---------- pretty hierarchy cell (timings) ----------
    inline void DrawHierarchyCell(const char *name, int depth, float rel,
                                  float indent_step = 14.f, float bullet_r = 4.f)
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImVec2 p1 = ImVec2(p0.x + ImGui::GetContentRegionAvail().x,
                           p0.y + ImGui::GetTextLineHeightWithSpacing());

        const ImU32 guide = IM_COL32(255, 255, 255, 28);
        for (int d = 1; d <= depth; ++d)
        {
            float x = p0.x + d * indent_step;
            dl->AddLine(ImVec2(x, p0.y + 2), ImVec2(x, p1.y - 2), guide, 1.f);
        }

        float x0 = p0.x + depth * indent_step + indent_step * 0.5f;
        float cy = (p0.y + p1.y) * 0.5f;

        ImVec2 tp = ImVec2(x0, p0.y);
        dl->AddText(tp, U32(ImGui::GetStyle().Colors[ImGuiCol_Text]), name);

        ImGui::Dummy(ImVec2(0, ImGui::GetTextLineHeightWithSpacing()));
    }

    // RAM bar: [System Used (others, grey)] + [App Used (gradient)] over System Total
    static void DrawRamBar(const char *label, uint64_t sysTotal, uint64_t appUsed, uint64_t sysUsed,
                           ImVec2 size = ImVec2(-FLT_MIN, 20.0f))
    {
        if (sysTotal == 0)
            sysTotal = 1;
        appUsed = std::min(appUsed, sysTotal);
        sysUsed = std::min(sysUsed, sysTotal);

        const uint64_t sysOther = (sysUsed > appUsed) ? (sysUsed - appUsed) : 0;
        const float fApp = (float)appUsed / (float)sysTotal;
        const float fOther = (float)sysOther / (float)sysTotal;

        ImGui::TextUnformatted(label);

        ImVec2 p0 = ImGui::GetCursorScreenPos();
        if (size.x <= 0)
            size.x = ImGui::GetContentRegionAvail().x;
        ImVec2 p1(p0.x + size.x, p0.y + size.y);
        ImDrawList *dl = ImGui::GetWindowDrawList();

        // frame
        const float R = 4.0f, inset = 2.0f, W = (p1.x - p0.x);
        dl->AddRectFilled(p0, p1, U32(ImGui::GetStyle().Colors[ImGuiCol_FrameBg]), R);
        dl->AddRect(p0, p1, U32(ImVec4(1, 1, 1, 0.25f)), R);

        // fills: others then app
        float xOther = p0.x + fOther * W;
        dl->AddRectFilled(ImVec2(p0.x, p0.y + inset), ImVec2(xOther, p1.y - inset), U32(ImVec4(0.60f, 0.60f, 0.60f, 0.90f)), R);
        float xApp1 = p0.x + (fOther + fApp) * W;
        dl->AddRectFilled(ImVec2(xOther, p0.y + inset), ImVec2(xApp1, p1.y - inset), U32(Heat(fApp)), R);

        // badge bg under, text over
        char overlay[128];
        int pctApp = (int)std::round(100.0 * (double)appUsed / (double)sysTotal);
        snprintf(overlay, sizeof(overlay), "%s / %s  (%d%%)", FormatBytes(appUsed).c_str(), FormatBytes(sysTotal).c_str(), pctApp);
        DrawCenterLabel(dl, p0, p1, overlay);

        ImGui::PushID(label);
        ImGui::InvisibleButton("##ram_bar", size);
        if (ImGui::IsItemHovered())
        {
            ImGui::BeginTooltip();
            ImGui::Text("%s", label);
            ImGui::Separator();
            ImGui::Text("App Used:            %s", FormatBytes(appUsed).c_str());
            ImGui::Text("System Used (other): %s", FormatBytes(sysOther).c_str());
            ImGui::Separator();
            ImGui::Text("Total RAM:           %s", FormatBytes(sysTotal).c_str());
            ImGui::EndTooltip();
        }
        ImGui::PopID();
    }

    // stacked version (others + app over budget) – same name
    inline void DrawGpuBar(const char *label,
                           uint64_t appUsed, uint64_t otherUsed, uint64_t totalBudget,
                           ImVec2 size = ImVec2(-FLT_MIN, 18.0f))
    {
        if (totalBudget == 0)
            totalBudget = 1;

        const double tot = (double)totalBudget;
        const float fOther = (float)std::min<uint64_t>(otherUsed, totalBudget) / (float)totalBudget;
        const float fApp = (float)std::min<uint64_t>(appUsed, (uint64_t)std::max<int64_t>((int64_t)totalBudget - (int64_t)otherUsed, 0)) / (float)totalBudget;

        const ImVec4 colOther = ImVec4(0.60f, 0.60f, 0.60f, 0.90f);
        const ImVec4 colApp = Heat((float)(appUsed / tot));

        ImGui::TextUnformatted(label);
        ImVec2 p0 = ImGui::GetCursorScreenPos();
        if (size.x <= 0)
            size.x = ImGui::GetContentRegionAvail().x;
        ImVec2 p1 = ImVec2(p0.x + size.x, p0.y + size.y);
        auto *dl = ImGui::GetWindowDrawList();

        DrawBarBackground(p0, p1, dl);

        const float inset = 2.0f, W = (p1.x - p0.x);
        float xOther = p0.x + fOther * W;
        dl->AddRectFilled(ImVec2(p0.x, p0.y + inset), ImVec2(xOther, p1.y - inset), ImGui::GetColorU32(colOther), 5.0f);
        float xApp1 = p0.x + (fOther + fApp) * W;
        dl->AddRectFilled(ImVec2(xOther, p0.y + inset), ImVec2(xApp1, p1.y - inset), ImGui::GetColorU32(colApp), 5.0f);

        // centered overlay: show APP vs budget
        char overlay[96];
        int pctApp = (int)std::round(100.0 * ((double)appUsed / tot));
        snprintf(overlay, sizeof(overlay), "%s / %s  (%d%%)",
                 FormatBytes(appUsed).c_str(), FormatBytes(totalBudget).c_str(), pctApp);
        DrawCenterLabel(dl, p0, p1, overlay);

        // tooltip
        ImGui::PushID(label);
        ImGui::InvisibleButton("##gpu_bar_stacked", size);
        if (ImGui::IsItemHovered())
        {
            ImGui::BeginTooltip();
            ImGui::Text("%s", label);
            ImGui::Separator();
            ImGui::Text("App Used:    %s", FormatBytes(appUsed).c_str());
            ImGui::Text("Other Used:  %s", FormatBytes(otherUsed).c_str());
            ImGui::Separator();
            ImGui::Text("Budget:      %s", FormatBytes(totalBudget).c_str());
            ImGui::EndTooltip();
        }
        ImGui::PopID();
    }

    // https://github.com/ocornut/imgui/issues/1901#issuecomment-444929973
    inline void LoadingIndicatorCircle(const char *label, const float indicator_radius,
                                       const ImVec4 &main_color, const ImVec4 &backdrop_color,
                                       const int circle_count, const float speed)
    {
        ImGuiWindow *window = ImGui::GetCurrentWindow();
        if (window->SkipItems)
            return;

        ImGuiContext &g = *GImGui;
        const ImGuiID id = window->GetID(label);

        const ImVec2 pos = window->DC.CursorPos;
        const float circle_radius = indicator_radius / 10.f;
        const ImRect bb(pos, ImVec2(pos.x + indicator_radius * 2.0f, pos.y + indicator_radius * 2.0f));
        ImGui::ItemSize(bb, ImGui::GetStyle().FramePadding.y);
        if (!ImGui::ItemAdd(bb, id))
            return;

        const float t = (float)g.Time;
        const auto degree_offset = 2.0f * IM_PI / circle_count;
        for (int i = 0; i < circle_count; ++i)
        {
            const auto x = indicator_radius * std::sin(degree_offset * i) * 0.9f;
            const auto y = indicator_radius * std::cos(degree_offset * i) * 0.9f;
            const auto growth = std::max(0.0f, std::sin(t * speed - i * degree_offset));
            ImVec4 color;
            color.x = main_color.x * growth + backdrop_color.x * (1.0f - growth);
            color.y = main_color.y * growth + backdrop_color.y * (1.0f - growth);
            color.z = main_color.z * growth + backdrop_color.z * (1.0f - growth);
            color.w = 1.0f;
            window->DrawList->AddCircleFilled(ImVec2(pos.x + indicator_radius + x,
                                                     pos.y + indicator_radius - y),
                                              circle_radius + growth * circle_radius,
                                              ImGui::GetColorU32(color));
        }
    }

    namespace ThemeTokens
    {
        inline constexpr ImVec4 Background = ImVec4(0x17 / 255.0f, 0x19 / 255.0f, 0x1E / 255.0f, 1.0f); // #17191E
        inline constexpr ImVec4 Panel = ImVec4(0x20 / 255.0f, 0x23 / 255.0f, 0x29 / 255.0f, 1.0f);      // #202329
        inline constexpr ImVec4 Field = ImVec4(0x14 / 255.0f, 0x16 / 255.0f, 0x1A / 255.0f, 1.0f);      // #14161A
        inline constexpr ImVec4 Hover = ImVec4(0x30 / 255.0f, 0x35 / 255.0f, 0x3E / 255.0f, 1.0f);      // #30353E
        inline constexpr ImVec4 Accent = ImVec4(0x79 / 255.0f, 0x8C / 255.0f, 0xFF / 255.0f, 1.0f);     // #798CFF
        inline constexpr ImVec4 Text = ImVec4(0xE5 / 255.0f, 0xE7 / 255.0f, 0xEB / 255.0f, 1.0f);       // #E5E7EB
        inline constexpr ImVec4 Secondary = ImVec4(0xA4 / 255.0f, 0xAA / 255.0f, 0xB6 / 255.0f, 1.0f);  // #A4AAB6
        inline constexpr ImVec4 Success = ImVec4(0x52 / 255.0f, 0xCC / 255.0f, 0x91 / 255.0f, 1.0f);    // #52CC91
        inline constexpr ImVec4 Warning = ImVec4(0xF2 / 255.0f, 0xB8 / 255.0f, 0x4B / 255.0f, 1.0f);    // #F2B84B
        inline constexpr ImVec4 Error = ImVec4(0xF4 / 255.0f, 0x6B / 255.0f, 0x72 / 255.0f, 1.0f);      // #F46B72
    } // namespace ThemeTokens

    enum class StatusTone
    {
        Success,
        Warning,
        Error,
        Accent
    };

    inline bool IsLightThemeActive()
    {
        const ImVec4 &bg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
        const float luminance = 0.2126f * bg.x + 0.7152f * bg.y + 0.0722f * bg.z;

        return luminance > 0.5f;
    }

    inline ImVec4 StatusColor(StatusTone tone)
    {
        const bool light = IsLightThemeActive();

        switch (tone)
        {
        case StatusTone::Success:
            return light ? ImVec4(0x13 / 255.0f, 0x7A / 255.0f, 0x4B / 255.0f, 1.0f) : ThemeTokens::Success;
        case StatusTone::Warning:
            return light ? ImVec4(0x9A / 255.0f, 0x60 / 255.0f, 0x00 / 255.0f, 1.0f) : ThemeTokens::Warning;
        case StatusTone::Error:
            return light ? ImVec4(0xB8 / 255.0f, 0x25 / 255.0f, 0x2E / 255.0f, 1.0f) : ThemeTokens::Error;
        case StatusTone::Accent:
        default:
            return light ? ImVec4(0x3B / 255.0f, 0x4E / 255.0f, 0xD8 / 255.0f, 1.0f) : ThemeTokens::Accent;
        }
    }

    inline void ApplyStyleDensity(ImGuiStyle &s, bool compact)
    {
        if (compact)
        {
            s.WindowPadding = ImVec2(6.0f, 6.0f);
            s.FramePadding = ImVec2(5.0f, 3.0f);
            s.ItemSpacing = ImVec2(5.0f, 3.0f);
            s.ItemInnerSpacing = ImVec2(4.0f, 3.0f);
            s.IndentSpacing = 14.0f;
            s.SeparatorTextPadding = ImVec2(6.0f, 2.0f);

            return;
        }

        s.WindowPadding = ImVec2(10.0f, 10.0f);
        s.FramePadding = ImVec2(8.0f, 5.0f);
        s.ItemSpacing = ImVec2(8.0f, 6.0f);
        s.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
        s.IndentSpacing = 18.0f;
        s.SeparatorTextPadding = ImVec2(10.0f, 4.0f);
    }

    // Classic / Dark / Light share the same rounding and padding.
    inline void ApplyStandardStyleMetrics(ImGuiStyle &s)
    {
        s.WindowRounding = 4.0f;
        s.ChildRounding = 4.0f;
        s.FrameRounding = 2.0f;
        s.GrabRounding = 2.0f;
        s.PopupRounding = 2.0f;
        s.ScrollbarRounding = 2.0f;
        s.TabRounding = 2.0f;
        s.FramePadding = ImVec2(8, 4);
        s.ItemSpacing = ImVec2(8, 6);
        s.WindowPadding = ImVec2(10, 8);
        s.SeparatorTextPadding = ImVec2(10, 4);
        s.FrameBorderSize = 0.0f;
    }

    inline void ApplyModernThemePalette(ImGuiStyle &s)
    {
        s.WindowRounding = 6.0f;
        s.ChildRounding = 6.0f;
        s.FrameRounding = 4.0f;
        s.GrabRounding = 4.0f;
        s.PopupRounding = 4.0f;
        s.ScrollbarRounding = 12.0f;
        s.TabRounding = 4.0f;
        s.WindowBorderSize = 1.0f;
        s.ChildBorderSize = 1.0f;
        s.PopupBorderSize = 1.0f;
        s.FrameBorderSize = 1.0f;
        s.TabBorderSize = 0.0f;

        ApplyStyleDensity(s, false);

        auto &c = s.Colors;

        const ImVec4 bg = ThemeTokens::Background;
        const ImVec4 panel = ThemeTokens::Panel;
        const ImVec4 field = ThemeTokens::Field;
        const ImVec4 hover = ThemeTokens::Hover;
        const ImVec4 accent = ThemeTokens::Accent;
        const ImVec4 borderSubtle = ImVec4(0x2A / 255.0f, 0x2E / 255.0f, 0x37 / 255.0f, 1.0f);
        const ImVec4 fieldActive = ImVec4(0x26 / 255.0f, 0x2A / 255.0f, 0x33 / 255.0f, 1.0f);
        const ImVec4 buttonIdle = ImVec4(0x28 / 255.0f, 0x2C / 255.0f, 0x35 / 255.0f, 1.0f);

        // Backgrounds
        c[ImGuiCol_WindowBg] = panel;
        c[ImGuiCol_ChildBg] = bg;
        c[ImGuiCol_PopupBg] = panel;
        c[ImGuiCol_DockingEmptyBg] = bg;
        c[ImGuiCol_DockingPreview] = ImVec4(accent.x, accent.y, accent.z, 0.55f);

        // Frame / input fields
        c[ImGuiCol_FrameBg] = field;
        c[ImGuiCol_FrameBgHovered] = hover;
        c[ImGuiCol_FrameBgActive] = fieldActive;

        // Title & menu bar
        c[ImGuiCol_TitleBg] = bg;
        c[ImGuiCol_TitleBgActive] = bg;
        c[ImGuiCol_TitleBgCollapsed] = bg;
        c[ImGuiCol_MenuBarBg] = panel;

        // Scrollbar
        c[ImGuiCol_ScrollbarBg] = field;
        c[ImGuiCol_ScrollbarGrab] = hover;
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0x3F / 255.0f, 0x46 / 255.0f, 0x52 / 255.0f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive] = accent;

        // Header / selection
        c[ImGuiCol_Header] = ImVec4(accent.x, accent.y, accent.z, 0.24f);
        c[ImGuiCol_HeaderHovered] = ImVec4(accent.x, accent.y, accent.z, 0.36f);
        c[ImGuiCol_HeaderActive] = ImVec4(accent.x, accent.y, accent.z, 0.48f);

        // Tabs
        c[ImGuiCol_Tab] = bg;
        c[ImGuiCol_TabHovered] = hover;
        c[ImGuiCol_TabSelected] = panel;
        c[ImGuiCol_TabSelectedOverline] = accent;
        c[ImGuiCol_TabDimmed] = bg;
        c[ImGuiCol_TabDimmedSelected] = panel;
        c[ImGuiCol_TabDimmedSelectedOverline] = borderSubtle;

        // Separators
        c[ImGuiCol_Separator] = borderSubtle;
        c[ImGuiCol_SeparatorHovered] = ImVec4(accent.x, accent.y, accent.z, 0.78f);
        c[ImGuiCol_SeparatorActive] = accent;

        // Buttons (neutral surface with high-contrast text; accent on active)
        c[ImGuiCol_Button] = buttonIdle;
        c[ImGuiCol_ButtonHovered] = hover;
        c[ImGuiCol_ButtonActive] = ImVec4(accent.x, accent.y, accent.z, 0.42f);

        // Text
        c[ImGuiCol_Text] = ThemeTokens::Text;
        c[ImGuiCol_TextDisabled] = ThemeTokens::Secondary;
        c[ImGuiCol_TextSelectedBg] = ImVec4(accent.x, accent.y, accent.z, 0.35f);

        // Borders & keyboard focus
        c[ImGuiCol_Border] = borderSubtle;
        c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_NavHighlight] = accent;

        // Check / slider / resize grip
        c[ImGuiCol_CheckMark] = accent;
        c[ImGuiCol_SliderGrab] = accent;
        c[ImGuiCol_SliderGrabActive] = ImVec4(0x96 / 255.0f, 0xA6 / 255.0f, 0xFF / 255.0f, 1.0f);
        c[ImGuiCol_ResizeGrip] = ImVec4(accent.x, accent.y, accent.z, 0.25f);
        c[ImGuiCol_ResizeGripHovered] = ImVec4(accent.x, accent.y, accent.z, 0.65f);
        c[ImGuiCol_ResizeGripActive] = accent;

        // Tables
        c[ImGuiCol_TableHeaderBg] = bg;
        c[ImGuiCol_TableBorderStrong] = hover;
        c[ImGuiCol_TableBorderLight] = borderSubtle;
        c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.03f);
    }

    inline void ApplyUnityThemePalette(ImGuiStyle &s)
    {
        s.WindowRounding = 8.0f;
        s.ChildRounding = 8.0f;
        s.FrameRounding = 6.0f;
        s.GrabRounding = 6.0f;
        s.PopupRounding = 6.0f;
        s.ScrollbarRounding = 6.0f;
        s.TabRounding = 4.0f;
        s.FramePadding = ImVec2(10, 6);
        s.ItemSpacing = ImVec2(10, 8);
        s.WindowPadding = ImVec2(14, 10);
        s.SeparatorTextPadding = ImVec2(12, 6);
        s.FrameBorderSize = 0.0f;

        auto &c = s.Colors;
        // Window backgrounds
        c[ImGuiCol_WindowBg] = ImVec4(0.22f, 0.22f, 0.22f, 1.0f);
        c[ImGuiCol_ChildBg] = ImVec4(0.20f, 0.20f, 0.20f, 0.60f);
        c[ImGuiCol_PopupBg] = ImVec4(0.19f, 0.19f, 0.19f, 0.95f);

        // Frame backgrounds
        c[ImGuiCol_FrameBg] = ImVec4(0.16f, 0.16f, 0.16f, 1.00f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.26f, 0.26f, 0.26f, 1.00f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.30f, 0.30f, 0.30f, 1.00f);

        // Title bars
        c[ImGuiCol_TitleBg] = ImVec4(0.16f, 0.16f, 0.16f, 1.0f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.18f, 0.18f, 0.18f, 1.0f);
        c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.16f, 0.16f, 0.16f, 0.75f);
        c[ImGuiCol_MenuBarBg] = ImVec4(0.19f, 0.19f, 0.19f, 1.0f);

        // Scrollbar
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.16f, 0.16f, 0.16f, 1.0f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.35f, 0.35f, 0.35f, 1.0f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.45f, 0.45f, 0.45f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.55f, 0.55f, 0.55f, 1.0f);

        // Headers
        c[ImGuiCol_Header] = ImVec4(0.17f, 0.36f, 0.53f, 1.0f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.26f, 0.45f, 0.62f, 1.0f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.26f, 0.59f, 0.98f, 0.8f);

        // Separators
        c[ImGuiCol_Separator] = ImVec4(0.35f, 0.35f, 0.35f, 0.50f);
        c[ImGuiCol_SeparatorHovered] = ImVec4(0.45f, 0.45f, 0.45f, 0.78f);
        c[ImGuiCol_SeparatorActive] = ImVec4(0.55f, 0.55f, 0.55f, 1.00f);

        // Tab colors - Unity style (blue accent)
        c[ImGuiCol_Tab] = ImVec4(0.18f, 0.18f, 0.18f, 1.0f);
        c[ImGuiCol_TabHovered] = ImVec4(0.32f, 0.32f, 0.32f, 1.0f);
        c[ImGuiCol_TabSelected] = ImVec4(0.28f, 0.28f, 0.28f, 1.0f);
        c[ImGuiCol_TabSelectedOverline] = ImVec4(0.26f, 0.59f, 0.98f, 1.0f);
        c[ImGuiCol_TabDimmed] = ImVec4(0.15f, 0.15f, 0.15f, 1.0f);
        c[ImGuiCol_TabDimmedSelected] = ImVec4(0.22f, 0.22f, 0.22f, 1.0f);
        c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.50f, 0.50f, 0.50f, 1.0f);

        // Docking
        c[ImGuiCol_DockingPreview] = ImVec4(0.26f, 0.59f, 0.98f, 0.70f);
        c[ImGuiCol_DockingEmptyBg] = ImVec4(0.12f, 0.12f, 0.12f, 1.0f);

        // Border
        c[ImGuiCol_Border] = ImVec4(0.35f, 0.35f, 0.35f, 0.50f);
        c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

        // Text
        c[ImGuiCol_Text] = ImVec4(0.86f, 0.86f, 0.86f, 1.0f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.50f, 0.50f, 1.0f);

        // Buttons
        c[ImGuiCol_Button] = ImVec4(0.26f, 0.26f, 0.26f, 1.0f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.35f, 0.35f, 0.35f, 1.0f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.40f, 0.40f, 0.40f, 1.0f);

        // Checkmarks, sliders - blue accent
        c[ImGuiCol_CheckMark] = ImVec4(0.26f, 0.59f, 0.98f, 1.0f);
        c[ImGuiCol_SliderGrab] = ImVec4(0.26f, 0.59f, 0.98f, 0.80f);
        c[ImGuiCol_SliderGrabActive] = ImVec4(0.26f, 0.59f, 0.98f, 1.0f);

        // Resize grip
        c[ImGuiCol_ResizeGrip] = ImVec4(0.26f, 0.59f, 0.98f, 0.25f);
        c[ImGuiCol_ResizeGripHovered] = ImVec4(0.26f, 0.59f, 0.98f, 0.67f);
        c[ImGuiCol_ResizeGripActive] = ImVec4(0.26f, 0.59f, 0.98f, 0.95f);

        // Plots
        c[ImGuiCol_PlotLines] = ImVec4(0.61f, 0.61f, 0.61f, 1.0f);
        c[ImGuiCol_PlotLinesHovered] = ImVec4(1.0f, 0.43f, 0.35f, 1.0f);
        c[ImGuiCol_PlotHistogram] = ImVec4(0.26f, 0.59f, 0.98f, 1.0f);
        c[ImGuiCol_PlotHistogramHovered] = ImVec4(1.0f, 0.60f, 0.0f, 1.0f);

        // Tables
        c[ImGuiCol_TableHeaderBg] = ImVec4(0.19f, 0.19f, 0.19f, 1.0f);
        c[ImGuiCol_TableBorderStrong] = ImVec4(0.35f, 0.35f, 0.35f, 1.0f);
        c[ImGuiCol_TableBorderLight] = ImVec4(0.25f, 0.25f, 0.25f, 1.0f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.06f);

        // Text selected
        c[ImGuiCol_TextSelectedBg] = ImVec4(0.26f, 0.59f, 0.98f, 0.35f);

        // Nav highlight
        c[ImGuiCol_NavHighlight] = ImVec4(0.26f, 0.59f, 0.98f, 1.0f);
    }

    inline void ApplyUnrealThemePalette(ImGuiStyle &s)
    {
        s.WindowRounding = 0.0f; // Unreal uses sharp corners
        s.ChildRounding = 0.0f;
        s.FrameRounding = 0.0f;
        s.GrabRounding = 0.0f;
        s.PopupRounding = 0.0f;
        s.ScrollbarRounding = 0.0f;
        s.TabRounding = 0.0f;
        s.FramePadding = ImVec2(6, 4);
        s.ItemSpacing = ImVec2(6, 4);
        s.WindowPadding = ImVec2(8, 8);
        s.SeparatorTextPadding = ImVec2(8, 4);
        s.WindowBorderSize = 1.0f;
        s.FrameBorderSize = 0.0f;

        auto &c = s.Colors;
        // Main backgrounds - dark blue-gray
        c[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.06f, 0.06f, 1.0f);
        c[ImGuiCol_ChildBg] = ImVec4(0.07f, 0.07f, 0.07f, 1.0f);
        c[ImGuiCol_PopupBg] = ImVec4(0.08f, 0.08f, 0.08f, 0.98f);

        // Frame backgrounds
        c[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.12f, 0.12f, 1.0f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.18f, 0.18f, 0.18f, 1.0f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.22f, 0.22f, 0.22f, 1.0f);

        // Title bars
        c[ImGuiCol_TitleBg] = ImVec4(0.04f, 0.04f, 0.04f, 1.0f);
        c[ImGuiCol_TitleBgActive] = ImVec4(0.04f, 0.04f, 0.04f, 1.0f);
        c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.04f, 0.04f, 0.04f, 0.75f);
        c[ImGuiCol_MenuBarBg] = ImVec4(0.10f, 0.10f, 0.10f, 1.0f);

        // Scrollbar
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.06f, 0.06f, 0.06f, 1.0f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.25f, 0.25f, 0.25f, 1.0f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.35f, 0.35f, 0.35f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.45f, 0.45f, 0.45f, 1.0f);

        // Headers - orange accent
        c[ImGuiCol_Header] = ImVec4(0.90f, 0.60f, 0.10f, 0.45f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.90f, 0.60f, 0.10f, 0.60f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.90f, 0.60f, 0.10f, 0.80f);

        // Separators
        c[ImGuiCol_Separator] = ImVec4(0.20f, 0.20f, 0.20f, 1.0f);
        c[ImGuiCol_SeparatorHovered] = ImVec4(0.90f, 0.60f, 0.10f, 0.78f);
        c[ImGuiCol_SeparatorActive] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);

        // Tabs - Unreal style (orange accent)
        c[ImGuiCol_Tab] = ImVec4(0.10f, 0.10f, 0.10f, 1.0f);
        c[ImGuiCol_TabHovered] = ImVec4(0.25f, 0.25f, 0.25f, 1.0f);
        c[ImGuiCol_TabSelected] = ImVec4(0.18f, 0.18f, 0.18f, 1.0f);
        c[ImGuiCol_TabSelectedOverline] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);
        c[ImGuiCol_TabDimmed] = ImVec4(0.06f, 0.06f, 0.06f, 1.0f);
        c[ImGuiCol_TabDimmedSelected] = ImVec4(0.12f, 0.12f, 0.12f, 1.0f);
        c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0.50f, 0.35f, 0.10f, 1.0f);

        // Docking
        c[ImGuiCol_DockingPreview] = ImVec4(0.90f, 0.60f, 0.10f, 0.70f);
        c[ImGuiCol_DockingEmptyBg] = ImVec4(0.04f, 0.04f, 0.04f, 1.0f);

        // Borders
        c[ImGuiCol_Border] = ImVec4(0.20f, 0.20f, 0.20f, 1.0f);
        c[ImGuiCol_BorderShadow] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

        // Text
        c[ImGuiCol_Text] = ImVec4(0.90f, 0.90f, 0.90f, 1.0f);
        c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.50f, 0.50f, 1.0f);

        // Buttons
        c[ImGuiCol_Button] = ImVec4(0.15f, 0.15f, 0.15f, 1.0f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.25f, 0.25f, 0.25f, 1.0f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.90f, 0.60f, 0.10f, 0.80f);

        // Sliders and checkboxes - orange accent
        c[ImGuiCol_SliderGrab] = ImVec4(0.90f, 0.60f, 0.10f, 0.80f);
        c[ImGuiCol_SliderGrabActive] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);
        c[ImGuiCol_CheckMark] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);

        // Resize grip
        c[ImGuiCol_ResizeGrip] = ImVec4(0.25f, 0.25f, 0.25f, 0.50f);
        c[ImGuiCol_ResizeGripHovered] = ImVec4(0.90f, 0.60f, 0.10f, 0.67f);
        c[ImGuiCol_ResizeGripActive] = ImVec4(0.90f, 0.60f, 0.10f, 0.95f);

        // Plots - orange accent
        c[ImGuiCol_PlotLines] = ImVec4(0.61f, 0.61f, 0.61f, 1.0f);
        c[ImGuiCol_PlotLinesHovered] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);
        c[ImGuiCol_PlotHistogram] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);
        c[ImGuiCol_PlotHistogramHovered] = ImVec4(1.0f, 0.70f, 0.20f, 1.0f);

        // Tables
        c[ImGuiCol_TableHeaderBg] = ImVec4(0.10f, 0.10f, 0.10f, 1.0f);
        c[ImGuiCol_TableBorderStrong] = ImVec4(0.20f, 0.20f, 0.20f, 1.0f);
        c[ImGuiCol_TableBorderLight] = ImVec4(0.15f, 0.15f, 0.15f, 1.0f);
        c[ImGuiCol_TableRowBg] = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
        c[ImGuiCol_TableRowBgAlt] = ImVec4(1.0f, 1.0f, 1.0f, 0.04f);

        // Text selected
        c[ImGuiCol_TextSelectedBg] = ImVec4(0.90f, 0.60f, 0.10f, 0.35f);

        // Nav highlight
        c[ImGuiCol_NavHighlight] = ImVec4(0.90f, 0.60f, 0.10f, 1.0f);
    }

    inline void ApplyTheme(GUIStyle theme, bool compact = false)
    {
        ImGuiStyle &s = ImGui::GetStyle();
        ApplyStyleDensity(s, false);

        switch (theme)
        {
        case GUIStyle::Classic:
            ImGui::StyleColorsClassic();
            ApplyStandardStyleMetrics(s);
            break;
        case GUIStyle::Dark:
            ImGui::StyleColorsDark();
            ApplyStandardStyleMetrics(s);
            break;
        case GUIStyle::Light:
            ImGui::StyleColorsLight();
            ApplyStandardStyleMetrics(s);
            break;
        case GUIStyle::Modern:
            ImGui::StyleColorsDark();
            ApplyModernThemePalette(s);
            break;
        case GUIStyle::Unity:
            ImGui::StyleColorsDark();
            ApplyUnityThemePalette(s);
            break;
        case GUIStyle::Unreal:
            ImGui::StyleColorsDark();
            ApplyUnrealThemePalette(s);
            break;
        }

        if (compact)
            ApplyStyleDensity(s, true);
    }

    inline void ShowCpuGpuSummary(float cpuTotal, float cpuUpdates, float cpuDraw, float gpuTotal)
    {
        ImGuiTableFlags flags =
            ImGuiTableFlags_BordersInnerV |
            ImGuiTableFlags_RowBg |
            ImGuiTableFlags_SizingStretchProp |
            ImGuiTableFlags_NoSavedSettings;

        if (ImGui::BeginTable("##cpu_gpu_summary", 3, flags, ImVec2(-FLT_MIN, 0)))
        {
            ImGui::TableSetupColumn("metric", ImGuiTableColumnFlags_WidthStretch, 0.55f);
            ImGui::TableSetupColumn("ms", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableSetupColumn("rel", ImGuiTableColumnFlags_WidthStretch, 0.45f);
            ImGui::TableHeadersRow();

            auto Row = [](const char *name, float ms, float norm, float indent = 0.0f)
            {
                float rel = (norm > 0.0f) ? (ms / norm) : 0.0f;

                ImGui::TableNextRow();

                // metric (with optional indent)
                ImGui::TableSetColumnIndex(0);
                if (indent > 0.0f)
                    ImGui::Indent(indent);
                ImGui::TextUnformatted(name);
                if (indent > 0.0f)
                    ImGui::Unindent(indent);

                // ms (heat colored vs. norm)
                ImGui::TableSetColumnIndex(1);
                ImGui::TextColored(Heat(rel), "%.3f ms", ms);

                // tiny relative bar
                ImGui::TableSetColumnIndex(2);
                TinyBar(rel, 10.0f);
            };

            // CPU block (children colored vs CPU Total)
            Row("CPU Total", cpuTotal, cpuTotal);
            Row("CPU Updates", cpuUpdates, cpuTotal, 12.0f);
            Row("CPU Draw", cpuDraw, cpuTotal, 12.0f);

            // GPU block (self-normalized)
            Row("GPU Total", gpuTotal, gpuTotal);

            ImGui::EndTable();
        }
    }

    inline void SetTextColorTemp(float time, float maxTime)
    {
        const ImVec4 startColor = ImVec4(0.9f, 0.9f, 0.9f, 1.0f); // White
        const ImVec4 endColor = ImVec4(1.0f, 0.3f, 0.3f, 1.0f);   // Red

        time = std::clamp(time / maxTime, 0.0f, 1.0f);

        ImVec4 resultColor(
            startColor.x + time * (endColor.x - startColor.x), // Red
            startColor.y + time * (endColor.y - startColor.y), // Green
            startColor.z + time * (endColor.z - startColor.z), // Blue
            1.0f                                               // Alpha
        );

        ImGui::GetStyle().Colors[ImGuiCol_Text] = resultColor;
    }

    inline void ResetTextColor()
    {
        ImGui::GetStyle().Colors[ImGuiCol_Text] = IsLightThemeActive() ? ImVec4(0.10f, 0.10f, 0.10f, 1.00f) : ThemeTokens::Text;
    }

    inline void SetInitialWindowSizeFraction(float widthFraction, float heightFraction = -1.0f, ImGuiCond cond = ImGuiCond_FirstUseEver)
    {
        const ImGuiViewport *viewport = ImGui::GetMainViewport();
        ImVec2 size = ImVec2(
            viewport->WorkSize.x * widthFraction,
            viewport->WorkSize.y * (heightFraction > 0.0f ? heightFraction : widthFraction));
        ImGui::SetNextWindowSize(size, cond);
    }

    // ---------- drag & drop asset helpers ----------
    inline std::string ExtractDragDropPath(const ImGuiPayload *payload)
    {
        if (!payload || !payload->Data || payload->DataSize <= 0)
            return {};

        const char *raw = static_cast<const char *>(payload->Data);
        const size_t len = strnlen(raw, static_cast<size_t>(payload->DataSize));
        return std::string(raw, len);
    }

    inline std::string PathFilenameUtf8(const std::filesystem::path &path)
    {
        const auto u8name = path.filename().u8string();
        return std::string(reinterpret_cast<const char *>(u8name.data()), u8name.size());
    }

    inline std::string LowercaseExtension(const std::filesystem::path &path)
    {
        const auto u8ext = path.extension().u8string();
        std::string ext(reinterpret_cast<const char *>(u8ext.data()), u8ext.size());
        std::transform(ext.begin(),
                       ext.end(),
                       ext.begin(),
                       [](unsigned char c)
                       {
                           return static_cast<char>(std::tolower(c));
                       });
        return ext;
    }

    inline bool IsSupportedTextureExtension(const std::string &ext)
    {
        return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".tga" || ext == ".bmp" ||
               ext == ".hdr" || ext == ".dds" || ext == ".ktx" || ext == ".ktx2" || ext == ".webp";
    }

    inline const ImGuiPayload *AcceptAssetPathPayload(std::string &outPath)
    {
        const ImGuiPayload *payload =
            ImGui::AcceptDragDropPayload("CONTENT_BROWSER_ITEM", ImGuiDragDropFlags_AcceptPeekOnly);
        if (!payload)
            payload = ImGui::AcceptDragDropPayload("ASSET_PATH", ImGuiDragDropFlags_AcceptPeekOnly);

        if (!payload)
            return nullptr;

        outPath = ExtractDragDropPath(payload);
        return payload;
    }

    inline void DrawDropSlotPreview(bool valid, const std::string &tooltip)
    {
        const ImVec4 toneColor = StatusColor(valid ? StatusTone::Accent : StatusTone::Warning);
        ImDrawList *drawList = ImGui::GetWindowDrawList();
        drawList->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), U32(toneColor), 3.0f, 0, 2.0f);
        TooltipText(tooltip.c_str());
    }
} // namespace pe::ui
