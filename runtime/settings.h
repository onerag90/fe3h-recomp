// User settings (larecomp.ini next to the executable's working directory), edited from the in-game menu.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { VSYNC_AUTO, VSYNC_ON, VSYNC_OFF };
enum { ASPECT_UNLOCKED = 0, ASPECT_ORIGINAL = 1 };
enum { RES_MATCH = 0, /* 1..8 = 1x..8x */ RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12,
       RES_S150 = 13, RES_S200 = 14 /* 150% / 200% of the display: supersampled, shrunk to the window */ };
// (11 was 67% of the display: larecomp.ini "67%" now loads as RES_Q75)
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* Windows: AMD FSR 1 */,
       // Windows temporal upscalers (runtime/nvn/vulkan/upscale.c)
       UPSCALE_FSR3 = 3, UPSCALE_FSR4 = 4, UPSCALE_DLSS = 5, UPSCALE_XESS = 6,
       UPSCALE_INTEGER = 7 };
#define UPSCALE_TEMPORAL(u) ((u) == UPSCALE_FSR3 || (u) == UPSCALE_FSR4 || (u) == UPSCALE_DLSS || (u) == UPSCALE_XESS)
// the temporal upscalers' quality modes: the render size as a share of the display (ups_quality_scale)
enum { UPQ_NATIVE = 0 /* DLAA / native AA */, UPQ_QUALITY, UPQ_BALANCED, UPQ_PERFORMANCE, UPQ_ULTRA, UPQ_N };
// UPQ_NATIVE's name in the selected upscaler's quality menu.
static inline const char *ups_native_name(int upscaler) {
    if (upscaler == UPSCALE_XESS) return "AA";
    return upscaler == UPSCALE_DLSS ? "Native (DLAA)" : UPSCALE_TEMPORAL(upscaler) ? "Native AA" : "Native";
}
static inline double ups_quality_scale(int q) {
    static const double s[UPQ_N] = {1.0, 1.0 / 1.5, 1.0 / 1.7, 0.5, 1.0 / 3.0};  // (AMD's / NVIDIA's ratios)
    return q >= 0 && q < UPQ_N ? s[q] : s[UPQ_QUALITY];
}
static inline double ups_quality_scale_for(int upscaler, int q) {
    if (upscaler != UPSCALE_XESS) return ups_quality_scale(q);
    static const double s[UPQ_N] = {1.0, 1.0 / 1.7, 0.5, 1.0 / 2.3, 1.0 / 3.0};
    return q >= 0 && q < UPQ_N ? s[q] : s[UPQ_QUALITY];
}
#ifdef __APPLE__
#define UPSCALE_SHARP UPSCALE_METALFX  // each OS's non-bilinear upscaler (the default)
#else
#define UPSCALE_SHARP UPSCALE_FSR1
#endif
enum { AA_OFF = 0, AA_SMAA = 1 };
// Sharpening of the final image (AMD FSR 1's RCAS), on every path to the window: after an FSR upscale, on its own at
// the window's size, and after the shrink when rendering above it (runtime/nvn/vulkan/exec.c post_process)
enum { SHARP_OFF = 0, SHARP_LOW = 1, SHARP_DEFAULT = 2, SHARP_HIGH = 3 };
// Draws whose shaders are still being built: skipped (OFF: pop-in), or waited for up to 4 ms a frame (BALANCED) or
// up to 50 ms a frame (FULL): runtime/nvn/vulkan/exec.c wait_built
enum { SHADER_WAIT_OFF = 0, SHADER_WAIT_BALANCED = 1, SHADER_WAIT_FULL = 2 };
enum { MOUSE_CAM_OFF = 0, MOUSE_CAM_HOLD = 1, MOUSE_CAM_ALWAYS = 2 };  // mouse_cam (runtime/hle/input.c)
enum { PROMPTS_AUTO = 0, PROMPTS_NINTENDO = 1, PROMPTS_XBOX = 2, PROMPTS_PLAYSTATION = 3 };
// The start screen's update check (runtime/updater.c): asked once, then on or off (Settings > Game files)
enum { UPDATE_ASK = 0, UPDATE_ON = 1, UPDATE_OFF = 2 };
enum { CHAOS_LETTERS_OFF = 0, CHAOS_LETTERS_EXPLORED = 1, CHAOS_LETTERS_MAP = 2 /* explored, all with the Map */ };
// System language served to the game (runtime/services/am.c GetDesiredLanguage, services/hid_set.c GetLanguageCode):
// the game picks its text language from it, as it would from the Switch's own system setting. LANG_AUTO follows the
// host locale ($LC_ALL / $LC_MESSAGES / $LANG); the rest are the codes of the languages the game has text for.
enum { LANG_AUTO = 0, N_LANGUAGES = 15 };
extern const char *const g_language_codes[N_LANGUAGES];  // what the game is told: "ja", "en-US", "en-GB", ...
extern const char *const g_language_names[N_LANGUAGES];  // for the menu ("Auto", "Japanese", ..., "Spanish")

typedef struct {
    int aspect;          // ASPECT_*: unlocked = fill the window (wider/taller views), original = 16:9 with bars
    bool fullscreen;
    int res_mode;        // RES_MATCH, 1..4 (N x the Switch's 1080p), RES_DYNAMIC, RES_Q75/50/25 (share of the display)
    int upscaler;        // UPSCALE_*: how a lower internal resolution reaches the window (MetalFX: macOS, FSR 1: Windows)
    int ups_quality;     // UPQ_*: FSR 3 / 4, DLSS: the render size (in place of res_mode while one of them is chosen)
    int xess_quality;    // UPQ_*: Intel XeSS keeps its own quality choice
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    int anisotropy;      // 0 = Off (game's own), or 2 / 4 / 8 / 16x anisotropic filtering override on mipmapped color textures
#ifdef _WIN32
    bool monastery_npc_detail;  // prefer the most detailed mesh for active Monastery NPCs
#endif
    int sharpness;       // SHARP_*: sharpening of the final image (Vulkan; macOS: MetalFX's own)
    int shader_wait;     // SHADER_WAIT_*: draws wait for shaders still building (no pop-in) or are skipped
    float volume;        // master volume, 1 = 100%
    bool reverb;         // room reverb effect
    bool movie_audio;
    bool show_fps;
    int vsync;           // Vulkan presentation, independent of the game frame rate
    bool bg_dim;         // dim the game behind the in-game settings menu (menu.mm); default on
    bool dpad_move;      // the d-pad (and arrow keys) move Link like the stick
    bool rumble;         // controller vibration from the game (runtime/hle/input.c)
    int rumble_strength; // its intensity, percent (25 / 50 / 75 / 100)
    int mouse_cam;       // MOUSE_CAM_*: the mouse turns the camera (the right stick): off, while the right button is
                         // held, or always (cursor hidden; left / right click = A / B)
    float mouse_sens;    // mouse camera speed, 1 = default
    bool mouse_invert;   // mouse camera: up and down swapped
    bool pad_menu_combo; // the controller's Back + Start opens the menu (Controls tab); Home / Guide always does
    bool move_360;       // analog movement in any direction (the game snaps the stick to 8): runtime/hle/qol.c
    bool blur_removal;   // no tilt-shift blur at the top / bottom of the screen
    bool hide_hero_icon; // no Hero Mode icon on the HUD
    bool mirror_mode;    // the world mirrored left to right (Gameplay tab): renderers + runtime/hle/input.c
    int language;        // LANG_AUTO or an index into g_language_codes: the game's text language
    int prompts;         // PROMPTS_*: button glyphs (auto = follow the controller SDL reports): runtime/nvn/texpatch.c
    bool inv_keys;       // randomizer: show every dungeon's keys on the pause menu's Items page
    bool tracker;        // randomizer: check tracker on the pause menu's Map page
    int chaos_letters;   // CHAOS_LETTERS_*: room-shuffle doorway letters on the dungeon map
    bool aspect_asked;   // the start screen's one-time "authentic 16:9 or unlocked?" question was answered
    bool menu_tip_seen;  // the start screen's one-time "how to open the menu" note was shown (first PLAY ever)
    bool smooth_portraits; // battle-map unit portraits: the diamond's edge from the game's smooth mask (exec.c draw_)
    bool output_ui;      // supported menus, text and HUD at output size (upscale.c ups_ui_requested); default off
    bool native_dynamic_res; // allow the game's built-in dynamic resolution scaling; default on
    int update_check;    // UPDATE_*: check git.onerag90.de for a newer release when the start screen opens
    // cheats (runtime/ui/cheats.mm), applied every frame while a save is loaded
    bool cheat_hearts;   // health kept full
    bool cheat_ammo;     // bombs / arrows / magic powder kept full (for the bags Link owns)
    bool cheat_rupees;   // rupees kept at 999
    bool cheat_hookshot; // hookshot latches onto any surface (Gameplay tab; runtime/hle/hookshot.c; seeds made with it: always)
    bool no_buff_drops;  // no Guardian Acorns / Pieces of Power (Gameplay tab; runtime/hle/qol.c; seeds made with it: always)
    // difficulty (runtime/ui/difficulty.mm)
    float diff_damage;   // damage taken multiplier (1 = normal)
    bool diff_ohko;      // any hit kills
    bool diff_hero;      // Hero Mode flag forced on in the loaded save (2x damage, no recovery hearts)
    // cosmetics (runtime/ui/cosmetics.mm; applied live by runtime/nvn/texpatch.c), never part of a seed
    int tunic;           // index into g_tunic_colours (0 = Default: the game's / the seed's own)
    int hearts;          // index into g_heart_colours (0 = Default red)
    char rando_seed[128];  // active randomizer seed (rando/<name>/), empty = vanilla
} Settings;

enum { N_TUNIC_COLOURS = 13, N_HEART_COLOURS = 9 };
extern const char *const g_tunic_colours[N_TUNIC_COLOURS];
extern const char *const g_heart_colours[N_HEART_COLOURS];

extern Settings g_settings;

typedef struct { int width, height; } OutputSize;
enum { OUTPUT_MAX_DIMENSION = 16384 };
OutputSize settings_output_size(void);  // {0, 0}: Automatic
void settings_set_output_size(OutputSize size);
bool settings_fullscreen(void);
void settings_set_fullscreen(bool fullscreen);

extern bool g_debug_enabled, g_debug_fresh_overlay, g_debug_overlay_detailed;
extern bool g_debug_auto_hitch, g_debug_event_timeline;
extern int g_debug_overlay_corner, g_debug_hitch_key, g_debug_hitch_threshold;

void settings_load(void);
void settings_save(void);
#ifdef _WIN32
bool settings_monastery_npc_detail_at_startup(void);
#endif
// Synthetic per-counter step in 614.4 MHz Switch GPU ticks (1.0 ms): stays well below the game's step-down
// thresholds while remaining non-zero so turning Native dynamic resolution off mid-game lets a lowered
// 3D render size recover back to 100%.
#define NATIVE_DRS_SYNTHETIC_STEP_TICKS 614400ull

typedef struct {
    bool initialized;
    bool synthetic;
    uint64_t frame;
    uint64_t ts;
} NativeDrsCounterState;

bool settings_native_dynamic_res_active(int effective_upscaler);
bool settings_native_drs_counter_tick(NativeDrsCounterState *st, uint64_t frame, uint64_t now_ticks,
                                      bool use_synthetic, uint64_t *out_ticks);

int settings_frame_rate(void);
void settings_set_frame_rate(int rate);
int settings_game_frame_rate(void);
int rt_fe3h_active_high_rate(void);  // -1 until the selected timing mode is active
int rt_fe3h_presented_frame_rate(void);  // the rate on the current screen (hle/framepace.c)
// The language code to serve the game ("es", "en-US", ...): the setting, or the host locale for LANG_AUTO
const char *settings_language(void);
// That code's name for the menu ("Spanish")
const char *settings_language_name(void);
