// (test) LARECOMP_SHADER_COVERAGE=1: which shaders the game uses can be found in its files (coverage.c)
#pragma once
#include <stdint.h>
void vk_coverage_shader(uint64_t code, uint64_t const_offset, int stage);
