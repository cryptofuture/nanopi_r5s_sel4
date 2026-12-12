# R5S hardware acceleration

Goal: raise TCP **upload** from the champion `h4-production` baseline
(**~385 Mbps**, ~440 down) toward **700–800 Mbps** (1 GbE wire ceiling ~940)
without weakening NAT/firewall correctness, DMA ownership, seL4 isolation or
download performance.

Claim discipline (`docs/perf-ab.md`): **board rates only**, captured with
`scripts/benchmark-router-board` + image SHA. Host tests and compilation are
never throughput evidence.

---

## Status legend

| Status | Meaning |
|---|---|
| **Implemented** | Landed in tree behind an independent flag/profile |
| **Host-tested** | Unit/integration tests pass on the development host |
| **Hardware-supported** | Feature exists in Cortex-A55 / RK3568 / DWMAC / RTL8125 docs or registers |
| **Board-tested** | Flashed and observed on a physical NanoPi R5S |
| **Perf demonstrated** | Median board throughput improved vs `h4-production` |
| **Rejected** | Measured worse / unstable / integrity issue |
| **Blocked** | Needs board measurement or unavailable capability |

---

## Implementation status

| Item | Status | Flag / profile | Notes |
|---|---|---|---|
| Write-back ZC pool + length-based cache ranges | Implemented, Board-tested | `R5S_ZC_CACHE=writeback` | Champion path |
| EL0 `dc cvac`/`dc civac` for BeforeRx/BeforeTx | Implemented, Host-tested | `R5S_ZC_USER_CACHE=1`, `h4-el0` | AfterRx stays seL4 Invalidate (EL0 IVAC not granted) |
| Dropped trailing `dsb sy` on GMAC arena path | Implemented | `cache.rs` | seL4 range flush already ends with kernel `dsb` |
| Leading `dmb ishst` + optional trailing `dma_publish` trim | **Implemented, Host-tested** | `R5S_ZC_DSB_TRIM=1`, `h4-el0-dsb` / `h4-dsb` | New this pass |
| Bounded same-page AfterRx pair API | **Implemented, Host-tested** | `R5S_ZC_AFTER_RX_SPAN=1`, `h4-el0-afterrx` / `h4-afterrx` | Pair API + page-mate model; B51 RX visit wiring deferred until AfterRx is measured hot |
| Cache-op cycle counters | **Implemented** | `R5S_CACHE_TIMING=1`, `h4-benchmark` | `C_CACHE_CYCLES` + per-op counts |
| Cortex-A55 LSE atomics | **Implemented** | `R5S_A55_OPT=1` (h4) | `-C target-cpu=cortex-a55 -C target-feature=+lse` |
| Schedule ladder (260/320/380/450 µs) | Implemented | `h4-workers*` | Existing; qualify on board |
| seL4 utilization + budget exhaustion | Implemented, Board-tested | `h4-benchmark` | Existing |
| GMAC PBL / AXI / EAME / dual TX | Implemented, Host-tested | `R5S_GMAC_*` | Board qualify before production |
| TSO / checksum / GRO / RSS / MSI-X+ITS | Implemented, Host-tested | various | Existing |
| Direct worker WAN egress | Implemented | `R5S_WORKER_WAN_EGRESS=1` | On in h4 stack |
| RK3568 CPU/DDR clock decode | Implemented, Host-tested | `rk3568_clock.rs` | Diagnostic only; no PLL rewrite |
| Full ARM PMUv3 event suite | Deferred | — | Use existing seL4 util + cache timing first |
| seL4 cache-syscall fastpath | Deferred | — | Only if board shows kernel time dominates |
| B51 RX visit AfterRx pair wiring | Blocked on measurement | — | API ready; loop restructure only if AfterRx is hot |

---

## What landed this pass

### 1. Cache-maintenance lifecycle (`pds/gmac_dma_corrected/src/zc.rs`)

`maintain_range` now:

1. Issues a leading **`dmb ishst`** before clean/clean-invalidate so prior
   payload stores are ordered into the DC ops (previously only
   `compiler_fence`).
2. Optionally times the DC/syscall body with `CNTVCT_EL0` into
   `C_CACHE_CYCLES` when `R5S_CACHE_TIMING=1`.
3. With **`R5S_ZC_DSB_TRIM=1`**, skips the redundant trailing
   `barrier::dma_publish()` after the cache path already completed
   (EL0 `dsb sy` or seL4 kernel `dsb`). Descriptor/queue publication still
   issues `dma_publish` independently.
4. Counts per-op totals: `C_CACHE_AFTER_RX` / `C_CACHE_BEFORE_RX` /
   `C_CACHE_BEFORE_TX` (slots 61–63) plus existing `C_CACHE_MAINTENANCE=27`.

**Why:** production upload pays ~3 cache-maint ops per packet, each previously
followed by a full-system barrier. The trim is the surgical subset of the
broader GMAC barrier audit (already applied on `cache.rs`).

### 2. Bounded same-page AfterRx (`maintain_payload_after_rx_pair`)

Hard rules (never unconstrained `[min,max]` batching — board-rejected twice):

- At most one page-mate pair (`id` / `id^1`) from **one** RX visit.
- `BUFFER = 2048` ⇒ those IDs are the two halves of one 4 KiB page; seL4
  VSpace flush refuses to cross a page, so that pair is the only legal span.
- Union of the two **length-based** AfterRx ranges stays inside the page.
- Any page cross / non-contiguous ID / ownership miss → per-buffer fallback.
- Counters `C_AFTER_RX_MERGE` / `C_AFTER_RX_FALLBACK` (slots 65/66).

Host model tests cover merge, page-split, duplicate IDs and size-0 skip.

### 3. Cortex-A55 LSE (`scripts/build-lan1-layout`)

With `R5S_A55_OPT=1` (already on in the h4 family) the PD rustflags are now:

```text
-C target-cpu=cortex-a55 -C target-feature=+lse
```

Cortex-A55 is ARMv8.2-A and implements LSE. Shared-queue atomics
(`zc.rs` ownership CAS, free-list bitmap, SPSC cursors) therefore compile to
`ldadd`/`cas`/`swp` instead of exclusive retry loops. Memory ordering is
unchanged (AcqRel/Release as before).

### 4. Profiles (`scripts/build-router-performance`)

| Profile | Delta | Purpose |
|---|---|---|
| `h4-el0` | + `R5S_ZC_USER_CACHE=1` | EL0 cache (existing) |
| `h4-dsb` | production + `R5S_ZC_DSB_TRIM=1` | DSB trim A/B |
| `h4-el0-dsb` | el0 + DSB trim | Combined cache A/B |
| `h4-afterrx` | production + `R5S_ZC_AFTER_RX_SPAN=1` | AfterRx pair (when wired) |
| `h4-el0-afterrx` | el0 + AfterRx span | Combined |
| `h4-benchmark` | + `R5S_CACHE_TIMING=1` | Diagnostics |
| `h4-el0-benchmark` | el0 + timing | Cache cost under EL0 |

`h4-production` is unchanged (known-good recovery image).

Options are allow-listed in `scripts/dual_lan_profile.py`:
`R5S_ZC_DSB_TRIM`, `R5S_ZC_AFTER_RX_SPAN`, `R5S_CACHE_TIMING`.

### 5. Host regression

| Suite | Result |
|---|---|
| `rustc --test pds/gmac_dma_corrected/src/zc.rs` | **45/45 pass** (incl. new AfterRx span tests) |
| `rustc --test pds/gmac_dma_corrected/src/rk3568_clock.rs` | pass |
| `tests/test_b51_udp.py` | 17/17 pass |
| `tests/test_router_schedule.py` | 5/5 pass |
| Profile script syntax | pass |

---

## Existing profile qualification (Step 0 — board)

Build each with `scripts/build-router-performance <profile> out/ab/<p>`, flash,
and run `scripts/benchmark-router-board` (same topology/MTU/duration). Median
of ≥3 runs. Record image SHA.

| Profile | Purpose | Board result |
|---|---|---|
| `h4-production` | Reference | **~440 down / ~385 up** (prior champion) |
| `h4-workers` | forward0 320 µs | Pending |
| `h4-workers2` | forward0 380 µs | Pending |
| `h4-workers-max` | forward0 450 µs | Pending |
| `h4-el0` | EL0 cache | Pending |
| `h4-msix` | MSI-X | Pending |
| `h4-benchmark` | Diagnostics | Pending |
| `h4-dsb` / `h4-el0-dsb` | DSB trim | Pending |

Historical idle telemetry (not an upload bottleneck proof): LAN1 RX drops
7517, RX unavailable 90, ZC alloc fails 2140, GMAC TX budget hits 52826,
TX age corrections 19820, ring stalls 0, DMA drops 0.

---

## Board A/B protocol

```sh
. scripts/env
python3 scripts/build-router-performance h4-production out/ab/BASE
python3 scripts/build-router-performance <candidate>     out/ab/CAND

python3 scripts/read-b51-udp "$DEBUG_IP" > base.before
python3 scripts/benchmark-router-board "$SERVER" out/ab/BASE/tcp \
  --ping "$SERVER" --diagnostics "$DEBUG_IP" --queues --scheduler
python3 scripts/read-b51-udp "$DEBUG_IP" > base.after
# flash CAND, repeat, then:
python3 scripts/compare-images --baseline out/ab/BASE --candidate out/ab/CAND \
  --output out/ab --verify-images
```

| Metric | Accept | Reject |
|---|---|---|
| Upload goodput (median ≥3) | ≥ +5% or ≥ +20 Mbps | ≤ +2% or any drop |
| Download | drop ≤ 3% | drop > 3% |
| Retransmits / p95 | within noise | systematic worse |
| Integrity / ownership_errors | 0 | any |
| `worker_tx_ring_stalls`, budget hits | not worse | new growth |
| Thermal | no throttle | throttle |

**Rollback:** flash verified BASE / `h4-production`. Keep `out/ab/BASE` until
the campaign closes.

Suggested order once on the board:

1. `h4-el0` vs `h4-production` (highest expected win: drop 2/3 kernel entries).
2. `h4-el0-dsb` on the winning BASE (trailing barrier trim).
3. Schedule ladder (`h4-workers-max` for single-flow) if still budget-bound.
4. AfterRx pair wiring only if cache counters still dominate.
5. Stop at ≥ 700 Mbps sustained with clean health.

---

## Hardware capability notes

### Cortex-A55

| Feature | Evidence | Use |
|---|---|---|
| LSE atomics | ARMv8.2-A; `-C target-feature=+lse` | Shared-queue CAS |
| EL0 `DC CIVAC`/`CVAC` | UCI/UCT; project kernel grants clean, **not** IVAC | `R5S_ZC_USER_CACHE=1` |
| PMCCNTR / CNTVCT | seL4 benchmarks; CNTVCT 24 MHz | Utilisation + optional cache timing |
| PMU events (L1D refill, TLB, stall) | Present on A55; **not programmed** in this pass | Deferred |

### RK3568

| Feature | Evidence | Use |
|---|---|---|
| APLL/GPLL + ARMCLK dividers | `rk3568_clock.rs` decode | Diagnostics |
| DDR PHY 1x branch | decode (dedicated branch opaque) | Diagnostics |
| GMAC DWMAC4 PBL/AXI/EAME | HW_FEATURE + readback in `dma.c` | `R5S_GMAC_*` |
| No undocumented QoS/DDR rewrite | policy | Do not invent registers |

### GMAC / RTL8125

Already implemented and host-tested: dual TX channels, TSO, checksum offload,
MSI-X+ITS, RSS, MRRS/MPS knobs. **Board qualification still required** before
any of these enter the production profile.

---

## Rejected / do not retry

| Change | Result |
|---|---|
| `R5S_ZC_CACHE=nc` | **34 Mbps** upload — disqualified |
| Unconstrained RX cache-range batching | Board-rejected twice (dead LAN / ~50 Mbps) |
| `R5S_DATAPATH_BATCH=32` | Lost |
| Arbitrary `R5S_B51_TX_BATCH` retunes | Upload degrade |
| `R5S_GMAC_TX_EXTRA_BATCH` 0/16/32 | Lost or unstable |
| `R5S_GRO_HOLD_US` 250/500 | No gain / worse |
| Shrink `logical_lan` / `wan` budgets | Starves download |

---

## Ranked remaining limitations

1. **Board measurements** of EL0 cache, DSB trim and schedule ladder — no new
   code required for the first two A/Bs.
2. **Single-flow MCS budget** on `forward0` (~0.1 Mbps/µs class) if cache
   A/Bs plateau — use existing `h4-workers*` ladder, not new profiles.
3. **AfterRx visit wiring** for the pair API if AfterRx remains hot after EL0.
4. **PMUv3 events** (L1D/L2 refill, TLB, branch, stalls) if cache timing +
   utilisation cannot explain the residual gap.
5. **seL4 cache syscall / signal fastpath** only if kernel time dominates
   (and never claim verification for a modified kernel).
6. **GMAC dual-TX / EAME / PBL board A/B** once CPU-side cache work is done.
7. **RTL8125 RSS multi-queue** for multi-flow only; not single TCP.
8. **DDR/interconnect QoS** only with documented Rockchip registers and a
   measured memory-bound bottleneck.

---

## Deliverable checklist

| Deliverable | Status |
|---|---|
| Core implementation (cache lifecycle, LSE, AfterRx API) | Done (host) |
| Independently selectable profiles | Done (`h4-dsb`, `h4-el0-dsb`, …) |
| Capability / diagnostic reporting | Existing `read-b51-udp` + `rk3568_clock` + new cache counters |
| Regression tests | Host suites green; zc span tests added |
| Reproducible firmware builds | `build-router-performance` + `stage-handoff` + SHA-256 |
| Benchmark comparison table | Baseline recorded; candidates **board-pending** |
| Rejected optimizations | Documented above |
| Docs updated | This file + `low-level-throughput.md` / `perf-ab.md` |
| Ranked remaining limitations | Above |

---

## Key code map

| Path | Role |
|---|---|
| `pds/gmac_dma_corrected/src/zc.rs` | Cache maintain, DSB trim, AfterRx pair, counters |
| `pds/gmac_dma_corrected/src/cache.rs` | GMAC private arena maintain |
| `pds/pcie_provider/src/b51.rs` | RX AfterRx/BeforeRx visit |
| `pds/pcie_provider/src/forward_worker.rs` | NAT + BeforeTx |
| `scripts/build-router-performance` | Profile table |
| `scripts/build-lan1-layout` | LSE / rustflags |
| `scripts/dual_lan_profile.py` | Option allow-list |
| `scripts/benchmark-router-board` | Board A/B harness |
| `docs/low-level-throughput.md` | Lever ranking |
| `docs/perf-ab.md` | A/B runbook + claim discipline |
