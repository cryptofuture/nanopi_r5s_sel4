#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uintptr_t word_t;
typedef bool bool_t;
#include "../patches/router/gic_v3_its.h"

#define BIT(n) (UINT64_C(1) << (n))
#define MASK(n) (BIT(n) - 1)
#define ALIGN(n) __attribute__((aligned(n)))
#define GIC_PRI_IRQ 0xa0
#define cleanByVA(va, pa) ((void)0)
#define dsb() ((void)0)
#define addrFromKPPtr(p) ((uintptr_t)(p) & UINT32_MAX)
static uint64_t its[64], rdists[0x80000 / 8];
static word_t gic_rdist_map[4];
static bool stalled;

static word_t registers(void)
{
    its[0x90 / 8] = stalled ? 1 : its[0x88 / 8];
    return (word_t)its;
}

#define GITS_PPTR registers()
#define GICR_PPTR ((word_t)rdists)
#include "gic_v3_its.c"

int main(void)
{
    ITS32(0) = BIT(31);
    ITS64(8) = 1 | (15 << 13) | BIT(19);
    ITS64(0x100) = BIT(56) | (7ull << 48);
    ITS64(0x108) = BIT(58) | (7ull << 48);
    for (unsigned core = 2; core <= 3; core++) {
        word_t rd = gic_rdist_map[core] = GICR_PPTR + core * 0x20000;
        RD64(8) = 1;
    }
    r5s_lpi_mask(284, true);
    assert(!attempted);
    for (unsigned irq = 284; irq <= 287; irq++) {
        r5s_lpi_mask(irq, false);
        assert(ready && properties[irq - 284] == 0xa3);
    }
    assert(writer == 20);
    for (unsigned p = 0; p < 2; p++) {
        unsigned i = p * 6;
        uint64_t device = (p ? 0x1100ull : 0x100ull) << 32;
        assert(commands[i][0] == 9 && commands[i][2] == (BIT(63) | (0xfd4a0000ul + p * 0x20000) | p));
        assert(commands[i + 2][0] == (device | 8) && commands[i + 2][1] == 0);
        assert(commands[i + 2][2] == (BIT(63) | addrFromKPPtr(itt[p])));
        for (unsigned e = 0; e < 2; e++) {
            uint64_t *cmd = commands[i + 3 + e];
            assert(cmd[0] == (device | 10) && cmd[2] == p);
            assert(cmd[1] == (((8192ull + p * 2 + e) << 32) | e));
        }
    }
    for (int i = 0; i < 64; i++) {
        r5s_lpi_mask(287, true);
        assert(properties[3] == 0xa2 && properties[2] == 0xa3);
        r5s_lpi_mask(287, false);
    }
    assert(writer == 20 && commands[18][0] == ((0x1100ull << 32) | 12));
    assert(commands[18][1] == 1 && commands[19][0] == 5);
    stalled = true;
    r5s_lpi_mask(284, true);
    assert(!ready && ITS32(0) == 0);
}
