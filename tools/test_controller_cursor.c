// make test-controller-cursor (Linux). Drive the same event dispatch and idle sync as ui_run.
#include <SDL3/SDL.h>
#include <assert.h>
#include "settings.h"
#include "input_bind.h"

Settings g_settings;
int16_t g_bind_key[BIND_KEY_COUNT], g_bind_pad[BIND_PAD_COUNT];
void input_handle_event(SDL_Window *, const SDL_Event *);
void input_mouse_sync(SDL_Window *);
static SDL_Window *window;
static bool captured, rmb, focused = true;
SDL_Window *ui_window(void) { return window; }
void menu_apply_cursor(void) {}
bool menu_input_captured(void) { return captured; }
bool menu_handle_event(const SDL_Event *e) {
    if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F1) {
        captured = !captured;
        return true;
    }
    return captured;
}

// A dummy window has no compositor to grant focus or report physical buttons.
SDL_WindowFlags __wrap_SDL_GetWindowFlags(SDL_Window *w) {
    assert(w == window);
    return focused ? SDL_WINDOW_INPUT_FOCUS : 0;
}
SDL_MouseButtonFlags __wrap_SDL_GetMouseState(float *x, float *y) {
    assert(!x && !y);
    return rmb ? SDL_BUTTON_RMASK : 0;
}

static void check(SDL_Event event, bool visible) {
    if (event.type) input_handle_event(window, &event);
    else input_mouse_sync(window);
    assert(SDL_CursorVisible() == visible);
    assert(!SDL_GetWindowRelativeMouseMode(window));
}

static SDL_Event motion(int ms, float x, float y) {
    return (SDL_Event){.motion = {.type = SDL_EVENT_MOUSE_MOTION, .timestamp = SDL_MS_TO_NS(ms), .xrel = x, .yrel = y}};
}
static SDL_Event axis(int id, int value) {
    return (SDL_Event){.gaxis = {.type = SDL_EVENT_GAMEPAD_AXIS_MOTION, .axis = id, .value = value}};
}

int main(void) {
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
    assert(SDL_Init(SDL_INIT_VIDEO));
    window = SDL_CreateWindow("pointer", 320, 240, 0);
    assert(window);
    const SDL_Event press = {.gbutton = {.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN, .down = true}};
    const SDL_Event click = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT}};
    const SDL_Event menu = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_F1}};
    const SDL_Event sync = {0};
    g_settings.mouse_cam = MOUSE_CAM_HOLD;
    check(sync, true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, 1200), true);
    check(press, false);
    check((SDL_Event){.type = SDL_EVENT_GAMEPAD_BUTTON_UP}, false);

    // Noise cancels out. Separate gestures and intervening pad activity can't add up.
    check(motion(1, 2, 0), false);
    check(motion(2, -2, 0), false);
    check(motion(3, 2, 0), false);
    check(press, false);
    check(motion(4, 2, 0), false);
    check(motion(500, 1, 0), false);
    check(motion(550, 1, 0), false);
    check(motion(600, 1, 0), true);
    check(press, false);
    check(motion(700, 2, 2), false);
    check(motion(701, 0, 1), true);

    // A held stick or trigger can't reclaim the pointer on jitter or release.
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, -24000), false);
    check(click, true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, -23999), true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, -7900), true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, -8100), true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, 0), true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, -19000), false);
    check(click, true);
    check(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 15000), true);
    check(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 24000), false);
    check((SDL_Event){.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .y = 1}}, true);
    check(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 19000), true);
    check(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0), true);

    g_settings.mouse_cam = MOUSE_CAM_OFF;
    check(press, false);
    check(click, true);
    check(press, false);
    check(menu, true);
    check(press, true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, 0), true);
    check(menu, true);
    check(axis(SDL_GAMEPAD_AXIS_LEFTX, -19000), false);
    focused = false;
    check((SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_LOST}, true);
    check(press, true);
    focused = true;
    check((SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_GAINED}, true);

    // Don't explicitly show the pointer while switching to a right-button drag.
    g_settings.mouse_cam = MOUSE_CAM_HOLD;
    check(press, false);
    rmb = true;
    input_handle_event(window, &(SDL_Event){.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_RIGHT}});
    assert(SDL_GetWindowRelativeMouseMode(window) && !SDL_CursorVisible());
    rmb = false;
    check((SDL_Event){.button = {.type = SDL_EVENT_MOUSE_BUTTON_UP, .button = SDL_BUTTON_RIGHT}}, true);
    g_settings.mouse_cam = MOUSE_CAM_ALWAYS;
    input_mouse_sync(window);
    assert(SDL_GetWindowRelativeMouseMode(window));
    check(menu, true);
    input_handle_event(window, &menu);
    assert(SDL_GetWindowRelativeMouseMode(window));

    // Same reset hooks as runtime/main.c when returning to the launcher.
    input_handle_event(window, &press);
    extern void (*const __start_resets[])(void), (*const __stop_resets[])(void);
    for (void (*const *fn)(void) = __start_resets; fn < __stop_resets; fn++) (*fn)();
    assert(!SDL_GetWindowRelativeMouseMode(window) && SDL_CursorVisible());
    g_settings.mouse_cam = MOUSE_CAM_HOLD;
    check(sync, true);
    SDL_DestroyWindow(window);
    SDL_Quit();
}
