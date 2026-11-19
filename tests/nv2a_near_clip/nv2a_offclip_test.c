/* A batch wholly off the clip rectangle reaches the back end with no vertices.
 *
 * A Carbon camera pull-back draws ~21% of its indices as triangles that lie
 * wholly outside the surface. Neither rasteriser can write a pixel for them
 * (the software box and the GPU's scissor are SET_SURFACE_CLIP_*), but the
 * back end still took them: 116-byte corners converted and copied, a draw call
 * each. The executor now keeps such a batch from it -- when that cannot change
 * anything else: the back end's last call was an XF draw to this same colour
 * surface and depth buffer, so its target caches already hold them as the most
 * recent and a skipped call moves no LRU order and no target.
 *
 * The program is mov oPos, v0 (final), attribute 0 float4, c[58] = (1,1,1,1),
 * c[59] = 0: the vertices are the surface's pixels. Surface 256x256, clip
 * rectangle the whole of it. The cases of one batch (o1-o10, o13) run with 1
 * and with 8 vertex threads, after a visible XF draw into the same surface and
 * depth buffer; o11, o12 and o14-o16 run once (8 threads). A clipped batch
 * reaches the back end with no vertices (count 0, the draw call is what frame
 * skip's tracking needs): "called" below means a draw with vertices.
 *
 *   o1   every vertex left of the rectangle (x -60..-10): the back end is not
 *        called, offclip_stats counts a draw.
 *   o2   right (x >= 256), above (y < -1), below (y >= 256): the same each.
 *   o3   off the rectangle, but on both sides of it (x -50..300): called.
 *   o4   left, but in the pixel of slack (max x -0.5): called -- the dirty box
 *        of the back end is ceilf(max) + 1.
 *   o5   a vertex behind the eye (w = -1) whose clipped part reaches the
 *        screen: called, and a vertex the back end gets has x >= 0.
 *   o6   all left, one with w = 0.0005 (under the near clip's 1e-3): called.
 *   o7   SET_CLIP_MIN 0.5, all left, one with z = 0.1 (in front of the near
 *        plane): called.
 *   o8   one vertex NaN, the others left: kept, not counted as off the
 *        rectangle (the triangle has no area, so no draw reaches the back end
 *        either way; the count is what tells).
 *   o9   a point at x = -2 of 8 px (reaches in): called -- points are kept.
 *   o10  2x2 anti-aliased (logical clip 128, real 256), the input x 70..100 is
 *        real 140..200: inside, called -- the rectangle is in real pixels.
 *   o11a a visible draw into a 256x256 surface, a flip, a batch off the
 *        rectangle into it, a visible draw into a 64x64 surface, a flip: the
 *        frame shown is the large one (note_drawn saw the skipped batch).
 *   o11b the same with the skipped batch of three equal vertices (degenerate:
 *        the draw would have handed the back end no triangle): the small one.
 *   o12  nv2a_pb_exec_set_offclip(0) and o1: called. The ctest variant
 *        nv2a-offclip-off (RECOMP_XF_OFFCLIP=0, argv[1] = "off") does o1 and
 *        o2 and sees every draw reach the back end.
 *   o13  a back end with shadow set (compare): o1 is not called, a visible
 *        batch is.
 *   o14  the last XF draw was into the small surface, the batch is for the
 *        large one: called, offclip_stats[2] (kept) counts it.
 *   o15  a clear of the small surface between: called.
 *   o16  the last draw had another depth buffer: called.
 *
 * Harness as tests/nv2a_points. */
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"

#define BIG_AT   0x10000u               /* 256x256 A8R8G8B8 */
#define SMALL_AT 0x50000u               /* 64x64 */
#define Z1_AT    0x58000u
#define Z2_AT    0x5A000u
#define POS_AT   0x60000u
#define MEM_BYTES 0x80000u
static uint8_t s_mem[MEM_BYTES];

/* ---- what the executor expects the runtime to provide ------------------ */
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_sync(void);
extern void nv2a_pb_exec_set_vsh_threads(int n);
extern void nv2a_pb_exec_set_offclip(int on);
extern void nv2a_pb_exec_offclip_stats(uint32_t out[3]);
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

/* ---- the fake back end -------------------------------------------------- */
static struct {
    uint32_t draws, empties, clears, presents;
    uint32_t last_present;
    uint32_t n;                         /* vertices of the last draw */
    float max_x;
} s_be;

static void be_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    (void)s; (void)rs; (void)flags; (void)argb; (void)zstencil;
    s_be.clears++;
}

static void be_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    uint32_t i;
    (void)s;
    if (b->count == 0) {                /* a clipped batch: the call, no vertices */
        s_be.empties++;
        return;
    }
    s_be.draws++;
    s_be.n = b->count;
    s_be.max_x = -1e30f;
    for (i = 0; b->vertices && i < b->count; i++)
        if (b->vertices[i].x > s_be.max_x)
            s_be.max_x = b->vertices[i].x;
}

static void be_flip(void) {}
static void be_sync(uint32_t reason) { (void)reason; }
static uint32_t be_report(void) { return 0; }
static void be_sync_surface(uint32_t va, uint32_t bytes) { (void)va; (void)bytes; }
static int be_present(uint32_t va, uint32_t pitch, uint32_t aa_sy)
{
    (void)pitch; (void)aa_sy;
    s_be.presents++;
    s_be.last_present = va;
    return 1;
}
static const Nv2aBackend s_backend = {
    be_clear, be_draw, be_flip, be_sync, be_report, 0, be_sync_surface, be_present
};
static const Nv2aBackend s_backend_shadow = {
    be_clear, be_draw, be_flip, be_sync, be_report, 1, be_sync_surface, be_present
};

static int s_fail;
static int s_shadow;                    /* the back end in use shadows (compare) */
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

/* A colour surface w x h (logical size; aa 0 or 2) with depth buffer zva. */
static void surface(uint32_t va, uint32_t w, uint32_t h, uint32_t pitch, uint32_t zva, uint32_t aa)
{
    m(0x0208, 0x0008u | (aa << 12));         /* SET_SURFACE_FORMAT: A8R8G8B8 */
    m(0x0200, w << 16);                      /* CLIP_HORIZONTAL */
    m(0x0204, h << 16);                      /* CLIP_VERTICAL */
    m(0x020C, pitch | (pitch << 16));        /* SET_SURFACE_PITCH: colour, zeta */
    m(0x0214, zva);                          /* SURFACE_ZETA_OFFSET */
    m(0x0210, va);                           /* SET_SURFACE_COLOR_OFFSET */
}

static void set_const(uint32_t i, float x, float y, float z, float w)
{
    m(0x1EA4, i);                            /* CONSTANT_LOAD */
    mf(0x0B80, x); mf(0x0B84, y); mf(0x0B88, z); mf(0x0B8C, w);
}

static void setup(void)
{
    /* mov oPos, v0 (final) */
    m(0x1E9C, 0);                            /* PROGRAM_LOAD 0 */
    m(0x0B00, 0);
    m(0x0B04, (1u << 21) | (0u << 9) | 0x1Bu);
    m(0x0B08, 2u << 26);
    m(0x0B0C, (0xFu << 12) | (1u << 11) | 1u);
    m(0x1EA0, 0);                            /* PROGRAM_START 0 */
    m(0x1E94, 2);                            /* TRANSFORM_EXECUTION_MODE: program */
    set_const(58, 1.0f, 1.0f, 1.0f, 1.0f);
    set_const(59, 0.0f, 0.0f, 0.0f, 0.0f);
    mf(0x0394, 0.0f);                        /* SET_CLIP_MIN */
    mf(0x0398, 16777215.0f);                 /* SET_CLIP_MAX */
    m(0x1720, POS_AT); m(0x1760, 2 | (4 << 4) | (16 << 8));        /* attr 0: float4 */
    surface(BIG_AT, 256, 256, 256 * 4, Z1_AT, 0);
}

/* A batch of n vertices (x y z w each) of primitive `prim`. */
static void draw(uint32_t prim, const float (*v)[4], uint32_t n)
{
    memcpy(s_mem + POS_AT, v, 16u * n);
    m(0x17FC, prim);
    m(0x1810, ((n - 1) << 24) | 0);          /* DRAW_ARRAYS n from 0 */
    m(0x17FC, 0);
    nv2a_pb_exec_sync();
}

static const float VIS[3][4] = { { 10, 10, 1, 1 }, { 100, 10, 1, 1 }, { 10, 100, 1, 1 } };
static void visible(void) { draw(5, VIS, 3); }

static uint32_t stat(int i)
{
    uint32_t s[3];
    nv2a_pb_exec_offclip_stats(s);
    return s[i];
}

/* After a visible draw, `v` as triangles: was the back end called; did the
 * counter of draws not sent move. Both thread counts. */
static void batch_case_ex(const char *name, uint32_t prim, const float (*v)[4], uint32_t n,
                          int want_called, int want_skipped)
{
    static const int threads[2] = { 1, 8 };
    int t;
    for (t = 0; t < 2; t++) {
        uint32_t d0, o0, e0;
        nv2a_pb_exec_set_vsh_threads(threads[t]);
        visible();
        d0 = s_be.draws;
        o0 = stat(0);
        e0 = s_be.empties;
        draw(prim, v, n);
        /* a clipped batch reaches the back end as a call with no vertices (on a
         * back end that does not shadow) */
        if (want_skipped && s_be.empties - e0 != (s_shadow ? 0u : 1u)) {
            printf("FAIL: %s with %d thread(s): %u empty calls\n", name, threads[t], s_be.empties - e0);
            s_fail = 1;
        }
        if ((s_be.draws != d0) != want_called || (stat(0) - o0 != 0) != want_skipped) {
            printf("FAIL: %s with %d thread(s): back end called %u times (want %s), not sent %u"
                   " (want %s)\n", name, threads[t], s_be.draws - d0, want_called ? "1" : "0",
                   stat(0) - o0, want_skipped ? "1" : "0");
            s_fail = 1;
        }
    }
}

/* called <=> not skipped: the batch has a triangle the back end would take. */
static void batch_case(const char *name, uint32_t prim, const float (*v)[4], uint32_t n,
                       int want_called)
{
    batch_case_ex(name, prim, v, n, want_called, !want_called);
}

int main(int argc, char **argv)
{
    int off = argc > 1 && !strcmp(argv[1], "off");
    static const float L[3][4] = { { -60, 10, 1, 1 }, { -10, 10, 1, 1 }, { -60, 100, 1, 1 } };
    static const float R[3][4] = { { 256, 10, 1, 1 }, { 300, 10, 1, 1 }, { 256, 100, 1, 1 } };
    static const float U[3][4] = { { 10, -60, 1, 1 }, { 100, -60, 1, 1 }, { 10, -10, 1, 1 } };
    static const float D[3][4] = { { 10, 256, 1, 1 }, { 100, 300, 1, 1 }, { 10, 300, 1, 1 } };
    static const float S[3][4] = { { -50, 10, 1, 1 }, { 300, 10, 1, 1 }, { -50, 100, 1, 1 } };
    static const float N[3][4] = { { -60, 10, 1, 1 }, { -0.5f, 10, 1, 1 }, { -60, 100, 1, 1 } };
    static const float B5[3][4] = { { -10, 10, 1, 1 }, { -10, 60, 1, 1 }, { -1000, 30, 1, -1 } };
    static const float W6[3][4] = { { -60, 10, 1, 1 }, { -10, 10, 1, 1 }, { -30, 100, 1, 0.0005f } };
    static const float Z7[3][4] = { { -60, 10, 1, 1 }, { -10, 10, 1, 1 }, { -60, 100, 0.1f, 1 } };
    float nan8[3][4] = { { -60, 10, 1, 1 }, { -10, 10, 1, 1 }, { 0, 100, 1, 1 } };
    static const float P9[1][4] = { { -2, 50, 1, 1 } };
    static const float A10[3][4] = { { 70, 10, 1, 1 }, { 100, 10, 1, 1 }, { 70, 50, 1, 1 } };
    static const float DEG[3][4] = { { -60, 10, 1, 1 }, { -60, 10, 1, 1 }, { -60, 10, 1, 1 } };
    uint32_t nan_bits = 0x7FC00000u;

    memcpy(&nan8[2][0], &nan_bits, 4);
    nv2a_backend_register(&s_backend);
    setup();

    if (off) {
        /* RECOMP_XF_OFFCLIP=0: every batch reaches the back end. */
        batch_case("off: o1 left", 5, L, 3, 1);
        batch_case("off: o2 right", 5, R, 3, 1);
        CHECK(stat(0) == 0);
        printf(s_fail ? "FAIL\n" : "PASS\n");
        return s_fail;
    }

    batch_case("o1 left", 5, L, 3, 0);
    batch_case("o2 right", 5, R, 3, 0);
    batch_case("o2 above", 5, U, 3, 0);
    batch_case("o2 below", 5, D, 3, 0);
    batch_case("o3 both sides", 5, S, 3, 1);
    batch_case("o4 slack pixel", 5, N, 3, 1);
    /* o5: the vertex behind the eye is clipped into copies that reach the screen. */
    batch_case("o5 behind the eye", 5, B5, 3, 1);
    CHECK(s_be.max_x >= 0.0f);
    batch_case("o6 w under the near clip", 5, W6, 3, 1);
    mf(0x0394, 0.5f);                        /* SET_CLIP_MIN: the near plane is z = 0.5 */
    batch_case("o7 in front of the near plane", 5, Z7, 3, 1);
    mf(0x0394, 0.0f);
    /* o8: the NaN triangle has no area, so the back end gets nothing either way;
     * what the rule must not do is count it as off the rectangle (the NaN
     * vertex has no side): it is kept. */
    batch_case_ex("o8 NaN", 5, nan8, 3, 0, 0);
    m(0x043C, 64);                           /* SET_POINT_SIZE: 8 px */
    batch_case("o9 point", 1, P9, 1, 1);
    surface(BIG_AT, 128, 128, 256 * 4, Z1_AT, 2);       /* o10: 2x2 anti-aliased */
    batch_case("o10 anti-aliased, inside in real pixels", 5, A10, 3, 1);
    surface(BIG_AT, 256, 256, 256 * 4, Z1_AT, 0);

    /* o11a/b: which surface the flip shows. */
    {
        int k;
        for (k = 0; k < 2; k++) {
            uint32_t p0;
            surface(BIG_AT, 256, 256, 256 * 4, Z1_AT, 0);
            visible();
            m(0x0130, 0);                    /* FLIP_STALL */
            if (k == 0)
                draw(5, L, 3);               /* skipped; the large surface was drawn into */
            else
                draw(5, DEG, 3);             /* skipped, no triangle either way */
            surface(SMALL_AT, 64, 64, 64 * 4, Z1_AT, 0);
            visible();
            p0 = s_be.presents;
            m(0x0130, 0);
            CHECK(s_be.presents == p0 + 1);
            if (s_be.last_present != (k == 0 ? BIG_AT : SMALL_AT)) {
                printf("FAIL: o11%c: the flip showed %05X, want %05X\n", k ? 'b' : 'a',
                       s_be.last_present, k == 0 ? BIG_AT : SMALL_AT);
                s_fail = 1;
            }
        }
        surface(BIG_AT, 256, 256, 256 * 4, Z1_AT, 0);
    }

    /* o12 */
    {
        uint32_t d0;
        nv2a_pb_exec_set_offclip(0);
        visible();
        d0 = s_be.draws;
        draw(5, L, 3);
        CHECK(s_be.draws == d0 + 1);
        nv2a_pb_exec_set_offclip(1);
    }

    /* o14: the last XF draw was into the small surface. */
    {
        uint32_t d0, k0;
        surface(SMALL_AT, 64, 64, 64 * 4, Z1_AT, 0);
        visible();
        surface(BIG_AT, 256, 256, 256 * 4, Z1_AT, 0);
        d0 = s_be.draws; k0 = stat(2);
        draw(5, L, 3);
        CHECK(s_be.draws == d0 + 1);
        CHECK(stat(2) == k0 + 1);
    }
    /* o15: a clear between. */
    {
        uint32_t d0;
        surface(SMALL_AT, 64, 64, 64 * 4, Z1_AT, 0);
        visible();
        m(0x1D90, 0xFF000000u);              /* SET_COLOR_CLEAR_VALUE */
        m(0x1D94, 0xF0);                     /* CLEAR_SURFACE: colour */
        d0 = s_be.draws;
        draw(5, L, 3);
        CHECK(s_be.draws == d0 + 1);
    }
    /* o16: another depth buffer. */
    {
        uint32_t d0;
        surface(SMALL_AT, 64, 64, 64 * 4, Z1_AT, 0);
        visible();
        m(0x0214, Z2_AT);
        d0 = s_be.draws;
        draw(5, L, 3);
        CHECK(s_be.draws == d0 + 1);
    }

    /* o13: compare (a back end that shadows): not sent, the visible one is. */
    nv2a_backend_register(&s_backend_shadow);
    s_shadow = 1;
    surface(BIG_AT, 256, 256, 256 * 4, Z1_AT, 0);
    batch_case("o13 shadow, off the rectangle", 5, L, 3, 0);
    {
        uint32_t d0 = s_be.draws;
        visible();
        CHECK(s_be.draws == d0 + 1);
    }

    nv2a_backend_register(NULL);
    printf(s_fail ? "FAIL\n" : "PASS\n");
    return s_fail;
}
