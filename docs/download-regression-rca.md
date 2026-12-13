# Download regression root cause (ce90e723 → d5c737d)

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

## Root cause

**Unconditional `dmb ishst` before every non-AfterRx cache maintenance** on the
default seL4-cap path.

Download (GMAC RX → NAT worker → RTL8125 TX) pays `BeforeTx` on **every**
LAN-bound prep (`prepare_lan_ref` is per-packet). Upload (RTL8125 RX → NAT →
GMAC TX) can merge `BeforeTx` across a burst (`prepare_wan_ref_burst` +
`maintain_payload_tx_span`), so download pays the extra store-barrier more
often per packet.

On the seL4 path the barrier is redundant:

- `seL4_ARM_VSpace_Clean_Data` / `CleanInvalidate_Data` enter the kernel via
  SVC (full ordering at the call boundary).
- Kernel `cleanByVA` / `invalidateByVA` already issue `dc cvac`/`dc ivac` +
  `dmb` per 64-byte line (`vendor/sel4/include/arch/arm/arch/64/mode/machine.h`).
- The range flush ends with `dsb` (`cache.c`).

The `dmb ishst` is only required when **EL0** issues DC ops directly
(`R5S_ZC_USER_CACHE=1`). It was added unconditionally and therefore taxed the
production seL4 path.

### Why upload improved

`+lse` (explicit with `target-cpu=cortex-a55`) compiles shared-queue atomics
(ownership CAS, free-list, SPSC cursors) to `ldadd`/`cas`/`swp` instead of
LL/SC retry loops. Upload has more shared-queue traffic (B51 RX re-arm alloc,
per-visit ownership transitions), so it gained while download paid the extra
`dmb ishst`.

## Fix

1. Issue `dmb ishst` **only** on the EL0 DC path (`zc.rs` `maintain_range`).
2. Keep `+lse` (upload win, no ordering change).
3. Keep optional `R5S_ZC_DSB_TRIM` (not default).
4. Remove the unintegrated AfterRx pair API and its experimental profiles.
5. Move cache-tick accumulation to a PD-private `AtomicU64`, flushed on
   `flush_counts` (no shared atomic per packet).
6. Fix counter-slot overflow: `C_CACHE_CYCLES=64` wrote past the 64-slot
   `COUNTERS` array (aliasing `TOKEN_ARMED`). Ticks now use in-bounds slots
   52/53.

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

Passive throughput monitor: `scripts/read-b51-udp --monitor [SECONDS]`
computes upload/download Mbps, pps and counter deltas from these 64-bit
totals.

## Per-PD diagnostic counters (Priority 3)

| Event | Counter |
|---|---|
| RX descriptor starvation | `rx_unavailable_events` (B51 tally), `mac_errors bit 0x10` |
| Buffer allocation failure | `C_ALLOC_FAILED`, `C_PORT_ALLOC_FAILED` |
| NAT worker queue overflow | `C_QUEUE_DROPS`, `WORKER_TX_FULL` |
| Scheduler budget exhaustion | `WORKER_TX_BUDGET` |
| Packet expiration | `C_DROPPED`, `C_GMAC_STALE`, worker `hold_*` |
| Cache maintenance | `C_CACHE_MAINTENANCE`, per-op 61–63, ticks 52/53 |
| GRO aggregation failures | `C_GRO_INCOMPATIBLE`, `C_GRO_FALLBACK` |
| TSO eligibility / rejection | `tso::TsoCounters` (request/hw/fallback/invalid/desc_error) |
| TX completion delays | `C_GMAC_TX_AGE_CORRECTED`, `tx_timeouts` |

## Board snapshot (provided)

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

## Remaining upload bottlenecks (Priority 5)

1. Cortex-A55 cache-maintenance: ~3 seL4 syscalls + userspace `dsb sy` per
   upload packet (see `docs/low-level-throughput.md`). EL0 DC ops
   (`h4-el0`) drop 2 of 3 kernel entries — board-qualify next.
2. Optional `R5S_ZC_DSB_TRIM` removes the redundant post-maintain `dsb sy`.
3. GMAC TX is 1 channel / 1 queue / 32-bit DMA only — no multi-queue or
   64-bit DMA acceleration is available on this board.
4. Cross-core cache-line movement on shared ownership words; LSE helps, but
   the free-list still bounces under high alloc/recycle rates.
5. RTL8125 RX replenishment (`BeforeRx` CleanInvalidate) is a full
   clean+invalidate walk per re-arm.

Do **not** retune batch sizes / schedules already explored in
`docs/perf-ab.md`.
