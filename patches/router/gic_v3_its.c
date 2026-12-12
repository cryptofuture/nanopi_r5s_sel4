/* SPDX-License-Identifier: GPL-2.0-only */
#include <config.h>
#include <types.h>
#include <util.h>
#include <machine.h>
#include <arch/machine/gic_v3.h>

#define ITS32(off) (*(volatile uint32_t *)(GITS_PPTR + (off)))
#define ITS64(off) (*(volatile uint64_t *)(GITS_PPTR + (off)))
#define RD32(off) (*(volatile uint32_t *)(rd + (off)))
#define RD64(off) (*(volatile uint64_t *)(rd + (off)))
#define VALID BIT(63)
#define NONCACHE BIT(59)
#define TABLE_SIZE 65536u
#define MAPD 8u
#define MAPC 9u
#define MAPTI 10u
#define INV 12u
#define SYNC 5u

/* RK3568002 requires DMA32. Keep device-written tables off shared cache lines. */
static uint8_t devices[2 * TABLE_SIZE] ALIGN(TABLE_SIZE);
static uint8_t collections[TABLE_SIZE] ALIGN(TABLE_SIZE);
static uint8_t pending[2][TABLE_SIZE] ALIGN(TABLE_SIZE);
static uint8_t properties[TABLE_SIZE] ALIGN(TABLE_SIZE);
static uint8_t itt[2][256] ALIGN(256);
static uint64_t commands[128][4] ALIGN(4096);
static const uint32_t rid[2] = {0x100, 0x1100};
static uint64_t target[2];
static unsigned writer;
static bool_t attempted, ready;

static void publish_table(void *table, unsigned size)
{
    for (word_t line = (word_t)table; line < (word_t)table + size; line += 64) {
        cleanByVA(line, addrFromKPPtr((void *)line));
    }
    dsb();
}

static bool_t command(uint64_t op, uint64_t arg, uint64_t dest)
{
    uint64_t *cmd = commands[writer];
    cmd[0] = op;
    cmd[1] = arg;
    cmd[2] = dest;
    cmd[3] = 0;
    publish_table(cmd, 32);
    writer = (writer + 1) % 128;
    ITS64(0x88) = writer * 32;
    for (unsigned i = 0; i < 10000; i++) {
        uint64_t reader = ITS64(0x90);
        if (reader & 1) {
            break;
        }
        if (reader == writer * 32) {
            return true;
        }
    }
    return false;
}

static bool_t set_table(unsigned off, void *table, unsigned bytes, unsigned entries)
{
    uint64_t old = ITS64(off);
    unsigned stride = ((old >> 48) & 31) + 1;
    if (entries > bytes / stride) {
        return false;
    }
    publish_table(table, bytes);
    for (int p = 2; p >= 0; p--) {
        unsigned pages = bytes >> (12 + 2 * p);
        uint64_t base = VALID | NONCACHE | addrFromKPPtr(table) | (p << 8) | (pages - 1);
        ITS64(off) = base;
        if ((ITS64(off) & (VALID | BIT(62) | MASK(48))) == (base & (VALID | MASK(48)))) {
            return true;
        }
        ITS64(off) = 0;
    }
    return false;
}

static bool_t init_its(void)
{
    uint64_t typer = ITS64(8);
    if (!(typer & 1) || ((typer >> 13) & 31) < 12 || (ITS32(0) & 1)) {
        return false;
    }
    if (!(ITS32(0) & BIT(31))) {
        return false;
    }
    bool_t dev = false, col = ((typer >> 24) & 255) >= 2;
    for (unsigned off = 0x100; off < 0x140; off += 8) {
        uint64_t baser = ITS64(off);
        if (baser & VALID) {
            return false;
        }
        switch ((baser >> 56) & 7) {
        case 1:
            dev = set_table(off, devices, sizeof(devices), rid[1] + 1);
            break;
        case 4:
            col = set_table(off, collections, sizeof(collections), 2);
            break;
        }
    }
    if (!dev || !col) {
        return false;
    }
    publish_table(properties, sizeof(properties));
    publish_table(itt, sizeof(itt));
    for (unsigned port = 0; port < 2; port++) {
        word_t rd = (word_t)gic_rdist_map[port + 2];
        if (rd < GICR_PPTR || rd >= GICR_PPTR + 0x80000 || !(RD64(8) & 1) || (RD32(0) & 1)) {
            return false;
        }
        target[port] = (typer & BIT(19)) ? 0xfd460000ul + (rd - GICR_PPTR)
                                          : ((RD64(8) >> 8) & 0xffff) << 16;
        publish_table(pending[port], TABLE_SIZE);
        RD64(0x70) = addrFromKPPtr(properties) | BIT(7) | 13;
        RD64(0x78) = addrFromKPPtr(pending[port]) | BIT(7);
        if ((RD64(0x70) & MASK(48) & ~0xffful) != addrFromKPPtr(properties) ||
            (RD64(0x70) & 31) != 13 ||
            (RD64(0x78) & MASK(48) & ~0xfffful) != addrFromKPPtr(pending[port])) {
            return false;
        }
        dsb();
        RD32(0) |= 1;
        unsigned n = 10000;
        while ((RD32(0) & 8) && --n) {}
        if (!n || !(RD32(0) & 1)) {
            return false;
        }
    }
    publish_table(commands, sizeof(commands));
    ITS64(0x80) = VALID | NONCACHE | addrFromKPPtr(commands);
    ITS64(0x88) = 0;
    if ((ITS64(0x80) & (VALID | (MASK(48) & ~0xffful))) != (VALID | addrFromKPPtr(commands))) {
        return false;
    }
    ITS32(0) = 1;
    if (!(ITS32(0) & 1)) {
        return false;
    }
    for (unsigned port = 0; port < 2; port++) {
        uint64_t device = (uint64_t)rid[port] << 32;
        if (!command(MAPC, 0, VALID | target[port] | port) ||
            !command(SYNC, 0, target[port]) ||
            !command(MAPD | device, 0, VALID | addrFromKPPtr(itt[port]))) {
            goto stop;
        }
        for (unsigned event = 0; event < 2; event++) {
            uint64_t lpi = R5S_LPI_BASE + 2 * port + event;
            if (!command(MAPTI | device, (lpi << 32) | event, port)) {
                goto stop;
            }
        }
        if (!command(SYNC, 0, target[port])) {
            goto stop;
        }
    }
    return true;
stop:
    ITS32(0) = 0;
    return false;
}

void r5s_lpi_mask(unsigned irq, bool_t disable)
{
    /* First IRQ issue runs under the kernel lock after secondary GICRs are awake. */
    if (!attempted && !disable) {
        attempted = true;
        ready = init_its();
        if (!ready) {
            printf("R5S ITS unavailable, NIC polling retained\n");
        }
    }
    unsigned index = irq - R5S_IRQ_BASE;
    if (!ready || index >= R5S_LPI_COUNT) {
        return;
    }
    unsigned port = index / 2;
    uint8_t value = GIC_PRI_IRQ | 2 | !disable;
    if (properties[index] == value) {
        return;
    }
    properties[index] = value;
    publish_table(properties, 64);
    if (!command(INV | ((uint64_t)rid[port] << 32), index % 2, 0) ||
        !command(SYNC, 0, target[port])) {
        ITS32(0) = 0;
        ready = false;
    }
}
