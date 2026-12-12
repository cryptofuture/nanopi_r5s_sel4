# GICv3 ITS + RTL8125 MSI-X (NanoPi R5S)

Both layers are required together: **ITS** converts MSI-X doorbells into GIC
**LPIs**; **MSI-X** is how the RTL8125 signals RX/TX events without full-time
polling. This is not an either/or.

## Hardware (from captured R5S DTB)

| Block | Address |
|---|---|
| GICv3 distributor | `0xfd400000` |
| **GICv3 ITS** (`arm,gic-v3-its`) | **`0xfd440000`**, size `0x20000` |
| GITS_TRANSLATER (MSI doorbell) | **`0xfd450000`** |
| GICR (per CPU) | `0xfd460000+` |

PCIe RC `msi-map` uses DeviceID = requester ID (RID).

## Software stack

| Layer | What | Path |
|---|---|---|
| seL4 | Map ITS as kernel device, enable LPIs, bind RID→ITT→LPI | `patches/router/gic_v3_its.{c,h}`, `scripts/apply-its-patch` |
| LPI INTIDs | `8192..8223` (`MAX_IRQ=8223`) | `src/plat/rk3568/config.cmake` |
| MicroKit | Edge IRQs on lan1/lan2 PDs | `scripts/build-lan1-layout` when `R5S_B51_MSIX=1` |
| Driver | PCI MSI-X capability + table program | `drivers/rtl8125/msix.rs` |
| Doorbell | Table entry address `0xfd450000`, data = EventID | `MsixEntry::its_event` |

EventID 0 → LPI 8192 (lan1 RX), 1 → 8193 (lan1 TX),
2 → 8194 (lan2 RX), 3 → 8195 (lan2 TX). MicroKit IRQ numbers are globally
unique across PDs.

## Security

- IRQHandler caps stay **inside the NIC PD** (`lan1`/`lan2` only).
- No extra MMIO into worker PDs; ITS is kernel-owned (`KDEV`).
- DMA Normal-NC ownership contract unchanged (`sel4-rtl8125-normal-nc.patch`).
- MSI-X table lives in the endpoint BAR the driver already owns.

## Build

```sh
. scripts/env
R5S_B51_MSIX=1 python3 scripts/build-router-performance h4-msix out/h4-msix
```

`scripts/apply-its-patch` runs automatically during `build-lan1-layout`
(after the Normal-NC patch). Host tests:

```sh
rustc --edition 2021 --test drivers/rtl8125/msix.rs -o /tmp/msix && /tmp/msix
```

## Board bring-up order

1. Boot `h4-msix` (or `R5S_B51_MSIX=1` on h4-production) with serial.
2. Confirm ITS init (kernel `GICv3` / no halt).
3. Confirm MSI-X enable in `read-b51-udp` / status (`rx_interrupt.observed`).
4. Compare upload Mbps + idle CPU vs polled `h4-production`.
5. If no LPI delivery: fall back to poll (`R5S_B51_MSIX=0`) and capture
   `lspci -vv` MSI-X table + `GITS_TYPER` from a debug kernel.

## Status

Kernel + driver sources are in-tree. **Hardware delivery of LPIs is unproven**
until a board run. Treat as `hardware-untested` like every other IRQ path.
