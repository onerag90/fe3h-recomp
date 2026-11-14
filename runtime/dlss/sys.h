// The only system headers fe3h-dlss.dll's sources (fe3h_dlss.c, msvc_shim.c) and NVIDIA's NGX headers include. The
// zig compiler shipped with the game keeps just the headers its builds read (tools/zig_slim.sh compiles this file to
// find them), so a new #include here must go in this file.
#pragma once
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
