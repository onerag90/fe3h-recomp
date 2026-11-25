// The upscalers' vendor files, fetched on the player's PC after they accept the vendor's licence (runtime/addons.c;
// the Video tab's "Get AMD FSR" / "Get NVIDIA DLSS" buttons drive it). They can't be shipped with the game:
//   AMD FSR 3 / 4: amd_fidelityfx_upscaler_vk.dll, AMD's signed DLL from the FidelityFX SDK on GitHub, put next to
//                  fe3hrecomp.exe (used right away)
//   NVIDIA DLSS:   NVIDIA's DLSS SDK files from GitHub; fe3h-dlss.dll (runtime/dlss/) is built from them with the zig
//                  shipped with the game, and put next to the exe with nvngx_dlss.dll (used from the next start)
//   Intel XeSS:    libxess.dll from Intel's XeSS SDK on GitHub, next to the exe (used from the next start)
// Every file is a pinned version, checked against its SHA-256 before it is used. Windows only.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { ADDON_FSR, ADDON_DLSS, ADDON_XESS, ADDON_COUNT } AddonKind;

typedef enum {
    ADDON_IDLE,
    ADDON_GETTING_LICENSE,  // downloading the licence text
    ADDON_LICENSE,          // the licence is ready to show (addons_license): waiting for Accept / Cancel
    ADDON_WORKING,          // downloading / checking / building (progress, step)
    ADDON_DONE,             // in place (msg: what happens next)
    ADDON_FAILED,           // msg: what went wrong; nothing was changed next to the exe
} AddonState;

typedef struct {
    AddonState state;
    float progress;  // 0..1 (ADDON_WORKING)
    char step[96];   // what it's doing (ADDON_WORKING)
    char msg[300];
} AddonStatus;

bool addons_supported(AddonKind k);         // this build can fetch it (Windows; DLSS: the shipped compiler is there)
const char *addons_unsupported_why(AddonKind k);  // when not: what to do instead
bool addons_ready(AddonKind k);             // its files are next to the exe (fetched now or before)
void addons_get_license(AddonKind k);       // in the background: the vendor's licence text, then ADDON_LICENSE
const char *addons_license(AddonKind k);    // that text (UTF-8; valid in ADDON_LICENSE)
const char *addons_license_url(AddonKind k);  // the same licence on the vendor's GitHub page (to read in a browser)
const char *addons_name(AddonKind k);       // "AMD FidelityFX SDK" / "NVIDIA DLSS SDK"
void addons_accept(AddonKind k);            // from ADDON_LICENSE: the licence is accepted, fetch (and build) it
void addons_cancel(AddonKind k);            // back to ADDON_IDLE (stops a download; nothing is left next to the exe)
void addons_status(AddonKind k, AddonStatus *out);
bool addons_busy(void);                     // one of them is fetching or building
int addons_generation(AddonKind k);         // changes when its files went in (upscale.c: FSR tries the DLL again)

#ifdef __cplusplus
}
#endif
