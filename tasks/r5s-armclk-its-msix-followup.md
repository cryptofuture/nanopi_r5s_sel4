# Codex task: Recover R5S download throughput and diagnose upload loss

Recover download performance first. The user reports about 360 Mbps on the current build versus roughly 500 Mbps previously with `out/its-msix-flow-production`, a 28% decline. Use that image as the download control only. Upload was already weak there. Target sustained 500 Mbps in each direction, measured separately. Implement and test evidence-based fixes in this repository.

## Loaded board evidence

Preserve `out/armclk-its-msix-debug/r5s-loaded-01.jso` with its original extension. It parses as JSON. The 231 interleaved records end at 119.583 seconds. The user supplied the 360 Mbps figure separately.

- All 58 clock snapshots show 816 MHz on all four cores. LAN1 MSI-X RX and TX notifications increased by 22,363 and 26,114 across the worker samples.
- During the likely download phase from 91.909 to 113.433 seconds, workers received 392,448 download packets and counted 1,102 download drops. They also recorded 175 hold-full events and 1,817 NAT rejections across both directions. Check counter semantics and overlap before attributing loss. LAN1 TX completions rose substantially while `zc.forwarded_download_bytes` stayed zero. Trace accounting through the active fast path before using this counter for throughput.
- From 116.097 to 119.583 seconds, LAN1 received 82,256 packets. RX queue drops rose by 495 and unavailable events by 40. WAN worker TX recorded 7,479 budget hits with no new queue-full events, ring stalls or DMA drops. Trace RTL8125 replenishment, worker queue pressure and GMAC service timing together. The counters do not establish causality.
- The last two samples containing upload byte totals span 116.097 to 118.558 seconds. Their difference is 81,246,539 bytes, about 264 Mbps of forwarded traffic. The recording ended during upload. It cannot establish sustained upload speed or the later slowdown.

## Priority 1. Isolate and recover the download regression

1. Compare both image manifests, source revisions and generated kernel settings. The current debug image adds cache timing, DSB trimming and a clock trial relative to the release control. Logging and LED settings also differ. Separate build-mode overhead from datapath changes using matched release builds and one change per experiment. Keep diagnostic and clock trials debug-only.
2. Trace GMAC RX, NAT worker holds and drops, LAN TX backlog, RTL8125 completion and shared-buffer return during download. Identify which queues fill first. Account separately for legitimate NAT filtering and resource exhaustion. Check whether reverse TCP ACK service stalls.
3. Verify CPU and DMA ownership transitions in both directions. Preserve required barriers, cache invalidations, buffer boundaries, isolation and NAT checks. Keep ITS and MSI-X together. Make a targeted fix once measurements identify a cause.
4. Require the median sustained download to reach at least 95% of the matched flow-production control across three or more paired runs. Report absolute rates and any remaining gap to 500 Mbps. Repeat this check after upload changes.

## Earlier low-traffic control

Use `out/armclk-its-msix-debug/speedtest.json` and its sibling image manifest. The debug profile is `h4-armclk-max-debug`. Preserve the original capture.

- The file contains 116 interleaved records over 59.8 seconds. All 29 clock snapshots show 816 MHz on all four cores. The DDR PHY 1x reading is 780 MHz. The manifest records a request, while the snapshots show the running clock.
- LAN1 and WAN report 1 Gbps. LAN1 MSI-X is enabled. RX and TX notifications increased by 172 and 186 respectively. LAN2 was inactive. These counters alone cannot establish interrupt delivery under load.
- Between 0.007 and 58.298 seconds, LAN1 received 336 packets and 171,049 bytes. Forwarded upload increased by 169,401 bytes, about 0.023 Mbps averaged over the window. The forwarded download counter stayed at zero. This capture contains no evidence of a sustained speed test.
- LAN1 started with 16,569 RX queue drops and 107 unavailable events. The shared pool started with 125 allocation failures. None increased during sampling. WAN worker TX recorded 59,207 additional wake passes, 327 dequeues, one budget hit and zero new ring stalls. Investigate wake costs only with CPU and traffic measurements.

## Priority 2. Explain the clock result

1. Trace the boot path from `scripts/network_uboot.py` through `firmware/r5s_armclk.h`. Verify the tested image hash, then distinguish skipped preflight, SCMI failure, rollback and a later clock change. Capture the existing 1,500,000 baud serial output from power-on. If unavailable, add minimal debug-only reporting of the decision, selector voltage, thermal readiness and clock readback. Keep raw OTP values private.
2. Compare the [FriendlyARM R5S supply](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568-nanopi5-common.dtsi#L313-L326) and [supported operating points](https://github.com/friendlyarm/kernel-rockchip/blob/30d3e1c2470a7282f37b96fdd4354314dda69aa3/arch/arm64/boot/dts/rockchip/rk3568.dtsi#L274-L286) with the actual boot state. The Linux initial target of 900 mV would fail the 1,150 mV guard. Check thermal shutdown routing separately. The JSON cannot identify which check failed.
3. Fix proven implementation errors. Preserve silicon eligibility, voltage, thermal protection, exact readback and rollback checks. Do not force PLL settings, raise voltage blindly or enable experimental clocks in production. If safe operation requires new regulator or thermal management, document the missing prerequisites and retain the safe rate.

## Priority 3. Capture the full upload and isolate the bottleneck

On a wired LAN1 client start the following command before launching a separate external speed test. The command only collects diagnostics. Start the external test within ten seconds of starting capture. Confirm the log includes the end of upload and an idle tail. Save each run under a unique name.

```sh
python3 scripts/read-b51-udp 10.44.1.1 --speedtest 240 > r5s-loaded-02.json
```

- Record the client results and phase timestamps. Include idle time before and after. Repeat three times with the same server, then use a controlled WAN endpoint for separate 60-second uploads and downloads. Compare single and parallel streams. Verify traffic crosses the router using independent endpoint byte counts.
- Add a host regression test using small fixtures derived from both captures. Group samples by available fields, calculate deltas over matching timestamps, handle counter resets and flag insufficient traffic. Missing counters must remain unknown. Verify download accounting against the active forwarding path.
- Compare the first and last ten loaded seconds. Correlate throughput decay with RTL8125 RX replenishment and drops, MSI-X and ITS delivery versus polling, worker imbalance, pool pressure, cache maintenance and GMAC TX completion. Change one demonstrated bottleneck at a time. Preserve DMA ownership, barriers, invalidations, NAT filtering and capability boundaries.

## Delivery and acceptance

Run relevant host tests, build fresh debug and production images, verify image manifests and checksums, and include `tools.tar.gz` and `SHA256SUMS`. Keep the guarded clock trial debug-only. Report the boot decision, observed clock, per-run throughput, loss and counter deltas. Compare against an otherwise identical 816 MHz control. If hardware is unavailable, provide the tested tooling and clearly list outstanding board checks. Do not claim a throughput gain without paired measurements.
