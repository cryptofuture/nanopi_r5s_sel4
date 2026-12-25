/* SPDX-License-Identifier: GPL-2.0-only */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

typedef uintptr_t word_t, vptr_t, paddr_t;
typedef bool bool_t;
enum { ARMVSpaceClean_Data, ARMVSpaceInvalidate_Data, ARMVSpaceCleanInvalidate_Data, ARMPageClean_Data };
enum { cvac, ivac, civac, DMB, DSB, CLEAN, INVALIDATE, BOTH };
#define CONFIG_PLAT_RK3568 1
#define CONFIG_ARM_HYPERVISOR_SUPPORT 1
#define CONFIG_L1_CACHE_LINE_SIZE_BITS 6
#define R5S_ZC_BASE 0x24600000ul
#define R5S_ZC_BYTES 0x200000ul

static uintptr_t pa, va, length;
static unsigned events[68], count;

static void record(unsigned op, uintptr_t address, uintptr_t last)
{
    assert(count < 68);
    if (op <= civac) {
        unsigned first = op == civac ? 35 : (op == ivac ? 2 : 1);
        assert(address == va + (count - first) * 64 && address < va + length);
    } else if (op >= CLEAN) {
        assert(address == pa && last == pa + length - 1);
    }
    events[count++] = op;
}

#define dmb() record(DMB, 0, 0)
#define dsb() record(DSB, 0, 0)
#define R5S_DC(op, addr) record(op, addr, 0)
#define plat_cleanL2Range(a, b) record(CLEAN, a, b)
#define plat_invalidateL2Range(a, b) record(INVALIDATE, a, b)
#define plat_cleanInvalidateL2Range(a, b) record(BOTH, a, b)
#include "../patches/router/r5s_zc_cache.h"

static void check(unsigned label, unsigned bytes)
{
    count = 0;
    length = bytes;
    assert(r5s_zc_flush(label, va, va + length - 1, pa));
    unsigned i = 0;
    bool rx = label == ARMVSpaceInvalidate_Data;
    assert(events[i++] == DMB);
    if (rx) assert(events[i++] == INVALIDATE);
    for (unsigned line = 0; line < bytes / 64; ++line) assert(events[i++] == (rx ? ivac : cvac));
    assert(events[i++] == DSB);
    if (label == ARMVSpaceClean_Data) assert(events[i++] == CLEAN);
    if (label == ARMVSpaceCleanInvalidate_Data) {
        assert(events[i++] == BOTH);
        for (unsigned line = 0; line < 32; ++line) assert(events[i++] == civac);
        assert(events[i++] == DSB);
    }
    assert(count == i);
}

int main(void)
{
    for (pa = R5S_ZC_BASE; pa < R5S_ZC_BASE + R5S_ZC_BYTES; pa += R5S_ZC_BYTES - 2048) {
        va = pa + 0xffff000000000000ul;
        for (unsigned bytes = 64; bytes <= 2048; bytes += 64) {
            check(ARMVSpaceClean_Data, bytes);
            check(ARMVSpaceInvalidate_Data, bytes);
        }
        check(ARMVSpaceCleanInvalidate_Data, 2048);
    }
    count = 0;
    pa = R5S_ZC_BASE;
    assert(!r5s_zc_flush(ARMPageClean_Data, va, va + 63, pa));
    assert(!r5s_zc_flush(ARMVSpaceCleanInvalidate_Data, va, va + 63, pa));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 62, pa));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va + 1, va + 63, pa));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va - 1, pa));
    /* Two 2 KiB slots: inclusive span 4095 is the pair maximum. */
    length = 4096;
    assert(r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 4095, pa));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 4096, pa));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 4111, pa));
    assert(!r5s_zc_flush(ARMVSpaceCleanInvalidate_Data, va, va + 4095, pa));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 63, pa + 64));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 63, pa - 2048));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 63, pa + R5S_ZC_BYTES));
    assert(!r5s_zc_flush(ARMVSpaceInvalidate_Data, va, va + 4095, pa + R5S_ZC_BYTES - 2048));
    assert(count != 0);
}
