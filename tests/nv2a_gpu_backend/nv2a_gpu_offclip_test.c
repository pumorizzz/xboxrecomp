/* Draws off the clip rectangle leave no trace on the GPU (RECOMP_XF_OFFCLIP).
 *
 * The executor hands the back end a batch that lies wholly outside the
 * surface's clip rectangle with no vertices (count 0) when the back end's
 * last call was an XF draw to the same colour surface and depth buffer
 * (tests/nv2a_near_clip, o1-o16, do the rule on a fake back end). On the real
 * D3D11 back end that must change nothing but the count of draws: the pixels
 * of the targets and what is written back to guest RAM, bit for bit. (Depth
 * and stencil are written by the "above" draw, which a clipped batch never
 * reaches either way; they are not read back here.)
 *
 * One frame, twice, on two sets of surfaces of the same sizes -- the first
 * with nv2a_pb_exec_set_offclip(0), the second with (1): a target T (cleared,
 * drawn into from a pattern texture) and P with a depth buffer, cleared, and
 * visible rectangles into P with a batch off the clip rectangle between them:
 *   left   sampling T as a texture (the target as the stage's source),
 *   above  writing depth and stencil (a stencil REPLACE, depth test on),
 *   right  blending,
 *   below  sampling a texture in guest RAM that lies inside T's bytes (T is
 *          dirty: written back before the texture is decoded).
 * Then a flip and every dirty target written back. P and T, pixel by pixel on
 * the GPU and byte by byte in guest RAM, must be the same in the two runs; the
 * second run made four draws fewer (gpu ops) and counted four clipped batches.
 * (-scaled: at 3x3 with 4x MSAA.)
 *
 * Harness as nv2a_gpu_skip_test.c: WARP, no window, no frame skip. */
#include <windows.h>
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
extern void nv2a_pb_exec_set_offclip(int on);
extern void nv2a_pb_exec_offclip_stats(uint32_t out[3]);
extern int nv2a_gpu_test_rt_pixel(uint32_t va, uint32_t x, uint32_t y, uint32_t *argb);
extern void nv2a_gpu_test_ps_counts(int counts[5]);

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }

static int gpu_ops(void)
{
    int c[5];
    nv2a_gpu_test_ps_counts(c);
    return c[0] + c[1] + c[2] + c[3] + c[4];
}

static uint32_t pat(uint32_t x, uint32_t y)
{
    return 0xFF000000u | (y << 16) | (x << 8) | ((x * 37u + y * 101u) & 0xFFu);
}

/* The surface at va, 64x64 A8R8G8B8 Z24S8, with depth buffer zva (0: none). */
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
    m(0x1D90, argb);                         /* SET_COLOR_CLEAR_VALUE */
    m(0x1D8C, 0xFFFFFF00u);                  /* ZSTENCIL_CLEAR_VALUE */
    m(0x1D94, flags);                        /* CLEAR_SURFACE */
}

/* A rectangle (x0,y0)-(x1,y1), fixed function, white diffuse, stage 0 the
 * linear A8R8G8B8 texture at tex (tw x th, pitch PITCH), texel (0,0) at the
 * top left corner. */
static void rect(float x0, float y0, float x1, float y1, uint32_t tex, uint32_t tw, uint32_t th,
                 uint32_t lg)
{
    static const float I[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
    const float Pp[6][2] = { {x0,y0},{x1,y0},{x0,y1},{x1,y0},{x1,y1},{x0,y1} };
    uint32_t i, white = 0xFFFFFFFFu;

    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);            /* composite */
    for (i = 0; i < 4; i++)
        mf(0x0A20 + 4 * i, 0.0f);            /* SET_VIEWPORT_OFFSET */
    mf(0x0394, 0.0f);                        /* SET_CLIP_MIN */
    mf(0x0398, 16777215.0f);                 /* SET_CLIP_MAX */
    m(0x1E94, 0);                            /* fixed function */
    for (i = 0; i < 6; i++) {
        float p3[3], tc[2];
        p3[0] = Pp[i][0]; p3[1] = Pp[i][1]; p3[2] = 0.5f;
        tc[0] = Pp[i][0] - x0; tc[1] = Pp[i][1] - y0;
        memcpy(s_mem + POS_AT + 12u * i, p3, 12);
        memcpy(s_mem + DIFF_AT + 4u * i, &white, 4);
        memcpy(s_mem + TC_AT + 8u * i, tc, 8);
    }
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));   /* attr 0: float3 */
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));    /* attr 3: D3DCOLOR */
    m(0x1744, TC_AT);   m(0x1784, 2 | (2 << 4) | (8 << 8));    /* attr 9: float2 */
    m(0x1B00, tex);
    m(0x1B04, (0x12u << 8) | (1u << 16) | (lg << 20) | (lg << 24));
    m(0x1B10, PITCH << 16);                  /* CONTROL1: pitch */
    m(0x1B1C, (tw << 16) | th);              /* IMAGE_RECT */
    m(0x17FC, 5);                            /* BEGIN_END: triangles */
    m(0x1810, (5u << 24) | 0);               /* DRAW_ARRAYS 6 from 0 */
    m(0x17FC, 0);
}

/* The frame: T cleared and drawn into, P cleared, then visible rectangles with
 * a batch off the clip rectangle between them. */
static void frame(uint32_t P, uint32_t T, uint32_t Z)
{
    surface(T, 0);
    clear(0xF0, 0xFF405060u);
    rect(0, 0, 64, 32, PAT_TEX, 64, 64, 6);
    surface(P, Z);
    clear(0xF3, 0xFF102030u);

    rect(8, 8, 56, 24, WHITE_TEX, 64, 64, 6);                  /* visible */
    rect(-40, 8, -8, 24, T, 64, 64, 6);                        /* left: T as the texture */
    rect(8, 28, 56, 40, WHITE_TEX, 64, 64, 6);                 /* visible */
    m(0x030C, 1); m(0x0354, 0x0201); m(0x035C, 1);             /* depth test LESS, write */
    m(0x032C, 1); m(0x0360, 0xFF); m(0x0364, 0x0207); m(0x0368, 0x55); m(0x036C, 0xFF);
    m(0x0370, 0x1E01); m(0x0374, 0x1E01); m(0x0378, 0x1E01);  /* stencil REPLACE */
    rect(8, -30, 56, -4, WHITE_TEX, 64, 64, 6);                /* above: depth and stencil */
    m(0x030C, 0); m(0x032C, 0);
    rect(8, 42, 56, 56, WHITE_TEX, 64, 64, 6);                 /* visible */
    m(0x0304, 1); m(0x0344, 0x0302); m(0x0348, 0x0303);        /* blend */
    rect(70, 8, 100, 24, WHITE_TEX, 64, 64, 6);                /* right: blending */
    m(0x0304, 0);
    rect(2, 2, 12, 12, WHITE_TEX, 64, 64, 6);                  /* visible */
    /* below: a 32x32 texture 16 rows into T's bytes, which T holds dirty */
    rect(8, 70, 56, 100, T + 16u * PITCH, 32, 32, 5);
    rect(30, 30, 60, 60, PAT_TEX, 64, 64, 6);                  /* visible */
    nv2a_pb_exec_sync();
    m(0x0130, 0);                                              /* FLIP_STALL */
    nv2a_pb_exec_sync();
}

/* Every target the back end holds dirty, into guest RAM (the report's READ
 * sync, which RECOMP_FB_DUMP asks for; the dump itself has nowhere to go). */
static void write_back_all(void)
{
    _putenv("RECOMP_FB_DUMP=nv2a_gpu_offclip_no_such_dir/f_");
    nv2a_pb_exec_report();
    _putenv("RECOMP_FB_DUMP=");
}

int main(void)
{
    const uint32_t P[2] = { SURF(2), SURF(5) }, T[2] = { SURF(3), SURF(6) };
    const uint32_t Z[2] = { SURF(4), SURF(7) };
    int ops[2], run, bad = 0;
    uint32_t x, y, s0[3], s1[3];

    _putenv("RECOMP_GPU_RASTER=warp");
    _putenv("RECOMP_FPS_LIMIT=0");
    if (!nv2a_gpu_d3d11_install()) {
        printf("SKIP: no D3D11 WARP device\n");
        return 0;
    }
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            uint32_t v = pat(x, y), w = 0xFFFFFFFFu;
            memcpy(s_mem + PAT_TEX + 4u * (y * 64 + x), &v, 4);
            memcpy(s_mem + WHITE_TEX + 4u * (y * 64 + x), &w, 4);
        }
    for (run = 0; run < 2; run++) {
        int before = gpu_ops();
        nv2a_pb_exec_set_offclip(run);
        nv2a_pb_exec_offclip_stats(s0);
        frame(P[run], T[run], Z[run]);
        write_back_all();
        nv2a_pb_exec_offclip_stats(s1);
        ops[run] = gpu_ops() - before;
        printf("run %d (offclip %d): %d gpu ops, %u batches not sent, %u kept\n", run, run,
               ops[run], s1[0] - s0[0], s1[2] - s0[2]);
    }
    for (y = 0; y < 64 && bad < 8; y++)
        for (x = 0; x < 64 && bad < 8; x++) {
            uint32_t a = 0, b = 0, c = 0, d = 0;
            int ok = nv2a_gpu_test_rt_pixel(P[0], x, y, &a) && nv2a_gpu_test_rt_pixel(P[1], x, y, &b)
                  && nv2a_gpu_test_rt_pixel(T[0], x, y, &c) && nv2a_gpu_test_rt_pixel(T[1], x, y, &d);
            if (!ok || a != b || c != d) {
                printf("FAIL: pixel (%u,%u): P %08X / %08X, T %08X / %08X (ok %d)\n", x, y, a, b, c, d, ok);
                s_fail = 1;
                bad++;
            }
        }
    CHECK(memcmp(s_mem + P[0], s_mem + P[1], PITCH * H) == 0);
    CHECK(memcmp(s_mem + T[0], s_mem + T[1], PITCH * H) == 0);
    {
        uint32_t seen = 0;
        for (y = 0; y < 64 * 64; y++) {
            uint32_t v;
            memcpy(&v, s_mem + P[1] + 4u * y, 4);
            seen += v != 0xFF102030u;
        }
        CHECK(seen > 0);                   /* the frame drew something into P */
    }
    CHECK(ops[0] - ops[1] == 4);
    nv2a_pb_exec_offclip_stats(s1);
    CHECK(s1[0] == 4);
    printf("nv2a_gpu_offclip: %s\n", s_fail ? "FAILED" : "OK");
    return s_fail;
}
