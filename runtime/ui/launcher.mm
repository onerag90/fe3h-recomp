// Start screen, shown before the game boots (user 2026-10-08, styled after Dusklight's launcher): PLAY (with
// ‹ Vanilla / seed › picker), SETTINGS, QUIT, game-files status at the lower left. Nothing of the game ships with
// LAS Recomp: on first launch the user picks the folder with their own game files (v1.0.0), we check the main
// module's build id, copy the files and build the game's data image; PLAY stays disabled until that worked. The background is a frame of the game's own title movie (from the user's files) once extracted.
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Title screen" comes back here without leaving the process (runtime/main.c reboots the game).
#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <atomic>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "menu.h"
#include "option_rows.h"
#include "osk.h"
#include "pad_nav.h"
#include "theme.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
#endif
#include "imgui_impl_sdl3.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include "platform.h"
#include "paths.h"
#include "gamebuild.h"
#include "gamelib.h"
#include "romfs_build.h"
#include "mods.h"
#include "settings.h"
#include "updater.h"
#include "input_bind.h"
void controls_bindings_draw(float scale);  // ui/controls_ui.mm
void ui_window_init(void);
SDL_Window *ui_window(void);
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
uint64_t vk_imgui_pipeline(void);  // (0: ImGui's own; imgui_glue.cpp)
void vk_imgui_backend_shutdown(void);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
// runtime/nvn/vulkan/exec.c: Prepare Shaders (the precompile, test: with pipeline libraries on)
bool vk_prepare_available(void);
bool vk_prepare_start(const char *root);
void vk_prepare_cancel(void);
int vk_prepare_status(float *frac, int *done, int *total);
bool vk_prepare_was_done(void);
#endif
}
#ifdef __APPLE__
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

// (test) BGRA texture -> PNG (the game renderer's saver isn't up yet before the game boots)
static void save_png(id<MTLTexture> tex, const char *path) {
    size_t w = tex.width, h = tex.height;
    std::vector<uint8_t> px(w * h * 4);
    [tex getBytes:px.data() bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.data(), w, h, 8, w * 4, cs,
                                             kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {  // (NULL when the file can't be created, e.g. its folder isn't there: CFRelease(NULL) traps)
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    } else fprintf(stderr, "[launcher] can't write %s\n", path);
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

// Fire Emblem: Three Houses' program id (exefs/main.npdm): the game files are checked by it. Its romfs has nx/ at the top.
#define FE3H_PROGRAM_ID 0x010055D009F78000ull
#define ROMFS_MARKER "nx"
// The build id of 1.2.0's exefs/main (NSO header, 0x40; zeros after these 16 bytes): the version is checked by it, the
// program id is the same in every version. tools/patches.py's game-code patches need the same one.
static const uint8_t FE3H_MAIN_BUILD_ID[32] = {0x89, 0x04, 0x84, 0x49, 0xba, 0x23, 0x8c, 0x8c,
                                               0xf5, 0x65, 0x51, 0x8b, 0x83, 0xbf, 0x02, 0xd3};
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): beta_<n> until 1.0, then v<major>.<minor>.<patch>.
#define LARECOMP_VERSION "beta_4"
// This fork's own release version (the Makefile's release file names, the start screen's corner)
#define FE3H_VERSION "0.3.2"
extern "C" const char *launcher_version(void) { return FE3H_VERSION; }  // (for the log: runtime/main.c)

// ------------------------------------------------------------------ UI size
static ImFont *g_font_title, *g_font_menu, *g_font_small, *g_font_serif;
// Windows, popups and the Settings / Game Files pages (the title page's art follows the window's height instead): 1 at
// 1080 lines, then half the growth (1440p 1.17, 4K 1.5); below 1080 with the window. Until 0.2.2 they grew with the
// height from 720 lines up and were about twice the size they needed at 1440p. LARECOMP_UI_SCALE=<0.5..3> multiplies it.
static float ui_user(void) {
    static float user = -1;
    if (user < 0) {
        const char *e = getenv("LARECOMP_UI_SCALE");
        user = e && *e ? (float)atof(e) : 1;
        if (!(user >= 0.5f && user <= 3)) user = 1;
    }
    return user;
}
static float ui_base(float h) {
    float u = h / 1080.0f;
    return u > 1 ? 1 + (u - 1) * 0.5f : u;
}
// (menu.mm's in-game menu too, which declares these inside extern "C")
extern "C" float ui_scale(float h) { return ui_base(h) * ui_user(); }
// Body text in px: 27 x ui_scale where that is larger, else 0.2.2's size (39 px x h / 1080) up to 29 px. So the
// Steam Deck (800 lines: 29 px) and small windows keep 0.2.2's text, which was checked on a Deck, until a Deck has seen
// the new sizes (they'd be 20 px there); 1440p and up (seen at 1440p: 31 px) get the new ones; 1080p 29 px.
extern "C" float ui_body_px(float h) { return ui_user() * fmaxf(27.0f * ui_base(h), fminf(39.0f * h / 1080.0f, 29.0f)); }
// io.FontGlobalScale that makes the small font that size
static float ui_font(float h) { return ui_body_px(h) / (g_font_small ? g_font_small->FontSize : 13.0f); }

// A start-screen popup (the update question and window, the first PLAY's questions): width w at ui_scale 1, centred a
// little below the middle (clear of the title), text at the body size. popup_end closes it.
static bool popup_begin(const char *id, float w) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float u = ui_scale(ds.y);
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.6f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.9f, w * u), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(32 * u, 24 * u));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14 * u);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.03f, 0.04f, 0.05f, 0.94f));
    bool open = ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (open) {
        ImGui::SetWindowFontScale(ui_font(ds.y) / ImGui::GetIO().FontGlobalScale);  // (the title page's scale differs)
        ImGui::PushTextWrapPos(0);
    }
    return open;
}
static void popup_end(void) {
    ImGui::PopTextWrapPos();
    ImGui::EndPopup();
}
// A row of buttons sharing the popup's width (a single one: a third of it), centred, the first one the controller's
// default. Returns the one pressed, or -1. (In 0.2.1 they had fixed widths: three didn't fit the update window.)
static int popup_buttons(const char *const *labels, int n) {
    float u = ui_scale(ImGui::GetIO().DisplaySize.y), gap = 16 * u, avail = ImGui::GetContentRegionAvail().x;
    float bw = n > 1 ? (avail - (n - 1) * gap) / n : avail / 3, bh = ImGui::GetFrameHeight() + 12 * u;
    ImGui::Dummy(ImVec2(0, 10 * u));
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - n * bw - (n - 1) * gap) * 0.5f);
    int hit = -1;
    for (int i = 0; i < n; i++) {
        if (i) ImGui::SameLine(0, gap);
        if (ImGui::Button(labels[i], ImVec2(bw, bh))) hit = i;
        if (!i) ImGui::SetItemDefaultFocus();
    }
    return hit;
}

// ------------------------------------------------------------------ updates (runtime/updater.c)
// Asked once on the start screen (Settings > Game files changes it); when on, the newest release is looked up as the
// start screen opens, and a newer one offered in the lower right corner: "Update now" downloads, checks and installs
// it (Windows release folders), then restarts.
static bool g_update_popup;  // (the corner link was clicked: open the update window)

static void update_window(bool ask) {  // ask: the one-time question too (the main page)
    if (g_update_popup) ImGui::OpenPopup("##update"), g_update_popup = false;
    static bool test_run = getenv("LARECOMP_LAUNCHER_SHOT") || getenv("LARECOMP_LAUNCHER_AUTOPLAY");  // (no question in tests)
    if (ask && g_settings.update_check == UPDATE_ASK && !updater_no_check() && !test_run &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId))
        ImGui::OpenPopup("##updask");
    if (popup_begin("##updask", 820)) {  // the one-time question
        ImGui::TextColored(THEME_GOLD, "Check for updates?");
        ImGui::Spacing();
        ImGui::TextUnformatted(RT_APP_NAME " can look for a new version each time it starts, and install it for you.");
        ImGui::TextDisabled("It asks git.onerag90.de which version is the newest. That request carries your IP address and "
                            "this version number, as any download does; nothing else is sent. You can change this any time "
                            "in Settings > Game files.");
        static const char *const b[] = {"Yes, check for updates", "No thanks"};
        int hit = popup_buttons(b, 2), pick = hit == 0 ? UPDATE_ON : hit == 1 ? UPDATE_OFF : -1;
        if (pick >= 0) {
            g_settings.update_check = pick;
            settings_save();
            if (pick == UPDATE_ON) updater_check(FE3H_VERSION);
            ImGui::CloseCurrentPopup();
        }
        popup_end();
    }
    if (popup_begin("##update", 820)) {  // a newer release: install, release notes, later
        UpdStatus u;
        updater_status(&u);
        bool busy = u.state == UPD_DOWNLOADING || u.state == UPD_VERIFYING || u.state == UPD_INSTALLING || u.state == UPD_READY;
        if (u.state == UPD_AVAILABLE) {  // (the heading says what's new; 0.2.1 said it twice)
            ImGui::TextColored(THEME_GOLD, "Version %s is available", u.version);
            ImGui::Spacing();
            if (updater_can_install())
                ImGui::TextDisabled("You have %s. Update now downloads the new version and replaces the program files, then "
                                    "restarts. Your game files, mods, saves, settings and cheats stay as they are.", FE3H_VERSION);
            else
                ImGui::TextDisabled("You have %s. This copy can't update itself (not a Windows release folder): download "
                                    "the new version from the release page.", FE3H_VERSION);
        } else {
            ImGui::TextColored(THEME_GOLD, "Version %s", u.version);
            ImGui::Spacing();
            if (u.state == UPD_DOWNLOADING) {
                ImGui::TextUnformatted("Downloading...");
                ImGui::ProgressBar(u.progress >= 0 ? u.progress : -1.0f * (float)ImGui::GetTime(), ImVec2(-1, 0));
            } else if (busy || u.state == UPD_FAILED || u.state == UPD_BROKEN) {
                ImGui::TextUnformatted(u.msg);
            }
        }
        bool blocked = updater_blocked();
        if (blocked && (u.state == UPD_AVAILABLE || u.state == UPD_FAILED))
            ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "Wait until the game files are set up, then update.");
        if (u.state == UPD_READY) {  // (a few frames shown, then the new version starts: once)
            static int frames;
            static bool restarted;
            if (++frames > 2 && !restarted) restarted = true, updater_restart();
        }
        if (!busy) {
            bool can = updater_can_install() && !blocked && (u.state == UPD_AVAILABLE || u.state == UPD_FAILED);
            const char *b[3];
            int n = 0, i_install = -1;
            if (can) i_install = n, b[n++] = u.state == UPD_FAILED ? "Try again" : "Update now";
            int i_notes = n;
            b[n++] = "What's new";
            int i_later = n;
            b[n++] = "Later";
            int hit = popup_buttons(b, n);
            if (hit >= 0 && hit == i_install) updater_install();
            if (hit == i_notes) SDL_OpenURL(updater_release_page());
            if (hit == i_later || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
                ImGui::CloseCurrentPopup();
        }
        popup_end();
    }
}

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

// The copied game files alone ("" = there), without the game code built from them
// The program id in a main.npdm (META header: the ACI0 section's offset at 0x70; its program id at 0x10). 0: none.
static uint64_t npdm_program_id(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return 0;
    uint8_t meta[0x80] = {0}, aci[0x18] = {0};
    uint64_t id = 0;
    uint32_t off;
    if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
        memcpy(&off, meta + 0x70, 4);
        if (fseek(f, off, SEEK_SET) == 0 && fread(aci, 1, sizeof aci, f) == sizeof aci && !memcmp(aci, "ACI0", 4))
            memcpy(&id, aci + 0x10, 8);
    }
    fclose(f);
    return id;
}

// Whether an exefs/main is 1.2.0's. An older one (the base game's, without the update) with 1.2.0's romfs plays, but
// without DLC and without what depends on the version (reports: RecompLauncher 225361). What it is goes to the log.
static bool main_is_120(const std::string &path) {
    uint8_t h[0x60] = {0};
    FILE *f = fopen(path.c_str(), "rb");
    size_t n = f ? fread(h, 1, sizeof h, f) : 0;
    if (f) fclose(f);
    bool nso = n == sizeof h && !memcmp(h, "NSO0", 4);
    if (nso && !memcmp(h + 0x40, FE3H_MAIN_BUILD_ID, sizeof FE3H_MAIN_BUILD_ID)) return true;
    char id[33] = "";
    for (int i = 0; i < 16; i++) snprintf(id + i * 2, 3, "%02x", h[0x40 + i]);
    fprintf(stderr, "[launcher] %s: not version 1.2.0 (%s%s)\n", path.c_str(), nso ? "build id " : "not an NSO file",
            nso ? id : "");
    return false;
}

// Files under dir, counting stops at limit. The full game's romfs/ holds about 3700; the 1.2.0 update's own romfs
// (what extracting the update package alone gives) about 75, and the game crashes at start with only those.
#define ROMFS_MIN_FILES 1000
static int count_files(const std::string &dir, int limit) {
    DIR *d = opendir(dir.c_str());
    if (!d) return 0;
    int n = 0;
    while (struct dirent *e = readdir(d)) {
        if (n >= limit) break;
        if (e->d_name[0] == '.') continue;
        std::string p = dir + "/" + e->d_name;
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        n += S_ISDIR(st.st_mode) ? count_files(p, limit - n) : 1;
    }
    closedir(d);
    return n;
}

static std::string g_romfs_dirty;  // (check_copied_files) what isn't clean in the romfs, "" = clean: a warning only
static bool g_exefs_other;         // (check_copied_files) exefs/main isn't 1.2.0's: a warning only, setup refuses new ones

static std::string check_copied_files(const std::string &root) {
    if (!file_exists(root + "/exefs/main")) return "No game files";
    uint64_t id = npdm_program_id(root + "/exefs/main.npdm");
    if (id != FE3H_PROGRAM_ID) {
        fprintf(stderr, "[launcher] exefs/main.npdm: program id %016llx\n", (unsigned long long)id);
        return "Not Fire Emblem: Three Houses";
    }
    {  // (read again only when the file changes: the settings page asks every frame)
        static std::string c_root;
        static long long c_mtime = -1, c_size = -1;
        struct stat st = {};
        stat((root + "/exefs/main").c_str(), &st);
        if (root != c_root || (long long)st.st_mtime != c_mtime || (long long)st.st_size != c_size) {
            c_root = root, c_mtime = (long long)st.st_mtime, c_size = (long long)st.st_size;
            g_exefs_other = !main_is_120(root + "/exefs/main");
        }
    }
    if (!file_exists(root + "/romfs/" ROMFS_MARKER)) return "Game data missing";
    {  // (counted again only when the romfs folder changes: the settings page asks every frame)
        static std::string c_root;
        static long long c_mtime = -1, c_size = -1;
        static bool c_full;
        struct stat st;
        stat((root + "/romfs").c_str(), &st);
        if (root != c_root || (long long)st.st_mtime != c_mtime || (long long)st.st_size != c_size) {
            c_root = root, c_mtime = (long long)st.st_mtime, c_size = (long long)st.st_size;
            c_full = count_files(root + "/romfs", ROMFS_MIN_FILES) >= ROMFS_MIN_FILES;
            g_romfs_dirty.clear();
            char dirty[200];
            if (c_full && !romfs_check_clean((root + "/romfs").c_str(), dirty, sizeof dirty)) {
                g_romfs_dirty = dirty;
                fprintf(stderr, "[launcher] game files aren't a clean 1.2.0 copy: %s\n", dirty);
            }
        }
        if (!c_full) return "Only the update's game data";
    }
    return "";
}

// "" = ready to play, else what is wrong
static std::string check_game_files(const std::string &root) {
    std::string why = check_copied_files(root);
    if (why.empty() && !gamelib_present(root.c_str())) return "Game code not built yet";
    return why;
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/. They're copied into the data root (APFS
// clones / hard links where the file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-17>, screenshots)
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_UPDATE_ONLY, FAIL_CFG,
       FAIL_TOOLS, FAIL_FLAT, FAIL_OWN_COPY, FAIL_DISK_FULL, FAIL_COMPILER_CACHE,
       FAIL_OTHER_VERSION, FAIL_NO_EXEFS, FAIL_NO_ROMFS, FAIL_SPLIT_UPDATE, FAIL_COUNT };
static void set_failure(int k) {
    static const char *const head[] = {"", "No game files found in that folder", "Those files can't be used",
                                       "Setup didn't finish", "Not the right game", "Game files incomplete",
                                       "The game code didn't build", "Only the update's files",
                                       "The game code didn't build", "Files of FE3H Recomp are missing",
                                       "The download was extracted without its folders",
                                       "That's FE3H Recomp's own copy of the game files",
                                       "The game code didn't build: the disk is full",
                                       "The game code didn't build",
                                       "Not version 1.2.0 of the game",
                                       "Found the game's romfs folder, but no exefs",
                                       "Found the game's exefs folder, but no romfs",
                                       "The base game and the update are separate"};
    static const char *const hint[] = {
        "",
        "Choose the folder that holds the game files.",
        "Choose the folder that holds the game files.",
        "Make sure there's about 12 GB free and try again.",
        "Choose the files of Fire Emblem: Three Houses, version 1.2.0 (the game with its update applied).",
        "Some files are missing. Choose the folder again; if it happens again, copy your extracted game files again.",
        "fe3hrecomp.log in the program's folder says why. Try again; if it keeps happening, report it on the project's "
        "issue page and attach that file.",
        "Those are the files of the 1.2.0 update alone. Extract the base game with the update applied (one romfs "
        "folder holding both) and choose that folder.",
        "The tool that builds the game code was stopped by Windows security settings (Control Flow Guard). If you "
        "changed Control flow guard in Exploit protection, set it back to the default and try again. If it keeps "
        "happening, report it on the project's issue page.",
        "Part of FE3H Recomp itself is missing (fe3hrecomp.log names the file). Extract the whole download again into "
        "a new, empty folder and run it from there. If your antivirus removed a file, restore it first.",
        "FE3H Recomp's files ended up in one folder. Extract the whole download again into a new, empty folder, "
        "keeping its folders (7-Zip: \"Full pathnames\"; WinRAR: not \"Do not extract paths\"), and run it from there.",
        "Choose the folder with your own extracted game files (exefs and romfs) instead.",
        "Make sure there's about 2 GB free on the drive with the game files and try again.",
        "The compiler that builds the game code couldn't use its cache folder. This has been seen when the Windows "
        "version runs through Wine or Proton (for example on a Steam Deck). Please report it on the project's issue "
        "page and attach fe3hrecomp.log from the program's folder.",
        "The exefs folder is from another version, usually the base game without its update. Extract exefs and romfs "
        "again with the 1.2.0 update applied to both, and choose that folder.",
        "The game needs both folders: exefs (with the files main and main.npdm) and romfs. Extract exefs too, put it "
        "next to romfs, and choose the folder that holds both.",
        "The game needs both folders: exefs and romfs (the game's data, with an nx folder inside). Extract romfs too, "
        "with the 1.2.0 update applied, put it next to exefs, and choose the folder that holds both.",
        "That folder holds the base game's files and the 1.2.0 update's, extracted separately. The game needs them as "
        "one: extract the base game with the update applied (one exefs and one romfs holding both) and choose that "
        "folder."};
    static_assert(sizeof head / sizeof *head == FAIL_COUNT && sizeof hint / sizeof *hint == FAIL_COUNT, "one each");
    if (k >= 1 && k < FAIL_COUNT) set_job(head[k], true, hint[k]);
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// exefs: a folder with main and main.npdm; romfs: a folder with nx/ (the game's data root). Every one in the picked
// folder or up to four levels below it is a candidate (dumps and emulator exports nest them, and some folders hold the
// base game and the update side by side, or two copies); pick_game chooses. Not inside a romfs or exefs found, nor in
// mods / DLC folders (Fodlan Reborn's romfs/mods/nx is never the game's). unusable: game packages (.nsp / .xci ...) seen.
static std::string dlc_id(const std::string &folder);  // (below: a DLC pack's folder, never the game's romfs)
struct GameDirs {
    std::vector<std::string> exefs, romfs;
    bool unusable = false;
};
static void find_game(const std::string &dir, int depth, int max_depth, GameDirs &g) {
    if (depth > max_depth) return;
    bool ex = file_exists(dir + "/main") && file_exists(dir + "/main.npdm"), ro = is_dir(dir + "/" ROMFS_MARKER);
    if (ex) g.exefs.push_back(dir);
    if (ro) g.romfs.push_back(dir);
    if (ex || ro) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") g.unusable = true;
        std::string low = n;
        for (auto &ch : low) ch = (char)tolower((unsigned char)ch);
        if (low != "mods" && low != "dlc" && is_dir(dir + "/" + n) && dlc_id(dir + "/" + n).empty())
            sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, max_depth, g);
}

static bool same_path(std::string a, std::string b) {  // (the picked folder has backslashes, the search adds '/')
    for (auto &c : a) if (c == '\\') c = '/';
    for (auto &c : b) if (c == '\\') c = '/';
    return a == b;
}
static bool has_path(const std::vector<std::string> &v, const std::string &p) {
    for (auto &x : v) if (same_path(x, p)) return true;
    return false;
}

static std::string parent_of(const std::string &p) {
    size_t k = p.find_last_of("/\\");
    return k == std::string::npos || k == 0 ? "" : p.substr(0, k);
}

// The best pair of the candidates: an exefs of Three Houses 1.2.0 before another version's before another game's; a
// full romfs (not the update's alone) with the update's patch4 index before one without, and a romfs beside the chosen
// exefs before one elsewhere. All of them go to the log. Returns false for the base game and the update extracted
// separately: the best romfs is the full game's without the update, and an update-only one (patch4, few files) is there.
static bool pick_game(const GameDirs &g, std::string &exefs, std::string &romfs) {
    int best = -1;
    bool update_alone = false, chosen_patch4 = false;
    for (auto &e : g.exefs) {
        uint64_t id = npdm_program_id(e + "/main.npdm");
        bool ours = id == FE3H_PROGRAM_ID, v120 = ours && main_is_120(e + "/main");
        int sc = v120 ? 2 : ours ? 1 : 0;
        fprintf(stderr, "[launcher] setup: exefs found: %s (%s)\n", e.c_str(),
                v120 ? "1.2.0" : ours ? "another version" : "not Three Houses");
        if (sc > best) best = sc, exefs = e;
    }
    best = -1;
    for (auto &r : g.romfs) {
        int files = count_files(r, ROMFS_MIN_FILES);
        bool full = files >= ROMFS_MIN_FILES, patch4 = file_exists(r + "/patch4/INFO0.bin");
        bool beside = !exefs.empty() && parent_of(r) == parent_of(exefs);
        int sc = full * 4 + patch4 * 2 + beside;
        fprintf(stderr, "[launcher] setup: romfs found: %s (%s%s)\n", r.c_str(),
                full ? "the full game's" : "only a few files: the update's alone?", patch4 ? ", with the update" : "");
        update_alone |= !full && patch4;
        if (sc > best) best = sc, romfs = r, chosen_patch4 = patch4;
    }
    if (g.exefs.size() + g.romfs.size() > 2)
        fprintf(stderr, "[launcher] setup: chose %s and %s\n", exefs.empty() ? "no exefs" : exefs.c_str(),
                romfs.empty() ? "no romfs" : romfs.c_str());
    if (!romfs.empty() && !chosen_patch4 && update_alone) {
        fprintf(stderr, "[launcher] setup: the base game's romfs and the update's, separately: not usable as they are\n");
        return false;
    }
    return true;
}

// DLC: a "dlc" folder in the picked folder or a few levels below it, holding one folder per pack named by its
// content id (16 hex digits) with that pack's extracted romfs/ in it (runtime/services/aoc.c)
static bool is_pack_id(const std::string &n) {
    if (n.size() != 16) return false;
    for (char c : n) if (!isxdigit((unsigned char)c)) return false;
    return true;
}
// The packs in <game files>/dlc the game will see (as runtime/services/aoc.c: a folder without its romfs is left out).
// The whole set is six, ids ...79001 to ...79006: fewer is said, as players took "1 DLC pack" for all of it.
#define DLC_PACKS 6
static std::vector<std::string> own_dlc(void) {
    std::vector<std::string> packs;
    std::string dir = g_root + "/dlc";
    if (DIR *d = opendir(dir.c_str())) {
        while (struct dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (is_pack_id(n) && (is_dir(dir + "/" + n + "/romfs") || file_exists(dir + "/" + n + "/romfs.bin"))) packs.push_back(n);
        }
        closedir(d);
    }
    std::sort(packs.begin(), packs.end());
    return packs;
}
static std::string dlc_count(int n) {  // "6 DLC packs", "1 of 6 DLC packs"
    return std::to_string(n) + (n < DLC_PACKS ? " of " + std::to_string(DLC_PACKS) : "") + " DLC packs";
}
// DLC packs: a folder named by a pack's content id (010055D009F79001 ...), or with that id in its name as dump tools
// write it ("Fire Emblem Three Houses [010055D009F79003][v0]"), holding the pack's extracted romfs/ - in a "dlc" folder
// or anywhere in the picked folder, up to four levels down. One folder per id (the first found); not inside the game's
// romfs or exefs. Returns each pack's folder; dlc_id gives its id.
static std::string dlc_id(const std::string &folder) {
    std::string n = folder.substr(folder.find_last_of("/\\") + 1);
    if (is_pack_id(n)) return n;
    std::string low = n;
    for (auto &ch : low) ch = (char)tolower((unsigned char)ch);
    size_t k = low.find("010055d009f79");
    if (k != std::string::npos && k + 16 <= n.size() && is_pack_id(n.substr(k, 16))) return n.substr(k, 16);
    return "";
}
static void find_dlc(const std::string &dir, int depth, int max_depth, std::vector<std::string> &packs) {
    if (depth > max_depth) return;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.' || n == ROMFS_MARKER || !is_dir(dir + "/" + n)) continue;
        std::string path = dir + "/" + n, low = n;
        for (auto &ch : low) ch = (char)tolower((unsigned char)ch);
        std::string id = dlc_id(path);
        if (!id.empty() && is_dir(path + "/romfs")) {
            bool have = false;
            for (auto &pk : packs) {
                std::string a = dlc_id(pk), b = id;
                for (auto &ch : a) ch = (char)tolower((unsigned char)ch);
                for (auto &ch : b) ch = (char)tolower((unsigned char)ch);
                have |= a == b;
            }
            if (!have) packs.push_back(path);
        } else if (low != "romfs" && low != "exefs" && low != "mods" && !is_dir(path + "/" ROMFS_MARKER)) {
            sub.push_back(path);
        }
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_dlc(s, depth + 1, max_depth, packs);
}

// Whether a found folder is inside the program's own copy: the exefs / romfs / dlc folders setting up again deletes
// first (runtime/paths.c GAME_FILES). Other folders in the data root, e.g. a dump kept in extracted/<name>/, are not.
static bool inside_own_copy(const std::string &p) {
    char a[4096], b[4096];
    if (!realpath(p.c_str(), a)) return false;
    for (const char *own : {"exefs", "romfs", "dlc"}) {
        if (!realpath((g_root + "/" + own).c_str(), b)) continue;
        size_t n = strlen(b);
        if (!strncmp(a, b, n) && (a[n] == '/' || a[n] == '\\' || !a[n])) return true;
    }
    return false;
}

static bool build_id_ok(const std::string &main_path) {  // (the right game: main.npdm next to main)
    std::string npdm = main_path.substr(0, main_path.size() - 4) + "main.npdm";
    uint64_t id = npdm_program_id(npdm);
    // (what was refused, for a report: 0 = no main.npdm, or not one; upstream LAS Recomp 9f38403 logs it the same way)
    if (id != FE3H_PROGRAM_ID)
        fprintf(stderr, "[launcher] %s: program id %016llx, not Three Houses (%016llx)\n", npdm.c_str(),
                (unsigned long long)id, (unsigned long long)FE3H_PROGRAM_ID);
    return id == FE3H_PROGRAM_ID;
}

// progress (the overlay's bar): the romfs copy (bytes)
static std::atomic<unsigned long long> g_done, g_total;
// The bar: copying is the first tenth, building the game code (runtime/gamebuild.c) the rest
static unsigned long long g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static bool g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static void setup_progress(uint64_t done, uint64_t) { g_done = g_phase_base + done; }
static void build_progress(double f, const char *step) {
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float b = g_build_frac, f = b >= 0 ? (g_copy_skipped ? b : 0.1f + 0.9f * b) : t ? 0.1f * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so)
static bool build_game_code(void) {
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    GameBuildOpts o = {build_progress, cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1};
    char why[256] = "";
    g_build_frac = 0;
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        char what[128];
        bool flat = false;
        if (!gamebuild_available() && gamebuild_missing(what, sizeof what, &flat)) {  // (a damaged copy of the program)
            if (what[0]) fprintf(stderr, "[launcher] game code: not found: %s (next to the program)\n", what);
            if (flat) fprintf(stderr, "[launcher] game code: lasgen / zig are next to the program, not in their folders\n");
            set_failure(flat ? FAIL_FLAT : FAIL_TOOLS);
        } else {
            GameBuildFailKind kind = gamebuild_fail_kind();
            set_failure(gamebuild_cfg_stopped()                     ? FAIL_CFG
                        : kind == GAMEBUILD_FAIL_DISK_FULL          ? FAIL_DISK_FULL
                        : kind == GAMEBUILD_FAIL_COMPILER_CACHE     ? FAIL_COMPILER_CACHE
                                                                    : FAIL_BUILD);
        }
    }
    return ok;
}

static void *extract_thread(void *) {
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false;
    std::string exefs, romfs;
    std::vector<std::string> packs;  // (DLC beside the game files)
    GameDirs found;
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        g_copy_skipped = true;
        if (!build_game_code()) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    find_game(src, 0, 4, found);
    if (found.exefs.empty() != found.romfs.empty() && !parent_of(src).empty()) {
        // (one of the two found: the exefs or romfs folder itself may have been chosen - its neighbours too)
        GameDirs up;
        find_game(parent_of(src), 0, 1, up);
        for (auto &e : up.exefs) if (!has_path(found.exefs, e)) found.exefs.push_back(e);
        for (auto &r : up.romfs) if (!has_path(found.romfs, r)) found.romfs.push_back(r);
    }
    if (!pick_game(found, exefs, romfs)) { set_failure(FAIL_SPLIT_UPDATE); goto done; }
    if (exefs.empty() || romfs.empty()) {
        set_failure(!exefs.empty() ? FAIL_NO_ROMFS : !romfs.empty() ? FAIL_NO_EXEFS : found.unusable ? FAIL_UNUSABLE : FAIL_NOT_FOUND);
        goto done;
    }
    find_dlc(src, 0, 4, packs);  // (DLC beside the game files: copied too)
    if (packs.empty() && same_path(parent_of(exefs), parent_of(src))) {  // (the exefs / romfs folder itself chosen:
        find_dlc(parent_of(src), 0, 2, packs);                            //  beside them, then beside their folder)
        if (packs.empty() && !parent_of(parent_of(src)).empty()) find_dlc(parent_of(parent_of(src)), 0, 2, packs);
    }
    {  // which of the six were found
        std::string have, missing;
        for (int k = 1; k <= DLC_PACKS; k++) {
            char id[20];
            snprintf(id, sizeof id, "010055d009f7900%d", k);
            bool got = false;
            for (auto &pk : packs) {
                std::string i = dlc_id(pk);
                for (auto &ch : i) ch = (char)tolower((unsigned char)ch);
                got |= i == id;
            }
            std::string &list = got ? have : missing;
            list += list.empty() ? std::string(id) : std::string(", ") + id;
        }
        for (auto &pk : packs) fprintf(stderr, "[launcher] setup: DLC found: %s\n", pk.c_str());
        fprintf(stderr, "[launcher] setup: %d of %d DLC packs%s%s\n", (int)packs.size(), DLC_PACKS,
                missing.empty() ? "" : "; missing: ", missing.c_str());
    }
    if (inside_own_copy(exefs) || inside_own_copy(romfs) ||
        std::any_of(packs.begin(), packs.end(), [](const std::string &pk) { return inside_own_copy(pk); })) {
        // (picked our own copy: use it as it is, as with no folder chosen)
        fprintf(stderr, "[launcher] the chosen folder is our own copy of the game files\n");
        pthread_mutex_lock(&g_lock);
        g_src.clear();
        pthread_mutex_unlock(&g_lock);
        if (!check_copied_files(g_root).empty()) { set_failure(FAIL_OWN_COPY); goto done; }
        g_copy_skipped = true;
        if (!build_game_code()) goto done;
        goto check;
    }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION); goto done; }
    if (!main_is_120(exefs + "/main")) { set_failure(FAIL_OTHER_VERSION); goto done; }  // (nothing copied or deleted yet)
    if (count_files(romfs, ROMFS_MIN_FILES) < ROMFS_MIN_FILES) { set_failure(FAIL_UPDATE_ONLY); goto done; }
    {
        rt_remove_game_files_for_setup(g_root.c_str());  // (an earlier or interrupted setup's; not the object cache)
        mkdir(g_root.c_str(), 0755);
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        unsigned long long dbytes = 0;
        for (auto &pk : packs) dbytes += romfs_dir_bytes((pk + "/romfs").c_str());
        g_total = rbytes + dbytes;  // (no image built from them any more: the game reads the romfs folder)
        set_job("Copying the game files...");
        if (!romfs_copy_tree(exefs.c_str(), (g_root + "/exefs").c_str(), NULL) ||
            !romfs_copy_tree(romfs.c_str(), (g_root + "/romfs").c_str(), setup_progress)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        g_phase_base = rbytes, g_done = rbytes;
        if (!packs.empty()) {
            set_job("Copying the DLC...");
            mkdir((g_root + "/dlc").c_str(), 0755);
            for (auto &pk : packs) {
                std::string id = dlc_id(pk);  // (the folder's own name, or the id in it)
                mkdir((g_root + "/dlc/" + id).c_str(), 0755);
                if (!romfs_copy_tree((pk + "/romfs").c_str(), (g_root + "/dlc/" + id + "/romfs").c_str(), NULL)) {
                    set_failure(FAIL_COPY);
                    goto done;
                }
                g_phase_base += romfs_dir_bytes((pk + "/romfs").c_str()), g_done = g_phase_base;
            }
            fprintf(stderr, "[launcher] %d DLC pack%s copied\n", (int)packs.size(), packs.size() == 1 ? "" : "s");
        }
        if (!build_game_code()) goto done;
    }
check:
    {
        std::string why = check_game_files(g_root);
        if (why.empty() && g_copy_skipped && gamelib_tables())  // (rebuilt while one was in use: used from the next start)
            set_job("Game code rebuilt. Restart " RT_APP_NAME " to use it.");
        else if (why.empty() && !g_copy_skipped) {  // (how many DLC packs: players took "1 pack" for all of it)
            int n = (int)own_dlc().size();
            set_job(n >= DLC_PACKS ? std::string("Game files ready, with all 6 DLC packs.")
                    : n ? "Game files ready, with " + dlc_count(n) + " (the others weren't in the folder)."
                        : std::string("Game files ready (no DLC packs found)."));
        } else if (why.empty()) set_job("Game files ready.");
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION
                         : why.find("update") != std::string::npos ? FAIL_UPDATE_ONLY : FAIL_MISSING);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ the user's own Nintendo fonts (not shipped)
// runtime/hle/pl.c loads fonts/ first, else a close substitute (Hiragino Sans). Import copies recognized files only.
static const char *FONT_STD[] = {"nintendo_udsg-r_std_003.bfttf", "nintendo_udsg-r_std_003.ttf",
                                 "nintendo_udsgr_std_003.ttf", "nintendo_udsgr_std_003.bfttf"};
static const char *FONT_EXT[] = {"nintendo_ext_003.bfttf", "nintendo_ext_003.ttf"};
static std::vector<std::string> g_font_picks;
static std::string g_font_msg;

static bool have_font(const char *const *names, int n) {
    for (int i = 0; i < n; i++)
        if (file_exists(std::string("fonts/") + names[i])) return true;
    return false;
}

static void SDLCALL picked_fonts(void *, const char *const *files, int) {
    if (!files) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; files[i]; i++) g_font_picks.push_back(files[i]);
    pthread_mutex_unlock(&g_lock);
}

static void import_fonts() {
    pthread_mutex_lock(&g_lock);
    std::vector<std::string> picks;
    picks.swap(g_font_picks);
    pthread_mutex_unlock(&g_lock);
    if (picks.empty()) return;
    mkdir("fonts", 0755);
    int ok = 0, skipped = 0;
    for (auto &src : picks) {
        std::string base = src.substr(src.find_last_of('/') + 1), low = base;
        for (auto &c : low) c = (char)tolower(c);
        bool known = false;
        for (auto n : FONT_STD) known |= low == n;
        for (auto n : FONT_EXT) known |= low == n;
        if (!known) { skipped++; continue; }
        FILE *in = fopen(src.c_str(), "rb"), *out = fopen(("fonts/" + low).c_str(), "wb");
        if (in && out) {
            char buf[65536];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
            ok++;
        }
        if (in) fclose(in);
        if (out) fclose(out);
    }
    g_font_msg = std::to_string(ok) + " font file(s) imported" + (skipped ? ", " + std::to_string(skipped) + " not recognized" : "") +
                 ". Used from the next game start.";
}

static void remove_fonts() {
    for (auto n : FONT_STD) unlink((std::string("fonts/") + n).c_str());
    for (auto n : FONT_EXT) unlink((std::string("fonts/") + n).c_str());
    g_font_msg = "Imported fonts removed: the substitute font is used.";
}

// ------------------------------------------------------------------ background: a title movie frame
#ifdef __APPLE__
static id<MTLTexture> g_bg;
#define BG_TEXID ((ImTextureID)(__bridge void *)g_bg)
typedef id<MTLDevice> GpuDevice;
#else
static uint64_t g_bg;  // ImGui texture id (Vulkan descriptor set)
#define BG_TEXID ((ImTextureID)g_bg)
typedef void *GpuDevice;
#endif
static int g_bg_w, g_bg_h;

// The start screen's picture: the player's own, in the game files folder (background.png or background.jpg; not part
// of this project: the game's art isn't ours to ship). None: a plain dark background.
static std::string background_image(void) {
    for (const char *n : {"background.png", "background.jpg", "background.jpeg"})
        if (file_exists(g_root + "/" + n)) return g_root + "/" + n;
    return "";
}

static void load_background(GpuDevice dev) {
    std::string path = background_image();
    if (path.empty()) return;
    AVFormatContext *fmt = NULL;
    if (avformat_open_input(&fmt, path.c_str(), NULL, NULL) < 0) return;
    int si = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (si >= 0 && avformat_find_stream_info(fmt, NULL) >= 0) {
        AVStream *st = fmt->streams[si];
        const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
        AVCodecContext *cc = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(cc, st->codecpar);
        if (codec && avcodec_open2(cc, codec, NULL) == 0) {
            AVPacket *pkt = av_packet_alloc();
            AVFrame *fr = av_frame_alloc();
            bool got = false;
            while (!got && av_read_frame(fmt, pkt) >= 0) {
                if (pkt->stream_index == si && avcodec_send_packet(cc, pkt) == 0)
                    while (avcodec_receive_frame(cc, fr) == 0)
                        { got = true; break; }  // (the first frame)
                av_packet_unref(pkt);
            }
            if (got) {
                int w = fr->width, h = fr->height;
                std::vector<uint8_t> rgba((size_t)w * h * 4);
                SwsContext *sws = sws_getContext(w, h, (AVPixelFormat)fr->format, w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
                uint8_t *dst[1] = {rgba.data()};
                int dst_ls[1] = {w * 4};
                sws_scale(sws, fr->data, fr->linesize, 0, h, dst, dst_ls);
                sws_freeContext(sws);
#ifdef __APPLE__
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                              width:w height:h mipmapped:NO];
                g_bg = [dev newTextureWithDescriptor:td];
                [g_bg replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:rgba.data() bytesPerRow:w * 4];
#else
                (void)dev;
                g_bg = vk_imgui_texture_rgba(rgba.data(), w, h);
#endif
                g_bg_w = w, g_bg_h = h;
            }
            av_frame_free(&fr);
            av_packet_free(&pkt);
        }
        avcodec_free_context(&cc);
    }
    avformat_close_input(&fmt);
}

// ------------------------------------------------------------------ seeds
static std::vector<std::string> list_seeds() {
    std::vector<std::string> out;
    if (DIR *d = opendir("rando")) {
        while (struct dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::string dir = std::string("rando/") + e->d_name;
            if (file_exists(dir + "/settings.json") && file_exists(dir + "/romfs")) out.push_back(e->d_name);
        }
        closedir(d);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// ------------------------------------------------------------------ screen
enum Page { MAIN, SETTINGS, SETUP };  // SETTINGS: the in-game menu's tabs (runtime/ui/menu.mm)
static int g_refocus = MAIN;  // back on the main page: select the item of the page we came from (controllers)

// A big menu line: gold + a marker when focused / hovered (keyboard, gamepad or mouse), grey when disabled
static bool g_menu_small;  // sub pages: buttons in the small font
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
void menu_tabs_focus(bool first_tab);
extern int g_tab_request_ext;
extern "C" int g_start_screen;  // runtime/hle/warp.c: the start screen is up (no game loaded: don't read its memory)
// The Randomizer tab's Play / Play Now on the start screen (rando_tab.mm): start the game with that seed
static std::string g_play_seed;
static bool g_play_seed_req, g_play_pending;
extern "C" void launcher_play_seed(const char *seed) {
    g_play_seed = seed ? seed : "";
    g_play_seed_req = true;
}
static float g_menu_gap = 0.35f;  // space under each item, in line heights

// The first PLAY ever (settings.menu_tip_seen): a note on opening our menu in game (it isn't obvious),
// OK starts the game. Returns true once OK is pressed.
static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip)
// First PLAY ever, before the menu note: authentic 16:9 or the unlocked (fill the window) aspect ratio.
static bool aspect_prompt(void) {
    bool done = false;
    if (popup_begin("##aspect", 760)) {
        ImGui::TextColored(THEME_GOLD, "How would you like to play?");
        ImGui::Spacing();
        ImGui::TextDisabled("You can change this any time in Settings.");
        static const char *const b[] = {"Authentic 16:9", "Unlocked (fill the screen)"};
        int hit = popup_buttons(b, 2), pick = hit == 0 ? ASPECT_ORIGINAL : hit == 1 ? ASPECT_UNLOCKED : -1;
        if (pick >= 0) {
            g_settings.aspect = pick;
            g_settings.aspect_asked = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            done = true;
        }
        popup_end();
    }
    return done;
}

static bool menu_tip(void) {
    bool go = false;
    if (popup_begin("##menutip", 760)) {
        // the controller's home button first (what players reach for: the PS button on a DualSense), the combo second
        static const char *const home[] = {"Home button", "Xbox button", "PlayStation button"};  // (bind_label_family)
        static const char *const pad[] = {"Minus + Plus", "View + Menu", "Create + Options"};
        ImGui::TextUnformatted(RT_APP_NAME " has its own menu for settings: video, audio, controls and more.");
        ImGui::Spacing();
        int fam = bind_label_family() % 3;
        ImGui::Text("Open it in game with F1 or Esc, or on a controller with the %s (or %s together).", home[fam], pad[fam]);
        static const char *const ok[] = {"OK"};
        if (popup_buttons(ok, 1) == 0 || ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        popup_end();
    }
    return go;
}

// Start-screen text: a soft drop shadow, then the text with a top-to-bottom colour gradient (top == bottom: flat)
static void text_fx(ImDrawList *dl, ImFont *font, float size, ImVec2 p, ImU32 top, ImU32 bottom, const char *t,
                    float shadow) {
    if (shadow > 0)
        for (float d : {shadow, shadow * 0.5f}) dl->AddText(font, size, ImVec2(p.x + d, p.y + d), IM_COL32(4, 8, 30, 110), t);
    int v0 = dl->VtxBuffer.Size;
    dl->AddText(font, size, p, top, t);
    if (top == bottom) return;
    float y0 = p.y + size * 0.2f, y1 = p.y + size * 0.85f;
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        float f = (dl->VtxBuffer[i].pos.y - y0) / (y1 - y0);
        f = f < 0 ? 0 : f > 1 ? 1 : f;
        ImVec4 a = ImGui::ColorConvertU32ToFloat4(top), b = ImGui::ColorConvertU32ToFloat4(bottom);
        dl->VtxBuffer[i].col = ImGui::ColorConvertFloat4ToU32(ImVec4(a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f,
                                                                     a.z + (b.z - a.z) * f, a.w + (b.w - a.w) * f));
    }
}

// A four-point sparkle (PLAY's twinkle): k = 0..1 grows and fades it
static void sparkle(ImDrawList *dl, ImVec2 c, float r, float k, float spin) {
    if (k <= 0) return;
    ImVec2 pts[8];
    for (int i = 0; i < 8; i++) {
        float a = spin + i * 3.14159265f / 4, rr = (i & 1 ? r * 0.22f : r) * k;
        pts[i] = ImVec2(c.x + cosf(a) * rr, c.y + sinf(a) * rr);
    }
    dl->AddCircleFilled(c, r * 0.55f * k, IM_COL32(255, 230, 150, (int)(60 * k)));  // soft glow
    dl->AddConvexPolyFilled(pts, 8, IM_COL32(255, 248, 215, (int)(235 * k)));
}

// split .. split_end: that part of the label in its own colour (PLAY's choice: Vanilla in vanilla cream)
static bool menu_item(const char *label, bool enabled, bool *hovered = NULL, const char *split = NULL, ImU32 col2 = 0,
                      const char *split_end = NULL) {
    ImGui::PushFont(g_menu_small ? g_font_small : g_font_menu);
    ImGui::BeginDisabled(!enabled);
    ImVec2 at = ImGui::GetCursorScreenPos();
    // (the ID from the label's fixed part: PLAY's changes with the seed shown, and a new ID loses the selection)
    ImGui::PushID(label, split ? split : label + strlen(label));
    ImVec2 sz = ImGui::CalcTextSize(label);
    // (EnableNav: otherwise an InvisibleButton can't be reached with the d-pad / arrow keys - ImGui 1.91)
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the hover band shows the selection, no box)
    bool clicked = ImGui::InvisibleButton("##b", ImVec2(sz.x + 40, sz.y + 6), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = ImGui::IsItemFocused() || ImGui::IsItemHovered();
    ImGui::PopID();
    if (hovered) *hovered = hot;
    ImU32 col = !enabled ? IM_COL32(170, 175, 200, 140) : hot ? IM_COL32(246, 224, 160, 255) : IM_COL32(246, 240, 226, 255);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (hot && enabled) {  // a shadow band behind the item (like the version corner's), feathered, with a warm glow
        float x0 = ImGui::GetWindowPos().x, x1 = at.x + sz.x * 0.75f, x2 = at.x + sz.x + sz.y * 3.5f;
        float f = sz.y * 0.22f, y0 = at.y - f * 0.4f, y1 = y0 + f, y3 = at.y + sz.y + f * 0.2f, y2 = y3 - f;
        ImU32 c = IM_COL32(6, 10, 34, 150), g = IM_COL32(217, 184, 115, 30), n = IM_COL32(6, 10, 34, 0), ng = IM_COL32(217, 184, 115, 0);
        for (int pass = 0; pass < 2; pass++) {  // dark band, then the glow over it
            ImU32 a = pass ? g : c, z = pass ? ng : n;
            dl->AddRectFilledMultiColor(ImVec2(x0, y1), ImVec2(x1, y2), a, a, a, a);
            dl->AddRectFilledMultiColor(ImVec2(x1, y1), ImVec2(x2, y2), a, z, z, a);
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), z, z, a, a);  // (feathered top / bottom)
            dl->AddRectFilledMultiColor(ImVec2(x1, y0), ImVec2(x2, y1), z, z, z, a);
            dl->AddRectFilledMultiColor(ImVec2(x0, y2), ImVec2(x1, y3), a, a, z, z);
            dl->AddRectFilledMultiColor(ImVec2(x1, y2), ImVec2(x2, y3), a, z, z, z);
        }
    }
    ImU32 col_b = hot && enabled ? IM_COL32(204, 160, 86, 255) : col;
    if (split && enabled) {
        std::string head(label, split - label);
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), at, col, col_b, head.c_str(), sz.y * 0.05f);
        std::string mid = split_end ? std::string(split, split_end - split) : std::string(split);
        ImVec2 p2(at.x + ImGui::CalcTextSize(label, split).x, at.y);
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), p2, col2, col2, mid.c_str(), sz.y * 0.05f);
        if (split_end)
            text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + ImGui::CalcTextSize(label, split_end).x, at.y),
                    col, col, split_end, sz.y * 0.05f);
    } else
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), at, col, col_b, label, enabled ? sz.y * 0.05f : 0);
    if (g_menu_gap >= 0) ImGui::Dummy(ImVec2(0, sz.y * g_menu_gap));  // line spacing
    else ImGui::SetCursorPosY(ImGui::GetCursorPosY() + sz.y * g_menu_gap);  // (tighter than the font's line height)
    ImGui::EndDisabled();
    ImGui::PopFont();
    return clicked;
}

static void launcher_pad_open_all(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++)
        if (!SDL_GetGamepadFromID(ids[i])) SDL_OpenGamepad(ids[i]);  // (once: input.c closes it once on removal)
    SDL_free(ids);
}

static UiStick g_stick;  // (the left stick as one direction: pad_nav.h)
// Feed SDL controller events through the same menu mapping as the in-game overlay.
static bool launcher_pad_event(const SDL_Event &e, UiMenuPad &pad) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!SDL_GetGamepadFromID(e.gdevice.which)) SDL_OpenGamepad(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        pad.sync(io, g_stick);
        int button = e.gbutton.button;
        ImGuiKey k = is_face_button(button) ? pad.faces[button] : ui_pad_navigation_key(button);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only), one direction at a
        // time (pad_nav.h). Its own keys too, pressed or not, with no analog value: ImGui scrolls the window under the
        // cursor by that value, so the column moved with the selection.
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            int was, d = ui_stick_dir(g_stick, e.gaxis.axis, v, &was);
            const ImGuiKey dpad[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            const ImGuiKey stick[4] = {ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, ImGuiKey_GamepadLStickUp,
                                       ImGuiKey_GamepadLStickDown};
            if (d != was) {
                if (was >= 0) io.AddKeyEvent(dpad[was], false), io.AddKeyAnalogEvent(stick[was], false, 0);
                if (d >= 0) io.AddKeyEvent(dpad[d], true), io.AddKeyAnalogEvent(stick[d], true, 0);
            }
        }
        return true;
    }
    default: return false;
    }
}

// Returns when PLAY is chosen (seed stored in g_settings.rando_seed); QUIT exits.
// Settings' first tab, on the start screen only: the extracted game files (size, delete) and the user's own Switch
// fonts (import / back to the substitute)
// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

static SDL_Window *g_launcher_win;
static bool g_files_deleted;  // set here: the start screen goes back to setting the game files up
static const bool kSystemFonts = false;
static void prelaunch_tab(float sc) {
    const ImVec4 gold = THEME_GOLD;
    auto heading = [&](const char *t) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(gold, "%s", t);
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();
    };
    // (no "Game files" heading first: the tab says it)
    static double gb = -1;
    if (gb < 0) gb = rt_game_files_size(g_root.c_str()) / 1e9;
#ifdef _WIN32
    if (ImGui::Button("Show in Explorer")) reveal_folder(g_root);
#elif defined(__linux__)
    if (ImGui::Button("Open folder")) reveal_folder(g_root);
#else
    if (ImGui::Button("Show in Finder")) reveal_folder(g_root);
#endif
    ImGui::SameLine();
    static bool shot_del = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askdelete");
    if (ImGui::Button("Delete game files") || shot_del) ImGui::OpenPopup("##delfiles"), shot_del = false;  // (test: :askdelete)
    if (ImGui::BeginPopupModal("##delfiles", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "Are you sure?");
        ImGui::PopFont();
        ImGui::Text("This deletes " RT_APP_NAME "'s copy of the game files (%.1f GB).", gb);
        ImGui::TextDisabled("Saves and settings are kept. Your own game files aren't touched.");
        if (rt_dev_mode()) {  // (a source checkout: the files are the project's own extracted/)
            bool abs = !g_root.empty() && (g_root[0] == '/' || (g_root.size() > 1 && g_root[1] == ':'));
            std::string where = abs ? g_root : std::string(rt_data_root()) + "/" + g_root;
            ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Dev checkout: this is %s", where.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(220 * sc, 0))) {
            bool ok = rt_remove_game_files(g_root.c_str());  // (runtime/paths.c: only what the extraction made)
            set_job(ok ? "Game files deleted." : "Could not delete the game files (not in " RT_APP_NAME "'s data folder?).", !ok);
            g_files_deleted = true, gb = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Cancel", ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (gamebuild_available()) {  // (code-patching cheats added to cheats.txt: compiled in by a new build)
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        std::string job = g_job;
        pthread_mutex_unlock(&g_lock);
        ImGui::SameLine();
        if (busy) ImGui::BeginDisabled();
        if (ImGui::Button("Rebuild game code")) {
            pthread_mutex_lock(&g_lock);
            g_src.clear();
            g_busy = true;
            pthread_mutex_unlock(&g_lock);
            pthread_t t;
            pthread_create(&t, NULL, extract_thread, NULL);
            pthread_detach(t);
        }
        if (busy) ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Recompiles the game from the game files already set up, with the code-patching cheats now in\n"
                              "cheats.txt (the Game tab marks the ones that need it). Takes as long as the first setup.");
        if (busy) ImGui::TextColored(gold, "%s %.0f%%", job.c_str(), extract_progress() * 100);
        else if (!job.empty()) ImGui::TextUnformatted(job.c_str());
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("DLC");
    {  // the packs in <game files>/dlc (runtime/services/aoc.c): each folder named by its content id
        static std::vector<std::string> packs;  // (content ids)
        static bool scanned;
        if (!scanned) scanned = true, packs = own_dlc();
        if (packs.empty()) {
            ImGui::TextUnformatted("No DLC found.");
        } else {  // (one line; the content ids on hover - 0.2.1 listed them, one per line)
            ImGui::Text("%s installed.", dlc_count((int)packs.size()).c_str());
            if (ImGui::IsItemHovered()) {
                std::string ids;
                for (auto &pk : packs) ids += (ids.empty() ? "" : "\n") + pk;
                ImGui::SetTooltip("%s", ids.c_str());
            }
        }
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("To add DLC later, put each pack's extracted files in dlc/<content id>/romfs/ here "
                            "(Show in Explorer).");
        ImGui::PopTextWrapPos();
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Updates");
    if (const char *no = updater_no_check()) {  // (Wine / Proton)
        ImGui::PushTextWrapPos(0);
        ImGui::Text("This is version %s. %s", FE3H_VERSION, no);
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Release page")) SDL_OpenURL(updater_release_page());
    } else {  // runtime/updater.c: the start screen's check, and a check now
        bool on = g_settings.update_check == UPDATE_ON;
        if (ImGui::Checkbox("Check for updates when " RT_APP_NAME " starts", &on)) {
            g_settings.update_check = on ? UPDATE_ON : UPDATE_OFF;
            settings_save();
        }
        UpdStatus u;
        updater_status(&u);
        bool checking = u.state == UPD_CHECKING, busy = u.state >= UPD_DOWNLOADING && u.state != UPD_FAILED;
        if (checking || busy) ImGui::BeginDisabled();
        if (ImGui::Button("Check now")) updater_check(FE3H_VERSION);
        if (checking || busy) ImGui::EndDisabled();
        ImGui::SameLine();
        if (checking) ImGui::TextUnformatted("Checking...");
        else if (u.state == UPD_LATEST) ImGui::Text("%s is the newest version.", FE3H_VERSION);
        else if (u.state == UPD_CHECK_FAILED) ImGui::TextUnformatted(u.msg);
        else if (u.state >= UPD_AVAILABLE) {
            ImGui::TextColored(gold, "Version %s is available.", u.version);
            ImGui::SameLine();
            if (ImGui::Button(updater_can_install() ? "Update..." : "Release page")) {
                if (updater_can_install()) g_update_popup = true;  // (update_window, below)
                else SDL_OpenURL(updater_release_page());
            }
        } else ImGui::TextDisabled("This is version %s.", FE3H_VERSION);
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("The check asks git.onerag90.de which version is the newest (the request carries your IP address "
                            "and this version number). Updating replaces the program files only: game files, mods, saves, "
                            "settings and cheats stay as they are.");
        ImGui::PopTextWrapPos();
        update_window(false);
    }
    // (no "Game font" section: Three Houses has its own fonts and never asks for the console's shared ones, pl.c)
    if (!kSystemFonts) return;
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Game font");
    import_fonts();
    bool fs = have_font(FONT_STD, 4), fe = have_font(FONT_EXT, 2);
    ImGui::Text("Text: %s    Button icons: %s", fs ? "Nintendo font (imported)" : "substitute (Hiragino Sans)",
                fe ? "imported" : "substitute");
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("Fonts aren't included. For the original look, import your own copies of: "
                        "nintendo_udsg-r_std_003.bfttf (text) and nintendo_ext_003.bfttf (button icons). "
                        ".ttf versions with the same names work too.");
    ImGui::PopTextWrapPos();
    if (!g_font_msg.empty()) ImGui::Text("%s", g_font_msg.c_str());
    static const SDL_DialogFileFilter font_f[] = {{"Switch fonts", "bfttf;ttf"}};
    if (ImGui::Button("Import fonts")) SDL_ShowOpenFileDialog(picked_fonts, NULL, g_launcher_win, font_f, 1, NULL, true);
    if (fs || fe) {
        ImGui::SameLine();
        if (ImGui::Button("Use substitute font")) remove_fonts();
    }
}

// ------------------------------------------------------------------ Settings > Mods (start screen only)
// The folders in <game files>/mods (runtime/mods.h): each row turns a mod off or gives its place in the load order
// (mods/load_order.txt, which the game reads when it starts). Adding a mod copies its folder in.
static std::vector<ModInfo> g_mod_list;
static std::vector<std::string> g_mod_desc, g_mod_conflicts;
static std::atomic<bool> g_mods_dirty{true};  // (the add thread sets it)
static std::string g_mod_pick, g_mod_added, g_mod_msg;  // (g_lock) a folder picked to add / the mod just added / result
static bool g_mod_msg_bad;
static int g_mod_conflict_count;
static std::atomic<bool> g_mod_copying{false};

static void SDLCALL picked_mod(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_mod_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

static void mod_message(const std::string &m, bool bad) {
    pthread_mutex_lock(&g_lock);
    g_mod_msg = m, g_mod_msg_bad = bad;
    pthread_mutex_unlock(&g_lock);
}

// Copies a picked mod folder into mods/: the folder holding romfs/ (and dlc/, exefs/), or a romfs folder itself (the
// mod's name: the folder above it).
static void *add_mod_thread(void *arg) {
    std::string src = *(std::string *)arg;
    delete (std::string *)arg;
    while (src.size() > 1 && (src.back() == '/' || src.back() == '\\')) src.pop_back();
    size_t cut = src.find_last_of("/\\");
    std::string base = cut == std::string::npos ? src : src.substr(cut + 1), low = base;
    for (auto &c : low) c = (char)tolower((unsigned char)c);
    std::string name, from = src, mods = g_root + "/mods", to;
    if (is_dir(src + "/romfs") || is_dir(src + "/dlc")) {
        name = base, to = mods + "/" + name;
    } else if (low == "romfs" && cut != std::string::npos) {
        std::string up = src.substr(0, cut);
        size_t c2 = up.find_last_of("/\\");
        name = c2 == std::string::npos ? up : up.substr(c2 + 1), to = mods + "/" + name + "/romfs";
    } else {
        mod_message("No romfs folder in " + base + ". Choose the mod's own folder: the one holding its romfs folder.", true);
        g_mod_copying = false;
        return NULL;
    }
    struct stat big;  // (the game's DATA1.bin is ~7 GB; a mod's own DATA1.bin for a DLC pack is small)
    if (file_exists(src + "/exefs/main") || (stat((src + "/romfs/DATA1.bin").c_str(), &big) == 0 && big.st_size > 1000000000LL) ||
        (stat((src + "/DATA1.bin").c_str(), &big) == 0 && big.st_size > 1000000000LL)) {
        mod_message("That's the game's own files, not a mod. Choose the mod's folder (the one holding its romfs folder).", true);
        g_mod_copying = false;
        return NULL;
    }
    if (name.empty() || name[0] == '.' || is_dir(mods + "/" + name)) {
        mod_message(name.empty() || name[0] == '.' ? "That folder can't be a mod's name." :
                    "There's already a mod named " + name + " in the mods folder.", true);
        g_mod_copying = false;
        return NULL;
    }
    mkdir(mods.c_str(), 0755);
    if (to != mods + "/" + name) mkdir((mods + "/" + name).c_str(), 0755);
    mod_message("Adding " + name + "...", false);
    if (romfs_copy_tree(from.c_str(), to.c_str(), NULL)) {
        mod_message("Added " + name + ": it's on, last in the load order.", false);
        pthread_mutex_lock(&g_lock);
        g_mod_added = name;
        pthread_mutex_unlock(&g_lock);
    } else {
        mod_message("Couldn't copy " + base + " into the mods folder. Delete what got copied (mods/" + name +
                    ", Open mods folder) before trying again.", true);
    }
    g_mods_dirty = true;
    g_mod_copying = false;
    return NULL;
}

static void mods_sort() {
    std::stable_sort(g_mod_list.begin(), g_mod_list.end(), [](const ModInfo &a, const ModInfo &b) {
        if (a.place && b.place) return a.place < b.place;
        if (a.place || b.place) return a.place != 0;
        return strcasecmp(a.name, b.name) < 0;
    });
}

// The rows' descriptions and the conflicts between the mods that are on
static void mods_describe() {
    g_mod_desc.clear();
    for (auto &m : g_mod_list) {
        std::string d;
        if (!m.has_romfs && !m.dlc_packs && !m.has_exefs) {
            d = "No romfs, dlc or exefs folder in it: not a mod this can load.";
        } else {
            char b[512];
            if (m.has_romfs) {
                snprintf(b, sizeof b, "Files: %d new, %d replacing the game's.", m.new_files, m.replaced_files);
                d += b;
                if (m.index_changed || m.index_added) {
                    snprintf(b, sizeof b, " Update index: %d entr%s changed, %d added.", m.index_changed,
                             m.index_changed == 1 ? "y" : "ies", m.index_added);
                    d += b;
                }
            }
            if (m.dlc_packs) {
                snprintf(b, sizeof b, "%sFiles for %d DLC pack%s.", d.empty() ? "" : " ", m.dlc_packs, m.dlc_packs == 1 ? "" : "s");
                d += b;
            }
            if (m.text & MOD_TEXT_EU) d += "\n\nChanges the European English text: set Language to English (UK) to see it.";
            if (m.text & MOD_TEXT_US) d += "\n\nChanges the US English text: set Language to English (US) to see it.";
            if (m.has_exefs) d += std::string(d.empty() ? "" : "\n\n") + "Has an exefs folder: its patches to the game's data are applied, code changes "
                                  "can't apply to " RT_APP_NAME ".";
        }
        d += "\n\nLeft / right: off, or its place in the load order. Where two mods change the same thing, the later one "
             "wins. Applies when the game starts.";
        g_mod_desc.push_back(d);
    }
    g_mod_conflicts.clear();
    int n = mods_check_conflicts(g_root.c_str(), g_mod_list.data(), (int)g_mod_list.size(), [](void *ctx, const char *t) {
        auto *v = (std::vector<std::string> *)ctx;
        if (v->size() < 40) v->push_back(t);  // (the first ones: a long list helps no one)
    }, &g_mod_conflicts);
    if (n > (int)g_mod_conflicts.size())
        g_mod_conflicts.push_back("... and " + std::to_string(n - (int)g_mod_conflicts.size()) + " more (the log lists "
                                  "the first ones when the game starts).");
    g_mod_conflict_count = n;
}

static void mods_changed() {  // (after a place changed) saved, re-sorted, described again
    if (!mods_save_order(g_root.c_str(), g_mod_list.data(), (int)g_mod_list.size()))
        mod_message("Couldn't save the load order (mods/load_order.txt).", true);
    mods_sort();
    mods_describe();
}

extern "C" void launcher_mods_tab(float sc) {  // (menu.mm declares it inside extern "C")
    static int last_frame = -10;  // (shown again after a while: scanned again, for mods added outside)
    if (ImGui::GetFrameCount() - last_frame > 2) g_mods_dirty = true;
    last_frame = ImGui::GetFrameCount();
    pthread_mutex_lock(&g_lock);
    std::string pick, added;
    pick.swap(g_mod_pick);
    if (!g_mod_copying) added.swap(g_mod_added);  // (taken with the scan below, once the copy is done)
    std::string msg = g_mod_msg;
    bool msg_bad = g_mod_msg_bad;
    pthread_mutex_unlock(&g_lock);
    if (!pick.empty() && !g_mod_copying) {
        g_mod_copying = true;
        pthread_t t;
        std::string *arg = new std::string(pick);
        if (pthread_create(&t, NULL, add_mod_thread, arg) == 0) pthread_detach(t);
        else delete arg, g_mod_copying = false, mod_message("Couldn't start copying the mod.", true);
    }
    if (g_mods_dirty && !g_mod_copying) {
        g_mods_dirty = false;
        static ModInfo buf[64];
        int n = mods_scan(g_root.c_str(), buf, 64);
        g_mod_list.assign(buf, buf + n);
        if (!added.empty()) {  // (a mod just added: on, last)
            int last = 0;
            for (auto &m : g_mod_list) last = std::max(last, m.place);
            for (auto &m : g_mod_list)
                if (added == m.name && !m.place) m.place = last + 1;
            mods_changed();
        } else {
            mods_describe();
        }
    }

    opt_begin("##mods", sc);
    int on = 0;
    for (auto &m : g_mod_list) on += m.place != 0;
    if (g_mod_list.empty())  // (no "Mods" section title: the tab says it)
        opt_action("No mods yet", "", "Mods change the game's data: translations, overhauls. Each goes in its own folder in "
                   "the mods folder, as for Yuzu / Ryujinx: <mod>/romfs/..., and <mod>/dlc/<content id>/romfs/... for a "
                   "DLC pack's files. Use Add a mod below, or put them there yourself.");
    for (size_t i = 0; i < g_mod_list.size(); i++) {
        ModInfo &m = g_mod_list[i];
        int places = on + (m.place ? 0 : 1);
        static std::vector<std::string> labels;
        labels.assign(1, "Off");
        for (int k = 1; k <= places; k++) labels.push_back("On  \xc2\xb7  " + std::to_string(k));
        std::vector<const char *> names;
        for (auto &l : labels) names.push_back(l.c_str());
        int v = m.place;
        if (!m.has_romfs && !m.dlc_packs && !m.has_exefs) opt_disable_next();
        if (opt_choice(m.name, &v, names.data(), (int)names.size(), 0, g_mod_desc[i].c_str(), false) && v != m.place) {
            int old = m.place;
            for (auto &o : g_mod_list) {  // (out of its old place, into the new one)
                if (&o == &m) continue;
                if (old && o.place > old) o.place--;
            }
            for (auto &o : g_mod_list) {
                if (&o == &m) continue;
                if (v && o.place >= v) o.place++;
            }
            m.place = v;
            mods_changed();
            break;  // (the list was re-sorted: drawn again next frame)
        }
    }
    // English: the text a mod changes is the US or the European one; the game reads the one its language picks
    int need = 0;
    for (auto &m : g_mod_list)
        if (m.place) need |= m.text;
    const char *lang = settings_language();
    if (need == MOD_TEXT_EU || need == MOD_TEXT_US) {
        const char *want = need == MOD_TEXT_EU ? "en-GB" : "en-US";
        opt_section("Language");
        if (!strcmp(lang, want)) {  // (already right: said so, nothing to do)
            opt_disable_next();
            opt_action("Language", settings_language_name(), need == MOD_TEXT_EU ?
                       "The mods that are on change the European English text, which the game reads with Language set "
                       "to English (UK), as it is now." :
                       "The mods that are on change the US English text, which the game reads with Language set to "
                       "English (US), as it is now.");
        } else {
            if (opt_action(need == MOD_TEXT_EU ? "Use English (UK)" : "Use English (US)", settings_language_name(),
                           need == MOD_TEXT_EU ? "A mod that's on changes the European English text, which the game "
                           "reads with Language set to English (UK). Sets it (Settings > Game > Language)."
                           : "A mod that's on changes the US English text, which the game reads with Language set to "
                           "English (US). Sets it (Settings > Game > Language).")) {
                for (int i = 1; i < N_LANGUAGES; i++)
                    if (!strcmp(g_language_codes[i], want)) g_settings.language = i;
                settings_save();
            }
        }
    } else if (need == (MOD_TEXT_EU | MOD_TEXT_US)) {
        opt_section("Language");
        opt_disable_next();
        opt_action("Mixed English", "", "Mods that are on change both the US and the European English text: the game "
                   "shows one of them (Language: English (US) or English (UK)).");
    }
    if (!g_mod_conflicts.empty()) {
        opt_section("Conflicts");
        std::string all;
        for (auto &c : g_mod_conflicts) all += (all.empty() ? "" : "\n\n") + c;
        char nb[32];
        snprintf(nb, sizeof nb, "%d", g_mod_conflict_count);
        opt_action("Between mods that are on", nb, all.c_str());
    }
    opt_section("Mods folder");
    // (the result goes in this row - its value and description - where it's seen: below the rows it was out of view)
    std::string add_desc = "Copies a mod's folder (the one holding its romfs folder) into the mods folder, and turns it "
                           "on.";
    if (!msg.empty()) add_desc = msg + "\n\n" + add_desc;
    if (g_mod_copying) opt_disable_next();
    if (opt_action("Add a mod", g_mod_copying ? "Adding..." : msg.empty() ? "" : msg_bad ? "Not added" : "Added",
                   add_desc.c_str())) {
        mod_message("", false);
        SDL_ShowOpenFolderDialog(picked_mod, NULL, g_launcher_win, NULL, false);
    }
    if (opt_action("Open mods folder", "", "Mods can also be put there by hand: one folder per mod. Turn them on here.")) {
        mkdir((g_root + "/mods").c_str(), 0755);
        reveal_folder(g_root + "/mods");
    }
    opt_end();
}

extern "C" void launcher_run(const char *root) {
    g_root = root;
    g_start_screen = 1;
    ui_window_init();  // (the settings are read in here: runtime/nvn/vulkan/device.c)
    {  // updates (runtime/updater.c): what the last update left, then the check (once per run, if the player agreed)
        static bool once;
        if (!once) {
            once = true;
            updater_startup();
            if (g_settings.update_check == UPDATE_ON) updater_check(FE3H_VERSION);
            else fprintf(stderr, "[update] no check (%s)\n", g_settings.update_check == UPDATE_OFF ? "turned off" : "not asked yet");
        }
    }
    SDL_Window *win = ui_window();
    g_launcher_win = win;
#ifdef __APPLE__
    CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
    id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
    id<MTLCommandQueue> queue = [dev newCommandQueue];
#else
    GpuDevice dev = NULL;
#endif

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // fonts belong to this context: back here via "Title screen" (in-place reboot) the previous run's are gone with
    // its context, so load them again (a stale pointer here aborted in PushFont - user, 0.1 RC)
    g_font_small = g_font_menu = g_font_title = g_font_serif = NULL;
    // Baloo 2 SemiBold (OFL, shipped: third_party/fonts/Baloo2) - rounded, game-like; it runs small, hence the sizes
    char baloo[1024];
    std::string own = rt_resource("Baloo2-SemiBold.ttf", "third_party/fonts/Baloo2/Baloo2-SemiBold.ttf", baloo, sizeof baloo) ? baloo : "";
    const char *fonts[] = {getenv("LARECOMP_LAUNCHER_FONT") ? getenv("LARECOMP_LAUNCHER_FONT") : "",  // (test)
                           own.c_str(), "fonts/nintendo_udsgr_std_003.ttf", "/System/Library/Fonts/Avenir Next.ttc",
                           "/System/Library/Fonts/Helvetica.ttc", "C:/Windows/Fonts/segoeui.ttf"};
    static const ImWchar ranges[] = {0x20, 0xFF, 0x0400, 0x04FF, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0x25B8, 0x25B8, 0};  // + Cyrillic ‹ › → ✓ ▸
    // Cyrillic (folder names, mod names - #25): Baloo 2 has none, so it comes from a system font, merged in at 77% of
    // Baloo 2's size (Segoe UI at the start screen's plain system-font size came out ~1.35x too small next to Baloo 2's
    // capitals at 1440p - 2026-11-25; baselines line up on their own)
    static const ImWchar cyrillic[] = {0x0400, 0x04FF, 0};
    const char *cyr = NULL;
    for (const char *p : {"C:/Windows/Fonts/segoeui.ttf", "C:/Windows/Fonts/tahoma.ttf", "/System/Library/Fonts/Helvetica.ttc",
                          "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
                          "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", "/usr/share/fonts/noto/NotoSans-Regular.ttf",
                          "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"})
        if (!cyr && file_exists(p)) cyr = p;
    auto add_font = [&](const char *p, float px, bool b2, float b2_scale) {
        ImFont *f = io.Fonts->AddFontFromFileTTF(p, px * (b2 ? b2_scale : 1), NULL, ranges);
        if (f && b2 && cyr) {
            ImFontConfig m;
            m.MergeMode = true;
            m.OversampleH = 1;
            m.PixelSnapH = true;
            io.Fonts->AddFontFromFileTTF(cyr, px * b2_scale * 0.77f, &m, cyrillic);
        }
        return f;
    };
    for (const char *p : fonts) {
        if (g_font_menu || !*p || !file_exists(p)) continue;
        bool b2 = p == own.c_str() || getenv("LARECOMP_LAUNCHER_FONT");
        g_font_small = add_font(p, 30, b2, 1.75f);
        g_font_menu = add_font(p, 52, b2, 1.85f);
        g_font_title = add_font(p, 92, b2, 2.3f);
        if (b2) fprintf(stderr, "[launcher] Cyrillic: %s\n", cyr ? cyr : "no system font with it found");
    }
    if (!g_font_menu) g_font_small = g_font_menu = g_font_title = io.Fonts->AddFontDefault();
    // the title's serif: EB Garamond (OFL, shipped: third_party/fonts/EBGaramond), close to the game's own lettering
    char serif[1024];
    g_font_serif = rt_resource("EBGaramond12-Regular.ttf", "third_party/fonts/EBGaramond/EBGaramond12-Regular.ttf", serif, sizeof serif)
                       ? io.Fonts->AddFontFromFileTTF(serif, 160) : g_font_title;
    ImGuiStyle &st = ImGui::GetStyle();
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.08f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.14f);
    st.Colors[ImGuiCol_NavCursor] = THEME_GOLD;
    st.FrameRounding = st.WindowRounding = 10;
#ifdef __APPLE__
    ImGui_ImplSDL3_InitForMetal(win);
    ImGui_ImplMetal_Init(dev);
#else
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
#endif
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    // an older version's game data image: the game reads the romfs/ folder itself now - 5.8 GB back
    if (check_copied_files(g_root).empty() && file_exists(g_root + "/romfs.bin") &&
        rt_remove_game_file(g_root.c_str(), "romfs.bin"))
        fprintf(stderr, "[launcher] removed the old game data image (romfs.bin)\n");
    // ... and each DLC pack's (runtime/services/aoc.c does it too, but only once the game looks for DLC)
    if (DIR *d = opendir((g_root + "/dlc").c_str())) {
        while (struct dirent *e = readdir(d)) {
            std::string id = e->d_name, pk = g_root + "/dlc/" + id;
            if (id.size() != 16 || id.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) continue;
            if (!is_dir(pk + "/romfs") || !file_exists(pk + "/romfs.bin")) continue;
            if (remove((pk + "/romfs.bin").c_str()) == 0)
                fprintf(stderr, "[launcher] removed DLC %s's old data image (romfs.bin)\n", id.c_str());
            else
                fprintf(stderr, "[launcher] couldn't remove %s/romfs.bin (%s)\n", pk.c_str(), strerror(errno));
        }
        closedir(d);
    }
    std::string status = check_game_files(g_root);
    if (status.empty()) load_background(dev);
    std::vector<std::string> seeds;  // (no randomizer seeds for this game: PLAY is the game itself)
    std::vector<std::string> choices = {"Vanilla"};
    choices.insert(choices.end(), seeds.begin(), seeds.end());
    int choice = 0;
    for (size_t i = 0; i < seeds.size(); i++)
        if (seeds[i] == g_settings.rando_seed) choice = (int)i + 1;
    Page page = status.empty() ? MAIN : SETUP;
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: settings[:<tab>] / askdelete / setup
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    if (shot_at) {
#ifdef __APPLE__
        layer.framebufferOnly = NO;
#endif
        const char *pg = strchr(getenv("LARECOMP_LAUNCHER_SHOT"), ':');
        if (pg && (!strncmp(pg + 1, "settings", 8) || !strcmp(pg + 1, "askdelete"))) page = SETTINGS, menu_tabs_focus(true);
        if (pg && !strcmp(pg + 1, "setup")) page = SETUP;
        if (pg && !strncmp(pg + 1, "fail", 4)) page = SETUP, set_failure(atoi(pg + 5));  // (the failure messages)
        if (pg && !strncmp(pg + 1, "settings", 8) && pg[9] == ':') g_tab_request_ext = atoi(pg + 10);  // settings:<tab>
        if (pg && !strcmp(pg + 1, "delete")) page = SETUP, g_confirm_delete = true;
        if (pg && !strcmp(pg + 1, "tip")) g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strcmp(pg + 1, "aspect")) g_settings.aspect_asked = g_settings.menu_tip_seen = false, g_tip_test = true;
    }

    static int runs;  // (test: =once - only the first time, so a "Title screen" reboot lands on the start screen)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    if (ap && status.empty() && !(runs && !strcmp(ap, "once"))) play = true;  // (test: PLAY at once)
    runs++;
    if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {  // (test) <folder>: set the game files up, log, exit
        g_src = t;
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n", g_job.c_str(), check_game_files(g_root).empty() ? "READY" : "NOT READY");
        exit(0);
    }
    if (const char *t = getenv("LARECOMP_LAUNCHER_SETUP")) {  // (test) <folder>: Set up started on the start screen
        g_src = t;
        g_busy = true;
        page = SETUP;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (getenv("LARECOMP_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        bool ok = rt_remove_game_files(g_root.c_str());
        status = check_game_files(g_root);
        fprintf(stderr, "[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
        if (!status.empty()) { g_bg = 0; page = SETUP; }
    }
    UiMenuPad pad;
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen)
        {  // no update while the setup / a game-code build uses the program folder's helpers (lasgen, zig)
            pthread_mutex_lock(&g_lock);
            bool b = g_busy;
            pthread_mutex_unlock(&g_lock);
            updater_set_blocked(b);
        }
        // the seed PLAY would start, kept current (Settings > Gameplay greys out what that seed forces)
        snprintf(g_settings.rando_seed, sizeof g_settings.rando_seed, "%s", choice ? choices[choice].c_str() : "");
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { g_bg = 0; bind_capture_cancel(); settings_save(); page = SETUP; }
        }
        if (g_play_seed_req) {  // the Randomizer tab's Play: that seed, then PLAY as if pressed (first-launch questions)
            g_play_seed_req = false;
            choice = 0;
            bind_capture_cancel();
            settings_save();
            page = MAIN;
            g_play_pending = true;
        }
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            menu_window_event(&e);
            if (page == SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            if (!launcher_pad_event(e, pad)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) exit(0);
        }
        // extraction finished: re-check, load the background
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) { load_background(dev); page = MAIN; }
        }
        was_busy = busy;

#ifdef __APPLE__
        int w, h;
        SDL_GetWindowSizeInPixels(win, &w, &h);
        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            if (!drawable) { SDL_Delay(16); continue; }
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = drawable.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.06, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            ImGui_ImplMetal_NewFrame(rp);
#else
        {
            // one frame per refresh of the window's display: the swapchain presents without waiting (mailbox, for the
            // game's own pacing: device.c), so the start screen alone would draw as fast as the GPU goes
            static uint64_t next_frame;
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
            uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
            bool on_time = next_frame > now && next_frame - now <= period;  // (else late, or the rate changed: start over)
            if (on_time) plat_sleep_until_ns(next_frame);
            next_frame = (on_time ? next_frame : now) + period;
            static const float clear_col[4] = {0.04f, 0.05f, 0.06f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
#endif
            ImGui_ImplSDL3_NewFrame();
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            pad.sync(io, g_stick);
            ui_nav_repeat(io, ui_text_busy());
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = ds.y / 720.0f;  // the title page's layout scale (fonts are built for ~2x)
            // (Settings / Game Files: ui_scale's text size)
            ImGui::GetIO().FontGlobalScale = page == MAIN ? s * 0.5f : ui_font(ds.y);
            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            float ia = g_bg ? (float)g_bg_w / g_bg_h : 1, wa = ds.x / ds.y;
            if (g_bg && ia > wa * 1.15f) {  // a banner (wider than the window): the full width, centred, fading into the dark
                float h = ds.x / ia, y = (ds.y - h) * 0.5f;
                ImU32 d = IM_COL32(3, 6, 8, 255), z = IM_COL32(3, 6, 8, 0);
                bg->AddRectFilled(ImVec2(0, 0), ds, d);
                bg->AddImage(BG_TEXID, ImVec2(0, y), ImVec2(ds.x, y + h));
                bg->AddRectFilledMultiColor(ImVec2(0, y - 1), ImVec2(ds.x, y + h * 0.25f), d, d, z, z);
                bg->AddRectFilledMultiColor(ImVec2(0, y + h * 0.75f), ImVec2(ds.x, y + h + 1), z, z, d, d);
            } else if (g_bg) {  // cover the window, keep the aspect
                ImVec2 uv0(0, 0), uv1(1, 1);
                if (wa > ia) { float v = ia / wa; uv0.y = (1 - v) / 2; uv1.y = 1 - uv0.y; }
                else { float u = wa / ia; uv0.x = (1 - u) / 2; uv1.x = 1 - uv0.x; }
                bg->AddImage(BG_TEXID, ImVec2(0, 0), ds, uv0, uv1);
            } else {
                bg->AddRectFilledMultiColor(ImVec2(0, 0), ds, IM_COL32(16, 22, 44, 255), IM_COL32(38, 46, 82, 255),
                                            IM_COL32(12, 16, 32, 255), IM_COL32(6, 8, 18, 255));
            }
            {  // a shadow banner fading in from the left behind the menu, and one from the right behind the version
                const float stops[][2] = {{0.0f, 225}, {0.3f, 215}, {0.44f, 165}, {0.55f, 95}, {0.64f, 35}, {0.74f, 0}};
                for (int i = 0; i + 1 < (int)(sizeof stops / sizeof stops[0]); i++) {
                    ImU32 a = IM_COL32(3, 7, 10, (int)stops[i][1]), b = IM_COL32(3, 7, 10, (int)stops[i + 1][1]);
                    bg->AddRectFilledMultiColor(ImVec2(ds.x * stops[i][0], 0), ImVec2(ds.x * stops[i + 1][0], ds.y), a, b, b, a);
                }
                float y0 = ds.y - 190 * s, y1 = ds.y - 135 * s, y2 = ds.y - 40 * s, y3 = ds.y, x0r = ds.x * 0.5f;
                ImU32 c0 = IM_COL32(3, 7, 10, 0), c1 = IM_COL32(3, 7, 10, 235);
                bg->AddRectFilledMultiColor(ImVec2(x0r, y0), ImVec2(ds.x, y1), c0, c0, c1, c0);  // (feathered top)
                bg->AddRectFilledMultiColor(ImVec2(x0r, y1), ImVec2(ds.x, y2), c0, c1, c1, c0);
                bg->AddRectFilledMultiColor(ImVec2(x0r, y2), ImVec2(ds.x, y3), c0, c1, c0, c0);  // (feathered bottom)
            }

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
            ImGui::SetScrollX(0);  // (the start screen never scrolls; a long seed name or a stray nav move mustn't shift it)
            ImGui::SetScrollY(0);
            float x0 = 90 * s;
            ImGui::SetCursorPos(ImVec2(x0, 120 * s));
            ImGui::PushFont(g_font_title);
            if (page == MAIN) {  // the title in the serif (not behind the Settings / Game Files windows): "FIRE EMBLEM" and
                                 // "RECOMPILED" letter-spaced above and below "Three Houses", pale gold to bronze
                ImDrawList *dl = ImGui::GetWindowDrawList();
                ImVec2 o = ImGui::GetWindowPos();
                float big = 80 * s, small = 22.5f * s;
                auto spaced = [&](ImVec2 at, const char *str, ImU32 col) {  // capitals with tracking, a shadow under
                    for (const char *c = str; *c; c++) {
                        char ch[2] = {*c, 0};
                        if (*c != ' ') {
                            for (float d : {2.0f, 1.0f})
                                dl->AddText(g_font_serif, small, ImVec2(at.x + d * s, at.y + d * s), IM_COL32(2, 6, 8, 140), ch);
                            dl->AddText(g_font_serif, small, at, col, ch);
                        }
                        at.x += g_font_serif->CalcTextSizeA(small, FLT_MAX, 0, ch).x + small * (*c == ' ' ? 0.55f : 0.30f);
                    }
                };
                spaced(ImVec2(o.x + x0 + 3 * s, o.y + 130 * s), "FIRE EMBLEM", IM_COL32(222, 204, 160, 255));
                text_fx(dl, g_font_serif, big, ImVec2(o.x + x0, o.y + 160 * s), IM_COL32(248, 236, 204, 255),
                        IM_COL32(196, 152, 82, 255), "Three Houses", 2 * s);
                spaced(ImVec2(o.x + x0 + 3 * s, o.y + 255 * s), "RECOMPILED", IM_COL32(196, 206, 214, 235));
            }
            ImGui::PopFont();
            ImGui::SetCursorPos(ImVec2(x0, 285 * s));
            // typing in a text field / the on-screen keyboard (osk.h): B / Esc are for it, not "back" (from the frame
            // before too, so the Esc that ends the typing doesn't also leave the page)
            static bool typed_before;
            bool typing = typed_before || ui_text_busy();

            if (page == MAIN) {
                {  // the four items close together, the block anchored where QUIT always was (the gap to the status
                   // line stays)
                    ImGui::PushFont(g_font_menu);
                    float h = ImGui::CalcTextSize("A").y, sp = ImGui::GetStyle().ItemSpacing.y;
                    ImGui::PopFont();
                    auto pitch = [&](float gap) { return h + 6 + gap * h + (gap >= 0 ? 2 : 1) * sp; };
                    g_menu_gap = -0.18f;
                    ImGui::SetCursorPosY(305 * s + 3 * pitch(0.35f) - 3 * pitch(g_menu_gap));
                }
                bool hov = false;
                // Prepare Shaders running (below): everything waits for it, or its Cancel
#ifndef __APPLE__
                int prep_ph = vk_prepare_status(NULL, NULL, NULL);
                bool preparing = prep_ph == 1 || prep_ph == 2;
#else
                bool preparing = false;
#endif
                ImGui::BeginDisabled(preparing);
                char label[192];
                snprintf(label, sizeof label, "Play");
                ImGui::SetCursorPosX(x0);
                // a long seed name may run past the other items (to 80% of the window); beyond that the line shrinks
                ImGui::PushFont(g_font_menu);
                float fit = (ds.x * 0.8f - x0) / ImGui::CalcTextSize(label).x;
                ImGui::PopFont();
                if (fit < 1) ImGui::SetWindowFontScale(fit < 0.55f ? 0.55f : fit);
                // the ‹ › arrows are clickable with the mouse: they cycle Vanilla / seeds instead of starting the game
                int arrow = 0;
                {
                    ImGui::PushFont(g_font_menu);
                    ImVec2 at = ImGui::GetCursorScreenPos();
                    (void)at;  // (one choice: no arrows to click)
                    ImGui::PopFont();
                }
                static bool focused_once;
                if (!focused_once) { ImGui::SetKeyboardFocusHere(); focused_once = true; }
                ImVec2 play_at = ImGui::GetCursorScreenPos();
                bool pressed = menu_item(label, status.empty(), &hov);
                if (status.empty()) {  // PLAY twinkles now and then while the game is ready
                    ImGui::PushFont(g_font_menu);
                    float w = ImGui::CalcTextSize("Play").x, h = ImGui::CalcTextSize("Play").y;
                    ImGui::PopFont();
                    float t = (float)ImGui::GetTime(), ph = fmodf(t, 3.6f), ph2 = fmodf(t + 0.45f, 3.6f);
                    float k1 = ph < 0.9f ? sinf(ph / 0.9f * 3.14159265f) : 0, k2 = ph2 < 0.7f ? sinf(ph2 / 0.7f * 3.14159265f) : 0;
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    sparkle(dl, ImVec2(play_at.x + w + h * 0.05f, play_at.y + h * 0.22f), h * 0.2f, k1, t * 0.6f);
                    sparkle(dl, ImVec2(play_at.x + w - h * 0.32f, play_at.y + h * 0.08f), h * 0.11f, k2 * 0.8f, -t * 0.8f);
                }
                ImGui::SetWindowFontScale(1.0f);
                if (pressed && arrow && ImGui::IsMouseReleased(0)) {  // (a mouse click on an arrow: cycle)
                    choice = (choice + arrow + (int)choices.size()) % (int)choices.size();
                    pressed = false;
                }
                // first PLAY ever: the aspect ratio question, then how to reach our menu, then the game
                if (g_play_pending && status.empty()) pressed = true, g_play_pending = false;
                if (pressed) {
                    if (!g_settings.aspect_asked) ImGui::OpenPopup("##aspect");
                    else if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                    else play = true;
                }
                if (g_tip_test) ImGui::OpenPopup(g_settings.aspect_asked ? "##menutip" : "##aspect"), g_tip_test = false;
                if (aspect_prompt()) {
                    if (g_settings.menu_tip_seen) play = true;
                    else ImGui::OpenPopup("##menutip");
                }
                if (menu_tip()) play = true;
#ifndef __APPLE__
                // Prepare Shaders (test: shown with pipeline libraries on, LARECOMP_VK_GPL=1): every shader in the
                // game files built now, before playing - or play straight away and they're built as they come up
                if (status.empty() && !busy && vk_prepare_available()) {
                    ImGui::SetCursorPosX(x0);
                    if (menu_item("Prepare Shaders (experimental)", true)) vk_prepare_start(g_root.c_str());
                }
#endif
                ImGui::EndDisabled();
                if (!preparing) update_window(true);  // (the one-time update question; a newer release's window -
                ImGui::BeginDisabled(preparing);      //  not while preparing: B / Esc there is the Cancel)
                if (hov && status.empty()) {
                    if (ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft))
                        choice = (choice + (int)choices.size() - 1) % (int)choices.size();
                    if (ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight))
                        choice = (choice + 1) % (int)choices.size();
                    // left / right are ours while PLAY is selected: ImGui's navigation would otherwise take them too,
                    // find nothing beside PLAY and scroll the window (PLAY loses its highlight, the cycling stops)
                    ImGuiID own = ImGui::GetID("##play_lr");
                    for (ImGuiKey k : {ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight})
                        ImGui::SetKeyOwner(k, own);
                }
                ImGui::SetCursorPosX(x0);
                if (g_refocus == SETTINGS) ImGui::SetKeyboardFocusHere(), g_refocus = MAIN;  // (back from Settings: it
                if (menu_item("Settings", true)) {                                             //  stays selected)
                    static bool opened;
                    menu_tabs_focus(!opened);  // (first time this session: Prelaunch; later: the selected tab)
                    opened = true;
                    page = SETTINGS;
                }
                if (!status.empty() || busy) {  // (once set up, the game files are kept up in Settings > Prelaunch)
                    ImGui::SetCursorPosX(x0);
                    if (g_refocus == SETUP) ImGui::SetKeyboardFocusHere(), g_refocus = MAIN;
                    if (menu_item("Set Up Game Files", !busy)) page = SETUP;
                }
                ImGui::SetCursorPosX(x0);
                if (menu_item("Quit", true)) exit(0);
                ImGui::EndDisabled();
                g_menu_gap = 0.35f;
#ifndef __APPLE__
                static bool prep_cancelling;
                if (!preparing) prep_cancelling = false;
                if (preparing) {  // everything dimmed, the progress in front; B / Esc cancels (what's built is kept)
                    if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                        vk_prepare_cancel();
                        prep_cancelling = true;
                    }
                    float f = 0;
                    int done = 0, total = 0;
                    int ph = vk_prepare_status(&f, &done, &total);
                    float sc = ui_scale(ds.y);
                    ImDrawList *fg = ImGui::GetForegroundDrawList();
                    ImVec2 o = ImGui::GetMainViewport()->Pos;
                    fg->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), IM_COL32(0, 0, 0, 170));
                    const char *title = "Preparing shaders (experimental)";
                    char line[200];
                    if (prep_cancelling) snprintf(line, sizeof line, "Cancelling...");
                    else if (ph == 1) snprintf(line, sizeof line, "Reading the game files, building shaders: %d so far   %d%%", done, (int)(f * 100));
                    else snprintf(line, sizeof line, "Building shaders: %d of %d   %d%%", done, total, (int)(f * 100));
                    char cancel_note[160];
                    snprintf(cancel_note, sizeof cancel_note, "%s / Esc: cancel and play now (shaders are then built as you play).",
                             bind_pad_label(face_bindings().back, bind_label_family()));
                    const char *const notes[] = {"This only needs to be done once and may take a few minutes.",
                                                 "Experimental: some battle effects can't be prepared yet, the first",
                                                 "battle may still stutter once; it's smooth from the second time on.",
                                                 cancel_note};
                    const int nnotes = 4;
                    float fgs = ImGui::GetIO().FontGlobalScale;
                    float tfs = g_font_menu->FontSize * fgs * 0.75f, sfs = g_font_small->FontSize * fgs * 0.85f;
                    ImVec2 ts = g_font_menu->CalcTextSizeA(tfs, FLT_MAX, 0, title);
                    float line_h = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, "A").y;
                    float pw = fminf(ds.x * 0.6f, 900 * sc), bar_y = 36 * sc + ts.y + 30 * sc;
                    for (int i = 0; i < nnotes; i++)
                        pw = fmaxf(pw, g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]).x + 96 * sc);
                    pw = fminf(fmaxf(pw, ts.x + 96 * sc), ds.x - 32 * sc);
                    float ph_ = bar_y + 24 * sc + 26 * sc + line_h + 14 * sc + nnotes * line_h + 40 * sc;
                    ImVec2 a(o.x + (ds.x - pw) * 0.5f, o.y + (ds.y - ph_) * 0.5f), b(a.x + pw, a.y + ph_);
                    fg->AddRectFilled(a, b, IM_COL32(13, 18, 31, 250), 14 * sc);
                    fg->AddRect(a, b, THEME_GOLD_SOFT_U32, 14 * sc, 0, 1.5f * sc);
                    fg->AddText(g_font_menu, tfs, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + 36 * sc), THEME_GOLD_U32, title);
                    ImVec2 ba(a.x + 48 * sc, a.y + bar_y), bb(b.x - 48 * sc, a.y + bar_y + 24 * sc);
                    fg->AddRectFilled(ba, bb, IM_COL32(255, 255, 255, 25), 12 * sc);
                    if (f > 0) fg->AddRectFilled(ba, ImVec2(ba.x + (bb.x - ba.x) * f, bb.y), THEME_GOLD_U32, 12 * sc);
                    ImVec2 ls = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, line);
                    fg->AddText(g_font_small, sfs, ImVec2((a.x + b.x - ls.x) * 0.5f, bb.y + 26 * sc), IM_COL32(220, 216, 205, 255), line);
                    for (int i = 0; i < nnotes; i++) {
                        ImVec2 ns = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]);
                        fg->AddText(g_font_small, sfs, ImVec2((a.x + b.x - ns.x) * 0.5f, bb.y + 26 * sc + (i + 1) * line_h + 14 * sc),
                                    IM_COL32(150, 148, 140, 255), notes[i]);
                    }
                }
#endif
            } else if (page == SETTINGS) {
                // the in-game menu's tabs (runtime/ui/menu.mm), in a window like the in-game one; tabs that need a
                // loaded game say so
                float sc = ui_scale(ds.y), w = fminf(ds.x * 0.9f, 1500 * sc), h = ds.y - 2 * 18 * sc;  // (all the height: a slim margin)
                ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ds.x,
                                                          ImGui::GetWindowPos().y + ds.y), IM_COL32(0, 0, 0, 110));
                ImVec2 wp = ImGui::GetWindowPos();
                ImGui::SetCursorScreenPos(ImVec2(wp.x + (ds.x - w) * 0.5f, wp.y + (ds.y - h) * 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, THEME_WINDOW);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 14 * sc);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 24 * sc));
                ImGui::BeginChild("##settings", ImVec2(w, h), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
                theme_trim(sc);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                ImGui::PushFont(g_font_menu);
                ImGui::TextColored(THEME_GOLD, "Settings");
                ImGui::PopFont();
                bool back;
                {  // close: a drawn X in the corner (B / Esc too)
                    float bx = 44 * sc;
                    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
                    back = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
                    ImGui::PopStyleColor();
                    bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
                    ImU32 col = hot ? THEME_GOLD_U32 : THEME_TEXT_DIM_U32;
                    float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * sc * 1.5f;
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * sc);
                    dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
                    dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
                }
                bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);  // (before the pages run, like the menu)
                menu_tabs_draw(sc, g_font_small, g_font_menu, false, prelaunch_tab);
                int cap_dev;
                bind_capture_active(&cap_dev, NULL, NULL);
                if (!popup && !typing && cap_dev < 0 && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                    (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    back = true;
                ImGui::PopFont();
                ImGui::EndChild();
                if (back) {
                    bind_capture_cancel();
                    settings_save();
                    page = MAIN, g_refocus = SETTINGS;
                    choice = 0;
                }
            } else {
                // SETUP: the game files, in a window like Settings (option rows: runtime/ui/option_rows.h) - choose the
                // folder with the game files, set up; once set up, delete. Each row's explanation on the right.
                float sc = ui_scale(ds.y), w = fminf(ds.x * 0.9f, 1500 * sc), h = ds.y - 2 * 18 * sc;
                ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ds.x,
                                                          ImGui::GetWindowPos().y + ds.y), IM_COL32(0, 0, 0, 110));
                ImVec2 wp = ImGui::GetWindowPos();
                ImGui::SetCursorScreenPos(ImVec2(wp.x + (ds.x - w) * 0.5f, wp.y + (ds.y - h) * 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, THEME_WINDOW);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 14 * sc);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 24 * sc));
                ImGui::BeginChild("##setup", ImVec2(w, h), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
                theme_trim(sc);
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                ImGui::PushFont(g_font_menu);
                ImGui::TextColored(THEME_GOLD, "Game Files");
                ImGui::PopFont();
                bool back = false;
                if (!busy) {  // close: the drawn X in the corner, as Settings (B / Esc too)
                    float bx = 44 * sc;
                    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
                    back = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
                    ImGui::PopStyleColor();
                    bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
                    ImU32 col = hot ? THEME_GOLD_U32 : THEME_TEXT_DIM_U32;
                    float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * sc * 1.5f;
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * sc);
                    dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
                    dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
                }
                ImGui::Spacing();

                pthread_mutex_lock(&g_lock);
                std::string src = g_src, job = g_job, job_hint = g_job_hint;
                bool failed = g_job_failed;
                pthread_mutex_unlock(&g_lock);
                bool ready = status.empty() && !busy;  // (set up: the window offers to delete them)
                static double files_gb = -1;
                // chosen: "Selected" with a green check (long paths ran over the label); the path is in the
                // explanation, and choosing again opens the picker again
                std::string src_v = src.empty() ? "Choose..." : "Selected";
                auto check_left_of_value = [&](const std::string &v) {
                    if (v != "Selected") return;
                    ImVec2 rb = ImGui::GetItemRectMax(), ra = ImGui::GetItemRectMin();
                    float fs = ImGui::GetFontSize(), vw = ImGui::CalcTextSize(v.c_str()).x;
                    float x = rb.x - 16 * sc - vw - fs * 0.95f, cy = (ra.y + rb.y) * 0.5f, u = fs * 0.62f;
                    ImU32 g = IM_COL32(120, 220, 120, 255);
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    dl->AddLine(ImVec2(x, cy), ImVec2(x + u * 0.35f, cy + u * 0.35f), g, fs * 0.11f);
                    dl->AddLine(ImVec2(x + u * 0.35f, cy + u * 0.35f), ImVec2(x + u, cy - u * 0.4f), g, fs * 0.11f);
                };
                std::string src_d = "The folder with your own game folders (exefs/romfs) of Fire Emblem: Three Houses for "
                                    "Nintendo Switch, version 1.2.0. The game isn't included with " RT_APP_NAME ".";
                if (!src.empty()) src_d += "\n\nChosen: " + src;
                // the step that's running / its result, under the rows and in the Set up row's explanation
                const std::string &job_line = job;
                std::string ex_d = "Copies the game files " RT_APP_NAME " needs and recompiles the game from them. This only "
                                   "needs to be done once and may take a while. Your own files aren't changed.";
                if (!job.empty()) ex_d += "\n\n" + job + (job_hint.empty() ? "" : ".\n" + job_hint);

                // the controller's cursor starts on the first row (not the X), a few frames while the window lays out
                static int seen_frame = -10, focus_first;  // (not drawn last frame: the window has just opened)
                if (seen_frame != ImGui::GetFrameCount() - 1) focus_first = 4;
                seen_frame = ImGui::GetFrameCount();
                auto first_row = [&] {
                    if (focus_first > 0 && focus_first--) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                };
                opt_begin("##files", sc);
                if (!ready) {
                    opt_section("Your copy of the game");
                    if (busy) opt_disable_next();
                    if (opt_action("Game files folder", src_v.c_str(), src_d.c_str(), true))
                        SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                    check_left_of_value(src_v);
                    first_row();
                    opt_section("Set up");
                    if (busy || (src.empty() && !check_copied_files(g_root).empty())) opt_disable_next();
                    if (opt_action("Set up game files", busy ? "Working..." : "", ex_d.c_str(), true)) {
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                    files_gb = -1;  // (re-measured after a setup)
                } else {
                    // DELETE: frees our copy (runtime/paths.c removes only what the setup made, only inside
                    // the data root). Saves, seeds, settings and the user's own files stay.
                    if (files_gb < 0) files_gb = rt_game_files_size(g_root.c_str()) / 1e9;
                    char gb[32];
                    snprintf(gb, sizeof gb, "%.1f GB", files_gb);
                    opt_section("Installed");  // (the page is "Game Files")
                    if (!g_confirm_delete) {
                        if (opt_action("Delete game files", gb, "Frees the space " RT_APP_NAME "'s copy of the game files takes. "
                                       "Saves and settings are kept, and your own game files aren't touched: you can "
                                       "set the game files up again from them.", true))
                            g_confirm_delete = true;
                        first_row();
                    } else {
                        if (opt_action("Yes, delete them", gb, "Deletes the extracted game files now.", true)) {
                            bool ok = rt_remove_game_files(g_root.c_str());
                            status = check_game_files(g_root);
                            if (ok) set_job("Game files deleted.");
                            else set_job("Couldn't delete the game files", true, "They aren't in " RT_APP_NAME "'s data folder, "
                                         "so they were left alone.");
                            if (!status.empty()) g_bg = 0;
                            g_confirm_delete = false, files_gb = -1;
                        }
                        if (opt_action("Cancel", "", "Keeps the game files.", true)) g_confirm_delete = false;
                    }
                }
                if (!job_line.empty()) {  // the current step / result
                    ImGui::Dummy(ImVec2(0, 14 * sc));
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextColored(failed ? ImVec4(1, 0.5f, 0.4f, 1) : busy ? THEME_GOLD
                                              : ImVec4(0.45f, 0.95f, 0.55f, 1), "%s", job_line.c_str());
                    if (failed && !job_hint.empty())  // (what to do next, in the rows' own text colour)
                        ImGui::TextColored(ImVec4(0.86f, 0.85f, 0.80f, 1), "%s", job_hint.c_str());
                    ImGui::PopTextWrapPos();
                }
                opt_end();
                if (g_confirm_delete && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                         ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    g_confirm_delete = false;  // (B / Esc: back out of the question first)
                else if (!busy && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                              ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    back = true;
                ImGui::PopFont();
                ImGui::EndChild();
                if (back && !busy) {
                    settings_save();
                    g_confirm_delete = false;
                    page = MAIN, g_refocus = SETUP;
                }
                static bool test_busy = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":extracting");
                if (busy || test_busy) {  // extracting: everything dimmed, a progress bar in front (input waits)
                    ImDrawList *fg = ImGui::GetForegroundDrawList();
                    ImVec2 o = ImGui::GetMainViewport()->Pos;
                    fg->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), IM_COL32(0, 0, 0, 170));
                    float f = test_busy ? 0.42f : extract_progress();
                    // (while the game code is built: what's happening, on whose files - runtime/gamebuild.c)
                    bool recompiling = g_build_frac >= 0;
                    const char *title = recompiling ? "Recompiling the game" : "Setting up the game files";
                    static const char *const notes[] = {"This only needs to be done once and may take a while."};
                    int nnotes = recompiling ? 1 : 0;
                    float fgs = ImGui::GetIO().FontGlobalScale;  // (drawn text isn't scaled by it: the page's text size, as the rest)
                    float tfs = g_font_menu->FontSize * fgs * 0.75f, sfs = g_font_small->FontSize * fgs * 0.85f;
                    ImVec2 ts = g_font_menu->CalcTextSizeA(tfs, FLT_MAX, 0, title);
                    float line_h = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, "A").y;
                    float pw = fminf(ds.x * 0.6f, 900 * sc), bar_y = 36 * sc + ts.y + 30 * sc;
                    for (int i = 0; i < nnotes; i++)  // (wide enough for its text, within the window)
                        pw = fmaxf(pw, g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]).x + 96 * sc);
                    pw = fminf(fmaxf(pw, ts.x + 96 * sc), ds.x - 32 * sc);
                    float ph = bar_y + 24 * sc + 26 * sc + line_h + (nnotes ? 14 * sc + nnotes * line_h : 0) + 40 * sc;
                    ImVec2 a(o.x + (ds.x - pw) * 0.5f, o.y + (ds.y - ph) * 0.5f), b(a.x + pw, a.y + ph);
                    fg->AddRectFilled(a, b, IM_COL32(13, 18, 31, 250), 14 * sc);
                    fg->AddRect(a, b, THEME_GOLD_SOFT_U32, 14 * sc, 0, 1.5f * sc);
                    fg->AddText(g_font_menu, tfs, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + 36 * sc), THEME_GOLD_U32, title);
                    ImVec2 ba(a.x + 48 * sc, a.y + bar_y), bb(b.x - 48 * sc, a.y + bar_y + 24 * sc);
                    fg->AddRectFilled(ba, bb, IM_COL32(255, 255, 255, 25), 12 * sc);
                    if (f > 0) fg->AddRectFilled(ba, ImVec2(ba.x + (bb.x - ba.x) * f, bb.y), THEME_GOLD_U32, 12 * sc);
                    char line[200];
                    snprintf(line, sizeof line, "%s   %d%%", test_busy ? "Setting up the game files..." : job.c_str(),
                             (int)(f * 100));
                    ImVec2 ls = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, line);
                    fg->AddText(g_font_small, sfs, ImVec2((a.x + b.x - ls.x) * 0.5f, bb.y + 26 * sc), IM_COL32(220, 216, 205, 255), line);
                    for (int i = 0; i < nnotes; i++) {
                        ImVec2 ns = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]);
                        fg->AddText(g_font_small, sfs, ImVec2((a.x + b.x - ns.x) * 0.5f, bb.y + 26 * sc + (i + 1) * line_h + 14 * sc),
                                    IM_COL32(150, 148, 140, 255), notes[i]);
                    }
                }
            }

            // status (lower left) and version (lower right) - not under the Settings / Game Files windows
            if (page == MAIN) {
            ImGui::PushFont(g_font_small);
            ImGui::SetCursorPos(ImVec2(x0, ds.y - 118 * s));
            if (status.empty()) {
                {  // a drawn check mark (the Switch font has no ✓)
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    float u = ImGui::GetTextLineHeight();
                    ImU32 g = IM_COL32(140, 230, 140, 255);
                    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + u * 0.1f, p.y + u * 0.55f), ImVec2(p.x + u * 0.35f, p.y + u * 0.8f), g, u * 0.12f);
                    ImGui::GetWindowDrawList()->AddLine(ImVec2(p.x + u * 0.35f, p.y + u * 0.8f), ImVec2(p.x + u * 0.85f, p.y + u * 0.2f), g, u * 0.12f);
                    ImGui::SetCursorPosX(x0 + u * 1.3f);
                }
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1), "Game files ready.");
                ImGui::SetCursorPosX(x0);
                static int ndlc = -1;  // (the packs in <game files>/dlc: runtime/services/aoc.c)
                if (ndlc < 0) ndlc = (int)own_dlc().size();
                const char *ver_s = g_exefs_other ? "not v1.2.0" : "v1.2.0";
                if (ndlc) ImGui::TextColored(ImVec4(0.66f, 0.76f, 0.98f, 1), "Nintendo Switch  \xc2\xb7  %s  \xc2\xb7  %s", ver_s, dlc_count(ndlc).c_str());
                else ImGui::TextColored(ImVec4(0.66f, 0.76f, 0.98f, 1), "Nintendo Switch  \xc2\xb7  %s", ver_s);
#ifndef __APPLE__
                if (vk_prepare_available()) {  // (Prepare Shaders: done for this version and these settings, or not)
                    static int seen_ph = -1;
                    static bool prepared;
                    int ph = vk_prepare_status(NULL, NULL, NULL);
                    if (ph != seen_ph) prepared = vk_prepare_was_done(), seen_ph = ph;  // (the file read when it may change)
                    ImGui::SetCursorPosX(x0);
                    if (prepared) ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1), "Shaders prepared.");
                    else if (ph == 4) ImGui::TextDisabled("Preparing shaders cancelled: what was built is kept.");
                    else ImGui::TextDisabled("Shaders not prepared: they're built as you play.");
                }
#endif
                if (g_exefs_other) {  // (it plays, and a player may be in the middle of it: not a blocker)
                    ImGui::SetCursorPosX(x0);
                    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "!  Your exefs folder isn't from version 1.2.0: set up again");
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("It's usually the base game's, without the update. You can play, but DLC, some mods\n"
                                          "and some settings don't work with it.\n\n"
                                          "Back up the save folder first, and extracted/dlc if you put your DLC there yourself.\n"
                                          "Then extract exefs and romfs again with the 1.2.0 update applied to both, delete the\n"
                                          "game files under Settings > Game Files and set up again.");
                } else if (!g_romfs_dirty.empty()) {  // (mods or edited files in the game files: a crash risk, not a blocker)
                    ImGui::SetCursorPosX(x0);
                    ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "!  Not a clean 1.2.0 copy: %s", g_romfs_dirty.c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("Mods or edited files in the game files can crash the game.\n"
                                          "If it crashes, set up a clean copy of the base game with the 1.2.0 update.");
                }
            } else {
                ImGui::TextColored(ImVec4(1, 0.72f, 0.4f, 1), "!  %s", busy ? "Setting up the game files..." : status.c_str());
                ImGui::SetCursorPosX(x0);
                ImGui::TextDisabled("Set up the game files to play.");
            }
            if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {  // (test) which typeface this window shows
                const char *b = strrchr(f, '/');
                ImGui::GetWindowDrawList()->AddText(ImVec2(ImGui::GetWindowPos().x + 20 * s, ImGui::GetWindowPos().y + 16 * s),
                                                    IM_COL32(255, 255, 255, 255), b ? b + 1 : f);
            }
            {  // version, and a newer release when the update check found one (lower right). The background is
               // always the title movie's still: bright clouds here, under a shadow banner from the right
                ImDrawList *dl = ImGui::GetWindowDrawList();
                ImFont *font = ImGui::GetFont();
                float fs = ImGui::GetFontSize(), right = ImGui::GetWindowPos().x + ds.x - 60 * s;
                auto text = [&](ImVec2 p, float size, ImU32 col, const char *t, bool bold) {
                    for (float d : {2.5f, 1.5f, 0.8f}) dl->AddText(font, size, ImVec2(p.x + d * s, p.y + d * s), IM_COL32(4, 8, 30, 150), t);
                    dl->AddText(font, size, p, col, t);
                    if (bold) dl->AddText(font, size, ImVec2(p.x + 0.7f * s, p.y), col, t);
                };
                std::string ver = RT_APP_NAME " " FE3H_VERSION;  // (LAS's tag stays in LARECOMP_VERSION)
                float vs = fs * 1.4f, y = ImGui::GetWindowPos().y + ds.y - 134 * s;
                ImVec2 vsz = font->CalcTextSizeA(vs, FLT_MAX, 0, ver.c_str());
                text(ImVec2(right - vsz.x, y), vs, IM_COL32(255, 255, 255, 255), ver.c_str(), false);
                UpdStatus upd;
                updater_status(&upd);
                if (upd.state >= UPD_AVAILABLE) {
                    const char *arrow = font->FindGlyphNoFallback(0x2192) ? " \xe2\x86\x92" : " \xe2\x96\xb8";
                    std::string pre = "Update available!  ", link = std::string(updater_can_install() ? "UPDATE TO " : "DOWNLOAD ") +
                                                                      upd.version + arrow;
                    float wp = font->CalcTextSizeA(fs, FLT_MAX, 0, pre.c_str()).x;
                    ImVec2 lsz = font->CalcTextSizeA(fs, FLT_MAX, 0, link.c_str());
                    ImVec2 lp(right - lsz.x, y + vsz.y + 2 * s);
                    text(ImVec2(lp.x - wp, lp.y), fs, IM_COL32(200, 214, 250, 255), pre.c_str(), false);
                    ImGui::SetCursorScreenPos(lp);
                    bool click = ImGui::InvisibleButton("update", lsz);
                    bool hover = ImGui::IsItemHovered();
                    // the menu's hover colours (yellow to orange), lighter while the link itself is hovered
                    ImU32 col = hover ? IM_COL32(255, 238, 150, 255) : IM_COL32(255, 214, 64, 255);
                    ImU32 col_b = hover ? IM_COL32(255, 196, 110, 255) : IM_COL32(255, 160, 50, 255);
                    text_fx(dl, font, fs, lp, col, col_b, link.c_str(), 1.5f * s);
                    text_fx(dl, font, fs, ImVec2(lp.x + 0.7f * s, lp.y), col, col_b, link.c_str(), 0);  // (faux bold)
                    if (hover) {
                        dl->AddLine(ImVec2(lp.x, lp.y + lsz.y), ImVec2(lp.x + lsz.x, lp.y + lsz.y), col, 1.5f * s);
                        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    }
                    if (click) g_update_popup = true;  // (update_window)
                }
            }
            ImGui::PopFont();
            }
            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();

            ImGui::Render();
#ifdef __APPLE__
            ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
            [enc endEncoding];
            id<MTLTexture> shot = nil;
            if (shot_at && ++frame == shot_at) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:drawable.texture.pixelFormat
                                             width:drawable.texture.width height:drawable.texture.height mipmapped:NO];
                td.storageMode = MTLStorageModeShared;
                shot = [dev newTextureWithDescriptor:td];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl copyFromTexture:drawable.texture toTexture:shot];
                [bl endEncoding];
            }
            [cb presentDrawable:drawable];
            [cb commit];
            if (shot) {
                [cb waitUntilCompleted];
                save_png(shot, getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png");
                exit(0);
            }
#else
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd(),
                                            (VkPipeline)(uintptr_t)vk_imgui_pipeline());
            bool shot = shot_at && ++frame == shot_at;
            vk_frame_end(shot ? getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png" : NULL);
            if (shot) exit(0);
#endif
        }
    }
    // play: remember the choice, hand the window to the game
    snprintf(g_settings.rando_seed, sizeof g_settings.rando_seed, "%s", choice ? choices[choice].c_str() : "");
    settings_save();
#ifdef __APPLE__
    ImGui_ImplMetal_Shutdown();
#else
    vk_imgui_backend_shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_bg = 0;
    g_start_screen = 0;
}
