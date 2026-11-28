/**
 * NV2A vertex program interpreter. See nv2a_vsh_interp.h for why it exists.
 *
 * Encoding. An instruction is four dwords; dword 0 is unused. Fields, as
 * (dword, lowest bit, width):
 *
 *   ILU op        1 25 3      MAC op        1 21 4
 *   const index   1 13 8      input index   1  9 4   (shared by A, B, C)
 *   A negate      1  8 1      A swizzle     1  0 8   (x y z w, 2 bits each,
 *   A temp        2 28 4      A mux         2 26 2    x highest)
 *   B negate      2 25 1      B swizzle     2 17 8
 *   B temp        2 13 4      B mux         2 11 2
 *   C negate      2 10 1      C swizzle     2  2 8
 *   C temp        2 0 2 (high) : 3 30 2 (low)          C mux 3 28 2
 *   MAC temp mask 3 24 4      temp dest     3 20 4
 *   ILU temp mask 3 16 4      out mask      3 12 4
 *   out to o[]    3 11 1      out address   3  3 8   (0: to c[])
 *   out from ILU  3  2 1      a0.x relative 3  1 1   final 3 0 1
 *
 * Masks are x=8 y=4 z=2 w=1. A source mux of 1 reads a temp, 2 an input,
 * 3 a constant. Temp 12 is oPos. When an instruction carries both a MAC and
 * an ILU op, the ILU's temp write goes to R1 whatever the temp field says,
 * and both units read their sources before either writes.
 *
 * The layout is checked against real programs rather than taken on trust:
 * RECOMP_VSH_DUMP disassembles each program the title uploads, and an Xbox
 * D3D program is recognisable -- DP4s against the matrix constants, ending in
 * the runtime's screen-space epilogue (RCC of R12.w, then a MAD into oPos).
 */
#include "nv2a_vsh_interp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define VSH_SSE 1
#endif
#if defined(_MSC_VER)
#define VSH_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define VSH_NOINLINE __attribute__((noinline))
#else
#define VSH_NOINLINE
#endif

static uint32_t s_program[NV2A_VSH_SLOTS][4];
static float    s_const[NV2A_VSH_CONSTANTS][4];
static uint32_t s_load_slot, s_load_word, s_start_slot;
static uint32_t s_const_load, s_const_word;
static uint32_t s_cxt_write;
static int      s_const_trace = -1;      /* RECOMP_VSH_DUMP: constant traffic */
/* The program decoded once (see decode_program), redone when a program word,
 * an instruction or the start slot changes. */
static int      s_dec_stale = 1;

static int vsh_dump_enabled(void)
{
    if (s_const_trace < 0)
        s_const_trace = getenv("RECOMP_VSH_DUMP") != NULL;
    return s_const_trace;
}

static uint32_t field(const uint32_t *ins, int dw, int lo, int width)
{
    return (ins[dw] >> lo) & ((1u << width) - 1u);
}

/* ---- uploads ------------------------------------------------------------ */

void nv2a_vsh_set_load_slot(uint32_t slot)
{
    s_load_slot = slot;
    s_load_word = 0;
}

void nv2a_vsh_program_word(uint32_t word)
{
    if (s_load_slot < NV2A_VSH_SLOTS)
        s_program[s_load_slot][s_load_word] = word;
    s_dec_stale = 1;
    if (++s_load_word == 4) {
        s_load_word = 0;
        s_load_slot++;
    }
}

void nv2a_vsh_set_start_slot(uint32_t slot)
{
    if (slot != s_start_slot)
        s_dec_stale = 1;
    s_start_slot = slot;
}
void nv2a_vsh_set_cxt_write(uint32_t enable) { s_cxt_write = enable; }
int nv2a_vsh_writes_constants(void) { return s_cxt_write != 0; }

void nv2a_vsh_set_constant_load(uint32_t index)
{
    s_const_load = index;
    s_const_word = 0;
    if (vsh_dump_enabled())
        fprintf(stderr, "  [VSH] constant load -> c[%u]\n", index);
}

void nv2a_vsh_constant_word(uint32_t word)
{
    if (s_const_load < NV2A_VSH_CONSTANTS)
        memcpy(&s_const[s_const_load][s_const_word], &word, 4);
    else if (vsh_dump_enabled()) {
        static int warned;
        if (warned++ < 8)
            fprintf(stderr, "  [VSH] constant write DROPPED (c[%u] >= %u)\n",
                    s_const_load, NV2A_VSH_CONSTANTS);
    }
    if (vsh_dump_enabled() && s_const_word == 3 && s_const_load >= 64) {
        static int shown;
        if (shown++ < 96)
            fprintf(stderr, "  [VSH] c[%u] = %.6g %.6g %.6g %.6g\n",
                    s_const_load, s_const[s_const_load][0],
                    s_const[s_const_load][1], s_const[s_const_load][2],
                    s_const[s_const_load][3]);
    }
    if (++s_const_word == 4) {
        s_const_word = 0;
        s_const_load++;
    }
}

void nv2a_vsh_set_constant(uint32_t index, const float v[4])
{
    if (index < NV2A_VSH_CONSTANTS)
        memcpy(s_const[index], v, sizeof s_const[index]);
}

void nv2a_vsh_set_instruction(uint32_t slot, const uint32_t words[4])
{
    if (slot < NV2A_VSH_SLOTS)
        memcpy(s_program[slot], words, sizeof s_program[slot]);
    s_dec_stale = 1;
}

/* ---- disassembly (RECOMP_VSH_DUMP) --------------------------------------- */

static const char *const k_mac[16] = {
    "nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
    "dst", "min", "max", "slt", "sge", "arl", "mac14", "mac15"
};
static const char *const k_ilu[8] = {
    "nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"
};

static void dis_src(char *b, size_t n, const uint32_t *ins, int which)
{
    static const char sw[] = "xyzw";
    uint32_t neg, swz, mux, reg;

    if (which == 0) {
        neg = field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        mux = field(ins, 2, 26, 2); reg = field(ins, 2, 28, 4);
    } else if (which == 1) {
        neg = field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        mux = field(ins, 2, 11, 2); reg = field(ins, 2, 13, 4);
    } else {
        neg = field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        mux = field(ins, 3, 28, 2);
        reg = (field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2);
    }
    if (mux == 1)
        snprintf(b, n, "%sR%u", neg ? "-" : "", reg);
    else if (mux == 2)
        snprintf(b, n, "%sv%u", neg ? "-" : "", field(ins, 1, 9, 4));
    else
        snprintf(b, n, "%sc[%s%u]", neg ? "-" : "",
                 field(ins, 3, 1, 1) ? "a0.x+" : "", field(ins, 1, 13, 8));
    {
        size_t l = strlen(b);
        if (l + 6 < n)
            snprintf(b + l, n - l, ".%c%c%c%c", sw[(swz >> 6) & 3],
                     sw[(swz >> 4) & 3], sw[(swz >> 2) & 3], sw[swz & 3]);
    }
}

static void dump_program(uint32_t start)
{
    uint32_t s;
    fprintf(stderr, "  [VSH] program at slot %u:\n", start);
    for (s = start; s < NV2A_VSH_SLOTS; s++) {
        const uint32_t *ins = s_program[s];
        char a[40], bb[40], c[40];
        dis_src(a, sizeof a, ins, 0);
        dis_src(bb, sizeof bb, ins, 1);
        dis_src(c, sizeof c, ins, 2);
        fprintf(stderr, "  [VSH] %3u %-4s %-4s A=%s B=%s C=%s  R%u mac%X ilu%X"
                " out%s%u m%X%s%s\n", s,
                k_mac[field(ins, 1, 21, 4)], k_ilu[field(ins, 1, 25, 3)],
                a, bb, c, field(ins, 3, 20, 4), field(ins, 3, 24, 4),
                field(ins, 3, 16, 4), field(ins, 3, 11, 1) ? "o" : "c",
                field(ins, 3, 3, 8), field(ins, 3, 12, 4),
                field(ins, 3, 2, 1) ? " ilu" : " mac",
                field(ins, 3, 0, 1) ? " FINAL" : "");
        if (field(ins, 3, 0, 1))
            break;
    }
    fflush(stderr);
}

const float *nv2a_vsh_constant(uint32_t index)
{
    return s_const[index < NV2A_VSH_CONSTANTS ? index : 0];
}

void nv2a_vsh_constant_component(uint32_t index, uint32_t comp, uint32_t word)
{
    if (index < NV2A_VSH_CONSTANTS && comp < 4)
        memcpy(&s_const[index][comp], &word, 4);
}

/* ---- execution ----------------------------------------------------------- */

typedef struct { float v[4]; } vec4;

/* One instruction's fields, decoded once per program rather than once per
 * vertex: the field extraction was most of the interpreter's time, and a 3D
 * frame runs the same program over tens of thousands of vertices. */
typedef struct {
    uint8_t neg, mux, reg, in;          /* mux 1 temp/R12, 2 input, else const */
    uint8_t sw[4];
    int16_t ci;                         /* constant index */
    uint8_t rel;                        /* + a0 */
} DecSrc;

typedef struct {
    uint8_t mac, ilu, mac_mask, ilu_mask, tdst, omask, oaddr;
    uint8_t out_ilu, out_reg, final;
    DecSrc src[3];
} DecIns;

static DecIns   s_dec[NV2A_VSH_SLOTS];
static uint32_t s_dec_n;                /* instructions up to and with FINAL; 0 none */

/* What the packet path (nv2a_vsh_run4) needs beyond DecIns, decoded with it. */
#define PK_NONE 0xFF
#define PK_TOC  0xFE                    /* output to c[] (CXT_WRITE_EN only) */
typedef struct {
    uint8_t need;      /* bit k: source k is read by the ops (pure reads: skipping the rest is exact) */
    uint8_t sel[3];    /* temp source: 0..11 R, 12 oPos; reg 13..15 -> 0 (read_src) */
    uint8_t mac_t;     /* MAC temp target 0..12, PK_NONE: mac 0 or 13, mask 0, tdst 13..15 */
    uint8_t ilu_t;     /* ILU temp target (mac ? 1 : tdst), same mapping */
    uint8_t out_t;     /* output: 0 oPos, 1..12 o[], PK_TOC c[], PK_NONE none (omask 0 or oaddr >= 13) */
} DecPk;
static DecPk    s_pk[NV2A_VSH_SLOTS];
static uint16_t s_dec_inmask;           /* inputs some source reads (mux 2), to transpose */

static uint8_t pk_temp_target(uint32_t t)
{
    return t == 12 ? 12 : (t < 12 ? (uint8_t)t : PK_NONE);
}

static void decode_src(const uint32_t *ins, int which, DecSrc *d)
{
    uint32_t swz;

    if (which == 0) {
        d->neg = (uint8_t)field(ins, 1, 8, 1); swz = field(ins, 1, 0, 8);
        d->mux = (uint8_t)field(ins, 2, 26, 2); d->reg = (uint8_t)field(ins, 2, 28, 4);
    } else if (which == 1) {
        d->neg = (uint8_t)field(ins, 2, 25, 1); swz = field(ins, 2, 17, 8);
        d->mux = (uint8_t)field(ins, 2, 11, 2); d->reg = (uint8_t)field(ins, 2, 13, 4);
    } else {
        d->neg = (uint8_t)field(ins, 2, 10, 1); swz = field(ins, 2, 2, 8);
        d->mux = (uint8_t)field(ins, 3, 28, 2);
        d->reg = (uint8_t)((field(ins, 2, 0, 2) << 2) | field(ins, 3, 30, 2));
    }
    d->sw[0] = (uint8_t)((swz >> 6) & 3);
    d->sw[1] = (uint8_t)((swz >> 4) & 3);
    d->sw[2] = (uint8_t)((swz >> 2) & 3);
    d->sw[3] = (uint8_t)(swz & 3);
    d->in = (uint8_t)field(ins, 1, 9, 4);
    d->ci = (int16_t)field(ins, 1, 13, 8);
    d->rel = (uint8_t)field(ins, 3, 1, 1);
}

static void decode_program(void)
{
    uint32_t s, n = 0;

    s_dec_stale = 0;
    s_dec_n = 0;
    s_dec_inmask = 0;
    for (s = s_start_slot; s < NV2A_VSH_SLOTS; s++, n++) {
        const uint32_t *ins = s_program[s];
        DecIns *d = &s_dec[n];
        int k;

        d->mac = (uint8_t)field(ins, 1, 21, 4);
        d->ilu = (uint8_t)field(ins, 1, 25, 3);
        d->mac_mask = (uint8_t)field(ins, 3, 24, 4);
        d->ilu_mask = (uint8_t)field(ins, 3, 16, 4);
        d->tdst = (uint8_t)field(ins, 3, 20, 4);
        d->omask = (uint8_t)field(ins, 3, 12, 4);
        d->oaddr = (uint8_t)field(ins, 3, 3, 8);
        d->out_ilu = (uint8_t)field(ins, 3, 2, 1);
        d->out_reg = (uint8_t)field(ins, 3, 11, 1);
        d->final = (uint8_t)field(ins, 3, 0, 1);
        for (k = 0; k < 3; k++)
            decode_src(ins, k, &d->src[k]);
        {
            DecPk *p = &s_pk[n];
            uint32_t m = d->mac;

            p->need = 0;
            if (m)
                p->need |= 1;
            if (m == 2 || (m >= 4 && m <= 12))
                p->need |= 2;
            if (m == 3 || m == 4 || d->ilu)
                p->need |= 4;
            for (k = 0; k < 3; k++) {
                const DecSrc *sd = &d->src[k];
                p->sel[k] = sd->reg == 12 ? 12 : (sd->reg < 12 ? sd->reg : 0);
                if (sd->mux == 2)
                    s_dec_inmask |= (uint16_t)(1u << sd->in);
            }
            p->mac_t = (!m || m == 13 || !d->mac_mask) ? PK_NONE : pk_temp_target(d->tdst);
            p->ilu_t = (!d->ilu || !d->ilu_mask) ? PK_NONE
                     : pk_temp_target(m ? 1u : d->tdst);
            p->out_t = !d->omask ? PK_NONE
                     : (!d->out_reg ? PK_TOC
                     : (d->oaddr == 0 ? 0 : (d->oaddr < 13 ? d->oaddr : PK_NONE)));
        }
        if (d->final) {
            s_dec_n = n + 1;
            return;
        }
    }
}

static vec4 read_src(const DecSrc *d, const float in[NV2A_VSH_INPUTS][4],
                     const vec4 *temp, const vec4 *opos, int a0)
{
    const float *s;
    vec4 r;

    if (d->mux == 1)
        s = (d->reg == 12) ? opos->v : (d->reg < 12 ? temp[d->reg].v : temp[0].v);
    else if (d->mux == 2)
        s = in[d->in];
    else {
        int ci = d->ci;
        if (d->rel)
            ci += a0;
        if (ci < 0 || ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        s = s_const[ci];
    }
    r.v[0] = s[d->sw[0]];
    r.v[1] = s[d->sw[1]];
    r.v[2] = s[d->sw[2]];
    r.v[3] = s[d->sw[3]];
    if (d->neg) {
        r.v[0] = -r.v[0]; r.v[1] = -r.v[1];
        r.v[2] = -r.v[2]; r.v[3] = -r.v[3];
    }
    return r;
}

static void write_masked(float *dst, const vec4 *src, uint32_t mask)
{
    if (mask & 8) dst[0] = src->v[0];
    if (mask & 4) dst[1] = src->v[1];
    if (mask & 2) dst[2] = src->v[2];
    if (mask & 1) dst[3] = src->v[3];
}

static vec4 splat(float f)
{
    vec4 r;
    r.v[0] = r.v[1] = r.v[2] = r.v[3] = f;
    return r;
}

/* MUL and MAD as the NV2A computes them: a product with a zero factor is
 * zero, even against infinity or NaN (IEEE would give NaN). Fallout's
 * lighting program multiplies the colours of unused lights, which hold leftover
 * values up to infinity, by their zero intensity; with NaN there the red
 * channel came out saturated and crates and training robots turned bright red.
 * Dot products have no such rule.
 *
 * All four lanes at once, without a branch: the rule written per component
 * as a == 0 || b == 0 ? 0 : a * b kept the compiler from vectorising the
 * hottest loop of the interpreter, and cost about a sixth of the frame by
 * Ruby's bar (66 -> 56 fps). */
static vec4 mul4_hw(const vec4 *a, const vec4 *b)
{
    vec4 r;
#ifdef VSH_SSE
    __m128 x = _mm_loadu_ps(a->v), y = _mm_loadu_ps(b->v), z = _mm_setzero_ps();
    __m128 zero = _mm_or_ps(_mm_cmpeq_ps(x, z), _mm_cmpeq_ps(y, z));
    _mm_storeu_ps(r.v, _mm_andnot_ps(zero, _mm_mul_ps(x, y)));
#else
    int i;
    for (i = 0; i < 4; i++)
        r.v[i] = a->v[i] == 0.0f || b->v[i] == 0.0f ? 0.0f : a->v[i] * b->v[i];
#endif
    return r;
}

static vec4 run_mac(uint32_t op, vec4 a, vec4 b, vec4 c, int *a0)
{
    vec4 r = a;
    int i;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: r = mul4_hw(&a, &b); break;
    case 3: for (i = 0; i < 4; i++) r.v[i] = a.v[i] + c.v[i]; break;
    case 4: r = mul4_hw(&a, &b); for (i = 0; i < 4; i++) r.v[i] += c.v[i]; break;
    case 5: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]); break;
    case 6: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + b.v[3]); break;                        /* dph */
    case 7: r = splat(a.v[0]*b.v[0] + a.v[1]*b.v[1] + a.v[2]*b.v[2]
                      + a.v[3]*b.v[3]); break;
    case 8: r.v[0] = 1.0f; r.v[1] = a.v[1] * b.v[1];            /* dst */
            r.v[2] = a.v[2]; r.v[3] = b.v[3]; break;
    case 9: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? a.v[i] : b.v[i]; break;
    case 10: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? a.v[i] : b.v[i]; break;
    case 11: for (i = 0; i < 4; i++) r.v[i] = a.v[i] < b.v[i] ? 1.0f : 0.0f; break;
    case 12: for (i = 0; i < 4; i++) r.v[i] = a.v[i] >= b.v[i] ? 1.0f : 0.0f; break;
    case 13: *a0 = (int)floorf(a.v[0] + 0.001f); break;         /* arl */
    default: break;
    }
    return r;
}

/* Not inlined: the packet path calls this same body for EXP, LOG and LIT, so
 * both paths run one copy of libm's floor/exp2/log2/pow. */
static VSH_NOINLINE vec4 run_ilu(uint32_t op, vec4 c)
{
    float x = c.v[0];
    vec4 r = c;

    switch (op) {
    case 1: break;                                            /* mov */
    case 2: r = splat(x == 0.0f ? INFINITY : 1.0f / x); break;  /* rcp */
    case 3: {                                                  /* rcc */
        float f = 1.0f / x;
        if (fabsf(f) < 5.42101e-20f) f = f < 0 ? -5.42101e-20f : 5.42101e-20f;
        if (fabsf(f) > 1.884467e19f) f = f < 0 ? -1.884467e19f : 1.884467e19f;
        r = splat(f);
        break;
    }
    case 4: r = splat(1.0f / sqrtf(fabsf(x))); break;           /* rsq */
    case 5: {                                                  /* exp */
        float fl = floorf(x);
        r.v[0] = exp2f(fl); r.v[1] = x - fl; r.v[2] = exp2f(x); r.v[3] = 1.0f;
        break;
    }
    case 6: {                                                  /* log */
        float ax = fabsf(x);
        if (ax == 0.0f) {
            r.v[0] = r.v[2] = -INFINITY; r.v[1] = 1.0f;
        } else {
            float e = floorf(log2f(ax));
            r.v[0] = e; r.v[1] = ax / exp2f(e); r.v[2] = log2f(ax);
        }
        r.v[3] = 1.0f;
        break;
    }
    case 7: {                                                  /* lit */
        float nl = c.v[0] > 0.0f ? c.v[0] : 0.0f;
        float nh = c.v[1] > 0.0f ? c.v[1] : 0.0f;
        float p = c.v[3] < -127.9961f ? -127.9961f
                : (c.v[3] > 127.9961f ? 127.9961f : c.v[3]);
        r.v[0] = 1.0f; r.v[1] = nl;
        r.v[2] = c.v[0] > 0.0f ? powf(nh, p) : 0.0f; r.v[3] = 1.0f;
        break;
    }
    default: break;
    }
    return r;
}

static int      s_dump = -1;
static uint32_t s_dumped[16];
static int      s_ndumped;

static void vsh_dump_new_program(void)
{
    if (s_dump < 0)
        s_dump = getenv("RECOMP_VSH_DUMP") != NULL;
    if (s_dump && s_ndumped < 16) {
        /* By content: titles reload different programs into the same slot. */
        uint32_t h = 2166136261u, t;
        int i, seen = 0;
        for (t = s_start_slot; t < NV2A_VSH_SLOTS; t++) {
            for (i = 0; i < 4; i++)
                h = (h ^ s_program[t][i]) * 16777619u;
            if (field(s_program[t], 3, 0, 1))
                break;
        }
        for (i = 0; i < s_ndumped; i++)
            if (s_dumped[i] == h) seen = 1;
        if (!seen) {
            s_dumped[s_ndumped++] = h;
            dump_program(s_start_slot);
        }
    }
}

int nv2a_vsh_run(const float in[NV2A_VSH_INPUTS][4], Nv2aVshOutput *out)
{
    vec4 temp[12], opos;
    float outregs[13][4];
    int a0 = 0;
    uint32_t s;

    vsh_dump_new_program();

    memset(temp, 0, sizeof temp);
    memset(&opos, 0, sizeof opos);
    memset(outregs, 0, sizeof outregs);
    outregs[3][3] = outregs[4][3] = 1.0f;      /* colours default opaque */
    /* Unwritten texture coordinates are (0,0,0,1), as xemu initialises them:
     * a projective stage divides by q, and q = 0 would put every texel of an
     * unwritten stage at infinity. */
    outregs[9][3] = outregs[10][3] = outregs[11][3] = outregs[12][3] = 1.0f;

    if (s_dec_stale)
        decode_program();
    for (s = 0; s < s_dec_n; s++) {
        const DecIns *d = &s_dec[s];
        vec4 a = read_src(&d->src[0], in, temp, &opos, a0);
        vec4 b = read_src(&d->src[1], in, temp, &opos, a0);
        vec4 c = read_src(&d->src[2], in, temp, &opos, a0);
        vec4 mres = {{0, 0, 0, 0}}, ires = {{0, 0, 0, 0}};

        if (d->mac)
            mres = run_mac(d->mac, a, b, c, &a0);
        if (d->ilu)
            ires = run_ilu(d->ilu, c);

        if (d->mac && d->mac != 13 && d->mac_mask) {
            float *t = d->tdst == 12 ? opos.v : (d->tdst < 12 ? temp[d->tdst].v : NULL);
            if (t) write_masked(t, &mres, d->mac_mask);
        }
        if (d->ilu && d->ilu_mask) {
            /* Paired with any MAC op, the ILU can only write R1 -- even when
             * the MAC half writes no temp at all. The D3D epilogue is exactly
             * that: `mul o[0].xyz` beside `rcc R1.x`, then `mad` with R1.x.
             * Sending the rcc to the temp field (R7 there) left R1.x at 0 and
             * put every vertex of every 3D batch at c[59]. */
            uint32_t it = d->mac ? 1u : d->tdst;
            float *t = it == 12 ? opos.v : (it < 12 ? temp[it].v : NULL);
            if (t) write_masked(t, &ires, d->ilu_mask);
        }
        if (d->omask) {
            const vec4 *src = d->out_ilu ? &ires : &mres;
            if (!d->out_reg) {                             /* to c[] */
                if (s_cxt_write && d->oaddr < NV2A_VSH_CONSTANTS)
                    write_masked(s_const[d->oaddr], src, d->omask);
            } else if (d->oaddr == 0) {
                write_masked(opos.v, src, d->omask);
            } else if (d->oaddr < 13) {
                write_masked(outregs[d->oaddr], src, d->omask);
            }
        }
        if (d->final) {
            memcpy(out->pos, opos.v, sizeof out->pos);
            memcpy(out->d0, outregs[3], sizeof out->d0);
            memcpy(out->d1, outregs[4], sizeof out->d1);
            memcpy(out->fog, outregs[5], sizeof out->fog);
            memcpy(out->tex[0], outregs[9], sizeof out->tex[0]);
            memcpy(out->tex[1], outregs[10], sizeof out->tex[1]);
            memcpy(out->tex[2], outregs[11], sizeof out->tex[2]);
            memcpy(out->tex[3], outregs[12], sizeof out->tex[3]);
            out->pts = outregs[6][0];
            return 1;
        }
    }
    return 0;
}

/* ---- four vertices at once ------------------------------------------------ */

#ifdef VSH_SSE
/* One vertex program over up to four vertices, structure of arrays: a register
 * is four __m128, one per component, lane = vertex. Every lane does exactly
 * the float operations nv2a_vsh_run does for its vertex, in the same order, so
 * the results are bit for bit the same (but for the payload of a NaN that comes
 * out of two NaN operands, which x86 takes from whichever operand the compiler
 * put first, and even the two scalar builds disagree on that). Details that
 * follow the scalar machine code and not its C source:
 *  - MUL/MAD: b * a, the zero rule by compare masks, as mul4_hw;
 *  - MAX: MSVC compiles `a >= b ? a : b` as maxps(a, b), which is a > b ? a : b
 *    -- the two differ only on +0/-0 pairs, and the packet does what the scalar
 *    binary does (tests/nv2a_vsh batch test catches a change);
 *  - EXP, LOG, LIT call the scalar run_ilu lane by lane (libm, no SSE form);
 *  - with CXT_WRITE_EN one vertex's run changes the next one's constants, so
 *    the lanes run one by one in order through nv2a_vsh_run;
 *  - MXCSR (FTZ/DAZ) is the caller's, as for the scalar path. */
typedef struct { __m128 c[4]; } V4;

#define VSH_SIGN  _mm_set1_ps(-0.0f)
#define VSH_ABS   _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))

static void pk_read(const DecSrc *d, uint8_t sel, const V4 *t, const V4 *vin,
                    const int a0[4], V4 *r)
{
    int k;

    if (d->mux == 1 || d->mux == 2) {
        const V4 *s = d->mux == 1 ? &t[sel] : &vin[d->in];
        for (k = 0; k < 4; k++)
            r->c[k] = s->c[d->sw[k]];
    } else if (!d->rel) {
        int ci = d->ci;
        if (ci >= NV2A_VSH_CONSTANTS)
            ci = 0;
        for (k = 0; k < 4; k++)
            r->c[k] = _mm_set1_ps(s_const[ci][d->sw[k]]);
    } else {
        int ci[4], l;
        for (l = 0; l < 4; l++) {
            /* Wraps like the scalar int addition. */
            ci[l] = (int)((uint32_t)d->ci + (uint32_t)a0[l]);
            if (ci[l] < 0 || ci[l] >= NV2A_VSH_CONSTANTS)
                ci[l] = 0;
        }
        for (k = 0; k < 4; k++) {
            int w = d->sw[k];
            r->c[k] = _mm_setr_ps(s_const[ci[0]][w], s_const[ci[1]][w],
                                  s_const[ci[2]][w], s_const[ci[3]][w]);
        }
    }
    if (d->neg)
        for (k = 0; k < 4; k++)
            r->c[k] = _mm_xor_ps(r->c[k], VSH_SIGN);
}

static __m128 pk_mul_hw(__m128 x, __m128 y)
{
    __m128 zero = _mm_or_ps(_mm_cmpeq_ps(y, _mm_setzero_ps()),
                            _mm_cmpeq_ps(x, _mm_setzero_ps()));
    return _mm_andnot_ps(zero, _mm_mul_ps(y, x));
}

static void pk_mac(uint32_t op, const V4 *a, const V4 *b, const V4 *c, V4 *r,
                   int a0[4], uint32_t n)
{
    const __m128 one = _mm_set1_ps(1.0f);
    __m128 s;
    int k;

    *r = *a;
    switch (op) {
    case 2: for (k = 0; k < 4; k++) r->c[k] = pk_mul_hw(a->c[k], b->c[k]); break;
    case 3: for (k = 0; k < 4; k++) r->c[k] = _mm_add_ps(a->c[k], c->c[k]); break;
    case 4: for (k = 0; k < 4; k++)
                r->c[k] = _mm_add_ps(pk_mul_hw(a->c[k], b->c[k]), c->c[k]);
            break;
    case 5: case 6: case 7:
        s = _mm_add_ps(_mm_mul_ps(b->c[1], a->c[1]), _mm_mul_ps(b->c[0], a->c[0]));
        s = _mm_add_ps(s, _mm_mul_ps(b->c[2], a->c[2]));
        if (op == 6)
            s = _mm_add_ps(s, b->c[3]);
        else if (op == 7)
            s = _mm_add_ps(s, _mm_mul_ps(b->c[3], a->c[3]));
        for (k = 0; k < 4; k++) r->c[k] = s;
        break;
    case 8:                                                 /* dst */
        r->c[0] = one;
        r->c[1] = _mm_mul_ps(b->c[1], a->c[1]);
        r->c[2] = a->c[2];
        r->c[3] = b->c[3];
        break;
    case 9:  for (k = 0; k < 4; k++) r->c[k] = _mm_min_ps(a->c[k], b->c[k]); break;
    case 10: for (k = 0; k < 4; k++) r->c[k] = _mm_max_ps(a->c[k], b->c[k]); break;
    case 11: for (k = 0; k < 4; k++)
                 r->c[k] = _mm_and_ps(_mm_cmplt_ps(a->c[k], b->c[k]), one);
             break;
    case 12: for (k = 0; k < 4; k++)
                 r->c[k] = _mm_and_ps(_mm_cmple_ps(b->c[k], a->c[k]), one);
             break;
    case 13: {                                              /* arl */
        float ax[4];
        uint32_t l;
        _mm_storeu_ps(ax, a->c[0]);
        for (l = 0; l < n; l++)
            a0[l] = (int)floorf(ax[l] + 0.001f);
        break;
    }
    default: break;                                         /* mov, 14, 15 */
    }
}

static __m128 pk_sel(__m128 m, __m128 a, __m128 b)
{
    return _mm_or_ps(_mm_and_ps(m, a), _mm_andnot_ps(m, b));
}

static void pk_ilu(uint32_t op, const V4 *c, V4 *r, uint32_t n)
{
    const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
    __m128 x = c->c[0], f;
    int k;

    switch (op) {
    case 1: *r = *c; return;
    case 2: {                                               /* rcp */
        __m128 z = _mm_cmpeq_ps(x, zero);
        f = pk_sel(z, _mm_set1_ps(INFINITY), _mm_div_ps(one, x));
        break;
    }
    case 3: {                                               /* rcc */
        __m128 m, ng;
        f = _mm_div_ps(one, x);
        m = _mm_cmplt_ps(_mm_and_ps(f, VSH_ABS), _mm_set1_ps(5.42101e-20f));
        ng = _mm_cmplt_ps(f, zero);
        f = pk_sel(m, pk_sel(ng, _mm_set1_ps(-5.42101e-20f), _mm_set1_ps(5.42101e-20f)), f);
        m = _mm_cmpgt_ps(_mm_and_ps(f, VSH_ABS), _mm_set1_ps(1.884467e19f));
        ng = _mm_cmplt_ps(f, zero);
        f = pk_sel(m, pk_sel(ng, _mm_set1_ps(-1.884467e19f), _mm_set1_ps(1.884467e19f)), f);
        break;
    }
    case 4:                                                 /* rsq */
        f = _mm_div_ps(one, _mm_sqrt_ps(_mm_and_ps(x, VSH_ABS)));
        break;
    case 5: case 6: case 7: {                               /* exp, log, lit */
        float cc[4][4], rr[4][4];
        uint32_t l;
        for (k = 0; k < 4; k++) {
            _mm_storeu_ps(cc[k], c->c[k]);
            _mm_storeu_ps(rr[k], zero);
        }
        for (l = 0; l < n; l++) {
            vec4 v, o;
            for (k = 0; k < 4; k++) v.v[k] = cc[k][l];
            o = run_ilu(op, v);
            for (k = 0; k < 4; k++) rr[k][l] = o.v[k];
        }
        for (k = 0; k < 4; k++) r->c[k] = _mm_loadu_ps(rr[k]);
        return;
    }
    default:
        for (k = 0; k < 4; k++) r->c[k] = zero;
        return;
    }
    for (k = 0; k < 4; k++) r->c[k] = f;
}

static void pk_write(V4 *dst, const V4 *src, uint32_t mask)
{
    if (mask & 8) dst->c[0] = src->c[0];
    if (mask & 4) dst->c[1] = src->c[1];
    if (mask & 2) dst->c[2] = src->c[2];
    if (mask & 1) dst->c[3] = src->c[3];
}

/* Lane l of v (a vec4 per lane) to dst[l], for the first n lanes. */
static void pk_store(const V4 *v, uint32_t n, float *const dst[4])
{
    __m128 r0 = v->c[0], r1 = v->c[1], r2 = v->c[2], r3 = v->c[3];

    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst[0], r0);
    if (n > 1) _mm_storeu_ps(dst[1], r1);
    if (n > 2) _mm_storeu_ps(dst[2], r2);
    if (n > 3) _mm_storeu_ps(dst[3], r3);
}
#endif /* VSH_SSE */

int nv2a_vsh_run4(const float in[][NV2A_VSH_INPUTS][4], uint32_t n,
                  Nv2aVshOutput *const out[])
{
    uint32_t l;

    if (n == 0 || n > NV2A_VSH_LANES)
        return 0;
    vsh_dump_new_program();
    if (s_cxt_write) {
        for (l = 0; l < n; l++)
            if (!nv2a_vsh_run(in[l], out[l]))
                return 0;
        return 1;
    }
    if (s_dec_stale)
        decode_program();
    if (!s_dec_n)
        return 0;
#ifndef VSH_SSE
    for (l = 0; l < n; l++)
        if (!nv2a_vsh_run(in[l], out[l]))
            return 0;
    return 1;
#else
    {
        V4 t[13], o[13], vin[16];
        int a0[4] = {0, 0, 0, 0};
        const __m128 one = _mm_set1_ps(1.0f), zero = _mm_setzero_ps();
        uint32_t s, i;
        int k;

        for (i = 0; i < 13; i++)
            for (k = 0; k < 4; k++)
                t[i].c[k] = o[i].c[k] = zero;
        o[3].c[3] = o[4].c[3] = one;
        o[9].c[3] = o[10].c[3] = o[11].c[3] = o[12].c[3] = one;

        for (i = 0; i < 16; i++) {
            __m128 r0, r1, r2, r3;
            if (!(s_dec_inmask & (1u << i)))
                continue;
            r0 = _mm_loadu_ps(in[0][i]);
            r1 = _mm_loadu_ps(in[n > 1 ? 1 : 0][i]);
            r2 = _mm_loadu_ps(in[n > 2 ? 2 : 0][i]);
            r3 = _mm_loadu_ps(in[n > 3 ? 3 : 0][i]);
            _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
            vin[i].c[0] = r0; vin[i].c[1] = r1; vin[i].c[2] = r2; vin[i].c[3] = r3;
        }

        for (s = 0; s < s_dec_n; s++) {
            const DecIns *d = &s_dec[s];
            const DecPk *p = &s_pk[s];
            V4 a, b, c, mres, ires;

            for (k = 0; k < 4; k++)
                a.c[k] = b.c[k] = c.c[k] = mres.c[k] = ires.c[k] = zero;
            if (p->need & 1) pk_read(&d->src[0], p->sel[0], t, vin, a0, &a);
            if (p->need & 2) pk_read(&d->src[1], p->sel[1], t, vin, a0, &b);
            if (p->need & 4) pk_read(&d->src[2], p->sel[2], t, vin, a0, &c);

            if (d->mac)
                pk_mac(d->mac, &a, &b, &c, &mres, a0, n);
            if (d->ilu)
                pk_ilu(d->ilu, &c, &ires, n);

            if (p->mac_t != PK_NONE)
                pk_write(&t[p->mac_t], &mres, d->mac_mask);
            if (p->ilu_t != PK_NONE)
                pk_write(&t[p->ilu_t], &ires, d->ilu_mask);
            if (p->out_t != PK_NONE && p->out_t != PK_TOC)
                pk_write(p->out_t == 0 ? &t[12] : &o[p->out_t],
                         d->out_ilu ? &ires : &mres, d->omask);

            if (d->final) {
                float *dst[4];
                float pp[4];

                for (l = 0; l < n; l++) dst[l] = out[l]->pos;
                pk_store(&t[12], n, dst);
                for (l = 0; l < n; l++) dst[l] = out[l]->d0;
                pk_store(&o[3], n, dst);
                for (l = 0; l < n; l++) dst[l] = out[l]->d1;
                pk_store(&o[4], n, dst);
                for (l = 0; l < n; l++) dst[l] = out[l]->fog;
                pk_store(&o[5], n, dst);
                for (i = 0; i < 4; i++) {
                    for (l = 0; l < n; l++) dst[l] = out[l]->tex[i];
                    pk_store(&o[9 + i], n, dst);
                }
                _mm_storeu_ps(pp, o[6].c[0]);
                for (l = 0; l < n; l++) out[l]->pts = pp[l];
                return 1;
            }
        }
        return 0;
    }
#endif
}
