// The start screen's look (2026-12 redesign, direction A): parchment menu bars, a lavender selection with a violet
// glow and a small four-point star, a ribbon for the status line, the update notice as a violet chip. Everything is
// drawn here; nothing of the game's. Sizes are in the 1280x720 layout's units, times s (the window height / 720).
// Kept apart from launcher.mm so the skin and the launcher's logic change (and rebase) separately.
#pragma once
#include "imgui.h"
#include <math.h>
#include <stdio.h>

#define SKIN_PARCHMENT IM_COL32(239, 230, 210, 255)        // a bar
#define SKIN_PARCHMENT_DIM IM_COL32(239, 230, 210, 140)    // a bar that can't be used now
#define SKIN_PARCHMENT_EDGE IM_COL32(201, 185, 143, 255)   // its thin edge
#define SKIN_INK IM_COL32(58, 48, 70, 255)                 // text on parchment
#define SKIN_INK_DIM IM_COL32(58, 48, 70, 120)
#define SKIN_INK_QUIET IM_COL32(107, 93, 75, 255)          // a note after a label ("experimental")
#define SKIN_SEL IM_COL32(231, 220, 255, 255)              // the selected bar
#define SKIN_SEL_INK IM_COL32(42, 31, 82, 255)
#define SKIN_SEL_QUIET IM_COL32(91, 77, 138, 255)
#define SKIN_VIOLET IM_COL32(123, 92, 240, 255)            // the selection's ring, the ribbon's stars
#define SKIN_VIOLET_DEEP IM_COL32(106, 79, 216, 255)       // the selected bar's star
#define SKIN_RIBBON_END IM_COL32(92, 75, 158, 255)         // the ribbon's notched ends
#define SKIN_RIBBON_LINE IM_COL32(183, 165, 238, 255)      // its top and bottom lines
#define SKIN_WARN_INK IM_COL32(138, 75, 12, 255)           // a warning on parchment (5:1)
#define SKIN_WARN_STAR IM_COL32(184, 115, 31, 255)
#define SKIN_CHIP IM_COL32(43, 32, 80, 255)                // the update notice
#define SKIN_CHIP_EDGE IM_COL32(139, 116, 232, 255)
#define SKIN_CHIP_TEXT IM_COL32(239, 230, 255, 255)
#define SKIN_GOLD_STAR IM_COL32(227, 199, 126, 255)
#define SKIN_VERSION IM_COL32(169, 189, 182, 255)

// A four-point star of radius r (tip to centre; the waist at 0.28 r): four kites, each convex, so the fill stays
// antialiased (one concave polygon through AddConvexPolyFilled would fill wrong)
static inline void skin_star(ImDrawList *dl, ImVec2 c, float r, ImU32 col) {
    if (r <= 0) return;
    const float w = r * 0.283f * 0.7071f;  // the waist points sit on the diagonals
    ImVec2 tip[4] = {ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y)};
    ImVec2 in[4] = {ImVec2(c.x + w, c.y - w), ImVec2(c.x + w, c.y + w), ImVec2(c.x - w, c.y + w), ImVec2(c.x - w, c.y - w)};
    for (int i = 0; i < 4; i++) {
        ImVec2 k[4] = {c, in[(i + 3) % 4], tip[i], in[i]};
        dl->AddConvexPolyFilled(k, 4, col);
    }
}

// The selected bar's glow: violet, fading out over ~18 units
static inline void skin_glow(ImDrawList *dl, ImVec2 a, ImVec2 b, float r, float s) {
    for (int i = 6; i >= 1; i--) {
        float g = i * 3 * s;
        int al = (int)(34 * (7 - i) / 6.0f);
        dl->AddRectFilled(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), IM_COL32(123, 92, 240, al), r + g);
    }
}

// One start-screen bar (380 x 50, 10 below it): parchment, or lavender with a violet ring, glow and a twinkling
// star when selected. note: a quieter word after the label. font: the serif. *hot: selected or under the mouse.
// Reachable with the d-pad / arrow keys (EnableNav: an InvisibleButton isn't otherwise - ImGui 1.91).
static inline bool skin_bar(ImFont *font, const char *id, const char *label, const char *note, bool enabled, float s,
                            bool *hot_out = NULL) {
    ImVec2 at = ImGui::GetCursorScreenPos(), sz(380 * s, 50 * s), b(at.x + sz.x, at.y + sz.y);
    ImGui::BeginDisabled(!enabled);
    ImGui::PushID(id);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the bar itself shows the selection)
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 10 * s));
    bool clicked = ImGui::InvisibleButton("##bar", sz, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    bool hot = ImGui::IsItemFocused() || ImGui::IsItemHovered();
    ImGui::PopID();
    if (hot_out) *hot_out = hot;
    bool sel = hot && enabled;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float r = 3 * s;
    if (sel) {
        skin_glow(dl, at, b, r, s);
        dl->AddRectFilled(at, b, SKIN_SEL, r);
        dl->AddRect(ImVec2(at.x - s, at.y - s), ImVec2(b.x + s, b.y + s), SKIN_VIOLET, r + s, 0, 2 * s);
    } else {
        dl->AddRectFilled(at, b, enabled ? SKIN_PARCHMENT : SKIN_PARCHMENT_DIM, r);
        if (enabled) dl->AddRect(ImVec2(at.x + 0.5f * s, at.y + 0.5f * s), ImVec2(b.x - 0.5f * s, b.y - 0.5f * s),
                                 SKIN_PARCHMENT_EDGE, r, 0, s);
    }
    float x = at.x + 52 * s, room = b.x - 22 * s - x;  // (22 padding, the 16 star slot, 14 gap)
    float fs = 24 * s, ns = 18 * s;
    float lw = font->CalcTextSizeA(fs, FLT_MAX, 0, label).x;
    float nw = note ? 8 * s + font->CalcTextSizeA(ns, FLT_MAX, 0, note).x : 0;
    if (lw + nw > room) { float k = room / (lw + nw); fs *= k, ns *= k, lw *= k, nw *= k; }  // (too long: smaller)
    float th = font->CalcTextSizeA(fs, FLT_MAX, 0, "A").y, ty = at.y + (sz.y - th) * 0.5f;
    ImU32 ink = !enabled ? SKIN_INK_DIM : sel ? SKIN_SEL_INK : SKIN_INK;
    dl->AddText(font, fs, ImVec2(x, ty), ink, label);
    if (sel) dl->AddText(font, fs, ImVec2(x + 0.6f * s, ty), ink, label);  // (faux medium weight)
    if (note)
        dl->AddText(font, ns, ImVec2(x + lw + 8 * s, ty + (fs - ns) * 0.78f),
                    !enabled ? SKIN_INK_DIM : sel ? SKIN_SEL_QUIET : SKIN_INK_QUIET, note);
    if (sel) {  // the star, and now and then a twinkle (PLAY's sparkle before the redesign)
        float t = (float)ImGui::GetTime(), ph = fmodf(t, 3.6f), k = ph < 0.9f ? sinf(ph / 0.9f * 3.14159265f) : 0;
        ImVec2 c(at.x + 30 * s, at.y + sz.y * 0.5f);
        if (k > 0) dl->AddCircleFilled(c, 11 * s * k, IM_COL32(123, 92, 240, (int)(70 * k)));
        skin_star(dl, c, 8 * s * (1 + 0.3f * k), SKIN_VIOLET_DEEP);
    }
    ImGui::EndDisabled();
    return clicked;
}

// The status ribbon along the bottom (60 in from each side, 34 up, 44 tall): parchment between two violet ends with
// a notch, a star either side of the text. Returns true while the mouse is over it (for a tooltip); not a nav target.
static inline bool skin_ribbon(ImDrawList *dl, ImFont *font, ImVec2 o, ImVec2 ds, float s, const char *text, bool warn) {
    float x0 = o.x + 60 * s, x1 = o.x + ds.x - 60 * s, y0 = o.y + ds.y - 78 * s, y1 = o.y + ds.y - 34 * s;
    float e = 26 * s, ym = (y0 + y1) * 0.5f;
    {  // the ends, each as two convex quads (the notch makes each end concave)
        ImVec2 l1[4] = {ImVec2(x0, y0), ImVec2(x0 + e, y0), ImVec2(x0 + e, ym), ImVec2(x0 + e * 0.4f, ym)};
        ImVec2 l2[4] = {ImVec2(x0 + e * 0.4f, ym), ImVec2(x0 + e, ym), ImVec2(x0 + e, y1), ImVec2(x0, y1)};
        ImVec2 r1[4] = {ImVec2(x1 - e, y0), ImVec2(x1, y0), ImVec2(x1 - e * 0.4f, ym), ImVec2(x1 - e, ym)};
        ImVec2 r2[4] = {ImVec2(x1 - e, ym), ImVec2(x1 - e * 0.4f, ym), ImVec2(x1, y1), ImVec2(x1 - e, y1)};
        ImVec2 *q[4] = {l1, l2, r1, r2};
        for (int i = 0; i < 4; i++) dl->AddConvexPolyFilled(q[i], 4, SKIN_RIBBON_END);
    }
    ImVec2 a(x0 + e, y0), b(x1 - e, y1);
    dl->AddRectFilled(a, b, SKIN_PARCHMENT);
    dl->AddRectFilled(a, ImVec2(b.x, a.y + 2 * s), SKIN_RIBBON_LINE);
    dl->AddRectFilled(ImVec2(a.x, b.y - 2 * s), b, SKIN_RIBBON_LINE);
    float fs = 20 * s, room = b.x - a.x - 2 * (32 * s + 16 * s);  // (stars and gaps either side)
    float tw = font->CalcTextSizeA(fs, FLT_MAX, 0, text).x;
    if (tw > room) fs *= room / tw, tw = room;
    float th = font->CalcTextSizeA(fs, FLT_MAX, 0, "A").y, tx = (a.x + b.x - tw) * 0.5f;
    dl->AddText(font, fs, ImVec2(tx, ym - th * 0.5f), warn ? SKIN_WARN_INK : SKIN_INK, text);
    ImU32 sc = warn ? SKIN_WARN_STAR : SKIN_VIOLET;
    skin_star(dl, ImVec2(tx - 22 * s, ym), 6 * s, sc);
    skin_star(dl, ImVec2(tx + tw + 22 * s, ym), 6 * s, sc);
    return ImGui::IsMouseHoveringRect(ImVec2(x0, y0), ImVec2(x1, y1));
}

// The update notice (upper right, 40 in, 36 down): a violet chip, a gold star, "<version> is out", then the action in
// gold. Clickable with the mouse, as the old link was. Returns true when clicked.
static inline bool skin_update_chip(ImDrawList *dl, ImFont *font, ImVec2 o, ImVec2 ds, float s, const char *version,
                                    const char *action) {
    float fs = 15 * s, pad_x = 14 * s, pad_y = 8 * s, gap = 12 * s, star = 12 * s;
    char what[64];
    snprintf(what, sizeof what, "%s is out", version);
    float ww = font->CalcTextSizeA(fs, FLT_MAX, 0, what).x, aw = font->CalcTextSizeA(fs, FLT_MAX, 0, action).x;
    float th = font->CalcTextSizeA(fs, FLT_MAX, 0, "A").y;
    float w = pad_x * 2 + star + gap + ww + gap + aw, h = pad_y * 2 + th;
    ImVec2 b(o.x + ds.x - 40 * s, o.y + 36 * s + h), a(b.x - w, b.y - h);
    ImGui::SetCursorScreenPos(a);
    bool click = ImGui::InvisibleButton("##update_chip", ImVec2(w, h));  // (no EnableNav: mouse only, as before)
    bool hover = ImGui::IsItemHovered();
    dl->AddRectFilled(a, b, SKIN_CHIP, 3 * s);
    dl->AddRect(a, b, hover ? SKIN_GOLD_STAR : SKIN_CHIP_EDGE, 3 * s, 0, s);
    float x = a.x + pad_x, ym = (a.y + b.y) * 0.5f;
    skin_star(dl, ImVec2(x + star * 0.5f, ym), star * 0.5f, SKIN_GOLD_STAR);
    x += star + gap;
    dl->AddText(font, fs, ImVec2(x, ym - th * 0.5f), SKIN_CHIP_TEXT, what);
    x += ww + gap;
    dl->AddText(font, fs, ImVec2(x, ym - th * 0.5f), SKIN_GOLD_STAR, action);
    dl->AddText(font, fs, ImVec2(x + 0.6f * s, ym - th * 0.5f), SKIN_GOLD_STAR, action);  // (faux bold)
    if (hover) {
        dl->AddLine(ImVec2(x, ym + th * 0.45f), ImVec2(x + aw, ym + th * 0.45f), SKIN_GOLD_STAR, s);
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }
    return click;
}
