# RTL8125 MSI-X and GICv3 ITS on the NanoPi R5S

The RTL8125 writes an MSI-X message to the ITS translator at `0xfd450040`.
The ITS selects a translation using the PCIe requester ID and message data.
It delivers a local peripheral interrupt (LPI) to the port's CPU.
seL4 signals the NIC protection domain through its IRQ handler capability.

| Port | Expected requester | RX / TX events | LPIs | seL4 IRQ slots | Microkit channels | CPU |
|---|---|---|---|---|---|---|
| LAN1 | 0x0100 | 0 / 1 | 8192 / 8193 | 284 / 285 | 17 / 18 | 2 |
| LAN2 | 0x1100 | 0 / 1 | 8194 / 8195 | 286 / 287 | 17 / 18 | 3 |

The requester IDs follow the bus ranges and identity MSI maps in
[evidence](../evidence/gmac-captured-1e089e3a/inner/gmac-evidence/runtime-original.dtb)
and the [RK3568 device tree](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3568.dtsi).
Confirm each port separately on the board.

## Interrupt path

* The driver sizes BAR2 and BAR4 with decoding off. It maps the first page of
  BAR4 at `0xf4210000` or `0xf2210000` only in the corresponding NIC domain.
  Outbound region 0 stays at the original BAR2 size. A combined 80 KiB
  mapping fails exact limit readback on a controller with 64 KiB granularity.
  The driver temporarily uses idle outbound region 1 for a 64 KiB BAR4
  translation and disables it before the next configuration transaction.
  It validates the 32-entry table and pending bit array, masks the function,
  writes and checks active entries and leaves other vectors masked.
  It unlocks Cfg9346 for the INT_CFG0 write and verifies the lock afterward.
  RX queues use vectors 0-3 and TX uses 16 and 18 as configured.
  See the [Realtek driver](https://github.com/awesometic/realtek-r8125-dkms/blob/master/src/r8125_n.c).
* Inbound region 0 retains the existing DMA pool. Region 1 targets only the
  translator page, expanding to the 64 KiB translation frame when required
  by iATU alignment. It excludes the control frame at `0xfd440000`.
  The NIC domains retain trusted PCIe controller access. This provides no
  isolation against malicious DMA.
* The first IRQ unmask initializes DMA32 tables, the command queue and two
  redistributors. MAPC, MAPD and MAPTI bind the four events. The kernel
  masks each LPI until acknowledgement and uses INV and SYNC after property
  changes. It writes EOI using the hardware ID and omits SPI deactivation.
  See the [GIC definitions](https://github.com/torvalds/linux/blob/master/include/linux/irqchip/arm-gic-v3.h)
  and [Linux ITS implementation](https://github.com/torvalds/linux/blob/master/drivers/irqchip/irq-gic-v3-its.c).
* The NIC continues servicing descriptors and software TX while checking
  notifications and sticky error status every 50 microseconds. After two
  or more received frames per interval, the next check waits 200 microseconds.
  Descriptor processing continues throughout this interval. This
  avoids a synchronous PCIe status read on each pass. If no LPI arrives,
  polling continues. On a recoverable setup failure the driver disables
  MSI-X and the translator window, verifies polling mode and only then
  permits bus mastering. Unsafe BAR assignments, I/O errors and failed
  rollback stop bring-up. The kernel extension has no formal verification claim.

## Build and validate

Run from the repository root with fresh output directories.

```sh
. scripts/env
scripts/test-router-integrated
scripts/test-lan1-bringup
R5S_ZC_USER_CACHE=1 python3 scripts/build-router-performance h4-msix-debug out/its-msix-fix-debug
R5S_ZC_USER_CACHE=1 python3 scripts/build-router-performance h4-msix out/its-msix-fix-production
```

With the debug image running, generate traffic through each port in turn
and compare reports from before and after transfer.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --workers --live
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 60 > speedtest.json
```

In `msix.lan1` or `msix.lan2`, `enabled` records endpoint setup.
Rising `rx_notifications` and `tx_notifications` show that the corresponding
IRQ badges reached the driver. Events can coalesce. A working transfer with
zero counts demonstrates polling only. Check for notifications on the wrong
port, stalls, drops and ownership errors before comparing [board rates](perf-ab.md).
Production disables UDP diagnostics.

If DHCP succeeds on WAN but neither LAN port comes up, use a host on the
same WAN subnet with the debug image. Substitute the WAN lease address.

```sh
python3 scripts/read-b51-udp "$WAN_IP" --workers --live --timeout 5
```

Check `lan1` and `lan2` for `result_name`, `first_error` and
`last_completed_stage`. The optional `msix` field reports
`polling_fallback` when the driver bypassed optional interrupt setup.
An absent reason with zero notifications does not establish LPI delivery.

To return to polling, build `h4-debug` or `h4-production` with
`R5S_B51_MSIX=0` and otherwise identical options. These builds omit the
ITS patch, IRQ bindings and BAR4 mappings.
