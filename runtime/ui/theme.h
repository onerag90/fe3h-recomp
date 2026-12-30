// The menus' colours (the in-game overlay and the start screen's Settings / Game Files): a dark violet panel in a thin
// gold double frame, text-only tabs with a gold underline, rows on hairlines with a violet, gold-framed selection
// (2026-12 redesign, direction B; before it slate blue with gold). One place, so every page matches. The start
// screen's own page (bars, ribbon) is launcher_skin.h.
#pragma once
#include "imgui.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

// gold: the selected tab's underline, selection borders, the focus bar; bright: a changed value; dim: the outer frame
#define THEME_GOLD ImVec4(0.886f, 0.773f, 0.478f, 1)            // #e2c57a
#define THEME_GOLD_U32 IM_COL32(226, 197, 122, 255)
#define THEME_GOLD_SOFT_U32 IM_COL32(226, 197, 122, 110)
#define THEME_SEL_EDGE_U32 IM_COL32(240, 213, 142, 255)         // #f0d58e, a selected row's border
#define THEME_FRAME_OUTER_U32 IM_COL32(184, 154, 82, 255)       // #b89a52, the windows' outer edge
#define THEME_TRIM_U32 IM_COL32(111, 93, 51, 255)               // #6f5d33, their inner line, panel edges, the tab bar line
#define THEME_GOLD_BRIGHT ImVec4(0.965f, 0.906f, 0.722f, 1)     // #f6e7b8
#define THEME_GOLD_BRIGHT_U32 IM_COL32(246, 231, 184, 255)
#define THEME_GOLD_DIM ImVec4(0.722f, 0.604f, 0.322f, 1)        // #b89a52
// text: warm off-white; heading: a window's title; quiet: section titles, hints, unselected tabs
#define THEME_TEXT ImVec4(0.925f, 0.890f, 0.800f, 1)            // #ece3cc
#define THEME_TEXT_U32 IM_COL32(236, 227, 204, 255)
#define THEME_TEXT_DIM_U32 IM_COL32(217, 207, 181, 255)         // #d9cfb5, a row's value
#define THEME_TEXT_SEL_U32 IM_COL32(255, 248, 226, 255)         // #fff8e2, a selected row's label
#define THEME_HEADING ImVec4(0.957f, 0.914f, 0.800f, 1)         // #f4e9cc
#define THEME_HEADING_U32 IM_COL32(244, 233, 204, 255)
#define THEME_QUIET ImVec4(0.655f, 0.624f, 0.753f, 1)           // #a79fc0
#define THEME_QUIET_U32 IM_COL32(167, 159, 192, 255)
// violet panels, from the window back to the controls on it
#define THEME_WINDOW ImVec4(0.110f, 0.082f, 0.204f, 0.96f)      // #1c1534
#define THEME_CHILD ImVec4(0, 0, 0, 0)                          // (pages and panes sit on the window itself)
#define THEME_POPUP ImVec4(0.110f, 0.082f, 0.204f, 0.98f)
#define THEME_FRAME ImVec4(0.165f, 0.129f, 0.314f, 1)           // #2a2150
#define THEME_HOVER ImVec4(0.227f, 0.180f, 0.424f, 1)           // #3a2e6c
#define THEME_ACTIVE ImVec4(0.271f, 0.212f, 0.494f, 1)          // #45367e
#define THEME_ROW_SEL_U32 IM_COL32(69, 54, 126, 255)            // #45367e, a selected row
#define THEME_ROW_LINE_U32 IM_COL32(184, 154, 82, 71)           // the hairline under a row
#define THEME_DESC_BG ImVec4(0.047f, 0.035f, 0.102f, 0.55f)     // the description pane
#define THEME_DESC_TEXT ImVec4(0.867f, 0.835f, 0.918f, 1)       // #ddd5ea
#define THEME_SEPARATOR ImVec4(0.435f, 0.365f, 0.200f, 1)       // #6f5d33

// The double frame just inside a window's edge (call while drawing into that window): the gold edge, and a darker
// gold line 6 in
static inline void theme_trim(float scale) {
    ImVec2 a = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float o = 0.5f * scale, in = 6 * scale;
    dl->AddRect(ImVec2(a.x + o, a.y + o), ImVec2(a.x + s.x - o, a.y + s.y - o), THEME_FRAME_OUTER_U32, 0, 0, scale);
    dl->AddRect(ImVec2(a.x + in, a.y + in), ImVec2(a.x + s.x - in, a.y + s.y - in), THEME_TRIM_U32, 0, 0, scale);
}

// A key chip ("LB", "A"): a gold-edged pill with the button's name; returns its width. h: its height.
static inline float theme_key_chip(ImDrawList *dl, ImFont *font, float size, ImVec2 at, float h, const char *name) {
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, name);
    float w = ts.x + h * 0.55f;
    if (w < h * 1.3f) w = h * 1.3f;
    dl->AddRect(at, ImVec2(at.x + w, at.y + h), THEME_FRAME_OUTER_U32, h * 0.5f, 0, h > 20 ? 1.5f : 1.0f);
    dl->AddText(font, size, ImVec2(at.x + (w - ts.x) * 0.5f, at.y + (h - ts.y) * 0.5f), IM_COL32(236, 217, 162, 255), name);
    return w;
}

// The serif (EB Garamond) for headings, tabs and row labels, beside the body font (Source Sans 3). Each ImGui context
// (the start screen's, the in-game menu's) builds its own fonts, so each registers its two serifs where it loads them:
// `body` at the body font's own size (pushed for tabs), `big` at twice it (window titles). Shared across files
// (inline, not static: one copy), looked up by the current context; NULL when none is registered (callers fall back
// to the current font).
struct ThemeSerif { ImFont *body, *big; };
inline ThemeSerif &theme_serif_slot(ImGuiContext *c, bool claim) {
    static ImGuiContext *ctx[4];
    static ThemeSerif fonts[4];
    static int next;
    for (int i = 0; i < 4; i++)
        if (ctx[i] == c) return fonts[i];
    static ThemeSerif none;
    if (!claim) return none = ThemeSerif{NULL, NULL};
    int i = next++ % 4;  // (contexts come and go - the start screen's is rebuilt each visit: the oldest slot is reused)
    ctx[i] = c, fonts[i] = ThemeSerif{NULL, NULL};
    return fonts[i];
}
inline void theme_set_serif(ImFont *body, ImFont *big) {
    theme_serif_slot(ImGui::GetCurrentContext(), true) = ThemeSerif{body, big ? big : body};
}
inline ImFont *theme_serif(void) { return theme_serif_slot(ImGui::GetCurrentContext(), false).body; }
inline ImFont *theme_serif_big(void) { return theme_serif_slot(ImGui::GetCurrentContext(), false).big; }
// EB Garamond's size for text that should sit beside the body font (Source Sans 3) at the body size fs: the mockups'
// 21 px Garamond rows over 17 px Source Sans text, in ImGui's line-height pixels
#define THEME_SERIF_ROW 0.93f

// A pop-up's or page's heading: cream text, a gold rule fading out under it, a little space
static inline void theme_heading(const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (ImFont *serif = theme_serif()) {  // (in the serif at 1.3x the body size, when the context has one)
        float fs = ImGui::GetFontSize() * 1.3f, w = ImGui::GetContentRegionAvail().x;
        ImVec2 at = ImGui::GetCursorScreenPos(), ts = serif->CalcTextSizeA(fs, FLT_MAX, w, buf);
        ImGui::GetWindowDrawList()->AddText(serif, fs, at, THEME_HEADING_U32, buf, NULL, w);
        ImGui::Dummy(ImVec2(ts.x, ts.y));
    } else
        ImGui::TextColored(THEME_HEADING, "%s", buf);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetFontSize() * 0.05f;
    if (h < 1) h = 1;
    ImGui::GetWindowDrawList()->AddRectFilledMultiColor(ImVec2(p.x, p.y + 2), ImVec2(p.x + w, p.y + 2 + h), THEME_GOLD_U32,
                                                        IM_COL32(226, 197, 122, 0), IM_COL32(226, 197, 122, 0), THEME_GOLD_U32);
    ImGui::Dummy(ImVec2(0, h + ImGui::GetFontSize() * 0.4f));
}

// A panel drawn straight into a draw list (the progress overlays): the window's violet in the double frame
static inline void theme_panel(ImDrawList *dl, ImVec2 a, ImVec2 b, float scale) {
    dl->AddRectFilled(a, b, IM_COL32(28, 21, 52, 250));
    float o = 0.5f * scale, in = 6 * scale;
    dl->AddRect(ImVec2(a.x + o, a.y + o), ImVec2(b.x - o, b.y - o), THEME_FRAME_OUTER_U32, 0, 0, scale);
    dl->AddRect(ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), THEME_TRIM_U32, 0, 0, scale);
}

// The menus' colours on an ImGui style (the in-game menu's style_init, and the start screen's own style for its
// pop-ups and pages): violet frames and buttons with a darker gold edge, gold for focus and checks
static inline void theme_colors(ImGuiStyle &s) {
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = THEME_WINDOW;
    c[ImGuiCol_ChildBg] = THEME_CHILD;
    c[ImGuiCol_PopupBg] = THEME_POPUP;
    c[ImGuiCol_Text] = THEME_TEXT;
    c[ImGuiCol_TextDisabled] = THEME_QUIET;
    c[ImGuiCol_Border] = THEME_SEPARATOR;
    c[ImGuiCol_FrameBg] = THEME_FRAME;
    c[ImGuiCol_FrameBgHovered] = THEME_HOVER;
    c[ImGuiCol_FrameBgActive] = THEME_ACTIVE;
    c[ImGuiCol_Button] = THEME_FRAME;
    c[ImGuiCol_ButtonHovered] = THEME_HOVER;
    c[ImGuiCol_ButtonActive] = THEME_ACTIVE;
    c[ImGuiCol_Header] = THEME_HOVER;
    c[ImGuiCol_HeaderHovered] = THEME_ACTIVE;
    c[ImGuiCol_HeaderActive] = THEME_ACTIVE;
    // text-only tabs: the selected one has a gold underline (menu.mm tabs_body), the others quiet text
    c[ImGuiCol_Tab] = c[ImGuiCol_TabSelected] = c[ImGuiCol_TabDimmed] = c[ImGuiCol_TabDimmedSelected] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabHovered] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_CheckMark] = THEME_GOLD;
    c[ImGuiCol_SliderGrab] = THEME_GOLD_DIM;
    c[ImGuiCol_SliderGrabActive] = THEME_GOLD;
    c[ImGuiCol_NavCursor] = THEME_GOLD;
    c[ImGuiCol_Separator] = THEME_SEPARATOR;
    c[ImGuiCol_PlotHistogram] = THEME_GOLD;  // (progress bars)
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.02f, 0.01f, 0.05f, 0.55f);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    // tables (Controls' bindings) and scrollbars in the panel's violet, not ImGui's grey
    c[ImGuiCol_TableHeaderBg] = THEME_FRAME;
    c[ImGuiCol_TableBorderStrong] = THEME_SEPARATOR;
    c[ImGuiCol_TableBorderLight] = ImVec4(0.435f, 0.365f, 0.200f, 0.45f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = THEME_HOVER;
    c[ImGuiCol_ScrollbarGrabHovered] = THEME_ACTIVE;
    c[ImGuiCol_ScrollbarGrabActive] = THEME_GOLD_DIM;
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}


// How dark the menus' fonts are drawn (ImFontConfig::RasterizerMultiply): ImGui's rasterizer draws glyphs thinner
// and lighter than a browser does (the mockups), 1.3 brings them close. LARECOMP_FONT_WEIGHT=<0.8..2.5> to try others.
inline float theme_font_weight(void) {
    static float w = 0;
    if (w == 0) {
        const char *e = getenv("LARECOMP_FONT_WEIGHT");
        float v = e ? (float)atof(e) : 1.3f;
        w = v < 0.8f ? 0.8f : v > 2.5f ? 2.5f : v;
    }
    return w;
}
