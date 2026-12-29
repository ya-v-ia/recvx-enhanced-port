/* The renderer's programs compiled ahead for the Switch 2 (pc/tools/dksh_shaders.py writes the tables). */
#pragma once
#include <stdint.h>

enum { DRAKO_FLOAT, DRAKO_INT, DRAKO_SAMPLER };
typedef struct { const char* name; int kind, at, count; } DrakoUniform;   /* at: bytes into the loose uniforms' block; a sampler's binding */
typedef struct {
    const char* name;
    uint64_t hash;                               /* FNV-1a of the vertex text, 0, the fragment text, 0 */
    struct { uint32_t at, size; } stage[2];      /* DKSH modules in drako_shader_data: vertex, fragment */
    int block, samplers, uniform, uniforms;      /* the loose uniforms' block size; slice of drako_uniforms */
} DrakoProgram;

extern const DrakoUniform drako_uniforms[];
extern const DrakoProgram drako_programs[];
extern const int drako_program_count;
extern const unsigned char drako_shader_data[];
extern const unsigned drako_shader_data_size;
