/* GICv3 ITS + LPI enablement for RK3568 (NanoPi R5S).
 *
 * Maps MSI doorbells through GITS_TRANSLATER to LPI INTIDs 8192+.
 * IRQ caps remain ordinary seL4 IRQHandler objects in the NIC PD.
 */
#pragma once

#include <stdint.h>
#include <util.h>

/* Captured board DTS: arm,gic-v3-its @ 0xfd440000 size 0x20000. */
#define R5S_ITS_PADDR        0xfd440000ul
#define R5S_ITS_SIZE         0x20000ul
#define R5S_ITS_TRANSLATER   (R5S_ITS_PADDR + 0x10000ul)

/* LPI range granted to MSI-X vectors. 8192 is the GICv3 LPI base. */
#define R5S_LPI_BASE         8192u
#define R5S_LPI_COUNT        32u
#define R5S_LPI_LAST         (R5S_LPI_BASE + R5S_LPI_COUNT - 1u)

/* EventID (MSI data) maps 1:1 onto LPI = R5S_LPI_BASE + event. */
#define R5S_ITS_MAX_DEVICES  32u
#define R5S_ITS_MAX_ITE      32u

void r5s_its_init(void);
/* Bind PCIe RID (bus:dev.fn) so EventID i → LPI R5S_LPI_BASE+i, CPU 0. */
int r5s_its_map_device(uint16_t rid, unsigned event_count);
/* Doorbell address for MSI-X table programming. */
uint64_t r5s_its_translater_address(void);
