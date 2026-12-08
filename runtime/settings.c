#include "settings.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "hle.h"
#include "input_bind.h"
#include "paths.h"
#include "hle/cheatvm.h"
#include "debug/fe3h_debug.h"

bool g_debug_enabled, g_debug_fresh_overlay, g_debug_overlay_detailed;
bool g_debug_auto_hitch, g_debug_event_timeline;
int g_debug_overlay_corner = 2, g_debug_hitch_key = 8, g_debug_hitch_threshold = DEBUG_HITCH_DEFAULT_MS;

#define SETTINGS_FILE settings_file()

#ifdef _WIN32
static bool boot_monastery_npc_detail;

bool settings_monastery_npc_detail_at_startup(void) {
    return boot_monastery_npc_detail;
}
#endif

// LARECOMP_SETTINGS=<path>: another settings file (test runs never touch the player's fe3hrecomp.ini). LAS's
// larecomp.ini is moved over the first time.
static const char *settings_file(void) {
    const char *e = getenv("LARECOMP_SETTINGS");
    if (e && *e) return e;
    static bool moved;
    if (!moved) {
        moved = true;
        FILE *f = fopen("fe3hrecomp.ini", "r");
        if (f) fclose(f);
        else if (rename("larecomp.ini", "fe3hrecomp.ini") == 0) LOG("[settings] larecomp.ini is now fe3hrecomp.ini\n");
    }
    return "fe3hrecomp.ini";
}

// Upscalers: .ups_quality starts at Quality; .upscaler keeps this OS's default (AMD FSR 1 on Windows).
Settings g_settings = {
    .aspect = ASPECT_UNLOCKED,
    .fullscreen = false,
    .res_mode = 1,  // 1x: the Switch's 1080p (FE3H 0.1.3; "Match display" can cost a lot on 1440p / 4K screens)
    .volume = 1.0f,
    .reverb = true,
    .shader_wait = SHADER_WAIT_BALANCED,
    .mouse_cam = MOUSE_CAM_HOLD,
    .mouse_sens = 1.0f,
    .movie_audio = true,
    .rumble = true,
    .rumble_strength = 100,
    .show_fps = false,
    .vsync = VSYNC_AUTO,
    .bg_dim = true,
    .pad_menu_combo = true,
    .inv_keys = true,
    .tracker = true,
    .chaos_letters = CHAOS_LETTERS_MAP,
    .diff_damage = 1.0f,
    .upscaler = UPSCALE_SHARP,  // (MetalFX on macOS, AMD FSR 1 on Windows)
    .sharpness = SHARP_DEFAULT,
    .ups_quality = UPQ_QUALITY,
    .xess_quality = UPQ_QUALITY,
    .native_dynamic_res = true,
};

// The game's own text languages: its RomFS carries these per region (regionUS/USen|USes|USfr, regionEU/EUen|EUes|...,
// regionJP/JPja, regionKR/KRkr, regionTW/TWch, regionCN/CNch), and the game picks one from the system language it
// reads back (runtime/services/am.c), exactly as it does on the console. Codes as the Switch reports them.
// English comes in two versions: en-US reads the US text, en-GB the European one (the ENG_E folders, which
// translation mods such as the Russian one replace).
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "en-GB", "es", "es-419", "fr", "fr-CA", "de",
                                                   "it", "nl", "ru", "ko", "zh-CN", "zh-TW"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English (US)", "English (UK)", "Spanish (Spain)",
                                                   "Spanish (Latin America)", "French (France)", "French (Canada)",
                                                   "German", "Italian", "Dutch", "Russian", "Korean",
                                                   "Chinese (Simplified)", "Chinese (Traditional)"};

#ifdef __linux__
static const char *spanish_locale(const char *suffix) {
    if (*suffix != '_') return "es";
    const char *region = suffix + 1;
    size_t len = strcspn(region, ".@");
    static const char *const latin_american[] = {
        "419", "AR", "BO", "CL", "CO", "CR", "CU", "DO", "EC", "GT", "HN",
        "MX", "NI", "PA", "PE", "PR", "PY", "SV", "US", "UY", "VE",
    };
    for (size_t i = 0; i < sizeof latin_american / sizeof *latin_american; i++)
        if (strlen(latin_american[i]) == len && !strncmp(region, latin_american[i], len)) return "es-419";
    return "es";
}
#endif

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es), en-US when it is none of the game's. Linux only:
// macOS / Windows apps get no locale variables from the system, so Auto is English there (pick one in settings).
static const char *host_language(void) {
#ifndef __linux__
    return "en-US";
#else
    const char *e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    char l[8] = {0};
    size_t n = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && n < sizeof l - 1; p++) l[n++] = *p;
    if (!strcmp(l, "es")) return spanish_locale(e + n);
    if (!strcmp(l, "fr") && strcspn(e + n, ".@") == 3 && !strncmp(e + n, "_CA", 3)) return "fr-CA";
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
                                                             {"de", "de"}, {"it", "it"}, {"fr", "fr"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].loc)) return map[i].code;
    if (!strcmp(l, "zh")) return e[n] == '_' && e[n + 1] == 'T' ? "zh-TW" : "zh-CN";  // (TW / HK: traditional)
    if (!strcmp(l, "en") && !strncmp(e + n, "_GB", 3)) return "en-GB";
    return "en-US";
#endif
}

const char *settings_language(void) {
    int i = g_settings.language;
    const char *c = i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
    static const char *logged;  // (one line per change: the language the game is given, for players' logs)
    if (c != logged) {
        logged = c;
        const char *name = "English";
        for (int k = 1; k < N_LANGUAGES; k++)
            if (!strcmp(c, g_language_codes[k])) name = g_language_names[k];
        LOG("[settings] language: %s (%s)%s\n", name, c, i > LANG_AUTO && i < N_LANGUAGES ? "" : ", from Auto");
    }
    return c;
}

const char *settings_language_name(void) {
    const char *c = settings_language();
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}

static void fe3h_settings(void) {
    // Fire Emblem: Three Houses: Link's Awakening's options stay off whatever an older settings file says (their hooks
    // patch that game's code and memory), and the game keeps its own 16:9 framing (no widescreen camera patch here).
    g_settings.aspect = ASPECT_ORIGINAL, g_settings.aspect_asked = true;
    g_settings.dpad_move = g_settings.move_360 = g_settings.blur_removal = g_settings.hide_hero_icon = false;
    g_settings.mirror_mode = g_settings.cheat_hearts = g_settings.cheat_ammo = g_settings.cheat_rupees = false;
    g_settings.cheat_hookshot = g_settings.no_buff_drops = g_settings.diff_ohko = g_settings.diff_hero = false;
    g_settings.diff_damage = 1.0f;
    g_settings.inv_keys = g_settings.tracker = false;
    g_settings.rando_seed[0] = 0;
}

static const char *const quality_names[UPQ_N] = {"native", "quality", "balanced", "performance", "ultra_performance"};

static int read_quality(const char *value, const char *native) {
    if (!strcmp(value, native)) return UPQ_NATIVE;
    for (int q = UPQ_QUALITY; q < UPQ_N; q++)
        if (!strcmp(value, quality_names[q])) return q;
    return UPQ_QUALITY;
}

static const char *quality_name(int q, const char *native) {
    if (q == UPQ_NATIVE) return native;
    return quality_names[q >= 0 && q < UPQ_N ? q : UPQ_QUALITY];
}

static uint32_t output_size_key;
static pthread_mutex_t settings_write_lock = PTHREAD_MUTEX_INITIALIZER;

OutputSize settings_output_size(void) {
    uint32_t key = __atomic_load_n(&output_size_key, __ATOMIC_RELAXED);
    return (OutputSize){(int)(key >> 16), (int)(key & 0xffff)};
}

void settings_set_output_size(OutputSize size) {
    uint32_t key = size.width > 0 && size.height > 0 && size.width <= OUTPUT_MAX_DIMENSION &&
                   size.height <= OUTPUT_MAX_DIMENSION ? (uint32_t)size.width << 16 | (uint32_t)size.height : 0;
    __atomic_store_n(&output_size_key, key, __ATOMIC_RELAXED);
}

bool settings_fullscreen(void) { return __atomic_load_n(&g_settings.fullscreen, __ATOMIC_RELAXED); }
void settings_set_fullscreen(bool fullscreen) {
    __atomic_store_n(&g_settings.fullscreen, fullscreen, __ATOMIC_RELAXED);
}

bool settings_native_dynamic_res_active(int effective_upscaler) {
    return !UPSCALE_TEMPORAL(effective_upscaler) &&
           __atomic_load_n(&g_settings.native_dynamic_res, __ATOMIC_RELAXED);
}

bool settings_native_drs_counter_tick(NativeDrsCounterState *st, uint64_t frame, uint64_t now_ticks,
                                      bool use_synthetic, uint64_t *out_ticks) {
    // Latch the mode once per presented frame so a mid-frame toggle never mixes real and synthetic timestamps.
    if (!st->initialized || st->frame != frame) {
        st->initialized = true;
        st->frame = frame;
        st->synthetic = use_synthetic;
        st->ts = now_ticks;
    } else if (st->synthetic) {
        st->ts += NATIVE_DRS_SYNTHETIC_STEP_TICKS;
    }
    if (!st->synthetic) return false;
    if (out_ticks) *out_ticks = st->ts;
    return true;
}

static OutputSize read_output_size(const char *value) {
    char *x, *end;
    long width = strtol(value, &x, 10);
    if (x == value || *x != 'x') return (OutputSize){0};
    long height = strtol(x + 1, &end, 10);
    if (*end || width <= 0 || height <= 0 || width > OUTPUT_MAX_DIMENSION || height > OUTPUT_MAX_DIMENSION)
        return (OutputSize){0};
    return (OutputSize){(int)width, (int)height};
}

static _Atomic int frame_rate = 60;
static bool present_interval_override;

int settings_frame_rate(void) {
    return atomic_load_explicit(&frame_rate, memory_order_relaxed);
}

int settings_game_frame_rate(void) {
    return present_interval_override ? 60 : settings_frame_rate();
}

void settings_set_frame_rate(int rate) {
    atomic_store_explicit(&frame_rate, rate, memory_order_relaxed);
}

void settings_load(void) {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    present_interval_override = getenv("LARECOMP_PRESENT_INTERVAL") != NULL;
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f) { fe3h_settings(); return; }
    char line[256];
    bool tip_key = false, aspect_key = false, res_v2 = false;
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[128] = "";
        // (a file saved by a Windows editor ends its lines in \r\n: the \r and trailing spaces would stay in the value;
        // and may start with a UTF-8 mark, which would end up in the first key)
        if ((uint8_t)line[0] == 0xEF && (uint8_t)line[1] == 0xBB && (uint8_t)line[2] == 0xBF) memmove(line, line + 3, strlen(line + 3) + 1);
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = 0;
        if (sscanf(line, " %63[^= ] = %127[^\n]", key, val) < 1) continue;
        if (!strcmp(key, "rando_seed")) {
            if (sscanf(line, " %63[^= ] = %127[^\n]", key, val) != 2) val[0] = 0;
            strlcpy(g_settings.rando_seed, val, sizeof g_settings.rando_seed);
            continue;
        }
        if (!strcmp(key, "aspect")) g_settings.aspect = !strcmp(val, "original") ? ASPECT_ORIGINAL : ASPECT_UNLOCKED;
        else if (!strcmp(key, "fullscreen")) settings_set_fullscreen(atoi(val) != 0);
        else if (!strcmp(key, "output_resolution")) settings_set_output_size(read_output_size(val));
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "show_fps")) g_settings.show_fps = atoi(val) != 0;
        else if (!strcmp(key, "vsync"))
            g_settings.vsync = !strcmp(val, "off") ? VSYNC_OFF : !strcmp(val, "on") ? VSYNC_ON : VSYNC_AUTO;
        else if (!strcmp(key, "frame_rate")) {
            int rate = atoi(val);
#ifndef __APPLE__
            if (rate == 90 || rate == 120) settings_set_frame_rate(rate);
            else
#endif
                settings_set_frame_rate(rate == 30 ? 30 : 60);
        }
        else if (!strcmp(key, "bg_dim")) g_settings.bg_dim = atoi(val) != 0;
        else if (!strcmp(key, "resolution_v2")) res_v2 = true;
        else if (!strcmp(key, "resolution")) {
            int n = atoi(val);
            g_settings.res_mode = !strcmp(val, "dynamic") ? RES_DYNAMIC : (!strcmp(val, "75%") || !strcmp(val, "67%")) ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 :
                                  !strcmp(val, "150%") ? RES_S150 : !strcmp(val, "200%") ? RES_S200 :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;  // (5x-8x were removed)
        }
        else if (!strcmp(key, "upscaler")) g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR
                                                                             : (!strcmp(val, "integer") || !strcmp(val, "nearest")) ? UPSCALE_INTEGER
#ifdef _WIN32
                                                                             : !strcmp(val, "fsr3") ? UPSCALE_FSR3 : !strcmp(val, "fsr4") ? UPSCALE_FSR4
                                                                             : !strcmp(val, "dlss") ? UPSCALE_DLSS : !strcmp(val, "xess") ? UPSCALE_XESS
#elif defined(FSR3_NATIVE_LINUX)
                                                                             : !strcmp(val, "fsr3") ? UPSCALE_FSR3
#endif
                                                                             : UPSCALE_SHARP;  // (metalfx / fsr1: this OS's)
        else if (!strcmp(key, "upscaler_quality"))
            g_settings.ups_quality = read_quality(val, "native");
        else if (!strcmp(key, "xess_quality")) g_settings.xess_quality = read_quality(val, "aa");
        else if (!strcmp(key, "sharpness"))
            g_settings.sharpness = !strcmp(val, "off") ? SHARP_OFF : !strcmp(val, "low") ? SHARP_LOW : !strcmp(val, "high") ? SHARP_HIGH : SHARP_DEFAULT;
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : AA_SMAA;  // ("fxaa": SMAA now)
        else if (!strcmp(key, "anisotropic_filtering")) {
            int n = atoi(val);
            g_settings.anisotropy = (n == 2 || n == 4 || n == 8 || n == 16) ? n : 0;
        }
#ifdef _WIN32
        else if (!strcmp(key, "monastery_npc_detail")) g_settings.monastery_npc_detail = !strcmp(val, "1");
#endif
        else if (!strcmp(key, "shader_wait")) g_settings.shader_wait = !strcmp(val, "off") ? SHADER_WAIT_OFF :
                                                                    !strcmp(val, "full") ? SHADER_WAIT_FULL : SHADER_WAIT_BALANCED;
        else if (!strcmp(key, "inv_keys")) g_settings.inv_keys = atoi(val) != 0;
        else if (!strcmp(key, "dpad_move")) g_settings.dpad_move = atoi(val) != 0;
        else if (!strcmp(key, "rumble")) g_settings.rumble = atoi(val) != 0;
        else if (!strcmp(key, "rumble_strength")) g_settings.rumble_strength = atoi(val);
        else if (!strcmp(key, "mouse_camera")) g_settings.mouse_cam = !strcmp(val, "off") ? MOUSE_CAM_OFF :
                                                                    !strcmp(val, "always") ? MOUSE_CAM_ALWAYS : MOUSE_CAM_HOLD;
        else if (!strcmp(key, "mouse_sensitivity")) {
            float v = (float)atof(val);
            g_settings.mouse_sens = v >= 0.25f && v <= 4.0f ? v : 1.0f;
        }
        else if (!strcmp(key, "mouse_invert")) g_settings.mouse_invert = atoi(val) != 0;
        else if (!strcmp(key, "pad_menu_combo")) g_settings.pad_menu_combo = atoi(val) != 0;
        else if (!strcmp(key, "move_360")) g_settings.move_360 = atoi(val) != 0;
        else if (!strcmp(key, "blur_removal")) g_settings.blur_removal = atoi(val) != 0;
        else if (!strcmp(key, "hide_hero_icon")) g_settings.hide_hero_icon = atoi(val) != 0;
        else if (!strcmp(key, "mirror_mode")) g_settings.mirror_mode = atoi(val) != 0;
        else if (!strcmp(key, "prompts")) g_settings.prompts = !strcmp(val, "nintendo") ? PROMPTS_NINTENDO : !strcmp(val, "xbox") ?
                                                              PROMPTS_XBOX : !strcmp(val, "playstation") ? PROMPTS_PLAYSTATION : PROMPTS_AUTO;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's codes; anything else: auto)
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(val, g_language_codes[i])) g_settings.language = i;
        }
        else if (!strcmp(key, "tracker")) g_settings.tracker = atoi(val) != 0;
        else if (!strcmp(key, "menu_tip_seen")) g_settings.menu_tip_seen = atoi(val) != 0, tip_key = true;
        else if (!strcmp(key, "aspect_asked")) g_settings.aspect_asked = atoi(val) != 0, aspect_key = true;
        else if (!strcmp(key, "smooth_portraits")) g_settings.smooth_portraits = atoi(val) != 0;
        else if (!strcmp(key, "output_ui")) g_settings.output_ui = atoi(val) != 0;
        else if (!strcmp(key, "native_dynamic_resolution"))
            g_settings.native_dynamic_res = !strcmp(val, "on") || !strcmp(val, "true") || atoi(val) != 0;
        else if (!strcmp(key, "update_check")) g_settings.update_check = !strcmp(val, "on") ? UPDATE_ON : !strcmp(val, "off") ? UPDATE_OFF : UPDATE_ASK;
        else if (!strcmp(key, "chaos_letters"))
            g_settings.chaos_letters = !strcmp(val, "off") ? CHAOS_LETTERS_OFF : !strcmp(val, "explored") ? CHAOS_LETTERS_EXPLORED : CHAOS_LETTERS_MAP;
        else if (!strcmp(key, "cheat_hearts")) g_settings.cheat_hearts = atoi(val) != 0;
        else if (!strcmp(key, "cheat_ammo")) g_settings.cheat_ammo = atoi(val) != 0;
        else if (!strcmp(key, "cheat_rupees")) g_settings.cheat_rupees = atoi(val) != 0;
        else if (!strcmp(key, "cheat_hookshot")) g_settings.cheat_hookshot = atoi(val) != 0;
        else if (!strcmp(key, "no_buff_drops")) g_settings.no_buff_drops = atoi(val) != 0;
        else if (!strcmp(key, "diff_damage")) g_settings.diff_damage = (float)atof(val);
        else if (!strcmp(key, "diff_ohko")) g_settings.diff_ohko = atoi(val) != 0;
        else if (!strcmp(key, "diff_hero")) g_settings.diff_hero = atoi(val) != 0;
        else if (!strcmp(key, "tunic")) { for (int i = 0; i < N_TUNIC_COLOURS; i++) if (!strcmp(val, g_tunic_colours[i])) g_settings.tunic = i; }
        else if (!strcmp(key, "hearts")) { for (int i = 0; i < N_HEART_COLOURS; i++) if (!strcmp(val, g_heart_colours[i])) g_settings.hearts = i; }
        else if (!strcmp(key, "debug_collect")) g_debug_enabled = atoi(val) != 0;
        else if (!strcmp(key, "debug_fresh_overlay")) g_debug_fresh_overlay = atoi(val) != 0;
        else if (!strcmp(key, "debug_overlay_mode")) g_debug_overlay_detailed = !strcmp(val, "detailed");
        else if (!strcmp(key, "debug_overlay_corner")) {
            const int corner = atoi(val);
            if (corner >= 0 && corner < 4) g_debug_overlay_corner = corner;
        }
        else if (!strcmp(key, "debug_hitch_key")) {
            const int keycode = atoi(val);
            if (keycode == 6 || keycode == 7 || keycode == 8 || keycode == 10 || keycode == 12) g_debug_hitch_key = keycode;
        }
        else if (!strcmp(key, "debug_event_timeline")) g_debug_event_timeline = atoi(val) != 0;
        else if (!strcmp(key, "debug_auto_hitch")) g_debug_auto_hitch = atoi(val) != 0;
        else if (!strcmp(key, "debug_hitch_threshold_ms")) {
            const int ms = atoi(val);
            if (ms >= DEBUG_HITCH_MIN_MS && ms <= DEBUG_HITCH_MAX_MS) g_debug_hitch_threshold = ms;
        }
        else if (cheatvm_settings_load(key, val)) {}  // cheat.<name>: runtime/hle/cheatvm.c
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c
    }
    fclose(f);
#ifdef _WIN32
    boot_monastery_npc_detail = g_settings.monastery_npc_detail;
    LOG("[settings] Monastery NPC mesh detail: %s in this session\n", boot_monastery_npc_detail ? "on" : "off");
#endif
    fe3h_debug_configure();
    if (!tip_key) g_settings.menu_tip_seen = true;  // (a settings file from before the note: not a first launch)
    if (!aspect_key) g_settings.aspect_asked = true;  // (likewise: the aspect ratio was chosen already)
    // Before 0.1.3 the resolution setting had no effect (everything rendered at 1080p), and "match" was the saved default:
    // such files start at 1x, the same image they had. Files written since mark that with resolution_v2.
    if (!res_v2 && g_settings.res_mode == RES_MATCH) g_settings.res_mode = 1;
    fe3h_settings();
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.rumble_strength < 25 || g_settings.rumble_strength > 100) g_settings.rumble_strength = 100;
    if (g_settings.volume > 2) g_settings.volume = 2;
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
}

// Upscalers: writes the same two keys.
void settings_save(void) {
    pthread_mutex_lock(&settings_write_lock);
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) {
        pthread_mutex_unlock(&settings_write_lock);
        LOG("[settings] cannot write %s\n", SETTINGS_FILE);
        return;
    }
    fprintf(f, "# " RT_APP_NAME " settings (edited from the in-game menu: F1, Esc, or Minus+Plus on a controller)\n");
    fprintf(f, "aspect = %s\n", g_settings.aspect == ASPECT_ORIGINAL ? "original" : "unlocked");
    fprintf(f, "fullscreen = %d\n", settings_fullscreen());
    OutputSize size = settings_output_size();
    if (size.width) fprintf(f, "output_resolution = %dx%d\n", size.width, size.height);
    else fputs("output_resolution = auto\n", f);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "vsync = %s\n", g_settings.vsync == VSYNC_OFF ? "off" : g_settings.vsync == VSYNC_ON ? "on" : "auto");
    fprintf(f, "frame_rate = %d\n", settings_frame_rate());
    fprintf(f, "bg_dim = %d\n", g_settings.bg_dim);
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_INTEGER ? "integer" :
               g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" :
               g_settings.upscaler == UPSCALE_FSR3 ? "fsr3" : g_settings.upscaler == UPSCALE_FSR4 ? "fsr4" :
               g_settings.upscaler == UPSCALE_DLSS ? "dlss" : g_settings.upscaler == UPSCALE_XESS ? "xess" : "bilinear");
    fprintf(f, "upscaler_quality = %s\n", quality_name(g_settings.ups_quality, "native"));
    fprintf(f, "xess_quality = %s\n", quality_name(g_settings.xess_quality, "aa"));
    {
        static const char *const sn[] = {"off", "low", "default", "high"};
        fprintf(f, "sharpness = %s\n", sn[g_settings.sharpness >= 0 && g_settings.sharpness <= 3 ? g_settings.sharpness : SHARP_DEFAULT]);
    }
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : "off");
    if (g_settings.anisotropy == 2 || g_settings.anisotropy == 4 || g_settings.anisotropy == 8 || g_settings.anisotropy == 16)
        fprintf(f, "anisotropic_filtering = %dx\n", g_settings.anisotropy);
    else
        fprintf(f, "anisotropic_filtering = off\n");
#ifdef _WIN32
    fprintf(f, "monastery_npc_detail = %d\n", g_settings.monastery_npc_detail);
#endif
    static const char *const waits[] = {"off", "balanced", "full"};
    fprintf(f, "shader_wait = %s\n", waits[g_settings.shader_wait % 3]);
    if (g_settings.res_mode == RES_DYNAMIC) fprintf(f, "resolution = dynamic\n");
    else if (g_settings.res_mode == RES_Q75) fprintf(f, "resolution = 75%%\n");
    else if (g_settings.res_mode == RES_Q25) fprintf(f, "resolution = 25%%\n");
    else if (g_settings.res_mode == RES_Q50) fprintf(f, "resolution = 50%%\n");
    else if (g_settings.res_mode == RES_S150) fprintf(f, "resolution = 150%%\n");
    else if (g_settings.res_mode == RES_S200) fprintf(f, "resolution = 200%%\n");
    else if (g_settings.res_mode >= 1 && g_settings.res_mode <= 8) fprintf(f, "resolution = %dx\n", g_settings.res_mode);
    else fprintf(f, "resolution = match\n");
    fprintf(f, "resolution_v2 = 1\n");
    fprintf(f, "inv_keys = %d\n", g_settings.inv_keys);
    fprintf(f, "dpad_move = %d\n", g_settings.dpad_move);
    fprintf(f, "rumble = %d\nrumble_strength = %d\n", g_settings.rumble, g_settings.rumble_strength);
    static const char *const mcams[] = {"off", "hold", "always"};
    fprintf(f, "mouse_camera = %s\nmouse_sensitivity = %.2f\nmouse_invert = %d\n", mcams[g_settings.mouse_cam % 3],
            g_settings.mouse_sens, g_settings.mouse_invert);
    fprintf(f, "pad_menu_combo = %d\n", g_settings.pad_menu_combo);
    fprintf(f, "move_360 = %d\nblur_removal = %d\nhide_hero_icon = %d\n", g_settings.move_360, g_settings.blur_removal,
            g_settings.hide_hero_icon);
    static const char *const prompts[] = {"auto", "nintendo", "xbox", "playstation"};
    fprintf(f, "prompts = %s\n", prompts[g_settings.prompts & 3]);
    fprintf(f, "mirror_mode = %d\n", g_settings.mirror_mode);
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "tracker = %d\n", g_settings.tracker);
    fprintf(f, "aspect_asked = %d\n", g_settings.aspect_asked);
    fprintf(f, "menu_tip_seen = %d\n", g_settings.menu_tip_seen);
    fprintf(f, "smooth_portraits = %d\n", g_settings.smooth_portraits);
    fprintf(f, "output_ui = %d\n", g_settings.output_ui);
    fprintf(f, "native_dynamic_resolution = %d\n", g_settings.native_dynamic_res);
    fprintf(f, "update_check = %s\n", g_settings.update_check == UPDATE_ON ? "on" : g_settings.update_check == UPDATE_OFF ? "off" : "ask");
    static const char *const letters[] = {"off", "explored", "map"};
    fprintf(f, "chaos_letters = %s\n", letters[g_settings.chaos_letters]);
    fprintf(f, "cheat_hearts = %d\ncheat_ammo = %d\ncheat_rupees = %d\n", g_settings.cheat_hearts, g_settings.cheat_ammo,
            g_settings.cheat_rupees);
    fprintf(f, "cheat_hookshot = %d\n", g_settings.cheat_hookshot);
    fprintf(f, "no_buff_drops = %d\n", g_settings.no_buff_drops);
    fprintf(f, "diff_damage = %.2f\ndiff_ohko = %d\ndiff_hero = %d\n", g_settings.diff_damage, g_settings.diff_ohko,
            g_settings.diff_hero);
    fprintf(f, "tunic = %s\nhearts = %s\n", g_tunic_colours[g_settings.tunic], g_heart_colours[g_settings.hearts]);
    fprintf(f, "debug_collect = %d\ndebug_fresh_overlay = %d\ndebug_overlay_mode = %s\ndebug_overlay_corner = %d\n",
            g_debug_enabled, g_debug_fresh_overlay, g_debug_overlay_detailed ? "detailed" : "simple", g_debug_overlay_corner);
    fprintf(f, "debug_hitch_key = %d\ndebug_event_timeline = %d\ndebug_auto_hitch = %d\ndebug_hitch_threshold_ms = %d\n",
            g_debug_hitch_key, g_debug_event_timeline, g_debug_auto_hitch, g_debug_hitch_threshold);
    bind_settings_save(f);
    cheatvm_settings_save(f);
    fprintf(f, "rando_seed = %s\n", g_settings.rando_seed);
    fclose(f);
    pthread_mutex_unlock(&settings_write_lock);
}
