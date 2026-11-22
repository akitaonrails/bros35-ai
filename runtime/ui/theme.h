// The recomp's own UI colors - start screen (launcher.mm), in-game menu (menu.mm, option_rows.mm, controls_ui.mm):
// Super Mario Bros.' own. Coin gold marks what's selected, Mario's red the headings, on the deep blue of an
// underground course; boxes are rounded and outlined like the game's blocks.
#pragma once
#include "imgui.h"

namespace theme {
static const ImVec4 accent(1.00f, 0.80f, 0.16f, 1);       // coin gold: selection, focus, progress
static const ImVec4 accent_dim(0.78f, 0.56f, 0.08f, 1);
static const ImVec4 heading(1.00f, 0.38f, 0.30f, 1);      // Mario red: titles, section headings
static const ImVec4 text(1.00f, 1.00f, 1.00f, 1);
static const ImVec4 text_dim(0.72f, 0.77f, 0.90f, 1);
static const ImVec4 panel(0.04f, 0.06f, 0.16f, 0.985f);   // windows
static const ImVec4 panel_inner(0.07f, 0.09f, 0.21f, 0.90f);
static const ImVec4 frame(0.12f, 0.16f, 0.36f, 1);        // buttons, fields, tabs
static const ImVec4 frame_hot(0.19f, 0.26f, 0.54f, 1);
static const ImVec4 frame_on(0.26f, 0.36f, 0.70f, 1);
static const ImVec4 line(0.30f, 0.36f, 0.62f, 1);         // separators
static const ImVec4 good(0.42f, 0.88f, 0.36f, 1);         // "ready", done (pipe green)
static const ImVec4 bad(1.00f, 0.42f, 0.36f, 1);          // failures
static const ImVec4 warn(1.00f, 0.78f, 0.30f, 1);

inline ImU32 u32(const ImVec4 &c, float alpha = -1) {
    return ImGui::ColorConvertFloat4ToU32(ImVec4(c.x, c.y, c.z, alpha < 0 ? c.w : alpha));
}

// The in-game menu (menu.mm, option_rows.mm, controls_ui.mm): gold-rimmed rounded boxes over a deep blue panel with a
// faint dot grid; buttons brick red, the selected one bright with a light outline; text white.
static const ImVec4 mp_line(1.00f, 0.78f, 0.16f, 1);        // frames
static const ImVec4 mp_bright(1.00f, 0.96f, 0.62f, 1);      // the selected button's outline, the title
static const ImVec4 mp_fill(0.50f, 0.10f, 0.07f, 0.85f);    // a button
static const ImVec4 mp_fill_hot(0.84f, 0.17f, 0.11f, 0.95f);
static const ImVec4 mp_bg(0.03f, 0.04f, 0.12f, 0.985f);     // panels
static const ImVec4 mp_text(1.00f, 0.99f, 0.95f, 1);
static const ImVec4 mp_text_dim(1.00f, 0.80f, 0.42f, 1);    // section headings, hints

// A rounded box (r: how round the corners are)
inline void box_path(ImDrawList *dl, ImVec2 a, ImVec2 b, float r) {
    float m = (b.x - a.x < b.y - a.y ? b.x - a.x : b.y - a.y) * 0.5f;
    dl->PathRect(a, b, r < m ? r : m);
}
inline void box_fill(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, ImU32 col) {
    box_path(dl, a, b, r);
    dl->PathFillConvex(col);
}
inline void box_line(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, ImU32 col, float thick) {
    box_path(dl, a, b, r);
    dl->PathStroke(col, ImDrawFlags_Closed, thick);
}
// the outline with a glow: wider, fainter copies of it around (k: the UI's scale)
inline void box_glow(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, const ImVec4 &c, float thick, float k,
                     float strength = 1) {
    for (int i = 3; i >= 1; i--) {
        float g = i * 1.6f * k;
        box_line(dl, ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), r + g, u32(c, 0.07f * strength),
                 thick + i * 1.5f * k);
    }
    box_line(dl, a, b, r, u32(c), thick);
}
// the panels' backdrop: small dots in a grid
inline void dot_grid(ImDrawList *dl, ImVec2 a, ImVec2 b, float step, ImU32 col) {
    float r = step * 0.07f > 0.6f ? step * 0.07f : 0.6f;
    for (float y = a.y + step * 0.5f; y < b.y; y += step)
        for (float x = a.x + step * 0.5f; x < b.x; x += step) dl->AddRectFilled(ImVec2(x - r, y - r), ImVec2(x + r, y + r), col);
}
// a check box (s: its side): a rounded box, filled and ticked when on; lit: selected; off: grayed out
inline void check_box(ImDrawList *dl, ImVec2 c, float s, bool on, bool lit, bool off, float k) {
    ImVec2 a(c.x - s * 0.5f, c.y - s * 0.5f), b(c.x + s * 0.5f, c.y + s * 0.5f);
    float r = s * 0.22f;
    box_fill(dl, a, b, r, IM_COL32(0, 0, 0, 150));
    ImVec4 edge = off ? ImVec4(0.42f, 0.42f, 0.50f, 1) : lit ? mp_bright : mp_line;
    box_line(dl, a, b, r, u32(edge), (lit ? 2.2f : 1.6f) * k);
    if (!on) return;
    float in = s * 0.17f;
    box_fill(dl, ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), r * 0.6f,
             off ? IM_COL32(90, 90, 110, 255) : u32(lit ? mp_bright : mp_line));
    ImVec2 t[3] = {ImVec2(c.x - s * 0.22f, c.y + s * 0.01f), ImVec2(c.x - s * 0.05f, c.y + s * 0.17f),
                   ImVec2(c.x + s * 0.24f, c.y - s * 0.18f)};
    dl->AddPolyline(t, 3, IM_COL32(40, 20, 0, 255), ImDrawFlags_None, 2.6f * k);
}

// ImGui's colors in this palette (the in-game menu's style, the start screen's buttons and popups)
inline void apply(ImGuiStyle &s) {
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = panel;
    c[ImGuiCol_ChildBg] = panel_inner;
    c[ImGuiCol_PopupBg] = ImVec4(panel.x, panel.y, panel.z, 0.98f);
    c[ImGuiCol_Text] = text;
    c[ImGuiCol_TextDisabled] = text_dim;
    c[ImGuiCol_FrameBg] = frame;
    c[ImGuiCol_FrameBgHovered] = frame_hot;
    c[ImGuiCol_FrameBgActive] = frame_on;
    c[ImGuiCol_Button] = frame;
    c[ImGuiCol_ButtonHovered] = frame_hot;
    c[ImGuiCol_ButtonActive] = frame_on;
    c[ImGuiCol_Header] = frame_hot;
    c[ImGuiCol_HeaderHovered] = frame_on;
    c[ImGuiCol_HeaderActive] = frame_on;
    c[ImGuiCol_Tab] = frame;
    c[ImGuiCol_TabHovered] = frame_hot;
    c[ImGuiCol_TabSelected] = frame_on;
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent_dim;
    c[ImGuiCol_SliderGrabActive] = accent;
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_Separator] = line;
    c[ImGuiCol_Border] = ImVec4(line.x, line.y, line.z, 0.6f);
    c[ImGuiCol_TableHeaderBg] = frame;
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0.02f, 0.08f, 0.62f);  // (ImGui's own: a light gray veil)
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}
}  // namespace theme
