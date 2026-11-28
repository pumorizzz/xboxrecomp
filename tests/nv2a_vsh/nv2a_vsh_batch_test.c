/* nv2a_vsh_run4 (four vertices at once, SoA, SSE) against nv2a_vsh_run (one
 * at a time): every lane must come out as the scalar run of that vertex.
 *
 * What must hold. The packet exists to make Fallout's vertex work ~2.5x
 * cheaper on a Steam Deck; the picture must not change, so each lane has to do
 * the scalar interpreter's float operations in its order. Bit for bit for
 * every value but NaN: +0/-0, inf, denormals, the zero-times-anything rule of
 * MUL/MAD, MAX on +0/-0 (the scalar binary's maxps(a, b), not the C source's
 * a >= b), RCC's clamps on -0, a0 out of range, the output defaults. A NaN has
 * to come out NaN, but its payload and sign when two NaN operands meet are the
 * compiler's pick of operand order (x86 returns the first operand's), and the
 * game's and the test's scalar builds already differ there; those words are
 * counted as "NaN payload only" and printed at the end. A NaN position is
 * dropped by the executor, so the picture does not depend on it.
 *
 * Symptoms this catches: a flipped MAX or a lost zero rule would redden or
 * blacken whole models; a wrong a0 lane moves skinned vertices to other
 * bones' constants; an output written for lanes past n corrupts the next
 * vertices of the batch.
 *
 * b1 every MAC op on special value pairs; b2 every ILU op alone and with every
 * MAC op, the output taken from either; b3 a0 (ARL, rounding, range, wrap) and
 * relative constants; b4 packets of 1..4 (every check runs n = 4,3,2,1 and
 * guards the lanes past n); b5 a vertex at each of the four positions; b6 4000
 * random programs; b7 all of it again under FTZ/DAZ; b8 CXT_WRITE_EN (lanes
 * one by one, in order, as scalar); b9 no program; b10 changed program
 * (stale decode); b11 the D3D epilogue on four vertices. */
#include "nv2a_vsh_interp.h"
#include "vsh_encode.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <xmmintrin.h>

static uint32_t g_rng = 0x2545F491u;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return g_rng;
}

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static uint32_t g_pool[96];
static int g_npool;
static void padd(uint32_t u) { if (g_npool < 96) g_pool[g_npool++] = u; }
static void paddf(float f) { padd(f2u(f)); }

static void pool_init(void)
{
    static const uint32_t raw[] = {
        0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x3F000000, 0x40000000,
        0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00001, 0x7FA00000, 0x7F800001,
        0x00800000, 0x007FFFFF, 0x00000001, 0x80000001, 0x7F7FFFFF, 0xFF7FFFFF,
    };
    unsigned i;
    const float k1 = 5.42101e-20f, k2 = 1.884467e19f;
    g_npool = 0;
    for (i = 0; i < sizeof raw / sizeof raw[0]; i++) padd(raw[i]);
    paddf(k1); paddf(nextafterf(k1, 1.0f)); paddf(nextafterf(k1, 0.0f)); paddf(-k1);
    paddf(1.0f / k1); paddf(nextafterf(1.0f / k1, 1e30f)); paddf(nextafterf(1.0f / k1, 0.0f));
    paddf(1.0f / k2); paddf(nextafterf(1.0f / k2, 1.0f)); paddf(-1.0f / k2);
    paddf(k2); paddf(nextafterf(k2, 1e30f)); paddf(-k2);
    paddf(127.9961f); paddf(-127.9961f); paddf(128.0f); paddf(-128.0f);
    paddf(-0.001f); paddf(-0.0011f); paddf(0.999f); paddf(1.999f);
    paddf(3.0f); paddf(-2.5f); paddf(100.0f); paddf(0.25f);
}

static uint32_t gen_bits(void)
{
    uint32_t r = rnd() % 100;
    if (r < 30)
        return g_pool[rnd() % (uint32_t)g_npool];
    if (r < 35)
        return ((rnd() & 1u) << 31) | (rnd() & 0x7FFFFFu);
    return ((rnd() & 1u) << 31) | ((uint32_t)(127 + (int)(rnd() % 61u) - 30) << 23)
         | (rnd() & 0x7FFFFFu);
}

/* ---- the program under test and its checks --------------------------------- */

static uint32_t g_prog[NV2A_VSH_SLOTS][4];
static int g_np;
static float g_in[4][NV2A_VSH_INPUTS][4];
static const char *g_what = "";
static unsigned long g_checks, g_fails, g_nan_words;

static void emit(int mac, int ilu, int ci, int in, VshSrc a, VshSrc b, VshSrc c,
                 int mm, int im, int tdst, int om, int oreg, int oaddr,
                 int oilu, int rel, int final)
{
    if (g_np < NV2A_VSH_SLOTS)
        vsh_enc(g_prog[g_np++], mac, ilu, ci, in, a, b, c, mm, im, tdst, om,
                oreg, oaddr, oilu, rel, final);
}

static void commit(void)
{
    int i;
    nv2a_vsh_set_start_slot(0);
    for (i = 0; i < g_np; i++)
        nv2a_vsh_set_instruction((uint32_t)i, g_prog[i]);
}

static VshSrc T(int r) { return vsh_src(1, r, VSH_XYZW, 0); }
static VshSrc I(void) { return vsh_src(2, 0, VSH_XYZW, 0); }
static VshSrc K(int swz) { return vsh_src(3, 0, swz, 0); }
#define NOSRC K(VSH_XYZW)

/* mov R<k>, v<k> (no output): loads three registers from three inputs. */
static void emit_load(int k)
{
    emit(1, 0, 0, k, I(), NOSRC, NOSRC, 0xF, 0, k, 0, 0, 0, 0, 0, 0);
}

static void dump_prog(void)
{
    int i;
    for (i = 0; i < g_np; i++)
        printf("    ins %2d: %08X %08X %08X %08X\n", i, g_prog[i][0], g_prog[i][1],
               g_prog[i][2], g_prog[i][3]);
}

static int is_nan_bits(uint32_t u) { return (u & 0x7F800000u) == 0x7F800000u && (u & 0x7FFFFFu); }

/* Packet of the first n vertices of g_in against n scalar runs. */
static int check_n(uint32_t n)
{
    Nv2aVshOutput got[4], ref[4], *outp[4];
    uint32_t l, w, ok = 1;
    int r4, rs = 1;

    memset(got, 0xA5, sizeof got);
    memset(ref, 0xA5, sizeof ref);
    for (l = 0; l < 4; l++) outp[l] = &got[l];
    /* The packet first: it has to notice a changed program on its own. */
    r4 = nv2a_vsh_run4((const float (*)[NV2A_VSH_INPUTS][4])g_in, n, outp);
    for (l = 0; l < n; l++)
        if (!nv2a_vsh_run((const float (*)[4])g_in[l], &ref[l]))
            rs = 0;
    g_checks++;
    if (r4 != rs) {
        printf("FAIL %s n=%u: return %d, one at a time %d\n", g_what, n, r4, rs);
        ok = 0;
    }
    for (l = 0; l < 4 && ok; l++) {
        const uint32_t *a = (const uint32_t *)&ref[l], *b = (const uint32_t *)&got[l];
        for (w = 0; w < sizeof(Nv2aVshOutput) / 4; w++) {
            if (a[w] == b[w])
                continue;
            if (l < n && is_nan_bits(a[w]) && is_nan_bits(b[w])) {
                g_nan_words++;
                continue;
            }
            printf("FAIL %s n=%u lane %u word %u: one at a time %08X, packet %08X%s\n",
                   g_what, n, l, w, a[w], b[w], l >= n ? " (a lane past n touched)" : "");
            ok = 0;
            break;
        }
    }
    if (!ok) {
        g_fails++;
        if (g_fails <= 12) {
            printf("  program:\n");
            dump_prog();
            printf("  lane 0 input v0..v3: %08X %08X %08X %08X | %08X %08X %08X %08X\n",
                   f2u(g_in[0][0][0]), f2u(g_in[0][0][1]), f2u(g_in[0][0][2]), f2u(g_in[0][0][3]),
                   f2u(g_in[0][1][0]), f2u(g_in[0][1][1]), f2u(g_in[0][1][2]), f2u(g_in[0][1][3]));
        }
    }
    return ok;
}

/* b4: every check runs the packet at 4, 3, 2 and 1 vertices. */
static void check(void)
{
    uint32_t n;
    for (n = 4; n >= 1; n--)
        check_n(n);
}

static void inputs_pool(int sa, int sb)
{
    int l, a, k;
    for (l = 0; l < 4; l++)
        for (a = 0; a < NV2A_VSH_INPUTS; a++)
            for (k = 0; k < 4; k++) {
                int s = a == 0 ? sa : a == 1 ? sb : (sa + sb);
                g_in[l][a][k] = u2f(g_pool[(uint32_t)(s * (1 + a % 3) + l * (3 + a) + k * (2 + a % 2) + a) % (uint32_t)g_npool]);
            }
}

static void inputs_random(void)
{
    int l, a, k;
    for (l = 0; l < 4; l++)
        for (a = 0; a < NV2A_VSH_INPUTS; a++)
            for (k = 0; k < 4; k++)
                g_in[l][a][k] = u2f(gen_bits());
}

static void consts_random(void)
{
    int i, k;
    for (i = 0; i < NV2A_VSH_CONSTANTS; i++) {
        float v[4];
        for (k = 0; k < 4; k++) v[k] = u2f(gen_bits());
        nv2a_vsh_set_constant((uint32_t)i, v);
    }
}

/* ---- b1 -------------------------------------------------------------------- */

static void b1(void)
{
    int m, sa, sb;
    char name[48];

    for (m = 1; m < 16; m++) {
        g_np = 0;
        emit_load(0); emit_load(1); emit_load(2);
        emit(m, 0, 0, 0, T(0), T(1), T(2), 0xF, 0, 3, 0xF, 1, 3, 0, 0, 0);
        emit(1, 0, 0, 0, T(3), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 9, 0, 0, 1);
        commit();
        snprintf(name, sizeof name, "b1 mac %d", m);
        g_what = name;
        for (sa = 0; sa < g_npool; sa++)
            for (sb = 0; sb < g_npool; sb++) {
                inputs_pool(sa, sb);
                check();
            }
    }
}

/* ---- b2 -------------------------------------------------------------------- */

static void b2(void)
{
    int i, m, oi, sc;
    char name[48];

    for (i = 1; i < 8; i++)
        for (m = 0; m < 16; m++)
            for (oi = 0; oi < 2; oi++) {
                g_np = 0;
                emit_load(0); emit_load(1); emit_load(2);
                emit(m, i, 0, 0, T(0), T(1), T(2), 0xF, 0xF, 4, 0xF, 1, 3, oi, 0, 0);
                emit(1, 0, 0, 0, T(1), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 9, 0, 0, 0);
                emit(1, 0, 0, 0, T(4), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 10, 0, 0, 1);
                commit();
                snprintf(name, sizeof name, "b2 ilu %d mac %d out_ilu %d", i, m, oi);
                g_what = name;
                for (sc = 0; sc < g_npool; sc++) {
                    inputs_pool((sc * 7) % g_npool, (sc * 11 + 3) % g_npool);
                    check();
                }
            }
}

/* ---- b3 -------------------------------------------------------------------- */

static void b3(void)
{
    static const float arl[10] = {-1.0005f, -0.001f, 0.999f, 1.999f, 5.0f, 191.0f,
                                  -300.0f, NAN, 3e9f, 2147483520.0f};
    static const int cis[6] = {0, 1, 95, 191, 200, 255};
    int ci, base, i, l, k;
    char name[48];

    for (i = 0; i < NV2A_VSH_CONSTANTS; i++) {
        float v[4];
        for (k = 0; k < 4; k++) v[k] = (float)(i * 4 + k) + 0.5f;
        nv2a_vsh_set_constant((uint32_t)i, v);
    }
    {
        const float c0[4] = {777.0f, -0.0f, INFINITY, 1e-40f};
        nv2a_vsh_set_constant(0, c0);
    }
    for (ci = 0; ci < 6; ci++)
        for (base = 0; base < 10; base++) {
            g_np = 0;
            emit(13, 0, 0, 15, I(), NOSRC, NOSRC, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            emit(1, 0, cis[ci], 0, K(VSH_XYZW), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 3, 0, 1, 0);
            emit(1, 0, cis[(ci + 2) % 6], 0, K(0x1B ^ 0xFF), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 4, 0, 1, 1);
            commit();
            snprintf(name, sizeof name, "b3 a0 ci %d base %d", cis[ci], base);
            g_what = name;
            inputs_random();
            for (l = 0; l < 4; l++)
                for (k = 0; k < 4; k++)
                    g_in[l][15][k] = arl[(base + l + k) % 10];
            check();
            /* two ARLs in a row: the second one counts */
            g_np = 0;
            emit(13, 0, 0, 15, I(), NOSRC, NOSRC, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            emit(13, 0, 0, 14, I(), NOSRC, NOSRC, 0, 0, 0, 0, 0, 0, 0, 0, 0);
            emit(1, 0, cis[ci], 0, K(VSH_XYZW), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 3, 0, 1, 1);
            commit();
            snprintf(name, sizeof name, "b3 two arl ci %d base %d", cis[ci], base);
            g_what = name;
            for (l = 0; l < 4; l++)
                for (k = 0; k < 4; k++)
                    g_in[l][14][k] = arl[(base * 3 + l + 2 * k + 1) % 10];
            check();
        }
}

/* ---- b5, b6: random programs ------------------------------------------------ */

static void random_ins(int final)
{
    VshSrc s[3];
    int k;
    for (k = 0; k < 3; k++)
        s[k] = vsh_src((int)(rnd() % 4), (int)(rnd() % 16), (int)(rnd() & 255), (int)(rnd() & 1));
    emit((int)(rnd() % 16), (int)(rnd() % 8), (int)(rnd() % 256), (int)(rnd() % 16),
         s[0], s[1], s[2], (int)(rnd() % 16), (int)(rnd() % 16), (int)(rnd() % 16),
         (int)(rnd() % 16), (int)(rnd() & 1), (int)(rnd() % 16), (int)(rnd() & 1),
         rnd() % 4 == 0, final);
}

static void random_program(void)
{
    int len = 1 + (int)(rnd() % 20), i, arl = (int)(rnd() % 2);
    g_np = 0;
    for (i = 0; i < 4; i++)
        emit_load(i);
    if (arl)
        emit(13, 0, 0, 15, I(), NOSRC, NOSRC, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    for (i = 0; i < len; i++)
        random_ins(0);
    random_ins(1);
    commit();
}

static void random_inputs_a0(void)
{
    int l, k;
    inputs_random();
    for (l = 0; l < 4; l++)
        for (k = 0; k < 4; k++)
            if (rnd() % 2)
                g_in[l][15][k] = (float)((int)(rnd() % 260u) - 30) + (rnd() % 3 ? 0.0f : 0.0004f);
}

static void b5(void)
{
    int p, r, l;
    float keep[4][NV2A_VSH_INPUTS][4];
    g_what = "b5 position";
    for (p = 0; p < 300; p++) {
        random_program();
        consts_random();
        random_inputs_a0();
        memcpy(keep, g_in, sizeof keep);
        for (r = 0; r < 4; r++) {
            for (l = 0; l < 4; l++)
                memcpy(g_in[l], keep[(l + r) & 3], sizeof g_in[l]);
            check_n(4);
        }
    }
}

static void b6(void)
{
    int p, q;
    g_what = "b6 random";
    for (p = 0; p < 4000; p++) {
        random_program();
        consts_random();
        for (q = 0; q < 8; q++) {
            random_inputs_a0();
            check_n(1 + rnd() % 4);
        }
    }
}

/* ---- b8 .. b11 -------------------------------------------------------------- */

static void b8(void)
{
    Nv2aVshOutput ref[4], got[4], *outp[4];
    float c10[4] = {1.5f, -2.0f, 0.25f, 3.0f}, after_ref[4], v[4];
    uint32_t l, w, n;

    g_what = "b8 cxt";
    g_np = 0;
    /* add c[10], c[10], v1 -> c[10]; mov oD0, c[10] */
    emit(3, 0, 10, 1, K(VSH_XYZW), NOSRC, vsh_src(2, 0, VSH_XYZW, 0), 0, 0, 0, 0xF, 0, 10, 0, 0, 0);
    emit(1, 0, 10, 0, K(VSH_XYZW), NOSRC, NOSRC, 0, 0, 0, 0xF, 1, 3, 0, 0, 1);
    commit();
    nv2a_vsh_set_cxt_write(1);
    for (n = 1; n <= 4; n++) {
        inputs_random();
        for (l = 0; l < 4; l++) {
            int k;
            for (k = 0; k < 4; k++) g_in[l][1][k] = (float)(l + 1) * 0.5f + (float)k;
        }
        nv2a_vsh_set_constant(10, c10);
        memset(ref, 0xA5, sizeof ref);
        for (l = 0; l < n; l++)
            nv2a_vsh_run((const float (*)[4])g_in[l], &ref[l]);
        memcpy(after_ref, nv2a_vsh_constant(10), sizeof after_ref);
        nv2a_vsh_set_constant(10, c10);
        memset(got, 0xA5, sizeof got);
        for (l = 0; l < 4; l++) outp[l] = &got[l];
        g_checks++;
        if (!nv2a_vsh_run4((const float (*)[NV2A_VSH_INPUTS][4])g_in, n, outp)) {
            printf("FAIL b8 cxt: run4 returned 0\n");
            g_fails++;
        }
        memcpy(v, nv2a_vsh_constant(10), sizeof v);
        if (memcmp(v, after_ref, sizeof v)) {
            printf("FAIL b8 cxt n=%u: c[10] after the packet %g %g %g %g, one by one %g %g %g %g\n", n,
                   v[0], v[1], v[2], v[3], after_ref[0], after_ref[1], after_ref[2], after_ref[3]);
            g_fails++;
        }
        for (l = 0; l < 4; l++)
            for (w = 0; w < sizeof(Nv2aVshOutput) / 4; w++)
                if (((const uint32_t *)&ref[l])[w] != ((const uint32_t *)&got[l])[w]) {
                    printf("FAIL b8 cxt n=%u lane %u word %u: one by one %08X, packet %08X\n", n, l, w,
                           ((const uint32_t *)&ref[l])[w], ((const uint32_t *)&got[l])[w]);
                    g_fails++;
                    l = 4;
                    break;
                }
    }
    nv2a_vsh_set_cxt_write(0);
}

static void b9(void)
{
    uint32_t zero[4] = {0};
    Nv2aVshOutput got, *outp[4];
    int i;

    g_what = "b9 no program";
    for (i = 0; i < NV2A_VSH_SLOTS; i++)
        nv2a_vsh_set_instruction((uint32_t)i, zero);
    nv2a_vsh_set_start_slot(0);
    inputs_random();
    memset(&got, 0xA5, sizeof got);
    outp[0] = outp[1] = outp[2] = outp[3] = &got;
    g_checks++;
    if (nv2a_vsh_run((const float (*)[4])g_in[0], &got) != 0
        || nv2a_vsh_run4((const float (*)[NV2A_VSH_INPUTS][4])g_in, 4, outp) != 0) {
        printf("FAIL b9: a run without a program returned non-zero\n");
        g_fails++;
    }
    {
        const unsigned char *p = (const unsigned char *)&got;
        for (i = 0; i < (int)sizeof got; i++)
            if (p[i] != 0xA5) { printf("FAIL b9: out touched\n"); g_fails++; break; }
    }
    if (nv2a_vsh_run4((const float (*)[NV2A_VSH_INPUTS][4])g_in, 0, outp) != 0
        || nv2a_vsh_run4((const float (*)[NV2A_VSH_INPUTS][4])g_in, 5, outp) != 0) {
        printf("FAIL b9: n of 0 or 5 returned non-zero\n");
        g_fails++;
    }
}

static void b10(void)
{
    uint32_t s1[4], w;
    int i;

    g_what = "b10 stale";
    consts_random();
    random_program();
    inputs_random();
    check();                                    /* decoded now */
    /* an instruction changes (the packet runs first in check, so it is the
     * one that has to see the change) */
    vsh_enc(s1, 2, 0, 0, 0, T(0), T(1), T(2), 0xF, 0, 0, 0xF, 1, 9, 0, 0, 0);
    nv2a_vsh_set_instruction(2, s1);
    check();
    /* a program word */
    nv2a_vsh_set_load_slot(3);
    for (i = 0; i < 4; i++) {
        w = g_prog[3][i] ^ (i == 3 ? 0x00F00000u : 0u);
        nv2a_vsh_program_word(w);
    }
    check();
    /* the start slot: the same program one slot later, slot 0 junk */
    for (i = g_np - 1; i >= 0; i--)
        nv2a_vsh_set_instruction((uint32_t)i + 1, g_prog[i]);
    nv2a_vsh_set_instruction(0, g_prog[0]);
    nv2a_vsh_set_start_slot(1);
    check();
    nv2a_vsh_set_start_slot(0);
    check();
}

static void b11(void)
{
    const float c58[4] = {320, -240, 1000, 0}, c59[4] = {320, 240, 0, 0};
    int l, k;

    g_what = "b11 epilogue";
    nv2a_vsh_set_constant(58, c58);
    nv2a_vsh_set_constant(59, c59);
    g_np = 0;
    emit(1, 0, 0, 0, I(), NOSRC, NOSRC, 0xF, 0, 0, 0xF, 1, 0, 0, 0, 0);
    /* mul o[0].xyz, R12, c[58] ; rcc R1.x, R12.w (temp field says R7) */
    emit(2, 3, 58, 0, T(12), K(VSH_XYZW), vsh_src(1, 12, VSH_WWWW, 0), 0, 0x8, 7, 0xE, 1, 0, 0, 0, 0);
    /* mad o[0].xyz, R12, R1.x, c[59] ; final */
    emit(4, 0, 59, 0, T(12), vsh_src(1, 1, VSH_XXXX, 0), K(VSH_XYZW), 0, 0, 0, 0xE, 1, 0, 0, 0, 1);
    commit();
    for (l = 0; l < 4; l++)
        for (k = 0; k < 4; k++)
            g_in[l][0][k] = (float)(l + 1) * 0.25f * (float)(k + 1) - 0.3f;
    check();
    for (l = 0; l < 4; l++) g_in[l][0][3] = (float)(l + 1);
    check();
}

static void all(void)
{
    b1();
    b2();
    b3();
    b5();
    b6();
    b8();
    b9();
    b10();
    b11();
}

int main(void)
{
    unsigned long before;
    unsigned csr = _mm_getcsr();

    pool_init();
    consts_random();
    all();
    before = g_checks;
    printf("nv2a-vsh-batch: %lu packets checked, %lu failed, NaN payload only: %lu words\n",
           g_checks, g_fails, g_nan_words);
    /* b7: the same under flush-to-zero and denormals-are-zero */
    _mm_setcsr(csr | 0x8040);
    all();
    _mm_setcsr(csr);
    printf("nv2a-vsh-batch: FTZ/DAZ: %lu packets checked, %lu failed in all, NaN payload only: %lu words\n",
           g_checks - before, g_fails, g_nan_words);
    return g_fails ? 1 : 0;
}
