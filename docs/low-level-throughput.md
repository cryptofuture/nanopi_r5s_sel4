# Low-level throughput levers (seL4 / MicroKit / drivers)

Focus: **upload** (LAN RTL8125 RX → worker NAT → GMAC TX) after the h4-production
tuning (`R5S_B51_RX_BATCH=64`, isolated schedule, write-back ZC). Wire ceiling is
1 GbE WAN. This document ranks what is left **below** the PD-budget ladder.

Claim discipline: host/analysis only until a board capture exists.

---

## Per-packet cost on the current prod path

Write-back shared pool (`R5S_ZC_CACHE=writeback`) with **seL4 cap-based** cache
maintenance (default; `R5S_ZC_USER_CACHE` unset):

| Step | Operation | Cost |
|---|---|---|
| B51 RX complete | `AfterRx` → `seL4_ARM_VSpace_Invalidate_Data` | 1 syscall + kernel `invalidateCacheRange_RAM` (per-line inv + `dsb` + L2) + userspace `dsb sy` |
| B51 re-arm | `BeforeRx` → `CleanInvalidate_Data` | 1 syscall + kernel clean+dsb+L2+civac+dsb + userspace `dsb sy` |
| Worker WAN prep | `BeforeTx` → `Clean_Data` (or span) | 1 syscall + kernel clean+dsb+L2 + userspace `dsb sy` |
| Queue publish | `barrier::dma_publish` | `dsb oshst` or `dsb sy` |

**≈ 3 seL4 syscalls + 3 userspace `dsb sy` + kernel-internal DSBs per upload packet.**

seL4 VSpace flush also **refuses to cross a page boundary**
(`vendor/sel4/src/arch/arm/64/kernel/vspace.c`), so a 2 KiB pool buffer is one
syscall but any multi-buffer range must stay inside one 4 KiB page.

Kernel flush implementation (`vendor/sel4/src/arch/arm/machine/cache.c`):

- `cleanCacheRange_RAM`: per-line `cleanByVA` → `dsb` → `plat_cleanL2Range`
- `cleanInvalidateCacheRange_RAM`: clean + `dsb` + L2 + per-line `cleanInval` + `dsb`
- `invalidateCacheRange_RAM`: L2 inv + per-line inv + `dsb`

Each `cleanByVA` / `invalidateByVA` is **`dc cvac` + `dmb` per 64-byte line**
(`vendor/sel4/include/arch/arm/arch/64/mode/machine.h`). A 2 KiB `BeforeRx` is
therefore ~32×(dc+dmb) + another full clean+invalidate walk + syscall entry
(`findVSpaceForASID` + page walk). On RK3568 **`plat_cleanL2Range` is a nop**
(`vendor/sel4/src/arch/arm/machine/l2c_nop.c`) — L2 software walk is already free.

MicroKit Rust `Channel::notify` is a full `seL4_Signal` every time
(`vendor/rust-sel4/crates/sel4-microkit/base/src/channel.rs`). C
`microkit_deferred_notify` (`vendor/microkit/libmicrokit/include/microkit.h`)
batches into the next Recv; **Rust PDs do not use it yet** (cheap to adopt).

Kernel knobs that look hot but are **not** datapath levers:
`MAX_NUM_WORK_UNITS_PER_PREEMPTION` (delete/revoke only),
`KernelExceptionFastpath` (VM faults only), `KernelFastpath` (already ON),
`seL4_ARM_Page_*` cache methods (still single-page).

---

## Ranked levers

### 1. EL0 cache ops for owned payloads — highest expected win

Already implemented: `R5S_ZC_USER_CACHE=1` in `pds/gmac_dma_corrected/src/zc.rs`
uses `dc cvac` / `dc civac` per line + one `dsb sy`, for **BeforeRx** and
**BeforeTx** only. **AfterRx stays a seL4 Invalidate** (EL0 `DC IVAC` is not
granted by UCI/UCT).

| Build | Command |
|---|---|
| Baseline | `python3 scripts/build-router-performance h4-production out/…` |
| EL0 cache | `R5S_ZC_USER_CACHE=1 python3 scripts/build-router-performance h4-el0 out/…` |

Expected: drop **2 of 3** kernel entries per packet (re-arm + TX clean).
See `docs/r5s-dma-comparison.md` (EL0 candidate, board rates pending).

**Security:** no new MMIO/caps; same DMA NC/ownership contract. Direct DC ops
only on CPU-owned write-back pool buffers.

**Board check first:** boot, payload integrity, then upload Mbps + `C_CACHE_MAINTENANCE`.

### 2. Remove redundant userspace `dsb sy` around seL4 cache syscalls

`pds/gmac_dma_corrected/src/cache.rs` already dropped the trailing `dsb sy`.
`zc.rs` `maintain_range` now has an opt-in surgical trim:

- Leading **`dmb ishst`** orders prior payload stores into the DC ops.
- **`R5S_ZC_DSB_TRIM=1`** (`h4-el0-dsb` / `h4-dsb`) skips the trailing
  `dma_publish` after EL0 `dsb sy` or seL4 kernel `dsb`. Queue/descriptor
  publication still issues `dma_publish`.
- EL0 path keeps its single `dsb sy` after the DC loop.

**Risk:** low; **gain:** one full-system barrier per cache op (upload ≈ 3×/pkt).
**Status:** implemented + host-tested; board A/B pending.

### 3. Same-page multi-buffer AfterRx (do **not** reopen broad range batching)

WS6-style **range** cache batching on B51 RX was **board-rejected twice**
(dead LAN / ~50 Mbps). Do not restore unconstrained `[min,max]` spans.

Safe subset (only if instrumented on board):

- Consecutive pool IDs **owned by this PD**, **same 4 KiB page**, from **one**
  RX visit → one `Invalidate_Data` covering that span (seL4 allows within page).
- On any page cross or non-contiguous ID: fall back to per-buffer.
- Count `page_split` / `fallback` in B51 status; abort if LAN health regresses.

### 4. Notification / MicroKit

- Fast path already coalesces with armed latch (`docs/r5s-datapath-performance.md`).
- Adopt **`microkit_deferred_notify`** (or Rust equivalent) so N enqueues in one
  activation become one `seL4_Signal` — unused today.
- `KernelSignalFastpath` (`h4-signal-fastpath`) is a **config-only** A/B.
  **Conflict:** it depends on `NOT KernelVerificationBuild`
  (`vendor/sel4/config.cmake`). Do not ship a kernel that claims both
  verification and signal fastpath.
- Further: raise drain quantum / lower notify rate if PMU shows `notified()` thrash.

### 5. B51 driver loop structure

- TX and RX share one service visit; **`R5S_B51_TX_BATCH` changes have lost**
  because TX work steals RX time (campaign record).
- Prefer **separate TX vs RX phases** in one activation (RX drain first under
  load, TX reclaim/publish second) before changing batch constants again.
- Keep no-close tail batching (`begin_tx_batch` / `end_tx_batch`).

### 6. GMAC / DMA barriers

- h4: GMAC private **Normal-NC** (`R5S_GMAC_DMA_CACHE=nc`) + shared **WB** pool.
- `R5S_ZC_DMA_BARRIERS=outer` already on; B51 descriptors stay `full` by default.
- Double `dsb` on some TX paths was audited (`MEMORY` / dma-strategy); prefer
  **delete** extra barriers over folding, only with a host model test.

### 7. seL4 kernel patches (larger, security-tolerable if scoped)

| Patch | Idea | Notes |
|---|---|---|
| Cache syscall fast path | Skip `findVSpaceForASID` when cap is already current; avoid per-op L2 software walk if A55 PIPT/SCU makes it a no-op | Measure `plat_cleanL2Range` on RK3568 first |
| Multi-range / page-pair flush | One syscall for two 2 KiB buffers in one page | Small win vs EL0 |
| `KernelSignalFastpath` | Already available | Config A/B |
| GICv3 ITS + B51 MSI-X | End full-time poll | High effort; IRQ caps stay in NIC PD |
| MCS / `MAX_NUM_WORK_UNITS_PER_PREEMPTION` | Less preemption churn | Only with sched-stats |

**Not security-tolerable:** skipping cache/barrier rules, cached DMA aliases,
extra device mappings into workers, relaxing the Normal-NC patch checks.

### 8. Do not chase (board-proven dead ends)

- `R5S_ZC_CACHE=nc` (34 Mbps)
- Unconstrained RX cache range batching
- Squeezing `logical_lan` / `wan` budgets
- `DATAPATH_BATCH=32`, arbitrary `B51_TX_BATCH`, `GRO_HOLD` 250/500

---

## Suggested board order

1. **`h4-el0`** (`R5S_ZC_USER_CACHE=1`) vs `h4-production` — integrity + upload Mbps.
2. If gain: drop trailing userspace DSB (item 2) on top of EL0; re-measure.
3. If plateau: same-page AfterRx pair (item 3) with hard fallback + counters.
4. PMU (`h4-benchmark`): if kernel time dominates → seL4 cache/signal patches;
   if poll dominates → ITS spike (item 7).
5. Never claim Mbps without `benchmark-router-board` capture + image SHA.

---

## Key code

| Path | Role |
|---|---|
| `pds/gmac_dma_corrected/src/zc.rs` (`maintain_range`, `barrier`) | Cache + DSB policy |
| `pds/gmac_dma_corrected/src/cache.rs` | GMAC private arena maintain |
| `pds/pcie_provider/src/b51.rs` | Upload RX AfterRx/BeforeRx |
| `pds/pcie_provider/src/forward_worker.rs` | `prepare_wan_ref` / span TX clean |
| `vendor/sel4/src/arch/arm/machine/cache.c` | Kernel range flush + DSBs |
| `vendor/sel4/src/arch/arm/64/kernel/vspace.c` | VSpace flush, page-cross reject |
| `docs/r5s-dma-comparison.md` | EL0 candidate + wired bench protocol |
| `docs/perf-ab.md` | Schedule / kernel-config A/B runbook |
