from pathlib import Path
import runpy
import unittest

summarize = runpy.run_path(str(Path(__file__).resolve().parents[1] / "scripts/analyze-r5s-speedtest"))["summarize"]


class CaptureTests(unittest.TestCase):
    def test_worker_pressure_reports_boot_peak_and_interval_waits(self):
        samples = [dict(seconds=t, lan1=dict(local_worker_waits=n, rx_worker_peak_since_boot=[0, 10, peak, 0]))
                   for t, n, peak in [(1, 5, 40), (3, 15, 128)]]
        report = summarize(samples)
        self.assertEqual(report["rx_worker_peak_since_boot"]["lan1.worker2"], 128)
        self.assertEqual(report["counters"]["lan1.local_worker_waits"]["per_second"], 5)
        self.assertNotIn("lan2.worker3", report["rx_worker_peak_since_boot"])

    def test_lan_irq_rate_uses_worker_sample_times(self):
        samples = [
            dict(seconds=116.097, lan1=dict(rx_packets=1195170)),
            dict(seconds=116.714, msix=dict(lan1=dict(rx_notifications=129004))),
            dict(seconds=119.075, msix=dict(lan1=dict(rx_notifications=130307))),
            dict(seconds=119.583, lan1=dict(rx_packets=1277426)),
        ]
        counters = summarize(samples)["counters"]
        self.assertEqual(counters["lan1.rx_notifications"]["per_second"], round(1303 / 2.361, 1))
        self.assertEqual(counters["lan1.rx_packets"]["per_second"], round(82256 / 3.486, 1))
        self.assertNotIn("lan1.event_wakes", counters)

    def test_irq_and_wake_rates_have_separate_intervals(self):
        samples = [
            dict(seconds=0, wan=dict(worker_tx=dict(wake_passes=100))),
            dict(seconds=1, wan=dict(irq_deliveries=4, irq_without_dma=3)),
            dict(seconds=3, wan=dict(irq_deliveries=20, irq_without_dma=1)),
            dict(seconds=4, wan=dict(worker_tx=dict(wake_passes=4140))),
        ]
        counters = summarize(samples)["counters"]
        self.assertEqual(counters["wan.worker_tx.wake_passes"]["per_second"], 1010)
        self.assertEqual(counters["wan.irq_deliveries"]["per_second"], 8)
        self.assertNotIn("per_second", counters["wan.irq_without_dma"])

    def test_old_lan_counter_is_not_a_zero_rate_measurement(self):
        samples = [dict(seconds=t, lan1=dict(tx_completed=n), zc=dict(forwarded_download_bytes=0))
                   for t, n in [(0.007, 1619006), (118.558, 2026394)]]
        result = summarize(samples)["forwarded"]["download"]
        self.assertEqual(result["status"], "tx_without_forwarded_bytes")
        self.assertIsNone(result["mean_mbps"])

    def test_loaded_tail_uses_independent_timestamps(self):
        samples = [
            dict(seconds=116.097, lan1=dict(rx_queue_drops=25937), zc=dict(forwarded_upload_bytes=992681797)),
            dict(seconds=117.327, lan1=dict(rx_queue_drops=26165), platform_clocks=dict(armclk_hz=[816000000]*4)),
            dict(seconds=118.558, lan1=dict(rx_queue_drops=26242), zc=dict(forwarded_upload_bytes=1073928336)),
            dict(seconds=119.583, lan1=dict(rx_queue_drops=26432)),
        ]
        report = summarize(samples)
        self.assertEqual(report["counters"]["lan1.rx_queue_drops"]["delta"], 495)
        self.assertEqual(report["forwarded"]["upload"]["status"], "short_window")
        self.assertAlmostEqual(report["forwarded"]["upload"]["mean_mbps"], 264.1, places=1)
        self.assertEqual(report["forwarded"]["download"]["status"], "missing_samples")
        self.assertEqual(report["armclk_hz"], [[816000000]*4])

    def test_low_traffic_and_counter_reset(self):
        samples = [dict(seconds=t, zc=dict(forwarded_upload_bytes=n), workers=[dict(worker=2, hold_full=h)])
                   for t, n, h in [(0.007, 651334880, 15), (2.0, 651340000, 1), (4.0, 651345000, 30)]]
        result = summarize(samples)
        self.assertEqual(result["forwarded"]["upload"]["status"], "insufficient_traffic")
        self.assertIsNone(result["counters"]["worker2.hold_full"]["delta"])
        samples[1]["zc"]["forwarded_upload_bytes"] = 0
        self.assertEqual(summarize(samples)["forwarded"]["upload"]["status"], "counter_reset")

    def test_phase_window_and_sampling_gap(self):
        samples = [dict(seconds=t, zc=dict(forwarded_download_bytes=min(t, 10)*50000000+max(0,t-10)*25000000))
                   for t in range(0, 31, 2)]
        result = summarize(samples, 0, 20)["forwarded"]["download"]
        self.assertEqual((result["first_mbps"], result["last_mbps"]), (400, 200))
        self.assertEqual(summarize(samples[:2]+samples[5:])["forwarded"]["download"]["status"], "sampling_gap")
        with self.assertRaises(ValueError):
            summarize(samples[::-1])
