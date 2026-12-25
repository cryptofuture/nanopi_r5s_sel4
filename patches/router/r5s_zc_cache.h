/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once

#if !defined(CONFIG_PLAT_RK3568) || !defined(CONFIG_ARM_HYPERVISOR_SUPPORT) || CONFIG_L1_CACHE_LINE_SIZE_BITS != 6
#error "R5S pool maintenance requires the RK3568 kernel direct map and 64-byte lines"
#endif

_Static_assert((R5S_ZC_BASE | R5S_ZC_BYTES) % 2048 == 0, "Partial R5S pool slot");

#ifndef R5S_DC
#define R5S_DC(op, address) asm volatile("dc " #op ", %0" : : "r"(address) : "memory")
#endif

static inline bool_t r5s_zc_flush(word_t label, vptr_t start, vptr_t end, paddr_t pstart)
{
    /* doFlush uses an inclusive end. Allow one or two 2 KiB pool slots
     * (same-page AfterRx pair). Partial lines, unaligned starts, and larger
     * spans stay on the stock seL4 path. CleanInvalidate remains a single
     * full slot (BeforeRx re-arm). */
    if ((label != ARMVSpaceClean_Data && label != ARMVSpaceInvalidate_Data &&
         label != ARMVSpaceCleanInvalidate_Data) ||
        pstart < R5S_ZC_BASE || pstart - R5S_ZC_BASE >= R5S_ZC_BYTES ||
        ((start | pstart) & 2047) || (end & 63) != 63 || end < start || end - start >= 4096 ||
        (label == ARMVSpaceCleanInvalidate_Data && end - start != 2047)) {
        return false;
    }

    word_t span = end - start;
    paddr_t last = pstart + span;
    if (last < pstart || last - R5S_ZC_BASE >= R5S_ZC_BYTES) {
        return false;
    }
    /* Independent lines within one pass can overlap. Complete each pass before changing phase. */
    dmb();
    if (label == ARMVSpaceInvalidate_Data) {
        plat_invalidateL2Range(pstart, last);
        for (word_t off = 0; off <= span; off += 64) {
            R5S_DC(ivac, start + off);
        }
        dsb();
        return true;
    }

    for (word_t off = 0; off <= span; off += 64) {
        R5S_DC(cvac, start + off);
    }
    dsb();
    if (label == ARMVSpaceClean_Data) {
        plat_cleanL2Range(pstart, last);
    } else {
        plat_cleanInvalidateL2Range(pstart, last);
        for (word_t off = 0; off <= span; off += 64) {
            R5S_DC(civac, start + off);
        }
        dsb();
    }
    return true;
}
