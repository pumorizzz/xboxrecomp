/* Scalar nv2a_vsh_run against packets of four (nv2a_vsh_run4) on a lit-model
 * program of about twenty instructions: the transform, a normal, RSQ, MADs,
 * LIT and the screen-space RCC. Prints nanoseconds a vertex for each and the
 * ratio; no assertions (a timing is not a test). Run it by hand:
 * build-t-nv2a_vsh\Release\nv2a-vsh-bench.exe */
#include "nv2a_vsh_interp.h"
#include "vsh_encode.h"

#include <stdio.h>
#include <time.h>

#define NV 200000

static float g_in[4][NV2A_VSH_INPUTS][4];
static int np;

static void em(int mac, int ilu, int ci, int in, VshSrc a, VshSrc b, VshSrc c,
               int mm, int im, int tdst, int om, int oaddr, int final)
{
    uint32_t w[4];
    vsh_enc(w, mac, ilu, ci, in, a, b, c, mm, im, tdst, om, om ? 1 : 0, oaddr, 0, 0, final);
    nv2a_vsh_set_instruction((uint32_t)np++, w);
}

int main(void)
{
    static const int bit[4] = {8, 4, 2, 1};
    Nv2aVshOutput o[4], *op[4] = {&o[0], &o[1], &o[2], &o[3]};
    VshSrc N = vsh_src(3, 0, VSH_XYZW, 0), V = vsh_src(2, 0, VSH_XYZW, 0);
    clock_t t0;
    double ts, tp, sink = 0;
    int i, k, l;

    for (i = 0; i < 192; i++) {
        float c[4] = {0.5f + (float)i * 0.01f, 1.0f - (float)i * 0.003f, 0.25f, 1.0f};
        nv2a_vsh_set_constant((uint32_t)i, c);
    }
    for (k = 0; k < 4; k++) em(7, 0, k, 0, V, vsh_src(3, 0, VSH_XYZW, 0), N, bit[k], 0, 0, 0, 0, 0);
    for (k = 0; k < 3; k++) em(5, 0, 4 + k, 1, V, vsh_src(3, 0, VSH_XYZW, 0), N, bit[k], 0, 1, 0, 0, 0);
    em(5, 0, 0, 0, vsh_src(1, 1, VSH_XYZW, 0), vsh_src(1, 1, VSH_XYZW, 0), N, 8, 0, 2, 0, 0, 0);
    em(0, 4, 0, 0, N, N, vsh_src(1, 2, VSH_XXXX, 0), 0, 0xF, 3, 0, 0, 0);
    em(2, 0, 0, 0, vsh_src(1, 1, VSH_XYZW, 0), vsh_src(1, 3, VSH_XXXX, 0), N, 0xF, 0, 1, 0, 0, 0);
    for (k = 0; k < 4; k++)
        em(4, 0, 12 + k, 0, vsh_src(1, 1, VSH_XYZW, 0), vsh_src(1, 0, VSH_XYZW, 0), N, bit[k], 0, 4, 0, 0, 0);
    em(0, 7, 0, 0, N, N, vsh_src(1, 4, VSH_XYZW, 0), 0, 0xF, 5, 0, 0, 0);
    em(2, 0, 0, 0, vsh_src(1, 5, VSH_XYZW, 0), vsh_src(1, 4, VSH_XYZW, 0), N, 0xF, 0, 6, 0, 0, 0);
    em(0, 3, 0, 0, N, N, vsh_src(1, 0, VSH_WWWW, 0), 0, 8, 7, 0, 0, 0);
    em(4, 0, 16, 0, vsh_src(1, 0, VSH_XYZW, 0), vsh_src(1, 7, VSH_XXXX, 0), N, 0xE, 0, 0, 0, 0, 0);
    em(1, 0, 0, 0, vsh_src(1, 0, VSH_XYZW, 0), N, N, 0, 0, 0, 0xF, 0, 0);
    em(1, 0, 0, 0, vsh_src(1, 6, VSH_XYZW, 0), N, N, 0, 0, 0, 0xF, 3, 0);
    em(1, 0, 0, 0, vsh_src(1, 4, VSH_XYZW, 0), N, N, 0, 0, 0, 0xF, 9, 1);
    nv2a_vsh_set_start_slot(0);

    for (l = 0; l < 4; l++)
        for (i = 0; i < 16; i++)
            for (k = 0; k < 4; k++)
                g_in[l][i][k] = (float)((l * 7 + i * 3 + k) % 11) * 0.37f - 1.0f;

    t0 = clock();
    for (i = 0; i < NV; i++) {
        g_in[0][0][0] = (float)(i & 255) * 0.01f;
        nv2a_vsh_run((const float (*)[4])g_in[0], &o[0]);
        sink += o[0].pos[0];
    }
    ts = (double)(clock() - t0) / CLOCKS_PER_SEC;
    t0 = clock();
    for (i = 0; i < NV; i += 4) {
        g_in[0][0][0] = (float)(i & 255) * 0.01f;
        nv2a_vsh_run4((const float (*)[NV2A_VSH_INPUTS][4])g_in, 4, op);
        sink += o[0].pos[0];
    }
    tp = (double)(clock() - t0) / CLOCKS_PER_SEC;
    printf("%d instructions, %d vertices: scalar %.1f ns, packets of 4 %.1f ns a vertex, x%.2f (%g)\n",
           np, NV, ts * 1e9 / NV, tp * 1e9 / NV, ts / tp, sink);
    return 0;
}
