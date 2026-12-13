# Codex task: Diagnose the 816 MHz clock and measure sustained R5S upload

Determine why the guarded 1,992 MHz request did not persist. Establish a valid loaded baseline before changing the forwarding path. Aim for sustained 500 Mbps upload while preserving the roughly 500 Mbps download previously reported.

## Evidence from the board

Use `out/armclk-its-msix-debug/speedtest.json` and its sibling image manifest. The debug profile is `h4-armclk-max-debug`. Preserve the original capture.

- The file contains 116 interleaved records over 59.8 seconds. All 29 clock snapshots show 816 MHz on all four cores. The DDR PHY 1x reading is 780 MHz. The manifest records a request, while the snapshots show the running clock.
- LAN1 and WAN report 1 Gbps. LAN1 MSI-X is enabled. RX and TX notifications increased by 172 and 186 respectively. LAN2 was inactive. These counters alone cannot establish interrupt delivery under load.
- Between 0.007 and 58.298 seconds, LAN1 received 336 packets and 171,049 bytes. Forwarded upload increased by 169,401 bytes, about 0.023 Mbps averaged over the window. The forwarded download counter stayed at zero. This capture contains no evidence of a sustained speed test.
- LAN1 started with 16,569 RX queue drops and 107 unavailable events. The shared pool started with 125 allocation failures. None increased during sampling. WAN worker TX recorded 59,207 additional wake passes, 327 dequeues, one budget hit and zero new ring stalls. Investigate wake costs only with CPU and traffic measurements.

## Priority 1. Explain the clock result

1. Trace the boot path from `scripts/network_uboot.py` through `firmware/r5s_armclk.h`. Verify the tested image hash, then distinguish skipped preflight, SCMI failure, rollback and a later clock change. Capture the existing 1,500,000 baud serial output from power-on. If unavailable, add minimal debug-only reporting of the decision, selector voltage, thermal readiness and clock readback. Keep raw OTP values private.
2. Compare the [FriendlyARM R5S supply](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568-nanopi5-common.dtsi#L313-L326) and [supported operating points](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568.dtsi#L274-L286) with the actual boot state. The Linux initial target of 900 mV would fail the 1,150 mV guard. Check thermal shutdown routing separately. The JSON cannot identify which check failed.
3. Fix proven implementation errors. Preserve silicon eligibility, voltage, thermal protection, exact readback and rollback checks. Do not force PLL settings, raise voltage blindly or enable experimental clocks in production. If safe operation requires new regulator or thermal management, document the missing prerequisites and retain the safe rate.

## Priority 2. Capture traffic and isolate the bottleneck

On a wired LAN1 client start the following command before launching a separate external speed test. The command only collects diagnostics. Save each run under a unique name.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 120 --timeout 5 > r5s-loaded-01.json
```

- Record the client results and phase timestamps. Include idle time before and after. Repeat three times with the same server, then use a controlled WAN endpoint for separate 60-second uploads and downloads. Compare single and parallel streams. Verify traffic crosses the router using independent endpoint byte counts.
- Add a host regression test using a small fixture derived from this capture. Group samples by available fields, calculate deltas over matching timestamps, handle counter resets and flag insufficient traffic. Missing counters must remain unknown. Verify download accounting against the active forwarding path.
- Compare the first and last ten loaded seconds. Correlate throughput decay with RTL8125 RX replenishment and drops, MSI-X and ITS delivery versus polling, worker imbalance, pool pressure, cache maintenance and GMAC TX completion. Change one demonstrated bottleneck at a time. Preserve DMA ownership, barriers, invalidations, NAT filtering and capability boundaries.

## Delivery and acceptance

Run relevant host tests, build fresh debug and production images, verify image manifests and checksums, and include `tools.tar.gz` and `SHA256SUMS`. Keep the guarded clock trial debug-only. Report the boot decision, observed clock, per-run throughput, loss and counter deltas. Compare against an otherwise identical 816 MHz control. If hardware is unavailable, provide the tested tooling and clearly list outstanding board checks. Do not claim a throughput gain from this capture.
