# NanoPi R5S DMA comparison

Baseline commit `8a86090a97fb995ae2d9c4fa0b712d970b2b51f9`. Use the image and matching manifest in each output directory. The manifest records the exact source revisions, lock digest and optimization options. Both pairs use the h4 profiles, seL4 17.0.0, Microkit 2.4.0, write-back payloads, Normal-NC GMAC descriptors and 100 µs GRO hold.

| Output directory | Image SHA-256 |
|---|---|
| `out/dma-base-debug` | `319393f1c4b2cbd4d7cd106d433e12aeab307451f30edff5dfc5f5613a058f38` |
| `out/dma-base-production` | `27cb647d17a66646a48ed58ea89bec53f807bfa577340e657f4f5a0197c6149e` |
| `out/dma-final-debug` | `076f0ec5f4f4bc4133bca5857e764c8b262efa44ece436c96256bab7c658ced8` |
| `out/dma-final-production` | `d06ad90497e6d6c38452bdbdfc80751082486dffd6e6bb7791980e5f51d3d6f4` |

All four images passed scripts/verify-image and SHA256SUMS, including the tools archives. Each pair has identical profile options and loadable kernel segments. Debug ELF metadata contains distinct build paths.

## Host results

Both all-feature NAT modes passed 39 tests each. The integrated suite passed with 51 RTL8125 tests, 37 zero-copy tests, 118 LAN TSO suite tests (including shared tests), and all four sanitized C executables. The HTTP client completed 1,000 loopback requests each with 32 persistent connections and 1,000 fresh connections. A separate 64 KiB run detected one deliberately corrupted response. No NanoPi or wired WAN test endpoint was available.


The table counts requested cache range bytes and successful maintenance calls for representative inputs. The calculations use the 64-byte rounding and the range tests in `pds/gmac_dma_corrected/src/zc.rs`. They exclude pre-RX preparation, TSO submission and unrelated work.

| Operation | Baseline bytes / calls | Candidate bytes / calls |
|---|---:|---:|
| GMAC RX, 60 bytes | 2048 / 1 | 64 / 1 |
| GMAC RX, 1514 bytes | 2048 / 1 | 1536 / 1 |
| Worker WAN TX, buffers 0 and 1, 1514 bytes each | 4096 / 1 | 3584 / 1 |
| Worker WAN TX, buffers 0 and 4, 60 bytes each | 10240 / 1 | 128 / 2 |
| Download and upload Mbps | Pending | Pending |
| Small-file p95 | Pending | Pending |

The last row of TX examples illustrates a tradeoff. Sparse frames need more kernel entries to avoid cleaning memory owned by other queues. The cache counter now counts successful clean operations for that path. Previously one span could increment it by the number of records. Compare byte ranges separately from counter deltas.

GMAC sets MAC configuration bits 20 and 21 (ACS and CST in the pinned EQoS headers). The receive descriptor length already feeds parsing with an Ethernet limit of 1514. Use that same validated length without subtracting another FCS. Confirm with captures on the board. Pre-RX maintenance still covers the full buffer. The Rust callback checks the pool address and RX ownership. Workers check CPU ownership, generations and duplicate IDs in `take_burst`. Only prepared halves of the same page may share a clean. Failure falls back to per-frame cleaning before marking a record ready. Cached descriptor retry now refreshes stale OWN and error snapshots. The production NC path retains its ARM barriers.

## Decisions

- RTL8125 no-close TX already defers ordinary kicks in `PackedDma::begin_tx_batch` and publishes the tail in `end_tx_batch`. Reclaim excludes deferred descriptors. Extra deferral would extend the delay for short bursts.
- Workers rearm before reading queue depths and drain a bounded snapshot with an 8 or 32 packet quantum. Producers already claim a wake once. Suppressing another notification or increasing polling needs measured wake and idle costs. Check progress after quiet intervals and during mixed traffic.
- New transport pins use queue depth times 128 plus active and retired slots. Equal flow counts can hide unequal loads. Cumulative packet counts cannot identify spare CPU time. Compare interval packets, queue depth and drops per worker before adding a cross-core load signal. Keep existing flow affinity.
- IPC fastpath is enabled. Signal fastpath is disabled in both controls and candidates. Production keeps verification mode. The existing experimental `out/perf-ab/h4-signal-fastpath` header defines both signal fastpath and verification mode despite the upstream dependency in `vendor/sel4/config.cmake`. A generated flag alone establishes no verification guarantee. No board profile implicated notification cost, so this experiment uses the stock project kernel with its existing patches and no new capabilities.
- Run `bash scripts/test-router-integrated` and the all-feature router-core tests with default hashing and `R5S_NAT_HASH=0`. Host tests model descriptor visibility and counter flushing. They cannot establish real DMA ordering.

## EL0 cache maintenance candidate

The operator saw no upload gain from the previous counter and TSO changes. This experiment isolates cache maintenance. It uses the existing seL4 user cache permission on the R5S. Kernel binaries extracted with objcopy match the respective upload builds. Production retains verification mode and disables UDP diagnostics.

| Output directory | Image SHA-256 |
|---|---|
| `out/el0-debug` | `755489ace589e97a00e5fe5b6475a6b36dfb0756a18a4cc591c4937182f34104` |
| `out/el0-production` | `c9376ba780f2699e551745a464f0a75c4d6bf1bf33120cc44da026a88d3c6e2d` |

After sourcing `scripts/env`, run `R5S_ZC_USER_CACHE=1 python3 scripts/build-router-performance h4-production out/el0-production-new`. Substitute h4-debug and a fresh directory for debug. Omit the variable to use seL4 for all cache operations.

| Operation on one ordinary 1514-byte upload | Previous | Candidate |
|---|---|---|
| Prepare 2048-byte replacement RX buffer | seL4 clean then clean-invalidate, 32 lines each | 32 DC CIVAC instructions |
| Invalidate completed RX payload | seL4, 24 lines | unchanged |
| Clean individual TX payload | seL4, 24 lines | 24 DC CVAC instructions |

These are static counts. Each direct range finishes with DSB SY before the existing DMA publication barrier. Only owned payloads use the direct path. Post-RX invalidation stays privileged to avoid writing stale bytes over device data. See [Arm DC CIVAC](https://support.arm.com/documentation/ddi0487/maa/-Part-C-The-AArch64-Instruction-Set/-Chapter-C5-The-A64-System-Instruction-Class/-C5-3-A64-System-instructions-for-cache-maintenance/-C5-3-21-DC-CIVAC--Data-or-unified-Cache-line-Clean-and-Invalidate-by-VA-to-PoC) and [Linux arm64 range operations](https://github.com/torvalds/linux/blob/master/arch/arm64/mm/cache.S).

Both builds passed image and checksum verification. Host tests and disassembly cannot confirm on-board cache visibility or speed. Check boot and transfer integrity first. In the debug comparison below inspect `queue_counter_deltas.wan` in each case. Rising `worker_tx_ring_stalls` indicates descriptor pressure. Frequent `worker_tx_budget_hits` with `worker_tx_queue_full` and few ring stalls points to GMAC service capacity. The cache counter includes direct operations and cannot measure kernel entries.

## WAN transmit timestamp race

| Output directory | Image SHA-256 |
|---|---|
| `out/tx-age-debug` | `48733dc20f728597d470e3c053c246c7c94a984202e354b3d98222bed82f6b07` |
| `out/tx-age-production` | `9ad640bd298751d42936a1186229988fba710b8a8a4bcfcc87b37509216adb73` |

GMAC samples milliseconds at the start of a pass, before draining multiple queues. A concurrent worker can publish a record stamped 101 ms during a pass that began at 100 ms. Unsigned subtraction then reports an age of 4,294,967,295 ms. The old driver discarded that record or its entire TSO group. This can cause TCP retransmissions. Its contribution to the reported unstable 200 Mbps upload rate needs a board measurement.

The driver now rereads the same hardware clock after observing apparent expiry. The normal path takes no extra clock sample. The 1,000 ms timeout, link checks, route revision checks and DMA ownership rules remain in force. A host replay forced the one-tick race 10,000 times each with ordinary references, copy markers and TSO groups across a 32-bit clock wrap. False expiries fell from 30,000 to zero. This forced interleaving does not estimate frequency on hardware.

Use the wired setup below. For an upload-only debug check run

```bash
python3 scripts/benchmark-router-board "$SERVER" "$RUN" --label "$RUN" \
  --ping "$SERVER" --server-port 5202 --diagnostics "$DEBUG_IP" --queues \
  --case tcp-1 --case tcp-8 --seconds 30
```

Inspect `queue_counter_deltas.wan.tx_age_corrected` in each case in `summary.json`. A positive delta counts apparent expiries that passed the second clock check. A group counts once per check, and deferred entries can be checked again. It is not a packet delivery count. Compare retransmits, ring stalls and queue-full events. If the delta stays zero during a slow upload, this race cannot explain that run. A missing field means unavailable. Single-channel debug builds use the unused second descriptor peak word with bit 31 set. Dual-channel builds retain both peaks. Queue requests now use 364 words so they fit a 1500-byte IP packet. The 368-word extended cache report exceeds that MTU.

Use production for rates. Both builds retain `R5S_ZC_USER_CACHE=1` and the prior h4 settings. The previous EL0 images remain available separately.

## Wired comparison

Use an isolated WAN-side Linux server with nginx, iperf3 and two wired clients. Check the server and clients directly first for adequate capacity. On the dedicated server run the following once from a fresh directory. Use an unprivileged account. Ports 5202 and 5203 avoid the debug generator.

```bash
mkdir -p www/{4096,65536} logs
for size in 4096 65536; do
  for index in {0..999}; do truncate -s "$size" "www/$size/$index"; done
done
cat > nginx.conf <<'EOF'
worker_processes auto;
events { worker_connections 4096; }
http {
  access_log off;
  keepalive_requests 2000;
  server { listen 8080; root www; }
}
EOF
nginx -p "$PWD/" -c nginx.conf
iperf3 -s -D -p 5202
iperf3 -s -D -p 5203
```

Run from the repository on each client with SERVER set to the server IPv4 address, PORT to 5202 for LAN1 or 5203 for LAN2, IFACE to the wired interface and RUN to a unique directory name containing the firmware hash, port and trial number. Use a common future START Unix timestamp at least 90 seconds ahead for paired runs. Leave START unset for solo runs.

```bash
set -eu
: "${SERVER:?}" "${PORT:?}" "${IFACE:?}" "${RUN:?}"
mkdir "$RUN"
args=()
if [[ -n "${START:-}" ]]; then args+=(--start-at "$START"); fi
if [[ -n "${DEBUG_IP:-}" ]]; then args+=(--diagnostics "$DEBUG_IP" --queues); fi
python3 scripts/benchmark-router-board "$SERVER" "$RUN/tcp" --ping "$SERVER" \
  --server-port "$PORT" --interface "$IFACE" --label "$RUN" --seconds 30 \
  --case tcp-1 --case tcp-8 --case tcp-reverse-1 --case tcp-reverse \
  --case tcp-bidir-1 --case tcp-bidir "${args[@]}"
for mode in persistent fresh; do
  flags=()
  if [[ "$mode" == fresh ]]; then flags+=(--fresh); fi
  for size in 4096 65536; do
    for clients in 1 8 32; do
      key="$RUN/$mode-$size-$clients"
      if [[ -n "${DEBUG_IP:-}" ]]; then python3 scripts/read-b51-udp "$DEBUG_IP" > "$key.before"; fi
      python3 scripts/benchmark-router-files "$SERVER" --size "$size" --clients "$clients" \
        "${flags[@]}" > "$key.json" || echo "Check failures in $key.json"
      if [[ -n "${DEBUG_IP:-}" ]]; then python3 scripts/read-b51-udp "$DEBUG_IP" > "$key.after"; fi
      sleep 35
    done
  done
done
```

Run LAN1 alone, LAN2 alone and both together. For concurrent file cases synchronize each invocation on the two clients if prior cases have drifted. Alternate baseline and candidate for five or more paired trials per case. Use production for rates and a separate debug run with DEBUG_IP set to the router LAN address for counter analysis. Allow expired connections to drain between cases. Two concurrent fresh-connection clients can exhaust 1,020 NAT slots. Record this separately and check occupancy before the next case.

Record link negotiation, server configuration and board temperature from an available board sensor or external probe. Compare paired trial medians, spread, retransmits and per-direction goodput in tcp/summary.json. File JSON reports successful request timing, connection setup, first response byte, completion percentiles, files/s and failures with no automatic retries. Check the number of actual connections to detect failed keep-alive. Repeat with a bulk transfer on the other port and after idle periods. Reject counter deltas across resets or saturation. Record missing counters as unavailable. Reject corruption, lost wakeups, stalled supervision, isolation changes or unexplained drops. Require lower p95 and faster uploads and downloads beyond run variation before accepting. Roll back by selecting the corresponding verified baseline image and its own manifest.
