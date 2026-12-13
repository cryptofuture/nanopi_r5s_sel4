# Download regression and DMA cache review (ce90e723 to d5c737d)

## Symptom

Relative to reference commit `ce90e723`, firmware at `d5c737d` showed **better
upload** and **worse download**. No DMA ownership errors. Board diagnostic
snapshot also reported ZC drops / RTL8125 RX starvation (see below).

## Functional delta (source only)

| Change | File | Always-on? |
|---|---|---|
| Leading `dmb ishst` before clean/clean-invalidate | `zc.rs` `maintain_range` | **Yes** (BeforeRx / BeforeTx) |
| Optional post-maintain `dma_publish` trim | `zc.rs` | No (`R5S_ZC_DSB_TRIM`) |
| Cache-op cycle counter | `zc.rs` | No (`R5S_CACHE_TIMING`) |
| AfterRx page-mate pair API | `zc.rs` | Not called from any RX path |
| Explicit `+lse` with `cortex-a55` | `build-lan1-layout` | Yes (`R5S_A55_OPT=1`) |
| Extra per-op `count()` | `zc.rs` | Yes (PD-private `PENDING`) |
| Schema-15 words 366/367 | `b51_udp.rs` | Debug status only |

## What the previous run establishes

The unconditional leading `dmb ishst` added work to each kernel clean and
clean-invalidate call. The previous download path prepared each RTL8125 TX
packet separately. Upload could combine two owned page halves. The snapshot
cannot separate this cost from LSE, scheduling or RX pressure. Recovery and
the cause of the rate decline still need controlled board measurements.

## Ownership and ordering

Both paths use a write-back pool with 2048-byte slots and 64-byte lines.
The allocator reserves a slot as `RX_DMA` before handing it to hardware.
The NIC may overwrite the entire slot. A replacement always gets full
clean-invalidate before OWN, even when its previous TX was short.

| Stage | Download | Upload |
|---|---|---|
| RX completion | GMAC checks OWN and length, then calls `dma_ref_invalidate` | RTL8125 checks OWN, length, bus mapping and generation |
| First CPU access | seL4 invalidates the received lines before parsing | Same invalidate before checksum inspection or worker admission |
| NAT worker | Write final Ethernet header, checksum seeds and padding for RTL8125 | Write gateway header, checksum seeds and padding for GMAC |
| TX publication | RTL8125 validates the route and cleans any unprepared frame | GMAC also re-cleans after a gateway or checksum edit |
| Reuse | RTL8125 completion releases the original generation | GMAC completion releases the original generation |

The worker finishes all edits before cleaning a non-TSO burst. No queue
entry, ready bit or descriptor exposes any member until maintenance completes.
With EL0 enabled, a single `dmb ishst` precedes the first clean. Each
`dc cvac` targets only a prepared frame's cache lines, rounded up from
the padded length. Independent lines need no ordering relative to each
other. One `dsb sy` completes all of them before publication, including
when validation fails midway and the caller retries individually. This
matches the completion pattern in the [arm64 clean-to-PoC routine](https://github.com/torvalds/linux/blob/master/arch/arm64/mm/cache.S)
and its [cache-line loop](https://github.com/torvalds/linux/blob/master/arch/arm64/include/asm/assembler.h).
For two adjacent 1514-byte frames this visits 48 lines instead of cleaning
the 56-line page span. The syscall path still combines only owned halves
of one page. Packed TSO bypasses worker preparation. The RTL8125 driver
checks each fragment against its translated slot base and bounds the
clean to the descriptor length.

The EL0 build replaces the two ordinary pre-DMA kernel calls with
`dc civac` for fresh RX and `dc cvac` for TX. Invalidate-only stays
privileged. Cleaning a stale CPU line after RX could overwrite DMA data.
The pinned seL4 `src/arch/arm/machine/cache.c` completes invalidation
with `dsb sy` on this target. The clean path also executes a DSB before
the platform's no-op outer-cache hook. These barriers justify omitting
the immediate post-maintenance barrier under `R5S_ZC_DSB_TRIM`. SVC
entry alone provides no such guarantee.

GMAC non-cacheable descriptors need no cache-window tracking. Reclaim
samples the volatile status once and orders successful OWN clearance
with `dmb oshld` before recycling. TX retains `dmb oshst` before OWN
and `dsb sy` before the tail write. The latter already covers the former
doorbell helper's `dsb oshst`. RX tail ordering, cached descriptor
maintenance, RTL8125 barriers and queue release/acquire remain intact.

## Diagnostic protocol (Priority 3)

Schema 15 (`WORDS=368`) exceeded a 1500-byte Ethernet MTU and the standard
reader never requested it (it asked for 364). Replaced with a **compact
MTU-safe block** inside the existing 364-word schema 13:

| Word | Field |
|---|---|
| 352 | `cache_maintenance` (full u32) |
| 353 | `cache_ops.after_rx` (full u32) |
| 354 | `cache_ops.before_rx` (full u32) |
| 355 | `cache_ops.before_tx` (full u32) |
| 356 | `cache_timer_ticks` lo (`cntvct_el0`) |
| 357 | `cache_timer_ticks` hi |
| 328–331 | 64-bit forwarded upload/download bytes |

Per-op counts are **no longer packed into 10-bit fields** (the old
`min(0x3ff)` saturated immediately under load).

The timer now drains each private delta once into a separate 64-bit
total. Slots 52 and 53 remain LAN reserve-borrow counts. Use timer deltas
across samples. They sum work on several cores and can exceed elapsed time.
The monitor counts zero-copy bytes on accepted TX submissions by egress.
GMAC completion reconstructs a reference without the original length,
and `FLAG_WAN` indicates ingress. The byte totals exclude copy fallback
and TSO header replication. Packet rates use WAN TX and LAN TX counters.
Use an external test to measure end-to-end goodput.

## Per-PD diagnostic counters (Priority 3)

| Event | Counter |
|---|---|
| RX descriptor starvation | `rx_unavailable_events` (B51 tally), `mac_errors bit 0x10` |
| Buffer allocation failure | `C_ALLOC_FAILED`, `C_PORT_ALLOC_FAILED` |
| NAT worker queue overflow | `C_QUEUE_DROPS`, `WORKER_TX_FULL` |
| Scheduler budget exhaustion | `WORKER_TX_BUDGET` |
| Packet expiration | `C_DROPPED`, `C_GMAC_STALE`, worker `hold_*` |
| Cache maintenance | `C_CACHE_MAINTENANCE`, per-op 61–63, ticks at `META_BYTES - 128` |
| GRO aggregation failures | `C_GRO_INCOMPATIBLE`, `C_GRO_FALLBACK` |
| TSO eligibility / rejection | `tso::TsoCounters` (request/hw/fallback/invalid/desc_error) |
| TX completion delays | `C_GMAC_TX_AGE_CORRECTED`, `tx_timeouts` |

## Board snapshot from `out/debug-d5c737d/speedtest.json`

- 21,911 ZC packet drops, 586 ZC alloc failures
- 2,109 RTL8125 RX unavailable, 2,614 RTL8125 RX queue drops
- 5,050 worker-3 drops; zero DMA ownership / GMAC DMA / RTL8125 TX ring-full
- 3 hardware TSO requests per active port

Those drops are consistent with RX-side buffer/descriptor starvation under
load, not with DMA ownership bugs. They need board re-measurement after this
fix.

## Source-verified vs board-required

| Claim | Status |
|---|---|
| `dmb ishst` removed from seL4 path | Source-verified (code + host tests) |
| Counter slots in-bounds | Source-verified |
| Compact 364-word schema fits MTU | Host-tested (`test_b51_udp`) |
| Full-width cache counts (no 0x3ff) | Host-tested |
| Throughput monitor deltas | Host-tested |
| AfterRx pair API removed | Source-verified (no call sites) |
| Download ≥ ce90e723 on the board | **Needs physical trials** |
| Upload not regressed | **Needs physical trials** |

## Upload follow-up

The recorded GMAC reports one TX channel, one queue, 32-bit addressing,
PBL 256, checksum insertion and TSO. Three TSO requests match the startup
generator count. They do not establish steady-state NAT offload. No
additional channels, speculative DMA features or queue tuning were enabled.

With the 1024-slot pool, LAN1 has 304 dedicated buffers for 256 RX
descriptors plus access to 128 shared reserve slots. A slow worker or
delayed TX completion can consume that headroom. RTL8125 falls back to
private RX buffers when replenishment fails. Keep generation checks,
free bitmap atomics and completion-based return across cores. Early
reuse could let RX overwrite an in-flight TX packet. The new burst path
aggregates cache counters locally. It leaves shared ownership unchanged.

### Reproduction

```sh
. scripts/env
R5S_CACHE_TIMING=1 R5S_ZC_USER_CACHE=1 R5S_ZC_DSB_TRIM=1 python3 scripts/build-router-performance h4-debug out/tx-cache-debug
R5S_CACHE_TIMING=0 R5S_ZC_USER_CACHE=1 R5S_ZC_DSB_TRIM=1 python3 scripts/build-router-performance h4-production out/tx-cache-production
```

On debug, run `scripts/read-b51-udp "$ROUTER_IP" --monitor 1 --monitor-count 60`
during each test and capture `--queues` before and after. Compare RX
unavailable, pool failures, TX age, cache ticks and ownership error deltas.
Repeat on production with the same external server, port and client.
Compare the first and last ten seconds separately for each direction.

## Follow-up after 428.31 Mbps down and 205.25 Mbps up

The production manifests for `its-msix-flow-production` and
`tx-cache-production` both enable Cortex-A55 optimization, EL0 cache
maintenance and the same DMA and scheduler settings. The latter omitted
`R5S_B51_MSIX=1` and enabled the post-maintenance barrier trim. Source
changes also separate those images. The `flow-cache` pair restores ITS
and MSI-X and keeps the cache changes. Comparing its production image
against `tx-cache-production` isolates the interrupt configuration.
Both kernels enable the seL4 IPC fastpath. LSE instructions are present
in the GMAC, RTL8125 and worker executables.

The [pinned U-Boot clock initializer](https://github.com/u-boot/u-boot/blob/v2026.01/drivers/clk/rockchip/clk_rk3568.c)
targets [816 MHz for APLL](https://github.com/u-boot/u-boot/blob/v2026.01/arch/arm/include/asm/arch-rockchip/cru_rk3568.h).
Actual ARMCLK depends on the selected source and dividers. The
[RK3568 operating points](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3568.dtsi)
specify higher minimum voltages for faster CPU rates. The R5S board
description names a TCS4525 CPU regulator. This firmware has no verified
voltage or thermal management path for raising the clock. No clock,
voltage or DDR settings changed.

The older `out/its-msix-fix-debug/speedtest.json` samples from 20.225 to
27.338 seconds show 192,166 LAN1 RX packets, 18,588 RX queue drops,
nine RX unavailable events and zero GMAC worker TX ring stalls. The
worker samples spanning that upload show worker 3 receiving 113,119
of 160,708 packets. This points to pressure before GMAC TX. The later
flow capture peaks at only 1.25 Mbps LAN1 ingress across samples and
cannot establish whether that imbalance persists. The production
capture was empty.

Build the pair from the repository root.

```sh
. scripts/env
R5S_CACHE_TIMING=1 R5S_ZC_USER_CACHE=1 R5S_ZC_DSB_TRIM=1 python3 scripts/build-router-performance h4-msix-debug out/flow-cache-debug
R5S_CACHE_TIMING=0 R5S_ZC_USER_CACHE=1 R5S_ZC_DSB_TRIM=1 python3 scripts/build-router-performance h4-msix out/flow-cache-production
```

Run the debug image and start the following capture immediately before
Speedtest. Use the updated reader in its tools archive or in this checkout.

```sh
python3 scripts/read-b51-udp "$ROUTER_IP" --speedtest 60 > speedtest.json
```

The reader alternates 364-word cache and byte samples with 360-word
clock and descriptor samples. Worker and MSI-X samples remain interleaved.
Schema 13 reuses the CPU rate and several descriptor fields. Reading them
as both produced false hardware telemetry. Use `--scheduler` for a single
clock snapshot. PMU cycle measurements still require a benchmark build.
