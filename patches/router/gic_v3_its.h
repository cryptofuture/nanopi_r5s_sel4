/* SPDX-License-Identifier: GPL-2.0-only */
#pragma once
#include <stdint.h>

#define R5S_IRQ_BASE 284u
#define R5S_LPI_BASE 8192u
#define R5S_LPI_COUNT 4u
#define R5S_IS_IRQ(i) ((i) >= R5S_IRQ_BASE && (i) < R5S_IRQ_BASE + R5S_LPI_COUNT)
#define R5S_IS_LPI(i) ((i) >= R5S_LPI_BASE && (i) < R5S_LPI_BASE + R5S_LPI_COUNT)

void r5s_lpi_mask(unsigned irq, bool_t disable);
