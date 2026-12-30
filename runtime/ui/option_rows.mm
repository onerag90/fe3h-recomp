// Two-pane settings pages (see option_rows.h): rows on the left, the selected / hovered row's description on the right.
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner, NavCursorVisible)

#include "option_rows.h"
#include "osk.h"
#include "theme.h"

static float g_scale = 1;
static float g_pane_height;
static std::string g_desc_hover, g_desc_focus, g_desc_shown;  // this frame's hovered / selected row, and the last shown
static std::string g_desc_first;  // the page's first row (shown until a row is selected or hovered)
static std::string g_title_hover, g_title_focus, g_title_shown, g_title_first;  // the same rows' labels (the pane's title)

static const ImU32 kGold = THEME_GOLD_U32;
static bool g_next_disabled;
void opt_disable_next(void) { g_next_disabled = true; }
static int g_indent;
static bool g_focus_req, g_take_first;  // (opt_focus_first: requested / this page's first row takes it)
void opt_focus_first(bool on) { g_focus_req = on; }
static bool g_held;  // the last row's left / right has been held a while (steppers go faster)
void opt_indent(int step) { g_indent = g_indent + step < 0 ? 0 : g_indent + step; }

void opt_begin(const char *id, float scale, float reserve_below) {
    g_scale = scale;
    g_take_first = g_focus_req;
    g_focus_req = false;
    if (g_take_first) ImGui::NavMoveRequestCancel();  // (this frame's Down goes to the first row instead)
    g_indent = 0;
    g_desc_hover.clear(), g_desc_focus.clear(), g_title_hover.clear(), g_title_focus.clear();
    ImVec2 avail = ImGui::GetContentRegionAvail();
    g_pane_height = fmaxf(1, avail.y - reserve_below);
    ImGui::PushID(id);
    ImGui::BeginChild("##rows", ImVec2(avail.x * 0.56f, g_pane_height), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0));  // (rows on hairlines)
    g_desc_first.clear(), g_title_first.clear();
}

void opt_section(const char *title) {
    std::string t = title;
    for (char &c : t) c = (char)toupper((unsigned char)c);
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1) ImGui::Dummy(ImVec2(0, 14 * g_scale));
    ImGui::TextColored(THEME_QUIET, "%s", t.c_str());
    ImGui::Dummy(ImVec2(0, 4 * g_scale));
}

// One row: draws it, handles A / click and left / right while selected. Returns 2 (A / click), -1 / +1 (left / right) or 0.
// arrows: ‹ value › (a choice of several, or a stepper): left / right step it, and the arrows click too; shown on
// the selected row only. upper: kept for the callers; labels show as written since the redesign (sentence case).
static int row(const char *label, const std::string &value, bool changed, const char *desc, bool upper = true,
               bool arrows = false, float choice_width = 0) {
    ImGui::PushID(label);
    if (g_indent) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + g_indent * 28 * g_scale);  // (an option of the row above)
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize();
    float pad = 16 * g_scale, aw = fs * 0.42f, gap = fs * 0.55f;
    (void)upper;
    std::string t = label;
    // the label and value in the serif (theme.h), a little smaller than the body text; the row's height stays the
    // body font's. lf / ls: their font and size; tw(): their width.
    ImFont *lf = theme_serif() ? theme_serif() : ImGui::GetFont();
    float ls = theme_serif() ? fs * THEME_SERIF_ROW : fs;
    auto tw = [&](const char *x) { return lf->CalcTextSizeA(ls, FLT_MAX, 0, x).x; };
    bool stacked = choice_width > 0 && 2 * pad + tw(t.c_str()) + gap + 2 * (aw + gap) + choice_width > w;
    float h = fs * (stacked ? 3.1f : 1.9f);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the row's own border shows the selection)
    bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    if (g_take_first) {  // (opt_focus_first)
        g_take_first = false;
        ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        ImGui::SetScrollHereY(0);
    }
    bool off = g_next_disabled;  // (greyed out: still selectable, so its description shows, but it can't change)
    g_next_disabled = false;
    bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    int step = clicked && !off ? 2 : 0;
    g_held = false;
    if (foc && !off) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft) ||
            ImGui::IsKeyPressed(ImGuiKey_LeftArrow))
            step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight) ||
            ImGui::IsKeyPressed(ImGuiKey_RightArrow))
            step = 1;
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            if (ImGui::GetKeyData(k)->DownDuration > 1.0f) g_held = true;
        // left / right belong to the row (navigation would otherwise try to move sideways)
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(k, ImGui::GetItemID());
    }
    if (foc) g_desc_focus = desc ? desc : "", g_title_focus = label;
    if (hov) g_desc_hover = desc ? desc : "", g_title_hover = label;
    if (g_desc_first.empty() && desc) g_desc_first = desc, g_title_first = label;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    bool sel = hov || foc;
    ImVec2 q(p.x + w, p.y + h);
    if (sel) {  // violet, a gold edge and a soft gold glow
        for (int i = 4; i >= 1; i--) {
            float g = i * 3 * g_scale;
            dl->AddRectFilled(ImVec2(p.x - g, p.y - g), ImVec2(q.x + g, q.y + g),
                              IM_COL32(240, 213, 142, off ? 4 : (int)(9 * (5 - i))), g);
        }
        dl->AddRectFilled(p, q, THEME_ROW_SEL_U32, 2 * g_scale);
        dl->AddRect(p, q, off ? THEME_GOLD_SOFT_U32 : THEME_SEL_EDGE_U32, 2 * g_scale, 0, g_scale > 1 ? g_scale : 1);
    } else {
        dl->AddLine(ImVec2(p.x, q.y - 0.5f), ImVec2(q.x, q.y - 0.5f), THEME_ROW_LINE_U32, 1.0f);  // (the hairline)
    }
    float ty = p.y + fs * 0.45f, tyl = ty + (fs - ls) * 0.5f;  // (tyl: the serif centred on the body text's line)
    ImU32 label_col = off ? IM_COL32(118, 112, 128, 255) : sel ? THEME_TEXT_SEL_U32 : THEME_TEXT_U32;  // (greyed: dim)
    dl->AddText(lf, ls, ImVec2(p.x + pad, tyl), label_col, t.c_str());
    if (stacked) ty += fs * 1.2f, tyl += fs * 1.2f;
    float right = p.x + w - pad;  // (the value's right edge)
    if (arrows && !value.empty() && sel) {  // ‹ value ›, drawn (the fonts have no arrow glyphs); a click on one steps
        float cy = ty + fs * 0.52f;
        float rx = right - aw, lx = rx - gap - tw(value.c_str()) - gap - aw;
        ImU32 ac = off ? IM_COL32(118, 112, 128, 255) : THEME_SEL_EDGE_U32;
        float th = fs > 24 ? 2.0f * fs / 24 : 2.0f;  // (chevrons, as the mockup's ‹ ›)
        dl->AddLine(ImVec2(lx + aw * 0.8f, cy - aw * 0.75f), ImVec2(lx + aw * 0.1f, cy), ac, th);
        dl->AddLine(ImVec2(lx + aw * 0.1f, cy), ImVec2(lx + aw * 0.8f, cy + aw * 0.75f), ac, th);
        dl->AddLine(ImVec2(rx + aw * 0.2f, cy - aw * 0.75f), ImVec2(rx + aw * 0.9f, cy), ac, th);
        dl->AddLine(ImVec2(rx + aw * 0.9f, cy), ImVec2(rx + aw * 0.2f, cy + aw * 0.75f), ac, th);
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        if (clicked && !off && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
            (!stacked || (mouse.y >= ty && mouse.y <= ty + fs))) {
            float mx = mouse.x, hit = gap;
            if (mx >= lx - hit && mx <= lx + aw + hit) step = -1;
            else if (mx >= rx - hit && mx <= rx + aw + hit) step = 1;
        }
        right = rx - gap;
    }
    if (!value.empty()) {
        float vw = tw(value.c_str()), vx = right - vw;
        dl->AddText(lf, ls, ImVec2(vx, tyl), off ? IM_COL32(118, 112, 128, 255) : changed ? THEME_GOLD_BRIGHT_U32
                                                                       : sel ? THEME_TEXT_SEL_U32 : THEME_TEXT_DIM_U32,
                    value.c_str());
    }
    ImGui::PopID();
    return step;
}

bool opt_toggle(const char *label, bool *v, bool def, const char *desc) {
    if (!row(label, *v ? "On" : "Off", *v != def, desc)) return false;  // (any step flips it)
    *v = !*v;
    return true;
}

bool opt_choice(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool wrap,
                bool fit) {
    int cur = *v >= 0 && *v < n ? *v : 0;
    float choice_width = 0;
    if (fit)
        for (int i = 0; i < n; ++i)  // (in the font row() draws the value in)
            choice_width = ImMax(choice_width, theme_serif() ? theme_serif()->CalcTextSizeA(ImGui::GetFontSize() * THEME_SERIF_ROW,
                                                                                            FLT_MAX, 0, names[i]).x
                                                             : ImGui::CalcTextSize(names[i]).x);
    int step = row(label, names[cur], cur != def, desc, true, true, choice_width);
    if (!step) return false;
    int nv = cur + (step == 2 ? 1 : step);
    nv = wrap ? (nv + n) % n : nv < 0 ? 0 : nv >= n ? n - 1 : nv;
    if (nv == cur) return false;
    *v = nv;
    return true;
}

bool opt_slider(const char *label, float *v, float lo, float hi, float step, float def, const char *fmt, const char *desc) {
    char buf[32];
    snprintf(buf, sizeof buf, fmt, *v);
    int s = row(label, buf, fabsf(*v - def) > step * 0.01f, desc, true, true);
    if (!s) return false;
    float eps = step * 0.01f, n = roundf(*v / step) * step + (s == 2 ? step : s * step);
    if (s == 2 && n > hi + eps) n = lo;  // (A / click past the top wraps to the bottom; left / right stop at the ends)
    *v = n < lo ? lo : n > hi ? hi : n;
    return true;
}

bool opt_int(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc,
             const char *lo_name) {
    char buf[48];
    if (lo_name && *v == lo) snprintf(buf, sizeof buf, "%s", lo_name);
    else snprintf(buf, sizeof buf, fmt, *v);
    int s = row(label, buf, *v != def, desc, true, true);
    if (!s) return false;
    int d = s == 2 ? step : s * step * (g_held && hi - lo > 40 * step ? 10 : 1);
    int n = *v + d;
    if (s == 2 && n > hi) n = lo;  // (A / click past the top wraps; left / right stop at the ends)
    n = n < lo ? lo : n > hi ? hi : n;
    if (n == *v) return false;
    *v = n;
    return true;
}

bool opt_button(const char *label, const char *desc) { return row(label, "", false, desc) == 2; }

bool opt_radio(const char *label, bool selected, const char *desc) {
    bool off = g_next_disabled;
    bool chosen = row(label, "", false, desc) == 2;
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float r = ImGui::GetFontSize() * 0.32f, cx = b.x - 16 * g_scale - r, cy = (a.y + b.y) * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 col = off ? IM_COL32(118, 112, 128, 255) : selected ? kGold : THEME_TEXT_DIM_U32;
    dl->AddCircle(ImVec2(cx, cy), r, col, 0, 2.0f);
    if (selected) dl->AddCircleFilled(ImVec2(cx, cy), r * 0.55f, col);
    return chosen && !selected;
}

bool opt_action(const char *label, const char *value, const char *desc, bool upper) {
    return row(label, value ? value : "", false, desc, upper) == 2;
}

static ImGuiID g_text_editing;  // the text row turned into a field (one at a time)
bool opt_text_editing(const char *label) { return g_text_editing && g_text_editing == ImGui::GetID(label); }

bool opt_text(const char *label, char *buf, size_t cap, const char *hint, const char *desc) {
    ImGuiID &editing = g_text_editing;
    static int focus;        // frames left to give it the keyboard focus
    ImGuiID id = ImGui::GetID(label);
    if (editing != id) {
        if (row(label, buf[0] ? buf : (hint ? hint : ""), false, desc) == 2) editing = id, focus = 2;
        return false;
    }
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-1);
    if (focus > 0) ImGui::SetKeyboardFocusHere(), focus--;
    bool done = ui_input_text("##text", buf, cap, ImGuiInputTextFlags_EnterReturnsTrue, hint, label);
    if (ImGui::IsItemFocused()) g_desc_focus = desc ? desc : "", g_title_focus = label;
    if (done || ui_input_text_cancelled() || (focus == 0 && !ImGui::IsItemActive() && !osk_is_open())) editing = 0;
    ImGui::PopID();
    return done;
}

void opt_refresh_description(const char *previous, const char *updated) {
    if (!g_desc_shown.empty() && g_desc_shown == previous) g_desc_shown = updated;
}

void opt_end(void) {
    ImGui::PopStyleVar();
    if (const char *t = getenv("LARECOMP_OPT_SCROLL")) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(t));  // (test)
    ImGui::EndChild();
    // the description: the hovered row (mouse) wins, else the selected one (controller), else the last shown; its
    // label as the pane's title, a gold rule fading out under it
    if (!g_desc_hover.empty()) g_desc_shown = g_desc_hover, g_title_shown = g_title_hover;
    else if (!g_desc_focus.empty()) g_desc_shown = g_desc_focus, g_title_shown = g_title_focus;
    else if (g_desc_shown.empty()) g_desc_shown = g_desc_first, g_title_shown = g_title_first;
    ImGui::SameLine(0, 0);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float gap = 28 * g_scale;
    ImGui::SetCursorScreenPos(ImVec2(p.x + gap, p.y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22 * g_scale, 18 * g_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 0);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, THEME_DESC_BG);
    ImGui::BeginChild("##desc", ImVec2(0, g_pane_height), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    {
        ImVec2 a = ImGui::GetWindowPos(), sz = ImGui::GetWindowSize();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->PushClipRect(a, ImVec2(a.x + sz.x, a.y + sz.y), false);
        dl->AddRect(ImVec2(a.x + 0.5f, a.y + 0.5f), ImVec2(a.x + sz.x - 0.5f, a.y + sz.y - 0.5f), THEME_TRIM_U32, 0, 0, 1.0f);
        dl->PopClipRect();
    }
    if (!g_title_shown.empty()) {  // (in the serif, when there is one)
        ImFont *tf = theme_serif() ? theme_serif() : ImGui::GetFont();
        float tfs = ImGui::GetFontSize() * (theme_serif() ? 1.4f : 1.3f);
        ImVec2 tp = ImGui::GetCursorScreenPos();
        float tw = ImGui::GetContentRegionAvail().x;
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->AddText(tf, tfs, tp, THEME_HEADING_U32, g_title_shown.c_str(), NULL, tw);
        ImVec2 ts = tf->CalcTextSizeA(tfs, FLT_MAX, tw, g_title_shown.c_str());
        float ry = tp.y + ts.y + 8 * g_scale;
        dl->AddRectFilledMultiColor(ImVec2(tp.x, ry), ImVec2(tp.x + tw, ry + (g_scale > 1 ? g_scale : 1)), THEME_GOLD_U32,
                                    IM_COL32(226, 197, 122, 0), IM_COL32(226, 197, 122, 0), THEME_GOLD_U32);
        ImGui::Dummy(ImVec2(tw, ts.y + 20 * g_scale));
    }
    ImGui::PushStyleColor(ImGuiCol_Text, THEME_DESC_TEXT);
    ImGui::PushTextWrapPos(0);  // (at the body size: 1.3x until 0.2.2, larger than the rows it explains)
    ImGui::TextUnformatted(g_desc_shown.c_str());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::EndChild();
    ImGui::PopID();
}
