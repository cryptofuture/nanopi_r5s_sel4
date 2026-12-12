# Performance A/B runbook (download / upload)

This runbook ranks **board-only** levers for raising WAN download/upload past the
h4 champion (**~440 Mbps down / ~385 Mbps up**, operator-measured). Host tests
never establish wire rates. Capture hashes and `benchmark-router-board` output
before claiming a number.

## Security-tolerable kernel work

seL4/Microkit patches and kernel **config** changes are allowed when they:

- add **no new MMIO** into protection domains,
- keep the DMA Normal-NC / ownership contract (`patches/router/sel4-rtl8125-normal-nc.patch`),
- do not weaken CapDL / monitor authority.

**Not allowed** for throughput: skipping cache/barrier maintenance, mapping extra
devices into Rust PDs, cached aliases of DMA arenas. See
[security-scope.md](security-scope.md).

---

## Do not re-try (board-proven losers)

| Change | Result |
|---|---|
| `R5S_ZC_CACHE=nc` | **34 Mbps** upload — disqualified |
| `R5S_DATAPATH_BATCH=32` | Lost (h2) |
| Any `R5S_B51_TX_BATCH` change | Upload degrade |
| `R5S_GMAC_TX_EXTRA_BATCH` 0/16/32 | Lost or unstable |
| `R5S_GRO_HOLD_US` 250/500 | No gain / worse |
| Shrink `logical_lan` / `wan` | Starves download (see `dual_lan_profile.py`) |
| Range-batched seL4 cache-maint on B51 RX | Board-rejected twice |

Champion baseline is **`h4-production`** (`R5S_B51_RX_BATCH=64`,
`R5S_IDLE_YIELD=1`, `R5S_WORKER_LAN_PREP=1`, `R5S_ZC_CACHE=writeback`).

---

## Phase A — Schedule ladder (highest ROI, no kernel)

Single-flow upload is capped by **one worker’s MCS budget** (~0.1 Mbps/µs on
`forward0`). Profiles (build via `scripts/build-router-performance`):

| Profile | Schedule | forward0 | Notes |
|---|---|---:|---|
| `h4-production` | `wan-throughput-isolated` | 260 | Champion |
| `h4-workers` | `…-isolated-workers` | 320 | Free headroom |
| `h4-workers2` | `…-isolated-workers2` | 380 | Funds from forward1 (multi-flow) |
| `h4-workers-max` | `…-isolated-workers-max` | 450 | Heartbeat 60 µs on CPU 1 |

```sh
. scripts/env
for p in h4-workers h4-workers-max; do
  python3 scripts/build-router-performance "$p" "out/perf-ab/$p"
done
# Each build dir is flash-ready: tools.tar.gz + SHA256SUMS next to the image
# (scripts/stage-handoff runs automatically after build-router-performance).
# Re-stage older trees: python3 scripts/stage-handoff --all
python3 scripts/compare-images \
  --baseline out/perf-ab/h4-production --candidate out/perf-ab/h4-workers \
  --output out/perf-ab/cmp-h4-vs-workers --verify-images
```

Board matrix (same traffic as h4): `tcp-1`, `tcp-4`, `tcp-8`, reverse cases via
`scripts/benchmark-router-board`. Compare receiver Mbps, retransmits, p95.

## Phase B — Single switches still untried alone

| Profile / env | Change | Expect |
|---|---|---|
| `R5S_DATAPATH_BATCH=8` or `64` | Batch size (32 lost) | CPU/packet |
| `R5S_B51_RX_BATCH=128` **alone** | RX visit (64 is champion) | Upload (j3 lost only in combo) |
| `R5S_B51_TX_QUEUES=1` | Simpler TX | Stability |
| `R5S_B51_RX_QUEUES=2` + RSS | Parallel LAN RX | Multi-flow |
| `R5S_GMAC_TX_EXTRA_BATCH=32` or `64` | ACK burst | Download ACK path |

One switch per image. Use `compare-images` to prove option identity.

## Phase C — Kernel config A/B (security-tolerable)

| Profile | Kernel | Purpose |
|---|---|---|
| `h4-benchmark` | `R5S_SDK_CONFIG=benchmark` | PMU / utilisation / sched-stats |
| `h4-signal-fastpath` | `R5S_KERNEL_SIGNAL_FASTPATH=1` | Faster seL4 notification path |

`build-trace-sdk --signal-fastpath` sets seL4 `KernelSignalFastpath` only
(no new caps, no MMIO). `docs/security-scope.md` records this as an accepted
kernel-config A/B.

```sh
python3 scripts/build-router-performance h4-signal-fastpath out/perf-ab/h4-signal-fastpath
python3 scripts/build-router-performance h4-benchmark out/perf-ab/h4-benchmark
```

## Phase D — Drivers / path (if schedule plateaus)

- Isolate B51 TX visits from RX (TX_BATCH “loses because TX visits rival RX”).
- `R5S_GMAC_HYBRID_IRQ` / second GMAC channels / RSS (already in `qualification`).
- GRO/TSO wire capture: one snapshot saw **zero hardware TSO frames** — confirm
  with peer `tcpdump` before relying on TSO.

---

## GIC ITS / MSI-X spike (not implemented)

B51 MSI-X is blocked: **no GIC ITS** in the native image
(`docs/r5s-optimization-report.md`). Full-time bounded polling remains.

| Question | Finding |
|---|---|
| seL4 platform | `vendor/sel4/src/plat/rk3568` (GICv3 + timer; no ITS driver in tree) |
| Microkit board | `nanopi_r5s_trace`, `KernelMaxNumNodes=4`, MCS |
| Realtek needs | ≥19 IRQ vectors for TX multiqueue + ISR v2 |
| Security-tolerable? | **Yes if** IRQ caps stay in the NIC PD; no extra MMIO into workers |
| Effort | High: kernel platform + Microkit IRQ bind + driver MSI-X + system file |
| Gate | Only after Phase A/B shows **poll CPU** is the limiter (PMU / `--scheduler`) |

Do **not** start a full ITS port before the schedule ladder and signal-fastpath
A/B are measured on the board.

---

## Measurement procedure

1. Flash with `scripts/flash-sd` (dry-run first; CID/model guards).
2. WAN DHCP + both LANs + NAT + status at `10.44.1.1:48125` (`h4-debug` / `h4-benchmark`).
3. `scripts/benchmark-router-board` from the LAN peer; optional
   `--diagnostics 10.44.1.1 --queues --lan-tx --scheduler`.
4. Record image SHA-256 + `comparison-report.md` next to `summary.json`.
5. Host regression after any source change:
   `scripts/test-router-integrated`, `scripts/test-lan1-bringup`,
   `python3 -m unittest discover -s tests`.

## Claim discipline

- **Board-tested / operator-measured** only with a captured `benchmark-router-board` run.
- Host or compare-images results are **static/host**, never throughput claims.
- Never report line-rate without a receiver-side number on a known switch/server.
