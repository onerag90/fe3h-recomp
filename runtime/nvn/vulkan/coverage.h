// (test) LARECOMP_SHADER_COVERAGE=1: which shaders the game uses can be found in its files (coverage.c), and finding and
// reading shaders in them for the shader list (shaderlist.c)
#pragma once
#include <stddef.h>
#include <stdint.h>
void vk_coverage_shader(uint64_t code, uint64_t const_offset, int stage);

// Where a shader's code is: a file (off in it), an archive's packed entry or a packed file (off in what's unpacked), or
// the program (entry: the module, off from its base). file: from the folder holding romfs/ and dlc/
enum { PLACE_NONE, PLACE_PROGRAM, PLACE_FILE, PLACE_ARCHIVE, PLACE_PACKED_FILE };
typedef struct { uint32_t kind, entry; uint64_t off; char file[112]; } ShaderPlace;
size_t vk_shader_code_size(const uint8_t *code, size_t max, int stage);
uint64_t vk_shader_code_hash(const uint8_t *code, size_t n, int stage);
typedef void (*ShaderFound)(uint64_t h, int stage, size_t n, size_t max, const ShaderPlace *at);  // (n: code bytes; max: its constants' start)
void vk_find_shaders_program(ShaderFound fn);
void vk_find_shaders_files(ShaderFound fn);
uint8_t *vk_read_place(const ShaderPlace *at, size_t want, size_t *got);
