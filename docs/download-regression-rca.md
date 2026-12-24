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
| GMAC TX service calls reaching their descriptor budget while draining worker traffic | `WORKER_TX_BUDGET` |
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

## Guarded ARMCLK experiment

`h4-armclk-debug` uses the `flow-cache-debug` settings. It requests one
CPU rate change during U-Boot proper after the loader digest check. The
trial does not change the regulator settings, thermal setup, seL4
capabilities, TPL, SPL or network scheduling. The generated loader and
early boot binaries matched the baseline byte for byte in the local build.
Production and benchmark builds reject the option.

The next [RK3568 operating point](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3568.dtsi)
above 816 MHz is 1,104 MHz. Both are in the
[pinned U-Boot CPU rate table](https://github.com/u-boot/u-boot/blob/v2026.01/drivers/clk/rockchip/clk_rk3568.c).
The 1,992 MHz operating point requires 1.15 V and is absent from that
U-Boot table. This trial never requests it.

The checks in `firmware/r5s_armclk.h` require an integer locked APLL at
816 MHz with no core division. Two reads of the enabled TCS4525 run
selector must agree and indicate 900,000 to 1,150,000 microvolts. This
uses the [R5S supply and suspend selector](https://github.com/torvalds/linux/blob/master/arch/arm64/boot/dts/rockchip/rk3568-nanopi-r5s.dtsi)
and [Linux regulator encoding](https://github.com/torvalds/linux/blob/master/drivers/regulator/fan53555.c).
The selector reports the programmed target. It cannot measure the rail.

The CPU temperature channel must already be running with active-low
hardware shutdown routed to GPIO0_A1. The trial accepts a starting sample
of 0 to 70 C and a shutdown threshold of 85 to 95 C using the
[RK3568 thermal conversion table](https://github.com/torvalds/linux/blob/master/drivers/thermal/rockchip_thermal.c).
A missing prerequisite leaves the existing clock in place. This includes
boards on which early firmware never initialized TSADC. The trial bounds
the PLL lock wait during the change and rollback. Failed readback or
post-change checks trigger a return to 816 MHz. Unverified rollback stops
the handoff.

### Board check

Use a spare SD card and retain the original card for rollback. The
trial has no runtime thermal governor. Monitor temperature independently
and stop on abnormal heating, instability or data errors. Register checks
cannot verify physical shutdown wiring or stability under load.

```sh
. scripts/env
python3 scripts/build-router-performance h4-armclk-debug out/armclk-debug
```

For the existing build, the flash image is in `out/armclk-debug`. On a
LAN client, run this once with the baseline and once with the trial.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --scheduler --timeout 5
```

Check `platform_clocks.armclk_hz` for four values of `1104000000`. Four
`816000000` readings mean the higher rate is inactive. Null readings are
inconclusive. The U-Boot serial log at 1,500,000 baud reports the selector
target and the trial outcome. Compare throughput only after verifying
the rates. Power off and boot the original card to restore the baseline.

### Maximum CPU clock trial

`h4-armclk-max-debug` requests 1,992 MHz through U-Boot's SCMI clock
driver. The [FriendlyARM R5S board file](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568-nanopi5-rev01.dts#L11-L16)
includes the [RK3568 operating points](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568.dtsi#L273-L286).
The [CPU clock provider](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk356x.dtsi#L65-L76)
is SCMI clock 0. The PLL configuration for RV1126B in the linked
driver history does not apply to RK3568.

The [R5S regulator](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568-nanopi5-common.dtsi#L313-L326)
has a 900,000 microvolt initial target in FriendlyARM Linux. That value
would skip this trial. The debug image never raises voltage. It requires
the full 1,150,000 microvolt target because it lacks Linux voltage
calibration. It reads the RK3568 identification and the five-bit grade
from OTP, preferring the remark as in
[FriendlyARM's operating point selection](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/drivers/soc/rockchip/rockchip_opp_select.c#L1316-L1366).
The trial admits codes 0, 1, 2 and 0x13. It skips M, J, unknown grades
and failed reads. The boot checks above still apply.

The [vendor thermal policy](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk356x.dtsi#L3333-L3355)
uses CRU shutdown at 120 C with Linux thermal management and
[fan trips at 55 and 65 C](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568-nanopi5-rev01.dts#L266-L296).
The seL4 image has no equivalent governor. It retains the stricter GPIO
shutdown checks above. A board with only the vendor CRU policy will skip
this trial. Use external cooling and temperature monitoring.

Only U-Boot proper maps the SCMI mailbox page at `0x10f000` as
non-cacheable. It binds the firmware driver after preflight. A missing
clock or unexpected starting rate skips the request. A failed change,
rounded rate, or failed post-check triggers an 816 MHz request through
the same firmware. Failed rollback verification stops handoff.

```sh
. scripts/env
python3 scripts/build-router-performance h4-armclk-max-debug out/armclk-max-debug
```

Check the serial log for `R5S ARMCLK readback 1992 MHz` or the skip
reason. For APLL, expect four `1992000000` readings from the LAN command
above. With PVTPLL the serial result is firmware readback only. The LAN
decoder cannot measure that source. Neither result establishes sustained
performance or safe operating temperature.

## Flow recovery trial based on the loaded R5S capture

### Evidence and limits

The local image SHA-256 sidecars verified for `out/its-msix-flow-production`
(`03d9a91056e0`) and `out/armclk-its-msix-debug` (`dc160bcbedd9`).
The JSON contains no booted image digest. Comparing retained build sources
against Git places the reference RTL8125, worker, GMAC and pool code at
`ce90e72` and the later versions at `68887ff`. Both manifests pin the
same upstream sources. Both kernels enable fastpath, disable signal
fastpath and enable EL0 cache operations. The release kernel enables
verification. The debug trial also changes logging, LED policy, DSB
trimming, cache timing and the boot clock request. The reported fall
from roughly 500 to 360 Mbps cannot isolate the cause.

The loaded log is `out/armclk-its-msix-debug/r5s-loaded-01.jso`.
The earlier `speedtest.json` averaged 0.023 Mbps of forwarded upload.
Keep the two captures separate. These commands reproduce the selected
windows from the loaded log.

```sh
log=out/armclk-its-msix-debug/r5s-loaded-01.jso
python3 scripts/analyze-r5s-speedtest "$log" --start 91 --end 114
python3 scripts/analyze-r5s-speedtest "$log" --start 116
```

| Observed window (s) | Finding |
|---|---|
| 91.405-113.938 | LAN1 completed 391,346 TX descriptors. The old ZC download counter stayed at zero. No increase in LAN1 queue drops or unavailable events. |
| 91.909-113.433 | Workers dropped 1,102 download and 921 upload packets. Their sum matches 1,817 NAT rejections, 31 invalid packets and 175 hold overflows. Worker 2 accounted for 148 overflows. |
| 116.097-119.583 | LAN1 received 82,256 frames. Its combined drop counter grew by 495 and descriptor unavailable events by 40. GMAC reached its TX service budget 7,479 times with no queue-full events, ring stalls or DMA drops. |
| 116.714-119.075 | Upload packets per worker were 8, 17,044, 20,791 and 24,440. All 29 directional drops in this interval match the NAT reject total. |
| 116.097-118.558 | A single 81,246,539-byte upload delta implies 264.109 Mbps. The capture stops during upload. Sustained rate and decay remain unknown. |

The worker reasons overlap the directional totals. They do not establish
TCP loss. The old LAN drop counter also includes stale LAN TX and link-down
discards. Zero GMAC ring stalls gives no basis to enlarge rings. Keep the
same GMAC DMA features and worker placement until a full run identifies
the first constrained queue. Worker 2 shares CPU 2 with LAN1. Check for
a persistent imbalance across independent connection sets before changing
flow steering. Preserve existing NAT flow affinity.

### Changes under test

- Fast WAN ingress leaves references queued when a worker fills its eight
  LAN retry slots. An existing dispatcher check retries held work every
  millisecond. Other inputs can progress. Watch for upstream WAN queue
  pressure and extra delay for clients sharing a stalled worker.
- The active LAN driver now publishes private statistics at its 10 ms
  link check. The old flush ran only in a different service loop. Debug
  captures now include sampled worker TX backlog, retired descriptors
  and `rx_ref_queue_drops`, a subset of the combined LAN counter from
  failed ingress batch publications. Do not add the two counters.
- Release builds skip the extra byte and per-operation diagnostic counts.
  DMA cache ranges, barriers, completion fences, ownership and NAT checks
  are unchanged by this patch. Both builds use the original flow profile's
  barrier policy with cache timing disabled.
- All 58 loaded snapshots showed 816 MHz. The trial now prints the
  selector and thermal readiness together before deciding. Record the
  serial log at 1,500,000 baud from power-on. An initial 900,000 uV target
  would fail the supply check. A thermal readiness value of zero would
  independently block the request. A verified 1,992 MHz serial readback
  followed by 816 MHz LAN readings needs a later boot-stage investigation.
  No recorded serial output was available. Voltage and thermal controls
  remain unchanged.

### Matched images and board acceptance

Each directory includes `r5s-rtl8125-lan-repair.img`, `tools.tar.gz`
and `SHA256SUMS`. The two new debug loader payloads are byte-identical.
Both release images match the original flow production options and kernel
ELF. The clock experiment is confined to debug U-Boot.

| Directory under `out/` | Image SHA-256 prefix | Purpose |
|---|---|---|
| `flow-recovery-production` | `82cc386b2031` | Updated release for speed tests |
| `flow-control-68887ff-production` | `8d5f3b0db5a4` | Pre-change release with matching options |
| `flow-recovery-816-debug` | `99b4854bc6c6` | Unmodified boot clock policy |
| `flow-recovery-debug` | `db07b4f93fdd` | Guarded 1,992 MHz request |

Build into fresh destinations. Use the production command at commit
`68887ff` in a separate checkout to reproduce the pre-change control.

```sh
. scripts/env
export R5S_ZC_USER_CACHE=1
python3 scripts/build-router-performance h4-msix out/flow-recovery-production
python3 scripts/build-router-performance h4-msix-debug out/flow-recovery-816-debug
R5S_ARMCLK_MHZ=1992 python3 scripts/build-router-performance h4-msix-debug out/flow-recovery-debug
```

On a wired LAN1 client compare the original flow release, the pre-change
control and the new release. Alternate order across at least three paired
runs with the same wired WAN server. Use a fresh results directory per run.
Set `SERVER`, `RESULTS` and `IMAGE_SHA` to the server address, output path
and tested image digest.

```sh
python3 scripts/benchmark-router-board "$SERVER" "$RESULTS" --ping "$SERVER" \
  --label "$IMAGE_SHA" --seconds 60 --case tcp-reverse-1 --case tcp-reverse-4 \
  --case tcp-1 --case tcp-4
```

Compare receiver Mbps by direction and stream count, retransmits, ping
loss, latency and the client's first and last ten one-second intervals.
Require at least 95% of matched original median download and report the
remaining gap to 500 Mbps for both directions. Repeat after upload changes.

For debug diagnosis run the same cases individually with `--diagnostics
10.44.1.1 --queues`. For a separate external speed test start the capture
below, launch the test within ten seconds and record its phase timestamps.
Keep an idle tail. Select each loaded window with the analyzer. It uses
each field's own timestamps, omits absent fields and flags counter resets,
gaps and short runs. Its 10 Mbps activity threshold filters reverse ACKs
in these samples. Confirm rates independently at the endpoints.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > r5s-loaded-02.json
```

No board was attached for this build. Boot, actual clock selection,
temperature, transfer integrity and the throughput criteria remain open.

## GMAC wakeups after sustained traffic

The reported `flow-recovery-production` run measured 363.05 Mbps down and
64.35 Mbps up. Its directory contains build artifacts only. These older
debug captures show a reproducible symptom worth checking on the new image.

| Capture under `out/` | Seconds | GMAC passes/s | Worker notifications/s | LAN1 TX completions/s |
|---|---:|---:|---:|---:|
| `its-msix-fix-debug/speedtest.json` | 0.007-2.027 | 1,038 | 13.9 | 16.8 |
| Same capture after traffic | 40.973-59.004 | 43,789 | 8.2 | 15.5 |
| `armclk-its-msix-debug/speedtest.json` | 0.007-59.317 | 1,015 | 3.0 | 5.8 |
| `armclk-its-msix-debug/r5s-loaded-01.jso` | 0.007-85.910 | 42,449 | 15.1 | 86.8 |

The supervisor wakes GMAC once per millisecond. The pass count includes
software notifications and hardware interrupts. A persistent level on
GMAC IRQ 59 could repeatedly schedule the driver on CPU 1. The old logs
cannot identify the source.

`queues.json` reports MAC version `0x3051` and HW_FEATURE0 `0x160171e7`.
Bit 8 indicates MAC management counters per [FriendlyARM's GMAC4 definitions](https://github.com/friendlyarm/kernel-rockchip/blob/nanopi6-v6.1.y/drivers/net/ethernet/stmicro/stmmac/dwmac4.h).
The [GMAC4 counter base](https://github.com/friendlyarm/kernel-rockchip/blob/nanopi6-v6.1.y/drivers/net/ethernet/stmicro/stmmac/mmc.h)
and [counter interrupt masks](https://github.com/friendlyarm/kernel-rockchip/blob/nanopi6-v6.1.y/drivers/net/ethernet/stmicro/stmmac/mmc_core.c)
are separate from the DMA completion registers. On supported hybrid IRQ
devices with this feature, startup now masks the unused RX, TX and RX IPC
statistics interrupts at `0x70c`, `0x710` and `0x800` after each reset.
The change leaves counter collection, completion interrupts, DMA ordering,
MSI-X, ITS and clock policy intact.

Compare `out/gmac-irq-production` with `out/flow-recovery-production`
under the same test conditions. Boot `out/gmac-irq-debug` separately for
diagnosis. Capture 15 seconds idle, repeat the transfer on the same boot
until at least 2 GiB have passed in each direction, then leave 15 seconds
idle. Extend the capture if necessary. Adjust the final window to match.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > gmac-irq.json
python3 scripts/analyze-r5s-speedtest gmac-irq.json --end 15
python3 scripts/analyze-r5s-speedtest gmac-irq.json --start 225
```

Compare `wan.worker_tx.wake_passes`, `wan.irq_deliveries` and
`wan.irq_without_dma` per second. The last two count channel 14 deliveries
and the subset with neither TX nor RX completion visible at entry.
Coalescing and prior software service can leave an occasional empty IRQ.
Look for persistent excess deliveries after traffic stops. If passes stay
high while hardware deliveries stay low, trace software notifications.
If both return to baseline and speed still falls, the IRQ change alone
does not explain the regression.

## Queue inspection after 373.10 Mbps down and 173.92 Mbps up

The reported `gmac-irq-production` run still falls short of the earlier
download result. The two production reports alone cannot isolate the
effect of the interrupt masks. Neither includes a corresponding IRQ trace.

The `ce90e723b306b02e15b1f72e7dc4ea2ea5036c0c` rebuild, original
`its-msix-flow-production` and `gmac-irq-production` have matching
optimization options and the same seL4 ELF. The old build already contains
LSE instructions. The rebuild embeds different source paths and has a
different image digest. Keep the original as the historical control.

RTL8125 TX previously inspected a queue for TSO flags and then polled
it again to dequeue. A group arriving between an empty inspection and
the second poll could bypass the group checks. This race also exists in
the older source, so it cannot by itself explain a regression since that
commit. With 20 worker lanes, a quiet scan of the worker TX queue used
40 producer cursor reads. It now uses 20.

The drivers and workers now inspect the entries covered by one acquire
load of the producer cursor. The consumer checks that its tail is still
current and releases only the entries it inspected. A two-packet worker
burst needs one tail publication instead of two. DMA completion still
controls buffer reuse. No changes to cache maintenance or scheduling.

| Directory under `out/` | Purpose |
|---|---|
| `ce90e723-production` | Rebuilt historical reference for comparison only |
| `gmac-irq-production` | Immediate control for the queue change |
| `queue-snapshot-production` | Candidate for the same wired test |
| `queue-snapshot-debug` | Capture IRQs, per-worker drops and descriptor counts |

In a single-threaded x86-64 host microbenchmark, median push, inspect
and dequeue time fell from 9.55 to 6.77 ns for one reference and from
14.17 to 8.41 ns for a pair. Each case ran 31 times with 500,000 iterations,
alternating order against the old queue code. These figures exclude
inter-core contention, NIC work and NAT. Board throughput remains open.

```sh
. scripts/env
R5S_ZC_USER_CACHE=1 python3 scripts/build-router-performance h4-msix out/queue-snapshot-production
R5S_ZC_USER_CACHE=1 python3 scripts/build-router-performance h4-msix-debug out/queue-snapshot-debug
```

## seL4 cache maintenance after the my-build run

| User's speed test | Download Mbps | Upload Mbps | RTL8125 | Pool cache operations |
|---|---:|---:|---|---|
| `queue-snapshot-production` | 324.20 | 153.87 | MSI-X with ITS | EL0 clean, seL4 invalidate |
| `my-build` | 370.43 | 337.24 | Polling | seL4 |

These runs changed two settings. Neither establishes which change helped.
The MSI-X path in `lan-wake-production` polls briefly after activity, then
waits for NIC or worker notifications with a supervisor fallback. Polling
in `my-build` does not exercise this change.

Use `out/sel4-cache-production` first. Its 11 user-space ELFs, system layout
and kernel configuration match `out/my-build` byte for byte. The kernel
adds an opt-in branch in `doFlush` after seL4 checks the VSpace, translation
and range. Both directions use the same three operations.

| Single 1514-byte frame, no TX merging | Cache instructions | Kernel DMB + DSB before | After |
|---|---|---:|---:|
| Prepare replacement RX slot | 32 CVAC, 32 CIVAC | 66 | 3 |
| Accept RX completion | 24 IVAC | 25 | 2 |
| Publish edited frame for TX | 24 CVAC | 25 | 2 |

These are instruction counts inside cache maintenance. The three kernel
calls and the descriptor barriers remain. The [Arm memory model, D3.4](https://cs140e.sergio.bz/docs/ARMv8-Reference-Manual.pdf#page=1992)
allows independent lines to complete out of order. Each request starts
with `dmb sy`, retains the platform L2 hooks and completes each pass with
`dsb sy`. The clean pass must finish before clean-invalidate starts.
RX completion still uses invalidate only. No buffer range grows.

Only complete lines starting at a 2048-byte write-back pool slot qualify.
RX preparation requires the whole slot. Page operations, partial lines,
merged TX pairs and non-pool mappings keep the stock implementation.
The local kernel change has no formal verification or board results yet.

```sh
. scripts/env
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-production out/sel4-cache-production
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-debug out/sel4-cache-debug
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-msix out/sel4-cache-msix-production
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-msix-debug out/sel4-cache-msix-debug
```

Check file hashes in both directions before timing. Alternate the control
and first candidate on the same wired port and server. Record the first
and final ten seconds of each 60-second transfer. Then compare the two
new production builds to isolate the effect of enabling ITS and MSI-X.
Use a wired WAN endpoint for the gigabit target to exclude the ISP limit.
For queue and drop counters, use the matching debug image and run
`python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > r5s-cache-01.json`
before starting a separate speed test. Use a fresh filename for each run.

## RTL8125 RX interrupt rearming

The user measured 461.05 Mbps down and 147.36 Mbps up on
`out/sel4-cache-msix-production`. Keep this build as the control.
The two RTL8125 providers change in `out/rx-drain-msix-production`.
The production kernel, other nine user-space ELFs and system layout match.
Both use GIC ITS, MSI-X and the same seL4 cache patch.

The driver previously rearmed each RX interrupt before processing the
ring. An arrival during the scan could trigger another ITS delivery while
the driver was still polling. Following the [FriendlyARM interrupt handler](https://github.com/friendlyarm/r8125/blob/3fda70ebcba22f281ec4e3a69c355992c8823fc0/r8125_n.c#L19788-L19793)
and [RX poll completion](https://github.com/friendlyarm/r8125/blob/3fda70ebcba22f281ec4e3a69c355992c8823fc0/r8125_n.c#L16360-L16386),
the driver now temporarily masks the NIC's RX sources while draining.
It acknowledges the seL4 IRQ immediately. TX interrupts stay independent.
After an idle pass and the existing quiet interval, it rearms RX, forces
a PCIe status read and scans the rings again before waiting. This covers
arrivals while RX was masked. Link loss also triggers rearming.

Use `out/rx-drain-msix-debug` to check RX notifications per second alongside
RX packets, queue drops and unavailable events. A reduction in notifications
alone does not establish a throughput gain. Verify reception after idle,
then run a complete download and upload during capture.

```sh
. scripts/env
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-msix out/rx-drain-msix-production
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-msix-debug out/rx-drain-msix-debug
```

On the wired client, start capture before the speed test. Select each
loaded phase with `--start` and `--end` in seconds relative to capture start.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > rx-drain-01.json
python3 scripts/analyze-r5s-speedtest rx-drain-01.json
```

## Local NAT worker scheduling

The user measured 431.77 Mbps down and 150.78 Mbps up on
`out/rx-drain-msix-production`. The upload may have been steadier.
One run per build cannot establish a gain from delaying RX rearm.

LAN1 shares CPU 2 with forward2. LAN2 shares CPU 3 with forward3.
Each LAN driver has higher priority than its local worker. After a burst,
the old driver could poll for 50 µs even when the local worker had queued
packets. The driver now ends that poll on an empty pass with local work
pending. It still rearms RX, checks descriptors again after rearming and
checks for concurrent TX publication before blocking. Empty RX passes
also skip the four worker wake checks. Every pass that receives frames
still checks for wakes after flushing pending frames.

Compare `out/local-worker-msix-production` with `out/rx-drain-msix-production`.
Only the two LAN provider ELFs changed among production protection domains.
The kernel, interrupt configuration, DMA mappings and CPU budgets match.
The change cannot help when the driver never sees an idle pass.

With `out/local-worker-msix-debug` booted, start this capture on a LAN
client before starting the external speed test.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > local-worker-01.json
python3 scripts/analyze-r5s-speedtest local-worker-01.json
```

`local_worker_waits` counts early wait attempts. A pending notification
can return immediately. `rx_worker_peak_since_boot` shows the highest
queue depth observed at wake checks for each worker. A value of 128
means the queue reached capacity. Check `rx_ref_queue_drops` separately
for actual drops. Peaks persist across tests until reboot. These fields
use spare RSS words only on one- and two-queue MSI-X configurations.

```sh
. scripts/env
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-msix out/local-worker-msix-production
R5S_KERNEL_ZC_CACHE=1 python3 scripts/build-router-performance h4-msix-debug out/local-worker-msix-debug
```

## Upload losses in the local worker capture

`out/local-worker-msix-debug/local-worker.json` has 478 samples over 239.7 s,
with no missed replies or counter resets. All 119 clock samples show
816 MHz on all cores. LAN1 reported MSI-X active. Both links ran at 1 Gbps.

| Upload interval (s) | Forwarded Mbps | Busiest worker | Share of upload packets | LAN1 queue drops | Of which reference drops | LAN1 allocation misses |
|---|---:|---:|---:|---:|---:|---:|
| 26.103-42.230 | 182.19 | 3 | 94.55% | 9,714 | 9,544 | 3,496 |
| 92.451-110.611 | 137.04 | 1 | 57.44% | 3,066 | 2,401 | 7,818 |
| 217.109-233.204 | 134.37 | 1 | 89.83% | 1,981 | 1,868 | 1,870 |

These short intervals include ramp-up. Rates use router byte counters.
Worker samples alternate with queue samples, so shares use their own
timestamps. The last download sustained 503.41 Mbps from 203.053 to
215.102 s. All 14,761 LAN1 queue drops occurred during the three uploads.
GMAC reported two full worker TX queues, zero TX ring stalls and zero DMA
drops. Ownership and mapping errors stayed at zero.

From 30.181 to 40.222 s, LAN1 dropped 6,892 references without any pool
allocation misses or RX unavailable events. Worker 3 took 97.24% of uploads
and processed 16.7k packets/s. From 219.146 to 233.204 s, worker 1 took
94.93% and processed 11.1k packets/s. Their budgets are 300 and 220 µs
per millisecond respectively. This points to queue pressure before GMAC.
The capture cannot establish the number of flows, CPU budget consumption
or time spent cleaning caches.

### Single-frame WAN TX experiment

`R5S_WAN_HEADER_CLEAN=1` targets the busy NAT worker. The RTL8125 writes
the entire frame to an aligned pool slot. RX preparation and post-DMA
invalidation stay unchanged. Only the matching direct LAN queue can supply
an eligible reference. The worker validates ownership, generation and NAT.
For unfragmented IPv4 with a 20-byte IP header, the last modified byte is
Ethernet offset 51 for TCP or 41 for UDP, including checksum preparation.
The tail remains the bytes written by RX DMA. Any future payload edits
must keep the full clean or extend this proof.

For an eligible 1514-byte upload, the worker cleans one 64-byte line
instead of 24 and avoids one seL4 call. It uses the existing
[clean to point of coherency](https://github.com/torvalds/linux/blob/v6.1/arch/arm64/mm/cache.S#L155-L166)
path with `dmb ishst`, `dc cvac` and `dsb sy`. Descriptor publication,
RX invalidation and flow affinity are unchanged. Copies, grouped sends,
TSO, frames up to 64 bytes, length mismatches and software checksums
retain their existing maintenance. GMAC still cleans any destination
rewrite. The experiment changes only the four worker ELFs in each image.

```sh
. scripts/env
R5S_KERNEL_ZC_CACHE=1 R5S_WAN_HEADER_CLEAN=1 python3 scripts/build-router-performance h4-msix out/wan-header-msix-production
R5S_KERNEL_ZC_CACHE=1 R5S_WAN_HEADER_CLEAN=1 python3 scripts/build-router-performance h4-msix-debug out/wan-header-msix-debug
```

Compare the same client, port and test server against the local-worker build.
Match the busiest worker and its share across trials. Check forwarded Mbps,
reference drops per received packet and allocation failures in each upload.
Require zero DMA, ownership and mapping errors. The images have not been
tested on the board.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > wan-header-01.json
python3 scripts/analyze-r5s-speedtest out/local-worker-msix-debug/local-worker.json --start 217.1 --end 233.4
```

## Round-robin forwarding workers

The client measured 446.62 Mbps down and 164.51 Mbps up with
`out/wan-header-msix-production`. That single upload falls inside the
range of the earlier debug runs. There is no matching trace for this
measurement, so the worker assignment and losses are unknown.

The new schedule tests whether a busy worker can use CPU time left idle
by other domains. In the earlier capture, worker 1 handled 89.83% of
packets during the last upload. Its 220 µs limit per millisecond applied
even when worker 0 was idle.

`wan-throughput-isolated-rr` sets each forwarding worker's period equal
to its budget. [Microkit scheduling](https://docs.sel4.systems/projects/microkit/manual/latest/)
then treats the budget as a round-robin time slice. All four workers
stay at priority 96, below every driver and control domain. Workers 0
and 1 share CPU 0 with 260 and 220 µs slices. Workers 2 and 3 have
300 µs slices on CPUs 2 and 3 respectively. The build checks the priority
ordering and that one turn per worker still fits alongside the existing
higher-priority budgets per millisecond.

This removes the individual worker CPU ceilings. A continuously runnable
worker can consume all spare time on its core. Check latency and throughput
with both LAN ports active as well as with one client. The original schedule
remains the default. The paired `layout.bin` files differ only in the four
period fields. The kernel, drivers, NAT code, IRQs and DMA mappings match.

```sh
. scripts/env
R5S_ROUTER_SCHEDULE=wan-throughput-isolated-rr R5S_KERNEL_ZC_CACHE=1 R5S_WAN_HEADER_CLEAN=1 python3 scripts/build-router-performance h4-msix out/worker-rr-msix-production
R5S_ROUTER_SCHEDULE=wan-throughput-isolated-rr R5S_KERNEL_ZC_CACHE=1 R5S_WAN_HEADER_CLEAN=1 python3 scripts/build-router-performance h4-msix-debug out/worker-rr-msix-debug
```

Compare three paired production runs on the same server against
`wan-header-msix-production`. Use the two debug builds to compare
upload packet rates per worker, LAN1 reference drops, pool misses and
GMAC queue stalls. Boot and throughput await board testing.
