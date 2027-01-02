# LAS Recomp build
# macOS: Homebrew clang/SDL3/FFmpeg, Metal renderer.
# Windows: MSYS2 UCRT64 shell (see docs/BUILD-windows.md), clang + Vulkan renderer.
# Linux: clang + Vulkan renderer, x86-64 or aarch64 (see docs/linux.md).
UNAME := $(shell uname -s)
comma := ,
ifneq ($(filter MINGW% MSYS% CYGWIN% Windows_NT,$(UNAME) $(OS)),)
PLATFORM := windows
else ifeq ($(UNAME),Linux)
PLATFORM := linux
else
PLATFORM := macos
endif

# Linux: ARCH (x86_64 / aarch64, default this machine's) picks the target, separately from PLATFORM. The generated code
# differs per arch (AArch64 hosts run the guest's FP/SIMD as inline asm, others use the portable C of simd.h), so a
# cross build has its own generated-<arch>/ and build/<arch>/; SYSROOT is the target's root filesystem (headers, libs).
GEN      ?= generated
ifeq ($(PLATFORM),linux)
HOSTARCH := $(patsubst arm64,aarch64,$(shell uname -m))
ARCH     ?= $(HOSTARCH)
ifneq ($(ARCH),$(HOSTARCH))
CROSS    := --target=$(ARCH)-linux-gnu $(if $(SYSROOT),--sysroot=$(SYSROOT))
GEN      := generated-$(ARCH)
B        ?= build/$(ARCH)
endif
GENSIMD  := --simd $(if $(filter aarch64,$(ARCH)),asm,c)
endif

# B: build dir. MACOS_MIN: oldest macOS to run on (default: this one). DEPS: prefix with SDL3 / FFmpeg instead of
# Homebrew's (make deps). `make app` sets all three (build/mac15, 15.0, build/deps); plain `make` uses none.
B         ?= build
MACOS_MIN ?=
DEPS      ?=
MINFLAG  := $(if $(MACOS_MIN),-mmacosx-version-min=$(MACOS_MIN))
CC       := clang $(MINFLAG) $(CROSS)
CXX      := clang++ $(MINFLAG) $(CROSS)
IMGUI    := third_party/imgui
GEN_BASE_FLAGS := -O1 -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -Iruntime
GENFLAGS := $(GEN_BASE_FLAGS)

# The game code (made by `make gen` from your own game files) is its own library next to the app (runtime/gamelib.h);
# the app itself holds none of it
GEN_SRC  := $(wildcard $(GEN)/main/*.c) $(wildcard $(GEN)/sdk/*.c) $(wildcard $(GEN)/subsdk0/*.c)
GEN_OBJ  := $(patsubst %.c,$(B)/obj/%.o,$(patsubst $(GEN)/%,%,$(GEN_SRC))) $(B)/obj/tools/gamelib_entry.o
RT_SRC   := $(wildcard runtime/*.c) $(wildcard runtime/hle/*.c) $(wildcard runtime/services/*.c) \
            $(wildcard runtime/nvn/*.c) $(wildcard runtime/nvn/maxwell/*.c) runtime/platform/$(PLATFORM).c
RT_SRC   += runtime/debug/fe3h_debug.c runtime/debug/debug_history.c
RT_HDRS  := $(wildcard runtime/*.h) $(wildcard runtime/platform/*.h) $(wildcard runtime/nvn/*.h) \
            $(wildcard runtime/nvn/maxwell/*.h) $(wildcard runtime/nvn/vulkan/*.h) $(wildcard runtime/ui/*.h) \
            runtime/dlss/fe3h_dlss.h
RT_HDRS  += $(wildcard runtime/debug/*.h runtime/debug/*.inc) runtime/ui/debug_menu.inc
UI_SRC   := $(wildcard runtime/ui/*.mm)
UI_OBJ   := $(patsubst runtime/%.mm,$(B)/rt/%.o,$(UI_SRC))
IMGUI_OBJ := $(B)/imgui/imgui.o $(B)/imgui/imgui_draw.o $(B)/imgui/imgui_tables.o $(B)/imgui/imgui_widgets.o \
             $(B)/imgui/imgui_impl_sdl3.o

ifeq ($(PLATFORM),macos)
SDL      := $(or $(DEPS),/opt/homebrew/opt/sdl3)
FFMPEG   := $(or $(DEPS),/opt/homebrew/opt/ffmpeg)
EXE      := $(B)/fe3hrecomp
DEPINC   := -I$(SDL)/include -I$(FFMPEG)/include
LDFLAGS  := -L$(SDL)/lib -lSDL3 -Wl,-rpath,$(SDL)/lib -L$(FFMPEG)/lib -lavformat -lavcodec -lavutil -lswscale -Wl,-rpath,$(FFMPEG)/lib \
            -framework CoreFoundation -framework Foundation -framework Metal -framework MetalFX -framework QuartzCore -framework AppKit -framework ImageIO -framework CoreGraphics -framework UniformTypeIdentifiers
BACKEND_SRC := $(wildcard runtime/nvn/*.m)
BACKEND_OBJ := $(patsubst runtime/%.m,$(B)/rt/%.o,$(BACKEND_SRC))
IMGUI_OBJ += $(B)/imgui/imgui_impl_metal.o
UIFLAGS  := -fobjc-arc
GAMELIB  := $(B)/fe3hgame.dylib
GAMELIB_LDFLAGS := -dynamiclib -undefined dynamic_lookup  # (the runtime functions it calls: the app's own)
GAMELIB_SHARED := -shared -Wl,-undefined,dynamic_lookup  # (the same, for the start screen's build: zig cc)
else ifeq ($(PLATFORM),linux)
EXE      := $(B)/fe3hrecomp
DEPINC   := $(if $(DEPS),-I$(DEPS)/include)
ifeq ($(ARCH),x86_64)
# Keep the two trailing spaces in the historical Linux v3 hash input.
LINUX_GENARCH_V3 := -march=x86-64-v3  # the default target for the lifted FP/SIMD code
GENARCH  ?= $(LINUX_GENARCH_V3)
ifeq ($(LINUX_X86_AUTO),1)
LINUX_AUTO_DEFINE := -DGAMELIB_LINUX_X86_AUTO
endif
endif
GENFLAGS += $(GENARCH) -fPIC
OSFLAGS  := -Wno-format  # (%llx for uint64_t, which is unsigned long here: the same size)
# Native MIT-licensed AMD FSR 3.1.6 (Vulkan): built by tools/linux/build_fsr3.sh (or build_deps.sh for AppImages).
LINUX_FSR3_LIB := $(firstword $(wildcard $(if $(DEPS),$(DEPS)/lib/libffx_fsr3_vk.a) build/linux/fsr3/libffx_fsr3_vk.a))
LINUX_FSR3 ?= $(if $(LINUX_FSR3_LIB),1,0)
ifneq ($(LINUX_FSR3),0)
ifneq ($(LINUX_FSR3),1)
$(error LINUX_FSR3 must be 0 or 1 (got '$(LINUX_FSR3)'))
endif
endif
ifeq ($(LINUX_FSR3),1)
OSFLAGS  += -DFSR3_NATIVE_LINUX
UPS_INC  := -Ithird_party/fidelityfx/api/include -Ithird_party/fidelityfx/upscalers/include
LINUX_FSR3_LINK := $(LINUX_FSR3_LIB)
endif
SHADERC  ?= -lshaderc  # (Debian / Ubuntu's libshaderc.so; a shaderc built from source: -lshaderc_shared)
# -rdynamic: crash backtraces name host functions (runtime/platform/linux.c)
LDFLAGS  := -fuse-ld=lld -rdynamic $(if $(DEPS),-L$(DEPS)/lib) \
            -lSDL3 -lavformat -lavcodec -lavutil -lswscale \
            -lvulkan $(SHADERC) -lpthread -ldl -lm
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
UIFLAGS  := -x c++ $(if $(filter 1,$(LINUX_FSR3)),-DFSR3_NATIVE_LINUX)  # the .mm UI sources are plain C++ apart from __APPLE__ blocks
GAMELIB  := $(B)/fe3hgame.so
GAMELIB_LDFLAGS := -shared -fuse-ld=lld  # (the runtime functions it calls: the app's own, -rdynamic)
GAMELIB_SHARED := -shared
else
EXE      := $(B)/fe3hrecomp.exe
DEPINC   := $(if $(DEPS),-I$(DEPS)/include)
OSFLAGS  := -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -D_CRT_RAND_S -DWIN32_LEAN_AND_MEAN -DNOMINMAX
# Target of the game DLL built by a source checkout.
GENARCH  ?= -march=x86-64-v3
HOSTTARGET ?= -march=x86-64-v2
WIN_GEN_BASE := $(GEN_BASE_FLAGS) -D_FILE_OFFSET_BITS=64
WIN_GEN_V3 := $(WIN_GEN_BASE) -march=x86-64-v3
WIN_GEN_V2 := $(WIN_GEN_BASE) -march=x86-64-v2
GENFLAGS := $(WIN_GEN_BASE) $(GENARCH)
LDFLAGS  := -fuse-ld=lld -Wl,--stack,16777216 $(if $(DEPS),-L$(DEPS)/lib) -lSDL3 -lavformat -lavcodec -lavutil -lswscale \
            -lvulkan-1 -lwinmm -lole32 -lshell32 -lcomdlg32 -luuid -lshaderc_shared \
            $(if $(RELEASE),-Wl$(comma)--subsystem$(comma)windows)  # release: no console window (log -> fe3hrecomp.log)
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
BACKEND_OBJ += $(B)/rt/platform/windows_rc.o  # the .exe's icon (Explorer, taskbar)
# temporal upscalers (runtime/nvn/vulkan/upscale.c, upscaling.md). AMD FSR 3 / 4: AMD's MIT-licensed API headers are
# in third_party/fidelityfx; AMD's DLL isn't in the repository: tools/fetch_ffx_sdk.sh (after accepting AMD's licence).
# NVIDIA DLSS: the exe never has NVIDIA code in it; it loads fe3h-dlss.dll (runtime/dlss/), built here only with
# NVIDIA's SDK in third_party/DLSS (tools/fetch_dlss_sdk.sh, after accepting NVIDIA's licence; DLSS=0 skips it). The
# fetched DLLs are copied next to the exe. Intel XeSS uses the MIT API headers in third_party/xess and loads Intel's
# runtime only if present. tools/fetch_xess_sdk.sh and `make xess-files` set it up locally; make dist excludes it.
FFX_DLL  := third_party/FidelityFX-SDK/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll
NGX_DIR  := third_party/DLSS
NGX_LIB  := $(NGX_DIR)/lib/Windows_x86_64/x64/nvsdk_ngx_d.lib
NGX_DLL  := $(NGX_DIR)/lib/Windows_x86_64/rel/nvngx_dlss.dll
XESS_DIR := third_party/XeSS-SDK
XESS_DLL := $(XESS_DIR)/libxess.dll
XESS_LICENSE := $(XESS_DIR)/intel_xess_license.txt
XESS_NOTICES := $(XESS_DIR)/intel_xess_third_party.txt
ifneq ($(wildcard $(XESS_DLL)),)
XESS_COPIES := $(addprefix $(dir $(EXE)),intel_xess_license.txt intel_xess_third_party.txt libxess.dll)
endif
DLSS     ?= $(if $(wildcard $(NGX_LIB)),1,0)
ifneq ($(PLATFORM),windows)
override DLSS := 0
endif
override DLSS := $(filter 1,$(DLSS))
UPS_INC  := -Ithird_party/fidelityfx/api/include -Ithird_party/fidelityfx/upscalers/include
UPS_DLLS := $(wildcard $(FFX_DLL)) $(if $(DLSS),$(NGX_DLL))
UPS_COPIES = $(addprefix $(dir $(EXE)),$(notdir $(UPS_DLLS)) $(if $(DLSS),fe3h-dlss.dll)) $(XESS_COPIES)
WINDRES  ?= windres
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
UIFLAGS  := -x c++ $(OSFLAGS)  # the .mm UI sources are plain C++ apart from __APPLE__ blocks
GAMELIB  := $(B)/fe3hgame.dll
# the runtime functions it calls: exported by the .exe, linked through its import library
LDFLAGS  += -Wl,--export-all-symbols -Wl,--out-implib,$(B)/fe3hrecomp.dll.a
GAMELIB_LDFLAGS := -shared -fuse-ld=lld $(GENARCH) $(B)/fe3hrecomp.dll.a
GAMELIB_SHARED := -shared  # (+ the import library: runtime/gamebuild.c)
endif

# GAMELIB_ID: what the game code library is built from (the generator, the headers it is compiled against, the
# flags). A library with another id is rebuilt by the start screen, never loaded.
GAMELIB_SRCS := tools/gen.py tools/cheats.py tools/lifter.py tools/analyze.py tools/nso.py tools/passes.py tools/patches.py \
                tools/simd_c.py tools/rando/patch_variants.json tools/gamelib_entry.c runtime/hle/hle_symbols.txt \
                runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h
gamelib_id = $(shell (cat $(1); echo '$(2)') | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
GAMELIB_DEV_SRCS := $(GAMELIB_SRCS)
GAMELIB_DEV_HASH_FLAGS := $(GENFLAGS)
HOST_GAME_FLAGS := $(GENFLAGS)
ifeq ($(PLATFORM),windows)
GAMELIB_FMA_SRC := tools/gamelib_fma.c
GAMELIB_FMA_LICENSE := third_party/musl-fma/MUSL-FMA-LICENSE.txt
GAMELIB_V2_SRCS := $(GAMELIB_SRCS) $(GAMELIB_FMA_SRC)
GAMELIB_V2_FLAGS := $(WIN_GEN_V2)
# Keep the two trailing spaces in the historical v3 hash input so existing game DLLs remain valid.
empty :=
space := $(empty) $(empty)
HOST_GAME_FLAGS := $(WIN_GEN_V3)$(space)$(space)
ifeq ($(strip $(GENARCH)),-march=x86-64-v3)
GAMELIB_DEV_HASH_FLAGS := $(HOST_GAME_FLAGS)
endif
ifeq ($(strip $(GENARCH)),-march=x86-64-v2)
GAMELIB := $(B)/fe3hgame-v2.dll
GAMELIB_DEV_SRCS := $(GAMELIB_V2_SRCS)
GEN_OBJ += $(B)/obj/tools/gamelib_fma.o
endif
else ifneq ($(LINUX_AUTO_DEFINE),)
HOSTTARGET := -march=x86-64
HOST_GAME_FLAGS := $(GEN_BASE_FLAGS) $(LINUX_GENARCH_V3) -fPIC
GAMELIB_V2_SRCS := $(GAMELIB_SRCS)
GAMELIB_V2_FLAGS := $(GEN_BASE_FLAGS) -march=x86-64-v2 -fPIC
ifeq ($(strip $(GENARCH)),-march=x86-64-v2)
GAMELIB := $(B)/fe3hgame-v2.so
endif
else
HOSTTARGET := $(filter -march=x86-64-v2,$(strip $(GENARCH)))
endif
GAMELIB_ID := $(call gamelib_id,$(GAMELIB_DEV_SRCS),$(GAMELIB_DEV_HASH_FLAGS))
HOST_GAME_ID := $(call gamelib_id,$(GAMELIB_SRCS),$(HOST_GAME_FLAGS))
HOST_GAME_CFLAGS := $(strip $(filter-out -Iruntime,$(HOST_GAME_FLAGS)))
ifneq ($(GAMELIB_V2_FLAGS),)
GAMELIB_V2_ID := $(call gamelib_id,$(GAMELIB_V2_SRCS),$(GAMELIB_V2_FLAGS))
GAMELIB_V2_CFLAGS := $(strip $(filter-out -Iruntime,$(GAMELIB_V2_FLAGS)))
endif

RT_OBJ   := $(patsubst runtime/%.c,$(B)/rt/%.o,$(RT_SRC))
RTFLAGS  := -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Iruntime -Iruntime/nvn $(DEPINC) $(OSFLAGS) $(UPS_INC)
CXXFLAGS := -O2 -g -std=c++17 -I$(IMGUI) -I$(IMGUI)/backends -Iruntime -Iruntime/nvn $(DEPINC)

RTFLAGS  += $(HOSTTARGET) $(LINUX_AUTO_DEFINE)
CXXFLAGS += $(HOSTTARGET)
ifneq ($(strip $(HOSTTARGET)),)
$(B)/rt/platform/$(PLATFORM).o $(B)/rt/main.o: RTFLAGS += -march=x86-64
ifeq ($(PLATFORM) $(strip $(HOSTTARGET)),linux -march=x86-64-v2)
$(B)/rt/platform/$(PLATFORM).o: RTFLAGS += -DGAMELIB_X86_64_V2
endif
endif

all: $(EXE) $(if $(GEN_SRC),$(GAMELIB)) $(UPS_COPIES)

# libdeflate: only the zlib decoder, its checksum and CPU dispatch.
DEFLATE := third_party/libdeflate
DEFLATE_OBJ := $(addprefix $(B)/libdeflate/,adler32.o deflate_decompress.o zlib_decompress.o utils.o \
               arm/cpu_features.o x86/cpu_features.o)
RT_OBJ += $(DEFLATE_OBJ)
$(B)/rt/hle/inflate_block.o: $(DEFLATE)/libdeflate.h
$(B)/rt/hle/offline.o $(B)/rt/services/fs.o: runtime/hle/offline.h
$(B)/libdeflate/%.o: $(DEFLATE)/lib/%.c $(wildcard $(DEFLATE)/*.h $(DEFLATE)/lib/*.h $(DEFLATE)/lib/*/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -c $< -o $@

# Generator inputs invalidate the game objects and the runtime's target metadata. Other objects track their own ISA.
.PHONY: force-build-config
$(B)/.gamelib-id: force-build-config
	@mkdir -p $(dir $@)
	@if [ "$$(cat $@ 2>/dev/null)" != "$(GAMELIB_ID)" ]; then echo $(GAMELIB_ID) > $@; fi

$(B)/.gamelib-targets: force-build-config
	@mkdir -p $(dir $@)
	@if [ "$$(cat $@ 2>/dev/null)" != '$(HOST_GAME_ID) $(HOST_GAME_CFLAGS) $(GAMELIB_V2_ID) $(GAMELIB_V2_CFLAGS)' ]; then \
	    echo '$(HOST_GAME_ID) $(HOST_GAME_CFLAGS) $(GAMELIB_V2_ID) $(GAMELIB_V2_CFLAGS)' > $@; fi

$(B)/.host-target: force-build-config
	@mkdir -p $(dir $@)
	@if [ ! -f $@ ] || [ "$$(cat $@)" != '$(strip $(HOSTTARGET) $(LINUX_AUTO_DEFINE))' ]; then \
	    echo '$(strip $(HOSTTARGET) $(LINUX_AUTO_DEFINE))' > $@; fi

ifeq ($(PLATFORM),linux)
$(B)/.linux-fsr3: force-build-config
	@if [ "$(LINUX_FSR3)" = 1 ] && [ -z "$(LINUX_FSR3_LINK)" ]; then \
	    echo "error: LINUX_FSR3=1 requested, but libffx_fsr3_vk.a not found (run tools/linux/build_fsr3.sh or pass LINUX_FSR3=0)" >&2; exit 1; fi
	@mkdir -p $(dir $@)
	@if [ ! -f $@ ] || [ "$$(cat $@)" != '$(LINUX_FSR3) $(LINUX_FSR3_LINK)' ]; then \
	    echo '$(LINUX_FSR3) $(LINUX_FSR3_LINK)' > $@; fi
endif

$(B)/obj/%.o: $(GEN)/%.c runtime/cpu.h $(B)/.gamelib-id
	@mkdir -p $(dir $@)
	@$(CC) $(GENFLAGS) -c $< -o $@

$(B)/obj/tools/gamelib_entry.o: tools/gamelib_entry.c $(GAMELIB_DEV_SRCS) $(B)/.gamelib-id
	@mkdir -p $(dir $@)
	$(CC) $(GENFLAGS) -DGAMELIB_ID='"$(GAMELIB_ID)"' -c $< -o $@

$(B)/obj/tools/gamelib_fma.o: tools/gamelib_fma.c $(B)/.gamelib-id
	@mkdir -p $(dir $@)
	$(CC) $(GENFLAGS) -c $< -o $@

# the shader translator's id: cached translations (cache/xlat, runtime/nvn/vulkan/exec.c) from another one aren't used
TRANSLATOR_ID := $(shell cat runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/shader.h runtime/nvn/maxwell/scf*.[ch] | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
$(B)/rt/nvn/vulkan/exec.o: runtime/nvn/maxwell/translate.c $(wildcard runtime/nvn/maxwell/scf*.[ch])
$(B)/rt/nvn/vulkan/upscale.o: RTFLAGS += -fms-extensions  # (__try / __except around the calls into fe3h-dlss.dll and the FidelityFX DLL)
$(B)/rt/nvn/vulkan/upscale.o: $(wildcard third_party/xess/include/xess/*.h)
$(B)/rt/nvn/vulkan/exec.o: RTFLAGS += -DTRANSLATOR_ID='"$(TRANSLATOR_ID)"'
$(B)/rt/gamelib.o: $(B)/.gamelib-targets
$(B)/rt/gamelib.o: RTFLAGS += -DGAMELIB_ID='"$(HOST_GAME_ID)"' -DGAMELIB_CFLAGS='"$(HOST_GAME_CFLAGS)"'
ifneq ($(GAMELIB_V2_ID),)
$(B)/rt/gamelib.o: RTFLAGS += -DGAMELIB_V2_ID='"$(GAMELIB_V2_ID)"' -DGAMELIB_V2_CFLAGS='"$(GAMELIB_V2_CFLAGS)"'
endif
$(B)/rt/gamebuild.o: Makefile
$(B)/rt/gamebuild.o: RTFLAGS += -DGAMELIB_SHARED='"$(GAMELIB_SHARED)"'

$(B)/rt/%.o: runtime/%.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -c $< -o $@

DEBUG_BUILD_ID ?= $(or $(shell git rev-parse --short=12 HEAD 2>/dev/null),unidentified)
$(B)/.debug-build-id: force-build-config
	@mkdir -p $(dir $@)
	@if [ "$$(cat $@ 2>/dev/null)" != '$(DEBUG_BUILD_ID)' ]; then echo '$(DEBUG_BUILD_ID)' > $@; fi
$(B)/rt/debug/fe3h_debug.o: $(B)/.debug-build-id
$(B)/rt/debug/fe3h_debug.o: RTFLAGS += -DFE3H_DEBUG_BUILD_ID='"$(DEBUG_BUILD_ID)"'

DEBUG_TEST_SUFFIX := $(if $(filter windows,$(PLATFORM)),.exe)
DEBUG_TESTS := $(B)/debug-tests/fresh-history$(DEBUG_TEST_SUFFIX)

.PHONY: test-debug
test-debug: $(DEBUG_TESTS)
	@for test in $(DEBUG_TESTS); do ./$$test || exit $$?; done

$(B)/debug-tests/fresh-history$(DEBUG_TEST_SUFFIX): runtime/debug/test_fresh_history.c runtime/debug/debug_history.c runtime/debug/debug_history.h
	@mkdir -p $(dir $@)
	$(CC) -std=c11 -O2 $(filter %.c,$^) -lm -o $@

# SMAA (third_party/smaa, MIT): the reference shader as a C string for runtime/nvn/smaa_data.c (both backends build
# their passes from it); the non-ASCII bytes in its comments become '?', and its CRLF line ends plain LF (a CR left in
# the string literals ends them early on macOS clang)
$(B)/inc/smaa_hlsl.inc: third_party/smaa/SMAA.hlsl
	@mkdir -p $(dir $@)
	LC_ALL=C tr -d '\r' < $< | LC_ALL=C tr '\200-\377' '?' | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' > $@
$(B)/rt/nvn/smaa_data.o: $(B)/inc/smaa_hlsl.inc
$(B)/rt/nvn/smaa_data.o: RTFLAGS += -I$(B)/inc -Ithird_party/smaa/Textures

$(B)/rt/%.o: runtime/%.cpp $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(OSFLAGS) -c $< -o $@

$(B)/rt/%.o: runtime/%.m $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) -fobjc-arc -c $< -o $@

# linked to a temp file, then renamed over: a copy of the game still running keeps its (old) file - relinking in
# place gets running copies killed by macOS (code signature of the changed pages). The temp file keeps the real name
# (in a folder of its own): on Windows the import library records the name the game code library loads it by.
$(EXE): $(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ) $(IMGUI_OBJ) $(LINUX_FSR3_LINK)
	@mkdir -p $(dir $@)link
	$(CXX) -o $(dir $@)link/$(notdir $@) $^ $(LDFLAGS)
	mv -f $(dir $@)link/$(notdir $@) $@
# the fetched upscaler DLLs next to the exe (also after fetching them into an up-to-date build)
$(dir $(EXE))amd_fidelityfx_upscaler_vk.dll: $(FFX_DLL)
	cp $< $@
$(dir $(EXE))nvngx_dlss.dll: $(NGX_DLL)
	cp $< $@
ifeq ($(PLATFORM),windows)
.PHONY: xess-files
xess-files: $(dir $(EXE))libxess.dll
$(dir $(EXE))libxess.dll: $(XESS_DLL) | $(dir $(EXE))intel_xess_license.txt $(dir $(EXE))intel_xess_third_party.txt
	cp $< $@
$(dir $(EXE))intel_xess_license.txt: $(XESS_LICENSE)
	@mkdir -p $(dir $@)
	cp $< $@
$(dir $(EXE))intel_xess_third_party.txt: $(XESS_NOTICES)
	@mkdir -p $(dir $@)
	cp $< $@
endif
# fe3h-dlss.dll, the bridge to DLSS (runtime/dlss/fe3h_dlss.h): what the menu's Get NVIDIA DLSS builds on a player's PC
# (runtime/addons.c), here with NVIDIA's SDK from tools/fetch_dlss_sdk.sh. NVIDIA's library is built with MSVC: the MSVC
# runtime pieces it needs (dlss/msvc_shim.c), and empty stand-ins for the MSVC-only libraries it names (msvcprt,
# oldnames: the MinGW runtime provides what it uses). Builds with NVIDIA's files are never shared.
DLSS_OBJ := $(B)/dlss/fe3h_dlss.o $(B)/dlss/msvc_shim.o
$(B)/dlss/%.o: runtime/dlss/%.c runtime/dlss/fe3h_dlss.h runtime/dlss/sys.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -g -Wall -Wextra -Iruntime/dlss -I$(NGX_DIR)/include -c $< -o $@
$(dir $(EXE))fe3h-dlss.dll: $(DLSS_OBJ) $(NGX_LIB) $(B)/ngx-stub/libmsvcprt.a $(B)/ngx-stub/libOLDNAMES.a
	$(CC) -shared -fuse-ld=lld -o $@ $(DLSS_OBJ) $(NGX_LIB) -L$(B)/ngx-stub  # (lld: GNU ld can't read MSVC's library)
$(B)/ngx-stub/libmsvcprt.a $(B)/ngx-stub/libOLDNAMES.a:
	@mkdir -p $(dir $@)
	printf "!<arch>\n" > $@  # (an empty archive)

# its id file (<library>.id) says what it was built from without loading it (runtime/gamelib.c)
$(GAMELIB): $(GEN_OBJ) | $(EXE)
	$(CC) $(GAMELIB_LDFLAGS) -o $@.tmp $^
	mv -f $@.tmp $@
	echo $(GAMELIB_ID) > $@.id

$(B)/rt/ui/%.o: runtime/ui/%.mm $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(UIFLAGS) -c $< -o $@

$(B)/imgui/%.o: $(IMGUI)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/imgui/imgui_impl_%.o: $(IMGUI)/backends/imgui_impl_%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/imgui/imgui_impl_metal.o: $(IMGUI)/backends/imgui_impl_metal.mm
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -c $< -o $@

# Python: tools/venv (macOS, Linux: bin/python, Windows: Scripts/python.exe)
PY := $(firstword $(wildcard tools/venv/bin/python) $(wildcard tools/venv/Scripts/python.exe))

gen:
	cd tools && ../$(PY) gen.py sdk ../extracted/exefs/sdk 0x7004000000 ../$(GEN)/sdk --hle ../runtime/hle/hle_symbols.txt $(GENSIMD)
	cd tools && ../$(PY) gen.py main ../extracted/exefs/main 0x7000000000 ../$(GEN)/main $(GENSIMD)
	cd tools && ../$(PY) gen.py subsdk0 ../extracted/exefs/subsdk0 0x7005000000 ../$(GEN)/subsdk0 $(GENSIMD)

# after editing cheats.txt: only main again (its code patches are compiled in as variants: tools/cheats.py), then make
gen-main:
	cd tools && ../$(PY) gen.py main ../extracted/exefs/main 0x7000000000 ../$(GEN)/main $(GENSIMD)

gen-objs: $(GEN_OBJ)

# Runtime objects only (no generated code, no link): quick compile check
runtime-objs: $(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ)

$(B)/rt/platform/windows_rc.o: runtime/platform/windows.rc docs/icon/icon.ico runtime/platform/windows.manifest
	@mkdir -p $(dir $@)
	$(WINDRES) -I docs/icon -I runtime/platform -O coff $< -o $@

$(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ) $(IMGUI_OBJ): $(B)/.host-target
ifeq ($(PLATFORM),linux)
$(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ): $(B)/.linux-fsr3
endif

VERSION  := $(shell sed -n 's/^\#define FE3H_VERSION "\(.*\)"/\1/p' runtime/ui/launcher.mm)

# macOS: build/LAS Recomp.app, runs on macOS $(APP_MIN)+: the game rebuilt for that in build/mac15 against build/deps
# (`make deps`: SDL3, LGPL FFmpeg, keystone, Python, from pinned sources), the generator helper when built
# (`make rando-helper` after `make deps`), packaged by tools/bundle_macos.sh. No game files or fonts.
APP_MIN  := 15.0
APP_B    := build/mac15
deps:
	MACOS_MIN=$(APP_MIN) tools/build_deps_macos.sh
app:
	@[ -f build/deps/lib/libSDL3.0.dylib ] || { echo "make deps first"; exit 1; }
	$(MAKE) B=$(APP_B) MACOS_MIN=$(APP_MIN) DEPS=$(CURDIR)/build/deps $(APP_B)/fe3hrecomp
	MACOS_MIN=$(APP_MIN) tools/bundle_macos.sh $(APP_B)/fe3hrecomp

# macOS release disk image (the .app + an Applications shortcut to drag it onto): build/dist/LAS Recomp-<v>-macOS.dmg
dmg: app
	tools/make_dmg.sh

# Windows: build/dist/FE3H-Recomp-<version>-windows.zip, top folder "FE3H Recomp/": the exe, what the start screen
# builds the game code with on the player's machine (make gen-helper,
# tools/fetch_zig.sh slimmed by tools/zig_slim.sh: its runtime built ahead of time, gamelib-src/, the exe's import library)
# and the DLLs they load (runs without MSYS2). No game code. The exe is a release build in $(WIN_B):
# linked against the LGPL FFmpeg from `make deps-windows` (MSYS2's is a GPLv3 build) and without a console window
# (RELEASE=1: the log goes to fe3hrecomp.log next to the exe, fatal errors show a message box). Its DLLs are looked up
# with build/deps-win/bin first (the FFmpeg DLL names are the same as MSYS2's GPL ones). vulkan-1.dll is left
# out: every Vulkan driver installs the loader in System32. Saves, seeds and game files go next to the exe at run time.
# Needs: Windows 10+ x64, a Vulkan 1.3 driver and an x86-64-v2 CPU. Game code targets v3 where supported.
DIST     := build/dist/FE3H Recomp
WIN_B    := build/win-release
deps-windows:
	tools/build_deps_windows.sh
dist:
	@[ -f build/deps-win/lib/libavcodec.dll.a ] || { echo "make deps-windows first (LGPL FFmpeg)"; exit 1; }
	@[ -f build/gen-venv/.ok ] || { echo "make gen-helper first (the game code generator)"; exit 1; }
	$(MAKE) build/helper/lasgen/.built  # (again when tools/*.py changed: a release never ships an older generator)
	@[ -x build/zig/zig.exe ] || { echo "tools/fetch_zig.sh first (the compiler)"; exit 1; }
	$(MAKE) B=$(WIN_B) DEPS=$(CURDIR)/build/deps-win RELEASE=1 DLSS=0 HOSTTARGET=-march=x86-64-v2 $(WIN_B)/fe3hrecomp.exe
	! nm $(WIN_B)/fe3hrecomp.exe | grep ' f_70' >/dev/null  # (no game code inside)
	! nm $(WIN_B)/fe3hrecomp.exe | grep -i ' NVSDK_NGX' >/dev/null  # (no NVIDIA code inside: it is only ever in fe3h-dlss.dll)
	objdump -p $(WIN_B)/fe3hrecomp.exe > $(WIN_B)/pe-imports.txt
	! grep -iE 'DLL Name:.*libxess' $(WIN_B)/pe-imports.txt  # (XeSS must be optional at startup)
	rm -rf build/dist && mkdir -p "$(DIST)/gamelib-src"
	cp $(WIN_B)/fe3hrecomp.exe $(WIN_B)/fe3hrecomp.dll.a "$(DIST)/"
	tools/zig_slim.sh $(strip $(filter-out -Iruntime,$(WIN_GEN_V3)))
	ZIG_SLIM_OUT=build/zig-slim-v2 tools/zig_slim.sh $(GAMELIB_V2_CFLAGS)
	cp -R build/zig-slim-v2/lib build/zig-slim/
	cp -R build/zig-slim-v2/rt build/zig-slim/rt-v2
	cp -R build/helper/lasgen "$(DIST)/"
	cp -R build/zig-slim "$(DIST)/zig"
	cp runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h tools/gamelib_entry.c runtime/hle/hle_symbols.txt \
	    $(GAMELIB_FMA_SRC) $(GAMELIB_FMA_LICENSE) "$(DIST)/gamelib-src/"
	mkdir -p "$(DIST)/dlss-src" && cp runtime/dlss/fe3h_dlss.c runtime/dlss/fe3h_dlss.h runtime/dlss/msvc_shim.c \
	    runtime/dlss/sys.h "$(DIST)/dlss-src/"  # (our bridge's source: Get NVIDIA DLSS builds it on the player's PC)
	cp docs/icon/icon_1024.png "$(DIST)/icon.png"
	cp third_party/fonts/SourceSans3/SourceSans3-Regular.ttf "$(DIST)/"  # (start screen and menu text, OFL)
	cp third_party/fonts/SourceSans3/OFL.txt "$(DIST)/SourceSans3-OFL.txt"
	cp third_party/fonts/EBGaramond/EBGaramond12-Regular.ttf "$(DIST)/"  # (titles, tabs and menu rows, OFL)
	cp third_party/fonts/EBGaramond/OFL.txt "$(DIST)/EBGaramond-OFL.txt"
	cp README.md CHANGELOG.md LICENSE "$(DIST)/"  # (licenses and source links of the bundled components: README "License")
	tools/third_party_notices.sh "$(DIST)/THIRD-PARTY-NOTICES.txt"  # (MIT code built in: Ryujinx, FSR 1, SMAA, Dear ImGui, VMA, XeSS headers)
	cp build/deps-win/src/ffmpeg/COPYING.LGPLv2.1 "$(DIST)/FFmpeg-LGPL-2.1.txt"  # (the FFmpeg DLLs' licence)
	mkdir -p "$(DIST)/licenses" && cp third_party/notices/* "$(DIST)/licenses/"  # (the bundled DLLs and the generator's parts: licenses/README.txt)
	cp third_party/capstone/LICENSE.txt "$(DIST)/licenses/Capstone-LICENSE.txt"
	cp third_party/capstone/LICENSE_LLVM.TXT "$(DIST)/licenses/Capstone-LLVM-LICENSE.txt"
	PATH="$(CURDIR)/build/deps-win/bin:$$PATH" ldd $(WIN_B)/fe3hrecomp.exe | awk '(/ucrt64/ || /deps-win/) && !/vulkan-1/ {print $$3}' | sort -u | \
	    xargs -I{} cp -u {} "$(DIST)/"
	! ls "$(DIST)" | grep -iE 'x264|x265|xvid|postproc'  # (no GPL codec libraries in the release)
	! ls "$(DIST)" "$(DIST)/dlss-src" | grep -iE 'nvngx|nvsdk|fidelityfx|fe3h-dlss'  # (no NVIDIA or AMD files: each player fetches them)
	! find "$(DIST)" \( -iname 'libxess*' -o -iname 'libxell*' -o -iname 'intel_xess_*' \) | grep .
	cd "$(DIST)" && { find . -type f ! -name files.txt | sed 's|^\./||' | LC_ALL=C sort; echo files.txt; } > files.txt  # (what an update replaces: runtime/updater.c)
	cd build/dist && if command -v zip >/dev/null; then zip -qr "FE3H-Recomp-$(VERSION)-windows.zip" "FE3H Recomp"; \
	    else /c/Windows/System32/tar.exe -a -cf "FE3H-Recomp-$(VERSION)-windows.zip" "FE3H Recomp"; fi
	cd build/dist && sha256sum "FE3H-Recomp-$(VERSION)-windows.zip" > "FE3H-Recomp-$(VERSION)-windows.zip.sha256"  # (attach it too)
	@echo "build/dist/FE3H-Recomp-$(VERSION)-windows.zip (+ .sha256)"

# Seed generator as a standalone helper, so players need no Python: build/helper/rando-gen/ (rando-gen[.exe] +
# _internal/), frozen by PyInstaller from tools/rando/rando_gen.spec in its own venv (build/rando-venv). Ship the
# rando-gen folder next to the exe (Windows) or as "LAS Recomp.app"/Contents/Resources/rando-gen (runtime/ui/rando_tab.mm
# generator_cmd). PyInstaller only builds for the OS it runs on.
# macOS arm64: the relocatable Python 3.12 and keystone from `make deps` (macOS 11+ / 15+: the helper runs where the
#   app does); without them Homebrew's python@3.12 and keystone (then only on the macOS they were built for). The
#   keystone wheel has no dylib: KEYSTONE_LIB tells rando_gen.spec which one to take.
# Windows x86-64 (untested): from the MSYS2 shell with a python.org CPython 3.12 (MSYS2's Python has no oead wheel),
#   e.g. make rando-helper RANDO_PY="/c/Users/<you>/AppData/Local/Programs/Python/Python312/python.exe"
ifeq ($(PLATFORM),macos)
RANDO_PY  ?= $(firstword $(wildcard build/deps/python/bin/python3.12) python3.12)
export KEYSTONE_LIB ?= $(wildcard $(CURDIR)/build/deps/lib/libkeystone.dylib)
RANDO_VPY := build/rando-venv/bin/python
else
RANDO_PY  ?= py -3.12
RANDO_VPY := build/rando-venv/Scripts/python.exe
endif

rando-helper: build/rando-venv/.ok
	$(if $(filter windows,$(PLATFORM)),USERPROFILE="$$(cygpath -w ~ 2>/dev/null || echo $$HOME)") \
	$(RANDO_VPY) -m PyInstaller --noconfirm --clean --log-level WARN --distpath build/helper --workpath build/pyinstaller \
	    tools/rando/rando_gen.spec
	@du -sh build/helper/rando-gen

# The game code generator, the same way (tools/lasgen.spec): build/helper/lasgen/, shipped as lasgen/ next to the exe or
# in Contents/Resources. The start screen's setup runs it on the player's own game files (runtime/gamebuild.c).
# (FE3H: its own Python environment, build/gen-venv - the randomizer's requirements aren't needed. Windows: a
# python.org CPython 3.12, GEN_PY="py -3.12" by default, as for the randomizer helper)
GEN_PY  ?= $(RANDO_PY)
GEN_VPY := $(subst rando-venv,gen-venv,$(RANDO_VPY))
gen-helper: build/helper/lasgen/.built
build/helper/lasgen/.built: build/gen-venv/.ok tools/lasgen.spec $(wildcard tools/*.py tools/rando/*.py tools/rando/*.json)
	$(if $(filter windows,$(PLATFORM)),USERPROFILE="$$(cygpath -w ~ 2>/dev/null || echo $$HOME)") \
	$(GEN_VPY) -m PyInstaller --noconfirm --clean --log-level WARN --distpath build/helper --workpath build/pyinstaller \
	    tools/lasgen.spec
	$(if $(filter windows,$(PLATFORM)),$(GEN_VPY) tools/pe_no_cfg.py build/helper/lasgen/lasgen.exe)
	@du -sh build/helper/lasgen
	touch $@

build/gen-venv/.ok:
	$(GEN_PY) -m venv build/gen-venv
	$(GEN_VPY) -m pip install -q capstone==5.0.9 unicorn==2.1.4 lz4==4.4.5 pyinstaller==6.22.3
	touch $@

build/rando-venv/.ok: third_party/LAS-Randomizer/requirements.txt
	$(RANDO_PY) -m venv build/rando-venv
	$(RANDO_VPY) -m pip install -q -r third_party/LAS-Randomizer/requirements.txt pyinstaller==6.22.3
	touch $@

# Linux: build/dist/FE3H-Recomp-<version>-linux-<arch>.AppImage, built in Ubuntu 22.04 containers (podman) with SDL3,
# LGPL FFmpeg, shaderc, the game code generator and a native Zig inside; the Vulkan loader and GPU drivers are the
# system's. No game code: the start screen builds it on the player's machine. `make appimage` (ARCH: this machine's,
# or aarch64 cross-compiled), `make appimages` both. See docs/linux.md.
APPIMAGE_ENV := $(if $(filter command line environment,$(origin LINUX_FSR3)),LINUX_FSR3=$(LINUX_FSR3))
appimage:
	$(APPIMAGE_ENV) tools/linux/appimage.sh $(ARCH)
appimages:
	$(APPIMAGE_ENV) tools/linux/appimage.sh x86_64
	$(APPIMAGE_ENV) tools/linux/appimage.sh aarch64
# release check of the x86-64 AppImage: setup, start screen, and into the game's title screen
smoketest:
	tools/linux/smoketest.sh

.PHONY: dmg all gen gen-main gen-helper gen-objs runtime-objs deps deps-windows app dist rando-helper appimage appimages smoketest test-scf test-translate-flow test-mods test-romfs-crash test-native-drs

build/test_shaders: tools/test_shaders.m runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/shader.h
	clang -O1 -fobjc-arc -framework Metal -framework Foundation -o $@ tools/test_shaders.m runtime/nvn/maxwell/translate.c

CC_HOST ?= gcc

# The in-memory RomFS stand-ins for system data (runtime/services/sysdata.c) against romfs_layout of a real folder
.PHONY: test-sysdata-romfs
test-sysdata-romfs:
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -Wall -Wextra -Iruntime $(OSFLAGS) -o $(B)/test_sysdata_romfs \
		tools/test_sysdata_romfs.c runtime/romfs_build.c runtime/sha256.c
	rm -rf $(B)/test_sysdata_romfs_tmp
	$(B)/test_sysdata_romfs $(B)/test_sysdata_romfs_tmp
	rm -rf $(B)/test_sysdata_romfs_tmp

.PHONY: test-gen-variants
test-gen-variants:
	$(or $(PY),python3) tools/test_gen_variants.py

.PHONY: test-cheatvm-boot
test-cheatvm-boot:
	CC="$(CC_HOST)" $(or $(PY),python3) tools/test_cheatvm_boot.py

.PHONY: test-inflate-block
test-inflate-block: $(DEFLATE_OBJ)
	$(CC) $(RTFLAGS) tools/test_inflate_block.c $^ -o $(B)/test-inflate-block
	$(or $(PY),python3) -c "import sys, zlib; sys.stdout.buffer.write(zlib.compress(bytes(i % 113 for i in range(65536))))" > $(B)/block.zlib
	$(B)/test-inflate-block $(B)/block.zlib
	$(or $(PY),python3) tools/test_block_site.py

# Structured control flow for shaders (runtime/nvn/maxwell/scf.h): dominators, the simulator, and the structured programs
# against their branch graphs on random graphs
SCF_SRC := runtime/nvn/maxwell/scf_dom.c runtime/nvn/maxwell/scf_sim.c runtime/nvn/maxwell/scf_build.c
test-scf:
	@mkdir -p build
	$(CC_HOST) -std=c11 -O1 -Wall -Wextra -Iruntime/nvn/maxwell -o build/test_scf_dom tools/test_scf_dom.c $(SCF_SRC)
	$(CC_HOST) -std=c11 -O1 -Wall -Wextra -Iruntime/nvn/maxwell -o build/test_scf_sim tools/test_scf_sim.c $(SCF_SRC)
	$(CC_HOST) -std=c11 -O1 -Wall -Wextra -Iruntime/nvn/maxwell -o build/test_scf_build tools/test_scf_build.c $(SCF_SRC)
	build/test_scf_dom && build/test_scf_sim && build/test_scf_build 5000

# Shader translator control flow: small branchy shaders in each mode, run on the CPU (tools/test_translate_flow.c)
test-translate-flow:
	CC="$(CC_HOST)" sh tools/test_translate_flow.sh

# Mods (runtime/mods.c): stacking mod folders over the game's romfs and merging their update indexes, on made-up folders
test-mods:
	@mkdir -p build
	$(CC_HOST) -std=gnu11 -O1 -Wall -Wextra -Wno-format-truncation -D_FILE_OFFSET_BITS=64 -Iruntime -o build/test_mods \
		tools/test_mods.c runtime/mods.c runtime/romfs_build.c runtime/sha256.c
	build/test_mods

# RomFS clean check (runtime/romfs_build.c) and dirty-romfs crash explanations (runtime/crash_explain.c)
test-romfs-crash:
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -Wall -Wextra -Iruntime $(OSFLAGS) -o $(B)/test_romfs_crash \
		tools/test_romfs_crash.c runtime/romfs_build.c runtime/sha256.c runtime/crash_explain.c
	rm -rf $(B)/test_romfs_crash_tmp
	$(B)/test_romfs_crash --romfs $(B)/test_romfs_crash_tmp
	rm -rf $(B)/test_romfs_crash_tmp
	$(B)/test_romfs_crash --crash-clean
	$(B)/test_romfs_crash --crash-dirty
	$(B)/test_romfs_crash --terminate-dirty
	$(B)/test_romfs_crash --gpu-dirty

ifeq ($(PLATFORM),linux)
.PHONY: test-controller-cursor
test-controller-cursor:
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -Wall -Wno-unused-function -Wno-format -Iruntime -Iruntime/nvn $(DEPINC) \
		-ffunction-sections -fdata-sections -Wl,--gc-sections,--wrap=SDL_GetWindowFlags,--wrap=SDL_GetMouseState \
		tools/test_controller_cursor.c runtime/hle/input.c -lSDL3 -lm -o $(B)/test_controller_cursor
	$(B)/test_controller_cursor
endif

# Native dynamic resolution policy, INI persistence, and per-frame synthetic counter transitions.
test-native-drs:
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -Wall -Wextra -Iruntime $(OSFLAGS) -o $(B)/test_native_drs \
		tools/test_native_drs.c runtime/settings.c -lpthread
	LARECOMP_SETTINGS=$(B)/test_native_drs.ini $(B)/test_native_drs
	@printf 'native_dynamic_resolution = 1\n' > $(B)/test_native_drs_1.ini
	LARECOMP_SETTINGS=$(B)/test_native_drs_1.ini $(B)/test_native_drs --check-load 1
	@printf 'native_dynamic_resolution = 0\n' > $(B)/test_native_drs_0.ini
	LARECOMP_SETTINGS=$(B)/test_native_drs_0.ini $(B)/test_native_drs --check-load 0
	@printf 'native_dynamic_resolution = on\n' > $(B)/test_native_drs_on.ini
	LARECOMP_SETTINGS=$(B)/test_native_drs_on.ini $(B)/test_native_drs --check-load 1
	@printf 'native_dynamic_resolution = off\n' > $(B)/test_native_drs_off.ini
	LARECOMP_SETTINGS=$(B)/test_native_drs_off.ini $(B)/test_native_drs --check-load 0
	@printf 'resolution = 1x\n' > $(B)/test_native_drs_missing.ini
	LARECOMP_SETTINGS=$(B)/test_native_drs_missing.ini $(B)/test_native_drs --check-load 1

ifeq ($(PLATFORM),windows)
# Output modes and drawable fitting with deterministic SDL display/window fixtures.
.PHONY: test-window-output
test-window-output:
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -Iruntime $(DEPINC) -c runtime/nvn/output_scale.c -o $(B)/test_output_scale.o
	$(CXX) -std=c++17 -O1 -Wall -Wextra -Iruntime $(DEPINC) -pthread -x c++ \
		tools/test_window_output.cpp runtime/ui/window_output.mm -x none $(B)/test_output_scale.o -lm -o $(B)/test_window_output.exe
	env -u LARECOMP_WINDOW -u LARECOMP_HIDDEN $(B)/test_window_output.exe

# Game-code builder direct `zig clang` selection & argv checks for Wine / Proton (#50).
.PHONY: test-gamebuild-zig
test-gamebuild-zig:
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -Wall -Wextra -Wno-unused-function -Iruntime tools/test_gamebuild_zig.c -o $(B)/test_gamebuild_zig.exe
	$(B)/test_gamebuild_zig.exe
endif
