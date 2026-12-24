// The shader list (shaderlist.c): the vertex / fragment programs and pipelines a session used, so another can build them
// before the game asks. LARECOMP_SHADER_LIST=record writes shader-list.bin while you play, =convert adds what cache/warm.bin holds from
// earlier sessions, =1 uses it (exec.c list_*).
#pragma once
#include <stdbool.h>
#include "../maxwell/shader.h"
#include "coverage.h"

// (n: code bytes; max: where its constants start; searched: the files were, and it isn't in them)
typedef struct { uint64_t h; uint32_t stage, n, max, searched; ShaderPlace at; } ListShader;
typedef struct { uint32_t vs, fs; ShaderKey vkey, fkey; } ListProg;                     // (indices into the shaders)
typedef struct {
    ListShader *sh;
    ListProg *pr;
    uint32_t *pipe_prog;  // (each pipeline's program)
    uint8_t *pipe_key;    // (each pipeline's key, key_size bytes: exec.c PipeKey without its program)
    int nsh, npr, npipe;
} ShaderList;

int vk_list_mode(void);  // 0 off, 1 use, 2 record, 3 convert
void vk_list_record_start(uint32_t key_size, uint32_t vendor, uint32_t flags);  // (the renderer's thread)
int vk_list_note_prog(const uint64_t h[2], const uint32_t n[2], const uint32_t max[2], const ShaderKey *vkey, const ShaderKey *fkey);
void vk_list_note_pipe(int prog, const void *key);
// Convert: every vertex / fragment shader of the game with its code, handed to match on a thread, which notes programs and
// pipelines as recording does; then the list is saved
typedef struct { ListShader s; uint8_t *code; } FoundShader;  // (code: max bytes and the constants after them)
void vk_list_convert_start(uint32_t key_size, uint32_t vendor, uint32_t flags, void (*match)(const FoundShader *f, int n));
bool vk_list_load(ShaderList *l, uint32_t key_size, uint32_t vendor, uint32_t flags);
