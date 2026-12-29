/*
 * Anti-aliasing of the 3D scene (the DISPLAY page's "Anti-Aliasing", ini anti_aliasing): FXAA or
 * SMAA 1x over the scene's render target, mid-frame, once its 3D is drawn and before the 2D on top
 * (stream.c aa_split, gs_gl.c gs_scene_aa). The result is a new texture of the same size: every
 * pixel the filter leaves alone is copied exactly, alpha always, so a picture without edges stays
 * the same.
 *
 * FXAA: our own implementation of the published FXAA 3.11 "quality" algorithm (Timothy Lottes,
 * NVIDIA): local contrast, edge direction, a search along the edge for its ends, a sub-pixel blend;
 * no NVIDIA code. SMAA 1x: the shader functions of SMAA (Jorge Jimenez et al., MIT licence,
 * https://github.com/iryoku/smaa, THIRD_PARTY_NOTICES.md), SMAA.hlsl expanded for GLSL 3.30 with
 * the ULTRA preset (edge threshold 0.05: the game is dark) and only what SMAA 1x with luma edges
 * uses; its lookup textures are computed at start (smaa_tables.h). Three passes: edges (RG8), blend
 * weights (RGBA8), neighbourhood blending.
 *
 * SMAA (smaa_lib below and smaa_tables.h):
 * Copyright (C) 2013 Jorge Jimenez (jorge@iryoku.com)
 * Copyright (C) 2013 Jose I. Echevarria (joseignacioechevarria@gmail.com)
 * Copyright (C) 2013 Belen Masia (bmasia@unizar.es)
 * Copyright (C) 2013 Fernando Navarro (fernandn@microsoft.com)
 * Copyright (C) 2013 Diego Gutierrez (diegog@unizar.es)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software. As clarification, there is no
 * requirement that the copyright notice and permission be included in binary
 * distributions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include "../render/gl_loader.h"
#include "smaa_tables.h"
#include "aa_shaders.h"
#include <SDL3/SDL_stdinc.h>

#define GL_RG 0x8227
#define GL_RG8 0x822B

unsigned int gs_gl_compile(const char* vs, const char* fs);   /* gs_gl.c */
void gs_gl_discard_color(void);   /* gs_gl.c: OpenGL ES, the pass overwrites the whole target (no load on a tiled GPU) */
extern int g_gles;   /* gs_gl.c: an OpenGL ES context */

static GLuint vao, p_fxaa, p_fxaa_lo, p_edges, p_weights, p_blend, p_deband, p_copy, t_area, t_search;
static GLuint t_edges, f_edges, t_weights, f_weights;
static int tw, th;
static GLuint t_small, f_small;
static int sw, sh;
static GLuint p_lo, p_back, t_lo, f_lo, t_aux, f_aux;   /* (window resolution) */
static int lw, lh, win_fxaa;

/* gs_gl_context_lost: everything made again at the next use */
void aa_gl_lost(void)
{
    vao = p_fxaa = p_fxaa_lo = p_edges = p_weights = p_blend = p_deband = p_copy = t_area = t_search = 0;
    t_edges = f_edges = t_weights = f_weights = t_small = f_small = 0;
    p_lo = p_back = t_lo = f_lo = t_aux = f_aux = 0;
    tw = th = sw = sh = lw = lh = 0;
}

/* AA_HEAD, a #define line (or ""), and the source parts */
static GLuint prog(const char* def, const char* a, const char* b)
{
    static char buf[20480];   /* (smaa_lib is ~12 KB) */
    aa_source(buf, sizeof(buf), def, a, b);
    return gs_gl_compile(aa_vs, buf);
}
static GLuint smaa_prog(const char* fs) { return prog("", smaa_lib, fs); }

static GLuint tex(GLint fmt, int w, int h, GLenum f, const void* px, GLint filt)
{
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, f, fmt == 0x881A /* GL_RGBA16F */ ? 0x140B /* GL_HALF_FLOAT: ES takes no bytes for it */ : GL_UNSIGNED_BYTE, px);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

static void target(GLuint* t, GLuint* f, GLint fmt, GLenum fm, int w, int h)
{
    if (*t) glDeleteTextures(1, t);
    *t = tex(fmt, w, h, fm, NULL, GL_LINEAR);
    if (!*f) glGenFramebuffers(1, f);
    glBindFramebuffer(GL_FRAMEBUFFER, *f);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *t, 0);
}

static void uni(GLuint p, const char* n, int unit) { glUniform1i(glGetUniformLocation(p, n), unit); }

static void pass(GLuint p, int w, int h)
{
    if (p != p_edges) gs_gl_discard_color();   /* (the edge pass discards: its target is cleared) */
    glUseProgram(p);
    glUniform4f(glGetUniformLocation(p, "u_metrics"), 1.0f / w, 1.0f / h, (float)w, (float)h);
    glDrawArrays(0x0005 /* GL_TRIANGLE_STRIP */, 0, 4);
}

/* mode 1 FXAA, 2 SMAA, 3 deband (scale: pixels per game pixel): src (w x h, linear filtering) into dst_fbo (as large).
   win (NULL: at the target's resolution): at window resolution (lo_fs above), in place: dst_fbo is src's own; win
   has the display area's uv rect x0, y0, x1, y1, the window pixels it covers across and down, the present pass's taps
   per window pixel across and down; scale is then window pixels per game pixel. The caller turns off scissor, depth
   test, blending and clip distances; afterwards texture unit 0 is active and this file's VAO bound. */
void aa_apply(int mode, unsigned int src, unsigned int dst_fbo, int w, int h, float scale, const float* win)
{
    /* only the programs of the mode used, at its first use (SMAA's three are large: a driver without a shader cache
       takes long for them; its tables take ~12 ms) */
    if (!vao) glGenVertexArrays(1, &vao);
    if (mode == 1 && !p_fxaa) { p_fxaa = prog("#define SUB 0.75\n", fxaa_fs, ""); glUseProgram(p_fxaa); uni(p_fxaa, "u_src", 0); }
    if (mode == 2 && !p_edges) {
        static unsigned char area[AA_AREA_W * AA_AREA_H * 2], search[AA_SEARCH_W * AA_SEARCH_H];
        p_edges = smaa_prog(smaa_edges_fs);
        p_weights = smaa_prog(smaa_weights_fs);
        p_blend = smaa_prog(smaa_blend_fs);
        aa_area_table(area);
        aa_search_table(search);
        t_area = tex(GL_RG8, AA_AREA_W, AA_AREA_H, GL_RG, area, GL_LINEAR);
        t_search = tex(GL_R8, AA_SEARCH_W, AA_SEARCH_H, GL_RED, search, GL_NEAREST);
        glUseProgram(p_edges); uni(p_edges, "u_src", 0);
        glUseProgram(p_weights); uni(p_weights, "u_edges", 1); uni(p_weights, "u_area", 2); uni(p_weights, "u_search", 3);
        glUseProgram(p_blend); uni(p_blend, "u_src", 0); uni(p_blend, "u_blend", 1);
    }
    if (mode == 3 && !p_deband) {
        p_deband = prog("", deband_fs, "");
        p_copy = gs_gl_compile(aa_vs, copy_fs);
        glUseProgram(p_deband); uni(p_deband, "u_src", 0); uni(p_deband, "u_small", 1);
        glUseProgram(p_copy); uni(p_copy, "u_src", 0);
    }
    glBindVertexArray(vao);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    if (win) {
        int w1 = (int)win[4], h1 = (int)win[5];
        if (!p_lo) {
            p_lo = prog("", lo_fs, "");
            p_back = gs_gl_compile(back_vs, back_fs);
            glUseProgram(p_lo); uni(p_lo, "u_src", 0);
            glUseProgram(p_back); uni(p_back, "u_lo", 0); uni(p_back, "u_aa", 1);
        }
        if (lw != w1 || lh != h1) {
            target(&t_lo, &f_lo, 0x881A /* GL_RGBA16F */, GL_RGBA, w1, h1);
            target(&t_aux, &f_aux, 0x881A, GL_RGBA, w1, h1);
            lw = w1; lh = h1;
        }
        glViewport(0, 0, w1, h1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, src);
        glBindFramebuffer(GL_FRAMEBUFFER, f_lo);
        glUseProgram(p_lo);
        glUniform4f(glGetUniformLocation(p_lo, "u_rect"), win[0], win[1], win[2], win[3]);
        glUniform4f(glGetUniformLocation(p_lo, "u_ss"), win[6], win[7], (win[2] - win[0]) / w1 / win[6], (win[3] - win[1]) / h1 / win[7]);
        pass(p_lo, w1, h1);
        /* FXAA without its sub-pixel blend: at window resolution it softened thin texture lines (planks, grates) a
           window pixel or two wide, which at 4x it never sees as edges (window-pixel sharpness on the reference's edges
           -17 % against FXAA at the target's resolution; without it about the same). SMAA has none. */
        if (mode == 1 && !p_fxaa_lo) { p_fxaa_lo = prog("#define SUB 0.0\n", fxaa_fs, ""); glUseProgram(p_fxaa_lo); uni(p_fxaa_lo, "u_src", 0); }
        win_fxaa = 1;
        aa_apply(mode, t_lo, f_aux, w1, h1, scale, NULL);   /* the filter as at the target's resolution */
        win_fxaa = 0;
        glViewport(0, 0, w, h);
        glActiveTexture(GL_TEXTURE0 + 1); glBindTexture(GL_TEXTURE_2D, t_aux);
        glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, t_lo);
        glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);   /* (alpha as it is) */
        glUseProgram(p_back);
        glUniform4f(glGetUniformLocation(p_back, "u_rect"), win[0], win[1], win[2], win[3]);
        glUniform4f(glGetUniformLocation(p_back, "u_lsz"), win[4], win[5],
                    SDL_ceilf(SDL_max((win[2] - win[0]) * w / win[4], (win[3] - win[1]) * h / win[5])) + 1.0f, 0.0f);
        glUniform4f(glGetUniformLocation(p_back, "u_metrics"), 1.0f / w, 1.0f / h, (float)w, (float)h);
        if (!g_gles) glEnable(0x8642 /* GL_PROGRAM_POINT_SIZE */);
        glDrawArrays(GL_POINTS, 0, w1 * h1);   /* (no pass(): the target keeps its contents) */
        if (!g_gles) glDisable(0x8642);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        return;
    }
    glViewport(0, 0, w, h);
    if (mode == 2 && (tw != w || th != h)) {
        target(&t_edges, &f_edges, GL_RG8, GL_RG, w, h);
        target(&t_weights, &f_weights, GL_RGBA8, GL_RGBA, w, h);
        tw = w; th = h;
    }
    int w1 = (int)(w / scale + 0.5f), h1 = (int)(h / scale + 0.5f);
    if (mode == 3 && (sw != w1 || sh != h1)) { target(&t_small, &f_small, 0x881A /* GL_RGBA16F */, GL_RGBA, w1, h1); sw = w1; sh = h1; }
    glActiveTexture(GL_TEXTURE0);   /* (after target(), which leaves its new texture bound) */
    glBindTexture(GL_TEXTURE_2D, src);
    if (mode == 3) {
        glBindFramebuffer(GL_FRAMEBUFFER, f_small);
        glViewport(0, 0, w1, h1);
        pass(p_copy, w1, h1);
        glViewport(0, 0, w, h);
        glActiveTexture(GL_TEXTURE0 + 1); glBindTexture(GL_TEXTURE_2D, t_small);
        glActiveTexture(GL_TEXTURE0);
        glUseProgram(p_deband); glUniform1f(glGetUniformLocation(p_deband, "u_range"), 12.0f * scale);
    }
    if (mode != 2) {
        glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
        pass(mode == 3 ? p_deband : win_fxaa ? p_fxaa_lo : p_fxaa, w, h);
        return;
    }
    glClearColor(0, 0, 0, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, f_edges);   /* the edge pass discards where there is no edge */
    glClear(GL_COLOR_BUFFER_BIT);
    pass(p_edges, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, f_weights);
    glActiveTexture(GL_TEXTURE0 + 1); glBindTexture(GL_TEXTURE_2D, t_edges);
    glActiveTexture(GL_TEXTURE0 + 2); glBindTexture(GL_TEXTURE_2D, t_area);
    glActiveTexture(GL_TEXTURE0 + 3); glBindTexture(GL_TEXTURE_2D, t_search);
    pass(p_weights, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
    glActiveTexture(GL_TEXTURE0 + 1); glBindTexture(GL_TEXTURE_2D, t_weights);
    pass(p_blend, w, h);
    glActiveTexture(GL_TEXTURE0);
}
