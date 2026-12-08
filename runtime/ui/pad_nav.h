// Controller navigation shared by the overlay menu (menu.mm) and the start screen (launcher.mm).
// From upstream LAS Recomp 99831c7, 619deb9 and 2f33c27, as small inline helpers (one copy per screen).
#pragma once
#include <SDL3/SDL.h>
#include <array>
#include <atomic>
#include <math.h>
#include <utility>
#include "../input_bind.h"
#include "imgui.h"
#include "imgui_internal.h"  // (ImGuiKey_Gamepad_BEGIN / END)

static inline bool is_face_button(int button) {
    return button >= SDL_GAMEPAD_BUTTON_SOUTH && button <= SDL_GAMEPAD_BUTTON_NORTH;
}

struct MenuFaceBindings {
    int confirm = SDL_GAMEPAD_BUTTON_EAST;
    int back = SDL_GAMEPAD_BUTTON_SOUTH;
};

static inline MenuFaceBindings face_bindings(bool remap = true) {
    if (remap) {
        int confirm = bind_prompt_host(BIND_A), back = bind_prompt_host(BIND_B);
        // Use a distinct face-button pair so the menus keep their navigation and recovery controls.
        if (is_face_button(confirm) && is_face_button(back) && confirm != back) return {confirm, back};
    }
    return {};
}

static inline std::array<ImGuiKey, 4> face_keys(MenuFaceBindings bindings) {
    std::array<ImGuiKey, 4> keys = {ImGuiKey_GamepadFaceRight, ImGuiKey_GamepadFaceDown,
                                    ImGuiKey_GamepadFaceLeft, ImGuiKey_GamepadFaceUp};
    // Swap the displaced keys too, so text entry and window navigation retain their other face buttons.
    std::swap(keys[SDL_GAMEPAD_BUTTON_EAST], keys[bindings.confirm]);
    int old_back = bindings.confirm == SDL_GAMEPAD_BUTTON_SOUTH ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH;
    std::swap(keys[old_back], keys[bindings.back]);
    return keys;
}

static inline ImGuiKey ui_pad_navigation_key(int button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// The left stick as one direction (0 left, 1 right, 2 up, 3 down, -1 none). Only the direction pushed furthest counts,
// pressed past half way and held until under 0.3: a tilt near the edge no longer flickers into many presses, and a push
// down that leans to one side no longer steps the row's value. held / x / y belong to the thread that feeds the stick
// events; ui_pad_release_all (maybe another thread) only asks for a reset, done by the next ui_stick_dir.
struct UiStick {
    int held = -1;
    float x = 0, y = 0;
    std::atomic<bool> reset{false};
};

// *was: the direction held before this event (after any reset), to release its keys
static inline int ui_stick_dir(UiStick &s, int axis, float v, int *was) {
    if (s.reset.exchange(false)) s.held = -1, s.x = s.y = 0;  // (released by the menu: a stale axis must not count)
    *was = s.held;
    if (axis == SDL_GAMEPAD_AXIS_LEFTX) s.x = v;
    else if (axis == SDL_GAMEPAD_AXIS_LEFTY) s.y = v;
    else return s.held;
    float ax = fabsf(s.x), ay = fabsf(s.y);
    int major = ax > ay ? (s.x < 0 ? 0 : 1) : (s.y < 0 ? 2 : 3);
    float mag = ax > ay ? ax : ay;
    int h = s.held;
    if (h >= 0) {
        float hm = h == 0 ? -s.x : h == 1 ? s.x : h == 2 ? -s.y : s.y;
        float other = h < 2 ? ay : ax;
        if (hm < 0.3f) h = -1;                            // (let go)
        else if (other > hm && other >= 0.5f) h = major;  // (the other way pushed further: it takes over)
    }
    if (h < 0) h = mag >= 0.5f && ax != ay ? major : -1;  // (a new press: clearly one way)
    return s.held = h;
}

// Before each ImGui frame of a menu: a held direction waits 0.4 s, then steps 8 times a second (ImGui's own 0.275 s and
// 20 a second ran past the row wanted). Typing keeps ImGui's (a held Backspace).
static inline void ui_nav_repeat(ImGuiIO &io, bool typing) {
    io.KeyRepeatDelay = typing ? 0.275f : 0.4f;
    io.KeyRepeatRate = typing ? 0.05f : 0.125f;
}

// Every key and controller input let go, in ImGui's eyes. Its releases can go missing (the menu closed, a rebind took
// them), and a key it still thinks is held repeats: the cursor kept scrolling until that button was pressed again.
static inline void ui_pad_release_all(ImGuiIO &io, UiStick &s) {
    s.reset = true;         // (pressed again by its next motion: ui_stick_dir)
    io.ClearEventsQueue();  // (presses / releases not applied yet: from before)
    io.ClearInputKeys();
    for (int k = ImGuiKey_Gamepad_BEGIN; k < ImGuiKey_Gamepad_END; k++)
        io.KeysData[k - ImGuiKey_NamedKey_BEGIN].AnalogValue = 0;
}

struct UiMenuPad {
    std::array<ImGuiKey, 4> faces = face_keys({});
    bool capturing = false;

    void sync(ImGuiIO &io, UiStick &stick, bool remap = true) {
        auto current = face_keys(face_bindings(remap));
        bool capture = bind_capture_active(NULL, NULL, NULL);
        // Capture can swallow releases, and Reset can remap a face button while it is still down.
        if (capture != capturing || current != faces) ui_pad_release_all(io, stick);
        faces = current;
        capturing = capture;
    }
};
