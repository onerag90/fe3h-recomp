// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <optional>
#include <string>
#include <vector>

#include "imgui.h"
#include "option_rows.h"
#include "window_output.h"
#include "../debug/fe3h_debug.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "pad_nav.h"
#include "theme.h"
#include "../hle/cheatvm.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
extern "C" uint64_t vk_imgui_pipeline(void);  // (0: ImGui's own; imgui_glue.cpp)
#endif

extern "C" {
#include "../hle.h"
#include "../settings.h"
#include "menu.h"
void input_reset(void);
void save_editor_draw(float scale);  // save_editor.mm
extern "C" int game_in_play(void);  // hle/warp.c
#ifndef __APPLE__
extern "C" const char *ups_status(int upscaler);  // nvn/vulkan/upscale.c: why the chosen upscaler is unavailable, or ""
extern "C" bool ups_native_fsr3_supported(void);  // (same file: native Linux MIT FSR 3.1.6 supported by active GPU)
extern "C" bool ups_dlss_needs_files(void);       // (same file: an NVIDIA GPU, but no usable fe3h-dlss.dll)
extern "C" int ups_ui_forced(void);               // (same file: LARECOMP_OUTPUT_UI set for this session: 1 / 0, else -1)
extern "C" int ups_effective_upscaler(void);  // (same file: the upscaler in use - AMD FSR 1 when the chosen temporal one is unavailable)
extern "C" bool ups_ui_requested(void);           // (same file: Sharp menus and text enabled for this session)
extern "C" bool ups_dlss_crashed(void);           // (same file: DLSS crashed or is blocked after a crash)
#ifdef _WIN32
bool ups_xess_needs_files(void);
bool ups_xess_needs_restart(void);
#endif
#endif
void save_editor_on_open(void);
void rando_tab_draw(float scale);
void launcher_mods_tab(float scale);  // launcher.mm: Settings > Mods, on the start screen
bool warp_tab_draw(float scale);  // warp_tab.mm: true when a warp started
extern "C" void cheats_draw(float scale);  // cheats.mm
extern "C" void difficulty_draw(float scale);  // difficulty.mm
void controls_bindings_draw(float scale);  // controls_ui.mm
float ui_scale(float h);  // launcher.mm: the start screen's UI size
float ui_body_px(float h);  // launcher.mm: its body text size
#include "../input_bind.h"
#include "../paths.h"
#include "../gamebuild.h"
#include "../addons.h"
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
#ifdef _WIN32
static std::atomic<unsigned> g_menu_close_epoch{0};
#else
static std::atomic<bool> g_want_fullscreen_apply{false};
#endif

struct QEvent {
    enum { KEY, PAD_FACE, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT, RELEASE_ALL } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;
static UiStick g_stick;  // (the left stick as one direction: pad_nav.h)

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

bool menu_is_open(void) { return g_open.load(); }
static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
#ifdef _WIN32
    if (!open) ++g_menu_close_epoch;
#endif
    g_open.store(open);
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    // nor the other way round: the releases of what was held when it closed never reach the menu (it isn't capturing
    // then), so it starts with nothing held - else the cursor kept scrolling, or a press went missing, on the next open
    { QEvent q = {}; q.kind = QEvent::RELEASE_ALL; push(q); }
    if (open) {
        save_editor_on_open();
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (D-pad, bound A/B to type/delete, Start / + OK)
// when they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
// Name length in characters, not bytes (Hangul and other non-ASCII letters are 2-4 bytes in UTF-8)
static int utf8_count(const char *s) {
    int n = 0;
    for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++;
    return n;
}
static void utf8_truncate(char *s, int max_chars) {  // (cuts only between characters)
    int n = 0;
    for (char *p = s; *p; p++) {
        if (((unsigned char)*p & 0xC0) != 0x80) {
            if (n == max_chars) { *p = 0; return; }
            n++;
        }
    }
}
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down;
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!typing && !capturing() && !e->key.repeat) {
            if (e->key.scancode == SDL_SCANCODE_F8 && (e->key.mod & SDL_KMOD_SHIFT)) {
                return fe3h_debug_toggle_overlay_hotkey();
            }
            if (fe3h_debug_hotkey(e->key.scancode)) return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F1 ||
                               (e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
#ifdef _WIN32
            window_output_request_fullscreen(!window_output_snapshot().fullscreen);
#else
            settings_set_fullscreen(!settings_fullscreen());
            g_want_fullscreen_apply.store(true);
            settings_save();
#endif
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) {
            // Modifier state first: ImGui (1.87+) takes Ctrl / Shift / Alt / Super only as ImGuiMod_* events, not from
            // the LeftCtrl etc. keys, so without these Ctrl+V / C / X / A / Z did nothing in text fields
            static const struct { ImGuiKey mod; SDL_Keymod sdl; } mods[] = {
                {ImGuiMod_Ctrl, SDL_KMOD_CTRL}, {ImGuiMod_Shift, SDL_KMOD_SHIFT},
                {ImGuiMod_Alt, SDL_KMOD_ALT}, {ImGuiMod_Super, SDL_KMOD_GUI}};
            for (const auto &m : mods) {
                QEvent q = {}; q.kind = QEvent::KEY; q.key = m.mod; q.down = (e->key.mod & m.sdl) != 0; push(q);
            }
            QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q);
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        {   // (diagnostic) LARECOMP_LOG_PAD=1: each controller button press / release as SDL reports it
            static int lp = -1;
            if (lp < 0) lp = getenv("LARECOMP_LOG_PAD") != NULL;
            if (lp) LOG("[pad] %s %s\n", SDL_GetGamepadStringForButton((SDL_GamepadButton)e->gbutton.button), down ? "down" : "up");
        }
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        // Back + Start: not while L or R is held - the game's soft reset is L + R + Start + Back, and the menu taking the
        // combo made it hard to do - and not at all when it's turned off (Controls > Back + Start opens the menu)
        bool combo = back_down && start_down && g_settings.pad_menu_combo;
        if (combo) {
            SDL_Gamepad *gp = SDL_GetGamepadFromID(e->gbutton.which);
            if (gp && (SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER) ||
                       SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)))
                combo = false;
        }
        // A Guide press while Back and Start are held is the controller's own chord, not the Guide button: several pads
        // (8BitDo ones among them) send Guide for Back + Start, which opened the menu even with the combo off.
        bool guide = e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE && !(back_down && start_down);
        if (down && !typing && (combo || guide)) {
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        int button = e->gbutton.button;
        if (is_face_button(button)) {
            QEvent q = {}; q.kind = QEvent::PAD_FACE; q.button = button; q.down = down; push(q);
        } else {
            ImGuiKey k = ui_pad_navigation_key(button);
            if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: case SDL_GAMEPAD_AXIS_LEFTY: {
            // the left stick moves the cursor like the D-pad (as on the start screen), one direction at a time
            // (pad_nav.h). Its own keys stay pressed / not pressed with no analog value (drain_events): ImGui scrolls
            // the window under the cursor by that value, so the column moved while the stick was meant to step.
            int was, d = ui_stick_dir(g_stick, e->gaxis.axis, v, &was);
            if (d == was) break;
            static const ImGuiKey dpad[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                             ImGuiKey_GamepadDpadDown};
            static const ImGuiKey stick[4] = {ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight,
                                              ImGuiKey_GamepadLStickUp, ImGuiKey_GamepadLStickDown};
            QEvent k = {};
            k.kind = QEvent::KEY;
            if (was >= 0) { k.key = dpad[was], k.down = false; push(k); q.key = stick[was], q.value = 0; push(q); }
            if (d >= 0) { k.key = dpad[d], k.down = true; push(k); q.key = stick[d], q.value = 1; push(q); }
            break;
        }
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_window_event(const SDL_Event *e) {
#ifdef _WIN32
    if ((e->type >= SDL_EVENT_DISPLAY_FIRST && e->type <= SDL_EVENT_DISPLAY_LAST) ||
        e->type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || e->type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED ||
        e->type == SDL_EVENT_WINDOW_SHOWN)
        window_output_display_changed();
#else
    (void)e;
#endif
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    bool want_text = capturing();
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
#ifdef _WIN32
    window_output_apply(w);
#else
    static bool first = true;
    if (first || g_want_fullscreen_apply.exchange(false)) {
        first = false;
        SDL_SetWindowFullscreen(w, settings_fullscreen());
    }
#endif
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Baloo 2); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;
// The settings window's session pos/size (not persisted): initialised to today's defaults on first open, kept across
// close/reopen within a session. Every move/resize is clamped by clamp_menu_in_view below; fully re-clamped when the
// display size changes. Only the header band moves it (NoMove stays).
static ImVec2 g_menu_pos, g_menu_size;
static ImVec2 g_menu_relative_pos, g_menu_relative_size;
static bool g_menu_moved = false;
// The header band's measured height (window top edge down through the title row), in screen px: clamp_menu_in_view's
// upper bound keeps this whole band visible when dragging downward. Measured each frame where the band is drawn.
static float g_menu_band_h = 0.f;
// Corner drag-resize: which corner is being dragged (-1: none), the cursor offset from that corner at press
// time (no jump on drag start), and the opposite corner's screen pos captured at press — it stays fixed while the
// dragged one follows. Session only, like g_menu_pos/g_menu_size.
static int g_resize_corner = -1;  // 0=TL, 1=TR, 2=BL, 3=BR
static ImVec2 g_resize_off, g_resize_fixed;

// On-screen invariant for every move/resize of the settings window (header drag + corner resize): the title bar stays
// fully visible (top edge at/below the display top, header band's bottom above the display bottom) and >=30% of the
// width stays horizontally in view — a dragged window can never be lost off-screen. One shared clamp: both interaction
// paths go through it, so they provably satisfy the same invariant.
static ImVec2 clamp_menu_in_view(ImVec2 pos, ImVec2 size) {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    pos.y = ImMax(pos.y, 0.f);
    if (g_menu_band_h > 0.f) pos.y = ImMin(pos.y, d.y - g_menu_band_h);  // the full header band stays visible when dragging down
    pos.x = ImClamp(pos.x, -0.7f * size.x, d.x - 0.3f * size.x);
    return pos;
}

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 3; s.FrameRounding = 4; s.GrabRounding = 4; s.TabRounding = 2; s.ChildRounding = 3;
    s.TabBarBorderSize = 0;  // (tabs_body draws the tab bar's line in the frame's gold)
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18;
    ImVec4 *c = s.Colors;  // (theme.h: violet and gold)
    c[ImGuiCol_WindowBg] = THEME_WINDOW;
    c[ImGuiCol_ChildBg] = THEME_CHILD;
    c[ImGuiCol_PopupBg] = THEME_POPUP;
    c[ImGuiCol_Text] = THEME_TEXT;
    c[ImGuiCol_TextDisabled] = THEME_QUIET;
    c[ImGuiCol_FrameBg] = THEME_FRAME;
    c[ImGuiCol_FrameBgHovered] = THEME_HOVER;
    c[ImGuiCol_FrameBgActive] = THEME_ACTIVE;
    c[ImGuiCol_Button] = THEME_FRAME;
    c[ImGuiCol_ButtonHovered] = THEME_HOVER;
    c[ImGuiCol_ButtonActive] = THEME_ACTIVE;
    c[ImGuiCol_Header] = THEME_HOVER;
    c[ImGuiCol_HeaderHovered] = THEME_ACTIVE;
    c[ImGuiCol_HeaderActive] = THEME_ACTIVE;
    // text-only tabs: the selected one has a gold underline (tabs_body), the others quiet text
    c[ImGuiCol_Tab] = c[ImGuiCol_TabSelected] = c[ImGuiCol_TabDimmed] = c[ImGuiCol_TabDimmedSelected] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabHovered] = ImVec4(1, 1, 1, 0.06f);
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_CheckMark] = THEME_GOLD;
    c[ImGuiCol_SliderGrab] = THEME_GOLD_DIM;
    c[ImGuiCol_SliderGrabActive] = THEME_GOLD;
    c[ImGuiCol_NavCursor] = THEME_GOLD;
    c[ImGuiCol_Separator] = THEME_SEPARATOR;
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.03f);
    // tables (Controls' bindings) and scrollbars in the panel's violet, not ImGui's grey
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.165f, 0.129f, 0.314f, 1);  // (THEME_FRAME)
    c[ImGuiCol_TableBorderStrong] = THEME_SEPARATOR;
    c[ImGuiCol_TableBorderLight] = ImVec4(0.435f, 0.365f, 0.200f, 0.45f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = THEME_HOVER;
    c[ImGuiCol_ScrollbarGrabHovered] = THEME_ACTIVE;
    c[ImGuiCol_ScrollbarGrabActive] = THEME_GOLD_DIM;
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
}


// Korean game language only: merges a system font's Hangul into the font added just before (ImGui MergeMode), for the
// name entry. ~11,000 glyphs, so not for other languages (atlas size, start time). FE3H_KOR_FONT: another font file.
// The menu's fonts are built once, often before the language is switched to Korean (Quit to Start Screen + Play keeps
// this context): menu_render rebuilds them with Hangul when the name entry opens in Korean (kor_fonts_wanted).
static bool g_kor_tried;  // (merged, or no font found: not again)
static bool kor_fonts_wanted(void) { return !g_kor_tried && !strcmp(settings_language(), "ko"); }
static void merge_korean(ImGuiIO &io, float size) {
    if (!kor_fonts_wanted()) return;
    g_kor_tried = true;
    const char *paths[] = {getenv("FE3H_KOR_FONT"), "C:/Windows/Fonts/malgun.ttf",
                           "/System/Library/Fonts/AppleSDGothicNeo.ttc",
                           "/usr/share/fonts/truetype/nanum/NanumGothic.ttf",
                           "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"};
    for (const char *p : paths) {
        if (!p || !*p) continue;
        if (FILE *f = fopen(p, "rb")) fclose(f);  // (a missing file is an assertion in ImGui)
        else continue;
        ImFontConfig k;
        k.MergeMode = true;
        k.OversampleH = 1;  // (keeps the atlas small)
        k.PixelSnapH = true;
        io.Fonts->AddFontFromFileTTF(p, size, &k, io.Fonts->GetGlyphRangesKorean());
        LOG("[menu] Korean name entry: Hangul from %s\n", p);
        return;
    }
    LOG("[menu] Korean name entry: no Hangul font found (FE3H_KOR_FONT=<font file> sets one)\n");
}

static void load_fonts(ImGuiIO &io);

#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    load_fonts(io);
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

// The menu's fonts (init, and again with Hangul for the Korean name entry: menu_render)
static void load_fonts(ImGuiIO &io) {
    g_font = g_font_big = g_menu_font = g_menu_font_big = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        // (Latin and Cyrillic: Cyrillic names in the name entry, e.g. the Russian translation's default name - #25)
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg, io.Fonts->GetGlyphRangesCyrillic());
        if (g_font && !g_font_big) {
            ImFontConfig b = cfg; b.FontNo = 0;
            g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b, io.Fonts->GetGlyphRangesCyrillic());
            if (g_font_big) merge_korean(io, 56);  // (the name entry's font)
        }
    }
    // the menu window itself: Baloo 2 SemiBold, as on the start screen (shipped, OFL), at its Settings window's sizes; the
    // FPS counter, overlays and on-screen keyboard keep the fonts above
    char baloo[1024];
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(baloo, f, sizeof baloo);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(baloo, 39, &cfg);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(baloo, 72, &cfg);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    static UiMenuPad pad;
    pad.sync(io, g_stick, capturing());
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::PAD_FACE: io.AddKeyEvent(pad.faces[q.button], q.down); break;
        case QEvent::ANALOG: {
            bool lstick = q.key == ImGuiKey_GamepadLStickUp || q.key == ImGuiKey_GamepadLStickDown ||
                          q.key == ImGuiKey_GamepadLStickLeft || q.key == ImGuiKey_GamepadLStickRight;
            io.AddKeyAnalogEvent(q.key, q.value > 0.1f, lstick ? 0.0f : q.value);
            break;
        }
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        case QEvent::RELEASE_ALL: ui_pad_release_all(io, g_stick); break;
        }
    }
}

// ImGui owns the requested shape on the render thread. Only the main thread
// touches SDL cursors, including visibility changes in input_mouse_sync.
static std::atomic<int> requested_cursor{ImGuiMouseCursor_Arrow};
void menu_apply_cursor(void) {
    ImGuiMouseCursor c = requested_cursor.load();
    static SDL_Cursor *cur[ImGuiMouseCursor_COUNT];
    if (!cur[0]) {  // (SDL3's names; the old ones are gone from this header)
        cur[ImGuiMouseCursor_Arrow] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
        cur[ImGuiMouseCursor_TextInput] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT);
        cur[ImGuiMouseCursor_ResizeAll] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_MOVE);
        cur[ImGuiMouseCursor_ResizeNS] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE);
        cur[ImGuiMouseCursor_ResizeEW] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);
        cur[ImGuiMouseCursor_ResizeNESW] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NESW_RESIZE);
        cur[ImGuiMouseCursor_ResizeNWSE] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NWSE_RESIZE);
        cur[ImGuiMouseCursor_Hand] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER);
        cur[ImGuiMouseCursor_Wait] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_WAIT);
        cur[ImGuiMouseCursor_Progress] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_PROGRESS);
        cur[ImGuiMouseCursor_NotAllowed] = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NOT_ALLOWED);
    }
    static SDL_Cursor *last;
    SDL_Cursor *want = (c >= 0 && c < ImGuiMouseCursor_COUNT && cur[c]) ? cur[c] : cur[ImGuiMouseCursor_Arrow];
    if (last != want) { SDL_SetCursor(want); last = want; }
}

// Section header, as the option rows' (option_rows.mm: opt_section): small grey capitals, a little space above.
// (Was the big gold font: the only tab that used it, next to opt_section's headings. User 2026-11, 1440p screenshots.)
static void header(const char *t) {
    std::string u = t;
    for (char &ch : u) ch = (char)toupper((unsigned char)ch);
    ImGui::Dummy(ImVec2(0, 10 * ImGui::GetFontSize() / 34));
    ImGui::TextColored(THEME_QUIET, "%s", u.c_str());
}

static void hint(const char *t) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", t);
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    if (ImGui::BeginCombo("##c", names[*value])) {
        for (int i = 0; i < n; i++) {
            if (ImGui::Selectable(names[i], i == *value)) { *value = i; changed = true; }
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    return changed;
}

static bool toggle(const char *label, bool *v) {
    const char *names[] = {"Off", "On"};
    int i = *v;
    bool ch = choice(label, &i, names, 2);
    *v = i;
    return ch;
}

extern "C" void renderer_get_scale(float *sx, float *sy);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" double output_scale_dynamic_factor(void);

// Upscalers (Windows): the Upscaler row lists AMD FSR 3 / FSR 4 and NVIDIA DLSS next to Bilinear and FSR 1; Upscaler quality
// sets their render size, and Internal resolution is greyed out while one is chosen; Anti-aliasing is greyed out too (they
// anti-alias the image themselves); Sharpening's text says how Default treats Native. Help texts follow the chosen upscaler.
#ifdef _WIN32
// The vendor's licence, before the add-on downloads its runtime: read it here (scrolls with the
// mouse wheel, the d-pad / left stick, L / R a page) or in a browser; Accept starts the download, Cancel / B backs out.
static void addon_license_popup(AddonKind k, const AddonStatus &s, float scale) {
    static const char *pid = "##addon_license";
    if (s.state == ADDON_LICENSE && !ImGui::IsPopupOpen(pid)) ImGui::OpenPopup(pid);
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.72f, io.DisplaySize.y * 0.82f), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(pid, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                               ImGuiWindowFlags_NoSavedSettings))
        return;
    if (s.state != ADDON_LICENSE) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }
    bool fsr = k == ADDON_FSR;
    bool xess = k == ADDON_XESS;
    ImGui::TextUnformatted(fsr ? "AMD's licence for AMD FSR 3 / 4" : xess ? "Intel's licence for Intel XeSS"
                                                                         : "NVIDIA's licence for NVIDIA DLSS");
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", fsr ? "AMD FSR 3 / 4 need a file from AMD's FidelityFX SDK, which can't be included with the game. If you "
                                    "accept AMD's licence below, the game downloads it (36 MB) from AMD's GitHub page and puts it "
                                    "next to fe3hrecomp.exe, with a copy of the licence. You only do this once."
                                  : xess ? "If you accept Intel's licence, the game downloads XeSS Super Resolution (78 MB) "
                                           "from Intel's GitHub page. Restart the game when the download finishes."
                                  : "NVIDIA DLSS needs files from NVIDIA's DLSS SDK, which can't be included with the game. If you "
                                    "accept NVIDIA's licence below, the game downloads them (63 MB) from NVIDIA's GitHub page, "
                                    "builds the small bridge it uses to reach DLSS (fe3h-dlss.dll, a few seconds) and puts them "
                                    "next to fe3hrecomp.exe, with a copy of the licence. You only do this once.");
    ImGui::PopTextWrapPos();
    float bar = ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2;
    ImGui::BeginChild("##license_text", ImVec2(0, -bar), ImGuiChildFlags_Borders);
    float line = ImGui::GetTextLineHeightWithSpacing(), page = ImGui::GetWindowHeight() * 0.85f, dy = 0;
    if (ImGui::IsKeyDown(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickDown) ||
        ImGui::IsKeyDown(ImGuiKey_DownArrow) || ImGui::IsKeyDown(ImGuiKey_GamepadR2))
        dy += line * 0.6f;
    if (ImGui::IsKeyDown(ImGuiKey_GamepadDpadUp) || ImGui::IsKeyDown(ImGuiKey_GamepadLStickUp) ||
        ImGui::IsKeyDown(ImGuiKey_UpArrow) || ImGui::IsKeyDown(ImGuiKey_GamepadL2))
        dy -= line * 0.6f;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1) || ImGui::IsKeyPressed(ImGuiKey_PageDown)) dy += page;
    if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1) || ImGui::IsKeyPressed(ImGuiKey_PageUp)) dy -= page;
    if (dy != 0) ImGui::SetScrollY(ImGui::GetScrollY() + dy);
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(addons_license(k));
    ImGui::PopTextWrapPos();
    ImGui::EndChild();
    ImGui::Spacing();
    if (ImGui::Button(fsr ? "I accept AMD's licence: download" : xess ? "I accept Intel's licence: download"
                                                                    : "I accept NVIDIA's licence: download")) {
        addons_accept(k);
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button("Read it in a browser")) SDL_OpenURL(addons_license_url(k));
    ImGui::SameLine();
    if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        addons_cancel(k);
        ImGui::CloseCurrentPopup();
    }
    (void)scale;
    ImGui::EndPopup();
}

// Offer AMD setup with FSR 1 selected so the player can install FSR 3 / 4 before choosing it.
// XeSS and DLSS still show their own setup when selected.
static void addon_rows(float scale) {
    int u = g_settings.upscaler;
    if (u != UPSCALE_FSR1 && !UPSCALE_TEMPORAL(u)) return;
    AddonKind k = u == UPSCALE_XESS ? ADDON_XESS : u == UPSCALE_DLSS ? ADDON_DLSS : ADDON_FSR;
    AddonStatus s;
    addons_status(k, &s);
    bool crashed = k == ADDON_DLSS && ups_dlss_crashed();  // (the same setup: a new bridge also clears the block)
    bool fsr = k == ADDON_FSR, xess = k == ADDON_XESS;
    bool needed = fsr ? !addons_ready(k) : xess ? ups_xess_needs_files()
                                              : (ups_dlss_needs_files() || crashed) && !addons_generation(k);
    if (s.state == ADDON_IDLE && !needed) return;
    const char *label = fsr ? "Get AMD FSR" : xess ? "Get Intel XeSS" : crashed ? "Set up NVIDIA DLSS again" : "Get NVIDIA DLSS";
    char value[64] = "", desc[900];
    int n = snprintf(desc, sizeof desc, "%s",
                     crashed ? "Downloads NVIDIA's DLSS files again (63 MB), builds the small bridge the game uses to reach "
                               "DLSS again, and tries DLSS once more from the next start. If it crashes again, it switches "
                               "itself off again. NVIDIA's licence is shown first: nothing is downloaded unless you accept it."
                     : fsr ? "Downloads AMD's FidelityFX file for AMD FSR 3 / 4 (36 MB) from AMD's GitHub page and puts it next to "
                           "fe3hrecomp.exe. AMD's licence is shown first: nothing is downloaded unless you accept it. Once "
                           "only; choose AMD FSR 3 or AMD FSR 4 after setup."
                     : xess ? "Downloads XeSS Super Resolution from Intel's GitHub page (78 MB) after you accept Intel's "
                              "licence. Restart the game after installation to use XeSS."
                     : "Downloads NVIDIA's DLSS files (63 MB) from NVIDIA's GitHub page, builds the small bridge the game "
                           "uses to reach DLSS, and puts them next to fe3hrecomp.exe. NVIDIA's licence is shown first: nothing "
                           "is downloaded unless you accept it. Once only; DLSS works from the next start.");
    switch (s.state) {
    case ADDON_GETTING_LICENSE: snprintf(value, sizeof value, "Getting the licence..."); break;
    case ADDON_LICENSE: snprintf(value, sizeof value, "Read the licence"); break;
    case ADDON_WORKING:
        snprintf(value, sizeof value, "%d%%", (int)(s.progress * 100));
        n += snprintf(desc + n, sizeof desc - (size_t)n, "\n\n%s", s.step);
        break;
    case ADDON_DONE:
        snprintf(value, sizeof value, fsr ? "Done" : "Done: restart");
        n += snprintf(desc + n, sizeof desc - (size_t)n, "\n\n%s", s.msg);
        break;
    case ADDON_FAILED:
        snprintf(value, sizeof value, "Didn't work: try again");
        n += snprintf(desc + n, sizeof desc - (size_t)n, "\n\n%s", s.msg);
        break;
    default: break;
    }
    if (!addons_supported(k)) {
        snprintf(value, sizeof value, "Not available");
        snprintf(desc + n, sizeof desc - (size_t)n, "\n\n%s", addons_unsupported_why(k));
        opt_disable_next();
    } else if (addons_busy() && s.state != ADDON_LICENSE) {
        opt_disable_next();  // (one at a time; a running one has its Cancel row)
    }
    opt_indent(1);
    if (opt_action(label, value, desc)) {
        if (s.state == ADDON_IDLE || s.state == ADDON_FAILED) addons_get_license(k);
        else if (s.state == ADDON_DONE) addons_cancel(k);  // (clears the message)
    }
    if (s.state == ADDON_WORKING &&
        opt_action("Cancel", "", "Stops the download before installation. Downloaded files are kept for the next try."))
        addons_cancel(k);
    opt_indent(-1);
    addon_license_popup(k, s, scale);
}
#endif

#ifdef _WIN32
static void output_resolution_row(const WindowOutput &output, ImVec2 output_size) {
    static std::optional<OutputSize> pending;
    static ImGuiContext *last_context;
    static int last_frame = -1;
    static unsigned last_close_epoch;
    ImGuiContext *context = ImGui::GetCurrentContext();
    int frame = ImGui::GetFrameCount();
    unsigned close_epoch = g_menu_close_epoch.load();
    // A skipped frame means another tab or page was shown. The epoch also covers closing F1 between draws.
    if (context != last_context || frame != last_frame + 1 || close_epoch != last_close_epoch) pending.reset();
    last_context = context;
    last_frame = frame;
    last_close_epoch = close_epoch;

    std::vector<std::string> labels{"Automatic"};
    const OutputSize effective = output.applying.value_or(output.selected);
    int applied = 0, staged = pending && !pending->width ? 0 : -1;
    for (const OutputSize &size : output.sizes) {
        int index = (int)labels.size();
        if (size.width == effective.width && size.height == effective.height) applied = index;
        if (pending && size.width == pending->width && size.height == pending->height) staged = index;
        labels.push_back(std::to_string(size.width) + " x " + std::to_string(size.height));
    }
    if (staged < 0 || staged == applied) pending.reset();
    int selected = pending ? staged : applied;
    std::vector<const char *> names;
    for (const auto &label : labels) names.push_back(label.c_str());
    char detail[440];
    const char *status = output.status == OutputStatus::Unavailable ? "\n\nThe requested size is unavailable on this display." :
                         output.status == OutputStatus::Rejected ? "\n\nCould not apply the selected mode." : "";
    snprintf(detail, sizeof detail,
             "Choose a size, then select Apply resolution."
             " Fullscreen stays at the desktop resolution and fits the chosen game output to the screen."
             " In a window, fixed sizes must fit with the window borders."
             " Automatic follows the window or desktop resolution."
             "\n\nCurrent output: %.0f x %.0f.%s", output_size.x, output_size.y, status);
    static std::string last_detail;
    if (last_detail != detail) {
        opt_refresh_description(last_detail.c_str(), detail);
        last_detail = detail;
    }
    if (names.size() == 1) opt_disable_next();
    if (opt_choice("Output resolution", &selected, names.data(), (int)names.size(), 0, detail, false, true)) {
        if (selected == applied) pending.reset();
        else pending = selected ? output.sizes[selected - 1] : OutputSize{};
    }
    if (!pending) opt_disable_next();
    if (opt_action("Apply resolution", "", detail) && pending) {
        window_output_request_size(*pending);
        pending.reset();
    }
}
#endif

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    const ImGuiIO &io = ImGui::GetIO();
    ImVec2 output_size(io.DisplaySize.x * io.DisplayFramebufferScale.x,
                       io.DisplaySize.y * io.DisplayFramebufferScale.y);
    opt_begin("##video", scale);
    opt_section("Display");
#ifdef _WIN32
    WindowOutput output = window_output_snapshot();
    bool fs = output.fullscreen;
    if (fs && output.selected.width) output_size = ImVec2((float)output.selected.width, (float)output.selected.height);
#else
    bool fs = settings_fullscreen();
#endif
    if (opt_toggle("Fullscreen", &fs, false, "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
#ifdef _WIN32
        window_output_request_fullscreen(fs);
#else
        settings_set_fullscreen(fs);
        g_want_fullscreen_apply.store(true);
#endif
    }
#ifdef _WIN32
    output_resolution_row(output, output_size);
#endif
    opt_toggle("Show FPS", &g_settings.show_fps, false, "Shows the frame rate in the top right corner.");
    {   // (nvn/objects.c present_interval_wait; LARECOMP_PRESENT_INTERVAL overrides it for a session)
#ifdef __APPLE__
        static const char *const fr[] = {"30 (as on the Switch)", "60"};
        static const int rates[] = {30, 60};
#else
        static const char *const fr[] = {"30 (as on the Switch)", "60", "90 (Experimental)", "120 (Experimental)"};
        static const int rates[] = {30, 60, 90, 120};
#endif
        constexpr int count = sizeof rates / sizeof rates[0];
        constexpr int default_index = 1;
        int fi = default_index;
        const int rate = settings_frame_rate();
        for (int i = 0; i < count; i++) if (rates[i] == rate) fi = i;
        char fd[512];
        int fn = snprintf(fd, sizeof fd,
                          "The game runs at 30 frames per second on the Switch; here it runs at 60 by default. 30 can "
                          "be steadier on slower PCs."
#ifndef __APPLE__
                          " Try 90 or 120 for smoother motion if your PC can keep up. Both are experimental, require "
                          "game version 1.2.0, and keep the title and loading screens at 30 FPS."
#endif
        );
        if (getenv("LARECOMP_PRESENT_INTERVAL")) {
            snprintf(fd + fn, sizeof fd - (size_t)fn, "\n\nSet for this session by LARECOMP_PRESENT_INTERVAL.");
            opt_disable_next();
        }
        if (opt_choice("Frame rate", &fi, fr, count, default_index, fd)) settings_set_frame_rate(rates[fi]);
#ifndef __APPLE__
        if (rates[fi] > 60 && rt_fe3h_active_high_rate() < 0)
            ImGui::TextDisabled("Experimental timing is not active here. Using the game's normal speed.");
#endif
    }
#ifndef __APPLE__
    {
        static const char *const modes[] = {"Auto", "On", "Off"};
        const bool forced = getenv("LARECOMP_VK_PRESENT") != nullptr;
        if (forced) opt_disable_next();
        if (opt_choice("V-Sync", &g_settings.vsync, modes, 3, VSYNC_AUTO,
                       forced ? "Set for this session by LARECOMP_VK_PRESENT."
                              : "Auto uses the game's default display mode. On waits for the display to refresh. "
                                "Off can reduce stutter but may cause screen tearing. If unavailable, On is used. "
                                "The frame rate limit stays the same."))
            settings_save();
    }
#endif
    if (opt_toggle("Background dimming", &g_settings.bg_dim, true,
                   "Dims the game behind this settings menu so it stands out. Off leaves the game fully visible "
                   "behind the menu."))
        settings_save();

    opt_section("Rendering");
#ifdef _WIN32
    constexpr bool native_fsr3 = false;
    bool temporal_setting = UPSCALE_TEMPORAL(g_settings.upscaler);
#elif defined(FSR3_NATIVE_LINUX)
    bool native_fsr3 = ups_native_fsr3_supported();
    bool temporal_setting = native_fsr3 && g_settings.upscaler == UPSCALE_FSR3;
#else
    constexpr bool native_fsr3 = false;
    bool temporal_setting = false;
#endif
    (void)native_fsr3;
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (up to 4x: 7680 x 4320, 8K - more only ran out of GPU memory, and sat next to 75% in the list)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then 1x-4x; user 2026-10-11)
    // (150% / 200% of the display right of Match display: supersampling without working out Nx for the screen)
    static const char *res[] = {"25%", "50%", "75%", "Match display", "150%", "200%", "Dynamic", "1x", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_S150, RES_S200, RES_DYNAMIC, 1, 2, 3, 4};
    enum { RES_MATCH_AT = 3, RES_DEFAULT_AT = 7 /* 1x (settings.c) */ };
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < NRES; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        char d[600];
        int n = snprintf(d, sizeof d, "How sharp the image is. Match display: your screen's own resolution. Dynamic: "
                                      "as sharp as your GPU keeps at full speed. 1x-4x: the Switch's 1080p times that. "
                                      "75%% / 50%% / 25%%: a share of the display, for slower machines. 150%% / 200%%: "
                                      "above your display, then shrunk to it - the smoothest edges, for fast GPUs."
                                      "\n\nRendering at "
                                      "%.0f x %.0f.", 1920.0 * sx, 1080.0 * sy);
        if (g_settings.res_mode == RES_DYNAMIC)
            n += snprintf(d + n, sizeof d - n, " Dynamic: %.0f%% of the display right now.", output_scale_dynamic_factor() * 100);
        n += snprintf(d + n, sizeof d - n, "\nOutput resolution: %.0f x %.0f.", output_size.x, output_size.y);
        if (temporal_setting) {
            snprintf(d + n, sizeof d - n, "\n\nSet by Upscaler quality while a temporal upscaler is selected.");
            opt_disable_next();
        }
        if (opt_choice("Internal resolution", &ri, res, NRES, RES_DEFAULT_AT, d, false)) g_settings.res_mode = res_mode[ri];
    }
    {   // The default is MetalFX on macOS and AMD FSR 1 elsewhere.
        constexpr int up_default = 2;
#ifdef __APPLE__
        static const char *ups[] = {"None - Bilinear", "Integer Scaling", "MetalFX"};
        static const int upv[] = {UPSCALE_BILINEAR, UPSCALE_INTEGER, UPSCALE_METALFX};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. MetalFX: Apple's "
                         "upscaler, sharper. Bilinear: smooths between pixels. Integer Scaling: uses whole-number zoom with black borders. "
                         "Uses smooth fitting with Dynamic resolution or when the picture is too large.";
        constexpr int nup = sizeof upv / sizeof upv[0];
        int ui = up_default;
        for (int i = 0; i < nup; i++) if (upv[i] == g_settings.upscaler) ui = i;
        char udm[512];
        if (g_settings.res_mode == RES_MATCH || g_settings.res_mode == RES_S150 || g_settings.res_mode == RES_S200) {
            // (renders at or above the window's size: nothing to scale up)
            snprintf(udm, sizeof udm, "%s\n\nNot used at Match display, 150%% or 200%%: the game renders at or above your display's resolution.", ud);
            ud = udm;
            opt_disable_next();
        }
        if (opt_choice("Upscaler", &ui, ups, nup, up_default, ud)) g_settings.upscaler = upv[ui];
#else
        const char *ups[7] = {"None - Bilinear", "Integer Scaling", "AMD FSR 1"};
        int upv[7] = {UPSCALE_BILINEAR, UPSCALE_INTEGER, UPSCALE_FSR1};
        int nup = 3;
#ifdef _WIN32
        ups[nup] = "AMD FSR 3"; upv[nup++] = UPSCALE_FSR3;
        ups[nup] = "AMD FSR 4"; upv[nup++] = UPSCALE_FSR4;
        ups[nup] = "NVIDIA DLSS"; upv[nup++] = UPSCALE_DLSS;
        ups[nup] = g_settings.upscaler == UPSCALE_XESS && ups_xess_needs_restart()
                       ? "Intel XeSS (restart required)" : "Intel XeSS";
        upv[nup++] = UPSCALE_XESS;
#elif defined(FSR3_NATIVE_LINUX)
        if (native_fsr3) { ups[nup] = "AMD FSR 3"; upv[nup++] = UPSCALE_FSR3; }
#endif
        int ui = up_default;
        for (int i = 0; i < nup; i++) if (upv[i] == g_settings.upscaler) ui = i;
        char udm[1024];
        int n = snprintf(udm, sizeof udm,
                         "How the image is scaled up to the window when it renders at a lower resolution. "
                         "AMD FSR 1: edge-aware upscaling and sharpening. Bilinear: smooths between pixels. "
                         "Integer Scaling: uses whole-number zoom with black borders. Uses smooth fitting with Dynamic resolution "
                         "or when the picture is too large."
#ifdef _WIN32
                         " AMD FSR 3, AMD FSR 4 (recent Radeon GPUs; FSR 3 where it isn't offered), NVIDIA DLSS (GeForce RTX)"
                         ", and Intel XeSS: temporal upscalers, "
                         "the sharpest and most stable, and anti-aliasing as well - at Match display they smooth edges "
                         "without scaling."
#endif
                         );
        if (native_fsr3)
            n += snprintf(udm + n, sizeof udm - (size_t)n,
                          " AMD FSR 3: temporal upscaler, the sharpest and most stable, and anti-aliasing as well - at "
                          "Native AA it smooths edges without scaling.");
        bool spatial = !UPSCALE_TEMPORAL(upv[ui]);
        if (spatial && (g_settings.res_mode == RES_S150 || g_settings.res_mode == RES_S200))
            n += snprintf(udm + n, sizeof udm - (size_t)n, "\n\nBilinear, Integer Scaling and FSR 1 aren't used at 150%% or 200%%: the game renders above your display's resolution.");
        else if (spatial && g_settings.res_mode == RES_MATCH)
            n += snprintf(udm + n, sizeof udm - (size_t)n, "\n\nBilinear, Integer Scaling and FSR 1 do nothing at Match display.");
        const char *why = ups_status(g_settings.upscaler);
        if (why && *why) snprintf(udm + n, sizeof udm - (size_t)n, "\n\n%s", why);
        if (opt_choice("Upscaler", &ui, ups, nup, up_default, udm)) g_settings.upscaler = upv[ui];
#ifdef _WIN32
        addon_rows(scale);
#endif
#if defined(_WIN32) || defined(FSR3_NATIVE_LINUX)
        if (
#ifdef _WIN32
            true
#else
            native_fsr3
#endif
        ) {
        bool xess = g_settings.upscaler == UPSCALE_XESS;
        const char *qual[UPQ_N] = {ups_native_name(g_settings.upscaler), "Quality", "Balanced", "Performance", "Ultra Performance"};
        char qd[640];
        float qsx, qsy;
        renderer_get_scale(&qsx, &qsy);
        int qn = xess ? snprintf(qd, sizeof qd,
                          "Intel XeSS AA uses the display's resolution for anti-aliasing. Nominal render sizes: "
                          "Quality 59%%, Balanced 50%%, Performance 43%%, Ultra Performance 33%%. The XeSS runtime "
                          "provides the input size when available.") : snprintf(qd, sizeof qd,
#ifdef _WIN32
                          "How large AMD FSR 3 / 4 or NVIDIA DLSS renders the game before scaling it up to your display. "
#else
                          "How large AMD FSR 3 renders the game before scaling it up to your display. "
#endif
                          "%s: your display's own resolution, anti-aliasing only. Quality: 67%% of it. Balanced: 59%%. "
                          "Performance: 50%%. Ultra Performance: 33%%, for slower GPUs or very high resolutions. The game's "
                          "menus and text are drawn at that size too, so they get softer below Native (unless Sharp "
                          "menus and text is on).",
#ifdef _WIN32
                          g_settings.upscaler == UPSCALE_DLSS ? "DLAA" : UPSCALE_TEMPORAL(g_settings.upscaler) ? "Native AA" :
                                                                                                                "Native (DLAA / Native AA)"
#else
                          "Native AA"
#endif
                          );
        if (temporal_setting)
            snprintf(qd + qn, sizeof qd - (size_t)qn,
                     "\n\nRendering at %.0f x %.0f.\nOutput resolution: %.0f x %.0f.",
                     1920.0 * qsx, 1080.0 * qsy, output_size.x, output_size.y);
        else {
            snprintf(qd + qn, sizeof qd - (size_t)qn, "\n\nOnly for temporal upscalers.");
            opt_disable_next();
        }
        opt_choice("Upscaler quality", xess ? &g_settings.xess_quality : &g_settings.ups_quality, qual, UPQ_N, UPQ_QUALITY, qd);
        }
#endif
        {   // the output-resolution UI (upscale.c ups_ui_requested; LARECOMP_OUTPUT_UI overrides it for a session)
            char od[640];
            int on = snprintf(od, sizeof od,
                              "Experimental. Draws supported 2D menus and text at output resolution when the game "
                              "image is enlarged. Supported in-game HUD is drawn at that resolution. "
                              "Uses a little "
                              "more video memory. If something looks wrong with it on, turn it "
                              "off and please tell us (with fe3hrecomp.log).");
            if (ups_ui_forced() >= 0) {
                snprintf(od + on, sizeof od - (size_t)on, "\n\nSet to %s for this session by LARECOMP_OUTPUT_UI.",
                         ups_ui_forced() ? "on" : "off");
                opt_disable_next();
            }
            opt_toggle("Sharp menus and text", &g_settings.output_ui, false, od);
        }
#endif
    }
    {
        bool blocked = false;
#ifndef __APPLE__
        blocked = UPSCALE_TEMPORAL(ups_effective_upscaler());
#endif
        const char *counter_env = NULL;
#ifndef __APPLE__
        const char *ce = getenv("LARECOMP_VK_COUNTER");
        if (ce && (!strcmp(ce, "cpu") || !strcmp(ce, "frozen") || !strcmp(ce, "legacy") || !strcmp(ce, "gpu")))
            counter_env = ce;
#endif
        bool shown = (!counter_env && blocked) ? false : g_settings.native_dynamic_res;
        char nd[640];
        int nn = snprintf(nd, sizeof nd,
                          "Lets the game lower its own 3D render resolution when the GPU falls behind, as on the "
                          "Switch. Off keeps the game's 3D render target at full size.");
        if (counter_env) {
            snprintf(nd + nn, sizeof nd - (size_t)nn,
                     "\n\nOverridden for this session by LARECOMP_VK_COUNTER=%s.", counter_env);
            opt_disable_next();
        } else if (blocked) {
            snprintf(nd + nn, sizeof nd - (size_t)nn,
                     "\n\nOff while a temporal upscaler is running. Your preference is saved.");
            opt_disable_next();
        }
        if (opt_toggle("Native dynamic resolution", &shown, true, nd) && !blocked && !counter_env) {
            __atomic_store_n(&g_settings.native_dynamic_res, shown, __ATOMIC_RELAXED);
            settings_save();
        }
    }
#ifndef __APPLE__
    {
        static const char *sh[] = {"Off", "Low", "Default", "High"};
        opt_choice("Sharpening", &g_settings.sharpness, sh, 4, SHARP_DEFAULT,
                   "Sharpens the final image (AMD's contrast-adaptive sharpening, after any upscaler). Default: AMD's "
                   "own strength when the image is scaled up or down, none when it renders at your display's own "
                   "resolution (Match display, or a temporal upscaler's native quality), where it makes character outlines "
                   "look jagged. Low / High: that strength everywhere. Off: the image as rendered.");
    }
#endif
    {
        static const char *aa[] = {"Off", "SMAA"};
        const char *ad = "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges "
                         "and blends only along them, so textures stay sharp. Most useful at a lower internal resolution.";
        char adm[512];
        if (temporal_setting) {  // (their own anti-aliasing replaces it: exec.c post_process)
#ifdef _WIN32
            snprintf(adm, sizeof adm, "%s\n\nNot used with AMD FSR 3 / 4 or NVIDIA DLSS: they anti-alias the image themselves.", ad);
#else
            snprintf(adm, sizeof adm, "%s\n\nNot used with AMD FSR 3: it anti-aliases the image itself.", ad);
#endif
            ad = adm;
            opt_disable_next();
        }
        opt_choice("Anti-aliasing", &g_settings.antialias, aa, 2, AA_OFF, ad);
    }
    {
        static const char *af[] = {"Off", "2x", "4x", "8x", "16x"};
        static const int afv[] = {0, 2, 4, 8, 16};
        int ai = 0;
        for (int i = 0; i < 5; i++) if (afv[i] == g_settings.anisotropy) ai = i;
        if (opt_choice("Anisotropic filtering", &ai, af, 5, 0,
                       "Keeps mipmapped textures sharp when viewed at shallow angles (ground, floors, distant surfaces). "
                       "Off: the game's own setting. 2x - 16x: higher sampling quality, applied immediately."))
            g_settings.anisotropy = afv[ai];
    }
#ifdef _WIN32
    opt_toggle("Monastery NPC mesh detail", &g_settings.monastery_npc_detail, false,
               "Keeps the most detailed mesh for eligible Monastery characters while they are present. "
               "Higher detail can reduce FPS. Close Settings to save, then restart the app to apply.");
#endif
    opt_toggle("Smooth portrait edges", &g_settings.smooth_portraits, false,
               "The diamond-shaped unit portraits on the battle map: a smooth edge instead of the small steps the "
               "game's own mask leaves along the diagonals (also on the Switch). Off: as the original.");
    static const char *waits[] = {"Off", "Balanced", "Full"};
    opt_choice("Wait for shaders", &g_settings.shader_wait, waits, 3, SHADER_WAIT_BALANCED,
               "What happens when something appears whose shaders aren't ready yet. Shaders seen in earlier sessions "
               "are prepared while the game starts, so this mostly matters for things you're seeing for the first "
               "time.\n\nBalanced: waits a few ms, then draws without them. Full: waits up to 50 ms, so nothing pops "
               "in, but a new area may hitch. Off: never waits; things can pop in for a frame or two.");

    opt_end();
}

// Cosmetics: tunic / heart colours, live (runtime/nvn/texpatch.c); never part of a seed
static void tab_cosmetics(void) {
    opt_begin("##cosmetics", ImGui::GetFontSize() / 34);
    opt_section("Colors");
    opt_choice("Tunic color", &g_settings.tunic, g_tunic_colours, N_TUNIC_COLOURS, 0,
               "Link's tunic color. Default: the game's own (or the randomizer seed's).");
    opt_choice("Heart color", &g_settings.hearts, g_heart_colours, N_HEART_COLOURS, 0,
               "The color of the hearts on the HUD.");
    if (opt_action("Random colors", "", "Picks a random tunic and heart color (any other color, Default included).")) {
        g_settings.tunic = (g_settings.tunic + 1 + rand() % (N_TUNIC_COLOURS - 1)) % N_TUNIC_COLOURS;
        g_settings.hearts = (g_settings.hearts + 1 + rand() % (N_HEART_COLOURS - 1)) % N_HEART_COLOURS;
    }
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    opt_toggle("Room reverb", &g_settings.reverb, true,
               "The game's room acoustics: the echo in halls, the cathedral and other large spaces.");
    opt_toggle("Movie audio", &g_settings.movie_audio, true,
               "Sound in the game's animated cutscenes. Applies the next time a movie starts.");
    opt_end();
}

// Quit: back to the start screen (in game: the game reboots to it) or out to the desktop. Each asks first (progress
// since the last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? "\n\nProgress since your last save is lost." : "";
    char d1[200], d2[200];
    snprintf(d1, sizeof d1, "Leaves the game and goes back to the " RT_APP_NAME " start screen.%s", lost);
    snprintf(d2, sizeof d2, "Closes " RT_APP_NAME ".%s", lost);
    opt_begin("##quit", scale);
    opt_section("Quit");
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action("Quit to Start Screen", "", in_game ? d1 : "You're on the start screen.")) ask = 1;
        if (opt_action("Quit to Desktop", "", d2)) ask = 2;
    } else {
        if (opt_action(ask == 1 ? "Yes, quit to Start Screen" : "Yes, quit to Desktop", "", ask == 1 ? d1 : d2)) {
            settings_save();
            if (ask == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
        if (opt_action("Cancel", "", "Stays where you are.")) ask = 0;
    }
    opt_end();
}

// Game: what the game itself is told (its language). Cheats will live here too.
static void tab_game(void) {
    opt_begin("##game", ImGui::GetFontSize() / 34);
    opt_section("System");
    // what the game is told the console's language is: its text follows this (runtime/settings.c)
    char autol[64];
    snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
    const char *names[N_LANGUAGES];
    names[0] = autol;
    for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
    if (opt_choice("Language", &g_settings.language, names, N_LANGUAGES, 0,
                   "The console language the game is told, which picks its text language (the voice language is in "
                   "the game's own settings). Applies when the game restarts: Quit to Start Screen, then Play."))
        settings_save();
    // cheats.txt (Atmosphere's format, in the project folder): runtime/hle/cheatvm.c
    int nc = cheatvm_count();
    opt_section("Cheats");
    if (nc == 0)
        opt_action("No cheats", "", "Put Atmosphere-format cheats in cheats.txt next to " RT_APP_NAME " (a [name] line, "
                   "then its codes), then restart. Cheats that patch the game's code also need the game code rebuilt "
                   "(Settings > Game Files > Rebuild game code; in a source checkout: `make gen-main` and `make`).");
    for (int i = 0; i < nc; i++) {
        CheatInfo ci;
        if (!cheatvm_info(i, &ci) || (ci.master && !ci.hook_conflict)) continue;
        bool on = ci.on;
        std::string d = ci.desc && *ci.desc ? ci.desc : "From cheats.txt (no description: add # lines under its name).";
        if (ci.excludes && *ci.excludes) d += std::string("\n\nOnly one at a time: switching this on turns off ") + ci.excludes + ".";
        if (ci.unsupported) d += "\n\nThis cheat uses an opcode the cheat engine doesn't support, so it can't run.";
        else if (ci.needs_gen) d += gamebuild_available()
            ? "\n\nIt patches the game's code, and that patch isn't built in yet: Quit to Start Screen, then Settings > "
              "Game Files > Rebuild game code, and restart."
            : "\n\nIt patches the game's code, and that patch isn't built in yet: run `make gen-main` and then `make`, "
              "and restart.";
        if (ci.hook_conflict) d += "\n\nOne or more instructions were skipped to keep a game fix active. "
                                  "This cheat may work only partly or have no effect. See fe3hrecomp.log for details.";
        if (ci.master || ci.unsupported || ci.needs_gen) opt_disable_next();
        if (opt_toggle(ci.name, &on, false, d.c_str())) { cheatvm_set(i, on); settings_save(); }
    }
    opt_end();
}

static void tab_about(void) {
    // (option rows fill the height they're given: the mouse rows get just theirs, the key list follows below)
    float fs = ImGui::GetFontSize(), sc = fs / 34;
    float rows = g_settings.rumble ? 2 : 1;  // (Rumble, and Intensity while it's on)
    ImGui::BeginChild("##mousebox", ImVec2(0, fs * (10.6f + 2.05f * rows) + 44 * sc), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    opt_begin("##mouse", sc);
    opt_section("Mouse");
    static const char *mcam[] = {"Off", "Hold right button", "Always"};
    opt_choice("Mouse camera", &g_settings.mouse_cam, mcam, 3, MOUSE_CAM_HOLD,
               "Turn the camera with the mouse. Hold right button: while the right mouse button is held. Always: the "
               "cursor is hidden and the mouse always turns the camera, and right click is B (back). Left click is A "
               "(confirm) and the wheel steps up / down through lists (with Shift, or tilted: left / right), unless this is Off. The menu (F1 / Esc) gets the cursor back.");
    opt_slider("Mouse sensitivity", &g_settings.mouse_sens, 0.25f, 4.0f, 0.25f, 1.0f, "%gx", "How fast the mouse turns the camera.");
    opt_toggle("Invert mouse up / down", &g_settings.mouse_invert, false, "Moving the mouse up tilts the camera the other way.");
    opt_section("Controller");
    opt_toggle("Back + Start opens this menu", &g_settings.pad_menu_combo, true,
               "Holding the controller's Back and Start (Minus and Plus) together opens and closes this menu. It never "
               "does while L or R is held, so the game's soft reset (L + R + Start + Back) works either way. Off: only "
               "F1, Esc or the controller's Home / Xbox / PlayStation button open the menu (on a Steam Deck, keep this "
               "on, or use a keyboard key: its Steam button belongs to Steam).");
    opt_toggle("Rumble", &g_settings.rumble, true, "The controller vibrates when the game makes it rumble.");
    if (g_settings.rumble) {
        static const char *const pct[] = {"25%", "50%", "75%", "100%"};
        int i = g_settings.rumble_strength / 25 - 1;
        if (i < 0 || i > 3) i = 3;
        if (opt_choice("Rumble intensity", &i, pct, 4, 3, "How strongly the controller vibrates."))
            g_settings.rumble_strength = (i + 1) * 25;
    }
    opt_end();
    ImGui::EndChild();
    header("Bindings");  // (not "Controls": the tab)
    controls_bindings_draw(ImGui::GetFontSize() / 34);
    ImGui::Spacing();
    header("Menu");
    ImGui::TextUnformatted("Open / close this menu:  F1, Esc, the controller's Home / Xbox / PlayStation button, or Back + Start");
    ImGui::TextUnformatted("(Back + Start: not while L / R are held - the game's soft reset - or when turned off above)");
    int back = face_bindings().back;
    ImGui::Text("Switch tabs:  L / R  (Q / E)        Back:  %s  (Esc)", bind_pad_label(back, bind_label_family()));
    ImGui::TextUnformatted("Fullscreen:  F11 / Alt+Enter");
}

extern "C" bool inventory_overlay_wanted(void);
extern "C" bool tracker_overlay_wanted(void);
extern "C" void tracker_overlay_draw(ImVec2 display, ImFont *font);
extern "C" bool chaos_overlay_wanted(void);
extern "C" void chaos_overlay_draw(ImVec2 display, ImFont *font);
extern "C" void inventory_overlay_draw(ImVec2 display, ImFont *font);

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(THEME_GOLD, "Enter your name");
    ImGui::PopFont();
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        utf8_truncate(g_kbd_text, g_kbd_max);
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)", utf8_count(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

#include "debug_menu.inc"

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are greyed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[11];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Game Files", -1, true};
    static const char *names[] = {"Video", "Audio", "Save Editor", "Randomizer", "Warp", "Cheats", "Game",
                                  "Cosmetics", "Controls", "Quit"};
    // Controls, Video, Audio, Game, Quit (ids stay: test hooks). Link's Awakening's pages - Save Editor, Randomizer,
    // Warp, its Cheats and Cosmetics - aren't shown: they read and patch that game's memory.
    static const int order[] = {8, 0, 1, 6, 9};
    for (int i : order)  // (Quit: in game only - the start screen has its own QUIT, and an eleventh tab cut names short)
        if (i != 9 || !prelaunch) tabs[ntabs++] = {names[i], i, in_game || (i != 2 && i != 4 && i != 5)};
    if (in_game) tabs[ntabs++] = {"Debug", 11, true};
    if (prelaunch) tabs[ntabs++] = {"Mods", 10, true};  // (start screen only, last: mods apply when the game starts)
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    static int chip_step;  // a click on the LB / RB chip at the tab bar's ends (from the frame before)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (chip_step) step = chip_step;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back; user 2026-10-11)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
        }
    }
    chip_step = 0;
    // the controller's words for the buttons (keyboard: the keys) - the tab bar's chips and the hint row
    bool has_pad = SDL_HasGamepad();
    int fam = bind_label_family();
    MenuFaceBindings fb = face_bindings();
    const char *k_prev = has_pad ? bind_pad_label(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, fam) : "Q";
    const char *k_next = has_pad ? bind_pad_label(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, fam) : "E";
    // Down with the cursor on the tab bar: the page's first row (option rows; other pages keep ImGui's own pick)
    bool down_from_tab = focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                         (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    opt_focus_first(down_from_tab);
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        {  // the tab bar's line, the frame's darker gold
            ImRect bar = ImGui::GetCurrentTabBar()->BarRect;
            ImGui::GetWindowDrawList()->AddLine(ImVec2(bar.Min.x, bar.Max.y), ImVec2(bar.Max.x, bar.Max.y), THEME_TRIM_U32,
                                                scale > 1 ? scale : 1);
        }
        for (int side = 0; side < 2; side++) {  // LB / RB (Q / E) at the ends: clickable, they switch tabs too
            const char *name = side ? k_next : k_prev;
            char lbl[48];
            snprintf(lbl, sizeof lbl, "  %s  ##chip%d", name, side);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));  // (the chip draws the name)
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::TabItemButton(lbl, side ? ImGuiTabItemFlags_Trailing : ImGuiTabItemFlags_Leading)) chip_step = side ? 1 : -1;
            ImGui::PopItemFlag();
            ImGui::PopStyleColor(2);
            ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
            float ch = (b.y - a.y) * 0.62f, fsz = ImGui::GetFontSize() * 0.62f;
            ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fsz, FLT_MAX, 0, name);
            float cw = ts.x + ch * 0.55f < ch * 1.3f ? ch * 1.3f : ts.x + ch * 0.55f;
            theme_key_chip(ImGui::GetWindowDrawList(), ImGui::GetFont(), fsz,
                           ImVec2((a.x + b.x - cw) * 0.5f, (a.y + b.y - ch) * 0.5f), ch, name);
        }
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[64];
            snprintf(lbl, sizeof lbl, prelaunch ? " %s " : "  %s  ", t.name);  // (ten tabs: tighter, so none is cut short)
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a gold bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colours go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {
                ImGui::PushStyleColor(ImGuiCol_Tab, THEME_HOVER);
                ImGui::PushStyleColor(ImGuiCol_TabHovered, THEME_HOVER);
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = 8;  // (no Prelaunch in game: Controls, the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool shown = g_tab == t.id;  // (selected: light gold text and the underline; others quiet)
            ImGui::PushStyleColor(ImGuiCol_Text, shown || lit ? THEME_GOLD_BRIGHT : THEME_QUIET);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(lit ? 4 : 2);
            if (open) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 3 * scale > 2 ? 3 * scale : 2, in = (b.x - a.x) * 0.12f;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + in, b.y - h), ImVec2(b.x - in, b.y), THEME_GOLD_U32);
            }
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            if (lit) {
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float h = 4 * scale > 2 ? 4 * scale : 2;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2, b.y - h), ImVec2(b.x - 2, b.y),
                                                          THEME_GOLD_U32);  // (the menu's gold)
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                g_tab = t.id;
                ImGui::Spacing();
                // The page panel: the rest of the window (no hint line), reaching a little into the window's bottom
                // padding (ImGui clips a child at half the parent's padding), with its own inner margin so rows, headings
                // and tables don't touch its edges or the scrollbar. (User 2026-11, 1440p screenshots: rows flush on
                // the left, the bindings table up to the scrollbar, a wide empty strip under the panel.)
                float hint_h = ImGui::GetFontSize() * 1.6f;  // (the hint row under the page, and the gap above it)
                float page_h = ImGui::GetContentRegionAvail().y + ImGui::GetCurrentWindow()->WindowPadding.y * 0.45f - hint_h -
                               ImGui::GetStyle().ItemSpacing.y;
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale, 12 * scale));
                ImGui::BeginChild("##page", ImVec2(0, page_h), ImGuiChildFlags_AlwaysUseWindowPadding,
                                  ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls, Warp): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8 || t.id == 4)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(); break;
                case 1: tab_audio(); break;
                case 2:
                    if (game_in_play()) save_editor_draw(scale);
                    else ImGui::TextDisabled("Load a save file and get into the game to edit it.");
                    break;
                case 3: rando_tab_draw(scale); break;
                case 4: if (warp_tab_draw(scale)) set_open(false); break;
                case 5: cheats_draw(scale); break;
                case 6: tab_game(); break;
                case 7: tab_cosmetics(); break;
                case 8: tab_about(); break;
                case 9: tab_quit(scale, in_game); break;
                case 10: launcher_mods_tab(scale); break;
                case 11: tab_debug(); break;
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                ImGui::EndChild();
                {  // the hint row (right): A Select, B Back - the controller's own words, or the keys
                    const char *keys[2] = {has_pad ? bind_pad_label(fb.confirm, fam) : "Enter",
                                           has_pad ? bind_pad_label(fb.back, fam) : "Esc"};
                    const char *what[2] = {"Select", "Back"};
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    ImFont *font = ImGui::GetFont();
                    float fsz = ImGui::GetFontSize() * 0.8f, ch = hint_h * 0.62f, sp = 8 * scale, gap = 22 * scale;
                    float wsum = 0, cw[2], tw[2];
                    for (int i = 0; i < 2; i++) {
                        ImVec2 ts = font->CalcTextSizeA(fsz * 0.85f, FLT_MAX, 0, keys[i]);
                        cw[i] = ts.x + ch * 0.55f < ch * 1.3f ? ch * 1.3f : ts.x + ch * 0.55f;
                        tw[i] = font->CalcTextSizeA(fsz, FLT_MAX, 0, what[i]).x;
                        wsum += cw[i] + sp + tw[i] + (i ? 0 : gap);
                    }
                    ImVec2 c = ImGui::GetCursorScreenPos();
                    float x = c.x + ImGui::GetContentRegionAvail().x - wsum, cy = c.y + hint_h * 0.5f;
                    for (int i = 0; i < 2; i++) {
                        theme_key_chip(dl, font, fsz * 0.85f, ImVec2(x, cy - ch * 0.5f), ch, keys[i]);
                        x += cw[i] + sp;
                        dl->AddText(font, fsz, ImVec2(x, cy - fsz * 0.55f), THEME_TEXT_U32, what[i]);
                        x += tw[i] + gap;
                    }
                }
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first(false);  // (a page without option rows: nothing took it)
        ImGui::EndTabBar();
    }
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// --upscaler-overlay (main.c): output and render resolutions, the upscaler and its quality, and what it did this frame
extern "C" bool g_upscaler_overlay;
#ifndef __APPLE__
extern "C" const char *ups_overlay_line(void);  // nvn/vulkan/upscale.c
#endif
static void upscaler_overlay_draw(ImGuiIO &io, float scale, double tw, double th) {
    (void)io;
    ImGui::SetNextWindowPos(ImVec2(16 * scale, 16 * scale), 0, ImVec2(0, 0));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##upscaler_overlay", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                              ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing |
                                              ImGuiWindowFlags_NoSavedSettings);
    float sx, sy;
    renderer_get_scale(&sx, &sy);
    int u = g_settings.upscaler, eff = u;  // (eff: what scales the image - differs from u when a temporal upscaler is unavailable)
#ifndef __APPLE__
    eff = ups_effective_upscaler();
#endif
    auto up_name = [](int x) {
        if (x == UPSCALE_INTEGER) return "Integer Scaling";
        return x == UPSCALE_BILINEAR ? "None (bilinear)" : x == UPSCALE_METALFX ? "MetalFX" : x == UPSCALE_FSR1 ? "AMD FSR 1"
               : x == UPSCALE_FSR3 ? "AMD FSR 3" : x == UPSCALE_FSR4 ? "AMD FSR 4" : x == UPSCALE_DLSS ? "NVIDIA DLSS"
               : x == UPSCALE_XESS ? "Intel XeSS" : "?";
    };
    const char *qual[UPQ_N] = {ups_native_name(u), "Quality", "Balanced", "Performance", "Ultra Performance"};
    int q = u == UPSCALE_XESS ? g_settings.xess_quality : g_settings.ups_quality;
    if (q < 0 || q >= UPQ_N) q = UPQ_QUALITY;
    ImGui::SetWindowFontScale(0.6f);
    const char *why = NULL, *ran = NULL;
#ifndef __APPLE__
    if (UPSCALE_TEMPORAL(u)) why = ups_status(u);
    ran = ups_overlay_line();
#endif
    float col = ImGui::CalcTextSize("Upscaler").x + ImGui::GetStyle().ItemSpacing.x * 3;  // (the values' column)
    auto row = [col](const char *k, const char *v) {
        ImGui::TextDisabled("%s", k);
        ImGui::SameLine(col);
        ImGui::TextUnformatted(v);
    };
    char b[64];
    snprintf(b, sizeof b, "%.0f x %.0f", tw, th);
    row("Target", b);
    snprintf(b, sizeof b, "%.0f x %.0f", 1920.0 * sx, 1080.0 * sy);
    row("Render", b);
    if (eff != u) {
        snprintf(b, sizeof b, "%s (fallback)", up_name(eff));
        row("Upscaler", b);
        row("Chosen", up_name(u));  // (not available: the reason is below)
    } else row("Upscaler", up_name(u));
#ifdef _WIN32
    if (UPSCALE_TEMPORAL(u)) row("Quality", qual[q]);  // (it still sets the render size under the fallback)
#elif defined(FSR3_NATIVE_LINUX)
    if (u == UPSCALE_FSR3 && ups_native_fsr3_supported()) row("Quality", qual[q]);
#endif
    if (ran && *ran) row("Running", ran);
    if (why && *why) ImGui::TextWrapped("%s", why);
    ImGui::End();
}

// Upscalers: --upscaler-overlay (g_upscaler_overlay, main.c) keeps this running to draw upscaler_overlay_draw() even when no other
// overlay is shown.
#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load();
    bool show_debug = !open && fe3h_debug_overlay_visible() && fe3h_debug_epoch();
    bool inv = !open && inventory_overlay_wanted();
    bool trk = !open && tracker_overlay_wanted();
    bool chaos = !open && chaos_overlay_wanted();
    bool kbd = g_kbd.load() == 1;
    if (!open && !kbd && !g_settings.show_fps && !inv && !trk && !chaos && !g_upscaler_overlay && !show_debug) {
        if (g_inited) {
            pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock);
            ImGui::SetCurrentContext(g_ctx);
            if (ImGui::GetMouseCursor() != ImGuiMouseCursor_Arrow) {  // closed while over a corner: restore the arrow now, not on the next overlay frame
                ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);
                requested_cursor.store(ImGuiMouseCursor_Arrow);
            }
        }
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // the start screen's size (launcher.mm ui_scale: 1 at 1080 lines, half the growth above) and body text
    // (ui_body_px; the menu font at its 39 px grew with the height until 0.2.2: 52 px at 1440p)
    float scale = ui_scale((float)th);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = ui_body_px((float)th) / (g_menu_font ? g_menu_font->FontSize : 39.0f);

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
#ifndef __APPLE__
    if (kbd && kor_fonts_wanted()) {  // name entry in Korean, fonts built without Hangul: rebuild them with it
        io.Fonts->Clear();
        load_fonts(io);
        ImGui_ImplVulkan_CreateFontsTexture();  // (waits for the GPU, replaces the old font texture)
    }
#endif
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ui_nav_repeat(io, ui_text_busy());
    ImGui::NewFrame();
    if (!open) ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);  // (the corner zones are gone with the menu: no stale resize cursor)

    if (g_settings.show_fps) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.5f);
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::Text("%.0f fps", io.Framerate);
        ImGui::End();
    }

    if (show_debug) debug_overlay(io, scale);
    if (g_upscaler_overlay) upscaler_overlay_draw(io, scale, tw, th);

    if (trk) tracker_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (chaos) chaos_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    if (inv) {
        inventory_overlay_draw(io.DisplaySize, g_font_big ? g_font_big : ImGui::GetFont());
    }

    if (open) {
        // dim the game behind the menu (off: the game stays fully visible)
        if (g_settings.bg_dim)
            ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 110));
        const float min_w = fminf(900.f * scale, io.DisplaySize.x), min_h = fminf(520.f * scale, io.DisplaySize.y);
        static ImVec2 last_disp;
        bool display_changed = last_disp.x != io.DisplaySize.x || last_disp.y != io.DisplaySize.y;
        if (display_changed) {
            float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;
            if (g_menu_relative_size.x > 0) {
                w = ImClamp(g_menu_relative_size.x * io.DisplaySize.x, min_w, io.DisplaySize.x);
                h = ImClamp(g_menu_relative_size.y * io.DisplaySize.y, min_h, io.DisplaySize.y);
            }
            g_menu_size = ImVec2(w, h);
            g_menu_pos = g_menu_moved
                ? ImVec2(g_menu_relative_pos.x * io.DisplaySize.x, g_menu_relative_pos.y * io.DisplaySize.y)
                : ImVec2((io.DisplaySize.x - w) * 0.5f, (io.DisplaySize.y - h) * 0.5f);
            // Fit the whole panel after a drawable change. Preserve the saved fractions for the next refit.
            g_menu_pos.x = ImClamp(g_menu_pos.x, 0.f, io.DisplaySize.x - g_menu_size.x);
            g_menu_pos.y = ImClamp(g_menu_pos.y, 0.f, io.DisplaySize.y - g_menu_size.y);
            last_disp = io.DisplaySize;
        }
        ImGui::SetNextWindowPos(g_menu_pos, ImGuiCond_Always);
        ImGui::SetNextWindowSize(g_menu_size, ImGuiCond_Always);
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        theme_trim(scale);
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // header as on the start screen's Settings: the title, and a close X in the corner (B / Esc too). ("Title
        // screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home.)
        ImVec2 band_tl = ImGui::GetCursorScreenPos();  // header row's top-left (the drag band runs from the window top down through it)
        float band_h = 0;                              // the title-row height, in screen px
        ImVec2 x_min;                                  // the close X's screen rect (excluded from the band)
        float x_size = 0;
        ImGui::PushFont(g_font_big);
        ImGui::TextColored(THEME_HEADING, "Settings");
        band_h = ImGui::GetTextLineHeight();
        g_menu_band_h = (band_tl.y + band_h) - g_menu_pos.y;  // window top edge down through the title row — clamp's upper bound
        ImGui::PopFont();
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            x_min = p, x_size = bx;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = hot ? THEME_GOLD_U32 : THEME_TEXT_DIM_U32;
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }
        // The header band (window top edge down through the title row; full content width minus the close X) moves the
        // window — NoMove stays on the window itself. A plain click does nothing: IsMouseDragging(0) has a movement threshold.
        // The hit test runs only on the press frame (IsMouseClicked): a drag started elsewhere must not activate when the
        // cursor later passes over the band while the button is still down.
        {
            ImVec2 mouse = io.MousePos;
            bool over_x = x_size > 0 && x_min.x <= mouse.x && mouse.x < x_min.x + x_size &&
                          x_min.y <= mouse.y && mouse.y < x_min.y + x_size;
            float band_w = ImGui::GetWindowWidth() - 2 * ImGui::GetStyle().WindowPadding.x;
            float band_top = g_menu_pos.y;  // window's exact top edge: grabbable from the very top
            bool in_band = !over_x && band_tl.x <= mouse.x && mouse.x < band_tl.x + band_w &&
                           band_top <= mouse.y && mouse.y < band_tl.y + band_h;
            // LARECOMP_MENU_DRAG_DEBUG=1 (read here, once): draw the draggable header band as a translucent red rect — a
            // visual aid for manual testing; also enables the corner-zone squares below. Same rect as in_band above;
            // foreground list so it renders in front of all windows.
            static int header_dbg = -1;
            if (header_dbg < 0) header_dbg = getenv("LARECOMP_MENU_DRAG_DEBUG") != NULL;
            if (header_dbg) {
                ImDrawList *dbg = ImGui::GetForegroundDrawList();
                const ImU32 red = IM_COL32(255, 0, 0, 100);  // translucent fill, no border
                dbg->AddRectFilled(ImVec2(band_tl.x, band_top), ImVec2(x_min.x, band_tl.y + band_h), red);
            }
            static ImVec2 grab_off;  // cursor - window pos at press (no jump on drag start)
            static bool dragging = false;
            if (display_changed || !ImGui::IsMouseDown(0)) dragging = false;
            else if (!dragging && ImGui::IsMouseClicked(0) && in_band) { dragging = true, grab_off = ImVec2(mouse.x - g_menu_pos.x, mouse.y - g_menu_pos.y); }
            if (dragging && ImGui::IsMouseDragging(0)) {
                g_menu_pos.x = mouse.x - grab_off.x;  // on-screen invariant via the shared clamp below: title bar stays
                g_menu_pos.y = mouse.y - grab_off.y;  // visible, >=30% of the width in view (never lost off-screen)
                g_menu_pos = clamp_menu_in_view(g_menu_pos, g_menu_size);
                g_menu_relative_pos = ImVec2(g_menu_pos.x / io.DisplaySize.x, g_menu_pos.y / io.DisplaySize.y);
                g_menu_moved = true;
            }
        }

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        // Corner drag-resize: four invisible hit zones, side 24*scale, at the window's exact corners — a manual
        // hit test on screen rects after End(), no widgets/IDs, so nothing steals nav or focus. The dragged corner
        // follows the cursor (grab offset at press); the opposite corner stays fixed; size and position update
        // together, clamped to [min_w/min_h, display], then through clamp_menu_in_view — the same shared on-screen
        // invariant as the header drag. A plain click does nothing: IsMouseDragging(0) has a movement threshold. The
        // zones sit inside the window padding (28/24*scale), clear of the header band, tabs and rows. Like the header
        // band above, the hit test runs only on the press frame (IsMouseClicked): a drag started elsewhere must not
        // activate when the cursor later passes over a zone while the button is still down.
        {
            float z = 24.f * scale;
            ImVec2 tl = g_menu_pos, br = ImVec2(g_menu_pos.x + g_menu_size.x, g_menu_pos.y + g_menu_size.y);
            // LARECOMP_MENU_DRAG_DEBUG=1 (read here, once): draw the four hit zones as translucent red squares — a
            // visual aid for manual testing; also enables the header-band rect above. Same rects as in_zone() below;
            // foreground list so they render in front of all windows.
            static int corner_dbg = -1;
            if (corner_dbg < 0) corner_dbg = getenv("LARECOMP_MENU_DRAG_DEBUG") != NULL;
            if (corner_dbg) {
                ImDrawList *dbg = ImGui::GetForegroundDrawList();
                const ImU32 red = IM_COL32(255, 0, 0, 100);  // translucent fill, no border
                dbg->AddRectFilled(tl, ImVec2(tl.x + z, tl.y + z), red);
                dbg->AddRectFilled(ImVec2(br.x - z, tl.y), ImVec2(br.x, tl.y + z), red);
                dbg->AddRectFilled(ImVec2(tl.x, br.y - z), ImVec2(tl.x + z, br.y), red);
                dbg->AddRectFilled(ImVec2(br.x - z, br.y - z), br, red);
            }
            ImVec2 mouse = io.MousePos;
            auto in_zone = [&](ImVec2 c) { return c.x <= mouse.x && mouse.x < c.x + z && c.y <= mouse.y && mouse.y < c.y + z; };
            int corner = -1;  // 0=TL, 1=TR, 2=BL, 3=BR
            // in_zone() takes the zone's TOP-LEFT anchor — for BR that is (br.x-z, br.y-z), the same rect the debug draw uses.
            if (in_zone(tl)) corner = 0;
            else if (in_zone(ImVec2(br.x - z, tl.y))) corner = 1;
            else if (in_zone(ImVec2(tl.x, br.y - z))) corner = 2;
            else if (in_zone(ImVec2(br.x - z, br.y - z))) corner = 3;
            if (display_changed || !ImGui::IsMouseDown(0)) g_resize_corner = -1;
            else if (g_resize_corner < 0 && ImGui::IsMouseClicked(0) && corner >= 0) {
                // Capture the CURRENT geometry as-is — a plain click must not move or resize anything. The fixed
                // corner is the window's real opposite corner, so on the first drag frame sz = fixed - p equals the
                // current size plus/minus the cursor movement: no phantom span even when that corner is parked
                // off-screen (a header drag can leave pos.y up to d.y - band_h). Growth toward the display cap and
                // the in-view invariant are handled continuously by the drag path below.
                g_resize_corner = corner;
                ImVec2 cpos = corner == 0 ? tl : corner == 1 ? ImVec2(br.x, tl.y) : corner == 2 ? ImVec2(tl.x, br.y) : br;
                g_resize_off = ImVec2(mouse.x - cpos.x, mouse.y - cpos.y);
                g_resize_fixed = corner == 0 ? br : corner == 1 ? ImVec2(tl.x, br.y) : corner == 2 ? ImVec2(br.x, tl.y) : tl;
            }
            if (g_resize_corner >= 0 && ImGui::IsMouseDragging(0)) {
                ImVec2 p = ImVec2(mouse.x - g_resize_off.x, mouse.y - g_resize_off.y);  // the dragged corner's target screen pos
                float fx = g_resize_fixed.x, fy = g_resize_fixed.y;
                // Pre-clamp p against the minimum size relative to the fixed corner: the size clamp below caps SIZE
                // only, so at min size an unclamped p would keep driving g_menu_pos and slide the whole window with the cursor.
                float mw = min_w, mh = min_h;
                if (g_resize_corner == 0) { p.x = ImMin(p.x, fx - mw); p.y = ImMin(p.y, fy - mh); }        // TL; BR fixed
                else if (g_resize_corner == 1) { p.x = ImMax(p.x, fx + mw); p.y = ImMin(p.y, fy - mh); }    // TR; BL fixed
                else if (g_resize_corner == 2) { p.x = ImMin(p.x, fx - mw); p.y = ImMax(p.y, fy + mh); }    // BL; TR fixed
                else { p.x = ImMax(p.x, fx + mw); p.y = ImMax(p.y, fy + mh); }                              // BR; TL fixed
                switch (g_resize_corner) {
                case 0:  // TL follows the cursor; BR stays fixed
                    g_menu_pos = ImVec2(p.x, p.y);
                    g_menu_size = ImVec2(fx - p.x, fy - p.y);
                    break;
                case 1:  // TR; BL stays fixed
                    g_menu_pos = ImVec2(fx, p.y);
                    g_menu_size = ImVec2(p.x - fx, fy - p.y);
                    break;
                case 2:  // BL; TR stays fixed
                    g_menu_pos = ImVec2(p.x, fy);
                    g_menu_size = ImVec2(fx - p.x, p.y - fy);
                    break;
                default:  // BR; TL stays fixed
                    g_menu_pos = ImVec2(fx, fy);
                    g_menu_size = ImVec2(p.x - fx, p.y - fy);
                    break;
                }
                // Cap the size to [min, display] WITHOUT touching position: forcing pos fully in view here (the old
                // fit()) teleported a parked window on press / first drag frame. At the cap the opposite corner slides
                // with the cursor instead — continuous, and clamp_menu_in_view below keeps the shared invariant.
                g_menu_size.x = ImClamp(g_menu_size.x, mw, io.DisplaySize.x);
                g_menu_size.y = ImClamp(g_menu_size.y, mh, io.DisplaySize.y);
                // Shared on-screen invariant — both interaction paths provably satisfy it through one code path.
                g_menu_pos = clamp_menu_in_view(g_menu_pos, g_menu_size);
                g_menu_relative_pos = ImVec2(g_menu_pos.x / io.DisplaySize.x, g_menu_pos.y / io.DisplaySize.y);
                g_menu_relative_size = ImVec2(g_menu_size.x / io.DisplaySize.x, g_menu_size.y / io.DisplaySize.y);
                g_menu_moved = true;
            }
            if (corner >= 0)
                ImGui::SetMouseCursor(corner == 0 || corner == 3 ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeNESW);
            else
                ImGui::SetMouseCursor(ImGuiMouseCursor_Arrow);  // (applied to the OS at end of frame: no stale resize cursor)
        }
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    requested_cursor.store(ImGui::GetMouseCursor());  // after the last SetMouseCursor of this frame
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd,  // inside the window image's rendering
                                    (VkPipeline)(uintptr_t)vk_imgui_pipeline());
#endif
}
