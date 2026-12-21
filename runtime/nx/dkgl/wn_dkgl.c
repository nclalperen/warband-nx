/* The part of OpenGL that Warband uses, implemented on deko3d (Switch). The game's 68 GL entry points (and
 * glReadPixels for the trace replayer) map onto:
 *   - shaders: precompiled DKSH programs (tools/dk/glsl2dk.py), found by a hash of the GLSL sources at
 *     glLinkProgram; non-sampler uniforms live in one std140 block per program (CPU shadow, pushed to the GPU
 *     with dkCmdBufPushConstants when it changed), samplers take their texture unit from glUniform1i;
 *   - textures: one image + one sampler descriptor per texture (same index); DXT1/3/5 directly, BGRA converted,
 *     render targets with the render and 2D-engine usages (glGenerateMipmap = blit chain);
 *   - buffers: GPU memory written by the CPU; glBufferData on a buffer allocates new storage and frees the old
 *     one once the frames that may still read it are done;
 *   - framebuffer 0 = the swapchain image + a Z24S8 depth image. The device uses GL's lower-left origin and
 *     -1..1 depth: every image it renders is stored bottom row first (row 0 = NDC y -1, as GL textures; the
 *     swapchain is presented flipped), so framebuffer objects need no flip and glReadPixels copies rows as they are.
 * Command memory comes in 1 MB chunks recycled per frame; up to three frames are in flight. */
#include <deko3d.h>
#include <switch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include "wn_dkgl.h"
#ifdef DKGL_MOCK
#include "dkmock.h"     /* host build against tools/dk/mock: every allocation is reported to the hazard checker */
#define MOCK_ALLOC(h, off, n) dkmock_alloc((h)->gpu + (off), (n))
#define MOCK_FREE(h, off, n) dkmock_free((h)->gpu + (off), (n))
#else
#define MOCK_ALLOC(h, off, n) ((void)0)
#define MOCK_FREE(h, off, n) ((void)0)
#endif

typedef unsigned GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef unsigned char GLboolean;
typedef long GLsizeiptr;
typedef char GLchar;

#define LOG(...) fprintf(stderr, "[dkgl] " __VA_ARGS__)
#define NFRAMES 3
#define MAXP 4096    /* GPU timestamps per frame (the tour): at render-target binds and (dkgl_pass_programs) program changes */
#define TS_BYTES ((0x100 + NFRAMES * MAXP * 16 + 0xfff) & ~0xfff)

/* ---------------------------------------------------------------- device, queue */
static DkDevice dev;
static DkQueue q;
static DkCmdBuf cmd;
static DkSwapchain swapchain;
#define NSWAP 3     /* swapchain images: with two, presenting waits for the display even at swap interval 0 */
static DkImage swap_img[NSWAP], depth_img;
/* msaa=4 (dkgl.cfg): framebuffer 0 is a 4x multisampled colour + depth pair, resolved into the swapchain image
 * before it is read or presented - the MSAA 4x of the Mesa build (runtime/nx/wn_nx_post.c: an FBO in place of the
 * window), with the same sample positions (the hardware's standard 4x pattern, which nouveau sets too) */
static DkImage ms_color, ms_depth, ms_resolved;     /* ms_resolved: the 2D engine's resolve target, then copied */
static int ms_on, ms_bound = -1;
static struct heap *ms_heap;
static int swap_slot = -1;
static int win_w = 1280, win_h = 720;
static uint64_t seq;                 /* frames submitted */
static DkFence fences[NFRAMES];
static int fence_used[NFRAMES];
static uint64_t done_seq;            /* frames known complete (all frames < done_seq) */
/* GPU time per frame: timestamps at the start and the end of each frame's commands (16-byte reports, the
 * time in the second word), read when the frame's slot comes round again */
static DkMemBlock ts_mb;
static int ts_pending[NFRAMES];
static double gpu_ms_sum, gpu_ms_max, gpu_total_ms;
static unsigned gpu_total_frames, tex_total;
unsigned dkgl_tex_total(void) { return tex_total; }     /* the tour: loading screens make textures */
static unsigned gpu_frames;
static void ts_begin(void);
/* the last layer events (textures made, levels uploaded, buffers filled, framebuffers bound), printed when the
 * queue is found in an error state: a GPU fault shows up frames later, this says what came before it */
#define NEV 256
static char ev[NEV][112];
static unsigned nev;
static void event(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#include <stdarg.h>
static int opt_events;      /* dkgl.cfg events=1: keep the ring (formatting each event cost ~1.5% of the render thread's first phase) */
static void event(const char *fmt, ...) {
    if (!opt_events) return;
    va_list ap;
    va_start(ap, fmt);
    char *e = ev[nev++ % NEV];
    int k = snprintf(e, sizeof ev[0], "f%llu ", (unsigned long long)seq);
    vsnprintf(e + k, sizeof ev[0] - (size_t)k, fmt, ap);
    va_end(ap);
}
static void check_queue(const char *where) {
    static int reported;
    if (reported || !dkQueueIsInErrorState(q)) return;
    reported = 1;
    LOG("GPU error detected at %s, frame %llu (frames < %llu complete); the last %u layer events:\n", where,
        (unsigned long long)seq, (unsigned long long)done_seq, nev < NEV ? nev : NEV);
    for (unsigned i = nev > NEV ? nev - NEV : 0; i < nev; i++) LOG("  %s\n", ev[i % NEV]);
    fflush(stderr);
    fsync(fileno(stderr));
}
static int uploads_unwaited;     /* texture uploads queued since the last wait for the GPU */
/* upload_batch=1 (dkgl.cfg, default): uploads share one barrier, recorded before the next GPU use of anything (a
 * draw, a blit/copy, a submit), and the queue is waited for only every 1024 uploads (a submit every 64) instead of
 * every 32: rc22 console profile, a heraldry texture (tableau) made in battle waited for the whole GPU frame (37 ms) */
static int upload_barrier_pending, opt_upload_batch = 1;
static inline void upload_barrier(void) {
    if (upload_barrier_pending) { dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image); upload_barrier_pending = 0; }
}
static uint64_t ctr_draws, ctr_bufs, ctr_buf_bytes, ctr_levels;     /* never reset: the diagnostics take differences */
static unsigned gpu_waits, st_new, st_remake, st_levels, st_deleted, st_skipped;   /* statistics: waits, textures created, re-created with another size or format, levels uploaded, deleted, levels skipped */     /* CPU waits for an idle GPU (each texture upload), for the statistics */

static void dbg(void *u, const char *ctx, DkResult r, const char *msg) {
    (void)u;
    LOG("deko3d %s: %d %s\n", ctx, (int)r, msg ? msg : "");
    fflush(stderr);
    fsync(fileno(stderr));      /* the next error may end the process */
}

/* ---------------------------------------------------------------- memory heaps */
typedef struct { uint32_t off, size; } span;
typedef struct heap {
    DkMemBlock mb;
    uint8_t *cpu;
    DkGpuAddr gpu;
    uint32_t size, flags;
    span *fr;
    int nfr, cap;
    int rover;       /* next fit: the search starts at the free span the last allocation came from */
    struct heap *next;
} heap;

static heap *heap_new(uint32_t size, uint32_t flags) {
    heap *h = calloc(1, sizeof *h);
    DkMemBlockMaker m;
    dkMemBlockMakerDefaults(&m, dev, (size + 0xfff) & ~0xfffu);
    m.flags = flags;
    h->mb = dkMemBlockCreate(&m);
    if (!h->mb) { LOG("out of GPU memory (%u MB block)\n", size >> 20); free(h); return NULL; }
    h->size = m.size;
    h->flags = flags;
    h->cpu = (flags & DkMemBlockFlags_CpuAccessMask) ? dkMemBlockGetCpuAddr(h->mb) : NULL;
    h->gpu = dkMemBlockGetGpuAddr(h->mb);
    h->cap = 64;
    h->fr = malloc(sizeof(span) * (size_t)h->cap);
    h->fr[0] = (span){0, h->size};
    h->nfr = 1;
    return h;
}
/* next fit (the console's diagnostics of 12-10: first fit walked a long list of small free spans for every buffer
 * upload, 6% of the render thread's first phase): the search starts where the last allocation was made and wraps */
static int span_alloc(heap *h, uint32_t size, uint32_t align, uint32_t *off) {
    int start = h->rover < h->nfr ? h->rover : 0;
    for (int k = 0; k < h->nfr; k++) {
        int i = start + k < h->nfr ? start + k : start + k - h->nfr;
        uint32_t a = (h->fr[i].off + align - 1) & ~(align - 1), pad = a - h->fr[i].off;
        if (h->fr[i].size < pad + size) continue;
        span s = h->fr[i];
        /* the head padding stays free, the tail too */
        if (pad && s.size - pad - size) {
            if (h->nfr == h->cap) { h->cap *= 2; h->fr = realloc(h->fr, sizeof(span) * (size_t)h->cap); }
            memmove(&h->fr[i + 2], &h->fr[i + 1], sizeof(span) * (size_t)(h->nfr - i - 1));
            h->fr[i] = (span){s.off, pad};
            h->fr[i + 1] = (span){a + size, s.size - pad - size};
            h->nfr++;
        } else if (pad) h->fr[i] = (span){s.off, pad};
        else if (s.size - size) h->fr[i] = (span){a + size, s.size - size};
        else { memmove(&h->fr[i], &h->fr[i + 1], sizeof(span) * (size_t)(h->nfr - i - 1)); h->nfr--; }
        *off = a;
        h->rover = i;
        MOCK_ALLOC(h, a, size);
        return 1;
    }
    return 0;
}
static void span_free(heap *h, uint32_t off, uint32_t size) {
    MOCK_FREE(h, off, size);
    int i = 0;
    while (i < h->nfr && h->fr[i].off < off) i++;
    if (h->nfr == h->cap) { h->cap *= 2; h->fr = realloc(h->fr, sizeof(span) * (size_t)h->cap); }
    memmove(&h->fr[i + 1], &h->fr[i], sizeof(span) * (size_t)(h->nfr - i));
    h->fr[i] = (span){off, size};
    h->nfr++;
    if (i + 1 < h->nfr && h->fr[i].off + h->fr[i].size == h->fr[i + 1].off) {
        h->fr[i].size += h->fr[i + 1].size;
        memmove(&h->fr[i + 1], &h->fr[i + 2], sizeof(span) * (size_t)(h->nfr - i - 2));
        h->nfr--;
    }
    if (i > 0 && h->fr[i - 1].off + h->fr[i - 1].size == h->fr[i].off) {
        h->fr[i - 1].size += h->fr[i].size;
        memmove(&h->fr[i], &h->fr[i + 1], sizeof(span) * (size_t)(h->nfr - i - 1));
        h->nfr--;
    }
}

typedef struct { heap *h; uint32_t off, size; } alloc_t;
/* depth renderbuffers live in heaps of their own: an image of a special memory kind (depth, compressed colour)
 * re-maps its range of the memory block's second GPU mapping to that kind (deko3d dk_memblock.cpp,
 * getGpuAddrForImage), so its memory must not be handed to ordinary textures afterwards */
static heap *buf_heaps, *img_heaps, *stage_heaps, *fb_heap, *rb_heaps;

static int alloc_in(heap **list, uint32_t chunk, uint32_t flags, uint32_t size, uint32_t align, alloc_t *a) {
    for (heap *h = *list; h; h = h->next)
        if (span_alloc(h, size, align, &a->off)) { a->h = h; a->size = size; return 1; }
    heap *h = heap_new(size + align > chunk ? size + align : chunk, flags);
    if (!h) return 0;
    h->next = *list;
    *list = h;
    if (!span_alloc(h, size, align, &a->off)) return 0;
    a->h = h; a->size = size;
    return 1;
}

/* frees after the frames that may use the memory are done */
typedef struct { alloc_t a; uint64_t seq; int desc; } deferred;
static deferred *dfr;
static int ndfr, capdfr;
static void free_later(alloc_t a, int desc_index) {
    if (ndfr == capdfr) { capdfr = capdfr ? 2 * capdfr : 256; dfr = realloc(dfr, sizeof *dfr * (size_t)capdfr); }
    dfr[ndfr++] = (deferred){a, seq, desc_index};
}
static void desc_release(int i);
static void run_deferred(void) {
    int k = 0;
    for (int i = 0; i < ndfr; i++) {
        if (dfr[i].seq < done_seq) {
            if (dfr[i].a.h) span_free(dfr[i].a.h, dfr[i].a.off, dfr[i].a.size);
            if (dfr[i].desc > 0) desc_release(dfr[i].desc);
        } else dfr[k++] = dfr[i];
    }
    ndfr = k;
}

/* ---------------------------------------------------------------- command memory */
#define CHUNK (1u << 20)
/* deko3d is handed each chunk minus this much: dkCmdBufBindVtxBuffers reserves 5 words per buffer but writes 6
 * (deko3d maxwell/gpu_3d_vbo.cpp), so near the end of a chunk it writes past the space it checked. Those words
 * must land in memory of the same chunk, not in the next one (which other frames' commands use): the GPU then
 * read a command header as data ("method error" at VertexArrayLimit, "command list rejected"). */
#define CHUNK_SLACK 4096u
typedef struct { heap *h; uint32_t off; uint64_t seq; int used; } chunk_t;
static chunk_t *chunks;
static int nchunks, cur_chunk = -1;    /* the chunk the command buffer is writing into */
/* the current chunk keeps receiving commands across frames: it belongs to every frame it holds commands of */
static void chunk_touch(void) { if (cur_chunk >= 0) chunks[cur_chunk].seq = seq; }
static void add_mem(void *u, DkCmdBuf c, size_t min);
/* the queue has read the control commands of the submitted list (dkQueueSubmitCommands copies them): their
 * memory goes back to the command buffer (dkCmdBufClear; without it deko3d allocated more every frame). Clear
 * also rewinds the command memory to the start of the current chunk, which commands in flight still use, so a
 * fresh chunk is handed over at once. */
static void after_submit(void) {
    dkCmdBufClear(cmd);
    add_mem(NULL, cmd, 0);
}
static void wait_frame(int slot);

static void add_mem(void *u, DkCmdBuf c, size_t min) {
    (void)u;
    if (min > CHUNK) LOG("command memory request of %zu bytes\n", min);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nchunks; i++)
            if (i != cur_chunk && (!chunks[i].used || chunks[i].seq < done_seq)) {
                chunk_touch();      /* the chunk being left was written up to this frame */
                chunks[i].used = 1;
                chunks[i].seq = seq;
                cur_chunk = i;
                dkCmdBufAddMemory(c, chunks[i].h->mb, chunks[i].off, CHUNK - CHUNK_SLACK);
                return;
            }
        /* none free: wait for the oldest frame in flight */
        for (int s = 0; s < NFRAMES; s++) wait_frame(s);
    }
    /* still none: grow */
    heap *h = heap_new(16 * CHUNK, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    chunks = realloc(chunks, sizeof *chunks * (size_t)(nchunks + 16));
    for (int i = 0; i < 16; i++) chunks[nchunks + i] = (chunk_t){h, (uint32_t)i * CHUNK, 0, 0};
    nchunks += 16;
    chunk_touch();
    chunks[nchunks - 16].used = 1;
    chunks[nchunks - 16].seq = seq;
    cur_chunk = nchunks - 16;
    dkCmdBufAddMemory(c, h->mb, 0, CHUNK - CHUNK_SLACK);
}

/* ---------------------------------------------------------------- descriptors */
#define MAXDESC 4096        /* the sampler pool takes at most 4096 entries (GPU method error at 8192) */
static DkMemBlock desc_mb;
static DkImageDescriptor *img_desc;
static DkSamplerDescriptor *smp_desc;
static int desc_free[MAXDESC], ndesc_free, desc_dirty;
static int desc_alloc(void) { return ndesc_free ? desc_free[--ndesc_free] : -1; }
static void desc_release(int i) { desc_free[ndesc_free++] = i; }
/* sampler descriptors: one per distinct sampler state, written once. Rewriting a descriptor that recorded or
 * running commands use makes the GPU see the new contents (the game sets texture parameters between draws). */
typedef struct { GLint min_f, mag_f, wrap_s, wrap_t; float aniso, bias; } smp_key;
static float lod_bias;      /* glTexEnvf TEXTURE_LOD_BIAS, see dkgl_TexEnvf */
static smp_key smp_keys[MAXDESC];
static int nsmp_keys;

/* ---------------------------------------------------------------- objects */
typedef struct tex {
    int used, desc;
    GLenum ifmt;
    DkImageFormat fmt;
    int w, h, levels, uploaded, rt, bad_level;   /* bad_level: first level not uploaded (partial BC blocks), 0 = none */
    DkImageLayout layout;
    DkImage img;
    alloc_t mem;
    int has_img;
    DkImageSwizzle swz[4];
    /* sampler state */
    GLint min_f, mag_f, wrap_s, wrap_t, max_level;
    float aniso;
    int smp_dirty, view_dirty;
    int smp;                /* sampler descriptor (shared by all textures with the same state, never rewritten) */
    uint64_t drawn_seq;     /* the last frame a draw used the image descriptor (+1; 0 = not since it was written) */
    int rt_warned, inc_warned;
    int written;            /* an upload or a render into it since it was made: else sampled as zeros, like Mesa's new memory */
} tex;
typedef struct { int used; alloc_t mem; uint32_t size; DkGpuAddr gpu; uint8_t *cpu; } buf;
typedef struct { int used; GLuint color; GLint level; GLuint depth_rb; } fbo;
typedef struct { int used; int w, h; DkImageLayout layout; DkImage img; alloc_t mem; int has_img; } rbo;
typedef struct { int used; GLenum type; char *src; } shd;
typedef struct {
    char name[48];
    uint32_t off, type, count;
} uni_t;
typedef struct {
    int used, linked;
    GLuint shaders[4];
    int nshaders;
    DkShader vs, fs;
    uint32_t ubo_size;
    int nuni, nsmp;
    uni_t *uni;
    char (*smp_name)[48];
    int smp_unit[16];
    uint8_t *shadow;
    uint32_t dirty_lo, dirty_hi;
    alloc_t ubo;
    uint64_t key;
    int pass_k;             /* the tour: its GPU time sum + 1 (0: not named yet) */
    uint64_t fs_hash;       /* fnv of the fragment shader source: the tour names GPU time by it (tools/dk/progname.py) */
    DkShader *var;          /* debug variants of the fragment shader (dkgl_debug_variant) */
    int nvar;
} prog;

#define MAXOBJ 16384
static tex *T;
static buf *B;
static fbo *F;
static rbo *R;
static shd *S;
static prog *P;
static GLuint next_name[6] = {1, 1, 1, 1, 1, 1};

/* precompiled programs (programs.bin + DKSH) */
typedef struct { uint64_t key; uint32_t ubo_size, nuni, nsmp; uni_t *uni; char (*smp)[48]; DkShader vs, fs; int ok; DkShader *var; int nvar; } pentry;
static pentry *pt;
static int npt;
static heap *code_heap;

/* ---------------------------------------------------------------- GL state */
static struct {
    GLuint prog, array_buf, elem_buf, fb, rb, tex2d[16];
    int active;
    int depth_test, cull, blend, scissor_test, depth_write;
    GLenum depth_func, cull_face, blend_src, blend_dst, blend_eq;
    GLint vp[4], sc[4];
    float clear[4];
    GLint unpack_align;
    struct { int on; GLuint buf; intptr_t off; GLint size; GLenum type; GLboolean norm; GLsizei stride; } va[16];
} st;

/* what is bound on the GPU: rebinding only on change */
static struct {
    int valid;
    GLuint prog;
    DkVtxAttribState attr[16];
    DkVtxBufferState vbs[16];
    DkBufExtents vbe[16];
    int nattr;
    GLuint elem_buf;
    DkGpuAddr elem_addr;
    DkResHandle tex[16];
    int raster, blendstate, colorstate, depthstate, viewport, rt;
} gpu;

static void mark_all_dirty(void) {
    memset(&gpu, 0, sizeof gpu);
    gpu.raster = gpu.blendstate = gpu.colorstate = gpu.depthstate = gpu.viewport = gpu.rt = 1;
    ms_bound = -1;
}

/* ---------------------------------------------------------------- frames */
static void wait_frame(int slot) {
    if (!fence_used[slot]) return;
    dkFenceWait(&fences[slot], -1);
    fence_used[slot] = 0;
    /* every frame up to the one this fence ended is complete */
    uint64_t s = seq;     /* conservative: frames before the newest pending one may still run */
    for (int i = 0; i < NFRAMES; i++) if (fence_used[i]) s = 0;
    if (s) done_seq = seq;
}
static void bind_desc_sets(void) {
    DkGpuAddr g = dkMemBlockGetGpuAddr(desc_mb);
    dkCmdBufBindImageDescriptorSet(cmd, g, MAXDESC);
    dkCmdBufBindSamplerDescriptorSet(cmd, g + MAXDESC * sizeof(DkImageDescriptor), MAXDESC);
}
/* submit what is recorded; wait = until the GPU is idle (uploads that need staging memory, readback) */
int dkgl_trace_flushes;     /* debugging: log every waiting flush */
static void flush(int wait) {
    upload_barrier();
    chunk_touch();
    DkCmdList l = dkCmdBufFinishList(cmd);
    dkQueueSubmitCommands(q, l);
    after_submit();
    if (wait) {
        gpu_waits++;
        uploads_unwaited = 0;
        if (dkgl_trace_flushes) { LOG("flush: waiting for the GPU (frame %llu)\n", (unsigned long long)seq); fflush(stderr); fsync(fileno(stderr)); }
        dkQueueWaitIdle(q);
        check_queue("texture upload wait");
        if (dkgl_trace_flushes) { LOG("flush: GPU idle\n"); fflush(stderr); fsync(fileno(stderr)); }
        for (int i = 0; i < NFRAMES; i++) fence_used[i] = 0;
        /* the GPU is idle: every command chunk but the current one is free again (without this, loads with
         * thousands of uploads and no frame took a new chunk per upload until memory ran out) */
        for (int i = 0; i < nchunks; i++) if (i != cur_chunk) chunks[i].used = 0;
        done_seq = seq + 1;     /* everything recorded so far, this frame's too, has run */
        run_deferred();
        done_seq = seq;
    } else dkQueueFlush(q);
    mark_all_dirty();
    bind_desc_sets();
}

/* ---------------------------------------------------------------- init */
struct tex;
static void tex_make(struct tex *t, DkImageFormat fmt, int w, int h, int rt);
static void upload(struct tex *t, int level, int w, int h, const void *data, uint32_t n);
static void tex_descriptors(struct tex *t);
static int stage(const void *data, uint32_t n, alloc_t *a);
static void cursor_init(const char *dir);
static tex black, incomplete;      /* see dkgl init */
static void load_programs(const char *dir) {
    char p[512];
    snprintf(p, sizeof p, "%s/programs.bin", dir);
    FILE *f = fopen(p, "rb");
    if (!f) { LOG("no %s\n", p); return; }
    uint32_t n = 0;
    if (fread(&n, 4, 1, f) != 1) n = 0;
    pt = calloc(n, sizeof *pt);
    code_heap = heap_new(16 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Code);
    for (uint32_t i = 0; i < n; i++) {
        pentry *e = &pt[i];
        uint32_t hdr[5];
        if (fread(hdr, 4, 5, f) != 5) break;
        e->key = (uint64_t)hdr[0] | (uint64_t)hdr[1] << 32;
        e->ubo_size = hdr[2]; e->nuni = hdr[3]; e->nsmp = hdr[4];
        e->uni = calloc(e->nuni + 1, sizeof *e->uni);
        e->smp = calloc(e->nsmp + 1, sizeof *e->smp);
        for (uint32_t k = 0; k < e->nuni; k++) {
            uint8_t rec[60];
            if (fread(rec, 60, 1, f) != 1) break;
            memcpy(e->uni[k].name, rec, 48);
            memcpy(&e->uni[k].off, rec + 48, 4); memcpy(&e->uni[k].type, rec + 52, 4); memcpy(&e->uni[k].count, rec + 56, 4);
        }
        for (uint32_t k = 0; k < e->nsmp; k++) {
            uint8_t rec[52];
            if (fread(rec, 52, 1, f) != 1) break;
            memcpy(e->smp[k], rec, 48);
        }
        /* the two DKSH files into code memory */
        int ok = 1;
        for (int st_ = 0; st_ < 2; st_++) {
            snprintf(p, sizeof p, "%s/%016llx.%s.dksh", dir, (unsigned long long)e->key, st_ ? "fsh" : "vsh");
            FILE *g = fopen(p, "rb");
            if (!g) { ok = 0; break; }
            fseek(g, 0, SEEK_END);
            long sz = ftell(g);
            fseek(g, 0, SEEK_SET);
            uint32_t off;
            if (!span_alloc(code_heap, (uint32_t)sz, DK_SHADER_CODE_ALIGNMENT, &off)) { fclose(g); ok = 0; LOG("code memory full\n"); break; }
            if (fread(code_heap->cpu + off, 1, (size_t)sz, g) != (size_t)sz) ok = 0;
            fclose(g);
            DkShaderMaker sm;
            dkShaderMakerDefaults(&sm, code_heap->mb, off);
            dkShaderInitialize(st_ ? &e->fs : &e->vs, &sm);
        }
        e->ok = ok;
    }
    fclose(f);
    npt = (int)n;
    LOG("%d precompiled programs\n", npt);
    /* debugging: <dir>/var/variants.txt (tools/dk/variants.py): N, then keys; <dir>/var/<key>.v1..vN.fsh.dksh.
     * Not in the release build (FINAL=1): with them loaded, both stick clicks stepped the water through the debug
     * shaders and never reached the game (wn_nx_input.c) */
#ifdef WN_FINAL
    return;
#endif
    snprintf(p, sizeof p, "%s/var/variants.txt", dir);
    FILE *vf = fopen(p, "r");
    if (!vf) return;
    char l[64];
    int nv = fgets(l, sizeof l, vf) ? atoi(l) : 0;
    while (nv > 0 && fgets(l, sizeof l, vf)) {
        uint64_t key = strtoull(l, NULL, 16);
        for (int i = 0; i < npt; i++) {
            if (pt[i].key != key) continue;
            pt[i].var = calloc((size_t)nv, sizeof(DkShader));
            for (int v = 1; v <= nv; v++) {
                snprintf(p, sizeof p, "%s/var/%016llx.v%d.fsh.dksh", dir, (unsigned long long)key, v);
                FILE *g = fopen(p, "rb");
                if (!g) break;
                fseek(g, 0, SEEK_END);
                long sz = ftell(g);
                fseek(g, 0, SEEK_SET);
                uint32_t off;
                if (!span_alloc(code_heap, (uint32_t)sz, DK_SHADER_CODE_ALIGNMENT, &off) || fread(code_heap->cpu + off, 1, (size_t)sz, g) != (size_t)sz) { fclose(g); break; }
                fclose(g);
                DkShaderMaker sm;
                dkShaderMakerDefaults(&sm, code_heap->mb, off);
                dkShaderInitialize(&pt[i].var[v - 1], &sm);
                pt[i].nvar = v;
            }
            LOG("program %016llx: %d debug variants\n", (unsigned long long)key, pt[i].nvar);
        }
    }
    fclose(vf);
}
static int dbg_variant;
/* debugging: from now on programs with debug variants draw with fragment shader variant v (0: the real one) */
void dkgl_debug_variant(int v) { dbg_variant = v; gpu.prog = 0; }
/* debugging (the tour's "waterdump <dir>"): the next draws of a frame with a program that has debug variants (the
 * water's) write what they use into <dir>/info.txt (program, every uniform, every sampler: texture, size, format,
 * filters, levels); dkgl_water_dump_finish then writes those textures' level 0 as the GPU holds them */
static int wd_state;           /* 1 requested, 2 recording (this frame), 3 recorded */
static uint64_t wd_seq;
static char wd_dir[200];
static FILE *wd_f;
static GLuint wd_tex[32];
static int wd_ntex;
int dkgl_water_dump_state(void) { return wd_state == 2 && seq != wd_seq ? 3 : wd_state; }
void dkgl_water_dump(const char *dir) { snprintf(wd_dir, sizeof wd_dir, "%s", dir); wd_state = 1; wd_ntex = 0; }
int dkgl_water_dump_finish(void) {
    if (wd_f) { fclose(wd_f); wd_f = NULL; }
    int n = 0;
    for (int i = 0; i < wd_ntex; i++) {
        char p[300];
        snprintf(p, sizeof p, "%s/tex%u.bin", wd_dir, wd_tex[i]);
        extern long dkgl_debug_dump_texture(GLuint name, const char *path);
        if (dkgl_debug_dump_texture(wd_tex[i], p) > 0) n++;
    }
    int was = wd_state;
    wd_state = 0; wd_ntex = 0;
    return was >= 2 ? n : -1;
}
/* the most debug variants a program has (0: none loaded) */
int dkgl_debug_nvar(void) {
    int m = 0;
    for (int i = 0; i < npt; i++) if (pt[i].nvar > m) m = pt[i].nvar;
    return m;
}

/* <shader dir>/../dkgl.cfg, lines "name=value": sync=1 waits for the GPU after every frame (no frame in flight;
 * a fault that goes away with it is memory reused too early) */
static int opt_sync, opt_upload_wait, opt_msaa, opt_tex_pad;     /* tex_pad: bytes left free after each texture (a guard) */
/* resolve_direct: the MSAA window resolved by the 2D engine straight into the swapchain image (which then needs
 * DkImageFlags_Usage2DEngine), instead of into ms_resolved and a copy from there: one full-screen pass less.
 * dkgl.cfg resolve_direct=1 makes it the default; =2 (or a tour) only makes it possible (dkgl_resolve_direct) */
/* acquire_ahead: the next swapchain image is asked for by a helper thread right after the present, instead of by
 * the render thread at the swap (dkQueueAcquireImage there blocked it until the display gave an image back: 60% of
 * its time in menus). Until the image is there, the render thread's next step runs the game's queued graphics
 * calls as they come (wn_nx_frametl.c, dkgl_image_pending), which the logic thread waits for
 * (wait_directx_operations: window hitches 40-78 ms, 11% of a battle's loading, tour 12-12). The same images in
 * the same order; the frame is drawn when the image is there, as before. */
static int opt_acquire_ahead = 1;
/* load_novsync=1 (dkgl.cfg): on loading screens frames are presented without waiting for the vertical blank (swap
 * interval 0), so the render thread does not wait for the display and the game's load steps (one per frame:
 * Starting_window::do_load, the scene loads) follow each other at once. A loading frame: the 4th or later in a row that
 * made a texture or opened files since the one before (the game streams a texture now and then while playing). The game does the same steps in the same order. */
static int opt_load_novsync;
static unsigned long load_skipped, load_shown;     /* load_skipped: loading frames presented without waiting */
static int opt_resolve_direct = 1;      /* the default since the 12-11/12 tours: 0.5 ms less GPU, the same edges */
int dkgl_resolve_direct;
/* the game's choice before dkgl_init (the launcher's anti-aliasing): 4 = MSAA 4x; msaa= in dkgl.cfg overrides it */
void dkgl_request_msaa(int n) { opt_msaa = n; }
static void read_options(const char *shader_dir) {
    char p[512];
    snprintf(p, sizeof p, "%s/../dkgl.cfg", shader_dir);
    FILE *f = fopen(p, "r");
    if (!f) return;
    char l[128];
    while (fgets(l, sizeof l, f)) {
        if (!strncmp(l, "sync=", 5)) opt_sync = atoi(l + 5);
        if (!strncmp(l, "upload_wait=", 12)) opt_upload_wait = atoi(l + 12);
        if (!strncmp(l, "upload_batch=", 13)) opt_upload_batch = atoi(l + 13);
        if (!strncmp(l, "msaa=", 5)) opt_msaa = atoi(l + 5);
        if (!strncmp(l, "tex_pad=", 8)) opt_tex_pad = (atoi(l + 8) + 511) & ~511;
        if (!strncmp(l, "events=", 7)) opt_events = atoi(l + 7);
        if (!strncmp(l, "resolve_direct=", 15)) opt_resolve_direct = atoi(l + 15);
        if (!strncmp(l, "acquire_ahead=", 14)) opt_acquire_ahead = atoi(l + 14);
        if (!strncmp(l, "load_novsync=", 13)) opt_load_novsync = atoi(l + 13);
    }
    fclose(f);
    LOG("options from %s: sync=%d upload_wait=%d upload_batch=%d msaa=%d tex_pad=%d\n", p, opt_sync, opt_upload_wait, opt_upload_batch, opt_msaa, opt_tex_pad);
}

int dkgl_init(void *native_window, int w, int h, const char *shader_dir) {
    win_w = w; win_h = h;
    read_options(shader_dir);
    DkDeviceMaker dm;
    dkDeviceMakerDefaults(&dm);
    dm.cbDebug = dbg;
    dm.flags = DkDeviceFlags_DepthMinusOneToOne | DkDeviceFlags_OriginLowerLeft;
    dev = dkDeviceCreate(&dm);
    DkQueueMaker qm;
    dkQueueMakerDefaults(&qm, dev);
    qm.flags = DkQueueFlags_Graphics;
    qm.commandMemorySize = 4 << 20;
    qm.flushThreshold = 512 << 10;
    q = dkQueueCreate(&qm);
    /* swapchain and default depth */
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    /* as in the deko3d examples: no 2D-engine usage on presented images (the cursor blit needs it: WN_DKGL_CURSOR) */
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_HwCompression;
#ifdef WN_BENCH_TAG
    {   /* a tour (wn_nx_tour.c) compares both resolves */
        FILE *t = fopen(WN_NX_GAMEDIR "tour" WN_BENCH_TAG ".txt", "r");
        if (t) { fclose(t); if (!opt_resolve_direct) opt_resolve_direct = 2; }      /* resolve_direct=0 in dkgl.cfg: still switchable */
    }
#endif
    if (opt_resolve_direct) lm.flags |= DkImageFlags_Usage2DEngine;
    dkgl_resolve_direct = opt_resolve_direct == 1;
#ifdef WN_DKGL_CURSOR
    lm.flags |= DkImageFlags_Usage2DEngine;
#endif
    lm.format = DkImageFormat_RGBA8_Unorm;
    lm.dimensions[0] = (uint32_t)w; lm.dimensions[1] = (uint32_t)h;
    DkImageLayout fl;
    dkImageLayoutInitialize(&fl, &lm);
    uint32_t fsz = (uint32_t)dkImageLayoutGetSize(&fl), fal = dkImageLayoutGetAlignment(&fl);
    fsz = (fsz + fal - 1) & ~(fal - 1);
    heap *fbh = fb_heap = heap_new((NSWAP + 1) * fsz + 0x10000, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
    const DkImage *imgs[NSWAP];
    for (int i = 0; i < NSWAP; i++) { dkImageInitialize(&swap_img[i], &fl, fbh->mb, (uint32_t)i * fsz); imgs[i] = &swap_img[i]; }
    lm.format = DkImageFormat_Z24S8;
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    DkImageLayout dl;
    dkImageLayoutInitialize(&dl, &lm);
    dkImageInitialize(&depth_img, &dl, fbh->mb, NSWAP * fsz);
    if (opt_msaa == 4) {      /* the multisampled pair, in a heap of its own */
        /* the resolve runs on the 2D engine, which needs DkImageFlags_Usage2DEngine on its source and its
         * target (deko3d checks it only in its debug build: without it the 1.0 console runs showed no smoothing
         * at all). The presented images stay as the deko3d examples make them: the resolve goes into
         * ms_resolved, and the copy engine moves that into the swapchain image. */
        /* msMode counts only with a multisampled type: with type 2D deko3d makes a plain 1x image silently
         * (dk_image.cpp), the 12-07/12-08 console frames had no smoothing at all */
        lm.type = DkImageType_2DMS;
        lm.msMode = DkMsMode_4x;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine;
        DkImageLayout mcl, mdl, rl;
        dkImageLayoutInitialize(&mcl, &lm);
        lm.format = DkImageFormat_Z24S8;
        lm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
        dkImageLayoutInitialize(&mdl, &lm);
        lm.type = DkImageType_2D;
        lm.msMode = DkMsMode_1x;
        lm.format = DkImageFormat_RGBA8_Unorm;
        lm.flags = DkImageFlags_Usage2DEngine;
        dkImageLayoutInitialize(&rl, &lm);
        uint32_t csz = (uint32_t)dkImageLayoutGetSize(&mcl), cal = dkImageLayoutGetAlignment(&mcl);
        uint32_t dsz = (uint32_t)dkImageLayoutGetSize(&mdl), dal = dkImageLayoutGetAlignment(&mdl);
        uint32_t rsz = (uint32_t)dkImageLayoutGetSize(&rl), ral = dkImageLayoutGetAlignment(&rl);
        uint32_t al = cal > dal ? cal : dal;
        if (ral > al) al = ral;
        csz = (csz + al - 1) & ~(al - 1);
        dsz = (dsz + al - 1) & ~(al - 1);
        heap *mh = ms_heap = heap_new(csz + dsz + rsz + al + 0x10000, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image);
        dkImageInitialize(&ms_color, &mcl, mh->mb, 0);
        dkImageInitialize(&ms_depth, &mdl, mh->mb, csz);
        dkImageInitialize(&ms_resolved, &rl, mh->mb, csz + dsz);
        ms_on = 1;
        LOG("MSAA 4x: %ux%u, %u + %u + %u bytes\n", (unsigned)w, (unsigned)h, csz, dsz, rsz);
    }
    DkSwapchainMaker sm;
    dkSwapchainMakerDefaults(&sm, dev, native_window, imgs, NSWAP);
    swapchain = dkSwapchainCreate(&sm);
    /* command buffer with 32 MB of 1 MB chunks to start with */
    heap *ch = heap_new(32 * CHUNK, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    nchunks = 32;
    chunks = calloc((size_t)nchunks, sizeof *chunks);
    for (int i = 0; i < nchunks; i++) chunks[i] = (chunk_t){ch, (uint32_t)i * CHUNK, 0, 0};
    DkCmdBufMaker cm;
    dkCmdBufMakerDefaults(&cm, dev);
    cm.cbAddMem = add_mem;
    cmd = dkCmdBufCreate(&cm);
    /* descriptors */
    DkMemBlockMaker mm;
    uint32_t dsz = (uint32_t)(MAXDESC * (sizeof(DkImageDescriptor) + sizeof(DkSamplerDescriptor)));
    dkMemBlockMakerDefaults(&mm, dev, (dsz + 0xfff) & ~0xfffu);
    desc_mb = dkMemBlockCreate(&mm);
    img_desc = dkMemBlockGetCpuAddr(desc_mb);
    smp_desc = (DkSamplerDescriptor *)(img_desc + MAXDESC);
    for (int i = MAXDESC - 1; i >= 1; i--) desc_free[ndesc_free++] = i;
    T = calloc(MAXOBJ, sizeof *T); B = calloc(MAXOBJ, sizeof *B); F = calloc(MAXOBJ, sizeof *F);
    R = calloc(MAXOBJ, sizeof *R); S = calloc(MAXOBJ, sizeof *S); P = calloc(MAXOBJ, sizeof *P);
    st.depth_func = 0x0201; st.cull_face = 0x0405; st.blend_src = 1; st.blend_dst = 0; st.blend_eq = 0x8006;
    st.depth_write = 1; st.unpack_align = 4;
    st.vp[2] = st.sc[2] = w; st.vp[3] = st.sc[3] = h;
    load_programs(shader_dir);
    mark_all_dirty();
    bind_desc_sets();
    /* descriptor 0: 1x1 white, for samplers whose unit has no texture */
    {
        static tex white;
        static const uint8_t px[4] = {255, 255, 255, 255};
        white.used = 2; white.desc = 0;     /* 2: keeps descriptor 0 */
        white.swz[0] = DkImageSwizzle_Red; white.swz[1] = DkImageSwizzle_Green; white.swz[2] = DkImageSwizzle_Blue; white.swz[3] = DkImageSwizzle_Alpha;
        white.min_f = white.mag_f = 0x2601; white.wrap_s = white.wrap_t = 0x2901; white.max_level = -1; white.aniso = 1;
        white.smp_dirty = 1;
        int d0 = 0;
        tex_make(&white, DkImageFormat_RGBA8_Unorm, 1, 1, 0);
        white.desc = d0;
        upload(&white, 0, 1, 1, px, 4);
        white.view_dirty = 1;
        tex_descriptors(&white);
        /* 1x1 (0,0,0,0): for a texture made without data and never rendered into. Mesa's new memory is zeroed;
         * here it held whatever the memory had (the battle water of the oasis scene, 12-12: blocks of garbage) */
        static const uint8_t bp[4] = {0, 0, 0, 0};
        black.used = 2; black.desc = -1;     /* a descriptor of its own (0 is white's) */
        black.swz[0] = DkImageSwizzle_Red; black.swz[1] = DkImageSwizzle_Green; black.swz[2] = DkImageSwizzle_Blue; black.swz[3] = DkImageSwizzle_Alpha;
        black.min_f = black.mag_f = 0x2601; black.wrap_s = black.wrap_t = 0x2901; black.max_level = -1; black.aniso = 1;
        black.smp_dirty = 1;
        tex_make(&black, DkImageFormat_RGBA8_Unorm, 1, 1, 0);
        upload(&black, 0, 1, 1, bp, 4);
        black.view_dirty = 1;
        tex_descriptors(&black);
        static const uint8_t ip[4] = {0, 0, 0, 255};     /* GL's incomplete texture */
        incomplete = black; incomplete.has_img = 0; incomplete.desc = -1;
        incomplete.used = 2; incomplete.smp_dirty = 1;
        tex_make(&incomplete, DkImageFormat_RGBA8_Unorm, 1, 1, 0);
        upload(&incomplete, 0, 1, 1, ip, 4);
        incomplete.view_dirty = 1;
        tex_descriptors(&incomplete);
        cursor_init(shader_dir);
        flush(1);
    }
    {
        DkMemBlockMaker tm;
        dkMemBlockMakerDefaults(&tm, dev, TS_BYTES);
        tm.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        ts_mb = dkMemBlockCreate(&tm);
        memset(dkMemBlockGetCpuAddr(ts_mb), 0, TS_BYTES);
        ts_begin();
    }
    LOG("deko3d ready, %dx%d (%u descriptors)\n", w, h, (unsigned)MAXDESC);
    fflush(stderr);
    fsync(fileno(stderr));
    return dev != NULL;
}

/* clean exit: GPU idle, swapchain before its images, then queue, command buffer, memory, device */
void dkgl_shutdown(void) {
    if (!dev) return;
    /* the order of the deko3d bench that exits cleanly: queue, command buffer, memory, then the swapchain,
     * its images' memory, the device */
    dkQueueWaitIdle(q);
    dkQueueDestroy(q); q = NULL;
    dkCmdBufDestroy(cmd); cmd = NULL;
    for (int i = 0; i < nchunks; i++)
        if (i == 0 || chunks[i].h != chunks[i - 1].h) dkMemBlockDestroy(chunks[i].h->mb);
    dkMemBlockDestroy(desc_mb);
    dkMemBlockDestroy(ts_mb);
    heap *lists[] = {buf_heaps, img_heaps, stage_heaps, rb_heaps};
    for (unsigned i = 0; i < 4; i++)
        for (heap *h = lists[i]; h;) { heap *n = h->next; dkMemBlockDestroy(h->mb); h = n; }
    if (code_heap) dkMemBlockDestroy(code_heap->mb);
    dkSwapchainDestroy(swapchain); swapchain = NULL;
    dkMemBlockDestroy(fb_heap->mb);
    if (ms_heap) { dkMemBlockDestroy(ms_heap->mb); free(ms_heap->fr); free(ms_heap); ms_heap = NULL; ms_on = 0; }
    dkDeviceDestroy(dev); dev = NULL;
    LOG("deko3d shut down\n");
}

/* debugging: submit what is recorded and wait for the GPU */
void dkgl_debug_sync(void) { flush(1); }

void dkgl_set_swap_interval(int n) { if (swapchain) dkSwapchainSetSwapInterval(swapchain, (uint32_t)n); }

/* ---------------------------------------------------------------- names */
static void gen(GLsizei n, GLuint *out, int kind, void *arr, size_t sz) {
    for (GLsizei i = 0; i < n; i++) {
        GLuint k = next_name[kind];
        while (((int *)((char *)arr + (size_t)k * sz))[0]) k = k + 1 < MAXOBJ ? k + 1 : 1;
        ((int *)((char *)arr + (size_t)k * sz))[0] = 1;
        next_name[kind] = k + 1 < MAXOBJ ? k + 1 : 1;
        out[i] = k;
    }
}

/* ---------------------------------------------------------------- textures */
static DkFilter filt(GLint f) { return (f == 0x2600 || f == 0x2700 || f == 0x2702) ? DkFilter_Nearest : DkFilter_Linear; }
static DkMipFilter mipf(GLint f) {
    if (f == 0x2700 || f == 0x2701) return DkMipFilter_Nearest;
    if (f == 0x2702 || f == 0x2703) return DkMipFilter_Linear;
    return DkMipFilter_None;
}
static DkWrapMode wrap(GLint w) { return w == 0x812F ? DkWrapMode_ClampToEdge : w == 0x8370 ? DkWrapMode_MirroredRepeat : w == 0x812D ? DkWrapMode_ClampToBorder : w == 0x2900 ? DkWrapMode_Clamp : DkWrapMode_Repeat; }

static void tex_descriptors(tex *t) {
    if (!t->has_img || t->desc < 0) return;
    if (t->view_dirty) {
        /* the slot may be read by commands not yet done (a draw earlier in this frame, or a frame in flight):
         * the new view goes to a new slot, the old one is released when those frames are done */
        if (t->drawn_seq && t->drawn_seq - 1 >= done_seq && t->used != 2) {
            int d = desc_alloc();
            if (d >= 0) { free_later((alloc_t){0}, t->desc); t->desc = d; }
            else LOG("out of image descriptors: rewriting slot %d in use\n", t->desc);
        }
        DkImageView v;
        dkImageViewDefaults(&v, &t->img);
        memcpy(v.swizzle, t->swz, sizeof v.swizzle);
        int lv = t->uploaded ? t->uploaded : 1;
        if (t->max_level >= 0 && t->max_level + 1 < lv) lv = t->max_level + 1;
        if (t->bad_level && t->bad_level < lv) lv = t->bad_level;
        /* a render target: the levels rendered into or made by glGenerateMipmap (it used to show all of them:
         * levels never written showed garbage wherever the sampler went below level 0, 12-13) */
        v.mipLevelCount = (uint8_t)lv;
        dkImageDescriptorInitialize(&img_desc[t->desc], &v, false, false);
        t->view_dirty = 0;
        t->drawn_seq = 0;
        desc_dirty = 1;
    }
    if (t->smp_dirty) {
        smp_key k = {t->min_f, t->mag_f, t->wrap_s, t->wrap_t, t->aniso > 1 ? t->aniso : 1, lod_bias};
        int i = 0;
        while (i < nsmp_keys && memcmp(&smp_keys[i], &k, sizeof k)) i++;
        if (i == nsmp_keys) {
            if (nsmp_keys == MAXDESC) { LOG("out of sampler descriptors\n"); i = 0; }
            else {
                DkSampler sm;
                dkSamplerDefaults(&sm);
                sm.minFilter = filt(k.min_f);
                sm.magFilter = filt(k.mag_f);
                sm.mipFilter = mipf(k.min_f);
                sm.wrapMode[0] = wrap(k.wrap_s);
                sm.wrapMode[1] = wrap(k.wrap_t);
                sm.maxAnisotropy = k.aniso;
                sm.lodBias = k.bias;
                dkSamplerDescriptorInitialize(&smp_desc[i], &sm);
                smp_keys[nsmp_keys++] = k;
                desc_dirty = 1;
            }
        }
        t->smp = i;
        t->smp_dirty = 0;
    }
}

static int log2i(int v) { int l = 0; while (v > 1) { v >>= 1; l++; } return l; }

static void tex_make(tex *t, DkImageFormat fmt, int w, int h, int rt) {
    if (t->has_img) st_remake++; else st_new++;
    tex_total++;
    int remade = t->has_img;
    if (t->has_img) { free_later(t->mem, 0); t->has_img = 0; }
    t->fmt = fmt; t->w = w; t->h = h; t->rt = rt;
    t->written = 0;
    t->levels = log2i(w > h ? w : h) + 1;
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.format = fmt;
    lm.dimensions[0] = (uint32_t)w; lm.dimensions[1] = (uint32_t)h;
    lm.mipLevels = (uint32_t)t->levels;
    /* render targets without hardware compression: compressed images take a special memory kind (see rb_heaps),
     * and these share their heaps with ordinary textures */
    lm.flags = rt ? DkImageFlags_UsageRender | DkImageFlags_Usage2DEngine : 0;
    /* the tile height (GOBs) fitted to level 0, not deko3d's default of 1.5 x its height: deko3d places the levels
     * (calcLevelOffset) with level 0's tile height shrunk to fit, but copies into level 0 with the unshrunk one
     * (ImageInfo::fromImageView adjusts it only for mipLevelOffset > 0). On the console a 32x32 BC3 texture
     * (8 rows of blocks: 2-GOB tiles for 1 GOB of rows, 2 tiles wide) had level 1 over the right half of level 0:
     * the dust particles' garbage (12-09 dumps, bytes 512..767 = level 1's 256). */
    {
        uint32_t rows = (uint32_t)h, bc = fmt == DkImageFormat_RGB_BC1 || fmt == DkImageFormat_RGBA_BC1 ||
                                         fmt == DkImageFormat_RGBA_BC2 || fmt == DkImageFormat_RGBA_BC3;
        if (bc) rows = (rows + 3) / 4;
        uint32_t gobs = (rows + 7) / 8;
        lm.flags |= DkImageFlags_CustomTileSize;
        lm.tileSize = gobs >= 16 ? DkTileSize_SixteenGobs : gobs >= 8 ? DkTileSize_EightGobs : gobs >= 4 ? DkTileSize_FourGobs :
                      gobs >= 2 ? DkTileSize_TwoGobs : DkTileSize_OneGob;
    }
    dkImageLayoutInitialize(&t->layout, &lm);
    uint32_t sz = (uint32_t)dkImageLayoutGetSize(&t->layout), al = dkImageLayoutGetAlignment(&t->layout);
    /* tex_pad (dkgl.cfg): a free guard after each texture; the console's dust textures (32x32/64x64 BC, made one
     * after another) read garbage at level 0 only, the start of their memory, as if the one before ran past its end */
    if (!alloc_in(&img_heaps, 128 << 20, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, sz + (uint32_t)opt_tex_pad, al, &t->mem)) {
        LOG("texture %dx%d: out of memory\n", w, h);
        return;
    }
    dkImageInitialize(&t->img, &t->layout, t->mem.h->mb, t->mem.off);
    event("tex_make %dx%d fmt %d rt %d%s: %u bytes at gpu %#llx", w, h, (int)fmt, rt, remade ? " (re-created)" : "", sz,
          (unsigned long long)dkImageGetGpuAddr(&t->img));
    t->has_img = 1;
    t->uploaded = 0;
    t->view_dirty = 1;
    if (t->desc < 0 || (t->desc == 0 && t->used != 2)) t->desc = desc_alloc();
}

/* staging memory for an upload; may submit and wait when it is full */
static int stage(const void *data, uint32_t n, alloc_t *a) {
    if (!stage_heaps) stage_heaps = heap_new(64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
    heap *h = stage_heaps;
    if (n + 256 > h->size) {
        /* bigger than the staging heap: a heap of its own, released with the frame */
        heap *big = heap_new(n + 256, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached);
        if (!big) return 0;
        big->next = h->next; h->next = big;
        h = big;
    }
    for (int pass = 0; pass < 2; pass++) {
        if (span_alloc(h, n, 256, &a->off)) {
            a->h = h; a->size = n;
            memcpy(h->cpu + a->off, data, n);
            free_later(*a, 0);
            return 1;
        }
        flush(1);       /* the GPU has consumed every staged upload: their memory is free again */
    }
    return 0;
}

static void upload(tex *t, int level, int w, int h, const void *data, uint32_t n) {
    alloc_t a;
    if (!t->has_img || !data) return;
    t->written = 1;
    st_levels++;
    ctr_levels++;
#ifdef DKGL_MOCK
    {   /* DKGL_UPLOAD_SUM: a running hash of every uploaded byte (host checks of texture loading changes) */
        static int on = -1;
        static uint64_t h = 1469598103934665603ull;
        static unsigned long cnt;
        if (on < 0) on = getenv("DKGL_UPLOAD_SUM") != NULL;
        if (on) {
            const uint8_t *p = data;
            for (uint32_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
            if (++cnt % 500 == 0) LOG("upload hash after %lu uploads: %016llx\n", cnt, (unsigned long long)h);
        }
    }
#endif
    event("upload level %d %dx%d of %dx%d fmt %d, %u bytes", level, w, h, t->w, t->h, (int)t->fmt, n);
    /* tightly packed rows (rowLength 0): deko3d's copy engine takes any byte pitch; the 32-byte rule is only
     * for the 2D engine (flips), which uploads do not use (deko3d source, dkCmdBufCopyBufferToImage) */
    if (!stage(data, n, &a)) return;
    DkImageView v;
    dkImageViewDefaults(&v, &t->img);
    v.mipLevelOffset = (uint8_t)level;
    v.mipLevelCount = 1;
    DkCopyBuf src = {a.h->gpu + a.off, 0, 0};
    DkImageRect r = {0, 0, 0, (uint32_t)w, (uint32_t)h, 1};
    dkCmdBufCopyBufferToImage(cmd, &src, &v, &r, 0);
    if (level + 1 > t->uploaded) { t->uploaded = level + 1; t->view_dirty = 1; }
    if (opt_upload_batch && !opt_upload_wait) upload_barrier_pending = 1;
    else dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    /* uploads waited for one by one (upload_wait=1 in dkgl.cfg): how the layer did it while long runs of
     * unwaited copies took the GPU down on the console. That was before the command-chunk fixes (stale chunk tags,
     * byte pitch, vertex-buffer under-reservation); by default an upload now only queues its copy, and the GPU
     * runs it before the draws recorded after it (the barrier above). The staging memory is freed with the frame
     * (stage() waits for the GPU when it is full). */
    /* but not too many at once: every upload's full barrier is a GPU command-list entry of its own, and the
     * channel's ring of entries takes only so many before the GPU has run them (the kickoff failed on the
     * console with thousands of uploads in flight): a wait every 32 uploads */
    if (opt_upload_wait) flush(1);
    else if (!opt_upload_batch) { if (++uploads_unwaited >= 32) flush(1); }
    else if (++uploads_unwaited >= 1024) flush(1);
    else if (uploads_unwaited % 64 == 0) flush(0);
}

static tex *cur_tex(void) { GLuint n = st.tex2d[st.active]; return n && n < MAXOBJ && T[n].used ? &T[n] : NULL; }

void dkgl_GenTextures(GLsizei n, GLuint *o) {
    gen(n, o, 0, T, sizeof *T);
    for (GLsizei i = 0; i < n; i++) {
        tex *t = &T[o[i]];
        memset(t, 0, sizeof *t);
        t->used = 1;
        t->min_f = 0x2702; t->mag_f = 0x2601; t->wrap_s = t->wrap_t = 0x2901; t->max_level = -1; t->aniso = 1;
        t->swz[0] = DkImageSwizzle_Red; t->swz[1] = DkImageSwizzle_Green; t->swz[2] = DkImageSwizzle_Blue; t->swz[3] = DkImageSwizzle_Alpha;
        t->smp_dirty = 1;
    }
}
void dkgl_DeleteTextures(GLsizei n, const GLuint *o) {
    for (GLsizei i = 0; i < n; i++) {
        if (!o[i] || o[i] >= MAXOBJ || !T[o[i]].used) continue;
        tex *t = &T[o[i]];
        st_deleted++;
        free_later(t->has_img ? t->mem : (alloc_t){0}, t->desc);
        memset(t, 0, sizeof *t);
        for (int u = 0; u < 16; u++) if (st.tex2d[u] == o[i]) st.tex2d[u] = 0;
    }
}
void dkgl_BindTexture(GLenum target, GLuint n) { (void)target; st.tex2d[st.active] = n; }
void dkgl_ActiveTexture(GLenum t) { st.active = (int)(t - 0x84C0) & 15; }
/* glTexEnvf(TEXTURE_FILTER_CONTROL, TEXTURE_LOD_BIAS): one bias for all units (the game sets the same value on
 * every unit, 0; the launcher's texture smoothing adds 0.5 to it, wn_nx_post.c); a change re-makes the samplers */
void dkgl_TexEnvf(GLenum a, GLenum b, GLfloat c) {
    if (a != 0x8500 || b != 0x8501 || c == lod_bias) return;
    lod_bias = c;
    for (int i = 0; i < MAXOBJ; i++) if (T[i].used) T[i].smp_dirty = 1;
}
void dkgl_PixelStorei(GLenum p, GLint v) { if (p == 0x0CF5) st.unpack_align = v; }
void dkgl_TexParameteri(GLenum target, GLenum p, GLint v) {
    (void)target;
    tex *t = cur_tex();
    if (!t) return;
    if (getenv("DKGL_FMTLOG")) fprintf(stderr, "[fmt] TexParameteri %#x %#x\n", p, v);
    GLint *f = p == 0x2801 ? &t->min_f : p == 0x2800 ? &t->mag_f : p == 0x2802 ? &t->wrap_s : p == 0x2803 ? &t->wrap_t : p == 0x813D ? &t->max_level : NULL;
    if (!f || *f == v) return;
    *f = v;
    if (p == 0x813D) t->view_dirty = 1; else t->smp_dirty = 1;
}
void dkgl_TexParameterf(GLenum target, GLenum p, GLfloat v) {
    tex *t = cur_tex();
    if (!t) return;
    if (getenv("DKGL_FMTLOG")) fprintf(stderr, "[fmt] TexParameterf %#x %g\n", p, v);
    if (p == 0x84FE) { if (t->aniso != v) { t->aniso = v; t->smp_dirty = 1; } return; }
    dkgl_TexParameteri(target, p, (GLint)v);
}

static void rgba_from(GLenum fmt, GLenum type, int w, int h, const uint8_t *src, uint8_t *dst) {
    size_t row = (size_t)w * (fmt == 0x1907 || fmt == 0x80E0 ? 3 : 4), a = (size_t)st.unpack_align;
    size_t pitch = (row + a - 1) / a * a;
    (void)type;
    for (int y = 0; y < h; y++) {
        const uint8_t *s = src + (size_t)y * pitch;
        uint8_t *d = dst + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            if (fmt == 0x80E1) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = s[3]; s += 4; }
            else if (fmt == 0x1908) { memcpy(d, s, 4); s += 4; }
            else if (fmt == 0x1907) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255; s += 3; }
            else { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; s += 3; }    /* BGR */
            d += 4;
        }
    }
}

void dkgl_TexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border, GLenum fmt, GLenum type, const void *data) {
    (void)target; (void)border;
    tex *t = cur_tex();
    if (!t) return;
    DkImageFormat df;
    int rt = 0;
    switch (ifmt) {
    case 0x8229: df = DkImageFormat_R8_Unorm; rt = 1; break;          /* R8 */
    case 0x822E: df = DkImageFormat_R32_Float; rt = 1; break;         /* R32F */
    case 0x1909: df = fmt == 0x1909 && type == 0x1403 ? DkImageFormat_R16_Unorm : DkImageFormat_R8_Unorm; break;   /* LUMINANCE */
    default: df = DkImageFormat_RGBA8_Unorm; rt = !data; break;
    }
    if (getenv("DKGL_FMTLOG") && level == 0) fprintf(stderr, "[fmt] ifmt %#x fmt %#x type %#x %dx%d data %d\n", ifmt, fmt, type, w, h, data != NULL);
    if (level == 0 && (!t->has_img || t->w != w || t->h != h || t->fmt != df)) {
        tex_make(t, df, w, h, rt);
        if (ifmt == 0x1909) { t->swz[0] = t->swz[1] = t->swz[2] = DkImageSwizzle_Red; t->swz[3] = DkImageSwizzle_One; }
        t->ifmt = (GLenum)ifmt;
    }
    if (!data) { if (level + 1 > t->uploaded) { t->uploaded = level + 1; t->view_dirty = 1; } return; }
    if (df == DkImageFormat_RGBA8_Unorm) {
        uint8_t *tmp = malloc((size_t)w * h * 4);
        rgba_from(fmt, type, w, h, data, tmp);
        upload(t, level, w, h, tmp, (uint32_t)(w * h * 4));
        free(tmp);
    } else {
        size_t bpp = df == DkImageFormat_R16_Unorm ? 2 : df == DkImageFormat_R32_Float ? 4 : 1;
        size_t row = (size_t)w * bpp, a = (size_t)st.unpack_align, pitch = (row + a - 1) / a * a;
        uint8_t *tmp = malloc(row * (size_t)h);
        for (int y = 0; y < h; y++) memcpy(tmp + y * row, (const uint8_t *)data + y * pitch, row);
        upload(t, level, w, h, tmp, (uint32_t)(row * (size_t)h));
        free(tmp);
    }
}
void dkgl_TexImage1D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLint border, GLenum fmt, GLenum type, const void *data) {
    (void)target;
    dkgl_TexImage2D(0x0DE1, level, ifmt, w, 1, border, fmt, type, data);
}
void dkgl_CompressedTexImage2D(GLenum target, GLint level, GLenum ifmt, GLsizei w, GLsizei h, GLint border, GLsizei n, const void *data) {
    (void)target; (void)border;
    tex *t = cur_tex();
    if (!t) return;
    DkImageFormat df = ifmt == 0x83F0 ? DkImageFormat_RGB_BC1 : ifmt == 0x83F1 ? DkImageFormat_RGBA_BC1 : ifmt == 0x83F2 ? DkImageFormat_RGBA_BC2 : DkImageFormat_RGBA_BC3;
    if (level == 0 && (!t->has_img || t->w != w || t->h != h || t->fmt != df)) { tex_make(t, df, w, h, 0); t->bad_level = 0; }
    /* a level wider or taller than one block but not whole blocks (7x4): the copy would run past the level
     * (it took the GPU down); leave it and everything below out of the view */
    if ((w > 4 && w % 4) || (h > 4 && h % 4)) {
        st_skipped++;
        if (!t->bad_level || level < t->bad_level) { t->bad_level = level; t->view_dirty = 1; }
        return;
    }
    if (t->bad_level && level >= t->bad_level) return;
    upload(t, level, w, h, data, (uint32_t)n);
}
void dkgl_GenerateMipmap(GLenum target) {
    (void)target;
    tex *t = cur_tex();
    if (!t || !t->has_img || !t->rt) return;
    for (int l = 1; l < t->levels; l++) {
        DkImageView s, d;
        dkImageViewDefaults(&s, &t->img); s.mipLevelOffset = (uint8_t)(l - 1); s.mipLevelCount = 1;
        dkImageViewDefaults(&d, &t->img); d.mipLevelOffset = (uint8_t)l; d.mipLevelCount = 1;
        int sw = t->w >> (l - 1), sh = t->h >> (l - 1), dw = t->w >> l, dh = t->h >> l;
        DkImageRect sr = {0, 0, 0, (uint32_t)(sw ? sw : 1), (uint32_t)(sh ? sh : 1), 1};
        DkImageRect dr = {0, 0, 0, (uint32_t)(dw ? dw : 1), (uint32_t)(dh ? dh : 1), 1};
        upload_barrier(); dkCmdBufBlitImage(cmd, &s, &sr, &d, &dr, DkBlitFlag_FilterLinear, 0);
    }
    t->uploaded = t->levels;
    t->view_dirty = 1;
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
}

/* ---------------------------------------------------------------- buffers */
void dkgl_GenBuffers(GLsizei n, GLuint *o) { gen(n, o, 1, B, sizeof *B); }
void dkgl_DeleteBuffers(GLsizei n, const GLuint *o) {
    for (GLsizei i = 0; i < n; i++) {
        if (!o[i] || o[i] >= MAXOBJ || !B[o[i]].used) continue;
        if (B[o[i]].mem.h) free_later(B[o[i]].mem, 0);
        memset(&B[o[i]], 0, sizeof B[0]);
        if (st.array_buf == o[i]) st.array_buf = 0;
        if (st.elem_buf == o[i]) st.elem_buf = 0;
    }
}
void dkgl_BindBuffer(GLenum t, GLuint b) { if (t == 0x8892) st.array_buf = b; else if (t == 0x8893) st.elem_buf = b; }
/* counters for the diagnostics (wn_nx_diag.c): draws, texture levels uploaded, buffer uploads and their bytes */
void dkgl_counters(uint64_t out[4]) { out[0] = ctr_draws; out[1] = ctr_levels; out[2] = ctr_bufs; out[3] = ctr_buf_bytes; }
void dkgl_BufferData(GLenum t, GLsizeiptr n, const void *d, GLenum usage) {
    ctr_bufs++; ctr_buf_bytes += (uint64_t)n;

    (void)usage;
    GLuint name = t == 0x8892 ? st.array_buf : st.elem_buf;
    if (!name || name >= MAXOBJ) return;
    buf *b = &B[name];
    b->used = 1;
    if (b->mem.h) free_later(b->mem, 0);
    memset(&b->mem, 0, sizeof b->mem);
    if (n <= 0) { b->size = 0; return; }
    if (!alloc_in(&buf_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, (uint32_t)n, 256, &b->mem)) {
        LOG("buffer of %ld bytes: out of memory\n", (long)n);
        return;
    }
    b->size = (uint32_t)n;
    b->cpu = b->mem.h->cpu + b->mem.off;
    b->gpu = b->mem.h->gpu + b->mem.off;
    event("buffer %u (%#x) %ld bytes at gpu %#llx", name, t, (long)n, (unsigned long long)b->gpu);
    if (d) memcpy(b->cpu, d, (size_t)n);
    if (t == 0x8893) gpu.elem_buf = 0;
    gpu.nattr = -1;     /* vertex buffer addresses changed */
}

/* ---------------------------------------------------------------- vertex arrays */
void dkgl_EnableVertexAttribArray(GLuint i) { if (i < 16) st.va[i].on = 1; }
void dkgl_DisableVertexAttribArray(GLuint i) { if (i < 16) st.va[i].on = 0; }
void dkgl_VertexAttribPointer(GLuint i, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *p) {
    if (i >= 16) return;
    st.va[i].buf = st.array_buf; st.va[i].off = (intptr_t)p; st.va[i].size = size; st.va[i].type = type;
    st.va[i].norm = norm; st.va[i].stride = stride;
}

/* ---------------------------------------------------------------- shaders, programs */
GLuint dkgl_CreateShader(GLenum type) { GLuint n; gen(1, &n, 2, S, sizeof *S); S[n].type = type; S[n].src = NULL; return n; }
void dkgl_DeleteShader(GLuint s) { if (s && s < MAXOBJ) { free(S[s].src); memset(&S[s], 0, sizeof S[0]); } }
void dkgl_ShaderSource(GLuint s, GLsizei n, const GLchar *const *str, const GLint *len) {
    if (!s || s >= MAXOBJ) return;
    size_t tot = 0;
    for (GLsizei i = 0; i < n; i++) tot += len && len[i] >= 0 ? (size_t)len[i] : strlen(str[i]);
    free(S[s].src);
    S[s].src = malloc(tot + 1);
    size_t o = 0;
    for (GLsizei i = 0; i < n; i++) {
        size_t l = len && len[i] >= 0 ? (size_t)len[i] : strlen(str[i]);
        memcpy(S[s].src + o, str[i], l);
        o += l;
    }
    S[s].src[o] = 0;
}
void dkgl_CompileShader(GLuint s) { (void)s; }
GLuint dkgl_CreateProgram(void) { GLuint n; gen(1, &n, 3, P, sizeof *P); return n; }
void dkgl_DeleteProgram(GLuint p) {
    if (!p || p >= MAXOBJ || !P[p].used) return;
    free(P[p].shadow);
    if (P[p].ubo.h) free_later(P[p].ubo, 0);
    memset(&P[p], 0, sizeof P[0]);
}
void dkgl_AttachShader(GLuint p, GLuint s) { if (p && p < MAXOBJ && P[p].nshaders < 4) P[p].shaders[P[p].nshaders++] = s; }
void dkgl_BindAttribLocation(GLuint p, GLuint i, const GLchar *n) { (void)p; (void)i; (void)n; }    /* fixed in the DKSH */

static uint64_t fnv(const char *s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 0x100000001b3ull; }
    return h;
}
void dkgl_LinkProgram(GLuint p) {
    if (!p || p >= MAXOBJ) return;
    prog *g = &P[p];
    const char *vs = NULL, *fs = NULL;
    for (int i = 0; i < g->nshaders; i++) {
        GLuint s = g->shaders[i];
        if (s >= MAXOBJ || !S[s].src) continue;
        if (S[s].type == 0x8B31) vs = S[s].src; else fs = S[s].src;
    }
    g->linked = 0;
    if (!vs || !fs) return;
    uint64_t key = fnv(vs) ^ (fnv(fs) * 31);
    for (int i = 0; i < npt; i++) {
        if (pt[i].key != key || !pt[i].ok) continue;
        g->vs = pt[i].vs; g->fs = pt[i].fs; g->key = key; g->fs_hash = fnv(fs); g->var = pt[i].var; g->nvar = pt[i].nvar;
        g->ubo_size = (pt[i].ubo_size + DK_UNIFORM_BUF_ALIGNMENT - 1) & ~(uint32_t)(DK_UNIFORM_BUF_ALIGNMENT - 1);
        g->nuni = (int)pt[i].nuni; g->nsmp = (int)pt[i].nsmp;
        g->uni = pt[i].uni; g->smp_name = pt[i].smp;
        free(g->shadow);
        g->shadow = calloc(1, g->ubo_size + 16);
        if (g->ubo.h) free_later(g->ubo, 0);
        memset(&g->ubo, 0, sizeof g->ubo);
        if (g->ubo_size) alloc_in(&buf_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, g->ubo_size, DK_UNIFORM_BUF_ALIGNMENT, &g->ubo);
        g->dirty_lo = 0; g->dirty_hi = g->ubo_size;
        g->linked = 1;
        return;
    }
    LOG("program %u: no precompiled shaders (key %016llx)\n", p, (unsigned long long)key);
}
void dkgl_UseProgram(GLuint p) { st.prog = p; }
GLint dkgl_GetUniformLocation(GLuint p, const GLchar *name) {
    if (!p || p >= MAXOBJ || !P[p].linked) return -1;
    for (int i = 0; i < P[p].nuni; i++) if (!strcmp(P[p].uni[i].name, name)) return i;
    for (int i = 0; i < P[p].nsmp; i++) if (!strcmp(P[p].smp_name[i], name)) return 1000 + i;
    return -1;
}
GLint dkgl_GetAttribLocation(GLuint p, const GLchar *name) { (void)p; (void)name; return -1; }
void dkgl_GetShaderiv(GLuint s, GLenum pname, GLint *out) { (void)s; *out = pname == 0x8B81 ? 1 : 0; }      /* COMPILE_STATUS */
void dkgl_GetProgramiv(GLuint p, GLenum pname, GLint *out) {
    *out = pname == 0x8B82 ? (p && p < MAXOBJ && P[p].linked) : 0;                                         /* LINK_STATUS */
}
void dkgl_GetShaderInfoLog(GLuint s, GLsizei m, GLsizei *l, GLchar *o) { (void)s; if (l) *l = 0; if (m > 0) o[0] = 0; }
void dkgl_GetProgramInfoLog(GLuint s, GLsizei m, GLsizei *l, GLchar *o) { (void)s; if (l) *l = 0; if (m > 0) o[0] = 0; }

static prog *cur_prog(void) { return st.prog && st.prog < MAXOBJ && P[st.prog].linked ? &P[st.prog] : NULL; }
static void uni_write(prog *g, GLint loc, const void *data, uint32_t bytes) {
    uni_t *u = &g->uni[loc];
    if (u->off + bytes > g->ubo_size) bytes = g->ubo_size - u->off;
    if (!memcmp(g->shadow + u->off, data, bytes)) return;
    memcpy(g->shadow + u->off, data, bytes);
    if (u->off < g->dirty_lo) g->dirty_lo = u->off;
    if (u->off + bytes > g->dirty_hi) g->dirty_hi = u->off + bytes;
}
void dkgl_Uniform1f(GLint loc, GLfloat v) {
    prog *g = cur_prog();
    if (!g || loc < 0 || loc >= g->nuni) return;
    if (g->uni[loc].type == 6) { int32_t i = (int32_t)v; uni_write(g, loc, &i, 4); } else uni_write(g, loc, &v, 4);
}
void dkgl_Uniform1i(GLint loc, GLint v) {
    prog *g = cur_prog();
    if (!g || loc < 0) return;
    if (loc >= 1000) { if (loc - 1000 < g->nsmp && loc - 1000 < 16) g->smp_unit[loc - 1000] = v; return; }
    if (loc >= g->nuni) return;
    if (g->uni[loc].type == 6) uni_write(g, loc, &v, 4); else { float f = (float)v; uni_write(g, loc, &f, 4); }
}
void dkgl_Uniform1iv(GLint loc, GLsizei n, const GLint *v) {
    for (GLsizei i = 0; i < n; i++) dkgl_Uniform1i(loc + i, v[i]);
}
void dkgl_Uniform4fv(GLint loc, GLsizei n, const GLfloat *v) {
    prog *g = cur_prog();
    if (!g || loc < 0 || loc >= g->nuni) return;
    uni_t *u = &g->uni[loc];
    uint32_t cnt = (uint32_t)n < u->count ? (uint32_t)n : u->count;
    if (u->type == 4 || u->count > 1) uni_write(g, loc, v, cnt * 16);
    else uni_write(g, loc, v, u->type == 3 ? 12 : u->type == 2 ? 8 : 4);
}
void dkgl_UniformMatrix4fv(GLint loc, GLsizei n, GLboolean tr, const GLfloat *v) {
    prog *g = cur_prog();
    if (!g || loc < 0 || loc >= g->nuni) return;
    uint32_t cnt = (uint32_t)n < g->uni[loc].count ? (uint32_t)n : g->uni[loc].count;
    if (!tr) { uni_write(g, loc, v, cnt * 64); return; }
    float *t = malloc(cnt * 64);
    for (uint32_t k = 0; k < cnt; k++)
        for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) t[k * 16 + c * 4 + r] = v[k * 16 + r * 4 + c];
    uni_write(g, loc, t, cnt * 64);
    free(t);
}

/* ---------------------------------------------------------------- framebuffers */
void dkgl_GenFramebuffers(GLsizei n, GLuint *o) { gen(n, o, 4, F, sizeof *F); }
void dkgl_DeleteFramebuffers(GLsizei n, const GLuint *o) { for (GLsizei i = 0; i < n; i++) if (o[i] && o[i] < MAXOBJ) memset(&F[o[i]], 0, sizeof F[0]); }
void dkgl_GenRenderbuffers(GLsizei n, GLuint *o) { gen(n, o, 5, R, sizeof *R); }
void dkgl_DeleteRenderbuffers(GLsizei n, const GLuint *o) {
    for (GLsizei i = 0; i < n; i++) {
        if (!o[i] || o[i] >= MAXOBJ) continue;
        if (R[o[i]].has_img) free_later(R[o[i]].mem, 0);
        memset(&R[o[i]], 0, sizeof R[0]);
    }
}
void dkgl_BindFramebuffer(GLenum t, GLuint f) {
    if (t == 0x8CA8 || f == st.fb) return;     /* READ_FRAMEBUFFER: only glReadPixels of the window is supported */
    /* finish rendering into the old target before it is sampled */
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    st.fb = f;
    event("framebuffer %u", f);
    gpu.rt = gpu.viewport = gpu.raster = 1;
}
void dkgl_BindRenderbuffer(GLenum t, GLuint r) { (void)t; st.rb = r; }
void dkgl_RenderbufferStorage(GLenum t, GLenum fmt, GLsizei w, GLsizei h) {
    (void)t; (void)fmt;
    if (!st.rb || st.rb >= MAXOBJ) return;
    rbo *r = &R[st.rb];
    if (r->has_img) free_later(r->mem, 0);
    DkImageLayoutMaker lm;
    dkImageLayoutMakerDefaults(&lm, dev);
    lm.format = DkImageFormat_Z24S8;
    lm.flags = DkImageFlags_UsageRender | DkImageFlags_HwCompression;
    lm.dimensions[0] = (uint32_t)w; lm.dimensions[1] = (uint32_t)h;
    dkImageLayoutInitialize(&r->layout, &lm);
    if (!alloc_in(&rb_heaps, 128 << 20, DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image, (uint32_t)dkImageLayoutGetSize(&r->layout),
                  dkImageLayoutGetAlignment(&r->layout), &r->mem)) return;
    dkImageInitialize(&r->img, &r->layout, r->mem.h->mb, r->mem.off);
    r->has_img = 1; r->w = w; r->h = h;
}
void dkgl_FramebufferTexture2D(GLenum t, GLenum att, GLenum tt, GLuint tex_, GLint level) {
    (void)t; (void)att; (void)tt;
    if (!st.fb || st.fb >= MAXOBJ) return;
    if (F[st.fb].color != tex_ || F[st.fb].level != level) gpu.rt = 1;
    F[st.fb].color = tex_; F[st.fb].level = level;
}
void dkgl_FramebufferRenderbuffer(GLenum t, GLenum att, GLenum rt, GLuint r) {
    (void)t; (void)att; (void)rt;
    if (!st.fb || st.fb >= MAXOBJ) return;
    if (F[st.fb].depth_rb != r) gpu.rt = 1;
    F[st.fb].depth_rb = r;
}

/* ---------------------------------------------------------------- render state */
void dkgl_Enable(GLenum c) {
    if (getenv("DKGL_FMTLOG")) fprintf(stderr, "[fmt] Enable %#x\n", c);
    switch (c) {
    case 0x0B71: st.depth_test = 1; gpu.depthstate = 1; break;
    case 0x0B44: st.cull = 1; gpu.raster = 1; break;
    case 0x0BE2: st.blend = 1; gpu.colorstate = 1; break;
    case 0x0C11: st.scissor_test = 1; gpu.viewport = 1; break;
    }
}
void dkgl_Disable(GLenum c) {
    switch (c) {
    case 0x0B71: st.depth_test = 0; gpu.depthstate = 1; break;
    case 0x0B44: st.cull = 0; gpu.raster = 1; break;
    case 0x0BE2: st.blend = 0; gpu.colorstate = 1; break;
    case 0x0C11: st.scissor_test = 0; gpu.viewport = 1; break;
    }
}
void dkgl_DepthFunc(GLenum f) { if (st.depth_func != f) { st.depth_func = f; gpu.depthstate = 1; } }
void dkgl_DepthMask(GLboolean m) { if (st.depth_write != m) { st.depth_write = m; gpu.depthstate = 1; } }
void dkgl_CullFace(GLenum f) { if (st.cull_face != f) { st.cull_face = f; gpu.raster = 1; } }
void dkgl_BlendFunc(GLenum s, GLenum d) { if (st.blend_src != s || st.blend_dst != d) { st.blend_src = s; st.blend_dst = d; gpu.blendstate = 1; } }
void dkgl_BlendEquation(GLenum e) { if (st.blend_eq != e) { st.blend_eq = e; gpu.blendstate = 1; } }
void dkgl_Viewport(GLint x, GLint y, GLsizei w, GLsizei h) { st.vp[0] = x; st.vp[1] = y; st.vp[2] = w; st.vp[3] = h; gpu.viewport = 1; }
void dkgl_Scissor(GLint x, GLint y, GLsizei w, GLsizei h) { st.sc[0] = x; st.sc[1] = y; st.sc[2] = w; st.sc[3] = h; gpu.viewport = 1; }
void dkgl_ClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { st.clear[0] = r; st.clear[1] = g; st.clear[2] = b; st.clear[3] = a; }

static DkCompareOp cmpop(GLenum f) { return (DkCompareOp)(f - 0x0200 + 1); }       /* NEVER..ALWAYS in the same order */
static DkBlendFactor bf(GLenum f) {
    switch (f) {
    case 0: return DkBlendFactor_Zero;
    case 1: return DkBlendFactor_One;
    case 0x0300: return DkBlendFactor_SrcColor;
    case 0x0301: return DkBlendFactor_InvSrcColor;
    case 0x0302: return DkBlendFactor_SrcAlpha;
    case 0x0303: return DkBlendFactor_InvSrcAlpha;
    case 0x0304: return DkBlendFactor_DstAlpha;
    case 0x0305: return DkBlendFactor_InvDstAlpha;
    case 0x0306: return DkBlendFactor_DstColor;
    case 0x0307: return DkBlendFactor_InvDstColor;
    default: return DkBlendFactor_One;
    }
}

static int acquire_image(void);
/* the current target and its size; returns whether it is a framebuffer object */
static int target(DkImageView *cv, DkImageView *dv, int *has_depth, int *w, int *h) {
    if (!st.fb) {
        check_queue("acquire");
        /* with MSAA the frame is drawn into ms_color and the swapchain image is needed only for the resolve at the
         * swap: acquired there (the acquire talks to the display service - 12-10 diagnostics: 4.7% of the render
         * thread's first phase, which the logic thread waits for) */
        if (swap_slot < 0 && !ms_on) swap_slot = acquire_image();
        dkImageViewDefaults(cv, ms_on ? &ms_color : &swap_img[swap_slot]);
        dkImageViewDefaults(dv, ms_on ? &ms_depth : &depth_img);
        *has_depth = 1; *w = win_w; *h = win_h;
        return 0;
    }
    fbo *f = &F[st.fb];
    tex *t = f->color && f->color < MAXOBJ ? &T[f->color] : NULL;
    rbo *r = f->depth_rb && f->depth_rb < MAXOBJ && R[f->depth_rb].has_img ? &R[f->depth_rb] : NULL;
    *w = *h = 0;
    if (t && t->has_img) {
        t->written = 1;
        if (f->level + 1 > t->uploaded) { t->uploaded = f->level + 1; t->view_dirty = 1; }
        dkImageViewDefaults(cv, &t->img);
        cv->mipLevelOffset = (uint8_t)f->level; cv->mipLevelCount = 1;
        *w = t->w >> f->level; *h = t->h >> f->level;
    } else cv->pImage = NULL;
    *has_depth = r != NULL;
    if (r) { dkImageViewDefaults(dv, &r->img); if (!*w) { *w = r->w; *h = r->h; } }
    return 1;
}

static int tgt_w, tgt_h;
int dkgl_pass_timing;
int dkgl_pass_programs;     /* also at every program change: GPU time by shader (the timestamps themselves cost GPU time) */
static void pass_mark(const char *name);
static void pass_mark_k(int key);
static int pass_key_of(const char *name);
static void capture_frame(void), capture_write(void);

static void bind_target(void) {
    DkImageView cv, dv;
    int hd;
    target(&cv, &dv, &hd, &tgt_w, &tgt_h);
    const DkImageView *c[1] = {&cv};
    if (dkgl_pass_timing) {
        char nm[32];
        if (!st.fb) snprintf(nm, sizeof nm, "window");
        else snprintf(nm, sizeof nm, "%dx%d%s%s", tgt_w, tgt_h, cv.pImage ? "" : " depth-only", cv.pImage && !hd ? " colour-only" : "");
        pass_mark(nm);
    }
    dkCmdBufBindRenderTargets(cmd, cv.pImage ? c : NULL, cv.pImage ? 1 : 0, hd ? &dv : NULL);
    int ms = ms_on && !st.fb;
    if (ms != ms_bound) {      /* the rasteriser's sample count follows the target */
        DkMultisampleState m;
        dkMultisampleStateDefaults(&m);
        if (ms) {
            static const DkSampleLocation loc[4] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
            m.mode = m.rasterizerMode = DkMsMode_4x;
            dkMultisampleStateSetLocations(&m, loc, 4);
        }
        dkCmdBufBindMultisampleState(cmd, &m);
        ms_bound = ms;
    }
}

/* the multisampled window into the swapchain image (before it is read or presented) */
static void ms_resolve(void) {
    if (!ms_on || swap_slot < 0) return;
    DkImageView src, mid, dst;
    dkImageViewDefaults(&src, &ms_color);
    dkImageViewDefaults(&mid, &ms_resolved);
    dkImageViewDefaults(&dst, &swap_img[swap_slot]);
    dkCmdBufBarrier(cmd, DkBarrier_Fragments, DkInvalidateFlags_Image);
    if (dkgl_resolve_direct && opt_resolve_direct) {
        upload_barrier(); dkCmdBufResolveImage(cmd, &src, &dst);
        dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
        return;
    }
    upload_barrier(); dkCmdBufResolveImage(cmd, &src, &mid);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    DkImageRect r = {0, 0, 0, (uint32_t)win_w, (uint32_t)win_h, 1};
    dkCmdBufCopyImage(cmd, &mid, &r, &dst, &r, 0);
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
}

static void flush_state(void) {
    upload_barrier();
    if (gpu.rt) { bind_target(); gpu.rt = 0; gpu.viewport = 1; gpu.raster = 1; }
    if (gpu.viewport) {
        DkViewport v = {(float)st.vp[0], (float)st.vp[1], (float)st.vp[2], (float)st.vp[3], 0.0f, 1.0f};
        dkCmdBufSetViewports(cmd, 0, &v, 1);
        DkScissor s;
        if (st.scissor_test) {
            s = (DkScissor){(uint32_t)(st.sc[0] > 0 ? st.sc[0] : 0), (uint32_t)(st.sc[1] > 0 ? st.sc[1] : 0), (uint32_t)st.sc[2], (uint32_t)st.sc[3]};
        } else s = (DkScissor){0, 0, 16384, 16384};
        dkCmdBufSetScissors(cmd, 0, &s, 1);
        gpu.viewport = 0;
    }
    if (gpu.raster) {
        DkRasterizerState r;
        dkRasterizerStateDefaults(&r);
        r.cullMode = !st.cull ? DkFace_None : st.cull_face == 0x0404 ? DkFace_Front : st.cull_face == 0x0405 ? DkFace_Back : DkFace_FrontAndBack;
        r.frontFace = DkFrontFace_CCW;
        dkCmdBufBindRasterizerState(cmd, &r);
        gpu.raster = 0;
    }
    if (gpu.depthstate) {
        DkDepthStencilState d;
        dkDepthStencilStateDefaults(&d);
        d.depthTestEnable = st.depth_test;
        d.depthWriteEnable = st.depth_test && st.depth_write;
        d.depthCompareOp = cmpop(st.depth_func);
        dkCmdBufBindDepthStencilState(cmd, &d);
        gpu.depthstate = 0;
    }
    if (gpu.colorstate) {
        DkColorState c;
        dkColorStateDefaults(&c);
        dkColorStateSetBlendEnable(&c, 0, st.blend);
        dkCmdBufBindColorState(cmd, &c);
        gpu.colorstate = 0;
    }
    if (gpu.blendstate) {
        DkBlendState b;
        dkBlendStateDefaults(&b);
        DkBlendOp op = st.blend_eq == 0x800A ? DkBlendOp_Sub : st.blend_eq == 0x800B ? DkBlendOp_RevSub : st.blend_eq == 0x8007 ? DkBlendOp_Min : st.blend_eq == 0x8008 ? DkBlendOp_Max : DkBlendOp_Add;
        dkBlendStateSetOps(&b, op, op);
        dkBlendStateSetFactors(&b, bf(st.blend_src), bf(st.blend_dst), bf(st.blend_src), bf(st.blend_dst));
        dkCmdBufBindBlendStates(cmd, 0, &b, 1);
        gpu.blendstate = 0;
    }
}

void dkgl_Clear(GLbitfield m) {
    flush_state();
    if ((m & 0x4000) && (!st.fb || (F[st.fb].color && T[F[st.fb].color].has_img))) dkCmdBufClearColor(cmd, 0, DkColorMask_RGBA, st.clear);
    if (m & 0x0100) dkCmdBufClearDepthStencil(cmd, true, 1.0f, 0xff, 0);
}

/* ---------------------------------------------------------------- draws */
static int vtx_format(GLint size, GLenum type, GLboolean norm, DkVtxAttribSize *s, DkVtxAttribType *t) {
    static const DkVtxAttribSize f32[] = {0, DkVtxAttribSize_1x32, DkVtxAttribSize_2x32, DkVtxAttribSize_3x32, DkVtxAttribSize_4x32};
    static const DkVtxAttribSize u8[] = {0, DkVtxAttribSize_1x8, DkVtxAttribSize_2x8, DkVtxAttribSize_3x8, DkVtxAttribSize_4x8};
    static const DkVtxAttribSize u16[] = {0, DkVtxAttribSize_1x16, DkVtxAttribSize_2x16, DkVtxAttribSize_3x16, DkVtxAttribSize_4x16};
    if (size < 1 || size > 4) return 0;
    switch (type) {
    case 0x1406: *s = f32[size]; *t = DkVtxAttribType_Float; return 4 * size;
    case 0x1401: *s = u8[size]; *t = norm ? DkVtxAttribType_Unorm : DkVtxAttribType_Uscaled; return size;
    case 0x1400: *s = u8[size]; *t = norm ? DkVtxAttribType_Snorm : DkVtxAttribType_Sscaled; return size;
    case 0x1403: *s = u16[size]; *t = norm ? DkVtxAttribType_Unorm : DkVtxAttribType_Uscaled; return 2 * size;
    case 0x1402: *s = u16[size]; *t = norm ? DkVtxAttribType_Snorm : DkVtxAttribType_Sscaled; return 2 * size;
    }
    return 0;
}

static int prepare_draw(void) {
    prog *g = cur_prog();
    if (!g) return 0;
    flush_state();
    /* textures: the program's samplers take the textures of their units */
    DkResHandle th[16];
    int nt = g->nsmp < 16 ? g->nsmp : 16;
#ifdef DKGL_MOCK
    {   /* debugging (mock): DKGL_DUMPPROG=<key>: dump the frame after the first one that draws with that program */
        static uint64_t want = 1, hit; static char buf[32];
        if (want == 1) { want = getenv("DKGL_DUMPPROG") ? strtoull(getenv("DKGL_DUMPPROG"), NULL, 16) : 0; }
        if (want && !hit && g->key == want) { hit = seq + 1; snprintf(buf, sizeof buf, "%llu", (unsigned long long)hit); setenv("DKGL_DUMP", buf, 1); fprintf(stderr, "[dump] program seen in frame %llu\n", (unsigned long long)seq); }
    }
    if (getenv("DKGL_DUMP") && seq == (uint64_t)atol(getenv("DKGL_DUMP"))) {
        fprintf(stderr, "[dump] draw prog %u key %016llx samplers %d fb %u vp %d %d\n", st.prog, (unsigned long long)g->key, g->nsmp, (unsigned)st.fb, st.vp[2], st.vp[3]);
        for (int k = 0; k < g->nuni; k++) {
            const float *f = (const float *)(g->shadow + g->uni[k].off);
            if (g->uni[k].type == 6) fprintf(stderr, "[dump]   %s = %d\n", g->uni[k].name, *(const int *)f);
            else fprintf(stderr, "[dump]   %s = %g %g %g %g\n", g->uni[k].name, f[0], f[1], f[2], f[3]);
        }
    }
#endif
    int wd = 0;
    if (wd_state && g->nvar) {
        if (wd_state == 1) {
            char p[300];
            snprintf(p, sizeof p, "%s/info.txt", wd_dir);
            wd_f = fopen(p, "w");
            wd_state = 2; wd_seq = seq;
        }
        if (wd_state == 2 && seq == wd_seq && wd_f) {
            wd = 1;
            fprintf(wd_f, "draw frame %llu program %016llx variant %d of %d, %d uniforms, %d samplers, lod bias %g, viewport %d %d %d %d\n",
                    (unsigned long long)seq, (unsigned long long)g->key, dbg_variant, g->nvar, g->nuni, g->nsmp, lod_bias, st.vp[0], st.vp[1], st.vp[2], st.vp[3]);
            for (int k = 0; k < g->nuni; k++) {
                const float *f = (const float *)(g->shadow + g->uni[k].off);
                if (g->uni[k].type == 6) fprintf(wd_f, "  %s = %d\n", g->uni[k].name, *(const int *)f);
                else if (g->uni[k].type == 5) fprintf(wd_f, "  %s = %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g\n", g->uni[k].name, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11], f[12], f[13], f[14], f[15]);
                else fprintf(wd_f, "  %s = %g %g %g %g\n", g->uni[k].name, f[0], f[1], f[2], f[3]);
            }
        } else if (wd_state == 2 && seq != wd_seq) wd_state = 3;
    }
    for (int i = 0; i < nt; i++) {
        int unit = g->smp_unit[i] & 15;
        GLuint n = st.tex2d[unit];
        tex *t = n && n < MAXOBJ && T[n].used && T[n].has_img ? &T[n] : NULL;
        if (t) { tex_descriptors(t); t->drawn_seq = seq + 1; }
        if (wd) {
            fprintf(wd_f, "  sampler %s unit %d tex %u %dx%d fmt %d min %#x mag %#x wrap %#x/%#x maxlev %d levels %d/%d rt %d written %d aniso %g\n", g->smp_name[i], unit, n,
                    t ? t->w : 0, t ? t->h : 0, t ? (int)t->fmt : -1, t ? t->min_f : 0, t ? t->mag_f : 0, t ? t->wrap_s : 0, t ? t->wrap_t : 0,
                    t ? t->max_level : 0, t ? t->uploaded : 0, t ? t->levels : 0, t ? t->rt : 0, t ? t->written : 0, t ? (double)t->aniso : 0.0);
            int have = 0;
            for (int j = 0; j < wd_ntex; j++) have |= wd_tex[j] == n;
            if (t && !have && wd_ntex < 32) wd_tex[wd_ntex++] = n;
        }
#ifdef DKGL_MOCK
        {   /* DKGL_DUMP=<frame>: what each sampler of each draw of that frame reads (host checks) */
            const char *de = getenv("DKGL_DUMP"); long dump = de ? atol(de) : -1;
            if (dump >= 0 && seq == (uint64_t)dump)
                fprintf(stderr, "[dump] %s unit %d tex %u %dx%d fmt %d min %#x mag %#x wrap %#x/%#x maxlev %d levels %d/%d rt %d bias %g\n", g->smp_name[i], unit, n, t ? t->w : 0, t ? t->h : 0, t ? (int)t->fmt : -1,
                        t ? t->min_f : 0, t ? t->mag_f : 0, t ? t->wrap_s : 0, t ? t->wrap_t : 0, t ? t->max_level : 0, t ? t->uploaded : 0, t ? t->levels : 0, t ? t->rt : 0, lod_bias);
        }
#endif
        if (t && t->rt && t->written && mipf(t->min_f) != DkMipFilter_None) {
            /* GL: a mipmapping filter on a texture without its levels (up to GL_TEXTURE_MAX_LEVEL) is incomplete and
             * samples as (0,0,0,1) - as Mesa draws it */
            int need = t->max_level >= 0 && t->max_level + 1 < t->levels ? t->max_level + 1 : t->levels;
            if (t->uploaded < need) {
                if (!t->inc_warned) { t->inc_warned = 1; LOG("texture %u (%dx%d) incomplete: %d of %d levels with a mipmapping filter (%s, program %016llx): (0,0,0,1)\n", n, t->w, t->h, t->uploaded, need, g->smp_name[i], (unsigned long long)g->key); }
                if (incomplete.has_img) { tex_descriptors(&incomplete); t = &incomplete; }
            }
        }
        if (t && t != &incomplete && !t->written) {
            if (!t->rt_warned) { t->rt_warned = 1; LOG("texture %u (%dx%d) sampled before anything was written into it (%s, program %016llx): zeros\n", n, t->w, t->h, g->smp_name[i], (unsigned long long)g->key); }
            if (black.has_img) { tex_descriptors(&black); t = &black; }
        }
        th[i] = t && t->desc >= 0 ? dkMakeTextureHandle((uint32_t)t->desc, (uint32_t)t->smp) : 0;
    }
    if (desc_dirty) { dkCmdBufBarrier(cmd, DkBarrier_None, DkInvalidateFlags_Descriptors); desc_dirty = 0; }
    if (gpu.prog != st.prog) {
        if (dkgl_pass_timing && dkgl_pass_programs) {
            if (!g->pass_k) { char nm[32]; snprintf(nm, sizeof nm, "k%016llx", (unsigned long long)g->key); g->pass_k = pass_key_of(nm) + 1; }
            pass_mark_k(g->pass_k - 1);
        }
        const DkShader *sh[2] = {&g->vs, dbg_variant > 0 && dbg_variant <= g->nvar ? &g->var[dbg_variant - 1] : &g->fs};
        dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2);
        if (g->ubo.h) {
            DkGpuAddr a = g->ubo.h->gpu + g->ubo.off;
            dkCmdBufBindUniformBuffer(cmd, DkStage_Vertex, 0, a, g->ubo_size);
            dkCmdBufBindUniformBuffer(cmd, DkStage_Fragment, 0, a, g->ubo_size);
        }
        gpu.prog = st.prog;
        memset(gpu.tex, 0xff, sizeof gpu.tex);
    }
    if (nt && memcmp(gpu.tex, th, sizeof(DkResHandle) * (size_t)nt)) {
        dkCmdBufBindTextures(cmd, DkStage_Fragment, 0, th, (uint32_t)nt);
        dkCmdBufBindTextures(cmd, DkStage_Vertex, 0, th, (uint32_t)nt);
        memcpy(gpu.tex, th, sizeof(DkResHandle) * (size_t)nt);
    }
    if (g->ubo.h && g->dirty_hi > g->dirty_lo) {
        uint32_t lo = g->dirty_lo & ~3u, hi = (g->dirty_hi + 3) & ~3u;
        for (uint32_t o = lo; o < hi; o += 0x7F00)      /* at most 0x7F00 bytes per push */
            dkCmdBufPushConstants(cmd, g->ubo.h->gpu + g->ubo.off, g->ubo_size, o, hi - o < 0x7F00 ? hi - o : 0x7F00, g->shadow + o);
        g->dirty_lo = g->ubo_size; g->dirty_hi = 0;
    }
    /* vertex attributes: attribute i reads vertex buffer i */
    DkVtxAttribState at[16];
    DkVtxBufferState vb[16];
    DkBufExtents ve[16];
    memset(at, 0, sizeof at); memset(vb, 0, sizeof vb); memset(ve, 0, sizeof ve);
    int na = 0;
    for (int i = 0; i < 16; i++) {
        DkVtxAttribSize s; DkVtxAttribType t;
        int es;
        buf *b = st.va[i].on && st.va[i].buf && st.va[i].buf < MAXOBJ ? &B[st.va[i].buf] : NULL;
        if (!b || !b->mem.h || !(es = vtx_format(st.va[i].size, st.va[i].type, st.va[i].norm, &s, &t))) {
            at[i].isFixed = 1; at[i].size = DkVtxAttribSize_4x32; at[i].type = DkVtxAttribType_Float;
            continue;
        }
        at[i].bufferId = (uint32_t)i; at[i].size = s; at[i].type = t;
        vb[i].stride = (uint32_t)(st.va[i].stride ? st.va[i].stride : es);
        ve[i].addr = b->gpu + (DkGpuAddr)st.va[i].off;
        ve[i].size = b->size > (uint32_t)st.va[i].off ? b->size - (uint32_t)st.va[i].off : 0;
        na = i + 1;
    }
    if (gpu.nattr != na || memcmp(gpu.attr, at, sizeof at)) {
        dkCmdBufBindVtxAttribState(cmd, at, 16);
        memcpy(gpu.attr, at, sizeof at);
    }
    if (na && (gpu.nattr != na || memcmp(gpu.vbs, vb, sizeof vb))) {
        dkCmdBufBindVtxBufferState(cmd, vb, (uint32_t)na);
        memcpy(gpu.vbs, vb, sizeof vb);
    }
    if (na && (gpu.nattr != na || memcmp(gpu.vbe, ve, sizeof ve))) {
        /* unused slots below the last used one point at the first used buffer */
        for (int i = 0; i < na; i++) if (!ve[i].addr) for (int k = 0; k < na; k++) if (ve[k].addr) { ve[i] = ve[k]; break; }
        dkCmdBufBindVtxBuffers(cmd, 0, ve, (uint32_t)na);
        memcpy(gpu.vbe, ve, sizeof ve);
    }
    gpu.nattr = na;
    return 1;
}

void dkgl_DrawElements(GLenum mode, GLsizei count, GLenum type, const void *idx) {
    ctr_draws++;
    if (mode != 0x0004 || !st.elem_buf || st.elem_buf >= MAXOBJ || !B[st.elem_buf].mem.h) return;
    if (!prepare_draw()) return;
    buf *b = &B[st.elem_buf];
    if (gpu.elem_addr != b->gpu) {
        dkCmdBufBindIdxBuffer(cmd, type == 0x1405 ? DkIdxFormat_Uint32 : type == 0x1401 ? DkIdxFormat_Uint8 : DkIdxFormat_Uint16, b->gpu);
        gpu.elem_addr = b->gpu;
    }
    uint32_t isz = type == 0x1405 ? 4 : type == 0x1401 ? 1 : 2;
    dkCmdBufDrawIndexed(cmd, DkPrimitive_Triangles, (uint32_t)count, 1, (uint32_t)((uintptr_t)idx / isz), 0, 0);
}
void dkgl_DrawArrays(GLenum mode, GLint first, GLsizei count) {
    ctr_draws++;
    if (!prepare_draw()) return;
    DkPrimitive p = mode == 0x0005 ? DkPrimitive_TriangleStrip : mode == 0x0006 ? DkPrimitive_TriangleFan : mode == 0x0007 ? DkPrimitive_Quads : DkPrimitive_Triangles;
    dkCmdBufDraw(cmd, p, (uint32_t)count, 1, (uint32_t)first, 0);
}

/* ---------------------------------------------------------------- mouse cursor (the Switch has no system cursor):
 * the game's own cursor (Textures/cursor.dds, a quad per pixel; else the Mesa build's arrow) drawn over the frame before it is resolved and presented, with the 3D engine and
 * two tiny shaders (tools/dk/cursor, <shader dir>/cursor.{vsh,fsh}.dksh) */
static DkShader cursor_sh[2];
static int cursor_ok, cursor_x, cursor_y, cursor_on;
static void cursor_init(const char *dir) {
    for (int i = 0; i < 2; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/cursor.%s.dksh", dir, i ? "fsh" : "vsh");
        FILE *f = fopen(p, "rb");
        if (!f) { LOG("no cursor shader %s\n", p); return; }
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint32_t off;
        if (!span_alloc(code_heap, (uint32_t)n, DK_SHADER_CODE_ALIGNMENT, &off) || fread(code_heap->cpu + off, 1, (size_t)n, f) != (size_t)n) {
            fclose(f); return;
        }
        fclose(f);
        DkShaderMaker m;
        dkShaderMakerDefaults(&m, code_heap->mb, off);
        dkShaderInitialize(&cursor_sh[i], &m);
    }
    cursor_ok = 1;
}
/* window coordinates, top-left origin */
void dkgl_set_cursor(int x, int y, int show) { cursor_x = x; cursor_y = y; cursor_on = show; }
static void bind_target(void);
static void cursor_draw(void) {
    extern int wnx_uinav_rect(float *r) __attribute__((weak));     /* wn_nx_uinav.c: the selected item of a menu */
    float nr[4];
    int frame = wnx_uinav_rect && wnx_uinav_rect(nr);
    if ((!cursor_on && !frame) || !cursor_ok) return;
    static int first = 1;
    if (first) { LOG("cursor shown at %d,%d\n", cursor_x, cursor_y); first = 0; }
    static float v[(32 * 32 + 4) * 6 * 5];
    int n = 0;
    if (frame) {
        float t = win_h / 720.0f * 2.0f, x0 = nr[0] - t, y0 = nr[1] - t, x1 = nr[2] + t, y1 = nr[3] + t;
        const float s[4][4] = {{x0, y0, x1, y0 + t}, {x0, y1 - t, x1, y1}, {x0, y0, x0 + t, y1}, {x1 - t, y0, x1, y1}};
        for (int i = 0; i < 4; i++) {
            const float q[6][2] = {{s[i][0], s[i][1]}, {s[i][2], s[i][1]}, {s[i][2], s[i][3]}, {s[i][0], s[i][1]}, {s[i][2], s[i][3]}, {s[i][0], s[i][3]}};
            for (int c = 0; c < 6; c++) {
                float *o = &v[n++ * 5];
                o[0] = q[c][0] / win_w * 2 - 1; o[1] = 1 - q[c][1] / win_h * 2;
                o[2] = 0.35f; o[3] = 0.95f; o[4] = 0.30f;
            }
        }
    }
    extern const uint8_t *wnx_cursor_image(int *w, int *h, int *hx, int *hy) __attribute__((weak));
    int iw = 0, ih = 0, hx = 0, hy = 0;
    const uint8_t *img = wnx_cursor_image ? wnx_cursor_image(&iw, &ih, &hx, &hy) : NULL;
    if (!cursor_on) {
    } else if (img) {      /* the game's cursor (Textures/cursor.dds): a quad per opaque pixel */
        float k = (float)win_h / 720.0f;
        for (int y = 0; y < ih; y++)
            for (int x = 0; x < iw; x++) {
                const uint8_t *p = img + (y * iw + x) * 4;
                if (p[3] < 96) continue;
                float x0 = cursor_x + (x - hx) * k, y0 = cursor_y + (y - hy) * k, x1 = x0 + k, y1 = y0 + k;
                const float q[6][2] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y0}, {x1, y1}, {x0, y1}};
                for (int c = 0; c < 6; c++) {
                    float *o = &v[n++ * 5];
                    o[0] = q[c][0] / win_w * 2 - 1; o[1] = 1 - q[c][1] / win_h * 2;
                    o[2] = p[0] / 255.0f; o[3] = p[1] / 255.0f; o[4] = p[2] / 255.0f;
                }
            }
    } else {      /* the arrow of the Mesa build: a black triangle, a white one over it */
        float sz = (float)win_h / 720.0f * 1.4f;
        const float arr[2][4] = {{cursor_x - 1.5f * sz, cursor_y - 2.5f * sz, sz * 1.25f, 0.0f}, {(float)cursor_x, (float)cursor_y, sz, 1.0f}};
        for (int t = 0; t < 2; t++) {
            float x = arr[t][0], y = arr[t][1], k = arr[t][2];
            const float q[3][2] = {{x, y}, {x, y + 18 * k}, {x + 12.5f * k, y + 13 * k}};
            for (int c = 0; c < 3; c++) {
                float *o = &v[n++ * 5];
                o[0] = q[c][0] / win_w * 2 - 1; o[1] = 1 - q[c][1] / win_h * 2; o[2] = o[3] = o[4] = arr[t][3];
            }
        }
    }
    alloc_t a;
    uint32_t bytes = (uint32_t)(n * 5 * sizeof(float));
    if (!n || !alloc_in(&buf_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, bytes, 256, &a)) return;
    memcpy(a.h->cpu + a.off, v, bytes);
    /* the window as the target, plain state; the game's state is bound again for the next frame */
    GLuint fb = st.fb;
    st.fb = 0;
    bind_target();
    st.fb = fb;
    DkViewport vp = {0, 0, (float)win_w, (float)win_h, 0.0f, 1.0f};
    dkCmdBufSetViewports(cmd, 0, &vp, 1);
    DkScissor sc = {0, 0, 16384, 16384};
    dkCmdBufSetScissors(cmd, 0, &sc, 1);
    DkRasterizerState r; dkRasterizerStateDefaults(&r); r.cullMode = DkFace_None;
    dkCmdBufBindRasterizerState(cmd, &r);
    DkDepthStencilState d; dkDepthStencilStateDefaults(&d); d.depthTestEnable = false; d.depthWriteEnable = false;
    dkCmdBufBindDepthStencilState(cmd, &d);
    DkColorState cs; dkColorStateDefaults(&cs);
    dkCmdBufBindColorState(cmd, &cs);
    const DkShader *sh[2] = {&cursor_sh[0], &cursor_sh[1]};
    dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, sh, 2);
    DkVtxAttribState at[2];
    memset(at, 0, sizeof at);
    at[0].bufferId = 0; at[0].size = DkVtxAttribSize_2x32; at[0].type = DkVtxAttribType_Float; at[0].offset = 0;
    at[1].bufferId = 0; at[1].size = DkVtxAttribSize_3x32; at[1].type = DkVtxAttribType_Float; at[1].offset = 8;
    DkVtxBufferState bs = {20, 0};
    dkCmdBufBindVtxAttribState(cmd, at, 2);
    dkCmdBufBindVtxBufferState(cmd, &bs, 1);
    dkCmdBufBindVtxBuffer(cmd, 0, a.h->gpu + a.off, bytes);
    dkCmdBufDraw(cmd, DkPrimitive_Triangles, (uint32_t)n, 1, 0, 0);
    free_later(a, 0);
    mark_all_dirty();
}

/* ---------------------------------------------------------------- GPU time by pass (the tour: dkgl_pass_timing)
 * A timestamp at every render-target bind and before the MSAA resolve; the time up to the next one is the pass's,
 * summed by target (the window or an FBO by its size and attachments). Read when the frame's slot comes round. */
static uint16_t pass_key[NFRAMES][MAXP];
static int pass_n[NFRAMES];
typedef struct { char name[32]; double ms; } passsum;
#define MAXPS 512
static passsum psum[MAXPS];
static int npsum;
static unsigned pass_frames;
static int pass_key_of(const char *name) {
    for (int i = 0; i < npsum; i++) if (!strcmp(psum[i].name, name)) return i;
    if (npsum >= MAXPS) return MAXPS - 1;
    snprintf(psum[npsum].name, sizeof psum[npsum].name, "%s", name);
    psum[npsum].ms = 0;
    return npsum++;
}
static void pass_mark(const char *name) { if (dkgl_pass_timing) pass_mark_k(pass_key_of(name)); }
static void pass_mark_k(int key) {
    if (!dkgl_pass_timing || !ts_mb) return;
    int slot = (int)(seq % NFRAMES), n = pass_n[slot];
    if (n >= MAXP) return;
    pass_key[slot][n] = (uint16_t)key;
    dkCmdBufReportCounter(cmd, DkCounter_Timestamp, dkMemBlockGetGpuAddr(ts_mb) + 0x100 + (DkGpuAddr)(slot * MAXP + n) * 16);
    pass_n[slot] = n + 1;
}
static void pass_collect(int slot, uint64_t t_end) {
    int n = pass_n[slot];
    if (n) {
        const uint64_t *r = (const uint64_t *)((const uint8_t *)dkMemBlockGetCpuAddr(ts_mb) + 0x100) + (size_t)slot * MAXP * 2;
        for (int i = 0; i < n; i++) {
            uint64_t a = r[i * 2 + 1], b = i + 1 < n ? r[i * 2 + 3] : t_end;
            if (b > a) psum[pass_key[slot][i]].ms += (double)dkTimestampToNs(b - a) / 1e6;
        }
        pass_frames++;
    }
    pass_n[slot] = 0;
}
void dkgl_pass_report(char *out, size_t n, int reset) {
    size_t k = 0;
    out[0] = 0;
    if (pass_frames) {      /* the biggest first, down to 0.05 ms per frame */
        static int ord[MAXPS];
        for (int i = 0; i < npsum; i++) ord[i] = i;
        for (int i = 1; i < npsum; i++) { int x = ord[i], j = i; while (j > 0 && psum[ord[j - 1]].ms < psum[x].ms) { ord[j] = ord[j - 1]; j--; } ord[j] = x; }
        for (int i = 0; i < npsum && k + 48 < n; i++)
            if (psum[ord[i]].ms / pass_frames >= 0.05) k += (size_t)snprintf(out + k, n - k, "%s %.2f; ", psum[ord[i]].name, psum[ord[i]].ms / pass_frames);
    }
    if (reset) { for (int i = 0; i < npsum; i++) psum[i].ms = 0; pass_frames = 0; }
}

/* ---------------------------------------------------------------- frames */
static void ts_begin(void) {
    int slot = (int)(seq % NFRAMES);
    if (ts_pending[slot]) {
        const uint64_t *r = (const uint64_t *)dkMemBlockGetCpuAddr(ts_mb) + slot * 4;
        pass_collect(slot, r[3]);
        if (r[3] > r[1]) {
            double ms = (double)dkTimestampToNs(r[3] - r[1]) / 1e6;
            gpu_ms_sum += ms; gpu_frames++;
            gpu_total_ms += ms; gpu_total_frames++;
            if (ms > gpu_ms_max) gpu_ms_max = ms;
        }
        ts_pending[slot] = 0;
    }
    dkCmdBufReportCounter(cmd, DkCounter_Timestamp, dkMemBlockGetGpuAddr(ts_mb) + (DkGpuAddr)slot * 32);
}
void dkgl_gpu_total(double *ms, unsigned *frames) { *ms = gpu_total_ms; *frames = gpu_total_frames; }     /* the tour's segments */
/* GPU time of the frames measured since the last call (the span from the first to the last command of a
 * frame, so it includes waits for the CPU when the GPU is not the bottleneck) */
void dkgl_gpu_stats(double *avg_ms, double *max_ms, unsigned *frames) {
    *avg_ms = gpu_frames ? gpu_ms_sum / gpu_frames : 0; *max_ms = gpu_ms_max; *frames = gpu_frames;
    if (gpu_waits || st_deleted || st_remake)
        LOG("%u frames: %u GPU waits; textures: %u new, %u re-created, %u deleted, %u levels uploaded, %u skipped\n",
            gpu_frames, gpu_waits, st_new, st_remake, st_deleted, st_levels, st_skipped);
    gpu_waits = st_new = st_remake = st_deleted = st_levels = st_skipped = 0;
    gpu_ms_sum = gpu_ms_max = 0; gpu_frames = 0;
}

#include <pthread.h>
static struct {
    pthread_mutex_t m; pthread_cond_t c;
    int started, want, have, slot;     /* want: asked for an image; have: slot and fence ready */
    DkFence fence;
} aq = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0, -1, {0}};
static void *acquire_thread(void *p) {
    (void)p;
    extern void wnx_pin_core(int, const char *) __attribute__((weak));
    if (wnx_pin_core) wnx_pin_core(2, "swapchain acquire");
    pthread_mutex_lock(&aq.m);
    for (;;) {
        while (!aq.want) pthread_cond_wait(&aq.c, &aq.m);
        pthread_mutex_unlock(&aq.m);
        int slot = -1; DkFence f;
        dkSwapchainAcquireImage(swapchain, &slot, &f);     /* blocks until the display gives an image back */
        pthread_mutex_lock(&aq.m);
        aq.slot = slot; aq.fence = f; aq.have = 1; aq.want = 0;
        pthread_cond_broadcast(&aq.c);
    }
    return NULL;
}
/* the swapchain image to draw into: the one the helper got (the GPU waits for its fence), else acquired here */
static int acquire_image(void) {
    pthread_mutex_lock(&aq.m);
    int pending = aq.want || aq.have;
    while (aq.want) pthread_cond_wait(&aq.c, &aq.m);
    int slot = -1;
    if (pending && aq.have) { slot = aq.slot; aq.have = 0; }
    pthread_mutex_unlock(&aq.m);
    if (slot < 0) return dkQueueAcquireImage(q, swapchain);
    dkQueueWaitFence(q, &aq.fence);
    return slot;
}
/* the render thread's step (wn_nx_frametl.c): 1 while the helper is still waiting for the display's image; waits
 * up to <us> for it first */
int dkgl_image_pending(int us) {
    pthread_mutex_lock(&aq.m);
    if (aq.want && us > 0) {
        struct timespec t;
        clock_gettime(CLOCK_REALTIME, &t);
        t.tv_nsec += (long)us * 1000;
        if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
        pthread_cond_timedwait(&aq.c, &aq.m, &t);
    }
    int r = aq.want;
    pthread_mutex_unlock(&aq.m);
    return r;
}
static void acquire_next(void) {
    if (!opt_acquire_ahead) return;
    pthread_mutex_lock(&aq.m);
    if (!aq.started) {
        pthread_t t;
        aq.started = pthread_create(&t, NULL, acquire_thread, NULL) == 0 ? 1 : -1;
        if (aq.started == 1) pthread_detach(t);
    }
    if (aq.started == 1 && !aq.have) { aq.want = 1; pthread_cond_broadcast(&aq.c); }
    pthread_mutex_unlock(&aq.m);
}

static int cap_state;     /* the tour's capture (below) */
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
/* load_novsync's watchdog: no frame for 10 s -> the state into the log and the game ends (the tour then has data
 * instead of a console stuck on a loading screen) */
static uint64_t wd_last_ns;
static int wd_started;
static void *watchdog(void *p) {
    (void)p;
    for (;;) {
        struct timespec d = {1, 0};
        nanosleep(&d, NULL);
        uint64_t last = __atomic_load_n(&wd_last_ns, __ATOMIC_RELAXED);
        if (last && mono_ns() - last > 10000000000ull) {
            LOG("watchdog: no frame for 10 s: frame %llu, done %llu, acquire want %d have %d, fences used %d %d %d, swap slot %d\n",
                (unsigned long long)seq, (unsigned long long)done_seq, aq.want, aq.have,
                fence_used[0], NFRAMES > 1 ? fence_used[1] : -1, NFRAMES > 2 ? fence_used[2] : -1, swap_slot);
            fflush(NULL);
            extern void wnx_exit_process(int) __attribute__((weak, noreturn));
            if (wnx_exit_process) wnx_exit_process(3);
            return NULL;
        }
    }
    return NULL;
}
void dkgl_swap(void) {
#ifdef DKGL_MOCK
    {   /* WN_FRAME_MS=<ms> (host): a frame takes at least that long, to compare the logic per frame with the
         * original game at its (software GL) frame rate: the logic's work per frame depends on the frame time */
        static long ms = -1;
        static struct timespec last;
        if (ms < 0) ms = getenv("WN_FRAME_MS") ? atol(getenv("WN_FRAME_MS")) : 0;
        if (ms > 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            long el = (now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000;
            if (last.tv_sec && el < ms) { struct timespec d = {0, (ms - el) * 1000000L}; while (d.tv_nsec >= 1000000000L) { d.tv_sec++; d.tv_nsec -= 1000000000L; } nanosleep(&d, NULL); }
            clock_gettime(CLOCK_MONOTONIC, &last);
        }
    }
#endif
    check_queue("present");
    if (opt_load_novsync) {
        /* loading screens: presented at once (swap interval 0) instead of at the next vertical blank. The first try
         * (12-17, rc11) did not present those frames at all and hung the console's first loading screen (the mock
         * did not): now every frame is presented as usual, only without waiting for the display. */
        static unsigned last_tex;
        static uint64_t last_opens;
        static int run, nov;      /* loading frames in a row; swap interval 0 set */
        extern uint64_t wnx_io_opens(void) __attribute__((weak));
        uint64_t opens = wnx_io_opens ? wnx_io_opens() : 0;
        int loading = tex_total != last_tex || opens - last_opens >= 2;
        last_tex = tex_total; last_opens = opens;
        run = loading ? run + 1 : 0;
        int want = run >= 4;
        if (want != nov) {
            dkSwapchainSetSwapInterval(swapchain, want ? 0 : 1);
            nov = want;
            LOG("loading screen %s (frame %llu, %lu fast frames so far)\n", want ? "begins: swap interval 0" : "ends: swap interval 1",
                (unsigned long long)seq, load_skipped);
        }
        if (nov) load_skipped++;
        __atomic_store_n(&wd_last_ns, mono_ns(), __ATOMIC_RELAXED);
#ifndef WN_FINAL      /* the watchdog is a tool of the tours: a release game must not end itself (sleep mode, HOME menu) */
        if (!wd_started) { wd_started = 1; pthread_t t; if (pthread_create(&t, NULL, watchdog, NULL) == 0) pthread_detach(t); }
#endif
    }
    if (swap_slot < 0) swap_slot = acquire_image();
    pass_mark("cursor+resolve");
    cursor_draw();       /* into the (multisampled) window, then resolved with it */
    ms_resolve();
    capture_frame();
    int slot = (int)(seq % NFRAMES);
    dkCmdBufReportCounter(cmd, DkCounter_Timestamp, dkMemBlockGetGpuAddr(ts_mb) + (DkGpuAddr)slot * 32 + 16);
    ts_pending[slot] = 1;
    dkCmdBufSignalFence(cmd, &fences[slot], true);
    chunk_touch();
    DkCmdList l = dkCmdBufFinishList(cmd);
    dkQueueSubmitCommands(q, l);
    after_submit();
    dkQueuePresentImage(q, swapchain, swap_slot);
    acquire_next();
    capture_write();
    fence_used[slot] = 1;
    swap_slot = -1;
    seq++;
    if (opt_sync) {
        dkQueueWaitIdle(q);
        for (int i = 0; i < NFRAMES; i++) fence_used[i] = 0;
        done_seq = seq;
    }
    /* the frame NFRAMES ago must be done before its command memory and deferred frees are reused */
    int next = (int)(seq % NFRAMES);
    if (fence_used[next]) {
        dkFenceWait(&fences[next], -1);
        fence_used[next] = 0;
        done_seq = seq >= NFRAMES ? seq - NFRAMES + 1 : 0;
    }
    check_queue("swap");
    run_deferred();
    mark_all_dirty();
    bind_desc_sets();
    ts_begin();
}

/* the tour's screenshots (wn_nx_tour.c "cap"): the presented image of the next frame into a PAM file (RGBA, rows
 * top first), written on the render thread after its frame was submitted */
static char cap_path[256];
static alloc_t cap_a;
static int cap_state;     /* 1 requested, 2 copy recorded */
void dkgl_capture(const char *path) { if (!cap_state) { snprintf(cap_path, sizeof cap_path, "%s", path); cap_state = 1; } }
static void capture_frame(void) {
    if (cap_state != 1 || swap_slot < 0) return;
    uint32_t n = (uint32_t)win_w * win_h * 4;
    if (!alloc_in(&stage_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, n, 256, &cap_a)) { cap_state = 0; return; }
    DkImageView v;
    dkImageViewDefaults(&v, &swap_img[swap_slot]);
    DkImageRect r = {0, 0, 0, (uint32_t)win_w, (uint32_t)win_h, 1};
    DkCopyBuf d = {cap_a.h->gpu + cap_a.off, 0, 0};
    dkCmdBufBarrier(cmd, DkBarrier_Full, 0);
    upload_barrier(); dkCmdBufCopyImageToBuffer(cmd, &v, &r, &d, 0);
    cap_state = 2;
}
static void capture_write(void) {
    if (cap_state != 2) return;
    dkQueueWaitIdle(q);
    FILE *f = fopen(cap_path, "wb");
    if (f) {
        fprintf(f, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", win_w, win_h);
        fwrite(cap_a.h->cpu + cap_a.off, 1, (size_t)win_w * win_h * 4, f);
        fclose(f);
    }
    LOG("captured %s\n", cap_path);
    span_free(cap_a.h, cap_a.off, cap_a.size);
    cap_state = 0;
}

/* glReadPixels of the default framebuffer (RGB/RGBA bytes), for the trace replayer */
void dkgl_ReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *out) {
    (void)type;
    if (!st.fb && swap_slot < 0) swap_slot = acquire_image();     /* MSAA: not acquired before the swap */
    if (st.fb || swap_slot < 0) { memset(out, 0, (size_t)w * h * (fmt == 0x1907 ? 3 : 4)); return; }
    alloc_t a;
    uint32_t n = (uint32_t)win_w * win_h * 4;
    if (!alloc_in(&stage_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, n, 256, &a)) return;
    ms_resolve();
    DkImageView v;
    dkImageViewDefaults(&v, &swap_img[swap_slot]);
    DkImageRect r = {0, 0, 0, (uint32_t)win_w, (uint32_t)win_h, 1};
    DkCopyBuf d = {a.h->gpu + a.off, 0, 0};
    dkCmdBufBarrier(cmd, DkBarrier_Full, 0);
    upload_barrier(); dkCmdBufCopyImageToBuffer(cmd, &v, &r, &d, 0);
    flush(1);
    const uint8_t *px = a.h->cpu + a.off;
    /* GL row 0 is the bottom of the window: image row 0 (stored bottom up) */
    for (int yy = 0; yy < h; yy++) {
        const uint8_t *s = px + ((size_t)(y + yy) * win_w + (size_t)x) * 4;
        uint8_t *o = (uint8_t *)out + (size_t)yy * w * (fmt == 0x1907 ? 3 : 4);
        for (int xx = 0; xx < w; xx++, s += 4) {
            *o++ = s[0]; *o++ = s[1]; *o++ = s[2];
            if (fmt != 0x1907) *o++ = s[3];
        }
    }
    span_free(a.h, a.off, a.size);
}

/* debugging (glplay drawgrid=): a gw x gh grid of pixels of the current render target in the viewport, after the
 * draws so far; RGBA8 bytes (R32F converted as glReadPixels would: red, 0, 0, 255) */
int dkgl_debug_grid(int gw, int gh, uint32_t *out, int *fb, int *w, int *h) {
    const DkImage *img = NULL;
    int iw = win_w, ih = win_h, f32 = 0;
    if (!st.fb) { if (swap_slot < 0) swap_slot = acquire_image(); ms_resolve(); img = &swap_img[swap_slot]; }
    else {
        GLuint c = st.fb < MAXOBJ ? F[st.fb].color : 0;
        if (!c || c >= MAXOBJ || !T[c].has_img) return 0;
        img = &T[c].img; iw = T[c].w; ih = T[c].h; f32 = T[c].fmt == DkImageFormat_R32_Float;
        if (T[c].fmt != DkImageFormat_RGBA8_Unorm && !f32) return 0;
    }
    alloc_t a;
    uint32_t n = (uint32_t)iw * (uint32_t)ih * 4;
    if (!alloc_in(&stage_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, n, 256, &a)) return 0;
    DkImageView v;
    dkImageViewDefaults(&v, img);
    v.mipLevelOffset = 0; v.mipLevelCount = 1;
    DkImageRect r = {0, 0, 0, (uint32_t)iw, (uint32_t)ih, 1};
    DkCopyBuf d = {a.h->gpu + a.off, 0, 0};
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    upload_barrier(); dkCmdBufCopyImageToBuffer(cmd, &v, &r, &d, 0);
    flush(1);
    const uint8_t *px = a.h->cpu + a.off;
    for (int j = 0; j < gh; j++)
        for (int i = 0; i < gw; i++) {
            int x = st.vp[0] + (int)((i + 0.5) * st.vp[2] / gw), y = st.vp[1] + (int)((j + 0.5) * st.vp[3] / gh);
            uint8_t o[4] = {0, 0, 0, 0};
            if (x >= 0 && y >= 0 && x < iw && y < ih) {
                const uint8_t *s = px + ((size_t)y * iw + (size_t)x) * 4;
                if (f32) { float fv; memcpy(&fv, s, 4); fv = fv < 0 ? 0 : fv > 1 ? 1 : fv; o[0] = (uint8_t)(fv * 255 + 0.5f); o[3] = 255; }
                else memcpy(o, s, 4);
            }
            memcpy(&out[j * gw + i], o, 4);
        }
    span_free(a.h, a.off, a.size);
    *fb = (int)st.fb; *w = st.vp[2]; *h = st.vp[3];
    return 1;
}

/* debugging: level 0 of texture `name` as the GPU holds it, rows (or rows of 4x4 blocks) packed, into `path`;
 * returns the number of bytes written (0 if the texture has no image) */
long dkgl_debug_dump_texture(GLuint name, const char *path) {
    if (!name || name >= MAXOBJ || !T[name].used || !T[name].has_img) return 0;
    tex *t = &T[name];
    int bc = t->fmt == DkImageFormat_RGB_BC1 || t->fmt == DkImageFormat_RGBA_BC1 || t->fmt == DkImageFormat_RGBA_BC2 ||
             t->fmt == DkImageFormat_RGBA_BC3;
    uint32_t bw = (uint32_t)(t->w + 3) / 4, bh = (uint32_t)(t->h + 3) / 4;
    uint32_t n = bc ? bw * bh * (t->fmt == DkImageFormat_RGB_BC1 || t->fmt == DkImageFormat_RGBA_BC1 ? 8 : 16)
                    : (uint32_t)t->w * (uint32_t)t->h * (t->fmt == DkImageFormat_R8_Unorm ? 1 : t->fmt == DkImageFormat_R16_Unorm ? 2 : 4);
    alloc_t a;
    if (!alloc_in(&stage_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, n, 256, &a)) return 0;
    DkImageView v;
    dkImageViewDefaults(&v, &t->img);
    v.mipLevelOffset = 0; v.mipLevelCount = 1;
    DkImageRect r = {0, 0, 0, (uint32_t)t->w, (uint32_t)t->h, 1};
    DkCopyBuf d = {a.h->gpu + a.off, 0, 0};
    dkCmdBufBarrier(cmd, DkBarrier_Full, DkInvalidateFlags_Image);
    upload_barrier(); dkCmdBufCopyImageToBuffer(cmd, &v, &r, &d, 0);
    flush(1);
    FILE *f = fopen(path, "wb");
    long wrote = 0;
    if (f) { wrote = (long)fwrite(a.h->cpu + a.off, 1, n, f); fclose(f); }
    span_free(a.h, a.off, a.size);
    LOG("texture %u (%dx%d format %d) dumped to %s: %ld bytes\n", name, t->w, t->h, (int)t->fmt, path, wrote);
    return wrote;
}

void dkgl_GetIntegerv(GLenum p, GLint *v) {
    switch (p) {
    case 0x0BA2: memcpy(v, st.vp, 16); break;                       /* VIEWPORT */
    case 0x0D33: *v = 16384; break;                                 /* MAX_TEXTURE_SIZE */
    case 0x8872: case 0x84E2: case 0x8B4D: *v = 32; break;          /* texture units */
    case 0x8869: *v = 16; break;                                    /* MAX_VERTEX_ATTRIBS */
    case 0x8CA6: *v = (GLint)st.fb; break;                          /* FRAMEBUFFER_BINDING */
    case 0x0CF5: *v = st.unpack_align; break;
    default: *v = 0; break;
    }
}
void dkgl_GetFloatv(GLenum p, GLfloat *v) {
    if (p == 0x84FF) { *v = 16; return; }                           /* MAX_TEXTURE_MAX_ANISOTROPY */
    GLint i[4] = {0};
    dkgl_GetIntegerv(p, i);
    *v = (GLfloat)i[0];
}

/* ---------------------------------------------------------------- self test (glplay_dk, before the trace) */
static void slog(const char *fmt, int a) { fputs("[dkgl] ", stderr); fprintf(stderr, fmt, a); fflush(stderr); fsync(fileno(stderr)); }
/* 1: frames that only clear (the colour changes) and present */
int dkgl_selftest_clear(int frames) {
    for (int f = 0; f < frames; f++) {
        float c = (float)(f % 60) / 60.0f;
        dkgl_ClearColor(c, 0.2f, 1.0f - c, 1.0f);
        dkgl_Clear(0x4100);
        dkgl_swap();
        if (f % 10 == 0) slog("selftest clear: frame %d presented\n", f);
    }
    dkQueueWaitIdle(q);
    slog("selftest clear: done, queue error state %d\n", dkQueueIsInErrorState(q));
    return !dkQueueIsInErrorState(q);
}
/* 2: one triangle with its own shaders (shader_dir/selftest_tri.{vsh,fsh}.dksh) */
int dkgl_selftest_triangle(const char *dir, int frames) {
    DkShader sh[2];
    for (int i = 0; i < 2; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/selftest_tri.%s.dksh", dir, i ? "fsh" : "vsh");
        FILE *f = fopen(p, "rb");
        if (!f) { slog("selftest triangle: no shader %d\n", i); return 0; }
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint32_t off;
        if (!span_alloc(code_heap, (uint32_t)n, DK_SHADER_CODE_ALIGNMENT, &off)) { fclose(f); return 0; }
        if (fread(code_heap->cpu + off, 1, (size_t)n, f) != (size_t)n) { fclose(f); return 0; }
        fclose(f);
        DkShaderMaker m;
        dkShaderMakerDefaults(&m, code_heap->mb, off);
        dkShaderInitialize(&sh[i], &m);
    }
    alloc_t vb;
    if (!alloc_in(&buf_heaps, 64 << 20, DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached, 256, 256, &vb)) return 0;
    float v[6] = {-0.6f, -0.6f, 0.6f, -0.6f, 0.0f, 0.7f};
    memcpy(vb.h->cpu + vb.off, v, sizeof v);
    for (int f = 0; f < frames; f++) {
        dkgl_ClearColor(0.1f, 0.1f, 0.1f, 1.0f);
        dkgl_Disable(0x0B71); dkgl_Disable(0x0B44); dkgl_Disable(0x0BE2);
        dkgl_Clear(0x4100);
        flush_state();
        const DkShader *shp[2] = {&sh[0], &sh[1]};
        dkCmdBufBindShaders(cmd, DkStageFlag_GraphicsMask, shp, 2);
        DkVtxAttribState at = {0};
        at.bufferId = 0; at.size = DkVtxAttribSize_2x32; at.type = DkVtxAttribType_Float;
        DkVtxBufferState bs = {8, 0};
        dkCmdBufBindVtxAttribState(cmd, &at, 1);
        dkCmdBufBindVtxBufferState(cmd, &bs, 1);
        dkCmdBufBindVtxBuffer(cmd, 0, vb.h->gpu + vb.off, sizeof v);
        dkCmdBufDraw(cmd, DkPrimitive_Triangles, 3, 1, 0, 0);
        mark_all_dirty();
        gpu.rt = 0;     /* the target stays bound */
        dkgl_swap();
        if (f % 10 == 0) slog("selftest triangle: frame %d presented\n", f);
    }
    dkQueueWaitIdle(q);
    slog("selftest triangle: done, queue error state %d\n", dkQueueIsInErrorState(q));
    return !dkQueueIsInErrorState(q);
}

/* ---------------------------------------------------------------- lookup */
#define E(n) {"gl" #n, (void *)dkgl_##n}
static const struct { const char *name; void *fn; } procs[] = {
    E(BindTexture), E(BlendFunc), E(Clear), E(ClearColor), E(CullFace), E(DeleteTextures), E(DepthFunc), E(DepthMask),
    E(Disable), E(DrawArrays), E(DrawElements), E(Enable), E(GenTextures), E(PixelStorei), E(Scissor), E(TexEnvf),
    E(TexImage1D), E(TexImage2D), E(TexParameterf), E(TexParameteri), E(Viewport), E(ActiveTexture), E(AttachShader),
    E(BindAttribLocation), E(BindBuffer), E(BindFramebuffer), E(BindRenderbuffer), E(BlendEquation), E(BufferData),
    E(CompileShader), E(CompressedTexImage2D), E(CreateProgram), E(CreateShader), E(DeleteBuffers), E(DeleteFramebuffers),
    E(DeleteProgram), E(DeleteRenderbuffers), E(DeleteShader), E(DisableVertexAttribArray), E(EnableVertexAttribArray),
    E(FramebufferRenderbuffer), E(FramebufferTexture2D), E(GenBuffers), E(GenFramebuffers), E(GenRenderbuffers),
    E(GenerateMipmap), E(GetAttribLocation), E(GetUniformLocation), E(LinkProgram), E(RenderbufferStorage), E(ShaderSource),
    E(Uniform1f), E(Uniform1i), E(Uniform1iv), E(Uniform4fv), E(UniformMatrix4fv), E(UseProgram), E(VertexAttribPointer),
    E(ReadPixels), E(GetIntegerv), E(GetFloatv), E(GetShaderiv), E(GetProgramiv), E(GetShaderInfoLog), E(GetProgramInfoLog),
};
void *dkgl_get_proc(const char *name) {
    for (unsigned i = 0; i < sizeof procs / sizeof procs[0]; i++) if (!strcmp(procs[i].name, name)) return procs[i].fn;
    return NULL;
}
