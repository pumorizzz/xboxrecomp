/* Encoder for NV2A vertex program instructions, for the tests. The layout is
 * the table at the top of src/kernel/nv2a_vsh_interp.c (and src() in
 * nv2a_vsh_test.c): dword 0 unused, C's temp register split over dword 2
 * (high two bits) and dword 3 (low two bits). */
#ifndef VSH_ENCODE_H
#define VSH_ENCODE_H

#include <stdint.h>
#include <string.h>

typedef struct { int mux, reg, swz, neg; } VshSrc;     /* mux 1 temp, 2 input, 3/0 const */

#define VSH_XYZW 0x1B
#define VSH_XXXX 0x00
#define VSH_YYYY 0x55
#define VSH_ZZZZ 0xAA
#define VSH_WWWW 0xFF

static inline VshSrc vsh_src(int mux, int reg, int swz, int neg)
{
    VshSrc s;
    s.mux = mux; s.reg = reg; s.swz = swz; s.neg = neg;
    return s;
}

static inline void vsh_enc(uint32_t w[4], int mac, int ilu, int ci, int in,
                           VshSrc a, VshSrc b, VshSrc c,
                           int mac_mask, int ilu_mask, int tdst, int omask,
                           int out_reg, int oaddr, int out_ilu, int rel, int final)
{
    memset(w, 0, 4 * sizeof w[0]);
    w[1] = ((uint32_t)(ilu & 7) << 25) | ((uint32_t)(mac & 15) << 21)
         | ((uint32_t)(ci & 255) << 13) | ((uint32_t)(in & 15) << 9)
         | ((uint32_t)(a.neg & 1) << 8) | (uint32_t)(a.swz & 255);
    w[2] = ((uint32_t)(a.reg & 15) << 28) | ((uint32_t)(a.mux & 3) << 26)
         | ((uint32_t)(b.neg & 1) << 25) | ((uint32_t)(b.swz & 255) << 17)
         | ((uint32_t)(b.reg & 15) << 13) | ((uint32_t)(b.mux & 3) << 11)
         | ((uint32_t)(c.neg & 1) << 10) | ((uint32_t)(c.swz & 255) << 2)
         | (uint32_t)((c.reg >> 2) & 3);
    w[3] = ((uint32_t)(c.mux & 3) << 28) | ((uint32_t)(c.reg & 3) << 30)
         | ((uint32_t)(mac_mask & 15) << 24) | ((uint32_t)(tdst & 15) << 20)
         | ((uint32_t)(ilu_mask & 15) << 16) | ((uint32_t)(omask & 15) << 12)
         | ((uint32_t)(out_reg & 1) << 11) | ((uint32_t)(oaddr & 255) << 3)
         | ((uint32_t)(out_ilu & 1) << 2) | ((uint32_t)(rel & 1) << 1)
         | (uint32_t)(final & 1);
}

#endif
