/*
 * Build tool (runs on the build machine): writes every GLSL program of the renderer, as gs_gl.c
 * composes it, to DIR/<name>.vert and DIR/<name>.frag. The Switch 2 build compiles them ahead for
 * its GPU (dksh_shaders.py) and finds them at run time by their text's hash, so a program missing
 * here stops the game at start with its name in the log.
 *   dump_shaders DIR
 */
#include "../src/gs/gs_shaders.h"
#include "../src/gs/aa_shaders.h"
#include "../src/gs/probe_shaders.h"
#include "../switch/imgui_drako_shaders.h"
#include <stdlib.h>
#include <string.h>

static const char* dir;

static void put(const char* name, const char* ext, const char* text)
{
    char path[1024];
    FILE* f;
    size_t n = strlen(text);
    snprintf(path, sizeof path, "%s/%s.%s", dir, name, ext);
    f = fopen(path, "wb");
    if (!f || fwrite(text, 1, n, f) != n || fclose(f)) { perror(path); exit(1); }
}

static void program(const char* name, const char* vs, const char* fs) { put(name, "vert", vs); put(name, "frag", fs); }

int main(int argc, char** argv)
{
    static char fs[65536];
    char name[32];
    if (argc != 2) { fprintf(stderr, "usage: dump_shaders DIR\n"); return 2; }
    dir = argv[1];
    for (int v = 0; v < NPROG; v++) {   /* gs_gl.c prog_build, gl_objects: the variants it uses */
        if (((v & V_REGION) && !(v & V_TEX)) || ((v & V_SMOOTH) && (v & V_RTMIX))) continue;
        if (gs_fragment_source(fs, sizeof fs, v) >= (int)sizeof fs) { fprintf(stderr, "fs_src too long\n"); return 1; }
        snprintf(name, sizeof name, "gs%02d", v);
        program(name, vs_src, fs);
    }
    for (int d = 0; d < 2; d++) {
        present_fragment_source(fs, sizeof fs, d);
        program(d ? "present_dith" : "present", present_vs, fs);
    }
    program("movie", movie_vs, movie_fs);
#define AA(name, def, a, b) (aa_source(fs, sizeof fs, def, a, b), program(name, aa_vs, fs))   /* aa.c prog */
    AA("fxaa", "#define SUB 0.75\n", fxaa_fs, "");
    AA("fxaa_lo", "#define SUB 0.0\n", fxaa_fs, "");
    AA("smaa_edges", "", smaa_lib, smaa_edges_fs);
    AA("smaa_weights", "", smaa_lib, smaa_weights_fs);
    AA("smaa_blend", "", smaa_lib, smaa_blend_fs);
    AA("deband", "", deband_fs, "");
    AA("aa_lo", "", lo_fs, "");
    program("aa_copy", aa_vs, copy_fs);
    program("aa_back", back_vs, back_fs);
    program("probe", probe_vs, probe_fs);
    program("imgui", imgui_vs, imgui_fs);
    return 0;
}
