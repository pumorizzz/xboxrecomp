/* Indexed draws (RECOMP_GPU_RASTER_INDEXED) change nothing but how vertices reach the GPU.
 *
 * The executor hands the D3D11 back end a batch of the program/fixed-function path as
 * each distinct vertex once plus a 32-bit index for every triangle corner
 * (Nv2aBatch.index, base_ex) instead of 128 bytes for each corner. The vertex stream
 * the GPU sees is the same, in the same order, so the pixels of the targets and the guest
 * RAM they are written back to must be the same bit for bit, and so must the dirty
 * rectangle (it is the bounding box of the corners, not of the distinct vertices: a
 * vertex only a dropped triangle names must not widen it).
 *
 * One frame, three times, on three sets of surfaces of the same sizes: with
 * nv2a_gpu_test_set_indexed(0) (the old form), (1) (indexed) and (2) (both forms in
 * every batch, the executor's own corner-by-corner check). Eight scenes in a frame,
 * 8 vertex threads (the indexed form needs the threaded path):
 *   i1  an indexed grid, most vertices named by several triangles, a texture, blending
 *   i2  a triangle strip and a fan
 *   i3  triangles through the near plane (w < NV_CLIP_W) beside whole ones and one wholly
 *       behind the eye: vertices beyond the batch's own, and a dropped triangle
 *   i4  the SET_CLIP_MIN/MAX planes (the z plane clips)
 *   i5  degenerate triangles (collinear, far vertices) and a NaN position
 *   i6  the polygon offset: the old form is kept, the picture is the same
 *   i7  two batches in a row into one target (offsets in the vertex and index rings)
 *   i8  the check run: corners were checked, none differs
 *   i10 one batch of 6000 triangles each with a vertex behind the eye: the extra vertices
 *       overflow NV_XB_EXTRA mid-batch, the batch goes over in several draws (idx_draws grows
 *       by more than one), the picture the old form's
 *   i9  on a clean target, a small triangle and a dropped one with far vertices: the dirty
 *       rectangle is the small one's box in all three runs (and not the target)
 * Run 0 sent no indexed draw, runs 1 and 2 did; P, pixel by pixel on the GPU and byte
 * by byte in guest RAM, and P's dirty rectangle, are the same in all three.
 * (-scaled: at 3x3 with 4x MSAA.)
 *
 * Harness as nv2a_gpu_offclip_test.c: WARP, no window, no frame skip. */
#include <windows.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "d3d/nv2a_gpu_d3d11.h"

#define W 64
#define H 64
#define PITCH (W * 4)
#define SURF(i) (0x10000u + (uint32_t)(i) * 0x10000u)
#define MEM_BYTES 0x240000u
#define POS_AT  0x1A0000u
#define DIFF_AT 0x1B0000u
#define TC_AT   0x1C0000u
#define PAT_TEX   SURF(28)               /* the pattern, linear 64x64 */
#define WHITE_TEX (SURF(28) + 0x8000u)   /* white, linear 64x64 */
static uint8_t s_mem[MEM_BYTES];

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
void xbox_FramebufferWindowShown(void) {}
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }
void *xbox_FramebufferWindowHandle(void) { return NULL; }
void xbox_FramebufferWindowExternal(int on) { (void)on; }
void xbox_FramebufferWindowFit(uint32_t cw, uint32_t ch, int32_t out[4])
{
    out[0] = out[1] = 0;
    out[2] = (int32_t)cw;
    out[3] = (int32_t)ch;
}

extern void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern void nv2a_pb_exec_sync(void);
extern void nv2a_pb_exec_report(void);
extern void nv2a_pb_exec_set_vsh_threads(int n);
extern void nv2a_pb_exec_set_vsh_min_parallel(int n);
extern int nv2a_gpu_test_rt_pixel(uint32_t va, uint32_t x, uint32_t y, uint32_t *argb);
extern void nv2a_gpu_test_set_indexed(int mode);
extern void nv2a_gpu_test_idx_stats(uint32_t out[7]);
extern void nv2a_gpu_test_dirty(uint32_t va, uint32_t out[5]);

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }

static uint32_t pat(uint32_t x, uint32_t y)
{
    return 0xFF000000u | (y << 16) | (x << 8) | ((x * 37u + y * 101u) & 0xFFu);
}

static void surface(uint32_t va, uint32_t zva)
{
    m(0x0208, 0x0028);
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    m(0x020C, PITCH | (256u << 16));
    m(0x0214, zva);
    m(0x0210, va);
}

static void clear(uint32_t flags, uint32_t argb)
{
    m(0x1D90, argb);
    m(0x1D8C, 0xFFFFFF00u);
    m(0x1D94, flags);
}

typedef struct { float p[3]; uint32_t col; float tc[2]; } V;

/* The composite matrix: identity, or (persp) w = z with z' = 0.5, so that a vertex
 * (X*zz, Y*zz, zz) lands at (X, Y) and zz < 0 is behind the eye. */
static void composite(int persp)
{
    float M[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
    uint32_t i;
    if (persp) {
        M[10] = 0.0f; M[11] = 0.5f;
        M[12] = 0.0f; M[13] = 0.0f; M[14] = 1.0f; M[15] = 0.0f;
    }
    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, M[i]);
    for (i = 0; i < 4; i++)
        mf(0x0A20 + 4 * i, 0.0f);            /* SET_VIEWPORT_OFFSET */
    mf(0x0394, 0.0f);
    mf(0x0398, 16777215.0f);
    m(0x1E94, 0);                            /* fixed function */
}

/* One batch: vertices v[0..nv), indices ix[0..ni) (16 bit, two a method), primitive prim,
 * stage 0 the 64x64 linear texture tex. */
static void mesh(const V *v, uint32_t nv, const uint16_t *ix, uint32_t ni, uint32_t prim,
                 uint32_t tex)
{
    uint32_t i;
    for (i = 0; i < nv; i++) {
        memcpy(s_mem + POS_AT + 12u * i, v[i].p, 12);
        memcpy(s_mem + DIFF_AT + 4u * i, &v[i].col, 4);
        memcpy(s_mem + TC_AT + 8u * i, v[i].tc, 8);
    }
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));   /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));    /* attr 3: D3DCOLOR */
    m(0x1744, TC_AT);   m(0x1784, 2 | (2 << 4) | (8 << 8));    /* attr 9: float2 */
    m(0x1B00, tex);
    m(0x1B04, (0x12u << 8) | (1u << 16) | (6u << 20) | (6u << 24));
    m(0x1B10, PITCH << 16);
    m(0x1B1C, (64u << 16) | 64u);
    m(0x17FC, prim);
    for (i = 0; i < ni; i += 2)
        m(0x1800, ix[i] | ((uint32_t)(i + 1 < ni ? ix[i + 1] : ix[i]) << 16));
    m(0x17FC, 0);
}

static uint32_t colr(uint32_t k, uint32_t a)
{
    return (a << 24) | ((60u + 37u * k) & 0xFFu) << 16 | ((200u - 29u * k) & 0xFFu) << 8
           | ((90u + 53u * k) & 0xFFu);
}

/* An n x n grid of vertices over the rectangle (x0,y0)-(x1,y1) at depth zz (persp: the
 * position is scaled by zz); two triangles a cell, indices into the grid. Returns the
 * number of indices. */
static uint32_t grid(V *v, uint16_t *ix, uint32_t n, float x0, float y0, float x1, float y1,
                     float zz, uint32_t alpha)
{
    uint32_t x, y, k = 0;
    for (y = 0; y < n; y++)
        for (x = 0; x < n; x++) {
            V *q = &v[y * n + x];
            float X = x0 + (x1 - x0) * (float)x / (float)(n - 1);
            float Y = y0 + (y1 - y0) * (float)y / (float)(n - 1);
            q->p[0] = X * zz; q->p[1] = Y * zz; q->p[2] = zz;
            q->col = colr(y * n + x, alpha);
            q->tc[0] = (float)x * 12.0f; q->tc[1] = (float)y * 12.0f;
        }
    for (y = 0; y + 1 < n; y++)
        for (x = 0; x + 1 < n; x++) {
            uint16_t a = (uint16_t)(y * n + x), b = (uint16_t)(a + 1);
            uint16_t c = (uint16_t)(a + n), d = (uint16_t)(c + 1);
            ix[k++] = a; ix[k++] = b; ix[k++] = c;
            ix[k++] = c; ix[k++] = b; ix[k++] = d;
        }
    return k;
}

static void blend(int on)
{
    m(0x0304, on ? 1 : 0);
    if (on) {
        m(0x0344, 0x0302);
        m(0x0348, 0x0303);
    }
}

static void scene_i1(void)
{
    V v[16]; uint16_t ix[54];
    uint32_t ni = grid(v, ix, 4, 3.0f, 3.0f, 29.0f, 29.0f, 1.0f, 0xC0);
    composite(0);
    blend(1);
    mesh(v, 16, ix, ni, 5, PAT_TEX);
    blend(0);
}

static void scene_i2(void)
{
    V v[10]; uint16_t ix[10];
    uint32_t i;
    composite(0);
    for (i = 0; i < 10; i++) {                       /* a zigzag strip, top right */
        v[i].p[0] = 34.0f + 3.0f * (float)i;
        v[i].p[1] = 4.0f + (i & 1 ? 14.0f : 0.0f);
        v[i].p[2] = 0.5f;
        v[i].col = colr(i, 0xFF);
        v[i].tc[0] = (float)i * 6.0f; v[i].tc[1] = (float)(i & 1) * 30.0f;
        ix[i] = (uint16_t)i;
    }
    mesh(v, 10, ix, 10, 6, PAT_TEX);
    for (i = 0; i < 8; i++) {                        /* a fan around (46, 24) */
        float a = (float)i * 0.7f;
        v[i].p[0] = i == 0 ? 46.0f : 46.0f + 12.0f * cosf(a);
        v[i].p[1] = i == 0 ? 24.0f : 24.0f + 6.0f * sinf(a);
        v[i].p[2] = 0.5f;
        v[i].col = colr(i + 3, 0xFF);
        v[i].tc[0] = (float)i * 8.0f; v[i].tc[1] = (float)i * 3.0f;
        ix[i] = (uint16_t)i;
    }
    mesh(v, 8, ix, 8, 7, PAT_TEX);
}

/* (X, Y) on the screen, zz the w the vertex gets. */
static void pv(V *q, float X, float Y, float zz, uint32_t k)
{
    q->p[0] = X * zz; q->p[1] = Y * zz; q->p[2] = zz;
    q->col = colr(k, 0xFF);
    q->tc[0] = X; q->tc[1] = Y;
}

static void scene_i3(void)
{
    V v[12]; uint16_t ix[18];
    composite(1);
    pv(&v[0], 4, 34, 2.0f, 1);   pv(&v[1], 28, 34, 2.0f, 2);   pv(&v[2], 4, 46, 2.0f, 3);
    pv(&v[3], 28, 46, -1.0f, 4);  pv(&v[4], 4, 60, -1.0f, 5);   pv(&v[5], 28, 60, 2.0f, 6);
    pv(&v[6], 14, 40, -1.5f, 7);  pv(&v[7], 20, 62, -1.0f, 8);  pv(&v[8], 10, 62, -2.0f, 9);
    /* whole; one vertex behind; two behind; wholly behind; whole again sharing vertices */
    ix[0] = 0; ix[1] = 1; ix[2] = 2;
    ix[3] = 1; ix[4] = 2; ix[5] = 3;
    ix[6] = 2; ix[7] = 3; ix[8] = 4;
    ix[9] = 6; ix[10] = 7; ix[11] = 8;
    ix[12] = 2; ix[13] = 4; ix[14] = 5;
    ix[15] = 1; ix[16] = 3; ix[17] = 5;
    mesh(v, 9, ix, 18, 5, PAT_TEX);
    composite(0);
}

static void scene_i4(void)
{
    V v[6]; uint16_t ix[12];
    composite(0);
    mf(0x0394, 0.4f);
    mf(0x0398, 0.7f);
    /* z across the planes, so both clip */
    pv(&v[0], 34, 34, 1.0f, 1); pv(&v[1], 60, 34, 1.0f, 2); pv(&v[2], 34, 60, 1.0f, 3);
    pv(&v[3], 60, 60, 1.0f, 4); pv(&v[4], 47, 40, 1.0f, 5);
    v[0].p[2] = 0.2f; v[1].p[2] = 0.9f; v[2].p[2] = 0.5f; v[3].p[2] = 0.65f; v[4].p[2] = 0.3f;
    ix[0] = 0; ix[1] = 1; ix[2] = 2;
    ix[3] = 1; ix[4] = 2; ix[5] = 3;
    ix[6] = 0; ix[7] = 4; ix[8] = 3;
    ix[9] = 2; ix[10] = 4; ix[11] = 3;
    mesh(v, 5, ix, 12, 5, PAT_TEX);
    mf(0x0394, 0.0f);
    mf(0x0398, 16777215.0f);
}

static void scene_i5(void)
{
    V v[10]; uint16_t ix[18];
    float nanf;
    uint32_t nan = 0x7FC00000u;
    memcpy(&nanf, &nan, 4);
    composite(0);
    pv(&v[0], 30, 30, 1.0f, 1);  pv(&v[1], 34, 30, 1.0f, 2);  pv(&v[2], 30, 34, 1.0f, 3);
    pv(&v[3], -400, 31, 1.0f, 4); pv(&v[4], 31, 31, 1.0f, 5); pv(&v[5], 900, 31, 1.0f, 6);
    pv(&v[6], 33, 36, 1.0f, 7);  pv(&v[7], 36, 36, 1.0f, 8);  pv(&v[8], 33, 40, 1.0f, 9);
    v[8].p[0] = nanf;
    ix[0] = 0; ix[1] = 1; ix[2] = 2;                  /* a real one */
    ix[3] = 3; ix[4] = 4; ix[5] = 5;                  /* collinear, far out: dropped */
    ix[6] = 6; ix[7] = 7; ix[8] = 8;                  /* a NaN corner */
    ix[9] = 1; ix[10] = 2; ix[11] = 7;
    mesh(v, 9, ix, 12, 5, PAT_TEX);
}

static void scene_i6(void)
{
    V v[9]; uint16_t ix[24];
    uint32_t ni = grid(v, ix, 3, 38.0f, 38.0f, 62.0f, 62.0f, 1.0f, 0xFF);
    composite(0);
    m(0x0338, 1); mf(0x0384, 1.5f); mf(0x0388, 2.0f);       /* polygon offset */
    mesh(v, 9, ix, ni, 5, PAT_TEX);
    m(0x0338, 0);
}

static void scene_i7(void)
{
    V v[9]; uint16_t ix[24];
    uint32_t ni = grid(v, ix, 3, 6.0f, 6.0f, 40.0f, 40.0f, 1.0f, 0x90);
    composite(0);
    blend(1);
    mesh(v, 9, ix, ni, 5, WHITE_TEX);                /* two batches in a row, the second */
    ni = grid(v, ix, 3, 14.0f, 10.0f, 50.0f, 44.0f, 1.0f, 0x90);   /* overlapping the first */
    mesh(v, 9, ix, ni, 5, PAT_TEX);
    blend(0);
}

/* i10: one batch of 6000 triangles, each with one vertex behind the eye. Clipping makes
 * the triangle's corners new vertices -- about six a triangle -- so the vertices beyond the
 * batch's own overflow NV_XB_EXTRA (32768) in the middle of the walk: the batch is handed
 * over in more than one draw, and what follows it must start from an empty extra count.
 * (The back end's own fallback, gathering corners when a batch is bigger than its rings,
 * cannot be reached: a batch has at most 65536 indices and 98304 vertices of base, the rings
 * hold 262144 vertices and a million indices.) */
static uint32_t s_i10_draws, s_i10_verts, s_i10_corners;
static void scene_i10(void)
{
    static V v[1500];
    static uint16_t ix[18000];
    uint32_t i, k, d0[7], d1[7];

    composite(1);
    for (i = 0; i < 750; i++) {             /* 750 in front (w = 2), 750 behind (w = -1) */
        pv(&v[i], 2.0f + (float)(i % 25) * 2.4f, 2.0f + (float)(i / 25) * 2.0f, 2.0f, i);
        pv(&v[750 + i], 3.0f + (float)((i * 7) % 25) * 2.3f, 3.0f + (float)((i * 3) % 30) * 1.9f,
           -1.0f, i + 5);
    }
    for (k = 0; k < 6000; k++) {
        ix[3 * k]     = (uint16_t)(k % 750);
        ix[3 * k + 1] = (uint16_t)((k * 5 + 3) % 750);
        ix[3 * k + 2] = (uint16_t)(750 + (k * 11) % 750);
    }
    nv2a_gpu_test_idx_stats(d0);
    mesh(v, 1500, ix, 18000, 5, PAT_TEX);
    nv2a_pb_exec_sync();
    nv2a_gpu_test_idx_stats(d1);
    s_i10_draws = d1[0] - d0[0];
    s_i10_verts = d1[2] - d0[2];
    s_i10_corners = d1[1] - d0[1];
    composite(0);
}

/* i9, on a target just written back (clean, so its dirty rectangle starts empty): one
 * small triangle and, beside it, a collinear one with vertices far outside the surface,
 * which is dropped. The rectangle is the small triangle's box -- not the batch's
 * vertices'. */
static void scene_i9(uint32_t P, uint32_t Z)
{
    V v[6]; uint16_t ix[6];
    surface(P, Z);
    composite(0);
    pv(&v[0], 10, 10, 1.0f, 1); pv(&v[1], 20, 10, 1.0f, 2); pv(&v[2], 10, 20, 1.0f, 3);
    pv(&v[3], -400, 40, 1.0f, 4); pv(&v[4], 31, 40, 1.0f, 5); pv(&v[5], 900, 40, 1.0f, 6);
    ix[0] = 0; ix[1] = 1; ix[2] = 2; ix[3] = 3; ix[4] = 4; ix[5] = 5;
    mesh(v, 6, ix, 6, 5, PAT_TEX);
    nv2a_pb_exec_sync();
}

static void frame(uint32_t P, uint32_t Z)
{
    surface(P, Z);
    clear(0xF3, 0xFF102030u);
    scene_i1();
    scene_i2();
    scene_i3();
    scene_i4();
    scene_i5();
    scene_i6();
    scene_i7();
    scene_i10();
    nv2a_pb_exec_sync();
}

static void write_back_all(void)
{
    _putenv("RECOMP_FB_DUMP=nv2a_gpu_indexed_no_such_dir/f_");
    nv2a_pb_exec_report();
    _putenv("RECOMP_FB_DUMP=");
}

int main(void)
{
    const uint32_t P[3] = { SURF(2), SURF(4), SURF(6) };
    const uint32_t Z[3] = { SURF(3), SURF(5), SURF(7) };
    uint32_t box[3][5], box9[3][5], st[3][7], i10[3], i10v[3], i10c[3], x, y, seen = 0, run;
    int bad = 0;

    _putenv("RECOMP_GPU_RASTER=warp");
    _putenv("RECOMP_FPS_LIMIT=0");
    if (!nv2a_gpu_d3d11_install()) {
        printf("SKIP: no D3D11 WARP device\n");
        return 0;
    }
    nv2a_pb_exec_set_vsh_threads(8);
    nv2a_pb_exec_set_vsh_min_parallel(0);            /* every batch on the pool path */
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            uint32_t v = pat(x, y), w = 0xFFFFFFFFu;
            memcpy(s_mem + PAT_TEX + 4u * (y * 64 + x), &v, 4);
            memcpy(s_mem + WHITE_TEX + 4u * (y * 64 + x), &w, 4);
        }
    for (run = 0; run < 3; run++) {
        uint32_t s0[7];
        nv2a_gpu_test_set_indexed((int)run);         /* 0 old, 1 indexed, 2 both and the check */
        nv2a_gpu_test_idx_stats(s0);
        frame(P[run], Z[run]);
        i10[run] = s_i10_draws;
        i10v[run] = s_i10_verts;
        i10c[run] = s_i10_corners;
        nv2a_gpu_test_dirty(P[run], box[run]);
        write_back_all();
        scene_i9(P[run], Z[run]);
        nv2a_gpu_test_dirty(P[run], box9[run]);
        write_back_all();
        nv2a_gpu_test_idx_stats(st[run]);
        for (x = 0; x < 7; x++)
            st[run][x] -= s0[x];
        printf("run %u: indexed draws %u (%u vertices for %u corners), check %u corners, %u differ;"
               " dirty %u (%u,%u)-(%u,%u)\n", run, st[run][0], st[run][2], st[run][1],
               st[run][3], st[run][4], box[run][0], box[run][1], box[run][2], box[run][3],
               box[run][4]);
        printf("  i10: %u draws, %u vertices, %u corners\n", s_i10_draws, s_i10_verts, s_i10_corners);
    }
    CHECK(st[0][0] == 0);                            /* the switch is honoured */
    /* i10, exactly: each of the 6000 triangles is clipped into two, six corners that are all
     * new vertices -- 36000 extra, 36000 corners. A draw takes 32766 of them (the last
     * multiple of 3 within NV_XB_EXTRA = 32768), so the batch goes over in 2 draws, each
     * with the batch's 1500 own vertices and its extras: 2 * 1500 + 36000 = 39000. Were the
     * extra count not reset after a draw, every triangle after the first overflow would be
     * a draw of its own (~1000 of them). */
    CHECK(i10[0] == 0);
    CHECK(i10[1] == 2 && i10[2] == 2);
    CHECK(i10v[1] == 39000 && i10v[2] == 39000);
    CHECK(i10c[1] == 36000 && i10c[2] == 36000);
    CHECK(st[1][0] > 0 && st[2][0] > 0);
    /* distinct vertices fewer than corners, i10 apart (it sends its base again with each draw) */
    CHECK(st[1][2] - i10v[1] < st[1][1] - i10c[1]);
    CHECK(st[2][3] > 0 && st[2][4] == 0);            /* i8: checked, none differs */
    CHECK(st[1][3] == 0);
    CHECK(box9[0][0] == 1 && box9[0][3] < 40 && box9[0][4] < 40);   /* i9: the small triangle's box */
    for (run = 1; run < 3; run++) {
        CHECK(box[run][0] == box[0][0]);
        CHECK(box[run][1] == box[0][1] && box[run][2] == box[0][2]);
        CHECK(box[run][3] == box[0][3] && box[run][4] == box[0][4]);
        CHECK(box9[run][0] == box9[0][0]);
        CHECK(box9[run][1] == box9[0][1] && box9[run][2] == box9[0][2]);
        CHECK(box9[run][3] == box9[0][3] && box9[run][4] == box9[0][4]);
        for (y = 0; y < 64 && bad < 8; y++)
            for (x = 0; x < 64 && bad < 8; x++) {
                uint32_t a = 0, b = 0;
                int ok = nv2a_gpu_test_rt_pixel(P[0], x, y, &a)
                      && nv2a_gpu_test_rt_pixel(P[run], x, y, &b);
                if (!ok || a != b) {
                    printf("FAIL: run %u pixel (%u,%u): %08X / %08X (ok %d)\n", run, x, y, a, b, ok);
                    s_fail = 1;
                    bad++;
                }
            }
        CHECK(memcmp(s_mem + P[0], s_mem + P[run], PITCH * H) == 0);
    }
    for (y = 0; y < 64 * 64; y++) {
        uint32_t v;
        memcpy(&v, s_mem + P[1] + 4u * y, 4);
        seen += v != 0xFF102030u;
    }
    CHECK(seen > 400);                               /* the frame drew a lot into P */
    printf("nv2a_gpu_indexed: %s\n", s_fail ? "FAILED" : "OK");
    return s_fail;
}
