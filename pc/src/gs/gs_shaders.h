/*
 * The renderer's GLSL (gs_gl.c), apart from it so that a build can read it too: the Switch 2 has no
 * GLSL compiler, its programs are compiled ahead (pc/tools/dump_shaders.c).
 */
#pragma once
#include <stdio.h>

/* the GS program in variants, compiled at start: the shader with only the branches a draw takes
   (V_ATEST alpha test, V_TEX texture, V_REGION region clamp/repeat, V_FOG fog; Dithering's finer
   colour, gs_scene_begin: V_SMOOTH the 3D scene, V_RTMIX a render-target read while dithering;
   compiled at start with the setting on, else a family of 16 at once when first used). Without the alpha
   test the shader has no discard, so the GPU tests depth before shading (hidden pixels cost
   nothing); the others save the work and registers of the branches. The arithmetic of a taken
   branch is the same in every variant. */
enum { V_ATEST = 1, V_TEX = 2, V_REGION = 4, V_FOG = 8, V_SMOOTH = 16, V_RTMIX = 32, NPROG = 64 };

static const char* vs_src =
    "#version 330 core\n"
    "layout(location=0) in vec4 a_pos;\n"
    "layout(location=1) in vec3 a_stq;\n"
    "layout(location=2) in vec4 a_col;\n"
    "layout(location=3) in float a_fog;\n"
    "layout(location=4) in vec2 a_clip;\n"
    "uniform vec2 u_rt_size; uniform float u_rt_margin; uniform float u_zscale;\n"
    /* everything perspective-correct: for GS vertices w = 1, so that is the GS's screen-space
       interpolation; native 3D triangles stay whole where VU1 would have cut them at the guard
       band, and screen-linear colour/fog across a triangle reaching far off-screen near the
       camera is wrong (walls came out fully fogged in third-person view) */
    "out vec3 v_stq; out vec4 v_col; out float v_fog;\n"
    "void main(){\n"
    "  float w = a_pos.w;\n"
    "  vec2 p = (vec2(a_pos.x + u_rt_margin * w, a_pos.y) / u_rt_size) * 2.0 - w;\n"
    "  gl_Position = vec4(p, a_pos.z * u_zscale * 2.0 - w, w);\n"
    "  gl_ClipDistance[0] = a_clip.x; gl_ClipDistance[1] = a_clip.y;\n"
    "  v_stq = a_stq; v_col = a_col; v_fog = a_fog;\n"
    "}\n";

static const char* fs_src =   /* (after "#version" and the variant's #defines) */
    "in vec3 v_stq; in vec4 v_col; in float v_fog;\n"
    "uniform sampler2D u_tex;\n"
    "uniform int u_tme, u_tfx, u_tcc, u_fst, u_fge, u_ate, u_atst, u_premul, u_afail_pass;\n"
    "uniform float u_aref, u_tex_alpha_scale;\n"
    "uniform vec2 u_texsize; uniform vec4 u_texofs; uniform vec4 u_fogcol;\n"
    "uniform ivec4 u_clamp_mode; uniform vec4 u_clamp_vals; uniform vec4 u_rt16;\n"
    "layout(location=0) out vec4 o_col;\n"
    "vec2 wrap(vec2 tc){\n"
    "  vec2 t = tc;\n"
    "#if REGION\n"
    "  if (u_clamp_mode.x == 2) t.x = clamp(t.x, u_clamp_vals.x, u_clamp_vals.y + 0.999);\n"
    "  if (u_clamp_mode.y == 2) t.y = clamp(t.y, u_clamp_vals.z, u_clamp_vals.w + 0.999);\n"
    "  if (u_clamp_mode.x == 3) t.x = float((int(floor(t.x)) & int(u_clamp_vals.x)) | int(u_clamp_vals.y)) + fract(t.x);\n"
    "  if (u_clamp_mode.y == 3) t.y = float((int(floor(t.y)) & int(u_clamp_vals.z)) | int(u_clamp_vals.w)) + fract(t.y);\n"
    "#endif\n"
    "  return t;\n"
    "}\n"
    "void main(){\n"
    "  vec4 c = v_col * 255.0;\n"     /* GS 0..255 integer domain */
    "#if SMOOTH == 2\n"
    "  vec3 tfr = vec3(0.0), tsl = vec3(0.0);\n"
    "#endif\n"
    "#if TEX\n"
    "  {\n"
    "    vec2 tc = (u_fst != 0) ? v_stq.xy : (v_stq.xy / v_stq.z) * u_texsize;\n"
    "    tc = wrap(tc);\n"
    "    vec4 t = texture(u_tex, tc * u_texofs.xy + u_texofs.zw);\n"
    "    t.rgb *= 255.0; t.a *= u_tex_alpha_scale;\n"
    "    if (u_rt16.x != 0.0) {\n"                     /* render target read as 16-bit texels */
    "      t.rgb = floor(clamp(t.rgb, 0.0, 255.0) / 8.0) * 8.0;\n"
    "      t.a = (t.a >= 127.5) ? u_rt16.z : ((u_rt16.w != 0.0 && t.r + t.g + t.b == 0.0) ? 0.0 : u_rt16.y);\n"
    "    }\n"
    "#if SMOOTH == 2\n"
    "    tfr = t.rgb - floor(t.rgb + 0.07);\n"
    "    tsl = (u_tfx == 1) ? vec3(1.0) : c.rgb / 128.0;\n"
    "#endif\n"
    "    vec4 r;\n"
    "    if (u_tfx == 0) { r.rgb = t.rgb * c.rgb / 128.0; r.a = (u_tcc != 0) ? t.a * c.a / 128.0 : c.a; }\n"
    "    else if (u_tfx == 1) { r.rgb = t.rgb; r.a = (u_tcc != 0) ? t.a : c.a; }\n"
    "    else if (u_tfx == 2) { r.rgb = t.rgb * c.rgb / 128.0 + c.a; r.a = (u_tcc != 0) ? t.a + c.a : c.a; }\n"
    "    else { r.rgb = t.rgb * c.rgb / 128.0 + c.a; r.a = (u_tcc != 0) ? t.a : c.a; }\n"
    "    c = min(r, vec4(255.0));\n"
    "  }\n"
    "#endif\n"
    "#if FOG\n"
    "  { float f = clamp(v_fog, 0.0, 255.0); c.rgb = (f * c.rgb + (255.0 - f) * u_fogcol.rgb) / 256.0;\n"
    "#if SMOOTH == 2\n"
    "    tsl *= f / 256.0;\n"
    "#endif\n"
    "  }\n"
    "#endif\n"
    /* SMOOTH (Dithering, gs_scene_begin; a variant, so the GPU branches on nothing more): 0 the GS's
       truncation to whole levels (also the 2D over a dithered scene). 1 (the 3D scene):
       a value between two levels keeps its fraction, half a level lower, so a gradient runs through
       the middle of the steps the truncation makes (the same brightness on average); a whole value
       stays. 2 (a draw reading a render target, e.g. the display copy): the texel's fraction from 1
       blends the results of its two levels, each as the GS computes it (a whole texel: as 0, with
       the 16F target's rounding of k/255 below k snapped back to k). Alpha, which tests compare,
       stays whole. */
    "#if SMOOTH == 1\n"
    "  c.a = floor(c.a + 0.0001);\n"
    "  c.rgb = mix(max(c.rgb - 0.5, 0.0), floor(c.rgb + 0.0001), lessThan(abs(c.rgb - floor(c.rgb + 0.5)), vec3(0.001)));\n"
    "#elif SMOOTH == 2\n"
    "  c.a = floor(c.a + 0.0001);\n"
    "  c.rgb = mix(floor(c.rgb - tfr * tsl + 0.0001), floor(c.rgb + (1.0 - tfr) * tsl + 0.0001), tfr * step(0.07, tfr));\n"
    "#else\n"
    "  c = floor(c + 0.0001);\n"
    "#endif\n"
    "#if ATEST\n"
    "  if (u_ate != 0) {\n"
    "    bool pass = true;\n"
    "    if (u_atst == 0) pass = false;\n"
    "    else if (u_atst == 2) pass = c.a < u_aref;\n"
    "    else if (u_atst == 3) pass = c.a <= u_aref;\n"
    "    else if (u_atst == 4) pass = c.a == u_aref;\n"
    "    else if (u_atst == 5) pass = c.a >= u_aref;\n"
    "    else if (u_atst == 6) pass = c.a > u_aref;\n"
    "    else if (u_atst == 7) pass = c.a != u_aref;\n"
    "    if (u_afail_pass == 0 && !pass) discard;\n"
    "    if (u_afail_pass == 1 && pass) discard;\n"
    "  }\n"
    "#endif\n"
    "  float as = c.a / 128.0;\n"
    "  vec3 rgb = c.rgb / 255.0;\n"
    "  if (u_premul == 1) rgb *= (1.0 + as);\n"
    "  else if (u_premul == 2) rgb *= as;\n"
    "  o_col = vec4(rgb, as);\n"
    "}\n";

static const char* present_vs =
    "#version 330 core\n"
    "uniform vec4 u_rect;\n"
    "out vec2 v_uv;\n"
    "void main(){\n"
    "  vec2 c = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
    "  v_uv = vec2(mix(u_rect.x, u_rect.z, c.x), mix(u_rect.y, u_rect.w, c.y));\n"
    "  gl_Position = vec4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);\n"
    "}\n";
/* u_pic: picture calibration (brightness offset, contrast, 1 / gamma, on); off at the neutral
   values, so the image is the same as without it. gs_picture is the same on the CPU.
   u_ss: taps across and down, the step between them (draw_display): one bilinear tap per window
   pixel while the picture is enlarged or reduced by up to 1.5; above that (an Internal Resolution above the window), an even
   grid over the pixel's footprint, so every texel counts (supersampling) instead of a bilinear
   sample of every few.
   DITH (Dithering, a frame with a 3D scene: gs_scene_begin; the second program): a threshold per
   window pixel (interleaved gradient noise, Jimenez 2014: evenly spread, no visible grid), fixed on the screen (no crawl, the same in in-between images), rounds the fraction a 3D
   draw kept (SMOOTH) up or down, so the gradient between two 8-bit levels shows as a fine
   pattern instead of a step. A pixel already on an 8-bit level before the calibration (text, menus,
   2D, flat colours: integer GS output) is written as without it. */
static const char* present_fs =   /* (after "#version" and DITH) */
    "in vec2 v_uv; uniform sampler2D u_tex; uniform vec4 u_pic, u_ss; out vec4 o;\n"
    "void main(){\n"
    "  vec3 c = vec3(0.0);\n"
    "  int nx = int(u_ss.x), ny = int(u_ss.y);\n"
    "  for (int j = 0; j < ny; j++)\n"
    "    for (int i = 0; i < nx; i++)\n"
    "      c += clamp(texture(u_tex, v_uv + vec2(float(i) - 0.5 * float(nx - 1), float(j) - 0.5 * float(ny - 1)) * u_ss.zw).rgb, 0.0, 1.0);\n"
    "  c /= float(nx * ny);\n"
    "#if DITH\n"
    "  vec3 lv = abs(c * 255.0 - floor(c * 255.0 + 0.5));\n"   /* off an 8-bit level (16F keeps k/255 to 0.07) */
    "#endif\n"
    "  if (u_pic.w != 0.0) c = clamp((pow(c, vec3(u_pic.z)) - 0.5) * u_pic.y + 0.5 + u_pic.x, 0.0, 1.0);\n"
    "#if DITH\n"
    "  float t = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
    "  c = mix(c, floor(c * 255.0 + t) / 255.0, step(0.1, lv));\n"
    "#endif\n"
    "  o = vec4(c, 1.0);\n"
    "}\n";

static const char* movie_vs =
    "#version 330 core\n"
    "void main(){\n"
    "  vec2 c = vec2((gl_VertexID & 1) != 0 ? 1.0 : 0.0, (gl_VertexID & 2) != 0 ? 1.0 : 0.0);\n"
    "  gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
/* YCbCr (ITU-R BT.601, video range) -> RGB, one fragment per image pixel (row 0 = the top
   row, as uploaded). 4:2:0 chroma as MPEG-2 places it: on the even luma columns, between
   two luma rows; interpolated. Alpha 0x80, as the IPU's output. */
static const char* movie_fs =
    "#version 330 core\n"
    "uniform sampler2D u_y, u_cb, u_cr; out vec4 o;\n"
    "void main(){\n"
    "  vec2 p = gl_FragCoord.xy;\n"
    "  vec2 c = vec2(p.x * 0.5 + 0.25, p.y * 0.5) / vec2(textureSize(u_cb, 0));\n"
    "  float y = (texelFetch(u_y, ivec2(p), 0).r - 16.0 / 255.0) * (255.0 / 219.0);\n"
    "  float cb = (texture(u_cb, c).r - 128.0 / 255.0) * (255.0 / 224.0), cr = (texture(u_cr, c).r - 128.0 / 255.0) * (255.0 / 224.0);\n"
    "  o = vec4(clamp(vec3(y + 1.402 * cr, y - 0.344136 * cb - 0.714136 * cr, y + 1.772 * cb), 0.0, 1.0), 128.0 / 255.0);\n"
    "}\n";

/* the fragment shaders as compiled: variant v (V_*) of the GS program, the present pass without or with DITH */
static inline int gs_fragment_source(char* out, size_t n, int v)
{
    return snprintf(out, n, "#version 330 core\n#define ATEST %d\n#define TEX %d\n#define REGION %d\n#define FOG %d\n#define SMOOTH %d\n%s",
                    !!(v & V_ATEST), !!(v & V_TEX), !!(v & V_REGION), !!(v & V_FOG), v & V_RTMIX ? 2 : !!(v & V_SMOOTH), fs_src);
}
static inline int present_fragment_source(char* out, size_t n, int dith)
{
    return snprintf(out, n, "#version 330 core\n#define DITH %d\n%s", dith, present_fs);
}
