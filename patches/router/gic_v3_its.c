/* GICv3 ITS tables + LPI enable for RK3568 NanoPi R5S.
 * Called from gicv3_init on the boot CPU. Tables live in kernel BSS
 * and are cleaned to PoC before GITS_BASER programming (DTS dma-noncoherent).
 */
#include <config.h>
#include <types.h>
#include <util.h>
#include <arch/machine/gic_v3.h>
#include <arch/machine/gic_v3_its.h>

/* GITS register offsets (IHI0069) */
#define GITS_CTLR           0x0000
#define GITS_IIDR           0x0004
#define GITS_TYPER          0x0008
#define GITS_CBASER         0x0080
#define GITS_CWRITER        0x0088
#define GITS_CREADR         0x0090
#define GITS_BASER(n)       (0x0100 + 8u * (n))

#define GITS_CTLR_ENABLE            BIT(0)
#define GITS_CTLR_ITS_NUMBER_SHIFT  4
#define GITS_CTLR_QUIET             BIT(31)

#define GITS_BASER_VALID            BIT(0)
#define GITS_BASER_SHAREABILITY_SHIFT 10
#define GITS_BASER_INNER_CACHEABLE  BIT(59)
#define GITS_BASER_OUTER_CACHEABLE  BIT(60)
#define GITS_BASER_TYPE_DEVICE      (0x1ul << 56)
#define GITS_BASER_TYPE_COLLECTION  (0x2ul << 56)
#define GITS_BASER_ENTRY_SIZE_SHIFT 48
#define GITS_BASER_ENTRY_SIZE_8     (0x2ul << GITS_BASER_ENTRY_SIZE_SHIFT)
#define GITS_BASER_ENTRY_SIZE_16    (0x4ul << GITS_BASER_ENTRY_SIZE_SHIFT)
#define GITS_BASER_SIZE_PAGES_SHIFT 0

#define GICR_WAKER                  0x0014
#define GICR_PWRR                   0x0024
#define GICR_CTLR                   0x0000
#define GICR_INVLPIR                0x0040
#define GICR_INVALLR                0x0048
#define GICR_PROPBASER              0x0070
#define GICR_PENDBASER              0x0080

#define GICR_CTLR_ENABLE_LPIS       BIT(4)
#define GICR_CTLR_RWP               BIT(3)
#define GICR_PWRR_RDP               BIT(0)
#define GICR_PWRR_RDG               BIT(1)

/* Tables: device 8-byte ITT entries, collection 16-byte entries. */
struct r5s_its_ite {
    uint64_t word;
};

struct r5s_its_col {
    uint64_t target;
    uint64_t col_id;
};

static struct r5s_its_ite r5s_itt[R5S_ITS_MAX_DEVICES][R5S_ITS_MAX_ITE] ALIGN(4096);
static struct r5s_its_col r5s_collections[4] ALIGN(4096);
static uint64_t r5s_device_table[R5S_ITS_MAX_DEVICES] ALIGN(4096);
static uint64_t r5s_lpi_pending[R5S_LPI_COUNT / 64] ALIGN(4096);
static uint64_t r5s_lpi_config[R5S_LPI_COUNT] ALIGN(4096);
/* Prefer generated GITS_PPTR when the hardware generator provides it. */
#ifdef GITS_PPTR
static volatile uint8_t *const gits = (volatile uint8_t *)(GITS_PPTR);
#else
static volatile uint8_t *const gits = (volatile uint8_t *)(KDEV_BASE + 0x41000);
#endif

static inline uint32_t gits_read32(unsigned off)
{
    return *(volatile uint32_t *)(gits + off);
}
static inline void gits_write32(unsigned off, uint32_t v)
{
    *(volatile uint32_t *)(gits + off) = v;
}
static inline uint64_t gits_read64(unsigned off)
{
    return *(volatile uint64_t *)(gits + off);
}
static inline void gits_write64(unsigned off, uint64_t v)
{
    *(volatile uint64_t *)(gits + off) = v;
}

static void clean_range(void *addr, word_t bytes)
{
    word_t start = (word_t)addr & ~MASK(L1_CACHE_LINE_SIZE_BITS);
    word_t end = (word_t)addr + bytes;
    for (word_t line = start; line < end; line += BIT(L1_CACHE_LINE_SIZE_BITS)) {
        cleanByVA(line, line);
    }
    dsb();
}

uint64_t r5s_its_translater_address(void)
{
    return R5S_ITS_TRANSLATER;
}

static void its_wait_queue(void)
{
    /* GITS_CTLR has no RWP; wait for command queue idle via CREADR==CWRITER. */
    for (unsigned i = 0; i < 100000; i++) {
        if (gits_read64(GITS_CREADR) == gits_read64(GITS_CWRITER)) {
            return;
        }
    }
}

int r5s_its_map_device(uint16_t rid, unsigned event_count)
{
    if (event_count == 0 || event_count > R5S_ITS_MAX_ITE || rid >= R5S_ITS_MAX_DEVICES) {
        return -1;
    }
    struct r5s_its_ite *itt = r5s_itt[rid];
    for (unsigned i = 0; i < event_count; i++) {
        /* ITSITE: INTID [23:0], COL [47:32]. Zero entry is invalid. */
        uint64_t intid = R5S_LPI_BASE + i;
        itt[i].word = (intid << 32) | (uint64_t)0 /* collection 0 */;
    }
    for (unsigned i = event_count; i < R5S_ITS_MAX_ITE; i++) {
        itt[i].word = 0;
    }
    /* Device table entry: bits [51:12] ITT base, [10:8] size-1, [0] valid */
    uint64_t itt_addr = (uint64_t)(word_t)itt;
    uint64_t entry = (itt_addr & ~0xfffull) | ((uint64_t)(event_count - 1) << 8) | BIT(0);
    r5s_device_table[rid] = entry;
    clean_range(itt, sizeof(r5s_itt[rid]));
    clean_range(&r5s_device_table[rid], sizeof(uint64_t));
    /* CMD_MAPD would be used on a full ITS command queue; we program the
     * device table directly and rely on INV after MAP. Hardware command
     * queue is left disabled (CTLR.Q / quiet) for this static binding. */
    return 0;
}

static void lpi_enable_all(void)
{
    /* Priority and enable for every LPI in the granted range. */
    for (unsigned i = 0; i < R5S_LPI_COUNT; i++) {
        r5s_lpi_config[i] = 0xa0; /* GIC_PRI_IRQ */
    }
    clean_range(r5s_lpi_config, sizeof(r5s_lpi_config));
    clean_range(r5s_lpi_pending, sizeof(r5s_lpi_pending));

    for (unsigned cpu = 0; cpu < 4; cpu++) {
        volatile uint8_t *rbase = (volatile uint8_t *)(GICR_PPTR + (word_t)cpu * 0x20000);
        uint32_t ctlr = *(volatile uint32_t *)(rbase + GICR_CTLR);
        /* PROPBASER: 8-bit LPI config, physical address of config table */
        uint64_t prop = ((uint64_t)(word_t)r5s_lpi_config & ~0x7ffull) |
                        (7ull << 56) /* Inner-shareable, 8-bit */;
        uint64_t pend = ((uint64_t)(word_t)r5s_lpi_pending & ~0x7ffull) | BIT(0);
        *(volatile uint64_t *)(rbase + GICR_PROPBASER) = prop;
        *(volatile uint64_t *)(rbase + GICR_PENDBASER) = pend;
        *(volatile uint32_t *)(rbase + GICR_CTLR) = ctlr | GICR_CTLR_ENABLE_LPIS;
        for (unsigned i = 0; i < 100000; i++) {
            if (!(*(volatile uint32_t *)(rbase + GICR_CTLR) & GICR_CTLR_RWP)) {
                break;
            }
        }
    }
}

void r5s_its_init(void)
{
    uint32_t typer = gits_read32(GITS_TYPER);
    (void)typer;
    /* Disable ITS while programming. */
    gits_write32(GITS_CTLR, 0);
    /* Collection table: 4 collections, 16-byte entries, 1 page. */
    uint64_t cbaser = ((uint64_t)(word_t)r5s_collections & ~0xfffull) |
                      GITS_BASER_ENTRY_SIZE_16 | 0 /* 1 page */ | GITS_BASER_VALID;
    for (unsigned c = 0; c < 4; c++) {
        r5s_collections[c].target = 0; /* filled below with GICR of cpu c */
        r5s_collections[c].col_id = c;
    }
    /* Target address = GICR base of that PE (GITS_TYPER.PTA). */
    for (unsigned c = 0; c < 4; c++) {
        r5s_collections[c].target = (uint64_t)(word_t)(GICR_PPTR + (word_t)c * 0x20000);
    }
    clean_range(r5s_collections, sizeof(r5s_collections));
    gits_write64(GITS_CBASER, cbaser);
    /* Device table (indirect): 32 devices, 8-byte entries, 1 page. */
    uint64_t dbaser = ((uint64_t)(word_t)r5s_device_table & ~0xfffull) |
                      GITS_BASER_TYPE_DEVICE | GITS_BASER_ENTRY_SIZE_8 |
                      0 /* 1 page */ | GITS_BASER_VALID;
    clean_range(r5s_device_table, sizeof(r5s_device_table));
    gits_write64(GITS_BASER(0), dbaser);
    for (unsigned i = 1; i < 8; i++) {
        gits_write64(GITS_BASER(i), 0);
    }
    gits_write32(GITS_CTLR, GITS_CTLR_ENABLE);
    its_wait_queue();
    lpi_enable_all();
    /* EventID 0..3 → LPI 8192..8195 on every bound RID.
     * lan1 uses events 0/1 (RX/TX); lan2 uses events 2/3 (RX/TX). */
    r5s_its_map_device(0x0100, R5S_ITS_MAX_ITE);
    r5s_its_map_device(0x0108, R5S_ITS_MAX_ITE);
    r5s_its_map_device(0x1000, R5S_ITS_MAX_ITE);
    r5s_its_map_device(0x2000, R5S_ITS_MAX_ITE);
}
