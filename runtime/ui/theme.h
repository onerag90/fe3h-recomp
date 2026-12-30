// The menus' colours (the in-game overlay and the start screen's Settings / Game Files): a dark violet panel in a thin
// gold double frame, text-only tabs with a gold underline, rows on hairlines with a violet, gold-framed selection
// (2026-12 redesign, direction B; before it slate blue with gold). One place, so every page matches. The start
// screen's own page (bars, ribbon) is launcher_skin.h.
#pragma once
#include "imgui.h"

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
