/*
 * Switch 2: the OpenGL 3.3 the renderer uses (render/gl_loader.h), on drako3d, and the EGL that
 * devkitPro's SDL2 asks for a context and a window surface. The console has no OpenGL driver;
 * with these two SDL's window, touch and swap code and gs_gl.c run as they are.
 *
 * Only what the renderer calls exists here, with the meaning it relies on:
 *  - Rows. Image row 0 is GL's bottom row (the device is set up so that y = -1 lands there and
 *    gl_FragCoord counts the same way); the window's framebuffer is a texture too, turned over
 *    when it is copied to the display.
 *  - Shaders come compiled ahead (gl_drako_shaders.h), found by the hash of their GLSL.
 *  - Everything is recorded into a command buffer and submitted at a swap, a fence or a readback.
 *    Each submission has a serial number; memory the GPU may still read is reused only once the
 *    submission that last could use it is done (retire).
 *  - Buffers are written directly by the CPU: glBufferSubData must not touch a range that
 *    recorded draws read. gs_gl.c appends, or orphans the buffer first.
 *  - One thread.
 */
#include <switch.h>
#include <drako3d.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <stdlib.h>
#include <string.h>
#include "../src/render/gl_loader.h"
#include "gl_drako.h"
#include "gl_drako_shaders.h"

void host_log(const char* fmt, ...);
void host_fatal(const char* fmt, ...) __attribute__((noreturn));

/* enums gl_loader.h has no use for */
#define GL_RG 0x8227
#define GL_RG8 0x822B
#define GL_RGBA16F 0x881A
#define GL_RGB10_A2 0x8059
#define GL_BGRA 0x80E1
#define GL_TEXTURE_SWIZZLE_A 0x8E45
#define GL_COMPRESSED_RGB_S3TC_DXT1 0x83F0
#define GL_COMPRESSED_RGBA_S3TC_DXT1 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5 0x83F3
#define GL_COMPRESSED_RGBA_BPTC_UNORM 0x8E8C
#define GL_CONDITION_SATISFIED 0x911C
#define GL_MAJOR_VERSION 0x821B
#define GL_MINOR_VERSION 0x821C
#define GL_MAX_TEXTURE_SIZE 0x0D33
#define GL_VENDOR 0x1F00

#define ALIGN(n, a) (((n) + (a) - 1) & ~((a) - 1))
#define MINI(a, b) ((a) < (b) ? (a) : (b))
#define MAXI(a, b) ((a) > (b) ? (a) : (b))

static DkDevice dev;
static DkQueue queue;

static void* grow(void* p, int n, int* cap, size_t each)   /* room for element n; new ones zeroed */
{
    if (n < *cap) return p;
    int c = MAXI(64, *cap * 2);
    while (c <= n) c *= 2;
    p = realloc(p, (size_t)c * each);
    if (!p) host_fatal("out of memory");
    memset((char*)p + (size_t)*cap * each, 0, (size_t)(c - *cap) * each);
    *cap = c;
    return p;
}

/* ---------------- GPU memory ---------------- */

uint64_t SDL_GetTicksNS(void);   /* sdl3compat.c */

/* Counts and times for the log (RECVX_GPU_TIME=1), over the images since the last line */
static struct { int draws, barriers, submits, blocks, reads; uint64_t upload, block_ns, wait_ns; } stat;

/* Pools of CPU-uncached memory (so no cache upkeep on the CPU side) handed out in pages. What does
   not fit in half a pool gets a block of its own. Making and destroying a block takes milliseconds
   (drako3d flushes the CPU cache, changes the pages and waits for the GPU's map), and the game's
   34 MB vertex buffer is replaced every few frames: a few freed blocks wait for the next request of
   their size. */
#define IDLE_BLOCKS 4
#define PAGE 4096u
#define POOL_SIZE (32u << 20)
#define MAX_POOLS 512
typedef struct { uint32_t at, size; } Span;
typedef struct { DkMemBlock mb; uint8_t* cpu; DkGpuAddr gpu; uint32_t size; Span* gaps; int ngaps, cap; } Pool;   /* gaps by address */
typedef struct { int pool; uint32_t at, size; } Mem;   /* size 0: none */
static Pool pools[MAX_POOLS];

static uint8_t* mem_cpu(Mem m) { return pools[m.pool].cpu + m.at; }
static DkGpuAddr mem_gpu(Mem m) { return pools[m.pool].gpu + m.at; }

static DkMemBlock block_create(uint32_t size, uint32_t flags)
{
    const uint64_t t0 = SDL_GetTicksNS();
    DkMemBlock b;
    DkMemBlockMaker mk;
    dkMemBlockMakerDefaults(&mk, dev, ALIGN(size, DK_MEMBLOCK_ALIGNMENT));
    mk.flags |= flags;
    b = dkMemBlockCreate(&mk);
    stat.blocks++; stat.block_ns += SDL_GetTicksNS() - t0;
    return b;
}

static void gap_add(Pool* o, int i, Span g)   /* before gap i */
{
    o->gaps = grow(o->gaps, o->ngaps, &o->cap, sizeof *o->gaps);
    memmove(o->gaps + i + 1, o->gaps + i, (size_t)(o->ngaps++ - i) * sizeof *o->gaps);
    o->gaps[i] = g;
}

static int pool_take(int p, uint32_t size, uint32_t align, Mem* out)
{
    Pool* o = &pools[p];
    for (int i = 0; i < o->ngaps; i++) {
        Span* g = &o->gaps[i];
        const uint32_t skip = ALIGN(g->at, align) - g->at;
        if (g->size < size || g->size - size < skip) continue;
        if (skip) {   /* what lies before it stays free */
            gap_add(o, i, (Span){ g->at, skip });
            g = &o->gaps[++i];
            g->at += skip; g->size -= skip;
        }
        *out = (Mem){ p, g->at, size };
        g->at += size; g->size -= size;
        if (!g->size) { memmove(g, g + 1, (size_t)(--o->ngaps - i) * sizeof *g); }
        return 1;
    }
    return 0;
}

static int own_block(const Pool* o) { return o->mb && o->size > POOL_SIZE / 2 && o->size != POOL_SIZE; }   /* of one allocation */
static int idle_block(const Pool* o) { return own_block(o) && o->ngaps && o->gaps[0].size == o->size; }
static void block_drop(Pool* o)
{
    const uint64_t t0 = SDL_GetTicksNS();
    dkMemBlockDestroy(o->mb);
    o->mb = NULL; o->ngaps = 0;
    stat.block_ns += SDL_GetTicksNS() - t0;
}

static void collect(void);
static void wait_all(void);

static Mem mem_alloc_aligned(uint32_t size, uint32_t align)   /* align: up to 64 KB, what the pools themselves have */
{
    Mem m;
    int slot = -1;
    if (size > (1u << 30)) host_fatal("GPU memory: %u bytes asked at once", size);
    size = size ? ALIGN(size, PAGE) : PAGE;
    for (int tries = 0; ; tries++) {
        uint32_t want = size > POOL_SIZE / 2 ? size : POOL_SIZE;
        for (int p = 0; p < MAX_POOLS; p++) {
            if (!pools[p].mb) { if (slot < 0) slot = p; continue; }
            if (own_block(&pools[p]) && pools[p].size != want) continue;
            if (pool_take(p, size, align, &m)) return m;
        }
        if (slot >= 0) {
            Pool* o = &pools[slot];
            o->mb = block_create(want, DkMemBlockFlags_Image);
            if (o->mb) {
                o->cpu = dkMemBlockGetCpuAddr(o->mb);
                o->gpu = dkMemBlockGetGpuAddr(o->mb);
                o->size = want;
                o->gaps = grow(o->gaps, 0, &o->cap, sizeof *o->gaps);
                o->gaps[0] = (Span){ 0, want };
                o->ngaps = 1;
                pool_take(slot, size, align, &m);
                return m;
            }
        }
        if (tries) host_fatal("out of GPU memory (%u bytes). Start the homebrew menu from a game (full memory), not from the album.", size);
        wait_all();   /* frees what finished frames held */
        for (int p = 0; p < MAX_POOLS; p++) if (idle_block(&pools[p])) block_drop(&pools[p]);
        slot = -1;
    }
}

static Mem mem_alloc(uint32_t size) { return mem_alloc_aligned(size, PAGE); }

static void mem_free(Mem m)
{
    Pool* o = &pools[m.pool];
    int i = 0;
    if (!m.size) return;
    while (i < o->ngaps && o->gaps[i].at < m.at) i++;
    if (i && o->gaps[i - 1].at + o->gaps[i - 1].size == m.at) { o->gaps[--i].size += m.size; }
    else gap_add(o, i, (Span){ m.at, m.size });
    if (i + 1 < o->ngaps && o->gaps[i].at + o->gaps[i].size == o->gaps[i + 1].at) {
        o->gaps[i].size += o->gaps[i + 1].size;
        memmove(o->gaps + i + 1, o->gaps + i + 2, (size_t)(--o->ngaps - i - 1) * sizeof *o->gaps);
    }
    if (idle_block(o)) {
        int idle = 0;
        Pool* drop = o;   /* rather one of another size: nobody may ask for that again */
        for (int p = 0; p < MAX_POOLS; p++) if (idle_block(&pools[p])) { idle++; if (pools[p].size != o->size) drop = &pools[p]; }
        if (idle > IDLE_BLOCKS) block_drop(drop);
    }
}

/* ---------------- submissions ---------------- */

#define SUBS 8
#define CMD_CHUNK (256u << 10)
typedef struct { DkCmdBuf cb; DkFence fence; uint64_t serial; int busy; } Sub;
static Sub subs[SUBS];
static int cur;                 /* the one being recorded */
static uint64_t serial = 1;     /* its number */
static uint64_t done;           /* all up to here are finished */
static int recorded;            /* anything in it yet? */

/* image descriptors: a slot's contents never change while the GPU may read it */
#define IMAGE_SLOTS 16384
#define SAMPLER_SLOTS 256
static Mem image_set, sampler_set;
static int free_slots[IMAGE_SLOTS], nfree_slots;

typedef struct { uint64_t serial; Mem mem; int slot; } Retired;
static Retired* retired;
static int nretired, retired_at, retired_cap;   /* retired_at: the first still held */

static void retire(Mem m, int slot)   /* free m and the descriptor slot (0: none) once the GPU is done with them */
{
    if (!m.size && !slot) return;
    if (retired_at > 1024 && retired_at * 2 > nretired) {
        memmove(retired, retired + retired_at, (size_t)(nretired - retired_at) * sizeof *retired);
        nretired -= retired_at; retired_at = 0;
    }
    retired = grow(retired, nretired, &retired_cap, sizeof *retired);
    retired[nretired++] = (Retired){ serial, m, slot };
}

static void sub_wait(Sub* s, int64_t timeout_ns)   /* busy is 0 after it if the GPU finished */
{
    if (!s->busy) return;
    if (dkFenceWait(&s->fence, timeout_ns) == DkResult_Success) { s->busy = 0; done = MAXI(done, s->serial); }
    else if (dkQueueIsInErrorState(queue)) host_fatal("the GPU stopped with an error");
}

static void sub_finish(Sub* s)
{
    const uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; s->busy; i++) {
        sub_wait(s, 1000000000);
        if (s->busy && i == 9) host_fatal("the GPU does not answer");
    }
    stat.wait_ns += SDL_GetTicksNS() - t0;
}

static void collect(void)   /* what finished submissions held */
{
    for (int i = 1; i < SUBS; i++) {   /* oldest first */
        Sub* s = &subs[(cur + i) % SUBS];
        sub_wait(s, 0);
        if (s->busy) break;
    }
    while (retired_at < nretired && retired[retired_at].serial <= done) {
        Retired* r = &retired[retired_at++];
        mem_free(r->mem);
        if (r->slot) free_slots[nfree_slots++] = r->slot;
    }
    if (retired_at == nretired) retired_at = nretired = 0;
}

static void wait_all(void)
{
    for (int i = 1; i < SUBS; i++) sub_finish(&subs[(cur + i) % SUBS]);
    collect();
}

static void add_commands(void* user, DkCmdBuf cb, size_t min)
{
    Mem m = mem_alloc((uint32_t)MAXI(min, CMD_CHUNK));
    (void)user;
    dkCmdBufAddMemory(cb, pools[m.pool].mb, m.at, m.size);
    retire(m, 0);
}

static DkCmdBuf cmd(void) { recorded = 1; return subs[cur].cb; }

enum { D_TARGET = 1, D_VIEWPORT = 2, D_SCISSOR = 4, D_BLEND = 8, D_DEPTH = 16, D_RASTER = 32, D_CLIP = 64,
       D_PROGRAM = 128, D_VERTEX = 256, D_SETS = 512, D_ALL = 1023 };
static unsigned dirty = D_ALL;
static DkResHandle bound_tex[DK_NUM_TEXTURE_BINDINGS];

static void sub_begin(void)
{
    dkCmdBufClear(subs[cur].cb);
    add_commands(NULL, subs[cur].cb, 0);   /* what it still holds has been retired */
    recorded = 0;
    dirty = D_ALL;
    memset(bound_tex, 0xFF, sizeof bound_tex);
}

static uint64_t submit(void)   /* -> the serial to wait for */
{
    Sub* s = &subs[cur];
    if (!recorded) return serial - 1;
    dkQueueSubmitCommands(queue, dkCmdBufFinishList(s->cb));
    dkQueueSignalFence(queue, &s->fence, true);
    dkQueueFlush(queue);
    stat.submits++;
    if (dkQueueIsInErrorState(queue)) host_fatal("the GPU stopped with an error");
    s->serial = serial++;
    s->busy = 1;
    cur = (cur + 1) % SUBS;
    sub_finish(&subs[cur]);
    collect();
    sub_begin();
    return serial - 1;
}

/* memory for one use by the commands being recorded: uploads, uniforms */
#define STAGE_CHUNK (4u << 20)
static Mem stage;
static uint32_t stage_at;
static void* scratch(uint32_t size, DkGpuAddr* gpu)
{
    void* p;
    if (size > STAGE_CHUNK / 4) {
        Mem m = mem_alloc(size);
        *gpu = mem_gpu(m);
        p = mem_cpu(m);
        retire(m, 0);   /* not reused before this submission is done, so it can be written now */
        return p;
    }
    if (!stage.size || stage_at + size > stage.size) {
        retire(stage, 0);
        stage = mem_alloc(STAGE_CHUNK);
        stage_at = 0;
    }
    p = mem_cpu(stage) + stage_at;
    *gpu = mem_gpu(stage) + stage_at;
    stage_at += ALIGN(size, DK_UNIFORM_BUF_ALIGNMENT);
    return p;
}

/* ---------------- objects ---------------- */

typedef struct {
    int used, w, h, levels, max_level, depth, slot;   /* levels 0: no image yet; slot 0: no descriptor yet */
    DkImageFormat fmt;
    Mem mem;
    DkImage img;
    GLenum min, mag, wrap_s, wrap_t;
    int aniso, alpha_one;
    uint64_t wrote, copied, read;   /* the epochs (below) it was last written, written by a copy, read in */
} Tex;
typedef struct { int used; GLuint color, depth; } Fbo;
typedef struct { int used; Mem mem; uint32_t size; } Buf;
typedef struct { int on; DkVtxAttribState a; } Attr;
typedef struct { int used; GLuint vbo, ebo; int stride; Attr attr[16]; } Vao;
typedef struct { int used; char* text; } Shader;
typedef struct {
    int used;
    const DrakoProgram* p;
    GLuint shader[2];
    DkShader sh[2];
    int unit[DK_NUM_TEXTURE_BINDINGS];   /* a sampler binding's texture unit */
    uint8_t* block;                      /* the loose uniforms */
    DkGpuAddr at;                        /* its copy for the GPU, if still current */
    uint64_t at_serial;
} Prog;

static Tex* texs; static int ntex;
static Fbo* fbos; static int nfbo;
static Buf* bufs; static int nbuf;
static Vao* vaos; static int nvao;
static Shader* shaders; static int nshader;
static Prog* progs; static int nprog;

/* names: 0 is GL's default object, or none; a new object is zeroed */
#define NEW(arr, cap, id) do { for (id = 1; id < cap && arr[id].used; id++) {} \
        arr = grow(arr, (int)(id), &cap, sizeof *arr); memset(&arr[id], 0, sizeof *arr); arr[id].used = 1; } while (0)

#define UNITS 32
static struct State {
    GLuint draw, read, prog, vao, vbo, tex[UNITS];
    int unit;
    int vp[4], sc[4], scissor, blend, depth_test, depth_clamp, clip[2], depth_mask;
    unsigned color_mask;
    DkCompareOp depth_func;
    DkBlendState bs;
    float blend_color[4];
} st, saved;
static float clear_color[4], clear_depth = 1.0f;
static int unpack_align = 4, unpack_row, pack_align = 4;

static Tex* bound(void) { return &texs[st.tex[st.unit]]; }
static Tex no_tex;   /* levels 0 */
static Tex* attached(GLuint id) { return id ? &texs[id] : &no_tex; }   /* of a framebuffer */

/* Epochs: GL orders reads after writes by itself; here a barrier does. One waits for everything
   recorded before it and starts a new epoch, so it is only needed for what this epoch touched. */
static uint64_t epoch = 1;
static void barrier(void)
{
    dkCmdBufBarrier(cmd(), DkBarrier_Full, DkInvalidateFlags_Image);
    epoch++;
    stat.barriers++;
}
static void before_copy(Tex* src, Tex* dst)
{
    if ((src && src->wrote == epoch) || (dst && (dst->wrote == epoch || dst->read == epoch))) barrier();
    if (src) src->read = epoch;
    if (dst) dst->wrote = dst->copied = epoch;
}

/* ---------------- textures ---------------- */

static int new_depth;   /* a depth image in new memory: the depth culling hardware keeps old ranges by address */

static void slot_drop(Tex* t) { retire((Mem){ 0 }, t->slot); t->slot = 0; }

static void image_create(Tex* t, DkImageFormat fmt, int w, int h, int levels)
{
    DkImageLayoutMaker mk;
    DkImageLayout lay;
    dkImageLayoutMakerDefaults(&mk, dev);
    t->depth = fmt == DkImageFormat_ZF32;
    mk.format = fmt;
    mk.dimensions[0] = (uint32_t)w; mk.dimensions[1] = (uint32_t)h;
    mk.mipLevels = (uint32_t)levels;
    if (fmt < DkImageFormat_RGB_BC1 || fmt > DkImageFormat_RGBA_BC7_Unorm) mk.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
    dkImageLayoutInitialize(&lay, &mk);
    if (dkImageLayoutGetSize(&lay) > (1u << 30)) host_fatal("texture %dx%d too large", w, h);
    t->mem = mem_alloc_aligned((uint32_t)dkImageLayoutGetSize(&lay), MAXI(dkImageLayoutGetAlignment(&lay), PAGE));   /* depth: 64 KB */
    dkImageInitialize(&t->img, &lay, pools[t->mem.pool].mb, t->mem.at);
    t->fmt = fmt; t->w = w; t->h = h; t->levels = levels;
    t->wrote = t->copied = t->read = 0;
    if (t->depth) new_depth = 1;
    dirty |= D_TARGET;
}

static void image_drop(Tex* t)
{
    slot_drop(t);
    retire(t->mem, 0);
    t->mem = (Mem){ 0 };
    t->levels = 0;
}

static DkImageView view_of(const Tex* t, int level)
{
    DkImageView v;
    dkImageViewDefaults(&v, &t->img);
    v.mipLevelOffset = (uint8_t)level;
    v.mipLevelCount = 1;
    return v;
}
static int level_size(int n, int level) { return MAXI(1, n >> level); }

static void levels_grow(Tex* t, int levels)   /* give the image more mip levels, keeping those it has */
{
    Tex old = *t;
    if (levels <= t->levels) return;
    slot_drop(t);
    image_create(t, old.fmt, old.w, old.h, levels);
    before_copy(&old, t);
    for (int l = 0; l < old.levels; l++) {
        DkImageView s = view_of(&old, l), d = view_of(t, l);
        DkImageRect r = { 0, 0, 0, (uint32_t)level_size(t->w, l), (uint32_t)level_size(t->h, l), 1 };
        dkCmdBufCopyImage(cmd(), &s, &r, &d, &r, 0);
    }
    retire(old.mem, 0);
}

static int block_bytes(DkImageFormat f)   /* of a 4x4 block; 0: not compressed */
{
    switch (f) {
    case DkImageFormat_RGB_BC1: case DkImageFormat_RGBA_BC1: return 8;
    case DkImageFormat_RGBA_BC2: case DkImageFormat_RGBA_BC3: case DkImageFormat_RGBA_BC7_Unorm: return 16;
    default: return 0;
    }
}
static int pixel_bytes(DkImageFormat f)
{
    switch (f) {
    case DkImageFormat_R8_Unorm: return 1;
    case DkImageFormat_RG8_Unorm: return 2;
    case DkImageFormat_RGBA16_Float: return 8;
    default: return 4;
    }
}

static void upload(Tex* t, int level, int x, int y, int w, int h, GLenum format, GLenum type, const void* pixels)
{
    const int bpp = pixel_bytes(t->fmt), block = block_bytes(t->fmt);
    const uint8_t* src = pixels;
    int row, rows, step;   /* bytes of a row here, rows, bytes between rows there */
    DkCopyBuf cb = { 0 };
    uint8_t* out;
    if (w <= 0 || h <= 0) return;
    if (block) { row = step = (w + 3) / 4 * block; rows = (h + 3) / 4; }
    else {
        int in = type == GL_FLOAT ? 16 : bpp;
        if (type == GL_FLOAT ? t->fmt != DkImageFormat_RGBA16_Float || format != GL_RGBA
                             : type != GL_UNSIGNED_BYTE || t->fmt == DkImageFormat_RGBA16_Float || t->fmt == DkImageFormat_RGB10A2_Unorm || t->depth)
            host_fatal("texture upload: format 0x%X type 0x%X not supported", format, type);
        row = w * bpp; rows = h;
        step = ALIGN((unpack_row ? unpack_row : w) * in, unpack_align);
    }
    out = scratch((uint32_t)(row * rows), &cb.addr);
    cb.rowLength = (uint32_t)row;
    stat.upload += (uint64_t)(row * rows);
    for (int j = 0; j < rows; j++, src += step, out += row) {
        if (type == GL_FLOAT) for (int i = 0; i < w * 4; i++) {
            __fp16 f = (__fp16)((const float*)src)[i];
            memcpy(out + i * 2, &f, 2);
        }
        else if (format == GL_BGRA) for (int i = 0; i < w; i++) {
            uint32_t p;
            memcpy(&p, src + i * 4, 4);
            p = (p & 0xFF00FF00u) | (p >> 16 & 0xFF) | (p & 0xFF) << 16;
            memcpy(out + i * 4, &p, 4);
        }
        else memcpy(out, src, (size_t)row);
    }
    before_copy(NULL, t);
    {
        DkImageView v = view_of(t, level);
        DkImageRect r = { (uint32_t)x, (uint32_t)y, 0, (uint32_t)w, (uint32_t)h, 1 };
        dkCmdBufCopyBufferToImage(cmd(), &cb, &v, &r, 0);
    }
}

static DkImageFormat image_format(GLint f)
{
    switch (f) {
    case GL_RGBA8: return DkImageFormat_RGBA8_Unorm;
    case GL_RGBA16F: return DkImageFormat_RGBA16_Float;
    case GL_RGB10_A2: return DkImageFormat_RGB10A2_Unorm;
    case GL_R8: return DkImageFormat_R8_Unorm;
    case GL_RG8: return DkImageFormat_RG8_Unorm;
    case GL_DEPTH_COMPONENT32F: return DkImageFormat_ZF32;
    case GL_COMPRESSED_RGB_S3TC_DXT1: return DkImageFormat_RGB_BC1;
    case GL_COMPRESSED_RGBA_S3TC_DXT1: return DkImageFormat_RGBA_BC1;
    case GL_COMPRESSED_RGBA_S3TC_DXT3: return DkImageFormat_RGBA_BC2;
    case GL_COMPRESSED_RGBA_S3TC_DXT5: return DkImageFormat_RGBA_BC3;
    case GL_COMPRESSED_RGBA_BPTC_UNORM: return DkImageFormat_RGBA_BC7_Unorm;
    }
    host_fatal("texture format 0x%X not supported", f);
}

static void tex_image(GLint level, GLint internal, GLsizei w, GLsizei h, GLenum format, GLenum type, const void* pixels)
{
    Tex* t = bound();
    DkImageFormat f = image_format(internal);
    w = MAXI(w, 1); h = MAXI(h, 1);
    if (!st.tex[st.unit]) return;
    if (level == 0) {
        if (t->levels != 1 || t->fmt != f || t->w != w || t->h != h) { image_drop(t); image_create(t, f, w, h, 1); }
    } else {   /* the levels come one by one, the first without saying how many */
        int all = 1;
        if (!t->levels || t->fmt != f || w != level_size(t->w, level) || h != level_size(t->h, level)) host_fatal("mip level %d does not fit its texture", level);
        while (MAXI(t->w, t->h) >> all) all++;
        levels_grow(t, all);
    }
    if (pixels) upload(t, level, 0, 0, w, h, format, type, pixels);
}

static void d_TexImage2D(GLenum target, GLint level, GLint internal, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void* pixels)
{
    (void)target; (void)border;
    tex_image(level, internal, w, h, format, type, pixels);
}
static void d_CompressedTexImage2D(GLenum target, GLint level, GLenum internal, GLsizei w, GLsizei h, GLint border, GLsizei size, const void* data)
{
    (void)target; (void)border; (void)size;
    tex_image(level, (GLint)internal, w, h, 0, 0, data);
}
static void d_TexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void* pixels)
{
    (void)target;
    if (level < bound()->levels) upload(bound(), level, x, y, w, h, format, type, pixels);
}

static void blit(const Tex* s, int sl, const DkImageRect* sr, const Tex* d, int dl, const DkImageRect* dr, uint32_t flags)
{
    DkImageView sv = view_of(s, sl), dv = view_of(d, dl);
    dkCmdBufBlitImage(cmd(), &sv, sr, &dv, dr, flags, 0);
}


static void d_GenTextures(GLsizei n, GLuint* ids)
{
    for (int i = 0; i < n; i++) {
        GLuint id;
        NEW(texs, ntex, id);
        texs[id].min = GL_LINEAR_MIPMAP_LINEAR; texs[id].mag = GL_LINEAR;
        texs[id].wrap_s = texs[id].wrap_t = GL_REPEAT;
        texs[id].max_level = 1000; texs[id].aniso = 1;
        ids[i] = id;
    }
}
static void d_DeleteTextures(GLsizei n, const GLuint* ids)
{
    for (int i = 0; i < n; i++) {
        GLuint id = ids[i];
        if (!id || (int)id >= ntex || !texs[id].used) continue;
        image_drop(&texs[id]);
        texs[id].used = 0;
        for (int u = 0; u < UNITS; u++) if (st.tex[u] == id) st.tex[u] = 0;
        for (int f = 0; f < nfbo; f++) {
            if (fbos[f].color == id) fbos[f].color = 0;
            if (fbos[f].depth == id) fbos[f].depth = 0;
        }
        dirty |= D_TARGET;
    }
}
static void d_BindTexture(GLenum target, GLuint id) { (void)target; st.tex[st.unit] = id; }
static void d_ActiveTexture(GLenum t) { st.unit = (int)(t - GL_TEXTURE0) & (UNITS - 1); }

static void d_TexParameteri(GLenum target, GLenum name, GLint v)
{
    Tex* t = bound();
    (void)target;
    switch (name) {
    case GL_TEXTURE_MIN_FILTER: t->min = (GLenum)v; break;
    case GL_TEXTURE_MAG_FILTER: t->mag = (GLenum)v; break;
    case GL_TEXTURE_WRAP_S: t->wrap_s = (GLenum)v; break;
    case GL_TEXTURE_WRAP_T: t->wrap_t = (GLenum)v; break;
    case GL_TEXTURE_MAX_LEVEL: if (t->max_level != v) { t->max_level = MAXI(v, 0); slot_drop(t); } break;
    case GL_TEXTURE_SWIZZLE_A: if (t->alpha_one != (v == GL_ONE)) { t->alpha_one = v == GL_ONE; slot_drop(t); } break;
    default: host_log("gl_drako: texture parameter 0x%X ignored\n", name);
    }
}

static int sampler_slot(const Tex* t)
{
    static unsigned keys[SAMPLER_SLOTS];
    static int n;
    const int mip = t->min == GL_LINEAR_MIPMAP_LINEAR;
    unsigned key = 1u << 31 | (t->min != GL_NEAREST) | (t->mag != GL_NEAREST) << 1 | mip << 2 |
                   (t->wrap_s == GL_REPEAT) << 3 | (t->wrap_t == GL_REPEAT) << 4 | (unsigned)t->aniso << 5;
    DkSampler s;
    for (int i = 0; i < n; i++) if (keys[i] == key) return i;
    if (n == SAMPLER_SLOTS) host_fatal("too many samplers");   /* 32 filter/wrap combinations x the 5 anisotropy settings */
    dkSamplerDefaults(&s);
    s.minFilter = t->min != GL_NEAREST ? DkFilter_Linear : DkFilter_Nearest;
    s.magFilter = t->mag != GL_NEAREST ? DkFilter_Linear : DkFilter_Nearest;
    s.mipFilter = mip ? DkMipFilter_Linear : DkMipFilter_None;
    s.wrapMode[0] = t->wrap_s == GL_REPEAT ? DkWrapMode_Repeat : DkWrapMode_ClampToEdge;
    s.wrapMode[1] = t->wrap_t == GL_REPEAT ? DkWrapMode_Repeat : DkWrapMode_ClampToEdge;
    s.maxAnisotropy = (float)t->aniso;
    dkSamplerDescriptorInitialize((DkSamplerDescriptor*)mem_cpu(sampler_set) + n, &s);
    keys[n] = key;
    return n++;
}

static DkResHandle texture_handle(Tex* t)
{
    if (!t->slot) {
        DkImageView v;
        dkImageViewDefaults(&v, &t->img);
        v.mipLevelCount = (uint8_t)MINI(t->levels, t->max_level + 1);
        if (t->alpha_one) v.swizzle[3] = DkImageSwizzle_One;
        if (!nfree_slots) { wait_all(); if (!nfree_slots) host_fatal("too many textures"); }
        t->slot = free_slots[--nfree_slots];
        dkImageDescriptorInitialize((DkImageDescriptor*)mem_cpu(image_set) + t->slot, &v, false, false);
    }
    return dkMakeTextureHandle((uint32_t)t->slot, (uint32_t)sampler_slot(t));
}

/* ---------------- framebuffers ---------------- */

static void d_GenFramebuffers(GLsizei n, GLuint* ids) { for (int i = 0; i < n; i++) { GLuint id; NEW(fbos, nfbo, id); ids[i] = id; } }
static void d_DeleteFramebuffers(GLsizei n, const GLuint* ids)
{
    for (int i = 0; i < n; i++) if (ids[i] && (int)ids[i] < nfbo) {
        fbos[ids[i]].used = 0;
        if (st.draw == ids[i]) { st.draw = 0; dirty |= D_TARGET; }
        if (st.read == ids[i]) st.read = 0;
    }
}
static void d_BindFramebuffer(GLenum target, GLuint id)
{
    if (target != GL_READ_FRAMEBUFFER && st.draw != id) { st.draw = id; dirty |= D_TARGET; }
    if (target != GL_DRAW_FRAMEBUFFER) st.read = id;
}
static void d_FramebufferTexture2D(GLenum target, GLenum att, GLenum textarget, GLuint tex, GLint level)
{
    Fbo* f = &fbos[target == GL_READ_FRAMEBUFFER ? st.read : st.draw];
    (void)textarget; (void)level;
    if (att == GL_DEPTH_ATTACHMENT) f->depth = tex; else f->color = tex;
    dirty |= D_TARGET;
}
static GLenum d_CheckFramebufferStatus(GLenum target)
{
    const Fbo* f = &fbos[target == GL_READ_FRAMEBUFFER ? st.read : st.draw];
    return attached(f->color)->levels || attached(f->depth)->levels ? GL_FRAMEBUFFER_COMPLETE : 0;
}

/* one axis of glBlitFramebuffer cut to both images; 0: nothing left */
static int blit_axis(int s0, int s1, int d0, int d1, int smax, int dmax, uint32_t out[4], int* flip)
{
    float a = (float)s0, b = (float)s1, c = (float)d0, d = (float)d1, k;
    *flip = 0;
    if (a > b) { float x = a; a = b; b = x; *flip ^= 1; }
    if (c > d) { float x = c; c = d; d = x; *flip ^= 1; }
    if (a == b || c == d) return 0;
    k = (b - a) / (d - c);
    if (*flip) {
        if (c < 0) { b += c * k; c = 0; }
        if (d > dmax) { a += (d - dmax) * k; d = (float)dmax; }
        if (a < 0) { d += a / k; a = 0; }
        if (b > smax) { c += (b - smax) / k; b = (float)smax; }
    } else {
        if (c < 0) { a -= c * k; c = 0; }
        if (d > dmax) { b -= (d - dmax) * k; d = (float)dmax; }
        if (a < 0) { c -= a / k; a = 0; }
        if (b > smax) { d -= (b - smax) / k; b = (float)smax; }
    }
    {
        int ia = (int)(a + 0.5f), ib = (int)(b + 0.5f), ic = (int)(c + 0.5f), id = (int)(d + 0.5f);
        if (ib <= ia || id <= ic) return 0;
        out[0] = (uint32_t)ia; out[1] = (uint32_t)(ib - ia); out[2] = (uint32_t)ic; out[3] = (uint32_t)(id - ic);
    }
    return 1;
}

static void d_BlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)
{   /* the scissor, which GL applies here too, is off in every call of gs_gl.c */
    for (int depth = 0; depth < 2; depth++) {
        const Fbo *rf = &fbos[st.read], *df = &fbos[st.draw];
        Tex *s = attached(depth ? rf->depth : rf->color), *d = attached(depth ? df->depth : df->color);
        uint32_t x[4], y[4], flags = filter == GL_LINEAR ? DkBlitFlag_FilterLinear : DkBlitFlag_FilterNearest;
        int fx, fy;
        if (!(mask & (depth ? GL_DEPTH_BUFFER_BIT : GL_COLOR_BUFFER_BIT)) || !s->levels || !d->levels) continue;
        if (!blit_axis(sx0, sx1, dx0, dx1, s->w, d->w, x, &fx) || !blit_axis(sy0, sy1, dy0, dy1, s->h, d->h, y, &fy)) continue;
        if (fx) flags |= DkBlitFlag_FlipX;
        if (fy) flags |= DkBlitFlag_FlipY;
        before_copy(s, d);
        {
            DkImageRect sr = { x[0], y[0], 0, x[1], y[1], 1 }, dr = { x[2], y[2], 0, x[3], y[3], 1 };
            blit(s, 0, &sr, d, 0, &dr, flags);
        }
    }
}

static void d_ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void* pixels)
{
    Tex* t = attached(fbos[st.read].color);
    const int bpp = pixel_bytes(t->fmt), half = t->fmt == DkImageFormat_RGBA16_Float;
    const int step = ALIGN(w * (type == GL_FLOAT ? 16 : 4), pack_align);
    int x0 = MAXI(x, 0), y0 = MAXI(y, 0), x1 = MINI(x + w, t->w), y1 = MINI(y + h, t->h);
    Mem m;
    uint8_t* line;
    if (format != GL_RGBA || (type != GL_FLOAT && type != GL_UNSIGNED_BYTE) || (!half && t->fmt != DkImageFormat_RGBA8_Unorm))
        host_fatal("glReadPixels: format 0x%X type 0x%X not supported", format, type);
    if (!t->levels || x1 <= x0 || y1 <= y0) return;
    m = mem_alloc((uint32_t)((x1 - x0) * (y1 - y0) * bpp));
    before_copy(t, NULL);
    {
        DkImageView v = view_of(t, 0);
        DkImageRect r = { (uint32_t)x0, (uint32_t)y0, 0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0), 1 };
        DkCopyBuf cb = { mem_gpu(m), (uint32_t)((x1 - x0) * bpp), 0 };
        dkCmdBufCopyImageToBuffer(cmd(), &v, &r, &cb, 0);
    }
    submit();
    wait_all();
    stat.reads++;
    if (!(line = malloc((size_t)((x1 - x0) * bpp)))) host_fatal("out of memory");
    for (int j = y0; j < y1; j++) {
        const uint8_t* in = memcpy(line, mem_cpu(m) + (size_t)(j - y0) * (size_t)((x1 - x0) * bpp), (size_t)((x1 - x0) * bpp));   /* single reads of uncached memory are slow */
        uint8_t* out = (uint8_t*)pixels + (size_t)(j - y) * (size_t)step + (size_t)(x0 - x) * (type == GL_FLOAT ? 16 : 4);
        if (!half && type == GL_UNSIGNED_BYTE) { memcpy(out, in, (size_t)(x1 - x0) * 4); continue; }
        for (int i = 0; i < (x1 - x0) * 4; i++) {
            float f;
            if (half) { __fp16 hf; memcpy(&hf, in + i * 2, 2); f = hf; } else f = in[i] / 255.0f;
            if (type == GL_FLOAT) memcpy(out + i * 4, &f, 4);
            else out[i] = f >= 1.0f ? 255 : f > 0.0f ? (uint8_t)(f * 255.0f + 0.5f) : 0;
        }
    }
    free(line);
    mem_free(m);
}

/* ---------------- buffers, vertex arrays ---------------- */

static void d_GenBuffers(GLsizei n, GLuint* ids) { for (int i = 0; i < n; i++) { GLuint id; NEW(bufs, nbuf, id); ids[i] = id; } }
static void d_GenVertexArrays(GLsizei n, GLuint* ids) { for (int i = 0; i < n; i++) { GLuint id; NEW(vaos, nvao, id); ids[i] = id; } }
static void d_BindVertexArray(GLuint id) { if (st.vao != id) { st.vao = id; dirty |= D_VERTEX; } }

static GLuint* buffer_binding(GLenum target)
{
    return target == GL_ELEMENT_ARRAY_BUFFER ? &vaos[st.vao].ebo : &st.vbo;
}
static void d_BindBuffer(GLenum target, GLuint id)
{
    *buffer_binding(target) = id;
    if (target == GL_ELEMENT_ARRAY_BUFFER) dirty |= D_VERTEX;
}
static void d_BufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage)
{
    Buf* b = &bufs[*buffer_binding(target)];
    (void)usage;
    retire(b->mem, 0);   /* draws recorded so far keep the old contents */
    b->mem = mem_alloc((uint32_t)size);
    b->size = (uint32_t)size;
    if (data) memcpy(mem_cpu(b->mem), data, (size_t)size);
    dirty |= D_VERTEX;
}
static void d_BufferSubData(GLenum target, GLintptr at, GLsizeiptr size, const void* data)
{
    Buf* b = &bufs[*buffer_binding(target)];
    if (at < 0 || size < 0 || (size_t)at + (size_t)size > b->size) host_fatal("glBufferSubData: %ld + %ld of %u bytes", (long)at, (long)size, b->size);
    memcpy(mem_cpu(b->mem) + at, data, (size_t)size);
}

static void attrib(GLuint i, GLint n, GLenum type, DkVtxAttribType t, GLsizei stride, const void* at)
{
    static const DkVtxAttribSize sizes[3][4] = {
        { DkVtxAttribSize_1x8, DkVtxAttribSize_2x8, DkVtxAttribSize_3x8, DkVtxAttribSize_4x8 },
        { DkVtxAttribSize_1x16, DkVtxAttribSize_2x16, DkVtxAttribSize_3x16, DkVtxAttribSize_4x16 },
        { DkVtxAttribSize_1x32, DkVtxAttribSize_2x32, DkVtxAttribSize_3x32, DkVtxAttribSize_4x32 } };
    Vao* v = &vaos[st.vao];
    if (i >= 16 || n < 1 || n > 4 || (v->stride && (v->stride != stride || v->vbo != st.vbo))) host_fatal("vertex attribute %u: one buffer and stride per vertex array", i);
    v->vbo = st.vbo; v->stride = stride;
    v->attr[i].a = (DkVtxAttribState){ .bufferId = 0, .offset = (uint32_t)(uintptr_t)at, .type = t,
                                       .size = sizes[type == GL_FLOAT ? 2 : type == GL_UNSIGNED_SHORT ? 1 : 0][n - 1] };
    dirty |= D_VERTEX;
}
static void d_VertexAttribPointer(GLuint i, GLint n, GLenum type, GLboolean norm, GLsizei stride, const void* at)
{
    attrib(i, n, type, type == GL_FLOAT ? DkVtxAttribType_Float : norm ? DkVtxAttribType_Unorm : DkVtxAttribType_Uscaled, stride, at);
}
static void d_VertexAttribIPointer(GLuint i, GLint n, GLenum type, GLsizei stride, const void* at) { attrib(i, n, type, DkVtxAttribType_Uint, stride, at); }
static void d_EnableVertexAttribArray(GLuint i) { if (i < 16) { vaos[st.vao].attr[i].on = 1; dirty |= D_VERTEX; } }

/* ---------------- programs ---------------- */

static DkMemBlock code;

static uint64_t fnv1a(uint64_t h, const char* s) { do { h = (h ^ (uint8_t)*s) * 0x100000001b3ull; } while (*s++); return h; }

static GLuint d_CreateShader(GLenum type) { GLuint id; (void)type; NEW(shaders, nshader, id); return id; }
static void d_DeleteShader(GLuint id) { free(shaders[id].text); shaders[id].used = 0; }
static void d_ShaderSource(GLuint id, GLsizei n, const GLchar* const* text, const GLint* len)
{
    if (n != 1 || len) host_fatal("glShaderSource: one text, 0-terminated");
    shaders[id].text = strdup(text[0]);   /* hashed with its partner at link time */
    if (!shaders[id].text) host_fatal("out of memory");
}
static void d_CompileShader(GLuint id) { (void)id; }
static void d_GetShaderiv(GLuint id, GLenum name, GLint* v) { (void)id; (void)name; *v = GL_TRUE; }
static void d_GetShaderInfoLog(GLuint id, GLsizei cap, GLsizei* n, GLchar* log) { (void)id; if (n) *n = 0; if (cap > 0) log[0] = 0; }
static GLuint d_CreateProgram(void) { GLuint id; NEW(progs, nprog, id); return id; }
static void d_AttachShader(GLuint p, GLuint s) { Prog* g = &progs[p]; g->shader[g->shader[0] != 0] = s; }   /* gs_gl.c: vertex, then fragment */

static void d_LinkProgram(GLuint id)
{
    Prog* g = &progs[id];
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 2; i++) h = fnv1a(h, shaders[g->shader[i]].text);
    for (int i = 0; i < drako_program_count; i++) if (drako_programs[i].hash == h) g->p = &drako_programs[i];
    if (!g->p) { host_log("gl_drako: no compiled program for %016llx (pc/tools/dump_shaders.c)\n", (unsigned long long)h); return; }
    for (int i = 0; i < 2; i++) {
        DkShaderMaker mk;
        dkShaderMakerDefaults(&mk, code, g->p->stage[i].at);
        dkShaderInitialize(&g->sh[i], &mk);
        if (!dkShaderIsValid(&g->sh[i])) host_fatal("shader %s not valid", g->p->name);
    }
    if (g->p->block && !(g->block = calloc(1, (size_t)g->p->block))) host_fatal("out of memory");
}
static void d_GetProgramiv(GLuint id, GLenum name, GLint* v) { (void)name; *v = progs[id].p != NULL; }
static void d_GetProgramInfoLog(GLuint id, GLsizei cap, GLsizei* n, GLchar* log)
{
    (void)id;
    if (n) *n = 0;
    if (cap > 0) strlcpy(log, "not among the programs compiled at build time", (size_t)cap);
}
static void d_UseProgram(GLuint id) { if (st.prog != id) { st.prog = id; dirty |= D_PROGRAM; } }

static GLint d_GetUniformLocation(GLuint id, const GLchar* name)
{
    const DrakoProgram* p = progs[id].p;
    for (int i = 0; p && i < p->uniforms; i++) if (!strcmp(drako_uniforms[p->uniform + i].name, name)) return i;
    return -1;
}
static void set_uniform(GLint loc, const void* v, int bytes)
{
    Prog* g = &progs[st.prog];
    const DrakoUniform* u;
    if (loc < 0 || !g->p || loc >= g->p->uniforms) return;
    u = &drako_uniforms[g->p->uniform + loc];
    if (u->kind == DRAKO_SAMPLER) { g->unit[u->at] = *(const int*)v & (UNITS - 1); return; }
    if (bytes > u->count * 16) bytes = u->count * 16;
    if (!memcmp(g->block + u->at, v, (size_t)bytes)) return;
    memcpy(g->block + u->at, v, (size_t)bytes);
    g->at = 0;
}
static void d_Uniform1i(GLint l, GLint a) { set_uniform(l, &a, 4); }
static void d_Uniform1f(GLint l, GLfloat a) { set_uniform(l, &a, 4); }
static void d_Uniform2f(GLint l, GLfloat a, GLfloat b) { set_uniform(l, (float[2]){ a, b }, 8); }
static void d_Uniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d) { set_uniform(l, (float[4]){ a, b, c, d }, 16); }
static void d_Uniform4i(GLint l, GLint a, GLint b, GLint c, GLint d) { set_uniform(l, (int[4]){ a, b, c, d }, 16); }

/* the blocks have fixed bindings (dksh_shaders.py BLOCKS), the ones gs_gl.c gives them */

/* ---------------- state ---------------- */

static void enable(GLenum cap, int on)
{
    int* f;
    unsigned d;
    switch (cap) {
    case GL_SCISSOR_TEST: f = &st.scissor; d = D_SCISSOR; break;
    case GL_BLEND: f = &st.blend; d = D_BLEND; break;
    case GL_DEPTH_TEST: f = &st.depth_test; d = D_DEPTH; break;
    case GL_DEPTH_CLAMP: f = &st.depth_clamp; d = D_RASTER; break;
    case GL_CLIP_DISTANCE0: case GL_CLIP_DISTANCE1: f = &st.clip[cap - GL_CLIP_DISTANCE0]; d = D_CLIP; break;
    default: return;   /* GL_CULL_FACE, only ever off */
    }
    if (*f != on) { *f = on; dirty |= d; }
}
static void d_Enable(GLenum cap) { enable(cap, 1); }
static void d_Disable(GLenum cap) { enable(cap, 0); }

static void set_box(int* box, const int v[4], unsigned d) { if (memcmp(box, v, 4 * sizeof *v)) { memcpy(box, v, 4 * sizeof *v); dirty |= d; } }
static void d_Viewport(GLint x, GLint y, GLsizei w, GLsizei h) { set_box(st.vp, (int[4]){ x, y, w, h }, D_VIEWPORT); }
static void d_Scissor(GLint x, GLint y, GLsizei w, GLsizei h) { set_box(st.sc, (int[4]){ x, y, w, h }, D_SCISSOR); }
static void d_ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { clear_color[0] = r; clear_color[1] = g; clear_color[2] = b; clear_color[3] = a; }
static void d_ClearDepth(GLdouble d) { clear_depth = (float)d; }
static void d_DepthFunc(GLenum f) { st.depth_func = (DkCompareOp)(f - GL_NEVER + DkCompareOp_Never); dirty |= D_DEPTH; }   /* the same order */
static void d_DepthMask(GLboolean on) { st.depth_mask = on != 0; dirty |= D_DEPTH; }
static void d_ColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a)
{
    st.color_mask = (r ? DkColorMask_R : 0u) | (g ? DkColorMask_G : 0u) | (b ? DkColorMask_B : 0u) | (a ? DkColorMask_A : 0u);
    dirty |= D_BLEND;
}

static DkBlendFactor factor(GLenum f)
{
    switch (f) {
    case GL_ZERO: return DkBlendFactor_Zero;
    case GL_ONE: return DkBlendFactor_One;
    case GL_SRC_COLOR: return DkBlendFactor_SrcColor;
    case GL_SRC_ALPHA: return DkBlendFactor_SrcAlpha;
    case GL_ONE_MINUS_SRC_ALPHA: return DkBlendFactor_InvSrcAlpha;
    case GL_DST_COLOR: return DkBlendFactor_DstColor;
    case GL_DST_ALPHA: return DkBlendFactor_DstAlpha;
    case GL_ONE_MINUS_DST_ALPHA: return DkBlendFactor_InvDstAlpha;
    case GL_CONSTANT_COLOR: return DkBlendFactor_ConstColor;
    case GL_ONE_MINUS_CONSTANT_COLOR: return DkBlendFactor_InvConstColor;
    case GL_CONSTANT_ALPHA: return DkBlendFactor_ConstAlpha;
    }
    host_fatal("blend factor 0x%X not supported", f);   /* SRC1: no program here has a second output */
}
static DkBlendOp blend_op(GLenum e)
{
    return e == GL_FUNC_SUBTRACT ? DkBlendOp_Sub : e == GL_FUNC_REVERSE_SUBTRACT ? DkBlendOp_RevSub :
           e == GL_MIN ? DkBlendOp_Min : e == GL_MAX ? DkBlendOp_Max : DkBlendOp_Add;
}
static void d_BlendFuncSeparate(GLenum s, GLenum d, GLenum sa, GLenum da) { dkBlendStateSetFactors(&st.bs, factor(s), factor(d), factor(sa), factor(da)); dirty |= D_BLEND; }
static void d_BlendEquationSeparate(GLenum c, GLenum a) { dkBlendStateSetOps(&st.bs, blend_op(c), blend_op(a)); dirty |= D_BLEND; }
static void d_BlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a)
{
    st.blend_color[0] = r; st.blend_color[1] = g; st.blend_color[2] = b; st.blend_color[3] = a;
    dirty |= D_BLEND;
}
static void d_PixelStorei(GLenum name, GLint v)
{
    if (name == GL_UNPACK_ALIGNMENT) unpack_align = v;
    else if (name == GL_UNPACK_ROW_LENGTH) unpack_row = v;
    else if (name == GL_PACK_ALIGNMENT) pack_align = v;
}

void gl_drako_save(void) { saved = st; }
void gl_drako_restore(void) { st = saved; dirty = D_ALL; }

/* ---------------- drawing ---------------- */

static void target_flush(void)   /* the framebuffer and what depends on it; clears need no more */
{
    Tex *c = attached(fbos[st.draw].color), *d = attached(fbos[st.draw].depth);
    if ((c->levels && (c->read == epoch || c->copied == epoch)) || (d->levels && (d->read == epoch || d->copied == epoch))) barrier();
    if (dirty & D_TARGET) {
        DkImageView cv, dv;
        const DkImageView* colors[1] = { &cv };
        if (c->levels) cv = view_of(c, 0);
        if (d->levels) dv = view_of(d, 0);
        dkCmdBufBindRenderTargets(cmd(), colors, c->levels ? 1 : 0, d->levels ? &dv : NULL);
        if (new_depth && d->levels) { dkCmdBufBarrier(cmd(), DkBarrier_Primitives, DkInvalidateFlags_Zcull); new_depth = 0; }
        dirty |= D_SCISSOR;
    }
    if (dirty & D_SCISSOR) {
        const Tex* t = c->levels ? c : d;
        int x0 = 0, y0 = 0, x1 = t->w, y1 = t->h;
        if (st.scissor) {
            x0 = MAXI(st.sc[0], 0); y0 = MAXI(st.sc[1], 0);
            x1 = MAXI(x0, MINI(st.sc[0] + st.sc[2], x1)); y1 = MAXI(y0, MINI(st.sc[1] + st.sc[3], y1));
        }
        DkScissor s = { (uint32_t)x0, (uint32_t)y0, (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) };
        dkCmdBufSetScissors(cmd(), 0, &s, 1);
    }
    dirty &= ~(unsigned)(D_TARGET | D_SCISSOR);
    c->wrote = d->wrote = epoch;
}

static void d_Clear(GLbitfield mask)
{
    const Fbo* f = &fbos[st.draw];
    if (!attached(f->color)->levels) mask &= ~(GLbitfield)GL_COLOR_BUFFER_BIT;
    if (!attached(f->depth)->levels || !st.depth_mask) mask &= ~(GLbitfield)GL_DEPTH_BUFFER_BIT;
    if (!mask) return;
    target_flush();
    if (mask & GL_COLOR_BUFFER_BIT) dkCmdBufClearColor(cmd(), 0, st.color_mask, clear_color);
    if (mask & GL_DEPTH_BUFFER_BIT) dkCmdBufClearDepthStencil(cmd(), true, clear_depth, 0, 0);
}

static void vertex_flush(void)
{
    const Vao* v = &vaos[st.vao];
    const Buf *vb = &bufs[v->vbo], *ib = &bufs[v->ebo];
    DkVtxAttribState a[16];
    DkVtxBufferState b = { (uint32_t)v->stride, 0 };
    int n = 0;
    for (int i = 0; i < 16; i++) {
        a[i] = v->attr[i].a;
        if (v->attr[i].on) n = i + 1;
        else a[i] = (DkVtxAttribState){ .isFixed = 1, .size = DkVtxAttribSize_1x32, .type = DkVtxAttribType_Float };
    }
    dkCmdBufBindVtxAttribState(cmd(), a, (uint32_t)n);
    if (n && vb->size) {
        dkCmdBufBindVtxBufferState(cmd(), &b, 1);
        dkCmdBufBindVtxBuffer(cmd(), 0, mem_gpu(vb->mem), vb->size);
    }
    if (ib->size) dkCmdBufBindIdxBuffer(cmd(), DkIdxFormat_Uint16, mem_gpu(ib->mem));
}

static int draw_flush(void)   /* everything the next draw depends on; 0: it can draw nothing */
{
    Prog* g = &progs[st.prog];
    Tex* used[DK_NUM_TEXTURE_BINDINGS];
    DkResHandle h[DK_NUM_TEXTURE_BINDINGS];
    int wait = 0;
    DkCmdBuf cb;
    if (!g->p || !(attached(fbos[st.draw].color)->levels || attached(fbos[st.draw].depth)->levels)) return 0;
    for (int i = 0; i < g->p->samplers; i++) {
        used[i] = &texs[st.tex[g->unit[i]]];
        if (!used[i]->levels) used[i] = &texs[0];   /* black, as an incomplete texture */
        h[i] = texture_handle(used[i]);
        wait |= used[i]->wrote == epoch;
    }
    if (wait) barrier();
    target_flush();
    for (int i = 0; i < g->p->samplers; i++) used[i]->read = epoch;

    cb = cmd();
    if (dirty & D_SETS) {
        DkMultisampleState ms;
        dkMultisampleStateDefaults(&ms);
        dkCmdBufBindMultisampleState(cb, &ms);
        dkCmdBufBindImageDescriptorSet(cb, mem_gpu(image_set), IMAGE_SLOTS);
        dkCmdBufBindSamplerDescriptorSet(cb, mem_gpu(sampler_set), SAMPLER_SLOTS);
    }
    if (dirty & D_VIEWPORT) {
        DkViewport v = { (float)st.vp[0], (float)st.vp[1], (float)st.vp[2], (float)st.vp[3], 0.0f, 1.0f };
        dkCmdBufSetViewports(cb, 0, &v, 1);
    }
    if (dirty & D_BLEND) {
        DkColorState c;
        DkColorWriteState w;
        dkColorStateDefaults(&c); dkColorStateSetBlendEnable(&c, 0, st.blend != 0);
        dkColorWriteStateDefaults(&w); dkColorWriteStateSetMask(&w, 0, st.color_mask);
        dkCmdBufBindColorState(cb, &c);
        dkCmdBufBindColorWriteState(cb, &w);
        dkCmdBufBindBlendState(cb, 0, &st.bs);
        dkCmdBufSetBlendConst(cb, st.blend_color[0], st.blend_color[1], st.blend_color[2], st.blend_color[3]);
    }
    if (dirty & D_DEPTH) {
        DkDepthStencilState d;
        dkDepthStencilStateDefaults(&d);
        d.depthTestEnable = st.depth_test != 0;
        d.depthWriteEnable = st.depth_test && st.depth_mask;
        d.depthCompareOp = st.depth_func;
        dkCmdBufBindDepthStencilState(cb, &d);
    }
    if (dirty & D_RASTER) {
        DkRasterizerState r;
        dkRasterizerStateDefaults(&r);
        r.cullMode = DkFace_None;
        r.depthClampEnable = st.depth_clamp != 0;
        dkCmdBufBindRasterizerState(cb, &r);
    }
    if (dirty & D_CLIP) {   /* drako3d leaves all clip distances on and has no call for it; ones a shader does
                               not write must be off. The 3D class' SetUserClipEnable (0x1510), an inline method */
        uint32_t word = 4u << 29 | (uint32_t)(st.clip[0] | st.clip[1] << 1) << 16 | 0x1510 / 4;
        dkCmdBufReplayCmds(cb, &word, 1);
    }
    if (dirty & D_PROGRAM) {
        const DkShader* sh[2] = { &g->sh[0], &g->sh[1] };
        dkCmdBufBindShaders(cb, DkStageFlag_GraphicsMask, sh, 2);
    }
    if (g->p->block && (dirty & D_PROGRAM || !g->at || g->at_serial != serial)) {
        const uint32_t size = ALIGN((uint32_t)g->p->block, DK_UNIFORM_BUF_ALIGNMENT);
        if (!g->at || g->at_serial != serial) {   /* its scratch memory lasts for this submission */
            memcpy(scratch(size, &g->at), g->block, (size_t)g->p->block);
            g->at_serial = serial;
        }
        dkCmdBufBindUniformBuffer(cb, DkStage_Vertex, 2, g->at, size);
        dkCmdBufBindUniformBuffer(cb, DkStage_Fragment, 2, g->at, size);
    }
    if (g->p->samplers && memcmp(h, bound_tex, (size_t)g->p->samplers * sizeof *h)) {
        memcpy(bound_tex, h, (size_t)g->p->samplers * sizeof *h);
        dkCmdBufBindTextures(cb, DkStage_Vertex, 0, h, (uint32_t)g->p->samplers);   /* (aa.c: SMAA's blend back) */
        dkCmdBufBindTextures(cb, DkStage_Fragment, 0, h, (uint32_t)g->p->samplers);
    }
    if (dirty & D_VERTEX) vertex_flush();
    dirty = 0;
    stat.draws++;
    return 1;
}

static void d_DrawArrays(GLenum mode, GLint first, GLsizei count)   /* the modes have GL's numbers */
{
    if (count > 0 && draw_flush()) dkCmdBufDraw(cmd(), (DkPrimitive)mode, (uint32_t)count, 1, (uint32_t)first, 0);
}
void gl_drako_elements(GLenum mode, GLsizei count, GLenum type, const void* at, GLint base)
{
    if (type != GL_UNSIGNED_SHORT) host_fatal("index type 0x%X not supported", type);
    if (count > 0 && draw_flush()) dkCmdBufDrawIndexed(cmd(), (DkPrimitive)mode, (uint32_t)count, 1, (uint32_t)((uintptr_t)at / 2), base, 0);
}

/* ---------------- queries, synchronisation ---------------- */

static void d_GetIntegerv(GLenum name, GLint* v)
{
    switch (name) {
    case GL_MAJOR_VERSION: case GL_MINOR_VERSION: *v = 3; break;
    case GL_MAX_TEXTURE_SIZE: *v = 16384; break;
    /* (gpu_probe.c puts back what it changes) */
    case 0x8CA6 /* GL_DRAW_FRAMEBUFFER_BINDING */: *v = (GLint)st.draw; break;
    case 0x8CAA /* GL_READ_FRAMEBUFFER_BINDING */: *v = (GLint)st.read; break;
    case 0x8B8D /* GL_CURRENT_PROGRAM */: *v = (GLint)st.prog; break;
    case 0x85B5 /* GL_VERTEX_ARRAY_BINDING */: *v = (GLint)st.vao; break;
    case 0x84E0 /* GL_ACTIVE_TEXTURE */: *v = (GLint)(GL_TEXTURE0 + st.unit); break;
    case 0x8069 /* GL_TEXTURE_BINDING_2D */: *v = (GLint)st.tex[st.unit]; break;
    case 0x0BA2 /* GL_VIEWPORT */: memcpy(v, st.vp, sizeof st.vp); break;
    case 0x0C23 /* GL_COLOR_WRITEMASK */:
        v[0] = !!(st.color_mask & DkColorMask_R); v[1] = !!(st.color_mask & DkColorMask_G);
        v[2] = !!(st.color_mask & DkColorMask_B); v[3] = !!(st.color_mask & DkColorMask_A);
        break;
    case GL_BLEND: *v = st.blend; break;
    case GL_SCISSOR_TEST: *v = st.scissor; break;
    case GL_DEPTH_TEST: *v = st.depth_test; break;
    default: *v = 0;
    }
}
static GLenum d_GetError(void) { return 0; }   /* errors end in host_fatal */
static const GLubyte* d_GetString(GLenum name)
{
    return (const GLubyte*)(name == GL_VERSION ? "3.3 (drako3d)" : name == GL_RENDERER ? "Nintendo Switch 2" : name == GL_VENDOR ? "drako3d" : "");
}
static void d_Finish(void) { submit(); wait_all(); }

static GLsync d_FenceSync(GLenum c, GLbitfield f) { (void)c; (void)f; return (GLsync)(uintptr_t)submit(); }   /* a sync is a serial number */
static GLenum d_ClientWaitSync(GLsync sync, GLbitfield f, GLuint64 timeout)
{
    const uint64_t want = (uint64_t)(uintptr_t)sync;
    (void)f;
    for (int i = 1; i < SUBS && done < want; i++) {
        Sub* s = &subs[(cur + i) % SUBS];
        if (s->busy && s->serial == want) sub_wait(s, (int64_t)MINI(timeout, (GLuint64)10000000000));
    }
    return done >= want ? GL_CONDITION_SATISFIED : GL_TIMEOUT_EXPIRED;
}
static void d_DeleteSync(GLsync s) { (void)s; }

static void* proc(const char* name)   /* NULL for what is not here (the GPU timer queries) */
{
#define F(X) if (!strcmp(name, "gl" #X)) { PFN_gl##X f = d_##X; return (void*)f; }
    F(GenTextures) F(DeleteTextures) F(BindTexture) F(TexImage2D) F(TexSubImage2D) F(TexParameteri)
    F(ActiveTexture) F(PixelStorei)
    F(GenFramebuffers) F(DeleteFramebuffers) F(BindFramebuffer) F(FramebufferTexture2D) F(CheckFramebufferStatus) F(BlitFramebuffer)
    F(ReadPixels)
    F(Viewport) F(Scissor) F(Enable) F(Disable) F(Clear) F(ClearColor) F(ClearDepth) F(DepthFunc) F(DepthMask) F(ColorMask)
    F(BlendFuncSeparate) F(BlendEquationSeparate) F(BlendColor)
    F(CreateShader) F(ShaderSource) F(CompileShader) F(GetShaderiv) F(GetShaderInfoLog) F(DeleteShader)
    F(CreateProgram) F(AttachShader) F(LinkProgram) F(GetProgramiv) F(GetProgramInfoLog) F(UseProgram)
    F(GetUniformLocation) F(Uniform1i) F(Uniform1f) F(Uniform2f) F(Uniform4f) F(Uniform4i)
   
    F(GenVertexArrays) F(BindVertexArray) F(GenBuffers) F(BindBuffer) F(BufferData) F(BufferSubData)
    F(EnableVertexAttribArray) F(VertexAttribPointer) F(VertexAttribIPointer) F(DrawArrays)
    F(GetIntegerv) F(GetError) F(GetString) F(Finish) F(FenceSync) F(ClientWaitSync) F(DeleteSync)
#undef F
    if (!strcmp(name, "glCompressedTexImage2D")) return (void*)d_CompressedTexImage2D;   /* (hdpack.c) */
    return NULL;
}

/* ---------------- the device ---------------- */

static void device_debug(void* user, const char* context, DkResult r, const char* message)
{
    (void)user;
    host_log("drako3d: %s: %s (%d)\n", context, message, (int)r);
    if (r == DkResult_Success) return;   /* a warning */
    if (r == DkResult_OutOfMemory) return;   /* no object then: mem_alloc retries */
    host_fatal("drako3d: %s: %s (%d)", context, message, (int)r);
}

static void device_create(void)
{
    DkDeviceMaker dm;
    DkQueueMaker qm;
    static const uint32_t black = 0xFF000000u;
    if (dev) return;
    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = device_debug;
    /* GL's clip space, with y = -1 at image row 0 */
    dm.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginUpperLeft | DkDeviceFlags_YAxisPointsDown;
    dev = dkDeviceCreate(&dm);
    if (!dev) host_fatal("drako3d: no device");
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics;
    queue = dkQueueCreate(&qm);
    if (!queue) host_fatal("drako3d: no queue");

    code = block_create(drako_shader_data_size + DK_SHADER_CODE_UNUSABLE_SIZE, DkMemBlockFlags_Code);
    if (!code) host_fatal("drako3d: no shader memory");
    memcpy(dkMemBlockGetCpuAddr(code), drako_shader_data, drako_shader_data_size);

    image_set = mem_alloc(IMAGE_SLOTS * sizeof(DkImageDescriptor));
    sampler_set = mem_alloc(SAMPLER_SLOTS * sizeof(DkSamplerDescriptor));
    for (int i = IMAGE_SLOTS - 1; i > 0; i--) free_slots[nfree_slots++] = i;   /* 0: "no slot" */
    for (int i = 0; i < SUBS; i++) {
        DkCmdBufMaker cm;
        dkCmdBufMakerDefaults(&cm, dev);
        cm.cbAddMem = add_commands;
        subs[i].cb = dkCmdBufCreate(&cm);
        if (!subs[i].cb) host_fatal("drako3d: no command buffer");
    }
    sub_begin();

    texs = grow(texs, 0, &ntex, sizeof *texs);
    fbos = grow(fbos, 0, &nfbo, sizeof *fbos);
    bufs = grow(bufs, 0, &nbuf, sizeof *bufs);
    vaos = grow(vaos, 0, &nvao, sizeof *vaos);
    shaders = grow(shaders, 0, &nshader, sizeof *shaders);
    progs = grow(progs, 0, &nprog, sizeof *progs);

    st.color_mask = DkColorMask_RGBA; st.depth_mask = 1; st.depth_func = DkCompareOp_Less;
    dkBlendStateDefaults(&st.bs);
    dkBlendStateSetFactors(&st.bs, DkBlendFactor_One, DkBlendFactor_Zero, DkBlendFactor_One, DkBlendFactor_Zero);
    texs[0].min = texs[0].mag = GL_NEAREST; texs[0].aniso = 1;
    image_create(&texs[0], DkImageFormat_RGBA8_Unorm, 1, 1, 1);
    upload(&texs[0], 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &black);
}

/* ---------------- the window ---------------- */

#define FRAMES 3
static DkSwapchain swapchain;
static DkImage frames[FRAMES];
static DkMemBlock frame_mem[FRAMES];
static int win_w, win_h;
static NWindow* window;
static int refresh = 60;   /* the display's rate now, Hz: 120 at most on the console's own screen, 60 on a TV */
static GLuint window_tex;   /* framebuffer 0 */

static void window_destroy(void)
{
    if (!swapchain) return;
    submit();
    dkQueueWaitIdle(queue);
    wait_all();
    dkSwapchainDestroy(swapchain);
    swapchain = NULL;
    for (int i = 0; i < FRAMES; i++) dkMemBlockDestroy(frame_mem[i]);
}

static int window_create(NWindow* win)
{
    u32 w, h;
    DkImageLayoutMaker mk;
    DkImageLayout lay;
    DkSwapchainMaker sm;
    const DkImage* list[FRAMES];
    window_destroy();
    if (R_FAILED(nwindowGetDimensions(win, &w, &h)) || !w || !h) return 0;
    win_w = (int)w; win_h = (int)h;
    dkImageLayoutMakerDefaults(&mk, dev);
    mk.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
    mk.format = DkImageFormat_RGBA8_Unorm;
    mk.dimensions[0] = w; mk.dimensions[1] = h;
    dkImageLayoutInitialize(&lay, &mk);
    for (int i = 0; i < FRAMES; i++) {
        frame_mem[i] = block_create((uint32_t)dkImageLayoutGetSize(&lay), DkMemBlockFlags_Image);
        if (!frame_mem[i]) host_fatal("no memory for the display");
        dkImageInitialize(&frames[i], &lay, frame_mem[i], 0);
        list[i] = &frames[i];
    }
    dkSwapchainMakerDefaults(&sm, dev, win, list, FRAMES);
    swapchain = dkSwapchainCreate(&sm);
    if (!swapchain) return 0;
    /* every refresh, and 120 Hz where the system and the screen allow it. Not dkSwapchainSetSwapInterval:
       that counts in 1/60 s and takes the 120 Hz request back */
    window = win;
    if (R_FAILED(nwindowSetFrameRates(win, 0, 0, true))) host_log("gl_drako: no 120 Hz request\n");
    if (!window_tex) d_GenTextures(1, &window_tex);
    image_drop(&texs[window_tex]);
    image_create(&texs[window_tex], DkImageFormat_RGBA8_Unorm, win_w, win_h, 1);
    fbos[0].color = window_tex;
    host_log("gl_drako: window %dx%d\n", win_w, win_h);
    return 1;
}

static void stat_log(void)
{
    enum { N = 120 };
    static int on = -1, n;
    static uint64_t from;
    if (on < 0) on = getenv("RECVX_GPU_TIME") && atoi(getenv("RECVX_GPU_TIME"));
    if (!on) return;
    if (!from) { memset(&stat, 0, sizeof stat); from = SDL_GetTicksNS(); return; }
    if (++n < N) return;
    host_log("gl_drako: %.1f images/s; per image %.1f draws, %.1f barriers, %.1f submits, %.0f KB textures, GPU waited for %.2f ms; "
             "in all %d blocks made, %.1f ms for blocks, %d readbacks\n", N * 1e9 / (double)(SDL_GetTicksNS() - from),
             (double)stat.draws / N, (double)stat.barriers / N, (double)stat.submits / N, (double)stat.upload / N / 1024, (double)stat.wait_ns / 1e6 / N,
             stat.blocks, (double)stat.block_ns / 1e6, stat.reads);
    memset(&stat, 0, sizeof stat);
    n = 0; from = SDL_GetTicksNS();
}

int gl_drako_refresh(void) { return refresh; }

/* the rate changes with docking, and some images after the request */
static void refresh_poll(void)
{
    u16 num, den;
    if (R_FAILED(nwindowGetPresentInterval(window, &num, &den)) || !num || den / num == refresh) return;
    refresh = den / num;
    host_log("gl_drako: display at %d Hz\n", refresh);
}

static void window_swap(void)
{
    Tex* t = &texs[window_tex];
    DkFence off;   /* the image has left the screen */
    int i;
    submit();
    dkSwapchainAcquireImage(swapchain, &i, &off);
    if (i < 0) host_fatal("drako3d: no display image");
    /* this thread waits, not only the GPU: render.c times its images by how long the swap takes, and
       takes a GPU that waits for the screen for one that is too slow. Bounded: the GPU waits as well */
    dkFenceWait(&off, 100000000);
    dkQueueWaitFence(queue, &off);
    before_copy(t, NULL);
    {
        DkImageView s = view_of(t, 0), d;
        DkImageRect r = { 0, 0, 0, (uint32_t)win_w, (uint32_t)win_h, 1 };
        dkImageViewDefaults(&d, &frames[i]);
        dkCmdBufBlitImage(cmd(), &s, &r, &d, &r, DkBlitFlag_FlipY, 0);
    }
    submit();
    dkQueuePresentImage(queue, swapchain, i);
    refresh_poll();
    stat_log();
}

/* ---------------- EGL, as far as SDL2 calls it ---------------- */

static EGLint egl_error = EGL_SUCCESS;
static int egl_objects[4];   /* their addresses are the handles */
#define DISPLAY ((EGLDisplay)&egl_objects[0])
#define CONFIG ((EGLConfig)&egl_objects[1])
#define CONTEXT ((EGLContext)&egl_objects[2])
#define SURFACE ((EGLSurface)&egl_objects[3])

static EGLBoolean result(int ok, EGLint error) { egl_error = ok ? EGL_SUCCESS : error; return ok ? EGL_TRUE : EGL_FALSE; }

EGLint eglGetError(void) { EGLint e = egl_error; egl_error = EGL_SUCCESS; return e; }
EGLDisplay eglGetDisplay(EGLNativeDisplayType d) { (void)d; return DISPLAY; }
EGLDisplay eglGetPlatformDisplay(EGLenum p, void* d, const EGLAttrib* a) { (void)p; (void)d; (void)a; return DISPLAY; }
EGLBoolean eglInitialize(EGLDisplay d, EGLint* major, EGLint* minor)
{
    (void)d;
    if (major) *major = 1;
    if (minor) *minor = 5;
    return result(1, 0);
}
static void device_destroy(void)   /* all GPU memory back: hbmenu goes on in this process */
{
    if (!dev) return;
    window_destroy();
    submit();
    dkQueueWaitIdle(queue);
    for (int i = 0; i < SUBS; i++) dkCmdBufDestroy(subs[i].cb);
    for (int p = 0; p < MAX_POOLS; p++) if (pools[p].mb) block_drop(&pools[p]);
    dkMemBlockDestroy(code);
    dkQueueDestroy(queue);
    dkDeviceDestroy(dev);
    dev = NULL;
    host_log("gl_drako: closed\n");
}
EGLBoolean eglTerminate(EGLDisplay d) { (void)d; device_destroy(); return result(1, 0); }
const char* eglQueryString(EGLDisplay d, EGLint name)
{
    (void)d;
    return name == EGL_VERSION ? "1.5 drako3d" : name == EGL_EXTENSIONS ? "EGL_KHR_create_context" : name == EGL_VENDOR ? "drako3d" :
           name == EGL_CLIENT_APIS ? "OpenGL" : NULL;
}
EGLBoolean eglBindAPI(EGLenum api) { return result(api == EGL_OPENGL_API, EGL_BAD_PARAMETER); }
EGLenum eglQueryAPI(void) { return EGL_OPENGL_API; }
EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint* attribs, EGLConfig* configs, EGLint size, EGLint* n)
{
    (void)d; (void)attribs;
    if (configs && size > 0) configs[0] = CONFIG;
    *n = 1;
    return result(1, 0);
}
EGLBoolean eglGetConfigAttrib(EGLDisplay d, EGLConfig c, EGLint name, EGLint* v)
{
    (void)d; (void)c;
    switch (name) {
    case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE: case EGL_ALPHA_SIZE: *v = 8; break;
    case EGL_BUFFER_SIZE: *v = 32; break;
    case EGL_SURFACE_TYPE: *v = EGL_WINDOW_BIT; break;
    case EGL_RENDERABLE_TYPE: case EGL_CONFORMANT: *v = EGL_OPENGL_BIT; break;
    default: *v = 0;
    }
    return result(1, 0);
}
EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext share, const EGLint* attribs)
{
    (void)d; (void)c; (void)share; (void)attribs;
    device_create();
    result(1, 0);
    return CONTEXT;
}
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) { (void)d; (void)c; window_destroy(); return result(1, 0); }
EGLSurface eglCreateWindowSurface(EGLDisplay d, EGLConfig c, EGLNativeWindowType win, const EGLint* attribs)
{
    (void)d; (void)c; (void)attribs;
    device_create();   /* SDL makes the surface before the context */
    return result(window_create((NWindow*)win), EGL_BAD_NATIVE_WINDOW) ? SURFACE : EGL_NO_SURFACE;
}
EGLSurface eglCreatePbufferSurface(EGLDisplay d, EGLConfig c, const EGLint* attribs) { (void)d; (void)c; (void)attribs; result(0, EGL_BAD_MATCH); return EGL_NO_SURFACE; }
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s) { (void)d; if (s == SURFACE) window_destroy(); return result(1, 0); }
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface draw, EGLSurface read, EGLContext c) { (void)d; (void)draw; (void)read; (void)c; return result(1, 0); }
EGLBoolean eglSwapInterval(EGLDisplay d, EGLint n)
{
    (void)d; (void)n;   /* always every refresh (window_create) */
    return result(1, 0);
}
EGLBoolean eglSwapBuffers(EGLDisplay d, EGLSurface s)
{
    (void)d; (void)s;
    if (swapchain) window_swap();
    return result(swapchain != NULL, EGL_BAD_SURFACE);
}
EGLBoolean eglWaitGL(void) { return EGL_TRUE; }
EGLBoolean eglWaitNative(EGLint engine) { (void)engine; return EGL_TRUE; }
__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char* name) { return (__eglMustCastToProperFunctionPointerType)proc(name); }
