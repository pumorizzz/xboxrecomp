/* rt_taken compares a big dirty target's rows on the vertex helper threads
 * (RECOMP_GPU_RASTER_TAKEN_PAR), and finds what one thread finds.
 *
 * A target the GPU cleared is dirty: newer than guest RAM. When the title writes the
 * same bytes (it "took" the target) the back end drops its copy and reloads guest RAM;
 * rt_taken is the compare that finds it, once an epoch, over the dirty rectangle -- here
 * 640x448x4 = 1.1 MB, past the 256 KB under which the compare stays on the executor.
 * The compare is read-only and fork-join (nv2a_backend_parallel), so the answer is
 * the serial loop's. Per run (set_taken_par(1), then (0)):
 *   t1  the CPU changes one byte in the dirty rectangle's first row
 *   t2  ... a middle row
 *   t3  ... the last row
 *   t4  nothing: the target is not taken, the GPU's clear stays
 * Each of t1-t3: clear the source target, sample it as a texture (looked at), end the
 * epoch, change the byte, sample it again: "dropped as taken" +1, and the destination
 * (drawn from the reloaded guest RAM) equals the source's guest bytes texel for texel,
 * with the helpers and without them. With the helpers on, compares were
 * done on them (taken_par grows); off, none.
 *
 * Harness as nv2a_gpu_epoch_test.c; Windows only. */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nv2a_backend.h"
#include "d3d/nv2a_gpu_d3d11.h"

#define W 640
#define H 448
#define PITCH (W * 4)
#define SRC 0x010000u
#define DST 0x130000u
#define POS_AT  0x300000u
#define DIFF_AT 0x310000u
#define TC_AT   0x320000u
#define MEM_BYTES 0x400000u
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
extern void nv2a_gpu_test_set_taken_par(int on);
extern void nv2a_gpu_test_idx_stats(uint32_t out[7]);

static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { uint32_t u; memcpy(&u, &f, 4); m(method, u); }

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

/* Fixed function, a W x H rectangle at the origin of target, stage 0 the linear
 * A8R8G8B8 W x H texture at tex (sampled 1:1). */
static void draw_rect_tex_nosync(uint32_t target, uint32_t tex)
{
    static const float I[16] = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
    static const float Q[6][2] = { {0,0},{1,0},{0,1},{1,0},{1,1},{0,1} };
    uint32_t i, white = 0xFFFFFFFFu;

    for (i = 0; i < 16; i++)
        mf(0x0680 + 4 * i, I[i]);
    for (i = 0; i < 4; i++)
        mf(0x0A20 + 4 * i, 0.0f);
    mf(0x0394, 0.0f);
    mf(0x0398, 16777215.0f);
    m(0x1E94, 0);
    for (i = 0; i < 6; i++) {
        float p[3], tc[2];
        p[0] = Q[i][0] * (float)W; p[1] = Q[i][1] * (float)H; p[2] = 0.0f;
        tc[0] = p[0]; tc[1] = p[1];
        memcpy(s_mem + POS_AT + 12u * i, p, 12);
        memcpy(s_mem + DIFF_AT + 4u * i, &white, 4);
        memcpy(s_mem + TC_AT + 8u * i, tc, 8);
    }
    m(0x1720, POS_AT);  m(0x1760, 2 | (3 << 4) | (12 << 8));
    m(0x172C, DIFF_AT); m(0x176C, 0 | (4 << 4) | (4 << 8));
    m(0x1744, TC_AT);   m(0x1784, 2 | (2 << 4) | (8 << 8));
    m(0x1B00, tex);
    m(0x1B04, (0x12u << 8) | (1u << 16) | (10u << 20) | (9u << 24));
    m(0x1B10, PITCH << 16);
    m(0x1B1C, ((uint32_t)W << 16) | H);
    m(0x0210, target);
    m(0x17FC, 5);
    m(0x1810, (5u << 24) | 0);
    m(0x17FC, 0);
}

static void clear_to(uint32_t va, uint32_t argb)
{
    m(0x0210, va);
    m(0x1D90, argb);
    m(0x1D94, 0xF0);
}

static void write_back_all(void)
{
    _putenv("RECOMP_FB_DUMP=nv2a_gpu_takenpar_no_such_dir/f_");
    nv2a_pb_exec_report();
    _putenv("RECOMP_FB_DUMP=");
}

/* One case of one run. */
static void one_case(int par, int what)
{
    static const uint32_t row[3] = { 0, H / 2, H - 1 };
    uint32_t a[7], c[7];
    uint32_t off = what < 3 ? row[what] * PITCH + 1000u : 0;

    nv2a_pb_exec_sync();
    clear_to(SRC, 0xFF102030u);                      /* dirty on the GPU */
    draw_rect_tex_nosync(DST, SRC);                  /* sampled: looked at */
    nv2a_pb_exec_sync();                             /* the epoch ends */
    if (what < 3)
        s_mem[SRC + off] ^= (uint8_t)(0xA5 + what);  /* the CPU takes a byte */
    nv2a_gpu_test_idx_stats(a);
    draw_rect_tex_nosync(DST, SRC);                  /* sampled again: rt_taken */
    nv2a_pb_exec_sync();
    nv2a_gpu_test_idx_stats(c);
    write_back_all();
    if (what < 3) {
        CHECK(c[6] == a[6] + 1);                     /* dropped as taken */
        CHECK(memcmp(s_mem + DST, s_mem + SRC, (size_t)PITCH * H) == 0);
    } else {
        CHECK(c[6] == a[6]);                         /* nothing changed: not taken */
    }
    if (par)
        CHECK(c[5] > a[5]);                          /* compared on the helpers */
    else
        CHECK(c[5] == a[5]);
}

int main(void)
{
    int par, what;

    _putenv("RECOMP_GPU_RASTER=warp");
    _putenv("RECOMP_FPS_LIMIT=0");
    if (!nv2a_gpu_d3d11_install()) {
        printf("SKIP: no D3D11 WARP device\n");
        return 0;
    }
    nv2a_pb_exec_set_vsh_threads(8);
    m(0x0208, 0x0008);                       /* A8R8G8B8, no AA */
    m(0x0200, (uint32_t)W << 16);
    m(0x0204, (uint32_t)H << 16);
    m(0x020C, PITCH);
    for (par = 1; par >= 0; par--) {
        nv2a_gpu_test_set_taken_par(par);
        for (what = 0; what < 4; what++)
            one_case(par, what);
    }
    printf("nv2a_gpu_takenpar: %s\n", s_fail ? "FAILED" : "OK");
    return s_fail;
}
