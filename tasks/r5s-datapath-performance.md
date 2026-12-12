# Codex task: Improve NanoPi R5S forwarding and concurrent small-file latency

Implement and validate low-level improvements to the seL4/Microkit IPv4 router. Improve sustained download and upload throughput and reduce delays when many small files download concurrently. Use the existing h4 profiles as controls. Deliver source changes beyond previously tested profile combinations.

## Establish the baseline

- Record the starting commit, source pins, build options and image hashes. Build both current profiles into fresh output directories using the README instructions. Use production for speed comparisons and debug for diagnostics.
- Reproduce the delay with a controlled server on the WAN side and a wired LAN client. Test both LAN ports individually and concurrently. Separate connection setup, time to first byte and total transfer time. Compare persistent connections with a new TCP connection per file.
- Capture counter deltas over each run. Include packet drops by reason, queue peaks, NAT occupancy and exhaustion, per-worker packet counts, DMA allocation failures, cache operations and worker wakeups where available. Check counter definitions and resets. Historical snapshots in `queues.json` predate the current NAT limits and cannot establish the cause of the delay.

## Investigate and implement

Prioritize the following candidates. Isolate each change for comparison and keep improvements supported by measurements or reproducible reductions in work. Document rejected ideas and any remaining hardware questions.

1. **GMAC receive cache maintenance.** In `drivers/gmac0/dma/dma.c`, pass the validated received length through `dma_ref_invalidate` to `pds/gmac_dma_corrected/src/main.rs`. Update the C declaration, Rust ABI and test double in `tests/gmac_dma_test.c` together. Check the hardware length and FCS semantics. Use the existing cache-line rounding in `zc.rs`, preserve full pre-RX preparation, and validate ownership and bounds before reading payloads. Test short, maximum, malformed and failed DMA completions.
2. **Upload cache maintenance.** Inspect `prepare_wan_ref_burst` in `pds/pcie_provider/src/forward_worker.rs` and `maintain_payload_tx_span` in `pds/gmac_dma_corrected/src/zc.rs`. Measure bytes cleaned and calls per packet. Coalesce only valid contiguous ranges owned by the submitting worker. Respect mapping boundaries, padding, failure handling and publication order. Test sparse, reversed, duplicated and partially invalid batches.
3. **RTL8125 transmit batching.** Trace ordinary frame submission through `pds/pcie_provider/src/b51.rs` and `drivers/rtl8125/ring.rs`. Distinguish existing multi-fragment TSO kicks from independent packet submissions. If redundant writes remain, batch per hardware queue with a bounded flush at burst end, idle and backpressure. Test ring wrap, partial submission, completion and doorbell errors. Never recycle a published buffer prematurely.
4. **Wakeups and fairness.** Measure notification frequency, empty polls and queue residence time in both drivers and `forward_worker.rs`. Evaluate bounded polling and notification coalescing with an explicit rearm and recheck protocol. Test arrivals during sleep transitions and sparse traffic after bursts. Preserve worker budgets, supervisor progress and service for both ports.
5. **Flow placement.** Compare queue pressure and recent per-worker processing load with active and retired NAT counts. Evaluate load-aware placement for new flows only. Preserve bidirectional affinity, port ownership, expiry, reuse delays and established flow ordering. Check that mixed bulk and short flows make progress.

## seL4 and security

Inspect the generated kernel headers and CMake caches for each build. The inspected seL4 17.0.0 images already enable `KernelFastpath`. Both disable `KernelSignalFastpath`. Production enables `KernelVerificationBuild`, which conflicts with signal fastpath in this revision. Check `vendor/sel4/config.cmake`, `vendor/sel4/src/fastpath/fastpath.c` and `scripts/build-trace-sdk` before drawing conclusions about notification costs.

If profiling implicates notifications, compare otherwise identical debug builds with signal fastpath off and on. Preserve production verification settings and upstream configuration guards. Keep any justified kernel patch under `patches/router/`, apply it reproducibly to the pinned build copy, and document the security impact and rollback. Prefer a supported configuration switch when sufficient.

Preserve capability checks, address-space isolation, DMA ownership, required barriers, checksum validation, NAT filtering and production diagnostic restrictions. Keep the board-tested write-back payload policy. Reject changes that weaken these guarantees. Do not flash devices or modify recovery storage.

## Validation and delivery

- Run the router-core tests with all features and with `R5S_NAT_HASH=0`, plus relevant GMAC, RTL8125 and zero-copy host tests. Add regression coverage for each changed invariant. Put generated host test outputs outside tracked source directories.
- Build `h4-debug` and `h4-production` through `scripts/build-router-performance` in fresh directories. Verify each image with `scripts/verify-image` and its SHA-256 sidecar. Confirm kernel flags and production feature settings from generated artifacts.
- On hardware, alternate baseline and candidate for at least five runs per case. Measure 30-second TCP upload, download and simultaneous traffic at 1 and 8 streams. Transfer 1,000 files per case at 4 KiB and 64 KiB with 1, 8 and 32 concurrent requests. Verify content and report failures, retries, files/s, median and p95/p99 completion time, throughput and retransmissions. Record link speeds, server settings and CPU temperature.
- Report improvements and regressions against run-to-run variation. Require lower concurrent p95 latency and improved throughput in both directions before claiming success. Reject data corruption, isolation regressions, lost wakeups or unexplained increases in drops.
- If hardware is unavailable, finish implementation, host tests and image verification. Supply a runnable board comparison procedure and identify unmeasured outcomes. Report host measurements separately from board rates.
- Return the patch summary, test results, image paths and hashes, security assessment, comparison table and rollback instructions. Preserve previous images and release packages.
